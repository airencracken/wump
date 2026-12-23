/* One conservative reclamation domain per interpreter. Only short metadata
 * operations hold this mutex. A logical mutation claim belongs to an act,
 * survives parking/migration, and never holds an OS mutex across a callback. */
#include <stdatomic.h>
#include <pthread.h>
#include <sched.h>
#include "wump_array.h"

enum { WUMP_MEMORY_BUCKETS = 4096, WUMP_WRITER = 0x80000000U };
typedef struct wump_shared {
	SV *value;
	struct wump_mutation *guard;
	unsigned state, depth;
	_Atomic unsigned borrows, current_borrows;
	UV generation;
	_Atomic unsigned access;
	const void *writer;
	struct wump_shared *next;
} wump_shared;

struct wump_retired {
	SV *value;
	struct wump_retired *next;
};

struct wump_numeric_reader {
	_Atomic unsigned active;
	struct wump_numeric_reader *next;
	unsigned epoch;
	bool registered, warm;
};

struct wump_memory {
	struct wump_filter filter;
	pthread_mutex_t mutex;
	unsigned write_depth, numeric_epoch;
	bool numeric_gated;
	struct wump_numeric_reader *numeric_readers;
	/* Isolate the reader-visible gate from writer mutex/list traffic even
	 * when calloc supplies only the platform's ordinary alignment. */
	char numeric_gate_before[64];
	_Atomic unsigned numeric_writer;
	char numeric_gate_after[64];
	wump_shared *buckets[WUMP_MEMORY_BUCKETS];
	struct wump_retired *retired;
	size_t nodes;
	_Atomic size_t pins, pending;
	struct wump_parallel_xs *parallel_xs;
};

/* A held native metadata region cannot schedule or migrate. A count of
 * outer interpreter locks also handles nesting and non-LIFO releases.
 * Numeric admission conservatively retains the mutex if any is held. */
static _Thread_local unsigned wump_metadata_depth;

static void wump_numeric_disarm(pTHX_ struct wump_memory *memory) {
	if (!memory->numeric_readers) return;
	/* Metadata writer entry ends an executor's arithmetic burst. No admitted
	 * operation can enter here; keep the slot for allocation-free reuse. */
	struct wump_perl_allocator *pool = S_wump_pool_context(aTHX);
	struct wump_numeric_reader *own = pool ? pool->numeric_reader : NULL;
	if (!own || !own->registered) return;
	assert(!atomic_load_explicit(&own->active, memory_order_relaxed));
	struct wump_numeric_reader **link = &memory->numeric_readers;
	while (*link && *link != own) link = &(*link)->next;
	if (!*link) abort();
	*link = own->next;
	own->registered = FALSE;
}

static void wump_numeric_wait(_Atomic unsigned *flag) {
	unsigned spins = 0;
	while (atomic_load_explicit(flag, memory_order_seq_cst)) {
		if (++spins == 64) { sched_yield(); spins = 0; }
		else {
#if defined(__x86_64__) || defined(__i386__)
			__asm__ volatile("pause" ::: "memory");
#else
			atomic_signal_fence(memory_order_seq_cst);
#endif
		}
	}
}

/* The registry mutex stabilizes writer identities, list membership and
 * cold read probes. Only metadata writers also drain the executor slots.
 * These registry-only scopes never allocate or call Perl. */
static void wump_registry_read_lock(pTHX) {
	if (pthread_mutex_lock(&aTHX->Iwump_memory->mutex)) abort();
}

static void wump_registry_read_unlock(pTHX) {
	if (pthread_mutex_unlock(&aTHX->Iwump_memory->mutex)) abort();
}

typedef struct wump_parallel_xs {
	XSUBADDR_t entry;
	struct wump_parallel_xs *next;
} wump_parallel_xs;

void Perl_wump_xs_allow(pTHX_ CV *cv) {
	if (PL_wump_task) croak("Wump: declare XS parallel safety before program execution");
	if (!CvISXSUB(cv)) croak("Wump: parallel XS registration requires an XSUB");
	XSUBADDR_t entry = CvXSUB(cv);
	for (wump_parallel_xs *slot = aTHX->Iwump_memory->parallel_xs; slot; slot = slot->next)
		if (slot->entry == entry) return;
	wump_parallel_xs *slot;
	Newx(slot, 1, wump_parallel_xs);
	slot->entry = entry;
	slot->next = aTHX->Iwump_memory->parallel_xs;
	aTHX->Iwump_memory->parallel_xs = slot;
}

void Perl_wump_xs_check(pTHX_ CV *cv) {
	if (wump_nprocs() <= 1 || CvCONST(cv)) return;
	for (wump_parallel_xs *slot = aTHX->Iwump_memory->parallel_xs; slot; slot = slot->next)
		if (slot->entry == CvXSUB(cv)) return;
	croak("Wump: XS function has not declared parallel safety: %" SVf,
		SVfARG(cv_name(cv, NULL, 0)));
}

bool Perl_wump_parallel(pTHX) {
	return PL_wump_task && wump_nprocs() > 1;
}

U32 Perl_wump_stash_amagic(HV *stash, int operation) {
	dTHX;
	bool parallel = Perl_wump_parallel(aTHX);
	if (parallel) Perl_wump_memory_lock(aTHX);
	U32 flags = SvFLAGS(stash);
	if (operation) {
		flags = operation > 0 ? flags | SVf_AMAGIC : flags & ~SVf_AMAGIC;
		SvFLAGS(stash) = flags;
	}
	if (parallel) Perl_wump_memory_unlock(aTHX);
	return operation ? flags : flags & SVf_AMAGIC;
}

bool Perl_wump_stash_amg(pTHX_ HV *stash) {
	struct wump_mutation *guard = Perl_wump_parallel(aTHX) ? Perl_wump_metadata_begin(aTHX) : NULL;
	bool result = HvNAME(stash) && Gv_AMupdate(stash, FALSE);
	if (!result) SvFLAGS(stash) &= ~SVf_AMAGIC;
	Perl_wump_mutation_end(aTHX_ guard);
	return result;
}

struct wump_mutation {
	wump_shared *node;
	SV *value;
	SV *retained;
	const void *actor;
	I32 mark, top;
	bool active;
};

typedef struct wump_borrow {
	wump_shared *node;
	SV *owner;
	UV generation;
	bool active, reading;
} wump_borrow;

static _Thread_local unsigned char wump_root_actor;
static const void *wump_memory_actor(pTHX) {
	struct wump_perl_task *task = PL_wump_task;
	return task ? (const void *)task : (const void *)&wump_root_actor;
}

/* The upper product bits mix arena addresses as well as offsets. A
 * published bit identifies one bucket, so deletion only needs to check
 * that chain for collisions. All changes take the metadata writer lock. */
static size_t wump_memory_bucket(const SV *value) {
	return wump_memory_index(value) & (WUMP_MEMORY_BUCKETS - 1);
}

static wump_shared *wump_memory_find(struct wump_memory *memory, const SV *value) {
	for (wump_shared *node = memory->buckets[wump_memory_bucket(value)]; node; node = node->next)
		if (node->value == value) return node;
	return NULL;
}

static void wump_memory_filter_mark(struct wump_memory *memory, const SV *value) {
	UV index = wump_memory_index(value);
	__atomic_fetch_or(&memory->filter.published[index >> 6],
		UINT64_C(1) << (index & 63), __ATOMIC_RELEASE);
}

static void wump_memory_filter_remove(struct wump_memory *memory, const SV *value) {
	UV index = wump_memory_index(value);
	for (wump_shared *node = memory->buckets[wump_memory_bucket(value)]; node; node = node->next)
		if (wump_memory_index(node->value) == index) return;
	__atomic_fetch_and(&memory->filter.published[index >> 6],
		~(UINT64_C(1) << (index & 63)), __ATOMIC_RELEASE);
}

