// When a whole frame moves too fast for frame generation (XNATIVE_FG_MOTION_SKIP, src/exec/exec_fg_motion_gate.h), CPU only. --neg: each check
// against a broken variant; prints "NEG CONTROL DETECTED n/n" and exits 1 when all are caught. --emit-msl prints the fg_motion_stats source, which
// the Makefile compiles. Inputs: six RG16F motion pictures recorded in the game (frames 4380 / 4395 ordinary play, 8517 / 8530 / 8548 / 8563 on the
// highway), if they are there, through the kernel's rule for each texel, against a nearest-rank p95 by brute force and the expected counts of H;
// made-up grids for the edges of the thresholds, the ratio, validity, 23 outliers of a wheel, the reduction in 16x16 groups with SIMD width 32; and
// the hysteresis.
#include "exec_fg_motion_gate.h"
#include "exec_fg_math.h"
#include "exec_fg_dump.h"
#include <stddef.h>

static int g_fail, g_quiet, g_mut, g_files;
#define CHECK(c, ...) do { if (!(c)) { if (!g_quiet) { fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
  fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } g_fail++; } } while (0)
static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)g_rng; }
static float frnd(void) { return (float)(rnd() >> 8) / 16777216.0f; }

// mutants (--neg)
// 1 p95 test uses >= (20 H >= N); 2 the y ratio is the x ratio; 3 resume after one good pair; 4 the 96..128 band
// keeps the streak; 5 a history reset keeps the streak; 6 invalid statistics show the synthetic frame; 7 the
// |mv| <= 4096 validity bound is dropped; 8 stale (out-of-order) statistics change the state; 9 lo_px > hi_px is not
// clamped.
enum { NMUT = 9 };
static const char *const g_what[NMUT + 1] = {"", ">= p95 predicate", "x ratio for y", "streak 1", "band keeps streak",
                                             "reset keeps streak", "invalid shows", "no 4096 bound", "stale applied",
                                             "no lo clamp"};

static int above_m(uint32_t over, uint32_t n) {
  return g_mut == 1 ? 20ull * over >= (uint64_t)n : xn_fg_gate_p95_above(over, n);
}
static uint32_t texel_m(float mx, float my, const float r[2], float hi2, float lo2) {
  float rr[2] = {r[0], g_mut == 2 ? r[0] : r[1]};
  if (g_mut == 7 && isfinite(mx) && isfinite(my) && (fabsf(mx) > 4096.0f || fabsf(my) > 4096.0f)) {
    const float ox = mx * rr[0], oy = my * rr[1], s = fmaf(ox, ox, oy * oy);
    return 1u | (s > lo2 ? 2u : 0u) | (s > hi2 ? 4u : 0u);
  }
  return xn_fg_gate_texel(mx, my, rr, hi2, lo2);
}
static XnFgGateCfg cfg_m(uint32_t hi, uint32_t lo, uint32_t st) {
  XnFgGateCfg c = xn_fg_gate_cfg(hi, lo, st);
  if (g_mut == 9) { c.lo_px = lo; c.lo2 = (float)lo * (float)lo; }
  return c;
}
static int step_m(XnFgGate *g, const XnFgGateCfg *c, const XnFgGateStats *st, int ok, int reset, uint32_t seq, int *ev) {
  XnFgGateCfg cc = *c;
  if (g_mut == 3) cc.streak = 1u;
  const uint32_t streak0 = g->streak;
  const int band = ok && !reset && st && !xn_fg_gate_p95_above(st->hi_n, st->valid_n) &&
                   !xn_fg_gate_p95_at_most(st->lo_n, st->valid_n);
  const int r = xn_fg_gate_step(g, &cc, st, ok, reset, g_mut == 8 ? 0u : seq, ev);
  if (g_mut == 4 && band && g->suppressed) g->streak = streak0;
  if (g_mut == 5 && reset) g->streak = streak0;
  if (g_mut == 6 && !ok && !reset) return 1;
  return r;
}
static uint16_t xn_float_to_half_test(float v) {
  const _Float16 h = (_Float16)v;
  uint16_t u;
  memcpy(&u, &h, sizeof u);
  return u;
}

