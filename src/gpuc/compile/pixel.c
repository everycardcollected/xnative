// Pixel programs. How the rasterizer packs a wave is not specified: here a wave is one quad, lanes 0 to 3 (a helper lane is a lane EXEC starts without).
#include "gpuc.h"
enum { PERSP_SAMPLE, PERSP_CENTER, PERSP_CENTROID, PULL, LINEAR_SAMPLE, LINEAR_CENTER, LINEAR_CENTROID, FLAT, MODES };
static const char *const HOW[] = {"sample_perspective", "center_perspective", "centroid_perspective", "", "sample_no_perspective", "center_no_perspective", "centroid_no_perspective", "flat"};
static int baryOf(const C *c, unsigned vgpr, unsigned part) {
  unsigned tag = c->bary[vgpr];
  return tag && ((tag - 1) & 1) == part ? (int)((tag - 1) >> 1) : -1;
}

// At 1x the sample, centroid and center all coincide. Pull model stores
// the two perspective numerators and the interpolated reciprocal clip W.
void pixelBaryArgs(Text *t, unsigned modes) {
  if (modes & 15u) textAdd(t, ", float3 bc_ [[barycentric_coord, center_perspective]]");
  if (modes & 112u) textAdd(t, ", float3 bl_ [[barycentric_coord, center_no_perspective]]");
}
const char *pixelBaryValue(unsigned mode, unsigned part) {
  if (mode == PULL) return part == 2 ? "pos_.w" : part ? "bc_.z * pos_.w" : "bc_.y * pos_.w";
  return mode < PULL ? (part ? "bc_.z" : "bc_.y") : (part ? "bl_.z" : "bl_.y");
}

// Recover P0, P10 and P20 before any guest control flow. Each of the
// four quad values obeys A = P0 + i * P10 + j * P20, including helpers.
void pixelBaryBase(Text *t, unsigned l) {
  textAdd(t, "float2 b%u = %s.yz, x%u = dfdx(b%u), y%u = dfdy(b%u);\n"
             "float det%u = fma(x%u.x,y%u.y,-x%u.y*y%u.x);\n"
             "float inv%u = abs(det%u) > 1e-20f ? 1.0f / det%u : 0.0f;\n",
          l, l ? "bl_" : "bc_", l,l,l,l, l,l,l,l,l, l,l,l);
}
void pixelBaryPlane(Text *t, unsigned a, unsigned k, unsigned l) {
  textAdd(t, "float3 ip%u_%u; { float A = in_.a%u.%c, X = dfdx(A), Y = dfdy(A);\n"
             "float u = fma(X,y%u.y,-Y*x%u.y)*inv%u, v = fma(x%u.x,Y,-y%u.x*X)*inv%u;\n"
             "ip%u_%u = float3(fma(-b%u.y,v,fma(-b%u.x,u,A)),u,v); }\n",
          a,k,a,"xyzw"[k], l,l,l,l,l,l,a,k,l,l);
}
void pixelBaryPlanes(Text *t, const uint8_t channels[32], const uint32_t modes[32]) {
  unsigned made = 0;
  for (unsigned a = 0; a < 32; a++) if (channels[a]) {
    unsigned l = !!(modes[a] & 112u);
    if (!(made & (1u << l))) { made |= 1u << l; pixelBaryBase(t, l); }
    for (unsigned k = 0; k < 4; k++) if (channels[a] & (1u << k)) pixelBaryPlane(t, a, k, l);
  }
}

