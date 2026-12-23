#define PERL_NO_GET_CONTEXT
#include "EXTERN.h"
#include "perl.h"
#include <pthread.h>
#include <stdatomic.h>
#include <sched.h>
#include <errno.h>
#include <stdio.h>
#include <time.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); abort(); } } while (0)
static _Thread_local unsigned locks;
static _Thread_local unsigned admissions, hooks;
static _Thread_local OP *checkpoint;
extern void __real_Perl_wump_checkpoint(pTHX);
void __wrap_Perl_wump_checkpoint(pTHX) {
	if (checkpoint) {
		CHECK(!PL_wump_task->critical && PL_op == checkpoint);
		checkpoint = NULL;
	}
	__real_Perl_wump_checkpoint(aTHX);
}
/* Count both the active dispatch entry and the single-op entry used
 * when the replacement hook calls the public Perl opcode directly. */
extern bool __real_Perl_wump_numeric_run(pTHX_ struct wump_perl_task *, struct wump_execution *, SV *, unsigned *);
bool __wrap_Perl_wump_numeric_run(pTHX_ struct wump_perl_task *task, struct wump_execution *execution,
	SV *target, unsigned *ticks) {
	admissions++;
	return __real_Perl_wump_numeric_run(aTHX_ task, execution, target, ticks);
}
extern bool __real_Perl_wump_numeric_enter(pTHX_ SV *);
bool __wrap_Perl_wump_numeric_enter(pTHX_ SV *target) {
	admissions++;
	return __real_Perl_wump_numeric_enter(aTHX_ target);
}
static _Thread_local bool fail_registration, writer_thread;
static _Atomic unsigned writer_locked;
extern int __real_pthread_mutex_lock(pthread_mutex_t *);
int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex) {
	locks++;
	int result = __real_pthread_mutex_lock(mutex);
	if (writer_thread && !result) atomic_store(&writer_locked, 1);
	return result;
}
extern int __real_posix_memalign(void **, size_t, size_t);
int __wrap_posix_memalign(void **output, size_t alignment, size_t bytes) {
	if (fail_registration) { fail_registration = FALSE; return ENOMEM; }
	return __real_posix_memalign(output, alignment, bytes);
}

static void private_hash_paths(pTHX) {
	ENTER;
	SAVETMPS;
	HV *hash = newHV();
	SV *key = newSVpvn_share("field", 5, 0);
	SV *cell = newSViv(42);
	CHECK(hv_store(hash, "field", 5, cell, 0));
	Perl_wump_publish(aTHX_ key);
	CHECK(SvIsCOW_shared_hash(key));
	bool handled;
	for (int i = 0; i < 3; i++) {
		locks = 0;
		SSize_t mark = PL_tmps_ix;
		SV *read = Perl_wump_load_hv(aTHX_ hash, key, &handled);
		CHECK(handled && read == cell);
		SV *write = Perl_wump_lvalue_hv(aTHX_ hash, key, FALSE, &handled);
		CHECK(handled && write == cell);
		CHECK(PL_tmps_ix == mark && "private hash hits must not create mortals");
		CHECK(!i || !locks);
	}
	SV *missing = newSVpvn_share("other", 5, 0);
	Perl_wump_publish(aTHX_ missing);
	CHECK(!Perl_wump_lvalue_hv(aTHX_ hash, missing, TRUE, &handled) && !handled);
	CHECK(!hv_exists(hash, "other", 5));
	/* Publication must immediately restore retention across deletion. */
	Perl_wump_publish(aTHX_ (SV *)hash);
	SV *saved = Perl_wump_load_hv(aTHX_ hash, key, &handled);
	CHECK(handled && saved == cell);
	hv_delete(hash, "field", 5, G_DISCARD);
	CHECK(SvIV(saved) == 42);
	SvREFCNT_dec(missing);
	SvREFCNT_dec(key);
	SvREFCNT_dec(hash);
	FREETMPS;
	LEAVE;
}