// statistics over an RG16F field
typedef struct { uint32_t w, h; uint16_t *rg; } Field;   // tight rows, (x, y) half pairs
static void field_set(Field *f, uint32_t x, uint32_t y, float mx, float my) {
  f->rg[((size_t)y * f->w + x) * 2u] = xn_float_to_half_test(mx);
  f->rg[((size_t)y * f->w + x) * 2u + 1u] = xn_float_to_half_test(my);
}
static XnFgGateStats stats_of(const Field *f, const float r[2], float hi2, float lo2) {
  XnFgGateStats st = {0, 0, 0, 0};
  for (size_t i = 0; i < (size_t)f->w * f->h; i++)
    xn_fg_gate_accum(&st, texel_m(xn_half_to_float(f->rg[2 * i]), xn_half_to_float(f->rg[2 * i + 1]), r, hi2, lo2));
  return st;
}
// The kernel's reduction order: 16x16 groups (edge groups padded with masked threads), SIMD groups of 32 consecutive
// thread indices, per-group combine, then the device atomics.
static XnFgGateStats stats_tg(const Field *f, const float r[2], float hi2, float lo2) {
  XnFgGateStats st = {0, 0, 0, 0};
  const uint32_t gx = (f->w + 15u) / 16u, gy = (f->h + 15u) / 16u;
  for (uint32_t by = 0; by < gy; by++)
    for (uint32_t bx = 0; bx < gx; bx++) {
      uint32_t part[3][8] = {{0}};
      for (uint32_t lid = 0; lid < 256u; lid++) {
        const uint32_t x = bx * 16u + lid % 16u, y = by * 16u + lid / 16u;
        uint32_t b = 0;
        if (x < f->w && y < f->h) {
          const size_t i = (size_t)y * f->w + x;
          b = texel_m(xn_half_to_float(f->rg[2 * i]), xn_half_to_float(f->rg[2 * i + 1]), r, hi2, lo2);
        }
        part[0][lid / 32u] += b & 1u; part[1][lid / 32u] += (b >> 2) & 1u; part[2][lid / 32u] += (b >> 1) & 1u;
      }
      for (int k = 0; k < 8; k++) { st.valid_n += part[0][k]; st.hi_n += part[1][k]; st.lo_n += part[2][k]; }
    }
  return st;
}
static int cmp_f(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }
// Brute force: sorted s over the valid texels, nearest rank ceil(0.95 N) (1-based). Returns p95 s (or -1 when N = 0).
static float p95_s_brute(const Field *f, const float r[2], uint64_t *n_out) {
  const size_t n = (size_t)f->w * f->h;
  float *v = (float *)malloc(n * sizeof *v);
  size_t k = 0;
  for (size_t i = 0; v && i < n; i++) {
    const float mx = xn_half_to_float(f->rg[2 * i]), my = xn_half_to_float(f->rg[2 * i + 1]);
    if (!isfinite(mx) || !isfinite(my) || fabsf(mx) > 4096.0f || fabsf(my) > 4096.0f) continue;
    const float ox = mx * r[0], oy = my * r[1];
    v[k++] = fmaf(ox, ox, oy * oy);
  }
  *n_out = k;
  float p = -1.0f;
  if (v && k) {
    qsort(v, k, sizeof *v, cmp_f);
    const size_t rank = (size_t)((k * 95u + 99u) / 100u);   // ceil(0.95 k)
    p = v[rank - 1u];
  }
  free(v);
  return p;
}

// recorded fields (optional, under data/fg_dumps/r62 and r64)
#define R62 "data/fg_dumps/r62/"
#define R64 "data/fg_dumps/r64/"
typedef struct { const char *dir; unsigned frame; int suppress; long want_h; } Rec;
static const Rec kRecs[] = {
  {R62, 4380, 0, 0}, {R62, 4395, 0, 0},
  {R64, 8517, 1, 112522}, {R64, 8530, 1, 106710}, {R64, 8548, 1, 129621}, {R64, 8563, 1, 128375},
};
static int load_rec(const Rec *r, Field *f, float ratio[2]) {
  char p[1024];
  snprintf(p, sizeof p, "%sfg_f%u_stats.txt", r->dir, r->frame);
  FILE *s = fopen(p, "r");
  if (!s) return 0;
  char line[1024];
  unsigned w = 0, h = 0;
  float a = 0, b = 0;
  while (fgets(line, sizeof line, s)) {
    if (!strncmp(line, "guides ", 7)) (void)sscanf(line, "guides %ux%u", &w, &h);
    const char *m = strstr(line, "mv_to_out ");
    if (m) (void)sscanf(m, "mv_to_out %f %f", &a, &b);
  }
  fclose(s);
  if (!w || !h || !(a > 0) || !(b > 0)) return 0;
  snprintf(p, sizeof p, "%sfg_f%u_motion_rg16f.bin", r->dir, r->frame);
  FILE *bin = fopen(p, "rb");
  if (!bin) return 0;
  f->w = w; f->h = h;
  f->rg = (uint16_t *)malloc((size_t)w * h * 4u);
  const size_t got = f->rg ? fread(f->rg, 4u, (size_t)w * h, bin) : 0;
  const int extra = fgetc(bin) != EOF;
  fclose(bin);
  if (got != (size_t)w * h || extra) { free(f->rg); f->rg = NULL; return 0; }
  ratio[0] = a; ratio[1] = b;
  return 1;
}