static void wump_memory_write_lock(pTHX_ bool numeric) {
	struct wump_memory *memory = aTHX->Iwump_memory;
	if (pthread_mutex_lock(&memory->mutex)) abort();
	if (memory->write_depth++) return;
	wump_metadata_depth++;
	if (!numeric) {
		memory->numeric_epoch++;
		wump_numeric_disarm(aTHX_ memory);
	}
	if (!memory->numeric_readers) return;
	memory->numeric_gated = TRUE;
	/* SC entry announcements and gate probes forbid the store/load cycle
	 * in which both sides miss each other. Either an operation sees this
	 * writer, or its active announcement is visible to this scan. */
	atomic_store_explicit(&memory->numeric_writer, 1, memory_order_seq_cst);
	for (struct wump_numeric_reader *reader = memory->numeric_readers; reader; reader = reader->next)
		wump_numeric_wait(&reader->active);
}

void Perl_wump_memory_lock(pTHX) {
	wump_memory_write_lock(aTHX_ FALSE);
}

void Perl_wump_memory_unlock(pTHX) {
	struct wump_memory *memory = aTHX->Iwump_memory;
	assert(memory->write_depth);
	if (!--memory->write_depth) {
		assert(wump_metadata_depth);
		wump_metadata_depth--;
		if (memory->numeric_gated) {
			memory->numeric_gated = FALSE;
			atomic_store_explicit(&memory->numeric_writer, 0, memory_order_release);
		}
	}
	if (pthread_mutex_unlock(&memory->mutex)) abort();
}

void Perl_wump_memory_init(pTHX) {
	if (aTHX->Iwump_memory) return;
	struct wump_memory *memory = calloc(1, sizeof(*memory));
	if (!memory) croak("Wump: cannot allocate reclamation domain");
	atomic_init(&memory->numeric_writer, 0);
	atomic_init(&memory->pending, 0);
	atomic_init(&memory->pins, 0);
	pthread_mutexattr_t attr;
	int result = pthread_mutexattr_init(&attr);
	if (!result) {
		result = pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
		if (!result) result = pthread_mutex_init(&memory->mutex, &attr);
		pthread_mutexattr_destroy(&attr);
	}
	if (result) { free(memory); croak("Wump: cannot initialize reclamation domain"); }
	aTHX->Iwump_memory = memory;
}

static struct wump_numeric_reader *wump_numeric_pool(pTHX_ struct wump_perl_allocator *pool) {
	struct wump_numeric_reader *reader = pool->numeric_reader;
	if (reader) return reader;
	/* A slot belongs to an executor, not an act, and survives migration only
	 * by selecting the destination allocator afresh. Separate cache lines
	 * avoid a single contended global reader counter. Allocation failure
	 * simply retains the original mutex path. */
	if (!reader) {
		void *storage = NULL;
		size_t bytes = (sizeof(struct wump_numeric_reader) + 63) & ~(size_t)63;
		if (posix_memalign(&storage, 64, bytes)) return NULL;
		reader = (struct wump_numeric_reader *)storage;
		atomic_init(&reader->active, 0);
		reader->registered = FALSE;
		reader->warm = FALSE;
		pool->numeric_reader = reader;
	}
	return reader;
}

static void wump_numeric_register(pTHX_ struct wump_numeric_reader *reader) {
	struct wump_memory *memory = aTHX->Iwump_memory;
	/* Both registration paths hold the mutex. A registry-only reader
	 * can link an inactive slot without disturbing other readers. */
	assert(!reader->registered);
	if (memory->write_depth) {
		atomic_store_explicit(&memory->numeric_writer, 1, memory_order_seq_cst);
		memory->numeric_gated = TRUE;
	}
	reader->next = memory->numeric_readers;
	memory->numeric_readers = reader;
	reader->registered = TRUE;
}

void Perl_wump_numeric_pool_free(pTHX_ struct wump_perl_allocator *pool) {
	struct wump_numeric_reader *reader = pool->numeric_reader;
	if (!reader) return;
	Perl_wump_memory_lock(aTHX);
	assert(!atomic_load_explicit(&reader->active, memory_order_relaxed));
	if (reader->registered) {
		struct wump_numeric_reader **link = &aTHX->Iwump_memory->numeric_readers;
		while (*link && *link != reader) link = &(*link)->next;
		if (!*link) abort();
		*link = reader->next;
	}
	pool->numeric_reader = NULL;
	Perl_wump_memory_unlock(aTHX);
	free(reader);
}

/* During first publication reserve a real node before attaching magic.
 * A recursive free of a colliding head must see this reservation even
 * while its state is zero. The caller holds the metadata writer lock. */
static wump_shared *wump_memory_reserve(pTHX_ SV *value) {
	struct wump_memory *memory = aTHX->Iwump_memory;
	wump_shared *node = wump_memory_find(memory, value);
	if (node) return node;
	node = calloc(1, sizeof(*node));
	if (!node) return NULL;
	node->value = value;
	atomic_init(&node->access, 0);
	atomic_init(&node->borrows, 0);
	atomic_init(&node->current_borrows, 0);
	size_t bucket = wump_memory_bucket(value);
	wump_memory_filter_mark(memory, value);
	node->next = memory->buckets[bucket];
	memory->buckets[bucket] = node;
	memory->nodes++;
	return node;
}

void Perl_wump_memory_mark(pTHX_ SV *value, unsigned state) {
	Perl_wump_memory_lock(aTHX);
	wump_shared *node = state ? wump_memory_reserve(aTHX_ value)
		: wump_memory_find(aTHX->Iwump_memory, value);
	if (node) node->state = state;
	Perl_wump_memory_unlock(aTHX);
	if (state && !node) croak("Wump: cannot allocate publication metadata");
}

/* The caller holds the registry mutex or has announced a short read. */
static int wump_shared_state(struct wump_memory *memory, const SV *value) {
	wump_shared *node = wump_memory_find(memory, value);
	return node && node->state ? node->state == 2 : -1;
}

/* For callback-free, non-suspending access only. No lock is held on
 * failure. The caller selects the appropriate cold admission path. */
static struct wump_numeric_reader *wump_short_read_try(pTHX_ struct wump_numeric_reader **slot) {
	struct wump_numeric_reader *reader = NULL, *candidate = NULL;
	if (!wump_metadata_depth) {
		struct wump_perl_allocator *pool = S_wump_pool_context(aTHX);
		if (pool) {
			candidate = wump_numeric_pool(aTHX_ pool);
			if (candidate && candidate->registered) reader = candidate;
		}
		if (reader) {
			for (;;) {
				atomic_store_explicit(&reader->active, 1, memory_order_seq_cst);
				if (!atomic_load_explicit(&aTHX->Iwump_memory->numeric_writer, memory_order_seq_cst)) break;
				atomic_store_explicit(&reader->active, 0, memory_order_release);
				/* Wait without queuing on the writer mutex. Otherwise one
				 * brief publication turns all waiting numeric readers into
				 * serialized metadata writers themselves. */
				wump_numeric_wait(&aTHX->Iwump_memory->numeric_writer);
			}
		}
	}
	*slot = candidate;
	return reader;
}

static struct wump_numeric_reader *wump_short_read_enter(pTHX_ struct wump_numeric_reader **slot) {
	struct wump_numeric_reader *reader = wump_short_read_try(aTHX_ slot);
	if (!reader) wump_memory_write_lock(aTHX_ TRUE);
	return reader;
}

static void wump_short_read_warm(pTHX_ struct wump_numeric_reader *candidate) {
	/* Only arm after two eligible operations without intervening metadata
	 * writes. Cold admission itself does not advance the epoch. */
	if (candidate->warm && candidate->epoch == aTHX->Iwump_memory->numeric_epoch)
		wump_numeric_register(aTHX_ candidate);
	candidate->warm = TRUE;
	candidate->epoch = aTHX->Iwump_memory->numeric_epoch;
}

static void wump_short_read_leave(pTHX_ struct wump_numeric_reader *reader) {
	if (reader) atomic_store_explicit(&reader->active, 0, memory_order_release);
	else Perl_wump_memory_unlock(aTHX);
}

/* The gate protects registry links, publication state and metadata
 * against writers. Cold probes take only the registry lock, so they can
 * coexist with numeric operations. Neither path protects node->writer
 * against a claim finishing unless the mutex itself is held. */