static void callee_paths(pTHX) {
	SV *target = newSViv(7);
	SV *reference = newRV_noinc(target);
	Perl_wump_publish(aTHX_ reference);
	U32 flags, callee;
	for (int i = 0; i < 4; i++) {
		locks = 0;
		CHECK((SV *)Perl_wump_callee_snapshot(aTHX_ reference, &flags, &callee) == target);
		CHECK(flags == SvFLAGS(reference) && callee == SvFLAGS(target));
		CHECK((SV *)Perl_wump_callee_snapshot(aTHX_ target, &flags, &callee) == target);
		CHECK(flags == callee && callee == SvFLAGS(target));
		CHECK(!i || !locks);
	}
	/* The logical owner may inspect its own value through the RV. */
	struct wump_mutation *guard = Perl_wump_mutation_begin(aTHX_ target);
	CHECK(guard);
	for (int i = 0; i < 4; i++) {
		CHECK((SV *)Perl_wump_callee_snapshot(aTHX_ reference, &flags, &callee) == target);
		CHECK(callee == SvFLAGS(target));
	}
	Perl_wump_mutation_end(aTHX_ guard);
	SvREFCNT_dec(reference);
}

static void registry_paths(pTHX) {
	SV *published = newSViv(71);
	SV *local = newSViv(42);
	HV *hash = newHV();
	Perl_wump_publish(aTHX_ published);
	for (unsigned i = 0; i < 5; i++) {
		locks = 0;
		CHECK(Perl_wump_is_shared(aTHX_ published));
		CHECK(!Perl_wump_is_shared(aTHX_ local));
		CHECK(!Perl_wump_hv_readable(aTHX_ hash));
		CHECK(Perl_wump_readable(aTHX_ published));
		Perl_wump_publish(aTHX_ published);
		CHECK(!i || (!locks && "warmed classification and claims should bypass the mutex"));
		struct wump_borrow *capture = Perl_wump_capture_begin(aTHX_ published);
		CHECK(capture);
		Perl_wump_capture_end(aTHX_ capture);
		CHECK(!i || (!locks && "warmed pin accounting should bypass the mutex"));
	}
	struct wump_shared *claim = Perl_wump_read_begin(aTHX_ published);
	CHECK(claim);
	bool busy = FALSE;
	CHECK(!Perl_wump_mutation_try_begin(aTHX_ published, &busy) && busy);
	Perl_wump_read_end(aTHX_ claim);
	struct wump_mutation *writer = Perl_wump_mutation_begin(aTHX_ published);
	CHECK(writer);
	for (unsigned i = 0; i < 5; i++) {
		CHECK(Perl_wump_is_shared(aTHX_ published));
		CHECK(!Perl_wump_readable(aTHX_ published));
	}
	Perl_wump_mutation_end(aTHX_ writer);
	CHECK(Perl_wump_readable(aTHX_ published));
	Perl_wump_publish(aTHX_ local);
	CHECK(Perl_wump_is_shared(aTHX_ local));
	SvREFCNT_dec(published);
	SvREFCNT_dec(local);
	SvREFCNT_dec(hash);
}

extern OP *Perl_pp_add(pTHX);
extern OP *Perl_pp_modulo(pTHX);
extern OP *Perl_pp_const(pTHX);
extern OP *Perl_pp_padsv(pTHX);

static OP *hooked_add(pTHX) {
	CHECK(!PL_wump_task->critical);
	hooks++;
	return Perl_pp_add(aTHX);
}

