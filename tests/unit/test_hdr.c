// HDR output (xn_hdr.h) without a GPU: the colour maths that comp2d / comp2d_pair run (the same text,
// exec_hdr_core.h), what the game is told, which plane is the scene, and the places in the sources that carry it.
// --neg: with 100 nits as white in place of 203 (about twice as bright), --neg-dark: with the sRGB curve in place of the
// gamma (black shadows), --neg-answer: with 24 bytes written for "HDR off", the test must fail.
// Run from the repository's folder. --kernels: print the Metal source of exec_kernels.inc, for the Metal compiler.
#include <stdio.h>
#include <string.h>
#include "xn_hdr.h"
#include "exec_kernels.inc"

static int bad, n;
#define CHECK(c, ...) do { n++; if (!(c)) { bad++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static int near_(double a, double b, double eps) { return fabs(a - b) <= eps; }

// SMPTE ST 2084, nits to code value, written from the standard in double precision: independent of the code under test.
static double pq_code(double nits) {
  const double m1 = 2610.0 / 16384, m2 = 2523.0 / 4096 * 128, c1 = 3424.0 / 4096, c2 = 2413.0 / 4096 * 32, c3 = 2392.0 / 4096 * 32;
  const double y = pow(nits / 10000.0, m1);
  return pow((c1 + c2 * y) / (1 + c3 * y), m2);
}
static double srgb_line(double v) { return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4); }

