/* Included after the interpreter layout, before Perl's inline functions.
 * A root frame stays on the interpreter through reentrant callbacks. Do
 * not specialize storage ownership, publication, or the allocator here. */
#define Perl_wump_parallel(interp) FALSE
#define Perl_wump_cv_prepare(args) NOOP
#define Perl_wump_cv_depth S_wump_root_depth
#define Perl_wump_cv_padlist(cv) (&((XPVCV *)SvANY(cv))->xcv_padlist_u.xcv_padlist)
#define Perl_wump_pm_slot S_wump_root_pm_slot
#define Perl_wump_pm_get S_wump_root_pm_get
#define Perl_wump_pm_native(pm, rx) FALSE
#define Perl_wump_local_elements_check(interp) STMT_START { \
	if (PL_op->op_wump_pocket) Perl_wump_local_elements_check(interp); \
} STMT_END

PERL_STATIC_INLINE I32 *S_wump_root_depth(pTHX_ const CV *cv) {
	PERL_UNUSED_CONTEXT;
	return &((XPVCV *)SvANY(cv))->xcv_depth;
}

PERL_STATIC_INLINE SV **S_wump_root_pm_slot(pTHX_ PMOP *pm) {
	return &PL_regex_pad[pm->op_pmoffset];
}

PERL_STATIC_INLINE REGEXP *S_wump_root_pm_get(pTHX_ PMOP *pm) {
	SV *value = *S_wump_root_pm_slot(aTHX_ pm);
	return value && SvTYPE(value) == SVt_REGEXP ? (REGEXP *)value : NULL;
}

#undef AvFILL
#define AvFILL(av) (SvRMAGICAL((const SV *)(av)) ? mg_size(MUTABLE_SV(av)) : AvFILLp(av))
#undef HvUSEDKEYS
#define HvUSEDKEYS(hv) (HvTOTALKEYS(hv) - HvPLACEHOLDERS_get(hv))
