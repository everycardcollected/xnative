// exec_rt_health.h (XNATIVE_RT_HEALTH=1 at the start, RT_HEALTH 1 in a control script; off by default): counts only. It changes nothing
// of what is built or when: one small compute job reads the corners a tree is built from, beside the build, and the processor reads eight
// words back some frames later.
// What it looks for: a ray object that is built while its points lie on one spot (all at 0, a box of a few centimetres, or part of the
// points at 0) and is afterwards only updated in place keeps the layout of that first tree; rays through it then cost many times more.
// The title builds an object it means to update once and updates it from then on, and we follow it (exec_rt.m, canRefit). "Collapsed"
// means: the box of all points is under 5 cm, or 3% or more of the points lie at exactly 0.
// What is counted: full builds of objects the title may update (checked, collapsed by which rule), updates carried out on collapsed ones,
// the most updates one object has had since its build, and, of the collapsed ones, how many were seen with their shape in a later update
// (looks at its updates 1, 8, 64, 512, 4096 and 32768, each at the first update from that number on at which the build's answer is
// known). An object whose hidden parts stay at 0 for good is collapsed by the second rule and never seen alive: that one costs nothing.
// The rules only, no Metal and no lock in here: tests/unit/test_rt_health.c. The kernel's text is here too so that the test can hand it
// to the Metal compiler without a GPU (make test_rt_health).
#ifndef XNATIVE_EXEC_RT_HEALTH_H
#define XNATIVE_EXEC_RT_HEALTH_H
#include <stdint.h>
#include <string.h>

enum { RTH_SLOTS = 1024, RTH_LANES = 64, RTH_LOOKS = 6 };   // looks under way at once; triangles of one thread group; later looks at one object at most
enum { RTH_FINE = 0, RTH_SMALL = 1, RTH_ZERO = 2, RTH_NOTHING = 3 };   // RTH_NOTHING: no finite point to judge (all left out by RT_OFF)
#define RTH_SIDE_M 0.05f    // first rule: the longest side of the box of all points, metres
#define RTH_ZERO_PCT 3u     // second rule: percent of the points at exactly 0

// What the GPU writes for one look. The box as keys that sort like the numbers (rthKey), so that plain atomic min and max of whole words do.
typedef struct { uint32_t lo[3], hi[3], zero, bad; } RthWords;   // zero: finite points with all three numbers 0; bad: points with a number that is not finite
typedef struct { uint64_t corners, out; uint32_t tris, pad; } RthJob;   // the kernel's job: 36 bytes a triangle at `corners`, RthWords at `out`
typedef struct { uint32_t job, first; } RthTile;                          // one thread group: 64 triangles of a job from `first` on
_Static_assert(sizeof(RthWords) == 32 && sizeof(RthJob) == 24 && sizeof(RthTile) == 8, "rt_health ABI");

static inline uint32_t rthKey(float f) { uint32_t u; memcpy(&u, &f, 4); return (u & 0x80000000u) ? ~u : (u | 0x80000000u); }
static inline float rthUnkey(uint32_t k) { const uint32_t u = (k & 0x80000000u) ? (k & 0x7fffffffu) : ~k; float f; memcpy(&f, &u, 4); return f; }
static inline void rthStart(RthWords *w) { for (int c = 0; c < 3; c++) { w->lo[c] = UINT32_MAX; w->hi[c] = 0u; } w->zero = w->bad = 0u; }   // the processor writes this before the job is handed over

// The processor's twin of the kernel, point by point: the unit test and a GPU test compare against it.
static inline void rthPoint(RthWords *w, const float p[3]) {
  uint32_t b[3]; memcpy(b, p, 12);
  if ((b[0] & 0x7fffffffu) >= 0x7f800000u || (b[1] & 0x7fffffffu) >= 0x7f800000u || (b[2] & 0x7fffffffu) >= 0x7f800000u) { w->bad++; return; }
  if (!((b[0] | b[1] | b[2]) & 0x7fffffffu)) w->zero++;
  for (int c = 0; c < 3; c++) { const uint32_t k = rthKey(p[c]); if (k < w->lo[c]) w->lo[c] = k; if (k > w->hi[c]) w->hi[c] = k; }
}
static inline void rthTriangles(RthWords *w, const float *corners, uint32_t tris) { for (uint32_t i = 0; i < 3u * tris; i++) rthPoint(w, corners + 3u * i); }
// The tiles of one job, appended to `to` (room for rthTileCount of them).
static inline uint32_t rthTileCount(uint32_t tris) { return (tris + RTH_LANES - 1u) / RTH_LANES; }
static inline uint32_t rthTiles(RthTile *to, uint32_t job, uint32_t tris) {
  uint32_t n = 0;
  for (uint32_t first = 0; first < tris; first += RTH_LANES) to[n++] = (RthTile){job, first};
  return n;
}

