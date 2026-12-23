#include "EXTERN.h"
#include "perl.h"
#include "XSUB.h"
#include "../../perl/core/wump_scalar.h"
#include <stdio.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); abort(); } } while (0)

static unsigned long public_loads;
static unsigned long hook_calls;
#ifdef __cplusplus
static thread_local unsigned mutex_calls;
#else
static _Thread_local unsigned mutex_calls;
#endif
START_EXTERN_C
int __real_pthread_mutex_lock(pthread_mutex_t *mutex);
int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex) {
	mutex_calls++;
	return __real_pthread_mutex_lock(mutex);
}
OP *Perl_pp_gvsv(pTHX);
SV **__real_Perl_wump_gv_sv(GV *gv);
SV **__wrap_Perl_wump_gv_sv(GV *gv) {
	dTHX;
	struct wump_perl_task *task = PL_wump_task;
	SV **expected = NULL;
	if (task && !task->locals && gv == aTHX->Idefgv && PL_op
		&& PL_op->op_type == OP_GVSV && PL_op->op_ppaddr == Perl_pp_gvsv) {
		expected = S_wump_private_scalar(aTHX_ task, gv);
		CHECK(expected);
		__atomic_fetch_add(&public_loads, 1, __ATOMIC_RELAXED);
	}
	SV **actual = __real_Perl_wump_gv_sv(gv);
	CHECK(!expected || actual == expected);
	return actual;
}
END_EXTERN_C

XS_INTERNAL(xs_local_lookup) {
	dXSARGS;
	PERL_UNUSED_VAR(cv);
	CHECK(items == 0);
	GV *gv = gv_fetchpvs("main::lookup_value", 0, SVt_PV);
	CHECK(gv);
	/* Resolve the name before measuring. Only selection of an existing
	 * act-local binding belongs in this bounded, callback-free probe. */
	mutex_calls = 0;
	SV **selected = Perl_wump_gv_sv(gv);
	unsigned locks = mutex_calls;
	CHECK(selected && SvIOK(*selected));
	IV value = SvIVX(*selected);
	EXTEND(SP, 2);
	ST(0) = sv_2mortal(newSViv(value));
	ST(1) = sv_2mortal(newSVuv(locks));
	XSRETURN(2);
}

static OP *hooked_scalar(pTHX) {
	__atomic_fetch_add(&hook_calls, 1, __ATOMIC_RELAXED);
	return Perl_pp_gvsv(aTHX);
}

static bool install_hook(OP *op) {
	if (!op) return FALSE;
	if (op->op_type == OP_GVSV && op->op_ppaddr == Perl_pp_gvsv) {
		op->op_ppaddr = hooked_scalar;
		return TRUE;
	}
	if (op->op_flags & OPf_KIDS) {
		for (OP *child = cUNOPx(op)->op_first; child; child = OpSIBLING(child))
			if (install_hook(child)) return TRUE;
	}
	return FALSE;
}

static GV *private_glob(pTHX_ const char *name, STRLEN length) {
	GV *gv = (GV *)newSV(0);
	gv_init(gv, NULL, name, length, 0);
	if (!GvGP(gv)->gp_sv) GvGP(gv)->gp_sv = newSV(0);
	return gv;
}

