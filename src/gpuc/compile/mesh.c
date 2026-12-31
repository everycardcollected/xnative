// Mesh programs: lane n of a group exports vertex n and primitive n. A thread keeps what it exports and hands it to Metal when its wave ends, so a
// primitive nobody exported is a culled one and not what the memory held.
#include "gpuc.h"
enum { CLIP0 = 1 << 22, CLIP1 = 1 << 23 };
// which of the clip distances 0 to 7 a position export carries (pos1 and on, those PA_CL_VS_OUT_CNTL has): the first one, -1 none
static int clipBase(const C *c, unsigned k) {
  uint32_t v = c->p->clip_control;
  if (v & CLIP0 && k-- == 1) return 0;
  return v & CLIP1 && k == 1 ? 4 : -1;
}
static int lowerExport(C *c) {
  unsigned en = F_(0, 4), t = F_(4, 6), r[4];
  for (unsigned k = 0; k < 4; k++) r[k] = instField(&c->now->i, 32 + 8 * k, 8);
  if (F_(10, 1)) refuse(c, "halves");
  const char *oo = c->dual ? "o_[h_]" : "o_", *vx = c->dual ? "vertex_[h_]" : "vertex_", *pr = c->dual ? "prim_[h_]" : "prim_";
  if (t == 12) {
    for (unsigned k = 0; k < 4; k++) if (en >> k & 1) emitLane(c, "%s.pos.%c = as_type<float>(%s);", oo, "xyzw"[k], vop(c, r[k]));
    if (en) emitLane(c, "%s = true;", vx); // without a channel: what a group that draws nothing owes the hardware
  } else if (t >= 13 && t <= 15) {
    int base = clipBase(c, t - 12);
    if (base < 0) refuse(c, "target %u", t);
    for (unsigned k = 0; k < 4; k++) if (en >> k & 1 && c->p->clip_control >> (base + k) & 1) emitLane(c, "%s.clip[%u] = as_type<float>(%s);", oo, base + k, vop(c, r[k]));
  } else if (t == 20) { // 9 bits a corner with an edge flag above each; bit 31: no primitive
    if (!(en & 1)) refuse(c, "a primitive without its corners");
    emitLane(c, "%s = %s;", pr, vop(c, r[0]));
  } else if (t >= 32) {
    unsigned p = t - 32;
    if (p >= c->p->nattr) return 1; // nobody can read it
    c->params |= 1u << p;
    for (unsigned k = 0; k < 4; k++) if (en >> k & 1) emitLane(c, "%s.p%u.%c = %s;", oo, p, "xyzw"[k], vop(c, r[k]));
  } else refuse(c, "target %u", t);
  return 1;
}
int lowerMesh(C *c) {
  if (c->now->i.row->enc == E_EXP) return lowerExport(c);
  if (c->now->i.row->enc != E_SOPP || strcmp(NAME(c), "s_sendmsg")) return 0;
  if (F_(0, 16) != 9) refuse(c, "message 0x%x", F_(0, 16)); // GS_ALLOC_REQ: m0 = vertices | primitives << 12
  const char *m = rdN(c, R_M0);
  emit(c, "sent_ = true; count_ = (%s & 0x7ffu) ? (%s >> 12) & 0x7ffu : 0u;", m, m);
  return 1;
}
// Of the hardware's own registers only what `value` gives is known: a program that wants more of them is refused.
static void startRegisters(C *c) {
  const Block *b = &c->block[0];
  for (unsigned r = 0; r < 8; r++) if (r != 3 && regHas(&b->in, r)) refuse(c, "a hardware start value in s%u", r);
  if (!regHas(&b->in, 3)) return;
  for (uint32_t k = 0; k < b->count; k++) {
    const Op *o = &c->op[b->first + k];
    if (regHas(&o->use, 3)) {
      int wave = !strcmp(o->i.row->name, "s_bfe_u32") && instField(&o->i, 0, 8) == 3 && instField(&o->i, 8, 8) == 255 && o->i.literal == 0x40018;
      if (!wave) { c->now = (Op *)(uintptr_t)o; refuse(c, "more of the wave's start value than its number"); }
    }
    if (regHas(&o->def, 3) || !regHas(&o->after, 3)) return;
  }
  refuse(c, "more of the wave's start value than its number");
}
static unsigned clips(const C *c) { // enabled clip distances
  unsigned n = 0;
  for (unsigned k = 0; k < 8; k++) n += c->p->clip_control >> k & 1;
  return n;
}
// Conservative rasterisation of a mesh program (vertex.c has the rule). Every triangle needs corners of its own, more than Metal's 256 for a
// full group. So exec launches each group WIDE_SLICES times (EXEC_TOPO_WIDE_LIST), every copy runs the whole program and draws its 43 triangles.
// Only the first 32 threads hand triangles to Metal: what the next 32 wrote (places 32 to 42) came out missing or stretched over the picture
// [M, 22 Dec 2026: full cable groups fbaaa546233fbd52; why is not known]. The same places written by the first 32 are right.
// 0: not asked for; 2: widened; 1: asked for, but the program can't run several times or has no room: the first copy draws as usual.
int meshWide(const gpuProgram *p, unsigned clips, unsigned attr_bytes, unsigned raw_bytes, unsigned waves, unsigned lds_bytes, int no) {
  if (!(p->flags & GPU_F_CONSERVATIVE)) return 0;
  unsigned own = p->mesh_vertices * raw_bytes + 4u * (p->mesh_primitives + waves);
  return no || p->mesh_topology != 2 || p->mesh_primitives > WIDE_SLICES * WIDE_PRIMS || own + lds_bytes > 32768u - 64u ||
         3u * WIDE_PRIMS * (16u + 4u * (clips + conservativeClips(clips)) + attr_bytes) > 32768u ? 1 : 2;
}
// What the end of the program calls: WIDE_OUT for each lane, WIDE_COUNT once, and when every wave has ended meshWideEnd. env.dispatch[0]: the game's number of groups (0: indirect); group_base: bit 3 of the first is the
// game's own depth clip, the others half a pixel as floats.
void meshWideText(C *c, Text *t, int wide, unsigned clips, unsigned waves) {
  const gpuProgram *p = c->p; unsigned V = p->mesh_vertices, P = p->mesh_primitives, room = waves * 32u, lanes = room * (c->dual ? 2u : 1u);
  textAdd(t, "inline uint g_number(uint3 at, uint3 n, constant gpuEnv &env) { if (env.dispatch[0]) n = uint3(env.dispatch[0], env.dispatch[1], env.dispatch[2]); return at.x + n.x * (at.y + n.y * at.z); }\n");
  if (wide == 1) {
    static const char XYZ[] = "xyz";
    textAdd(t, "inline void g_same(Mesh mesh_, constant gpuEnv &env, thread const Raw &r, bool vertex_, uint prim_, bool send_, uint count_, uint index_) {\n");
    textAdd(t, "if (vertex_ && index_ < %uu) {\nVertex o;\no.pos = r.pos;\nconst float4 box_ = 1.0f; const float2 zc_ = (env.group_base[0] & 8u) ? float2(r.pos.z, r.pos.w - r.pos.z) : float2(1.0f);\n", V);
    for (unsigned k = 0, at = 0; k < 8; k++) if (p->clip_control >> k & 1) textAdd(t, "o.clip[%u] = r.clip[%u];\n", at++, k);
    conservativeClipText(t, clips);
    outputParams(c, t, "o", "r");
    textAdd(t, "mesh_.set_vertex(index_, o);\n}\nif (index_ < %uu) {\nuint3 i = (uint3(prim_) >> uint3(0u, 10u, 20u)) & 511u;\nPrimitive q;\nq.culled = (prim_ >> 31) != 0u", P);
    for (unsigned k = 0; k <= p->mesh_topology; k++) textAdd(t, " || i.%c >= %uu", XYZ[k], V);
    textAdd(t, ";\nif (q.culled) i = 0u;\n");
    for (unsigned k = 0; k <= p->mesh_topology; k++) textAdd(t, "mesh_.set_index(index_ * %uu + %uu, uchar(i.%c));\n", p->mesh_topology + 1, k, XYZ[k]);
    textAdd(t, "mesh_.set_primitive(index_, q);\n}\nif (send_) mesh_.set_primitive_count(min(count_, %uu));\n}\n#define WIDE_OUT(o, v, p, i) g_same(mesh_, env, o, v, p, false, 0u, i);\n#define WIDE_COUNT(s, n) if (s) mesh_.set_primitive_count(min(n, %uu));\n", P, P);
    return;
  }
  textAdd(t, "inline void g_wide(Mesh mesh_, constant gpuEnv &env, threadgroup const Raw *tv_, threadgroup const uint *tp_, threadgroup const uint *tn_, uint slice_, uint index_) {\n"
    "uint n_ = 0u; for (uint s = 0u; s < %uu; s++) n_ = max(n_, tn_[s]);\nn_ = min(n_, %uu);\nconst uint first_ = slice_ * %uu, mine_ = n_ > first_ ? min(n_ - first_, %uu) : 0u;\n"
    "if (index_ == 0u) mesh_.set_primitive_count(mine_);\nfor (uint own_ = index_; index_ < 32u && own_ < mine_; own_ += 32u) {\n"
    "uint prim_ = first_ + own_ < %uu ? tp_[first_ + own_] : 0x80000000u;\nuint3 c_ = (uint3(prim_) >> uint3(0u, 10u, 20u)) & 511u;\nPrimitive q;\nq.culled = (prim_ >> 31) != 0u || any(c_ >= %uu);\nif (q.culled) c_ = 0u;\n"
    "for (uint at = 0u; at < 3u; at++) {\nRaw r0 = tv_[c_.x], r1 = tv_[c_.y], r2 = tv_[c_.z], r;\n",
    waves, P, WIDE_PRIMS, WIDE_PRIMS, lanes < P ? lanes : P, lanes < V ? lanes : V);
  conservativeCorner(c, t, "float2(as_type<float>(env.group_base[1]), as_type<float>(env.group_base[2]))", "(env.group_base[0] & 8u) != 0u", clips != 0);
  textAdd(t, "Vertex o;\no.pos = r.pos;\n");
  for (unsigned k = 0, at = 0; k < 8; k++) if (p->clip_control >> k & 1) textAdd(t, "o.clip[%u] = r.clip[%u];\n", at++, k);
  conservativeClipText(t, clips);
  outputParams(c, t, "o", "r");
  textAdd(t, "mesh_.set_vertex(own_ * 3u + at, o);\nmesh_.set_index(own_ * 3u + at, uchar(own_ * 3u + at));\n}\nmesh_.set_primitive(own_, q);\n}\n}\n");
  textAdd(t, "#define WIDE_OUT(o, v, p, i) if (i < %uu) tv_[i] = o; if (i < %uu) tp_[i] = p;\n#define WIDE_COUNT(s, n) if (simd_ == 0u) tn_[sg_] = (s) ? n : 0u;\n", V, P);
}
// The end of END. waited: the waves have come together already (the rounds of a program with barriers); one more barrier there would meet another wave's.
void meshWideEnd(Text *t, int wide, int waited) {
  if (wide == 2) textAdd(t, "%s g_wide(mesh_, env, tv_, tp_, tn_, slice_, sg_ * 32u + simd_);", waited ? "" : " threadgroup_barrier(mem_flags::mem_threadgroup);");
}
// In main0 before the program: which copy this is, and the group's own place without the copies.
void meshWideStart(const gpuProgram *p, Text *t, int wide, unsigned waves) {
  if (wide == 2) textAdd(t, "threadgroup Raw tv_[%u]; threadgroup uint tp_[%u], tn_[%u];\n", p->mesh_vertices, p->mesh_primitives, waves);
  textAdd(t, "const uint slice_ = group_.x %% %uu; group_.x /= %uu; groups_.x /= %uu;\n", WIDE_SLICES, WIDE_SLICES, WIDE_SLICES);
  if (wide == 1) textAdd(t, "if (slice_) { if (sg_ == 0u && simd_ == 0u) mesh_.set_primitive_count(0u); return; }\n");
}
void meshPrologue(C *c, Text *t) {
  const gpuProgram *p = c->p;
  static const char *const TOPOLOGY[] = {"point", "line", "triangle"};
  unsigned lanes = p->group[0] * p->group[1] * p->group[2], waves = c->dual ? (lanes + 63u) / 64u : (lanes + 31u) / 32u, room = waves * 32u, n = clips(c), attr_bytes = 0;
  if (!lanes || lanes > 1024) refuse(c, "host-limit: a group of %u threads", lanes);
  if (!p->mesh_vertices || !p->mesh_primitives || p->mesh_vertices > 256 || p->mesh_primitives > 256) refuse(c, "host-limit: %u vertices and %u primitives", p->mesh_vertices, p->mesh_primitives);
  if (p->mesh_topology > 2) refuse(c, "topology %u", p->mesh_topology);
  if (p->clip_control & 0x3fff00) refuse(c, "outputs beside the position: 0x%x", p->clip_control);
  if (p->payload_bytes) refuse(c, "a payload");
  for (unsigned k = 0; k < 8; k++) if (p->clip_control >> k & 1 && !(p->clip_control & (k < 4 ? CLIP0 : CLIP1))) refuse(c, "a clip distance without its export");
  if (p->flags & GPU_F_UNLINKED) refuse(c, "a parameter whose place in the pixel program is not known");
  startRegisters(c);
  c->r.simd = 32, c->r.group[0] = room, c->r.group[1] = c->r.group[2] = 1;
  groupMacros(c, t);
  textAdd(t, "struct Raw { float4 pos;%s", n ? " float clip[8];" : "");
  uint32_t emitted_a = 0, emitted_l = 0, emitted_h = 0, sm = compactSplitMask(c);
  for (unsigned k = 0; k < 32; k++) if (c->params >> k & 1) {
    textAdd(t, " uint4 p%u;", k);
    int lo = p->attr[k].linear, hi = p->attr[k].sample;
    unsigned s = p->attr[k].semantic;
    if (c->compactAttrs && s >= 32u) refuse(c, "compact attribute semantic %u >= 32", s);
    if (!lo && !hi) {
      unsigned w = !c->compactAttrs ? 3u : s < 32u ? (unsigned)((c->attrWidthA >> (2u * s)) & 3u) : 0u;
      if (w) { attr_bytes += w == 1u ? 8u : (w == 2u && (sm >> s & 1u)) ? 12u : 16u; if (s < 32) emitted_a |= 1u << s; }
    }
    if (lo && (!c->compactAttrs || (s < 32 && (c->extraAttrLMask >> s & 1u)))) {
      attr_bytes += c->compactAttrs ? 8u : 16u; if (s < 32) emitted_l |= 1u << s;
    }
    if (hi && (!c->compactAttrs || (s < 32 && (c->extraAttrHMask >> s & 1u)))) {
      attr_bytes += c->compactAttrs ? 8u : 16u; if (s < 32) emitted_h |= 1u << s;
    }
  }
  uint32_t rem_a = c->extraAttrMask & ~emitted_a;
  for (unsigned s = 0; s < 32; s++) if (rem_a >> s & 1) {
    unsigned w = !c->compactAttrs ? 3u : (unsigned)((c->attrWidthA >> (2u * s)) & 3u);
    if (w) attr_bytes += w == 1u ? 8u : (w == 2u && (sm >> s & 1u)) ? 12u : 16u;
  }
  attr_bytes += (c->compactAttrs ? 8u : 16u) * ((unsigned)__builtin_popcount(c->extraAttrLMask & ~emitted_l) +
                                                (unsigned)__builtin_popcount(c->extraAttrHMask & ~emitted_h));
  int rounds = c->barriers && waves > 1 && computeNeedsRounds(c);
  int wide = meshWide(p, n, attr_bytes, 16u + (n ? 32u : 0u) + 16u * (unsigned)__builtin_popcount(c->params), waves, c->usesLds ? p->lds_bytes : 0u, c->r.stores_memory || c->r.stores_image);
  unsigned verts = wide == 2 ? 3u * WIDE_PRIMS : p->mesh_vertices, prims = wide == 2 ? WIDE_PRIMS : p->mesh_primitives;
  textAdd(t, " };\nstruct Vertex {\nfloat4 pos [[position, invariant]];\n");
  outputMembers(c, t);
  if (n || wide) textAdd(t, "float clip [[clip_distance]] [%u];\n", n + (wide ? conservativeClips(n) : 0u));
  textAdd(t, "};\nstruct Primitive { bool culled [[primitive_culled]]; };\n");
  textAdd(t, "using Mesh = mesh<Vertex, Primitive, %u, %u, topology::%s>;\n", verts, prims, TOPOLOGY[p->mesh_topology]);
  if (wide) meshWideText(c, t, wide, n, waves);
  else {
  textAdd(t, "inline void g_out(Mesh mesh_, thread const Raw &r, bool vertex_, uint prim_, bool send_, uint count_, uint index_) {\n");
  textAdd(t, "if (vertex_ && index_ < %uu) {\nVertex o;\no.pos = r.pos;\n", p->mesh_vertices);
  for (unsigned k = 0, at = 0; k < 8; k++) if (p->clip_control >> k & 1) textAdd(t, "o.clip[%u] = r.clip[%u];\n", at++, k);
  outputParams(c, t, "o", "r");
  textAdd(t, "mesh_.set_vertex(index_, o);\n}\n");
  // a corner past the vertices the host has is no vertex: no primitive
  textAdd(t, "if (index_ < %uu) {\nuint3 i = (uint3(prim_) >> uint3(0u, 10u, 20u)) & 511u;\nPrimitive q;\nq.culled = (prim_ >> 31) != 0u", p->mesh_primitives);
  for (unsigned k = 0; k <= p->mesh_topology; k++) textAdd(t, " || i.%c >= %uu", "xyz"[k], p->mesh_vertices);
  textAdd(t, ";\nif (q.culled) i = 0u;\n");
  for (unsigned k = 0; k <= p->mesh_topology; k++) textAdd(t, "mesh_.set_index(index_ * %uu + %uu, uchar(i.%c));\n", p->mesh_topology + 1, k, "xyz"[k]);
  textAdd(t, "mesh_.set_primitive(index_, q);\n}\nif (send_) mesh_.set_primitive_count(min(count_, %uu));\n}\n", p->mesh_primitives);
    textAdd(t, "inline uint g_number(uint3 at, uint3 n, constant gpuEnv &env) { if (env.dispatch[0]) n = uint3(env.dispatch[0], env.dispatch[1], env.dispatch[2]); at += uint3(env.group_base[0], env.group_base[1], env.group_base[2]); return at.x + n.x * (at.y + n.y * at.z); }\n");
  }
  // The guest's barrier waits for the waves that have not ended, Metal's for every thread of the group. So a wave that has ended goes on coming to
  // barriers until all have; nobody ends between the two of one round, so whoever looks there sees the same number.
  textAdd(t, "#define BARRIER_FLAGS (%s)\n", barrierFlags(c, rounds));
  textAdd(t, "#define BARRIER { threadgroup_barrier(BARRIER_FLAGS);%s }\n", rounds ? " threadgroup_barrier(mem_flags::mem_threadgroup);" : "");
  if (wide && c->dual) textAdd(t, "#define END { { constexpr uint h_ = 0u; WIDE_OUT(o_[h_], vertex_[h_], prim_[h_], INDEX) } { constexpr uint h_ = 1u; WIDE_OUT(o_[h_], vertex_[h_], prim_[h_], INDEX) } WIDE_COUNT(sent_ && simd_ == 0u, count_)");
  else if (wide) textAdd(t, "#define END { WIDE_OUT(o_, vertex_, prim_, index_) WIDE_COUNT(sent_ && simd_ == 0u%s, count_)", c->wave64 ? " && (sg_ & 1u) == 0u" : "");
  else if (c->dual) textAdd(t, "#define END { { constexpr uint h_ = 0u; g_out(mesh_, o_[h_], vertex_[h_], prim_[h_], sent_ && simd_ == 0u, count_, INDEX); } { constexpr uint h_ = 1u; g_out(mesh_, o_[h_], vertex_[h_], prim_[h_], false, count_, INDEX); }");
  else textAdd(t, "#define END { g_out(mesh_, o_, vertex_, prim_, sent_ && simd_ == 0u%s, count_, index_);", c->wave64 ? " && (sg_ & 1u) == 0u" : "");
  if (rounds) textAdd(t, " if (simd_ == 0u) atomic_fetch_sub_explicit(&live_, 1u, memory_order_relaxed); for (;;) { threadgroup_barrier(mem_flags::mem_threadgroup); uint n_ = atomic_load_explicit(&live_, memory_order_relaxed); threadgroup_barrier(mem_flags::mem_threadgroup); if (n_ == 0u) break; }");
  meshWideEnd(t, wide, rounds);
  textAdd(t, " return; }\n");
  textAdd(t, "[[mesh, max_total_threads_per_threadgroup(%u)]] void main0(Mesh mesh_, constant gpuEnv &env [[buffer(0)]], uint3 group_ [[threadgroup_position_in_grid]], uint3 groups_ [[threadgroups_per_grid]], uint simd_ [[thread_index_in_simdgroup]], uint sg_ [[simdgroup_index_in_threadgroup]]) {\n", room);
  if (rounds) textAdd(t, "threadgroup atomic_uint live_;\n");
  groupStart(c, t);
  if (rounds) textAdd(t, "if (sg_ == 0u && simd_ == 0u) atomic_store_explicit(&live_, %uu, memory_order_relaxed);\nthreadgroup_barrier(mem_flags::mem_threadgroup);\n", waves);
  if (wide) meshWideStart(p, t, wide, waves);
  if (c->dual) textAdd(t, "Raw o_[2] = {}; bool vertex_[2] = {false, false}, sent_ = false; uint prim_[2] = {0x80000000u, 0x80000000u}, count_ = 0u;\n");
  else textAdd(t, "Raw o_ = {}; bool vertex_ = false, sent_ = false; uint prim_ = 0x80000000u, count_ = 0u;\n");
  c->r.mesh_vertices = verts, c->r.mesh_primitives = prims;
  c->r.mesh_output_bytes = verts * (16u + 4u * (n + (wide ? conservativeClips(n) : 0u)) + attr_bytes); // as Metal counts it when it makes a pipeline [M]: corners are not in it
  if (c->r.mesh_output_bytes > 32768) refuse(c, "host-limit: mesh output of %u bytes", c->r.mesh_output_bytes);
}
static const char *value(C *c, const gpuInit *i, unsigned x) {
  switch (i->kind) {
  case GPU_IN_MERGED_WAVE: return (c->wave64 && !c->dual) ? "(sg_ >> 1) << 24" : "sg_ << 24";
  case GPU_IN_VERTEX_ID: // the group's number; an indirect draw has its groups from the host (env.dispatch is 0 there)
    if (!x) refuse(c, "a group whose thread count is not stated");
    return tmp(c, "g_number(group_, groups_, env) * %uu", x);
  default: return 0;
  }
}
void meshEpilogue(C *c, Text *t) {
  registers(c, t);
  startValues(c, t, value);
  if (c->dual) textAdd(t, "{ constexpr uint h_ = 0u; m126[h_] = INDEX < %uu; }\n{ constexpr uint h_ = 1u; m126[h_] = INDEX < %uu; }\n%s%s}\n", c->p->group[0] * c->p->group[1] * c->p->group[2], c->p->group[0] * c->p->group[1] * c->p->group[2], c->decl.p ? c->decl.p : "", c->body.p ? c->body.p : "");
  else textAdd(t, "m126 = index_ < %uu;\n%s%s}\n", c->p->group[0] * c->p->group[1] * c->p->group[2], c->decl.p ? c->decl.p : "", c->body.p ? c->body.p : "");
}