typedef struct { uint32_t kind, points, zero; float side; int all_zero; } RthVerdict;   // points: the finite ones
// Words of a look at an object of `tris` triangles. Words that no job ever wrote (lo above hi) judge as RTH_NOTHING.
static inline RthVerdict rthJudge(const RthWords *w, uint32_t tris) {
  RthVerdict v = {RTH_NOTHING, 0u, 0u, 0.0f, 0};
  const uint64_t all = 3ull * tris;
  if (!tris || w->bad >= all || w->lo[0] > w->hi[0] || w->lo[1] > w->hi[1] || w->lo[2] > w->hi[2]) return v;
  v.points = (uint32_t)(all - w->bad); v.zero = w->zero < v.points ? w->zero : v.points;
  for (int c = 0; c < 3; c++) { const float s = rthUnkey(w->hi[c]) - rthUnkey(w->lo[c]); if (s > v.side) v.side = s; }
  v.all_zero = v.zero == v.points;
  v.kind = v.side < RTH_SIDE_M ? RTH_SMALL : (uint64_t)v.zero * 100u >= (uint64_t)RTH_ZERO_PCT * v.points ? RTH_ZERO : RTH_FINE;
  return v;
}
// A later look at an object that was collapsed when built: does it have its shape now? Small ones: the box has grown past the line.
// Ones with points at 0: so many points have left 0 that they alone are 3% of all (the fewest that can have moved; the same count can hide more).
static inline int rthWoke(const RthVerdict *built, const RthVerdict *now) {
  if (now->kind == RTH_NOTHING) return 0;
  if (built->kind == RTH_SMALL) return now->side >= RTH_SIDE_M;
  if (built->kind == RTH_ZERO) return built->zero > now->zero && (uint64_t)(built->zero - now->zero) * 100u >= (uint64_t)RTH_ZERO_PCT * built->points;
  return 0;
}
// Is the next later look due? looks: later looks already begun; updates: updates since the build.
static inline int rthLookDue(uint32_t updates, uint32_t looks) { return looks < RTH_LOOKS && updates >= (1u << (3u * looks)); }

// The free slots of the words buffer: a stack. Nothing else is kept about a slot here; whoever takes one gives it back when its look has been read.
typedef struct { uint16_t free[RTH_SLOTS]; uint32_t n; } RthSlots;
static inline void rthSlotsStart(RthSlots *s) { for (uint32_t i = 0; i < RTH_SLOTS; i++) s->free[i] = (uint16_t)(RTH_SLOTS - 1u - i); s->n = RTH_SLOTS; }
static inline uint32_t rthSlotTake(RthSlots *s) { return s->n ? s->free[--s->n] : UINT32_MAX; }
static inline void rthSlotGive(RthSlots *s, uint32_t slot) { if (slot < RTH_SLOTS && s->n < RTH_SLOTS) s->free[s->n++] = (uint16_t)slot; }

// The counts. Objects unless a name says otherwise.
typedef struct {
  uint64_t builds, build_tris;            // full builds of objects the title may update, while the switch was on
  uint64_t checked;                       // their looks read back
  uint64_t unchecked[3];                  // not looked at: no free slot, no memory for the job, not decoded by our own job
  uint64_t fine, nothing;                 // of the checked
  uint64_t small, small_tris, all_zero;   // collapsed by the first rule; of them with every point at 0
  uint64_t zero, zero_tris, zero_by_off;  // collapsed by the second rule only; of them trees RT_OFF built without their empty triangles
                                          // (the zeros are its own reserve)
  uint64_t updates, updates_unknown;      // updates carried out on objects built under the count; on objects built before it began
  uint64_t bad_updates[2];                // updates carried out on collapsed objects: small, zero
  uint64_t bad_updated[2];                // collapsed objects that were updated at least once
  uint64_t looks, woke[2], woke_by_off, woke_updates;   // later looks read; collapsed objects seen with their shape later (small, zero; of the zero ones RT_OFF's own trees); updates carried out on them since
  uint64_t most, most_va, most_tris;      // the most updates one object has had since its build, and which one
  uint64_t most_woke, most_woke_va, most_woke_tris;   // the same among those seen with their shape later: updates since that look
  uint64_t told[3];                       // lines written about single objects: small, zero, seen with their shape
} RthStats;
enum { RTH_TELL_SMALL = 60, RTH_TELL_ZERO = 20, RTH_TELL_WOKE = 60 };   // at most so many lines of each kind in a game