static struct wump_numeric_reader *wump_registry_enter(pTHX) {
	struct wump_numeric_reader *candidate = NULL;
	struct wump_numeric_reader *reader = NULL;
	if (!(PL_signals & PERL_SIGNALS_UNSAFE_FLAG))
		reader = wump_short_read_try(aTHX_ &candidate);
	if (!reader) {
		wump_registry_read_lock(aTHX);
		if (candidate) wump_short_read_warm(aTHX_ candidate);
	}
	return reader;
}

static void wump_registry_leave(pTHX_ struct wump_numeric_reader *reader) {
	if (reader) atomic_store_explicit(&reader->active, 0, memory_order_release);
	else wump_registry_read_unlock(aTHX);
}

/* Return with either an announcement or the registry lock held. If
 * access carries the writer bit, its owner is stable under the lock. */
static wump_shared *wump_registry_lookup(pTHX_ const SV *value, struct wump_numeric_reader **reader) {
	*reader = wump_registry_enter(aTHX);
	wump_shared *node = wump_memory_find(aTHX->Iwump_memory, value);
	if (node && *reader && (atomic_load_explicit(&node->access, memory_order_acquire) & WUMP_WRITER)) {
		/* Only the mutex stabilizes the identity of a departing writer.
		 * Drop the announcement before blocking and look up the node anew. */
		wump_registry_leave(aTHX_ *reader);
		wump_registry_read_lock(aTHX);
		*reader = NULL;
		node = wump_memory_find(aTHX->Iwump_memory, value);
	}
	return node;
}

int Perl_wump_memory_shared(pTHX_ const SV *value) {
	struct wump_memory *memory = aTHX->Iwump_memory;
	if (!memory || wump_memory_untracked(memory, value)) return -1;
	struct wump_numeric_reader *reader = wump_registry_enter(aTHX);
	int state = wump_shared_state(memory, value);
	wump_registry_leave(aTHX_ reader);
	return state;
}

/* A writer can keep its logical claim after releasing the mutex. Its
 * identity is only stable while holding that mutex. Retry there on conflict
 * so recursive calls by the writer itself retain their normal semantics. */
static bool wump_callee_busy(pTHX_ const SV *value, bool locked) {
	struct wump_memory *memory = aTHX->Iwump_memory;
	if (wump_memory_untracked(memory, value)) return FALSE;
	wump_shared *node = wump_memory_find(memory, value);
	return node && (atomic_load_explicit(&node->access, memory_order_acquire) & WUMP_WRITER)
		&& (!locked || node->writer != wump_memory_actor(aTHX));
}

CV *Perl_wump_callee_snapshot(pTHX_ SV *value, U32 *value_flags, U32 *callee_flags) {
	struct wump_numeric_reader *candidate;
	struct wump_numeric_reader *reader = wump_short_read_enter(aTHX_ &candidate);
	for (;;) {
		if (!wump_callee_busy(aTHX_ value, !reader)) {
			U32 flags = SvFLAGS(value);
			SV *target = (flags & (SVf_ROK|SVs_GMG)) == SVf_ROK ? SvRV(value) : value;
			if (target == value || !wump_callee_busy(aTHX_ target, !reader)) {
				*value_flags = flags;
				*callee_flags = target == value ? flags : SvFLAGS(target);
				if (!reader && candidate) wump_short_read_warm(aTHX_ candidate);
				wump_short_read_leave(aTHX_ reader);
				return MUTABLE_CV(target);
			}
		}
		wump_short_read_leave(aTHX_ reader);
		if (!reader) croak("Wump: call overlaps mutation of a shared value");
		Perl_wump_memory_lock(aTHX);
		reader = candidate = NULL;
	}
}

#if defined(PERL_PRESERVE_IVUV) && !defined(PERL_RC_STACK)
static bool wump_numeric_source(pTHX_ SV *value) {
	wump_shared *node = wump_memory_untracked(aTHX->Iwump_memory, value)
		? NULL : wump_memory_find(aTHX->Iwump_memory, value);
	/* Writers keep their logical claim while outside the mutex. Check it
	 * before looking at the flags or the body they might be changing. */
	if (node && ((atomic_load_explicit(&node->access, memory_order_acquire) & WUMP_WRITER)
		|| node->state == 1)) return FALSE;
	if ((SvFLAGS(value) & (SVf_IOK | SVf_IVisUV | SVf_ROK | SVs_OBJECT | SVs_GMG)) != SVf_IOK
		|| SvVALID(value) || SvTYPE(value) > SVt_PVMG
		|| SvTYPE(value) == SVt_INVLIST) return FALSE;
	if (SvTYPE(value) == SVt_PVMG) {
		for (MAGIC *mg = SvMAGIC(value); mg; mg = mg->mg_moremagic)
			if (!Perl_wump_publish_magic(mg)) return FALSE;
	}
	return TRUE;
}

/* Called only with the numeric announcement or metadata lock held. Check
 * every opcode separately, even if it aliases the preceding result. */
__attribute__((always_inline)) static inline bool wump_numeric_eligible(pTHX_ OPCODE operation, SV *target, SV **stack, SV *previous) {
	wump_shared *node = wump_memory_untracked(aTHX->Iwump_memory, target)
		? NULL : wump_memory_find(aTHX->Iwump_memory, target);
	/* These private layouts already have IV storage and need no allocation,
	 * magic or COW handling. Cloned pads commonly retain a PVNV body even
	 * when their current value is an integer. Reject offset PVs as well.
	 * Published targets retain the general mutation and unwind protocol. */
	if (node && (node->state || atomic_load_explicit(&node->access, memory_order_acquire)))
		return FALSE;
	svtype kind = SvTYPE(target);
	if ((kind != SVt_IV && kind != SVt_PVIV && kind != SVt_PVNV) || SvOBJECT(target)
		|| (SvFLAGS(target) & (SVf_THINKFIRST | SVf_IVisUV | SVf_OOK))) return FALSE;
	SV *left = stack[-1], *right = stack[0];
	/* The last result is still a private signed IV under this gate. */
	if (!left || !right) return FALSE;
	if (left != previous) {
		/* A stacked target has passed the registry and layout checks.
		 * Check its cached integer and get-magic flags as a source. */
		if (left == target) {
			if (!SvIOK(left) || SvGMAGICAL(left)) return FALSE;
		} else if (!wump_numeric_source(aTHX_ left)) return FALSE;
	}
	if (right != previous && !wump_numeric_source(aTHX_ right)) return FALSE;
	IV lhs = SvIVX(left), rhs = SvIVX(right);
	if (lhs < 0 || rhs < 0) return FALSE;
	if (operation == OP_ADD) {
		if (lhs > IV_MAX / 2 || rhs > IV_MAX / 2) return FALSE;
	} else if (!rhs) return FALSE;
	return TRUE;
}
#endif

__attribute__((always_inline)) static inline bool wump_numeric_enter(pTHX_ struct wump_perl_task *task, struct wump_execution *execution, SV *target) {
#if defined(PERL_PRESERVE_IVUV) && !defined(PERL_RC_STACK)
	if (!target || !aTHX->Iwump_memory) return FALSE;
	if (!execution->Icurstackinfo
		|| (task->main ? aTHX->Iphase : task->Iphase) == PERL_PHASE_DESTRUCT || TAINT_get
		|| (PL_signals & PERL_SIGNALS_UNSAFE_FLAG)) return FALSE;
	OP *op = execution->Iop;
	if (!op || (op->op_type != OP_ADD && op->op_type != OP_MODULO)) return FALSE;
	const OPCODE operation = op->op_type;
	struct wump_numeric_reader *candidate;
	struct wump_numeric_reader *reader = wump_short_read_enter(aTHX_ &candidate);
	if (!wump_numeric_eligible(aTHX_ operation, target, execution->Istack_sp, NULL)) goto fallback;
	if (!reader && candidate) wump_short_read_warm(aTHX_ candidate);
	/* These exact native branches only read cached IVs and store an IV,
	 * invalidating the old private numeric/string caches just as sv_setiv.
	 * They cannot allocate, throw, run get/set magic or decrement stack
	 * references (RC_STACK is excluded). No callback or safepoint occurs
	 * before leave. The executor announcement excludes metadata writers,
	 * publication and reclamation, without serializing other numeric readers.
	 * Native root/recursive metadata paths retain the original mutex. */
	assert(!task->numeric_active);
	task->numeric_active = reader;
	task->critical++;
	return TRUE;
fallback:
	if (candidate) candidate->warm = FALSE;
	wump_short_read_leave(aTHX_ reader);
#else
	PERL_UNUSED_ARG(target);
	PERL_UNUSED_ARG(task);
	PERL_UNUSED_ARG(execution);
#endif
	return FALSE;
}

