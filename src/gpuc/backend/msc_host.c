// msc_host.c: Runtime dlopen host for Apple Metal Shader Converter 4.0.4 (libmetalirconverter.dylib).
// Zero compile-time link dependency on the external dylib; degrades cleanly if absent.
#include "msc_host.h"
#include "xn_repo_paths.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Minimal ABI-stable C declarations matching Apple Metal Shader Converter 4.0.4 headers (metal_irconverter.h).
typedef struct {
  int version;
  struct {
    int instance_id, vertex_id;
    uint32_t output_bytes;
    bool needs_draw_params;
    void *inputs;
    size_t ninputs;
  } info;
} MscVertexInfo; // IRVersionedVSInfo, reflection version 1.0

typedef struct IRCompiler IRCompiler;
typedef struct IRObject IRObject;
typedef struct IRRootSignature IRRootSignature;
typedef struct IRMetalLibBinary IRMetalLibBinary;
typedef struct IRError IRError;
typedef struct IRShaderReflection IRShaderReflection;
typedef struct {
  uint32_t version, verts, prims, topology, payload, threads[3];
} MscMeshInfo; // IRVersionedMSInfo, reflection version 1.0

enum {
  MSC_GPU_APPLE10 = 1010,
  MSC_RS_VER_1_1 = 2,
  MSC_RS_FLAG_CBV_SRV_UAV_HEAP = (1u << 10),
  MSC_RS_FLAG_SAMPLER_HEAP     = (1u << 11),
  MSC_PARAM_CBV = 2,
  MSC_VIS_ALL   = 0,
  MSC_ROOT_DESC_DATA_STATIC_WHILE_SET = 4,
  MSC_VAL_NONE = 0,
  MSC_VAL_ALL  = ~0u,
};

typedef struct {
  uint32_t ShaderRegister;
  uint32_t RegisterSpace;
  uint32_t Flags;
} MscRootDesc1;

typedef struct {
  uint32_t ParameterType;
  union {
    struct { uint32_t NumDescriptorRanges; void *pDescriptorRanges; } DescriptorTable;
    struct { uint32_t ShaderRegister, RegisterSpace, Num32BitValues; } Constants;
    MscRootDesc1 Descriptor;
  };
  uint32_t ShaderVisibility;
} MscRootParam1;

typedef struct {
  uint32_t NumParameters;
  MscRootParam1 *pParameters;
  uint32_t NumStaticSamplers;
  void *pStaticSamplers;
  uint32_t Flags;
} MscRootSigDesc1;

typedef struct {
  uint32_t version;
  union {
    MscRootSigDesc1 desc_1_1;
    uint8_t _pad[64];
  };
} MscVersionedRS;

typedef struct {
  void *dl;
  int ok;
  IRCompiler *(*IRCompilerCreate)(void);
  void (*IRCompilerDestroy)(IRCompiler *);
  void (*IRCompilerSetMinimumGPUFamily)(IRCompiler *, int);
  void (*IRCompilerSetCompatibilityFlags)(IRCompiler *, uint32_t);
  void (*IRCompilerSetValidationFlags)(IRCompiler *, uint32_t);
  void (*IRCompilerSetGlobalRootSignature)(IRCompiler *, const IRRootSignature *);
  void (*IRCompilerSetEntryPointName)(IRCompiler *, const char *);
  void (*IRCompilerSetIntRTMask)(IRCompiler *, uint8_t);
  void (*IRCompilerSetDualSourceBlendingConfiguration)(IRCompiler *, int);
  void (*IRCompilerSetDepthFeedbackConfiguration)(IRCompiler *, int);
  IRRootSignature *(*IRRootSignatureCreateFromDescriptor)(const MscVersionedRS *, IRError **);
  void (*IRRootSignatureDestroy)(IRRootSignature *);
  IRObject *(*IRObjectCreateFromDXIL)(const uint8_t *, size_t, int);
  void (*IRObjectDestroy)(IRObject *);
  IRObject *(*IRCompilerAllocCompileAndLink)(IRCompiler *, const char *, const IRObject *, IRError **);
  int (*IRObjectGetMetalIRShaderStage)(const IRObject *);
  IRShaderReflection *(*IRShaderReflectionCreate)(void);
  void (*IRShaderReflectionDestroy)(IRShaderReflection *);
  bool (*IRObjectGetReflection)(const IRObject *, int, IRShaderReflection *);
  bool (*IRShaderReflectionCopyVertexInfo)(const IRShaderReflection *, int, MscVertexInfo *);
  bool (*IRShaderReflectionReleaseVertexInfo)(MscVertexInfo *);
  bool (*IRShaderReflectionCopyMeshInfo)(const IRShaderReflection *, int, MscMeshInfo *);
  bool (*IRShaderReflectionReleaseMeshInfo)(MscMeshInfo *);
  IRMetalLibBinary *(*IRMetalLibBinaryCreate)(void);
  void (*IRMetalLibBinaryDestroy)(IRMetalLibBinary *);
  bool (*IRObjectGetMetalLibBinary)(const IRObject *, int, IRMetalLibBinary *);
  size_t (*IRMetalLibGetBytecodeSize)(const IRMetalLibBinary *);
  size_t (*IRMetalLibGetBytecode)(const IRMetalLibBinary *, uint8_t *);
  uint32_t (*IRErrorGetCode)(const IRError *);
  const void *(*IRErrorGetPayload)(const IRError *);
  void (*IRErrorDestroy)(IRError *);
} MscApi;