// One tree's part of the count, zeroed at its full build but for tris and by_off. The three steps below are all that changes the sums.
typedef struct {
  uint32_t tris, updates, looks, look_at, woke_at;   // updates since the build; later looks begun; updates when the last look began; when it was seen with its shape
  uint8_t kind, known, woke, by_off;                 // RTH_*, once known; the build's answer was read; seen with its shape later; a tree RT_OFF built without its empty triangles
  RthVerdict built;
} RthTree;
// The answer of the look at its build has come. 1: a line about this object is due (collapsed, and not too many lines yet).
static inline int rthBuilt(RthStats *s, RthTree *t, const RthWords *w) {
  const RthVerdict v = rthJudge(w, t->tris);
  t->known = 1; t->kind = (uint8_t)v.kind; t->built = v; s->checked++;
  if (v.kind == RTH_FINE) { s->fine++; return 0; }
  if (v.kind == RTH_NOTHING) { s->nothing++; return 0; }
  const int z = v.kind == RTH_ZERO;
  if (z) { s->zero++; s->zero_tris += t->tris; s->zero_by_off += t->by_off; } else { s->small++; s->small_tris += t->tris; s->all_zero += (uint64_t)v.all_zero; }
  if (t->updates) { s->bad_updated[z]++; s->bad_updates[z] += t->updates; }   // the updates carried out before this answer came
  return s->told[z]++ < (uint64_t)(z ? RTH_TELL_ZERO : RTH_TELL_SMALL);
}
// An update is carried out on the tree. 1: a later look is due with it; whoever can start one says so with rthLooked.
static inline int rthUpdated(RthStats *s, RthTree *t, uint64_t va) {
  t->updates++; s->updates++;
  if (t->updates > s->most) { s->most = t->updates; s->most_va = va; s->most_tris = t->tris; }
  if (!t->known || (t->kind != RTH_SMALL && t->kind != RTH_ZERO)) return 0;
  const int z = t->kind == RTH_ZERO;
  if (t->updates == 1u) s->bad_updated[z]++;
  s->bad_updates[z]++;
  if (!t->woke) return rthLookDue(t->updates, t->looks);
  s->woke_updates++;
  if (t->updates - t->woke_at > s->most_woke) { s->most_woke = t->updates - t->woke_at; s->most_woke_va = va; s->most_woke_tris = t->tris; }
  return 0;
}
static inline void rthLooked(RthTree *t) { t->looks++; t->look_at = t->updates; }
// The answer of a later look has come; *v: what it saw. 1: the tree is seen with its shape for the first time.
static inline int rthLater(RthStats *s, RthTree *t, const RthWords *w, RthVerdict *v) {
  *v = rthJudge(w, t->tris); s->looks++;
  if (t->woke || !rthWoke(&t->built, v)) return 0;
  const int z = t->kind == RTH_ZERO;
  t->woke = 1; t->woke_at = t->look_at; s->woke[z]++; s->woke_by_off += (uint64_t)(z && t->by_off); s->woke_updates += t->updates - t->look_at;
  return 1;
}

// The kernel. One thread group of 64 threads takes 64 triangles of one job; lane 0 writes for all of them. The grid must be 64 x the number of tiles wide.
static const char kRthKernel[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct RtHealthJob { ulong corners, out; uint tris, pad; };\n"
    "static_assert(sizeof(RtHealthJob) == 24, \"rt_health ABI\");\n"
    "inline uint3 rth_key(float3 v) { const uint3 u = as_type<uint3>(v); return select(u | 0x80000000u, ~u, (u & 0x80000000u) != 0u); }\n"
    "kernel void rt_health(const device RtHealthJob *jobs [[buffer(0)]], const device uint2 *tiles [[buffer(1)]],\n"
    "                      uint group [[threadgroup_position_in_grid]], uint lane [[thread_position_in_threadgroup]]) {\n"
    "  threadgroup uint3 tlo[64];\n"
    "  threadgroup uint3 thi[64];\n"
    "  threadgroup uint2 tcnt[64];\n"
    "  const uint2 tile = tiles[group];\n"
    "  const RtHealthJob j = jobs[tile.x];\n"
    "  const uint i = tile.y + lane;\n"
    "  uint3 lo = uint3(0xffffffffu), hi = uint3(0u);\n"
    "  uint2 cnt = uint2(0u);\n"
    "  if (lane < 64u && i < j.tris) {\n"
    "    const device packed_float3 *p = (const device packed_float3 *)j.corners + 3u * i;\n"
    "    for (uint k = 0u; k < 3u; k++) {\n"
    "      const float3 v = float3(p[k]);\n"
    "      const uint3 b = as_type<uint3>(v) & 0x7fffffffu;\n"
    "      if (any(b >= 0x7f800000u)) { cnt.y += 1u; continue; }\n"
    "      if (all(b == 0u)) cnt.x += 1u;\n"
    "      const uint3 key = rth_key(v);\n"
    "      lo = min(lo, key); hi = max(hi, key);\n"
    "    }\n"
    "  }\n"
    "  if (lane < 64u) { tlo[lane] = lo; thi[lane] = hi; tcnt[lane] = cnt; }\n"
    "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "  if (lane != 0u) return;\n"
    "  for (uint k = 1u; k < 64u; k++) { lo = min(lo, tlo[k]); hi = max(hi, thi[k]); cnt += tcnt[k]; }\n"
    "  device atomic_uint *o = (device atomic_uint *)j.out;\n"
    "  for (uint c = 0u; c < 3u; c++) {\n"
    "    if (lo[c] <= hi[c]) { atomic_fetch_min_explicit(o + c, lo[c], memory_order_relaxed); atomic_fetch_max_explicit(o + 3u + c, hi[c], memory_order_relaxed); }\n"
    "  }\n"
    "  if (cnt.x) atomic_fetch_add_explicit(o + 6u, cnt.x, memory_order_relaxed);\n"
    "  if (cnt.y) atomic_fetch_add_explicit(o + 7u, cnt.y, memory_order_relaxed);\n"
    "}\n";
#endif