bool Perl_wump_numeric_enter(pTHX_ SV *target) {
	struct wump_perl_task *task = PL_wump_task;
	return task && wump_numeric_enter(aTHX_ task, S_wump_execution(aTHX_ task), target);
}

static inline void wump_numeric_leave(pTHX_ struct wump_perl_task *task) {
	assert(task && task->critical);
	struct wump_numeric_reader *reader = task->numeric_active;
	task->numeric_active = NULL;
	task->critical--;
	wump_short_read_leave(aTHX_ reader);
}

void Perl_wump_numeric_leave(pTHX) {
	wump_numeric_leave(aTHX_ PL_wump_task);
}

#if defined(PERL_PRESERVE_IVUV) && !defined(PERL_RC_STACK) && !defined(USE_DTRACE) \
	&& !defined(DEBUGGING) && !defined(STRESS_REALLOC)
#define WUMP_NUMERIC_CHAIN
/* Leave the larger multideref checks off the integer-only path. */
__attribute__((noinline)) static SV *wump_numeric_array(pTHX_ struct wump_execution *execution, OP *op) {
	UNOP_AUX_item *items = cUNOP_AUXx(op)->op_aux;
	SV *slot = S_wump_array_slot(aTHX_ op, items, execution->Icurpad);
	if (slot) execution->Imultideref_pc = items;
	return slot;
}
#endif

/* Only the active dispatcher may share admission across opcodes.
 * Charge each extra op against the current checkpoint budget. Leave
 * one tick for the dispatcher to account for the first op. No stack
 * extension, callbacks, dynamic ppaddr or scheduling while admitted. */
bool Perl_wump_numeric_run(pTHX_ struct wump_perl_task *task, struct wump_execution *execution,
	SV *target, unsigned *ticks) {
	if (!wump_numeric_enter(aTHX_ task, execution, target)) return FALSE;
	OP *op = execution->Iop;
	SV **sp = execution->Istack_sp;
	/* Read both inputs before writing a potentially aliased result. */
	IV lhs = SvIVX(sp[-1]), rhs = SvIVX(sp[0]);
	IV result = op->op_type == OP_ADD ? lhs + rhs : lhs % rhs;
	(void)SvIOK_only(target);
	SvIV_set(target, result);
	*--sp = target;
	op = op->op_next;
#ifdef WUMP_NUMERIC_CHAIN
	SV *previous = target;
	unsigned budget = *ticks - 1;
	if (budget > 12) budget = 12;
	unsigned count = 0;
	for (; op && count < budget; count++, op = op->op_next) {
		if (op->op_type == OP_CONST && op->op_ppaddr == Perl_pp_const) {
			if (sp >= execution->Istack_max) break;
			*++sp = cSVOPx_sv(op);
		} else if (op->op_type == OP_PADSV && op->op_ppaddr == Perl_pp_padsv
			&& !(op->op_flags & OPf_MOD)) {
			if (sp >= execution->Istack_max) break;
			*++sp = execution->Icurpad[op->op_targ];
		} else if (op->op_type == OP_MULTIDEREF && op->op_ppaddr == Perl_pp_multideref) {
			if (sp >= execution->Istack_max) break;
			SV *slot = wump_numeric_array(aTHX_ execution, op);
			if (!slot) break;
			*++sp = slot;
		} else if ((op->op_type == OP_ADD && op->op_ppaddr == Perl_pp_add)
			|| (op->op_type == OP_MODULO && op->op_ppaddr == Perl_pp_modulo)) {
			target = (op->op_flags & OPf_STACKED) ? sp[-1] : execution->Icurpad[op->op_targ];
			if (!target || !wump_numeric_eligible(aTHX_ op->op_type, target, sp, previous)) break;
			lhs = SvIVX(sp[-1]);
			rhs = SvIVX(sp[0]);
			result = op->op_type == OP_ADD ? lhs + rhs : lhs % rhs;
			(void)SvIOK_only(target);
			SvIV_set(target, result);
			*--sp = previous = target;
		} else break;
	}
	*ticks -= count;
#else
	PERL_UNUSED_ARG(ticks);
#endif
	execution->Istack_sp = sp;
	execution->Iop = op;
	wump_numeric_leave(aTHX_ task);
	return TRUE;
}

void Perl_wump_memory_check(pTHX_ const SV *value) {
	if (!aTHX->Iwump_memory) return;
	if (wump_memory_untracked(aTHX->Iwump_memory, value)) return;
	wump_registry_read_lock(aTHX);
	wump_shared *node = wump_memory_find(aTHX->Iwump_memory, value);
	bool busy = node && (atomic_load_explicit(&node->access, memory_order_acquire) & WUMP_WRITER)
		&& node->writer != wump_memory_actor(aTHX);
	wump_registry_read_unlock(aTHX);
	if (busy) croak("Wump: publication overlaps mutation of a shared value");
}

/* Core scalar access obtains classification and its reader claim together.
 * The registry is authoritative for published scalar cells; implicit shared
 * stashes, GVs, immortals and inversion lists are not snapshot candidates.
 * Do not inspect a scalar head before excluding a foreign logical writer. */
static bool wump_read_try_begin(pTHX_ const SV *value, struct wump_shared **claim, bool *shared) {
	*claim = NULL;
	if (shared) *shared = FALSE;
	if (!value || !aTHX->Iwump_memory || PL_phase == PERL_PHASE_DESTRUCT) return TRUE;
	struct wump_perl_task *task = PL_wump_task;
	if (!task && !shared) return TRUE;
	if (wump_memory_untracked(aTHX->Iwump_memory, value)) return TRUE;
	struct wump_numeric_reader *reader;
	wump_shared *node = wump_registry_lookup(aTHX_ value, &reader);
	bool allowed = TRUE;
	if (node && node->state == 2) {
		if (task && (atomic_load_explicit(&node->access, memory_order_acquire) & WUMP_WRITER)) {
			assert(!reader);
			allowed = node->writer == (const void *)task;
		} else {
			/* A new writer must drain this announcement or acquire the
			 * mutex before checking access. Transfer protection to the
			 * logical claim before leaving the short read. */
			if (task) {
				atomic_fetch_add_explicit(&node->access, 1, memory_order_acquire);
				*claim = node;
			}
			if (shared) *shared = TRUE;
		}
	}
	wump_registry_leave(aTHX_ reader);
	return allowed;
}

bool Perl_wump_read_try_begin(pTHX_ const SV *value, struct wump_shared **claim) {
	return wump_read_try_begin(aTHX_ value, claim, NULL);
}

bool Perl_wump_scalar_read_begin(pTHX_ const SV *value, struct wump_shared **claim) {
	bool shared;
	if (!wump_read_try_begin(aTHX_ value, claim, &shared))
		croak("Wump: read overlaps mutation of a shared value");
	return shared;
}

struct wump_shared *Perl_wump_read_begin(pTHX_ const SV *value) {
	struct wump_shared *claim;
	if (!Perl_wump_read_try_begin(aTHX_ value, &claim))
		croak("Wump: read overlaps mutation of a shared value");
	return claim;
}

void Perl_wump_read_end(pTHX_ struct wump_shared *claim) {
	if (!claim) return;
	/* The caller keeps the head live for this claim. The release is
	 * the last access to its node, including on the last reader. */
	PERL_UNUSED_CONTEXT;
	unsigned before = atomic_fetch_sub_explicit(&claim->access, 1, memory_order_release);
	assert(before && !(before & WUMP_WRITER));
	PERL_UNUSED_VAR(before);
}

void Perl_wump_memory_forget(pTHX_ SV *value) {
	struct wump_memory *memory = aTHX->Iwump_memory;
	if (!memory) return;
	if (wump_memory_untracked(memory, value)) return;
	Perl_wump_memory_lock(aTHX);
	wump_shared **link = &memory->buckets[wump_memory_bucket(value)];
	while (*link && (*link)->value != value) link = &(*link)->next;
	if (*link) {
		wump_shared *node = *link;
		assert(!node->borrows && !atomic_load_explicit(&node->access, memory_order_relaxed));
		*link = node->next;
		wump_memory_filter_remove(memory, value);
		memory->nodes--;
		free(node);
	}
	Perl_wump_memory_unlock(aTHX);
}

