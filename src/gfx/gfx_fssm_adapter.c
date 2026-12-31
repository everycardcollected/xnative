// FSSM reflection for GfxConfig.reflect,
// with VS fetch-shader bit-10 masking and rt=5/6 low-32-bit descriptor heap base emission.
#include "gfx_fssm_adapter.h"

#include <stdio.h>
#include <string.h>

// FssmBindMap and GfxBindMap have the same layout and values.
_Static_assert(FSSM_GFX_SRC_ZERO       == GFX_SRC_ZERO,       "SRC_ZERO mismatch");
_Static_assert(FSSM_GFX_SRC_CONST      == GFX_SRC_CONST,      "SRC_CONST mismatch");
_Static_assert(FSSM_GFX_SRC_VA_LO      == GFX_SRC_VA_LO,      "SRC_VA_LO mismatch");
_Static_assert(FSSM_GFX_SRC_VA_HI      == GFX_SRC_VA_HI,      "SRC_VA_HI mismatch");
_Static_assert(FSSM_GFX_SRC_TABLE      == GFX_SRC_TABLE,      "SRC_TABLE mismatch");
_Static_assert(FSSM_GFX_SRC_VIEW_HI    == GFX_SRC_VIEW_LO,    "SRC_VIEW_LO mismatch");
_Static_assert(FSSM_GFX_SRC_SAMPLER_HI == GFX_SRC_SAMPLER_LO, "SRC_SAMPLER_LO mismatch");
_Static_assert(FSSM_GFX_SRC_VB_LO      == GFX_SRC_VB_LO,      "SRC_VB_LO mismatch");
_Static_assert(FSSM_GFX_SRC_VB_HI      == GFX_SRC_VB_HI,      "SRC_VB_HI mismatch");

int gfxFssmReflectAdapter(void *ctx, const void *guest, size_t bytes,
                          const ShaderReflect *refl, GfxBindMap *map) {
  GfxFssmAdapterCtx *st = (GfxFssmAdapterCtx *)ctx;
  if (!guest || !bytes || !map) {
    if (st) {
      st->parsed_err++;
      st->last_err = FSSM_ERR_BAD_ARG;
      snprintf(st->last_why, sizeof st->last_why, "null argument");
    }
    return 0;
  }

  FssmReflect fr;
  char why[160] = { 0 };
  FssmErr err = fssm_reflect_parse(guest, bytes, &fr, why);
  if (err != FSSM_OK) {
    if (st) {
      st->parsed_err++;
      st->last_err = err;
      memcpy(st->last_why, why, sizeof st->last_why);
    }
    return 0;
  }

  // VS containers with input layouts set bit 10 (0x400) in header+0x24 >> 16.
  // If a shader compiler passes raw `user_words` (e.g. 1032..1039), mask with & 0xff.
  uint32_t want = 0;
  int masked_vs = 0;
  if (refl && refl->user_words != 0u) {
    if (fr.has_fetch_shader && (refl->user_words & 0x0400u) != 0u) {
      want = gfxFssmMaskUserWords(refl->user_words);
      masked_vs = 1;
    } else {
      want = refl->user_words;
    }
  }

  FssmBindMap fm;
  err = fssm_build_bind_map(&fr, want, &fm);
  if (err != FSSM_OK) {
    if (st) {
      st->parsed_err++;
      st->last_err = err;
      snprintf(st->last_why, sizeof st->last_why, "fssm_build_bind_map: %s", fssm_err_name(err));
    }
    return (err == FSSM_ERR_SPILLED_ROOT) ? -1 : 0;
  }

  memset(map, 0, sizeof *map);
  map->n = fm.n;
  for (uint32_t i = 0; i < fm.n; i++) {
    map->w[i].src   = fm.w[i].src;
    map->w[i].param = fm.w[i].param;
    map->w[i].index = fm.w[i].index;
  }

  if (st) {
    st->parsed_ok++;
    st->last_err     = FSSM_OK;
    st->last_why[0]  = '\0';
    st->last_reflect = fr;
    if (fr.has_fetch_shader || masked_vs) st->vs_fetch_masked++;
    if (fr.is_spilled_root) st->spilled_root_seen++;
    for (uint32_t i = 0; i < fr.nparams; i++) {
      if (fr.params[i].root_type == FSSM_RT_VIEW_HEAP)    st->rt5_seen++;
      if (fr.params[i].root_type == FSSM_RT_SAMPLER_HEAP) st->rt6_seen++;
    }
  }
  return 1;
}
