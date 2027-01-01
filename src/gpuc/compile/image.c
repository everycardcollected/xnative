// Images and samplers.
#include "gpuc.h"
#include "shift.h"
typedef struct { unsigned dim, dmask, a16, d16, rs, ss, v, nsa, vaddr; int id; } M;
static const char *const DIM[] = {"1d", "2d", "3d", "cube_array", "1d_array", "2d_array"};
static unsigned reg(const C *c, const M *m, unsigned k) { // the VGPR of address dword k
  if (!m->nsa || k == 0) return m->vaddr + k;
  uint32_t w = c->now->i.word[2 + (k - 1) / 4];
  return w >> (8 * ((k - 1) % 4)) & 255;
}
static const char *dw(C *c, const M *m, unsigned k) { return vop(c, reg(c, m, k)); }
static const char *fl(C *c, const M *m, unsigned k) { return tmp(c, "as_type<float>(%s)", dw(c, m, k)); }
// component k of the coordinates that start at address dword `base`, 16-bit ones two to a dword
static const char *co(C *c, const M *m, unsigned base, unsigned k, int isFloat) {
  if (!m->a16) return isFloat ? fl(c, m, base + k) : dw(c, m, base + k);
  const char *x = dw(c, m, base + k / 2);
  return isFloat ? tmp(c, "float(as_type<half>(ushort(%s%s)))", x, k % 2 ? " >> 16" : "") : tmp(c, "(%s%s & 0xffffu)", x, k % 2 ? " >> 16" : "");
}
static const char *words(C *c, unsigned r, unsigned n) {
  const char *w[8];
  for (unsigned k = 0; k < n; k++) w[k] = rdN(c, r + k);
  return n == 8 ? tmp(c, "uint4(%s, %s, %s, %s), uint4(%s, %s, %s, %s)", w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]) : tmp(c, "uint4(%s, %s, %s, %s)", w[0], w[1], w[2], w[3]);
}
static int isRegsUniform(const C *c, unsigned r, unsigned n) {
  if (!c->hasUniform) return 0;
  for (unsigned k = 0; k < n; k++) if (r + k >= R_SCC || c->uni[r + k] != UNI_UNIF) return 0;
  return 1;
}
static const char *rowOf(C *c, unsigned r, unsigned sampler, int needCls, int *outUnif) { // once per group of registers until one of them changes
  unsigned k = 0, n = sampler ? 4 : 8, v = 0;
  if (sampler) c->usesSamplers = 1; else { c->usesViews = 1; if (needCls) c->usesViewCls = 1; }
  if (c->pass == PASS_TEXT) {
    for (k = 0; k < c->nhrow; k++) {
      if (c->hrow[k].reg == r && c->hrow[k].sampler == sampler && (!c->hrow[k].inLoop || c->hrow[k].inLoop[c->cur])) {
        if (outUnif) *outUnif = c->hrow[k].uniform;
        return tmp(c, "hr%d_", c->hrow[k].label);
      }
    }
  }
  const char *w = words(c, r, n), *e = rdM(c, R_EXEC);
  for (k = 0; k < n; k++) if (c->version[r + k] > v) v = c->version[r + k]; // the latest write among them
  for (k = 0; k < c->nrow; k++) {
    if (c->row[k].reg == r && c->row[k].sampler == sampler && c->row[k].version == v) {
      if (outUnif) *outUnif = c->row[k].uniform;
      if (!sampler && needCls && !c->row[k].hasCls) {
        c->row[k].hasCls = 1;
        c->usesKrMask |= 1ull << (unsigned)c->row[k].label;
        const char *w1 = rdN(c, r + 1);
        emit(c, "kr%d_ = r%d_ ? g_vcls(G_LK(%s != 0u) ? %s : %s[r%d_].word1) : 0u;", c->row[k].label, c->row[k].label, w1, w1, c->row[k].uniform ? "VIEWS_U" : "VIEWS", c->row[k].label);
      }
      return tmp(c, "r%d_", c->row[k].label);
    }
  }
  // Dedicated overflow slots: 62 for views, 63 for samplers, so a view and sampler can never alias.
  unsigned ov = sampler ? 63u : 62u;
  if (c->row[ov].reg == r && c->row[ov].sampler == sampler && c->row[ov].version == v) {
    if (outUnif) *outUnif = c->row[ov].uniform;
    if (!sampler && needCls && !c->row[ov].hasCls) {
      c->row[ov].hasCls = 1;
      c->usesKrMask |= 1ull << ov;
      const char *w1 = rdN(c, r + 1);
      emit(c, "kr%u_ = r%u_ ? g_vcls(G_LK(%s != 0u) ? %s : %s[r%u_].word1) : 0u;", ov, ov, w1, w1, c->row[ov].uniform ? "VIEWS_U" : "VIEWS", ov);
    }
    return tmp(c, "r%u_", ov);
  }
  unsigned slot = c->nrow < 62u ? c->nrow++ : ov;
  if (slot + 1 > c->maxRow) c->maxRow = slot + 1;
  int unif = isRegsUniform(c, r, n) && !rtLaneBlock(c);   // there each lane may have its object's own texture
  c->row[slot].reg = r, c->row[slot].sampler = sampler, c->row[slot].version = v, c->row[slot].label = (int)slot, c->row[slot].uniform = (uint8_t)unif, c->row[slot].hasCls = (uint8_t)(!sampler && needCls);
  if (!sampler && needCls) c->usesKrMask |= 1ull << slot;
  if (outUnif) *outUnif = unif;
  // Reading the execution mask or the operands may have closed the guard, so check again before moving the load.
  // Moving a load into shared slots 62 or 63 would overwrite earlier values inside the guard.
  int can_hoist = (c->pass == PASS_TEXT) && (slot != ov) && (c->dual ? c->inIsland : c->guarded);
  if (can_hoist) {
    for (unsigned j = 0; j < n; j++) {
      if (regHas(&c->guardDefS, r + j) || c->kind[r + j] == KIND_M) { can_hoist = 0; break; }
    }
    if (c->dual) {
      if (regHas(&c->guardDefS, R_EXEC) || regHas(&c->guardDefS, R_EXEC + 1)) can_hoist = 0;
    } else {
      if (regHas(&c->guardDefS, R_EXEC)) can_hoist = 0;
    }
  }
  const char *w1 = sampler ? NULL : rdN(c, r + 1);
  const char *tell = c->dual ? "(m126[0] || m126[1])" : e;
  const char *stmt = sampler
    ? tmp(c, "r%u_ = %s(%s, env, %s, %s);\n", slot, unif ? "g_sampler_u" : "g_sampler", w, tell, sampler == 2 ? "true" : "false")
    : needCls
      ? tmp(c, "r%u_ = %s(%s, env, %s); kr%u_ = r%u_ ? g_vcls(G_LK(%s != 0u) ? %s : %s[r%u_].word1) : 0u;\n", slot, unif ? "g_view_u" : "g_view", w, tell, slot, slot, w1, w1, unif ? "VIEWS_U" : "VIEWS", slot)
      : tmp(c, "r%u_ = %s(%s, env, %s);\n", slot, unif ? "g_view_u" : "g_view", w, tell);
  if (can_hoist) {
    if (c->dual) emitBeforeIsland(c, stmt, strlen(stmt));
    else emitBeforeGuard(c, stmt, strlen(stmt));
  } else {
    emit(c, "%.*s", (int)(strlen(stmt) - 1), stmt);
  }
  return tmp(c, "r%u_", slot);
}
// 16-bit results of a load are floats or integers by the view's format
static void result(C *c, const M *m, const char *type, int load, const char *row, int dualArr) {
  unsigned n = 0;
  char ch[4];
  const char *part[4], *xs = dualArr ? "[h_]" : "";
  int isU4 = !strcmp(type, "uint4");
  for (unsigned k = 0; k < 4; k++) if (m->dmask >> k & 1) {
    ch[n] = "xyzw"[k];
    part[n++] = tmp(c, isU4 ? "x%d_%s.%c" : "as_type<uint>(x%d_%s.%c)", m->id, xs, "xyzw"[k]);
  }
  if (!m->d16) { for (unsigned k = 0; k < n; k++) emitLane(c, "%s = %s;", vop(c, m->v + k), part[k]); return; }
  if (!load && !isU4) {
    for (unsigned k = 0; k < n; k += 2)
      if (k + 1 < n) emitLane(c, "%s = as_type<uint>(half2(x%d_%s.%c, x%d_%s.%c));", vop(c, m->v + k / 2), m->id, xs, ch[k], m->id, xs, ch[k + 1]);
      else emitLane(c, "%s = (%s & 0xffff0000u) | uint(as_type<ushort>(half(x%d_%s.%c)));", vop(c, m->v + k / 2), vop(c, m->v + k / 2), m->id, xs, ch[k]);
    return;
  }
  for (unsigned k = 0; k < n; k += 2)
    if (k + 1 < n) emitLane(c, "%s = g_image16_cls2(k%s, %s, %s);", vop(c, m->v + k / 2), row, part[k], part[k + 1]);
    else emitLane(c, "%s = (%s & 0xffff0000u) | g_image16_cls(k%s, %s);", vop(c, m->v + k / 2), vop(c, m->v + k / 2), row, part[k]);
}
static unsigned coords(unsigned dim) { return dim == 0 ? 1 : dim == 1 || dim == 4 ? 2 : 3; }
static int point(C *c, const M *m, const char *n) {
  int load = !strcmp(n, "image_load"), mip = !strcmp(n, "image_load_mip"), store = !strcmp(n, "image_store"), atomic = !strncmp(n, "image_atomic_", 13);
  if (!load && !mip && !store && !atomic) return 0;
  int rowU = 0;
  const char *row = rowOf(c, m->rs, 0, 1, &rowU), *x = co(c, m, 0, 0, 0), *y = coords(m->dim) > 1 ? co(c, m, 0, 1, 0) : "", *z = coords(m->dim) > 2 ? co(c, m, 0, 2, 0) : "", *l = mip ? co(c, m, 0, coords(m->dim), 0) : "0u";
  const char *usfx = rowU ? "_u" : "";
  if (load || mip) {
    c->r.reads_views = 1;
    if (F_(13, 1) || F_(7, 1)) { c->shared = 1; c->fencePending |= 2; }
    const char *call;
    switch (m->dim) {
    case 0: if (mip) refuse(c, "levels of a 1D image"); call = tmp(c, "g_load1%s(%s, k%s, %s, env)", usfx, row, row, x); break;
    case 1: call = mip ? tmp(c, "g_load2%s(%s, k%s, uint2(%s, %s), %s, env)", usfx, row, row, x, y, l) : tmp(c, "g_load2_0%s(%s, k%s, uint2(%s, %s), env)", usfx, row, row, x, y); break;
    case 2: call = mip ? tmp(c, "g_load3%s(%s, k%s, uint3(%s, %s, %s), %s, env)", usfx, row, row, x, y, z, l) : tmp(c, "g_load3_0%s(%s, k%s, uint3(%s, %s, %s), env)", usfx, row, row, x, y, z); break;
    case 3: call = mip ? tmp(c, "g_loadc%s(%s, k%s, uint2(%s, %s), %s, %s, env)", usfx, row, row, x, y, z, l) : tmp(c, "g_loadc_0%s(%s, k%s, uint2(%s, %s), %s, env)", usfx, row, row, x, y, z); break;
    case 4: if (mip) refuse(c, "levels of a 1D image"); call = tmp(c, "g_load1a%s(%s, k%s, %s, %s, env)", usfx, row, row, x, y); break;
    default: call = mip ? tmp(c, "g_load2a%s(%s, k%s, uint2(%s, %s), %s, %s, env)", usfx, row, row, x, y, z, l) : tmp(c, "g_load2a_0%s(%s, k%s, uint2(%s, %s), %s, env)", usfx, row, row, x, y, z);
    }
    if (!m->d16 && m->dmask && (m->dmask & (m->dmask - 1u)) == 0u) {
      unsigned ch = (unsigned)__builtin_ctz(m->dmask);
      emitLane(c, "%s = %s.%c;", vop(c, m->v), call, "xyzw"[ch]);
    } else {
      emitLane(c, "uint4 x%d_ = %s;", m->id, call);
      result(c, m, "uint4", 1, row, 0);
    }
    return 1;
  }
  c->r.stores_image = 1;
  c->usesUavMark = 1;
  if (c->pass == PASS_TEXT && row[0] == 'r') {
    unsigned sl = (unsigned)atoi(row + 1);
    if (sl < 64u) c->usesMrMask |= 1ull << sl;
  }
  c->fencePending |= 4 | (c->shared ? 1 : 0);
  if (F_(13, 1) || F_(7, 1)) { c->shared = 1; c->sharedStore = 1; c->fencePending |= 1; }
  const char *vw = rowU ? "VIEWS_U" : "VIEWS";
  const char *wr = rowU ? "WRITES_U" : "WRITES";
  const char *mu = rowU ? "g_mark_uav_u" : "g_mark_uav";
  if (store) {
    const char *d[4] = {"0u", "0u", "0u", "0u"};
    unsigned k = 0;
    if (m->d16) refuse(c, "D16");
    for (unsigned s = 0; s < 4; s++) if (m->dmask >> s & 1) d[s] = vop(c, m->v + k++);
    const char *sc;
    switch (m->dim) {
    case 0: sc = tmp(c, "g_store1%s(%s, k%s, uint4(%s, %s, %s, %s), %s, env)", usfx, row, row, d[0], d[1], d[2], d[3], x); break;
    case 1: sc = tmp(c, "g_store2%s(%s, k%s, uint4(%s, %s, %s, %s), uint2(%s, %s), env)", usfx, row, row, d[0], d[1], d[2], d[3], x, y); break;
    case 2: sc = tmp(c, "g_store3%s(%s, k%s, uint4(%s, %s, %s, %s), uint3(%s, %s, %s), env)", usfx, row, row, d[0], d[1], d[2], d[3], x, y, z); break;
    case 3: sc = tmp(c, "g_storec%s(%s, k%s, uint4(%s, %s, %s, %s), uint2(%s, %s), %s, env)", usfx, row, row, d[0], d[1], d[2], d[3], x, y, z); break;
    case 4: sc = tmp(c, "g_store1a%s(%s, k%s, uint4(%s, %s, %s, %s), %s, %s, env)", usfx, row, row, d[0], d[1], d[2], d[3], x, y); break;
    default: sc = tmp(c, "g_store2a%s(%s, k%s, uint4(%s, %s, %s, %s), uint2(%s, %s), %s, env)", usfx, row, row, d[0], d[1], d[2], d[3], x, y, z);
    }
    emitLane(c, "if (G_LK(%s && %s[%s].write)) { if (m%s != %s) { %s; m%s = %s; } %s; } G_TW_UAV(env, %s)",
             row, vw, row, row, row, rpUavMark(c, mu, row, rowU), row, row, sc, row);
    return 1;
  }
  const char *in, *p;
  switch (m->dim) {
  case 0: p = x, in = tmp(c, "%s < t.get_width()", x); break;
  case 1: p = tmp(c, "uint2(%s, %s)", x, y), in = tmp(c, "%s < t.get_width() && %s < t.get_height()", x, y); break;
  case 2: p = tmp(c, "uint3(%s, %s, %s)", x, y, z), in = tmp(c, "%s < t.get_width() && %s < t.get_height() && %s < t.get_depth()", x, y, z); break;
  case 3: p = tmp(c, "uint2(%s, %s), %s %% 6u, %s / 6u", x, y, z, z), in = tmp(c, "%s < t.get_width() && %s < t.get_width() && %s / 6u < t.get_array_size()", x, y, z); break;
  case 4: p = tmp(c, "%s, %s", x, y), in = tmp(c, "%s < t.get_width() && %s < t.get_array_size()", x, y); break;
  default: p = tmp(c, "uint2(%s, %s), %s", x, y, z), in = tmp(c, "%s < t.get_width() && %s < t.get_height() && %s < t.get_array_size()", x, y, z);
  }
  static const struct { const char *n, *f; int sign; } A[] = {{"swap", "exchange", 0}, {"add", "fetch_add", 0}, {"sub", "fetch_sub", 0}, {"smin", "fetch_min", 1}, {"umin", "fetch_min", 0}, {"smax", "fetch_max", 1}, {"umax", "fetch_max", 0}, {"and", "fetch_and", 0}, {"or", "fetch_or", 0}, {"xor", "fetch_xor", 0}, {"cmpswap", "", 0}};
  unsigned k = 0;
  while (k < 11 && strcmp(A[k].n, n + 13)) k++;
  if (k == 11) refuse(c, "not supported");
  if (m->dim == 3) refuse(c, "a cube");
  c->shared = 1, c->sharedStore = 1, c->fencePending |= 4 | atomicPends(c, &c->now->i);
  if (k != 10 && m->dmask == 3u) {
    // A 64-bit texture atomic with a return value needs a separate read because Metal's min and max operations return void.
    const int a64_approx = atom64GlcApprox();
    if (c->pass == PASS_TEXT && F_(13, 1) && !a64_approx) refuse(c, "img atomic64 return");
    if (c->pass == PASS_TEXT && (m->dim != 1 || (k != 4 && k != 6))) refuse(c, "img atomic64 %s dim %u", n + 13, m->dim);
    c->r.atomic64 = 1u;
    if (F_(13, 1)) {
      emitLane(c, "uint x%d_lo = 0u, x%d_hi = 0u;", m->id, m->id);
      const char *op = tmp(c, "const ulong _o = t.read(%s).x; t.atomic_%s(%s, ulong4((ulong(%s) << 32) | ulong(%s))); x%d_lo = uint(_o); x%d_hi = uint(_o >> 32);",
                           p, k == 6 ? "max" : "min", p, vop(c, m->v + 1), vop(c, m->v), m->id, m->id);
      emitLane(c, "if (G_LK(%s && %s[%s].write && g_vcls(%s[%s].word1) == 1u)) { texture%s<ulong, access::read_write> t = %s(texture%s<ulong COMMA access::read_write>, %s); if (%s) { if (m%s != %s) { %s; m%s = %s; } %s } } G_TW_UAV(env, %s)", row, vw, row, vw, row, DIM[m->dim], wr, DIM[m->dim], row, in, row, row, rpUavMark(c, mu, row, rowU), row, row, op, row);
      emitLane(c, "%s = x%d_lo; %s = x%d_hi;", vop(c, m->v), m->id, vop(c, m->v + 1), m->id);
    } else {
      const char *op = tmp(c, "t.atomic_%s(%s, ulong4((ulong(%s) << 32) | ulong(%s)));", k == 6 ? "max" : "min", p,
                           vop(c, m->v + 1), vop(c, m->v));
      emitLane(c, "if (G_LK(%s && %s[%s].write && g_vcls(%s[%s].word1) == 1u)) { texture%s<ulong, access::read_write> t = %s(texture%s<ulong COMMA access::read_write>, %s); if (%s) { if (m%s != %s) { %s; m%s = %s; } %s } } G_TW_UAV(env, %s)", row, vw, row, vw, row, DIM[m->dim], wr, DIM[m->dim], row, in, row, row, rpUavMark(c, mu, row, rowU), row, row, op, row);
    }
    return 1;
  }
  if (c->pass == PASS_TEXT && (k == 10 ? m->dmask != 3u : m->dmask != 1u)) refuse(c, "image atomic dmask %u", m->dmask);
  const char *ty = A[k].sign ? "int" : "uint";
  emitLane(c, "uint x%d_ = 0u;", m->id);
  const char *op = k == 10 ? tmp(c, "uint4 o = uint4(%s, 0u, 0u, 0u); while (!t.atomic_compare_exchange_weak(%s, &o, uint4(%s, 0u, 0u, 0u)) && o.x == %s) {} x%d_ = o.x;", vop(c, m->v + 1), p, vop(c, m->v), vop(c, m->v + 1), m->id)
    : tmp(c, "x%d_ = uint(t.atomic_%s(%s, %s4(%s, 0u, 0u, 0u)).x);", m->id, A[k].f, p, ty, vop(c, m->v));
  emitLane(c, "if (G_LK(%s && %s[%s].write)) { texture%s<%s, access::read_write> t = %s(texture%s<%s COMMA access::read_write>, %s); if (%s) { if (m%s != %s) { %s; m%s = %s; } %s } } G_TW_UAV(env, %s)", row, vw, row, DIM[m->dim], ty, wr, DIM[m->dim], ty, row, in, row, row, rpUavMark(c, mu, row, rowU), row, row, op, row);
  if (F_(13, 1)) emitLane(c, "%s = x%d_;", vop(c, m->v), m->id);
  return 1;
}
static const char *addrMode(uint32_t m) {
  switch (m & 7u) {
  case 0: return "repeat";
  case 1: return "mirrored_repeat";
  case 6: return "clamp_to_border";
  default: return "clamp_to_edge";
  }
}
static const char *cmpFunc(uint32_t f) {
  static const char *const F[8] = {"never", "less", "equal", "less_equal", "greater", "not_equal", "greater_equal", "always"};
  return F[f & 7u];
}
// outBias: what each read through it adds to its level (shift.h); without it a sampler with a bias of its own is refused.
static const char *staticSampler(C *c, unsigned ss, int cmp, int id, char outBias[GPU_SHIFT_TEXT]) {
  if (outBias) outBias[0] = 0;
  if (c->pass != PASS_TEXT) return 0;
  for (unsigned k = 0; k < 4; k++) if (ss + k >= R_SCC || !c->sconstOk[ss + k]) return 0;
  uint32_t w[4] = {c->sconst[ss], c->sconst[ss + 1], c->sconst[ss + 2], c->sconst[ss + 3]};
  if (w[3] == 0x53230001u || (w[0] >> 24 == 0x5eu && w[1] == ~w[0] && !w[2])) return 0; // explicit GfxSamplerWords, not raw RDNA2 static sampler
  if (w[0] == 0u && w[1] == 0u && w[2] == 0u && w[3] == 0u) return 0;
  if (outBias) gpuReadShift(outBias, w, cmp, c->p->stage == GPU_PIXEL && (c->p->forms & SHADER_PIXEL_FORM_SHIFT));
  else if (w[2] & 0x3fffu) return 0;
  uint32_t aniso = (w[0] >> 9) & 7u, mag = (w[2] >> 20) & 3u, min = (w[2] >> 22) & 3u, mip = (w[2] >> 26) & 3u, border = (w[3] >> 30) & 3u;
  uint32_t max_a = ((min & 2u) || (mag & 2u)) && aniso <= 4u ? (1u << aniso) : 1u;
  const char *bc = border == 2u ? "opaque_white" : border == 1u ? "opaque_black" : "transparent_black";
  const char *mf = mip == 0u ? "none" : mip == 1u ? "nearest" : "linear";
  float lo = (float)(w[1] & 4095u) / 256.0f, hi = (float)((w[1] >> 12) & 4095u) / 256.0f;
  if (hi < lo) hi = lo;
  for (unsigned k = 0; k < c->ncsam; k++) {
    if (c->csam[k].cmp == cmp && memcmp(c->csam[k].w, w, sizeof w) == 0)
      return tmp(c, "cs%d_", c->csam[k].id);
  }
  if (c->ncsam < 64) {
    memcpy(c->csam[c->ncsam].w, w, sizeof w);
    c->csam[c->ncsam].cmp = cmp;
    c->csam[c->ncsam].id = id;
    c->ncsam++;
  }
  declare(c, "constexpr sampler cs%d_(coord::normalized, s_address::%s, t_address::%s, r_address::%s, mag_filter::%s, min_filter::%s, mip_filter::%s, max_anisotropy(%u), lod_clamp(%.6ff, %.6ff), border_color::%s%s);\n",
          id, addrMode(w[0]), addrMode(w[0] >> 3), addrMode(w[0] >> 6),
          (mag & 1u) ? "linear" : "nearest", (min & 1u) ? "linear" : "nearest", mf, max_a, lo, hi, bc,
          cmp ? tmp(c, ", compare_func::%s", cmpFunc(w[0] >> 12)) : "");
  return tmp(c, "cs%d_", id);
}
static int sampled(C *c, const M *m, const char *n) {
  int gather = !strncmp(n, "image_gather4", 13);
  const char *s = n + (gather ? 13 : 12);
  int o = 0, b = 0, cmp = 0, d = 0, l = 0, lz = 0, cl = 0;
  if (!gather && strncmp(n, "image_sample", 12)) return 0;
  for (const char *p = s; *p;) {
    if (!strncmp(p, "_lz", 3)) lz = 1, p += 3; else if (!strncmp(p, "_cl", 3)) cl = 1, p += 3; else if (!strncmp(p, "_c", 2)) cmp = 1, p += 2; else if (!strncmp(p, "_b", 2)) b = 1, p += 2;
    else if (!strncmp(p, "_d", 2)) d = 1, p += 2; else if (!strncmp(p, "_l", 2)) l = 1, p += 2; else if (!strncmp(p, "_o", 2)) o = 1, p += 2; else return 0;
  }
  unsigned at = 0, nc = coords(m->dim);
  if (m->dim > 5) refuse(c, "dimension %u", m->dim);
  const char *off = o ? dw(c, m, at++) : 0, *bias = b ? (m->a16 ? tmp(c, "float(as_type<half>(ushort(%s)))", dw(c, m, at)) : fl(c, m, at)) : 0;
  if (b) at++;
  const char *ref = cmp ? fl(c, m, at++) : 0, *g[6] = {0};
  if (d) {
    unsigned ng = m->dim == 0 || m->dim == 4 ? 2 : m->dim == 2 ? 6 : 4;
    if (m->a16) refuse(c, "16-bit gradients");
    for (unsigned k = 0; k < ng; k++) g[k] = fl(c, m, at++);
  }
  const char *x[3], *lod = 0;
  for (unsigned k = 0; k < nc; k++) x[k] = co(c, m, at, k, 1);
  if (l || cl) lod = co(c, m, at, nc, 1);
  int implicit = !l && !lz && !d && !gather;
  int computeQuad = implicit && c->p->stage == GPU_COMPUTE;
  if (implicit && c->p->stage != GPU_COMPUTE && c->p->stage != GPU_PIXEL) refuse(c, "derivatives outside a pixel program");
  if (gather && !l && !lz) refuse(c, "gather with derivatives");
  int rowU = 0, samU = 0;
  const char *row = rowOf(c, m->rs, 0, gather ? 1 : 0, &rowU);
  char sbias[GPU_SHIFT_TEXT] = "";
  const char *csam = staticSampler(c, m->ss, cmp, m->id, sbias);
  const char *sam = csam ? "1u" : rowOf(c, m->ss, cmp ? 2 : 1, 0, &samU);
  c->r.reads_views = 1;
  if (!csam) c->r.reads_samplers = 1;
  const char *rm = rowU ? "READS_U" : "READS";
  const char *sm = samU ? (cmp ? "COMPARE_U" : "SAMPLER_U") : (cmp ? "COMPARE" : "SAMPLER");
  const char *T = tmp(c, cmp ? "%s(depth%s<float>, %s)" : "%s(texture%s<float>, %s)", rm, DIM[m->dim], row), *S = csam ? csam : tmp(c, "%s(%s)", sm, sam), *P, *offs = "";
  const char *cond = csam ? tmp(c, "G_LK(%s)", row) : tmp(c, "G_LK(%s && %s)", row, sam);
  int id = m->id;
  if (computeQuad) { c->quads = 1; if (c->trackSync) c->curHasSync = 1; }
  int dualQuad = c->dual && computeQuad;
  size_t halfAt = 0;
  if (dualQuad) {
    emit(c, "float4 x%d_[2] = {0.0f, 0.0f};", id);
    halfAt = c->body.n;
  }
  // with a level of its own making, every lane samples: a quad's lanes are neighbours whether EXEC has them or not
#define LINE(...) do { if (implicit) emit(c, __VA_ARGS__); else emitLane(c, __VA_ARGS__); } while (0)
  if (computeQuad) { // four lanes in a row are a quad
    if (m->dim == 3) refuse(c, "derivatives of a cube in compute");
    c->crossLane = 1;
    unsigned ng = m->dim == 0 || m->dim == 4 ? 1 : m->dim == 2 ? 3 : 2;
    const char *ty = ng == 1 ? "float" : ng == 2 ? "float2" : "float3", *v = ng == 1 ? x[0] : ng == 2 ? tmp(c, "float2(%s, %s)", x[0], x[1]) : tmp(c, "float3(%s, %s, %s)", x[0], x[1], x[2]);
    emit(c, "%s h%d_ = %s, c%d_ = LANES(h%d_, ushort(LANE & 28u)), u%d_ = LANES(h%d_, ushort((LANE & 28u) + 1u)) - c%d_, w%d_ = LANES(h%d_, ushort((LANE & 28u) + 2u)) - c%d_;", ty, id, v, id, id, id, id, id, id, id, id);
    P = m->dim == 4 ? tmp(c, "h%d_, g_layer(%s)", id, x[1]) : m->dim == 5 ? tmp(c, "h%d_, g_layer(%s)", id, x[2]) : tmp(c, "h%d_", id);
  } else {
    switch (m->dim) {
    case 0: P = x[0]; break;
    case 1: P = tmp(c, "float2(%s, %s)", x[0], x[1]); break;
    case 2: P = tmp(c, "float3(%s, %s, %s)", x[0], x[1], x[2]); break;
    case 3: LINE("Cube q%d_ = g_cube(%s, %s, %s);", id, x[0], x[1], x[2]); P = tmp(c, "q%d_.dir, q%d_.layer", id, id); break;
    case 4: P = tmp(c, "%s, g_layer(%s)", x[0], x[1]); break;
    default: P = tmp(c, "float2(%s, %s), g_layer(%s)", x[0], x[1], x[2]);
    }
  }
  if (o) {
    if (m->dim != 1 && m->dim != 5) refuse(c, "an offset of this dimension");
    LINE("int2 o%d_ = int2(int(%s << 26) >> 26, int(%s << 18) >> 26);", id, off, off);
    offs = tmp(c, ", o%d_", id);
  }
  if (gather) {
    unsigned k = 0;
    while (k < 4 && m->dmask != 1u << k) k++;
    if (k == 4) refuse(c, "dmask %u", m->dmask);
    if (cmp) refuse(c, "not supported");
    emitLane(c, "float4 x%d_ = 0.0f;", id);
    const char *offarg = o ? tmp(c, "o%d_", id) : "int2(0)";
    if (l) {
      if (m->dim != 1) refuse(c, "a level of this dimension");
      emitLane(c, "if (%s) { texture2d<float> t = %s; uint l_ = uint(clamp(rint(%s), 0.0f, float(t.get_num_mip_levels() - 1u))); x%d_ = g_gather(t, %s, %s, l_, %s, %u); }", cond, T, lod, id, S, P, offarg, k);
    } else if (m->dim == 1) {
      emitLane(c, "if (%s) x%d_ = G_GATHER2D(%s, %s, k%s, %s, %s, %s, component::%c);", cond, id, rm, row, row, S, P, offarg, "xyzw"[k]);
    } else if (m->dim == 5) {
      emitLane(c, "if (%s) x%d_ = G_GATHER2DA(%s, %s, k%s, %s, float2(%s, %s), g_layer(%s), %s, component::%c);", cond, id, rm, row, row, S, x[0], x[1], x[2], offarg, "xyzw"[k]);
    } else if (m->dim == 3) {
      emitLane(c, "if (%s) x%d_ = %s.gather(%s, %s, component::%c);", cond, id, T, S, P, "xyzw"[k]);
    } else refuse(c, "dimension %u", m->dim);
    M all = *m;
    all.dmask = 15;
    result(c, &all, "float4", 1, row, 0);
    return 1;
  }
  static const char *const G[] = {"", "gradient2d", "gradient3d", "gradientcube", "", "gradient2d"};
  const char *how = "";
  const char *rawW2 = 0, *rawBias = 0;
  if (!csam && !cmp && !lz && !l && !gather && !(c->sconstOk[m->ss + 2] && (c->sconst[m->ss + 2] & 0x3fffu) == 0u)) {
    rawW2 = rdN(c, m->ss + 2);
    rawBias = tmp(c, "g_raw_bias(%s)", rawW2);
  }
  const int pixelGrad = implicit && c->p->stage == GPU_PIXEL && (!rowU || (!csam && !samU)) && *G[m->dim];
  if (csam && (d || pixelGrad) && gpuSampAniso(&c->sconst[m->ss])) gpuReadShift(sbias, &c->sconst[m->ss], cmp, 0);
  const char *totBias = b ? (sbias[0] ? tmp(c, "((%s) + %s)", bias, sbias) : bias) : (sbias[0] ? tmp(c, "%s", sbias) : 0);
  if (rawBias) totBias = totBias ? tmp(c, "((%s) + %s)", totBias, rawBias) : rawBias;
  // Keep derivatives outside a lane-varying validity guard. Array
  // layer and depth-reference arguments are not texture coordinates.
  if (pixelGrad) {
    const char *ty = m->dim == 2 || m->dim == 3 ? "float3" : "float2";
    const char *uv = m->dim == 3 ? tmp(c, "q%d_.dir", id) :
                     m->dim == 5 ? tmp(c, "float2(%s, %s)", x[0], x[1]) : P;
    emit(c, "%s u%d_ = dfdx(%s), w%d_ = dfdy(%s);", ty, id, uv, id, uv);
  }
  if (lz) how = ", level(0.0f)";
  else if (l) how = tmp(c, ", level(%s)", lod);
  else if (d || computeQuad || pixelGrad) {
    const char *dx, *dy;
    if (computeQuad || pixelGrad) dx = tmp(c, "u%d_", id), dy = tmp(c, "w%d_", id);
    else if (m->dim == 1 || m->dim == 5) dx = tmp(c, "float2(%s, %s)", g[0], g[1]), dy = tmp(c, "float2(%s, %s)", g[2], g[3]);
    else if (m->dim == 2) dx = tmp(c, "float3(%s, %s, %s)", g[0], g[1], g[2]), dy = tmp(c, "float3(%s, %s, %s)", g[3], g[4], g[5]);
    else if (m->dim == 3) dx = tmp(c, "g_face(q%d_.face, 2.0f * %s, 2.0f * %s, 0.0f)", id, g[0], g[1]), dy = tmp(c, "g_face(q%d_.face, 2.0f * %s, 2.0f * %s, 0.0f)", id, g[2], g[3]);
    else dx = dy = "";
    if (m->dim == 0 || m->dim == 4) how = ""; // Metal's 1D images have one level
    else {
      if (!b && !sbias[0] && rawW2) {
        if (computeQuad) {
          LINE("if (G_UL(%s & 0x3fffu)) { float sc%d_ = exp2(g_raw_bias(%s)); %s *= sc%d_; %s *= sc%d_; }", rawW2, id, rawW2, dx, id, dy, id);
        } else {
          const char *gty = (m->dim == 2 || m->dim == 3) ? "float3" : "float2";
          LINE("%s dx%d_ = %s, dy%d_ = %s; if (G_UL(%s & 0x3fffu)) { float sc%d_ = exp2(g_raw_bias(%s)); dx%d_ *= sc%d_; dy%d_ *= sc%d_; }", gty, id, dx, id, dy, rawW2, id, rawW2, id, id, id, id);
          dx = tmp(c, "dx%d_", id), dy = tmp(c, "dy%d_", id);
        }
      } else if (totBias) {
        LINE("float sc%d_ = exp2(%s);", id, totBias);
        dx = tmp(c, "(%s) * sc%d_", dx, id), dy = tmp(c, "(%s) * sc%d_", dy, id);
      }
      how = tmp(c, ", %s(%s, %s)%s", G[m->dim], dx, dy, cl ? tmp(c, ", min_lod_clamp(%s)", lod) : "");
    }
  } else if (totBias) how = tmp(c, ", bias(%s)%s", totBias, cl ? tmp(c, ", min_lod_clamp(%s)", lod) : "");
  else if (cl) how = tmp(c, ", min_lod_clamp(%s)", lod);
  if (m->dim == 0 || m->dim == 4) how = "";
  if (cmp && m->dim != 1 && m->dim != 5 && m->dim != 3) refuse(c, "dimension %u", m->dim);
  if (dualQuad) {
    if (cmp) emit(c, "if (%s) x%d_[h_].x = %s.sample_compare(%s, %s, %s%s%s);", cond, id, T, S, P, ref, how, offs);
    else emit(c, "if (%s) x%d_[h_] = %s.sample(%s, %s%s%s);", cond, id, T, S, P, how, offs);
    if (c->pass == PASS_TEXT) {
      char *one = strdup(c->body.p + halfAt);
      c->body.n = halfAt;
      c->body.p[halfAt] = 0;
      textAdd(&c->body, "{ constexpr uint h_ = 0u;\n%s}\n{ constexpr uint h_ = 1u;\n%s}\n", one, one);
      free(one);
    }
  } else if (!implicit && !m->d16 && m->dmask && (m->dmask & (m->dmask - 1u)) == 0u && (!cmp || m->dmask == 1u)) {
    unsigned ch = (unsigned)__builtin_ctz(m->dmask);
    if (cmp) emitLane(c, "%s = %s ? as_type<uint>(%s.sample_compare(%s, %s, %s%s%s)) : 0u;", vop(c, m->v), cond, T, S, P, ref, how, offs);
    else emitLane(c, "%s = %s ? as_type<uint>(%s.sample(%s, %s%s%s).%c) : 0u;", vop(c, m->v), cond, T, S, P, how, offs, "xyzw"[ch]);
    return 1;
  } else {
    LINE("float4 x%d_ = 0.0f;", id);
    if (cmp) LINE("if (%s) x%d_.x = %s.sample_compare(%s, %s, %s%s%s);", cond, id, T, S, P, ref, how, offs);
    else LINE("if (%s) x%d_ = %s.sample(%s, %s%s%s);", cond, id, T, S, P, how, offs);
  }
  result(c, m, "float4", 0, row, dualQuad);
  return 1;
}
int lowerImage(C *c) {
  if (c->now->i.row->enc != E_MIMG) return 0;
  const Inst *i = &c->now->i;
  const char *n = NAME(c);
  M m = {.dim = F_(3, 3), .dmask = F_(8, 4), .a16 = instField(i, 62, 1), .d16 = instField(i, 63, 1), .rs = instField(i, 48, 5) * 4, .ss = instField(i, 53, 5) * 4, .v = instField(i, 40, 8), .nsa = F_(1, 2), .vaddr = instField(i, 32, 8), .id = ++c->label};
  if (!strncmp(n, "image_bvh", 9)) {
    int is64 = !strcmp(n, "image_bvh64_intersect_ray");
    if (!is64 && strcmp(n, "image_bvh_intersect_ray")) refuse(c, "not supported");
    if (F_(16, 2) || m.a16 || m.d16) refuse(c, "bvh modifiers");
    c->usesMemory = 1;
    if (c->pass == PASS_TEXT) c->usesBvh++;
    if (c->pass == PASS_TEXT && c->rtNative && !rtInLoop(c)) refuse(c, "rt-native: ray loop not lowered");
    const char *np = is64 ? tmp(c, "(ulong(%s) | (ulong(%s) << 32))", dw(c, &m, 0), dw(c, &m, 1)) : tmp(c, "ulong(%s)", dw(c, &m, 0));
    int c0 = (c->pass == PASS_TEXT && m.rs < R_SCC && c->sconstOk[m.rs]);
    int c1 = (c->pass == PASS_TEXT && m.rs + 1 < R_SCC && c->sconstOk[m.rs + 1]);
    const char *base_e;
    if (c0 && c1) {
      uint64_t bv = (((uint64_t)(c->sconst[m.rs + 1] & 0xffu) << 32) | (uint64_t)c->sconst[m.rs]) << 8;
      base_e = bv ? tmp(c, "0x%llxul", (unsigned long long)bv) : "0ul";
    } else if (c1 && (c->sconst[m.rs + 1] & 0xffu) == 0u) {
      base_e = tmp(c, "(ulong(%s) << 8)", rdN(c, m.rs));
    } else {
      const char *sr0 = rdN(c, m.rs), *sr1 = rdN(c, m.rs + 1);
      base_e = tmp(c, "(((ulong(%s & 0xffu) << 32) | ulong(%s)) << 8)", sr1, sr0);
    }
    const char *sort_e = c1 ? ((c->sconst[m.rs + 1] >> 31) ? "true" : "false")
                            : tmp(c, "((%s >> 31) != 0u)", rdN(c, m.rs + 1));
    unsigned b = is64 ? 2u : 1u;
    const char *tmax = fl(c, &m, b);
    const char *ox = fl(c, &m, b + 1), *oy = fl(c, &m, b + 2), *oz = fl(c, &m, b + 3);
    const char *dx = fl(c, &m, b + 4), *dy = fl(c, &m, b + 5), *dz = fl(c, &m, b + 6);
    const char *ix = fl(c, &m, b + 7), *iy = fl(c, &m, b + 8), *iz = fl(c, &m, b + 9);
    // Mark the 128 bytes read for the traversal node.
    rpMark(c, 1, tmp(c, "(%s & 7ul) < 6ul", np), tmp(c, "(%s + ((%s & ~7ul) << 3))", base_e, np), "128u", 'r');
    rxBvh(c, tmp(c, "(%s & 7ul) < 6ul", np), tmp(c, "(%s + ((%s & ~7ul) << 3))", base_e, np), "128u");
    emitLane(c, "uint4 x%d_ = g_bvh_intersect(%s, %s, %s, %s, float3(%s, %s, %s), float3(%s, %s, %s), float3(%s, %s, %s), bvh_win_);",
             m.id, np, base_e, sort_e, tmax, ox, oy, oz, dx, dy, dz, ix, iy, iz);
    result(c, &m, "uint4", 1, "0u", 0);
    return 1;
  }
  if (F_(16, 2)) refuse(c, "TFE or LWE");
  if (F_(15, 1)) refuse(c, "a resource of four words");
  if (m.dim > 5) refuse(c, "dimension %u", m.dim);
  if (point(c, &m, n)) { if (F_(12, 1) == 0) refuse(c, "normalized"); return 1; }
  if (!strcmp(n, "image_get_resinfo")) {
    int rowU = 0;
    const char *row = rowOf(c, m.rs, 0, m.d16 ? 1 : 0, &rowU), *l = dw(c, &m, 0);
    const char *am = rowU ? "ANYOF_U" : "ANYOF";
    c->r.reads_views = 1;
    emitLane(c, "uint4 x%d_ = 0u;", m.id);
    if (m.dim == 0) emitLane(c, "if (G_LK(%s)) { uint l_ = %s; x%d_ = uint4(l_ == 0u ? %s(texture1d<uint>, %s).get_width() : 0u, 1u, 1u, 1u); }", row, l, m.id, am, row);
    else if (m.dim == 4) emitLane(c, "if (G_LK(%s)) { texture1d_array<uint> t = %s(texture1d_array<uint>, %s); uint l_ = %s; if (l_ == 0u) x%d_.xyz = uint3(t.get_width(), t.get_array_size(), 1u); x%d_.w = 1u; }", row, am, row, l, m.id, m.id);
    else if (m.dmask == 8u) emitLane(c, "if (G_LK(%s)) x%d_.w = %s(texture%s<uint>, %s).get_num_mip_levels();", row, m.id, am, DIM[m.dim], row);
    else {
      const char *rx = (m.dmask & 1u) ? "t.get_width(l_)" : "0u";
      const char *ry = (m.dmask & 2u) ? "t.get_height(l_)" : "0u";
      const char *rz = !(m.dmask & 4u) ? "0u" : m.dim == 2 ? "t.get_depth(l_)" : m.dim == 5 ? "t.get_array_size()" : m.dim == 3 ? "t.get_array_size() * 6u" : "1u";
      emitLane(c, "if (G_LK(%s)) { texture%s<uint> t = %s(texture%s<uint>, %s); uint l_ = %s, n_ = t.get_num_mip_levels(); if (l_ < n_) x%d_.xyz = uint3(%s, %s, %s); x%d_.w = n_; }",
               row, DIM[m.dim], am, DIM[m.dim], row, l, m.id, rx, ry, rz, m.id);
    }
    result(c, &m, "uint4", 1, row, 0);
    return 1;
  }
  if (!strcmp(n, "image_get_lod")) {
    if (c->p->stage != GPU_PIXEL) refuse(c, "outside a pixel program");
    // 2D (1) and 2D array (5): the LOD needs only the spatial (x, y) coordinates, never the layer.
    if (m.dim != 1 && m.dim != 5) refuse(c, "dimension %u", m.dim);
    const char *tt = m.dim == 5 ? "texture2d_array<float>" : "texture2d<float>";
    int rowU = 0, samU = 0;
    const int shift = (c->p->forms & SHADER_PIXEL_FORM_SHIFT) != 0;
    char sbias[GPU_SHIFT_TEXT] = "", top[2 * GPU_SHIFT_TEXT + 96] = "";
    const char *row = rowOf(c, m.rs, 0, 0, &rowU), *csam = staticSampler(c, m.ss, 0, m.id, shift ? sbias : NULL), *sam = csam ? "1u" : rowOf(c, m.ss, 1, 0, &samU), *x = co(c, &m, 0, 0, 1), *y = co(c, &m, 0, 1, 1);
    c->r.reads_views = 1;
    if (!csam) c->r.reads_samplers = 1;
    const char *rm = rowU ? "READS_U" : "READS";
    const char *S = csam ? csam : tmp(c, "%s(%s)", samU ? "SAMPLER_U" : "SAMPLER", sam);
    const char *cond = csam ? tmp(c, "G_LK(%s)", row) : tmp(c, "G_LK(%s && %s)", row, sam);
    if (sbias[0]) {
      const char *level = tmp(c, "t.calculate_unclamped_lod(s, p) + %s", sbias);
      gpuLodShift(top, &c->sconst[m.ss], level, "t");
    }
    const char *q0 = (m.dmask & 1u) && sbias[0] ? tmp(c, " x%d_.x = %s;", m.id, top) : (m.dmask & 1u) ? tmp(c, " x%d_.x = t.calculate_clamped_lod(s, p);", m.id) : "";
    const char *q1 = (m.dmask & 2u) && sbias[0] ? tmp(c, " x%d_.y = t.calculate_unclamped_lod(s, p) + %s;", m.id, sbias) : (m.dmask & 2u) ? tmp(c, " x%d_.y = t.calculate_unclamped_lod(s, p);", m.id) : "";
    emit(c, "float4 x%d_ = 0.0f; if (%s) { %s t = %s(%s, %s); sampler s = %s; float2 p = float2(%s, %s);%s%s }", m.id, cond, tt, rm, tt, row, S, x, y, q0, q1);
    result(c, &m, "float4", 0, row, 0);
    return 1;
  }
  return sampled(c, &m, n);
}
