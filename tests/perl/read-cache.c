#include "read-cases.h"
#include "hash-iteration.h"

#ifdef WUMP_ACCESS_PROBE
static SV *watched;
static unsigned captures, mutations;
START_EXTERN_C
char *__real_Perl_wump_pv(pTHX_ SV *, STRLEN *, U32);
char *__real_Perl_wump_pv_encoded(pTHX_ SV *, STRLEN *, U32, int, bool);
struct wump_mutation *__real_Perl_wump_mutation_begin(pTHX_ SV *);
char *__wrap_Perl_wump_pv(pTHX_ SV *sv, STRLEN *len, U32 flags) {
	if (sv == watched) captures++;
	return __real_Perl_wump_pv(aTHX_ sv, len, flags);
}
char *__wrap_Perl_wump_pv_encoded(pTHX_ SV *sv, STRLEN *len, U32 flags, int kind, bool nullable) {
	if (sv == watched) captures++;
	return __real_Perl_wump_pv_encoded(aTHX_ sv, len, flags, kind, nullable);
}
struct wump_mutation *__wrap_Perl_wump_mutation_begin(pTHX_ SV *sv) {
	if (sv == watched) mutations++;
	return __real_Perl_wump_mutation_begin(aTHX_ sv);
}
END_EXTERN_C

/* These probes run before first publication so no filter collision can
 * legitimately require an ownership token. The unhandled result lets the
 * caller follow the native Perl path, including all ordinary magic. */
static void private_loads(pTHX) {
	AV *array = newAV();
	SV *ref = newRV_noinc((SV *)array);
	av_push(array, newSViv(42));
	bool handled = TRUE;
	SSize_t top = PL_tmps_ix;
	CHECK(!Perl_wump_load_rv(aTHX_ ref, SVt_PVAV, &handled) && !handled);
	CHECK(PL_tmps_ix == top);
	CHECK(!Perl_wump_load_av(aTHX_ array, -1, &handled) && !handled);
	CHECK(PL_tmps_ix == top);
	CHECK(!Perl_wump_lvalue_av(aTHX_ array, 4, TRUE, &handled) && !handled);
	CHECK(PL_tmps_ix == top && AvFILLp(array) == 0);
	SvREFCNT_dec(ref);
}

static void access_paths(pTHX) {
	SV *values[] = {newSV(0), NULL};
	watched = values[0];
	captures = mutations = 0;
	sv_setpvn(watched, "abc", 3);
	STRLEN length;
	int i = 0;
	const char *pv = SvPV_const(values[i++], length);
	CHECK(i == 1 && length == 3 && memEQ(pv, "abc", 3));
	CHECK(!captures && !mutations);
	Perl_wump_publish(aTHX_ watched);
	captures = mutations = 0;
	pv = SvPVbyte(watched, length);
	CHECK(captures && length == 3 && memEQ(pv, "abc", 3));
	/* The outstanding pointer must keep the old bytes through a write. */
	sv_setpvn(watched, "new", 3);
	CHECK(mutations && memEQ(pv, "abc", 3));
	CHECK(strEQ(SvPV_nolen(watched), "new"));
	watched = NULL;
	SvREFCNT_dec(values[0]);
}
#endif

/* Private constructor: inversion lists use the PV layout but are native
 * regex data, and copying them must preserve their inversion-list type. */
START_EXTERN_C
PERL_CALLCONV SV *Perl__new_invlist(pTHX_ IV initial_size);
END_EXTERN_C

int main(int argc, char **argv, char **env) {
	PERL_SYS_INIT3(&argc, &argv, &env);
	PerlInterpreter *interp = perl_alloc();
	CHECK(interp);
	PERL_SET_CONTEXT(interp);
	perl_construct(interp);
	dTHXa(interp);
	SV *native = Perl__new_invlist(aTHX_ 0);
	SV *native_copy = newSVsv(native);
	CHECK(SvTYPE(native_copy) == SVt_INVLIST);
	SvREFCNT_dec(native_copy);
	SvREFCNT_dec(native);
#ifdef WUMP_ACCESS_PROBE
	/* Start with an empty registry. Colliding probes are allowed to take
	 * the slow path after other tests have published values. */
	struct wump_perl_task probe = {0};
	probe.interp = aTHX;
	probe.main = 1;
	Perl_wump_task_activate(aTHX_ &probe);
	ENTER;
	SAVETMPS;
	private_loads(aTHX);
	access_paths(aTHX);
	FREETMPS;
	LEAVE;
	Perl_wump_task_activate(aTHX_ NULL);
#endif
	read_case tests[read_cases];
	SV *alias;
	build_cases(aTHX_ tests, &alias);
	for (int pass = 0; pass < 3; pass++) {
		ENTER;
		SAVETMPS;
		for (int i = 0; i < read_cases; i++) exercise_case(aTHX_ &tests[i]);
		FREETMPS;
		LEAVE;
	}
	for (int i = 0; i < read_cases; i++) SvREFCNT_dec(tests[i].value);
	SvREFCNT_dec(alias);
	hash_state hash;
	build_hash(aTHX_ &hash);
	struct wump_perl_task task = {0};
	task.interp = aTHX;
	task.main = 1;
	Perl_wump_task_activate(aTHX_ &task);
	ENTER;
	SAVETMPS;
	SV *owned = newSVpvs("42");
	Perl_wump_publish(aTHX_ owned);
	CHECK(SvIV(owned) == 42 && !SvIOK(owned));
	struct wump_mutation *writer = Perl_wump_mutation_begin(aTHX_ owned);
	CHECK(writer);
	CHECK(SvIV(owned) == 42 && SvIOK(owned)
		&& "a writer's conversion must install its original scalar cache");
	SV *snapshot = Perl_wump_scalar_snapshot(aTHX_ owned);
	CHECK(snapshot != owned && SvIV(snapshot) == 42);
	SvREFCNT_dec(snapshot);
	Perl_wump_mutation_end(aTHX_ writer);
	SvREFCNT_dec(owned);
	exercise_hash(aTHX_ &hash, TRUE);
	HV *empty = newHV();
	Perl_wump_publish(aTHX_ (SV *)empty);
	hash_state empty_state = {0};
	empty_state.value = empty;
	capture_hash(&empty_state);
	CHECK(hv_iterinit(empty) == 0 && hv_iternext(empty) == NULL);
	unchanged_hash(&empty_state);
	SvREFCNT_dec(empty);
	Perl_wump_elements_clear(aTHX_ &task);
	FREETMPS;
	LEAVE;
	Perl_wump_task_activate(aTHX_ NULL);
	unchanged_hash(&hash);
	SvREFCNT_dec(hash.value);
	PL_perl_destruct_level = 2;
	CHECK(perl_destruct(interp) == 0);
	perl_free(interp);
	PERL_SYS_TERM();
	puts("ok - published scalar reads and copies preserve source caches, dual values, booleans, encoding and COW buffers");
	puts("ok - shared hash iteration and cloning preserve the root cursor and empty hash storage in C/C++");
	puts("ok - writers install conversion caches on their own scalar and can explicitly snapshot it");
	return 0;
}