static void wump_memory_requeue(pTHX_ void *arg) {
	struct wump_retired **remaining = arg;
	if (!*remaining) return;
	Perl_wump_memory_lock(aTHX);
	while (*remaining) {
		struct wump_retired *record = *remaining;
		*remaining = record->next;
		record->next = aTHX->Iwump_memory->retired;
		aTHX->Iwump_memory->retired = record;
		atomic_fetch_add_explicit(&aTHX->Iwump_memory->pending, 1, memory_order_release);
	}
	Perl_wump_memory_unlock(aTHX);
}

static void wump_memory_drain(pTHX_ struct wump_retired *retired) {
	if (!retired) return;
	ENTER;
	SAVEDESTRUCTOR_X(wump_memory_requeue, &retired);
	while (retired) {
		struct wump_retired *record = retired;
		SV *value = record->value;
		retired = record->next;
		free(record);
		/* Destructors and key releases run with no metadata mutex held. */
		SvREFCNT_dec(value);
	}
	LEAVE;
}

void Perl_wump_memory_collect(pTHX) {
	struct wump_memory *memory = aTHX->Iwump_memory;
	if (!memory) return;
	/* An empty queue needs no registry probe. Enqueue, requeue and detach
	 * publish the count under the mutex; only this no-work observation is
	 * lock-free. A last pin's release probes after registry admission
	 * ends, so it observes earlier enqueues. A later retirement sees zero pins and
	 * drains directly, or leaves work for a later pin's collector. */
	if (!atomic_load_explicit(&memory->pending, memory_order_acquire)) return;
	/* Most temporary pins retire no storage. A registry-only observation
	 * can finish that no-op without stopping independent numeric work.
	 * Recheck under writer exclusion before actually removing any owners. */
	wump_registry_read_lock(aTHX);
	bool ready = !memory->pins && memory->retired;
	wump_registry_read_unlock(aTHX);
	if (!ready) return;
	Perl_wump_memory_lock(aTHX);
	struct wump_retired *retired = NULL;
	if (!memory->pins) {
		retired = memory->retired;
		memory->retired = NULL;
		atomic_store_explicit(&memory->pending, 0, memory_order_release);
	}
	Perl_wump_memory_unlock(aTHX);
	wump_memory_drain(aTHX_ retired);
}

struct wump_retired *Perl_wump_retire_prepare(pTHX_ SV *value) {
	struct wump_retired *retired = malloc(sizeof(*retired));
	if (!retired) croak("Wump: cannot allocate retirement record");
	retired->value = SvREFCNT_inc(value);
	retired->next = NULL;
	return retired;
}

void Perl_wump_retire_commit(pTHX_ struct wump_retired *retired) {
	struct wump_memory *memory = aTHX->Iwump_memory;
	Perl_wump_memory_lock(aTHX);
	bool defer = memory->pins != 0;
	if (defer) {
		retired->next = memory->retired;
		memory->retired = retired;
		atomic_fetch_add_explicit(&memory->pending, 1, memory_order_release);
	}
	Perl_wump_memory_unlock(aTHX);
	if (!defer) wump_memory_drain(aTHX_ retired);
}

void Perl_wump_memory_stats(pTHX_ size_t *pins, size_t *retired, size_t *nodes) {
	wump_registry_read_lock(aTHX);
	*pins = aTHX->Iwump_memory->pins;
	*retired = atomic_load_explicit(&aTHX->Iwump_memory->pending, memory_order_relaxed);
	*nodes = aTHX->Iwump_memory->nodes;
	wump_registry_read_unlock(aTHX);
}

void Perl_wump_memory_destroy(pTHX) {
	struct wump_memory *memory = aTHX->Iwump_memory;
	if (!memory) return;
	Perl_wump_memory_collect(aTHX);
	assert(!memory->pins && !memory->retired);
	assert(!memory->numeric_readers && !memory->write_depth);
	while (memory->parallel_xs) {
		wump_parallel_xs *slot = memory->parallel_xs;
		memory->parallel_xs = slot->next;
		Safefree(slot);
	}
	for (size_t i = 0; i < WUMP_MEMORY_BUCKETS; i++) {
		wump_shared *node = memory->buckets[i];
		while (node) {
			wump_shared *next = node->next;
			assert(!node->borrows && !atomic_load_explicit(&node->access, memory_order_relaxed));
			free(node);
			node = next;
		}
	}
	aTHX->Iwump_memory = NULL;
	if (pthread_mutex_destroy(&memory->mutex)) abort();
	free(memory);
}

void Perl_wump_memory_clone_check(pTHX) {
	if (!aTHX->Iwump_memory) return;
	Perl_wump_memory_lock(aTHX);
	bool busy = aTHX->Iwump_memory->pins != 0;
	for (size_t i = 0; !busy && i < WUMP_MEMORY_BUCKETS; i++)
		for (wump_shared *node = aTHX->Iwump_memory->buckets[i]; node; node = node->next)
			if (atomic_load_explicit(&node->access, memory_order_acquire)) { busy = TRUE; break; }
	Perl_wump_memory_unlock(aTHX);
	if (busy) croak("Wump: cannot clone an interpreter with active borrows or mutations");
}

static void wump_mutation_release(pTHX_ struct wump_mutation *guard) {
	if (!guard || !guard->active) return;
	guard->active = FALSE;
	if (!guard->node) {
		if (PL_wump_task) {
			assert(PL_wump_task->critical);
			PL_wump_task->critical--;
		}
		Perl_wump_memory_unlock(aTHX);
		return;
	}
	/* Scalar/storage updates have already finished. Publishing access=0
	 * with release ordering makes them visible to future numeric readers;
	 * those which saw the writer bit never inspected its scalar fields.
	 * The registry mutex serializes claim bookkeeping with other claims.
	 * New writers still close/drain the numeric gate before admission. */
	wump_registry_read_lock(aTHX);
	wump_shared *node = guard->node;
	assert(node->writer == guard->actor && node->depth);
	if (!--node->depth) {
		node->writer = NULL;
		node->guard = NULL;
		atomic_store_explicit(&node->access, 0, memory_order_release);
	}
	wump_registry_read_unlock(aTHX);
	SvREFCNT_dec(guard->retained);
	SvREFCNT_dec(guard->value);
}

static void wump_mutation_unwind(pTHX_ void *arg) {
	struct wump_mutation *guard = arg;
	wump_mutation_release(aTHX_ guard);
	free(guard);
}

struct wump_mutation *Perl_wump_metadata_begin(pTHX) {
	if (!aTHX->Iwump_memory || !PL_curstackinfo || PL_phase == PERL_PHASE_DESTRUCT) return NULL;
	SSCHECK(3);
	struct wump_mutation *guard = calloc(1, sizeof(*guard));
	if (!guard) croak("Wump: cannot allocate metadata guard");
	guard->mark = PL_savestack_ix;
	SAVEDESTRUCTOR_X(wump_mutation_unwind, guard);
	guard->top = PL_savestack_ix;
	Perl_wump_memory_lock(aTHX);
	guard->active = TRUE;
	if (PL_wump_task) PL_wump_task->critical++;
	return guard;
}

static void wump_schedule_check(pTHX) {
	struct wump_perl_task *task = PL_wump_task;
	if (task && (task->critical || Perl_wump_publish_active(aTHX)))
		croak("Wump: scheduling inside a native metadata operation is not supported");
}