static MscApi g_msc;
static pthread_once_t g_msc_once = PTHREAD_ONCE_INIT;

static void mscLoadOnce(void) {
  char repo_dylib[PATH_MAX] = "";
  const char *env_dylib = getenv("XNATIVE_MSC_DYLIB");
  const char *cands[3];
  size_t ncands = 0;
  if (env_dylib && *env_dylib) cands[ncands++] = env_dylib;
  if (xnRepoPath(repo_dylib, sizeof repo_dylib, "data/msc/libmetalirconverter.dylib"))
    cands[ncands++] = repo_dylib;
  cands[ncands++] = "data/msc/libmetalirconverter.dylib";
  void *dl = NULL;
  for (size_t i = 0; i < ncands; i++) {
    dl = dlopen(cands[i], RTLD_LOCAL | RTLD_NOW);
    if (dl) break;
  }
  if (!dl) return;
  g_msc.dl = dl;
  #define SYM(name) do { g_msc.name = dlsym(dl, #name); if (!g_msc.name) return; } while (0)
  SYM(IRCompilerCreate);
  SYM(IRCompilerDestroy);
  SYM(IRCompilerSetMinimumGPUFamily);
  SYM(IRCompilerSetCompatibilityFlags);
  SYM(IRCompilerSetValidationFlags);
  SYM(IRCompilerSetGlobalRootSignature);
  SYM(IRCompilerSetEntryPointName);
  SYM(IRCompilerSetIntRTMask);
  SYM(IRCompilerSetDualSourceBlendingConfiguration);
  SYM(IRCompilerSetDepthFeedbackConfiguration);
  SYM(IRRootSignatureCreateFromDescriptor);
  SYM(IRRootSignatureDestroy);
  SYM(IRObjectCreateFromDXIL);
  SYM(IRObjectDestroy);
  SYM(IRCompilerAllocCompileAndLink);
  SYM(IRObjectGetMetalIRShaderStage);
  SYM(IRShaderReflectionCreate);
  SYM(IRShaderReflectionDestroy);
  SYM(IRObjectGetReflection);
  SYM(IRShaderReflectionCopyVertexInfo);
  SYM(IRShaderReflectionReleaseVertexInfo);
  SYM(IRShaderReflectionCopyMeshInfo);
  SYM(IRShaderReflectionReleaseMeshInfo);
  SYM(IRMetalLibBinaryCreate);
  SYM(IRMetalLibBinaryDestroy);
  SYM(IRObjectGetMetalLibBinary);
  SYM(IRMetalLibGetBytecodeSize);
  SYM(IRMetalLibGetBytecode);
  SYM(IRErrorGetCode);
  SYM(IRErrorGetPayload);
  SYM(IRErrorDestroy);
  #undef SYM
  g_msc.ok = 1;
}