static void check_recorded(void) {
  const XnFgGateCfg c = cfg_m(104, 76, 3);
  const XnFgGateCfg c128 = cfg_m(128, 96, 3);
  for (size_t i = 0; i < sizeof kRecs / sizeof kRecs[0]; i++) {
    const Rec *r = &kRecs[i];
    Field f = {0, 0, NULL};
    float ratio[2];
    if (!load_rec(r, &f, ratio)) {
      if (!g_quiet && !g_mut) printf("  recorded fg_f%u: not present, skipped\n", r->frame);
      continue;
    }
    g_files++;
    // The dump's mv_to_out is the guard's (exec_fg_math.h) for scene 1920x1080: the gate uses the same function.
    float want[2];
    const float one[2] = {1.0f, 1.0f};
    xn_fg_mv_to_out(one, 1920u, 1080u, f.w, f.h, want);
    CHECK(fabsf(want[0] - ratio[0]) < 1e-4f && fabsf(want[1] - ratio[1]) < 1e-4f, "fg_f%u ratio %f %f vs %f %f",
          r->frame, ratio[0], ratio[1], want[0], want[1]);
    const XnFgGateStats st = stats_of(&f, want, c.hi2, c.lo2);
    const XnFgGateStats st128 = stats_of(&f, want, c128.hi2, c128.lo2);
    uint64_t nb = 0;
    const float p95 = p95_s_brute(&f, want, &nb);
    const int sup = above_m(st.hi_n, st.valid_n);
    CHECK(st.valid_n == (uint64_t)f.w * f.h, "fg_f%u all texels valid (%u of %u)", r->frame, st.valid_n, f.w * f.h);
    CHECK(sup == r->suppress, "fg_f%u suppress=%d want %d (N=%u H=%u L=%u)", r->frame, sup, r->suppress, st.valid_n,
          st.hi_n, st.lo_n);
    CHECK(sup == (p95 > c.hi2), "fg_f%u 20H>N disagrees with the brute-force nearest-rank p95 %.2f px", r->frame,
          sqrt(p95));
    CHECK((long)st128.hi_n == r->want_h, "fg_f%u H@128=%u, expected %ld", r->frame, st128.hi_n, r->want_h);
    CHECK((long)st.hi_n >= r->want_h, "fg_f%u H@104=%u < H@128=%ld", r->frame, st.hi_n, r->want_h);
    if (r->frame == 4380 || r->frame == 4395) CHECK(st.hi_n == 0u && st.lo_n == 0u, "fg_f%u normal play: H=L=0", r->frame);
    const XnFgGateStats tg = stats_tg(&f, want, c.hi2, c.lo2);
    CHECK(!memcmp(&tg, &st, sizeof st), "fg_f%u simulated threadgroup reduction differs", r->frame);
    if (!g_quiet && !g_mut)
      printf("  recorded fg_f%u %ux%u: N=%u H=%u (%.2f%%) L=%u (%.2f%%) p95=%.2f px -> %s\n", r->frame, f.w, f.h,
             st.valid_n, st.hi_n, 100.0 * st.hi_n / st.valid_n, st.lo_n, 100.0 * st.lo_n / st.valid_n, sqrt(p95),
             sup ? "SUPPRESS" : "keep");
    if (r->frame == 8517) {
      // The 23 pathological wheel vectors (> 320 output px) alone, in an otherwise still frame: never a suppress.
      Field o = {f.w, f.h, (uint16_t *)calloc((size_t)f.w * f.h, 4u)};
      uint32_t k = 0;
      for (size_t t = 0; o.rg && t < (size_t)f.w * f.h; t++) {
        const float mx = xn_half_to_float(f.rg[2 * t]) * want[0], my = xn_half_to_float(f.rg[2 * t + 1]) * want[1];
        if (sqrtf(mx * mx + my * my) > 320.0f) { o.rg[2 * t] = f.rg[2 * t]; o.rg[2 * t + 1] = f.rg[2 * t + 1]; k++; }
      }
      CHECK(k == 23u, "fg_f8517 has %u texels above 320 px, expected 23", k);
      const XnFgGateStats os = stats_of(&o, want, c.hi2, c.lo2);
      CHECK(os.hi_n == 23u && !above_m(os.hi_n, os.valid_n), "fg_f8517 outliers alone: H=%u N=%u suppress=%d",
            os.hi_n, os.valid_n, above_m(os.hi_n, os.valid_n));
      free(o.rg);
    }
    free(f.rg);
  }
}

