// Which pixel format a UAV is seen through with Apple's converter, and the cache of these views for each row (src/exec/exec_msc_fmtview.h). CPU only.
// --neg: wrong expectations and cache models must each be caught; prints NEG CONTROL DETECTED ALL n/n and exits 1.
#include "exec_msc_fmtview.h"

#include <stdio.h>
#include <string.h>

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

// The expectation, written out by itself: MTLPixelFormat raw value, component class (0 float, 1 uint, 2 sint, 9 = not a plain 32-bit-channel color
// format), channel count. With near misses (8/16-bit integer, half float, packed, depth, BC).
typedef struct { uint32_t pf; uint32_t cls, nch; const char *name; } Fmt;
static const Fmt kFmts[] = {
  {53, 1, 1, "R32Uint"}, {54, 2, 1, "R32Sint"}, {55, 0, 1, "R32Float"},
  {103, 1, 2, "RG32Uint"}, {104, 2, 2, "RG32Sint"}, {105, 0, 2, "RG32Float"},
  {123, 1, 4, "RGBA32Uint"}, {124, 2, 4, "RGBA32Sint"}, {125, 0, 4, "RGBA32Float"},
  {13, 9, 1, "R8Uint"}, {14, 9, 1, "R8Sint"}, {10, 9, 1, "R8Unorm"},
  {23, 9, 1, "R16Uint"}, {24, 9, 1, "R16Sint"}, {25, 9, 1, "R16Float"},
  {63, 9, 2, "RG16Uint"}, {64, 9, 2, "RG16Sint"}, {65, 9, 2, "RG16Float"},
  {70, 9, 4, "RGBA8Unorm"}, {73, 9, 4, "RGBA8Uint"}, {74, 9, 4, "RGBA8Sint"},
  {80, 9, 4, "BGRA8Unorm"}, {90, 9, 4, "RGB10A2Unorm"}, {91, 9, 4, "RGB10A2Uint"}, {92, 9, 3, "RG11B10Float"},
  {113, 9, 4, "RGBA16Uint"}, {114, 9, 4, "RGBA16Sint"}, {115, 9, 4, "RGBA16Float"},
  {252, 9, 1, "Depth32Float"}, {260, 9, 1, "Depth32Float_Stencil8"}, {130, 9, 4, "BC1_RGBA"}, {0, 9, 0, "Invalid"},
};
enum { NFMT = (int)(sizeof kFmts / sizeof kFmts[0]) };

static uint32_t oracle_int_fmt(uint32_t nch, uint32_t cls) {
  for (int i = 0; i < NFMT; i++)
    if (kFmts[i].cls == cls && kFmts[i].nch == nch && cls != 9u) return kFmts[i].pf;
  return 0u;
}

// Expected (why, pf) for one input, written independently of the header.
static int oracle(const Fmt *f, uint32_t want_cls, uint32_t usage, uint32_t ty, uint32_t samples, int fb_only,
                  uint32_t *pf, int plant) {
  *pf = 0u;
  if (f->cls == 9u || want_cls > 2u) return XN_FV_PAIR;
  if (f->cls == want_cls) { *pf = f->pf; return XN_FV_SAME; }
  if (want_cls == 0u && plant != 1) return XN_FV_PAIR;   // plant 1: allow a float target
  if (ty == 0u || ty == 1u || ty == 4u || ty == 8u || ty >= 9u || samples > 1u) return XN_FV_TYPE;
  if (plant != 2 && (!(usage & 0x10u) || !(usage & 0x2u) || fb_only)) return XN_FV_USAGE;   // plant 2: ignore PFV
  *pf = plant == 3 ? oracle_int_fmt(f->nch == 4u ? 2u : f->nch, want_cls)   // plant 3: wrong channel count
                   : oracle_int_fmt(f->nch, want_cls);
  if (plant == 1 && want_cls == 0u) {
    for (int i = 0; i < NFMT; i++) if (kFmts[i].cls == 0u && kFmts[i].nch == f->nch) *pf = kFmts[i].pf;
  }
  return XN_FV_OK;
}

// Full matrix: every format x class x usage x type x samples x fb_only. Returns the number of mismatches.
static int run_matrix(int plant) {
  static const uint32_t usages[] = {0x0u, 0x1u, 0x2u, 0x3u, 0x10u, 0x11u, 0x12u, 0x13u, 0x17u, 0x33u};
  int bad = 0;
  for (int fi = 0; fi < NFMT; fi++)
    for (uint32_t cls = 0; cls < 4u; cls++)
      for (unsigned ui = 0; ui < sizeof usages / sizeof usages[0]; ui++)
        for (uint32_t ty = 0; ty < 11u; ty++)
          for (uint32_t smp = 1; smp <= 4u; smp *= 2u)
            for (int fb = 0; fb < 2; fb++) {
              uint32_t epf = 0u, gpf = 77u;
              const int ew = oracle(&kFmts[fi], cls, usages[ui], ty, smp, fb, &epf, plant);
              const int gw = xnMscFmtViewPlan(kFmts[fi].pf, cls, usages[ui], ty, smp, fb, &gpf);
              if (ew != gw || epf != gpf) {
                bad++;
                if (!plant && bad <= 8)
                  fprintf(stderr, "  mismatch %s cls=%u use=0x%x ty=%u smp=%u fb=%d: want (%d,%u) got (%d,%u)\n",
                          kFmts[fi].name, cls, usages[ui], ty, smp, fb, ew, epf, gw, gpf);
              }
            }
  return bad;
}