int mscAvailable(void) {
  pthread_once(&g_msc_once, mscLoadOnce);
  return g_msc.ok;
}

int mscCompileDxil(const uint8_t *dxbc, size_t dxbc_len, const MscCompileOpts *opts,
                   uint8_t **out_mlib, size_t *out_mlib_len, char why[160]) {
  if (out_mlib) *out_mlib = NULL;
  if (out_mlib_len) *out_mlib_len = 0;
  if (why) why[0] = '\0';
  if (!dxbc || !dxbc_len || !out_mlib || !out_mlib_len) {
    if (why) snprintf(why, 160, "msc: null args");
    return -1;
  }
  if (!mscAvailable()) {
    if (why) snprintf(why, 160, "msc: libmetalirconverter.dylib unavailable");
    return -2;
  }

  MscCompileOpts o = {0};
  if (opts) o = *opts;

  IRCompiler *comp = g_msc.IRCompilerCreate();
  if (!comp) { if (why) snprintf(why, 160, "msc: IRCompilerCreate failed"); return -3; }
  g_msc.IRCompilerSetMinimumGPUFamily(comp, o.gpu_family ? (int)o.gpu_family : MSC_GPU_APPLE10);
  if (o.stage == DX_STAGE_MS || o.stage == DX_STAGE_VS)
    o.compat_flags |= (1u << 4); // IRCompatibilityFlagPositionInvariance
  g_msc.IRCompilerSetCompatibilityFlags(comp, (uint32_t)o.compat_flags);
  g_msc.IRCompilerSetValidationFlags(comp, o.validate_dxil ? MSC_VAL_ALL : MSC_VAL_NONE);

  MscRootParam1 params[1];
  memset(params, 0, sizeof params);
  MscVersionedRS rsd;
  memset(&rsd, 0, sizeof rsd);
  rsd.version = MSC_RS_VER_1_1;
  rsd.desc_1_1.Flags = MSC_RS_FLAG_CBV_SRV_UAV_HEAP | (o.has_sampler_heap ? MSC_RS_FLAG_SAMPLER_HEAP : 0u);
  if (o.has_root_cbv) {
    params[0].ParameterType = MSC_PARAM_CBV;
    params[0].Descriptor.ShaderRegister = 0u;
    params[0].Descriptor.RegisterSpace = 1u;
    params[0].Descriptor.Flags = MSC_ROOT_DESC_DATA_STATIC_WHILE_SET;
    params[0].ShaderVisibility = MSC_VIS_ALL;
    rsd.desc_1_1.NumParameters = 1u;
    rsd.desc_1_1.pParameters = params;
  }
  IRError *err = NULL;
  IRRootSignature *rs = g_msc.IRRootSignatureCreateFromDescriptor(&rsd, &err);
  if (!rs) {
    if (why) snprintf(why, 160, "msc: root sig err %u", err ? g_msc.IRErrorGetCode(err) : 0u);
    if (err) g_msc.IRErrorDestroy(err);
    g_msc.IRCompilerDestroy(comp);
    return -4;
  }
  g_msc.IRCompilerSetGlobalRootSignature(comp, rs);
  if (o.stage != DX_STAGE_CS) g_msc.IRCompilerSetEntryPointName(comp, "main0");
  if (o.stage == DX_STAGE_PS) {
    g_msc.IRCompilerSetIntRTMask(comp, o.int_rt_mask);
    g_msc.IRCompilerSetDualSourceBlendingConfiguration(comp, o.dual_source_blend ? 1 : 2);
    g_msc.IRCompilerSetDepthFeedbackConfiguration(comp, o.writes_depth ? 1 : 2);
  }

  IRObject *in = g_msc.IRObjectCreateFromDXIL(dxbc, dxbc_len, 0);
  if (!in) {
    if (why) snprintf(why, 160, "msc: IRObjectCreateFromDXIL failed");
    g_msc.IRRootSignatureDestroy(rs);
    g_msc.IRCompilerDestroy(comp);
    return -5;
  }

  IRObject *out = g_msc.IRCompilerAllocCompileAndLink(comp, NULL, in, &err);
  if (!out) {
    uint32_t ec = err ? g_msc.IRErrorGetCode(err) : 0u;
    const char *msg = (err && g_msc.IRErrorGetPayload(err)) ? (const char *)g_msc.IRErrorGetPayload(err) : "";
    if (why) snprintf(why, 160, "msc: compile err %u: %.120s", ec, msg);
    if (err) g_msc.IRErrorDestroy(err);
    g_msc.IRObjectDestroy(in);
    g_msc.IRRootSignatureDestroy(rs);
    g_msc.IRCompilerDestroy(comp);
    return -6;
  }

  int st = g_msc.IRObjectGetMetalIRShaderStage(out);
  static const int stages[] = {[DX_STAGE_CS]=8, [DX_STAGE_PS]=2, [DX_STAGE_VS]=1, [DX_STAGE_MS]=5};
  bool valid = (unsigned)o.stage < sizeof stages / sizeof *stages && st == stages[o.stage];
  if (valid && o.stage == DX_STAGE_VS) {
    IRShaderReflection *r = g_msc.IRShaderReflectionCreate();
    MscVertexInfo info = {0};
    valid = r && g_msc.IRObjectGetReflection(out, st, r) &&
            g_msc.IRShaderReflectionCopyVertexInfo(r, 1, &info);
    if (valid) {
      if (o.needs_draw_params) *o.needs_draw_params = info.info.needs_draw_params;
      valid = !info.info.ninputs;
      g_msc.IRShaderReflectionReleaseVertexInfo(&info);
    }
    if (r) g_msc.IRShaderReflectionDestroy(r);
  }
  if (valid && o.stage == DX_STAGE_MS) {
    IRShaderReflection *r = g_msc.IRShaderReflectionCreate();
    MscMeshInfo info = {0};
    valid = r && g_msc.IRObjectGetReflection(out, st, r) &&
            g_msc.IRShaderReflectionCopyMeshInfo(r, 1, &info);
    if (valid) {
      valid = info.threads[0] == o.threads && info.threads[1] == 1 && info.threads[2] == 1 &&
              info.verts == o.verts && info.prims == o.prims && info.topology == o.topology && !info.payload;
      g_msc.IRShaderReflectionReleaseMeshInfo(&info);
    }
    if (r) g_msc.IRShaderReflectionDestroy(r);
  }
  if (!valid) {
    if (why) snprintf(why, 160, "msc: stage %d or reflection mismatch", st);
    g_msc.IRObjectDestroy(out);
    g_msc.IRObjectDestroy(in);
    g_msc.IRRootSignatureDestroy(rs);
    g_msc.IRCompilerDestroy(comp);
    return -9;
  }
  IRMetalLibBinary *ml = g_msc.IRMetalLibBinaryCreate();
  if (!ml || !g_msc.IRObjectGetMetalLibBinary(out, st, ml)) {
    if (why) snprintf(why, 160, "msc: GetMetalLibBinary failed");
    if (ml) g_msc.IRMetalLibBinaryDestroy(ml);
    g_msc.IRObjectDestroy(out);
    g_msc.IRObjectDestroy(in);
    g_msc.IRRootSignatureDestroy(rs);
    g_msc.IRCompilerDestroy(comp);
    return -7;
  }

  size_t mlen = g_msc.IRMetalLibGetBytecodeSize(ml);
  uint8_t *mbuf = (uint8_t *)malloc(mlen);
  if (!mbuf) {
    if (why) snprintf(why, 160, "msc: oom %zu", mlen);
    g_msc.IRMetalLibBinaryDestroy(ml);
    g_msc.IRObjectDestroy(out);
    g_msc.IRObjectDestroy(in);
    g_msc.IRRootSignatureDestroy(rs);
    g_msc.IRCompilerDestroy(comp);
    return -8;
  }
  g_msc.IRMetalLibGetBytecode(ml, mbuf);
  g_msc.IRMetalLibBinaryDestroy(ml);
  g_msc.IRObjectDestroy(out);
  g_msc.IRObjectDestroy(in);
  g_msc.IRRootSignatureDestroy(rs);
  g_msc.IRCompilerDestroy(comp);

  *out_mlib = mbuf;
  *out_mlib_len = mlen;
  return 0;
}
