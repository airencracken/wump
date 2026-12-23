/* The publication filter is the first member of the reclamation domain.
 * A negative probe only rules out registry claims, never implicit sharing
 * (stashes, globals, interned keys). Positive probes include collisions. */
enum { WUMP_MEMORY_FILTER_SHIFT = 14,
	WUMP_MEMORY_FILTER_WORDS = 1 << WUMP_MEMORY_FILTER_SHIFT };
struct wump_filter {
	uint64_t published[WUMP_MEMORY_FILTER_WORDS];
};

PERL_STATIC_INLINE UV wump_memory_index(const SV *value) {
	uint64_t product = (PTR2UV(value) >> 3) * UINT64_C(0x9e3779b97f4a7c15);
	return product >> (64 - WUMP_MEMORY_FILTER_SHIFT - 6);
}

PERL_STATIC_INLINE bool wump_memory_untracked(const struct wump_memory *memory, const SV *value) {
	const struct wump_filter *filter = (const struct wump_filter *)memory;
	UV index = wump_memory_index(value);
	uint64_t word = __atomic_load_n(&filter->published[index >> 6], __ATOMIC_ACQUIRE);
	return !(word & (UINT64_C(1) << (index & 63)));
}

PERL_STATIC_INLINE bool S_wump_unregistered(pTHX_ const SV *value) {
	return !aTHX->Iwump_memory || wump_memory_untracked(aTHX->Iwump_memory, value);
}

/* Keep the access in a function so even a magical argument is evaluated
 * once. Let the native helper resolve its flag and encoding tests at the
 * call site. Mutable returns still go through the protected converter. */
#ifndef PERL_NO_INLINE_FUNCTIONS
PERL_STATIC_INLINE char *S_wump_pv(pTHX_ SV *value, STRLEN *length, U32 flags, int encoding, bool or_null) {
	if (S_wump_context_seen(aTHX) && ((flags & SV_MUTABLE_RETURN) || !S_wump_unregistered(aTHX_ value)))
		return Perl_wump_pv_encoded(aTHX_ value, length, flags, encoding, or_null);
	return Perl_SvPV_helper(aTHX_ value, length, flags,
		encoding == 1 ? SvPVbyte_type_ : encoding == 2 ? SvPVutf8_type_ : SvPVnormal_type_,
		encoding == 1 ? Perl_sv_2pvbyte_flags : encoding == 2 ? Perl_sv_2pvutf8_flags : Perl_sv_2pv_flags,
		or_null, flags & (SV_CONST_RETURN | SV_MUTABLE_RETURN));
}
#else
#define S_wump_pv Perl_wump_pv_encoded
#endif