static struct wump_mutation *wump_mutation_begin(pTHX_ SV *value, bool *busy) {
	if (busy) *busy = FALSE;
	if (!value || !PL_wump_task || !aTHX->Iwump_memory || PL_phase == PERL_PHASE_DESTRUCT) return NULL;
	if (wump_memory_untracked(aTHX->Iwump_memory, value)) return NULL;
	/* Interning grows strtab under its own mutex. It is not a user graph;
	 * do not introduce the reverse keys-mutex -> metadata-mutex order. */
	if (value == (SV *)PL_strtab) return NULL;
	if (Perl_wump_overlay_active(aTHX_ value)) return NULL;
	wump_registry_read_lock(aTHX);
	wump_shared *node = wump_memory_find(aTHX->Iwump_memory, value);
	bool shared = node && node->state == 2;
	wump_registry_read_unlock(aTHX);
	if (!shared || !SvREFCNT(value)) return NULL;
	/* Reserve save-stack capacity before taking the claim, so an allocation
	 * exception cannot strand a writer without its unwind callback. */
	SSCHECK(3);
	struct wump_mutation *guard = malloc(sizeof(*guard));
	if (!guard) croak("Wump: cannot allocate mutation guard");
	const void *actor = wump_memory_actor(aTHX);
	Perl_wump_memory_lock(aTHX);
	unsigned access = atomic_load_explicit(&node->access, memory_order_acquire);
	if (access && (!(access & WUMP_WRITER) || node->writer != actor)) {
		Perl_wump_memory_unlock(aTHX);
		free(guard);
		if (busy) { *busy = TRUE; return NULL; }
		croak("Wump: concurrent mutation of a shared value");
	}
	bool detach = !access && node->current_borrows;
	atomic_store_explicit(&node->access, WUMP_WRITER, memory_order_release);
	node->writer = actor;
	node->depth++;
	guard->node = node;
	guard->retained = NULL;
	guard->actor = actor;
	guard->value = SvREFCNT_inc(value);
	guard->active = TRUE;
	if (!access) node->guard = guard;
	Perl_wump_memory_unlock(aTHX);
	guard->mark = PL_savestack_ix;
	SAVEDESTRUCTOR_X(wump_mutation_unwind, guard);
	guard->top = PL_savestack_ix;
	if (detach && !SvREADONLY(value)) {
		if (SvTYPE(value) == SVt_PVAV) Perl_wump_av_detach(aTHX_ (AV *)value);
		else if (SvTYPE(value) == SVt_PVHV) Perl_wump_hv_detach(aTHX_ (HV *)value);
		else Perl_wump_sv_detach(aTHX_ value);
	}
	return guard;
}

struct wump_mutation *Perl_wump_mutation_begin(pTHX_ SV *value) {
	return wump_mutation_begin(aTHX_ value, NULL);
}

struct wump_mutation *Perl_wump_mutation_try_begin(pTHX_ SV *value, bool *busy) {
	assert(busy);
	return wump_mutation_begin(aTHX_ value, busy);
}

void Perl_wump_mutation_keep(pTHX_ SV *value, SV *retained) {
	/* The outer guard is the first SAVEDESTRUCTOR record for this mutation.
	 * Keep the source argument's old storage alive until the C API returns,
	 * even if the last long-lived borrower leaves during preparation. */
	Perl_wump_memory_lock(aTHX);
	wump_shared *node = wump_memory_find(aTHX->Iwump_memory, value);
	assert(node && node->writer == wump_memory_actor(aTHX) && node->depth);
	struct wump_mutation *guard = node->guard;
	assert(guard && !guard->retained);
	guard->retained = SvREFCNT_inc(retained);
	Perl_wump_memory_unlock(aTHX);
}

void Perl_wump_storage_changed(pTHX_ SV *value) {
	Perl_wump_memory_lock(aTHX);
	wump_shared *node = wump_memory_find(aTHX->Iwump_memory, value);
	assert(node && node->writer == wump_memory_actor(aTHX));
	node->generation++;
	node->current_borrows = 0;
	Perl_wump_memory_unlock(aTHX);
}

void Perl_wump_mutation_end(pTHX_ struct wump_mutation *guard) {
	if (!guard) return;
	I32 mark = guard->mark, top = guard->top;
	wump_mutation_release(aTHX_ guard);
	/* Preserve saves deliberately left for the caller by the core API. An
	 * inactive guard underneath them is freed on ordinary scope unwind. */
	if (PL_savestack_ix == top) LEAVE_SCOPE(mark);
}

const char *Perl_wump_mutation_pointer(pTHX_ struct wump_mutation *guard, const char *pointer) {
	if (!guard) return pointer;
	SV *old = guard->node->guard->retained;
	if (!old || SvTYPE(old) != SVt_PVMG || !SvPVX_const(old)) return pointer;
	UV offset = PTR2UV(pointer) - PTR2UV(SvPVX_const(old));
	return offset <= SvCUR(old) ? SvPVX_const(guard->value) + offset : pointer;
}

static SV *wump_borrow_release(pTHX_ wump_borrow *borrow) {
	if (!borrow) return NULL;
	if (borrow->active) {
		borrow->active = FALSE;
		/* Generation changes and retirement drain admitted readers.
		 * The counters are atomic because pins on the same generation
		 * can now arrive and depart concurrently. */
		struct wump_numeric_reader *reader = wump_registry_enter(aTHX);
		wump_shared *node = borrow->node;
		if (borrow->reading) Perl_wump_read_end(aTHX_ node);
		assert(node->borrows && aTHX->Iwump_memory->pins);
		atomic_fetch_sub_explicit(&node->borrows, 1, memory_order_relaxed);
		if (borrow->generation == node->generation) {
			assert(node->current_borrows);
			atomic_fetch_sub_explicit(&node->current_borrows, 1, memory_order_relaxed);
		}
		atomic_fetch_sub_explicit(&aTHX->Iwump_memory->pins, 1, memory_order_release);
		wump_registry_leave(aTHX_ reader);
		return borrow->owner;
	}
	return NULL;
}

static void wump_borrow_cancel(pTHX_ wump_borrow *borrow) {
	SV *owner = wump_borrow_release(aTHX_ borrow);
	SvREFCNT_dec(owner);
	Perl_wump_memory_collect(aTHX);
}

static int wump_borrow_free(pTHX_ SV *token, MAGIC *mg) {
	PERL_UNUSED_ARG(token);
	wump_borrow *borrow = (wump_borrow *)mg->mg_ptr;
	mg->mg_ptr = NULL;
	SV *owner = wump_borrow_release(aTHX_ borrow);
	free(borrow);
	SvREFCNT_dec(owner);
	Perl_wump_memory_collect(aTHX);
	return 0;
}

static const MGVTBL wump_borrow_vtbl = { .svt_free = wump_borrow_free };

/* Pin creation has no save-stack effects on the cached-PV path. In
 * particular, it is valid while a caller assembles a localization record. */
static wump_borrow *wump_borrow_new(pTHX) {
	SV *token = sv_2mortal(newSV_type(SVt_PVMG));
	MAGIC *mg = sv_magicext(token, NULL, PERL_MAGIC_ext, &wump_borrow_vtbl, NULL, 0);
	wump_borrow *borrow = calloc(1, sizeof(*borrow));
	if (!borrow) croak("Wump: cannot allocate lifetime pin");
	mg->mg_ptr = (char *)borrow;
	mg->mg_len = -1;
	return borrow;
}

static wump_borrow *wump_borrow_start(pTHX_ SV *value) {
	if (!value || !aTHX->Iwump_memory || !PL_curstackinfo || PL_phase == PERL_PHASE_DESTRUCT)
		return NULL;
	if (Perl_wump_memory_shared(aTHX_ value) != 1) return NULL;
	/* Construct the unwind token outside admission. Re-select the
	 * executor and recheck membership before retaining the owner. */
	wump_borrow *borrow = wump_borrow_new(aTHX);
	struct wump_numeric_reader *reader;
	wump_shared *node = wump_registry_lookup(aTHX_ value, &reader);
	if (!node || node->state != 2) {
		wump_registry_leave(aTHX_ reader);
		return NULL;
	}
	unsigned access = atomic_load_explicit(&node->access, memory_order_acquire);
	if (access & WUMP_WRITER) {
		assert(!reader);
		if (node->writer != wump_memory_actor(aTHX)) {
			wump_registry_leave(aTHX_ reader);
			croak("Wump: read overlaps mutation of a shared value");
		}
	} else {
		atomic_fetch_add_explicit(&node->access, 1, memory_order_acquire);
		borrow->reading = TRUE;
	}
	borrow->node = node;
	borrow->owner = SvREFCNT_inc(value);
	borrow->generation = node->generation;
	borrow->active = TRUE;
	atomic_fetch_add_explicit(&node->borrows, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&node->current_borrows, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&aTHX->Iwump_memory->pins, 1, memory_order_release);
	wump_registry_leave(aTHX_ reader);
	return borrow;
}