// synthetic grids
static void check_synthetic(void) {
  const XnFgGateCfg c = cfg_m(104, 76, 3);
  float ratio[2];
  const float one[2] = {1.0f, 1.0f};
  xn_fg_mv_to_out(one, 1920u, 1080u, 960u, 544u, ratio);   // 2.0, 1.98529
  Field f = {960u, 544u, (uint16_t *)calloc((size_t)960u * 544u, 4u)};
  if (!f.rg) { CHECK(0, "alloc"); return; }
  const uint32_t n = f.w * f.h;   // 522,240
  // (a) Normal play: everything ~5 px -> H = L = 0, kept.
  for (uint32_t y = 0; y < f.h; y++) for (uint32_t x = 0; x < f.w; x++) field_set(&f, x, y, 2.5f, -1.0f);
  XnFgGateStats st = stats_of(&f, ratio, c.hi2, c.lo2);
  CHECK(st.valid_n == n && st.hi_n == 0u && st.lo_n == 0u && !above_m(st.hi_n, st.valid_n), "still grid");
  // (b) The 23 wheel outliers (+1088, -71.9375 render px = 2180.68 output px) on the still grid: N/20 = 26112 >> 23.
  for (uint32_t k = 0; k < 23u; k++) field_set(&f, 11u + k % 8u, 299u + k / 8u, 1088.0f, -71.9375f);
  st = stats_of(&f, ratio, c.hi2, c.lo2);
  CHECK(st.hi_n == 23u && st.valid_n == n && !above_m(st.hi_n, st.valid_n), "23 outliers: H=%u", st.hi_n);
  CHECK(23u * 20u < n, "23 * 20 < %u", n);
  // (c) Exact rank edge: floor(N/20) texels at 200 px keep p95 low; one more makes p95 > 104.
  for (uint32_t y = 0; y < f.h; y++) for (uint32_t x = 0; x < f.w; x++) field_set(&f, x, y, 2.5f, -1.0f);
  const uint32_t edge = n / 20u;
  for (uint32_t i = 0; i < edge; i++) field_set(&f, i % f.w, i / f.w, 100.0f, 0.0f);
  st = stats_of(&f, ratio, c.hi2, c.lo2);
  uint64_t nb = 0;
  float p = p95_s_brute(&f, ratio, &nb);
  CHECK(st.hi_n == edge && !above_m(st.hi_n, st.valid_n) && !(p > c.hi2), "edge: H=N/20 is p95 <= 104");
  field_set(&f, edge % f.w, edge / f.w, 100.0f, 0.0f);
  st = stats_of(&f, ratio, c.hi2, c.lo2);
  p = p95_s_brute(&f, ratio, &nb);
  CHECK(st.hi_n == edge + 1u && above_m(st.hi_n, st.valid_n) && p > c.hi2, "edge: H=N/20+1 is p95 > 104");
  // (d) The actual y ratio: (0, 52.25) render px = 103.73 output px (< 104); x ratio would make it 104.5.
  for (uint32_t y = 0; y < f.h; y++) for (uint32_t x = 0; x < f.w; x++) field_set(&f, x, y, 0.0f, 52.25f);
  st = stats_of(&f, ratio, c.hi2, c.lo2);
  CHECK(st.hi_n == 0u && st.lo_n == n, "vertical 103.7 px: H=%u L=%u", st.hi_n, st.lo_n);
  // (e) Validity: NaN, +-Inf and finite |mv| > 4096 render px are not samples; 4096 itself is.
  for (uint32_t y = 0; y < f.h; y++) for (uint32_t x = 0; x < f.w; x++) field_set(&f, x, y, 0.0f, 0.0f);
  field_set(&f, 0, 0, NAN, 0.0f); field_set(&f, 1, 0, 0.0f, INFINITY); field_set(&f, 2, 0, -INFINITY, 1.0f);
  field_set(&f, 3, 0, 5000.0f, 0.0f); field_set(&f, 4, 0, 0.0f, -6000.0f); field_set(&f, 5, 0, 4096.0f, 0.0f);
  st = stats_of(&f, ratio, c.hi2, c.lo2);
  CHECK(st.valid_n == n - 5u && st.hi_n == 1u && st.lo_n == 1u, "validity: N=%u H=%u L=%u", st.valid_n, st.hi_n, st.lo_n);
  // (f) N = 0: an all-invalid field is never "usable" statistics.
  for (uint32_t y = 0; y < f.h; y++) for (uint32_t x = 0; x < f.w; x++) field_set(&f, x, y, NAN, NAN);
  st = stats_of(&f, ratio, c.hi2, c.lo2);
  st.seq = 7u;
  CHECK(st.valid_n == 0u && !xn_fg_gate_stats_ok(&st, 7u, n), "N = 0 is invalid");
  free(f.rg);
  // (g) Random fields, odd sizes (partial 16x16 groups, N % 20 != 0): 20H > N == brute-force p95 > hi, 20L <= N ==
  // p95 <= lo, and the simulated threadgroup reduction equals the flat count.
  for (int it = 0; it < 60; it++) {
    Field g = {1u + rnd() % 97u, 1u + rnd() % 61u, NULL};
    g.rg = (uint16_t *)malloc((size_t)g.w * g.h * 4u);
    if (!g.rg) { CHECK(0, "alloc"); return; }
    const float frac = frnd(), big = 40.0f + 40.0f * frnd();
    for (uint32_t y = 0; y < g.h; y++)
      for (uint32_t x = 0; x < g.w; x++) {
        const float m = frnd() < frac ? big + 30.0f * frnd() : 60.0f * frnd();
        const float a = 6.2831853f * frnd();
        field_set(&g, x, y, m * cosf(a), m * sinf(a));
        if ((rnd() & 63u) == 0u) field_set(&g, x, y, NAN, 0.0f);
      }
    const XnFgGateStats a = stats_of(&g, ratio, c.hi2, c.lo2), b = stats_tg(&g, ratio, c.hi2, c.lo2);
    p = p95_s_brute(&g, ratio, &nb);
    CHECK(!memcmp(&a, &b, sizeof a), "random %u: threadgroup reduction differs", it);
    CHECK(a.valid_n == nb, "random %u: N", it);
    if (nb) {
      CHECK(above_m(a.hi_n, a.valid_n) == (p > c.hi2), "random %d (%ux%u N=%u H=%u): 20H>N vs p95 %.2f", it, g.w, g.h,
            a.valid_n, a.hi_n, sqrt(p));
      CHECK(xn_fg_gate_p95_at_most(a.lo_n, a.valid_n) == (p <= c.lo2), "random %d: 20L<=N vs p95 %.2f", it, sqrt(p));
    }
    free(g.rg);
  }
}