static void numeric_chain(pTHX_ struct wump_perl_task *task) {
	/* ((40 + 2) % 5) + 7. Exercise the active dispatcher, including
	 * the stacked final operation and a custom ppaddr in the same tree. */
	OP first = {0}, mod = {0}, padsv = {0}, last = {0};
	SVOP constant = {0};
	first.op_type = OP_ADD; first.op_ppaddr = Perl_pp_add; first.op_targ = 1;
	first.op_next = (OP *)&constant;
	constant.op_type = OP_CONST; constant.op_ppaddr = Perl_pp_const;
	constant.op_sv = newSViv(5); constant.op_next = &mod;
	mod.op_type = OP_MODULO; mod.op_ppaddr = Perl_pp_modulo; mod.op_targ = 2;
	mod.op_next = &padsv;
	padsv.op_type = OP_PADSV; padsv.op_ppaddr = Perl_pp_padsv; padsv.op_targ = 3;
	padsv.op_next = &last;
	last.op_type = OP_ADD; last.op_flags = OPf_STACKED;
	OP *saved_op = PL_op;
	SV **saved_pad = PL_curpad;
	SV *pad[] = {NULL, newSViv(0), newSViv(0), newSViv(7)};
	PL_curpad = pad;
	SV *lhs = newSViv(40), *rhs = newSViv(2);
	Perl_wump_publish(aTHX_ pad[3]);
	SSize_t mark = PL_stack_sp - PL_stack_base;
	for (int hook = 0; hook < 2; hook++) {
		last.op_ppaddr = hook ? hooked_add : Perl_pp_add;
		PL_op = &first;
		*++PL_stack_sp = lhs; *++PL_stack_sp = rhs;
		admissions = hooks = 0;
		CHECK(Perl_wump_active_runops(aTHX_ task) == 0);
		CHECK(PL_stack_sp == PL_stack_base + mark + 1 && *PL_stack_sp == pad[2]);
		CHECK(SvIV(pad[1]) == 42 && SvIV(pad[2]) == 9 && !task->critical);
		CHECK(hooks == (unsigned)hook);
#if defined(PERL_PRESERVE_IVUV) && !defined(PERL_RC_STACK) && !defined(USE_DTRACE) && !defined(DEBUGGING) && !defined(STRESS_REALLOC)
		CHECK(admissions == 1 + (unsigned)hook && "adjacent integer operations should share admission");
#endif
		PL_stack_sp = PL_stack_base + mark;
	}
	/* Start with ADD, then 130 pairs of CONST and stacked ADD. After
	 * 256 ops the dispatcher must checkpoint before the 128th pair's
	 * addition, even if it has budget left in a numeric sequence. */
	SVOP constants[130] = {0};
	OP adds[130] = {0};
	for (int i = 0; i < 130; i++) {
		constants[i] = constant;
		constants[i].op_next = &adds[i];
		adds[i].op_type = OP_ADD; adds[i].op_ppaddr = Perl_pp_add;
		adds[i].op_flags = OPf_STACKED;
		if (i) adds[i - 1].op_next = (OP *)&constants[i];
	}
	first.op_next = (OP *)constants;
	checkpoint = &adds[127];
	PL_op = &first;
	*++PL_stack_sp = lhs; *++PL_stack_sp = rhs;
	CHECK(Perl_wump_active_runops(aTHX_ task) == 0);
	CHECK(!checkpoint && !task->critical);
	CHECK(PL_stack_sp == PL_stack_base + mark + 1 && SvIV(*PL_stack_sp) == 692);
	PL_stack_sp = PL_stack_base + mark;
	PL_op = saved_op; PL_curpad = saved_pad;
	SvREFCNT_dec(lhs); SvREFCNT_dec(rhs); SvREFCNT_dec(constant.op_sv);
	for (int i = 1; i <= 3; i++) SvREFCNT_dec(pad[i]);
}