static void wump_borrow_read_end(pTHX_ wump_borrow *borrow) {
	if (!borrow || !borrow->reading) return;
	Perl_wump_read_end(aTHX_ borrow->node);
	borrow->reading = FALSE;
}

struct wump_borrow *Perl_wump_capture_begin(pTHX_ const SV *value) {
	return PL_wump_task ? wump_borrow_start(aTHX_ (SV *)value) : NULL;
}

void Perl_wump_capture_end(pTHX_ struct wump_borrow *capture) {
	SV *owner = wump_borrow_release(aTHX_ capture);
	SvREFCNT_dec(owner);
	/* The now-inactive mortal token collects later. Do not run destructors
	 * or add save entries while a core caller assembles a localization record. */
}

SV *Perl_wump_xs_scalar(pTHX_ SV *value, const char *operation) {
	struct wump_borrow *capture = Perl_wump_capture_begin(aTHX_ value);
	bool plain = SvTYPE(value) <= SVt_PVMG && SvTYPE(value) != SVt_INVLIST
		&& !SvROK(value) && !SvOBJECT(value) && !SvVALID(value);
	if (plain && SvTYPE(value) == SVt_PVMG) {
		for (MAGIC *magic = SvMAGIC(value); magic; magic = magic->mg_moremagic)
			if (!Perl_wump_publish_magic(magic)) { plain = FALSE; break; }
	}
	if (!plain) {
		Perl_wump_capture_end(aTHX_ capture);
		croak("Wump: %s requires a plain scalar", operation);
	}
	/* Copy bytes and caches without COW writes to the source. Native byte
	 * conversion can now downgrade, coerce or throw on this private head. */
	SV *copy = sv_2mortal(newSV_type(SVt_PVNV));
	U32 flags = SvFLAGS(value);
	if (SvPOKp(value))
		sv_setpvn(copy, SvPVX_const(value) ? SvPVX_const(value) : "", SvCUR(value));
	if (SvIOKp(value)) {
		if (SvIsUV(value)) SvUV_set(copy, SvUVX(value));
		else SvIV_set(copy, SvIVX(value));
	}
	if (SvNOKp(value)) SvNV_set(copy, SvNVX(value));
	const U32 cache = SVf_IOK | SVp_IOK | SVf_NOK | SVp_NOK
		| SVf_POK | SVp_POK | SVf_IVisUV | SVf_UTF8;
	SvFLAGS(copy) = (SvFLAGS(copy) & ~cache) | (flags & cache);
	Perl_wump_capture_end(aTHX_ capture);
	return copy;
}

static bool wump_borrow_plain(pTHX_ const SV *value) {
	if (SvTYPE(value) != SVt_PVMG || SvROK(value) || SvOBJECT(value) || SvVALID(value)) return FALSE;
	for (MAGIC *mg = SvMAGIC(value); mg; mg = mg->mg_moremagic)
		if (!Perl_wump_publish_magic(mg)) return FALSE;
	return TRUE;
}

char *Perl_wump_pv(pTHX_ SV *value, STRLEN *length, U32 flags) {
	return Perl_wump_pv_encoded(aTHX_ value, length, flags, 0, FALSE);
}

char *Perl_wump_pv_encoded(pTHX_ SV *value, STRLEN *length, U32 flags, int encoding, bool or_null) {
	char *(*convert)(pTHX_ SV *, STRLEN *const, const U32) = encoding == 1
		? Perl_sv_2pvbyte_flags : encoding == 2 ? Perl_sv_2pvutf8_flags : Perl_sv_2pv_flags;
	PL_SvPVtype type = encoding == 1 ? SvPVbyte_type_ : encoding == 2 ? SvPVutf8_type_ : SvPVnormal_type_;
	/* Ordinary interpreter execution has no migrating C frame to protect.
	 * Preserve its upstream cached-PV fast path, including build tools. */
	if (!PL_wump_task)
		return Perl_SvPV_helper(aTHX_ value, length, flags, type,
			convert, or_null, flags & (SV_CONST_RETURN | SV_MUTABLE_RETURN));
	if (flags & SV_MUTABLE_RETURN) return convert(aTHX_ value, length, flags);
	wump_borrow *borrow = wump_borrow_start(aTHX_ value);
	if (!borrow) return Perl_SvPV_helper(aTHX_ value, length, flags, type,
		convert, or_null, flags & SV_CONST_RETURN);
	if (!wump_borrow_plain(aTHX_ value)) {
		wump_borrow_cancel(aTHX_ borrow);
		return Perl_SvPV_helper(aTHX_ value, length, flags, type, convert, or_null, flags & SV_CONST_RETURN);
	}
	if (or_null && !SvOK(value)) {
		if (length) *length = 0;
		wump_borrow_read_end(aTHX_ borrow);
		return NULL;
	}
	bool compatible = !encoding || (SvPOK(value) && (encoding == 2) == !!SvUTF8(value));
	if (SvPOKp(value) && compatible && borrow->reading) {
		char *result = (char *)SvPVX_const(value);
		if (length) *length = SvCUR(value);
		wump_borrow_read_end(aTHX_ borrow);
		return result;
	}
	SV *copy = sv_2mortal(Perl_wump_scalar_snapshot(aTHX_ value));
	wump_borrow_read_end(aTHX_ borrow);
	return Perl_wump_read_snapshot_pv(aTHX_ value, copy, length, flags, encoding);
}

/* A raw slot/HE cannot escape the container's read claim. Retain the actual
 * element head in a private mortal RV before releasing that claim. Making the
 * shared head itself mortal (or newRV_noinc) would change its TEMP flag. */
static SV *wump_load_keep(pTHX_ SV *holder, SV *value) {
	if (!value) return &PL_sv_undef;
	SvRV_set(holder, SvREFCNT_inc(value));
	SvROK_on(holder);
	return value;
}

SV *Perl_wump_load_rv(pTHX_ SV *value, svtype type, bool *handled) {
	*handled = FALSE;
	/* A borrow requires registry membership. Reject a definite miss
	 * before allocating its mortal holder. A hit can be a collision,
	 * so keep the full membership check and exception-safe ordering. */
	if (S_wump_unregistered(aTHX_ (SV *)value)) return NULL;
	SV *holder = sv_2mortal(newSV_type(SVt_IV));
	wump_borrow *source = wump_borrow_start(aTHX_ value);
	if (!source) return NULL;
	bool plain = SvTYPE(value) <= SVt_PVMG && SvROK(value)
		&& !SvWEAKREF(value) && !SvOBJECT(value) && !SvVALID(value);
	if (plain && SvTYPE(value) == SVt_PVMG) {
		for (MAGIC *mg = SvMAGIC(value); mg; mg = mg->mg_moremagic)
			if (!Perl_wump_publish_magic(mg) && mg->mg_type != PERL_MAGIC_backref) plain = FALSE;
	}
	SV *result = plain ? wump_load_keep(aTHX_ holder, SvRV(value)) : NULL;
	/* Keep the referent independently of its source before releasing the
	 * source claim. Neither claim spans index/key evaluation or Perl magic. */
	wump_borrow_cancel(aTHX_ source);
	if (!result) return NULL;
	wump_borrow *target = wump_borrow_start(aTHX_ result);
	/* SVt_PV denotes rv2sv's scalar family, including another reference or
	 * an lvalue delegate. Keep the original head so writes and magic still
	 * operate on that alias; capturing its current contents would not do. */
	*handled = target && !SvOBJECT(result)
		&& ((type == SVt_PV && SvTYPE(result) < SVt_PVAV)
			|| ((type == SVt_PVAV || type == SVt_PVHV) && SvTYPE(result) == type));
	wump_borrow_cancel(aTHX_ target);
	if (!*handled) {
		/* Ineligible magic/overload/type paths must not gain a hidden strong
		 * reference which could change destructor timing or weak semantics. */
		sv_set_undef(holder);
		return NULL;
	}
	return result;
}