static char *slurp(const char *path) {
  static char buf[4][8 << 20]; static int k;
  char *b = buf[k++ % 4]; FILE *f = fopen(path, "r"); size_t got = f ? fread(b, 1, sizeof buf[0] - 1, f) : 0;
  if (f) fclose(f);
  b[got] = 0; return b;
}
static int count(const char *s, const char *what) { int c = 0; for (const char *p = s; (p = strstr(p, what)); p += strlen(what)) c++; return c; }

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--kernels")) { fputs(exec_kernels, stdout); return 0; }
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  const int dark = argc > 1 && !strcmp(argv[1], "--neg-dark");
  const int wide_answer = argc > 1 && !strcmp(argv[1], "--neg-answer");
  const uint32_t word = xnHdrWord(neg ? 100 : 203, dark ? 0 : 230), plain = xnHdrWord(203, 0);

  // The PQ curve over its whole range, all 1024 codes of a 10 bit plane.
  CHECK(near_(pq_code(100), 0.5081, 1e-4) && near_(pq_code(1000), 0.7518, 1e-4), "the test's own curve");
  float last = -1.0f;
  for (int c = 0; c < 1024; c++) {
    const float e = (float)c / 1023.0f, y = xnPqNits(e);
    CHECK(y > last || c == 0, "code %d is not brighter than the one before", c);
    if (y > 0.001f) CHECK(near_(pq_code(y), e, 2e-5), "code %d: %g nits", c, (double)y);
    last = y;
  }
  CHECK(near_(xnPqNits(0), 0, 1e-6) && near_(xnPqNits(1), 10000, 1) && near_(xnPqNits(2), 10000, 1) && xnPqNits(-1) == xnPqNits(0), "ends");

  // Greys: 203 nits is white of the layer, nothing in between is shifted, and brighter stays brighter than 1.
  for (int i = 0; i <= 255; i++) {
    const double v = i / 255.0; const float e = (float)pq_code(203.0 * pow(v, 2.3)), in[3] = {e, e, e}; float o[3];
    xnHdrPixel(in, word, o);
    for (int k = 0; k < 3; k++) CHECK(near_(o[k], v, 0.6 / 255), "grey %d of a gamma 2.3 screen comes out as %.1f", i, 255.0 * (double)o[k]);
    const float e0 = (float)pq_code(203.0 * srgb_line(v)), in0[3] = {e0, e0, e0};
    xnHdrPixel(in0, plain, o);
    CHECK(near_(o[1], v, 0.6 / 255), "gamma 0, sRGB grey %d comes out as %.1f", i, 255.0 * (double)o[1]);
  }
  { const float e = (float)pq_code(1000), in[3] = {e, e, e}; float o[3]; xnHdrPixel(in, word, o);
    CHECK(o[0] > 1.9f && o[0] < 2.2f, "1000 nits: %g", (double)o[0]);
    CHECK(near_(srgb_line(o[0]), 1000.0 / 203, 0.1), "1000 nits is 4.93 times white, not %g", srgb_line(o[0])); }
  // Colours: a BT.709 red carried in BT.2020 comes back as red; a BT.2020 red lies outside and keeps its negative parts.
  { const double l[3] = {0.627404, 0.069097, 0.016391}; float in[3], o[3];
    for (int k = 0; k < 3; k++) in[k] = (float)pq_code(203 * l[k]);
    xnHdrPixel(in, plain, o);
    CHECK(near_(o[0], 1, 0.003) && near_(o[1], 0, 0.02) && near_(o[2], 0, 0.02), "709 red: %g %g %g", (double)o[0], (double)o[1], (double)o[2]);
    const float wide[3] = {(float)pq_code(203), 0, 0}; xnHdrPixel(wide, plain, o);
    CHECK(o[0] > 1.2f && o[1] < -0.3f && o[2] < -0.1f, "2020 red: %g %g %g", (double)o[0], (double)o[1], (double)o[2]); }

  // The switch and what the game is told.
  CHECK(!xnHdrAsked(NULL) && !xnHdrAsked("") && !xnHdrAsked("0") && !xnHdrAsked("10") && xnHdrAsked("1"), "only XNATIVE_HDR=1 turns it on");
  CHECK(xnHdrPaperStart(NULL) == 203 && xnHdrPaperStart("150") == 150 && xnHdrPaperStart("5") == 80 && xnHdrPaperStart("9999") == 500 && xnHdrPaperStart("x") == 203 && xnHdrPaperStart("nan") == 203, "white");
  CHECK(XN_HDR_GAMMA == 230u, "gamma");
  CHECK(xnHdrWord(203, 230) == (230u << 16 | 203u) && xnHdrWord(80, 0) > 1u, "the kernels' number");
  CHECK(xnHdrPeak(16.0, 203) == 1000.0f, "a MacBook's screen: 1000");
  CHECK(near_(xnHdrPeak(2.0, 203), 406, 0.01) && xnHdrPeak(1.01, 80) == 200.0f, "a weak HDR screen: what it can do, at least 200");
  // The answer to the game's question: three floats, and with HDR off nothing behind them is touched either.
  for (int on = 0; on < 2; on++) {
    unsigned char mem[24]; memset(mem, 0xAB, sizeof mem);
    XnHdrInfo info; const uint32_t answer = xnHdrAnswer(on ? 1000.0f : 0.0f, &info);
    if (wide_answer && !on) memset(mem, 0, 24); else memcpy(mem, &info, sizeof info);
    float got[3]; memcpy(got, mem, sizeof got);
    CHECK(answer == (on ? 1u : 2u), "HDR %d is answered with %u", on, answer);
    CHECK(got[0] == (on ? 0.001f : 0.0f) && got[1] == (on ? 1000.0f : 0.0f) && got[2] == got[1], "HDR %d: %g %g %g", on, (double)got[0], (double)got[1], (double)got[2]);
    for (int i = 12; i < 24; i++) CHECK(mem[i] == 0xAB, "HDR %d: byte %d behind the structure is changed", on, i);
  }
  { const uint32_t a[2] = {12, 0}, b[2] = {0, 12}, c[2] = {0, 0}, d[1] = {12};
    CHECK(xnHdrScenePlane(a, 2) == 0 && xnHdrScenePlane(b, 2) == 1 && xnHdrScenePlane(c, 2) == -1 && xnHdrScenePlane(d, 1) == 0 && xnHdrScenePlane(b, 1) == -1 && xnHdrScenePlane(NULL, 0) == -1, "scene plane"); }

  // The sources: both compositing kernels convert, and the paths that would skip the conversion are closed.
  CHECK(strstr(exec_kernels, "xnPqNits(float e) {") && strstr(exec_kernels, "comp_pq_to_edr(float3 pq, uint word)"), "the maths is in the Metal source");
  CHECK(count(exec_kernels, "= comp_pq_to_edr(c.rgb, ") == 2, "comp2d and comp_pair_plane convert");
  const char *m = slurp("src/exec/exec_metal.m");
  CHECK(*m, "run from the repository's folder");
  CHECK(count(m, "const uint32_t hdr = p2_hdr_white(flags, t0);") == 2 && count(m, "if (hdr) srgb0 = hdr;") == 2, "both present paths");
  CHECK(count(m, "uint32_t iargs[7] = { 1u, t1 ? 1u : 0u, hdr, srgb1, cw, ch, sharpen };") == 2 && count(m, "pa = { 1u, hdr, src0") == 1, "the picture in between converts too");
  CHECK(count(m, "const XnP2FuseIn fin = { !hdr,") == 1, "the fused kernel is not used");
  const char *w = slurp("src/app/xnative_window.m");
  CHECK(strstr(w, "kCGColorSpaceExtendedSRGB : kCGColorSpaceSRGB") && strstr(w, "wantsExtendedDynamicRangeContent = YES"), "the layer");
  const char *r = slurp("src/app/xnative_run.m");
  CHECK(count(r, "xnHdrAnswer(rt->hdr_nits, &info)") == 1 && count(r, "g[CPU_R8], &info, sizeof info);") == 1, "the game's question is answered with xnHdrAnswer's bytes");
  const char *b = slurp("src/app/xnative_d3d12_bridge.inc");
  CHECK(count(b, "hdr10 ? EXEC_PRESENT2_HDR10 : 0u") == 3, "all three presents say what plane 0 is");

  printf("test_hdr%s: %d checks, %d failed\n", neg ? " --neg" : dark ? " --neg-dark" : wide_answer ? " --neg-answer" : "", n, bad);
  return bad != 0;
}