// hysteresis
enum { LOW, BAND, HIGH, NONE, RESET };
static XnFgGateStats mk(int kind, uint32_t seq) {
  const uint32_t n = 522240u;
  XnFgGateStats s = {n, 0u, 0u, seq};
  if (kind == LOW) { s.lo_n = n / 20u; s.hi_n = 10u; }                 // p95 <= 76
  if (kind == BAND) { s.lo_n = n / 20u + 1u; s.hi_n = n / 20u; }       // 76 < p95 <= 104
  if (kind == HIGH) { s.lo_n = n / 4u; s.hi_n = n / 20u + 1u; }        // p95 > 104
  if (kind == NONE) { s.valid_n = s.lo_n = s.hi_n = 0u; }
  return s;
}
static int feed(XnFgGate *g, const XnFgGateCfg *c, int kind, uint32_t seq, int *ev) {
  XnFgGateStats s = mk(kind, seq);
  return step_m(g, c, &s, xn_fg_gate_stats_ok(&s, seq, 522240u), kind == RESET, seq, ev);
}
static void check_hysteresis(void) {
  const XnFgGateCfg c = cfg_m(104, 76, 3);
  XnFgGate g;
  memset(&g, 0, sizeof g);
  int ev = 0;
  uint32_t q = 0;
  // kind, expected show, expected suppressed state after, expected event
  static const int script[][4] = {
    {LOW, 1, 0, 0}, {BAND, 1, 0, 0}, {HIGH, 0, 1, XN_FG_GATE_EV_SUPPRESS},
    {LOW, 0, 1, 0}, {LOW, 0, 1, 0}, {BAND, 0, 1, 0},       // band resets the streak: two more LOW are not enough
    {LOW, 0, 1, 0}, {LOW, 0, 1, 0}, {RESET, 0, 1, 0},      // a reset pair resets the streak
    {LOW, 0, 1, 0}, {LOW, 0, 1, 0}, {NONE, 0, 1, 0},       // N = 0 resets the streak
    {LOW, 0, 1, 0}, {LOW, 0, 1, 0}, {HIGH, 0, 1, 0},       // high while suppressed: streak 0
    {LOW, 0, 1, 0}, {LOW, 0, 1, 0}, {LOW, 1, 0, XN_FG_GATE_EV_RESUME},
    {BAND, 1, 0, 0}, {RESET, 0, 0, 0}, {LOW, 1, 0, 0},     // showing: band holds, reset shows the real frame only
    {NONE, 0, 0, 0}, {LOW, 1, 0, 0}, {HIGH, 0, 1, XN_FG_GATE_EV_SUPPRESS},
  };
  for (size_t i = 0; i < sizeof script / sizeof script[0]; i++) {
    const int show = feed(&g, &c, script[i][0], ++q, &ev);
    CHECK(show == script[i][1] && g.suppressed == script[i][2] && ev == script[i][3],
          "script step %zu: show=%d suppressed=%d ev=%d (want %d %d %d)", i, show, g.suppressed, ev, script[i][1],
          script[i][2], script[i][3]);
  }
  CHECK(g.frames == 24u && g.suppress_events == 2u && g.resumed == 1u && g.resets == 2u && g.invalid == 2u &&
        g.shown + g.suppressed_n == g.frames && g.shown == 6u, "counters frames=%llu sup_ev=%llu res=%llu resets=%llu "
        "invalid=%llu shown=%llu", (unsigned long long)g.frames, (unsigned long long)g.suppress_events,
        (unsigned long long)g.resumed, (unsigned long long)g.resets, (unsigned long long)g.invalid,
        (unsigned long long)g.shown);
  // Stale statistics (an older sequence completing late) are decided, never applied.
  const XnFgGate before = g;
  (void)feed(&g, &c, LOW, q - 5u, &ev);
  (void)feed(&g, &c, LOW, q - 4u, &ev);
  (void)feed(&g, &c, LOW, q - 3u, &ev);
  CHECK(g.suppressed == before.suppressed && g.streak == before.streak && g.stale == 3u && ev == 0,
        "stale pairs changed the state (suppressed %d streak %u)", g.suppressed, g.streak);
  // Stats that do not belong to this P2 (the kernel never ran: seq 0 in the slot) are invalid.
  XnFgGateStats s = mk(LOW, 0u);
  CHECK(!xn_fg_gate_stats_ok(&s, 9u, 522240u), "seq mismatch is invalid");
  s = mk(LOW, 9u);
  s.hi_n = s.lo_n + 1u;
  CHECK(!xn_fg_gate_stats_ok(&s, 9u, 522240u), "H > L is invalid");
  s = mk(LOW, 9u);
  CHECK(!xn_fg_gate_stats_ok(&s, 9u, 1000u), "N > texels is invalid");
  // Streak override (XNATIVE_FG_MOTION_STREAK=1): the first good pair resumes.
  const XnFgGateCfg c1 = cfg_m(104, 76, 1);
  memset(&g, 0, sizeof g);
  q = 0;
  (void)feed(&g, &c1, HIGH, ++q, &ev);
  CHECK(feed(&g, &c1, LOW, ++q, &ev) == 1 && ev == XN_FG_GATE_EV_RESUME, "streak 1");
  // Telemetry line.
  char buf[512];
  xn_fg_gate_fmt(&g, &c, buf, sizeof buf);
  CHECK(strstr(buf, "[FG_MOTION_GATE] on=1 frames=2 ") && strstr(buf, " hi_px=104 lo_px=76 streak=3"), "fmt: %s", buf);
}