SV *Perl_wump_load_av(pTHX_ AV *value, SSize_t index, bool *handled) {
	*handled = FALSE;
	if (S_wump_unregistered(aTHX_ (SV *)value)) return NULL;
	SV *holder = sv_2mortal(newSV_type(SVt_IV));
	wump_borrow *borrow = wump_borrow_start(aTHX_ (SV *)value);
	if (!borrow) return NULL;
	bool plain = SvTYPE(value) == SVt_PVAV && AvREAL(value)
		&& !Perl_wump_overlay_active(aTHX_ (SV *)value);
	if (plain) {
		for (MAGIC *mg = SvMAGIC(value); mg; mg = mg->mg_moremagic) {
			if (!Perl_wump_publish_magic(mg) && !Perl_wump_element_magic(mg)
				&& mg->mg_type != PERL_MAGIC_backref) plain = FALSE;
		}
	}
	SV *result = NULL;
	if (plain) {
		if (index < 0) index += AvFILLp(value) + 1;
		result = wump_load_keep(aTHX_ holder,
			index >= 0 && index <= AvFILLp(value) ? AvARRAY(value)[index] : NULL);
		*handled = TRUE;
	}
	wump_borrow_cancel(aTHX_ borrow);
	return result;
}

/* The hash can be private while its compiled key is published. Match an
 * existing interned key under the same writer exclusion as cached IVs.
 * Only the private hash's own element escapes, just as in hv_fetch_ent.
 * Do not retain a key pointer, alter key flags, or materialize a miss. */
static SV *wump_private_hash_hit(pTHX_ HV *hv, SV *key) {
	struct wump_memory *memory = aTHX->Iwump_memory;
	if (!memory || !hv || !key || !PL_wump_task || !PL_curstackinfo
		|| PL_phase == PERL_PHASE_DESTRUCT || (PL_signals & PERL_SIGNALS_UNSAFE_FLAG)
		|| hv == PL_strtab || wump_memory_untracked(memory, key)) return NULL;

	struct wump_numeric_reader *candidate;
	struct wump_numeric_reader *reader = wump_short_read_enter(aTHX_ &candidate);
	SV *result = NULL;
	wump_shared *node = wump_memory_find(memory, key);
	if (!node || node->state != 2 || (atomic_load_explicit(&node->access, memory_order_acquire) & WUMP_WRITER)
		|| (!wump_memory_untracked(memory, (SV *)hv) && wump_memory_find(memory, (SV *)hv)))
		goto done;
	if (!wump_borrow_plain(aTHX_ key) || !SvPOK(key) || !SvIsCOW_shared_hash(key)
		|| SvTYPE(hv) != SVt_PVHV || SvMAGIC(hv) || SvREADONLY(hv) || SvOBJECT(hv)
		|| HvNAME_HEK(hv) || !HvSHAREKEYS(hv) || !HvARRAY(hv)
		|| Perl_wump_overlay_active(aTHX_ (SV *)hv)) goto done;
	const HEK *hek = SvSHARED_HEK_FROM_PV(SvPVX_const(key));
	/* Other spellings may require UTF-8 normalization or a key swap. */
	if (HEK_FLAGS(hek) || SvUTF8(key)) goto done;
	/* Keep the exclusion interval bounded even with colliding keys. */
	unsigned limit = 8;
	for (HE *entry = HvARRAY(hv)[HEK_HASH(hek) & HvMAX(hv)]; entry && limit; entry = HeNEXT(entry), limit--) {
		if (HeKEY_hek(entry) != hek) continue;
		if (HeVAL(entry) != &PL_sv_undef && HeVAL(entry) != &PL_sv_placeholder)
			result = HeVAL(entry);
		break;
	}
	if (result && !reader && candidate) wump_short_read_warm(aTHX_ candidate);
done:
	wump_short_read_leave(aTHX_ reader);
	return result;
}

SV *Perl_wump_load_hv(pTHX_ HV *value, SV *key, bool *handled) {
	SV *hit = wump_private_hash_hit(aTHX_ value, key);
	if (hit) { *handled = TRUE; return hit; }
	*handled = FALSE;
	/* Only cached ordinary string keys belong to this callback-free path.
	 * Copy under the key's claim so hash UTF-8 canonicalization cannot change
	 * shared caches. Numeric, tied and overloaded keys keep the core path. */
	wump_borrow *key_borrow = wump_borrow_start(aTHX_ key);
	bool plain = SvTYPE(key) <= SVt_PVMG && !SvROK(key) && !SvOBJECT(key)
		&& !SvVALID(key) && SvPOK(key);
	if (plain && SvTYPE(key) == SVt_PVMG) {
		for (MAGIC *mg = SvMAGIC(key); mg; mg = mg->mg_moremagic)
			if (!Perl_wump_publish_magic(mg)) plain = FALSE;
	}
	if (!plain) {
		wump_borrow_cancel(aTHX_ key_borrow);
		return NULL;
	}
	SV *copy = sv_2mortal(newSVpvn_flags(SvPVX_const(key), SvCUR(key),
		SvUTF8(key) ? SVf_UTF8 : 0));
	wump_borrow_cancel(aTHX_ key_borrow);
	SV *holder = sv_2mortal(newSV_type(SVt_IV));
	wump_borrow *borrow = wump_borrow_start(aTHX_ (SV *)value);
	if (!borrow) return NULL;
	SV *result = NULL;
	if (Perl_wump_hv_readable(aTHX_ value)) {
		/* A disallowed restricted-hash key croaks through a Perl die hook.
		 * Probe without that callback, then let the native path diagnose a
		 * miss after this claim is gone. Existing entries still get pinned. */
		bool restricted = SvREADONLY(value);
		HE *entry = (HE *)hv_common(value, NULL, SvPVX_const(copy), SvCUR(copy),
			SvUTF8(copy) ? HVhek_UTF8 : 0, restricted ? HV_FETCH_ISEXISTS : 0, NULL, 0);
		if (entry || !restricted) {
			result = wump_load_keep(aTHX_ holder, entry ? HeVAL(entry) : NULL);
			*handled = TRUE;
		}
	}
	wump_borrow_cancel(aTHX_ borrow);
	return result;
}

SV **Perl_wump_borrow_av(pTHX_ AV *value, SSize_t index) {
	wump_borrow *borrow = wump_borrow_start(aTHX_ (SV *)value);
	if (!borrow) croak("Wump: array borrowing requires a published array");
	if (!borrow->reading) croak("Wump: cannot borrow array storage inside its mutation");
	if (SvTYPE(value) != SVt_PVAV || !AvREAL(value)
		|| Perl_wump_overlay_active(aTHX_ (SV *)value)) {
		wump_borrow_read_end(aTHX_ borrow);
		croak("Wump: array borrowing requires ordinary real storage");
	}
	for (MAGIC *mg = SvMAGIC(value); mg; mg = mg->mg_moremagic) {
		if (!Perl_wump_publish_magic(mg) && !Perl_wump_element_magic(mg)) {
			wump_borrow_read_end(aTHX_ borrow);
			croak("Wump: magical array borrowing is not supported");
		}
	}
	if (index < 0) index += AvFILLp(value) + 1;
	SV **result = index >= 0 && index <= AvFILLp(value) ? &AvARRAY(value)[index] : NULL;
	wump_borrow_read_end(aTHX_ borrow);
	if (!result) wump_borrow_cancel(aTHX_ borrow);
	return result;
}

HE *Perl_wump_borrow_hv(pTHX_ HV *value, const char *key, STRLEN length, U32 hash) {
	wump_borrow *borrow = wump_borrow_start(aTHX_ (SV *)value);
	if (!borrow) croak("Wump: hash borrowing requires a published hash");
	if (!borrow->reading) croak("Wump: cannot borrow hash storage inside its mutation");
	if (!Perl_wump_hv_readable(aTHX_ value)) {
		wump_borrow_read_end(aTHX_ borrow);
		croak("Wump: magical hash borrowing is not supported");
	}
	HE *result = (HE *)hv_common(value, NULL, key, length, 0, 0, NULL, hash);
	wump_borrow_read_end(aTHX_ borrow);
	if (!result) wump_borrow_cancel(aTHX_ borrow);
	return result;
}