static void check_slots(pTHX) {
	struct wump_perl_task main_task = {0}, child = {0};
	main_task.interp = child.interp = aTHX;
	main_task.main = 1;
	child.Idefgv = private_glob(aTHX_ "_", 1);
	child.Ierrgv = private_glob(aTHX_ "@", 1);
	child.Ireplgv = private_glob(aTHX_ "\022", 1);
	GV *root[] = {aTHX->Idefgv, aTHX->Ierrgv, aTHX->Ireplgv};
	GV *owned[] = {child.Idefgv, child.Ierrgv, child.Ireplgv};
	for (unsigned i = 0; i < 3; i++) {
		CHECK(root[i]);
		Perl_wump_task_activate(aTHX_ NULL);
		CHECK(!S_wump_private_scalar(aTHX_ NULL, root[i]));
		CHECK(Perl_wump_gv_sv(root[i]) == &GvGP(root[i])->gp_sv);
		Perl_wump_task_activate(aTHX_ &main_task);
		if (!GvGP(root[i])->gp_sv) GvGP(root[i])->gp_sv = newSV(0);
		SV **expected = &GvGP(root[i])->gp_sv;
		CHECK(S_wump_private_scalar(aTHX_ &main_task, root[i]) == expected);
		CHECK(Perl_wump_gv_sv(root[i]) == expected);
		Perl_wump_task_activate(aTHX_ &child);
		expected = &GvGP(owned[i])->gp_sv;
		CHECK(S_wump_private_scalar(aTHX_ &child, root[i]) == expected);
		CHECK(S_wump_private_scalar(aTHX_ &child, owned[i]) == expected);
		CHECK(Perl_wump_gv_sv(root[i]) == expected);
		CHECK(Perl_wump_gv_sv(owned[i]) == expected);
	}
	Perl_wump_task_activate(aTHX_ &main_task);
	GV *ordinary = private_glob(aTHX_ "ordinary", 8);
	CHECK(!S_wump_private_scalar(aTHX_ &main_task, ordinary));
	/* Effective-glob identity can change independently of the scalar slot.
	 * Even an otherwise canonical GV must defer aliases to the full path. */
	GV *old_effective = GvEGV(root[0]);
	GvEGV(root[0]) = ordinary;
	CHECK(!S_wump_private_scalar(aTHX_ &main_task, root[0]));
	CHECK(Perl_wump_gv_sv(root[0]) == &GvGP(root[0])->gp_sv);
	GvEGV(root[0]) = old_effective;
	OP op = {0};
	op.op_type = OP_GVSV;
	OP *saved_op = PL_op; PL_op = &op;
	for (unsigned i = 0; i < 3; i++) {
		ENTER; SAVETMPS;
		SV *localized = Perl_wump_localize(aTHX_ root[i], 's');
		CHECK(main_task.locals);
		CHECK(!S_wump_private_scalar(aTHX_ &main_task, root[i]));
		CHECK(*Perl_wump_gv_sv(root[i]) == localized);
		FREETMPS; LEAVE;
		CHECK(!main_task.locals);
		CHECK(S_wump_private_scalar(aTHX_ &main_task, root[i]) == &GvGP(root[i])->gp_sv);
	}
	/* The accessor must leave a missing cell to native lazy
	 * initialization, rather than pushing NULL or caching its old address. */
	SV *saved_scalar = GvGP(root[0])->gp_sv;
	GvGP(root[0])->gp_sv = NULL;
	SV **saved_pad = PL_curpad;
	SV *pad[2] = {NULL, (SV *)root[0]};
	PADOP load = {0}; load.op_type = OP_GVSV;
	load.op_ppaddr = Perl_pp_gvsv; load.op_padix = 1;
	load.op_flags = OPf_WANT_SCALAR;
	SSize_t stack_mark = PL_stack_sp - PL_stack_base;
	SSize_t capacity = PL_stack_max - PL_stack_base;
	while (PL_stack_sp < PL_stack_max) {
		*++PL_stack_sp = &PL_sv_undef;
#ifdef PERL_RC_STACK
		SvREFCNT_inc_simple_void_NN(&PL_sv_undef);
#endif
	}
	SSize_t full_mark = PL_stack_sp - PL_stack_base;
	PL_curpad = pad; PL_op = (OP *)&load;
	CHECK(Perl_wump_active_runops(aTHX_ &main_task) == 0);
	SV *created = GvGP(root[0])->gp_sv;
	CHECK(created && !SvOK(created));
	CHECK(PL_stack_sp == PL_stack_base + full_mark + 1 && *PL_stack_sp == created);
	CHECK(PL_stack_max - PL_stack_base > capacity);
	/* A second read of the initialized cell should resolve the binding
	 * only once. Use the same public accessor as the missing-slot case. */
	__atomic_store_n(&public_loads, 0, __ATOMIC_RELAXED);
	PL_op = (OP *)&load;
	CHECK(Perl_wump_active_runops(aTHX_ &main_task) == 0);
	CHECK(*PL_stack_sp == created);
	CHECK(__atomic_load_n(&public_loads, __ATOMIC_RELAXED) == 1);
#ifdef PERL_RC_STACK
	while (PL_stack_sp > PL_stack_base + stack_mark) SvREFCNT_dec(*PL_stack_sp--);
#endif
	PL_stack_sp = PL_stack_base + stack_mark;
	PL_curpad = saved_pad;
	GvGP(root[0])->gp_sv = saved_scalar;
	SvREFCNT_dec(created);
	PL_op = saved_op;
	Perl_wump_task_activate(aTHX_ NULL);
	SvREFCNT_dec(ordinary);
	for (unsigned i = 0; i < 3; i++) SvREFCNT_dec(owned[i]);
}