// skip-encode + warm-up resume state machine
static void check_skip_encode(void) {
  const XnFgGateCfg c = cfg_m(104, 76, 3);
  XnFgGate g;
  memset(&g, 0, sizeof g);
  int skipped_fi = 0, skip_fi = 0, fi_reset = 0, gate_reset = 0, ev = 0;
  uint32_t q = 0;

  // (a) Showing state: never skips FI encode.
  xn_fg_gate_encode_plan(&skipped_fi, xn_fg_gate_pack_state(&g), 1, 0, &skip_fi, &fi_reset, &gate_reset);
  CHECK(!skip_fi && !fi_reset && !gate_reset && !skipped_fi, "showing: encode normally");

  // (b) HIGH frame triggers suppression (suppressed=1, streak=0); t_show2 drops itex.
  CHECK(feed(&g, &c, HIGH, ++q, &ev) == 0 && g.suppressed == 1 && g.streak == 0u && ev == XN_FG_GATE_EV_SUPPRESS,
        "high -> suppressed");
  CHECK(xn_fg_gate_state_suppressed(xn_fg_gate_pack_state(&g)) == 1 &&
        xn_fg_gate_state_streak(xn_fg_gate_pack_state(&g)) == 0u, "pack suppressed=1 streak=0");

  // (c) Sustained high / band motion while suppressed && streak==0: skip FI encode, gate_reset=0, skipped_fi=1.
  for (int i = 0; i < 3; i++) {
    xn_fg_gate_encode_plan(&skipped_fi, xn_fg_gate_pack_state(&g), 1, 0, &skip_fi, &fi_reset, &gate_reset);
    CHECK(skip_fi == 1 && fi_reset == 1 && gate_reset == 0 && skipped_fi == 1, "sustained %d: skip FI", i);
    const int kind = (i == 2) ? BAND : HIGH;
    XnFgGateStats s = mk(kind, ++q);
    CHECK(step_m(&g, &c, &s, 1, gate_reset, q, &ev) == 0 && g.suppressed == 1 && g.streak == 0u, "stay suppressed");
  }

  // (d) First LOW frame completes (was encoded with skip_fi=1, gate_reset=0): streak becomes 1.
  xn_fg_gate_encode_plan(&skipped_fi, xn_fg_gate_pack_state(&g), 1, 0, &skip_fi, &fi_reset, &gate_reset);
  CHECK(skip_fi == 1 && gate_reset == 0 && skipped_fi == 1, "low #1 encoded while still streak=0");
  {
    XnFgGateStats s = mk(LOW, ++q);
    CHECK(step_m(&g, &c, &s, 1, gate_reset, q, &ev) == 0 && g.suppressed == 1 && g.streak == 1u, "low #1 -> streak=1");
  }

  // (e) Recovery frame #1 (streak==1): resume encoding FI with shouldResetHistory=YES, gate_reset=0, clear skipped_fi.
  xn_fg_gate_encode_plan(&skipped_fi, xn_fg_gate_pack_state(&g), 1, 0, &skip_fi, &fi_reset, &gate_reset);
  CHECK(skip_fi == 0 && fi_reset == 1 && gate_reset == 0 && skipped_fi == 0,
        "streak=1 warm-up #1: encode FI with reset, gate_reset=0");
  {
    XnFgGateStats s = mk(LOW, ++q);
    CHECK(step_m(&g, &c, &s, 1, gate_reset, q, &ev) == 0 && g.suppressed == 1 && g.streak == 2u, "low #2 -> streak=2");
  }

  // (f) Recovery frame #2 (streak==2): encode FI normally (fi_reset=0, warmed history!), completes -> EV_RESUME.
  xn_fg_gate_encode_plan(&skipped_fi, xn_fg_gate_pack_state(&g), 1, 0, &skip_fi, &fi_reset, &gate_reset);
  CHECK(skip_fi == 0 && fi_reset == 0 && gate_reset == 0 && skipped_fi == 0,
        "streak=2 warm-up #2: normal FI encode");
  {
    XnFgGateStats s = mk(LOW, ++q);
    CHECK(step_m(&g, &c, &s, 1, gate_reset, q, &ev) == 1 && g.suppressed == 0 && g.streak == 0u &&
          ev == XN_FG_GATE_EV_RESUME, "low #3 -> seamless resume");
  }

  // (g) Mid-recovery spike: streak=1 starts warm-up, then HIGH drops streak back to 0 -> skip_fi resumes cleanly.
  CHECK(feed(&g, &c, HIGH, ++q, &ev) == 0 && g.suppressed == 1, "re-suppress");
  xn_fg_gate_encode_plan(&skipped_fi, xn_fg_gate_pack_state(&g), 1, 0, &skip_fi, &fi_reset, &gate_reset);
  CHECK(skip_fi == 1 && skipped_fi == 1, "re-skip");
  CHECK(feed(&g, &c, LOW, ++q, &ev) == 0 && g.streak == 1u, "streak=1");
  xn_fg_gate_encode_plan(&skipped_fi, xn_fg_gate_pack_state(&g), 1, 0, &skip_fi, &fi_reset, &gate_reset);
  CHECK(skip_fi == 0 && fi_reset == 1 && skipped_fi == 0, "warm-up #1");
  CHECK(feed(&g, &c, HIGH, ++q, &ev) == 0 && g.suppressed == 1 && g.streak == 0u, "spike resets streak");
  xn_fg_gate_encode_plan(&skipped_fi, xn_fg_gate_pack_state(&g), 1, 0, &skip_fi, &fi_reset, &gate_reset);
  CHECK(skip_fi == 1 && skipped_fi == 1, "back to skip_fi after spike");

  // (h) streak=1: if a skipped frame itself starts generation again, skipped_fi stays 1, so that the first frame after it still sets fi_reset=1 and
  // no picture is generated from an empty history.
  const XnFgGateCfg c1 = cfg_m(104, 76, 1);
  memset(&g, 0, sizeof g);
  q = 0; skipped_fi = 0;
  CHECK(feed(&g, &c1, HIGH, ++q, &ev) == 0 && g.suppressed == 1, "c1 suppress");
  xn_fg_gate_encode_plan(&skipped_fi, xn_fg_gate_pack_state(&g), 1, 0, &skip_fi, &fi_reset, &gate_reset);
  CHECK(skip_fi == 1 && skipped_fi == 1, "c1 skip_fi");
  CHECK(feed(&g, &c1, LOW, ++q, &ev) == 1 && g.suppressed == 0 && ev == XN_FG_GATE_EV_RESUME, "c1 resume");
  xn_fg_gate_encode_plan(&skipped_fi, xn_fg_gate_pack_state(&g), 1, 0, &skip_fi, &fi_reset, &gate_reset);
  CHECK(skip_fi == 0 && fi_reset == 1 && skipped_fi == 0, "c1 post-resume forces fi_reset warm-up");
  xn_fg_gate_encode_plan(&skipped_fi, xn_fg_gate_pack_state(&g), 1, 0, &skip_fi, &fi_reset, &gate_reset);
  CHECK(skip_fi == 0 && fi_reset == 0 && skipped_fi == 0, "c1 next frame runs normal FI");

  // (i) Safety guards: has_stats==0 never skips (prevents livelock); genuine scene_reset propagates gate_reset=1.
  memset(&g, 0, sizeof g);
  q = 0; skipped_fi = 0;
  (void)feed(&g, &c, HIGH, ++q, &ev);
  const uint32_t sup_st = xn_fg_gate_pack_state(&g);
  CHECK(!xn_fg_gate_should_skip_encode(sup_st, 0), "has_stats=0 never skips");
  xn_fg_gate_encode_plan(&skipped_fi, sup_st, 1, 1, &skip_fi, &fi_reset, &gate_reset);
  CHECK(skip_fi == 1 && gate_reset == 1 && skipped_fi == 1, "genuine scene_reset sets gate_reset=1");
}

