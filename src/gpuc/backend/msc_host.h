// msc_host.h: Runtime loader & compiler host for Apple Metal Shader Converter (libmetalirconverter.dylib).
// Compiles validated SM 6.6 DXBC/DXIL bytecode into Metal 4 AIR metallib using Apple's official universal ARM64 library.
#ifndef XNATIVE_GPUC_MSC_HOST_H
#define XNATIVE_GPUC_MSC_HOST_H

#include "dxil_bc.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint32_t gpu_family;       // 0 = default Apple10 (1010)
  uint64_t compat_flags;     // IRCompatibilityFlags bitmask (0 = fast/minimal)
  uint32_t validate_dxil;    // 1 = IRCompilerValidationFlagAll, 0 = IRCompilerValidationFlagNone
  uint32_t has_sampler_heap; // 1 = add IRRootSignatureFlagSAMPLERHeapDirectlyIndexed
  uint32_t has_root_cbv;     // 1 = add root CBV at b0, space1 (top-level argbuf word 0 = GPU VA)
  DxStage stage;
  uint8_t *needs_draw_params; // optional VS reflection output
  uint32_t threads, verts, prims, topology; // expected mesh reflection
  uint8_t  int_rt_mask;      // uint8 bit per RT for IRCompilerSetIntRTMask (uintTargets | sintTargets)
  uint8_t  dual_source_blend;// 1 = ForceEnabled, 0 = ForceDisabled
  uint8_t  writes_depth;     // 1 = ForceEnabled, 0 = ForceDisabled
} MscCompileOpts;

// Returns 1 if libmetalirconverter.dylib is loaded and ready, 0 otherwise.
int mscAvailable(void);

// Compile DXBC container (containing DXIL SM 6.x bitcode) into Metal 4 metallib bytecode.
// Caller owns *out_mlib (free with free()). Returns 0 on success, nonzero on failure.
int mscCompileDxil(const uint8_t *dxbc, size_t dxbc_len, const MscCompileOpts *opts,
                   uint8_t **out_mlib, size_t *out_mlib_len, char why[160]);

#ifdef __cplusplus
}
#endif

#endif