int main(int argc, char **argv, char **env) {
	CHECK(argc == 2);
	PERL_SYS_INIT3(&argc, &argv, &env);
	PerlInterpreter *interp = perl_alloc(); CHECK(interp);
	PERL_SET_CONTEXT(interp); perl_construct(interp);
	dTHXa(interp);
	char program[] = "scalar-lookup", modules[] = "-Iperl/lib", option[] = "-e";
	char code[] =
		"use v5.42; use Wump; $^R = 0; $_ = 0;"
		"our $lookup_value = 0;"
		"sub check_lookup ($id) { local $lookup_value = $id;"
		" my ($value, $locks) = WumpLookup::probe();"
		" die 'local lookup returned another binding' unless $value == $id;"
		" die 'ordinary local lookup took a native mutex' if $locks; }"
		"sub hooked { $_ }"
		"sub compute ($id) { check_lookup($id); $_ = $id; my $sum = $id; $sum += $_ % 97 for 1..2000;"
		" die 'scalar hook lost its act' unless hooked() == $id; return $sum }"
		"my $out = chan(32);"
		"for my $id (1..32) { act { $out->send([$id, compute($id)]) } }"
		"die 'main computation failed' unless compute(100) == 95050;"
		"my %seen; for (1..32) { my $got = $out->recv;"
		" die 'child computation failed' unless $got->[1] == 94950 + $got->[0] && !$seen{$got->[0]}++; }"
		"die 'missing computation' unless keys(%seen) == 32;";
	char *embedding[] = {program, modules, argv[1], option, code, NULL};
	CHECK(perl_parse(interp, NULL, 5, embedding, NULL) == 0);
	Perl_wump_xs_allow(aTHX_ newXS("WumpLookup::probe", xs_local_lookup, __FILE__));
	CV *hooked = get_cv("main::hooked", 0);
	CHECK(hooked && install_hook(CvROOT(hooked)));
	check_slots(aTHX);
	__atomic_store_n(&public_loads, 0, __ATOMIC_RELAXED);
	CHECK(perl_run(interp) == 0);
	CHECK(__atomic_load_n(&hook_calls, __ATOMIC_RELAXED) == 33);
	CHECK(__atomic_load_n(&public_loads, __ATOMIC_RELAXED) >= 66000
		&& "canonical scalar loads must exercise and verify the public accessor");
	PL_perl_destruct_level = 2;
	CHECK(perl_destruct(interp) == 0); perl_free(interp);
	PERL_SYS_TERM();
	puts("ok - canonical scalar cells preserve root/child identity, aliases and scoped localization");
	puts("ok - main and spawned numeric loops verify canonical public scalar loads and every result");
	puts("ok - replaced scalar opcode entries retain their hooks and act context");
	puts("ok - ordinary act-local scalar lookup takes no native mutex");
	return 0;
}