// configuration
static void check_cfg(void) {
  XnFgGateCfg c = cfg_m(XN_FG_GATE_HI_PX, XN_FG_GATE_LO_PX, XN_FG_GATE_STREAK);
  CHECK(c.hi_px == 128u && c.lo_px == 96u && c.streak == 3u && c.hi2 == 16384.0f && c.lo2 == 9216.0f, "128/96/3");
  c = cfg_m(64, 96, 3);
  CHECK(c.hi_px == 64u && c.lo_px == 64u && c.lo2 == 4096.0f && c.streak == 3u, "lo clamped to hi (lo=%u)", c.lo_px);
}

// the kernel source (text guards: the C mirror above must stay its exact model)
static void check_msl_text(void) {
  const char *m = xn_fg_motion_stats_msl;
  CHECK(strstr(m, "kernel void fg_motion_stats(") != NULL, "kernel name");
  CHECK(strstr(m, "all(isfinite(mv)) && all(abs(mv) <= 4096.0f)") != NULL, "validity rule");
  CHECK(strstr(m, "float2 o = mv * a.mv_to_out;") && strstr(m, "float s = fma(o.x, o.x, o.y * o.y);"), "s = fma");
  CHECK(strstr(m, "l = s > a.lo2 ? 1u : 0u;") && strstr(m, "h = s > a.hi2 ? 1u : 0u;"), "strict thresholds");
  CHECK(strstr(m, "atomic_fetch_add_explicit(&out[0], tv") && strstr(m, "atomic_fetch_add_explicit(&out[1], th") &&
        strstr(m, "atomic_fetch_add_explicit(&out[2], tl") && strstr(m, "atomic_store_explicit(&out[3], a.seq"),
        "out = {valid, hi, lo, seq}");
  CHECK(strstr(m, "struct FgMotionStatsArgs { float2 mv_to_out; float hi2, lo2; uint seq, pad0, pad1, pad2; };"),
        "args layout");
  CHECK(offsetof(XnFgGateStats, hi_n) == 4 && offsetof(XnFgGateStats, lo_n) == 8 && offsetof(XnFgGateStats, seq) == 12 &&
        offsetof(XnFgGateArgs, hi2) == 8 && offsetof(XnFgGateArgs, seq) == 16, "C layouts");
}

static void run_all(void) {
  check_cfg();
  check_synthetic();
  check_hysteresis();
  check_skip_encode();
  check_msl_text();
  check_recorded();
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--emit-msl")) { fputs(xn_fg_motion_stats_msl, stdout); return 0; }
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    g_quiet = 1;
    int det = 0;
    for (g_mut = 1; g_mut <= NMUT; g_mut++) {
      g_fail = 0;
      run_all();
      const int f = g_fail > 0;
      det += f;
      printf("NEG %d (%s): %s\n", g_mut, g_what[g_mut], f ? "DETECTED" : "MISSED");
    }
    printf("NEG CONTROL DETECTED %d/%d\n", det, NMUT);
    return det == NMUT ? 1 : 2;
  }
  run_all();
  if (g_fail) { printf("test_fg_motion_gate: %d FAILED\n", g_fail); return 1; }
  printf("test_fg_motion_gate: PASS (%d recorded live fields, synthetic grids, hysteresis)\n", g_files);
  return 0;
}
