// Turns FSSM reflection into GfxConfig.reflect: masks the VS fetch-shader bit 10 and emits the low 32 bits of the descriptor heap bases for rt=5/6.
#ifndef XNATIVE_GFX_FSSM_ADAPTER_H
#define XNATIVE_GFX_FSSM_ADAPTER_H

#include <stddef.h>
#include <stdint.h>
#include "gfx.h"
#include "fssm_reflect.h"

#ifdef __cplusplus
extern "C" {
#endif

// Console RDNA2 shaders with rt=5 / rt=6 pair s[ud] with s_mov_b32 s_hi, 0 and expect the LOW 32 bits of the descriptor heap VA (the high 32 bits
// travel in gpuEnv.addr_hi[0..1]).
enum {
  GFX_SRC_VIEW_LO    = GFX_SRC_VIEW_HI,
  GFX_SRC_SAMPLER_LO = GFX_SRC_SAMPLER_HI
};

// Optional counters, passed as `GfxConfig.ctx` (or NULL).
typedef struct {
  uint32_t    parsed_ok;
  uint32_t    parsed_err;
  uint32_t    vs_fetch_masked;
  uint32_t    rt5_seen;
  uint32_t    rt6_seen;
  uint32_t    spilled_root_seen;
  FssmErr     last_err;
  char        last_why[160];
  FssmReflect last_reflect;
} GfxFssmAdapterCtx;

// Mask the upper 16 bits of FSSM header+0x24 (`user_words_raw`), stripping VS fetch-shader bit 10 (0x400).
static inline uint32_t gfxFssmMaskUserWords(uint32_t w24_hi16) {
  return w24_hi16 & 0xffu;
}

// A `GfxConfig.reflect` callback: parses a console DXBC/XBCH/FSSM shader container with `fssm_reflect_parse` + `fssm_build_bind_map`, masks VS
// fetch-shader bit 10 if unmasked on `refl`, and populates `map`. Returns 1 on success, 0 on error (never crashes on corrupt containers).
int gfxFssmReflectAdapter(void *ctx, const void *guest, size_t bytes,
                          const ShaderReflect *refl, GfxBindMap *map);

#ifdef __cplusplus
}
#endif

#endif