static void test_named_pairs(void) {
  const uint32_t U = 0x13u;   // read | write | PFV
  uint32_t pf = 0u;
  CHECK(xnMscFmtViewPlan(105u, 1u, U, 2u, 1u, 0, &pf) == XN_FV_OK && pf == 103u, "RG32Float -> RG32Uint");
  CHECK(xnMscFmtViewPlan(55u, 1u, U, 2u, 1u, 0, &pf) == XN_FV_OK && pf == 53u, "R32Float -> R32Uint");
  CHECK(xnMscFmtViewPlan(125u, 1u, U, 3u, 1u, 0, &pf) == XN_FV_OK && pf == 123u, "RGBA32Float -> RGBA32Uint (2DArray)");
  CHECK(xnMscFmtViewPlan(104u, 1u, U, 2u, 1u, 0, &pf) == XN_FV_OK && pf == 103u, "RG32Sint -> RG32Uint");
  CHECK(xnMscFmtViewPlan(103u, 2u, U, 7u, 1u, 0, &pf) == XN_FV_OK && pf == 104u, "RG32Uint -> RG32Sint (3D)");
  CHECK(xnMscFmtViewPlan(55u, 2u, U, 5u, 1u, 0, &pf) == XN_FV_OK && pf == 54u, "R32Float -> R32Sint (cube)");
  CHECK(xnMscFmtViewPlan(103u, 1u, U, 2u, 1u, 0, &pf) == XN_FV_SAME && pf == 103u, "RG32Uint already uint");
  // Negative cases
  CHECK(xnMscFmtViewPlan(103u, 0u, U, 2u, 1u, 0, &pf) == XN_FV_PAIR && pf == 0u, "uint -> float refused");
  CHECK(xnMscFmtViewPlan(65u, 1u, U, 2u, 1u, 0, &pf) == XN_FV_PAIR, "RG16Float -> uint refused (width / conversion)");
  CHECK(xnMscFmtViewPlan(24u, 1u, U, 2u, 1u, 0, &pf) == XN_FV_PAIR, "R16Sint -> R16Uint refused (sign extension)");
  CHECK(xnMscFmtViewPlan(70u, 1u, U, 2u, 1u, 0, &pf) == XN_FV_PAIR, "RGBA8Unorm -> uint refused");
  CHECK(xnMscFmtViewPlan(252u, 1u, U, 2u, 1u, 0, &pf) == XN_FV_PAIR, "Depth32Float refused");
  CHECK(xnMscFmtViewPlan(130u, 1u, U, 2u, 1u, 0, &pf) == XN_FV_PAIR, "BC1 refused");
  CHECK(xnMscFmtViewPlan(105u, 3u, U, 2u, 1u, 0, &pf) == XN_FV_PAIR, "any-class (3) refused");
  CHECK(xnMscFmtViewPlan(105u, 1u, 0x03u, 2u, 1u, 0, &pf) == XN_FV_USAGE && pf == 0u, "missing PixelFormatView refused");
  CHECK(xnMscFmtViewPlan(105u, 1u, 0x11u, 2u, 1u, 0, &pf) == XN_FV_USAGE, "missing ShaderWrite refused");
  CHECK(xnMscFmtViewPlan(105u, 1u, U, 2u, 1u, 1, &pf) == XN_FV_USAGE, "framebuffer-only refused");
  CHECK(xnMscFmtViewPlan(105u, 1u, U, 0u, 1u, 0, &pf) == XN_FV_TYPE, "1D refused (MSC 2D mirror)");
  CHECK(xnMscFmtViewPlan(105u, 1u, U, 1u, 1u, 0, &pf) == XN_FV_TYPE, "1DArray refused");
  CHECK(xnMscFmtViewPlan(105u, 1u, U, 4u, 4u, 0, &pf) == XN_FV_TYPE, "2DMS refused");
  CHECK(xnMscFmtViewPlan(105u, 1u, U, 2u, 2u, 0, &pf) == XN_FV_TYPE, "samples > 1 refused");
  CHECK(xnMscFmtViewPlan(105u, 1u, U, 9u, 1u, 0, &pf) == XN_FV_TYPE, "texture buffer refused");
  // The plan never names a target whose bits per pixel differ from the source.
  for (int i = 0; i < NFMT; i++)
    for (uint32_t c = 0; c < 3u; c++) {
      uint32_t out = 0u, sc = 0u, sn = 0u, oc = 0u, on = 0u;
      if (xnMscFmtViewPlan(kFmts[i].pf, c, U, 2u, 1u, 0, &out) != XN_FV_OK) continue;
      CHECK(xnFvFormatInfo(kFmts[i].pf, &sc, &sn) && xnFvFormatInfo(out, &oc, &on) && sn == on && oc == c && oc != 0u,
            "%s -> %u keeps the channel count and lands in an integer class", kFmts[i].name, out);
    }
}

