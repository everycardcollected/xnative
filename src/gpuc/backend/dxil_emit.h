// dxil_emit.h: Direct V2Func + BindPlan -> DXIL SM 6.6 -> Apple Metal Shader Converter 4.0.4 backend.
#ifndef XNATIVE_GPUC_DXIL_EMIT_H
#define XNATIVE_GPUC_DXIL_EMIT_H

#include "dxil_abi.h"
#include "../v2/v2.h"
#include "../v2/access2.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Extra budget for a single guest wave above the normal compute live cap.
// Each cross-half operation in the split schedule needs threadgroup scratch
// and synchronization. Discount sparse exchanges in branch-heavy programs.
static inline int dxPairExchangeBudget(unsigned live, unsigned lds_bytes,
                                       unsigned exchanges, unsigned blocks) {
  if (live > 192u || 3ull * exchanges < blocks) return 0;
  // A large guest LDS allocation competes with exchange scratch even at
  // moderate exchange counts. Allow one extra band of eight live values.
  if (lds_bytes >= 1024u && live <= 64u) return exchanges >= 32u;
  return lds_bytes <= 4u && exchanges >= 128u;
}

// Lower eligible compute (cs_6_6) or pixel (ps_6_6) V2Func + BindPlan to DXIL SM 6.6 and compile via Apple MSC 4.0.4.
// Optional `vp` supplies observed runtime float/uint/sint view classes for exact typed-view lowering.
// Optional `reflect_out` receives pixel/compute reflection fields (attr_read_*, attr_width_a, targets_written, etc.).
// Returns GPU2_OK (0) on success (*out_mlib owned by caller), GPU2_FALLBACK (1) if unsupported.
int gpuc2EmitDxilEx(const V2Func *fn, const BindPlan *bp, const VariantProof *vp,
                    gpuReflect *reflect_out,
                    uint8_t **out_mlib, size_t *out_mlib_len,
                    DxilAbi *abi_out, char why[160]);
// Test-only observation hooks (NULL in production; nothing in the runtime sets them). Not thread-safe: tests only.
//   gpuc2DxilTypedTap: once per lowered typed-buffer format site (buffer/tbuffer _load/_store_format_*): its path
//                      (GPUC2_TB_*), the MTBUF instruction format (GPUC2_TB_FMT_RUNTIME when it comes from the V#),
//                      the component count and whether it is a store.
//   gpuc2DxilBlobTap:  the serialized DXIL container, before MSC. A nonzero return skips MSC (the emit then fails
//                      with "blob tap"), for fast DXIL-only corpus diffs.
enum { GPUC2_TB_MTBUF = 0, GPUC2_TB_DYN = 1, GPUC2_TB_SLOT_SPEC = 2, GPUC2_TB_SLOT_RT = 3, GPUC2_TB_D16 = 4 };
#define GPUC2_TB_FMT_RUNTIME 0xffu
extern void (*gpuc2DxilTypedTap)(unsigned path, unsigned fmt, unsigned cnt, int store);
extern int (*gpuc2DxilBlobTap)(const uint8_t *dxil, size_t n);
//   gpuc2DxilSharedTap: once per step that both halves of a lane pair (n, n+32) share. gpuc2DxilShareAll: the fault of
//                      before 29 Dec 2026 (every scalar step is shared), planted by tests/unit/test_lane_pairs.c.
extern void (*gpuc2DxilSharedTap)(const V2Func *fn, const V2Inst *in);
extern void (*gpuc2DxilFuncTap)(const V2Func *fn);   // once per program that reaches the emitter, before anything is written (tests/unit/test_halves.c, test_alone.c)
extern void (*gpuc2TextFuncTap)(const V2Func *fn);   // the same for the Metal text with bound slots, right before it is written (gpuc2.c; tests/unit/test_join.c)
extern int gpuc2DxilShareAll;
int gpuc2EmitDxil(const V2Func *fn, const BindPlan *bp, const VariantProof *vp,
                  uint8_t **out_mlib, size_t *out_mlib_len,
                  DxilAbi *abi_out, char why[160]);

#ifdef __cplusplus
}
#endif

#endif
