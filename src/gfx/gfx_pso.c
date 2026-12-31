// gfx_pso.c: root signatures (RTS0), binding maps, pipelines, command signatures.
#pragma clang diagnostic ignored "-Wunused-parameter"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <strings.h>
#include <ctype.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <pthread/qos.h>
#include <dispatch/dispatch.h>
#include "xn_match.h"
#include "gfx_internal.h"
#include "xn_alarm.h"
#include "xn_between.h"
void gfxDrawLeftOut(const GfxPso *p, const char *kind, uint64_t n) {
  const uint64_t *h = p && p->lazy ? p->lazy->desc.guest_hash : NULL;
  if (!h) xnAlarmBad(XN_ALARM_DRAW_LEFT_OUT, kind, n, "shaders not known");
  else if (p->compute) xnAlarmBad(XN_ALARM_DRAW_LEFT_OUT, kind, n, "compute %016llx", (unsigned long long)h[2]);
  else xnAlarmBad(XN_ALARM_DRAW_LEFT_OUT, kind, n, "%s %016llx pixel %016llx", p->mesh ? "mesh" : "vertex", (unsigned long long)h[0], (unsigned long long)h[1]);
}
#include "gfx_blob.h"
#include "../gpuc/decode.h"
#include "gfx_native_bind.h"
#include "xn_worklist.h"
#include "../gpuc/backend/dxil_abi.h"
#include "xn_pack_file.h"
#include "gfx_front.h"
#include "exec_dev.h"
#include "xn_mc2rec.h"
#include "fssm_reflect.h"
#include "gpuc_build_id.h"
#include "xn_repo_paths.h"
#include "xn_prof.h"
#include "xn_waketrace.h"
#include "xn_audit.h"   // R86-45
#include "xn_prod_defaults.h"   // R86-31
#include "exec_pack_pref.h"   // R86-55
#include "exec_rt_prebuild.h"  // xnHwRtMode
#include "xn_rt_shaders.h"
#include "gfx_exact_samp.h"
#include "xn_helper_pixels.h"
#include "xn_short_pixels.h"
#include "xn_branch_text.h"
#include "xn_half_pairs.h"
#include "xn_lean_geometry.h"
#include "xn_one_lane.h"
#include "xn_group_list.h"
#include "xn_soft_f64.h"
#include "xn_heavy.h"
#include "xn_rounds.h"
#include "xn_tex_fence.h"
#include "xn_grid_shaders.h"

// ---- SHA-256 (FIPS 180-4), for pipeline keys ----
typedef struct { uint32_t h[8]; uint64_t n; uint8_t b[64]; } Sha;
static uint32_t ror(uint32_t v, int s) { return v >> s | v << (32 - s); }
static void shaBlock(Sha *s, const uint8_t *p) {
  static const uint32_t k[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
    0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
    0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
  uint32_t w[64], v[8];
  for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4*i] << 24 | (uint32_t)p[4*i+1] << 16 | (uint32_t)p[4*i+2] << 8 | p[4*i+3];
  for (int i = 16; i < 64; i++) w[i] = w[i-16] + w[i-7] + (ror(w[i-15],7) ^ ror(w[i-15],18) ^ w[i-15] >> 3) + (ror(w[i-2],17) ^ ror(w[i-2],19) ^ w[i-2] >> 10);
  memcpy(v, s->h, 32);
  for (int i = 0; i < 64; i++) {
    uint32_t a = v[7] + (ror(v[4],6) ^ ror(v[4],11) ^ ror(v[4],25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
    uint32_t b = (ror(v[0],2) ^ ror(v[0],13) ^ ror(v[0],22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
    memmove(v + 1, v, 28); v[4] += a; v[0] = a + b;
  }
  for (int i = 0; i < 8; i++) s->h[i] += v[i];
}
static void shaInit(Sha *s) {
  *s = (Sha){.h = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19}};
}
static void shaAdd(Sha *s, const void *d, size_t n) {
  const uint8_t *p = d;
  while (n) {
    size_t at = s->n & 63, k = 64 - at < n ? 64 - at : n;
    memcpy(s->b + at, p, k); s->n += k; p += k; n -= k;
    if (!(s->n & 63)) shaBlock(s, s->b);
  }
}
static void shaEnd(Sha *s, uint8_t out[32]) {
  uint64_t bits = s->n * 8; uint8_t z = 0x80, len[8];
  shaAdd(s, &z, 1); z = 0;
  while ((s->n & 63) != 56) shaAdd(s, &z, 1);
  for (int i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (56 - 8 * i));
  shaAdd(s, len, 8);
  for (int i = 0; i < 32; i++) out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i & 3)));
}

// ---- root signature container ----
static int u32At(const uint8_t *b, size_t n, uint64_t at, uint32_t *v) { if (at > n || n - at < 4) return 0; memcpy(v, b + at, 4); return 1; }
#define TAG4(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

static void rsDestroy(GfxObj *o) { free(o); }
static const ID3D12RootSignatureVtbl rvt = {GFX_VT_CHILD};

HRESULT gfxCreateRootSig(void *This, UINT node, const void *blob, SIZE_T len, REFIID id, void **out) {
  static const char W[] = "ID3D12Device::CreateRootSignature";
  GfxDevice *d = This;
  const uint8_t *b = blob, *p = NULL; size_t n = 0;
  uint32_t v, parts, ver, np, pat, ns, sat, flags, cost = 0;
  if (!out) return S_FALSE;
  *out = NULL;
  if (!b || node > 1 || !u32At(b, len, 0, &v) || v != TAG4('D','X','B','C') || !u32At(b, len, 28, &parts) || parts > 64)
    return gfxRefuse(d, E_INVALIDARG, W, "not a DXBC container");
  for (uint32_t i = 0; i < parts; i++) {
    uint32_t at, tag, sz;
    if (!u32At(b, len, 32 + 4ull * i, &at) || !u32At(b, len, at, &tag) || !u32At(b, len, at + 4ull, &sz) || sz > len - at - 8)
      return gfxRefuse(d, E_INVALIDARG, W, "truncated container");
    if (tag == TAG4('R','T','S','0')) { p = b + at + 8; n = sz; }
  }
  if (!p) return gfxRefuse(d, E_INVALIDARG, W, "no RTS0 part");
  if (!u32At(p, n, 0, &ver) || !u32At(p, n, 4, &np) || !u32At(p, n, 8, &pat) || !u32At(p, n, 12, &ns) || !u32At(p, n, 16, &sat) || !u32At(p, n, 20, &flags))
    return gfxRefuse(d, E_INVALIDARG, W, "truncated RTS0");
  if (ver != 1 && ver != 2) return gfxRefuse(d, E_NOTIMPL, W, "root signature version %u", ver);
  if (np > GFX_MAX_PARAMS || ns > 2048 || (ns && (sat > n || (n - sat) / 52 < ns))) return gfxRefuse(d, E_INVALIDARG, W, "bad counts");
  if (flags & ~0xFFFu) return gfxRefuse(d, E_NOTIMPL, W, "flags %x", flags);
  GfxRootSig *rs = calloc(1, sizeof *rs);
  if (!rs) return E_OUTOFMEMORY;
  HRESULT hr = S_OK;
  for (uint32_t i = 0; i < np && hr == S_OK; i++) {
    uint32_t ty, vis, at, x, y, z;
    if (!u32At(p, n, pat + 12ull * i, &ty) || !u32At(p, n, pat + 12ull * i + 4, &vis) || !u32At(p, n, pat + 12ull * i + 8, &at) || vis > 7) {
      hr = gfxRefuse(d, E_INVALIDARG, W, "parameter %u", i); break; }
    rs->p[i].type = (uint8_t)ty;
    if (ty == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      cost += 1;
      uint32_t rsz = ver == 2 ? 24 : 20, samp = 0, view = 0;
      if (!u32At(p, n, at, &x) || !u32At(p, n, at + 4ull, &y) || !x || (x && (y > n || (n - y) / rsz < x))) { hr = gfxRefuse(d, E_INVALIDARG, W, "table %u", i); break; }
      for (uint32_t k = 0; k < x; k++) { u32At(p, n, y + (uint64_t)k * rsz, &z); if (z > 3) hr = E_INVALIDARG; if (z == 3) samp = 1; else view = 1; }
      if (hr != S_OK || (samp && view)) { hr = gfxRefuse(d, E_INVALIDARG, W, "table %u range types", i); break; }
      rs->p[i].consts = (uint16_t)samp;       // tables: 1 = sampler table
    } else if (ty == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
      if (!u32At(p, n, at + 8ull, &x) || !x || x > GFX_MAX_CONSTS) { hr = gfxRefuse(d, E_INVALIDARG, W, "constants %u", i); break; }
      rs->p[i].consts = (uint16_t)x; cost += x;
    } else if (ty <= D3D12_ROOT_PARAMETER_TYPE_UAV) {
      if (!u32At(p, n, at + 4ull, &x)) { hr = gfxRefuse(d, E_INVALIDARG, W, "descriptor %u", i); break; }
      cost += 2;
    } else hr = gfxRefuse(d, E_NOTIMPL, W, "parameter type %u", ty);
  }
  if (hr == S_OK && cost > 64) hr = gfxRefuse(d, E_INVALIDARG, W, "cost %u exceeds 64 dwords", cost);
  if (hr != S_OK) { free(rs); return hr; }
  rs->nparams = np; rs->nstatic = ns; rs->flags = flags;
  Sha s; shaInit(&s); shaAdd(&s, p, n); shaEnd(&s, rs->key);
  gfxObjInit(&rs->o, d, K_ROOTSIG, &rvt, rsDestroy);
  return gfxObjOut(&rs->o, id, out);
}

HRESULT gfxSerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC *p, void **blob, size_t *bytes) {
  if (!p || !blob || !bytes || p->NumParameters > GFX_MAX_PARAMS) return E_INVALIDARG;
  uint32_t ranges = 0, total;
  for (UINT i = 0; i < p->NumParameters; i++)
    if (!p->pParameters[i].ParameterType) ranges += p->pParameters[i].DescriptorTable.NumDescriptorRanges;
  total = 44 + 24 + p->NumParameters * (12 + 12) + ranges * 20 + p->NumStaticSamplers * 52;
  uint8_t *b = calloc(1, total);
  if (!b) return E_OUTOFMEMORY;
  uint32_t head[11] = {TAG4('D','X','B','C'), 0, 0, 0, 0, 1, total, 1, 36, TAG4('R','T','S','0'), total - 44};
  memcpy(b, head, 44);
  uint8_t *r = b + 44;
  uint32_t at = 24 + p->NumParameters * 12, h[6] = {1, p->NumParameters, 24, p->NumStaticSamplers, total - 44 - p->NumStaticSamplers * 52, p->Flags};
  memcpy(r, h, 24);
  for (UINT i = 0; i < p->NumParameters; i++) {
    const D3D12_ROOT_PARAMETER *q = &p->pParameters[i];
    uint32_t e[3] = {q->ParameterType, q->ShaderVisibility, at};
    memcpy(r + 24 + 12 * i, e, 12);
    if (q->ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      uint32_t t[2] = {q->DescriptorTable.NumDescriptorRanges, at + 8};
      memcpy(r + at, t, 8); at += 8;
      memcpy(r + at, q->DescriptorTable.pDescriptorRanges, t[0] * 20); at += t[0] * 20;
    } else { memcpy(r + at, &q->Constants, 12); at += 12; }
  }
  if (p->NumStaticSamplers) memcpy(r + h[4], p->pStaticSamplers, p->NumStaticSamplers * 52);
  *blob = b; *bytes = total;
  return S_OK;
}

// ---- binding maps ----
// Default: parameters in order (constants, 64-bit VAs, 32-bit table VAs), then heap high words, then the vertex table VA.
static int defaultMap(const GfxRootSig *rs, int vertex, GfxBindMap *m) {
  uint32_t n = 0;
#define W_(...) do { if (n == GFX_MAX_USER) return 0; m->w[n++] = (GfxBindWord){__VA_ARGS__}; } while (0)
  for (uint32_t i = 0; i < rs->nparams; i++) {
    uint8_t k = (uint8_t)i;
    if (rs->p[i].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) for (uint16_t c = 0; c < rs->p[i].consts; c++) W_(GFX_SRC_CONST, k, c);
    else if (rs->p[i].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) W_(GFX_SRC_TABLE, k, 0);
    else { W_(GFX_SRC_VA_LO, k, 0); W_(GFX_SRC_VA_HI, k, 0); }
  }
  W_(GFX_SRC_VIEW_HI, 0, 0); W_(GFX_SRC_SAMPLER_HI, 0, 0);
  if (vertex) { W_(GFX_SRC_VB_LO, 0, 0); W_(GFX_SRC_VB_HI, 0, 0); }
#undef W_
  m->n = n;
  return 1;
}
static int mapOk(const GfxRootSig *rs, const GfxBindMap *m) {
  if (m->n > GFX_MAX_USER) return 0;
  for (uint32_t i = 0; i < m->n; i++) {
    GfxBindWord w = m->w[i];
    if (w.src > GFX_SRC_VB_HI) return 0;
    if (w.src < GFX_SRC_CONST || w.src > GFX_SRC_TABLE) continue;
    if (w.param >= rs->nparams) return 0;
    uint8_t t = rs->p[w.param].type;
    if (w.src == GFX_SRC_CONST ? t != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS || w.index >= rs->p[w.param].consts
        : w.src == GFX_SRC_TABLE ? t != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE : t < D3D12_ROOT_PARAMETER_TYPE_CBV) return 0;
  }
  return 1;
}

// ---- pipelines ----
static void sibUnindex(GfxPso *p);   // R86-3 (P4)
static _Thread_local int tls_live;   // gfx_pso_live.inc builds a pipeline with a shader of another build
static int liveStage(ShaderStage want, const ShaderCompileOpts *opt, const D3D12_SHADER_BYTECODE *code, char sc_path[640]);
static void liveNote(GfxPso *p);
static int sibTryPin(GfxPso *s);
static void clsDeferDestroy(GfxPso *p);   // W14-C
static void psoDestroy(GfxObj *o) {
  GfxPso *p = (GfxPso *)o; GfxDevice *d = o->dev;
  sibUnindex(p);   // first: the sibling index may still hand this PSO out until it is unlinked (sibTryPin)
  clsDeferDestroy(p);   // W14-C: unlink & free any deferred .st.classes payloads before tearing down p->lazy
  gfxNbUnregisterPso(d, p);
  gfxLock(d);
  if (p->h) execReleaseAfterQueued(d->exec, p->h);
  if (p->h_rect) execReleaseAfterQueued(d->exec, p->h_rect);
  for (unsigned i = 0; i < 2; i++) if (p->stippled[i]) execReleaseAfterQueued(d->exec, p->stippled[i]);
  for (unsigned i = 0; i < 4; i++) if (p->mask_first[i / 2][i % 2]) execReleaseAfterQueued(d->exec, p->mask_first[i / 2][i % 2]);
  for (unsigned i = 0; i < 2; i++) {
    if (p->live_orig[i]) execReleaseAfterQueued(d->exec, p->live_orig[i]);
    if (p->live_old[i]) execReleaseAfterQueued(d->exec, p->live_old[i]);
  }
  gfxUnlock(d);
  if (p->lazy) {
    for (GfxPso *v = p->lazy->formats, *next; v; v = next) {
      next = v->lazy->next_format;
      gfxRelease(v);
    }
    for (int i = 0; i < 3; i++) gfxBlobRelease(p->lazy->blob[i]);
    pthread_mutex_destroy(&p->lazy->mu);
    free(p->lazy);
    gfxBlobPsoLive(-1);
  }
  if (p->rs) gfxLifeDrop(&p->rs->o);
  free(p);
}
static HRESULT cachedBlob(void *t, void **o) {
  if (o) *o = NULL;
  return gfxRefuse(((GfxObj *)t)->dev, E_NOTIMPL, "ID3D12PipelineState::GetCachedBlob", "not implemented");
}
static const ID3D12PipelineStateVtbl pvt = {GFX_VT_CHILD, cachedBlob};

// Map VS DXBC ISG1 rows (SemanticName + SemanticIndex) to D3D12_INPUT_LAYOUT_DESC element indices.
static void buildVfetchMap(const D3D12_SHADER_BYTECODE *vs, const D3D12_INPUT_LAYOUT_DESC *il, ShaderCompileOpts *opt) {
  if (!vs || !vs->pShaderBytecode || vs->BytecodeLength < 32 || !il) return;
  const uint8_t *b = (const uint8_t *)vs->pShaderBytecode;
  size_t n = vs->BytecodeLength;
  uint32_t magic = 0, parts = 0;
  if (!u32At(b, n, 0, &magic) || magic != TAG4('D','X','B','C') || !u32At(b, n, 28, &parts) || xnAlarmLimit("shader file parts, no vertex map", parts, 64) < parts) return;
  for (uint32_t i = 0; i < 32; i++) opt->vfetch_slot[i] = 0xffu;
  opt->has_vfetch_map = 1;
  for (uint32_t pi = 0; pi < parts; pi++) {
    uint32_t at = 0, tag = 0, sz = 0;
    if (!u32At(b, n, 32 + 4ull * pi, &at) || !u32At(b, n, at, &tag) || !u32At(b, n, at + 4ull, &sz) || sz > n - at - 8) continue;
    int is_isg1 = (tag == TAG4('I','S','G','1'));
    int is_isgn = (tag == TAG4('I','S','G','N'));
    if (!is_isg1 && !is_isgn) continue;
    const uint8_t *p = b + at + 8;
    uint32_t cnt = 0;
    if (!u32At(p, sz, 0, &cnt) || xnAlarmLimit("vertex shader inputs, no vertex map", cnt, 64) < cnt) break;
    uint32_t esz = is_isg1 ? 32u : 24u;
    for (uint32_t r = 0; r < cnt; r++) {
      uint64_t eo = 8ull + (uint64_t)r * esz;
      uint32_t noff = 0, sidx = 0, reg = 0;
      if (is_isg1) {
        if (!u32At(p, sz, eo + 4, &noff) || !u32At(p, sz, eo + 8, &sidx) || !u32At(p, sz, eo + 20, &reg)) continue;
      } else {
        if (!u32At(p, sz, eo + 0, &noff) || !u32At(p, sz, eo + 4, &sidx) || !u32At(p, sz, eo + 16, &reg)) continue;
      }
      if (reg != 0xffffffffu && reg >= 32) xnAlarmLimit("vertex input register", reg + 1u, 32);   // ~0: a system value, no register
      if (reg >= 32 || noff >= sz) continue;
      // Ensure null-terminated semantic name inside part.
      size_t slen = 0;
      while (noff + slen < sz && p[noff + slen] != 0) slen++;
      if (noff + slen >= sz) continue;
      const char *sname = (const char *)(p + noff);
      for (UINT ei = 0; ei < il->NumElements && ei < GFX_MAX_ELEMENTS; ei++) {
        const D3D12_INPUT_ELEMENT_DESC *q = &il->pInputElementDescs[ei];
        if (q->SemanticName && q->SemanticIndex == sidx && strcasecmp(q->SemanticName, sname) == 0) {
          opt->vfetch_slot[reg] = (uint8_t)ei;
          opt->vfetch_instanced[reg] = (q->InputSlotClass == 1) ? 1u : 0u;
          opt->vfetch_step[reg] = q->InstanceDataStepRate;
          break;
        }
      }
      xnAlarmLooked(XN_ALARM_EMPTY_BINDING, 1);
      if (opt->vfetch_slot[reg] == 0xffu && strncasecmp(sname, "SV_", 3))
        xnAlarmBad(XN_ALARM_EMPTY_BINDING, "vertex shader input without an element: 0,0,0,1", 1, "%.40s%u, register %u, %u elements", sname, sidx, reg, il->NumElements);
    }
    break;
  }
}

// ---- Level-1 RDNA2 -> metallib stage cache (keyed on XnShaderFingerprint + stage + remaining opts + guest bytes) ----
enum { JOIN_MANY_VER = 1u };   // raise it when the output of SHADER_OPT_JOIN_MANY changes (gpuc/compile/join_many.h), pixel shaders only
enum { HALF_PAIRS_VER = 1u };   // the same for SHADER_OPT_HALF_PAIRS (dxilSplitHalves), pixel shaders only
enum { WIDE_VER = 4u };   // raise it when the text of SHADER_OPT_CONSERVATIVE shaders changes while same_output.txt keeps the build id
enum { GRID_LAYERS_VER = 1u };   // the same for SHADER_OPT_GRID_LAYERS (vertex.c gridLayersText)
enum { SHORT_VER = 4u };  // the same for SHADER_OPT_SHORT_PIXEL (kShortPixelForms, dxil_emit.c). 3 is the text without b2ResolveInterpF32 (XNATIVE_NATIVE_PAIRS=0, build2.c)
static uint32_t shortVer(void) {
  static int off = -1;
  if (off < 0) { const char *t = getenv("XNATIVE_NATIVE_PAIRS"); off = t && *t == '0'; }
  return off ? 3u : SHORT_VER;
}
enum { HELPERS_VER = 1u }; // the same for SHADER_OPT_HELPERS (LEAN_HELPERS, dxil_emit.c)
enum { ROUNDS_VER = 2u }; // the same for SHADER_OPT_ROUNDS (dxilCountRetiredWaves, backend/dxil_bc.c; 2: half numbers from samples, dxil_emit.c)
enum { FENCE_VER = 1u };  // the same for SHADER_OPT_TEX_FENCE (V2_OP_FENCE, backend/dxil_emit.c)
enum { F64_VER = 1u };    // the same for SHADER_OPT_SOFT_F64 (backend/dxil_f64.h)
enum { LEAN_VER = 1u };   // the same for SHADER_OPT_LEAN_GEOMETRY (LEAN_FORMAT and the higher limit, dxil_emit.c)
enum { ALONE_VER = 2u };  // the same for SHADER_OPT_ALONE (v2Alone, alone2.c, and GPU_F_ALONE, dxil_emit.c): raise it too when the proof takes more programs, or caches keep their usual form (2: 077ce103)
enum { QUAD_VER = 1u };   // the same for SHADER_OPT_QUAD_MESH (LEAN_QUAD_MESH, dxil_emit.c)
enum { FORMAT_TABLE_VER = 1u };   // the same for SHADER_OPT_FORMAT_TABLE (LEAN_TABLE, dxil_emit.c)
enum { PROVEN_VER = 13u, PROVEN_PIXEL_VER = 8u };   // the same for SHADER_OPT_PROVEN (kProvenForms, dxil_emit.c)
enum { FORMS_VER = 5u };   // the same for SHADER_FORM_* of compute programs (xn_heavy.h); the forms themselves are in the key as target_uint_mask
enum { CONST_READS_VER = 1u };   // SHADER_OPT_CONST_READS, including the checks in airreads.h
enum { GROUP_LIST_VER = 1u };   // the same for SHADER_OPT_GROUP_LIST
enum { BEAMS_VER = 2u };  // the same for the light beam shader ca29e9772ae6cf15 (gpucLightBeamsText, compile.c)
enum { STAGE_CACHE_VER = 8u }; // 7: ShaderReflect.atomic64 (R86-20b-1); 8: img_wr_static + rb_slot_mark (R86-24b)
_Static_assert(sizeof(ShaderReflect) == 296, "ShaderReflect size must stay 296 for STAGE_CACHE_VER=8");
typedef struct {
  uint32_t magic;       // 'XNS1'
  uint32_t ver;         // STAGE_CACHE_VER (8)
  uint32_t reflect_sz;
  uint32_t ir_len;
  uint32_t nbind_slots;
  uint32_t msc_abi_bytes;
  uint64_t bind_plan_hash;
  ShaderReflect reflect;
} StageCacheHdr;
static pthread_once_t g_sc_once = PTHREAD_ONCE_INIT;
static char g_sc_dir[512];
static int g_sc_ok = 0;
static _Atomic uint32_t g_sc_tmp_seq = 0;
static _Atomic uint64_t g_sc_hits = 0;
static _Atomic uint64_t g_sc_misses = 0;
static _Atomic uint64_t g_sc_misses_spec = 0;   // R85-1c: of g_sc_misses, under xnProfSpecCompile (idle prewarm)
static inline void scNoteMiss(void) {
  atomic_fetch_add_explicit(&g_sc_misses, 1, memory_order_relaxed);
  if (xnProfSpecCompile()) atomic_fetch_add_explicit(&g_sc_misses_spec, 1, memory_order_relaxed);
}

static void scMkdirP(const char *path) {
  char buf[1024];
  size_t n = strlen(path);
  if (n >= sizeof buf) return;
  memcpy(buf, path, n + 1);
  for (size_t i = 1; i < n; i++) {
    if (buf[i] == '/') { buf[i] = 0; mkdir(buf, 0755); buf[i] = '/'; }
  }
  mkdir(buf, 0755);
}
static void scInit(void) {
  if (getenv("XNATIVE_NO_STAGE_CACHE")) return;
  if (shaderEnvFlags() & SHADER_OPT_GPUC_LOOK) return;
  const char *tc = shaderToolchainVersion();
  if (!tc || !*tc) return;
  const char *env = getenv("XNATIVE_CACHE_DIR");
  if (env && env[0]) {
    snprintf(g_sc_dir, sizeof g_sc_dir, "%s/stages", env);
  } else if (!xnRepoPath(g_sc_dir, sizeof g_sc_dir, "caches/xnative/stages")) {
    snprintf(g_sc_dir, sizeof g_sc_dir, "caches/xnative/stages");
  }
  scMkdirP(g_sc_dir);
  struct stat st;
  if (stat(g_sc_dir, &st) == 0 && S_ISDIR(st.st_mode)) g_sc_ok = 1;
}
static void shaFeedCb(void *ctx, const void *buf, size_t len) {
  shaAdd((Sha *)ctx, buf, len);
}
static void gfxFingerprintDigest(const XnShaderFingerprint *fp, uint8_t out_dig[32]) {
  XnShaderFingerprint empty;
  if (!fp) {
    memset(&empty, 0, sizeof empty);
    fp = &empty;
  }
  Sha s;
  shaInit(&s);
  xnShaderFingerprintFeed(fp, shaFeedCb, &s);
  shaEnd(&s, out_dig);
}
void gfxFingerprintHex(const XnShaderFingerprint *fp, char out_hex[65]) {
  uint8_t dig[32];
  gfxFingerprintDigest(fp, dig);
  static const char H[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) { out_hex[2*i] = H[dig[i] >> 4]; out_hex[2*i+1] = H[dig[i] & 15]; }
  out_hex[64] = 0;
}
int gfxStageCacheIsEnabled(void) {
  pthread_once(&g_sc_once, scInit);
  return g_sc_ok;
}
// External linkage for T2/G0.5 counters & unit tests without editing non-owned headers.
void gfxStageCacheCounters(uint64_t out[2]) {
  if (!out) return;
  out[0] = atomic_load_explicit(&g_sc_hits, memory_order_relaxed);
  out[1] = atomic_load_explicit(&g_sc_misses, memory_order_relaxed);
}
uint64_t gfxStageCacheSpecMisses(void) { return atomic_load_explicit(&g_sc_misses_spec, memory_order_relaxed); }
_Static_assert(sizeof(ShaderCompileOpts) == 240, "update gfxStageCacheKeyHex when ShaderCompileOpts changes");
_Static_assert(sizeof(XnShaderFingerprint) == 360, "update gfxStageCacheKeyFromFp when XnShaderFingerprint changes");
// Reuse the stage-cache selection for cold compiles, including hash allowlists.
static const char *mscMode(ShaderStage want) {
  switch (want) {
    // R86-31: unset/empty = the production default ("1"), the same bytes the explicit value hashes.
    case SHADER_STAGE_COMPUTE: return xnProdOr(getenv("XNATIVE_MSC_CS"), XN_PROD_MSC_CS);
    case SHADER_STAGE_VERTEX:
    case SHADER_STAGE_MESH:    return want == SHADER_STAGE_MESH ? xnProdOr(getenv("XNATIVE_MSC_MESH"), XN_PROD_MSC_MESH)
                                                                : xnProdOr(getenv("XNATIVE_MSC_VS"), XN_PROD_MSC_VS);
    case SHADER_STAGE_PIXEL:   return xnProdOr(getenv("XNATIVE_MSC_PS"), XN_PROD_MSC_PS);
    default: return NULL;
  }
}
// R86-31: XNATIVE_GPUC2 resolved the same way (unset/empty = "1") for every gfx key / fingerprint.
static const char *gpuc2Mode(void) { return xnProdOr(getenv("XNATIVE_GPUC2"), XN_PROD_GPUC2); }

// IRConverter is process-global. Never hold this lock over disk I/O,
// pipeline creation or the PSO wait gate. Pure MSL stays concurrent.
static int mayUseMsc(const char *msc) {
  return msc && *msc && strcmp(msc, "0");
}
// R86-41: the converter lock grants by priority (gfx_prio_lock.h), FIFO within one. Each compiling thread declares its
// class (gfxPsoCompileScope): urgent (default: demand / strict-wait workers, exec-thread fallbacks, precompile), normal
// (recording-time background and async live-draw jobs) or speculative (hint / idle prewarm). A speculative or normal
// waiter whose PSO a strict wait has since promoted (bg_urgent / bg_rect_urgent) is granted as urgent: the strict
// waiter's worker may be blocked on that PSO's lz->mu, held by this very prewarm. An urgent grant to a low-QoS
// thread runs its translation at USER_INITIATED.
static GfxPrioLock g_conv = GFX_PRIO_LOCK_INIT;
static pthread_once_t g_conv_once = PTHREAD_ONCE_INIT;
static _Thread_local int t_conv_prio = GFX_PRIO_URGENT;
static _Thread_local const GfxPso *t_conv_pso;
// Giving way (include/xn_between.h has the reasoning): a translation of a lower class that holds the lock lets a waiting
// build of a higher class run between two of its own steps, and never while it is inside Apple's library. There is
// still exactly one translation running at any moment; no second translator exists.
static _Thread_local int t_conv_in;               // 1 between gfxPsoConvAcquire and gfxPsoConvRelease on this thread, 2 while it has given the lock up (the stretch outside)
static _Thread_local uint64_t t_conv_mark_ns;     // the grant, or the last point at which this thread could give way
static _Thread_local qos_class_t t_conv_qos_restore = QOS_CLASS_UNSPECIFIED;   // set while convRunUrgent holds this thread raised
static _Thread_local int t_conv_rel_restore;
// For the exit line: calls into the library and their time (the stretch nothing can interrupt), and the longest stretch
// of our own translator between two points at which it could have given way.
static _Atomic uint64_t g_conv_lib_calls, g_conv_lib_ns, g_conv_lib_max_ns, g_conv_own_max_ns;
static void convBetween(int where);
static _Atomic uint64_t g_conv_gave_at[3];   // times the lock was handed over at a step, before the library call, after it
static _Atomic uint64_t g_conv_tail_max_ns;   // longest stretch from the last point (or from taking the lock) to the release
// The stretch outside the lock (XN_BETWEEN_OUTSIDE_BEGIN / _END, include/xn_between.h): Apple's tools at work as child
// processes, with nothing of the converter in it: the `metal` compiler of a shader that went the text route (up to
// 15 s for a large pixel shader) and the step that finishes a mesh shader's library (0.2 s). The lock is given up for
// it and taken again afterwards. A counted gate bounds how many translations are in that stretch at once, and with it how many of Apple's
// tools run beside the game: g_conv_out_max, 2 (a test sets others; 0 = the lock is kept). Background
// translations take all places but one (with 2: one), so that an urgent build, which the game stands still for, never
// finds both taken by background work.
static int g_conv_out_max = 2;
static pthread_mutex_t g_conv_out_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_conv_out_cv = PTHREAD_COND_INITIALIZER;
static int g_conv_out_n, g_conv_out_bg, g_conv_out_most;   // in the stretch now, background ones among them, most at once: under g_conv_out_mu
static _Atomic int g_conv_out_now;                         // g_conv_out_n again, readable without the lock
static _Thread_local int t_conv_out_bg;                    // this thread entered the stretch as a background translation
static _Thread_local uint64_t t_conv_out_ns0;
// For the exit line: times the lock was given up, time in the stretch, waits at the gate, waits to get the lock back,
// and library calls that began while another translation was in the stretch.
static _Atomic uint64_t g_conv_out_count, g_conv_out_ns, g_conv_out_max_ns, g_conv_gate_ns, g_conv_gate_max_ns;
static _Atomic uint64_t g_conv_back_ns, g_conv_back_max_ns, g_conv_lib_beside;
static void convInit(void) {
  xnBetweenSet(convBetween);
}
static int convBoost(const void *ctx) {
  const GfxPso *p = ctx;
  return atomic_load_explicit(&p->bg_urgent, memory_order_acquire) ||
         atomic_load_explicit(&p->bg_rect_urgent, memory_order_acquire);
}
void gfxPsoCompileScope(int prio, const GfxPso *p) {
  t_conv_prio = prio;
  t_conv_pso = p;
  xnProfSetCompilePromoted(p ? convBoost : NULL, p);   // the pipeline cache's queue for big builds asks the same
}
// W14-C: Background speculative prewarms (g_pw_prewarm_q) and optional async MSC specializations
// (nbSpecWorker) run under GFX_PRIO_SPEC and stall no frame unless a strict wait promoted the PSO.
// Route them to the speculative compile bucket (g_pso_spec_ns) like g_pw_idle_cs_q (R85-1c), while
// keeping every demand compile, promoted prewarm, live-draw miss, and sync fallback in pso_ms.
static void psoNoteProfCompile(const GfxPso *p, uint64_t ns) {
  if (xnProfSpecCompile()) {
    xnProfAddPsoCompile(ns);
    return;
  }
  const int unpromoted_spec = (t_conv_prio == GFX_PRIO_SPEC) && (!p || !convBoost(p));
  if (unpromoted_spec) xnProfSetSpecCompile(1);
  xnProfAddPsoCompile(ns);
  if (unpromoted_spec) xnProfSetSpecCompile(0);
}
static void convMaxU64(_Atomic uint64_t *a, uint64_t v) {
  uint64_t cur = atomic_load_explicit(a, memory_order_relaxed);
  while (v > cur && !atomic_compare_exchange_weak_explicit(a, &cur, v, memory_order_relaxed, memory_order_relaxed)) {}
}
// An urgent grant to a low-QoS thread runs its translation at USER_INITIATED (R86-41); gfxPsoConvRelease puts it back.
static void convRunUrgent(void) {
  if (t_conv_qos_restore != QOS_CLASS_UNSPECIFIED) return;
  qos_class_t q = QOS_CLASS_UNSPECIFIED;
  int rel = 0;
  if (pthread_get_qos_class_np(pthread_self(), &q, &rel) == 0 &&
      (q == QOS_CLASS_UTILITY || q == QOS_CLASS_BACKGROUND ||
       (q == QOS_CLASS_USER_INITIATED && rel < 0)) &&
      pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0) == 0) {
    t_conv_qos_restore = q;
    t_conv_rel_restore = rel;
  }
}
int gfxPsoConvAcquire(void) {
  pthread_once(&g_conv_once, convInit);
  const GfxPso *p = t_conv_pso;
  const int got = gfxPrioLockAcquire(&g_conv, t_conv_prio, p ? convBoost : NULL, p);
  t_conv_in = 1;
  t_conv_mark_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  return got;
}
void gfxPsoConvRelease(void) {
  // The last stretch has no point inside. With g_conv_out_max 0 the text route's `metal` compile (a child
  // process, up to 15 s) is in it; otherwise the lock was given up for that and this is short.
  convMaxU64(&g_conv_tail_max_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t_conv_mark_ns);
  t_conv_in = 0;
  gfxPrioLockRelease(&g_conv);
  if (t_conv_qos_restore != QOS_CLASS_UNSPECIFIED) {
    (void)pthread_set_qos_class_self_np(t_conv_qos_restore, t_conv_rel_restore);
    t_conv_qos_restore = QOS_CLASS_UNSPECIFIED;
  }
}
// The translator calls this between two of its steps and around its one call into Apple's library (xnBetween). A thread
// that holds the lock in a class below urgent hands it to a waiter of a higher class and takes it back afterwards. At
// these points the interrupted translation holds only its own state (stack, its heap, thread-local) and no object of
// the library, so the other translation cannot disturb it; the unit test test_pso_conv_giveway checks the order, the
// bound on the urgent build's wait and both results. A translation whose pipeline a strict wait has promoted counts as
// urgent (convBoost) and gives way to nobody. The call into the library itself cannot be interrupted.
// The lock is given up first, so that nobody waits for the converter while this thread waits at the gate. From here to
// convOutsideEnd this thread holds nothing of the converter and runs no code of the translator but the marked stretch.
static _Thread_local int t_conv_spare;       // gfxPsoSpareScope: there is one such worker, so at most one tool more runs
static _Thread_local int t_conv_out_free;    // this thread entered the stretch without taking a place
void gfxPsoSpareScope(int on) { t_conv_spare = on; }
static void convOutsideBegin(void) {
  gfxPrioLockRelease(&g_conv);
  t_conv_in = 2;
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  pthread_mutex_lock(&g_conv_out_mu);
  t_conv_out_free = t_conv_spare;
  while (!t_conv_out_free) {
    const GfxPso *p = t_conv_pso;
    const int urgent = t_conv_prio >= GFX_PRIO_URGENT || (p && convBoost(p));
    const int bg_room = g_conv_out_max >= 2 ? g_conv_out_max - 1 : g_conv_out_max;
    if (g_conv_out_n < g_conv_out_max && (urgent || g_conv_out_bg < bg_room)) {
      t_conv_out_bg = !urgent;
      break;
    }
    // A strict wait may promote this pipeline while it stands here, and nothing signals that: look again every 5 ms.
    const struct timespec ts = {.tv_sec = 0, .tv_nsec = 5 * 1000 * 1000};
    (void)pthread_cond_timedwait_relative_np(&g_conv_out_cv, &g_conv_out_mu, &ts);
  }
  if (t_conv_out_free) t_conv_out_bg = 0;
  else g_conv_out_n++;
  g_conv_out_bg += t_conv_out_bg;
  if (g_conv_out_n > g_conv_out_most) g_conv_out_most = g_conv_out_n;
  atomic_store_explicit(&g_conv_out_now, g_conv_out_n, memory_order_release);
  pthread_mutex_unlock(&g_conv_out_mu);
  const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  atomic_fetch_add_explicit(&g_conv_out_count, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_conv_gate_ns, t1 - t0, memory_order_relaxed);
  convMaxU64(&g_conv_gate_max_ns, t1 - t0);
  t_conv_out_ns0 = t1;
}
static void convOutsideEnd(void) {
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  atomic_fetch_add_explicit(&g_conv_out_ns, t0 - t_conv_out_ns0, memory_order_relaxed);
  convMaxU64(&g_conv_out_max_ns, t0 - t_conv_out_ns0);
  pthread_mutex_lock(&g_conv_out_mu);
  if (!t_conv_out_free) g_conv_out_n--;
  g_conv_out_bg -= t_conv_out_bg;
  atomic_store_explicit(&g_conv_out_now, g_conv_out_n, memory_order_release);
  pthread_cond_broadcast(&g_conv_out_cv);
  pthread_mutex_unlock(&g_conv_out_mu);
  // The lock again, in this thread's class, before any code of the translator runs: what follows may call the
  // converter once more (a second form of the same shader), and it is what gfxPsoConvRelease gives back.
  const GfxPso *p = t_conv_pso;
  const int got = gfxPrioLockAcquire(&g_conv, t_conv_prio, p ? convBoost : NULL, p);
  t_conv_in = 1;
  if (got == GFX_PRIO_URGENT) convRunUrgent();
  const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  atomic_fetch_add_explicit(&g_conv_back_ns, t1 - t0, memory_order_relaxed);
  convMaxU64(&g_conv_back_max_ns, t1 - t0);
  t_conv_mark_ns = t1;
}
static void convGiveWayAt(int where) {
  if (t_conv_prio >= GFX_PRIO_URGENT || !gfxPrioLockWaiters(&g_conv)) return;
  const GfxPso *p = t_conv_pso;
  const int got = gfxPrioLockGiveWay(&g_conv, t_conv_prio, p ? convBoost : NULL, p);
  if (got < 0) return;   // the waiters are of our own class or below: nobody was let in
  if ((unsigned)where < 3u) atomic_fetch_add_explicit(&g_conv_gave_at[where], 1, memory_order_relaxed);
  if (got == GFX_PRIO_URGENT) convRunUrgent();   // promoted while it was away: finish at the urgent QoS
  t_conv_mark_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);   // the time away is not a stretch of this translation
}
static void convBetween(int where) {
  if (!t_conv_in) return;   // a translation that runs without the lock (not the converter's route)
  if (where == XN_BETWEEN_OUTSIDE_END) {
    if (t_conv_in == 2) convOutsideEnd();
    return;
  }
  if (t_conv_in != 1) return;
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const uint64_t dt = now - t_conv_mark_ns;
  if (where == XN_BETWEEN_AFTER_CONVERTER) {
    atomic_fetch_add_explicit(&g_conv_lib_calls, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_conv_lib_ns, dt, memory_order_relaxed);
    convMaxU64(&g_conv_lib_max_ns, dt);
  } else {
    convMaxU64(&g_conv_own_max_ns, dt);
  }
  t_conv_mark_ns = now;
  if (where == XN_BETWEEN_OUTSIDE_BEGIN) {
    if (g_conv_out_max > 0) convOutsideBegin();   // 0: the lock is kept, as before
    return;
  }
  convGiveWayAt(where);
  // The library call follows at once: was another translation in its stretch outside the lock at that moment?
  if (where == XN_BETWEEN_BEFORE_CONVERTER && atomic_load_explicit(&g_conv_out_now, memory_order_acquire) > 0)
    atomic_fetch_add_explicit(&g_conv_lib_beside, 1, memory_order_relaxed);
}
uint32_t gfxPsoConvWaiters(void) { return gfxPrioLockWaiters(&g_conv); }
void gfxPsoConvSetFifoForTest(int fifo) {
  pthread_once(&g_conv_once, convInit);
  gfxPrioLockSetFifo(&g_conv, fifo);
}
void gfxPsoConvStatsForTest(GfxPrioLockStats *out) {
  if (out) gfxPrioLockStats(&g_conv, out);
}
void gfxPsoConvOutsideMaxForTest(int max) {
  pthread_once(&g_conv_once, convInit);
  pthread_mutex_lock(&g_conv_out_mu);
  g_conv_out_max = max < 0 ? 0 : max;
  g_conv_out_most = 0;
  pthread_mutex_unlock(&g_conv_out_mu);
}
void gfxPsoConvOutsideStatsForTest(uint64_t out[3]) {
  pthread_mutex_lock(&g_conv_out_mu);
  out[1] = (uint64_t)g_conv_out_most;
  pthread_mutex_unlock(&g_conv_out_mu);
  out[0] = atomic_load_explicit(&g_conv_out_count, memory_order_relaxed);
  out[2] = atomic_load_explicit(&g_conv_lib_beside, memory_order_relaxed);
}
static int convOutMost(void) {
  pthread_mutex_lock(&g_conv_out_mu);
  const int most = g_conv_out_most;
  pthread_mutex_unlock(&g_conv_out_mu);
  return most;
}
void gfxPsoConvLog(const char *tag) {
  gfxPsoAnnFlush();   // [PSO_ANN 1S]: the last second with announcements, before the exit lines
  GfxPrioLockStats st;
  gfxPrioLockStats(&g_conv, &st);
  fprintf(stderr, "[PSO_CONV] %s: fifo=%d acq(u/n/s)=%llu/%llu/%llu contended=%llu/%llu/%llu wait_ms=%.1f/%.1f/%.1f "
                  "max_wait_ms=%.1f/%.1f/%.1f boosted=%llu gave_way=%llu away_ms=%.1f lib_calls=%llu lib_ms=%.1f "
                  "lib_max_ms=%.1f own_max_ms=%.1f tail_max_ms=%.1f gave_at(step/before_lib/after_lib)=%llu/%llu/%llu "
                  "outside=%llu outside_ms=%.1f outside_max_ms=%.1f gate_ms=%.1f gate_max_ms=%.1f back_ms=%.1f back_max_ms=%.1f "
                  "outside_most=%d outside_cap=%d lib_beside=%llu\n",
          tag ? tag : "exit", st.fifo, (unsigned long long)st.acq[2], (unsigned long long)st.acq[1],
          (unsigned long long)st.acq[0], (unsigned long long)st.contended[2], (unsigned long long)st.contended[1],
          (unsigned long long)st.contended[0], st.wait_ns[2] / 1e6, st.wait_ns[1] / 1e6, st.wait_ns[0] / 1e6,
          st.max_wait_ns[2] / 1e6, st.max_wait_ns[1] / 1e6, st.max_wait_ns[0] / 1e6, (unsigned long long)st.boosted,
          // gave_way: times a background translation let a more urgent one in, away_ms: how long it stood aside.
          // lib_*: calls into Apple's converter, the only stretch that cannot give way; own_max_ms: the longest
          // stretch of our own translator between two points at which it could; tail_max_ms: the longest stretch
          // from the last point to the release. gave_at: hand-overs by kind of point.
          // outside: times the lock was given up for the stretch Apple's tools work in, its time and its longest;
          // gate: waits for a place in that stretch; back: waits to get the lock again; outside_most: most
          // translations in the stretch at once (never over outside_cap); lib_beside: library calls that began while
          // another translation was in its stretch.
          (unsigned long long)st.gave_way, st.gave_ns / 1e6,
          (unsigned long long)atomic_load_explicit(&g_conv_lib_calls, memory_order_relaxed),
          atomic_load_explicit(&g_conv_lib_ns, memory_order_relaxed) / 1e6,
          atomic_load_explicit(&g_conv_lib_max_ns, memory_order_relaxed) / 1e6,
          atomic_load_explicit(&g_conv_own_max_ns, memory_order_relaxed) / 1e6,
          atomic_load_explicit(&g_conv_tail_max_ns, memory_order_relaxed) / 1e6,
          (unsigned long long)atomic_load_explicit(&g_conv_gave_at[XN_BETWEEN_STEP], memory_order_relaxed),
          (unsigned long long)atomic_load_explicit(&g_conv_gave_at[XN_BETWEEN_BEFORE_CONVERTER], memory_order_relaxed),
          (unsigned long long)atomic_load_explicit(&g_conv_gave_at[XN_BETWEEN_AFTER_CONVERTER], memory_order_relaxed),
          (unsigned long long)atomic_load_explicit(&g_conv_out_count, memory_order_relaxed),
          atomic_load_explicit(&g_conv_out_ns, memory_order_relaxed) / 1e6,
          atomic_load_explicit(&g_conv_out_max_ns, memory_order_relaxed) / 1e6,
          atomic_load_explicit(&g_conv_gate_ns, memory_order_relaxed) / 1e6,
          atomic_load_explicit(&g_conv_gate_max_ns, memory_order_relaxed) / 1e6,
          atomic_load_explicit(&g_conv_back_ns, memory_order_relaxed) / 1e6,
          atomic_load_explicit(&g_conv_back_max_ns, memory_order_relaxed) / 1e6,
          convOutMost(), g_conv_out_max,
          (unsigned long long)atomic_load_explicit(&g_conv_lib_beside, memory_order_relaxed));
  GfxBgPsoNormalCapStats cs;
  gfxBgPsoNormalCapStats(&cs);   // W22-D (B2)
  fprintf(stderr, "[PSO_BG_CAP] %s: normal_max=%u%s capped=%llu prom_boosts=%llu active=%u\n", tag ? tag : "exit",
          cs.normal_max, cs.legacy ? "(legacy)" : "", (unsigned long long)cs.capped, (unsigned long long)cs.boosts,
          cs.normal_active);
}
// R86-68B: test-only reverts and the class-pipeline test hook (gfx_internal.h). Both stay 0 / NULL in production.
_Atomic uint32_t g_gfx_r8668b_legacy;
void gfxR8668bLegacyForTest(uint32_t mask) { atomic_store_explicit(&g_gfx_r8668b_legacy, mask, memory_order_release); }
static _Atomic(GfxPsoClassHookFn) g_pso_class_hook;
void gfxPsoClassHookForTest(GfxPsoClassHookFn fn) { atomic_store_explicit(&g_pso_class_hook, fn, memory_order_release); }
static ShaderErr compileStage(int eligible, const uint8_t *code, size_t len,
                              const ShaderCompileOpts *opt, const void *proof, ShaderOutput *out) {
  int serialize = eligible && !(opt->flags & SHADER_OPT_NO_MSC);
  // One translation at a time, as before. New: while this thread holds the lock in a class below urgent, the
  // translator's points between its steps (convBetween) let a waiting build of a higher class run first.
  if (serialize && gfxPsoConvAcquire() == GFX_PRIO_URGENT) convRunUrgent();
  ShaderErr result = shaderCompileBound(code, len, opt, proof, out);
  if (serialize) gfxPsoConvRelease();   // also puts back the QoS that convRunUrgent raised
  return result;
}

static void stageKey(char out_hex[65], ShaderStage want, const ShaderCompileOpts *opt,
                     const XnShaderFingerprint *fp, const void *code, size_t len, const char *msc) {
  ShaderCompileOpts o;
  memset(&o, 0, sizeof o);
  if (opt) o = *opt;
  // All 6 codegen mode flags (tripwire, tg64, force_dual, fast_math, fault_trap, rt_compile)
  // enter the stage-cache key strictly via XnShaderFingerprint; hash remaining per-stage flags separately.
  // An explicit MSL route must never hit the converted mesh or its slot classes.
  uint32_t stage_flags = o.flags & ~(SHADER_OPT_ENV_MASK | SHADER_OPT_FAST_MATH | SHADER_OPT_FAULT_TRAP);
  uint8_t fp_dig[32];
  gfxFingerprintDigest(fp, fp_dig);
  Sha s; shaInit(&s);
  static const char tag[16] = "XN_STAGE_KEY_V4";
  shaAdd(&s, tag, sizeof tag);
  shaAdd(&s, fp_dig, sizeof fp_dig);
  uint32_t fields[12] = {
    0x31534E58u, STAGE_CACHE_VER, (uint32_t)want, stage_flags,
    o.simd_width, o.static_sampler_base, o.target_uint_mask, o.target_sint_mask,
    o.extra_attr_mask, o.extra_attr_l_mask, o.extra_attr_h_mask, o.has_vfetch_map,
  };
  shaAdd(&s, fields, sizeof fields);
  shaAdd(&s, &o.attr_width_a, sizeof o.attr_width_a);
  shaAdd(&s, o.vfetch_slot, sizeof o.vfetch_slot);
  shaAdd(&s, o.vfetch_instanced, sizeof o.vfetch_instanced);
  shaAdd(&s, o.vfetch_step, sizeof o.vfetch_step);
  if (o.flags & SHADER_OPT_PS_RT_MASK) shaAdd(&s, &o.ps_rt_chan_mask, sizeof o.ps_rt_chan_mask);
  if (want == SHADER_STAGE_MESH && (o.flags & SHADER_OPT_ALONE) == SHADER_OPT_ALONE) { uint32_t v = ALONE_VER; shaAdd(&s, "XN_ALONE:", 9); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_MESH && (o.flags & SHADER_OPT_ALONE) == SHADER_OPT_ALONE && gpuc2Corners() && shaderReadsCorners(code, len)) shaAdd(&s, "XN_CORNERS:1", 12);   // the proof takes these programs only then
  if (want == SHADER_STAGE_MESH && (o.flags & SHADER_OPT_QUAD_MESH)) { uint32_t v = QUAD_VER; shaAdd(&s, "XN_QUAD:", 8); shaAdd(&s, &v, sizeof v); }
  if (want != SHADER_STAGE_MESH && (o.flags & SHADER_OPT_SHORT_PIXEL)) { uint32_t v = shortVer();   // compute stages with the same bit (SOFT_F64) have always had this in their key: it stays
    shaAdd(&s, "XN_SHORT:", 9); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_COMPUTE && (o.flags & SHADER_OPT_GROUP_LIST)) { uint32_t v = GROUP_LIST_VER; shaAdd(&s, "XN_LIST:", 8); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_COMPUTE && (o.flags & SHADER_OPT_ROUNDS)) { uint32_t v = ROUNDS_VER; shaAdd(&s, "XN_ROUNDS:", 10); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_COMPUTE && (o.flags & SHADER_OPT_FORMAT_TABLE)) { uint32_t v = FORMAT_TABLE_VER; shaAdd(&s, "XN_FTAB:", 8); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_COMPUTE && o.target_uint_mask) { uint32_t v = FORMS_VER; shaAdd(&s, "XN_FORMS:", 9); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_PIXEL && (o.flags & SHADER_OPT_CONST_READS)) { uint32_t v = CONST_READS_VER; shaAdd(&s, "XN_READS:", 9); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_COMPUTE && (o.flags & SHADER_OPT_PROVEN)) { uint32_t v = PROVEN_VER; shaAdd(&s, "XN_PROVEN:", 10); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_PIXEL && (o.flags & SHADER_OPT_PROVEN_PIXEL)) { uint32_t v = PROVEN_PIXEL_VER; shaAdd(&s, "XN_PROVEN:", 10); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_PIXEL && (o.flags & SHADER_OPT_JOIN_MANY)) { uint32_t v = JOIN_MANY_VER; shaAdd(&s, "XN_JOINM:", 9); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_COMPUTE && (o.flags & SHADER_OPT_SOFT_F64)) { uint32_t v = F64_VER; shaAdd(&s, "XN_F64:", 7); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_COMPUTE && (o.flags & SHADER_OPT_TEX_FENCE)) { uint32_t v = FENCE_VER; shaAdd(&s, "XN_FENCE:", 9); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_PIXEL && (o.flags & SHADER_OPT_HELPERS)) { uint32_t v = HELPERS_VER; shaAdd(&s, "XN_HELP:", 8); shaAdd(&s, &v, sizeof v); }
  else if (o.flags & (SHADER_OPT_LEAN_GEOMETRY | SHADER_OPT_MESH_FORMAT)) { uint32_t v = LEAN_VER; shaAdd(&s, "XN_LEAN:", 8); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_PIXEL && (o.flags & SHADER_OPT_HALF_PAIRS)) { uint32_t v = HALF_PAIRS_VER; shaAdd(&s, "XN_HALF:", 8); shaAdd(&s, &v, sizeof v); }
  else if (o.flags & SHADER_OPT_CONSERVATIVE) { uint32_t v = WIDE_VER; shaAdd(&s, "XN_WIDE:", 8); shaAdd(&s, &v, sizeof v); }
  if (want == SHADER_STAGE_VERTEX && (o.flags & SHADER_OPT_GRID_LAYERS)) { uint32_t v = GRID_LAYERS_VER; shaAdd(&s, "XN_GRIDL:", 9); shaAdd(&s, &v, sizeof v); }   // the bit itself is in stage_flags above
  if (want == SHADER_STAGE_PIXEL && code && gfxHash(code, len) == 0xca29e9772ae6cf15ull) { uint32_t v = BEAMS_VER; shaAdd(&s, "XN_BEAMS:", 9); shaAdd(&s, &v, sizeof v); }
  if ((want == SHADER_STAGE_PIXEL || want == SHADER_STAGE_COMPUTE) && code && xnBranchText(gfxHash(code, len))) { uint32_t v = BRANCH_TEXT_VER; shaAdd(&s, "XN_MASK:", 8); shaAdd(&s, &v, sizeof v); }
  uint64_t l64 = (uint64_t)(code ? len : 0u);
  shaAdd(&s, &l64, sizeof l64);
  if (code && len) shaAdd(&s, code, len);
  const char *g2 = gpuc2Mode();   // R86-31: unset hashes as "1"
  if (g2 && g2[0] && strcmp(g2, "0") != 0) {
    static const char g2_tag[10] = "XN_GPUC2:";
    shaAdd(&s, g2_tag, 9);
    shaAdd(&s, g2, strlen(g2));
  }
  // returning 64-bit image atomics approximate by default; "0" forces strict refusal.
  const char *a64 = getenv("XNATIVE_ATOM64_GLC_APPROX");
  if (a64 && a64[0] == '0' && a64[1] == 0) shaAdd(&s, "XN_ATOM64_GLC_STRICT", 20);
  // R86-61 / R86-69: a gpuc optimization toggle away from its production default changes codegen; production hashes nothing.
  uint32_t r61_off = shaderGpucR61KeyMask();
  if (r61_off) { shaAdd(&s, "XN_GPUC_R61_OFF:", 16); shaAdd(&s, &r61_off, sizeof r61_off); }
  uint32_t r69_off = shaderGpucR69OffMask();
  if (r69_off) { shaAdd(&s, "XN_GPUC_R69_OFF:", 16); shaAdd(&s, &r69_off, sizeof r69_off); }
  if (want == SHADER_STAGE_COMPUTE) {
    if (mayUseMsc(msc)) {
      static const char msc_tag[11] = "XN_MSC_CS:";
      shaAdd(&s, msc_tag, 10);
      shaAdd(&s, msc, strlen(msc));
      static const char mb_tag[12] = ":XN_MSC_ID:";
      shaAdd(&s, mb_tag, 11);
      shaAdd(&s, XN_MSC_BUILD_ID, strlen(XN_MSC_BUILD_ID));
      const char *exclude = getenv("XNATIVE_MSC_EXCLUDE");
      if (exclude && *exclude) {
        shaAdd(&s, ":exclude:", 9);
        shaAdd(&s, exclude, strlen(exclude));
      }
    }
  } else if (want == SHADER_STAGE_MESH || want == SHADER_STAGE_VERTEX) {
    if (mayUseMsc(msc)) {
      shaAdd(&s, want == SHADER_STAGE_MESH ? "XN_MSC_MS:" : "XN_MSC_VS:", 10);
      shaAdd(&s, msc, strlen(msc));
      shaAdd(&s, ":XN_MSC_ID:", 11);
      shaAdd(&s, XN_MSC_BUILD_ID, strlen(XN_MSC_BUILD_ID));
    }
  } else if (want == SHADER_STAGE_PIXEL) {
    if (mayUseMsc(msc)) {
      static const char msc_tag[11] = "XN_MSC_PS:";
      shaAdd(&s, msc_tag, 10);
      shaAdd(&s, msc, strlen(msc));
      static const char mb_tag[12] = ":XN_MSC_ID:";
      shaAdd(&s, mb_tag, 11);
      shaAdd(&s, XN_MSC_BUILD_ID, strlen(XN_MSC_BUILD_ID));
    }
  }
  uint8_t dig[32]; shaEnd(&s, dig);
  static const char H[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) { out_hex[2*i] = H[dig[i] >> 4]; out_hex[2*i+1] = H[dig[i] & 15]; }
  out_hex[64] = 0;
}
// External linkage for T4-2 determinism unit tests without editing non-owned src/gfx/gfx_internal.h.
void gfxStageCacheKeyFromFp(char out_hex[65], ShaderStage want, const ShaderCompileOpts *opt,
                            const XnShaderFingerprint *fp, const void *code, size_t len) {
  stageKey(out_hex, want, opt, fp, code, len, mscMode(want));
}
static void stageKeyHex(char out_hex[65], ShaderStage want, const ShaderCompileOpts *opt,
                        const char *toolchain_ver, const void *code, size_t len, const char *msc) {
  ShaderCompileOpts o;
  memset(&o, 0, sizeof o);
  if (opt) o = *opt;
  o.flags = shaderResolveFlags(o.flags);
  const char *tc = toolchain_ver ? toolchain_ver : shaderToolchainVersion();
  XnShaderFingerprint fp;
  xnShaderFingerprintFill(&fp, XN_GPUC_BUILD_ID, tc, o.flags);
  stageKey(out_hex, want, &o, &fp, code, len, msc);
}
void gfxStageCacheKeyHex(char out_hex[65], ShaderStage want, const ShaderCompileOpts *opt,
                         const char *toolchain_ver, const void *code, size_t len) {
  stageKeyHex(out_hex, want, opt, toolchain_ver, code, len, mscMode(want));
}
static _Thread_local ShaderCompileOpts *tls_asked;   // gfxStageAskForTest: the options of the last name that was asked for
static void scKeyPath(const char *msc, char out[640], ShaderStage want, const ShaderCompileOpts *opt, const void *code, size_t len) {
  char hex[65];
  if (__builtin_expect(tls_asked != NULL, 0)) *tls_asked = *opt;
  stageKeyHex(hex, want, opt, shaderToolchainVersion(), code, len, msc);
  snprintf(out, 640, "%s/%s.st", g_sc_dir, hex);
  static int tell = -1;   // XNATIVE_HELPER_KEYS=1: the stage file without and with SHADER_OPT_HELPERS, for tools/shaders/pack_helper_pixels.py
  if (tell < 0) tell = getenv("XNATIVE_HELPER_KEYS") != NULL;
  if (__builtin_expect(tell, 0) && want == SHADER_STAGE_PIXEL && opt && (opt->flags & SHADER_OPT_HELPERS)) {
    ShaderCompileOpts was = *opt; char old[65];
    was.flags &= ~(uint32_t)SHADER_OPT_HELPERS;
    stageKeyHex(old, want, &was, shaderToolchainVersion(), code, len, msc);
    fprintf(stderr, "[HELPER_KEY] %016llx %s %s\n", (unsigned long long)gfxHash(code, len), old, hex);
  }
}
static int scRead(const char *path, ShaderOutput *so) {
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  StageCacheHdr h;
  if (fread(&h, sizeof h, 1, f) != 1 || h.magic != 0x31534E58u || h.ver != STAGE_CACHE_VER ||
      h.reflect_sz != (uint32_t)sizeof(ShaderReflect) || h.ir_len > (64u << 20) ||
      h.nbind_slots > 4096u || h.msc_abi_bytes > 65536u) {
    fclose(f); return 0;
  }
  uint8_t *buf = malloc(h.ir_len ? h.ir_len : 1);
  if (!buf) { fclose(f); return 0; }
  if (h.ir_len && fread(buf, 1, h.ir_len, f) != h.ir_len) { free(buf); fclose(f); return 0; }
  ExecBindSlot *bs = NULL;
  if (h.nbind_slots > 0u) {
    bs = (ExecBindSlot *)malloc((size_t)h.nbind_slots * sizeof *bs);
    if (!bs || fread(bs, sizeof *bs, h.nbind_slots, f) != h.nbind_slots) {
      free(bs); free(buf); fclose(f); return 0;
    }
  }
  void *ma = NULL;
  if (h.msc_abi_bytes > 0u) {
    ma = malloc(h.msc_abi_bytes);
    if (!ma || fread(ma, 1, h.msc_abi_bytes, f) != h.msc_abi_bytes) {
      free(ma); free(bs); free(buf); fclose(f); return 0;
    }
  }
  fclose(f);
  so->ir_bytes = buf;
  so->ir_len = h.ir_len;
  so->reflect = h.reflect;
  so->bind_slots = bs;
  so->nbind_slots = h.nbind_slots;
  so->bind_plan_hash = h.bind_plan_hash;
  so->msc_abi = ma;
  so->msc_abi_bytes = h.msc_abi_bytes;
  return 1;
}
static void scWrite(const char *path, const ShaderOutput *so) {
  if (so->ir_len > (64u << 20) || so->nbind_slots > 4096u || so->msc_abi_bytes > 65536u) return;
  char tmp[704];
  uint32_t seq = atomic_fetch_add_explicit(&g_sc_tmp_seq, 1, memory_order_relaxed);
  snprintf(tmp, sizeof tmp, "%s.tmp.%d.%u", path, (int)getpid(), seq);
  FILE *f = fopen(tmp, "wb");
  if (!f) return;
  uint32_t nbs = (so->bind_slots && so->nbind_slots > 0u) ? so->nbind_slots : 0u;
  uint32_t mab = (so->msc_abi && so->msc_abi_bytes > 0u) ? so->msc_abi_bytes : 0u;
  StageCacheHdr h = {
    0x31534E58u, STAGE_CACHE_VER, (uint32_t)sizeof(ShaderReflect), (uint32_t)so->ir_len,
    nbs, mab, nbs ? so->bind_plan_hash : 0ull, so->reflect
  };
  int ok = fwrite(&h, sizeof h, 1, f) == 1 &&
           (!so->ir_len || fwrite(so->ir_bytes, 1, so->ir_len, f) == so->ir_len) &&
           (!nbs || fwrite(so->bind_slots, sizeof(ExecBindSlot), nbs, f) == nbs) &&
           (!mab || fwrite(so->msc_abi, 1, mab, f) == mab);
  if (fclose(f) != 0) ok = 0;
  if (ok) { if (rename(tmp, path) != 0) unlink(tmp); }
  else unlink(tmp);
}

typedef struct {
  char class_path[704];
  void *lib; size_t bytes; ShaderReflect r; char sc_hex[17]; size_t stage_metallib_bytes; uint8_t sc_hit;
  ExecBindSlot *bind_slots; uint32_t nbind_slots; uint64_t bind_plan_hash;
  void *msc_abi; uint32_t msc_abi_bytes;
  uint32_t second, second_flags, second_mask;   // passes of a second form (xnHeavyFacts), and what the general one was asked for with, before stageAsk; 0: none
  uint32_t asked_flags;   // the options the stage was asked for with, before stageAsk (roadLater)
} Stage;
#include "gfx_class_facts.h"
#include "gfx_spare_pairs.h"

// A specialisation with the base's own library is pointless, except when the shader has a pack row: facts can change only the
// ABI (every view fixed to float in a shader that never asked), and the row is pinned to that ABI too.
static int loadOneClassStage(GfxDevice *d, uint64_t guest, const Stage *st, ShaderOutput *out) {
  if (!st || !st->class_path[0] || st->msc_abi_bytes != sizeof(DxilAbi)) return 0;
  ShaderOutput so = {0};
  if (!scRead(st->class_path, &so)) return 0;
  const int packed = d->cfg.packed_shader && d->cfg.packed_shader(d->exec, guest);
  if (so.reflect.stage == st->r.stage && (packed || so.ir_len != st->bytes || memcmp(so.ir_bytes, st->lib, st->bytes)) &&
      classCompatible(&so, st->msc_abi, st->bind_plan_hash, st->bind_slots, st->nbind_slots)) {
    *out = so;
    return 1;
  }
  shaderFree(&so);
  return 0;
}

// One line for each pipeline with a listed shader (xn_heavy.h): whether its version with fixed formats, the one meant to play, is there.
static void heavyTellFixed(const ExecPipelineDesc *e, int is_compute, const char *what) {
  static _Atomic uint32_t n;
  if (atomic_fetch_add_explicit(&n, 1u, memory_order_relaxed) < 400u)
    fprintf(stderr, "[HEAVY] %016llx %s %016llx, fixed formats: %s\n", (unsigned long long)e->guest_hash[is_compute ? 2 : 0], is_compute ? "compute" : "with pixels", is_compute ? 0ull : (unsigned long long)e->guest_hash[1], what);
}
// The layered vertex program (gridLayersStage) for the pipeline made of `alt`, whose vertex program is the general one (so0 NULL) or the one with fixed formats. 0: none fits (classLayersPick).
static int classLayers(GfxDevice *d, const ExecPipelineDesc *e, const Stage *layers, const ShaderOutput *so0, ExecPipelineDesc *alt, ShaderOutput *own) {
  const int have = layers && layers->lib && layers->bytes, got = have && so0 && !own->ir_bytes && loadOneClassStage(d, e->guest_hash[0], layers, own);
  const int pick = classLayersPick(have, so0, got ? own : NULL);
  alt->layers_lib = pick == CLASS_LAYERS_GENERAL ? layers->lib : pick == CLASS_LAYERS_OWN ? own->ir_bytes : NULL;
  alt->layers_bytes = pick == CLASS_LAYERS_GENERAL ? layers->bytes : pick == CLASS_LAYERS_OWN ? own->ir_len : 0;
  return pick != CLASS_LAYERS_NO_FIT;
}
static void loadClassPipelines(GfxDevice *d, ExecHandle base, const ExecPipelineDesc *e, const Stage st[3], const Stage *layers, int is_compute) {
  const char *mode = xnProdOr(getenv("XNATIVE_MSC_SLOT_CLASSES"), XN_PROD_MSC_SLOT_CLASSES);   // R86-31
  if (strcmp(mode, "cached")) return;
  // R86-28 / R86-55: never specialise a stage whose base pack row runs; keep it as base's own stage (alt = *e, so its
  // bytes, ABI, bind slots and plan hash are base's and the pack re-applies to it on alt) and specialise only the other
  // stage. The two stages' ABIs / slot tables are independent (geom_msc_abi + geom_bind_* vs msc_abi + pixel_bind_*),
  // and draw() binds an unspecialised spec stage through base (spec_has_geom / spec_has_ps), as for a one-stage .classes.
  const unsigned cand = is_compute ? (e->msc_abi ? 1u : 0u) : ((e->geom_msc_abi ? 1u : 0u) | (e->msc_abi ? 2u : 0u));
  if (!cand) return;
  const unsigned subst = xnPackClassSpecStages(execPackClassSpecKeepMask(d->exec, base, is_compute), is_compute, cand);
  const int listed = __builtin_expect(xnHeavyListed(e->guest_hash[is_compute ? 2 : 0]), 0);
  if (listed && !(subst & 1u)) heavyTellFixed(e, is_compute, "the pack's row runs");
  if (!subst) return;
  ShaderOutput so0 = {0}, so1 = {0}, sol = {0};
  int got0 = 0, got1 = 0;
  ExecPipelineDesc alt = *e;
  if (is_compute) {
    if ((subst & 1u) && loadOneClassStage(d, e->guest_hash[2], &st[2], &so0)) {
      got0 = 1;
      alt.msc_abi = so0.msc_abi;
      alt.msc_abi_bytes = so0.msc_abi_bytes;
      alt.compute_lib = so0.ir_bytes;
      alt.compute_bytes = so0.ir_len;
    }
  } else {
    if ((subst & 1u) && loadOneClassStage(d, e->guest_hash[0], &st[0], &so0)) {
      got0 = 1;
      alt.geom_msc_abi = so0.msc_abi;
      alt.geom_msc_abi_bytes = so0.msc_abi_bytes;
      alt.geometry_lib = so0.ir_bytes;
      alt.geometry_bytes = so0.ir_len;
    }
    if ((subst & 2u) && loadOneClassStage(d, e->guest_hash[1], &st[1], &so1)) {
      got1 = 1;
      alt.msc_abi = so1.msc_abi;
      alt.msc_abi_bytes = so1.msc_abi_bytes;
      alt.pixel_lib = so1.ir_bytes;
      alt.pixel_bytes = so1.ir_len;
    }
    if (!classLayers(d, e, layers, got0 ? &so0 : NULL, &alt, &sol)) {
      static _Atomic uint32_t said;
      if (atomic_fetch_add_explicit(&said, 1u, memory_order_relaxed) < 24u)
        fprintf(stderr, "[GRID_LAYERS] pipeline %016llx pixel %016llx: no layered vertex program with the same fixed formats, so its vertex program stays general and keeps its layers\n", (unsigned long long)e->guest_hash[0], (unsigned long long)e->guest_hash[1]);
      got0 = 0;
      alt.geom_msc_abi = e->geom_msc_abi; alt.geom_msc_abi_bytes = e->geom_msc_abi_bytes;
      alt.geometry_lib = e->geometry_lib; alt.geometry_bytes = e->geometry_bytes;
      (void)classLayers(d, e, layers, NULL, &alt, &sol);
    }
  }
  if (got0 || got1) {
    alt.nb_is_specialized = 1;
    char why[160] = "";
    ExecHandle h = execPipeline(d->exec, &alt, why);
    if (listed && (subst & 1u)) heavyTellFixed(e, is_compute, !got0 ? "none known, the file without them plays" : h ? "ready" : "no pipeline, the file without them plays");
    if (h) gfxNbAdoptClassPipe(d, base, h);
    else {   // the slower general version stays
      static _Atomic uint32_t left;
      const uint32_t n = atomic_fetch_add_explicit(&left, 1u, memory_order_relaxed) + 1u;
      if (n <= 400u)
        fprintf(stderr, "[CLASSES] left out %u: %s %016llx %016llx, the version with fixed formats is in the cache, its pipeline is not (%s)%s\n", n, is_compute ? "cs" : "draw",
                (unsigned long long)e->guest_hash[is_compute ? 2 : 0], is_compute ? 0ull : (unsigned long long)e->guest_hash[1], why,
                is_compute && d->cfg.packed_shader && d->cfg.packed_shader(d->exec, e->guest_hash[2]) ? "; the pack's row never runs" : "");
    }
  }
  else if (listed && (subst & 1u)) heavyTellFixed(e, is_compute, "none known, the file without them plays");
  shaderFree(&so0);
  shaderFree(&so1);
  shaderFree(&sol);
}

static inline void stageFreeSlots(Stage *st) {
  if (!st) return;
  free(st->lib); st->lib = NULL; st->bytes = 0;
  free(st->bind_slots); st->bind_slots = NULL; st->nbind_slots = 0u; st->bind_plan_hash = 0ull;
  free(st->msc_abi); st->msc_abi = NULL; st->msc_abi_bytes = 0u;
}
// R86-68B: a base build's optional .classes pipeline (loadClassPipelines: a .st.classes disk read, a second
// execPipeline, an archive open) used to run inside buildVariant, under lz->mu and before psoPublishReadyAndNotify,
// so a strict wait whose base pipeline was already built (pipe=archive_hit / mem_hit) still blocked 47-507 ms on an
// optional specialisation. buildVariant now hands it to its caller (ownership of the desc and the stages its pointers
// reference: e's library / ABI / bind-slot pointers all point into st[]), which runs it after publishing and unlocking.
// The caller holds the PSO's lifetime pin across the call (it held lz->mu, which psoDestroy destroys), and
// gfxNbAdoptClassPipe installs the specialised pipe atomically under g_nb_mu (or releases it if one is installed).
typedef struct { ExecPipelineDesc e; Stage st[3], layers; ExecHandle base; int is_compute, pending; } PsoClassDefer;   // layers: gridLayersStage's, empty for all but the grid pipelines
static pthread_mutex_t g_cls_defer_mu = PTHREAD_MUTEX_INITIALIZER;
static GfxPso *g_cls_defer_head;
static _Atomic uint32_t g_cls_defer_pending;
static _Atomic uint64_t g_cls_deferred_cnt;
static _Atomic uint64_t g_cls_drained_cnt;

uint64_t gfxPsoClassDeferredForTest(void) { return atomic_load_explicit(&g_cls_deferred_cnt, memory_order_relaxed); }
uint64_t gfxPsoClassDrainedForTest(void)  { return atomic_load_explicit(&g_cls_drained_cnt, memory_order_relaxed); }

static void psoClassDrop(PsoClassDefer *c) {
  for (int i = 0; i < 3; i++) stageFreeSlots(&c->st[i]);
  stageFreeSlots(&c->layers);
  c->base = 0;
  c->pending = 0;
}
static void clsDeferUnlinkLocked(GfxPso *p) {
  if (!p->cls_defer_pprev) return;
  *p->cls_defer_pprev = p->cls_defer_next;
  if (p->cls_defer_next) p->cls_defer_next->cls_defer_pprev = p->cls_defer_pprev;
  p->cls_defer_next = NULL;
  p->cls_defer_pprev = NULL;
}
// W14-C: stash an optional .st.classes load onto p->lazy while a strict wait is actively blocked
// (d->pso_waiters > 0), freeing the urgent PSO worker immediately for the next item in the batch.
static int clsDeferStash(GfxPso *p, int is_rect, PsoClassDefer *c) {
  if (!p || !p->lazy || p->dropped) return 0;
  PsoClassDefer *node = malloc(sizeof *node);
  if (!node) return 0;
  *node = *c;
  const unsigned slot = is_rect ? 1u : 0u;
  int stashed = 0;
  pthread_mutex_lock(&g_cls_defer_mu);
  if (p->lazy && !p->dropped && !p->lazy->deferred_class[slot]) {
    p->lazy->deferred_class[slot] = node;
    if (!p->cls_defer_pprev) {
      p->cls_defer_next = g_cls_defer_head;
      if (g_cls_defer_head) g_cls_defer_head->cls_defer_pprev = &p->cls_defer_next;
      p->cls_defer_pprev = &g_cls_defer_head;
      g_cls_defer_head = p;
    }
    atomic_fetch_add_explicit(&g_cls_defer_pending, 1u, memory_order_seq_cst);   // before the look at pso_waiters in psoClassRun
    stashed = 1;
  }
  pthread_mutex_unlock(&g_cls_defer_mu);
  if (!stashed) {
    free(node);   // caller still owns c->st[]
    return 0;
  }
  memset(c, 0, sizeof *c);   // ownership transferred to node
  atomic_fetch_add_explicit(&g_cls_deferred_cnt, 1u, memory_order_relaxed);
  return 1;
}
static void clsDeferDestroy(GfxPso *p) {
  if (!p) return;
  PsoClassDefer *stolen[2] = {NULL, NULL};
  uint32_t removed = 0u;
  pthread_mutex_lock(&g_cls_defer_mu);
  clsDeferUnlinkLocked(p);
  if (p->lazy) {
    for (int i = 0; i < 2; i++) {
      if (p->lazy->deferred_class[i]) {
        stolen[i] = (PsoClassDefer *)p->lazy->deferred_class[i];
        p->lazy->deferred_class[i] = NULL;
        removed++;
      }
    }
  }
  pthread_mutex_unlock(&g_cls_defer_mu);
  if (removed) atomic_fetch_sub_explicit(&g_cls_defer_pending, removed, memory_order_acq_rel);
  for (int i = 0; i < 2; i++) {
    if (stolen[i]) { psoClassDrop(stolen[i]); free(stolen[i]); }
  }
}
void gfxPsoDrainDeferredClasses(GfxDevice *d) {
  if (!d || !atomic_load_explicit(&g_cls_defer_pending, memory_order_acquire) ||
      atomic_load_explicit(&d->pso_quiesced, memory_order_acquire) ||
      atomic_load_explicit(&d->pso_waiters, memory_order_acquire) != 0)
    return;
  for (;;) {
    if (atomic_load_explicit(&d->pso_quiesced, memory_order_acquire) ||
        atomic_load_explicit(&d->pso_waiters, memory_order_acquire) != 0)
      break;
    GfxPso *p = NULL;
    PsoClassDefer *stolen[2] = {NULL, NULL};
    uint32_t removed = 0u;
    pthread_mutex_lock(&g_cls_defer_mu);
    for (GfxPso *cur = g_cls_defer_head; cur; ) {
      GfxPso *next = cur->cls_defer_next;
      if (cur->o.dev != d) { cur = next; continue; }
      clsDeferUnlinkLocked(cur);
      if (!sibTryPin(cur)) { cur = next; continue; }
      if (cur->lazy) {
        for (int i = 0; i < 2; i++) {
          if (cur->lazy->deferred_class[i]) {
            stolen[i] = (PsoClassDefer *)cur->lazy->deferred_class[i];
            cur->lazy->deferred_class[i] = NULL;
            removed++;
          }
        }
      }
      p = cur;
      break;
    }
    pthread_mutex_unlock(&g_cls_defer_mu);
    if (!p) break;
    if (removed) atomic_fetch_sub_explicit(&g_cls_defer_pending, removed, memory_order_acq_rel);
    for (int i = 0; i < 2; i++) {
      if (!stolen[i]) continue;
      if (!p->dropped && !atomic_load_explicit(&d->pso_quiesced, memory_order_acquire))
        loadClassPipelines(d, stolen[i]->base, &stolen[i]->e, stolen[i]->st, &stolen[i]->layers, stolen[i]->is_compute);
      psoClassDrop(stolen[i]);
      free(stolen[i]);
      atomic_fetch_add_explicit(&g_cls_drained_cnt, 1u, memory_order_relaxed);
    }
    gfxLifeDrop(&p->o);
  }
}
static void psoClassRun(GfxDevice *d, GfxPso *p, int is_rect, PsoClassDefer *c) {
  const int legacy_inline = (atomic_load_explicit(&g_gfx_r8668b_legacy, memory_order_relaxed) & GFX_R8668B_LEGACY_CLASS) != 0;
  if (!c->base) {
    if (!legacy_inline && d && !atomic_load_explicit(&d->pso_waiters, memory_order_acquire))
      gfxPsoDrainDeferredClasses(d);
    return;
  }
  const GfxPsoClassHookFn hook = atomic_load_explicit(&g_pso_class_hook, memory_order_acquire);
  if (hook) hook(d, p, is_rect, c->pending);
  if (c->pending) {
    if (atomic_load_explicit(&d->pso_quiesced, memory_order_acquire)) {
      psoClassDrop(c);
      return;
    }
    if (!legacy_inline && atomic_load_explicit(&d->pso_waiters, memory_order_acquire) != 0 &&
        clsDeferStash(p, is_rect, c)) {
      // The wait may have ended between the two: it saw an empty list and woke nobody.
      if (!atomic_load_explicit(&d->pso_waiters, memory_order_seq_cst)) gfxBgPsoClassWake(d);
      return;
    }
    loadClassPipelines(d, c->base, &c->e, c->st, &c->layers, c->is_compute);
  }
  psoClassDrop(c);
  if (!legacy_inline && !atomic_load_explicit(&d->pso_waiters, memory_order_acquire))
    gfxPsoDrainDeferredClasses(d);
}
// R86-20b-1: a stage emits 64-bit (ulong) texture atomics. Exec refuses such a pipeline without Apple9 and checks
// the bound RG32 atomic UAVs of its legacy draws. Set wherever a desc gets its stage libraries.
static inline uint8_t stagesAtomic64(const Stage st[3], int is_compute) {
  return (is_compute ? st[2].r.atomic64 : (st[0].r.atomic64 | st[1].r.atomic64)) ? 1u : 0u;
}
// R86-24b: one stage's positive-only LS bits (include/exec.h). IMG_STATIC (L2) only with the stage's slot table attached
// whole (or no slot at all); RB_SLOT (L5) only for this build's legacy MSL (no MSC ABI). Exec clears RB_SLOT on a
// shader-pack stage (the pack replaces the library at pipeline creation).
static inline uint32_t stageLsBits(const Stage *st, int with_slots) {
  if (!st->lib) return 0u;
  uint32_t b = 0u;
  if (with_slots && (st->r.img_wr_static & 1u) &&
      (st->r.bind_nslots == 0u || (st->bind_slots && st->nbind_slots == (uint32_t)st->r.bind_nslots)))
    b |= XN_STAGE_STORES_IMG_STATIC;
  if (st->r.rb_slot_mark && !(st->msc_abi && st->msc_abi_bytes)) b |= XN_STAGE_STORES_RB_SLOT;
  return b;
}
// R86-24b: a legacy fallback desc (force_no_nb: no slot table, no ABI) keeps its base desc's store summaries (often 0:
// a lazy PSO's desc is saved before attachStageBindSlots); only the L5 bit is its own (its stages were compiled again,
// as legacy MSL), set whatever KNOWN says (exec reads RB_SLOT alone; KNOWN / IMG keep their meaning). IMG_STATIC is
// the base pipeline's to prove (exec reads it on the base object only).
static inline void stagesSetLegacyLsBits(ExecPipelineDesc *e, const Stage st[3], int is_compute) {
  const uint32_t clr = ~(XN_STAGE_STORES_IMG_STATIC | XN_STAGE_STORES_RB_SLOT | XN_STAGE_STORES_NB_EXACT |
                         XN_STAGE_STORES_NB_STATIC_WRITES);
  e->stage_stores &= clr; e->ps_stage_stores &= clr; e->geom_stage_stores &= clr;
  if (is_compute) {
    e->stage_stores |= stageLsBits(&st[2], 0) & XN_STAGE_STORES_RB_SLOT;
  } else {
    e->geom_stage_stores |= stageLsBits(&st[0], 0) & XN_STAGE_STORES_RB_SLOT;
    e->ps_stage_stores |= stageLsBits(&st[1], 0) & XN_STAGE_STORES_RB_SLOT;
  }
}
// R86-36: the two ExecPipelineDesc inputs a shader-pack lookup (exec_metal.m execPipelineEx -> XNShaderPack apply:) keys
// on besides the stock library bytes. Runtime (lazy PSO creation, attachStageBindSlots) and the precompiler (wlWorker)
// both go through these, so precompile archives the exact packed replacement pipeline gameplay asks for.
// Guest hash: gfxHash of each present guest container (geometry, pixel, compute); an absent stage stays 0.
void gfxPsoSetGuestHashes(ExecPipelineDesc *e, const void *const blob[3], const size_t len[3]) {
  for (int i = 0; i < 3; i++)
    if (blob[i] && len[i]) e->guest_hash[i] = gfxHash(blob[i], len[i]);
}
// MSC ABIs: graphics geom_msc_abi = the geometry stage's (as is), msc_abi = the pixel stage's (when non-empty);
// compute msc_abi = the compute stage's (when non-empty), no geom_msc_abi.
void gfxPsoSetMscAbis(ExecPipelineDesc *e, int is_compute, const void *const abi[3], const uint32_t abi_bytes[3]) {
  e->geom_msc_abi = is_compute ? NULL : abi[0];
  e->geom_msc_abi_bytes = is_compute ? 0u : abi_bytes[0];
  e->msc_abi = NULL; e->msc_abi_bytes = 0u;
  const int k = is_compute ? 2 : 1;
  if (abi[k] && abi_bytes[k] > 0u) {
    e->msc_abi = abi[k];
    e->msc_abi_bytes = abi_bytes[k];
  }
}
static inline void attachStageBindSlots(ExecPipelineDesc *e, const Stage st[3], int is_compute) {
  e->atomic64 = stagesAtomic64(st, is_compute);
  e->bind_slots = NULL; e->nbind_slots = 0u; e->bind_plan_hash = 0ull;
  e->geom_bind_slots = NULL; e->ngeom_bind_slots = 0u; e->geom_bind_plan_hash = 0ull;
  e->pixel_bind_slots = NULL; e->npixel_bind_slots = 0u; e->pixel_bind_plan_hash = 0ull;
  { const void *abi[3] = {st[0].msc_abi, st[1].msc_abi, st[2].msc_abi};
    const uint32_t ab[3] = {st[0].msc_abi_bytes, st[1].msc_abi_bytes, st[2].msc_abi_bytes};
    gfxPsoSetMscAbis(e, is_compute, abi, ab); }   // R86-36: shared with the precompiler (wlWorker)
  e->cs_no_1d = is_compute && st[2].r.cs_no_1d;
  // R85-9 (XNATIVE_CULL_OVERLAP): the compiled reflection's store summary. Known only when the program's main
  // stage was loaded; an absent pixel stage has a zero reflection and stores nothing.
  e->stage_stores = 0u;
  if (is_compute ? (st[2].lib != NULL) : (st[0].lib != NULL)) {
    uint32_t sm = is_compute ? st[2].r.stores_memory : (st[0].r.stores_memory | st[1].r.stores_memory);
    uint32_t si = is_compute ? st[2].r.stores_image : (st[0].r.stores_image | st[1].r.stores_image);
    e->stage_stores = XN_STAGE_STORES_KNOWN | (sm ? XN_STAGE_STORES_MEM : 0u) | (si ? XN_STAGE_STORES_IMG : 0u);
  }
  // R86-19b-2: the pixel stage's own summary (graphics only; 0 = unknown for compute or when stage_stores is unknown).
  // An absent pixel stage stores nothing (as above).
  e->ps_stage_stores = 0u;
  if (!is_compute && (e->stage_stores & XN_STAGE_STORES_KNOWN))
    e->ps_stage_stores = st[1].lib ? (XN_STAGE_STORES_KNOWN | (st[1].r.stores_memory ? XN_STAGE_STORES_MEM : 0u) |
                                      (st[1].r.stores_image ? XN_STAGE_STORES_IMG : 0u))
                                   : XN_STAGE_STORES_KNOWN;
  // R86-24b (L1): the geometry stage's own summary, exactly as the pixel stage's (KNOWN only with stage_stores KNOWN;
  // stage_stores KNOWN implies the geometry library was loaded).
  e->geom_stage_stores = 0u;
  if (!is_compute && (e->stage_stores & XN_STAGE_STORES_KNOWN))
    e->geom_stage_stores = st[0].lib ? (XN_STAGE_STORES_KNOWN | (st[0].r.stores_memory ? XN_STAGE_STORES_MEM : 0u) |
                                        (st[0].r.stores_image ? XN_STAGE_STORES_IMG : 0u))
                                     : XN_STAGE_STORES_KNOWN;
  // R86-24b (L2 / L5): per-stage proof bits (compute: in stage_stores; graphics: in the per-stage summaries only).
  if (is_compute) {
    if (e->stage_stores & XN_STAGE_STORES_KNOWN) e->stage_stores |= stageLsBits(&st[2], 1);
  } else {
    if (e->geom_stage_stores & XN_STAGE_STORES_KNOWN) e->geom_stage_stores |= stageLsBits(&st[0], 1);
    if (e->ps_stage_stores & XN_STAGE_STORES_KNOWN) e->ps_stage_stores |= stageLsBits(&st[1], 1);
  }
  if (is_compute) {
    if (st[2].bind_slots && st[2].nbind_slots > 0u) {
      e->bind_slots = st[2].bind_slots;
      e->nbind_slots = st[2].nbind_slots;
      e->bind_plan_hash = st[2].bind_plan_hash;
      // R86-67B / R86-80A (XNATIVE_BAR_DEFER_NB): the route=nb access set is the slot table (include/exec.h NB_EXACT).
      // A legacy (non-MSC) stage only; BIND_PLAN_F_HAS_SCRATCH is strictly per-lane private Metal stack (CONTRACT.md:16),
      // never guest-visible, so it does not refuse NB_EXACT.
      // When BVH or read-only dynamic/escaped accesses are present but ALL writes/atomics are proven on static slots,
      // set XN_STAGE_STORES_NB_STATIC_WRITES so exec runs bd_coll_nb for exact writes and widens READS ONLY.
      const uint32_t pf = st[2].r.bind_plan_flags;
      const int nb_base = (e->stage_stores & XN_STAGE_STORES_KNOWN) && !(st[2].msc_abi && st[2].msc_abi_bytes) &&
                          st[2].nbind_slots == (uint32_t)st[2].r.bind_nslots;
      const int nb_all_static = (pf & BIND_PLAN_F_ALL_STATIC) && !(pf & BIND_PLAN_F_HAS_ESCAPED) &&
                                st[2].r.bind_n_dynamic == 0u && st[2].r.bind_n_escaped == 0u;
      if (nb_base && nb_all_static && !(pf & BIND_PLAN_F_HAS_BVH)) {
        e->stage_stores |= XN_STAGE_STORES_NB_EXACT;
      } else if (nb_base && (nb_all_static ||
                             (!st[2].r.stores_memory && !st[2].r.stores_image) ||
                             (!st[2].r.stores_memory && (st[2].r.img_wr_static & 1u)) ||
                             (st[2].r.img_wr_static & 2u))) {
        e->stage_stores |= XN_STAGE_STORES_NB_STATIC_WRITES;
      }
    }
  } else {
    if (st[0].bind_slots && st[0].nbind_slots > 0u) {
      e->geom_bind_slots = st[0].bind_slots;
      e->ngeom_bind_slots = st[0].nbind_slots;
      e->geom_bind_plan_hash = st[0].bind_plan_hash;
    }
    if (st[1].bind_slots && st[1].nbind_slots > 0u) {
      e->pixel_bind_slots = st[1].bind_slots;
      e->npixel_bind_slots = st[1].nbind_slots;
      e->pixel_bind_plan_hash = st[1].bind_plan_hash;
    }
  }
}
// R65 / R80 routed these vehicle meshes to MSL: "Apple 10 MSC emits non-finite tangents (param7 holds infinities, the
// material packs a NaN normal as 0x000000)". R86-24a T1-1 found the cause in our DXIL lowering, not in MSC: their
// tangents are tbuffer_load_format BUF_FMT_2_10_10_10_UNORM, which dxil_emit read as one raw dword (x = the packed
// word as a float, y..w = 0) before v_fma_f32 x*2-1. With every buffer format decoded exactly, the meshes take MSC
// like every other mesh. XNATIVE_R65_MESH_FALLBACK=1 restores the old routing (diagnostic A/B only; read per call so
// a test can flip it; the stage-cache key carries the route flag).
static int gfxR65MeshFallback(void) {
  const char *v = getenv("XNATIVE_R65_MESH_FALLBACK");
  return v && v[0] == '1' && v[1] == '\0';
}
// Strong definition in src/exec/exec_rt.m; the shader-only test links have none (no Metal scene: no routing).
__attribute__((weak)) XnHwRtMode xnHwRtMode(void) { return XN_HW_RT_OFF; }
static uint32_t xnRtBranchFlag(uint64_t guest_hash) {
  const char *v = getenv("XNATIVE_RT_BRANCHES");
  if (v && *v) return atoi(v) > 0 ? SHADER_OPT_RT_BRANCH : 0u;
  if (!xnHeavyOn()) return 0u;
  for (size_t i = 0; i < sizeof kXnRtBranch / sizeof kXnRtBranch[0]; i++) if (kXnRtBranch[i] == guest_hash) return SHADER_OPT_RT_BRANCH;
  return 0u;
}
uint32_t gfxStageRouteFlags(ShaderStage stage, uint64_t guest_hash) {
  if (stage == SHADER_STAGE_COMPUTE)
    return xnRtShadowFix(guest_hash) && xnHwRtMode() == XN_HW_RT_ONLY ? SHADER_OPT_NO_MSC | SHADER_OPT_RT_NATIVE | xnRtBranchFlag(guest_hash) : 0u;
  if (stage != SHADER_STAGE_MESH || !gfxR65MeshFallback()) return 0;
  switch (guest_hash) {
    case 0x760d54e01171e71dull: // body
    case 0x90f9b8f025e7b4e0ull: // trim
    // Both wheel containers produce the same MSC library.
    case 0x0c3798fa2b9c67b4ull:
    case 0x840e647ea69fffe3ull:
      return SHADER_OPT_NO_MSC;
    default: return 0;
  }
}

static int gfxRtOwnFallback(uint64_t guest_hash) {
  return xnHwRtMode() == XN_HW_RT_ONLY && xnRtOwnText(guest_hash) && !xnRtShadowFix(guest_hash);
}

// R80 (XNATIVE_R65_MESH_FALLBACK=1 only): damaged / deformed vehicle mesh variants share the 5-pair packed half4
// secondary-basis output signature (10 l*/h* attributes); the old rule routed every >= 5-pair mesh to MSL.
uint32_t gfxStageRouteFlagsOpts(ShaderStage stage, uint64_t guest_hash, const ShaderCompileOpts *opt) {
  uint32_t fl = gfxStageRouteFlags(stage, guest_hash);
  if (stage == SHADER_STAGE_COMPUTE && xnTexFence(guest_hash)) fl |= SHADER_OPT_TEX_FENCE;
  if (stage == SHADER_STAGE_COMPUTE && xnSoftF64(guest_hash)) fl |= SHADER_OPT_SOFT_F64;   // the game and the precompile both come through here
  if (stage == SHADER_STAGE_MESH && opt && gfxR65MeshFallback() &&
      __builtin_popcount(opt->extra_attr_l_mask & opt->extra_attr_h_mask) >= 5) {
    fl |= SHADER_OPT_NO_MSC;
  }
  // A stage without the native binding is a fallback: for these ray shaders, our own version against the Metal scene.
  if (stage == SHADER_STAGE_COMPUTE && opt && !(opt->flags & SHADER_OPT_NATIVE_BIND) && gfxRtOwnFallback(guest_hash))
    fl |= SHADER_OPT_NO_MSC | SHADER_OPT_RT_NATIVE | xnRtBranchFlag(guest_hash);
  return fl;
}

// XNATIVE_PROVEN, two bits: 1 compute programs, 2 pixel programs, 3 both (the pixel form can cost Apple's compiler minutes).
// SHADER_OPT_PROVEN for every compute program and SHADER_OPT_PROVEN_PIXEL for every pixel program; of the compute programs not for those with an open difference (xnProvenOpen). The translator proves each form for the program at hand. Off by default while a shader pack plays: its rows are found by
// the hash of our library, and the libraries change.
static int provenOn(int bit) {
  static _Atomic int on = -1;
  int v = atomic_load_explicit(&on, memory_order_relaxed);
  if (v < 0) { const char *t = getenv("XNATIVE_PROVEN"); v = t ? atoi(t) & 3 : 0; atomic_store_explicit(&on, v, memory_order_relaxed); }
  return (v & bit) != 0;
}
// Proven forms of compute programs take a SIMD group for 32 threads in a row; the GPU was asked at the start (exec_lane_order.inc, whose function replaces this one in the game). Without an exec: yes.
__attribute__((weak)) int execLaneOrder(void) { return 1; }
static int laneOrderOk(void) {
  static _Atomic int known = -1;
  int v = atomic_load_explicit(&known, memory_order_relaxed);
  if (v < 0) { v = execLaneOrder(); atomic_store_explicit(&known, v, memory_order_relaxed); }
  return v;
}
static int constReadsOn(void) {
  const char *on = getenv("XNATIVE_CONST_READS");
  return on && !strcmp(on, "1");
}
// Only a possible picture write needs another file. Look at every word, even past s_endpgm (a branch may land there).
// MIMG as in decode.c, including the high opcode bit. A literal that looks like a store costs only a cache miss.
static uint32_t constReadsFlag(const void *code, size_t len) {
  if (!constReadsOn()) return 0;
  gpuProgram p; char why[160];
  if (gpuOpen(code, len, &p, why) != GPU_OK) return 0;
  uint32_t flag = 0;
  for (uint32_t i = 0; p.stage == GPU_PIXEL && i < p.words; i++) {
    const uint32_t w = p.code[i];
    if (w >> 26 != 0x3cu) continue;
    const unsigned op = (w >> 18 & 127u) | (w & 1u) << 7;
    if ((op >= 8 && op <= 11) || (op >= 15 && op <= 31 && op != 19) ||
        op == 82 || op == 83 || op == 90 || op == 91 || op == 118 || op == 119 || op == 121 || op == 122) {
      flag = SHADER_OPT_CONST_READS; break;
    }
  }
  gpuClose(&p);
  return flag;
}
// SHADER_OPT_SHORT_PIXEL for the pixel shaders of xn_short_pixels.h, SHADER_OPT_HELPERS for those of xn_helper_pixels.h (the short form has it anyway). The game (stageEx) and the precompile must ask alike, or the game misses its cache.
static uint32_t shortPixelFlag(ShaderStage want, const void *code, size_t len) {
  if (want != SHADER_STAGE_PIXEL || !code || !len) return 0u;
  const uint64_t h = gfxHash(code, len);
  return constReadsFlag(code, len) | (provenOn(2) ? (uint32_t)SHADER_OPT_PROVEN_PIXEL | (xnHalfPairs(h) ? (uint32_t)SHADER_OPT_HALF_PAIRS : 0u) : 0u) | (xnShortPixel(h) ? (uint32_t)SHADER_OPT_SHORT_PIXEL : xnHelperPixel(h) ? (uint32_t)SHADER_OPT_HELPERS : 0u);
}
// XNATIVE_FORMAT_TABLE=1: compute programs that read or write a buffer whose format is known only at run time look the format up in a constant table (SHADER_OPT_FORMAT_TABLE). No list: the
// program's own instructions decide. Off by default.
static int formatTableOn(void) {
  static _Atomic int on = -1;
  int v = atomic_load_explicit(&on, memory_order_relaxed);
  if (v < 0) { const char *t = getenv("XNATIVE_FORMAT_TABLE"); v = t && atoi(t) > 0; atomic_store_explicit(&on, v, memory_order_relaxed); }
  return v;
}
// SHADER_OPT_LEAN_GEOMETRY for the shaders of xn_lean_geometry.h, asked for in the same three places.
static uint32_t leanGeometryFlag(ShaderStage want, const void *code, size_t len) {
  if (want == SHADER_STAGE_COMPUTE && code && len) {
    const uint64_t g = gfxHash(code, len);
    return (xnGroupList(g) ? (uint32_t)SHADER_OPT_GROUP_LIST : 0u) |   // xn_group_list.h
           (formatTableOn() && shaderReadsFormats(code, len) ? (uint32_t)SHADER_OPT_FORMAT_TABLE : 0u) |
           (provenOn(1) && !xnProvenOpen(g) && laneOrderOk() ? (uint32_t)SHADER_OPT_PROVEN : 0u) |
           (xnOneLaneCompute(g) ? (uint32_t)SHADER_OPT_ONE_LANE | (xnPlainMul(g) ? (uint32_t)SHADER_OPT_PLAIN_MUL : 0u) : 0u);
  }
  if ((want != SHADER_STAGE_VERTEX && want != SHADER_STAGE_MESH) || !code || !len) return 0u;
  const uint64_t h = gfxHash(code, len);
  if (want == SHADER_STAGE_MESH && xnQuadGround(h)) return (uint32_t)(gpuc2Corners() && xnOneLaneProven() ? SHADER_OPT_ALONE : SHADER_OPT_QUAD_MESH);   // XNATIVE_CORNERS: the proof takes these three as well
  if (want == SHADER_STAGE_MESH && xnLeanBurnt(h)) return (uint32_t)SHADER_OPT_MESH_FORMAT;
  if (want == SHADER_STAGE_MESH && xnOneLaneProven() && !xnLargeMesh(h)) return (uint32_t)SHADER_OPT_ALONE;
  if (want == SHADER_STAGE_MESH && xnOneLane(h)) return (uint32_t)(SHADER_OPT_QUAD_MESH | SHADER_OPT_MESH_FORMAT);
  if (want == SHADER_STAGE_VERTEX) return xnLeanDent(h) ? (uint32_t)SHADER_OPT_LEAN_GEOMETRY : 0u;
  if (!xnLargeMesh(h)) return 0u;
  static _Atomic uint64_t said[32];   // a line for each of them the first time it is needed (built or from the cache)
  for (int i = 0; i < 32; i++) {
    uint64_t was = 0;
    if (atomic_compare_exchange_strong(&said[i], &was, h)) { fprintf(stderr, "[LARGE_MESH] %016llx takes the shorter route, number %d\n", (unsigned long long)h, i + 1); break; }
    if (was == h) break;
  }
  return (uint32_t)SHADER_OPT_LEAN_GEOMETRY;
}

// The passes of the shader's row in xn_heavy.h (XNATIVE_HEAVY=1). Asked for in the same three places as the others, after the route and before roundsFlag. NULL without a row.
// With XNATIVE_CUT=1 also SHADER_FORM_CUT for every compute program on the converter route: in the key even where nothing is cut, so that switching it off brings today's files back.
static int cutOn(void) {
  static _Atomic int on = -1;
  int v = on;
  if (v < 0) { const char *t = getenv("XNATIVE_CUT"); on = v = t && atoi(t) > 0; }
  return v;
}
// XNATIVE_STATED=1: SHADER_FORM_RT_STATED for our own text of the ray shaders that have a row in gpuc/compile/stated.h. Only for making the copies that form_facts.tsv guards, never for playing. Off by default.
static int statedOn(void) { const char *t = getenv("XNATIVE_STATED"); return t && t[0] == '1' && !t[1]; }
static const XnHeavy *heavyAsk(ShaderStage want, const void *code, size_t len, ShaderCompileOpts *opt) {
  if (cutOn() && want == SHADER_STAGE_COMPUTE && !(opt->flags & (SHADER_OPT_NO_MSC | SHADER_OPT_RT_NATIVE)) && mayUseMsc(mscMode(want))) opt->target_uint_mask |= SHADER_FORM_CUT;
  if (want == SHADER_STAGE_COMPUTE && (opt->flags & SHADER_OPT_RT_NATIVE) && statedOn()) opt->target_uint_mask |= SHADER_FORM_RT_STATED;
  const XnHeavy *r = code && len && xnHeavyOn() ? xnHeavy(want, gfxHash(code, len), code, len) : NULL;
  if (!r || (want == SHADER_STAGE_COMPUTE && !laneOrderOk())) return NULL;
  uint32_t fl = r->opts;
  if ((fl & SHADER_OPT_ROUNDS) && want == SHADER_STAGE_COMPUTE && ((opt->flags & (SHADER_OPT_NO_MSC | SHADER_OPT_RT_NATIVE)) || !mayUseMsc(mscMode(want)))) fl &= ~(uint32_t)SHADER_OPT_ROUNDS;   // as roundsFlag: only the converter route knows it
  opt->flags |= fl;
  if (want == SHADER_STAGE_COMPUTE) opt->target_uint_mask |= r->forms;
  return r;
}
// SHADER_OPT_ROUNDS (xn_rounds.h) for a compute stage that came out as our Metal text with the counter of living waves. It looks at the stage translated without the option, which is made first
// if the cache has none: opt holds every other flag already. Asked for in the same three places as the two above, after them.
static uint32_t roundsFlag(ShaderStage want, const void *code, size_t len, const ShaderCompileOpts *opt) {
  if (want != SHADER_STAGE_COMPUTE || !code || !len || !xnRoundsOn() || (opt->flags & (SHADER_OPT_NO_MSC | SHADER_OPT_RT_NATIVE | SHADER_OPT_ONE_LANE))) return 0u;
  if ((opt->target_uint_mask & SHADER_FORM_TEXT) || xnRoundsStaysText(gfxHash(code, len))) return 0u;   // the Metal text on purpose, by its row in xn_heavy.h (0123c955) or its line of facts; the converter would take that away again
  const char *msc = mscMode(want);
  if (!mayUseMsc(msc)) return 0u;
  pthread_once(&g_sc_once, scInit);
  if (!g_sc_ok) return 0u;
  ShaderCompileOpts o = *opt;
  o.flags &= ~(uint32_t)SHADER_OPT_ROUNDS;
  char path[640];
  scKeyPath(msc, path, want, &o, code, len);
  ShaderOutput so; memset(&so, 0, sizeof so);
  const int hit = scRead(path, &so);
  if (!hit) {
    if (compileStage(1, code, len, &o, NULL, &so) != SHADER_OK) { shaderFree(&so); return 0u; }
    scWrite(path, &so);
  }
  const uint32_t fl = !so.msc_abi && (xnRoundsText(so.ir_bytes, so.ir_len) || xnRoundsHalf(code, len)) ? (uint32_t)SHADER_OPT_ROUNDS : 0u;
  if (hit) { free(so.ir_bytes); free(so.bind_slots); free(so.msc_abi); }
  else shaderFree(&so);
  return fl;
}
// Everything a stage's code adds to the options it is asked for with. One function for the game (stageEx), the precompile (wlCompileStage) and its versions with fixed formats (wlBuildClassStage):
// whoever leaves something out writes files under a name the game never asks for.
static const XnHeavy *stageAsk(ShaderStage want, const void *code, size_t len, ShaderCompileOpts *opt) {
  if (code && len && (want == SHADER_STAGE_MESH || want == SHADER_STAGE_COMPUTE)) opt->flags |= gfxStageRouteFlagsOpts(want, gfxHash(code, len), opt);
  opt->flags |= shortPixelFlag(want, code, len) | leanGeometryFlag(want, code, len);
  if (want == SHADER_STAGE_PIXEL && code && len && xnShortHand(gfxHash(code, len))) opt->target_uint_mask |= SHADER_PIXEL_FORM_HAND;
  const XnHeavy *heavy = heavyAsk(want, code, len, opt);
  opt->flags |= roundsFlag(want, code, len, opt);
  return heavy;
}

// One line for each file a listed shader is played from: its row's passes and whether the cache had it.
static void heavyTell(const XnHeavy *r, ShaderStage want, const ShaderCompileOpts *opt, const char *file, int hit) {
  static _Atomic uint64_t said[256];
  uint64_t k = r->id ^ strtoull(file, NULL, 16);
  for (int i = 0; i < 256; i++) {
    uint64_t was = 0;
    if (atomic_compare_exchange_strong(&said[i], &was, k)) break;
    if (was == k) return;
    if (i == 255) return;
  }
  fprintf(stderr, "[HEAVY] %016llx %s passes %08x forms %x file %.16s: %s\n", (unsigned long long)r->id, want == SHADER_STAGE_COMPUTE ? "compute" : want == SHADER_STAGE_MESH ? "mesh" : "drawing",
          r->opts & opt->flags, want == SHADER_STAGE_COMPUTE ? opt->target_uint_mask : 0u, file[0] ? file : "-", hit ? "in the cache" : "translated now");
}
static _Atomic uint64_t g_checked_stages[2];
void gfxCheckedStages(uint64_t out[2]) {
  for (int i = 0; i < 2; i++) out[i] = atomic_load_explicit(&g_checked_stages[i], memory_order_relaxed);
}
static HRESULT stageEx(GfxDevice *d, GfxPso *p, int slot, ShaderStage want, const D3D12_SHADER_BYTECODE *code, const D3D12_INPUT_LAYOUT_DESC *il, const ShaderCompileOpts *vopt, int want_rect, uint32_t um, uint32_t sm, const VariantProof *vp, int force_no_nb, int record_plan, Stage *o, const char *where) {
  if (xnrecOn() && code && !vp && !force_no_nb) xnrecPsoShader(p, (uint32_t)slot, code->pShaderBytecode, code->BytecodeLength);   // MC2-DESCRANGE
  ShaderOutput so; memset(&so, 0, sizeof so);
  uint32_t first = 0, n = 0;
  if ((!code->pShaderBytecode || !code->BytecodeLength) &&
      !(want == SHADER_STAGE_PIXEL && vopt && (vopt->flags & SHADER_OPT_STIPPLE)))
    return gfxRefuse(d, E_INVALIDARG, where, "missing shader stage %d", (int)want);
  // gpuc inlines static samplers as Metal constexpr samplers, so no upfront 8-row reservation is needed.
  ShaderCompileOpts opt;
  memset(&opt, 0, sizeof opt);
  opt.flags = SHADER_OPT_ENGINE_ABI | shaderEnvFlags();
  if (!force_no_nb && gfxNativeBindEnabled()) {
    opt.flags |= SHADER_OPT_NATIVE_BIND;
  }
  if (!d->cfg.lazy_pso) opt.flags |= SHADER_OPT_FAULT_TRAP;
  if (d->cfg.lazy_pso) opt.flags |= SHADER_OPT_FAST_MATH;
  opt.target_uint_mask = um;
  opt.target_sint_mask = sm;
  if (vopt) {
    opt.flags |= vopt->flags & (SHADER_OPT_DUAL_SOURCE_BLEND | SHADER_OPT_COMPACT_ATTRS | SHADER_OPT_PS_RT_MASK | SHADER_OPT_STIPPLE | SHADER_OPT_STIPPLE_EARLY);
    if (opt.flags & SHADER_OPT_READTHROUGH) opt.flags |= vopt->flags & SHADER_OPT_READTHROUGH_INLINE;  // MC2-RT-GPU inline retry
    if (want == SHADER_STAGE_PIXEL && (vopt->flags & SHADER_OPT_PS_RT_MASK)) {
      opt.ps_rt_chan_mask = vopt->ps_rt_chan_mask;
    }
    if (want == SHADER_STAGE_VERTEX || want == SHADER_STAGE_MESH) {
      opt.extra_attr_mask = vopt->extra_attr_mask;
      opt.extra_attr_l_mask = vopt->extra_attr_l_mask;
      opt.extra_attr_h_mask = vopt->extra_attr_h_mask;
      opt.attr_width_a = vopt->attr_width_a;
    }
  }
  const uint32_t asked_flags = opt.flags, asked_mask = opt.target_uint_mask;
  o->asked_flags = asked_flags;
  const XnHeavy *heavy = stageAsk(want, code->pShaderBytecode, code->BytecodeLength, &opt);
  if ((o->second = vp || tls_live ? 0u : xnHeavyFacts(heavy, opt.flags)) != 0u) { o->second_flags = asked_flags; o->second_mask = asked_mask; }
  if (want == SHADER_STAGE_MESH && p && p->wide) opt.flags |= SHADER_OPT_CONSERVATIVE;
  if (want == SHADER_STAGE_VERTEX) {
    if (want_rect) opt.flags |= SHADER_OPT_RECT;
    else if (p && p->wide) opt.flags |= SHADER_OPT_CONSERVATIVE | (vopt ? vopt->flags & SHADER_OPT_GRID_LAYERS : 0u);   // the second only from gridLayersStage
    if (vopt && vopt->has_vfetch_map) {
      opt.has_vfetch_map = 1;
      memcpy(opt.vfetch_slot, vopt->vfetch_slot, sizeof opt.vfetch_slot);
      memcpy(opt.vfetch_instanced, vopt->vfetch_instanced, sizeof opt.vfetch_instanced);
      memcpy(opt.vfetch_step, vopt->vfetch_step, sizeof opt.vfetch_step);
    } else if (il) {
      buildVfetchMap(code, il, &opt);
    }
  }
  pthread_once(&g_sc_once, scInit);
  const char *msc = mscMode(want);
  char sc_path[640] = "";
  int sc_hit = 0;
  ShaderErr e = SHADER_OK;
  if (g_sc_ok) {
    scKeyPath(msc, sc_path, want, &opt, code->pShaderBytecode, code->BytecodeLength);
    if (vp) {
      uint8_t vdig[32];
      gpuc2VariantProofDigest(NULL, vp, vdig);
      char vhex[17];
      static const char kH[] = "0123456789abcdef";
      for (int vi = 0; vi < 8; vi++) { vhex[2*vi] = kH[vdig[vi] >> 4]; vhex[2*vi+1] = kH[vdig[vi] & 15]; }
      vhex[16] = 0;
      size_t slen = strlen(sc_path);
      if (slen > 3u && strcmp(sc_path + slen - 3u, ".st") == 0 && slen + 20u < sizeof sc_path) {
        snprintf(sc_path + slen - 3u, sizeof sc_path - (slen - 3u), "_vp_%s.st", vhex);
      }
    }
    if (__builtin_expect(tls_live, 0) && !vp && !force_no_nb && liveStage(want, &opt, code, sc_path) < 0)
      return gfxRefuse(d, E_FAIL, where, "live shader: no version from the other build");
    if (!vp && !force_no_nb) snprintf(o->class_path, sizeof o->class_path, "%s.classes", sc_path);
    const char *sl = strrchr(sc_path, '/');
    if (sl) snprintf(o->sc_hex, sizeof o->sc_hex, "%.16s", sl + 1);
    sc_hit = scRead(sc_path, &so);
  }
  if (heavy && !vp) heavyTell(heavy, want, &opt, o->sc_hex, sc_hit);
  if (sc_hit) {
    atomic_fetch_add_explicit(&g_sc_hits, 1, memory_order_relaxed);
  } else {
    scNoteMiss();
    e = compileStage(mayUseMsc(msc), code->pShaderBytecode, code->BytecodeLength, &opt, vp, &so);
    if (e != SHADER_OK && (opt.flags & SHADER_OPT_RECT)) {
      opt.flags &= ~SHADER_OPT_RECT;
      xnAlarmLooked(XN_ALARM_REPLACED_AT_CREATION, 1);
      xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "pipeline: rectangle shader failed, plain one used", 1, "%zu bytes: %.80s", (size_t)code->BytecodeLength, so.why);
      memset(&so, 0, sizeof so);
      e = compileStage(mayUseMsc(msc), code->pShaderBytecode, code->BytecodeLength, &opt, vp, &so);
      if (e == SHADER_OK && g_sc_ok) {
        scKeyPath(msc, sc_path, want, &opt, code->pShaderBytecode, code->BytecodeLength);
        if (vp) {
          uint8_t vdig[32];
          gpuc2VariantProofDigest(NULL, vp, vdig);
          char vhex[17];
          static const char kH[] = "0123456789abcdef";
          for (int vi = 0; vi < 8; vi++) { vhex[2*vi] = kH[vdig[vi] >> 4]; vhex[2*vi+1] = kH[vdig[vi] & 15]; }
          vhex[16] = 0;
          size_t slen = strlen(sc_path);
          if (slen > 3u && strcmp(sc_path + slen - 3u, ".st") == 0 && slen + 20u < sizeof sc_path)
            snprintf(sc_path + slen - 3u, sizeof sc_path - (slen - 3u), "_vp_%s.st", vhex);
        }
      }
    }
    if (e == SHADER_OK && g_sc_ok && sc_path[0]) scWrite(sc_path, &so);
  }
  HRESULT hr = S_OK; char why[96] = "";
  if (tls_live && e == SHADER_OK && p->samp_n[slot] && so.reflect.static_sampler_count > p->samp_n[slot])
    hr = gfxRefuse(d, E_INVALIDARG, where, "live shader: %u static samplers, the pipeline has %u", so.reflect.static_sampler_count, p->samp_n[slot]);
  else if (e != SHADER_OK) hr = gfxRefuse(d, e == SHADER_REFUSED ? E_NOTIMPL : E_INVALIDARG, where, "shaderCompile: %s", so.why);
  else if (so.reflect.stage != want) hr = gfxRefuse(d, E_INVALIDARG, where, "shader is stage %d, expected %d", (int)so.reflect.stage, (int)want);
  else if (so.reflect.static_sampler_count > 8) hr = gfxRefuse(d, E_NOTIMPL, where, "%u static samplers", so.reflect.static_sampler_count);
  else if (so.reflect.user_words > GFX_MAX_USER) hr = gfxRefuse(d, E_NOTIMPL, where, "%u user words", so.reflect.user_words);
  if (hr == S_OK && !p->lazy) {
    GfxBindMap *m = &p->map[slot];
    int custom = d->cfg.reflect ? d->cfg.reflect(d->cfg.ctx, code->pShaderBytecode, code->BytecodeLength, &so.reflect, m) : 0;
    int spilled_ok = 0;
    if (custom < 0 && want == SHADER_STAGE_COMPUTE) {
      FssmReflect fr;
      FssmBindMap fm;
      char fwhy[160] = "";
      if (fssm_reflect_parse(code->pShaderBytecode, code->BytecodeLength, &fr, fwhy) == FSSM_OK &&
          fr.is_spilled_root && fr.user_words > 16u &&
          fssm_build_bind_map(&fr, 0, &fm) == FSSM_OK && fm.n <= GFX_MAX_USER) {
        memset(&p->spill_map, 0, sizeof p->spill_map);
        p->spill_map.n = fm.n;
        for (uint32_t wi = 0; wi < fm.n; wi++) {
          p->spill_map.w[wi].src = fm.w[wi].src;
          p->spill_map.w[wi].param = fm.w[wi].param;
          p->spill_map.w[wi].index = fm.w[wi].index;
        }
        if (mapOk(p->rs, &p->spill_map)) {
          memset(m, 0, sizeof *m);
          m->n = so.reflect.user_words;
          p->spill_compute = 1;
          spilled_ok = 1;
        }
      }
    }
    if (!spilled_ok) {
      if (custom < 0) hr = gfxRefuse(d, E_NOTIMPL, where, "shader reflection refused (e.g. spilled root parameters)");
      else if (!custom && !defaultMap(p->rs, want == SHADER_STAGE_VERTEX && p->nel, m)) hr = gfxRefuse(d, E_NOTIMPL, where, "binding map exceeds %d words", GFX_MAX_USER);
      else if (!mapOk(p->rs, m)) hr = gfxRefuse(d, E_INVALIDARG, where, "binding map does not match the root signature");
      else if (custom ? so.reflect.user_words != m->n : so.reflect.user_words > m->n)
        hr = gfxRefuse(d, E_INVALIDARG, where, "shader reads %u user words, map has %u", so.reflect.user_words, m->n);
      else m->n = so.reflect.user_words;
    }
  }
  if (hr == S_OK && so.reflect.static_sampler_count && !p->samp_n[slot]) {
    gfxLock(d);
    n = so.reflect.static_sampler_count;
    hr = gfxSampInternRun(d, so.reflect.static_samplers, n, &first, where);
    if (hr == S_OK) { p->samp_first[slot] = first; p->samp_n[slot] = n; }
    gfxUnlock(d);
  }
  if (hr == S_OK) {
    if (d->cfg.lazy_pso && (want == SHADER_STAGE_VERTEX || want == SHADER_STAGE_PIXEL)) {
      static _Atomic uint32_t g_live_dump = 0;
      uint32_t idx = atomic_fetch_add(&g_live_dump, 1);
      if (idx < 12) {
        char tdir[PATH_MAX], mpath[PATH_MAX];
        if (!xnRepoPath(tdir, sizeof tdir, "tmp")) snprintf(tdir, sizeof tdir, "tmp");
        scMkdirP(tdir);
        snprintf(mpath, sizeof mpath, "%s/live_pso_%02u_%s.metal", tdir, idx, want == SHADER_STAGE_VERTEX ? "vs" : "ps");
        FILE *mf = fopen(mpath, "wb");
        if (mf) { fwrite(so.ir_bytes, 1, so.ir_len, mf); fclose(mf); }
        char mbuf[256] = ""; size_t mpos = 0;
        for (uint32_t wi = 0; wi < p->map[slot].n && mpos < 220; wi++)
          mpos += (size_t)snprintf(mbuf + mpos, sizeof mbuf - mpos, " s%u=(t%u,p%u,i%u)", wi, p->map[slot].w[wi].src, p->map[slot].w[wi].param, p->map[slot].w[wi].index);
        fprintf(stderr, "[LIVE_PSO #%02u %s] pso=%p nel=%u topo=%u cull=%u ccw=%u de=%u dw=%u rtv0=%u dsv=%u uw=%u map=[%s] file=%s\n",
                idx, want == SHADER_STAGE_VERTEX ? "VS" : "PS", (void *)p, p->nel, p->topo, p->rast.CullMode,
                p->rast.FrontCounterClockwise, p->depth_enable, p->depth_write, p->rtv[0], p->dsv, so.reflect.user_words, mbuf, mpath);
      }
    }
    if (d->cfg.link) { if (!d->cfg.link(d->cfg.ctx, &so, &o->lib, &o->bytes, why)) hr = gfxRefuse(d, E_FAIL, where, "link: %s", why); }
    else if ((o->lib = malloc(so.ir_len ? so.ir_len : 1))) { memcpy(o->lib, so.ir_bytes, so.ir_len); o->bytes = so.ir_len; }
    else hr = E_OUTOFMEMORY;
  }
  // An MSC library or DXIL-lowered stage has no check in it, whatever the flags ask for.
  if (hr == S_OK && !so.msc_abi) {
    if (opt.flags & SHADER_OPT_GPU_TRIPWIRES) atomic_fetch_add_explicit(&g_checked_stages[0], 1, memory_order_relaxed);
    if (opt.flags & SHADER_OPT_FAULT_TRAP) atomic_fetch_add_explicit(&g_checked_stages[1], 1, memory_order_relaxed);
  }
  o->r = so.reflect;
  if (want == SHADER_STAGE_MESH && p && p->wide) {   // the translator widens mesh programs that store nothing and have room (mesh.c meshWide)
    xnAlarmLooked(XN_ALARM_REPLACED_AT_CREATION, 1);
    if (so.reflect.mesh_primitives != EXEC_WIDE_MESH_PRIMS)
      xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "pipeline: conservative rasterisation asked for, drawn without it", 1, "mesh shader %016llx", (unsigned long long)gfxHash(code->pShaderBytecode, code->BytecodeLength));
  }
  if (hr == S_OK && record_plan && slot >= 0 && slot < 3) {
    memcpy(p->bind_plan_digest[slot], so.reflect.bind_plan_digest, sizeof p->bind_plan_digest[slot]);
    p->bind_plan_flags[slot]    = so.reflect.bind_plan_flags;
    p->bind_nslots[slot]        = so.reflect.bind_nslots;
    p->bind_n_static_cb[slot]   = so.reflect.bind_n_static_cb;
    p->bind_n_static_view[slot] = so.reflect.bind_n_static_view;
    p->bind_n_static_samp[slot] = so.reflect.bind_n_static_samp;
    p->bind_n_static_buf[slot]  = so.reflect.bind_n_static_buf;
    p->bind_n_dynamic[slot]     = so.reflect.bind_n_dynamic;
    p->bind_n_escaped[slot]     = so.reflect.bind_n_escaped;
  }
  if (hr == S_OK && so.bind_slots && so.nbind_slots > 0u) {
    o->bind_slots = (ExecBindSlot *)so.bind_slots;
    o->nbind_slots = so.nbind_slots;
    o->bind_plan_hash = so.bind_plan_hash;
    so.bind_slots = NULL;
    so.nbind_slots = 0u;
  }
  if (hr == S_OK && so.msc_abi && so.msc_abi_bytes > 0u) {
    o->msc_abi = so.msc_abi;
    o->msc_abi_bytes = so.msc_abi_bytes;
    so.msc_abi = NULL;
    so.msc_abi_bytes = 0u;
  }
  o->stage_metallib_bytes = so.ir_len;
  o->sc_hit = (uint8_t)(sc_hit != 0);
  if (sc_hit) { free(so.ir_bytes); free(so.bind_slots); free(so.msc_abi); }
  else shaderFree(&so);
  return hr;
}
static void secondLater(GfxDevice *d, ExecHandle h, uint64_t guest, const void *code, size_t len, const Stage *st);
static void roadLater(GfxDevice *d, ExecHandle h, uint64_t guest, const void *code, size_t len, const Stage *st);
static HRESULT stage(GfxDevice *d, GfxPso *p, int slot, ShaderStage want, const D3D12_SHADER_BYTECODE *code, const D3D12_INPUT_LAYOUT_DESC *il, const ShaderCompileOpts *vopt, int want_rect, uint32_t um, uint32_t sm, Stage *o, const char *where) {
  return stageEx(d, p, slot, want, code, il, vopt, want_rect, um, sm, NULL, 0, !tls_live, o, where);
}

static ShaderStage fssmToShaderStage(FssmStage s) {
  switch (s) {
    case FSSM_STAGE_COMPUTE: return SHADER_STAGE_COMPUTE;
    case FSSM_STAGE_VERTEX:  return SHADER_STAGE_VERTEX;
    case FSSM_STAGE_PIXEL:   return SHADER_STAGE_PIXEL;
    case FSSM_STAGE_MESH:    return SHADER_STAGE_MESH;
    default:                 return SHADER_STAGE_UNKNOWN;
  }
}

// Check the same decoded, export-patched program that shaderCompile consumes.
// Walk CFG-reachable instructions from pc=0 (matching gpuc's programRead) so
// unreachable trailing constant pools after s_endpgm / unconditional s_branch
// are never decoded as code. Allowlist reads for all memory encodings, plus
// depth-tested 3D scene UAV stores/atomics when allow_scene_uav is set.
static int rasterOnly(const gpuProgram *p, int allow_scene_uav, int *out_used_uav) {
  if (out_used_uav) *out_used_uav = 0;
  const uint32_t n = p->words;
  if (!n) return 0;
  uint8_t *mark = calloc(n, 1); // 1=inst start visited, 2=branch target queued, 4=interior word
  uint32_t *todo = malloc((size_t)n * sizeof *todo);
  if (!mark || !todo) { free(mark); free(todo); return 0; }
  uint32_t top = 0;
  mark[0] = 2;
  todo[top++] = 0;
  int ended = 0, ok = 0, used_uav = 0;
  while (top) {
    uint32_t pc = todo[--top];
    while (!(mark[pc] & 1)) {
      if (pc >= n || (mark[pc] & 4)) goto done;
      Inst i;
      if (!instDecode(p->code + pc, n - pc, &i)) goto done;
      for (uint32_t k = 1; k < i.words; k++) {
        if (mark[pc + k] & (1 | 2)) goto done; // branch target or prior inst inside operand/literal
        mark[pc + k] |= 4;
      }
      mark[pc] |= 1;
      const char *name = i.row->name;
      unsigned op = i.row->op;
      int stop = 0;
      switch (i.row->enc) {
        case E_FLAT_SCRATCH:
          // Thread-private RDNA2 register spill scratch memory has zero global side effects.
          break;
        case E_SMEM: case E_FLAT: case E_FLAT_GLBL:
        case E_MUBUF: case E_MTBUF:
          if (!strstr(name, "_load_")) {
            if (i.row->enc == E_SMEM &&
                (!strcmp(name, "s_memtime") || !strcmp(name, "s_memrealtime") ||
                 !strcmp(name, "s_gl1_inv") || !strcmp(name, "s_dcache_inv") ||
                 !strcmp(name, "s_get_waveid_in_workgroup") ||
                 !strncmp(name, "s_atc_probe", 11))) {
              break;
            }
            if (i.row->enc == E_MUBUF &&
                (!strcmp(name, "buffer_gl0_inv") || !strcmp(name, "buffer_gl1_inv"))) {
              break;
            }
            if (allow_scene_uav &&
                (p->stage == GPU_PIXEL || p->stage == GPU_VERTEX || p->stage == GPU_MESH)) {
              if ((i.row->enc == E_MUBUF || i.row->enc == E_MTBUF) &&
                  (!strncmp(name, "buffer_store_", 13) || !strncmp(name, "tbuffer_store_", 14) ||
                   !strncmp(name, "buffer_atomic_", 14))) {
                used_uav = 1;
                break;
              }
              if (i.row->enc == E_FLAT_GLBL &&
                  (!strncmp(name, "global_store_", 13) || !strncmp(name, "global_atomic_", 14))) {
                used_uav = 1;
                break;
              }
              if (i.row->enc == E_FLAT &&
                  (!strncmp(name, "flat_store_", 11) || !strncmp(name, "flat_atomic_", 12))) {
                used_uav = 1;
                break;
              }
            }
            goto done;
          }
          break;
        case E_MIMG:
          // Pure read-only image ops, including MSAA texel loads and inline RT BVH ray queries
          // (image_bvh*_intersect_ray), have zero global side effects.
          if (strncmp(name, "image_load", 10) && strncmp(name, "image_sample", 12) &&
              strncmp(name, "image_gather", 12) && strcmp(name, "image_get_resinfo") &&
              strcmp(name, "image_get_lod") && strcmp(name, "image_msaa_load") &&
              strcmp(name, "image_bvh_intersect_ray") && strcmp(name, "image_bvh64_intersect_ray")) {
            if (allow_scene_uav &&
                (p->stage == GPU_PIXEL || p->stage == GPU_VERTEX || p->stage == GPU_MESH) &&
                (!strncmp(name, "image_atomic_", 13) || !strncmp(name, "image_store", 11))) {
              used_uav = 1;
              break;
            }
            goto done;
          }
          break;
        case E_DS:
          // R86-68B: every DS op with gds=0 addresses this workgroup's LDS only (reads, writes, LDS atomics such as a
          // mesh shader's ds_add_rtn_u32 / ds_or_b32 / ds_max_u32): no effect outlives the draw. Reject the global ones:
          // the GDS bit, the GWS semaphores / barrier and the ordered / append / consume counters (GDS-backed on console).
          // Before R86-68B any LDS atomic made a scene mesh shader strict (kind=not_live, a 4.3 s first-draw freeze).
          if (instField(&i, 17, 1) || !strncmp(name, "ds_gws_", 7) || !strcmp(name, "ds_consume") ||
              !strcmp(name, "ds_append") || !strcmp(name, "ds_ordered_count")) goto done;
          if ((atomic_load_explicit(&g_gfx_r8668b_legacy, memory_order_relaxed) & GFX_R8668B_LEGACY_LDS) &&
              strncmp(name, "ds_read", 7) && strncmp(name, "ds_write", 8) && strcmp(name, "ds_swizzle_b32") &&
              strcmp(name, "ds_permute_b32") && strcmp(name, "ds_bpermute_b32")) goto done;   // test-only revert
          break;
        case E_SOPP:
          if (op == 1 || op == 30) { ended = 1; stop = 1; } // s_endpgm, s_endpgm_ordered_ps_done
          else if (op == 2 || (op >= 4 && op <= 9)) {
            int64_t target = (int64_t)pc + i.words + (int16_t)i.bits;
            if (target < 0 || target >= (int64_t)n || (mark[target] & 4)) goto done;
            if (!(mark[target] & (1 | 2))) {
              mark[target] |= 2;
              todo[top++] = (uint32_t)target;
            }
            if (op == 2) stop = 1; // unconditional s_branch does not fall through
          } else if (op == 16) {
            if (p->stage != GPU_MESH || (uint16_t)i.bits != 9) goto done; // GS_ALLOC_REQ only
          } else if (op != 0 && op != 10 && op != 11 && op != 12 && op != 14 && op != 15 &&
                     op != 19 && !(op >= 31 && op <= 37)) goto done;
          break;
        case E_SOP1:
          // s_swappc_b64 (op 33) in GPU_VERTEX is the console's read-only vertex-buffer fetch shader call.
          if (op == 32 || op == 34 || (op == 33 && p->stage != GPU_VERTEX)) goto done; // setpc, non-VS swappc, rfe
          break;
        case E_SOPK:
          if (op == 22 || op >= 27) goto done; // call, subvector loops
          break;
        case E_VOP1: case E_VOP2: case E_VOPC: case E_VOP3: case E_VOP3P:
        case E_SOP2: case E_SOPC: case E_VINTRP: case E_EXP: break;
        default: goto done;
      }
      if (stop) break;
      pc += i.words;
      if (pc >= n) goto done; // fell off end of code buffer without s_endpgm/s_branch
    }
  }
  ok = ended;
  if (ok && out_used_uav) *out_used_uav = used_uav;
done:
  free(todo);
  free(mark);
  return ok;
}

static int rasterStageEx(const void *blob, size_t bytes, gpuStage want, int allow_scene_uav, int *out_used_uav) {
  if (out_used_uav) *out_used_uav = 0;
  gpuProgram prog;
  char why[160];
  if (!blob || gpuOpen(blob, bytes, &prog, why) != GPU_OK) return 0;
  int ok = prog.stage == want && rasterOnly(&prog, allow_scene_uav, out_used_uav);
  gpuClose(&prog);
  return ok;
}

static HRESULT stageLazy(GfxDevice *d, GfxPso *p, int slot, ShaderStage want, const D3D12_SHADER_BYTECODE *code, const char *where) {
  if (xnrecOn() && code) xnrecPsoShader(p, (uint32_t)slot, code->pShaderBytecode, code->BytecodeLength);   // MC2-DESCRANGE
  if (!code->pShaderBytecode || !code->BytecodeLength) return gfxRefuse(d, E_INVALIDARG, where, "missing shader stage %d", (int)want);
  FssmReflect fr; char fwhy[160] = "";
  if (fssm_reflect_parse(code->pShaderBytecode, code->BytecodeLength, &fr, fwhy) != FSSM_OK)
    return gfxRefuse(d, E_INVALIDARG, where, "fssm_reflect: %s", fwhy);
  ShaderStage got = fssmToShaderStage(fr.stage);
  // Keep gpuOpenStage's unguarded input reads in bounds (pixel depth
  // control and vertex parameters). The later optional fields are guarded.
  if (fr.stage_bytes < (p->mesh && slot == 0 ? 0x4b4u : 0x210u)) p->async_eligible = 0;
  if (fr.stage_bytes < (slot == 1 ? 0x1a0u : p->mesh ? 0x4b4u : 0x1f0u)) p->live_raster = 0;
  if (got != want) return gfxRefuse(d, E_INVALIDARG, where, "shader is stage %d, expected %d", (int)got, (int)want);
  if (slot == 1) p->early_writer = (uint8_t)gfxEarlyWriter(fr.ps_db_control);
  uint32_t uw = fr.user_words;
  if (want == SHADER_STAGE_COMPUTE && fr.is_spilled_root && fr.rsrc2_user_sgprs > 0 && uw > fr.rsrc2_user_sgprs) uw = fr.rsrc2_user_sgprs;
  if (uw > GFX_MAX_USER) return gfxRefuse(d, E_NOTIMPL, where, "%u user words", uw);
  GfxBindMap *m = &p->map[slot];
  if (want == SHADER_STAGE_COMPUTE && fr.is_spilled_root && fr.user_words > 16u) {
    FssmBindMap fm;
    if (fssm_build_bind_map(&fr, 0, &fm) != FSSM_OK || fm.n > GFX_MAX_USER)
      return gfxRefuse(d, E_NOTIMPL, where, "spilled compute bind map failed");
    memset(&p->spill_map, 0, sizeof p->spill_map);
    p->spill_map.n = fm.n;
    for (uint32_t wi = 0; wi < fm.n; wi++) {
      p->spill_map.w[wi].src = fm.w[wi].src;
      p->spill_map.w[wi].param = fm.w[wi].param;
      p->spill_map.w[wi].index = fm.w[wi].index;
    }
    if (!mapOk(p->rs, &p->spill_map)) return gfxRefuse(d, E_INVALIDARG, where, "spilled bind map does not match root signature");
    memset(m, 0, sizeof *m);
    m->n = uw;
    p->spill_compute = 1;
    return S_OK;
  }
  FssmBindMap fm;
  if (fssm_build_bind_map(&fr, uw, &fm) != FSSM_OK)
    return gfxRefuse(d, E_NOTIMPL, where, "fssm_build_bind_map failed");
  memset(m, 0, sizeof *m);
  m->n = fm.n;
  for (uint32_t wi = 0; wi < fm.n; wi++) {
    m->w[wi].src = fm.w[wi].src;
    m->w[wi].param = fm.w[wi].param;
    m->w[wi].index = fm.w[wi].index;
  }
  if (!mapOk(p->rs, m)) return gfxRefuse(d, E_INVALIDARG, where, "binding map does not match the root signature");
  return S_OK;
}

// ---- PSO worklist recording & multi-core offline precompilation ----
// ExecPipelineDescV1 and XnWorkItemHdr are declared in gfx_internal.h. xn_worklist.h reads the header by its offsets.
_Static_assert(sizeof(XnWorkItemHdr) == XN_WL_HDR && offsetof(XnWorkItemHdr, kind) == XN_WL_KIND && offsetof(XnWorkItemHdr, desc.mesh) == XN_WL_MESH &&
               offsetof(XnWorkItemHdr, blob_len) == XN_WL_LEN && GFX_WORKLIST_MAX_BLOB == XN_WL_MAX_BLOB, "xn_worklist.h does not fit XnWorkItemHdr");

// Two worklists, each an append-only file of items `--precompile` can build without the game:
//   worklist.xnw           attempted builds at first use (also includes explicitly prewarmed pipelines);
//   worklist.declared.xnw  every pipeline the game created (recorded at creation): ~78,000, most of them never drawn with
//                          in one session; precompiling it covers the game exhaustively, at hours of compiling.
typedef struct {
  pthread_mutex_t mu;
  FILE *fp;
  uint64_t *seen; // open-addressed set of item hashes; 0 = empty (wlHashItem never returns 0)
  uint32_t nseen, cap;
} Worklist;
static Worklist g_wl_used = {.mu = PTHREAD_MUTEX_INITIALIZER}, g_wl_declared = {.mu = PTHREAD_MUTEX_INITIALIZER};

// Scheduling hints only. A match always builds the actual title descriptor through
// the normal variant and cache path. Never interpret a worklist hash as a PSO key.
enum { MAX_PREWARM_HINTS = 8192 };
static struct {
  uint64_t keys[MAX_PREWARM_HINTS];
  uint8_t consumed[MAX_PREWARM_HINTS];
  uint32_t count;
  int enabled; // immutable while devices are alive
} g_hints; // protected by g_wl_declared.mu
// R86-3 (P4): the automatic hint harvest (gfxPsoAutoHintFlush; see autoHintNote). keys[written..n): not yet in the file.
static struct {
  pthread_mutex_t mu;
  uint64_t keys[MAX_PREWARM_HINTS];
  uint32_t n, written;
  int on;
  char path[1024];
} g_auto = {.mu = PTHREAD_MUTEX_INITIALIZER};

static int compareHint(const void *lhs, const void *rhs) {
  uint64_t a = *(const uint64_t *)lhs, b = *(const uint64_t *)rhs;
  return (a > b) - (a < b);
}

int gfxWorklistSetPrewarm(const char *path) {
  uint64_t *keys = NULL;
  uint32_t n = 0;
  if (path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    keys = malloc(MAX_PREWARM_HINTS * sizeof *keys);
    int valid = keys != NULL;
    while (valid) {
      char line[17] = {0};
      size_t got = fread(line, 1, 16, f);
      if (!got) break;
      if (got != 16 || n == MAX_PREWARM_HINTS || strspn(line, "0123456789abcdefABCDEF") != 16) { valid = 0; break; }
      keys[n++] = strtoull(line, NULL, 16);
      int c = fgetc(f);
      if (c == '\r') { c = fgetc(f); if (c != '\n') valid = 0; }
      if (!keys[n-1] || (c != EOF && c != '\n')) valid = 0;
    }
    valid = valid && n && !ferror(f);
    fclose(f);
    if (!valid) { free(keys); return 0; }
    qsort(keys, n, sizeof *keys, compareHint);
    uint32_t unique = 1;
    for (uint32_t i = 1; i < n; ++i)
      if (keys[i] != keys[unique-1]) keys[unique++] = keys[i];
    n = unique;
  }
  pthread_mutex_lock(&g_wl_declared.mu);
  if (n) memcpy(g_hints.keys, keys, n * sizeof *keys);
  memset(g_hints.consumed, 0, n);
  g_hints.count = n;
  g_hints.enabled = n != 0;
  pthread_mutex_unlock(&g_wl_declared.mu);
  free(keys);
  {   // R86-3 (P4): harvests this session's cold demand compiles into `path`.
    const int on = n && path && strlen(path) < sizeof g_auto.path;
    pthread_mutex_lock(&g_auto.mu);
    g_auto.n = g_auto.written = 0;
    snprintf(g_auto.path, sizeof g_auto.path, "%s", on ? path : "");
    __atomic_store_n(&g_auto.on, on, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_auto.mu);
  }
  return 1;
}

// ---- [PSO_ANN 1S]: when the game announces pipelines ----
// One line for every second in which something was announced:
//   [PSO_ANN 1S] f3d=<3D picture at the first of them> t_ms=<ms since the first announcement of this game> n=<how many>
//                first=<key of the first> last=<key of the last>
// The announced list of the cache (worklist.declared.xnw) keeps the order of first announcement, so count, first and
// last key place the burst in it. Keys are the work keys of [PSO_HINT] and [PSO_STRICT_WAIT]; 0 when no worklist or
// hint list is open (then no key is computed at the announcement, and none is computed for this line).
// Cost: a mutex and a clock read per announcement, one line a second while announcements come (a few dozen lines
// during loading, a line now and then in play). The second is closed by the next announcement after it, by the
// per-picture tick (gfxPsoAnnTick) or at the exit lines (gfxPsoAnnFlush). Always on.
static pthread_mutex_t g_ann_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t start_ns, t0_ns, first, last, f3d; uint32_t n; } g_ann;   // under g_ann_mu
static _Atomic uint32_t g_ann_open;   // 1 while a second with announcements has not been printed yet
static void annPrintLocked(void) {
  if (!g_ann.n) return;
  fprintf(stderr, "[PSO_ANN 1S] f3d=%llu t_ms=%llu n=%u first=%016llx last=%016llx\n", (unsigned long long)g_ann.f3d,
          (unsigned long long)((g_ann.t0_ns - g_ann.start_ns) / 1000000ull), g_ann.n, (unsigned long long)g_ann.first,
          (unsigned long long)g_ann.last);
  g_ann.n = 0;
  atomic_store_explicit(&g_ann_open, 0, memory_order_relaxed);
}
static void annNote(uint64_t key) {
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  pthread_mutex_lock(&g_ann_mu);
  if (!g_ann.start_ns) g_ann.start_ns = now;
  if (g_ann.n && now - g_ann.t0_ns >= 1000000000ull) annPrintLocked();
  if (!g_ann.n) {
    g_ann.t0_ns = now;
    g_ann.first = key;
    g_ann.f3d = xnProf3dFrame();
    atomic_store_explicit(&g_ann_open, 1, memory_order_relaxed);
  }
  g_ann.last = key;
  g_ann.n++;
  pthread_mutex_unlock(&g_ann_mu);
}
static void missedReport(void);
void gfxPsoAnnTick(void) {
  missedReport();
  if (!atomic_load_explicit(&g_ann_open, memory_order_relaxed)) return;   // the usual case: one load
  const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  pthread_mutex_lock(&g_ann_mu);
  if (g_ann.n && now - g_ann.t0_ns >= 1000000000ull) annPrintLocked();
  pthread_mutex_unlock(&g_ann_mu);
}
void gfxPsoAnnFlush(void) {
  pthread_mutex_lock(&g_ann_mu);
  annPrintLocked();
  pthread_mutex_unlock(&g_ann_mu);
}

// ---- Rectangle forms made ahead: which vertex shaders the game draws as rectangle lists ----
// The game specifies rectangle lists only at draw time, so prebuild SHADER_OPT_RECT for vertex shaders known to need it.
// The set holds the hash of the game's vertex shader code (ExecPipelineDesc.guest_hash[0] = gfxHash of the blob), from
// the built list read at the start (wlOpen) and from every rectangle form asked for in this session (gfxPsoHandle).
enum { RECT_VS_CAP = 2048u };   // open addressing, kept under half full
static pthread_mutex_t g_rect_vs_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_rect_vs[RECT_VS_CAP];
static _Atomic uint32_t g_rect_vs_n;
static _Atomic uint64_t g_rect_also_built, g_rect_also_failed;
_Atomic uint64_t g_gfx_rect_also_queued;
static uint32_t rectVsSlot(uint64_t vs_hash) {   // g_rect_vs_mu held
  uint32_t i = (uint32_t)((vs_hash * 0x9e3779b97f4a7c15ull) >> 40) & (RECT_VS_CAP - 1u);
  while (g_rect_vs[i] && g_rect_vs[i] != vs_hash) i = (i + 1u) & (RECT_VS_CAP - 1u);
  return i;
}
static void rectVsNote(uint64_t vs_hash) {
  if (!vs_hash) return;
  pthread_mutex_lock(&g_rect_vs_mu);
  const uint32_t i = rectVsSlot(vs_hash);
  if (!g_rect_vs[i] && atomic_load_explicit(&g_rect_vs_n, memory_order_relaxed) < RECT_VS_CAP / 2u) {
    g_rect_vs[i] = vs_hash;
    atomic_fetch_add_explicit(&g_rect_vs_n, 1, memory_order_relaxed);
  }
  pthread_mutex_unlock(&g_rect_vs_mu);
}
static int rectVsKnown(uint64_t vs_hash) {
  if (!vs_hash || !atomic_load_explicit(&g_rect_vs_n, memory_order_relaxed)) return 0;
  pthread_mutex_lock(&g_rect_vs_mu);
  const int known = g_rect_vs[rectVsSlot(vs_hash)] == vs_hash;
  pthread_mutex_unlock(&g_rect_vs_mu);
  return known;
}
void gfxPsoRectVsNoteForTest(uint64_t vs_hash) { rectVsNote(vs_hash); }
void gfxPsoRectVsResetForTest(void) {
  pthread_mutex_lock(&g_rect_vs_mu);
  memset(g_rect_vs, 0, sizeof g_rect_vs);
  atomic_store_explicit(&g_rect_vs_n, 0, memory_order_relaxed);
  pthread_mutex_unlock(&g_rect_vs_mu);
}
// The hash the set is keyed by: gfxHash of the vertex shader code as the game handed it over. desc.guest_hash[0] is that
// same hash, but it is only filled when a shader pack is configured (gfxPsoSetGuestHashes), so without a pack it is
// computed here (a few KB; only asked when the set is not empty). The blobs of a drawing pipeline stay for its life.
static uint64_t rectVsHash(const GfxPsoLazy *lz) {
  if (lz->desc.guest_hash[0]) return lz->desc.guest_hash[0];
  return lz->blob[0] && lz->blob_len[0] ? gfxHash(lz->blob[0], lz->blob_len[0]) : 0;
}
int gfxPsoRectLikely(const GfxPso *p) {
  if (!p || p->compute || p->mesh || p->rect || p->dropped || !p->lazy) return 0;
  if (atomic_load_explicit(&p->rect_done, memory_order_acquire)) return 0;
  if (!atomic_load_explicit(&g_rect_vs_n, memory_order_relaxed)) return 0;
  return rectVsKnown(rectVsHash(p->lazy));
}
void gfxPsoRectAlsoStats(GfxRectAlsoStats *out) {
  out->known_vs = atomic_load_explicit(&g_rect_vs_n, memory_order_relaxed);
  out->queued = atomic_load_explicit(&g_gfx_rect_also_queued, memory_order_relaxed);
  out->built = atomic_load_explicit(&g_rect_also_built, memory_order_relaxed);
  out->failed = atomic_load_explicit(&g_rect_also_failed, memory_order_relaxed);
}
void gfxPsoRectLog(const char *tag) {
  GfxRectAlsoStats st;
  gfxPsoRectAlsoStats(&st);
  fprintf(stderr, "[PSO_RECT] %s: rectangle-drawn vertex shaders known=%u | rectangle forms handed to the builder=%llu "
                  "made ahead=%llu failed ahead=%llu\n", tag ? tag : "exit", st.known_vs,
          (unsigned long long)st.queued, (unsigned long long)st.built, (unsigned long long)st.failed);
}

static uint64_t wlHashItem(const XnWorkItemHdr *h, const void *b0, const void *b1, const void *b2) {
  uint64_t x = gfxHash(h, sizeof *h);
  if (h->blob_len[0] && b0) x ^= gfxHash(b0, h->blob_len[0]) * 0x9e3779b97f4a7c15ull;
  if (h->blob_len[1] && b1) x ^= gfxHash(b1, h->blob_len[1]) * 0xbf58476d1ce4e5b9ull;
  if (h->blob_len[2] && b2) x ^= gfxHash(b2, h->blob_len[2]) * 0x94d049bb133111ebull;
  return x ? x : 1ull;
}
// Every pipeline the game creates is checked here, tens of thousands per session, so the lookup must not scan.
static int wlHasSeen(const Worklist *w, uint64_t h) {
  if (!w->cap) return 0;
  for (uint32_t i = (uint32_t)h & (w->cap - 1);; i = (i + 1) & (w->cap - 1)) {
    if (!w->seen[i]) return 0;
    if (w->seen[i] == h) return 1;
  }
}
static void wlAddSeen(Worklist *w, uint64_t h) {
  if ((w->nseen + 1) * 2 > w->cap) { // keep the load under 1/2
    uint32_t nc = w->cap ? w->cap * 2 : 4096;
    uint64_t *p = calloc(nc, sizeof *p);
    if (!p) return;
    for (uint32_t j = 0; j < w->cap; j++) {
      uint64_t v = w->seen[j];
      if (!v) continue;
      uint32_t i = (uint32_t)v & (nc - 1);
      while (p[i]) i = (i + 1) & (nc - 1);
      p[i] = v;
    }
    free(w->seen); w->seen = p; w->cap = nc;
  }
  uint32_t i = (uint32_t)h & (w->cap - 1);
  while (w->seen[i]) { if (w->seen[i] == h) return; i = (i + 1) & (w->cap - 1); }
  w->seen[i] = h; w->nseen++;
}
static void wlOpen(Worklist *w, const char *path) {
  pthread_mutex_lock(&w->mu);
  if (w->fp) { fclose(w->fp); w->fp = NULL; }
  if (w->seen) memset(w->seen, 0, (size_t)w->cap * sizeof *w->seen);
  w->nseen = 0;
  if (path && *path) {
    // Read what earlier runs recorded, so each pipeline is listed once across runs. Nothing is ever cut from the file: a torn
    // entry at its end stays, new ones come behind it, and the readers step over it (xn_worklist.h).
    FILE *rf = fopen(path, "rb");
    if (rf) {
      XnWorkItemHdr h;
      struct stat st;
      const int fd = fileno(rf);
      const uint64_t n = fstat(fd, &st) == 0 ? (uint64_t)st.st_size : 0;
      uint64_t at = 0, torn = 0;
      for (;;) {
        const uint64_t next = xnWlNext(fd, n, at);
        if (next != at) {   // a game ended while it wrote this entry, and later ones stand behind it
          torn++;
          if (fseeko(rf, (off_t)next, SEEK_SET)) break;
          at = next;
        }
        if (fread(&h, sizeof h, 1, rf) != 1 || h.magic != 0x31574E58u) break;
        if (h.blob_len[0] > (16u << 20) || h.blob_len[1] > (16u << 20) || h.blob_len[2] > (16u << 20)) break;
        void *b[3] = {0};
        int ok = 1;
        for (int i = 0; i < 3; i++) {
          if (h.blob_len[i]) {
            b[i] = malloc(h.blob_len[i]);
            if (!b[i] || fread(b[i], 1, h.blob_len[i], rf) != h.blob_len[i]) { ok = 0; break; }
          }
        }
        if (ok) wlAddSeen(w, wlHashItem(&h, b[0], b[1], b[2]));
        // A vertex pipeline that the built list holds in its rectangle form: the game draws this vertex shader as a
        // rectangle list (see "Rectangle forms made ahead").
        if (ok && w == &g_wl_used && h.kind == 0u && h.want_rect == 1u && h.blob_len[0] && b[0])
          rectVsNote(gfxHash(b[0], h.blob_len[0]));
        for (int i = 0; i < 3; i++) free(b[i]);
        if (!ok) break;
        at += sizeof h + h.blob_len[0] + h.blob_len[1] + h.blob_len[2];
      }
      if (torn) fprintf(stderr, "[WORKLIST] %s: %llu torn entries skipped\n", path, (unsigned long long)torn);
      fclose(rf);
    }
    w->fp = fopen(path, "ab");
  }
  pthread_mutex_unlock(&w->mu);
}
// path: the drawn-with worklist; the declared worklist goes beside it, its name ending .declared.xnw instead of .xnw.
void gfxWorklistSetOutput(const char *path) {
  wlOpen(&g_wl_used, path);
  char declared[1024] = "";
  if (path && *path) {
    size_t n = strlen(path);
    if (n > 4 && !strcmp(path + n - 4, ".xnw")) snprintf(declared, sizeof declared, "%.*s.declared.xnw", (int)(n - 4), path);
    else snprintf(declared, sizeof declared, "%s.declared", path);
  }
  wlOpen(&g_wl_declared, declared);
}
static uint32_t wlVertexFlags(const XnWorkItemHdr *h) { return h->want_rect == 2u && h->kind < 2u ? SHADER_OPT_CONSERVATIVE : h->kind || !h->want_rect ? 0u : SHADER_OPT_RECT; }
// The work key (worklist / hint hash) of a lazy PSO: the worklist header and its blobs. Fills *hp.
static uint64_t wlHashPso(const GfxPso *p, const GfxPsoLazy *lz, int want_rect, XnWorkItemHdr *hp) {
  XnWorkItemHdr h;
  memset(&h, 0, sizeof h);
  h.magic = 0x31574E58u;
  h.kind = p->compute ? 2u : p->mesh ? 1u : 0u;
  h.um = lz->um; h.sm = lz->sm;
  h.want_rect = want_rect ? 1u : p->wide ? 2u : 0u;
  h.has_vfetch_map = lz->has_vfetch_map;
  memcpy(h.vfetch_slot, lz->vfetch_slot, sizeof h.vfetch_slot);
  memcpy(h.vfetch_instanced, lz->vfetch_instanced, sizeof h.vfetch_instanced);
  memcpy(h.vfetch_step, lz->vfetch_step, sizeof h.vfetch_step);
  h.desc.simd = lz->desc.simd; memcpy(h.desc.group, lz->desc.group, 12); h.desc.mesh = lz->desc.mesh;
  h.desc.targets = lz->desc.targets; memcpy(h.desc.format, lz->desc.format, sizeof h.desc.format);
  h.desc.depth_format = lz->desc.depth_format; h.desc.samples = lz->desc.samples;
  memcpy(h.desc.blend, lz->desc.blend, sizeof h.desc.blend); memcpy(h.desc.depth, lz->desc.depth, sizeof h.desc.depth);
  memcpy(h.desc.stencil_front, lz->desc.stencil_front, 4); memcpy(h.desc.stencil_back, lz->desc.stencil_back, 4);
  memcpy(h.desc.write_mask, lz->desc.write_mask, sizeof h.desc.write_mask); h.desc.strip_cut = lz->desc.strip_cut;
  for (int i = 0; i < 3; i++) h.blob_len[i] = (uint32_t)lz->blob_len[i];
  *hp = h;
  return wlHashItem(&h, lz->blob[0], lz->blob[1], lz->blob[2]);
}
static uint64_t wlRecord(Worklist *w, const GfxPso *p, GfxPsoLazy *lz, int want_rect) {
  if (!w->fp && !(w == &g_wl_declared && g_hints.enabled)) return 0;
  XnWorkItemHdr h;
  uint64_t hash = wlHashPso(p, lz, want_rect, &h);
  pthread_mutex_lock(&w->mu);
  if (w == &g_wl_declared) {
    // With a supplied warm list, even unobserved depth writers must
    // reach demand compilation. Camera motion can expose new variants.
    lz->protect_depth = g_hints.enabled && p->depth_write;
    // Consume each hint at most once, even if several threads declare the same PSO.
    const uint64_t *key = bsearch(&hash, g_hints.keys, g_hints.count, sizeof hash, compareHint);
    if (key) {
      // The build budget is per hash, but every matching declaration
      // needs the same first-draw guarantee, including duplicate objects.
      lz->hinted = 1;
      uint8_t *used = &g_hints.consumed[key - g_hints.keys];
      if (!*used) {
        lz->prewarm = 1;
        *used = 1;
        // Domain-separate companion keys without changing the 16-hex
        // worklist format. A normal hint never buys two compiles.
        uint64_t stipple = hash ^ 0x53544950504c4500ull;
        lz->prewarm_stipple = !p->compute &&
            bsearch(&stipple, g_hints.keys, g_hints.count, sizeof stipple, compareHint) != NULL;
        // Only an explicit LEGACY companion requests the non-native binding variant.
        uint64_t legacy = hash ^ 0x4c45474143590000ull;
        lz->prewarm_legacy = bsearch(&legacy, g_hints.keys, g_hints.count, sizeof legacy, compareHint) != NULL;
      }
    }
  }
  if (w->fp && !wlHasSeen(w, hash)) {
    wlAddSeen(w, hash);
    if (fwrite(&h, sizeof h, 1, w->fp) == 1) {
      for (int i = 0; i < 3; i++)
        if (h.blob_len[i] && lz->blob[i]) (void)fwrite(lz->blob[i], 1, h.blob_len[i], w->fp);
      fflush(w->fp);
    }
  }
  pthread_mutex_unlock(&w->mu);
  return hash;
}

static int isDualSourceBlend(const ExecPipelineDesc *e);
static uint32_t psLiveRtChanMask(const ExecPipelineDesc *e);
// MC2-RT-GPU: rebuild every stage of a pipeline whose read-through variant failed, with `flag` added (rtInlineRetry).
static ExecHandle rtRetryOnce(GfxDevice *d, GfxPso *p, GfxPsoLazy *lz, int want_rect, const ShaderCompileOpts *vopt0, Stage ns[3],
                              ExecPipelineDesc *e, ExecPipeOutcome *pipe_out, uint32_t flag, char why2[160], const char *W) {
  ShaderCompileOpts vopt = *vopt0;
  vopt.flags |= flag;
  HRESULT hr = S_OK;
  if (p->compute) {
    D3D12_SHADER_BYTECODE cs = {lz->blob[2], lz->blob_len[2]};
    ShaderCompileOpts copt = {.flags = flag};
    hr = stage(d, p, 2, SHADER_STAGE_COMPUTE, &cs, NULL, &copt, 0, 0, 0, &ns[2], W);
  } else {
    if (lz->blob[1] && lz->blob_len[1]) {
      ShaderCompileOpts popt = {.flags = SHADER_OPT_COMPACT_ATTRS | SHADER_OPT_PS_RT_MASK | flag, .ps_rt_chan_mask = psLiveRtChanMask(e)};
      if (isDualSourceBlend(e)) popt.flags |= SHADER_OPT_DUAL_SOURCE_BLEND;
      D3D12_SHADER_BYTECODE ps = {lz->blob[1], lz->blob_len[1]};
      hr = stage(d, p, 1, SHADER_STAGE_PIXEL, &ps, NULL, &popt, 0, lz->um, lz->sm, &ns[1], W);
    }
    if (hr == S_OK) {
      D3D12_SHADER_BYTECODE vs = {lz->blob[0], lz->blob_len[0]};
      hr = stage(d, p, 0, p->mesh ? SHADER_STAGE_MESH : SHADER_STAGE_VERTEX, &vs, NULL, &vopt, want_rect, 0, 0, &ns[0], W);
    }
  }
  if (hr != S_OK) { snprintf(why2, 160, "stage rebuild failed"); return 0; }
  ExecPipelineDesc e2 = *e;
  e2.layers_lib = NULL; e2.layers_bytes = 0;   // gridLayersStage's library is of the stages before this rebuild
  e2.geometry_lib = ns[0].lib; e2.geometry_bytes = ns[0].bytes;
  e2.pixel_lib = ns[1].lib; e2.pixel_bytes = ns[1].bytes;
  e2.compute_lib = ns[2].lib; e2.compute_bytes = ns[2].bytes;
  attachStageBindSlots(&e2, ns, p->compute);
  return execPipelineEx(d->exec, &e2, pipe_out, why2);
}
// The read-through variant of a pipeline failed to build (the runtime compiler's "Internal compiler error" on ~1 MB mesh
// shaders, 10_RT_GPU.md section 12; the rtice probe shows the always_inline helpers build). Retry: the same form with
// always_inline site helpers (checked; these pipelines pay ~3.5x compile time). There is no unchecked fallback (owner
// bar: everything compiles and checks): a pipeline whose retry fails too is NOT built, a hard FAIL, logged and counted.
// A poison-form retry is not offered in the bitmap form: its sites check only bytes the executor poisoned.
static _Atomic uint32_t g_rt_inlined, g_rt_failed;
static ExecHandle rtInlineRetry(GfxDevice *d, GfxPso *p, GfxPsoLazy *lz, int want_rect, const ShaderCompileOpts *vopt0, Stage st[3],
                                ExecPipelineDesc *e, ExecPipeOutcome *pipe_out, char why[160], const char *W) {
  char why2[160] = "";
  Stage ns[3] = {{0}};
  ExecHandle h = rtRetryOnce(d, p, lz, want_rect, vopt0, ns, e, pipe_out, SHADER_OPT_READTHROUGH_INLINE, why2, W);
  if (h) {
    fprintf(stderr, "[RT] pipeline built with inline read-through helpers (#%u; first error: %.100s)\n", atomic_fetch_add(&g_rt_inlined, 1) + 1, why);
    for (int i = 0; i < 3; i++) { if (ns[i].lib) { stageFreeSlots(&st[i]); st[i] = ns[i]; } else { stageFreeSlots(&ns[i]); } }
    return h;
  }
  for (int i = 0; i < 3; i++) stageFreeSlots(&ns[i]);
  fprintf(stderr, "[RT] FAIL: pipeline NOT built, read-through variant and inline retry failed (#%u; first error: %.100s; inline: %.100s)\n",
          atomic_fetch_add(&g_rt_failed, 1) + 1, why, why2);
  return 0;
}
static int isDualSourceBlend(const ExecPipelineDesc *e) {
  if (!e->targets || !e->blend[0][0]) return 0;
  const uint32_t slots[4] = {1, 2, 4, 5};
  for (int k = 0; k < 4; k++) {
    uint8_t bf = e->blend[0][slots[k]];
    if (bf >= 15 && bf <= 18) return 1;
  }
  return 0;
}

// Rank 3: compute 4-bit RGBA live channel mask per color target (bit 0=R/x .. bit 3=A/w).
// Converts Metal MTLColorWriteMask (bit 3=R .. bit 0=A) back to shader channel order and preserves
// any source RGB/Alpha channels read by enabled blend factors or dual-source blending.
static uint32_t psLiveRtChanMask(const ExecPipelineDesc *e) {
  uint32_t mask = 0u;
  int dsb = isDualSourceBlend(e);
  for (uint32_t ti = 0; ti < e->targets && ti < 8u; ti++) {
    if (!e->format[ti]) continue;
    uint32_t m = e->write_mask[ti] & 0xfu;
    uint32_t ch = ((m >> 3) & 1u) | (((m >> 2) & 1u) << 1) | (((m >> 1) & 1u) << 2) | ((m & 1u) << 3);
    if (!ch) continue;
    uint32_t need = ch;
    if (e->blend[ti][0]) {
      const uint32_t slots[4] = {1, 2, 4, 5};
      for (int k = 0; k < 4; k++) {
        uint8_t bf = e->blend[ti][slots[k]];
        if (bf == 2u || bf == 3u) need |= 0x7u;
        else if (bf == 4u || bf == 5u || bf == 10u) need |= 0x8u;
      }
    }
    mask |= (need << (4u * ti));
  }
  if (dsb && (mask & 0xfu)) mask |= 0xffu;
  return mask;
}

static void atomicMaxU64(_Atomic uint64_t *dst, uint64_t val) {
  uint64_t cur = atomic_load_explicit(dst, memory_order_relaxed);
  while (val > cur && !atomic_compare_exchange_weak_explicit(dst, &cur, val, memory_order_acq_rel, memory_order_relaxed)) {}
}

void gfxDeviceSetPsoWaitTimeoutMs(GfxDevice *d, uint32_t timeout_ms) {
  if (!d) return;
  // K26 invariant: timeout_ms == 0 restores default bound; never permits unbounded wait.
  uint32_t eff = timeout_ms ? timeout_ms : GFX_PSO_WAIT_DEFAULT_MS;
  atomic_store_explicit(&d->pso_wait_timeout_ms, eff, memory_order_release);
}
uint32_t gfxDevicePsoWaitTimeoutMs(const GfxDevice *d) {
  if (!d) return GFX_PSO_WAIT_DEFAULT_MS;
  uint32_t v = atomic_load_explicit(&d->pso_wait_timeout_ms, memory_order_acquire);
  return v ? v : GFX_PSO_WAIT_DEFAULT_MS;
}
GfxPsoWaitStats gfxPsoWaitStats(const GfxDevice *d) {
  GfxPsoWaitStats s;
  memset(&s, 0, sizeof s);
  if (!d) return s;
  s.waits = atomic_load_explicit(&d->pso_wait_count, memory_order_acquire);
  s.timeouts = atomic_load_explicit(&d->pso_wait_timeouts, memory_order_acquire);
  s.total_wait_ns = atomic_load_explicit(&d->pso_wait_total_ns, memory_order_acquire);
  s.max_wait_ns = atomic_load_explicit(&d->pso_wait_max_ns, memory_order_acquire);
  s.timed_out_ops = atomic_load_explicit(&d->pso_wait_timed_out_ops, memory_order_acquire);
  pthread_mutex_lock((pthread_mutex_t *)&d->pso_log_mu);
  s.x11_records = d->x11_total_records;
  pthread_mutex_unlock((pthread_mutex_t *)&d->pso_log_mu);
  return s;
}
uint32_t gfxPsoLatencyCopy(GfxDevice *d, GfxPsoX11Rec *out, uint32_t max_count) {
  if (!d || !out || !max_count) return 0;
  pthread_mutex_lock(&d->pso_log_mu);
  uint32_t avail = d->x11_ring_cap ? (d->x11_total_records < d->x11_ring_cap ? (uint32_t)d->x11_total_records : d->x11_ring_cap) : 0u;
  uint32_t take = avail < max_count ? avail : max_count;
  // Copy oldest-to-newest among the latest `take` entries.
  uint32_t start = (d->x11_ring_cap && take) ? (uint32_t)((d->x11_ring_head + d->x11_ring_cap - take) % d->x11_ring_cap) : 0u;
  for (uint32_t i = 0; i < take; i++) {
    out[i] = d->x11_ring[(start + i) % d->x11_ring_cap];
  }
  pthread_mutex_unlock(&d->pso_log_mu);
  return take;
}

static int psoLogForDev(const GfxDevice *d) {
  return d && atomic_load_explicit(&d->pso_log_override, memory_order_acquire);
}

static uint32_t psoVariantIdx(const GfxPso *p, uint32_t is_rect) {
  return ((is_rect & VARIANT_RECT) && p && !p->rect) ? 1u : 0u;
}

static uint32_t classifyStageOutcome(const Stage st[3], HRESULT stage_hr) {
  if (stage_hr != S_OK) return GFX_PSO_STAGE_FAIL;
  int n_st = 0, n_hit = 0;
  for (int i = 0; i < 3; i++) {
    if (st[i].bytes || st[i].stage_metallib_bytes || st[i].sc_hex[0]) {
      n_st++;
      if (st[i].sc_hit) n_hit++;
    }
  }
  if (!n_st) return GFX_PSO_STAGE_NONE;
  return (n_hit == n_st) ? GFX_PSO_STAGE_HIT : GFX_PSO_STAGE_MISS;
}

static uint32_t mapExecPipeOutcome(ExecPipeOutcome po, HRESULT hr, ExecHandle h) {
  if (hr != S_OK || !h) return GFX_PSO_PIPE_FAIL;
  switch (po) {
    case EXEC_PIPE_OUTCOME_MEM_HIT:     return GFX_PSO_PIPE_MEM_HIT;
    case EXEC_PIPE_OUTCOME_WAIT_HIT:    return GFX_PSO_PIPE_WAIT_HIT;
    case EXEC_PIPE_OUTCOME_ARCHIVE_HIT: return GFX_PSO_PIPE_ARCHIVE_HIT;
    case EXEC_PIPE_OUTCOME_COMPILED:    return GFX_PSO_PIPE_COMPILED;
    case EXEC_PIPE_OUTCOME_FAIL:        return GFX_PSO_PIPE_FAIL;
    default:                            return GFX_PSO_PIPE_UNKNOWN;
  }
}

static const char *stageOutcomeName(uint32_t o) {
  switch (o) {
    case GFX_PSO_STAGE_HIT:  return "hit";
    case GFX_PSO_STAGE_MISS: return "miss";
    case GFX_PSO_STAGE_FAIL: return "fail";
    default:                 return "none";
  }
}

static const char *pipeOutcomeName(uint32_t o) {
  switch (o) {
    case GFX_PSO_PIPE_MEM_HIT:     return "mem_hit";
    case GFX_PSO_PIPE_WAIT_HIT:    return "wait_hit";
    case GFX_PSO_PIPE_ARCHIVE_HIT: return "archive_hit";
    case GFX_PSO_PIPE_COMPILED:    return "compiled";
    case GFX_PSO_PIPE_FAIL:        return "fail";
    default:                       return "unknown";
  }
}

// Pure leaf X11 ring store (safe under lz->mu or unlocked; pso_log_mu is a strict leaf lock).
// Callers print [PSO_X11] via psoLogX11() after releasing any outer locks and notifying waiters.
static void psoRecordX11(GfxDevice *d, GfxPso *p, GfxPsoX11Rec *rec) {
  if (!d || !p || !rec) return;
  uint32_t v = psoVariantIdx(p, rec->is_rect);
  pthread_mutex_lock(&d->pso_log_mu);
  rec->first_use_ns = atomic_load_explicit(&p->first_use_ns[v], memory_order_acquire);
  rec->wait_ns = atomic_load_explicit(&p->gate_wait_ns[v], memory_order_acquire);
  uint64_t seq = ++d->x11_total_records;
  rec->seq = seq;
  if (d->x11_ring && d->x11_ring_cap) {
    d->x11_ring[d->x11_ring_head] = *rec;
    d->x11_ring_head = (d->x11_ring_head + 1u) % d->x11_ring_cap;
  }
  uint64_t expected_slot = 0;
  if (atomic_load_explicit(&p->x11_slot_seq[v], memory_order_relaxed) == 0) {
    atomic_store_explicit(&p->x11_handle[v], rec->handle, memory_order_release);
  }
  (void)atomic_compare_exchange_strong_explicit(&p->x11_slot_seq[v], &expected_slot, seq, memory_order_acq_rel, memory_order_acquire);
  pthread_mutex_unlock(&d->pso_log_mu);
}

static void psoLogX11(const GfxPsoX11Rec *rec, int log_pso) {
  if (!log_pso || !rec) return;
  double lead_ms = (rec->first_use_ns && rec->first_use_ns >= rec->created_ns)
                   ? (double)(rec->first_use_ns - rec->created_ns) / 1e6 : 0.0;
  fprintf(stderr,
          "[PSO_X11 #%llu] kind=%s rect=%u h=%u lead_ms=%.3f wait_ms=%.3f st_ms=%.3f pi_ms=%.3f stage_metallib_bytes=%llu air_bytes=%llu stage=%s pipe=%s fail=%u sc=%s\n",
          (unsigned long long)rec->seq,
          rec->kind == 2u ? "CS" : (rec->kind == 1u ? "MS" : "GFX"),
          rec->is_rect, rec->handle, lead_ms, (double)rec->wait_ns / 1e6,
          (double)rec->stage_ns / 1e6, (double)rec->pipe_ns / 1e6,
          (unsigned long long)rec->stage_metallib_bytes, (unsigned long long)rec->air_bytes,
          stageOutcomeName(rec->stage_outcome), pipeOutcomeName(rec->pipe_outcome),
          rec->failed, rec->sc_hex);
}

static void psoLogBufPush(GfxPsoLogBuf *lb, const GfxPsoDeferredLog *ent) {
  if (!lb || !ent) return;
  if (ent->tag == GFX_PSO_LOG_TAG_TIMEOUT) {
    // Dedicated timeout slot: NEVER crowded out by X11 USE/WAIT entries or OOM.
    lb->timeout_entry = *ent;
    lb->has_timeout = 1;
    return;
  }
  if (lb->count < GFX_PSO_DEFERRED_LOG_CAP) {
    lb->entries[lb->count++] = *ent;
    return;
  }
  if (lb->extra_count == lb->extra_cap) {
    uint32_t ncap = lb->extra_cap ? (lb->extra_cap * 2u) : 64u;
    GfxPsoDeferredLog *nb = (GfxPsoDeferredLog *)realloc(lb->extra, (size_t)ncap * sizeof *nb);
    if (!nb) {
      lb->dropped++;
      return;
    }
    lb->extra = nb;
    lb->extra_cap = ncap;
  }
  lb->extra[lb->extra_count++] = *ent;
}

static void psoEmitDeferredLogEntry(const GfxPsoDeferredLog *e, int log_pso) {
  const char *kname = e->pso_kind == 2u ? "CS" : (e->pso_kind == 1u ? "MS" : "GFX");
  if (e->tag == GFX_PSO_LOG_TAG_USE) {
    if (!log_pso) return;
    double lead_ms = (e->ns0 >= e->ns1) ? (double)(e->ns0 - e->ns1) / 1e6 : 0.0;
    fprintf(stderr, "[PSO_X11_USE #%llu] kind=%s rect=%u h=%u lead_ms=%.3f\n",
            (unsigned long long)e->seq, kname, (unsigned)e->is_rect, e->handle, lead_ms);
  } else if (e->tag == GFX_PSO_LOG_TAG_WAIT) {
    if (!log_pso) return;
    fprintf(stderr, "[PSO_X11_WAIT #%llu] kind=%s rect=%u h=%u wait_ms=%.3f total_wait_ms=%.3f\n",
            (unsigned long long)e->seq, kname, (unsigned)e->is_rect, e->handle,
            (double)e->ns0 / 1e6, (double)e->ns1 / 1e6);
  } else if (e->tag == GFX_PSO_LOG_TAG_TIMEOUT) {
    fprintf(stderr, "[PSO_WAIT_TIMEOUT] waited %llums (limit=%ums) on %s PSO %p (rect=%u nwait=%u) — refusing submitting queue batch\n",
            (unsigned long long)(e->ns0 / 1000000ull), e->aux, kname,
            e->pso, (unsigned)e->is_rect, e->aux2);
  } else if (e->tag == GFX_PSO_LOG_TAG_SUBMIT_FAIL) {
    fprintf(stderr, "[PSO_SUBMIT_FAIL] %s PSO %p (rect=%u list=%u failed_ops=%u) refused entire ExecuteCommandLists batch\n",
            kname, e->pso, (unsigned)e->is_rect, e->aux, e->aux2);
  }
}

void gfxPsoFlushLogBuf(GfxDevice *d, void *raw_buf) {
  GfxPsoLogBuf *lb = (GfxPsoLogBuf *)raw_buf;
  if (!lb) return;
  int log_pso = psoLogForDev(d);
  for (uint32_t i = 0; i < lb->count; i++) psoEmitDeferredLogEntry(&lb->entries[i], log_pso);
  for (uint32_t i = 0; i < lb->extra_count; i++) psoEmitDeferredLogEntry(&lb->extra[i], log_pso);
  if (lb->strict_len) fwrite(lb->strict_wait, 1, lb->strict_len, stderr);
  lb->strict_len = 0u;
  if (lb->has_timeout) psoEmitDeferredLogEntry(&lb->timeout_entry, log_pso);
  if (lb->dropped && log_pso) {
    fprintf(stderr, "[PSO_X11_LOG_OVERFLOW] dropped=%u\n", lb->dropped);
  }
  free(lb->extra);
  lb->extra = NULL;
  lb->count = 0u;
  lb->extra_count = 0u;
  lb->extra_cap = 0u;
  lb->has_timeout = 0;
  lb->dropped = 0u;
}

// ---- R86-3 (P4): sibling variant prewarm ----
// Declared graphics PSOs (live budget on) are indexed by their interned VS/MS blob (slot 0) and PS blob (slot 1): an
// interned blob pointer is its content identity (R86-2A), so no hashing. Buckets are intrusive doubly linked lists
// (GfxPso.sib_next / sib_pprev: O(1) unlink at psoDestroy); a lookup scans at most SIB_SCAN entries per chain.
// At a PSO's first use, up to SIB_MAX never-used, uncompiled siblings with p's exact RT/DSV formats and sample count
// go to the R85-2 idle queue (UTILITY QoS, runs only while no demand compile is active), as vodka's adaptive
// prewarm queues a first-drawn pipeline's stage siblings during smooth frames.
enum { SIB_BUCKETS = 4096u, SIB_SCAN = 64u, SIB_MAX = 8u };
static pthread_mutex_t g_sib_mu = PTHREAD_MUTEX_INITIALIZER;
static GfxPso *g_sib[2][SIB_BUCKETS];
_Atomic uint64_t g_gfx_sib_queued, g_gfx_sib_warmed, g_gfx_sib_hit, g_gfx_auto_hints_added;
static uint32_t sibBucket(const void *blob) {
  uint64_t x = (uint64_t)(uintptr_t)blob;
  x ^= x >> 29; x *= 0xbf58476d1ce4e5b9ull; x ^= x >> 32;
  return (uint32_t)x & (SIB_BUCKETS - 1u);
}
static void sibIndex(GfxPso *p) {
  if (p->compute || !p->lazy) return;
  pthread_mutex_lock(&g_sib_mu);
  for (int k = 0; k < 2; k++) {
    const void *key = p->lazy->blob[k];
    if (!key) continue;
    GfxPso **b = &g_sib[k][sibBucket(key)];
    p->sib_next[k] = *b;
    if (*b) (*b)->sib_pprev[k] = &p->sib_next[k];
    p->sib_pprev[k] = b;
    *b = p;
  }
  pthread_mutex_unlock(&g_sib_mu);
}
static void sibUnindex(GfxPso *p) {
  // sib_pprev is only ever set at creation (before the PSO is shared) and cleared here, by the last reference.
  if (!p->sib_pprev[0] && !p->sib_pprev[1]) return;
  pthread_mutex_lock(&g_sib_mu);
  for (int k = 0; k < 2; k++) {
    if (!p->sib_pprev[k]) continue;
    *p->sib_pprev[k] = p->sib_next[k];
    if (p->sib_next[k]) p->sib_next[k]->sib_pprev[k] = p->sib_pprev[k];
    p->sib_next[k] = NULL; p->sib_pprev[k] = NULL;
  }
  pthread_mutex_unlock(&g_sib_mu);
}
// A pin only while the object is not already being destroyed (life 0: psoDestroy is waiting for g_sib_mu).
static int sibTryPin(GfxPso *s) {
  uint32_t cur = atomic_load_explicit(&s->o.life, memory_order_acquire);
  while (cur) {
    if (atomic_compare_exchange_weak_explicit(&s->o.life, &cur, cur + 1u, memory_order_acq_rel, memory_order_acquire))
      return 1;
  }
  return 0;
}
static int sibMatch(const GfxPso *p, const GfxPso *s) {
  if (s == p || s->compute || !s->lazy || s->lazy->format_variant) return 0;
  if (s->nrt != p->nrt || s->dsv != p->dsv || s->samples != p->samples || s->rect != p->rect || s->wide != p->wide) return 0;
  if (p->nrt && memcmp(s->rtv, p->rtv, (size_t)(p->nrt < 8 ? p->nrt : 8) * sizeof p->rtv[0])) return 0;
  return atomic_load_explicit(&s->o.refs, memory_order_acquire) != 0 &&
         atomic_load_explicit(&s->lazy_pending, memory_order_acquire) &&
         !atomic_load_explicit(&s->first_use_ns[0], memory_order_acquire) &&
         !atomic_load_explicit(&s->first_use_ns[1], memory_order_acquire) &&
         !atomic_load_explicit(&s->lazy->utility_pending, memory_order_acquire) &&
         !atomic_load_explicit(&s->lazy->sib_queued, memory_order_acquire);
}
uint32_t gfxPsoSiblings(GfxPso *p, GfxPso **out, uint32_t max) {
  if (!p || !p->lazy || p->compute || !max) return 0;
  uint32_t n = 0;
  pthread_mutex_lock(&g_sib_mu);
  for (int k = 1; k >= 0 && n < max; k--) {   // PS first (a material's pass variants), then VS/MS
    const void *key = p->lazy->blob[k];
    if (!key) continue;
    uint32_t scanned = 0;
    for (GfxPso *s = g_sib[k][sibBucket(key)]; s && n < max && scanned < SIB_SCAN; s = s->sib_next[k], scanned++) {
      if (s->lazy->blob[k] != key || !sibMatch(p, s)) continue;
      int dup = 0;
      for (uint32_t j = 0; j < n && !dup; j++) dup = out[j] == s;
      if (!dup && sibTryPin(s)) out[n++] = s;
    }
  }
  pthread_mutex_unlock(&g_sib_mu);
  return n;
}
static void sibPrewarmFor(GfxDevice *d, GfxPso *p) {
  if (!d->live_pso_budget || p->compute || !p->lazy || atomic_load_explicit(&d->pso_quiesced, memory_order_acquire)) return;
  GfxPso *sib[SIB_MAX];
  uint32_t n = gfxPsoSiblings(p, sib, SIB_MAX);
  for (uint32_t i = 0; i < n; i++) {
    if (!atomic_exchange_explicit(&sib[i]->lazy->sib_queued, 1, memory_order_acq_rel)) {
      if (gfxBgPsoSiblingPrewarm(sib[i]->o.dev, sib[i])) atomic_fetch_add_explicit(&g_gfx_sib_queued, 1, memory_order_relaxed);
      else atomic_store_explicit(&sib[i]->lazy->sib_queued, 0, memory_order_release);   // deduped / capped: not ours
    }
    gfxLifeDrop(&sib[i]->o);
  }
}

// ---- R86-3 (P4): automatic hint harvest ----
// Work keys of this session's demand cold compiles of unhinted PSOs ([PSO_HINT] lines with hinted=0 that a demand or
// live path, not the speculative idle prewarm, compiled), appended to the --prewarm-pso file at exit so the next
// launch prewarms them (vodka note_drawn / note_hitch).
static void autoHintNote(uint64_t key) {
  if (!key || !__atomic_load_n(&g_auto.on, __ATOMIC_ACQUIRE) || xnProfSpecCompile()) return;
  pthread_mutex_lock(&g_auto.mu);
  int have = bsearch(&key, g_hints.keys, g_hints.count, sizeof key, compareHint) != NULL;
  for (uint32_t i = 0; i < g_auto.n && !have; i++) have = g_auto.keys[i] == key;
  if (!have && g_auto.n + g_hints.count < MAX_PREWARM_HINTS) g_auto.keys[g_auto.n++] = key;
  pthread_mutex_unlock(&g_auto.mu);
}
// Reads the hint file's keys (same format as gfxWorklistSetPrewarm), sorted; 0 on a missing/invalid file.
static uint32_t autoHintRead(const char *path, uint64_t *keys, int *ok, int *ends_nl) {
  *ok = 0; *ends_nl = 1;
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  uint32_t n = 0;
  int valid = 1, last = '\n';
  for (;;) {
    char line[17] = {0};
    size_t got = fread(line, 1, 16, f);
    if (!got) break;
    if (got != 16 || n == MAX_PREWARM_HINTS || strspn(line, "0123456789abcdefABCDEF") != 16) { valid = 0; break; }
    keys[n++] = strtoull(line, NULL, 16);
    int c = fgetc(f);
    last = c;
    if (c == '\r') { c = fgetc(f); last = c; if (c != '\n') valid = 0; }
    if (c != EOF && c != '\n') valid = 0;
    if (!valid || c == EOF) break;
  }
  valid = valid && !ferror(f);
  fclose(f);
  if (!valid) return 0;
  qsort(keys, n, sizeof *keys, compareHint);
  *ok = 1; *ends_nl = last != EOF;
  return n;
}
// ---- XNATIVE_FIRST_PLAY=<file>: the pipelines of the first moment of play, loaded while the game shows its loading screen ----
// Every start stood still for 0.4 to 0.9 s in its first 3D picture: hundreds of pipelines, all on disk, were loaded at once by the draws that need them.
// The file holds the work keys of the pipelines built from 3 s before the first 3D picture until picture 60 of earlier sessions, 16 hex digits a line. A pipeline
// declared before the first 3D picture whose key is in it goes to the background workers (which stand back while a draw waits for a shader).
// It gets none of the marks of a --prewarm-pso hint, so whether an unfinished pipeline is waited for or left out stays as it is. No file: nothing is loaded ahead,
// the session writes one. Hard limit: once the background has spent FIRST_PLAY_LIMIT_US of thread time on it, no more are handed over.
enum { FIRST_PLAY_MAX = 8192, FIRST_PLAY_FRAMES = 60 };
static struct {
  pthread_mutex_t mu;
  uint64_t list[FIRST_PLAY_MAX], keys[FIRST_PLAY_MAX], at[FIRST_PLAY_MAX];
  float ms[FIRST_PLAY_MAX];
  uint32_t nlist, n;
  uint64_t t1;
  int on, written;
  char path[1024];
} g_first = {.mu = PTHREAD_MUTEX_INITIALIZER};
static _Atomic uint32_t g_first_handed, g_first_built, g_first_late, g_first_limited;
static _Atomic uint64_t g_first_us;
#define FIRST_PLAY_LIMIT_US 20000000ull
static pthread_once_t g_first_once = PTHREAD_ONCE_INIT;
static void firstPlayInit(void) {
  const char *v = getenv("XNATIVE_FIRST_PLAY");
  if (!v || !*v || strlen(v) >= sizeof g_first.path) return;
  int ok = 0, nl = 1;
  static uint64_t keys[MAX_PREWARM_HINTS];
  _Static_assert((int)FIRST_PLAY_MAX == (int)MAX_PREWARM_HINTS, "autoHintRead fills up to MAX_PREWARM_HINTS");
  const uint32_t n = autoHintRead(v, keys, &ok, &nl);
  if (ok) for (uint32_t i = 0; i < n; i++) if (!g_first.nlist || keys[i] != g_first.list[g_first.nlist - 1]) g_first.list[g_first.nlist++] = keys[i];
  snprintf(g_first.path, sizeof g_first.path, "%s", v);
  g_first.on = 1;
  fprintf(stderr, "[FIRST_PLAY] %u pipelines in the list %s\n", g_first.nlist, v);
}
static int firstPlayOn(void) { pthread_once(&g_first_once, firstPlayInit); return g_first.on; }
static int firstPlayListed(uint64_t key) { return key && bsearch(&key, g_first.list, g_first.nlist, sizeof key, compareHint) != NULL; }   // the list never changes after firstPlayInit
static void firstPlayWrite(void) {   // g_first.mu held
  g_first.written = 1;
  const uint64_t from = g_first.t1 > 3000000000ull ? g_first.t1 - 3000000000ull : 0;
  uint32_t seen = 0, fresh = 0;
  double ms = 0;
  char tmp[1100];
  snprintf(tmp, sizeof tmp, "%s.tmp.%d", g_first.path, (int)getpid());
  FILE *f = fopen(tmp, "wb");
  int good = f != NULL;
  for (uint32_t i = 0; good && i < g_first.nlist; i++) good = fprintf(f, "%016llx\n", (unsigned long long)g_first.list[i]) == 17;
  for (uint32_t i = 0; good && i < g_first.n; i++) {
    if (g_first.at[i] < from) continue;
    seen++; ms += g_first.ms[i];
    if (firstPlayListed(g_first.keys[i]) || g_first.nlist + fresh >= FIRST_PLAY_MAX) continue;
    good = fprintf(f, "%016llx\n", (unsigned long long)g_first.keys[i]) == 17;
    fresh++;
  }
  if (f && fclose(f) != 0) good = 0;
  if (good && g_first.nlist + fresh) good = rename(tmp, g_first.path) == 0; else unlink(tmp);
  fprintf(stderr, "[FIRST_PLAY] first moment: %u pipelines built by the draws, %.0f ms of thread time, %u new in the list (now %u)%s | ahead: %u handed over, %u built, %.0f ms, %u of them after the first picture, %u over the limit\n",
          seen, ms, fresh, g_first.nlist + fresh, good ? "" : " NOT WRITTEN", atomic_load(&g_first_handed), atomic_load(&g_first_built),
          atomic_load(&g_first_us) * 1e-3, atomic_load(&g_first_late), atomic_load(&g_first_limited));
}
static void firstPlayNote(const GfxPso *p, uint64_t key, uint64_t now, uint64_t ns) {
  if (!key || !firstPlayOn()) return;
  const uint64_t f = xnProf3dFrame();
  if (atomic_load_explicit(&p->lazy->first_play, memory_order_acquire)) {
    atomic_fetch_add_explicit(&g_first_built, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_first_us, ns / 1000ull, memory_order_relaxed);
    if (f) atomic_fetch_add_explicit(&g_first_late, 1, memory_order_relaxed);
  }
  if (__atomic_load_n(&g_first.written, __ATOMIC_ACQUIRE)) return;
  pthread_mutex_lock(&g_first.mu);
  if (f && !g_first.t1) g_first.t1 = now;
  if (!g_first.written) {
    if (f > FIRST_PLAY_FRAMES) firstPlayWrite();
    else if (!atomic_load_explicit(&p->lazy->first_play, memory_order_acquire)) {
      const uint32_t i = g_first.n < FIRST_PLAY_MAX ? g_first.n++ : 0;   // full: the oldest is of the boot; keep the newest in a ring
      static uint32_t ring;
      const uint32_t k = g_first.n < FIRST_PLAY_MAX || i ? i : ring++ % FIRST_PLAY_MAX;
      g_first.keys[k] = key; g_first.at[k] = now; g_first.ms[k] = (float)(ns * 1e-6);
    }
  }
  pthread_mutex_unlock(&g_first.mu);
}
// A pipeline was just declared: hand it to the background if an earlier session needed it in its first moment.
static void firstPlayAhead(GfxDevice *d, GfxPso *p) {
  if (!firstPlayOn() || xnProf3dFrame() || !firstPlayListed(p->lazy->work_key)) return;
  if (atomic_load_explicit(&g_first_us, memory_order_relaxed) >= FIRST_PLAY_LIMIT_US) { atomic_fetch_add_explicit(&g_first_limited, 1, memory_order_relaxed); return; }
  if (!atomic_load_explicit(&p->lazy_pending, memory_order_acquire)) return;
  atomic_store_explicit(&p->lazy->first_play, 1, memory_order_release);
  if (gfxBgPsoAhead(d, p)) atomic_fetch_add_explicit(&g_first_handed, 1, memory_order_relaxed);
  else atomic_store_explicit(&p->lazy->first_play, 0, memory_order_release);
}
// ---- XNATIVE_MISSED_LIST=<file>: shader pairs whose draws were left out of a picture in earlier sessions, loaded as soon as the game announces them ----
// Each line gives the guest vertex or mesh hash and pixel hash, with a trailing g for a missing general pipeline.
// A line of the form "0 <compute shader> c" requests the general compute pipeline.
// A pair that is left out and not in the file yet is added at once. The loading is the background's, like XNATIVE_FIRST_PLAY, MISSED_LIMIT pipelines at most.
enum { MISSED_MAX = 8192, MISSED_LIMIT = 6000 };
typedef struct { uint64_t vs, ps; uint32_t general; } MissedPair;
static struct { pthread_mutex_t mu; MissedPair list[MISSED_MAX], fresh[MISSED_MAX]; uint32_t n, nfresh; int on; char path[1024]; } g_missed = {.mu = PTHREAD_MUTEX_INITIALIZER};
static _Atomic uint32_t g_missed_handed, g_missed_general;
static int missedCompare(const void *a, const void *b) {
  const MissedPair *x = a, *y = b;
  return x->vs != y->vs ? (x->vs < y->vs ? -1 : 1) : x->ps != y->ps ? (x->ps < y->ps ? -1 : 1) : 0;
}
static void missedInit(void) {
  const char *v = getenv("XNATIVE_MISSED_LIST");
  if (!v || !*v || strlen(v) >= sizeof g_missed.path) return;
  snprintf(g_missed.path, sizeof g_missed.path, "%s", v);
  FILE *f = fopen(v, "r");
  char line[128];
  uint32_t n = 0, bad = 0;
  while (f && n < MISSED_MAX && fgets(line, sizeof line, f)) {
    unsigned long long a, b; char g = 0;
    const int got = sscanf(line, "%16llx %16llx %c", &a, &b, &g);
    if (got < 2 || (!a && !b)) { bad++; continue; }
    g_missed.list[n++] = (MissedPair){a, b, g == 'g' || g == 'c'};
  }
  if (f) fclose(f);
  qsort(g_missed.list, n, sizeof *g_missed.list, missedCompare);
  uint32_t m = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (m && !missedCompare(&g_missed.list[m - 1], &g_missed.list[i])) g_missed.list[m - 1].general |= g_missed.list[i].general;
    else g_missed.list[m++] = g_missed.list[i];
  }
  g_missed.n = m; g_missed.on = 1;
  fprintf(stderr, "[MISSED_LIST] %u shader pairs in %s, %u lines not understood\n", m, v, bad);
}
static int missedOn(void) { static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, missedInit); return g_missed.on; }
// Was a draw of this pair ever refused by native binding? The shader build makes the version without it for these only.
static int spareWanted(const uint64_t guest[3]) {
  if (gfxSpareListed(guest[0], guest[1])) return 1;
  if (!missedOn()) return 0;
  const MissedPair want = {guest[0], guest[1], 0}, *l = bsearch(&want, g_missed.list, g_missed.n, sizeof want, missedCompare);
  return l && l->general && !xnHeavyOn();   // as in missedAhead
}
static void psoQueueLegacyPrewarm(GfxDevice *d, GfxPso *p);
static MissedPair missedKey(const GfxPso *p, int general) {   // no draw goes without a vertex or mesh shader: {0, x} is a compute shader
  const uint64_t *h = p->lazy->desc.guest_hash;
  return p->compute ? (MissedPair){0, h[2], 1} : (MissedPair){h[0], h[1], general != 0};
}
static void missedAhead(GfxDevice *d, GfxPso *p) {   // a pipeline was just announced
  if (!missedOn()) return;
  const MissedPair want = missedKey(p, 0), *l = bsearch(&want, g_missed.list, g_missed.n, sizeof want, missedCompare);   // the list never changes after missedInit
  if (!l || atomic_load_explicit(&g_missed_handed, memory_order_relaxed) >= MISSED_LIMIT) return;
  // The general form hangs on the normal one and can only be made after it: whoever makes that one goes on with this (psoQueueLegacyPrewarm).
  // Without a shader pack, compiling the general form from Metal text can tie up both workers.
  if (l->general && !xnHeavyOn()) { p->lazy->prewarm_legacy = 1; atomic_fetch_add_explicit(&g_missed_general, 1, memory_order_relaxed); }
  if (atomic_load_explicit(&p->lazy_pending, memory_order_acquire)) {
    if (gfxBgPsoAhead(d, p)) atomic_fetch_add_explicit(&g_missed_handed, 1, memory_order_relaxed);
  } else psoQueueLegacyPrewarm(d, p);
}
void gfxMissedNote(const GfxPso *p, int general) {   // a draw was left out, or a compute job waited for its general pipeline
  if (!p->lazy || !missedOn()) return;
  const MissedPair a = missedKey(p, general);
  if (!a.vs && !a.ps) return;
  const MissedPair *l = bsearch(&a, g_missed.list, g_missed.n, sizeof a, missedCompare);
  if (l && l->general >= a.general) return;
  pthread_mutex_lock(&g_missed.mu);
  uint32_t i = 0;
  while (i < g_missed.nfresh && (missedCompare(&g_missed.fresh[i], &a) || g_missed.fresh[i].general < a.general)) i++;
  if (i == g_missed.nfresh && g_missed.n + i < MISSED_MAX) {
    g_missed.fresh[g_missed.nfresh++] = a;
    FILE *f = fopen(g_missed.path, "a");
    if (f) { fprintf(f, "%016llx %016llx%s\n", (unsigned long long)a.vs, (unsigned long long)a.ps, p->compute ? " c" : general ? " g" : ""); fclose(f); }
  }
  pthread_mutex_unlock(&g_missed.mu);
}
// Our own version of the ray shaders (gfxRtOwnFallback): was it in the prepared cache? 1 found, 2 translated in play. One missing is
// named at once, which for a game that starts well is before the first picture; the sum comes with the line below.
static _Atomic uint8_t g_ray_own_seen[sizeof kXnRtOwn / sizeof kXnRtOwn[0]];
static void rayOwnNote(uint64_t guest, int found, double ms) {
  if (!gfxRtOwnFallback(guest)) return;
  for (size_t i = 0; i < sizeof kXnRtOwn / sizeof kXnRtOwn[0]; i++) {
    if (kXnRtOwn[i] != guest || atomic_exchange(&g_ray_own_seen[i], found ? 1u : 2u) || found) continue;
    fprintf(stderr, "[RAY_OWN_CACHE] %016llx: our own version is MISSING in the prepared cache, translated in play in %.0f ms, picture %u\n", (unsigned long long)guest, ms, (unsigned)xnProf3dFrame());
  }
}
static void rayOwnReport(void) {
  if (xnHwRtMode() != XN_HW_RT_ONLY) return;
  uint32_t n[3] = {0}; char none[256] = ""; size_t at = 0;
  for (size_t i = 0; i < sizeof kXnRtOwn / sizeof kXnRtOwn[0]; i++) {
    if (!gfxRtOwnFallback(kXnRtOwn[i])) continue;
    const uint32_t k = atomic_load(&g_ray_own_seen[i]);
    n[k]++;
    if (!k && at < sizeof none - 10u) at += (size_t)snprintf(none + at, sizeof none - at, " %08x", (unsigned)(kXnRtOwn[i] >> 32));
  }
  fprintf(stderr, "[RAY_OWN_CACHE] our own versions of ray shaders: %u from the prepared cache, %u MISSING there, %u not asked for%s%s\n", n[1], n[2], n[0], n[0] ? ":" : "", none);
}
static void missedReport(void) {   // once, at 3D picture 600
  static _Atomic int said;
  if (__builtin_expect(atomic_load_explicit(&said, memory_order_relaxed) || xnProf3dFrame() < 600u, 1) || atomic_exchange(&said, 1)) return;
  rayOwnReport();
  if (g_missed.on) fprintf(stderr, "[MISSED_LIST] %u pairs in the list, %u pipelines handed to the background, %u general ones; %u new pairs so far\n", g_missed.n,
                           atomic_load(&g_missed_handed), atomic_load(&g_missed_general), g_missed.nfresh);
}
void gfxMissedResetForTest(void) { missedOn(); g_missed.on = 0; g_missed.n = g_missed.nfresh = 0; atomic_store(&g_missed_handed, 0); atomic_store(&g_missed_general, 0); missedInit(); }
uint32_t gfxMissedHandedForTest(void) { return atomic_load(&g_missed_handed); }
uint64_t gfxPsoWorkKey(GfxPso *p, uint32_t is_rect) {
  if (!p || !p->lazy) return 0;
  const int want_rect = (is_rect & VARIANT_RECT) ? 1 : p->rect;
  if (want_rect == p->rect && p->lazy->work_key) return p->lazy->work_key;
  XnWorkItemHdr wh;
  return wlHashPso(p, p->lazy, want_rect, &wh);
}
void gfxDrawSkipLog(GfxDevice *d, GfxPso *p, unsigned variant, const char *why, const ExecDraw *x) {
  gfxMissedNote(p, why[0] == 'f');   // "fallback"
  if (atomic_fetch_add_explicit(&d->draw_skip_logged, 1, memory_order_relaxed) >= 4096u) return;
  const uint64_t *h = p->lazy ? p->lazy->desc.guest_hash : NULL;
  fprintf(stderr, "[DRAW_SKIP] f3d=%llu why=%s vs=%016llx ps=%016llx nrt=%u dsv=%u de=%u dw=%u stipple=%u count=%u inst=%u\n",
          (unsigned long long)xnProf3dFrame(), why, h ? (unsigned long long)h[0] : 0ull, h ? (unsigned long long)h[1] : 0ull,
          p->nrt, p->dsv, p->depth_enable ? 1u : 0u, p->depth_write, (variant & VARIANT_STIPPLE) ? 1u : 0u, x ? x->count[0] : 0u, x ? x->instances : 0u);
}
uint64_t gfxPsoNoteMissed(GfxPso *p, uint32_t is_rect) {
  if (!p || !p->lazy) return 0;
  const uint8_t bit = (is_rect & VARIANT_RECT) && !p->rect ? 2u : 1u;
  if (atomic_fetch_or_explicit(&p->missed_noted, bit, memory_order_acq_rel) & bit) return 0;
  const int want_rect = (is_rect & VARIANT_RECT) ? 1 : p->rect;
  // The drawn-with worklist (deduped by hash there); returns 0 when no worklist output is open.
  uint64_t key = wlRecord(&g_wl_used, p, p->lazy, want_rect);
  if (__atomic_load_n(&g_auto.on, __ATOMIC_ACQUIRE)) {
    if (!key) key = gfxPsoWorkKey(p, is_rect);
    if (!p->lazy->format_variant) autoHintNote(key);
  }
  return key;
}
uint32_t gfxPsoAutoHintFlush(void) {
  if (!__atomic_load_n(&g_auto.on, __ATOMIC_ACQUIRE)) return 0;
  pthread_mutex_lock(&g_auto.mu);
  uint32_t added = 0;
  if (g_auto.n == g_auto.written) { pthread_mutex_unlock(&g_auto.mu); return 0; }
  uint64_t *have = malloc(MAX_PREWARM_HINTS * sizeof *have);
  char tmp[1100];
  snprintf(tmp, sizeof tmp, "%s.tmp.%d", g_auto.path, (int)getpid());
  int ok = 0, ends_nl = 1;
  uint32_t nh = have ? autoHintRead(g_auto.path, have, &ok, &ends_nl) : 0;
  FILE *in = ok ? fopen(g_auto.path, "rb") : NULL;
  FILE *out = in ? fopen(tmp, "wb") : NULL;
  int good = out != NULL;
  if (good) {   // the existing file verbatim, then the new keys
    char buf[8192];
    size_t got;
    while (good && (got = fread(buf, 1, sizeof buf, in)) > 0) good = fwrite(buf, 1, got, out) == got;
    good = good && !ferror(in);
    if (good && !ends_nl) good = fputc('\n', out) != EOF;
    for (uint32_t i = g_auto.written; good && i < g_auto.n; i++) {
      const uint64_t k = g_auto.keys[i];
      if (bsearch(&k, have, nh, sizeof k, compareHint)) continue;
      if (nh + added >= MAX_PREWARM_HINTS) break;
      good = fprintf(out, "%016llx\n", (unsigned long long)k) == 17;
      added += good ? 1u : 0u;
    }
    good = good && fflush(out) == 0 && fsync(fileno(out)) == 0;
  }
  if (in) fclose(in);
  if (out && fclose(out) != 0) good = 0;
  if (good && added) good = rename(tmp, g_auto.path) == 0;
  if (out && (!good || !added)) unlink(tmp);
  if (good) {
    g_auto.written = g_auto.n;
    atomic_fetch_add_explicit(&g_gfx_auto_hints_added, added, memory_order_relaxed);
    fprintf(stderr, "[PSO_AUTO_HINT] added=%u total=%u path=%s\n", added, nh + added, g_auto.path);
  } else {
    fprintf(stderr, "[PSO_AUTO_HINT] [RED] not written (%s): path=%s\n", !have ? "out of memory" : !ok ? "hint file unreadable or invalid" : "write failed", g_auto.path);
    added = 0;
  }
  pthread_mutex_unlock(&g_auto.mu);
  free(have);
  return added;
}

void gfxPsoNoteFirstUseDeferred(GfxDevice *d, GfxPso *p, uint32_t is_rect, uint64_t now_ns, void *log_buf) {
  if (!p || !now_ns) return;
  uint32_t v = psoVariantIdx(p, is_rect);
  if (atomic_load_explicit(&p->first_use_ns[v], memory_order_acquire) != 0) return;
  if (!d) {
    uint64_t expected = 0;
    (void)atomic_compare_exchange_strong_explicit(&p->first_use_ns[v], &expected, now_ns, memory_order_acq_rel, memory_order_acquire);
    return;
  }
  uint64_t emit_seq = 0, emit_created = 0;
  uint32_t emit_kind = 0, emit_rect = 0, emit_h = 0;
  int first = 0;
  pthread_mutex_lock(&d->pso_log_mu);
  uint64_t expected = 0;
  if (atomic_compare_exchange_strong_explicit(&p->first_use_ns[v], &expected, now_ns, memory_order_acq_rel, memory_order_acquire)) {
    first = 1;
    uint64_t seq = atomic_load_explicit(&p->x11_slot_seq[v], memory_order_acquire);
    if (seq) {
      if (d->x11_ring && d->x11_ring_cap) {
        uint32_t idx = (uint32_t)((seq - 1ull) % d->x11_ring_cap);
        if (d->x11_ring[idx].seq == seq && d->x11_ring[idx].first_use_ns == 0) {
          d->x11_ring[idx].first_use_ns = now_ns;
        }
      }
      // Emit from GfxPso's own fields so prewarmed PSOs used after 256-slot ring eviction never lose [PSO_X11_USE].
      emit_seq = seq;
      emit_created = p->created_ns;
      emit_kind = p->compute ? 2u : (p->mesh ? 1u : 0u);
      emit_rect = (v || p->rect) ? 1u : 0u;
      emit_h = atomic_load_explicit(&p->x11_handle[v], memory_order_acquire);
    }
  }
  pthread_mutex_unlock(&d->pso_log_mu);
  // R86-3 (P4): a sibling prewarm that was compiled before its first use is a hit; then queue p's own siblings.
  if (first && p->lazy && !p->compute) {
    if (atomic_load_explicit(&p->lazy->sib_queued, memory_order_acquire) &&
        !atomic_load_explicit(&p->lazy_pending, memory_order_acquire))
      atomic_fetch_add_explicit(&g_gfx_sib_hit, 1, memory_order_relaxed);
    sibPrewarmFor(d, p);
    // The pipeline is in use in its triangle form. If the game draws its vertex shader as a rectangle list too, the
    // background builder makes that form now, before a draw asks for it ("Rectangle forms made ahead").
    if (!v && gfxPsoRectLikely(p)) (void)gfxBgPsoRectAlso(d, p);
  }
  if (emit_seq && psoLogForDev(d)) {
    if (log_buf) {
      GfxPsoDeferredLog ent = {
        .tag = GFX_PSO_LOG_TAG_USE,
        .pso_kind = (uint8_t)emit_kind,
        .is_rect = (uint8_t)emit_rect,
        .handle = emit_h,
        .seq = emit_seq,
        .ns0 = now_ns,
        .ns1 = emit_created,
      };
      psoLogBufPush((GfxPsoLogBuf *)log_buf, &ent);
    } else {
      double lead_ms = (now_ns >= emit_created) ? (double)(now_ns - emit_created) / 1e6 : 0.0;
      fprintf(stderr, "[PSO_X11_USE #%llu] kind=%s rect=%u h=%u lead_ms=%.3f\n",
              (unsigned long long)emit_seq,
              emit_kind == 2u ? "CS" : (emit_kind == 1u ? "MS" : "GFX"),
              emit_rect, emit_h, lead_ms);
    }
  }
}

void gfxPsoNoteFirstUse(GfxDevice *d, GfxPso *p, uint32_t is_rect, uint64_t now_ns) {
  gfxPsoNoteFirstUseDeferred(d, p, is_rect, now_ns, NULL);
}

static void psoNoteGateWaitDeferred(GfxDevice *d, GfxPso *p, uint32_t is_rect, uint64_t wait_ns, void *log_buf) {
  if (!p || !wait_ns) return;
  uint32_t v = psoVariantIdx(p, is_rect);
  if (!d) {
    atomic_fetch_add_explicit(&p->gate_wait_ns[v], wait_ns, memory_order_acq_rel);
    return;
  }
  uint64_t emit_seq = 0, emit_tot = 0;
  uint32_t emit_kind = 0, emit_rect = 0, emit_h = 0;
  pthread_mutex_lock(&d->pso_log_mu);
  uint64_t tot = atomic_fetch_add_explicit(&p->gate_wait_ns[v], wait_ns, memory_order_acq_rel) + wait_ns;
  uint64_t seq = atomic_load_explicit(&p->x11_slot_seq[v], memory_order_acquire);
  if (seq) {
    if (d->x11_ring && d->x11_ring_cap) {
      uint32_t idx = (uint32_t)((seq - 1ull) % d->x11_ring_cap);
      if (d->x11_ring[idx].seq == seq) {
        d->x11_ring[idx].wait_ns = tot;
      }
    }
    // Emit from GfxPso's own fields so [PSO_X11_WAIT] survives 256-slot ring eviction.
    emit_seq = seq;
    emit_tot = tot;
    emit_kind = p->compute ? 2u : (p->mesh ? 1u : 0u);
    emit_rect = (v || p->rect) ? 1u : 0u;
    emit_h = atomic_load_explicit(&p->x11_handle[v], memory_order_acquire);
  }
  pthread_mutex_unlock(&d->pso_log_mu);
  if (emit_seq && psoLogForDev(d)) {
    if (log_buf) {
      GfxPsoDeferredLog ent = {
        .tag = GFX_PSO_LOG_TAG_WAIT,
        .pso_kind = (uint8_t)emit_kind,
        .is_rect = (uint8_t)emit_rect,
        .handle = emit_h,
        .seq = emit_seq,
        .ns0 = wait_ns,
        .ns1 = emit_tot,
      };
      psoLogBufPush((GfxPsoLogBuf *)log_buf, &ent);
    } else {
      fprintf(stderr, "[PSO_X11_WAIT #%llu] kind=%s rect=%u h=%u wait_ms=%.3f total_wait_ms=%.3f\n",
              (unsigned long long)emit_seq,
              emit_kind == 2u ? "CS" : (emit_kind == 1u ? "MS" : "GFX"),
              emit_rect, emit_h, (double)wait_ns / 1e6, (double)emit_tot / 1e6);
    }
  }
}

// GRID_LAYERS (src/exec/xn_grid_layers.inc): the pipelines that sort lamps and fog shapes into the grid of light tiles (no target at all, pixel shader of xn_grid_shaders.h) get their
// vertex program once more, with a layer of the pass named for each triangle (SHADER_OPT_GRID_LAYERS, a stage of its own in the cache). exec makes a second pipeline of it and draws
// with that one while the switch is on.
// A failure costs only the layered form: the pipeline itself is made as always. `o` keeps the library until the caller frees it.
// Every version of such a pipeline that can draw gets its own: the pipeline itself (buildVariant), and the version made for one class of bindings and the fallback
// (buildNbVariantInternal; vp: that version's facts, force_no_nb: the fallback's route), each from the same vertex program with the same options plus the one bit.
static void gridLayersStage(GfxDevice *d, GfxPso *p, GfxPsoLazy *lz, int want_rect, const ShaderCompileOpts *vopt, const VariantProof *vp, int force_no_nb, ExecPipelineDesc *e, Stage *o, const char *W) {
  e->layers_lib = NULL; e->layers_bytes = 0;
  stageFreeSlots(o);
  if (p->compute || p->mesh || !p->wide || want_rect || p->nrt || p->dsv || !xnGridShader(lz->desc.guest_hash[1]) || !lz->blob[0] || !lz->blob_len[0]) return;
  ShaderCompileOpts v = *vopt;
  v.flags |= SHADER_OPT_GRID_LAYERS;
  D3D12_SHADER_BYTECODE vs = {lz->blob[0], lz->blob_len[0]};
  const HRESULT hr = stageEx(d, p, 0, SHADER_STAGE_VERTEX, &vs, NULL, &v, 0, 0, 0, vp, force_no_nb, 0, o, W);   // no plan recorded: it is the plan of the program itself
  if (hr != S_OK || !o->lib || !o->bytes) {
    static _Atomic uint32_t said;
    const GfxRefusal rf = gfxLastRefusal(d);
    if (atomic_fetch_add_explicit(&said, 1, memory_order_relaxed) < 8u)
      fprintf(stderr, "[GRID_LAYERS] no layered vertex program for %016llx (pixel %016llx): %s\n", (unsigned long long)lz->desc.guest_hash[0], (unsigned long long)lz->desc.guest_hash[1], rf.why);
    stageFreeSlots(o);
    return;
  }
  e->layers_lib = o->lib; e->layers_bytes = o->bytes;
}

// The overhead wires once more, for the pass behind the upscaler (SHADER_MESH_FORM_WIRE, xn_wires_after.inc). Once a run, before the first pipeline with them. It must read its arguments exactly
// as the game's own program does, for it is drawn with that one's: another table of bindings, and the wires stay the game's.
static void wireStage(GfxDevice *d, GfxPso *p, GfxPsoLazy *lz, int want_rect, const ShaderCompileOpts *vopt, const Stage *usual, const char *W) {
  static _Atomic int done;
  if (!p->mesh || want_rect || lz->desc.guest_hash[0] != 0xfbaaa546233fbd52ull || lz->desc.guest_hash[1] != 0xb62eddf5a86df7e7ull || !usual->msc_abi || !lz->blob[0] || execHasPackedShader(d->exec, lz->desc.guest_hash[0]) || atomic_exchange(&done, 1)) return;
  D3D12_SHADER_BYTECODE ms = {lz->blob[0], lz->blob_len[0]};
  Stage c = {0};
  const HRESULT hr = stageEx(d, p, 0, SHADER_STAGE_MESH, &ms, NULL, vopt, 0, SHADER_MESH_FORM_WIRE, 0, NULL, 0, 0, &c, W);
  const int same = hr == S_OK && c.lib && c.msc_abi && c.msc_abi_bytes == usual->msc_abi_bytes && !memcmp(c.msc_abi, usual->msc_abi, c.msc_abi_bytes) && c.bind_plan_hash == usual->bind_plan_hash;
  if (same) execWireShader(d->exec, c.lib, c.bytes, c.bind_plan_hash);
  fprintf(stderr, "[WIRES] 3: our own program %s\n", same ? "is made" : hr != S_OK ? "was refused" : "reads other arguments, not used");
  stageFreeSlots(&c);
}

// Unified lazy PSO compiler (caller holds lz->mu). Compiles PS first so VS/MS receives
// exact attr_read_{a,l,h} masks upfront (zero [RETRY_ATTR] churn), and serves both normal and RECTLIST variants.
static HRESULT buildVariant(GfxDevice *d, GfxPso *p, int want_rect, ExecHandle *out_h, GfxPsoX11Rec *out_x11, int *out_log_pso,
                            const char *W, PsoClassDefer *cls) {
  GfxPsoLazy *lz = p->lazy;
  *out_h = 0;
  if (cls) memset(cls, 0, sizeof *cls);
  int need_class = 0;   // R86-68B: a .classes specialisation to load once h is published (PsoClassDefer)
  if (out_x11) memset(out_x11, 0, sizeof *out_x11);
  if (out_log_pso) *out_log_pso = 0;
  uint64_t work_key = wlRecord(&g_wl_used, p, lz, want_rect);
  Stage st[3] = {0};
  Stage st_layers = {0};   // gridLayersStage: the vertex program once more, for exec's layered pipeline; made anew whenever the vertex stage below is
  ExecPipelineDesc e = lz->desc;
  HRESULT hr = S_OK;
  uint64_t t0_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  ShaderCompileOpts vopt = {0};
  if (!p->compute) vopt.flags |= SHADER_OPT_COMPACT_ATTRS;
  if (!p->compute && !p->mesh && lz->has_vfetch_map) {
    vopt.has_vfetch_map = 1;
    memcpy(vopt.vfetch_slot, lz->vfetch_slot, sizeof vopt.vfetch_slot);
    memcpy(vopt.vfetch_instanced, lz->vfetch_instanced, sizeof vopt.vfetch_instanced);
    memcpy(vopt.vfetch_step, lz->vfetch_step, sizeof vopt.vfetch_step);
  }
  if (p->compute) {
    D3D12_SHADER_BYTECODE cs = {lz->blob[2], lz->blob_len[2]};
    hr = stage(d, p, 2, SHADER_STAGE_COMPUTE, &cs, NULL, NULL, 0, 0, 0, &st[2], W);
    if (hr == S_OK) { e.simd = st[2].r.simd_width; memcpy(e.group, st[2].r.group, 12); memcpy(e.guest_group, st[2].r.guest_group, 12); e.wave_split = st[2].r.wave64_cross_half >> 8; }
  } else {
    if (lz->blob[1] && lz->blob_len[1]) {
      ShaderCompileOpts popt = {0};
      popt.flags |= SHADER_OPT_COMPACT_ATTRS | SHADER_OPT_PS_RT_MASK;
      popt.ps_rt_chan_mask = psLiveRtChanMask(&e);
      if (isDualSourceBlend(&e)) popt.flags |= SHADER_OPT_DUAL_SOURCE_BLEND;
      D3D12_SHADER_BYTECODE ps = {lz->blob[1], lz->blob_len[1]};
      hr = stage(d, p, 1, SHADER_STAGE_PIXEL, &ps, NULL, &popt, 0, lz->um, lz->sm, &st[1], W);
      if (hr == S_OK) {
        vopt.extra_attr_mask = st[1].r.attr_read_a;
        vopt.extra_attr_l_mask = st[1].r.attr_read_l;
        vopt.extra_attr_h_mask = st[1].r.attr_read_h;
        vopt.attr_width_a = st[1].r.attr_width_a;
      }
    }
    if (hr == S_OK) {
      D3D12_SHADER_BYTECODE vs = {lz->blob[0], lz->blob_len[0]};
      hr = stage(d, p, 0, p->mesh ? SHADER_STAGE_MESH : SHADER_STAGE_VERTEX, &vs, NULL, &vopt, want_rect, 0, 0, &st[0], W);
    }
    if (hr == S_OK) {
      e.simd = st[0].r.simd_width;
      if (p->mesh) memcpy(e.group, st[0].r.group, 12);
    }
  }
  uint64_t t1_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  HRESULT stage_hr = hr;
  ExecPipeOutcome pipe_out = EXEC_PIPE_OUTCOME_FAIL;
  ExecHandle h = 0;
  int log_pso = psoLogForDev(d);
  if (out_log_pso) *out_log_pso = log_pso;
  if (hr == S_OK) {
    e.geometry_lib = st[0].lib; e.geometry_bytes = st[0].bytes;
    e.pixel_lib = st[1].lib; e.pixel_bytes = st[1].bytes;
    e.compute_lib = st[2].lib; e.compute_bytes = st[2].bytes;
    attachStageBindSlots(&e, st, p->compute);
    gridLayersStage(d, p, lz, want_rect, &vopt, NULL, 0, &e, &st_layers, W);
    wireStage(d, p, lz, want_rect, &vopt, &st[0], W);
    char why[160] = "";
    if (!(h = execPipelineEx(d->exec, &e, &pipe_out, why))) {
      // Safety net: if Metal still reports any missing user(aK/lK/hK) output, add it and retry once.
      if (!p->compute && (strstr(why, "not written by vertex shader") || strstr(why, "mismatching vertex shader output") || strstr(why, "not written by mesh shader"))) {
        uint32_t ea = 0, el = 0, eh = 0;
        for (const char *q = why; (q = strstr(q, "user(")) != NULL; q += 5) {
          char pfx = q[5];
          if (pfx != 'a' && pfx != 'l' && pfx != 'h') continue;
          const char *r = q + 6;
          unsigned idx = 0;
          if (*r >= '0' && *r <= '9') {
            while (*r >= '0' && *r <= '9') { idx = idx * 10u + (unsigned)(*r - '0'); r++; }
            if (*r == ')' && idx < 32u) {
              if (pfx == 'a') ea |= 1u << idx;
              else if (pfx == 'l') el |= 1u << idx;
              else eh |= 1u << idx;
            }
          }
        }
        if ((ea & ~vopt.extra_attr_mask) || (el & ~vopt.extra_attr_l_mask) || (eh & ~vopt.extra_attr_h_mask)) {
          uint32_t new_a = ea & ~vopt.extra_attr_mask;
          for (unsigned s = 0; s < 32; s++) if (new_a >> s & 1u) vopt.attr_width_a |= 3ull << (2u * s);
          vopt.extra_attr_mask |= ea;
          vopt.extra_attr_l_mask |= el;
          vopt.extra_attr_h_mask |= eh;
          Stage st0_retry = {0};
          D3D12_SHADER_BYTECODE vs = {lz->blob[0], lz->blob_len[0]};
          HRESULT hr_r = stage(d, p, 0, p->mesh ? SHADER_STAGE_MESH : SHADER_STAGE_VERTEX, &vs, NULL, &vopt, want_rect, 0, 0, &st0_retry, W);
          if (hr_r == S_OK) {
            stageFreeSlots(&st[0]);
            st[0] = st0_retry;
            e.geometry_lib = st[0].lib; e.geometry_bytes = st[0].bytes;
            attachStageBindSlots(&e, st, p->compute);
            gridLayersStage(d, p, lz, want_rect, &vopt, NULL, 0, &e, &st_layers, W);
            why[0] = '\0';
            h = execPipelineEx(d->exec, &e, &pipe_out, why);
          }
          fprintf(stderr, "[RETRY_ATTR] mesh=%d rect=%d extra=(0x%x,0x%x,0x%x) st_hr=0x%x h=%u why=%s\n",
                  p->mesh, want_rect, vopt.extra_attr_mask, vopt.extra_attr_l_mask, vopt.extra_attr_h_mask, (unsigned)hr_r, h, why);
        }
        // Fallback if compact-attr width/type mismatched on a non-mesh VS->PS pair: recompile both uncompacted.
        if (!h && !p->mesh && (vopt.flags & SHADER_OPT_COMPACT_ATTRS)) {
          vopt.flags &= ~SHADER_OPT_COMPACT_ATTRS;
          vopt.attr_width_a = 0;
          Stage st1_r = {0}, st0_r = {0};
          HRESULT hr1 = S_OK;
          if (lz->blob[1] && lz->blob_len[1]) {
            ShaderCompileOpts popt = {0};
            popt.flags |= SHADER_OPT_PS_RT_MASK;
            popt.ps_rt_chan_mask = psLiveRtChanMask(&e);
            if (isDualSourceBlend(&e)) popt.flags |= SHADER_OPT_DUAL_SOURCE_BLEND;
            D3D12_SHADER_BYTECODE ps = {lz->blob[1], lz->blob_len[1]};
            hr1 = stage(d, p, 1, SHADER_STAGE_PIXEL, &ps, NULL, &popt, 0, lz->um, lz->sm, &st1_r, W);
            if (hr1 == S_OK) {
              vopt.extra_attr_mask |= st1_r.r.attr_read_a;
              vopt.extra_attr_l_mask |= st1_r.r.attr_read_l;
              vopt.extra_attr_h_mask |= st1_r.r.attr_read_h;
            }
          }
          if (hr1 == S_OK) {
            D3D12_SHADER_BYTECODE vs = {lz->blob[0], lz->blob_len[0]};
            HRESULT hr0 = stage(d, p, 0, SHADER_STAGE_VERTEX, &vs, NULL, &vopt, want_rect, 0, 0, &st0_r, W);
            if (hr0 == S_OK) {
              stageFreeSlots(&st[0]); st[0] = st0_r; e.geometry_lib = st[0].lib; e.geometry_bytes = st[0].bytes;
              if (st1_r.lib) { stageFreeSlots(&st[1]); st[1] = st1_r; e.pixel_lib = st[1].lib; e.pixel_bytes = st[1].bytes; }
              attachStageBindSlots(&e, st, p->compute);
              gridLayersStage(d, p, lz, want_rect, &vopt, NULL, 0, &e, &st_layers, W);
              why[0] = '\0';
              h = execPipelineEx(d->exec, &e, &pipe_out, why);
            } else { stageFreeSlots(&st1_r); }
          }
          fprintf(stderr, "[RETRY_UNCOMPACT] rect=%d h=%u why=%s\n", want_rect, h, why);
        }
      }
      // If a graphics PSO specifies dual-source SRC1_* blending but the PS doesn't export index(1),
      // downgrade SRC1_* (15..18) to SRC_* (2..5) and retry so Metal 4 accepts the pipeline cleanly.
      int patched_src1 = 0;
      if (!h && !p->compute && strstr(why, "index(1)")) {
        for (uint32_t ti = 0; ti < e.targets && ti < 8; ti++) {
          if (!e.blend[ti][0]) continue;
          const uint32_t slots[4] = {1, 2, 4, 5};
          for (int k = 0; k < 4; k++) {
            uint8_t bf = e.blend[ti][slots[k]];
            if (bf >= 15 && bf <= 18) { e.blend[ti][slots[k]] = (uint8_t)(bf - 13); patched_src1 = 1; }
          }
        }
      }
      if (patched_src1) {
        xnAlarmLooked(XN_ALARM_REPLACED_AT_CREATION, 1);
        xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "pipeline: blend with a second colour made ordinary", 1, "%u targets", e.targets);
        why[0] = '\0';
        h = execPipelineEx(d->exec, &e, &pipe_out, why);
      }
      if (!h && (shaderEnvFlags() & SHADER_OPT_READTHROUGH)) h = rtInlineRetry(d, p, lz, want_rect, &vopt, st, &e, &pipe_out, why, W);
      if (!h) hr = gfxRefuse(d, E_INVALIDARG, W, "execPipeline: %s", why);
    }
    uint64_t t2_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (h) {
      if (work_key && (pipe_out == EXEC_PIPE_OUTCOME_COMPILED || log_pso) && want_rect == p->rect && !lz->format_variant)
        fprintf(stderr, "[PSO_HINT] %016llx stage_ms=%.1f pipe_ms=%.1f age_ms=%.1f source=%s f=%llu hinted=%d outcome=%d h=%u\n",
                (unsigned long long)work_key, (t1_ns - t0_ns) * 1e-6, (t2_ns - t1_ns) * 1e-6,
                (t0_ns - p->created_ns) * 1e-6, W, (unsigned long long)xnProf3dFrame(), lz->prewarm, pipe_out, h);
      atomic_store_explicit(&p->pipe_outcome[want_rect && !p->rect ? 1 : 0], (uint8_t)pipe_out, memory_order_relaxed);   // R86-36
      if (want_rect == p->rect) {
        atomic_store_explicit(&p->build_at_ns, t0_ns, memory_order_relaxed);
        atomic_store_explicit(&p->build_stage_us, (uint32_t)((t1_ns - t0_ns) / 1000ull), memory_order_relaxed);
        atomic_store_explicit(&p->build_pipe_us, (uint32_t)((t2_ns - t1_ns) / 1000ull), memory_order_relaxed);
      }
      // R86-3 (P4): the declared work key (set whenever hints are installed) equals this one (same PSO and rect).
      if (pipe_out == EXEC_PIPE_OUTCOME_COMPILED && want_rect == p->rect && !lz->format_variant && !lz->prewarm && !tls_live)
        autoHintNote(work_key ? work_key : lz->work_key);
      if (want_rect == p->rect && !lz->format_variant) firstPlayNote(p, lz->work_key, t2_ns, t2_ns - t0_ns);
      if (e.nbind_slots > 0u || e.ngeom_bind_slots > 0u || e.npixel_bind_slots > 0u || e.msc_abi || e.geom_msc_abi) {
        gfxNbRegisterPso(d, h, p, want_rect);
        if (e.msc_abi || e.geom_msc_abi) need_class = 1;
      }
      atomic_store_explicit(&p->stores_image, (uint8_t)((st[0].r.stores_image | st[1].r.stores_image | st[2].r.stores_image) != 0), memory_order_release);
      psoNoteProfCompile(p, t2_ns - t0_ns);
      static _Atomic uint32_t g_lz_cnt = 0;
      uint32_t lzi = atomic_fetch_add(&g_lz_cnt, 1);
      uint64_t st_ms = (t1_ns - t0_ns) / 1000000ull;
      uint64_t pi_ms = (t2_ns - t1_ns) / 1000000ull;
      if (log_pso && (lzi >= 15 || p->mesh || st_ms + pi_ms >= 2000)) {
        size_t air_kb = (st[0].bytes + st[1].bytes + st[2].bytes) / 1024;
        fprintf(stderr, "[LAZY_PSO #%u] h=%u kind=%s%s simd=%u grp=%u,%u,%u targets=%u dsv=%u st_ms=%llu pi_ms=%llu air_kb=%zu sc=%s\n",
                lzi, h, p->compute ? "CS" : p->mesh ? "MS" : "VS+PS", want_rect ? "(RECT)" : "",
                e.simd, e.group[0], e.group[1], e.group[2], e.targets, e.depth_format,
                (unsigned long long)st_ms, (unsigned long long)pi_ms, air_kb,
                p->compute ? st[2].sc_hex : st[0].sc_hex);
      }
    }
    if (p->compute) roadLater(d, h, e.guest_hash[2], lz->blob[2], lz->blob_len[2], &st[2]);
    if (p->compute) secondLater(d, h, e.guest_hash[2], lz->blob[2], lz->blob_len[2], &st[2]);
    if (out_x11) {
      out_x11->created_ns = p->created_ns;
      out_x11->compile_start_ns = t0_ns;
      out_x11->compile_end_ns = t2_ns;
      out_x11->stage_ns = (t1_ns >= t0_ns) ? (t1_ns - t0_ns) : 0ull;
      out_x11->pipe_ns = (t2_ns >= t1_ns) ? (t2_ns - t1_ns) : 0ull;
      out_x11->stage_metallib_bytes = (uint64_t)st[0].stage_metallib_bytes + (uint64_t)st[1].stage_metallib_bytes + (uint64_t)st[2].stage_metallib_bytes;
      out_x11->air_bytes = (uint64_t)st[0].bytes + (uint64_t)st[1].bytes + (uint64_t)st[2].bytes;
      out_x11->kind = p->compute ? 2u : (p->mesh ? 1u : 0u);
      out_x11->is_rect = want_rect ? 1u : 0u;
      out_x11->stage_outcome = classifyStageOutcome(st, stage_hr);
      out_x11->pipe_outcome = mapExecPipeOutcome(pipe_out, hr, h);
      out_x11->handle = h;
      out_x11->failed = (hr != S_OK || !h) ? 1u : 0u;
      const char *hex = p->compute ? st[2].sc_hex : st[0].sc_hex;
      snprintf(out_x11->sc_hex, sizeof out_x11->sc_hex, "%s", hex ? hex : "");
    }
  } else if (out_x11) {
    uint64_t t2_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    out_x11->created_ns = p->created_ns;
    out_x11->compile_start_ns = t0_ns;
    out_x11->compile_end_ns = t2_ns;
    out_x11->stage_ns = (t1_ns >= t0_ns) ? (t1_ns - t0_ns) : 0ull;
    out_x11->pipe_ns = 0ull;
    out_x11->stage_metallib_bytes = (uint64_t)st[0].stage_metallib_bytes + (uint64_t)st[1].stage_metallib_bytes + (uint64_t)st[2].stage_metallib_bytes;
    out_x11->air_bytes = (uint64_t)st[0].bytes + (uint64_t)st[1].bytes + (uint64_t)st[2].bytes;
    out_x11->kind = p->compute ? 2u : (p->mesh ? 1u : 0u);
    out_x11->is_rect = want_rect ? 1u : 0u;
    out_x11->stage_outcome = classifyStageOutcome(st, stage_hr);
    out_x11->pipe_outcome = GFX_PSO_PIPE_FAIL;
    out_x11->handle = 0;
    out_x11->failed = 1u;
    const char *hex = p->compute ? st[2].sc_hex : st[0].sc_hex;
    snprintf(out_x11->sc_hex, sizeof out_x11->sc_hex, "%s", hex ? hex : "");
  }
  // R85-2: a failed attempt (stage or pipeline) is guest-visible wall time too: count it in pso_ms (a success
  // was counted above, with its handle).
  if (!h) psoNoteProfCompile(p, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0_ns);
  e.layers_lib = NULL; e.layers_bytes = 0;   // gridLayersStage: exec has made its layered pipeline; the copy of e below outlives st_layers
  if (h) {
    // R86-68B: hand the class point (and, if a .classes load is due, the desc + stages) to the caller, which runs it
    // after psoPublishReadyAndNotify + unlock. No caller (or the test-only revert): run it here, as before R86-68B.
    PsoClassDefer local, *c = cls;
    const int inline_run = !cls || (atomic_load_explicit(&g_gfx_r8668b_legacy, memory_order_relaxed) & GFX_R8668B_LEGACY_CLASS);
    if (inline_run) { memset(&local, 0, sizeof local); c = &local; }
    c->base = h;
    c->is_compute = p->compute;
    c->pending = need_class;
    if (need_class) {
      c->e = e;
      memcpy(c->st, st, sizeof c->st);
      memset(st, 0, sizeof st);   // ownership moved: the frees below are no-ops
      c->layers = st_layers;      // the version with fixed formats draws from then on, and needs its own layered pipeline
      memset(&st_layers, 0, sizeof st_layers);
    }
    if (inline_run) psoClassRun(d, p, want_rect, c);
  }
  for (int i = 0; i < 3; i++) stageFreeSlots(&st[i]);
  stageFreeSlots(&st_layers);
  *out_h = h;
  return hr;
}

static unsigned char asciiLower(unsigned char c) {
  return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

static int containsCI(const char *hay, const char *needle) {
  if (!hay || !needle || !*needle) return 0;
  size_t nlen = strlen(needle);
  for (; *hay; hay++) {
    size_t i = 0;
    while (i < nlen && hay[i] && asciiLower((unsigned char)hay[i]) == asciiLower((unsigned char)needle[i])) i++;
    if (i == nlen) return 1;
  }
  return 0;
}

static int isTransientCompilerErr(const char *why) {
  return containsCI(why, "interrupted") ||
         containsCI(why, "xpc") ||
         containsCI(why, "compiler service") ||
         containsCI(why, "mtlcompiler") ||
         containsCI(why, "connection invalidated") ||
         containsCI(why, "connection interrupted") ||
         containsCI(why, "timed out") ||
         containsCI(why, "timeout") ||
         containsCI(why, "temporarily") ||
         containsCI(why, "service busy");
}

// Section 7.2 item 2: one bounded 50ms retry when compile fails due to a transient compiler-service
// interruption; deterministic compile errors fail immediately with zero delay.
static HRESULT buildVariantWithRetry(GfxDevice *d, GfxPso *p, int want_rect, ExecHandle *out_h, GfxPsoX11Rec *out_x11,
                                     int *out_log_pso, const char *W, PsoClassDefer *cls) {
  HRESULT hr = buildVariant(d, p, want_rect, out_h, out_x11, out_log_pso, W, cls);
  if (hr == S_OK && *out_h) return S_OK;
  if (cls) psoClassDrop(cls);   // defensive: a failed attempt never hands a class point over
  GfxRefusal rf = gfxLastRefusal(d);
  if (!isTransientCompilerErr(rf.why)) return hr;
  uint64_t first_start = out_x11 ? out_x11->compile_start_ns : 0ull;
  fprintf(stderr, "[PSO_RETRY] transient compiler error on %s PSO %p (rect=%d): %s — retrying once after 50ms\n",
          p->compute ? "CS" : (p->mesh ? "MS" : "GFX"), (void *)p, want_rect, rf.why);
  struct timespec ts = {0, 50000000L};
  nanosleep(&ts, NULL);
  *out_h = 0;
  hr = buildVariant(d, p, want_rect, out_h, out_x11, out_log_pso, W, cls);
  if (out_x11 && first_start && first_start < out_x11->compile_start_ns) out_x11->compile_start_ns = first_start;
  return hr;
}

int gfxPsoItemReadyByDeadline(const GfxPso *p, uint32_t is_rect, uint64_t deadline_ns) {
  if (is_rect & VARIANT_STIPPLE) {
    uint64_t ns = atomic_load_explicit(&p->stipple_ready_ns[is_rect & VARIANT_RECT], memory_order_acquire);
    return ns && ns <= deadline_ns;
  }
  if (!gfxPsoReady(p, is_rect)) return 0;
  uint32_t v = psoVariantIdx(p, is_rect);
  uint64_t rns = atomic_load_explicit(&p->ready_ns[v], memory_order_acquire);
  return (rns != 0ull && rns <= deadline_ns);
}

static void psoPublishReadyAndNotify(GfxDevice *d, GfxPso *p, uint32_t is_rect, int set_rect_done) {
  uint32_t v = psoVariantIdx(p, is_rect);
  uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (!now) now = 1ull;
  if (d) pthread_mutex_lock(&d->pso_wait_mu);
  atomic_store_explicit(&p->ready_ns[v], now, memory_order_release);
  if (set_rect_done) atomic_store_explicit(&p->rect_done, 1, memory_order_release);
  else               atomic_store_explicit(&p->lazy_pending, 0, memory_order_release);
  if (d) {
    pthread_cond_broadcast(&d->pso_wait_cv);
    pthread_mutex_unlock(&d->pso_wait_mu);
  }
}

// Count queue ownership, including speculative builds. Moving an existing
// job to the urgent ring or joining a pending variant takes no new pin.
void gfxPsoJobQueued(GfxDevice *d) {
  atomic_fetch_add_explicit(&d->async_pso_queued, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&d->async_pso_inflight, 1, memory_order_release);
}

void gfxPsoJobFinished(GfxDevice *d, int completed) {
  if (completed) atomic_fetch_add_explicit(&d->async_pso_completed, 1, memory_order_relaxed);
  atomic_fetch_sub_explicit(&d->async_pso_inflight, 1, memory_order_release);
}

// R85-8a: the background idle boot-CS hydration (gfx_cmdlist.c g_pw_idle_cs_q). Kept out of async_pso_inflight so
// the HUD only ever shows shaders something is waiting for. A finish without a matching queue is counted (never
// wrapped below zero) so the tests can prove the accounting leak- and underflow-free.
void gfxPsoIdleJobQueued(GfxDevice *d) {
  atomic_fetch_add_explicit(&d->idle_prewarm_inflight, 1, memory_order_release);
}

void gfxPsoIdleJobFinished(GfxDevice *d, int completed) {
  if (completed) atomic_fetch_add_explicit(&d->idle_prewarm_completed, 1, memory_order_relaxed);
  uint64_t cur = atomic_load_explicit(&d->idle_prewarm_inflight, memory_order_relaxed);
  do {
    if (!cur) { atomic_fetch_add_explicit(&d->idle_prewarm_underflow, 1, memory_order_relaxed); return; }
  } while (!atomic_compare_exchange_weak_explicit(&d->idle_prewarm_inflight, &cur, cur - 1, memory_order_release,
                                                  memory_order_relaxed));
}

void gfxPsoMarkQuiesced(GfxDevice *d, GfxPso *p, int is_rect) {
  if (!p) return;
  uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (!now) now = 1ull;
  uint32_t v = psoVariantIdx(p, (uint32_t)(is_rect ? 1u : 0u));
  if (d) pthread_mutex_lock(&d->pso_wait_mu);
  uint64_t exp = 0ull;
  (void)atomic_compare_exchange_strong_explicit(&p->ready_ns[v], &exp, now, memory_order_acq_rel, memory_order_acquire);
  if (is_rect && !p->rect) {
    atomic_store_explicit(&p->rect_done, 1, memory_order_release);
  } else {
    atomic_store_explicit(&p->lazy_pending, 0, memory_order_release);
  }
  if (d) {
    pthread_cond_broadcast(&d->pso_wait_cv);
    pthread_mutex_unlock(&d->pso_wait_mu);
  }
}

void gfxPsoNotifyReady(GfxDevice *d) {
  if (!d) return;
  pthread_mutex_lock(&d->pso_wait_mu);
  pthread_cond_broadcast(&d->pso_wait_cv);
  pthread_mutex_unlock(&d->pso_wait_mu);
}

int gfxPsoWaitAllDeferred(GfxDevice *d, GfxPsoWaitItem *items, uint32_t count,
                          uint64_t start_ns, uint32_t timeout_ms, GfxPsoWaitResult *out,
                          void *log_buf) {
  if (out) memset(out, 0, sizeof *out);
  if (!d || !count) return 1;
  for (uint32_t i = 0; i < count; i++) items[i].timed_out = 0u;
  if (!timeout_ms) timeout_ms = gfxDevicePsoWaitTimeoutMs(d);
  uint64_t timeout_ns = (uint64_t)timeout_ms * 1000000ull;
  if (!start_ns) start_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  uint64_t deadline_ns = start_ns + timeout_ns;
  // For real gameplay waits (>= 5s), reset the stall deadline whenever any waited PSO finishes
  // compiling (forward progress), up to a 10x hard cap, so cold loading-screen bursts of 100+
  // pipelines never trigger false device-removed [PSO_WAIT_TIMEOUT] while actively compiling.
  // True deadlocks (0 completions for timeout_ms) still time out in timeout_ms, and short
  // unit-test timeouts (< 5s) keep strict wall-clock semantics.
  const int progress_extend = (timeout_ms >= 5000u);
  const uint64_t hard_cap_ns = start_ns + timeout_ns * 10ull;
  uint32_t prev_ready_cnt = 0u;
  if (out) out->timeout_ms = timeout_ms;
  int counted = 0, timed_out = 0;
  uint32_t first_unready = count;
  uint64_t wait_ns = 0;
  pthread_mutex_lock(&d->pso_wait_mu);
  for (;;) {
    first_unready = count;
    int any_post_deadline = 0;
    uint32_t ready_cnt = 0u;
    for (uint32_t i = 0; i < count; i++) {
      if (gfxVariantReady(items[i].pso, items[i].is_rect)) ready_cnt++;
      if (!gfxPsoItemReadyByDeadline(items[i].pso, items[i].is_rect, deadline_ns)) {
        if (first_unready == count) first_unready = i;
        if (gfxVariantReady(items[i].pso, items[i].is_rect)) any_post_deadline = 1;
      }
    }
    if (progress_extend && ready_cnt > prev_ready_cnt && first_unready != count) {
      prev_ready_cnt = ready_cnt;
      uint64_t now_ext = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      uint64_t next_dl = now_ext + timeout_ns;
      if (next_dl > hard_cap_ns) next_dl = hard_cap_ns;
      if (next_dl > deadline_ns) {
        deadline_ns = next_dl;
        continue;
      }
    }
    if (first_unready == count) {
      if (counted) {
        uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        wait_ns = (now_ns >= start_ns) ? (now_ns - start_ns) : 0ull;
      }
      break;
    }
    uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!counted) {
      atomic_fetch_add_explicit(&d->pso_waiters, 1, memory_order_acq_rel);
      counted = 1;
      // MC2-CUTOVER (D-LEAD): name the wait in the mc2 trace, so a frame gap from a cold pipeline build reads as a
      // PSO wait, not a coherence hang. Not under pso_wait_mu (a lossless emit may wait for the drain): re-check after.
      if (xnrecOn()) {
        pthread_mutex_unlock(&d->pso_wait_mu);
        xnrecU64x2(XNREC_PSO_WAIT, XNREC_PSOW_BEGIN, count);
        pthread_mutex_lock(&d->pso_wait_mu);
        continue;
      }
    }
    if (any_post_deadline || now_ns >= deadline_ns) {
      timed_out = 1;
      wait_ns = (now_ns >= start_ns) ? (now_ns - start_ns) : 0ull;
      // Classify every item strictly against the original deadline under pso_wait_mu so post-deadline
      // completions can neither pass the gate nor vanish from timed_out_ops.
      for (uint32_t i = 0; i < count; i++) {
        items[i].timed_out = gfxPsoItemReadyByDeadline(items[i].pso, items[i].is_rect, deadline_ns) ? 0u : 1u;
      }
      break;
    }
    uint64_t rem_ns = deadline_ns - now_ns;
    // Zero synchronous stderr I/O inside the bounded wait loop so refusal stays tightly bounded.
    struct timespec rel = { (time_t)(rem_ns / 1000000000ull), (long)(rem_ns % 1000000000ull) };
    XN_WT_SCOPE(XN_WT_PSO, count, NULL);
    (void)pthread_cond_timedwait_relative_np(&d->pso_wait_cv, &d->pso_wait_mu, &rel);
  }
  const int last = counted && atomic_fetch_sub_explicit(&d->pso_waiters, 1, memory_order_seq_cst) == 1u;
  pthread_mutex_unlock(&d->pso_wait_mu);
  // What psoClassRun parked meanwhile is loaded by a utility worker, never here: this thread is the game's submission.
  if (last && atomic_load_explicit(&g_cls_defer_pending, memory_order_seq_cst)) gfxBgPsoClassWake(d);
  if (counted && xnrecOn()) xnrecU64x2(XNREC_PSO_WAIT, timed_out ? XNREC_PSOW_TIMEOUT : XNREC_PSOW_READY, wait_ns);

  if (counted) {
    atomic_fetch_add_explicit(&d->pso_wait_count, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&d->pso_wait_total_ns, wait_ns, memory_order_relaxed);
    xnProfAddPsoGate(wait_ns);   // W22-D (B0): per-frame gate wait (frames.tsv pso_gate_ms)
    atomicMaxU64(&d->pso_wait_max_ns, wait_ns);
    if (timed_out) {
      atomic_fetch_add_explicit(&d->pso_wait_timeouts, 1, memory_order_acq_rel);
      const GfxPsoWaitItem *it = (first_unready < count) ? &items[first_unready] : &items[0];
      uint32_t report_rect = ((it->is_rect & VARIANT_RECT) || it->pso->rect) ? 1u : 0u;
      if (log_buf) {
        GfxPsoDeferredLog ent = {
          .tag = GFX_PSO_LOG_TAG_TIMEOUT,
          .pso_kind = (uint8_t)(it->pso->compute ? 2u : (it->pso->mesh ? 1u : 0u)),
          .is_rect = (uint8_t)report_rect,
          .aux = timeout_ms,
          .aux2 = count,
          .ns0 = wait_ns,
          .pso = (const void *)it->pso,
        };
        psoLogBufPush((GfxPsoLogBuf *)log_buf, &ent);
      } else {
        const char *kname = it->pso->compute ? "CS" : (it->pso->mesh ? "MS" : "GFX");
        fprintf(stderr, "[PSO_WAIT_TIMEOUT] waited %llums (limit=%ums) on %s PSO %p (rect=%u nwait=%u) — refusing submitting queue batch\n",
                (unsigned long long)(wait_ns / 1000000ull), timeout_ms, kname,
                (void *)it->pso, report_rect, count);
      }
      if (out) {
        out->timed_out = 1;
        out->first_unready = first_unready;
        out->wait_ns = wait_ns;
        out->timed_out_pso = (const void *)it->pso;
        out->timed_out_compute = it->pso->compute;
        out->timed_out_mesh = it->pso->mesh;
        out->timed_out_is_rect = report_rect;
      }
      if (wait_ns) {
        for (uint32_t i = 0; i < count; i++) {
          if (items[i].timed_out) psoNoteGateWaitDeferred(d, items[i].pso, items[i].is_rect, wait_ns, log_buf);
        }
      }
    } else {
      if (out) out->wait_ns = wait_ns;
      if (wait_ns) {
        for (uint32_t i = 0; i < count; i++) psoNoteGateWaitDeferred(d, items[i].pso, items[i].is_rect, wait_ns, log_buf);
      }
    }
  }
  return timed_out ? 0 : 1;
}

int gfxPsoWaitAll(GfxDevice *d, GfxPsoWaitItem *items, uint32_t count,
                  uint64_t start_ns, uint32_t timeout_ms, GfxPsoWaitResult *out) {
  return gfxPsoWaitAllDeferred(d, items, count, start_ns, timeout_ms, out, NULL);
}

// R86-14: a hinted PSO whose hint file names its LEGACY companion (lz->prewarm_legacy) gets that fallback compiled on a
// pipeline worker once its base pipeline exists, whoever built the base. Before, only gfxPsoTryPrewarm's own success
// did it: a base the demand path built first (gfxPsoEnsure), or one the prewarm found already built, silently dropped
// the companion, and the first native-bind miss compiled the legacy MSL synchronously on the exec thread (seconds).
// gfxQueueLiveVariant dedups while queued; nbFallbackCb returns an already-installed fallback at once.
static void psoQueueLegacyPrewarm(GfxDevice *d, GfxPso *p) {
  if (!d || !p || !p->lazy || (!p->lazy->prewarm_legacy && !(p->compute && gfxRtOwnFallback(p->lazy->desc.guest_hash[2]))) || p->dropped || !p->h || !gfxNativeBindEnabled()) return;
  (void)gfxQueueLiveVariant(d, p, VARIANT_LEGACY | (p->rect ? VARIANT_RECT : 0u));
}

HRESULT gfxPsoEnsure(GfxDevice *d, GfxPso *p, const char *W) {
  if (!atomic_load_explicit(&p->lazy_pending, memory_order_acquire)) return p->h ? S_OK : E_FAIL;
  GfxPsoLazy *lz = p->lazy;
  if (!lz) return p->h ? S_OK : E_FAIL;
  pthread_mutex_lock(&lz->mu);
  if (!atomic_load_explicit(&p->lazy_pending, memory_order_acquire)) {
    HRESULT r = p->h ? S_OK : E_FAIL;
    pthread_mutex_unlock(&lz->mu);
    return r;
  }
  ExecHandle h = 0;
  GfxPsoX11Rec x11;
  int log_pso = 0;
  PsoClassDefer cls;
  HRESULT hr = buildVariantWithRetry(d, p, p->rect, &h, &x11, &log_pso, W, &cls);
  p->h = h;
  if (hr != S_OK) {
    GfxRefusal rf = gfxLastRefusal(d);
    fprintf(stderr, "[PSO_FAILED] %s blob=%zu/%zu/%zu hr=%08x %s\n", p->compute ? "CS" : p->mesh ? "MS" : "VS", lz->blob_len[0], lz->blob_len[1], lz->blob_len[2], (unsigned)hr, rf.why);
    xnAuditPsoFailed(lz->desc.guest_hash, p->compute ? XN_AUDIT_ST_CS : p->mesh ? XN_AUDIT_ST_MS : XN_AUDIT_ST_GFX,
                     0u, (uint32_t)hr, rf.why);   // R86-45
  }
  // Free shader blobs once no additional variant can be requested (unless native-bind retains them for
  // on-demand legacy fallback & async fact specialization; psoDestroy frees them on release).
  if (!gfxNativeBindEnabled() && p->compute) {
    for (int i = 0; i < 3; i++) { gfxBlobRelease(lz->blob[i]); lz->blob[i] = NULL; lz->blob_len[i] = 0; }
  }
  lz->failed = (hr != S_OK);
  psoRecordX11(d, p, &x11);
  psoPublishReadyAndNotify(d, p, p->rect ? 1u : 0u, 0);
  pthread_mutex_unlock(&lz->mu);
  psoClassRun(d, p, p->rect, &cls);   // R86-68B: after the waiters are released and lz->mu is free
  psoLogX11(&x11, log_pso);
  if (hr == S_OK) liveNote(p);
  if (hr == S_OK) psoQueueLegacyPrewarm(d, p);   // R86-14: demand built the base first
  return hr;
}

HRESULT gfxPsoTryPrewarm(GfxDevice *d, GfxPso *p) {
  if (p->dropped) return S_OK;
  if (!atomic_load_explicit(&p->lazy_pending, memory_order_acquire)) {
    psoQueueLegacyPrewarm(d, p);   // R86-14: the base was already built (by demand): still warm its legacy companion
    return S_OK;
  }
  GfxPsoLazy *lz = p->lazy;
  if (!lz) return S_OK;
  if (pthread_mutex_trylock(&lz->mu) != 0) return S_OK; // demand thread owns it; never block demand
  if (p->dropped || !atomic_load_explicit(&p->lazy_pending, memory_order_acquire)) {
    pthread_mutex_unlock(&lz->mu);
    psoQueueLegacyPrewarm(d, p);   // R86-14: as above (demand finished between the two checks)
    return S_OK;
  }
  ExecHandle h = 0;
  GfxPsoX11Rec x11;
  int log_pso = 0;
  PsoClassDefer cls;
  HRESULT hr = buildVariantWithRetry(d, p, p->rect, &h, &x11, &log_pso, "Prewarm", &cls);
  // Speculation cannot make a transient failure permanent. Leave the blobs
  // and lazy state intact for the demand worker (possibly waiting on lz->mu).
  if (hr != S_OK || !h) {
    pthread_mutex_unlock(&lz->mu);
    psoClassDrop(&cls);
    return E_FAIL;
  }
  p->h = h;
  if (!gfxNativeBindEnabled() && p->compute) {
    for (int i = 0; i < 3; i++) { gfxBlobRelease(lz->blob[i]); lz->blob[i] = NULL; lz->blob_len[i] = 0; }
  }
  lz->failed = (hr != S_OK);
  psoRecordX11(d, p, &x11);
  psoPublishReadyAndNotify(d, p, p->rect ? 1u : 0u, 0);
  pthread_mutex_unlock(&lz->mu);
  psoClassRun(d, p, p->rect, &cls);   // R86-68B: after the waiters are released and lz->mu is free
  liveNote(p);
  psoLogX11(&x11, log_pso);
  // The normal pipeline is published. The version without native binding goes to the worker of its own: built here, it
  // would hold this one, which the draws need.
  psoQueueLegacyPrewarm(d, p);
  return hr;
}

ExecHandle gfxPsoHandle(GfxDevice *d, GfxPso *p, int want_rect, const char *W) {
  if (p->dropped) return 0;
  if (!want_rect || p->compute || p->mesh || p->rect) {
    if (atomic_load_explicit(&p->lazy_pending, memory_order_acquire)) {
      if (gfxPsoEnsure(d, p, W) != S_OK) return 0;
    }
    return p->h;
  }
  // H2: rect variant must never silently fall back to base triangle p->h on compile failure so
  // ready-at-record and pending-at-record paths fail consistently via K3.
  if (atomic_load_explicit(&p->rect_done, memory_order_acquire)) return p->h_rect;
  GfxPsoLazy *lz = p->lazy;
  if (!lz) return p->h; // non-lazy PSO has no retained blobs for an on-demand rect variant
  rectVsNote(rectVsHash(lz));   // the game draws this vertex shader as a rectangle list: its other pipelines get the form ahead
  pthread_mutex_lock(&lz->mu);
  if (atomic_load_explicit(&p->rect_done, memory_order_acquire)) {
    ExecHandle r = p->h_rect;
    pthread_mutex_unlock(&lz->mu);
    return r;
  }
  GfxPsoX11Rec x11;
  int have_x11 = 0, log_pso = 0;
  PsoClassDefer cls = {0};
  if (lz->blob[0] && lz->blob_len[0]) {
    ExecHandle hr_h = 0;
    HRESULT hr = buildVariantWithRetry(d, p, 1, &hr_h, &x11, &log_pso, W, &cls);
    have_x11 = 1;
    p->h_rect = hr_h;
    if (hr != S_OK || !hr_h) {
      GfxRefusal rf = gfxLastRefusal(d);
      fprintf(stderr, "[PSO_FAILED] RECT blob=%zu/%zu hr=%08x %s\n",
              lz->blob_len[0], lz->blob_len[1], (unsigned)hr, rf.why);
      xnAuditPsoFailed(lz->desc.guest_hash, p->mesh ? XN_AUDIT_ST_MS : XN_AUDIT_ST_GFX, 1u, (uint32_t)hr, rf.why);   // R86-45
    }
  }
  if (have_x11) psoRecordX11(d, p, &x11);
  ExecHandle r = p->h_rect;
  psoPublishReadyAndNotify(d, p, 1u, 1);
  pthread_mutex_unlock(&lz->mu);
  psoClassRun(d, p, 1, &cls);   // R86-68B: after the waiters are released and lz->mu is free
  if (have_x11) psoLogX11(&x11, log_pso);
  return r;
}

// The rectangle form made ahead by a background thread (the idle worker after it made the pipeline itself, or an idle
// item of its own after a draw first used the triangle form): the same build as the rectangle path of gfxPsoHandle
// above, with the two rules of every build made ahead: it never blocks a draw (trylock, as gfxPsoTryPrewarm), and a
// failure leaves nothing behind (no rect_done, no [PSO_FAILED], no alarm): the first real rectangle draw builds it
// again and reports as it always did. Only for pipelines gfxPsoRectLikely names.
int gfxPsoTryPrewarmRect(GfxDevice *d, GfxPso *p) {
  if (!d || !gfxPsoRectLikely(p)) return 0;
  GfxPsoLazy *lz = p->lazy;
  if (!lz->blob[0] || !lz->blob_len[0]) return 0;
  if (pthread_mutex_trylock(&lz->mu) != 0) return 0;   // a draw's build owns it; never block it
  if (p->dropped || atomic_load_explicit(&p->rect_done, memory_order_acquire)) {
    pthread_mutex_unlock(&lz->mu);
    return 0;
  }
  GfxPsoX11Rec x11;
  int log_pso = 0;
  PsoClassDefer cls = {0};
  ExecHandle h = 0;
  HRESULT hr = buildVariantWithRetry(d, p, 1, &h, &x11, &log_pso, "Prewarm", &cls);
  if (hr != S_OK || !h) {
    pthread_mutex_unlock(&lz->mu);
    psoClassDrop(&cls);
    atomic_fetch_add_explicit(&g_rect_also_failed, 1, memory_order_relaxed);
    return -1;
  }
  p->h_rect = h;
  psoRecordX11(d, p, &x11);
  psoPublishReadyAndNotify(d, p, 1u, 1);
  pthread_mutex_unlock(&lz->mu);
  psoClassRun(d, p, 1, &cls);
  psoLogX11(&x11, log_pso);
  atomic_fetch_add_explicit(&g_rect_also_built, 1, memory_order_relaxed);
  return 1;
}

typedef struct {
  void *rs; D3D12_SHADER_BYTECODE vs, ps, ds, hs, gs, cs, as, ms;
  D3D12_STREAM_OUTPUT_DESC so; D3D12_BLEND_DESC blend; UINT mask; D3D12_RASTERIZER_DESC rast;
  D3D12_DEPTH_STENCIL_DESC depth; BOOL bounds; D3D12_INPUT_LAYOUT_DESC in; UINT cut, topo; D3D12_RT_FORMAT_ARRAY rt; UINT dsv;
  DXGI_SAMPLE_DESC sd; UINT node; D3D12_CACHED_PIPELINE_STATE cached; UINT flags;
  float bias;
} Full;

// ---- D3D12 -> ExecPipelineDesc encodings (Metal raw values; REPORT.md assumption list) ----
static int blendFactor(UINT f, int alpha, uint8_t *o) {
  static const uint8_t t[22] = {0, 0, 1, 2, 3, 4, 5, 8, 9, 6, 7, 10, 0, 0, 11, 12, 15, 16, 17, 18, 13, 14};
  if (f < 1 || f > 21 || f == 12 || f == 13) return 0;
  if (alpha && (f == 3 || f == 4 || f == 9 || f == 10 || f == 16 || f == 17)) return 0;
  *o = t[f];
  return 1;
}
static int stencilOp(UINT op, uint8_t *o) {
  static const uint8_t t[9] = {0, 0, 1, 2, 3, 4, 5, 6, 7};
  if (op < 1 || op > 8) return 0;
  *o = t[op];
  return 1;
}
static int face(const D3D12_DEPTH_STENCILOP_DESC *f, uint8_t o[4]) {
  if (f->StencilFunc < 1 || f->StencilFunc > 8) return 0;
  o[3] = (uint8_t)(f->StencilFunc - 1);
  return stencilOp(f->StencilFailOp, &o[0]) && stencilOp(f->StencilDepthFailOp, &o[1]) && stencilOp(f->StencilPassOp, &o[2]);
}
static uint32_t writeMask(uint32_t m) { return (m & 1) << 3 | (m & 2) << 1 | (m & 4) >> 1 | (m & 8) >> 3; }   // RGBA bit order

static void targetMasks(uint32_t format, uint32_t i, uint32_t *um, uint32_t *sm) {
  // DXGI integer formats, for shaderCompile's attachment masks.
  static const uint8_t ui[] = {3, 7, 12, 17, 25, 30, 36, 42, 50, 57, 62}, si[] = {4, 8, 14, 18, 32, 38, 43, 52, 59, 64};
  if (memchr(ui, (int)format, sizeof ui)) *um |= 1u << i;
  if (memchr(si, (int)format, sizeof si)) *sm |= 1u << i;
}

// A format override is a real lazy PSO. Give it independent shader storage,
// gate, native-bind and rectangle/stipple state: queued work may outlive the
// original PSO. Never copy mutable compiler state or block on its compile.
static GfxPso *newTargetVariant(GfxPso *base, const uint32_t formats[8]) {
  GfxPsoLazy *src = base->lazy;
  ExecPipelineDesc desc = src->desc;
  uint32_t um = 0, sm = 0;
  for (uint32_t i = 0; i < base->nrt; ++i) {
    if (!formats[i]) continue;
    TexFormat tf;
    char why[96];
    if (texFormat(formats[i], &tf, why) != TEX_OK || tf.depth || tf.compressed) return NULL;
    desc.format[i] = texMetalBacking(tf.metal, 1);
    targetMasks(formats[i], i, &um, &sm);
    if ((um | sm) & (1u << i)) memset(desc.blend[i], 0, sizeof desc.blend[i]);
  }
  GfxPso *v = calloc(1, sizeof *v);
  GfxPsoLazy *lz = calloc(1, sizeof *lz);
  if (!v || !lz) { free(v); free(lz); return NULL; }
  // R86-2A: share the base's interned stages (a reference each) instead of copying them.
  for (int i = 0; i < 2; ++i) if (src->blob_len[i] && src->blob[i]) {
    lz->blob[i] = gfxBlobRetain(src->blob[i]);
    lz->blob_len[i] = src->blob_len[i];
  }
  pthread_mutex_init(&lz->mu, NULL);
  gfxBlobPsoLive(1);
  lz->desc = desc; lz->um = um; lz->sm = sm;
  lz->has_vfetch_map = src->has_vfetch_map;
  memcpy(lz->vfetch_slot, src->vfetch_slot, sizeof lz->vfetch_slot);
  memcpy(lz->vfetch_instanced, src->vfetch_instanced, sizeof lz->vfetch_instanced);
  memcpy(lz->vfetch_step, src->vfetch_step, sizeof lz->vfetch_step);
  lz->format_variant = 1;
  v->lazy = lz;
  v->rs = base->rs; v->mesh = base->mesh; v->rect = base->rect; v->wide = base->wide;
  v->topo = base->topo; v->nrt = base->nrt; v->samples = base->samples;
  v->dsv = base->dsv; v->depth_enable = base->depth_enable; v->depth_write = base->depth_write;
  v->stencil_enable = base->stencil_enable; v->stencil_write = base->stencil_write;
  v->depth_bounds_enable = base->depth_bounds_enable; v->rast = base->rast; v->bias = base->bias;
  v->nel = base->nel;
  memcpy(v->el, base->el, sizeof v->el);
  memcpy(v->map, base->map, sizeof v->map);
  memcpy(v->rtv, formats, sizeof v->rtv);
  v->created_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  // Propagate live-budget eligibility for depth-tested scene format variants so cold
  // format overrides (e.g. OIT/decal targets) use the bounded live budget instead of
  // multi-second hard stalls, while still keeping 0-DSV/depth-disabled init passes strict.
  if (base->live_raster && base->dsv && base->depth_enable) {
    v->live_raster = 1;
    v->live_raster_uav = base->live_raster_uav;
    atomic_init(&v->stores_image, base->live_raster_uav ? 1 : 0);
  } else {
    atomic_init(&v->stores_image, 1);
  }
  atomic_init(&v->lazy_pending, 1);
  // Require the first draw to pass the normal submission gate under legacy
  // --async-pso without live budget. A one-shot camera pass cannot be skipped.
  gfxLifeAdd(&v->rs->o);
  gfxObjInit(&v->o, base->o.dev, K_PSO, &pvt, psoDestroy);
  return v;
}

GfxPso *gfxPsoForTargets(GfxPso *base, const uint32_t formats[8]) {
  if (!base->lazy || base->compute || base->dropped) return NULL;
  if (!memcmp(base->rtv, formats, sizeof base->rtv)) return base;
  for (unsigned i = 0; i < 8; ++i)
    if (!!base->rtv[i] != !!formats[i]) return NULL;
  GfxPso *fresh = NULL;
  GfxDevice *d = base->o.dev;
  for (;;) {
    gfxLock(d);
    for (GfxPso *v = base->lazy->formats; v; v = v->lazy->next_format) {
      if (!memcmp(v->rtv, formats, sizeof v->rtv)) {
        gfxUnlock(d);
        if (fresh) gfxRelease(fresh);
        return v;
      }
    }
    if (fresh) {
      fresh->lazy->next_format = base->lazy->formats;
      base->lazy->formats = fresh;
      gfxUnlock(d);
      return fresh;
    }
    gfxUnlock(d);
    fresh = newTargetVariant(base, formats);
    if (!fresh) return NULL;
  }
}

static HRESULT build(GfxDevice *d, const Full *f, REFIID id, void **out, const char *W) {
  GfxRootSig *rs = gfxAs(f->rs, K_ROOTSIG);
  if (!out) return S_FALSE;
  *out = NULL;
  if (!rs) return gfxRefuse(d, f->rs ? E_INVALIDARG : E_NOTIMPL, W, f->rs ? "bad root signature" : "root signature embedded in shader");
  if (f->node > 1) return gfxRefuse(d, E_INVALIDARG, W, "node mask");
  if (f->flags) return gfxRefuse(d, E_NOTIMPL, W, "flags %x", f->flags);
  if (f->cached.CachedBlobSizeInBytes) return gfxRefuse(d, E_NOTIMPL, W, "cached PSO blob");
  if (f->hs.BytecodeLength || f->ds.BytecodeLength) return gfxRefuse(d, E_NOTIMPL, W, "tessellation");
  if (f->gs.BytecodeLength) return gfxRefuse(d, E_NOTIMPL, W, "geometry shader");
  if (f->as.BytecodeLength) {
    if (!d->cfg.lazy_pso) return gfxRefuse(d, E_NOTIMPL, W, "amplification shader");
    // Under lazy_pso, accept AS+MS PSOs as a dropped placeholder (never compile MS without AS).
    GfxPso *dp = calloc(1, sizeof *dp);
    if (!dp) return E_OUTOFMEMORY;
    uint64_t rnow = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!rnow) rnow = 1ull;
    dp->created_ns = rnow;
    atomic_store_explicit(&dp->ready_ns[0], rnow, memory_order_release);
    atomic_store_explicit(&dp->ready_ns[1], rnow, memory_order_release);
    dp->rs = rs; dp->mesh = 1; dp->dropped = 1;
    gfxLifeAdd(&rs->o);
    gfxObjInit(&dp->o, d, K_PSO, &pvt, psoDestroy);
    return gfxObjOut(&dp->o, id, out);
  }
  if (f->so.NumEntries) return gfxRefuse(d, E_NOTIMPL, W, "stream output");
  if (f->bounds && !d->cfg.lazy_pso) return gfxRefuse(d, E_NOTIMPL, W, "depth bounds test");
  int compute = f->cs.BytecodeLength != 0, mesh = f->ms.BytecodeLength != 0;
  if (compute + mesh + (f->vs.BytecodeLength != 0) != 1 || (compute && f->ps.BytecodeLength)) return gfxRefuse(d, E_INVALIDARG, W, "need exactly one of VS, MS, CS");
  GfxPso *p = calloc(1, sizeof *p);
  if (!p) return E_OUTOFMEMORY;
  p->created_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  uint64_t eager_t0_ns = p->created_ns;
  uint64_t eager_t1_ns = 0;
  ExecPipelineDesc e; memset(&e, 0, sizeof e);
  Stage st[3] = {0};
  GfxPsoX11Rec eager_x11; memset(&eager_x11, 0, sizeof eager_x11);
  int have_eager_x11 = 0, eager_stage_attempted = 0;
  HRESULT hr = S_OK;
  p->rs = rs; p->compute = compute; p->mesh = mesh; p->rast = f->rast; p->bias = f->rast.DepthBias ? (float)f->rast.DepthBias : f->bias; p->topo = f->topo; p->samples = f->sd.Count; p->dsv = f->dsv;
  atomic_init(&p->stores_image, 1); // conservative until compiled reflection proves stores_image == 0
  uint32_t um = 0, sm = 0;
#define FAIL(code, ...) do { hr = gfxRefuse(d, code, W, __VA_ARGS__); goto done; } while (0)
  if (compute) {
    if (d->cfg.lazy_pso) {
      if ((hr = stageLazy(d, p, 2, SHADER_STAGE_COMPUTE, &f->cs, W)) != S_OK) goto done;
    } else {
      eager_stage_attempted = 1;
      if ((hr = stage(d, p, 2, SHADER_STAGE_COMPUTE, &f->cs, NULL, NULL, 0, 0, 0, &st[2], W)) != S_OK) goto done;
      e.simd = st[2].r.simd_width; memcpy(e.group, st[2].r.group, 12); memcpy(e.guest_group, st[2].r.guest_group, 12); e.wave_split = st[2].r.wave64_cross_half >> 8;
    }
  } else {
    if (f->sd.Count == 0 || f->sd.Quality) FAIL(E_INVALIDARG, "sample desc %u/%u", f->sd.Count, f->sd.Quality);
    if (f->mask != 0xffffffffu) FAIL(E_NOTIMPL, "sample mask %x", f->mask);
    if (f->rast.FillMode != 3) FAIL(E_NOTIMPL, "fill mode %u", f->rast.FillMode);
    if (f->rast.CullMode < 1 || f->rast.CullMode > 3) FAIL(E_INVALIDARG, "cull mode %u", f->rast.CullMode);
    if (f->rast.ConservativeRaster && !d->cfg.lazy_pso) FAIL(E_NOTIMPL, "conservative rasterization");
    xnAlarmLooked(XN_ALARM_REPLACED_AT_CREATION, 1);
    if (f->topo == 19) xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "pipeline: made for quad lists", 1, "%s shader, %u targets", mesh ? "mesh" : "vertex", f->rt.NumRenderTargets);
    if (f->rast.ForcedSampleCount) FAIL(E_NOTIMPL, "forced sample count");
    if (f->rast.AntialiasedLineEnable) FAIL(E_NOTIMPL, "antialiased lines");
    if (f->blend.AlphaToCoverageEnable) FAIL(E_NOTIMPL, "alpha to coverage");
    if ((f->topo < 1 || f->topo > 4) && f->topo != 17 && f->topo != 19) FAIL(E_INVALIDARG, "topology type %u", f->topo);
    if (f->topo == 4) FAIL(E_NOTIMPL, "patch topology");
    if (f->topo == 17 || f->topo == 19) { p->topo = 3; if (f->topo == 17) p->rect = 1; } // Console rect/quad list maps to triangle rasterizer
    if (f->rast.ConservativeRaster && (mesh || p->topo == 3) && !p->rect) {
      // Unset: only what picks light tiles and fog cells (no colour, no depth target) and the distant car lights. Left out on purpose: whatever would come out
      // fatter in the main picture (overhead cables, ropes, skinned objects), shadow depth and the trail maps.
      // 1: every pipeline that asks for it. 0: none.
      // In the match mode (xn_match.h) the car lights stay as they are, a little thinner: WinMac widens nothing there.
      const char *cr = getenv("XNATIVE_CONSERVATIVE");
      const int car_lights = !mesh && !xnMatchWinMac() && f->vs.pShaderBytecode && gfxHash(f->vs.pShaderBytecode, f->vs.BytecodeLength) == 0xedb2e0267d20f90dull;
      p->wide = cr && *cr ? strcmp(cr, "0") != 0 : !mesh && ((!f->rt.NumRenderTargets && !f->dsv) || car_lights);
    }
    if (f->rt.NumRenderTargets > 8) FAIL(E_INVALIDARG, "%u render targets", f->rt.NumRenderTargets);
    if (f->cut > 2) FAIL(E_INVALIDARG, "strip cut %u", f->cut);
    e.targets = p->nrt = f->rt.NumRenderTargets; e.samples = f->sd.Count; e.strip_cut = f->cut; e.mesh = (uint32_t)mesh;
    for (uint32_t i = 0; i < p->nrt; i++) {
      const D3D12_RENDER_TARGET_BLEND_DESC *b = &f->blend.RenderTarget[f->blend.IndependentBlendEnable ? i : 0];
      TexFormat tf; char why[96] = "";
      if (!(p->rtv[i] = f->rt.RTFormats[i])) continue;
      TexErr te = texFormat(p->rtv[i], &tf, why);
      if (te != TEX_OK || tf.depth) FAIL(te == TEX_OK ? E_INVALIDARG : E_NOTIMPL, "RTV format %u: %s", p->rtv[i], why);
      e.format[i] = texMetalBacking(tf.metal, 1);
      targetMasks(p->rtv[i], i, &um, &sm);
      if (b->LogicOpEnable) FAIL(E_NOTIMPL, "logic op");
      e.write_mask[i] = writeMask(b->RenderTargetWriteMask & 15);
      if (!b->BlendEnable) continue;
      if (d->cfg.lazy_pso && ((um | sm) & (1u << i))) continue; // Metal forbids blending on integer RTVs
      uint8_t *o = e.blend[i];   // {enable, srcRGB, dstRGB, opRGB, srcA, dstA, opA, 0}
      o[0] = 1;
      if (b->BlendOp < 1 || b->BlendOp > 5 || b->BlendOpAlpha < 1 || b->BlendOpAlpha > 5 || !blendFactor(b->SrcBlend, 0, &o[1]) || !blendFactor(b->DestBlend, 0, &o[2]) ||
          !blendFactor(b->SrcBlendAlpha, 1, &o[4]) || !blendFactor(b->DestBlendAlpha, 1, &o[5])) FAIL(E_INVALIDARG, "blend state of target %u", i);
      o[3] = (uint8_t)(b->BlendOp - 1); o[6] = (uint8_t)(b->BlendOpAlpha - 1);
    }
    int has_stencil = 0;
    if (f->dsv) {
      TexFormat tf; char why[96] = "";
      if (texFormat(f->dsv, &tf, why) != TEX_OK || !tf.depth) FAIL(E_NOTIMPL, "DSV format %u: %s", f->dsv, why);
      e.depth_format = tf.metal;
      has_stencil = tf.stencil != 0;
    }
    // depth[8] = {enable, write, compare, stencil enable, read mask, write mask, 0, 0}; stencil_*[4] = {fail, depth fail, pass, compare}
    if (f->depth.DepthEnable) {
      if (f->depth.DepthFunc < 1 || f->depth.DepthFunc > 8 || f->depth.DepthWriteMask > 1) FAIL(E_INVALIDARG, "depth state");
      e.depth[0] = 1; e.depth[1] = (uint8_t)f->depth.DepthWriteMask; e.depth[2] = (uint8_t)(f->depth.DepthFunc - 1);
    } else e.depth[2] = 7;
    // R86-91A (Wave W5-A): In D3D12 / console Scarlett, StencilEnable=TRUE without a stencil plane
    // (D32_FLOAT, D16_UNORM, or DXGI_FORMAT_UNKNOWN) is valid and stencil test/write is a no-op.
    const int stencil_on = f->depth.StencilEnable && has_stencil;
    if (stencil_on) {
      e.depth[3] = 1; e.depth[4] = f->depth.StencilReadMask; e.depth[5] = f->depth.StencilWriteMask;
      if (!face(&f->depth.FrontFace, e.stencil_front) || !face(&f->depth.BackFace, e.stencil_back)) FAIL(E_INVALIDARG, "stencil state");
    }
    p->depth_enable = f->depth.DepthEnable != 0; p->depth_write = p->depth_enable && f->depth.DepthWriteMask;
    p->stencil_enable = stencil_on; p->stencil_write = stencil_on && f->depth.StencilWriteMask;
    p->depth_bounds_enable = f->bounds != 0;
    if (f->in.NumElements > GFX_MAX_ELEMENTS || (f->in.NumElements && !f->in.pInputElementDescs) || (mesh && f->in.NumElements)) FAIL(E_INVALIDARG, "input layout");
    uint32_t next[GFX_MAX_VB] = {0};
    for (UINT i = 0; i < f->in.NumElements; i++) {
      const D3D12_INPUT_ELEMENT_DESC *q = &f->in.pInputElementDescs[i];
      uint32_t w[4], size = 0;
      if (q->InputSlot >= GFX_MAX_VB || q->InputSlotClass > 1) FAIL(E_INVALIDARG, "input element %u", i);
      if (!gfxBufferWords(w, 0, 0, 0, q->Format, 0, 0x1688)) FAIL(E_NOTIMPL, "input element format %u", q->Format);
      TexFormat tf; char why[96];
      if (texFormat(q->Format, &tf, why) == TEX_OK) size = tf.bytes;
      else if (q->Format >= 6 && q->Format <= 8) size = 12;   // three-component formats exist for buffers only
      else FAIL(E_NOTIMPL, "input element format %u has no known size", q->Format);
      uint32_t off = q->AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT ? (next[q->InputSlot] + (size < 4 ? size : 4) - 1) / (size < 4 ? size : 4) * (size < 4 ? size : 4) : q->AlignedByteOffset;
      if (off > 2048) FAIL(E_INVALIDARG, "input element %u offset %u", i, off);
      next[q->InputSlot] = off + size;
      p->el[p->nel++] = (GfxElement){q->Format, q->InputSlot, off};
    }
    if (d->cfg.lazy_pso) {
      // A disabled depth test can mean one-shot lighting initialization, even
      // with a DSV bound. Only allow stencil alone when there is no color.
      // Depth-tested scene PS draws (dsv && depth_enable && PS) are eligible even when dw=0 and
      // RenderTargetWriteMask==0 (e.g. OIT/feedback/decal UAV passes); rasterOnly still vets ops.
      p->live_raster = d->live_pso_budget && (p->depth_write || p->stencil_write ||
                       (f->ps.BytecodeLength && (psLiveRtChanMask(&e) || (p->dsv && p->depth_enable))));
      p->async_eligible = d->cfg.async_pso && !d->sync_pso && p->dsv &&
                          (p->depth_enable || (!p->nrt && p->stencil_write)) &&
                          (p->depth_write || p->stencil_write ||
                           (f->ps.BytecodeLength && psLiveRtChanMask(&e)));
      if ((hr = stageLazy(d, p, 0, mesh ? SHADER_STAGE_MESH : SHADER_STAGE_VERTEX, mesh ? &f->ms : &f->vs, W)) != S_OK) goto done;
      if (f->ps.BytecodeLength && (hr = stageLazy(d, p, 1, SHADER_STAGE_PIXEL, &f->ps, W)) != S_OK) goto done;
    } else {
      eager_stage_attempted = 1;
      ShaderCompileOpts vopt = {0};
      vopt.flags |= SHADER_OPT_COMPACT_ATTRS;
      if (f->ps.BytecodeLength) {
        ShaderCompileOpts popt = {0};
        popt.flags |= SHADER_OPT_COMPACT_ATTRS | SHADER_OPT_PS_RT_MASK;
        popt.ps_rt_chan_mask = psLiveRtChanMask(&e);
        if (isDualSourceBlend(&e)) popt.flags |= SHADER_OPT_DUAL_SOURCE_BLEND;
        if ((hr = stage(d, p, 1, SHADER_STAGE_PIXEL, &f->ps, NULL, &popt, 0, um, sm, &st[1], W)) != S_OK) goto done;
        vopt.extra_attr_mask = st[1].r.attr_read_a;
        vopt.extra_attr_l_mask = st[1].r.attr_read_l;
        vopt.extra_attr_h_mask = st[1].r.attr_read_h;
        vopt.attr_width_a = st[1].r.attr_width_a;
      }
      if ((hr = stage(d, p, 0, mesh ? SHADER_STAGE_MESH : SHADER_STAGE_VERTEX, mesh ? &f->ms : &f->vs, mesh ? NULL : &f->in, &vopt, p->rect, 0, 0, &st[0], W)) != S_OK) goto done;
      e.simd = st[0].r.simd_width;
      if (mesh) memcpy(e.group, st[0].r.group, 12);
    }
  }
  if (d->cfg.lazy_pso) {
    GfxPsoLazy *lz = calloc(1, sizeof *lz);
    if (!lz) FAIL(E_OUTOFMEMORY, "lazy pso");
    pthread_mutex_init(&lz->mu, NULL);
    lz->desc = e; lz->um = um; lz->sm = sm;
    const D3D12_SHADER_BYTECODE *b0 = compute ? NULL : (mesh ? &f->ms : &f->vs);
    const D3D12_SHADER_BYTECODE *b1 = compute ? NULL : &f->ps;
    const D3D12_SHADER_BYTECODE *b2 = compute ? &f->cs : NULL;
    const D3D12_SHADER_BYTECODE *bs[3] = {b0, b1, b2};
    for (int i = 0; i < 3; i++) {
      if (bs[i] && bs[i]->pShaderBytecode && bs[i]->BytecodeLength) {
        // R86-2A: one shared copy per distinct blob (content-addressed, refcounted).
        lz->blob[i] = gfxBlobIntern(bs[i]->pShaderBytecode, bs[i]->BytecodeLength);
        if (!lz->blob[i]) {
          for (int j = 0; j < i; j++) gfxBlobRelease(lz->blob[j]);
          pthread_mutex_destroy(&lz->mu); free(lz);
          FAIL(E_OUTOFMEMORY, "lazy shader blob");
        }
        lz->blob_len[i] = bs[i]->BytecodeLength;
      }
    }
    if (!compute && !mesh) {
      ShaderCompileOpts tmp_opt = {0};
      buildVfetchMap(&f->vs, &f->in, &tmp_opt);
      lz->has_vfetch_map = tmp_opt.has_vfetch_map;
      memcpy(lz->vfetch_slot, tmp_opt.vfetch_slot, sizeof lz->vfetch_slot);
      memcpy(lz->vfetch_instanced, tmp_opt.vfetch_instanced, sizeof lz->vfetch_instanced);
      memcpy(lz->vfetch_step, tmp_opt.vfetch_step, sizeof lz->vfetch_step);
    }
    for (int i = 0; i < 3; i++)
      if (lz->blob[i] && lz->blob_len[i])
        lz->desc.exact_samps[i] = gfxExactSamps(lz->blob[i], lz->blob_len[i], gfxHash(lz->blob[i], lz->blob_len[i]));
    if (d->cfg.packed_shader || missedOn()) {
      { const void *gb[3] = {lz->blob[0], lz->blob[1], lz->blob[2]};
        const size_t gl[3] = {lz->blob_len[0], lz->blob_len[1], lz->blob_len[2]};
        gfxPsoSetGuestHashes(&lz->desc, gb, gl); }   // R86-36: shared with wlWorker
      for (int i = 0; d->cfg.packed_shader && i < 3; ++i) if (lz->blob[i] && lz->blob_len[i]) {
        uint64_t hash = lz->desc.guest_hash[i];
        // Warm packed stages as soon as the descriptor exists. Live eligibility
        // still requires a raster-only guest program and an offscreen target.
        if (!lz->prewarm && d->cfg.packed_shader(d->exec, hash)) {
          p->async_eligible = 0;
          lz->prewarm = 1;
        }
      }
    }
    if (!compute && f->rast.ConservativeRaster) {
      static _Atomic uint32_t named;
      if (atomic_fetch_add_explicit(&named, 1, memory_order_relaxed) < 512u)
        fprintf(stderr, "[CONSERVATIVE] %s %016llx pixel %016llx targets %u format %u depth %u depth_test %d write %d cull %d samples %u\n", mesh ? "mesh" : "vertex",
                (unsigned long long)lz->desc.guest_hash[0], (unsigned long long)lz->desc.guest_hash[1], f->rt.NumRenderTargets,
                (unsigned)(f->rt.NumRenderTargets ? f->rt.RTFormats[0] : 0), (unsigned)f->dsv, p->depth_enable, p->depth_write, (int)f->rast.CullMode, f->rast.ForcedSampleCount);
      if (!p->wide) xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "pipeline: conservative rasterisation ignored", 1, "%s %016llx pixel %016llx, %u targets, depth format %u", mesh ? "mesh" : "vertex",
                 (unsigned long long)lz->desc.guest_hash[0], (unsigned long long)lz->desc.guest_hash[1], f->rt.NumRenderTargets, (unsigned)f->dsv);
    }
    int geom_used_uav = 0, ps_used_uav = 0;
    int allow_scene_uav = (p->live_raster && p->dsv && p->depth_enable && p->nrt > 0) ? 1 : 0;
    int geom_raster = (p->async_eligible || p->live_raster) &&
        rasterStageEx(lz->blob[0], lz->blob_len[0], mesh ? GPU_MESH : GPU_VERTEX, allow_scene_uav, &geom_used_uav);
    int ps_raster = geom_raster &&
        (!lz->blob_len[1] || rasterStageEx(lz->blob[1], lz->blob_len[1], GPU_PIXEL, allow_scene_uav, &ps_used_uav));
    int used_uav = geom_used_uav || ps_used_uav;
    p->async_eligible &= (ps_raster && !used_uav);
    p->live_raster &= ps_raster;
    // R86-3 (P1, live_class_vodka): only depth-tested scene geometry (DSV, >= 1 RT, no image/UAV store) may
    // be skipped while cold. Depth-only/shadow casters and no-depth colour passes (possibly one-shot or carried
    // caches) become strict: P4 prewarm covers them.
    if (d->live_class_vodka && p->live_raster && !(p->depth_enable && p->dsv && p->nrt > 0 && !used_uav))
      p->live_raster = 0;
    if ((d->kept_draws && p->nrt > 0 && !(p->depth_enable && p->dsv)) || (d->kept_draws >= 2 && !p->nrt && p->dsv == 55u)) {   // GfxDevice.kept_draws
      atomic_store_explicit(&p->kept, p->live_raster, memory_order_relaxed);
      p->live_raster = p->async_eligible = 0;
    }
    p->live_raster_uav = (p->live_raster && used_uav) ? 1 : 0;
    if (p->live_raster && !used_uav) atomic_store_explicit(&p->stores_image, 0, memory_order_relaxed);
    p->lazy = lz;
    gfxBlobPsoLive(1);   // psoDestroy drops it with the lazy state
    atomic_store_explicit(&p->lazy_pending, 1, memory_order_release);
    // The declared worklist: every pipeline the game creates, drawn with or not (buildVariant records the used one).
    lz->work_key = wlRecord(&g_wl_declared, p, lz, p->rect);
    // R85-2: boot compute PSOs go to the idle prewarm, which dedups by work key (and root signature): compute it
    // even with no worklist or hints (one hash of the CS blob per declaration).
    // R85-10: likewise for a graphics PSO the idle queue will take (gfxBgPsoGfxPrewarmWanted).
    if (d->live_pso_budget && !lz->work_key &&
        (compute || (!lz->prewarm && !lz->hinted && gfxBgPsoGfxPrewarmWanted(xnProf3dFrame() < 90)))) {
      XnWorkItemHdr wh; lz->work_key = wlHashPso(p, lz, p->rect, &wh);
    }
    if (!lz->work_key && firstPlayOn() && !xnProf3dFrame()) { XnWorkItemHdr wh; lz->work_key = wlHashPso(p, lz, p->rect, &wh); }
    annNote(lz->work_key);   // [PSO_ANN 1S]: the one place every pipeline that is built later passes at its announcement
    // Do not flood the utility queue during boot; defer boot-declared compute PSOs
    // to a post-boot idle background trickle (f >= 90) so they warm silently without
    // ever contending with boot or urgent compiles.
    if (compute && d->live_pso_budget && xnProf3dFrame() >= 90) lz->prewarm = 1;
    goto done;
  }
  atomic_store_explicit(&p->stores_image, (uint8_t)((st[0].r.stores_image | st[1].r.stores_image | st[2].r.stores_image) != 0), memory_order_release);
  e.geometry_lib = st[0].lib; e.geometry_bytes = st[0].bytes; e.pixel_lib = st[1].lib; e.pixel_bytes = st[1].bytes;
  e.compute_lib = st[2].lib; e.compute_bytes = st[2].bytes;
  attachStageBindSlots(&e, st, compute);
  {
    Sha s; shaInit(&s);
    for (int i = 0; i < 3; i++) { uint64_t n = st[i].bytes; shaAdd(&s, &n, 8); if (n) shaAdd(&s, st[i].lib, n); }
    uint32_t v[] = {e.simd, e.group[0], e.group[1], e.group[2], e.mesh, e.targets, e.depth_format, e.samples, e.strip_cut};
    shaAdd(&s, v, sizeof v); shaAdd(&s, e.format, sizeof e.format); shaAdd(&s, e.blend, sizeof e.blend); shaAdd(&s, e.depth, sizeof e.depth);
    shaAdd(&s, e.stencil_front, 4); shaAdd(&s, e.stencil_back, 4); shaAdd(&s, e.write_mask, sizeof e.write_mask); shaAdd(&s, rs->key, 32);
    shaEnd(&s, e.key);
  }
  {
    eager_t1_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    ExecPipeOutcome pipe_out = EXEC_PIPE_OUTCOME_FAIL;
    char why[160] = "";
    p->h = execPipelineEx(d->exec, &e, &pipe_out, why);
    uint64_t eager_t2_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    eager_x11.created_ns = p->created_ns;
    eager_x11.compile_start_ns = eager_t0_ns;
    eager_x11.compile_end_ns = eager_t2_ns;
    eager_x11.stage_ns = (eager_t1_ns >= eager_t0_ns) ? (eager_t1_ns - eager_t0_ns) : 0ull;
    eager_x11.pipe_ns = (eager_t2_ns >= eager_t1_ns) ? (eager_t2_ns - eager_t1_ns) : 0ull;
    eager_x11.stage_metallib_bytes = (uint64_t)st[0].stage_metallib_bytes + (uint64_t)st[1].stage_metallib_bytes + (uint64_t)st[2].stage_metallib_bytes;
    eager_x11.air_bytes = (uint64_t)st[0].bytes + (uint64_t)st[1].bytes + (uint64_t)st[2].bytes;
    eager_x11.kind = compute ? 2u : (mesh ? 1u : 0u);
    eager_x11.is_rect = p->rect ? 1u : 0u;
    eager_x11.stage_outcome = classifyStageOutcome(st, S_OK);
    eager_x11.pipe_outcome = mapExecPipeOutcome(pipe_out, p->h ? S_OK : E_INVALIDARG, p->h);
    eager_x11.handle = p->h;
    eager_x11.failed = p->h ? 0u : 1u;
    const char *hex = compute ? st[2].sc_hex : st[0].sc_hex;
    snprintf(eager_x11.sc_hex, sizeof eager_x11.sc_hex, "%s", hex ? hex : "");
    have_eager_x11 = 1;
    if (!p->h) FAIL(E_INVALIDARG, "execPipeline: %s", why);
  }
done:
#undef FAIL
  if (hr != S_OK && !have_eager_x11 && eager_stage_attempted) {
    uint64_t eager_t2_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    eager_x11.created_ns = p->created_ns;
    eager_x11.compile_start_ns = eager_t0_ns;
    eager_x11.compile_end_ns = eager_t2_ns;
    eager_x11.stage_ns = (eager_t2_ns >= eager_t0_ns) ? (eager_t2_ns - eager_t0_ns) : 0ull;
    eager_x11.pipe_ns = 0ull;
    eager_x11.stage_metallib_bytes = (uint64_t)st[0].stage_metallib_bytes + (uint64_t)st[1].stage_metallib_bytes + (uint64_t)st[2].stage_metallib_bytes;
    eager_x11.air_bytes = (uint64_t)st[0].bytes + (uint64_t)st[1].bytes + (uint64_t)st[2].bytes;
    eager_x11.kind = compute ? 2u : (mesh ? 1u : 0u);
    eager_x11.is_rect = p->rect ? 1u : 0u;
    eager_x11.stage_outcome = GFX_PSO_STAGE_FAIL;
    eager_x11.pipe_outcome = GFX_PSO_PIPE_FAIL;
    eager_x11.handle = 0;
    eager_x11.failed = 1u;
    const char *hex = compute ? st[2].sc_hex : st[0].sc_hex;
    snprintf(eager_x11.sc_hex, sizeof eager_x11.sc_hex, "%s", hex ? hex : "");
    have_eager_x11 = 1;
  }
  for (int i = 0; i < 3; i++) stageFreeSlots(&st[i]);
  if (hr != S_OK) {
    if (have_eager_x11) {
      psoRecordX11(d, p, &eager_x11);
      psoLogX11(&eager_x11, psoLogForDev(d));
    }
    free(p);
    return hr;
  }
  if (!p->lazy) {
    uint64_t rnow = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!rnow) rnow = 1ull;
    atomic_store_explicit(&p->ready_ns[0], rnow, memory_order_release);
    atomic_store_explicit(&p->ready_ns[1], rnow, memory_order_release);
  }
  gfxLifeAdd(&rs->o);
  gfxObjInit(&p->o, d, K_PSO, &pvt, psoDestroy);
  if (have_eager_x11) {
    psoRecordX11(d, p, &eager_x11);
    psoLogX11(&eager_x11, psoLogForDev(d));
  }
  if (d->cfg.lazy_pso && p->lazy) {
    if (!p->compute && d->live_pso_budget) sibIndex(p);   // R86-3 (P4)
    gfxBgPsoPrewarm(d, p);
    firstPlayAhead(d, p);
    if (p->compute) missedAhead(d, p);
    if (p->compute && d->live_pso_budget && !p->lazy->prewarm)
      gfxBgPsoDeferComputePrewarm(d, p);
    else if (!p->compute && d->live_pso_budget && !p->lazy->prewarm && !p->lazy->hinted)   // R85-10: graphics
      gfxBgPsoDeferGfxPrewarm(d, p, xnProf3dFrame() < 90,     // (a hinted duplicate keeps the hint's first-draw path)
                              gfxPsoStrictReason(p) != GFX_STRICT_QUERY);   // R86-23 (WP-D A): strict first
    if (!p->compute) missedAhead(d, p);   // last: once it stands in the ordinary queue, the line above no longer gives it a place at the front, and in a burst nobody takes from the ordinary one
  }
  return gfxObjOut(&p->o, id, out);
}

static void defaults(Full *f) {
  memset(f, 0, sizeof *f);
  for (int i = 0; i < 8; i++) f->blend.RenderTarget[i] = (D3D12_RENDER_TARGET_BLEND_DESC){0, 0, 2, 1, 1, 2, 1, 1, 4, 15};
  f->mask = 0xffffffffu; f->rast = (D3D12_RASTERIZER_DESC){3, 3, 0, 0, 0, 0, 1, 0, 0, 0, 0}; f->topo = 3; f->sd.Count = 1;
  f->depth = (D3D12_DEPTH_STENCIL_DESC){1, 1, 2, 0, 0xff, 0xff, {1, 1, 1, 8}, {1, 1, 1, 8}};
}
HRESULT gfxCreateGfxPso(void *This, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *p, REFIID id, void **out) {
  static const char W[] = "ID3D12Device::CreateGraphicsPipelineState";
  if (!p) return gfxRefuse(This, E_INVALIDARG, W, "null desc");
  Full f; memset(&f, 0, sizeof f);
  f.rs = p->pRootSignature; f.vs = p->VS; f.ps = p->PS; f.ds = p->DS; f.hs = p->HS; f.gs = p->GS; f.so = p->StreamOutput;
  f.blend = p->BlendState; f.mask = p->SampleMask; f.rast = p->RasterizerState; f.depth = p->DepthStencilState; f.in = p->InputLayout;
  f.cut = p->IBStripCutValue; f.topo = p->PrimitiveTopologyType; f.rt.NumRenderTargets = p->NumRenderTargets;
  memcpy(f.rt.RTFormats, p->RTVFormats, 32); f.dsv = p->DSVFormat; f.sd = p->SampleDesc; f.node = p->NodeMask; f.cached = p->CachedPSO; f.flags = p->Flags;
  return build(This, &f, id, out, W);
}
HRESULT gfxCreateCsPso(void *This, const D3D12_COMPUTE_PIPELINE_STATE_DESC *p, REFIID id, void **out) {
  static const char W[] = "ID3D12Device::CreateComputePipelineState";
  if (!p) return gfxRefuse(This, E_INVALIDARG, W, "null desc");
  Full f; memset(&f, 0, sizeof f);
  f.rs = p->pRootSignature; f.cs = p->CS; f.node = p->NodeMask; f.cached = p->CachedPSO; f.flags = p->Flags;
  return build(This, &f, id, out, W);
}
int gfxPsoStreamNext(const uint8_t *buf, size_t len, size_t at, int is_console, GfxPsoSub *out) {
  if (!out) return -1;
  memset(out, 0, sizeof *out);
  if (at == len) return 0;
  if (!buf || at > len || len - at < 4) return -1;
  uint32_t ty = 0;
  memcpy(&ty, buf + at, 4);
  out->raw_type = ty;
  GfxPsoSubKind kind = GFX_PSO_SUB_UNKNOWN;
  size_t sz = 0, al = 4, total = 0;
  switch (ty) {
    case D3D12_PSO_ROOT_SIGNATURE:        kind = GFX_PSO_SUB_ROOT_SIGNATURE;        sz = 8; al = 8; break;
    case D3D12_PSO_VS:                    kind = GFX_PSO_SUB_VS;                    sz = 16; al = 8; break;
    case D3D12_PSO_PS:                    kind = GFX_PSO_SUB_PS;                    sz = 16; al = 8; break;
    case D3D12_PSO_DS:                    kind = GFX_PSO_SUB_DS;                    sz = 16; al = 8; break;
    case D3D12_PSO_HS:                    kind = GFX_PSO_SUB_HS;                    sz = 16; al = 8; break;
    case D3D12_PSO_GS:                    kind = GFX_PSO_SUB_GS;                    sz = 16; al = 8; break;
    case D3D12_PSO_CS:                    kind = GFX_PSO_SUB_CS;                    sz = 16; al = 8; break;
    case D3D12_PSO_STREAM_OUTPUT:         kind = GFX_PSO_SUB_STREAM_OUTPUT;         sz = sizeof(D3D12_STREAM_OUTPUT_DESC); al = 8; break;
    case D3D12_PSO_BLEND:                 kind = GFX_PSO_SUB_BLEND;                 sz = sizeof(D3D12_BLEND_DESC); al = 4; break;
    case D3D12_PSO_SAMPLE_MASK:           kind = GFX_PSO_SUB_SAMPLE_MASK;           sz = 4; al = 4; break;
    case D3D12_PSO_RASTERIZER:            kind = GFX_PSO_SUB_RASTERIZER;            sz = sizeof(D3D12_RASTERIZER_DESC); al = 4; break;
    case D3D12_PSO_DEPTH_STENCIL:         kind = GFX_PSO_SUB_DEPTH_STENCIL;         sz = sizeof(D3D12_DEPTH_STENCIL_DESC); al = 4; break;
    case D3D12_PSO_INPUT_LAYOUT:          kind = GFX_PSO_SUB_INPUT_LAYOUT;          sz = sizeof(D3D12_INPUT_LAYOUT_DESC); al = 8; break;
    case D3D12_PSO_IB_STRIP_CUT_VALUE:    kind = GFX_PSO_SUB_IB_STRIP_CUT_VALUE;    sz = 4; al = 4; break;
    case D3D12_PSO_PRIMITIVE_TOPOLOGY:    kind = GFX_PSO_SUB_PRIMITIVE_TOPOLOGY;    sz = 4; al = 4; break;
    case D3D12_PSO_RENDER_TARGET_FORMATS: kind = GFX_PSO_SUB_RENDER_TARGET_FORMATS; sz = sizeof(D3D12_RT_FORMAT_ARRAY); al = 4; break;
    case D3D12_PSO_DEPTH_STENCIL_FORMAT:  kind = GFX_PSO_SUB_DEPTH_STENCIL_FORMAT;  sz = 4; al = 4; break;
    case D3D12_PSO_SAMPLE_DESC:           kind = GFX_PSO_SUB_SAMPLE_DESC;           sz = sizeof(DXGI_SAMPLE_DESC); al = 4; break;
    case D3D12_PSO_NODE_MASK:             kind = GFX_PSO_SUB_NODE_MASK;             sz = 4; al = 4; break;
    case D3D12_PSO_CACHED_PSO:            kind = GFX_PSO_SUB_CACHED_PSO;            sz = sizeof(D3D12_CACHED_PIPELINE_STATE); al = 8; break;
    case D3D12_PSO_FLAGS:                 kind = GFX_PSO_SUB_FLAGS;                 sz = 4; al = 4; break;
    case D3D12_PSO_DEPTH_STENCIL1:        kind = GFX_PSO_SUB_DEPTH_STENCIL1;        sz = sizeof(D3D12_DEPTH_STENCIL_DESC1); al = 4; break;
    default:
      if (is_console) {
        // Console subobject enum table (8B-padded total sizes verified against console titles):
        // 22=ViewInstancing(32B), 23=AS(24B), 24=MS(24B), 25=PixelShaderOptions(40B),
        // 26=32B, 27=64B, 28=16B, 29=32B, 100=64B, 101=48B, 102=48B.
        switch (ty) {
          case 22:  kind = GFX_PSO_SUB_IGNORE; total = 32; break;
          case 23:  kind = GFX_PSO_SUB_AS;     sz = 16; al = 8; break;
          case 24:  kind = GFX_PSO_SUB_MS;     sz = 16; al = 8; break;
          case 25:  kind = GFX_PSO_SUB_IGNORE; total = 40; break;
          case 26:  kind = GFX_PSO_SUB_IGNORE; total = 32; break;
          case 27:  kind = GFX_PSO_SUB_IGNORE; total = 64; break;
          case 28:  kind = GFX_PSO_SUB_IGNORE; total = 16; break;
          case 29:  kind = GFX_PSO_SUB_IGNORE; total = 32; break;
          case 100: kind = GFX_PSO_SUB_DEPTH_STENCIL2; sz = 60; al = 4; break;
          case 101: kind = GFX_PSO_SUB_RASTERIZER1; sz = 44; al = 4; break;
          case 102: kind = GFX_PSO_SUB_RASTERIZER2; sz = 40; al = 4; break;
          default: return -1;
        }
      } else {
        switch (ty) {
          case D3D12_PSO_AS: kind = GFX_PSO_SUB_AS; sz = 16; al = 8; break;
          case D3D12_PSO_MS: kind = GFX_PSO_SUB_MS; sz = 16; al = 8; break;
          default: return -1;
        }
      }
      break;
  }
  if (total) {
    if (total > len - at) return -1;
    out->kind = kind;
    out->body_off = at + 4;
    out->body_size = total - 4;
    out->next_off = at + total;
    return 1;
  }
  size_t body = at + al;
  if (body > len || len - body < sz) return -1;
  size_t next = (body + sz + 7) & ~(size_t)7;
  if (next > len) next = len;
  out->kind = kind;
  out->body_off = body;
  out->body_size = sz;
  out->next_off = next;
  return 1;
}

HRESULT gfxCreatePsoStreamEx(void *This, const D3D12_PIPELINE_STATE_STREAM_DESC *p, int is_console, REFIID id, void **out) {
  static const char W[] = "ID3D12Device2::CreatePipelineState";
  GfxDevice *d = This; Full f;
  uint64_t seen_lo = 0;
  uint32_t seen_hi[16]; uint32_t nseen_hi = 0;
  int has_ds = 0, ds2_diff_masks = 0;
  if (!p || !p->SizeInBytes || !p->pPipelineStateSubobjectStream) return gfxRefuse(d, E_INVALIDARG, W, "empty stream");
  defaults(&f);
  const uint8_t *b = p->pPipelineStateSubobjectStream; size_t at = 0, n = p->SizeInBytes;
  while (at < n) {
    GfxPsoSub sub;
    int rc = gfxPsoStreamNext(b, n, at, is_console, &sub);
    if (rc < 0) {
      if (n - at < 4) return gfxRefuse(d, E_INVALIDARG, W, "truncated subobject header");
      if (sub.kind == GFX_PSO_SUB_UNKNOWN) return gfxRefuse(d, E_NOTIMPL, W, "subobject type %u", sub.raw_type);
      return gfxRefuse(d, E_INVALIDARG, W, "truncated subobject %u", sub.raw_type);
    }
    if (rc == 0) break;
    uint32_t ty = sub.raw_type;
    if (ty < 64u) {
      if ((seen_lo >> ty) & 1ull) return gfxRefuse(d, E_INVALIDARG, W, "duplicate subobject %u", ty);
      seen_lo |= 1ull << ty;
    } else {
      for (uint32_t si = 0; si < nseen_hi; si++)
        if (seen_hi[si] == ty) return gfxRefuse(d, E_INVALIDARG, W, "duplicate subobject %u", ty);
      if (nseen_hi < 16u) seen_hi[nseen_hi++] = ty;
    }
    const uint8_t *src = b + sub.body_off;
    switch (sub.kind) {
      case GFX_PSO_SUB_ROOT_SIGNATURE:        memcpy(&f.rs, src, sizeof f.rs); break;
      case GFX_PSO_SUB_VS:                    memcpy(&f.vs, src, sizeof f.vs); break;
      case GFX_PSO_SUB_PS:                    memcpy(&f.ps, src, sizeof f.ps); break;
      case GFX_PSO_SUB_DS:                    memcpy(&f.ds, src, sizeof f.ds); break;
      case GFX_PSO_SUB_HS:                    memcpy(&f.hs, src, sizeof f.hs); break;
      case GFX_PSO_SUB_GS:                    memcpy(&f.gs, src, sizeof f.gs); break;
      case GFX_PSO_SUB_CS:                    memcpy(&f.cs, src, sizeof f.cs); break;
      case GFX_PSO_SUB_AS: {
        D3D12_SHADER_BYTECODE bc; memcpy(&bc, src, sizeof bc);
        // Content safety check: if a console stream carries a Mesh FSSM in AS slot, route to MS.
        if (is_console && bc.pShaderBytecode && bc.BytecodeLength) {
          FssmReflect fr; char fwhy[160] = "";
          if (fssm_reflect_parse(bc.pShaderBytecode, bc.BytecodeLength, &fr, fwhy) == FSSM_OK && fr.stage == FSSM_STAGE_MESH) {
            f.ms = bc;
            break;
          }
        }
        f.as = bc;
        break;
      }
      case GFX_PSO_SUB_MS: {
        D3D12_SHADER_BYTECODE bc; memcpy(&bc, src, sizeof bc);
        if (is_console && bc.pShaderBytecode && bc.BytecodeLength) {
          FssmReflect fr; char fwhy[160] = "";
          FssmErr fe = fssm_reflect_parse(bc.pShaderBytecode, bc.BytecodeLength, &fr, fwhy);
          if (fe == FSSM_ERR_UNKNOWN_STAGE && fr.stage_id != 0x20607u && fr.stage_id != 0u) {
            static _Atomic uint32_t unk_ms_log = 0;
            if (atomic_fetch_add(&unk_ms_log, 1) < 8)
              fprintf(stderr, "[PSO_STREAM] console MS slot (ty=%u) has non-mesh FSSM stage_id=0x%x -> routing as AS\n", ty, fr.stage_id);
            f.as = bc;
            break;
          }
        }
        f.ms = bc;
        break;
      }
      case GFX_PSO_SUB_STREAM_OUTPUT:         memcpy(&f.so, src, sizeof f.so); break;
      case GFX_PSO_SUB_BLEND:                 memcpy(&f.blend, src, sizeof f.blend); break;
      case GFX_PSO_SUB_SAMPLE_MASK:           memcpy(&f.mask, src, sizeof f.mask); break;
      case GFX_PSO_SUB_RASTERIZER:            memcpy(&f.rast, src, sizeof f.rast); break;
      case GFX_PSO_SUB_DEPTH_STENCIL:         memcpy(&f.depth, src, sizeof f.depth); has_ds = 1; break;
      case GFX_PSO_SUB_INPUT_LAYOUT:          memcpy(&f.in, src, sizeof f.in); break;
      case GFX_PSO_SUB_IB_STRIP_CUT_VALUE:    memcpy(&f.cut, src, sizeof f.cut); break;
      case GFX_PSO_SUB_PRIMITIVE_TOPOLOGY:    memcpy(&f.topo, src, sizeof f.topo); break;
      case GFX_PSO_SUB_RENDER_TARGET_FORMATS: memcpy(&f.rt, src, sizeof f.rt); break;
      case GFX_PSO_SUB_DEPTH_STENCIL_FORMAT:  memcpy(&f.dsv, src, sizeof f.dsv); break;
      case GFX_PSO_SUB_SAMPLE_DESC:           memcpy(&f.sd, src, sizeof f.sd); break;
      case GFX_PSO_SUB_NODE_MASK:             memcpy(&f.node, src, sizeof f.node); break;
      case GFX_PSO_SUB_CACHED_PSO:            memcpy(&f.cached, src, sizeof f.cached); break;
      case GFX_PSO_SUB_FLAGS:                 memcpy(&f.flags, src, sizeof f.flags); break;
      case GFX_PSO_SUB_DEPTH_STENCIL1: {
        D3D12_DEPTH_STENCIL_DESC1 ds1;
        memcpy(&ds1, src, sizeof ds1);
        f.depth = ds1.d; f.bounds = ds1.DepthBoundsTestEnable;
        has_ds = 1;
        break;
      }
      case GFX_PSO_SUB_DEPTH_STENCIL2: {
        struct { UINT DepthEnable, DepthWriteMask, DepthFunc, StencilEnable; struct { D3D12_DEPTH_STENCILOP_DESC op; uint8_t read, write, pad[2]; } face[2]; UINT bounds; } ds2;
        _Static_assert(sizeof ds2 == 60, "D3D12_DEPTH_STENCIL_DESC2");
        memcpy(&ds2, src, sizeof ds2);
        if (ds2.StencilEnable && (ds2.face[0].read != ds2.face[1].read || ds2.face[0].write != ds2.face[1].write)) ds2_diff_masks = 1;
        f.depth = (D3D12_DEPTH_STENCIL_DESC){ds2.DepthEnable, ds2.DepthWriteMask, ds2.DepthFunc, ds2.StencilEnable, ds2.face[0].read, ds2.face[0].write, ds2.face[0].op, ds2.face[1].op};
        f.bounds = ds2.bounds; has_ds = 1;
        break;
      }
      case GFX_PSO_SUB_RASTERIZER1: {
        memcpy(&f.rast, src, sizeof f.rast); memcpy(&f.bias, src + 12, 4); f.rast.DepthBias = 0;
        break;
      }
      case GFX_PSO_SUB_RASTERIZER2: {
        struct { UINT fill, cull, ccw; float bias, clamp, slope; UINT clip, line, samples, conservative; } r2;
        memcpy(&r2, src, sizeof r2);
        f.rast = (D3D12_RASTERIZER_DESC){r2.fill, r2.cull, (D3D12_BOOL)r2.ccw, 0, r2.clamp, r2.slope, (D3D12_BOOL)r2.clip, 0, 0, r2.samples, r2.conservative}; f.bias = r2.bias;
        break;
      }
      case GFX_PSO_SUB_IGNORE: {
        static _Atomic uint32_t told;
        if (ty < 32u && (ty == 22 || ty == 25 || ty == 26 || ty == 28) && !(atomic_fetch_or(&told, 1u << ty) >> ty & 1u)) {
          fprintf(stderr, "[NOTHING] PSO subobject %u:", ty);
          for (size_t k = 0; k + 4 <= sub.body_size; k += 4) { uint32_t w; memcpy(&w, src + k, 4); fprintf(stderr, " %08x", w); }
          fputc('\n', stderr);
        }
        break;
      }
      default: return gfxRefuse(d, E_NOTIMPL, W, "subobject type %u", ty);
    }
    at = sub.next_off;
  }
  if (ds2_diff_masks) {
    TexFormat dtf; char dwhy[96] = "";
    if (f.dsv && texFormat(f.dsv, &dtf, dwhy) == TEX_OK && dtf.stencil)
      return gfxRefuse(d, E_NOTIMPL, W, "stencil masks that differ between the faces");
  }
  if (!f.dsv && !has_ds) f.depth.DepthEnable = 0;
  return build(d, &f, id, out, W);
}

HRESULT gfxCreatePsoStream(void *This, const D3D12_PIPELINE_STATE_STREAM_DESC *p, REFIID id, void **out) {
  return gfxCreatePsoStreamEx(This, p, 0, id, out);
}

// ---- command signatures ----
static void csDestroy(GfxObj *o) { free(o); }
static const ID3D12CommandSignatureVtbl cvt = {GFX_VT_CHILD};
HRESULT gfxCreateCmdSig(void *This, const D3D12_COMMAND_SIGNATURE_DESC *p, void *rs, REFIID id, void **out) {
  static const char W[] = "ID3D12Device::CreateCommandSignature";
  GfxDevice *d = This;
  if (out) *out = NULL;
  if (!p || !p->NumArgumentDescs || !p->pArgumentDescs || p->NodeMask > 1) return gfxRefuse(d, E_INVALIDARG, W, "bad desc");
  UINT t = p->pArgumentDescs[0].Type;
  uint32_t need = t == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW ? 16 : t == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ? 20
                : t == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH || t == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH ? 12 : 0;
  if (p->NumArgumentDescs > 1 || !need) return gfxRefuse(d, E_NOTIMPL, W, "only a single draw/dispatch argument is supported (%u arguments, first type %u)", p->NumArgumentDescs, t);
  if (rs) return gfxRefuse(d, E_INVALIDARG, W, "root signature given but no root arguments change");
  if (p->ByteStride < need || p->ByteStride & 3) return gfxRefuse(d, E_INVALIDARG, W, "stride %u", p->ByteStride);
  GfxCmdSig *c = calloc(1, sizeof *c);
  if (!c) return E_OUTOFMEMORY;
  c->stride = p->ByteStride; c->type = t;
  gfxObjInit(&c->o, d, K_CMDSIG, &cvt, csDestroy);
  return out ? gfxObjOut(&c->o, id, out) : (gfxRelease(c), S_FALSE);
}

typedef enum { WL_PENDING = 0, WL_COMPILED = 1, WL_REFUSED = 2, WL_FAILED = 3 } WlStatus;

typedef struct {
  XnWorkItemHdr h;
  uint8_t *blob[3];
  char key[65];
  WlStatus status;
  char reason[192];
} WlItem;

typedef struct { uint64_t since; uint32_t idx; int told; ShaderCompileOpts geom, other; } WlBusy;   // the pipeline a thread has in Apple's compiler; since: 0 none

typedef struct {
  Exec *exec;
  WlItem *items;
  uint32_t count;
  uint32_t base_flags;
  _Atomic uint32_t next;
  _Atomic uint32_t done;
  _Atomic uint32_t ok;
  _Atomic uint32_t refused;
  _Atomic uint32_t fail;
  uint64_t t0_ns;
  _Atomic int *cancel;      // R86-27: polled before each item
  struct WlProgS *prog;     // R86-27: progress reporter (NULL-safe)
  int packed;               // a shader pack is loaded
  int stages_only;          // XNATIVE_PRECOMPILE_STAGES_ONLY=1: populate atomic stage cache only (safe multi-process)
  _Atomic uint32_t spare_fail;   // items built without their spare for draws whose native binding is refused
  _Atomic uint32_t pack_items;   // R86-36: items whose base pipeline took a pack stage
  WlBusy *busy;                  // one a thread, under busy_mu; NULL: not watched
  uint32_t nbusy;
  _Atomic uint32_t next_busy, watch_end;
  pthread_mutex_t busy_mu;
} WlCtx;

static void hexEncode32(char out_hex[65], const uint8_t dig[32]) {
  static const char H[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) {
    out_hex[2 * i]     = H[dig[i] >> 4];
    out_hex[2 * i + 1] = H[dig[i] & 15];
  }
  out_hex[64] = '\0';
}

static void shaAddStr(Sha *s, const char *str) {
  if (str && *str) shaAdd(s, str, strlen(str));
}

static void wlItemKeyHex(const XnWorkItemHdr *h, const uint8_t *b0, const uint8_t *b1, const uint8_t *b2, char out_hex[65]) {
  Sha s; shaInit(&s);
  static const char tag[] = "XNW1_ITEM_KEY_V1";
  shaAdd(&s, tag, sizeof tag - 1);
  uint32_t hdr_u32[6] = {h->magic, h->kind, h->um, h->sm, h->want_rect, h->has_vfetch_map};
  shaAdd(&s, hdr_u32, sizeof hdr_u32);
  shaAdd(&s, h->vfetch_slot, sizeof h->vfetch_slot);
  shaAdd(&s, h->vfetch_instanced, sizeof h->vfetch_instanced);
  shaAdd(&s, h->vfetch_step, sizeof h->vfetch_step);
  uint32_t desc_u32[17] = {
    h->desc.simd, h->desc.group[0], h->desc.group[1], h->desc.group[2], h->desc.mesh,
    h->desc.targets,
    h->desc.format[0], h->desc.format[1], h->desc.format[2], h->desc.format[3],
    h->desc.format[4], h->desc.format[5], h->desc.format[6], h->desc.format[7],
    h->desc.depth_format, h->desc.samples, h->desc.strip_cut,
  };
  shaAdd(&s, desc_u32, sizeof desc_u32);
  shaAdd(&s, h->desc.blend, sizeof h->desc.blend);
  shaAdd(&s, h->desc.depth, sizeof h->desc.depth);
  shaAdd(&s, h->desc.stencil_front, sizeof h->desc.stencil_front);
  shaAdd(&s, h->desc.stencil_back, sizeof h->desc.stencil_back);
  shaAdd(&s, h->desc.write_mask, sizeof h->desc.write_mask);
  shaAdd(&s, h->blob_len, sizeof h->blob_len);
  const uint8_t *blobs[3] = {b0, b1, b2};
  for (int i = 0; i < 3; i++) {
    if (h->blob_len[i] && blobs[i]) shaAdd(&s, blobs[i], h->blob_len[i]);
  }
  uint8_t dig[32]; shaEnd(&s, dig);
  hexEncode32(out_hex, dig);
}

static void wlShaderFingerprintHex(char out_hex[65], uint32_t base_flags) {
  const char *tc = shaderToolchainVersion();
  if (!tc) tc = "";
  XnShaderFingerprint fp;
  xnShaderFingerprintFill(&fp, XN_GPUC_BUILD_ID, tc, shaderResolveFlags(base_flags));
  uint8_t dig[32];
  gfxFingerprintDigest(&fp, dig);
  if (constReadsOn()) {   // run the precompile again to look for the new files
    Sha s; shaInit(&s); uint32_t v = CONST_READS_VER;
    shaAdd(&s, "XN_READS:", 9); shaAdd(&s, &v, sizeof v); shaAdd(&s, dig, sizeof dig); shaEnd(&s, dig);
  }
  // R86-31: unset/empty resolves to the production default, so unset hashes byte-identically to the explicit value.
  const char *g2 = gpuc2Mode();
  if (g2 && g2[0] && strcmp(g2, "0") != 0) {
    Sha s; shaInit(&s);
    static const char g2_tag[10] = "XN_GPUC2:";
    shaAdd(&s, g2_tag, 9);
    shaAdd(&s, dig, sizeof dig);
    shaAdd(&s, g2, strlen(g2));
    shaEnd(&s, dig);
  }
  const char *mcs = mscMode(SHADER_STAGE_COMPUTE);
  const char *mps = mscMode(SHADER_STAGE_PIXEL);
  int has_mcs = (mcs && mcs[0] && strcmp(mcs, "0") != 0);
  int has_mps = (mps && mps[0] && strcmp(mps, "0") != 0);
  const char *mesh = mscMode(SHADER_STAGE_MESH);
  const char *vs = mscMode(SHADER_STAGE_VERTEX);
  int has_vs = vs && *vs && strcmp(vs, "0");
  int has_mesh = mesh && *mesh && strcmp(mesh, "0");
  if (has_mcs || has_mps || has_mesh || has_vs) {
    Sha s; shaInit(&s);
    shaAdd(&s, "XN_MSC:", 7);
    shaAdd(&s, dig, sizeof dig);
    if (has_mcs) { shaAdd(&s, "cs=", 3); shaAdd(&s, mcs, strlen(mcs)); }
    if (has_mps) { shaAdd(&s, ";ps=", 4); shaAdd(&s, mps, strlen(mps)); }
    if (has_vs) { shaAdd(&s, ";vs=", 4); shaAdd(&s, vs, strlen(vs)); }
    if (has_mesh) { shaAdd(&s, ";ms+views=", 10); shaAdd(&s, mesh, strlen(mesh)); }
    shaAdd(&s, ";id=", 4);
    shaAdd(&s, XN_MSC_BUILD_ID, strlen(XN_MSC_BUILD_ID));
    shaEnd(&s, dig);
  }
  uint32_t r61_off = shaderGpucR61KeyMask();   // R86-61: as stageKey (production defaults hash nothing)
  if (r61_off) {
    Sha s; shaInit(&s);
    shaAdd(&s, "XN_GPUC_R61_OFF:", 16);
    shaAdd(&s, dig, sizeof dig);
    shaAdd(&s, &r61_off, sizeof r61_off);
    shaEnd(&s, dig);
  }
  uint32_t r69_off = shaderGpucR69OffMask();   // R86-69: as stageKey (production defaults hash nothing)
  if (r69_off) {
    Sha s; shaInit(&s);
    shaAdd(&s, "XN_GPUC_R69_OFF:", 16);
    shaAdd(&s, dig, sizeof dig);
    shaAdd(&s, &r69_off, sizeof r69_off);
    shaEnd(&s, dig);
  }
  hexEncode32(out_hex, dig);
}

static int wlItemCmpKey(const void *a, const void *b) {
  const WlItem *ia = (const WlItem *)a;
  const WlItem *ib = (const WlItem *)b;
  return strcmp(ia->key, ib->key);
}

static uint64_t wlKeyHash64(const char key[65]) {
  uint64_t v = 0;
  for (int i = 0; i < 16; i++) {
    uint64_t nib = (key[i] >= '0' && key[i] <= '9') ? (uint64_t)(key[i] - '0') : (uint64_t)(key[i] - 'a' + 10);
    v = (v << 4) | nib;
  }
  return v;
}

static void wlFreeItems(WlItem *items, uint32_t count) {
  if (!items) return;
  for (uint32_t i = 0; i < count; i++) {
    for (int j = 0; j < 3; j++) free(items[i].blob[j]);
  }
  free(items);
}

static int wlDedupInsert(uint32_t **ht_ptr, uint32_t *ht_cap_ptr, const WlItem *items, uint32_t idx) {
  uint32_t cap = *ht_cap_ptr;
  uint32_t *ht = *ht_ptr;
  if ((idx + 1u) * 2u > cap) {
    uint32_t nc = cap ? cap * 2u : 256u;
    uint32_t *nht = calloc(nc, sizeof *nht);
    if (!nht) return 0;
    for (uint32_t j = 0; j < cap; j++) {
      uint32_t entry = ht[j];
      if (!entry) continue;
      uint32_t slot = (uint32_t)wlKeyHash64(items[entry - 1u].key) & (nc - 1u);
      while (nht[slot]) slot = (slot + 1u) & (nc - 1u);
      nht[slot] = entry;
    }
    free(ht);
    *ht_ptr = nht;
    *ht_cap_ptr = nc;
    ht = nht;
    cap = nc;
  }
  uint32_t slot = (uint32_t)wlKeyHash64(items[idx].key) & (cap - 1u);
  while (ht[slot]) slot = (slot + 1u) & (cap - 1u);
  ht[slot] = idx + 1u;
  return 1;
}

static int wlDedupContains(const uint32_t *ht, uint32_t cap, const WlItem *items, const char key[65]) {
  if (!ht || !cap) return 0;
  uint32_t slot = (uint32_t)wlKeyHash64(key) & (cap - 1u);
  while (ht[slot]) {
    uint32_t idx = ht[slot] - 1u;
    if (memcmp(items[idx].key, key, 64) == 0) return 1;
    slot = (slot + 1u) & (cap - 1u);
  }
  return 0;
}

static void wlComputeManifestDigest(char out_hex[65], const char *shader_fp, const char *wl_sha,
                                    uint64_t wl_bytes, const WlItem *items, uint32_t count) {
  Sha s; shaInit(&s);
  char num[32];
  snprintf(num, sizeof num, "%llu", (unsigned long long)wl_bytes);
  shaAddStr(&s, "version=1\n");
  shaAddStr(&s, "gpuc_build_id="); shaAddStr(&s, XN_GPUC_BUILD_ID); shaAddStr(&s, "\n");
  shaAddStr(&s, "shader_fingerprint="); shaAddStr(&s, shader_fp); shaAddStr(&s, "\n");
  shaAddStr(&s, "worklist_sha256="); shaAddStr(&s, wl_sha); shaAddStr(&s, "\n");
  shaAddStr(&s, "worklist_bytes="); shaAddStr(&s, num); shaAddStr(&s, "\n");
  shaAddStr(&s, "expected=");
  for (uint32_t i = 0; i < count; i++) {
    if (i) shaAddStr(&s, ",");
    shaAddStr(&s, items[i].key);
  }
  shaAddStr(&s, "\ncompiled=");
  for (uint32_t i = 0, first = 1; i < count; i++) {
    if (items[i].status != WL_COMPILED) continue;
    if (!first) shaAddStr(&s, ",");
    shaAddStr(&s, items[i].key);
    first = 0;
  }
  shaAddStr(&s, "\nrefused=");
  for (uint32_t i = 0, first = 1; i < count; i++) {
    if (items[i].status != WL_REFUSED) continue;
    if (!first) shaAddStr(&s, ",");
    shaAddStr(&s, items[i].key);
    first = 0;
  }
  shaAddStr(&s, "\nfailed=");
  for (uint32_t i = 0, first = 1; i < count; i++) {
    if (items[i].status != WL_FAILED) continue;
    if (!first) shaAddStr(&s, ",");
    shaAddStr(&s, items[i].key);
    first = 0;
  }
  shaAddStr(&s, "\n");
  uint8_t dig[32]; shaEnd(&s, dig);
  hexEncode32(out_hex, dig);
}

static void jsonWriteStr(FILE *f, const char *s) {
  fputc('"', f);
  if (s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
      unsigned char c = *p;
      if (c < 0x80u) {
        switch (c) {
          case '"':  fputs("\\\"", f); break;
          case '\\': fputs("\\\\", f); break;
          case '\b': fputs("\\b", f);  break;
          case '\f': fputs("\\f", f);  break;
          case '\n': fputs("\\n", f);  break;
          case '\r': fputs("\\r", f);  break;
          case '\t': fputs("\\t", f);  break;
          default:
            if (c < 0x20u) fprintf(f, "\\u%04x", (unsigned)c);
            else fputc((int)c, f);
            break;
        }
        p++;
      } else if (c >= 0xC2u && c <= 0xDFu) {
        if ((p[1] & 0xC0u) == 0x80u) {
          fputc((int)p[0], f); fputc((int)p[1], f);
          p += 2;
        } else {
          fputs("\\uFFFD", f);
          p++;
        }
      } else if (c >= 0xE0u && c <= 0xEFu) {
        unsigned char c1 = p[1], c2 = c1 ? p[2] : 0;
        int valid = ((c1 & 0xC0u) == 0x80u) && ((c2 & 0xC0u) == 0x80u) &&
                    !(c == 0xE0u && c1 < 0xA0u) && !(c == 0xEDu && c1 >= 0xA0u);
        if (valid) {
          fputc((int)p[0], f); fputc((int)p[1], f); fputc((int)p[2], f);
          p += 3;
        } else {
          fputs("\\uFFFD", f);
          p++;
        }
      } else if (c >= 0xF0u && c <= 0xF4u) {
        unsigned char c1 = p[1], c2 = c1 ? p[2] : 0, c3 = c2 ? p[3] : 0;
        int valid = ((c1 & 0xC0u) == 0x80u) && ((c2 & 0xC0u) == 0x80u) && ((c3 & 0xC0u) == 0x80u) &&
                    !(c == 0xF0u && c1 < 0x90u) && !(c == 0xF4u && c1 >= 0x90u);
        if (valid) {
          fputc((int)p[0], f); fputc((int)p[1], f); fputc((int)p[2], f); fputc((int)p[3], f);
          p += 4;
        } else {
          fputs("\\uFFFD", f);
          p++;
        }
      } else {
        fputs("\\uFFFD", f);
        p++;
      }
    }
  }
  fputc('"', f);
}

static int wlProbeWritableDir(const char *dir) {
  struct stat st;
  if (stat(dir, &st) != 0) return 0;
  if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return 0; }
  char probe[1088];
  int pn = snprintf(probe, sizeof probe, "%s/.wl_probe.XXXXXX", dir);
  if (pn < 0 || (size_t)pn >= sizeof probe) { errno = ENAMETOOLONG; return 0; }
  int fd = mkostemp(probe, O_CLOEXEC);
  if (fd < 0) return 0;
  close(fd);
  unlink(probe);
  return 1;
}

static int wlWriteManifestJson(const char *manifest_path, const char *shader_fp, const char *worklist_path,
                               const char *wl_sha, uint64_t wl_bytes, const WlItem *items, uint32_t count,
                               uint32_t n_compiled, uint32_t n_refused, uint32_t n_failed,
                               const char *manifest_digest) {
  char tmp_path[1088];
  int tn = snprintf(tmp_path, sizeof tmp_path, "%s.tmp.XXXXXX", manifest_path);
  if (tn < 0 || (size_t)tn >= sizeof tmp_path) return 0;
  int fd = mkostemp(tmp_path, O_CLOEXEC);
  if (fd < 0) return 0;
  (void)fchmod(fd, 0644);
  FILE *mf = fdopen(fd, "wb");
  if (!mf) {
    close(fd);
    unlink(tmp_path);
    return 0;
  }
  fputs("{\n", mf);
  fputs("  \"version\": 1,\n", mf);
  fputs("  \"gpuc_build_id\": ", mf); jsonWriteStr(mf, XN_GPUC_BUILD_ID); fputs(",\n", mf);
  fputs("  \"shader_fingerprint\": ", mf); jsonWriteStr(mf, shader_fp); fputs(",\n", mf);
  fputs("  \"worklist_path\": ", mf); jsonWriteStr(mf, worklist_path); fputs(",\n", mf);
  fputs("  \"worklist_sha256\": ", mf); jsonWriteStr(mf, wl_sha); fputs(",\n", mf);
  fprintf(mf, "  \"worklist_bytes\": %llu,\n", (unsigned long long)wl_bytes);
  fprintf(mf, "  \"expected_count\": %u,\n", count);
  fprintf(mf, "  \"compiled_count\": %u,\n", n_compiled);
  fprintf(mf, "  \"refused_count\": %u,\n", n_refused);
  fprintf(mf, "  \"failed_count\": %u,\n", n_failed);

  fputs("  \"expected\": [", mf);
  for (uint32_t i = 0; i < count; i++) {
    if (i) fputs(", ", mf);
    jsonWriteStr(mf, items[i].key);
  }
  fputs("],\n", mf);

  fputs("  \"compiled\": [", mf);
  for (uint32_t i = 0, first = 1; i < count; i++) {
    if (items[i].status != WL_COMPILED) continue;
    if (!first) fputs(", ", mf);
    jsonWriteStr(mf, items[i].key);
    first = 0;
  }
  fputs("],\n", mf);

  fputs("  \"refused\": [", mf);
  for (uint32_t i = 0, first = 1; i < count; i++) {
    if (items[i].status != WL_REFUSED) continue;
    if (!first) fputs(", ", mf);
    fputs("{\"key\": ", mf); jsonWriteStr(mf, items[i].key);
    fputs(", \"reason\": ", mf); jsonWriteStr(mf, items[i].reason);
    fputc('}', mf);
    first = 0;
  }
  fputs("],\n", mf);

  fputs("  \"failed\": [", mf);
  for (uint32_t i = 0, first = 1; i < count; i++) {
    if (items[i].status != WL_FAILED) continue;
    if (!first) fputs(", ", mf);
    fputs("{\"key\": ", mf); jsonWriteStr(mf, items[i].key);
    fputs(", \"reason\": ", mf); jsonWriteStr(mf, items[i].reason);
    fputc('}', mf);
    first = 0;
  }
  fputs("],\n", mf);

  fputs("  \"manifest_digest\": ", mf); jsonWriteStr(mf, manifest_digest); fputs("\n}\n", mf);

  int ok = !ferror(mf) && fflush(mf) == 0;
  if (fclose(mf) != 0) ok = 0;
  if (ok) {
    if (rename(tmp_path, manifest_path) != 0) {
      unlink(tmp_path);
      ok = 0;
    }
  } else {
    unlink(tmp_path);
  }
  return ok;
}

// ---- R86-27: auto-precompile freshness stamp ----
// The flags gfxWorklistPrecompile compiles with (resolved), shared with the auto-precompile fingerprint.
static uint32_t wlBaseFlags(void) {
  uint32_t base_flags = SHADER_OPT_ENGINE_ABI | shaderEnvFlags();
  if (gfxNativeBindEnabled()) base_flags |= SHADER_OPT_NATIVE_BIND;
  base_flags |= SHADER_OPT_FAST_MATH;
  return shaderResolveFlags(base_flags);
}

uint32_t gfxStageCacheVersion(void) { return STAGE_CACHE_VER; }

void gfxCurrentAutoPrecompileFp(char out_hex[65]) {
  const uint32_t base_flags = wlBaseFlags();
  char shader_fp[65];
  wlShaderFingerprintHex(shader_fp, base_flags);   // toolchain + resolved flags + XNATIVE_GPUC2 / XNATIVE_MSC_* env
  const char *tc = shaderToolchainVersion();
  char num[64];
  Sha s; shaInit(&s);
  shaAddStr(&s, "XN_AUTO_PRECOMPILE_FP_V1\n");
  shaAddStr(&s, "gpuc="); shaAddStr(&s, XN_GPUC_BUILD_ID); shaAddStr(&s, "\n");
  shaAddStr(&s, "msc="); shaAddStr(&s, XN_MSC_BUILD_ID); shaAddStr(&s, "\n");
  snprintf(num, sizeof num, "stage_cache_ver=%u\nbase_flags=%08x\n", (unsigned)STAGE_CACHE_VER, base_flags);
  shaAddStr(&s, num);
  shaAddStr(&s, "toolchain="); shaAddStr(&s, tc ? tc : ""); shaAddStr(&s, "\n");
  shaAddStr(&s, "shader_fp="); shaAddStr(&s, shader_fp); shaAddStr(&s, "\n");
  // R86-31: hash the resolved value (unset/empty = production default), so a zero-env process matches a cache
  // stamped with the explicit astra63 profile.
  const char *const envs[][2] = {
    {"XNATIVE_GPUC2", gpuc2Mode()},
    {"XNATIVE_MSC_CS", mscMode(SHADER_STAGE_COMPUTE)},
    {"XNATIVE_MSC_PS", mscMode(SHADER_STAGE_PIXEL)},
    {"XNATIVE_MSC_VS", mscMode(SHADER_STAGE_VERTEX)},
    {"XNATIVE_MSC_MESH", mscMode(SHADER_STAGE_MESH)},
  };
  for (size_t i = 0; i < sizeof envs / sizeof envs[0]; i++) {
    shaAddStr(&s, envs[i][0]); shaAddStr(&s, "="); shaAddStr(&s, envs[i][1]); shaAddStr(&s, "\n");
  }
  uint8_t dig[32]; shaEnd(&s, dig);
  hexEncode32(out_hex, dig);
}

static int pcStampPath(const char *cache_dir, char *out, size_t cap) {
  int n = snprintf(out, cap, "%s/precompile_stamp.json", cache_dir);
  return n >= 0 && (size_t)n < cap;
}

// The slot facts (which view formats each shader is really bound with) that the pack's rows were measured with. A fixed-format
// stage (.st.classes) is built from them during the precompile, and most pack rows fit only such a stage. They are part of the
// program, so that they cannot get lost. XNATIVE_MSC_SLOT_FACTS=<file> takes another list, =0 none.
__asm__(".section __TEXT,__const\n.globl _xn_slot_facts_beg\n_xn_slot_facts_beg:\n.incbin \"src/gfx/slot_facts.tsv\"\n"
        ".globl _xn_slot_facts_end\n_xn_slot_facts_end:\n.byte 0\n.text\n");
extern const char xn_slot_facts_beg[], xn_slot_facts_end[];
// The lines behind this mark count only with XNATIVE_HEAVY=1. Then they stand first, because the first line for a shader counts and one of them corrects a line above the mark. Without the switch the text is version 73's, byte for byte.
#define XN_FACTS_MARK "\n# only with XNATIVE_HEAVY=1"
static const char *g_facts; static size_t g_facts_n;
static void slotFactsText(void) {
  const size_t all = (size_t)(xn_slot_facts_end - xn_slot_facts_beg);
  const char *mark = memmem(xn_slot_facts_beg, all, XN_FACTS_MARK, strlen(XN_FACTS_MARK));
  if (!mark) { fprintf(stderr, "[SLOT_FACTS] !!! no mark for XNATIVE_HEAVY in the list: NONE of its lines count\n"); g_facts = "#\n"; g_facts_n = 2u; return; }
  const size_t own = (size_t)(mark + 1 - xn_slot_facts_beg);
  char *both = xnHeavyOn() ? malloc(all) : NULL;
  g_facts = xn_slot_facts_beg; g_facts_n = own;
  if (!both) return;
  memcpy(both, mark + 1, all - own);
  memcpy(both + (all - own), xn_slot_facts_beg, own);
  g_facts = both; g_facts_n = all;
}
static pthread_once_t g_facts_once = PTHREAD_ONCE_INIT;
// XNATIVE_LEARN_FACTS=1 (off by default): a shader nobody recorded gets its facts from this computer's own games.
//   in play    msc_bind_stage samples 14 binds of every stage in its general form and execNbLearn* keeps what held in all of them, in <cache>/learned_facts.tsv
//   building   the shader build reads that list behind the built-in one (the first line for a shader counts) and makes the missing .st.classes files
//   next start loadClassPipelines finds them as it finds all others; the bind checks every fact, so a wrong line costs time and never a pixel
// Nothing is translated during play, and a changed list does not make the build start by itself: slotFactsFingerprint leaves it out.
static char *g_learned; static size_t g_learned_n;   // the built-in list and the learned one behind it
static pthread_once_t g_learned_once = PTHREAD_ONCE_INIT;
static int learnedPath(char *out, size_t cap) {
  const char *on = getenv("XNATIVE_LEARN_FACTS");
  if (!on || strcmp(on, "1") || !gfxStageCacheIsEnabled()) return 0;
  const int n = snprintf(out, cap, "%s/../learned_facts.tsv", g_sc_dir);
  return n > 0 && (size_t)n < cap;
}
static void learnedRead(void) {
  char path[1100];
  struct stat st;
  FILE *f = learnedPath(path, sizeof path) ? fopen(path, "r") : NULL;
  if (!f) return;
  const size_t own = g_facts_n;
  if (!fstat(fileno(f), &st) && st.st_size > 0 && st.st_size < (64 << 20) && (g_learned = malloc(own + (size_t)st.st_size))) {
    memcpy(g_learned, g_facts, own);
    g_learned_n = own + fread(g_learned + own, 1, (size_t)st.st_size, f);
  }
  fclose(f);
}
extern uint32_t execNbLearnInto(const char *path);   // exec_native_bind.c
void gfxLearnStart(void) {
  char path[1100];
  if (learnedPath(path, sizeof path)) fprintf(stderr, "[LEARN_FACTS] on, %u shaders known: %s\n", execNbLearnInto(path), path);
}
static FILE *slotFactsOpenEx(int with_learned) {
  const char *f = getenv("XNATIVE_MSC_SLOT_FACTS"), *on = getenv("XNATIVE_FIXED_SHADERS");
  if ((f && !strcmp(f, "0")) || (on && !strcmp(on, "0"))) return NULL;
  if (f && *f) return fopen(f, "r");
  pthread_once(&g_facts_once, slotFactsText);
  if (with_learned) {
    pthread_once(&g_learned_once, learnedRead);
    if (g_learned) return fmemopen(g_learned, g_learned_n, "r");
  }
  return fmemopen((void *)(uintptr_t)g_facts, g_facts_n, "r");
}
static FILE *slotFactsOpen(void) { return slotFactsOpenEx(1); }
// Versions with fixed formats also in a game without a pack: only with XNATIVE_HEAVY=1 or a list this computer learned.
static int factsWithoutPack(void) { char path[1024]; return xnHeavyOn() || learnedPath(path, sizeof path); }
// SHA-256 of the facts a precompile with this pack uses; "none" without facts.
static void slotFactsFingerprint(const char *pack_sha, char out_hex[65]) {
  snprintf(out_hex, 65, "none");
  FILE *f = strcmp(pack_sha, "none") || factsWithoutPack() ? slotFactsOpenEx(0) : NULL;
  if (!f) return;
  Sha sh; shaInit(&sh);
  uint8_t buf[16384], dig[32];
  for (size_t r; (r = fread(buf, 1, sizeof buf, f)) > 0;) shaAdd(&sh, buf, r);
  fclose(f);
  shaEnd(&sh, dig);
  hexEncode32(out_hex, dig);
}

// R86-36: pack.json pins every .metallib (sha256), stock_sha256, abi_sha256 and rb_slot_mark of the pack, so its digest
// changes with any pack content change. Hashing it is pure file I/O (the launcher uses it with no Metal device).
int gfxShaderPackFingerprint(const char *shader_pack_dir, char out_hex[65]) {
  out_hex[0] = '\0';
  if (!shader_pack_dir || !*shader_pack_dir) { snprintf(out_hex, 65, "none"); return 1; }
  char path[1100];
  int n = snprintf(path, sizeof path, "%s/%s", shader_pack_dir, xnPackFile(shader_pack_dir));
  if (n < 0 || (size_t)n >= sizeof path) return 0;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > (64 << 20)) { close(fd); return 0; }
  Sha sh; shaInit(&sh);
  uint8_t buf[16384];
  off_t got = 0;
  for (;;) {
    ssize_t r = read(fd, buf, sizeof buf);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    shaAdd(&sh, buf, (size_t)r);
    got += r;
  }
  close(fd);
  if (got != st.st_size) return 0;
  uint8_t dig[32]; shaEnd(&sh, dig);
  hexEncode32(out_hex, dig);
  return 1;
}

int gfxPrecompileWriteStamp(const char *cache_dir, const char *worklist_path, uint64_t worklist_bytes,
                            uint32_t expected, uint32_t compiled, uint32_t refused, uint32_t failed) {
  return gfxPrecompileWriteStampEx(cache_dir, worklist_path, worklist_bytes, expected, compiled, refused, failed, NULL);
}

// R86-41: built-in worklist candidates in <cache_dir>, highest priority first (see gfx_front.h).
enum { PC_BUILTIN_WL_N = 3 };
static const char *const kPcBuiltinWl[PC_BUILTIN_WL_N] = {"worklist.xnw", "worklist_prewarm.xnw", "worklist_combined.xnw"};
// Rank of a stamp's worklist_path by basename among kPcBuiltinWl, -1 when it is none of them (or absent).
static int pcBuiltinWlRank(const char *path) {
  if (!path || !*path) return -1;
  const char *b = strrchr(path, '/');
  b = b ? b + 1 : path;
  for (int i = 0; i < PC_BUILTIN_WL_N; i++)
    if (!strcmp(b, kPcBuiltinWl[i])) return i;
  return -1;
}

// R86-41: wl_path (optional, NULL = not wanted): the stamp's "worklist_path" ("" when absent or longer than wl_cap - 1).
static int pcReadStamp(const char *stamp_path, char gpuc_id[65], char msc_id[65], char fp[65], uint32_t *stage_ver,
                       char pack_sha[65], int *stock_covered, char *wl_path, size_t wl_cap, char *facts_sha);
int gfxPrecompileWriteStampEx(const char *cache_dir, const char *worklist_path, uint64_t worklist_bytes,
                              uint32_t expected, uint32_t compiled, uint32_t refused, uint32_t failed,
                              const char *shader_pack_dir) {
  if (!cache_dir || !*cache_dir) return 0;
  char path[1024], tmp_path[1100], fp[65], pack_sha[65];
  if (!pcStampPath(cache_dir, path, sizeof path)) return 0;
  if (!gfxShaderPackFingerprint(shader_pack_dir, pack_sha)) return 0;
  char facts_sha[65];
  slotFactsFingerprint(pack_sha, facts_sha);
  const int has_pack = strcmp(pack_sha, "none") != 0;
  // stock_covered: a pack-less precompile covers stock. A pack precompile builds a packed graphics pipeline INSTEAD of
  // its stock one, so it inherits coverage only from a prior stamp of the same compiler identity that had it.
  int stock_covered = !has_pack;
  if (has_pack) {
    char pg[65], pm[65], pf[65], pp[65], cf[65], pw[1024]; uint32_t pv = 0; int psc = 0;
    gfxCurrentAutoPrecompileFp(cf);
    // R86-41: ... and not across two different built-in worklists (a pack precompile of worklist.xnw on a stamp that
    // covered worklist_prewarm.xnw leaves the stock pipelines of its extra records unbuilt).
    const int new_rank = pcBuiltinWlRank(worklist_path);
    if (pcReadStamp(path, pg, pm, pf, &pv, pp, &psc, pw, sizeof pw, NULL) && !strcmp(pg, XN_GPUC_BUILD_ID) &&
        !strcmp(pm, XN_MSC_BUILD_ID) && pv == STAGE_CACHE_VER && !strcmp(pf, cf) &&
        !(pcBuiltinWlRank(pw) >= 0 && new_rank >= 0 && pcBuiltinWlRank(pw) != new_rank))
      stock_covered = psc;
  }
  int tn = snprintf(tmp_path, sizeof tmp_path, "%s.tmp.XXXXXX", path);
  if (tn < 0 || (size_t)tn >= sizeof tmp_path) return 0;
  gfxCurrentAutoPrecompileFp(fp);
  int fd = mkostemp(tmp_path, O_CLOEXEC);
  if (fd < 0) return 0;
  (void)fchmod(fd, 0644);
  FILE *f = fdopen(fd, "wb");
  if (!f) { close(fd); unlink(tmp_path); return 0; }
  fputs("{\n  \"version\": 1,\n", f);
  fputs("  \"gpuc_build_id\": ", f); jsonWriteStr(f, XN_GPUC_BUILD_ID); fputs(",\n", f);
  fputs("  \"msc_build_id\": ", f); jsonWriteStr(f, XN_MSC_BUILD_ID); fputs(",\n", f);
  fprintf(f, "  \"stage_cache_ver\": %u,\n", (unsigned)STAGE_CACHE_VER);
  fputs("  \"auto_fingerprint\": ", f); jsonWriteStr(f, fp); fputs(",\n", f);
  fputs("  \"pack_sha256\": ", f); jsonWriteStr(f, pack_sha); fputs(",\n", f);
  fputs("  \"facts_sha256\": ", f); jsonWriteStr(f, facts_sha); fputs(",\n", f);
  fputs("  \"pack_dir\": ", f); jsonWriteStr(f, has_pack ? shader_pack_dir : ""); fputs(",\n", f);
  fprintf(f, "  \"stock_covered\": %s,\n", stock_covered ? "true" : "false");
  fputs("  \"worklist_path\": ", f); jsonWriteStr(f, worklist_path ? worklist_path : ""); fputs(",\n", f);
  fprintf(f, "  \"worklist_bytes\": %llu,\n", (unsigned long long)worklist_bytes);
  fprintf(f, "  \"expected_count\": %u,\n  \"compiled_count\": %u,\n  \"refused_count\": %u,\n  \"failed_count\": %u\n}\n",
          expected, compiled, refused, failed);
  int ok = !ferror(f) && fflush(f) == 0;
  if (fclose(f) != 0) ok = 0;
  if (ok && rename(tmp_path, path) != 0) ok = 0;
  if (!ok) unlink(tmp_path);
  return ok;
}

// Minimal strict JSON reader for the stamp: validates the whole document (fail-closed on truncation / junk) and
// extracts the top-level identity fields.
typedef struct { const char *p, *end; } PcJs;
static void pcWs(PcJs *j) { while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++; }
// Parses a string; copies up to cap-1 raw (unescaped) bytes into out when out != NULL. Returns the byte length or -1.
static long pcStr(PcJs *j, char *out, size_t cap) {
  if (j->p >= j->end || *j->p != '"') return -1;
  j->p++;
  long n = 0;
  while (j->p < j->end) {
    unsigned char c = (unsigned char)*j->p++;
    if (c == '"') { if (out && cap) out[(size_t)n < cap ? (size_t)n : cap - 1] = '\0'; return n; }
    if (c < 0x20u) return -1;
    if (c == '\\') {
      if (j->p >= j->end) return -1;
      char e = *j->p++;
      if (e == 'u') {
        for (int k = 0; k < 4; k++) {
          if (j->p >= j->end || !isxdigit((unsigned char)*j->p)) return -1;
          j->p++;
        }
        c = '?';
      } else if (e == '"' || e == '\\' || e == '/') c = (unsigned char)e;
      else if (e == 'b' || e == 'f' || e == 'n' || e == 'r' || e == 't') c = ' ';
      else return -1;
    }
    if (out && (size_t)n + 1 < cap) out[n] = (char)c;
    n++;
  }
  return -1;
}
static int pcNum(PcJs *j, double *out) {
  const char *s = j->p;
  if (j->p < j->end && *j->p == '-') j->p++;
  if (j->p >= j->end || !isdigit((unsigned char)*j->p)) return 0;
  if (*j->p == '0') j->p++;
  else while (j->p < j->end && isdigit((unsigned char)*j->p)) j->p++;
  if (j->p < j->end && *j->p == '.') {
    j->p++;
    if (j->p >= j->end || !isdigit((unsigned char)*j->p)) return 0;
    while (j->p < j->end && isdigit((unsigned char)*j->p)) j->p++;
  }
  if (j->p < j->end && (*j->p == 'e' || *j->p == 'E')) {
    j->p++;
    if (j->p < j->end && (*j->p == '+' || *j->p == '-')) j->p++;
    if (j->p >= j->end || !isdigit((unsigned char)*j->p)) return 0;
    while (j->p < j->end && isdigit((unsigned char)*j->p)) j->p++;
  }
  char buf[64];
  size_t n = (size_t)(j->p - s);
  if (n >= sizeof buf) return 0;
  memcpy(buf, s, n); buf[n] = '\0';
  if (out) *out = strtod(buf, NULL);
  return 1;
}
static int pcLit(PcJs *j, const char *lit) {
  size_t n = strlen(lit);
  if ((size_t)(j->end - j->p) < n || memcmp(j->p, lit, n) != 0) return 0;
  j->p += n;
  return 1;
}
static int pcValue(PcJs *j, int depth) {
  if (depth > 32) return 0;
  pcWs(j);
  if (j->p >= j->end) return 0;
  char c = *j->p;
  if (c == '"') return pcStr(j, NULL, 0) >= 0;
  if (c == '{' || c == '[') {
    const char close = c == '{' ? '}' : ']';
    j->p++;
    pcWs(j);
    if (j->p < j->end && *j->p == close) { j->p++; return 1; }
    for (;;) {
      if (c == '{') {
        pcWs(j);
        if (pcStr(j, NULL, 0) < 0) return 0;
        pcWs(j);
        if (j->p >= j->end || *j->p != ':') return 0;
        j->p++;
      }
      if (!pcValue(j, depth + 1)) return 0;
      pcWs(j);
      if (j->p >= j->end) return 0;
      if (*j->p == ',') { j->p++; continue; }
      if (*j->p == close) { j->p++; return 1; }
      return 0;
    }
  }
  if (c == 't') return pcLit(j, "true");
  if (c == 'f') return pcLit(j, "false");
  if (c == 'n') return pcLit(j, "null");
  return pcNum(j, NULL);
}

int gfxPrecompileReadStamp(const char *stamp_path, char gpuc_id[65], char msc_id[65], char fp[65], uint32_t *stage_ver) {
  char pack_sha[65]; int sc = 0;
  return gfxPrecompileReadStampEx(stamp_path, gpuc_id, msc_id, fp, stage_ver, pack_sha, &sc);
}

int gfxPrecompileReadStampEx(const char *stamp_path, char gpuc_id[65], char msc_id[65], char fp[65], uint32_t *stage_ver,
                             char pack_sha[65], int *stock_covered) {
  return pcReadStamp(stamp_path, gpuc_id, msc_id, fp, stage_ver, pack_sha, stock_covered, NULL, 0, NULL);
}
static int pcReadStamp(const char *stamp_path, char gpuc_id[65], char msc_id[65], char fp[65], uint32_t *stage_ver,
                       char pack_sha[65], int *stock_covered, char *wl_path, size_t wl_cap, char *facts_sha) {
  if (wl_path && wl_cap) wl_path[0] = '\0';
  if (facts_sha) snprintf(facts_sha, 65, "none");
  gpuc_id[0] = msc_id[0] = fp[0] = '\0';
  *stage_ver = 0;
  snprintf(pack_sha, 65, "none");
  *stock_covered = 1;
  int have_pack = 0, have_sc = 0, sc_val = 0;
  int fd = open(stamp_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 65536) { close(fd); return 0; }
  size_t len = (size_t)st.st_size;
  char *buf = malloc(len);
  if (!buf) { close(fd); return 0; }
  size_t got = 0;
  while (got < len) {
    ssize_t r = read(fd, buf + got, len - got);
    if (r <= 0) break;
    got += (size_t)r;
  }
  close(fd);
  if (got != len) { free(buf); return 0; }
  PcJs j = {buf, buf + len};
  int ok = 0, have_ver = 0, have_g = 0, have_m = 0, have_f = 0, have_s = 0;
  double version = 0.0;
  pcWs(&j);
  if (j.p >= j.end || *j.p != '{') goto out;
  j.p++;
  pcWs(&j);
  if (j.p < j.end && *j.p == '}') goto out;   // empty object: no identity
  for (;;) {
    char key[64];
    pcWs(&j);
    if (pcStr(&j, key, sizeof key) < 0) goto out;
    pcWs(&j);
    if (j.p >= j.end || *j.p != ':') goto out;
    j.p++;
    pcWs(&j);
    char *dst = !strcmp(key, "gpuc_build_id") ? gpuc_id : !strcmp(key, "msc_build_id") ? msc_id
              : !strcmp(key, "auto_fingerprint") ? fp : NULL;
    if (dst) {
      long n = pcStr(&j, dst, 65);
      if (n <= 0 || n > 64) goto out;
      if (dst == gpuc_id) have_g = 1; else if (dst == msc_id) have_m = 1; else have_f = 1;
    } else if (!strcmp(key, "pack_sha256")) {   // R86-36 (optional): "none" or 64 hex
      long n = pcStr(&j, pack_sha, 65);
      if (n <= 0 || n > 64) goto out;
      have_pack = 1;
    } else if (!strcmp(key, "facts_sha256") && facts_sha) {   // optional: absent = "none"
      long n = pcStr(&j, facts_sha, 65);
      if (n <= 0 || n > 64) goto out;
    } else if (!strcmp(key, "worklist_path") && wl_path && wl_cap) {   // R86-41 (optional): which worklist it covered
      long n = pcStr(&j, wl_path, wl_cap);
      if (n < 0) goto out;
      if ((size_t)n >= wl_cap) wl_path[0] = '\0';   // too long to compare: treated as absent
    } else if (!strcmp(key, "stock_covered")) {   // R86-36 (optional) boolean
      if (pcLit(&j, "true")) sc_val = 1;
      else if (pcLit(&j, "false")) sc_val = 0;
      else goto out;
      have_sc = 1;
    } else if (!strcmp(key, "version") || !strcmp(key, "stage_cache_ver")) {
      double v = 0.0;
      if (!pcNum(&j, &v) || v < 0.0 || v > 4294967295.0 || v != (double)(uint32_t)v) goto out;
      if (key[0] == 'v') { version = v; have_ver = 1; }
      else { *stage_ver = (uint32_t)v; have_s = 1; }
    } else if (!pcValue(&j, 1)) {
      goto out;
    }
    pcWs(&j);
    if (j.p >= j.end) goto out;
    if (*j.p == ',') { j.p++; continue; }
    if (*j.p == '}') { j.p++; break; }
    goto out;
  }
  pcWs(&j);
  ok = j.p == j.end && have_ver && version == 1.0 && have_g && have_m && have_f && have_s;
  if (!have_pack) snprintf(pack_sha, 65, "none");
  *stock_covered = have_sc ? sc_val : !strcmp(pack_sha, "none");
out:
  free(buf);
  if (!ok) {
    gpuc_id[0] = msc_id[0] = fp[0] = '\0'; *stage_ver = 0; snprintf(pack_sha, 65, "none"); *stock_covered = 0;
    if (wl_path && wl_cap) wl_path[0] = '\0';
  }
  return ok;
}

static int pcUsableWorklist(const char *path, uint64_t *bytes) {
  struct stat st;
  if (!path || !*path || stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) return 0;
  if (access(path, R_OK) != 0) return 0;
  *bytes = (uint64_t)st.st_size;
  return 1;
}

int gfxPrecompileCheck(const char *cache_dir, const char *override_worklist, XnPrecompileCheck *out) {
  return gfxPrecompileCheckEx(cache_dir, override_worklist, NULL, out);
}

static void pcWarnBadSlotFacts(void) {
  FILE *f = slotFactsOpen();
  const char *e = getenv("XNATIVE_MSC_SLOT_FACTS");
  if (f) fclose(f);
  else if (e && *e && access(e, R_OK) != 0 && strcmp(e, "0"))
    fprintf(stderr, "[PRECOMPILE] WARN: XNATIVE_MSC_SLOT_FACTS=%s is unreadable (%s): the faster shader versions are NOT built\n", e, strerror(errno));
}

int gfxPrecompileCheckEx(const char *cache_dir, const char *override_worklist, const char *shader_pack_dir,
                         XnPrecompileCheck *out) {
  if (!out) return -1;
  memset(out, 0, sizeof *out);
  if (!cache_dir || !*cache_dir) return -1;
  if (shader_pack_dir && *shader_pack_dir) {
    int n = snprintf(out->shader_pack_dir, sizeof out->shader_pack_dir, "%s", shader_pack_dir);
    if (n < 0 || (size_t)n >= sizeof out->shader_pack_dir) return -1;
    pcWarnBadSlotFacts();
  }
  const int pack_ok = gfxShaderPackFingerprint(out->shader_pack_dir, out->cur_pack_sha);
  snprintf(out->cur_gpuc_id, sizeof out->cur_gpuc_id, "%s", XN_GPUC_BUILD_ID);
  snprintf(out->cur_msc_id, sizeof out->cur_msc_id, "%s", XN_MSC_BUILD_ID);
  out->cur_stage_ver = STAGE_CACHE_VER;
  gfxCurrentAutoPrecompileFp(out->cur_fp);
  if (!pcStampPath(cache_dir, out->stamp_path, sizeof out->stamp_path)) return -1;

  // R86-41: the full session worklist (worklist.xnw: every pipeline any play built, appended each session) before the
  // short benchmark lists. interactive_play_r86_40: worklist_prewarm.xnw (2821 records) won while worklist.xnw held
  // 8249, including all 35 compute pipelines that froze open-world driving for 3.5-11.7 s at their first Dispatch.
  char cand[4][1024] = {{0}};
  int nc = 0;
  if (override_worklist && *override_worklist) snprintf(cand[nc++], sizeof cand[0], "%s", override_worklist);
  for (int i = 0; i < PC_BUILTIN_WL_N; i++) snprintf(cand[nc++], sizeof cand[0], "%s/%s", cache_dir, kPcBuiltinWl[i]);
  int picked = -1;
  for (int i = 0; i < nc && picked < 0; i++) {
    if (pcUsableWorklist(cand[i], &out->worklist_bytes)) picked = i;
  }
  if (picked < 0) {
    out->worklist_bytes = 0;
    out->need = XN_PC_NO_WORKLIST;
    return 0;
  }
  snprintf(out->worklist_path, sizeof out->worklist_path, "%s", cand[picked]);

  char prev_wl[1024], prev_facts[65], cur_facts[65];
  if (!pcReadStamp(out->stamp_path, out->prev_gpuc_id, out->prev_msc_id, out->prev_fp, &out->prev_stage_ver,
                   out->prev_pack_sha, &out->prev_stock_covered, prev_wl, sizeof prev_wl, prev_facts)) {
    out->need = XN_PC_NO_STAMP;
    snprintf(out->reason, sizeof out->reason, "no valid precompile stamp");
    return 0;
  }
  const int same_compiler = !strcmp(out->prev_gpuc_id, out->cur_gpuc_id) && !strcmp(out->prev_msc_id, out->cur_msc_id) &&
                            out->prev_stage_ver == out->cur_stage_ver && !strcmp(out->prev_fp, out->cur_fp);
  if (!same_compiler) {
    out->need = XN_PC_STALE_COMPILER;
    snprintf(out->reason, sizeof out->reason, "shader compiler changed");
    return 0;
  }
  // R86-36: the pack is its own stamp field (auto_fingerprint never covers it).
  if (!pack_ok) {
    out->need = XN_PC_STALE_PACK;
    snprintf(out->reason, sizeof out->reason, "shader pack.json unreadable");
  } else if (!strcmp(out->cur_pack_sha, "none") && !out->prev_stock_covered) {
    out->need = XN_PC_STALE_PACK;
    snprintf(out->reason, sizeof out->reason, "shader pack removed (stock pipelines not precompiled)");
  } else if (strcmp(out->cur_pack_sha, "none") != 0 && strcmp(out->cur_pack_sha, out->prev_pack_sha) != 0) {
    out->need = XN_PC_STALE_PACK;
    snprintf(out->reason, sizeof out->reason, "shader pack changed (%.8s -> %.8s)", out->prev_pack_sha, out->cur_pack_sha);
  } else if (slotFactsFingerprint(out->cur_pack_sha, cur_facts), strcmp(cur_facts, prev_facts) != 0) {
    out->need = XN_PC_STALE_PACK;
    snprintf(out->reason, sizeof out->reason, "faster shader versions changed (%.8s -> %.8s)", prev_facts, cur_facts);
  } else {
    out->need = XN_PC_FRESH;
  }
  // R86-41: a stamp that covered only a lower-priority built-in worklist (e.g. worklist_prewarm.xnw) does not cover the
  // one picked now (worklist.xnw): precompile it (incremental: what the stamp covered is archive hits). Growth of the
  // same worklist never invalidates (its new records were built, and archived, by the plays that appended them).
  if (out->need == XN_PC_FRESH && picked >= (nc - PC_BUILTIN_WL_N)) {
    const int pick_rank = picked - (nc - PC_BUILTIN_WL_N);
    const int prev_rank = pcBuiltinWlRank(prev_wl);
    if (prev_rank > pick_rank) {
      out->need = XN_PC_STALE_WORKLIST;
      snprintf(out->reason, sizeof out->reason, "stamp covers %s only, %s is preferred", kPcBuiltinWl[prev_rank],
               kPcBuiltinWl[pick_rank]);
    }
  }
  return 0;
}

// Serialized, monotonic progress reporting for gfxWorklistPrecompileEx.
typedef struct WlProgS {
  XnPrecompileProgressFn cb;
  void *ud;
  pthread_mutex_t mu;
  uint64_t t0_ns;
  uint32_t total, jobs;
  const _Atomic uint32_t *done, *ok, *refused, *fail;
  int sealed;   // manifest + stamp written
  _Atomic uint32_t snap[4];   // final done/ok/refused/fail once the run's WlCtx is gone
} WlProg;
static void wlReport(struct WlProgS *pg, XnPrecompilePhase phase) {
  if (!pg->cb) return;
  pthread_mutex_lock(&pg->mu);
  XnPrecompileProgress p = {
    .phase = phase, .total = pg->total, .jobs = pg->jobs,
    .done = pg->done ? atomic_load(pg->done) : 0u, .ok = pg->ok ? atomic_load(pg->ok) : 0u,
    .refused = pg->refused ? atomic_load(pg->refused) : 0u, .failed = pg->fail ? atomic_load(pg->fail) : 0u,
    .elapsed_sec = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - pg->t0_ns) / 1e9,
  };
  pg->cb(&p, pg->ud);
  pthread_mutex_unlock(&pg->mu);
}
static inline int wlCancelled(_Atomic int *cancel) { return cancel && atomic_load(cancel) != 0; }

static ShaderErr wlCompileStage(ShaderStage want, const uint8_t *code, size_t len, const ShaderCompileOpts *opt, ShaderOutput *so) {
  ShaderCompileOpts o2 = *opt;
  const XnHeavy *const heavy = stageAsk(want, code, len, &o2);
  pthread_once(&g_sc_once, scInit);
  const char *msc = mscMode(want);
  char sc_path[640] = "";
  if (g_sc_ok) {
    scKeyPath(msc, sc_path, want, &o2, code, len);
    if (scRead(sc_path, so)) {
      atomic_fetch_add_explicit(&g_sc_hits, 1, memory_order_relaxed);
      if (so->reflect.stage != want) {
        int got = (int)so->reflect.stage;
        shaderFree(so);
        snprintf(so->why, sizeof so->why, "shader stage mismatch (got %d, want %d)", got, (int)want);
        return SHADER_BAD_INPUT;
      }
      if (heavy) heavyTell(heavy, want, &o2, strrchr(sc_path, '/') ? strrchr(sc_path, '/') + 1 : "", 1);
      return SHADER_OK;
    }
  }
  scNoteMiss();
  ShaderErr e = compileStage(mayUseMsc(msc), code, len, &o2, NULL, so);
  if (e != SHADER_OK && (o2.flags & SHADER_OPT_RECT)) {
    shaderFree(so);
    o2.flags &= ~SHADER_OPT_RECT;
    memset(so, 0, sizeof *so);
    e = compileStage(mayUseMsc(msc), code, len, &o2, NULL, so);
    if (e == SHADER_OK && g_sc_ok) scKeyPath(msc, sc_path, want, &o2, code, len);
  }
  if (e == SHADER_OK && so->reflect.stage != want) {
    int got = (int)so->reflect.stage;
    shaderFree(so);
    snprintf(so->why, sizeof so->why, "shader stage mismatch (got %d, want %d)", got, (int)want);
    return SHADER_BAD_INPUT;
  }
  if (e == SHADER_OK && g_sc_ok && sc_path[0]) scWrite(sc_path, so);
  if (heavy && e == SHADER_OK) heavyTell(heavy, want, &o2, strrchr(sc_path, '/') ? strrchr(sc_path, '/') + 1 : "", 0);
  return e;
}

// The second form of a compute program (`facts` of its row in xn_heavy.h): the same options and the row's facts on top, in the stage cache under a key of its own. It must bind and run like the general one.
static int secondForm(const uint8_t *code, size_t len, uint32_t flags, uint32_t mask, const ShaderReflect *general, int general_abi, ShaderOutput *so) {
  const ShaderCompileOpts opt = {.flags = flags, .target_uint_mask = mask};
  if (wlCompileStage(SHADER_STAGE_COMPUTE, code, len, &opt, so) != SHADER_OK) return 0;
  const ShaderReflect *r = &so->reflect;
  if (general_abi || so->msc_abi || r->simd_width != general->simd_width || r->user_words != general->user_words || r->wave64_cross_half != general->wave64_cross_half || r->atomic64 != general->atomic64 ||
      r->bind_nslots != general->bind_nslots || memcmp(r->bind_plan_digest, general->bind_plan_digest, sizeof r->bind_plan_digest) || memcmp(r->group, general->group, sizeof r->group) ||
      memcmp(r->guest_group, general->guest_group, sizeof r->guest_group)) {
    snprintf(so->why, sizeof so->why, "it binds or runs another way than the general form");
    return 0;
  }
  return 1;
}
// The game's side: on a thread of its own, one after the other, behind a pipeline that is there already. Until it is done the general form runs, and if it fails that stays so.
typedef struct { Exec *exec; ExecHandle h; uint64_t guest; uint32_t flags, mask; int abi; ShaderReflect r; size_t len; uint8_t code[]; } SecondJob;
static void secondRun(void *arg) {
  SecondJob *const j = arg;
  ShaderOutput so = {0};
  char why[160] = "";
  if (!secondForm(j->code, j->len, j->flags, j->mask, &j->r, j->abi, &so)) snprintf(why, sizeof why, "%.159s", so.why[0] ? so.why : "not translated");
  else if (!execPipelineSecondForm(j->exec, j->h, j->guest, so.ir_bytes, so.ir_len, j->r.group, j->r.simd_width, why) && !why[0]) snprintf(why, sizeof why, "no pipeline");
  if (why[0]) fprintf(stderr, "[FORM_FACTS] %016llx: NO second form, the general one stays: %s\n", (unsigned long long)j->guest, why);
  shaderFree(&so);
  free(j);
}
static dispatch_queue_t g_second_queue;
static pthread_once_t g_second_once = PTHREAD_ONCE_INIT;
static void secondQueue(void) { g_second_queue = dispatch_queue_create("xnative.second-forms", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0)); }
static void secondWait(void *none) { (void)none; }   // done when all before it are: for gfxSecondFormFile
static void secondLater(GfxDevice *d, ExecHandle h, uint64_t guest, const void *code, size_t len, const Stage *st) {
  if (__builtin_expect(!st->second, 1) || !h || !code || !len) return;
  pthread_once(&g_second_once, secondQueue);
  SecondJob *const j = malloc(sizeof *j + len);
  if (!j) return;
  *j = (SecondJob){.exec = d->exec, .h = h, .guest = guest, .flags = st->second_flags, .mask = st->second_mask | st->second, .abi = st->msc_abi != NULL, .r = st->r, .len = len};
  memcpy(j->code, code, len);
  dispatch_async_f(g_second_queue, j, secondRun);
}

// The menu's row "Smooth road near cars" without a shader pack: the time step of the bounced light once more, with our smoothing (SHADER_FORM_ROAD, road2.c), beside its pipeline (xn_road_form.inc). Nothing is translated
// before the row is 1. It runs with the general form's arguments, so both must have the same table of them. The hash of the bindings differs on purpose: it counts the reads, and the form has more of the same views.
typedef struct { Exec *exec; ExecHandle h; uint32_t flags, group[3], simd, nslots, abi_bytes; size_t len; uint8_t data[]; } RoadFormJob;   // data: the table, then the code
static void roadRun(void *arg) {
  RoadFormJob *const j = arg;
  const ShaderCompileOpts opt = {.flags = j->flags, .target_uint_mask = SHADER_FORM_ROAD};
  ShaderOutput so = {0};
  char why[160] = "";
  if (wlCompileStage(SHADER_STAGE_COMPUTE, j->data + j->abi_bytes, j->len, &opt, &so) != SHADER_OK) snprintf(why, sizeof why, "%.159s", so.why[0] ? so.why : "not translated");
  else if (!so.msc_abi || so.msc_abi_bytes != j->abi_bytes || memcmp(so.msc_abi, j->data, j->abi_bytes) || so.nbind_slots != j->nslots || memcmp(so.reflect.group, j->group, sizeof j->group) || so.reflect.simd_width != j->simd)
    snprintf(why, sizeof why, "it reads other arguments, or runs in other groups");
  else if (!execRoadForm(j->exec, j->h, so.ir_bytes, so.ir_len, j->group, j->simd, why) && !why[0]) snprintf(why, sizeof why, "no pipeline");
  fprintf(stderr, "[SMOOTH_ROAD] our own program %s%s\n", why[0] ? "is not there, THE ROW DOES NOTHING: " : "is ready", why);
  shaderFree(&so);
  free(j);
}
static void roadLater(GfxDevice *d, ExecHandle h, uint64_t guest, const void *code, size_t len, const Stage *st) {
  if (__builtin_expect(guest != 0xaadfa55da9f766d4ull, 1) || !h || !code || !len || !st->msc_abi || execHasPackedShader(d->exec, guest)) return;
  RoadFormJob *const j = malloc(sizeof *j + st->msc_abi_bytes + len);
  if (!j) return;
  *j = (RoadFormJob){.exec = d->exec, .h = h, .flags = st->asked_flags, .group = {st->r.group[0], st->r.group[1], st->r.group[2]}, .simd = st->r.simd_width, .nslots = st->nbind_slots, .abi_bytes = st->msc_abi_bytes, .len = len};
  memcpy(j->data, st->msc_abi, st->msc_abi_bytes); memcpy(j->data + st->msc_abi_bytes, code, len);
  if (!execRoadLater(h, roadRun, j)) free(j);
}

static void wlClassifyStageErr(WlItem *it, ShaderErr se, const char *stage_why) {
  const char *msg = (stage_why && stage_why[0]) ? stage_why
                    : (se == SHADER_REFUSED ? "shader refused"
                       : se == SHADER_BAD_INPUT ? "shader bad input" : "stage compile failed");
  if (se == SHADER_REFUSED && strstr(msg, "host-limit:") == NULL) {
    it->status = WL_REFUSED;
  } else {
    it->status = WL_FAILED;
  }
  snprintf(it->reason, sizeof it->reason, "%s", msg);
}

// Rebuild both linked stages from the requested options. A legacy
// fragment can consume different varyings from the MSC fragment.
static ExecHandle wlRebuild(WlCtx *w, WlItem *it, const ExecPipelineDesc *e0, uint32_t flags,
                            char failure[160]) {
  const XnWorkItemHdr *h = &it->h;
  ShaderOutput so[3]; memset(so, 0, sizeof so);
  ExecPipelineDesc e = *e0;
  ShaderErr se = SHADER_OK;
  if (h->kind == 2u) {
    ShaderCompileOpts opt = {.flags = flags};
    se = wlCompileStage(SHADER_STAGE_COMPUTE, it->blob[2], h->blob_len[2], &opt, &so[2]);
  } else {
    ShaderCompileOpts vopt = {.flags = (flags & ~SHADER_OPT_STIPPLE) | SHADER_OPT_COMPACT_ATTRS | wlVertexFlags(h)};
    if (h->kind == 0u && h->has_vfetch_map) {
      vopt.has_vfetch_map = 1;
      memcpy(vopt.vfetch_slot, h->vfetch_slot, sizeof vopt.vfetch_slot);
      memcpy(vopt.vfetch_instanced, h->vfetch_instanced, sizeof vopt.vfetch_instanced);
      memcpy(vopt.vfetch_step, h->vfetch_step, sizeof vopt.vfetch_step);
    }
    if ((flags & SHADER_OPT_STIPPLE) || (it->blob[1] && h->blob_len[1])) {
      ShaderCompileOpts popt = {.flags = flags | SHADER_OPT_COMPACT_ATTRS | SHADER_OPT_PS_RT_MASK | (isDualSourceBlend(&e) ? SHADER_OPT_DUAL_SOURCE_BLEND : 0u),
                                .target_uint_mask = h->um, .target_sint_mask = h->sm, .ps_rt_chan_mask = psLiveRtChanMask(&e)};
      se = wlCompileStage(SHADER_STAGE_PIXEL, it->blob[1], h->blob_len[1], &popt, &so[1]);
      vopt.extra_attr_mask = so[1].reflect.attr_read_a, vopt.extra_attr_l_mask = so[1].reflect.attr_read_l;
      vopt.extra_attr_h_mask = so[1].reflect.attr_read_h, vopt.attr_width_a = so[1].reflect.attr_width_a;
    }
    if (se == SHADER_OK) se = wlCompileStage(h->kind == 1u ? SHADER_STAGE_MESH : SHADER_STAGE_VERTEX, it->blob[0], h->blob_len[0], &vopt, &so[0]);
  }
  ExecHandle ph = 0;
  char why[160] = "";
  if (se == SHADER_OK) {
    e.geometry_lib = so[0].ir_bytes; e.geometry_bytes = so[0].ir_len;
    e.pixel_lib = so[1].ir_bytes; e.pixel_bytes = so[1].ir_len;
    e.compute_lib = so[2].ir_bytes; e.compute_bytes = so[2].ir_len;
    e.atomic64 = (so[0].reflect.atomic64 | so[1].reflect.atomic64 | so[2].reflect.atomic64) ? 1u : 0u;
    if (h->kind != 2u && !(flags & SHADER_OPT_NATIVE_BIND)) {
      // Match gfxPsoBuildLegacyFallback, including a possible change
      // between paired and single-lane mesh threadgroup dimensions.
      e.simd = so[0].reflect.simd_width;
      if (h->kind == 1u) memcpy(e.group, so[0].reflect.group, sizeof e.group);
      e.geom_bind_slots = e.pixel_bind_slots = NULL;
      e.ngeom_bind_slots = e.npixel_bind_slots = 0;
      e.geom_bind_plan_hash = e.pixel_bind_plan_hash = 0;
      e.geom_msc_abi = e.msc_abi = NULL;
      e.geom_msc_abi_bytes = e.msc_abi_bytes = 0;
    } else {   // R86-36: this variant's own stages' ABIs (not e0's), as the runtime variant builder attaches them
      const void *abi[3] = {so[0].msc_abi, so[1].msc_abi, so[2].msc_abi};
      const uint32_t ab[3] = {so[0].msc_abi_bytes, so[1].msc_abi_bytes, so[2].msc_abi_bytes};
      gfxPsoSetMscAbis(&e, h->kind == 2u, abi, ab);
    }
    ph = execPipeline(w->exec, &e, why);
  }
  if (!ph) {
    const char *msg = se == SHADER_OK ? why : so[2].why[0] ? so[2].why : so[1].why[0] ? so[1].why : so[0].why;
    snprintf(failure, 160, "%.159s", msg);
  }
  for (int i = 0; i < 3; i++) shaderFree(&so[i]);
  return ph;
}

// The precompile side of rtInlineRetry uses the same inline site helpers.
static ExecHandle wlRtInlineRetry(WlCtx *w, WlItem *it, const ExecPipelineDesc *e0, uint32_t flags, uint32_t idx, const char *why0) {
  char why[160] = "";
  ExecHandle ph = wlRebuild(w, it, e0, flags, why);
  fprintf(stderr, "[PRECOMPILE RT-INLINE #%u kind=%u] %s (first error: %.100s)%s%.100s\n", idx, it->h.kind,
          ph ? "built" : "NOT built: FAIL (no unchecked fallback)", why0, ph ? "" : "; inline: ", ph ? "" : why);
  return ph;
}

// A descriptor's actual format and dimensionality are only known at
// draw time. Precompile the complete legacy pair for guarded mesh views
// so the first rejected bind does not block the live render thread.
// Also warm small typed-buffer pixel programs. A typed descriptor can
// reject the MSC bind even when geometry has no guard. Bound speculative
// work to 32 slots. Large pixel fallbacks can exhaust Metal's compiler
// service and stay on the existing demand path. Never limit the primary PS.
static int wlGuardedStage(const ShaderOutput *so, int pixel) {
  if (pixel && so->nbind_slots > 32u) return 0;
  if (!so->msc_abi || so->msc_abi_bytes != sizeof(DxilAbi)) return 0;
  const DxilAbi *abi = so->msc_abi;
  if (abi->n_res_heap > DXIL_MAX_RES_HEAP) return 0;
  for (unsigned i = 0; i < abi->n_res_heap; i++) {
    unsigned kind = abi->res_heap[i].kind;
    if (kind == DX_BIND_TYPED_SRV || (!pixel && kind == DX_BIND_SRV) ||
        (kind == DX_BIND_UAV && abi->res_heap[i].atomic_u32)) return 1;
  }
  return 0;
}

// Null or incompatible image atomics require the legacy shader at dispatch.
// Build it in the same archive as the guarded MSC shader, with the legacy
// threadgroup shape and no native bind plan.
static void wlSecondForm(Exec *exec, const ExecPipelineDesc *base, const ShaderOutput *general, const uint8_t *code, size_t len, const ShaderCompileOpts *opt);
static int wlAtomicFallback(Exec *exec, const ExecPipelineDesc *base, const ShaderOutput *so,
                            const uint8_t *code, size_t len, ShaderCompileOpts opt, char why[160]) {
  if (!so->msc_abi || so->msc_abi_bytes != sizeof(DxilAbi)) return 1;
  const DxilAbi *abi = so->msc_abi;
  if (abi->n_res_heap > DXIL_MAX_RES_HEAP) {
    snprintf(why, 160, "atomic fallback: invalid MSC resource count");
    return 0;
  }
  unsigned i = 0;
  while (i < abi->n_res_heap && !(abi->res_heap[i].kind == DX_BIND_UAV && abi->res_heap[i].atomic_u32)) ++i;
  const int ray = gfxRtOwnFallback(gfxHash(code, len));   // our own version, for where the pack's does not fit
  if (i == abi->n_res_heap && !ray) return 1;

  opt.flags &= ~SHADER_OPT_NATIVE_BIND;
  ShaderOutput legacy = {0};
  ExecHandle h = 0;
  if (wlCompileStage(SHADER_STAGE_COMPUTE, code, len, &opt, &legacy) == SHADER_OK) {
    ExecPipelineDesc e = *base;
    e.compute_lib = legacy.ir_bytes;
    e.compute_bytes = legacy.ir_len;
    e.atomic64 = legacy.reflect.atomic64 ? 1u : 0u;
    e.simd = legacy.reflect.simd_width;
    memcpy(e.group, legacy.reflect.group, sizeof e.group);
    memcpy(e.guest_group, legacy.reflect.guest_group, sizeof e.guest_group);
    e.wave_split = legacy.reflect.wave64_cross_half >> 8;
    e.bind_slots = NULL;
    e.nbind_slots = 0;
    e.bind_plan_hash = 0;
    e.msc_abi = NULL;
    e.msc_abi_bytes = 0;
    h = execPipeline(exec, &e, why);
    if (h) { execReleaseAfterQueued(exec, h); wlSecondForm(exec, &e, &legacy, code, len, &opt); }
  } else {
    snprintf(why, 160, "atomic fallback: %.132s", legacy.why);
  }
  shaderFree(&legacy);
  if (!h && ray) fprintf(stderr, "[PRECOMPILE] ray shader %016llx: no version of our own: %s\n", (unsigned long long)gfxHash(code, len), why);
  return h != 0 || i == abi->n_res_heap;
}

// The precompile's side: the second form of the version just made with `opt`, in the stage cache and, with an exec, its pipeline in the archive. Nothing here is a failure of the item: the general form is there.
static void wlSecondForm(Exec *exec, const ExecPipelineDesc *base, const ShaderOutput *general, const uint8_t *code, size_t len, const ShaderCompileOpts *opt) {
  ShaderCompileOpts o = *opt;
  const XnHeavy *const row = stageAsk(SHADER_STAGE_COMPUTE, code, len, &o);
  const uint32_t facts = xnHeavyFacts(row, o.flags);
  if (!facts) return;
  ShaderOutput so = {0};
  char why[160] = "";
  if (!secondForm(code, len, opt->flags, opt->target_uint_mask | facts, &general->reflect, general->msc_abi != NULL, &so)) snprintf(why, sizeof why, "%.159s", so.why[0] ? so.why : "not translated");
  else if (exec) {
    ExecPipelineDesc e = *base;
    e.compute_lib = so.ir_bytes; e.compute_bytes = so.ir_len;
    const ExecHandle h = execPipeline(exec, &e, why);
    if (h) execReleaseAfterQueued(exec, h);
    else if (!why[0]) snprintf(why, sizeof why, "no pipeline");
  }
  fprintf(stderr, "[PRECOMPILE] %016llx: second form (passes %x) %s%s\n", (unsigned long long)row->id, facts, why[0] ? "NOT made: " : "made", why);
  shaderFree(&so);
}

static int wlBuildClassStage(const ShaderOutput *so, const uint8_t *code, size_t len,
                             const ShaderCompileOpts *opt, ShaderOutput *out_spec, char out_path[704]) {
  if (!g_sc_ok ||
      !so->msc_abi || so->msc_abi_bytes != sizeof(DxilAbi)) return 0;
  ShaderCompileOpts o2 = *opt;
  (void)stageAsk(so->reflect.stage, code, len, &o2);
  opt = &o2;
  char key[640], cpath[704];
  scKeyPath(mscMode(so->reflect.stage), key, so->reflect.stage, opt, code, len);
  snprintf(cpath, sizeof cpath, "%s.classes", key);
  ShaderOutput spec = {0};
  if (scRead(cpath, &spec) &&
      so->reflect.stage == spec.reflect.stage &&
      classCompatible(&spec, so->msc_abi, so->bind_plan_hash, so->bind_slots, so->nbind_slots)) {
    out_path[0] = '\0';   // already cached on disk; caller skips redundant scWrite
    *out_spec = spec;
    return 1;
  }
  shaderFree(&spec);
  memset(&spec, 0, sizeof spec);
  FILE *f = slotFactsOpen();
  if (!f) return 0;
  VariantProof vp = {0};
  int use = classFacts(f, classKey(so->bind_plan_hash, so->nbind_slots, gfxHash(code, len)), so->nbind_slots, so->msc_abi, &vp);
  fclose(f);
  if (!use) return 0;
  if (compileStage(1, code, len, opt, &vp, &spec) == SHADER_OK &&
      so->reflect.stage == spec.reflect.stage &&
      classCompatible(&spec, so->msc_abi, so->bind_plan_hash, so->bind_slots, so->nbind_slots)) {
    snprintf(out_path, 704, "%s", cpath);
    *out_spec = spec;
    return 1;
  }
  shaderFree(&spec);
  return 0;
}

// Tests: the options under which place 0 (the game), 1 (the precompile) or 2 (its version with fixed formats) looks for this stage's file. The code needn't be a shader, nothing is found or written.
int gfxStageAskForTest(int place, ShaderStage want, const void *code, size_t len, const ShaderCompileOpts *with, ShaderCompileOpts *asked) {
  pthread_once(&g_sc_once, scInit);
  const int ok = g_sc_ok; g_sc_ok = 1;
  memset(asked, 0, sizeof *asked); tls_asked = asked;
  ShaderOutput so; memset(&so, 0, sizeof so);
  ShaderCompileOpts o = *with; o.flags |= SHADER_OPT_ENGINE_ABI | shaderEnvFlags() | SHADER_OPT_FAST_MATH | (gfxNativeBindEnabled() ? (uint32_t)SHADER_OPT_NATIVE_BIND : 0u);
  if (place == 0) {
    GfxDevice *d = calloc(1, sizeof *d); Stage st; memset(&st, 0, sizeof st);
    if (d) { d->cfg.lazy_pso = 1; (void)stageEx(d, NULL, 0, want, &(D3D12_SHADER_BYTECODE){code, len}, NULL, with, 0, with->target_uint_mask, with->target_sint_mask, NULL, 0, 0, &st, "test"); free(d); }
  } else if (place == 1) (void)wlCompileStage(want, code, len, &o, &so);
  else {
    ShaderOutput spec; char path[704]; uint8_t abi[sizeof(DxilAbi)] = {0};
    memset(&spec, 0, sizeof spec); so.reflect.stage = want; so.msc_abi = (void *)abi; so.msc_abi_bytes = sizeof abi;
    (void)wlBuildClassStage(&so, code, len, &o, &spec, path); so.msc_abi = NULL;
  }
  tls_asked = NULL; g_sc_ok = ok;
  return asked->flags != 0u;
}

// R86-55: subst (xnPackClassSpecStages) names the stages that get a .st.classes build; the rest stay base's own because
// their pack row runs. E.g. rec 2049 (ms:3f3ccb17 + packed ps:b5d1cfb1) writes the MS .st.classes the gold row targets,
// and its hybrid alt re-applies the PS pack row.
static void wlCompileClasses(Exec *exec, const ExecPipelineDesc *base, const ShaderOutput so[3],
                             const WlItem *it, const ShaderCompileOpts *geom_opt, const ShaderCompileOpts *class_opt,
                             unsigned subst) {
  const XnWorkItemHdr *h = &it->h;
  ShaderOutput sp0 = {0}, sp1 = {0};
  char path0[704] = "", path1[704] = "";
  int got0 = 0, got1 = 0;
  ExecPipelineDesc alt = *base;
  if (h->kind == 2u) {
    if (subst & 1u) got0 = wlBuildClassStage(&so[2], it->blob[2], h->blob_len[2], class_opt, &sp0, path0);
    if (got0) {
      alt.compute_lib = sp0.ir_bytes;
      alt.compute_bytes = sp0.ir_len;
      alt.msc_abi = sp0.msc_abi;
      alt.msc_abi_bytes = sp0.msc_abi_bytes;
    }
  } else {
    if (subst & 1u)
      got0 = wlBuildClassStage(&so[0], it->blob[0], h->blob_len[0], geom_opt, &sp0, path0);
    if (subst & 2u)
      got1 = wlBuildClassStage(&so[1], it->blob[1], h->blob_len[1], class_opt, &sp1, path1);
    if (got0) {
      alt.geometry_lib = sp0.ir_bytes;
      alt.geometry_bytes = sp0.ir_len;
      alt.geom_msc_abi = sp0.msc_abi;
      alt.geom_msc_abi_bytes = sp0.msc_abi_bytes;
    }
    if (got1) {
      alt.pixel_lib = sp1.ir_bytes;
      alt.pixel_bytes = sp1.ir_len;
      alt.msc_abi = sp1.msc_abi;
      alt.msc_abi_bytes = sp1.msc_abi_bytes;
    }
  }
  if (got0 || got1) {
    // Do NOT set nb_is_specialized=1 during precompile: execPipeline treats nb_is_specialized=1
    // with XNATIVE_MSC_SLOT_CLASSES=cached as archive-only warm lookup and refuses cold compiles.
    char why[160] = "";
    ExecHandle p = execPipeline(exec, &alt, why);
    if (p) {
      if (got0 && path0[0]) scWrite(path0, &sp0);
      if (got1 && path1[0]) scWrite(path1, &sp1);
      execReleaseAfterQueued(exec, p);
    }
  }
  shaderFree(&sp0);
  shaderFree(&sp1);
}

static void wlTellSlow(uint32_t idx, uint32_t kind, uint8_t *const blob[3], const uint32_t len[3], const ShaderCompileOpts *geom, const ShaderCompileOpts *other, double seconds) {
  static const char *const name[3] = {"geometry", "pixel", "compute"};
  for (int i = 0; i < 3; i++) {
    if (!blob[i] || !len[i] || (kind == 2u) != (i == 2)) continue;
    const ShaderStage want = i == 2 ? SHADER_STAGE_COMPUTE : i ? SHADER_STAGE_PIXEL : kind == 1u ? SHADER_STAGE_MESH : SHADER_STAGE_VERTEX;
    ShaderCompileOpts o = i ? *other : *geom;
    char path[640] = "";
    (void)stageAsk(want, blob[i], len[i], &o);
    if (g_sc_ok) scKeyPath(mscMode(want), path, want, &o, blob[i], len[i]);
    fprintf(stderr, "[PRECOMPILE LONG #%u] %.1f s %s %016llx %s\n", idx, seconds, name[i], (unsigned long long)gfxHash(blob[i], len[i]), path[0] ? path : "-");
  }
}
// Names a pipeline while it is still in Apple's compiler: a build ahead that is cut off after its time never comes to the line at the end, and that is the one that matters.
static void *wlWatch(void *arg) {
  WlCtx *w = arg;
  while (!atomic_load(&w->watch_end)) {
    usleep(250000);
    pthread_mutex_lock(&w->busy_mu);
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (uint32_t i = 0; i < w->nbusy; i++) {
      WlBusy *b = &w->busy[i];
      if (!b->since || b->told || now - b->since < 15000000000ull) continue;
      b->told = 1;
      const WlItem *it = &w->items[b->idx];
      wlTellSlow(b->idx, it->h.kind, it->blob, it->h.blob_len, &b->geom, &b->other, (double)(now - b->since) / 1e9);
    }
    pthread_mutex_unlock(&w->busy_mu);
  }
  return NULL;
}
static void wlBusySet(WlCtx *w, uint32_t slot, uint64_t since, uint32_t idx, const ShaderCompileOpts *geom, const ShaderCompileOpts *other) {
  if (!w->busy || slot >= w->nbusy) return;
  pthread_mutex_lock(&w->busy_mu);
  WlBusy *b = &w->busy[slot];
  b->since = since; b->idx = idx; b->told = 0;
  if (since) b->geom = *geom, b->other = *other;
  pthread_mutex_unlock(&w->busy_mu);
}
static void *wlWorker(void *arg) {
  WlCtx *w = arg;
  const uint32_t slot = atomic_fetch_add(&w->next_busy, 1u);
  uint32_t base_flags = w->base_flags;
  for (;;) {
    if (w->cancel && atomic_load(w->cancel)) break;
    uint32_t idx = atomic_fetch_add(&w->next, 1);
    if (idx >= w->count) break;
    WlItem *it = &w->items[idx];
    const XnWorkItemHdr *h = &it->h;
    ExecPipelineDesc e = {0};
    {   // R86-36: as lazy PSO creation does
      const void *gb[3] = {it->blob[0], it->blob[1], it->blob[2]};
      const size_t gl[3] = {h->blob_len[0], h->blob_len[1], h->blob_len[2]};
      gfxPsoSetGuestHashes(&e, gb, gl);
    }
    e.simd = h->desc.simd; memcpy(e.group, h->desc.group, 12); e.mesh = h->desc.mesh;
    e.targets = h->desc.targets; memcpy(e.format, h->desc.format, sizeof e.format);
    e.depth_format = h->desc.depth_format; e.samples = h->desc.samples;
    memcpy(e.blend, h->desc.blend, sizeof e.blend); memcpy(e.depth, h->desc.depth, sizeof e.depth);
    memcpy(e.stencil_front, h->desc.stencil_front, 4); memcpy(e.stencil_back, h->desc.stencil_back, 4);
    memcpy(e.write_mask, h->desc.write_mask, sizeof e.write_mask); e.strip_cut = h->desc.strip_cut;
    ShaderCompileOpts class_opt = {0}, geom_opt = {0};
    uint64_t t_item0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    ShaderOutput so[3]; memset(so, 0, sizeof so);
    int ok = 1;
    if (h->kind == 2u) {
      if (!it->blob[2] || !h->blob_len[2]) {
        ok = 0;
        it->status = WL_FAILED;
        snprintf(it->reason, sizeof it->reason, "missing compute shader blob");
      } else {
        ShaderCompileOpts opt = {.flags = base_flags};
        class_opt = opt;
        ShaderErr se = wlCompileStage(SHADER_STAGE_COMPUTE, it->blob[2], h->blob_len[2], &opt, &so[2]);
        if (se == SHADER_OK) {
          e.simd = so[2].reflect.simd_width;
          memcpy(e.group, so[2].reflect.group, 12);
          memcpy(e.guest_group, so[2].reflect.guest_group, 12);
          e.wave_split = so[2].reflect.wave64_cross_half >> 8;
        } else {
          ok = 0;
          wlClassifyStageErr(it, se, so[2].why);
        }
      }
    } else {
      uint32_t compact = SHADER_OPT_COMPACT_ATTRS;
      // RECT applies to vertex stages only, as stage() does at run time; on a mesh stage it would key a library the game
      // never asks for.
      ShaderCompileOpts vopt = {.flags = base_flags | compact | wlVertexFlags(h), .target_uint_mask = 0u, .target_sint_mask = 0u};
      if (h->kind == 0u && h->has_vfetch_map) {
        vopt.has_vfetch_map = 1;
        memcpy(vopt.vfetch_slot, h->vfetch_slot, sizeof vopt.vfetch_slot);
        memcpy(vopt.vfetch_instanced, h->vfetch_instanced, sizeof vopt.vfetch_instanced);
        memcpy(vopt.vfetch_step, h->vfetch_step, sizeof vopt.vfetch_step);
      }
      if (it->blob[1] && h->blob_len[1]) {
        uint32_t dsb = isDualSourceBlend(&e) ? SHADER_OPT_DUAL_SOURCE_BLEND : 0u;
        ShaderCompileOpts popt = {.flags = base_flags | compact | SHADER_OPT_PS_RT_MASK | dsb, .target_uint_mask = h->um, .target_sint_mask = h->sm,
                                  .ps_rt_chan_mask = psLiveRtChanMask(&e)};
        class_opt = popt;
        ShaderErr se = wlCompileStage(SHADER_STAGE_PIXEL, it->blob[1], h->blob_len[1], &popt, &so[1]);
        if (se == SHADER_OK) {
          vopt.extra_attr_mask = so[1].reflect.attr_read_a;
          vopt.extra_attr_l_mask = so[1].reflect.attr_read_l;
          vopt.extra_attr_h_mask = so[1].reflect.attr_read_h;
          vopt.attr_width_a = so[1].reflect.attr_width_a;
        } else {
          ok = 0;
          wlClassifyStageErr(it, se, so[1].why);
        }
      }
      if (ok) {
        if (!it->blob[0] || !h->blob_len[0]) {
          ok = 0;
          it->status = WL_FAILED;
          snprintf(it->reason, sizeof it->reason, "missing geometry shader blob");
        } else {
          geom_opt = vopt;
          ShaderErr se = wlCompileStage(h->kind == 1u ? SHADER_STAGE_MESH : SHADER_STAGE_VERTEX,
                                        it->blob[0], h->blob_len[0], &vopt, &so[0]);
          if (se == SHADER_OK) {
            e.simd = so[0].reflect.simd_width;
            if (h->kind == 1u) memcpy(e.group, so[0].reflect.group, 12);
          } else {
            ok = 0;
            wlClassifyStageErr(it, se, so[0].why);
          }
        }
      }
    }
    uint64_t t_pipe0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (ok && !w->stages_only) wlBusySet(w, slot, t_pipe0, idx, &geom_opt, &class_opt);
    char why[160] = "";
    ExecHandle ph = 0;
    if (ok && w->stages_only) {
      if (h->kind == 2u) wlSecondForm(NULL, NULL, &so[2], it->blob[2], h->blob_len[2], &class_opt);
      // Multi-process stage-only prewarm: populate atomic stages/<key>.st and .st.classes without touching pipelines/.
      if (h->kind != 2u && it->blob[1] && h->blob_len[1]) {
        ShaderCompileOpts sopt = class_opt;
        sopt.flags |= SHADER_OPT_STIPPLE;
        ShaderOutput stmp = {0};
        if (wlCompileStage(SHADER_STAGE_PIXEL, it->blob[1], h->blob_len[1], &sopt, &stmp) == SHADER_OK) {
          ShaderCompileOpts vtmp_opt = geom_opt;
          vtmp_opt.extra_attr_mask = stmp.reflect.attr_read_a;
          vtmp_opt.extra_attr_l_mask = stmp.reflect.attr_read_l;
          vtmp_opt.extra_attr_h_mask = stmp.reflect.attr_read_h;
          vtmp_opt.attr_width_a = stmp.reflect.attr_width_a;
          ShaderOutput vtmp = {0};
          wlCompileStage(h->kind == 1u ? SHADER_STAGE_MESH : SHADER_STAGE_VERTEX, it->blob[0], h->blob_len[0], &vtmp_opt, &vtmp);
          shaderFree(&vtmp);
        }
        shaderFree(&stmp);
      }
      if (h->kind != 2u && so[1].nbind_slots <= 32u && so[1].ir_len <= 98304u && spareWanted(e.guest_hash) &&
          (wlGuardedStage(&so[0], 0) || wlGuardedStage(&so[1], 1))) {
        for (unsigned masked = 0; masked < 2; masked++) {
          uint32_t fl = (base_flags & ~SHADER_OPT_NATIVE_BIND) | (masked ? SHADER_OPT_STIPPLE : 0u);
          ShaderOutput sfb[2] = {{0}, {0}};
          ShaderCompileOpts vfb = geom_opt;
          vfb.flags = (fl & ~SHADER_OPT_STIPPLE) | SHADER_OPT_COMPACT_ATTRS | wlVertexFlags(h);
          if ((fl & SHADER_OPT_STIPPLE) || (it->blob[1] && h->blob_len[1])) {
            ShaderCompileOpts pfb = class_opt;
            pfb.flags = fl | SHADER_OPT_COMPACT_ATTRS | SHADER_OPT_PS_RT_MASK | (isDualSourceBlend(&e) ? SHADER_OPT_DUAL_SOURCE_BLEND : 0u);
            if (wlCompileStage(SHADER_STAGE_PIXEL, it->blob[1], h->blob_len[1], &pfb, &sfb[1]) == SHADER_OK) {
              vfb.extra_attr_mask = sfb[1].reflect.attr_read_a;
              vfb.extra_attr_l_mask = sfb[1].reflect.attr_read_l;
              vfb.extra_attr_h_mask = sfb[1].reflect.attr_read_h;
              vfb.attr_width_a = sfb[1].reflect.attr_width_a;
            }
          }
          wlCompileStage(h->kind == 1u ? SHADER_STAGE_MESH : SHADER_STAGE_VERTEX, it->blob[0], h->blob_len[0], &vfb, &sfb[0]);
          shaderFree(&sfb[0]);
          shaderFree(&sfb[1]);
        }
      }
      for (int cs_i = 0; cs_i < 3; cs_i++) {
        if (!so[cs_i].msc_abi || !it->blob[cs_i] || !h->blob_len[cs_i]) continue;
        const ShaderCompileOpts *copt = (cs_i == 0) ? &geom_opt : &class_opt;
        ShaderOutput sp = {0};
        char cpath[704] = "";
        if (wlBuildClassStage(&so[cs_i], it->blob[cs_i], h->blob_len[cs_i], copt, &sp, cpath) && cpath[0])
          scWrite(cpath, &sp);
        shaderFree(&sp);
      }
      it->status = WL_COMPILED;
      it->reason[0] = '\0';
    } else if (ok) {
      e.geometry_lib = so[0].ir_bytes; e.geometry_bytes = so[0].ir_len;
      e.pixel_lib = so[1].ir_bytes; e.pixel_bytes = so[1].ir_len;
      e.compute_lib = so[2].ir_bytes; e.compute_bytes = so[2].ir_len;
      e.atomic64 = (so[0].reflect.atomic64 | so[1].reflect.atomic64 | so[2].reflect.atomic64) ? 1u : 0u;
      if (h->kind == 2u) {
        e.bind_slots = (const ExecBindSlot *)so[2].bind_slots;
        e.nbind_slots = so[2].nbind_slots;
        e.bind_plan_hash = so[2].bind_plan_hash;
      } else {
        e.geom_bind_slots = (const ExecBindSlot *)so[0].bind_slots;
        e.ngeom_bind_slots = so[0].nbind_slots;
        e.geom_bind_plan_hash = so[0].bind_plan_hash;
        e.pixel_bind_slots = (const ExecBindSlot *)so[1].bind_slots;
        e.npixel_bind_slots = so[1].nbind_slots;
        e.pixel_bind_plan_hash = so[1].bind_plan_hash;
      }
      // R86-36: the MSC ABIs as attachStageBindSlots sets them at run time. Exec keys only the shader-pack match on
      // them (abi_sha256 / slot count), never the stock pipeline, so stock archive keys are unchanged.
      { const void *abi[3] = {so[0].msc_abi, so[1].msc_abi, so[2].msc_abi};
        const uint32_t ab[3] = {so[0].msc_abi_bytes, so[1].msc_abi_bytes, so[2].msc_abi_bytes};
        gfxPsoSetMscAbis(&e, h->kind == 2u, abi, ab); }
      ph = execPipeline(w->exec, &e, why);
      if (!ph && h->kind != 2u && strstr(why, "index(1)")) {
        for (uint32_t ti = 0; ti < e.targets && ti < 8; ti++) {
          if (!e.blend[ti][0]) continue;
          const uint32_t slots[4] = {1, 2, 4, 5};
          for (int k = 0; k < 4; k++) if (e.blend[ti][slots[k]] >= 15 && e.blend[ti][slots[k]] <= 18) e.blend[ti][slots[k]] -= 13;
        }
        ph = execPipeline(w->exec, &e, why);
      }
      if (!ph && (base_flags & SHADER_OPT_READTHROUGH)) ph = wlRtInlineRetry(w, it, &e, base_flags | SHADER_OPT_READTHROUGH_INLINE, idx, why);  // no unchecked fallback
      // If an MSC vertex shader fails pipeline link/compile, transparently fall back to legacy MSL VS
      // (keeping MSC PS intact) and persist the legacy VS under the MSC stage-cache key so runtime hits archive with 0 cold compiles.
      if (!ph && h->kind == 0u && so[0].msc_abi != NULL) {
        ShaderCompileOpts vopt_fb = geom_opt;
        vopt_fb.flags |= SHADER_OPT_NO_MSC;
        ShaderOutput fb_vs = {0};
        if (shaderCompile(it->blob[0], h->blob_len[0], &vopt_fb, &fb_vs) == SHADER_OK &&
            fb_vs.reflect.stage == SHADER_STAGE_VERTEX) {
          ExecPipelineDesc e_fb = e;
          e_fb.geometry_lib = fb_vs.ir_bytes;
          e_fb.geometry_bytes = fb_vs.ir_len;
          e_fb.simd = fb_vs.reflect.simd_width;
          e_fb.geom_bind_slots = (const ExecBindSlot *)fb_vs.bind_slots;
          e_fb.ngeom_bind_slots = fb_vs.nbind_slots;
          e_fb.geom_bind_plan_hash = fb_vs.bind_plan_hash;
          e_fb.geom_msc_abi = NULL;
          e_fb.geom_msc_abi_bytes = 0u;
          char fb_why[160] = "";
          ph = execPipeline(w->exec, &e_fb, fb_why);
          if (ph) {
            fprintf(stderr, "[PRECOMPILE VS-MSL-FALLBACK #%u] primary MSC VS failed (%.96s); cached legacy MSL VS\n", idx, why);
            shaderFree(&so[0]);
            so[0] = fb_vs;
            fb_vs = (ShaderOutput){0};
            e = e_fb;
            if (g_sc_ok) {
              char sc_path[640] = "";
              scKeyPath(mscMode(SHADER_STAGE_VERTEX), sc_path, SHADER_STAGE_VERTEX, &geom_opt, it->blob[0], h->blob_len[0]);
              if (sc_path[0]) scWrite(sc_path, &so[0]);
            }
          } else {
            snprintf(why, sizeof why, "%s", fb_why[0] ? fb_why : why);
          }
        }
        shaderFree(&fb_vs);
      }
      if (ph && h->kind != 2u) {
        ExecHandle masked = wlRebuild(w, it, &e, base_flags | SHADER_OPT_STIPPLE, why);
        if (masked) execReleaseAfterQueued(w->exec, masked);
        else { execReleaseAfterQueued(w->exec, ph); ph = 0; }
      }
      // A guarded binding in either stage can force both stages back to
      // MSL. The masked PS must still suppress depth and stencil writes.
      // Only for the pairs this ever happened to (gfx_spare_pairs.h): the others get theirs on demand.
      // Never speculatively prewarm legacy fallback for huge (>32-slot / >96KB) PSs; they stay on the demand path.
      if (ph && h->kind != 2u && so[1].nbind_slots <= 32u && so[1].ir_len <= 98304u && spareWanted(e.guest_hash) &&
          (wlGuardedStage(&so[0], 0) || wlGuardedStage(&so[1], 1))) {
        for (unsigned masked = 0; masked < 2; masked++) {
          uint32_t opts = (base_flags & ~SHADER_OPT_NATIVE_BIND) | (masked ? SHADER_OPT_STIPPLE : 0);
          char spare_why[160] = "";
          ExecHandle fallback = wlRebuild(w, it, &e, opts, spare_why);
          if (!fallback) {   // a spare for draws whose native binding is refused: the usual pipeline stands without it, and its forms by format are still to be built
            atomic_fetch_add(&w->spare_fail, 1);
            fprintf(stderr, "[PRECOMPILE SPARE FAIL #%u kind=%u] the version without native binding was not built, the usual one was: %s\n", idx, h->kind, spare_why[0] ? spare_why : "execPipeline failed");
            break;
          }
          execReleaseAfterQueued(w->exec, fallback);
        }
      }
      if (ph && h->kind == 2u &&
          !wlAtomicFallback(w->exec, &e, &so[2], it->blob[2], h->blob_len[2], class_opt, why)) {
        execReleaseAfterQueued(w->exec, ph);
        ph = 0;
      }
      if (ph && h->kind == 2u) wlSecondForm(w->exec, &e, &so[2], it->blob[2], h->blob_len[2], &class_opt);
      if (ph) {
        const ExecObject *po = execObject(ph);
        if (po && (po->pack_stage[0] || po->pack_stage[1])) atomic_fetch_add(&w->pack_items, 1);
        // R86-28 / R86-36 / R86-55: build .st.classes for every stage whose base pack row does not run (the same keep
        // mask loadClassPipelines applies), keeping packed stage(s) as base's own in the warmed hybrid pipeline.
        const int is_cs = h->kind == 2u;
        const unsigned cand = is_cs ? 1u : ((so[0].msc_abi ? 1u : 0u) | (so[1].msc_abi ? 2u : 0u));
        const unsigned subst = cand ? xnPackClassSpecStages(execPackClassSpecKeepMask(w->exec, ph, is_cs), is_cs, cand) : 0u;
        if (subst && (w->packed || factsWithoutPack())) wlCompileClasses(w->exec, &e, so, it, &geom_opt, &class_opt, subst);
        execReleaseAfterQueued(w->exec, ph);
        it->status = WL_COMPILED;
        it->reason[0] = '\0';
      } else {
        it->status = WL_FAILED;
        snprintf(it->reason, sizeof it->reason, "%s", why[0] ? why : "execPipeline failed");
      }
    }
    uint64_t t_item1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    wlBusySet(w, slot, 0u, idx, NULL, NULL);
    double st_s = (double)(t_pipe0 - t_item0) / 1e9, pp_s = (double)(t_item1 - t_pipe0) / 1e9;
    if (st_s + pp_s >= 5.0) {
      fprintf(stderr, "[PRECOMPILE SLOW #%u kind=%u] stage=%.1fs pipe=%.1fs ir=%zu/%zu/%zu blob=%u/%u/%u\n",
              idx, h->kind, st_s, pp_s, so[0].ir_len, so[1].ir_len, so[2].ir_len,
              h->blob_len[0], h->blob_len[1], h->blob_len[2]);
      if (pp_s >= 15.0) wlTellSlow(idx, h->kind, it->blob, h->blob_len, &geom_opt, &class_opt, pp_s);
    }
    for (int i = 0; i < 3; i++) shaderFree(&so[i]);
    if (it->status == WL_COMPILED) {
      atomic_fetch_add(&w->ok, 1);
    } else if (it->status == WL_REFUSED) {
      atomic_fetch_add(&w->refused, 1);
      fprintf(stderr, "[PRECOMPILE REFUSED #%u kind=%u] why=%s\n", idx, h->kind, it->reason);
    } else {
      atomic_fetch_add(&w->fail, 1);
      fprintf(stderr, "[PRECOMPILE FAIL #%u kind=%u] why=%s\n", idx, h->kind, it->reason);
    }
    uint32_t d = atomic_fetch_add(&w->done, 1) + 1;
    if (d % 10 == 0 || d == w->count) {
      double sec = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - w->t0_ns) / 1e9;
      fprintf(stderr, "[PRECOMPILE %u/%u] ok=%u refused=%u fail=%u elapsed=%.1fs\n",
              d, w->count, atomic_load(&w->ok), atomic_load(&w->refused), atomic_load(&w->fail), sec);
    }
    if (w->prog) wlReport(w->prog, XN_PC_PHASE_COMPILING);
  }
  return NULL;
}

static int wlPrecompileRun(void *mtl_device, const char *worklist_path, const char *cache_dir, const char *manifest_path,
                           const char *archive_dir, uint32_t jobs, WlProg *prog, _Atomic int *cancel_flag,
                           const char *shader_pack_dir);

int gfxWorklistPrecompile(void *mtl_device, const char *worklist_path, const char *cache_dir, uint32_t jobs) {
  return gfxWorklistPrecompileEx(mtl_device, worklist_path, cache_dir, jobs, NULL, NULL, NULL, NULL);
}

int gfxWorklistPrecompileEx(void *mtl_device, const char *worklist_path, const char *cache_dir, uint32_t jobs,
                            XnPrecompileProgressFn progress_cb, void *progress_ud, _Atomic int *cancel_flag,
                            const char *shader_pack_dir) {
  if (!mtl_device || !worklist_path || !*worklist_path || !cache_dir || !*cache_dir) return 2;
  if (shader_pack_dir && !*shader_pack_dir) shader_pack_dir = NULL;
  if (shader_pack_dir) {   // fail before any device use: the stamp could never record this pack
    char ps[65];
    if (!gfxShaderPackFingerprint(shader_pack_dir, ps)) {
      fprintf(stderr, "[PRECOMPILE] shader pack %s/pack.json unreadable\n", shader_pack_dir);
      return 2;
    }
  }
  const char *wl_base = strrchr(worklist_path, '/');
  wl_base = wl_base ? wl_base + 1 : worklist_path;
  if (!wl_base[0] || strcmp(wl_base, ".") == 0 || strcmp(wl_base, "..") == 0) {
    fprintf(stderr, "[PRECOMPILE] invalid worklist path: %s\n", worklist_path);
    return 2;
  }
  char manifest_path[1024], archive_dir[1024];
  int mn = snprintf(manifest_path, sizeof manifest_path, "%s/precompile.%s.manifest.json", cache_dir, wl_base);
  int an = snprintf(archive_dir, sizeof archive_dir, "%s/pipelines", cache_dir);
  if (mn < 0 || (size_t)mn >= sizeof manifest_path || an < 0 || (size_t)an >= sizeof archive_dir) {
    fprintf(stderr, "[PRECOMPILE] cache/manifest path too long\n");
    return 2;
  }
  // Never leave a stale manifest behind if parsing fails or the worklist is empty.
  if (unlink(manifest_path) != 0 && errno != ENOENT) {
    fprintf(stderr, "[PRECOMPILE] cannot remove stale manifest %s: %s\n", manifest_path, strerror(errno));
    return 1;
  }

  WlProg prog = {.cb = progress_cb, .ud = progress_ud, .t0_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)};
  pthread_mutex_init(&prog.mu, NULL);
  wlReport(&prog, XN_PC_PHASE_READING);
  int rc = wlPrecompileRun(mtl_device, worklist_path, cache_dir, manifest_path, archive_dir, jobs, &prog, cancel_flag,
                           shader_pack_dir);
  wlReport(&prog, rc == 130 ? XN_PC_PHASE_CANCELLED : prog.sealed ? XN_PC_PHASE_DONE : XN_PC_PHASE_FAILED);
  pthread_mutex_destroy(&prog.mu);
  return rc;
}

static int wlPrecompileRun(void *mtl_device, const char *worklist_path, const char *cache_dir, const char *manifest_path,
                           const char *archive_dir, uint32_t jobs, WlProg *prog, _Atomic int *cancel_flag,
                           const char *shader_pack_dir) {
  FILE *f = fopen(worklist_path, "rb");
  if (!f) { fprintf(stderr, "[PRECOMPILE] cannot open %s\n", worklist_path); return 1; }
  WlItem *items = NULL;
  uint32_t count = 0, cap = 0, raw_count = 0;
  uint32_t *dedup_ht = NULL, dedup_cap = 0;
  Sha wl_sha; shaInit(&wl_sha);
  uint64_t wl_bytes = 0;
  int parse_err = 0, cancelled = 0;
  struct stat wl_st;
  const uint64_t wl_n = fstat(fileno(f), &wl_st) == 0 ? (uint64_t)wl_st.st_size : 0;
  uint64_t wl_at = 0;

  for (;;) {
    if (wlCancelled(cancel_flag)) { cancelled = 1; break; }
    // An entry a game could not finish, with good ones behind it, costs only itself. With none behind it the checks below refuse the list.
    const uint64_t wl_next = xnWlNext(fileno(f), wl_n, wl_at);
    if (wl_next != wl_at) {
      fprintf(stderr, "[PRECOMPILE] torn entry skipped in %s at byte %llu, after record %u\n", worklist_path,
              (unsigned long long)wl_at, raw_count);
      if (fseeko(f, (off_t)wl_next, SEEK_SET)) { parse_err = 1; break; }
      wl_at = wl_next;
    }
    XnWorkItemHdr h;
    size_t nr = fread(&h, 1, sizeof h, f);
    if (nr == 0) {
      if (ferror(f)) {
        fprintf(stderr, "[PRECOMPILE] read error on %s\n", worklist_path);
        parse_err = 1;
      }
      break;
    }
    if (nr != sizeof h) {
      fprintf(stderr, "[PRECOMPILE] truncated header in %s (got %zu/%zu bytes at record %u)\n",
              worklist_path, nr, sizeof h, raw_count);
      parse_err = 1;
      break;
    }
    if (h.magic != GFX_WORKLIST_MAGIC) {
      fprintf(stderr, "[PRECOMPILE] bad record magic 0x%08x in %s at record %u\n",
              h.magic, worklist_path, raw_count);
      parse_err = 1;
      break;
    }
    if (h.kind > 2u) {
      fprintf(stderr, "[PRECOMPILE] invalid record kind %u in %s at record %u\n",
              h.kind, worklist_path, raw_count);
      parse_err = 1;
      break;
    }
    if ((h.kind == 1u) != (h.desc.mesh != 0u)) {
      fprintf(stderr, "[PRECOMPILE] kind/mesh mismatch (kind=%u desc.mesh=%u) in %s at record %u\n",
              h.kind, h.desc.mesh, worklist_path, raw_count);
      parse_err = 1;
      break;
    }
    if (h.blob_len[0] > GFX_WORKLIST_MAX_BLOB || h.blob_len[1] > GFX_WORKLIST_MAX_BLOB || h.blob_len[2] > GFX_WORKLIST_MAX_BLOB) {
      fprintf(stderr, "[PRECOMPILE] oversized blob (%u/%u/%u) in %s at record %u\n",
              h.blob_len[0], h.blob_len[1], h.blob_len[2], worklist_path, raw_count);
      parse_err = 1;
      break;
    }
    if (h.kind == 2u) {
      if (h.blob_len[0] != 0u || h.blob_len[1] != 0u || h.blob_len[2] == 0u) {
        fprintf(stderr, "[PRECOMPILE] invalid compute stage blobs (%u/%u/%u) in %s at record %u\n",
                h.blob_len[0], h.blob_len[1], h.blob_len[2], worklist_path, raw_count);
        parse_err = 1;
        break;
      }
    } else {
      if (h.blob_len[0] == 0u || h.blob_len[2] != 0u) {
        fprintf(stderr, "[PRECOMPILE] invalid graphics/mesh stage blobs (%u/%u/%u) in %s at record %u\n",
                h.blob_len[0], h.blob_len[1], h.blob_len[2], worklist_path, raw_count);
        parse_err = 1;
        break;
      }
    }
    shaAdd(&wl_sha, &h, sizeof h);
    wl_bytes += sizeof h;

    uint8_t *blobs[3] = {NULL, NULL, NULL};
    for (int i = 0; i < 3; i++) {
      if (h.blob_len[i]) {
        blobs[i] = malloc(h.blob_len[i]);
        if (!blobs[i]) {
          fprintf(stderr, "[PRECOMPILE] out of memory reading record %u blob %d\n", raw_count, i);
          parse_err = 1;
          break;
        }
        size_t br = fread(blobs[i], 1, h.blob_len[i], f);
        if (br != h.blob_len[i]) {
          fprintf(stderr, "[PRECOMPILE] truncated blob %d in %s at record %u (got %zu/%u bytes)\n",
                  i, worklist_path, raw_count, br, h.blob_len[i]);
          parse_err = 1;
          break;
        }
        shaAdd(&wl_sha, blobs[i], h.blob_len[i]);
        wl_bytes += h.blob_len[i];
      }
    }
    if (parse_err) {
      for (int i = 0; i < 3; i++) free(blobs[i]);
      break;
    }
    raw_count++;
    wl_at += sizeof h + h.blob_len[0] + h.blob_len[1] + h.blob_len[2];

    char item_key[65];
    wlItemKeyHex(&h, blobs[0], blobs[1], blobs[2], item_key);
    if (wlDedupContains(dedup_ht, dedup_cap, items, item_key)) {
      for (int i = 0; i < 3; i++) free(blobs[i]);
      continue;
    }

    if (count == cap) {
      uint32_t nc = cap ? cap * 2u : 128u;
      WlItem *ni = realloc(items, (size_t)nc * sizeof *items);
      if (!ni) {
        fprintf(stderr, "[PRECOMPILE] out of memory growing item list\n");
        for (int i = 0; i < 3; i++) free(blobs[i]);
        parse_err = 1;
        break;
      }
      items = ni;
      cap = nc;
    }
    WlItem *it = &items[count];
    memset(it, 0, sizeof *it);
    it->h = h;
    for (int i = 0; i < 3; i++) it->blob[i] = blobs[i];
    memcpy(it->key, item_key, sizeof it->key);
    it->status = WL_PENDING;
    if (!wlDedupInsert(&dedup_ht, &dedup_cap, items, count)) {
      fprintf(stderr, "[PRECOMPILE] out of memory growing dedup table\n");
      for (int i = 0; i < 3; i++) free(it->blob[i]);
      parse_err = 1;
      break;
    }
    count++;
  }
  fclose(f);
  free(dedup_ht);
  if (cancelled) {
    fprintf(stderr, "[PRECOMPILE] CANCELLED while reading %s\n", worklist_path);
    wlFreeItems(items, count);
    return 130;
  }

  if (parse_err || count == 0) {
    if (!parse_err && count == 0) fprintf(stderr, "[PRECOMPILE] ERROR: worklist %s is empty\n", worklist_path);
    wlFreeItems(items, count);
    return 1;
  }

  uint8_t wl_dig[32]; shaEnd(&wl_sha, wl_dig);
  char wl_sha_hex[65];
  hexEncode32(wl_sha_hex, wl_dig);

  scMkdirP(cache_dir);
  scMkdirP(archive_dir);
  if (!wlProbeWritableDir(archive_dir)) {
    fprintf(stderr, "[PRECOMPILE] ERROR: pipeline archive dir %s is not writable: %s\n", archive_dir, strerror(errno));
    wlFreeItems(items, count);
    return 1;
  }

  int stages_only = 0;
  {
    const char *so_env = getenv("XNATIVE_PRECOMPILE_STAGES_ONLY");
    if (so_env && so_env[0] == '1') stages_only = 1;
  }

  Mem *mem = NULL;
  Exec *exec = NULL;
  if (!stages_only) {
    MemErr me = MEM_OK;
    mem = memCreate(mtl_device, &me);
    if (!mem || me != MEM_OK) {
      fprintf(stderr, "[PRECOMPILE] memCreate failed\n");
      wlFreeItems(items, count);
      return 1;
    }
    // R86-36: load the same shader pack gameplay's --shader-pack loads, so execPipeline archives the packed replacement
    // pipelines (stock ones stay archive hits: their keys never depend on the pack).
    ExecConfig ec = {.queues = 2, .view_rows = 256, .sampler_rows = 64, .archive = archive_dir,
                     .shader_pack_dir = shader_pack_dir};
    ExecErr ee = EXEC_OK;
    exec = execCreate(mtl_device, mem, &ec, &ee);
    if (!exec || ee != EXEC_OK) {
      fprintf(stderr, "[PRECOMPILE] execCreate failed\n");
      memDestroy(mem);
      wlFreeItems(items, count);
      return 1;
    }
  }

  const uint32_t base_flags = wlBaseFlags();

  char shader_fp_hex[65];
  wlShaderFingerprintHex(shader_fp_hex, base_flags);

  if (!jobs) {
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    jobs = (ncpu > 1 && ncpu <= 32) ? (uint32_t)ncpu : 8u;
  }
  if (jobs > count) jobs = count;
  if (jobs < 1u) jobs = 1u;

  pcWarnBadSlotFacts();
  fprintf(stderr, "[PRECOMPILE] starting %u PSOs across %u threads (cache=%s shader_pack=%s stages_only=%d)\n",
          count, jobs, cache_dir, shader_pack_dir ? shader_pack_dir : "none", stages_only);
  WlCtx ctx = {
    .exec = exec,
    .items = items,
    .count = count,
    .base_flags = base_flags,
    .t0_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW),
    .cancel = cancel_flag,
    .prog = prog,
    .packed = shader_pack_dir != NULL,
    .stages_only = stages_only,
  };
  pthread_mutex_lock(&prog->mu);   // publish counters to the reporter (serialized with any in-flight callback)
  prog->total = count; prog->jobs = jobs;
  prog->done = &ctx.done; prog->ok = &ctx.ok; prog->refused = &ctx.refused; prog->fail = &ctx.fail;
  pthread_mutex_unlock(&prog->mu);
  wlReport(prog, XN_PC_PHASE_COMPILING);
  pthread_t *thrs = calloc(jobs, sizeof *thrs), watch;
  uint32_t started = 0;
  pthread_mutex_init(&ctx.busy_mu, NULL);
  ctx.nbusy = jobs + 1u;
  ctx.busy = stages_only ? NULL : calloc(ctx.nbusy, sizeof *ctx.busy);
  const int watched = ctx.busy && pthread_create(&watch, NULL, wlWatch, &ctx) == 0;
  if (thrs) {
    for (uint32_t i = 0; i < jobs; i++) {
      if (pthread_create(&thrs[i], NULL, wlWorker, &ctx) == 0) started++;
      else break;
    }
  }
  if (started < jobs) wlWorker(&ctx);
  for (uint32_t i = 0; i < started; i++) pthread_join(thrs[i], NULL);
  free(thrs);
  atomic_store(&ctx.watch_end, 1u);
  if (watched) pthread_join(watch, NULL);
  free(ctx.busy); ctx.busy = NULL;
  if (stages_only) {
    uint64_t sc[2] = {0}, ml[4] = {0};
    gfxStageCacheCounters(sc);
    shaderMetallibCounters(ml);
    fprintf(stderr, "[PRECOMPILE STAGES_ONLY] done=%u ok=%u refused=%u fail=%u | stage_cache hits=%llu misses=%llu | metallib disk_hits=%llu compiled=%llu\n",
            atomic_load(&ctx.done), atomic_load(&ctx.ok), atomic_load(&ctx.refused),
            atomic_load(&ctx.fail), (unsigned long long)sc[0], (unsigned long long)sc[1],
            (unsigned long long)ml[1], (unsigned long long)ml[2]);
    gfxPsoConvLog("precompile");   // the converter lock's figures: gave_way says how often a translation was interrupted
    wlFreeItems(items, count);
    return atomic_load(&ctx.fail) ? 1 : 0;
  }
  cancelled = wlCancelled(cancel_flag) && atomic_load(&ctx.done) < count;
  wlReport(prog, XN_PC_PHASE_FINISHING);

  execCacheFlush(exec);   // keep whatever compiled before a cancel: the archive is content-keyed

  uint64_t cc[7] = {0};
  int have_cc = execCacheCounters(exec, cc);
  // cc[3] = cold-compiled pipelines, cc[5] = archive shards sealed (up to 64 pipelines/shard), cc[6] = unpersisted pipelines.
  int persist_ok = (have_cc != 0 && cc[6] == 0u && (cc[3] == 0u || cc[5] > 0u));
  // Where each pipeline came from (PSO-CACHE-MSL-KEY): a pipeline whose archive key is already archived costs no compile
  // (archive_hits); cold is what Apple's backend compiled. Stage-cache misses re-translate; metallib disk hits skip `metal`.
  {
    uint64_t sc[2] = {0}, ml[4] = {0};
    gfxStageCacheCounters(sc);
    shaderMetallibCounters(ml);
    fprintf(stderr, "[PRECOMPILE] CACHE: pipelines requests=%llu mem_hits=%llu archive_hits=%llu cold=%llu failed=%llu | "
                    "stage_cache hits=%llu misses=%llu | metallib mem_hits=%llu disk_hits=%llu compiled=%llu failed=%llu\n",
            (unsigned long long)cc[0], (unsigned long long)cc[1], (unsigned long long)cc[2], (unsigned long long)cc[3],
            (unsigned long long)cc[4], (unsigned long long)sc[0], (unsigned long long)sc[1], (unsigned long long)ml[0],
            (unsigned long long)ml[1], (unsigned long long)ml[2], (unsigned long long)ml[3]);
  }
  if (!persist_ok) {
    fprintf(stderr, "[PRECOMPILE] ERROR: pipeline archive persistence failed (have_cc=%d compiled=%llu sealed_shards=%llu unpersisted=%llu) in %s\n",
            have_cc, (unsigned long long)cc[3], (unsigned long long)cc[5], (unsigned long long)cc[6], archive_dir);
  }

  qsort(items, count, sizeof *items, wlItemCmpKey);
  uint32_t n_compiled = 0, n_refused = 0, n_failed = 0;
  for (uint32_t i = 0; i < count; i++) {
    if (items[i].status == WL_COMPILED) n_compiled++;
    else if (items[i].status == WL_REFUSED) n_refused++;
    else {
      if (items[i].status == WL_PENDING) {
        items[i].status = WL_FAILED;
        snprintf(items[i].reason, sizeof items[i].reason, "unprocessed item");
      }
      n_failed++;
    }
  }

  char manifest_digest[65];
  wlComputeManifestDigest(manifest_digest, shader_fp_hex, wl_sha_hex, wl_bytes, items, count);
  int manifest_ok = 0;
  if (persist_ok && !cancelled) {
    manifest_ok = wlWriteManifestJson(manifest_path, shader_fp_hex, worklist_path, wl_sha_hex, wl_bytes,
                                      items, count, n_compiled, n_refused, n_failed, manifest_digest);
  }

  double sec = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - ctx.t0_ns) / 1e9;
  if (manifest_ok) {
    fprintf(stderr, "[PRECOMPILE] MANIFEST: path=%s digest=%s expected=%u compiled=%u refused=%u failed=%u\n",
            manifest_path, manifest_digest, count, n_compiled, n_refused, n_failed);
  } else if (persist_ok && !cancelled) {
    fprintf(stderr, "[PRECOMPILE] ERROR: failed to write manifest %s\n", manifest_path);
  }
  if (manifest_ok) {
    if (gfxPrecompileWriteStampEx(cache_dir, worklist_path, wl_bytes, count, n_compiled, n_refused, n_failed,
                                  shader_pack_dir)) {
      prog->sealed = 1;
      char ps[65] = "";
      (void)gfxShaderPackFingerprint(shader_pack_dir, ps);
      fprintf(stderr, "[PRECOMPILE] STAMP: %s/precompile_stamp.json gpuc=%.8s msc=%.8s v%u pack=%.8s pack_items=%u\n",
              cache_dir, XN_GPUC_BUILD_ID, XN_MSC_BUILD_ID, (unsigned)STAGE_CACHE_VER, ps,
              (unsigned)atomic_load(&ctx.pack_items));
    } else {
      fprintf(stderr, "[PRECOMPILE] ERROR: failed to write %s/precompile_stamp.json: %s\n", cache_dir, strerror(errno));
    }
  }
  if (cancelled) {
    fprintf(stderr, "[PRECOMPILE] CANCELLED after %u/%u items (no manifest, no stamp)\n",
            (unsigned)atomic_load(&ctx.done), count);
  }
  fprintf(stderr, "[PRECOMPILE] DONE: %u/%u OK (%u refused, %u fail) in %.1fs — %s %s\n",
          n_compiled, count, n_refused, n_failed, sec,
          persist_ok ? "sealed to" : "NOT sealed:", archive_dir);
  if (atomic_load(&ctx.spare_fail)) fprintf(stderr, "[PRECOMPILE] %u of them stand without the version for draws whose native binding is refused\n", (unsigned)atomic_load(&ctx.spare_fail));

  pthread_mutex_lock(&prog->mu);   // ctx dies with this frame: re-point the reporter at a snapshot
  atomic_store(&prog->snap[0], atomic_load(&ctx.done)); atomic_store(&prog->snap[1], atomic_load(&ctx.ok));
  atomic_store(&prog->snap[2], atomic_load(&ctx.refused)); atomic_store(&prog->snap[3], atomic_load(&ctx.fail));
  prog->done = &prog->snap[0]; prog->ok = &prog->snap[1]; prog->refused = &prog->snap[2]; prog->fail = &prog->snap[3];
  pthread_mutex_unlock(&prog->mu);
  execDestroy(exec);
  memDestroy(mem);
  wlFreeItems(items, count);
  if (cancelled) return 130;
  return (persist_ok && manifest_ok && n_compiled == count && n_refused == 0 && n_failed == 0) ? 0 : 1;
}

// ---- Rank 1 Phase 4: On-demand legacy fallback & async fact-specialized PSO builders ----

// The pack's masked version was made from the one for the unmasked translation: it finds its things only if both translations look for them in the same places.
static int sameBinds(const Stage *a, const Stage *b) {
  return !a->msc_abi && !b->msc_abi && a->nbind_slots == b->nbind_slots && a->bind_plan_hash == b->bind_plan_hash &&
         (!a->nbind_slots || !memcmp(a->bind_slots, b->bind_slots, a->nbind_slots * sizeof *a->bind_slots)) && a->r.attr_read_a == b->r.attr_read_a &&
         a->r.attr_read_l == b->r.attr_read_l && a->r.attr_read_h == b->r.attr_read_h && !memcmp(&a->r.attr_width_a, &b->r.attr_width_a, sizeof a->r.attr_width_a);
}

static ExecHandle buildNbVariantInternal(GfxDevice *d, GfxPso *p, int variant,
                                         const VariantProof *vp0, const VariantProof *vp1,
                                         int force_no_nb, int is_specialized) {
  if (!d || !p || !p->lazy) return 0u;
  uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  GfxPsoLazy *lz = p->lazy;
  Stage st[3] = {0}, plain = {0};
  Stage st_layers = {0};   // gridLayersStage: this version's vertex program once more, for exec's layered pipeline
  ExecPipelineDesc e = lz->desc;
  int want_rect = variant & VARIANT_RECT;
  e.nb_is_specialized = is_specialized ? 1u : 0u;
  HRESULT hr = S_OK;
  const char *W = force_no_nb ? "gfxPsoBuildLegacyFallback" : "gfxPsoBuildSpecialized";
  ShaderCompileOpts vopt = {0};
  if (!p->compute) vopt.flags |= SHADER_OPT_COMPACT_ATTRS;
  if (!p->compute && !p->mesh && lz->has_vfetch_map) {
    vopt.has_vfetch_map = 1;
    memcpy(vopt.vfetch_slot, lz->vfetch_slot, sizeof vopt.vfetch_slot);
    memcpy(vopt.vfetch_instanced, lz->vfetch_instanced, sizeof vopt.vfetch_instanced);
    memcpy(vopt.vfetch_step, lz->vfetch_step, sizeof vopt.vfetch_step);
  }
  if (p->compute) {
    if (!lz->blob[2] || !lz->blob_len[2]) return 0u;
    D3D12_SHADER_BYTECODE cs = {lz->blob[2], lz->blob_len[2]};
    hr = stageEx(d, p, 2, SHADER_STAGE_COMPUTE, &cs, NULL, NULL, 0, 0, 0, vp0, force_no_nb, 0, &st[2], W);
    if (hr == S_OK) {
      e.simd = st[2].r.simd_width;
      memcpy(e.group, st[2].r.group, 12);
      memcpy(e.guest_group, st[2].r.guest_group, 12);
      e.wave_split = st[2].r.wave64_cross_half >> 8;
    }
  } else {
    if (!lz->blob[0] || !lz->blob_len[0]) return 0u;
    if ((variant & VARIANT_STIPPLE) || (lz->blob[1] && lz->blob_len[1])) {
      ShaderCompileOpts popt = {0};
      popt.flags |= SHADER_OPT_COMPACT_ATTRS | SHADER_OPT_PS_RT_MASK;
      if (variant & VARIANT_STIPPLE) popt.flags |= SHADER_OPT_STIPPLE;
      popt.ps_rt_chan_mask = psLiveRtChanMask(&e);
      if (isDualSourceBlend(&e)) popt.flags |= SHADER_OPT_DUAL_SOURCE_BLEND;
      D3D12_SHADER_BYTECODE ps = {lz->blob[1], lz->blob_len[1]};
      hr = stageEx(d, p, 1, SHADER_STAGE_PIXEL, &ps, NULL, &popt, 0, lz->um, lz->sm, vp1, force_no_nb, 0, &st[1], W);
      if (hr == S_OK) {
        if ((variant & VARIANT_STIPPLE) && !force_no_nb && ps.pShaderBytecode && execPackHasMasked(d->exec, e.guest_hash[1])) {
          popt.flags &= ~SHADER_OPT_STIPPLE;   // built for the draws without a mask already: read from the cache
          if (stageEx(d, p, 1, SHADER_STAGE_PIXEL, &ps, NULL, &popt, 0, lz->um, lz->sm, vp1, 0, 0, &plain, W) != S_OK || !sameBinds(&plain, &st[1])) stageFreeSlots(&plain);
        }
        vopt.extra_attr_mask = st[1].r.attr_read_a;
        vopt.extra_attr_l_mask = st[1].r.attr_read_l;
        vopt.extra_attr_h_mask = st[1].r.attr_read_h;
        vopt.attr_width_a = st[1].r.attr_width_a;
      }
    }
    if (hr == S_OK) {
      D3D12_SHADER_BYTECODE vs = {lz->blob[0], lz->blob_len[0]};
      hr = stageEx(d, p, 0, p->mesh ? SHADER_STAGE_MESH : SHADER_STAGE_VERTEX, &vs, NULL, &vopt, want_rect, 0, 0, vp0, force_no_nb, 0, &st[0], W);
    }
    if (hr == S_OK) {
      e.simd = st[0].r.simd_width;
      if (p->mesh) memcpy(e.group, st[0].r.group, 12);
    }
  }
  uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (p->compute && force_no_nb && hr == S_OK) rayOwnNote(lz->desc.guest_hash[2], st[2].sc_hit, (double)(t1 - t0) * 1e-6);
  ExecHandle h = 0u;
  ExecPipeOutcome pipe_out = EXEC_PIPE_OUTCOME_FAIL;
  if (hr == S_OK) {
    e.geometry_lib = st[0].lib; e.geometry_bytes = st[0].bytes;
    e.pixel_lib = st[1].lib; e.pixel_bytes = st[1].bytes;
    e.plain_pixel_lib = plain.lib; e.plain_pixel_bytes = plain.bytes;
    e.compute_lib = st[2].lib; e.compute_bytes = st[2].bytes;
    if (!force_no_nb) attachStageBindSlots(&e, st, p->compute);
    else stagesSetLegacyLsBits(&e, st, p->compute);   // R86-24b (L5): the fallback's own legacy stages
    e.atomic64 = stagesAtomic64(st, p->compute);
    if (!(variant & VARIANT_STIPPLE)) gridLayersStage(d, p, lz, want_rect, &vopt, vp0, force_no_nb, &e, &st_layers, W);   // a grid pipeline has no fade mask; one that had would keep the usual way
    char why[160] = "";
    h = execPipelineEx(d->exec, &e, &pipe_out, why);
    if (!h && !p->compute && strstr(why, "index(1)")) {
      xnAlarmLooked(XN_ALARM_REPLACED_AT_CREATION, 1);
      xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "pipeline: blend with a second colour made ordinary", 1, "%u targets", e.targets);
      for (uint32_t ti = 0; ti < e.targets && ti < 8; ti++) {
        if (!e.blend[ti][0]) continue;
        const uint32_t slots[4] = {1, 2, 4, 5};
        for (int k = 0; k < 4; k++) {
          uint8_t bf = e.blend[ti][slots[k]];
          if (bf >= 15 && bf <= 18) e.blend[ti][slots[k]] = (uint8_t)(bf - 13);
        }
      }
      why[0] = '\0';
      h = execPipelineEx(d->exec, &e, &pipe_out, why);
    }
  }
  const uint64_t t2 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  // R85-2: variant builds (stipple, legacy fallback, specialized) block their caller like any compile: count every
  // attempt, failed or not, in pso_ms, and print a harvestable [PSO_HINT] for a real compile. Stipple and legacy
  // carry the companion domain tags the hint file reads at declaration (lz->prewarm_stipple / prewarm_legacy).
  psoNoteProfCompile(p, t2 - t0);
  const int log_pso = psoLogForDev(d);
  if (h && (pipe_out == EXEC_PIPE_OUTCOME_COMPILED || log_pso) && !!want_rect == !!p->rect && !lz->format_variant) {
    uint64_t base = lz->work_key;
    if (!base) { XnWorkItemHdr wh; base = wlHashPso(p, lz, p->rect, &wh); }
    const char *vname = (variant & VARIANT_STIPPLE) ? "stipple" : force_no_nb ? "legacy" : is_specialized ? "specialized" : "variant";
    const uint64_t key = (variant & VARIANT_STIPPLE) ? base ^ 0x53544950504c4500ull
                       : force_no_nb ? base ^ 0x4c45474143590000ull : base;
    if ((variant & VARIANT_STIPPLE) || force_no_nb) {
      fprintf(stderr, "[PSO_HINT] %016llx stage_ms=%.1f pipe_ms=%.1f age_ms=%.1f source=%s f=%llu hinted=%d outcome=%d h=%u variant=%s\n",
              (unsigned long long)key, (t1 - t0) * 1e-6, (t2 - t1) * 1e-6, (t0 - p->created_ns) * 1e-6, W,
              (unsigned long long)xnProf3dFrame(), lz->prewarm, pipe_out, h, vname);
      // R86-3 (P4): harvest the companion key. R86-14: gated on the COMPANION's own prewarm flag, not the base's (a
      // hinted base, lz->prewarm = 1, used to suppress it, so a demanded legacy / stipple variant of a hinted PSO was
      // never written to the hint file and cold-compiled on demand every launch: 3.2-4.1 s hinted=1 legacy stalls).
      const int companion_prewarmed = (variant & VARIANT_STIPPLE) ? lz->prewarm_stipple : lz->prewarm_legacy;
      if (pipe_out == EXEC_PIPE_OUTCOME_COMPILED && !companion_prewarmed) autoHintNote(key);
    }
    else   // no hint domain for specialized builds: visible, not harvested as a base hint
      fprintf(stderr, "[PSO_VARIANT] %016llx stage_ms=%.1f pipe_ms=%.1f age_ms=%.1f source=%s f=%llu outcome=%d h=%u variant=%s\n",
              (unsigned long long)key, (t1 - t0) * 1e-6, (t2 - t1) * 1e-6, (t0 - p->created_ns) * 1e-6, W,
              (unsigned long long)xnProf3dFrame(), pipe_out, h, vname);
  }
  if (p->compute) secondLater(d, h, e.guest_hash[2], lz->blob[2], lz->blob_len[2], &st[2]);
  stageFreeSlots(&plain);
  stageFreeSlots(&st_layers);
  for (int i = 0; i < 3; i++) stageFreeSlots(&st[i]);
  return h;
}

// XNATIVE_MASK_FIRST=1 (off by default; "set MASK_FIRST 0/1" while running). A draw with a 2x2 fade mask whose pixel shader writes memory and asks for the depth test first (the ground, mostly) loses that test:
// Metal would write depth for the pixels the mask leaves out. So the draw goes in two steps. First its depth and stencil alone, by a tiny shader that drops the left-out pixels. Then its colour and
// memory writes, only where the depth is exactly its own, writing no depth: there the test may come first again. The same picture: a pixel gets this draw's colour if and only if it is on in the mask and
// was nearer or equal, as before, and of two equal ones the later still wins. Memory writes: hidden pixels no longer write, as on the console; pixels hidden by the same draw don't either.
static void buildMaskFirst(GfxDevice *d, GfxPso *p, int index) {
  static int on = -1; if (on < 0) on = getenv("XNATIVE_MASK_FIRST") && atoi(getenv("XNATIVE_MASK_FIRST")) > 0;
  GfxPsoLazy *lz = p->lazy; if (!on || !p->early_writer || index || p->rect || !p->mesh || !lz->blob[0] || !lz->blob[1]) return;
  ExecPipelineDesc e = lz->desc; static const char W[] = "buildMaskFirst";
  if (!e.depth[0] || !e.depth[1] || e.depth[2] != 6 || (e.depth[3] && (e.stencil_front[3] != 7 || e.stencil_back[3] != 7))) return;   // nearer or equal passes (6), stencil only written
  for (uint32_t k = 0; k < e.targets; k++) if (e.blend[k][0]) return;
  Stage c[3] = {0}, z[3] = {0}; ShaderCompileOpts po = {0}, vo = {.flags = SHADER_OPT_COMPACT_ATTRS}; ExecHandle h[2] = {0, 0}; ExecPipeOutcome out; char why[2][160] = {"", ""};
  po.flags = SHADER_OPT_COMPACT_ATTRS | SHADER_OPT_PS_RT_MASK | SHADER_OPT_STIPPLE; po.ps_rt_chan_mask = psLiveRtChanMask(&e);
  D3D12_SHADER_BYTECODE none = {0}, ps = {lz->blob[1], lz->blob_len[1]}, ms = {lz->blob[0], lz->blob_len[0]};
  HRESULT hr = stageEx(d, p, 1, SHADER_STAGE_PIXEL, &none, NULL, &po, 0, 0, 0, NULL, 0, 0, &z[1], W);
  po.flags |= SHADER_OPT_STIPPLE_EARLY;
  if (hr == S_OK) hr = stageEx(d, p, 1, SHADER_STAGE_PIXEL, &ps, NULL, &po, 0, lz->um, lz->sm, NULL, 0, 0, &c[1], W);
  if (hr == S_OK) {   // one and the same geometry library for both, so that the positions agree
    vo.extra_attr_mask = c[1].r.attr_read_a; vo.extra_attr_l_mask = c[1].r.attr_read_l; vo.extra_attr_h_mask = c[1].r.attr_read_h; vo.attr_width_a = c[1].r.attr_width_a;
    hr = stageEx(d, p, 0, SHADER_STAGE_MESH, &ms, NULL, &vo, 0, 0, 0, NULL, 0, 0, &c[0], W);
  }
  if (hr == S_OK) {
    z[0] = c[0]; e.simd = c[0].r.simd_width; memcpy(e.group, c[0].r.group, 12); e.geometry_lib = c[0].lib; e.geometry_bytes = c[0].bytes; e.plain_pixel_lib = NULL; e.plain_pixel_bytes = 0;
    for (int k = 0; k < 2; k++) {   // 0 depth, 1 colour
      ExecPipelineDesc x = e; Stage *s = k ? c : z; x.pixel_lib = s[1].lib; x.pixel_bytes = s[1].bytes;
      if (k) { x.depth[1] = 0; x.depth[2] = 2; x.depth[3] = 0; }   // equal; nothing written
      else { x.guest_hash[1] = 0; memset(x.write_mask, 0, sizeof x.write_mask); }
      attachStageBindSlots(&x, s, 0); x.atomic64 = stagesAtomic64(s, 0);
      h[k] = execPipelineEx(d->exec, &x, &out, why[k]);
    }
  }
  fprintf(stderr, "[MASK_FIRST] pixel %016llx: %s%s%s\n", (unsigned long long)e.guest_hash[1], h[0] && h[1] ? "two steps ready" : hr != S_OK ? "a shader was refused" : "no pipeline: ", why[0], why[1]);
  if (h[0] && h[1]) for (int k = 0; k < 2; k++) atomic_store_explicit(&p->mask_first[0][k], h[k], memory_order_release);
  else for (int k = 0; k < 2; k++) if (h[k]) execReleaseAfterQueued(d->exec, h[k]);
  stageFreeSlots(&z[1]); for (int i = 0; i < 3; i++) stageFreeSlots(&c[i]);
}

ExecHandle gfxPsoStipple(GfxDevice *d, GfxPso *p, int rect) {
  if (!p->lazy || p->compute) return 0;
  unsigned index = !!(rect || p->rect);
  ExecHandle h = atomic_load_explicit(&p->stippled[index], memory_order_acquire);
  if (h) return h;
  pthread_mutex_lock(&p->lazy->mu);
  h = p->stippled[index];
  if (!h) {
    int variant = VARIANT_STIPPLE | (index ? VARIANT_RECT : 0);
    h = buildNbVariantInternal(d, p, variant, NULL, NULL, 0, 0);
    if (h) {
      gfxNbRegisterPso(d, h, p, variant); buildMaskFirst(d, p, (int)index);
      atomic_store_explicit(&p->stippled[index], h, memory_order_release);
      atomic_store_explicit(&p->stipple_ready_ns[index], clock_gettime_nsec_np(CLOCK_UPTIME_RAW), memory_order_release);
      gfxPsoNotifyReady(d);
    }
  }
  pthread_mutex_unlock(&p->lazy->mu);
  return h;
}

ExecHandle gfxPsoBuildLegacyFallback(GfxDevice *d, GfxPso *p, int want_rect) {
  return buildNbVariantInternal(d, p, want_rect, NULL, NULL, 1, 0);
}

ExecHandle gfxPsoBuildSpecialized(GfxDevice *d, GfxPso *p, int want_rect,
                                  const VariantProof proof[2], uint32_t stage_mask) {
  const VariantProof *vp0 = NULL, *vp1 = NULL;
  if (p && p->compute) {
    vp0 = (stage_mask & 4u) ? &proof[0] : NULL;
  } else {
    vp0 = (stage_mask & 1u) ? &proof[0] : NULL;
    vp1 = (stage_mask & 2u) ? &proof[1] : NULL;
  }
  return buildNbVariantInternal(d, p, want_rect, vp0, vp1, 0, 1);
}
#include "gfx_pso_live.inc"
