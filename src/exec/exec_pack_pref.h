// exec_pack_pref.h: shader-pack stage or optional specialization? Pure C, tested by tests/unit/test_pack_spec_pref.c.
// A pipeline o whose stage carries a shader-pack replacement (o->pack_stage[k]) loses it when the runtime promotes an optional
// specialization (DXIL_ABI_F_SLOT_CLASSES class spec or a native-bind spec): the spec's stage has a different digest, so XNShaderPack
// refuses it and spec->pack_stage[k] == NULL. These predicates decide, per stage, whether promoting the spec would drop a pack stage the
// base keeps.
// "base_has_pK" means "the base's pack stage K would actually run for this draw/dispatch" (compute callers pass the matchesDispatch
// result, so a pack row restricted to another dispatch mode never blocks the spec). A mandatory spec (the base itself cannot bind; MSC
// class repair) is never refused. XNATIVE_PACK_PREFER_SPEC=1: the spec always wins.
#ifndef XN_EXEC_PACK_PREF_H
#define XN_EXEC_PACK_PREF_H

static inline int xnPackAllowsSpec(int pack_active, int prefer_spec, int base_has_p0, int base_has_p1,
                                   int spec_has_p0, int spec_has_p1, int spec_is_optional_class_spec) {
  if (!pack_active || prefer_spec) return 1;
  if (!spec_is_optional_class_spec) return 1;   // mandatory class repair: the base cannot bind
  if (base_has_p0 && !spec_has_p0) return 0;
  if (base_has_p1 && !spec_has_p1) return 0;
  return 1;
}

// Per-stage preservation. Bit k (0 = MS/VS or CS, 1 = PS) set when the base's pack stage k would run, so an optional spec must keep stage
// k as the base's own stage (bytes + ABI unchanged, so XNShaderPack apply re-binds the same row on the spec) instead of specialising it.
// Packing one stage never suppresses the spec of the other stage.
static inline unsigned xnPackSpecKeepMask(int pack_active, int prefer_spec, int base_has_p0, int base_has_p1) {
  if (!pack_active || prefer_spec) return 0u;
  return (base_has_p0 ? 1u : 0u) | (base_has_p1 ? 2u : 0u);
}

// The stages of want_mask (bit 0 = MS/VS or CS, bit 1 = PS) an optional spec may still specialise.
static inline unsigned xnPackSpecFreeMask(int pack_active, int prefer_spec, int base_has_p0, int base_has_p1,
                                          unsigned want_mask) {
  return want_mask & 3u & ~xnPackSpecKeepMask(pack_active, prefer_spec, base_has_p0, base_has_p1);
}

// The stages (bit 0 = MS/VS or CS, bit 1 = PS) a cached / precompiled .st.classes spec substitutes: the stages with a class candidate
// (cand_mask: an MSC stage) minus the kept pack stages. A compute pipeline has only stage bit 0. 0 = build no spec. The rest keep base's
// own stage, so the spec re-applies their pack rows.
static inline unsigned xnPackClassSpecStages(unsigned keep_mask, int is_compute, unsigned cand_mask) {
  return cand_mask & ~keep_mask & (is_compute ? 1u : 3u);
}

// 1 when an optional specialization request would only build a pipeline that xnPackAllowsSpec then refuses: every stage it wants to
// specialise (want_mask, bit 0 = MS/VS or CS, bit 1 = PS) is a base pack stage. A compute caller passes want_mask = 1 and base_has_p1 =
// 0.
static inline int xnPackShouldSkipOptSpecReq(int pack_active, int prefer_spec, int base_has_p0, int base_has_p1,
                                             unsigned want_mask) {
  const unsigned want = want_mask & 3u;
  return want && !xnPackSpecFreeMask(pack_active, prefer_spec, base_has_p0, base_has_p1, want);
}

#endif