// Only elide an intermediate value across independent interpolation
// instructions or scalar instructions which preserve EXEC.
static int nativePair(C *c, unsigned dst, unsigned a, unsigned chan, int mode) {
  const Block *b = &c->block[c->cur];
  for (const Op *o = c->now + 1; o < c->op + b->first + b->count; o++) {
    const Inst *i = &o->i;
    if (regHas(&o->def, R_EXEC)) break;
    if (i->row->enc == E_SOP1 || i->row->enc == E_SOP2 || i->row->enc == E_SOPK || i->row->enc == E_SOPP) continue;
    if (i->row->enc != E_VINTRP || instField(i,0,8) == dst) break;
    if (instField(i,18,8) == dst)
      return !strcmp(i->row->name, "v_interp_p2_f32") && instField(i,8,2) == chan && instField(i,10,6) == a &&
             baryOf(c, instField(i,0,8), 1) == mode;
    if (c->bary[instField(i,18,8)]) break;
  }
  return 0;
}
// an attribute's channel under a mode; half: 0 whole, 1 low 16 bits, 2 high. One name per attribute, half and mode
static const char *attribute(C *c, unsigned a, unsigned chan, int mode, int half) {
  if (a >= c->p->nattr) refuse(c, "attribute %u", a);
  if (mode != FLAT && c->p->attr[a].flat) refuse(c, "a flat attribute interpolated");
  c->attr[a] |= 1u << (mode + 8 * half);
  if (half == 0 && chan < 4) c->attrChan[a] |= (uint8_t)(1u << chan);
  if (c->attr[a] >> (8 * half) & 0xff & ~(1u << mode)) refuse(c, "an attribute read in two ways");
  return tmp(c, "in_.a%u%s.%c", a, half == 0 ? "" : half == 1 ? "l" : "h", "xyzw"[chan]);
}
static uint32_t key(unsigned a, unsigned chan, int mode, int half) { return 1 + a + 64 * chan + 256 * (unsigned)mode + 4096 * (unsigned)half; }
static int interp(C *c) {
  const char *n = NAME(c);
  if (c->now->i.row->enc == E_VINTRP) {
    unsigned src = F_(0, 8), chan = F_(8, 2), a = F_(10, 6), dst = F_(18, 8);
    if (!strcmp(n, "v_interp_mov_f32")) {
      if (src != 2) refuse(c, "a vertex's value");
      if (a >= c->p->nattr) refuse(c, "attribute %u", a);
      if (!c->p->attr[a].flat) refuse(c, "a vertex's value of an interpolated attribute");
      const char *x = attribute(c, a, chan, FLAT, 0);
      emitLane(c, "%s = as_type<uint>(%s);", vop(c, dst), x);
      return 1;
    }
    int p2 = !strcmp(n, "v_interp_p2_f32"), mode = baryOf(c, src, p2);
    vop(c, dst);
    if (c->pass == PASS_REGS) { execMask(c); return 1; }
    if (a >= c->p->nattr || c->p->attr[a].flat) refuse(c, "bad interpolated attribute %u", a);
    if (!p2 && mode >= 0 && nativePair(c, dst, a, chan, mode)) {
      execMask(c);
      c->written[dst >> 6] |= 1ull << (dst & 63);
      c->bary[dst] = 0;
      c->p1[dst] = key(a, chan, mode, 0);
      return 1;
    }
    if (p2 && mode >= 0 && c->p1[dst] == key(a, chan, mode, 0)) {
      const char *x = attribute(c, a, chan, mode, 0);
      emitLane(c, "%s = as_type<uint>(%s);", vop(c, dst), x);
    } else {
      attribute(c, a, chan, c->p->attr[a].linear ? LINEAR_CENTER : PERSP_CENTER, 0);
      c->planes[a] |= 1u << chan;
      const char *base = p2 ? tmp(c, "as_type<float>(%s)", vop(c, dst)) : tmp(c, "ip%u_%u.x", a, chan);
      emitLane(c, "%s = as_type<uint>(fma(as_type<float>(%s), ip%u_%u.%c, %s));",
               vop(c, dst), vop(c, src), a, chan, p2 ? 'z' : 'y', base);
    }
    return 1;
  }
  int p1 = !strcmp(n, "v_interp_p1ll_f16"), p2 = !strcmp(n, "v_interp_p2_f16");
  if (!p1 && !p2) return 0;
  unsigned dst = F_(0, 8), s = instField(&c->now->i, 32, 9), v = instField(&c->now->i, 41, 9), v2 = instField(&c->now->i, 50, 9), a = s & 63, chan = s >> 6 & 3, half = 1 + (s >> 8);
  if (F_(8, 3) || F_(61, 3) || F_(59, 2) || F_(15, 1) || v < 256) refuse(c, "modifiers");
  int mode = baryOf(c, v - 256, p2);
  vop(c, dst);
  if (p2) vop(c, v2 - 256);
  if (c->pass == PASS_REGS) { execMask(c); return 1; }
  if (mode < 0) refuse(c, "barycentrics that are not the rasterizer's");
  if (p1) { execMask(c); c->written[dst >> 6] |= 1ull << (dst & 63); c->p1[dst] = key(a, chan, mode, (int)half); return 1; }
  if (v2 < 256 || c->p1[v2 - 256] != key(a, chan, mode, (int)half)) refuse(c, "without its first half");
  int round = c->mode & 12;
  if (!modeKnown(c, 12) || (round && round != 12)) refuse(c, "f16 rounding mode");
  const char *x = attribute(c, a, chan, mode, (int)half);
  const char *hx = c->compactAttrs ? x : round ? tmp(c, "g_rtz(float(%s))", x) : tmp(c, "half(%s)", x);
  if (F_(14, 1)) emitLane(c, "%s = (%s & 0xffffu) | uint(as_type<ushort>(%s)) << 16;", vop(c, dst), vop(c, dst), hx);
  else emitLane(c, "%s = (%s & 0xffff0000u) | uint(as_type<ushort>(%s));", vop(c, dst), vop(c, dst), hx);
  return 1;
}
static int isUint(const C *c, unsigned k) { return c->p->export_format[k] == 7 || ((c->uintTargets >> k) & 1u); }
static int isSint(const C *c, unsigned k) { return c->p->export_format[k] == 8 || ((c->sintTargets >> k) & 1u); }
static int export_(C *c) {
  if (c->now->i.row->enc != E_EXP) return 0;
  unsigned en = F_(0, 4), t = F_(4, 6), compr = F_(10, 1), vm = F_(12, 1), r[4];
  for (unsigned k = 0; k < 4; k++) r[k] = instField(&c->now->i, 32 + 8 * k, 8);
  if (t < 8) {
    unsigned f = c->p->export_format[t];
    const char *x[4] = {0};
    if (f == 0) refuse(c, "a target without a format");
    c->exported |= 1u << t;
    if (compr) {
      if (f < 4 || f > 8) refuse(c, "halves to a target of format %u", f);
      for (unsigned k = 0; k < 4; k++) if (en >> (k & ~1u) & 1) x[k] = tmp(c, k & 1 ? "(%s >> 16)" : "(%s & 0xffffu)", vop(c, r[k >> 1]));
    } else {
      if (f >= 4 && f <= 8) refuse(c, "dwords to a target of format %u", f);
      for (unsigned k = 0; k < 4; k++) if (en >> k & 1) x[k] = vop(c, r[k]);
    }
    if (!compr && en == 0xfu) {
      emitLane(c, isUint(c, t) ? "o%u_ = uint4(%s, %s, %s, %s);"
                : isSint(c, t) ? "o%u_ = as_type<int4>(uint4(%s, %s, %s, %s));"
                               : "o%u_ = as_type<float4>(uint4(%s, %s, %s, %s));",
               t, x[0], x[1], x[2], x[3]);
    } else {
      for (unsigned k = 0; k < 4; k++)
        if (x[k]) emitLane(c, "o%u_.%c = %s;", t, "xyzw"[k], f == 4 ? tmp(c, "float(as_type<half>(ushort(%s)))", x[k]) : f == 5 ? tmp(c, "float(%s) / 65535.0f", x[k]) : f == 6 ? tmp(c, "max(float(as_type<short>(ushort(%s))) / 32767.0f, -1.0f)", x[k])
          : f == 7 ? x[k] : f == 8 ? tmp(c, "int(as_type<short>(ushort(%s)))", x[k])
          : isUint(c, t) ? x[k] : isSint(c, t) ? tmp(c, "as_type<int>(%s)", x[k]) : tmp(c, "as_type<float>(%s)", x[k]));
    }
  } else if (t == 8) {
    if (compr) refuse(c, "halves to the depth target");
    if (en & 8) refuse(c, "alpha of the depth target");
    if (en & 1) c->depthOut = 1, emitLane(c, "depth_ = as_type<float>(%s);", vop(c, r[0]));
    if (en & 2) c->stencilOut = 1, emitLane(c, "stencil_ = (%s >> 16) & 255u;", vop(c, r[1]));
    if (en & 4) c->coverageOut = 1, emitLane(c, "coverage_ = %s;", vop(c, r[2]));
  } else if (t != 9) refuse(c, "target %u", t);
  if (vm) {
    const char *e = execMask(c);
    if (c->pass == PASS_TEXT && !c->full[R_EXEC]) c->kills = 1;
    emit(c, "valid_ = %s;", e);
  }
  return 1;
}
int lowerPixel(C *c) { return export_(c) || interp(c); }
static const char *startValue(C *c, const gpuInit *i, unsigned x) {
  switch (i->kind) {
  case GPU_IN_BARY: return tmp(c, "as_type<uint>(%s)", pixelBaryValue(i->index, x - i->index));
  case GPU_IN_POS: return x == 3 ? "as_type<uint>(1.0f / pos_.w)" : tmp(c, "as_type<uint>(pos_.%c)", "xyz"[x % 3]);
  case GPU_IN_FRONT: return "front_ ? ~0u : 0u";
  case GPU_IN_COVERAGE: return (c->p->flags & GPU_F_STIPPLE) ? "(covered_ ? mask_ : 0u)" : "mask_";
  case GPU_IN_POS_FIXED: return "uint(pos_.x) | uint(pos_.y) << 16";
  case GPU_IN_PRIM_MASK: return "0u";
  default: return 0;
  }
}
static int used(const C *c, gpuIn kind) {
  for (uint32_t k = 0; k < c->p->ninit; k++) if (c->p->init[k].kind == kind && c->p->init[k].vgpr) for (unsigned n = 0; n < c->p->init[k].count; n++) if (c->usesV[c->p->init[k].reg + n]) return 1;
  return 0;
}
void pixelStipple(Text *t) {
  textAdd(t, "uint qidx_ = (uint(pos_.x) & 1u) | ((uint(pos_.y) & 1u) << 1);\n"
             "bool covered_ = (env.dispatch[0] & (1u << qidx_)) != 0u;\n");
}
void pixelPrologue(C *c, Text *t) {
  const gpuProgram *p = c->p;
  if (c->usesLds) refuse(c, "group memory");
  for (unsigned r = 0; r < 256; r++) if (c->laneOnly[r] && c->usesV[r]) { c->pixelSimd = 1; break; }
  if (c->pixelSimd) {
    textAdd(t, "#define LANE lane\n#define BALLOT(m) uint(ulong(simd_ballot(m)))\n#define BALLOT64(m) uint2(BALLOT(m), 0u)\n#define ANY(m) simd_any(m)\n#define LANES(v, l) simd_shuffle(v, ushort(l) & 31)\n#define SHUFFLE(v, l) LANES(v, l)\n"
      "#define FENCE atomic_thread_fence(mem_flags::mem_device | mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
      "#define FENCE_DEV atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);\n"
      "#define FENCE_TEX atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
      "#define FENCE_TEX_TG atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n");
  } else {
    textAdd(t, "#define LANE lane\n#define BALLOT(m) uint(ushort(quad_ballot(m)))\n#define BALLOT64(m) uint2(BALLOT(m), 0u)\n#define ANY(m) quad_any(m)\n#define LANES(v, l) quad_shuffle(v, ushort(l) & 3)\n#define SHUFFLE(v, l) LANES(v, l)\n"
      "#define FENCE atomic_thread_fence(mem_flags::mem_device | mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
      "#define FENCE_DEV atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);\n"
      "#define FENCE_TEX atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
      "#define FENCE_TEX_TG atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n");
  }
  textAdd(t, "struct In {\nfloat4 pos_ [[position]];\n");
  uint8_t sem_w[32] = {0};
  for (unsigned a = 0; a < 32; a++) for (int m = 0; m < MODES; m++)
    if (c->attr[a] >> m & 1) {
      unsigned s = p->attr[a].semantic;
      uint8_t w = !c->compactAttrs ? 3u : (c->attrChan[a] & 8u) ? 3u : (c->attrChan[a] & 4u) ? 2u : 1u;
      if (s < 32 && w > sem_w[s]) sem_w[s] = w;
    }
  for (unsigned s = 0; s < 32; s++) if (sem_w[s]) c->r.attr_width_a |= (uint64_t)sem_w[s] << (2u * s);
  for (unsigned a = 0; a < 32; a++) for (int h = 0; h < 3; h++) for (int m = 0; m < MODES; m++)
    if (c->attr[a] >> (8 * h + m) & 1) {
      unsigned s = p->attr[a].semantic;
      if (s < 32) {
        if (h == 0) c->r.attr_read_a |= 1u << s;
        else if (h == 1) c->r.attr_read_l |= 1u << s;
        else c->r.attr_read_h |= 1u << s;
      }
    }
  uint32_t split_mask = 0;
  if (c->compactAttrs) {
    unsigned base_n = (unsigned)__builtin_popcount(c->r.attr_read_a) +
                      (unsigned)__builtin_popcount(c->r.attr_read_l) +
                      (unsigned)__builtin_popcount(c->r.attr_read_h);
    unsigned room = base_n < 31u ? 31u - base_n : 0u;
    for (unsigned s = 0; s < 32 && room; s++) if (sem_w[s] == 2u) { split_mask |= 1u << s; room--; }
  }
  if (!c->compactAttrs) {
    for (unsigned a = 0; a < 32; a++) for (int h = 0; h < 3; h++) for (int m = 0; m < MODES; m++)
      if (c->attr[a] >> (8 * h + m) & 1) {
        unsigned s = p->attr[a].semantic;
        textAdd(t, "float4 a%u%s [[user(%c%u), %s]];\n", a, h == 0 ? "" : h == 1 ? "l" : "h", h == 0 ? 'a' : h == 1 ? 'l' : 'h', s, HOW[m]);
      }
  } else {
    for (unsigned a = 0; a < 32; a++) if (c->attr[a] && p->attr[a].semantic >= 32u) refuse(c, "compact attribute semantic %u >= 32", p->attr[a].semantic);
    // Alignment-sorted (16B -> 8B -> 4B) with split float3 -> float2 + float so Metal packs tightly under 32 KiB.
    for (unsigned a = 0; a < 32; a++) for (int m = 0; m < MODES; m++)
      if (c->attr[a] >> m & 1) {
        unsigned s = p->attr[a].semantic;
        unsigned w = s < 32 ? sem_w[s] : 3u;
        if (w == 3u) textAdd(t, "float4 a%u [[user(a%u), %s]];\n", a, s, HOW[m]);
        else if (w == 2u && !(s < 32 && (split_mask >> s & 1u))) textAdd(t, "float3 a%u [[user(a%u), %s]];\n", a, s, HOW[m]);
      }
    for (unsigned a = 0; a < 32; a++) for (int m = 0; m < MODES; m++)
      if (c->attr[a] >> m & 1) {
        unsigned s = p->attr[a].semantic;
        unsigned w = s < 32 ? sem_w[s] : 3u;
        if (w == 1u || (w == 2u && s < 32 && (split_mask >> s & 1u))) textAdd(t, "float2 a%u [[user(a%u), %s]];\n", a, s, HOW[m]);
      }
    for (unsigned a = 0; a < 32; a++) for (int h = 1; h < 3; h++) for (int m = 0; m < MODES; m++)
      if (c->attr[a] >> (8 * h + m) & 1) {
        unsigned s = p->attr[a].semantic;
        textAdd(t, "half4 a%u%s [[user(%c%u), %s]];\n", a, h == 1 ? "l" : "h", h == 1 ? 'l' : 'h', s, HOW[m]);
      }
    for (unsigned a = 0; a < 32; a++) for (int m = 0; m < MODES; m++)
      if (c->attr[a] >> m & 1) {
        unsigned s = p->attr[a].semantic;
        if (s < 32 && (split_mask >> s & 1u)) textAdd(t, "float a%uz [[user(z%u), %s]];\n", a, s, HOW[m]);
      }
  }
  textAdd(t, "};\n");
  if (split_mask) {
    textAdd(t, "struct InUnpacked {\n");
    for (unsigned a = 0; a < 32; a++) for (int h = 0; h < 3; h++) for (int m = 0; m < MODES; m++)
      if (c->attr[a] >> (8 * h + m) & 1) {
        unsigned s = p->attr[a].semantic;
        const char *ty = h != 0 ? "half4" : (s < 32 && sem_w[s] == 1u) ? "float2" : (s < 32 && sem_w[s] == 2u) ? "float3" : "float4";
        textAdd(t, "%s a%u%s;\n", ty, a, h == 0 ? "" : h == 1 ? "l" : "h");
      }
    textAdd(t, "};\n");
  }
  textAdd(t, "struct Out {\n");
  int dsb = c->dualSourceBlend && ((c->exported & 3u) == 3u);
  uint32_t exp_mask = c->exported;
  for (unsigned k = 0; k < 8; k++) if (exp_mask >> k & 1) {
    const char *ty = isUint(c, k) ? "uint4" : isSint(c, k) ? "int4" : "float4";
    if (dsb && k <= 1) textAdd(t, "%s o%u_ [[color(0), index(%u)]];\n", ty, k, k);
    else textAdd(t, "%s o%u_ [[color(%u)]];\n", ty, k, k);
  }
  if (c->depthOut) textAdd(t, "float depth_ [[depth(any)]];\n");
  if (c->stencilOut) textAdd(t, "uint stencil_ [[stencil]];\n");
  if (c->coverageOut) textAdd(t, "uint coverage_ [[sample_mask]];\n");
  int any = exp_mask || c->depthOut || c->stencilOut || c->coverageOut;
  textAdd(t, "};\n#define END { %s", (p->flags & GPU_F_STIPPLE) ? "if (!covered_ || !valid_) discard_fragment(); " : c->kills ? "if (!valid_) discard_fragment(); " : "");
  if (any) {
    textAdd(t, "Out out_;");
    for (unsigned k = 0; k < 8; k++) if (exp_mask >> k & 1) textAdd(t, " out_.o%u_ = o%u_;", k, k);
    if (c->depthOut) textAdd(t, " out_.depth_ = depth_;");
    if (c->stencilOut) textAdd(t, " out_.stencil_ = stencil_;");
    if (c->coverageOut) textAdd(t, " out_.coverage_ = coverage_;");
    textAdd(t, " return out_; }\n");
  } else textAdd(t, "return; }\n");
  if (p->flags & GPU_F_ORDERED) refuse(c, "ordered access");
  if (p->flags & GPU_F_EARLY_Z) textAdd(t, "[[early_fragment_tests]]\n");
  textAdd(t, "[[fragment]] %s main0(In %s [[stage_in]], constant gpuEnv &env [[buffer(0)]], uint lane [[%s]]",
          any ? "Out" : "void", split_mask ? "in_raw_" : "in_", c->pixelSimd ? "thread_index_in_simdgroup" : "thread_index_in_quadgroup");
  unsigned modes = 0;
  for (uint32_t k = 0; k < p->ninit; k++) {
    const gpuInit *g = &p->init[k];
    if (g->kind == GPU_IN_BARY && g->index < 7 && used(c, GPU_IN_BARY)) modes |= 1u << g->index;
  }
  for (unsigned a = 0; a < 32; a++) if (c->planes[a]) modes |= c->attr[a] & 127u;
  pixelBaryArgs(t, modes);
  if (used(c, GPU_IN_FRONT)) textAdd(t, ", bool front_ [[front_facing]]");
  if (used(c, GPU_IN_COVERAGE)) textAdd(t, ", uint mask_ [[sample_mask]]");
  textAdd(t, ") {\nconst float4 pos_ = %s.pos_;\n", split_mask ? "in_raw_" : "in_");
  if (split_mask) {
    textAdd(t, "InUnpacked in_;\n");
    for (unsigned a = 0; a < 32; a++) for (int h = 0; h < 3; h++) for (int m = 0; m < MODES; m++)
      if (c->attr[a] >> (8 * h + m) & 1) {
        unsigned s = p->attr[a].semantic;
        if (h == 0 && s < 32 && (split_mask >> s & 1u))
          textAdd(t, "in_.a%u = float3(in_raw_.a%u, in_raw_.a%uz);\n", a, a, a);
        else
          textAdd(t, "in_.a%u%s = in_raw_.a%u%s;\n", a, h == 0 ? "" : h == 1 ? "l" : "h", a, h == 0 ? "" : h == 1 ? "l" : "h");
      }
  }
  for (unsigned k = 0; k < 8; k++) if (exp_mask >> k & 1) textAdd(t, "%s o%u_ = 0;\n", isUint(c, k) ? "uint4" : isSint(c, k) ? "int4" : "float4", k);
  if (c->depthOut) textAdd(t, "float depth_ = 0.0f;\n");
  if (c->stencilOut) textAdd(t, "uint stencil_ = 0u;\n");
  if (c->coverageOut) textAdd(t, "uint coverage_ = ~0u;\n");
  if (p->flags & GPU_F_STIPPLE) { pixelStipple(t); c->kills = 1; }
  pixelBaryPlanes(t, c->planes, c->attr);
  textAdd(t, "bool valid_ = true;\n");
  c->r.targets_written = c->exported, c->r.writes_depth = c->depthOut, c->r.writes_stencil = c->stencilOut, c->r.writes_coverage = c->coverageOut, c->r.kills = c->kills;
}
void pixelEpilogue(C *c, Text *t) {
  registers(c, t);
  startValues(c, t, startValue);
  textAdd(t, "m126 = !simd_is_helper_thread()%s;\n%s%s}\n", (c->p->flags & GPU_F_STIPPLE) ? " && covered_" : "", c->decl.p ? c->decl.p : "", c->body.p ? c->body.p : "");
}
