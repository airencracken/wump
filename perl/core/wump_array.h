/* A lexical RV and its array are separate publication boundaries.
 * Accept only an existing constant slot. Overlays install array magic.
 * This lookup cannot allocate, vivify, invoke magic or expose an lvalue. */
PERL_STATIC_INLINE SV *S_wump_array_slot(pTHX_ OP *op, UNOP_AUX_item *items, SV **pad) {
	if (items->uv != (MDEREF_AV_padsv_vivify_rv2av_aelem | MDEREF_INDEX_const | MDEREF_FLAG_last)
		|| (op->op_flags & OPf_MOD)
		|| (op->op_private & (OPpMULTIDEREF_EXISTS | OPpMULTIDEREF_DELETE |
			OPpMAYBE_LVSUB | OPpLVAL_DEFER | OPpLVAL_INTRO))) return NULL;
	SV *ref = pad[items[1].pad_offset];
	if (!S_wump_unregistered(aTHX_ ref) || SvTYPE(ref) != SVt_IV
		|| !SvROK(ref) || SvWEAKREF(ref)) return NULL;
	AV *av = (AV *)SvRV(ref);
	IV index = items[2].iv;
	if (!S_wump_unregistered(aTHX_ (SV *)av) || SvTYPE(av) != SVt_PVAV
		|| !AvREAL(av) || SvOBJECT(av) || SvMAGIC(av)
		|| index < 0 || index > AvFILLp(av)) return NULL;
	return AvARRAY(av)[index];
}