// cache ways
// Reference model: the exec-side sequence (find; on a miss create + fill the victim).
typedef struct { int hit, created, stale, evict; } CacheStats;
static uint64_t touch(XnFvWays *w, uint64_t src, uint32_t pf, CacheStats *st, int plant) {
  int victim = -1, stale = 0;
  const int k = xnFvFind(w, src, pf, &victim, &stale);
  if (k >= 0 && plant != 4) { st->hit++; return w->src[k]; }
  if (plant == 4 && k >= 0) victim = k;   // plant 4: ignore hits (always recreate)
  if (w->live[victim]) { if (stale) st->stale++; else st->evict++; }
  xnFvFill(w, victim, src, pf);
  st->created++;
  return src;
}

static int run_cache(int plant) {
  int bad = 0;
  XnFvWays w;
  memset(&w, 0, sizeof w);
  CacheStats st = {0, 0, 0, 0};
  // Row bound to texture A (id 0x100): first bind creates, the next binds hit.
  touch(&w, 0x100u, 103u, &st, plant);
  touch(&w, 0x100u, 103u, &st, plant);
  touch(&w, 0x100u, 103u, &st, plant);
  bad += !(st.created == 1 && st.hit == 2);
  // A second UAV class on the same row (sint) takes the other way, both stay cached.
  touch(&w, 0x100u, 104u, &st, plant);
  touch(&w, 0x100u, 103u, &st, plant);
  touch(&w, 0x100u, 104u, &st, plant);
  bad += !(st.created == 2 && st.hit == 4 && st.evict == 0);
  // The row is rewritten (new generation -> new storage, id 0x200): the old uint view must not hit; it is replaced
  // in place (stale), and the sint view of the old storage is not reused for the new storage either.
  int victim = -1, stale = 0;
  bad += xnFvFind(&w, 0x200u, 103u, &victim, &stale) != -1;
  bad += !(stale == 1 && w.pf[victim] == 103u);
  touch(&w, 0x200u, 103u, &st, plant);
  bad += !(st.stale == 1 && st.created == 3);
  bad += xnFvFind(&w, 0x200u, 104u, &victim, &stale) != -1;
  touch(&w, 0x200u, 104u, &st, plant);
  bad += !(st.stale == 2 && st.created == 4);
  // Old storage never hits again.
  bad += xnFvFind(&w, 0x100u, 103u, NULL, NULL) != -1 || xnFvFind(&w, 0x100u, 104u, NULL, NULL) != -1;
  // A third format evicts round-robin (no stale way of that format).
  touch(&w, 0x200u, 53u, &st, plant);
  bad += !(st.evict == 1 && st.created == 5);
  bad += xnFvFind(&w, 0x200u, 53u, NULL, NULL) < 0;
  // A cleared row (exec frees the ways: zeroed) never hits.
  memset(&w, 0, sizeof w);
  bad += xnFvFind(&w, 0x200u, 103u, &victim, &stale) != -1 || victim != 0 || stale != 0;
  if (!plant && bad) fprintf(stderr, "  cache model: %d mismatches (hit=%d created=%d stale=%d evict=%d)\n", bad,
                             st.hit, st.created, st.stale, st.evict);
  return bad;
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    int planted = 0, found = 0;
    for (int p = 1; p <= 3; p++) { planted++; if (run_matrix(p) > 0) found++; else fprintf(stderr, "NEG MISSED matrix plant %d\n", p); }
    planted++; if (run_cache(4) > 0) found++; else fprintf(stderr, "NEG MISSED cache plant 4\n");
    if (found == planted) { printf("NEG CONTROL DETECTED ALL %d/%d\n", found, planted); return 1; }
    printf("NEG CONTROL MISSED %d/%d\n", planted - found, planted);
    return 0;
  }
  const int m = run_matrix(0);
  CHECK(m == 0, "plan matrix: %d mismatches", m);
  test_named_pairs();
  const int c = run_cache(0);
  CHECK(c == 0, "cache ways: %d mismatches", c);
  printf("test_msc_fmtview: %d checks, %d failures\n", g_checks, g_fail);
  return g_fail ? 1 : 0;
}
