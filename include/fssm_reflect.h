// Reads the root bindings out of an FSSM shader container and turns them into a GfxBindMap (GfxConfig.reflect).
#ifndef FSSM_REFLECT_H
#define FSSM_REFLECT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  FSSM_MAX_USER_WORDS     = 128u,
  FSSM_MAX_PARAMS         = 64u,
  FSSM_MAX_STATIC_SAMPLERS = 64u,
  FSSM_MAX_UNCOMPRESSED   = 16u * 1024u * 1024u
};

typedef enum {
  FSSM_OK = 0,
  FSSM_ERR_BAD_ARG,
  FSSM_ERR_NOT_DXBC,
  FSSM_ERR_BAD_DXBC,
  FSSM_ERR_NO_XBCH,
  FSSM_ERR_INFLATE,
  FSSM_ERR_NOT_FSSM,
  FSSM_ERR_NO_STAGE,
  FSSM_ERR_UNKNOWN_STAGE,
  FSSM_ERR_BAD_CODE_RANGE,
  FSSM_ERR_BAD_TABLE_RANGE,
  FSSM_ERR_UNKNOWN_ROOT_TYPE,
  FSSM_ERR_BAD_ENTRY,
  FSSM_ERR_OVERLAP,
  FSSM_ERR_LIMIT_EXCEEDED,
  FSSM_ERR_SPILLED_ROOT
} FssmErr;

typedef enum {
  FSSM_STAGE_UNKNOWN = 0,
  FSSM_STAGE_COMPUTE,
  FSSM_STAGE_VERTEX,
  FSSM_STAGE_PIXEL,
  FSSM_STAGE_MESH
} FssmStage;

// FSSM root-parameter types observed in console shaders.
typedef enum {
  FSSM_RT_CONSTANTS     = 0,  // 32-bit root constants (sgprs = dword count, slot = root param index)
  FSSM_RT_ROOT_DESC     = 1,  // 64-bit root CBV/SRV/UAV GPU VA (sgprs = 2, slot = root param index)
  FSSM_RT_DESC_TABLE    = 3,  // 32-bit descriptor table base VA (sgprs = 1, slot = root param index)
  FSSM_RT_STATIC_SAMPLER = 4, // Static sampler binding (sgprs = 0, ud = 0, slot = sampler index)
  FSSM_RT_VIEW_HEAP     = 5,  // 32-bit CBV/SRV/UAV heap base VA (sgprs = 1, slot = 0; high bits via addr_hi[0])
  FSSM_RT_SAMPLER_HEAP  = 6   // 32-bit Sampler heap base VA (sgprs = 1, slot = 0; high bits via addr_hi[1])
} FssmRootType;

typedef struct {
  uint32_t root_type;    // FssmRootType (0, 1, 3, 5, 6)
  uint32_t sgprs;        // Number of 32-bit user-data words occupied
  uint32_t reg_index;    // First observed shader register index (e+0x0c)
  uint32_t desc_count;   // Number of raw FSSM table rows merged into this param (>1 for descriptor tables)
  uint8_t  user_data;    // Starting user-data word index (0..127)
  uint8_t  slot;         // D3D12 root signature parameter index (0 for heap bases)
} FssmParam;

typedef struct {
  uint32_t reg_index;    // Shader sampler register index (e+0x0c)
  uint8_t  slot;         // Static sampler slot index (e+0x11)
} FssmStaticSampler;

typedef struct {
  FssmStage stage;
  uint32_t  stage_bytes;       // bytes available from the stage header through the end of the payload
  uint32_t  ps_db_control;     // pixel: DB_SHADER_CONTROL at header+0x19c; 0 when the header ends before it
  uint32_t  stage_id;          // Raw stage ID at header +0x50 (0x20306 CS, 0x20004 VS, 0x20105 PS, 0x20607 MS)
  uint32_t  stage_slot_offset; // Payload offset of active stage pointer (0x28 VS, 0x30 PS, 0x48 MS, 0x60 CS)
  uint16_t  user_words;        // Masked user-data dword count: (header+0x24 >> 16) & 0xff
  uint16_t  user_words_raw;    // Unmasked upper 16 bits of header+0x24 (bit 10 = 0x400 set on VS with fetch shader)
  uint8_t   wave32;            // 1 if wave32 (header+0x24 & 0x20)
  uint8_t   has_fetch_shader;  // 1 if VS uses fetch-shader / vertex-buffer table (bit 0x04000004 in header+0x24)
  uint8_t   fetch_sgpr;        // Starting SGPR of s_swappc_b64 fetch shader pair (usually 4 -> s[4:5])
  uint8_t   has_rts0;          // 1 if container carries an embedded RTS0 root signature chunk
  uint8_t   rsrc2_user_sgprs;  // Compute only: (COMPUTE_PGM_RSRC2 >> 1) & 31
  uint8_t   is_spilled_root;   // 1 if compute user_words > rsrc2_user_sgprs (spilled root table at s[0:1], ud >= 16)
  uint32_t  vertex_input_count;// VS with fetch shader: input element count at header+0x128
  uint32_t  raw_entry_count;   // Total raw 20-byte entries in FSSM root-param table
  uint32_t  nparams;           // Deduplicated non-static-sampler entries in params[]
  uint32_t  nstatic_samplers;  // Deduplicated static sampler entries in static_samplers[]
  FssmParam         params[FSSM_MAX_PARAMS];
  FssmStaticSampler static_samplers[FSSM_MAX_STATIC_SAMPLERS];
} FssmReflect;

// Binary-identical to include/gfx.h (GFX_SRC_*, GfxBindWord, GfxBindMap).
enum {
  FSSM_GFX_SRC_ZERO       = 0,
  FSSM_GFX_SRC_CONST      = 1,
  FSSM_GFX_SRC_VA_LO      = 2,
  FSSM_GFX_SRC_VA_HI      = 3,
  FSSM_GFX_SRC_TABLE      = 4,
  FSSM_GFX_SRC_VIEW_HI    = 5, // console RDNA2 rt=5 expects the LOW 32 bits of the view heap VA
  FSSM_GFX_SRC_SAMPLER_HI = 6, // console RDNA2 rt=6 expects the LOW 32 bits of the sampler heap VA
  FSSM_GFX_SRC_VB_LO      = 7,
  FSSM_GFX_SRC_VB_HI      = 8
};

typedef struct {
  uint8_t  src;
  uint8_t  param;
  uint16_t index;
} FssmBindWord;

typedef struct {
  uint32_t     n;
  FssmBindWord w[FSSM_MAX_USER_WORDS];
} FssmBindMap;

// Parse a console DXBC/XBCH/FSSM shader container into `out`.
// `why` is optional (may be NULL); on error, filled with a short diagnostic string.
FssmErr fssm_reflect_parse(const void *container, size_t bytes, FssmReflect *out, char why[160]);

// Convert parsed FssmReflect into a GfxBindMap-compatible binding table.
// If `expected_words` == 0, uses `r->user_words` (full user-data layout, including spilled ud >= 16).
// If `expected_words` > 0, validates `expected_words <= FSSM_MAX_USER_WORDS` and that all mapped words fit
// (returning FSSM_ERR_SPILLED_ROOT if `r->is_spilled_root` and `expected_words < r->user_words`).
FssmErr fssm_build_bind_map(const FssmReflect *r, uint32_t expected_words, FssmBindMap *map);

// Human-readable names for diagnostics.
const char *fssm_err_name(FssmErr err);

#ifdef __cplusplus
}
#endif

#endif