static void root_paths(pTHX_ PerlInterpreter *other) {
	struct wump_perl_task task = {0};
	task.interp = aTHX; task.main = 1;
	Perl_wump_task_activate(aTHX_ &task);
	struct wump_perl_allocator pool;
	Perl_wump_allocator_init(aTHX_ &pool);
	Perl_wump_allocator_activate(aTHX_ &pool);
	private_hash_paths(aTHX);
	callee_paths(aTHX);
	registry_paths(aTHX);
	numeric_chain(aTHX_ &task);
	OP op = {0}; op.op_type = OP_ADD;
	OP *saved_op = PL_op;
	SV **saved_sp = PL_stack_sp;
	SV *stack[2] = {newSViv(40), newSViv(2)}, *target = newSViv(0);
	PL_op = &op; PL_stack_sp = stack + 1;
	CHECK(Perl_wump_numeric_enter(aTHX_ target));
	Perl_wump_numeric_leave(aTHX);
	CHECK(Perl_wump_numeric_enter(aTHX_ target));
	Perl_wump_numeric_leave(aTHX);
	locks = 0;
	CHECK(Perl_wump_numeric_enter(aTHX_ target));
	Perl_wump_numeric_leave(aTHX);
	unsigned fast_locks = locks;
	CHECK(!task.critical);
	CHECK(!fast_locks && "warmed numeric admission must not take the metadata mutex");
	/* Returning to metadata work makes this executor's slot dormant.
	 * Rearming must reuse its allocation, including under memory pressure. */
	for (unsigned repeat = 0; repeat < 32; repeat++) {
		if (repeat & 1) {
			size_t pins, retired, nodes;
			Perl_wump_memory_stats(aTHX_ &pins, &retired, &nodes);
		} else {
			Perl_wump_memory_lock(aTHX); Perl_wump_memory_unlock(aTHX);
		}
		fail_registration = TRUE;
		locks = 0;
		CHECK(Perl_wump_numeric_enter(aTHX_ target));
		Perl_wump_numeric_leave(aTHX);
		CHECK((repeat & 1) || locks);
		locks = 0;
		CHECK(Perl_wump_numeric_enter(aTHX_ target));
		Perl_wump_numeric_leave(aTHX);
		CHECK((repeat & 1) || (locks && "isolated arithmetic must retain cold mutex admission"));
		CHECK(fail_registration && !task.critical);
		fail_registration = FALSE;
		locks = 0;
		CHECK(Perl_wump_numeric_enter(aTHX_ target));
		Perl_wump_numeric_leave(aTHX);
		CHECK(!locks && "rearmed numeric admission must retain its mutex-free path");
	}
	/* A published target must be rejected from registry state before any
	 * head access: a foreign logical writer may be changing that head.
	 * An inaccessible sentinel makes an early flag read deterministic. */
	long page_size = sysconf(_SC_PAGESIZE);
	CHECK(page_size > 0);
	SV *sentinel = mmap(NULL, (size_t)page_size, PROT_NONE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(sentinel != MAP_FAILED);
	Perl_wump_memory_mark(aTHX_ sentinel, 2);
	CHECK(!Perl_wump_numeric_enter(aTHX_ sentinel));
	Perl_wump_memory_forget(aTHX_ sentinel);
	CHECK(munmap(sentinel, (size_t)page_size) == 0);
	/* A failed eligibility test must withdraw its announcement. */
	sv_setiv(stack[1], 0);
	op.op_type = OP_MODULO;
	CHECK(!Perl_wump_numeric_enter(aTHX_ target));
	Perl_wump_memory_lock(aTHX); Perl_wump_memory_unlock(aTHX);
	op.op_type = OP_ADD; sv_setiv(stack[1], 2);
	/* Native recursive regions use the existing recursive admission. */
	Perl_wump_memory_lock(aTHX);
	locks = 0;
	CHECK(Perl_wump_numeric_enter(aTHX_ target));
	Perl_wump_numeric_leave(aTHX);
	CHECK(locks && !task.critical);
	/* Metadata depth must survive nested interpreters and non-LIFO
	 * release, without retaining a native TLS address across a callback. */
	PERL_SET_CONTEXT(other);
	Perl_wump_memory_lock(other);
	PERL_SET_CONTEXT(aTHX);
	CHECK(Perl_wump_numeric_enter(aTHX_ target));
	Perl_wump_numeric_leave(aTHX);
	Perl_wump_memory_unlock(aTHX);
	PERL_SET_CONTEXT(other);
	Perl_wump_memory_unlock(other);
	PERL_SET_CONTEXT(aTHX);
	Perl_wump_allocator_activate(aTHX_ NULL);
	Perl_wump_allocator_merge(aTHX_ &pool);
	/* Registration OOM is a performance fallback, not a new Perl error. */
	Perl_wump_allocator_init(aTHX_ &pool);
	Perl_wump_allocator_activate(aTHX_ &pool);
	fail_registration = TRUE;
	locks = 0;
	CHECK(Perl_wump_numeric_enter(aTHX_ target));
	Perl_wump_numeric_leave(aTHX);
	CHECK(!fail_registration && locks && !task.critical);
	CHECK(Perl_wump_numeric_enter(aTHX_ target));
	Perl_wump_numeric_leave(aTHX);
	/* Teardown also handles an allocated but dormant slot. */
	Perl_wump_memory_lock(aTHX); Perl_wump_memory_unlock(aTHX);
	Perl_wump_allocator_activate(aTHX_ NULL);
	Perl_wump_allocator_merge(aTHX_ &pool);
	Perl_wump_allocator_merge(aTHX_ &pool);
	PL_stack_sp = saved_sp; PL_op = saved_op;
	SvREFCNT_dec(target); SvREFCNT_dec(stack[1]); SvREFCNT_dec(stack[0]);
	Perl_wump_task_activate(aTHX_ NULL);
}

typedef struct fixture {
	PerlInterpreter *interp;
	SV *source, *published;
	COP *cop;
	HV *stash;
	GV *default_gv;
	_Atomic unsigned ready[2], start[2], entered[2], release[2], writer_done;
	_Atomic unsigned published_done;
	_Atomic unsigned setup_ready[2], setup_go;
	_Atomic unsigned gate_ready, gate_release, writer_go, mutex_calls[2];
	_Atomic unsigned query_ready, query_go, query_done, query_release;
	struct wump_perl_allocator pools[4];
	bool unguarded, first_publication;
} fixture;
typedef struct argument { fixture *f; int id; } argument;

static bool wait_flag(_Atomic unsigned *flag, unsigned milliseconds) {
	struct timespec now;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
	double end = now.tv_sec + now.tv_nsec / 1e9 + milliseconds / 1000.0;
	while (!atomic_load(flag)) {
		CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
		if (now.tv_sec + now.tv_nsec / 1e9 >= end) return FALSE;
		sched_yield();
	}
	return TRUE;
}

static void drop_stacks(pTHX) {
	while (PL_curstackinfo->si_next) PL_curstackinfo = PL_curstackinfo->si_next;
	while (PL_curstackinfo) {
		PERL_SI *si = PL_curstackinfo;
		PL_curstackinfo = si->si_prev;
		SvREFCNT_dec(si->si_stack); Safefree(si->si_cxstack); Safefree(si);
	}
	Safefree(PL_tmps_stack); Safefree(PL_markstack); Safefree(PL_scopestack);
#ifdef DEBUGGING
	Safefree(PL_scopestack_name);
#endif
	Safefree(PL_savestack);
}

static void *exercise(void *arg) {
	argument *ctx = arg;
	fixture *f = ctx->f;
	dTHXa(f->interp);
	PERL_SET_CONTEXT(aTHX);
	Perl_wump_allocator_activate(aTHX_ &f->pools[ctx->id]);
	struct wump_perl_task task = {0};
	task.interp = aTHX; task.Icurcop = f->cop; task.Icurstash = f->stash;
	Perl_wump_task_activate(aTHX_ &task);
	JMPENV_BOOTSTRAP;
	init_stacks(); task.initialized = 1;
	ENTER; SAVETMPS;
	if (ctx->id == 3) {
		SV *private_value = newSViv(17);
		HV *private_hash = newHV();
		SV *completed_value = newSViv(73);
		Perl_wump_publish(aTHX_ completed_value);
		struct wump_mutation *completed = Perl_wump_mutation_begin(aTHX_ completed_value);
		CHECK(completed);
		sv_setiv(completed_value, 74);
		atomic_store(&f->query_ready, 1);
		while (!atomic_load(&f->query_go)) sched_yield();
		Perl_wump_mutation_end(aTHX_ completed);
		CHECK(Perl_wump_memory_shared(aTHX_ f->published) == 1);
		Perl_wump_memory_check(aTHX_ f->published);
		CHECK(Perl_wump_is_shared(aTHX_ f->published));
		CHECK(!Perl_wump_is_shared(aTHX_ private_value));
		CHECK(!Perl_wump_is_shared(aTHX_ (SV *)private_hash));
		CHECK(Perl_wump_is_shared(aTHX_ (SV *)f->stash));
		CHECK(Perl_wump_is_shared(aTHX_ (SV *)f->default_gv));
		struct wump_shared *claim = Perl_wump_read_begin(aTHX_ f->published);
		CHECK(claim);
		Perl_wump_read_end(aTHX_ claim);
		struct wump_borrow *capture = Perl_wump_capture_begin(aTHX_ f->published);
		CHECK(capture);
		size_t pins, retired, nodes;
		Perl_wump_memory_stats(aTHX_ &pins, &retired, &nodes);
		CHECK(pins && nodes);
		Perl_wump_capture_end(aTHX_ capture);
		Perl_wump_memory_collect(aTHX);
		Perl_wump_publish(aTHX_ f->published);
		atomic_store(&f->query_done, 1);
		while (!atomic_load(&f->query_release)) sched_yield();
		SvREFCNT_dec(private_value);
		SvREFCNT_dec(private_hash);
		SvREFCNT_dec(completed_value);
	} else if (ctx->id == 2) {
		Perl_wump_memory_lock(aTHX);
		atomic_store(&f->gate_ready, 1);
		while (!atomic_load(&f->gate_release)) sched_yield();
		Perl_wump_memory_unlock(aTHX);
		while (!atomic_load(&f->writer_go)) sched_yield();
		writer_thread = TRUE;
		if (f->first_publication) {
			Perl_wump_publish(aTHX_ f->source);
			atomic_store(&f->published_done, 1);
		}
		bool busy;
		struct wump_mutation *guard;
		do {
			guard = Perl_wump_mutation_try_begin(aTHX_ f->source, &busy);
			if (busy) sched_yield();
		} while (busy);
		CHECK(guard);
		sv_setiv(f->source, 99);
		Perl_wump_mutation_end(aTHX_ guard);
		atomic_store(&f->writer_done, 1);
		writer_thread = FALSE;
	} else {
		OP op = {0}; op.op_type = OP_ADD;
		PL_op = &op;
		SV *target = newSViv(0), *rhs = newSViv(2);
		SV **saved_sp = PL_stack_sp;
		SV *stack[2] = {f->source, rhs}; PL_stack_sp = stack + 1;
		/* Publication during another thread's setup advances the warmup
		 * epoch. Finish all metadata preparation before warming either slot,
		 * so this fixture tests a hot reader rather than cold admission. */
		atomic_store(&f->setup_ready[ctx->id], 1);
		while (!atomic_load(&f->setup_go)) sched_yield();
		CHECK(Perl_wump_numeric_enter(aTHX_ target));
		Perl_wump_numeric_leave(aTHX);
		CHECK(Perl_wump_numeric_enter(aTHX_ target));
		Perl_wump_numeric_leave(aTHX);
		atomic_store(&f->ready[ctx->id], 1);
		while (!atomic_load(&f->start[ctx->id])) sched_yield();
		bool guarded = !f->unguarded || ctx->id == 0;
		locks = 0;
		if (guarded) CHECK(Perl_wump_numeric_enter(aTHX_ target));
		/* Reader one protects the negative control's initial read. After
		 * this point that control uses only atomics, avoiding a racy test. */
		CHECK(SvIVX(f->source) == 42);
		atomic_store(&f->entered[ctx->id], 1);
		while (!atomic_load(&f->release[ctx->id])) sched_yield();
		if (guarded) Perl_wump_numeric_leave(aTHX);
		atomic_store(&f->mutex_calls[ctx->id], locks);
		CHECK(!task.critical);
		PL_stack_sp = saved_sp; PL_op = NULL;
		SvREFCNT_dec(rhs); SvREFCNT_dec(target);
	}
	FREETMPS; LEAVE;
	drop_stacks(aTHX);
	Perl_wump_task_activate(aTHX_ NULL);
	Perl_wump_allocator_activate(aTHX_ NULL);
	return NULL;
}

int main(int argc, char **argv, char **env) {
	PERL_SYS_INIT3(&argc, &argv, &env);
	PerlInterpreter *interp = perl_alloc(), *other = perl_alloc();
	CHECK(interp && other);
	PERL_SET_CONTEXT(other); perl_construct(other);
	PERL_SET_CONTEXT(interp); perl_construct(interp);
	char program[] = "numeric-admission", option[] = "-e", code[] = "0";
	char *embedding[] = {program, option, code, NULL};
	CHECK(perl_parse(interp, NULL, 3, embedding, NULL) == 0);
	dTHXa(interp);
	root_paths(aTHX_ other);
	fixture f = {0};
	f.interp = aTHX; f.cop = PL_curcop; f.stash = PL_curstash;
	f.default_gv = PL_defgv;
	f.unguarded = argc == 2 && strEQ(argv[1], "--unguarded-reader");
	f.source = newSViv(42);
	/* Keep the concurrent registry probes on an already published head.
	 * The writer must also wait before attaching the first publication
	 * marker to a private operand currently being read. */
	f.first_publication = argc == 2 && strEQ(argv[1], "--first-publication");
	f.published = f.first_publication ? newSViv(42) : SvREFCNT_inc(f.source);
	Perl_wump_publish(aTHX_ f.published);
	CHECK(!!Perl_wump_is_shared(aTHX_ f.source) != f.first_publication);
	for (int id = 0; id < 4; id++) Perl_wump_allocator_init(aTHX_ &f.pools[id]);
	pthread_t threads[4]; argument args[4] = {{&f, 0}, {&f, 1}, {&f, 2}, {&f, 3}};
	CHECK(pthread_create(&threads[0], NULL, exercise, &args[0]) == 0);
	CHECK(pthread_create(&threads[1], NULL, exercise, &args[1]) == 0);
	CHECK(pthread_create(&threads[3], NULL, exercise, &args[3]) == 0);
	CHECK(wait_flag(&f.setup_ready[0], 3000) && wait_flag(&f.setup_ready[1], 3000));
	CHECK(wait_flag(&f.query_ready, 3000));
	atomic_store(&f.setup_go, 1);
	CHECK(wait_flag(&f.ready[0], 3000) && wait_flag(&f.ready[1], 3000));
	CHECK(pthread_create(&threads[2], NULL, exercise, &args[2]) == 0);
	CHECK(wait_flag(&f.gate_ready, 3000));
	atomic_store(&f.start[0], 1);
	bool passed_gate = wait_flag(&f.entered[0], 50);
	atomic_store(&f.gate_release, 1);
	CHECK(wait_flag(&f.entered[0], 3000));
	atomic_store(&f.start[1], 1);
	bool overlap = wait_flag(&f.entered[1], 3000);
	atomic_store(&f.query_go, 1);
	bool queried = wait_flag(&f.query_done, 1000);
	atomic_store(&f.writer_go, 1);
	bool writer_started = wait_flag(&writer_locked, 3000);
	/* Observe publication itself. A later mutation can block separately. */
	_Atomic unsigned *done = f.first_publication ? &f.published_done : &f.writer_done;
	bool premature = atomic_load(done) != 0;
	atomic_store(&f.release[0], 1);
	premature |= wait_flag(done, 250);
	atomic_store(&f.release[1], 1);
	atomic_store(&f.query_release, 1);
	for (int id = 0; id < 4; id++) CHECK(pthread_join(threads[id], NULL) == 0);
	for (int id = 0; id < 4; id++) Perl_wump_allocator_merge(aTHX_ &f.pools[id]);
	CHECK(!atomic_load(&f.mutex_calls[0]) && !atomic_load(&f.mutex_calls[1])
		&& "busy numeric admission must not convoy on the metadata mutex");
	CHECK(!passed_gate && "new numeric reader passed a closed writer gate");
	CHECK(queried && "registry-only queries must run beside admitted numeric readers");
	CHECK(overlap && "independent numeric readers must be admitted concurrently");
	CHECK(writer_started && "writer must acquire metadata mutex while numeric readers run");
	CHECK(!premature && "metadata writer passed an admitted numeric reader");
	CHECK(!f.first_publication || atomic_load(&f.published_done));
	CHECK(atomic_load(&f.writer_done) && SvIV(f.source) == 99);
	CHECK(Perl_wump_is_shared(aTHX_ f.source));
	SvREFCNT_dec(f.published);
	SvREFCNT_dec(f.source);
	PL_perl_destruct_level = 2;
	CHECK(perl_destruct(interp) == 0); perl_free(interp);
	PERL_SET_CONTEXT(other); CHECK(perl_destruct(other) == 0); perl_free(other);
	PERL_SYS_TERM();
	if (f.first_publication) {
		puts("ok - first publication waits for both numeric readers");
		return 0;
	}
	puts("ok - bounded integer chains share admission and exit before opcode hooks");
	puts("ok - warmed numeric admission takes no mutex and withdraws failed eligibility");
	puts("ok - private hash hits avoid pins and warmed locks until publication");
	puts("ok - recursive/nested interpreter regions and registration OOM retain safe fallback");
	puts("ok - dormant slots rearm without allocation and merge safely");
	puts("ok - independent numeric readers overlap and exclude metadata writers until both leave");
	puts("ok - a closed writer gate defers new readers without queuing them on its mutex");
	puts("ok - registry-only queries and read claims coexist with admitted numeric readers");
	return 0;
}
