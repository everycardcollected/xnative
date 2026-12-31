// Vertex programs. How vertices share waves is not specified: here a wave is one lane, lane 0.
#include "gpuc.h"
enum { VS_CLIP0 = 1u << 22, VS_CLIP1 = 1u << 23, VS_MISC_VEC = 1u << 24, VS_RT_IDX = 1u << 18, VS_VP_IDX = 1u << 19 };
static int vsHasMisc(uint32_t v) { return (v & (VS_MISC_VEC | 0x1f0000u)) != 0; }
static int vsClipBase(uint32_t v, unsigned k) {
  if (vsHasMisc(v)) { if (k == 1) return -2; k--; }
  if ((v & VS_CLIP0) && k-- == 1) return 0;
  return (v & VS_CLIP1) && k == 1 ? 4 : -1;
}
static unsigned vsClipCount(uint32_t v) {
  unsigned n = 0;
  for (unsigned k = 0; k < 8; k++) if ((v >> k & 1u) && (v & (k < 4 ? VS_CLIP0 : VS_CLIP1))) n++;
  return n;
}
int lowerVertexStage(C *c) {
  if (c->now->i.row->enc == E_SOP1 && !strcmp(NAME(c), "s_swappc_b64")) {
    unsigned src0 = F_(0, 8);
    if (src0 >= R_SCC || src0 == R_NULL || (src0 & 1)) refuse(c, "fetch shader sgpr %u", src0);
    const char *lo = rdN(c, src0), *hi = rdN(c, src0 + 1);
    if (c->p->nvfetch == 0) return 1;
    int has_mem = 0;
    for (unsigned k = 0; k < c->p->nvfetch; k++) {
      unsigned row = c->p->vfetch[k].row;
      unsigned mask = c->p->vfetch[k].mask & 0xfu;
      if (!mask) continue;
      unsigned slot = (c->hasVfetchMap && row < 32) ? c->vfetchSlot[row] : row;
      if (slot != 0xffu) { has_mem = 1; break; }
    }
    if (!has_mem) {
      for (unsigned k = 0; k < c->p->nvfetch; k++) {
        unsigned mask = c->p->vfetch[k].mask & 0xfu;
        unsigned vgpr = c->p->vfetch[k].vgpr;
        if (!mask) continue;
        for (unsigned ch = 0; ch < 4; ch++)
          if ((mask >> ch & 1) && vgpr + ch < 256) emitLane(c, "%s = %s;", vop(c, vgpr + ch), ch == 3 ? "0x3f800000u" : "0u");
      }
      return 1;
    }
    c->usesMemory = 1;
    c->usesFormats = 1;
    int id = ++c->label;
    emitLane(c, "{ ulong vbt%d_ = as_type<ulong>(uint2(%s, %s));", id, lo, hi);
    emitLane(c, "if (__builtin_expect(vbt%d_ != 0ul, 1)) {", id);
    emitLane(c, "WinBase vwb%d_ = g_winbase(vbt%d_, WINDOW);", id, id);
    uint32_t loaded_slots = 0u;
    for (unsigned k = 0; k < c->p->nvfetch; k++) {
      unsigned row = c->p->vfetch[k].row;
      unsigned mask = c->p->vfetch[k].mask & 0xfu;
      unsigned vgpr = c->p->vfetch[k].vgpr;
      if (!mask) continue;
      unsigned slot = (c->hasVfetchMap && row < 32) ? c->vfetchSlot[row] : row;
      unsigned inst = (c->hasVfetchMap && row < 32) ? c->vfetchInst[row] : 0u;
      unsigned step = (c->hasVfetchMap && row < 32) ? c->vfetchStep[row] : 0u;
      if (slot == 0xffu) {
        for (unsigned ch = 0; ch < 4; ch++)
          if ((mask >> ch & 1) && vgpr + ch < 256) emitLane(c, "%s = %s;", vop(c, vgpr + ch), ch == 3 ? "0x3f800000u" : "0u");
        continue;
      }
      const char *dname;
      if (slot < 32u) {
        if (!(loaded_slots & (1u << slot))) {
          loaded_slots |= 1u << slot;
          rpMark(c, 1, NULL, tmp(c, "(vbt%d_ + %uul)", id, slot * 16u), "16u", 'r');
          emitLane(c, "uint4 vd%d_%u_ = g_sload4_h(vwb%d_, %uul, WINDOW);", id, slot, id, slot * 16u);
          rxV(c, 1, tmp(c, "(vbt%d_ + %uul)", id, slot * 16u), "4u", 4u, "~0u", tmp(c, "vd%d_%u_", id, slot));
        }
        dname = tmp(c, "vd%d_%u_", id, slot);
      } else {
        rpMark(c, 1, NULL, tmp(c, "(vbt%d_ + %uul)", id, slot * 16u), "16u", 'r');
        emitLane(c, "uint4 vd%d_x%u_ = g_sload4_h(vwb%d_, %uul, WINDOW);", id, k, id, slot * 16u);
        rxV(c, 1, tmp(c, "(vbt%d_ + %uul)", id, slot * 16u), "4u", 4u, "~0u", tmp(c, "vd%d_x%u_", id, k));
        dname = tmp(c, "vd%d_x%u_", id, k);
      }
      const char *idx = !inst ? "fetch_v_" : step == 0 ? "(fetch_i_ - instance_)" : step == 1 ? "fetch_i_" : tmp(c, "((fetch_i_ - instance_) + instance_ / %uu)", step);
      unsigned want = (mask & 8u) ? 4u : (mask & 4u) ? 3u : (mask & 2u) ? 2u : 1u;
      emitLane(c, "{ Buf b_ = g_buf(%s, %s, 0u, 0u, LANE, WINDOW);", dname, idx);
      rpMark(c, 1, "b_.room != 0u", "b_.at", "16u", 'r');
      emitLane(c, "uint4 r_ = g_fetchD(%s.w >> 12 & 0x7fu, %s.w & 0xfffu, b_, %uu, WINDOW);", dname, dname, want);
      c->rxDesc = dname;  // MC2-RT-GPU counting form
      rxF(c, 4, tmp(c, "(%s.w >> 12 & 0x7fu)", dname), tmp(c, "(%s.w & 0xfffu)", dname), "b_", want, "r_");
      for (unsigned ch = 0; ch < 4; ch++)
        if ((mask >> ch & 1) && vgpr + ch < 256) emitLane(c, "%s = r_[%u];", vop(c, vgpr + ch), ch);
      emitLane(c, "}");
    }
    emitLane(c, "} else {");
    for (unsigned k = 0; k < c->p->nvfetch; k++) {
      unsigned row = c->p->vfetch[k].row;
      unsigned mask = c->p->vfetch[k].mask & 0xfu;
      unsigned vgpr = c->p->vfetch[k].vgpr;
      if (!mask) continue;
      unsigned slot = (c->hasVfetchMap && row < 32) ? c->vfetchSlot[row] : row;
      for (unsigned ch = 0; ch < 4; ch++)
        if ((mask >> ch & 1) && vgpr + ch < 256)
          emitLane(c, "%s = %s;", vop(c, vgpr + ch), (slot == 0xffu && ch == 3) ? "0x3f800000u" : "0u");
    }
    emitLane(c, "} }");
    return 1;
  }
  if (c->now->i.row->enc != E_EXP) return 0;
  unsigned en = F_(0, 4), t = F_(4, 6), r[4];
  for (unsigned k = 0; k < 4; k++) r[k] = instField(&c->now->i, 32 + 8 * k, 8);
  if (F_(10, 1)) refuse(c, "halves");
  if (t == 12) {
    if (en == 0xfu) emitLane(c, "o_.pos = as_type<float4>(uint4(%s, %s, %s, %s));", vop(c, r[0]), vop(c, r[1]), vop(c, r[2]), vop(c, r[3]));
    else for (unsigned k = 0; k < 4; k++) if (en >> k & 1) emitLane(c, "o_.pos.%c = as_type<float>(%s);", "xyzw"[k], vop(c, r[k]));
  }
  else if (t >= 13 && t <= 15) {
    uint32_t v = c->p->clip_control;
    int base = vsClipBase(v, t - 12);
    if (base == -2) {
      if ((v & VS_RT_IDX) && (en & 4)) emitLane(c, "o_.rt_index = (%s) & 0x7ffu;", vop(c, r[2]));
      if ((v & VS_VP_IDX) && (en & 4)) emitLane(c, "o_.vp_index = ((%s) >> 16) & 0xfu;", vop(c, r[2]));
    } else if (base >= 0) {
      for (unsigned k = 0; k < 4; k++)
        if ((en >> k & 1) && (v >> (base + k) & 1)) emitLane(c, "o_.clip[%u] = as_type<float>(%s);", base + k, vop(c, r[k]));
    }
    return 1;
  }
  else if (t >= 32) {
    unsigned p = t - 32;
    if (p >= c->p->nattr) return 1; // nobody can read it
    c->params |= 1u << p;
    if (en == 0xfu) emitLane(c, "o_.p%u = uint4(%s, %s, %s, %s);", p, vop(c, r[0]), vop(c, r[1]), vop(c, r[2]), vop(c, r[3]));
    else for (unsigned k = 0; k < 4; k++) if (en >> k & 1) emitLane(c, "o_.p%u.%c = %s;", p, "xyzw"[k], vop(c, r[k]));
  } else if (t == 20) return 1;
  else refuse(c, "target %u", t);
  return 1;
}
static const char *startValue(C *c, const gpuInit *i, unsigned x) {
  (void)c, (void)x;
  return i->kind == GPU_IN_VERTEX_ID ? "vertex_" : i->kind == GPU_IN_INSTANCE_ID ? "instance_" : 0;
}
// a parameter's halves are attributes of their own when the program says it packs them (attr.linear: the low halves, attr.sample: the high ones)
static unsigned compactWidthA(const C *c, unsigned s) {
  if (!c->compactAttrs) return 3u;
  return s < 32u ? (unsigned)((c->attrWidthA >> (2u * s)) & 3u) : 0u;
}
uint32_t compactSplitMask(const C *c) {
  if (!c->compactAttrs) return 0u;
  unsigned base_n = (unsigned)__builtin_popcount(c->extraAttrMask) +
                    (unsigned)__builtin_popcount(c->extraAttrLMask) +
                    (unsigned)__builtin_popcount(c->extraAttrHMask);
  unsigned room = base_n < 31u ? 31u - base_n : 0u;
  uint32_t m = 0u;
  for (unsigned s = 0; s < 32 && room; s++) if (compactWidthA(c, s) == 2u) { m |= 1u << s; room--; }
  return m;
}
// whether a parameter goes out whole: one without halves, or one a pixel program reads whole (a flat attribute of halves: v_interp_mov moves the dword)
static int wholeParam(const C *c, unsigned p) {
  unsigned s = c->p->attr[p].semantic;
  return (!c->p->attr[p].linear && !c->p->attr[p].sample) || (s < 32 && (c->extraAttrMask >> s & 1u));
}
static const char *vecType(unsigned w) { return w == 1u ? "float2" : w == 2u ? "float3" : "float4"; }
static const char *vecSwiz(unsigned w) { return w == 1u ? ".xy" : w == 2u ? ".xyz" : ""; }
void outputMembers(C *c, Text *t) {
  uint32_t emitted_a = 0, emitted_l = 0, emitted_h = 0;
  if (!c->compactAttrs) {
    for (unsigned p = 0; p < 32; p++) if (c->params >> p & 1) {
      int lo = c->p->attr[p].linear, hi = c->p->attr[p].sample;
      unsigned s = c->p->attr[p].semantic;
      if (wholeParam(c, p)) { textAdd(t, "float4 a%u [[user(a%u)]];\n", p, s); if (s < 32) emitted_a |= 1u << s; }
      if (lo) { textAdd(t, "float4 l%u [[user(l%u)]];\n", p, s); if (s < 32) emitted_l |= 1u << s; }
      if (hi) { textAdd(t, "float4 h%u [[user(h%u)]];\n", p, s); if (s < 32) emitted_h |= 1u << s; }
    }
    uint32_t extra_a = c->extraAttrMask & ~emitted_a;
    uint32_t extra_l = c->extraAttrLMask & ~emitted_l;
    uint32_t extra_h = c->extraAttrHMask & ~emitted_h;
    for (unsigned s = 0; s < 32; s++) if (extra_a >> s & 1) textAdd(t, "float4 ea%u [[user(a%u)]];\n", s, s);
    for (unsigned s = 0; s < 32; s++) if (extra_l >> s & 1) textAdd(t, "float4 el%u [[user(l%u)]];\n", s, s);
    for (unsigned s = 0; s < 32; s++) if (extra_h >> s & 1) textAdd(t, "float4 eh%u [[user(h%u)]];\n", s, s);
    return;
  }
  uint32_t split_mask = compactSplitMask(c);
  // Pass 1 (16-byte aligned): float4 and unsplit float3
  for (unsigned p = 0; p < 32; p++) if (c->params >> p & 1) {
    unsigned s = c->p->attr[p].semantic;
    if (wholeParam(c, p)) {
      unsigned w = compactWidthA(c, s);
      if (w == 3u) { textAdd(t, "float4 a%u [[user(a%u)]];\n", p, s); if (s < 32) emitted_a |= 1u << s; }
      else if (w == 2u && !(split_mask >> s & 1u)) { textAdd(t, "float3 a%u [[user(a%u)]];\n", p, s); if (s < 32) emitted_a |= 1u << s; }
    }
  }
  for (unsigned s = 0; s < 32; s++) if ((c->extraAttrMask & ~emitted_a) >> s & 1) {
    unsigned w = compactWidthA(c, s);
    if (w == 3u) textAdd(t, "float4 ea%u [[user(a%u)]];\n", s, s);
    else if (w == 2u && !(split_mask >> s & 1u)) textAdd(t, "float3 ea%u [[user(a%u)]];\n", s, s);
  }
  // Pass 2 (8-byte aligned): float2 (including split float3.xy) and half4 (l/h)
  for (unsigned p = 0; p < 32; p++) if (c->params >> p & 1) {
    int lo = c->p->attr[p].linear, hi = c->p->attr[p].sample;
    unsigned s = c->p->attr[p].semantic;
    if (wholeParam(c, p)) {
      unsigned w = compactWidthA(c, s);
      if (w == 1u || (w == 2u && (split_mask >> s & 1u))) {
        textAdd(t, "float2 a%u [[user(a%u)]];\n", p, s);
        if (s < 32) emitted_a |= 1u << s;
      }
    }
    if (lo && s < 32 && (c->extraAttrLMask >> s & 1u)) { textAdd(t, "half4 l%u [[user(l%u)]];\n", p, s); emitted_l |= 1u << s; }
    if (hi && s < 32 && (c->extraAttrHMask >> s & 1u)) { textAdd(t, "half4 h%u [[user(h%u)]];\n", p, s); emitted_h |= 1u << s; }
  }
  for (unsigned s = 0; s < 32; s++) if ((c->extraAttrMask & ~emitted_a) >> s & 1) {
    unsigned w = compactWidthA(c, s);
    if (w == 1u || (w == 2u && (split_mask >> s & 1u))) textAdd(t, "float2 ea%u [[user(a%u)]];\n", s, s);
  }
  for (unsigned s = 0; s < 32; s++) if ((c->extraAttrLMask & ~emitted_l) >> s & 1) textAdd(t, "half4 el%u [[user(l%u)]];\n", s, s);
  for (unsigned s = 0; s < 32; s++) if ((c->extraAttrHMask & ~emitted_h) >> s & 1) textAdd(t, "half4 eh%u [[user(h%u)]];\n", s, s);
  // Pass 3 (4-byte aligned): split float3.z
  uint32_t emitted_z = 0;
  for (unsigned p = 0; p < 32; p++) if (c->params >> p & 1) {
    unsigned s = c->p->attr[p].semantic;
    if (wholeParam(c, p) && s < 32 && (split_mask >> s & 1u)) {
      textAdd(t, "float a%uz [[user(z%u)]];\n", p, s);
      emitted_z |= 1u << s;
    }
  }
  for (unsigned s = 0; s < 32; s++) if (((c->extraAttrMask & split_mask) & ~emitted_z) >> s & 1)
    textAdd(t, "float ea%uz [[user(z%u)]];\n", s, s);
}
void outputParams(C *c, Text *t, const char *to, const char *from) {
  uint32_t emitted_a = 0, emitted_l = 0, emitted_h = 0;
  const char *hzero = c->compactAttrs ? "half4(0.0h)" : "float4(0.0f)";
  uint32_t split_mask = compactSplitMask(c);
  for (unsigned p = 0; p < 32; p++) if (c->params >> p & 1) {
    unsigned s = c->p->attr[p].semantic;
    if (wholeParam(c, p)) {
      unsigned w = compactWidthA(c, s);
      if (w == 2u && s < 32 && (split_mask >> s & 1u)) {
        textAdd(t, "%s.a%u = as_type<float4>(%s.p%u).xy;\n%s.a%uz = as_type<float>(%s.p%u.z);\n", to, p, from, p, to, p, from, p);
        emitted_a |= 1u << s;
      } else if (w) {
        textAdd(t, "%s.a%u = as_type<float4>(%s.p%u)%s;\n", to, p, from, p, vecSwiz(w));
        if (s < 32) emitted_a |= 1u << s;
      }
    }
    if (c->p->attr[p].linear && (!c->compactAttrs || (s < 32 && (c->extraAttrLMask >> s & 1u)))) {
      textAdd(t, c->compactAttrs ? "%s.l%u = as_type<half4>(ushort4(%s.p%u));\n" : "%s.l%u = float4(as_type<half4>(ushort4(%s.p%u)));\n", to, p, from, p);
      if (s < 32) emitted_l |= 1u << s;
    }
    if (c->p->attr[p].sample && (!c->compactAttrs || (s < 32 && (c->extraAttrHMask >> s & 1u)))) {
      textAdd(t, c->compactAttrs ? "%s.h%u = as_type<half4>(ushort4(%s.p%u >> 16));\n" : "%s.h%u = float4(as_type<half4>(ushort4(%s.p%u >> 16)));\n", to, p, from, p);
      if (s < 32) emitted_h |= 1u << s;
    }
  }
  uint32_t extra_a = c->extraAttrMask & ~emitted_a;
  uint32_t extra_l = c->extraAttrLMask & ~emitted_l;
  uint32_t extra_h = c->extraAttrHMask & ~emitted_h;
  for (unsigned s = 0; s < 32; s++) if (extra_a >> s & 1) {
    unsigned w = compactWidthA(c, s);
    if (w == 2u && (split_mask >> s & 1u)) textAdd(t, "%s.ea%u = float2(0.0f);\n%s.ea%uz = 0.0f;\n", to, s, to, s);
    else if (w) textAdd(t, "%s.ea%u = %s(0.0f);\n", to, s, vecType(w));
  }
  for (unsigned s = 0; s < 32; s++) if (extra_l >> s & 1) textAdd(t, "%s.el%u = %s;\n", to, s, hzero);
  for (unsigned s = 0; s < 32; s++) if (extra_h >> s & 1) textAdd(t, "%s.eh%u = %s;\n", to, s, hzero);
}
// The distant car lights (vertex shader edb2e0267d20f90d), one draw with a square for each light. Its program uses the vertex number only to choose a corner, after the
// matrix of the camera and before the projection, so the square is parallel to the picture and depth, w and colour are the same at all of its corners (read in its code).
int conservativeSquare(const gpuProgram *p) {
  if (!p->code || p->stage != GPU_VERTEX || p->words != 416u) return 0;
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < (size_t)p->words * 4u; i++) h = (h ^ ((const uint8_t *)p->code)[i]) * 0x100000001b3ull;
  return h == 0xe2e904af423696afull;
}
// Half of such a square, a triangle with two sides along the pixels, as one triangle without clip distances that holds the centres of exactly the pixels it touches.
// Counted in pixels from the one that has the right angle, away from it along both sides: the touched pixels are those from 0 to n and 0 to m whose centre is
// before the third side moved out as in conservativeCorner. The two other sides are turned a little: the lower one runs through (n + 1/2, 0) with a rise of
// 1 / (n + 2), so that pixel n of row 0 is in, n + 1 is out, and all of row -1 from -1 on is out; the left one the same with m. That needs no box to cut the tips.
// Right for corners rounded to 1/256 up to 64 pixels wide; above that up to 4 pixels at the tips can be wrong (calculated for sizes up to 512).
static void conservativeSquareCorner(Text *t) {
  textAdd(t, "r = at == 0u ? r0 : at == 1u ? r1 : r2;\n{\n"
    "const float w_ = r0.pos.w, z_ = r0.pos.z;\n"
    "const float2 h_ = float2(as_type<float>(env.group_base[2]), as_type<float>(env.dispatch[2])), a_ = r0.pos.xy, b_ = r1.pos.xy, c_ = r2.pos.xy;\n"
    "const float ab_ = distance_squared(a_, b_), bc_ = distance_squared(b_, c_), ca_ = distance_squared(c_, a_);\n"
    "const uint q_ = bc_ >= max(ab_, ca_) ? 0u : ca_ >= ab_ ? 1u : 2u;\n"   // the right angle
    "const float2 Q_ = q_ == 0u ? a_ : q_ == 1u ? b_ : c_, S_ = q_ == 0u ? b_ : a_, T_ = q_ == 2u ? b_ : c_, S0_ = abs(S_ - Q_), T0_ = abs(T_ - Q_);\n"
    "const bool s_x_ = S0_.x > S0_.y;\n"
    "const float2 far_ = float2(s_x_ ? S_.x : T_.x, s_x_ ? T_.y : S_.y), turn_ = select(float2(-1.0f), float2(1.0f), far_ > Q_);\n"
    // Should a matrix ever turn the square, its own corners stay: then it isn't widened.
    "const bool square_ = max(abs(r1.pos.w - w_), abs(r2.pos.w - w_)) <= 1.0e-4f * w_ && (s_x_ ? S0_.y <= 0.01f * S0_.x && T0_.x <= 0.01f * T0_.y : S0_.x <= 0.01f * S0_.y && T0_.y <= 0.01f * T0_.x);\n"
    "if (!(w_ > 0.0f) || any(far_ == Q_) || ((env.group_base[0] & 8u) != 0u && !(z_ >= 0.0f && z_ <= w_))) r.pos = float4(0.0f, 0.0f, 0.0f, 1.0f);\n"
    "else if (square_) {\n"
    "  const float2 p_ = turn_ * (Q_ / w_ + 1.0f) / (2.0f * h_), L_ = abs(far_ - Q_) / w_ / (2.0f * h_), o_ = floor(p_), e_ = p_ - o_, n_px_ = floor(e_ + L_);\n"
    "  const float2 N_ = n_px_ + 0.5f, t_ = 1.0f / (n_px_ + 2.0f);\n"
    "  const float C_ = L_.x * L_.y + e_.x * L_.y + e_.y * L_.x;\n"   // the third side: x L.y + y L.x = C
    "  float2 v_;\n"
    "  if (at == q_) { v_.x = -(N_.x * t_.x + N_.y) * t_.y / (1.0f - t_.x * t_.y); v_.y = (v_.x - N_.x) * t_.x; }\n"
    "  else if ((at == (q_ == 0u ? 1u : 0u)) == s_x_) { v_.x = (C_ + N_.x * t_.x * L_.x) / (L_.y + t_.x * L_.x); v_.y = (v_.x - N_.x) * t_.x; }\n"
    "  else { v_.y = (C_ + N_.y * t_.y * L_.y) / (L_.x + t_.y * L_.y); v_.x = (v_.y - N_.y) * t_.y; }\n"
    "  r.pos = float4((turn_ * (o_ + 0.5f + v_) * 2.0f * h_ - 1.0f) * w_, z_, w_);\n"
    "}\n}\n");
}
// Conservative rasterisation, which Metal does not have: the program runs for all three corners and every edge moves out until it
// holds each pixel square it touched, by half a pixel times |nx| + |ny| for its unit normal. A new corner is a mix m of the old
// ones, so depth and parameters keep the triangle's own plane. Four clip planes, the triangle's box and half a pixel, cut the tips
// of thin corners. In: scratch / group_base[0] the indices as for a rectangle list, + 4 for a strip; group_base[2], dispatch[2]:
// half a pixel in clip space, floats.
void conservativeVertex(C *c, Text *t, const char *nb, int clips) {
  textAdd(t, "uint at = v %% 3u, base = v - at, add_ = env.scratch == 0ul ? bv_ : any(uint2(env.dispatch[0], env.dispatch[1]) != 0u) ? ((device const uint *)as_type<ulong>(uint2(env.dispatch[0], env.dispatch[1])))[3] : env.group_base[1];\n");
  textAdd(t, "#define CORNER(k) (env.scratch == 0ul ? (k) : (env.group_base[0] & 3u) == 2u ? ((device const uint *)env.scratch)[bv_ + (k)] : uint(((device const ushort *)env.scratch)[bv_ + (k)]))\n");
  textAdd(t, "uint3 k_ = uint3(base, base + 1u, base + 2u);\nif (env.group_base[0] & 4u) { uint s_ = v / 3u; k_ = uint3(s_, s_ + 1u + (s_ & 1u), s_ + 2u - (s_ & 1u)); }\n");
  textAdd(t, "uint3 n_ = uint3(CORNER(k_.x), CORNER(k_.y), CORNER(k_.z));\nuint cut_ = env.scratch == 0ul || !(env.group_base[0] & 4u) ? 0u : (env.group_base[0] & 3u) == 2u ? ~0u : 0xffffu;\nif (cut_ && any(n_ == cut_)) { Out x_ = {}; x_.pos = float4(0.0f, 0.0f, 0.0f, 1.0f); return x_; }\n");
  textAdd(t, "Raw r0 = g_run(env%s, n_.x, i, add_ + n_.x, i_), r1 = g_run(env%s, n_.y, i, add_ + n_.y, i_), r2 = g_run(env%s, n_.z, i, add_ + n_.z, i_);\n", nb, nb, nb);
  if (conservativeSquare(c->p)) { conservativeSquareCorner(t); return; }
  conservativeCorner(c, t, "float2(as_type<float>(env.group_base[2]), as_type<float>(env.dispatch[2]))", "(env.group_base[0] & 8u) != 0u", clips);
}
// Corner `at` of the widened triangle r0, r1, r2 (changed on the way) into r, its four clip distances into box_ and two for the near and
// far plane into zc_. Exec draws these with the depth clamped: a widened corner may lie outside the range while no pixel of the triangle
// does. zclip: whether the game's own state clips; then a triangle that is itself partly outside is cut here.
void conservativeCorner(C *c, Text *t, const char *half, const char *zclip, int clips) {
  textAdd(t, "r = at == 0u ? r0 : at == 1u ? r1 : r2;\nfloat4 box_ = float4(1.0f);\n"
    "const bool cut_z_ = %s && !(r0.pos.z >= 0.0f && r0.pos.z <= r0.pos.w && r1.pos.z >= 0.0f && r1.pos.z <= r1.pos.w && r2.pos.z >= 0.0f && r2.pos.z <= r2.pos.w);\n{\nfloat2 h_ = %s;\n", zclip, half);
  textAdd(t,
    "float3 w_ = float3(r0.pos.w, r1.pos.w, r2.pos.w), g_ = float3(0.0f); float3x3 m_; uint turn_ = at; bool ok_ = false, front_ = all(w_ > 0.0f); float2 lo_ = 0.0f, hi_ = 0.0f;\n"
    "if (front_) {\n"
    "  float2 s0 = r0.pos.xy / w_.x, s1 = r1.pos.xy / w_.y, s2 = r2.pos.xy / w_.z, a_ = s1 - s0, b_ = s2 - s0; float area = a_.x * b_.y - a_.y * b_.x;\n"
    "  lo_ = min(s0, min(s1, s2)) - h_; hi_ = max(s0, max(s1, s2)) + h_;\n"
    "  if (area != 0.0f) {\n"
    "    float2 g1 = float2(b_.y, -b_.x) / area, g2 = float2(-a_.y, a_.x) / area;\n"
    "    g_ = float3(dot(h_, abs(g1 + g2)), dot(h_, abs(g1)), dot(h_, abs(g2)));\n"
    "    m_ = float3x3(float3(1.0f + g_.y + g_.z, -g_.y, -g_.z) / w_, float3(-g_.x, 1.0f + g_.x + g_.z, -g_.z) / w_, float3(-g_.x, -g_.y, 1.0f + g_.x + g_.y) / w_);\n"
    "    ok_ = true;\n"
    "  }\n"
    "} else if (any(w_ > 0.0f)) {\n" // the camera's plane cuts it: the same planes before the division by w
    "  float3 p0 = r0.pos.xyw, p1 = r1.pos.xyw, p2 = r2.pos.xyw, e0 = cross(p1, p2), e1 = cross(p2, p0), e2 = cross(p0, p1); float det = dot(p0, e0);\n"
    "  if (det != 0.0f) {\n"
    "    g_ = float3(dot(h_, abs(e0.xy)), dot(h_, abs(e1.xy)), dot(h_, abs(e2.xy))) / abs(det);\n"
    "    float D_ = 1.0f + dot(g_, w_);\n" // the corners are the columns of the inverse of the three moved planes; D_ below 0 turns the triangle around
    "    m_ = float3x3(float3(D_, 0.0f, 0.0f) - g_ * w_.x, float3(0.0f, D_, 0.0f) - g_ * w_.y, float3(0.0f, 0.0f, D_) - g_ * w_.z) * (D_ < 0.0f ? -1.0f : 1.0f);\n"
    "    if (D_ < 0.0f && at) turn_ = 3u - at;\n"
    "    ok_ = D_ != 0.0f;\n"
    "    lo_ = 1.0e4f; hi_ = -1.0e4f;\n" // the box of the part before the camera: an edge that goes behind it leaves the screen on the side where it meets w = 0
    "    for (uint k = 0u; k < 3u; k++) { float3 a_ = k == 0u ? p0 : k == 1u ? p1 : p2, b_ = k == 0u ? p1 : k == 1u ? p2 : p0;\n"
    "      if (a_.z > 0.0f) { lo_ = min(lo_, a_.xy / a_.z - h_); hi_ = max(hi_, a_.xy / a_.z + h_); }\n"
    "      if ((a_.z > 0.0f) != (b_.z > 0.0f)) { float2 x_ = (a_.xy * b_.z - b_.xy * a_.z) * (a_.z > 0.0f ? -1.0f : 1.0f); lo_ = select(lo_, float2(-1.0e4f), x_ <= 0.0f); hi_ = select(hi_, float2(1.0e4f), x_ >= 0.0f); } }\n"
    "  }\n"
    "}\n"
    "if (ok_) {\n"
    "  float3 u_ = float3(dot(m_[0], float3(1.0f)), dot(m_[1], float3(1.0f)), dot(m_[2], float3(1.0f)));\n"
    "  if (front_ && any(u_ <= 0.0f)) { for (uint k = 0u; k < 3u; k++) m_[k] *= w_; u_ = float3(1.0f); r0.pos /= w_.x; r1.pos /= w_.y; r2.pos /= w_.z; }\n" // past the horizon: keep the cover, drop the perspective
    "  bool plane_ = all(u_ > 0.0f);\n" // else a corner is past the horizon of the triangle's plane: right cover and depth, the corner's own parameters
    "  if (all(isfinite(u_))) {\n"
    "    float3 f_ = m_[turn_] / (plane_ ? u_[turn_] : 1.0f);\n"
    "    r.pos = r0.pos * f_.x + r1.pos * f_.y + r2.pos * f_.z;\n"
    "    box_ = float4(r.pos.xy - lo_ * r.pos.w, hi_ * r.pos.w - r.pos.xy);\n");
  for (int k = 0; k < 8 && clips; k++) textAdd(t, "    r.clip[%d] = dot(float3(r0.clip[%d], r1.clip[%d], r2.clip[%d]), f_);\n", k, k, k, k);
  for (unsigned p = 0; p < 32; p++) if (c->params >> p & 1) {
    // Equal values stay bit for bit: numbers that are not floats are carried this way.
    textAdd(t, "    { bool4 same_ = r0.p%u == r1.p%u && r1.p%u == r2.p%u; ", p, p, p, p);
    if (c->p->attr[p].linear || c->p->attr[p].sample)
      textAdd(t, "uint4 x_; for (uint k = 0u; k < 4u; k++) x_[k] = as_type<uint>(half2(float2(as_type<half2>(r0.p%u[k])) * f_.x + float2(as_type<half2>(r1.p%u[k])) * f_.y + float2(as_type<half2>(r2.p%u[k])) * f_.z));\n", p, p, p);
    else
      textAdd(t, "uint4 x_ = as_type<uint4>(as_type<float4>(r0.p%u) * f_.x + as_type<float4>(r1.p%u) * f_.y + as_type<float4>(r2.p%u) * f_.z);\n", p, p, p);
    textAdd(t, "      if (plane_) r.p%u = select(x_, r0.p%u, same_); }\n", p, p);
  }
  textAdd(t, "  }\n}\n}\nconst float2 zc_ = cut_z_ ? float2(r.pos.z, r.pos.w - r.pos.z) : float2(1.0f);\n");
}
// The clip distances after the program's own `clips`: near and far, then the box if Metal's eight have room for it.
unsigned conservativeClips(unsigned clips) { return clips + 6u <= 8u ? 6u : clips + 2u <= 8u ? 2u : 0u; }
unsigned conservativeVertexClips(const gpuProgram *p, unsigned clips) { return !(p->flags & GPU_F_CONSERVATIVE) || conservativeSquare(p) ? 0u : conservativeClips(clips); }
void conservativeClipText(Text *t, unsigned clips) {
  unsigned n = conservativeClips(clips);
  if (n) textAdd(t, "o.clip[%u] = zc_.x; o.clip[%u] = zc_.y;\n", clips, clips + 1);
  if (n == 6) textAdd(t, "o.clip[%u] = box_.x; o.clip[%u] = box_.y; o.clip[%u] = box_.z; o.clip[%u] = box_.w;\n", clips + 2, clips + 3, clips + 4, clips + 5);
}
// "Once a volume" (exec_metal.m gridOnce): the volumes that pick light tiles and fog cells may run their pixel program once a cell instead of once a triangle. Then every volume gets a depth of its own,
// nearer than the one before, and the cell's depth lets only its first triangle through. pad1: volumes drawn before this draw. The near and far plane still cut by the real depth (zc_).
void conservativeOnceText(const gpuProgram *p, Text *t) {
  if (p->stage == GPU_VERTEX && (p->flags & GPU_F_CONSERVATIVE) && !conservativeSquare(p)) textAdd(t, "if (env.group_base[0] & 16u) o.pos.z = o.pos.w * (float(65534u - env.pad1 - i) / 65535.0f);\n");
}
// "Layers" (exec_metal.m, xn_grid_layers.inc, set GRID_LAYERS n): the same volumes may be spread over the layers of their pass, so that more tiles of the GPU, and with them more of its cores,
// share the pixel work. A triangle's layer is its number in the instance plus the instance's number, modulo the layers the pass has (group_base[0] bits 8 to 15; 0: none, layer 0). The
// widened program runs for all three corners of a triangle and a triangle has three vertex numbers in a row, list or strip (execTopoVertices), so v / 3 is the same at all of its corners.
// A pixel's place is the same in every layer. Only a program made with GPU_F_GRID_LAYERS has these two lines: every other text is what it was.
int gridLayers(const gpuProgram *p) {
  return p->stage == GPU_VERTEX && (p->flags & GPU_F_GRID_LAYERS) && (p->flags & GPU_F_CONSERVATIVE) && !conservativeSquare(p) && !(p->clip_control & VS_RT_IDX);
}
void gridLayersMember(const gpuProgram *p, Text *t) { if (gridLayers(p)) textAdd(t, "uint grid_layer [[render_target_array_index]];\n"); }
void gridLayersText(const gpuProgram *p, Text *t) {
  if (gridLayers(p)) textAdd(t, "{ const uint layers_ = (env.group_base[0] >> 8u) & 0xffu; o.grid_layer = layers_ != 0u ? (v / 3u + i) %% layers_ : 0u; }\n");
}
void vertexPrologue(C *c, Text *t) {
  if (c->usesLds) refuse(c, "group memory");
  textAdd(t, "#define LANE 0u\n#define BALLOT(m) uint(m)\n#define BALLOT64(m) uint2(uint(m), 0u)\n#define ANY(m) (m)\n#define LANES(v, l) (v)\n#define SHUFFLE(v, l) (v)\n"
    "#define FENCE atomic_thread_fence(mem_flags::mem_device | mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
    "#define FENCE_DEV atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);\n"
    "#define FENCE_TEX atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n"
    "#define FENCE_TEX_TG atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n");
  uint32_t cc = c->p->clip_control;
  unsigned nclip = vsClipCount(cc);
  int has_rt = (cc & VS_RT_IDX) != 0, has_vp = (cc & VS_VP_IDX) != 0;
  textAdd(t, "struct Raw { float4 pos;");
  if (nclip) textAdd(t, " float clip[8];");
  if (has_rt) textAdd(t, " uint rt_index;");
  if (has_vp) textAdd(t, " uint vp_index;");
  for (unsigned p = 0; p < 32; p++) if (c->params >> p & 1) textAdd(t, " uint4 p%u;", p);
  textAdd(t, " };\nstruct Out {\nfloat4 pos [[position, invariant]];\n");
  if (nclip + conservativeVertexClips(c->p, nclip)) textAdd(t, "float clip [[clip_distance]] [%u];\n", nclip + conservativeVertexClips(c->p, nclip));
  if (has_rt) textAdd(t, "uint rt_index [[render_target_array_index]];\n");
  if (has_vp) textAdd(t, "uint vp_index [[viewport_array_index]];\n");
  gridLayersMember(c->p, t);
  outputMembers(c, t);
  textAdd(t, "};\n#define END return o_;\nstatic Raw g_run(constant gpuEnv &env, uint vertex_, uint instance_, uint fetch_v_, uint fetch_i_) {\n(void)fetch_v_; (void)fetch_i_;\nRaw o_ = {};\n");
}
void vertexEpilogue(C *c, Text *t) {
  registers(c, t);
  startValues(c, t, startValue);
  textAdd(t, "m126 = true;\n%s%s}\n", c->decl.p ? c->decl.p : "", c->body.p ? c->body.p : "");
  textAdd(t, "[[vertex]] Out main0(constant gpuEnv &env [[buffer(0)]], uint v_ [[vertex_id]], uint bv_ [[base_vertex]], uint i_ [[instance_id]], uint bi_ [[base_instance]]) {\nuint v = v_ - bv_, i = i_ - bi_;\nRaw r;\n");
  if (c->p->flags & GPU_F_RECT) { // 3 corners -> 2 triangles (6 vertices); supports direct, indexed, and indirect RECTLIST
    textAdd(t, "uint at = v %% 6u, base = v / 6u * 3u, add_ = env.scratch == 0ul ? bv_ : any(uint2(env.dispatch[0], env.dispatch[1]) != 0u) ? ((device const uint *)as_type<ulong>(uint2(env.dispatch[0], env.dispatch[1])))[3] : env.group_base[1];\n");
    textAdd(t, "#define CORNER(k) (env.scratch == 0ul ? (k) : env.group_base[0] == 2u ? ((device const uint *)env.scratch)[bv_ + (k)] : uint(((device const ushort *)env.scratch)[bv_ + (k)]))\n");
    textAdd(t, "if (at < 3u) {\n  uint n_ = CORNER(base + at); r = g_run(env, n_, i, add_ + n_, i_);\n} else {\n");
    textAdd(t, "  uint n0_ = CORNER(base), n1_ = CORNER(base + 1u), n2_ = CORNER(base + 2u);\n  Raw r0 = g_run(env, n0_, i, add_ + n0_, i_), r1 = g_run(env, n1_, i, add_ + n1_, i_), r2 = g_run(env, n2_, i, add_ + n2_, i_);\n");
    textAdd(t, "  bool c0 = (r0.pos.x == r1.pos.x && r0.pos.y == r2.pos.y) || (r0.pos.x == r2.pos.x && r0.pos.y == r1.pos.y);\n");
    textAdd(t, "  bool c1 = !c0 && ((r1.pos.x == r0.pos.x && r1.pos.y == r2.pos.y) || (r1.pos.x == r2.pos.x && r1.pos.y == r0.pos.y));\n");
    textAdd(t, "  bool c2 = !c0 && !c1 && ((r2.pos.x == r0.pos.x && r2.pos.y == r1.pos.y) || (r2.pos.x == r1.pos.x && r2.pos.y == r0.pos.y));\n");
    textAdd(t, "  if (!c0 && !c1 && !c2) c0 = true;\n");
    textAdd(t, "  if (c0) {\n    if (at == 3u) r = r2; else if (at == 4u) r = r1; else {\n      r = r2; r.pos = r1.pos + r2.pos - r0.pos;\n");
    for (unsigned p = 0; p < 32; p++) if (c->params >> p & 1) {
      if (c->p->attr[p].linear || c->p->attr[p].sample)
        textAdd(t, "      r.p%u = uint4(as_type<uint>(as_type<half2>(r1.p%u.x) + as_type<half2>(r2.p%u.x) - as_type<half2>(r0.p%u.x)), as_type<uint>(as_type<half2>(r1.p%u.y) + as_type<half2>(r2.p%u.y) - as_type<half2>(r0.p%u.y)), as_type<uint>(as_type<half2>(r1.p%u.z) + as_type<half2>(r2.p%u.z) - as_type<half2>(r0.p%u.z)), as_type<uint>(as_type<half2>(r1.p%u.w) + as_type<half2>(r2.p%u.w) - as_type<half2>(r0.p%u.w)));\n", p, p, p, p, p, p, p, p, p, p, p, p, p);
      else
        textAdd(t, "      r.p%u = as_type<uint4>(as_type<float4>(r1.p%u) + as_type<float4>(r2.p%u) - as_type<float4>(r0.p%u));\n", p, p, p, p);
    }
    textAdd(t, "    }\n  } else if (c1) {\n    if (at == 3u) r = r0; else if (at == 4u) r = r2; else {\n      r = r2; r.pos = r0.pos + r2.pos - r1.pos;\n");
    for (unsigned p = 0; p < 32; p++) if (c->params >> p & 1) {
      if (c->p->attr[p].linear || c->p->attr[p].sample)
        textAdd(t, "      r.p%u = uint4(as_type<uint>(as_type<half2>(r0.p%u.x) + as_type<half2>(r2.p%u.x) - as_type<half2>(r1.p%u.x)), as_type<uint>(as_type<half2>(r0.p%u.y) + as_type<half2>(r2.p%u.y) - as_type<half2>(r1.p%u.y)), as_type<uint>(as_type<half2>(r0.p%u.z) + as_type<half2>(r2.p%u.z) - as_type<half2>(r1.p%u.z)), as_type<uint>(as_type<half2>(r0.p%u.w) + as_type<half2>(r2.p%u.w) - as_type<half2>(r1.p%u.w)));\n", p, p, p, p, p, p, p, p, p, p, p, p, p);
      else
        textAdd(t, "      r.p%u = as_type<uint4>(as_type<float4>(r0.p%u) + as_type<float4>(r2.p%u) - as_type<float4>(r1.p%u));\n", p, p, p, p);
    }
    textAdd(t, "    }\n  } else {\n    if (at == 3u) r = r0; else if (at == 5u) r = r1; else {\n      r = r1; r.pos = r0.pos + r1.pos - r2.pos;\n");
    for (unsigned p = 0; p < 32; p++) if (c->params >> p & 1) {
      if (c->p->attr[p].linear || c->p->attr[p].sample)
        textAdd(t, "      r.p%u = uint4(as_type<uint>(as_type<half2>(r0.p%u.x) + as_type<half2>(r1.p%u.x) - as_type<half2>(r2.p%u.x)), as_type<uint>(as_type<half2>(r0.p%u.y) + as_type<half2>(r1.p%u.y) - as_type<half2>(r2.p%u.y)), as_type<uint>(as_type<half2>(r0.p%u.z) + as_type<half2>(r1.p%u.z) - as_type<half2>(r2.p%u.z)), as_type<uint>(as_type<half2>(r0.p%u.w) + as_type<half2>(r1.p%u.w) - as_type<half2>(r2.p%u.w)));\n", p, p, p, p, p, p, p, p, p, p, p, p, p);
      else
        textAdd(t, "      r.p%u = as_type<uint4>(as_type<float4>(r0.p%u) + as_type<float4>(r1.p%u) - as_type<float4>(r2.p%u));\n", p, p, p, p);
    }
    textAdd(t, "    }\n  }\n}\n");
    if (c->r.stores_memory || c->r.stores_image) refuse(c, "a rectangle's program that stores");
  } else if (c->p->flags & GPU_F_CONSERVATIVE) {
    if (c->r.stores_memory || c->r.stores_image) refuse(c, "a widened triangle's program that stores");
    conservativeVertex(c, t, "", vsClipCount(c->p->clip_control) != 0);
  } else textAdd(t, "r = g_run(env, v, i, v_, i_);\n");
  textAdd(t, "Out o;\no.pos = r.pos;\n"); conservativeOnceText(c->p, t); gridLayersText(c->p, t);
  {
    uint32_t cc = c->p->clip_control;
    unsigned nclip = vsClipCount(cc);
    if (nclip) {
      for (unsigned k = 0, at = 0; k < 8; k++)
        if ((cc >> k & 1u) && (cc & (k < 4 ? VS_CLIP0 : VS_CLIP1))) textAdd(t, "o.clip[%u] = r.clip[%u];\n", at++, k);
    }
    if (conservativeVertexClips(c->p, nclip)) conservativeClipText(t, nclip);
    if (cc & VS_RT_IDX) textAdd(t, "o.rt_index = r.rt_index;\n");
    if (cc & VS_VP_IDX) textAdd(t, "o.vp_index = r.vp_index;\n");
  }
  outputParams(c, t, "o", "r");
  textAdd(t, "return o;\n}\n");
}
