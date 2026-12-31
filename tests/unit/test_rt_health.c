// The rules of RT_HEALTH (src/exec/exec_rt_health.h), without a GPU: the keys sort like the numbers, the processor's twin of the kernel finds the
// box and the points at 0, the two lines for "collapsed" fall where they should, a later look tells an object that got its shape from one whose
// hidden parts stay at 0, and the tiles cover every triangle once. XN_RTH_PLANT=1 to 3 are planted faults: the test must fail with each.
// --emit-msl writes the kernel's text, which the Makefile hands to the Metal compiler (no device).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../src/exec/exec_rt_health.h"
static int bad, plant;
#define OK(c, ...) do { if (!(c)) { printf("WRONG line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); bad++; } } while (0)
static uint32_t rnd = 11u;
static uint32_t next(void) { rnd = rnd * 1664525u + 1013904223u; return rnd >> 8; }
static float unit(void) { return (float)(next() & 0xffffu) / 65535.0f; }

// A second way to the same answer, with plain float compares, to hold the twin against.
typedef struct { float lo[3], hi[3]; uint32_t zero, bad, fin; } Ref;
static Ref ref(const float *p, uint32_t tris) {
  Ref r = {{INFINITY, INFINITY, INFINITY}, {-INFINITY, -INFINITY, -INFINITY}, 0u, 0u, 0u};
  for (uint32_t i = 0; i < 3u * tris; i++, p += 3) {
    if (!isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2])) { r.bad++; continue; }
    r.fin++;
    if (p[0] == 0.0f && p[1] == 0.0f && (plant == 1 ? !signbit(p[2]) && p[2] == 0.0f : p[2] == 0.0f)) r.zero++;   // plant 1: a point at minus zero is not counted
    for (int c = 0; c < 3; c++) { if (p[c] < r.lo[c]) r.lo[c] = p[c]; if (p[c] > r.hi[c]) r.hi[c] = p[c]; }
  }
  return r;
}
// The kernel's own way on the processor: tile by tile, 64 lanes each, lane 0 folds them and adds to the object's words. Tiles in any order.
static void byTiles(RthWords *w, const float *p, uint32_t tris) {
  static RthTile tile[4096];
  const uint32_t n = rthTiles(tile, 0u, tris);
  for (uint32_t k = n; k > 1u; k--) { const uint32_t o = next() % k; const RthTile t = tile[o]; tile[o] = tile[k - 1u]; tile[k - 1u] = t; }
  for (uint32_t k = 0; k < n; k++) {
    RthWords g; rthStart(&g);
    for (uint32_t lane = 0; lane < RTH_LANES; lane++) { const uint32_t i = tile[k].first + lane; if (i < tris) for (int q = 0; q < 3; q++) rthPoint(&g, p + 9u * i + 3u * q); }
    for (int c = 0; c < 3; c++) if (g.lo[c] <= g.hi[c]) { if (g.lo[c] < w->lo[c]) w->lo[c] = g.lo[c]; if (g.hi[c] > w->hi[c]) w->hi[c] = g.hi[c]; }
    w->zero += g.zero; w->bad += g.bad;
  }
}
static RthVerdict look(const float *p, uint32_t tris, const char *what) {
  RthWords a, b; rthStart(&a); rthStart(&b);
  rthTriangles(&a, p, tris); byTiles(&b, p, tris);
  OK(!memcmp(&a, &b, sizeof a), "%s: tile by tile differs from all at once", what);
  const Ref r = ref(p, tris);
  OK(a.zero == r.zero && a.bad == r.bad, "%s: %u points at 0 and %u not finite, the second way finds %u and %u", what, a.zero, a.bad, r.zero, r.bad);
  if (r.fin) for (int c = 0; c < 3; c++) OK(rthUnkey(a.lo[c]) == r.lo[c] && rthUnkey(a.hi[c]) == r.hi[c], "%s: box side %d is %g to %g, the second way finds %g to %g", what, c, (double)rthUnkey(a.lo[c]), (double)rthUnkey(a.hi[c]), (double)r.lo[c], (double)r.hi[c]);
  const RthVerdict v = rthJudge(&a, tris);
  if (r.fin) { float side = 0; for (int c = 0; c < 3; c++) if (r.hi[c] - r.lo[c] > side) side = r.hi[c] - r.lo[c]; OK(v.side == side && v.points == r.fin, "%s: side %g of %u points, the second way finds %g of %u", what, (double)v.side, v.points, (double)side, r.fin); }
  else OK(v.kind == RTH_NOTHING, "%s: nothing finite, but judged %u", what, v.kind);
  return v;
}
// A body of `tris` triangles about 1.7 m tall around (cx, cy, cz); the first `zero` triangles lie at 0 with all three corners.
static float *body(uint32_t tris, uint32_t zero, float cx, float cy, float cz, float size) {
  float *p = malloc((size_t)tris * 36u + 36u);
  for (uint32_t i = 0; i < tris; i++) for (int q = 0; q < 3; q++) {
    float *v = p + 9u * i + 3u * q;
    if (i < zero) { v[0] = v[1] = v[2] = 0.0f; continue; }
    v[0] = cx + (unit() - 0.5f) * 0.3f * size; v[1] = cy + (unit() - 0.5f) * 0.2f * size; v[2] = cz + unit() * size;
  }
  if (tris > zero + 1u) { p[9u * zero + 2] = cz; p[9u * (zero + 1u) + 2] = cz + size; }   // the full height is there for sure
  return p;
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--emit-msl")) { fputs(kRthKernel, stdout); return 0; }
  const char *pl = getenv("XN_RTH_PLANT"); plant = pl ? atoi(pl) : 0;

  // Keys: the same order as the numbers, and back to the same bits.
  static const float f[] = {-3.0e9f, -1700.5f, -1.0f, -1.0e-30f, -0.0f, 0.0f, 2.0e-30f, 0.049f, 0.05f, 1.0f, 1.7f, 4096.0f, 9.9e9f};
  for (unsigned i = 0; i < sizeof f / sizeof *f; i++) {
    uint32_t a, b; const float back = rthUnkey(rthKey(f[i])); memcpy(&a, &f[i], 4); memcpy(&b, &back, 4);
    OK(a == b, "key of %g comes back as %g", (double)f[i], (double)back);
    if (i) OK(rthKey(f[i - 1]) < rthKey(f[i]), "key of %g is not below the key of %g", (double)f[i - 1], (double)f[i]);
  }
  for (int k = 0; k < 20000; k++) {
    const float a = (unit() - 0.5f) * 4000.0f, b = (unit() - 0.5f) * 4000.0f;
    OK((a < b) == (rthKey(a) < rthKey(b)) && (a == b) == (rthKey(a) == rthKey(b)), "keys of %g and %g sort the other way", (double)a, (double)b);
  }

  // The two lines.
  float *p = body(3000u, 0u, 310.0f, -1200.0f, 12.0f, 1.7f);
  RthVerdict v = look(p, 3000u, "a person"); OK(v.kind == RTH_FINE && fabsf(v.side - 1.7f) < 1e-3f && !v.zero, "a person far from 0 is judged %u, side %g", v.kind, (double)v.side);
  free(p); p = body(3000u, 3000u, 0, 0, 0, 1.7f);
  const RthVerdict flat = look(p, 3000u, "all at 0"); OK(flat.kind == RTH_SMALL && flat.all_zero && flat.side == 0.0f, "all points at 0 is judged %u", flat.kind);
  free(p); p = body(3000u, 0u, 55.0f, 7.0f, -3.0f, 0.03f);
  v = look(p, 3000u, "3 cm"); OK(v.kind == RTH_SMALL && !v.all_zero, "a body of 3 cm away from 0 is judged %u (side %g)", v.kind, (double)v.side);
  free(p); p = body(3000u, 0u, 0.0f, 0.0f, 0.0f, 0.051f);
  v = look(p, 3000u, "5.1 cm"); OK(v.kind == RTH_FINE, "a body of 5.1 cm is judged %u (side %g)", v.kind, (double)v.side);
  free(p); p = body(10000u, 299u, 3.0f, 3.0f, 0.5f, 1.7f);   // 2.99%: the origin lies outside the body, so the box is large
  v = look(p, 10000u, "2.99% at 0"); OK(v.kind == RTH_FINE && v.zero == 897u, "2.99%% of the points at 0 is judged %u (%u at 0)", v.kind, v.zero);
  free(p); p = body(10000u, plant == 2 ? 299u : 300u, 3.0f, 3.0f, 0.5f, 1.7f);   // plant 2: one triangle short of the line
  const RthVerdict part = look(p, 10000u, "3% at 0"); OK(part.kind == RTH_ZERO && !part.all_zero, "3%% of the points at 0 is judged %u (%u at 0)", part.kind, part.zero);
  { float *q = p + 9u * 5000u; q[0] = -0.0f; q[1] = 0.0f; q[2] = -0.0f; v = look(p, 10000u, "minus zero"); OK(v.zero == part.zero + 1u, "a point at minus 0 is not counted as at 0"); }
  // Triangles RT_OFF left out are not numbers: they are not judged, the rest is. One number at infinity: the same.
  for (uint32_t i = 0; i < 4000u; i++) for (int q = 0; q < 9; q++) p[9u * (6000u + i) + (unsigned)q] = NAN;
  p[9u * 5500u + 4] = INFINITY;
  v = look(p, 10000u, "left out"); OK(v.points == 3u * 6000u - 1u && v.kind == RTH_ZERO, "with 4,000 triangles left out: %u points judged, kind %u", v.points, v.kind);
  for (uint32_t i = 0; i < 9u * 10000u; i++) p[i] = NAN;
  v = look(p, 10000u, "all left out"); OK(v.kind == RTH_NOTHING, "nothing finite is judged %u", v.kind);
  free(p);
  { RthWords w; rthStart(&w); OK(rthJudge(&w, 100u).kind == RTH_NOTHING && rthJudge(&w, 0u).kind == RTH_NOTHING, "words nobody wrote are judged"); }

  // A later look: the body built at 0 has its shape; hidden parts that stay at 0 do not count; a part that came back does.
  p = body(3000u, 0u, 0.2f, 0.1f, 0.0f, 1.7f);
  v = look(p, 3000u, "alive"); OK(rthWoke(&flat, &v), "a body built at 0 and now 1.7 m tall is not seen as alive");
  OK(!rthWoke(&flat, &flat), "a body still at 0 is seen as alive");
  free(p); p = body(10000u, 300u, 3.0f, 3.0f, 0.5f, 1.7f);
  v = look(p, 10000u, "still 3%"); OK(!rthWoke(&part, &v), "hidden parts that stay at 0 are seen as alive");
  free(p); p = body(10000u, plant == 3 ? 300u : 0u, 3.0f, 3.0f, 0.5f, 1.7f);   // plant 3: the part never comes back
  v = look(p, 10000u, "part back"); OK(rthWoke(&part, &v), "a part of 3%% that came back from 0 is not seen as alive");
  free(p); p = body(10000u, 100u, 3.0f, 3.0f, 0.5f, 1.7f);
  v = look(p, 10000u, "2% back"); OK(!rthWoke(&part, &v) && v.kind == RTH_FINE, "2%% back of 3%% counts as alive");   // 600 points left 0: under 3% of all
  free(p);
  { const RthVerdict none = {RTH_NOTHING, 0u, 0u, 0.0f, 0}; OK(!rthWoke(&flat, &none) && !rthWoke(&part, &none), "a look that saw nothing counts as alive"); }

  // Later looks at updates 1, 8, 64, 512, 4096 and 32768, then never again.
  { uint32_t looks = 0, at[8] = {0}; for (uint32_t u = 1; u <= 400000u; u++) if (rthLookDue(u, looks)) { if (looks < 8u) at[looks] = u; looks++; }
    OK(looks == 6u && at[0] == 1u && at[1] == 8u && at[2] == 64u && at[3] == 512u && at[4] == 4096u && at[5] == 32768u, "later looks at %u, %u, %u, %u, %u, %u (%u in all)", at[0], at[1], at[2], at[3], at[4], at[5], looks);
    OK(!rthLookDue(0u, 0u), "a look before any update"); }

  // The sums, step by step as exec_rt.m takes them: rthUpdated for every update carried out, rthBuilt and rthLater when an answer has come.
  { RthStats s; memset(&s, 0, sizeof s);
    RthWords wFlat, wBody, wPart, wFine; RthVerdict got;
    float *q = body(3000u, 3000u, 0, 0, 0, 1.7f); rthStart(&wFlat); rthTriangles(&wFlat, q, 3000u); free(q);
    q = body(3000u, 0u, 0.2f, 0.1f, 0.0f, 1.7f); rthStart(&wBody); rthTriangles(&wBody, q, 3000u); free(q);
    q = body(3000u, 600u, 3.0f, 3.0f, 0.5f, 1.7f); rthStart(&wPart); rthTriangles(&wPart, q, 3000u); free(q);   // a fifth of it hidden at 0
    q = body(3000u, 0u, 3.0f, 3.0f, 0.5f, 1.7f); rthStart(&wFine); rthTriangles(&wFine, q, 3000u); free(q);
    RthTree a = {.tris = 3000u}, b = {.tris = 3000u}, c = {.tris = 3000u}, d = {.tris = 3000u, .by_off = 1};
    // a: built at 0 and updated twice before the answer of its build has come; alive from its third update on
    OK(!rthUpdated(&s, &a, 0xa00) && !rthUpdated(&s, &a, 0xa00), "a later look is due before the build's answer is known");
    OK(rthBuilt(&s, &a, &wFlat) == 1, "no line for the first collapsed object");
    OK(s.small == 1 && s.all_zero == 1 && s.bad_updated[0] == 1 && s.bad_updates[0] == 2, "the updates before the answer: %llu on %llu objects", (unsigned long long)s.bad_updates[0], (unsigned long long)s.bad_updated[0]);
    OK(rthUpdated(&s, &a, 0xa00) == 1, "no later look at the first update after the answer"); rthLooked(&a);
    OK(!rthUpdated(&s, &a, 0xa00) && !rthUpdated(&s, &a, 0xa00), "a second later look too early");
    OK(rthLater(&s, &a, &wBody, &got) == 1 && got.kind == RTH_FINE, "the body with its shape is not seen as such");
    OK(s.woke[0] == 1 && s.woke_updates == 2 && a.woke_at == 3u, "seen with its shape: %llu, updates since %llu, at update %u", (unsigned long long)s.woke[0], (unsigned long long)s.woke_updates, a.woke_at);
    OK(!rthUpdated(&s, &a, 0xa00), "a look at a tree already seen with its shape");
    OK(s.bad_updates[0] == 6 && s.bad_updated[0] == 1 && s.woke_updates == 3 && s.most_woke == 3 && s.most_woke_va == 0xa00, "after six updates: %llu on %llu, %llu since it was seen, most %llu", (unsigned long long)s.bad_updates[0], (unsigned long long)s.bad_updated[0], (unsigned long long)s.woke_updates, (unsigned long long)s.most_woke);
    // b: hidden parts that stay at 0: collapsed by the second line, looked at again at its updates 1 and 8, never seen with another shape
    OK(rthBuilt(&s, &b, &wPart) == 1 && b.kind == RTH_ZERO, "a body with a fifth at 0 is judged %u", b.kind);
    uint32_t due = 0;
    for (uint32_t u = 1; u <= 10u; u++) if (rthUpdated(&s, &b, 0xb00)) { due++; rthLooked(&b); OK(!rthLater(&s, &b, &wPart, &got), "hidden parts that stay at 0 are seen as a new shape (update %u)", u); }
    OK(due == 2u && s.zero == 1 && s.bad_updated[1] == 1 && s.bad_updates[1] == 10 && s.woke[1] == 0, "ten updates of it: %u looks, %llu updates on %llu objects", due, (unsigned long long)s.bad_updates[1], (unsigned long long)s.bad_updated[1]);
    // c: a proper body: nothing but the most updates of one object
    OK(rthBuilt(&s, &c, &wFine) == 0 && s.fine == 1, "a proper body is told as collapsed");
    for (uint32_t u = 0; u < 20u; u++) OK(!rthUpdated(&s, &c, 0xc00), "a later look at a proper tree");
    OK(s.most == 20 && s.most_va == 0xc00 && s.most_tris == 3000, "the most updates of one object: %llu", (unsigned long long)s.most);
    // d: a tree RT_OFF built with its reserve at 0, places of it lent later: counted, and counted apart
    OK(rthBuilt(&s, &d, &wPart) == 1 && s.zero == 2 && s.zero_by_off == 1, "RT_OFF's own tree is not told apart");
    OK(rthUpdated(&s, &d, 0xd00) == 1, "no later look at RT_OFF's own tree"); rthLooked(&d);
    OK(rthLater(&s, &d, &wFine, &got) == 1 && s.woke[1] == 1 && s.woke_by_off == 1, "RT_OFF's own tree with lent places is not counted apart");
    OK(s.checked == 4 && s.updates == 6 + 10 + 20 + 1 && s.looks == 1 + 2 + 1, "in all: %llu checked, %llu updates, %llu later looks", (unsigned long long)s.checked, (unsigned long long)s.updates, (unsigned long long)s.looks);
    // The same sums whether the answer of the build comes before the first updates or after them.
    RthStats s1, s2; memset(&s1, 0, sizeof s1); memset(&s2, 0, sizeof s2);
    RthTree e1 = {.tris = 3000u}, e2 = {.tris = 3000u};
    rthBuilt(&s1, &e1, &wFlat); for (int u = 0; u < 5; u++) rthUpdated(&s1, &e1, 1);
    for (int u = 0; u < 5; u++) rthUpdated(&s2, &e2, 1);
    rthBuilt(&s2, &e2, &wFlat);
    OK(s1.bad_updates[0] == 5 && s2.bad_updates[0] == 5 && s1.bad_updated[0] == 1 && s2.bad_updated[0] == 1, "answer first: %llu on %llu; updates first: %llu on %llu", (unsigned long long)s1.bad_updates[0], (unsigned long long)s1.bad_updated[0], (unsigned long long)s2.bad_updates[0], (unsigned long long)s2.bad_updated[0]); }

  // Tiles: every triangle once. Slots: each one once, then none, and back.
  for (uint32_t tris = 1; tris <= 700u; tris += 37u) {
    static RthTile t[64]; static uint8_t seen[1024]; memset(seen, 0, sizeof seen);
    const uint32_t n = rthTiles(t, 5u, tris); OK(n == rthTileCount(tris), "%u triangles: %u tiles, counted %u", tris, n, rthTileCount(tris));
    for (uint32_t k = 0; k < n; k++) { OK(t[k].job == 5u, "tile of another job"); for (uint32_t l = 0; l < RTH_LANES; l++) if (t[k].first + l < tris) seen[t[k].first + l]++; }
    for (uint32_t i = 0; i < tris; i++) OK(seen[i] == 1u, "%u triangles: number %u is covered %u times", tris, i, seen[i]);
  }
  { static RthSlots s; static uint8_t got[RTH_SLOTS]; rthSlotsStart(&s);
    for (uint32_t i = 0; i < RTH_SLOTS; i++) { const uint32_t a = rthSlotTake(&s); OK(a < RTH_SLOTS && !got[a], "slot %u given twice", a); if (a < RTH_SLOTS) got[a] = 1; }
    OK(rthSlotTake(&s) == UINT32_MAX, "a slot more than there are"); rthSlotGive(&s, 17u); rthSlotGive(&s, UINT32_MAX); OK(rthSlotTake(&s) == 17u && rthSlotTake(&s) == UINT32_MAX, "a slot given back does not come again"); }

  printf("test_rt_health: %s (%d wrong)%s\n", bad ? "FAILED" : "passed", bad, plant ? ", with a planted fault" : "");
  return bad != 0;
}
