// test_rt_places.c: the counting behind XNATIVE_RT_PLACES_LOG (exec_rt_places.h), without a GPU. Every way the two lists can differ is planted.
#include <stdio.h>
#include <time.h>
#include "../../src/exec/exec_rt_places.h"
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)

static uint32_t seed = 7;
static float rnd(float a) { seed = seed * 1664525u + 1013904223u; return ((float)(seed >> 8) / 16777216.0f - 0.5f) * 2.0f * a; }
#define SAME(m, S, V, F, G, R) CHECK((m).still == (S) && (m).moved == (V) && (m).fresh == (F) && (m).gone == (G) && (m).remade == (R), \
  "still %u moved %u new %u gone %u remade %u", (m).still, (m).moved, (m).fresh, (m).gone, (m).remade)

enum { N = 4800 };
static RplObj a[N + 64], b[N + 64], s[N + 64];
// 300 meshes of their own, the rest shares 90; at least 0.5 m between two of the same mesh along x.
static void city(void) {
  for (uint32_t i = 0; i < N; i++) {
    const int own = i < 300;
    a[i] = (RplObj){.mesh = own ? 1000u + i : i % 90u, .p = {own ? rnd(400) : (float)(i / 90u) * 9.0f + rnd(0.2f), rnd(400), rnd(30)}, .map = 5u + i % 90u};
  }
}
static void drive(float x, float y, float z) { for (uint32_t i = 0; i < N; i++) { b[i] = a[i]; b[i].p[0] += x; b[i].p[1] += y; b[i].p[2] += z; } }
static void shuffle(RplObj *o, uint32_t n) { for (uint32_t i = n - 1; i > 0; i--) { const uint32_t j = (uint32_t)(fabsf(rnd(1)) * (float)i); RplObj t = o[i]; o[i] = o[j]; o[j] = t; } }

// ---- the places themselves
static unsigned solid(const float *m) { return m[0] != 0.0f; }
enum { M = 4250 };
static RplDesc game[M + 400], seen[M + 400];
static void object(RplDesc *d, uint32_t mesh, float x, float y, float z) { *d = (RplDesc){.row = {1, 0, 0, x, 0, 1, 0, y, 0, 0, 1, z}, .id_mask = 0xff000000u, .blas = (uint64_t)(mesh + 300u) << 8}; }
static RppScene sc;
// Every object that a ray can meet has a place of its own, every other place is in `empty`, and the kept record is the object's.
static int sound(const RplDesc *l, uint32_t n) {
  static uint8_t got[2 * M];
  memset(got, 0, sizeof got);
  uint32_t used = 0;
  for (uint32_t i = 0; i < n; i++) {
    const int on = rplLive(&l[i]) && solid(l[i].row);
    if (!on) { if (sc.place[i] != kRppNone) return 1; continue; }
    if (sc.place[i] >= sc.cap || got[sc.place[i]]++) return 2;
    if (memcmp(&sc.at[sc.place[i]], &l[i], sizeof *l)) return 3;
    used++;
  }
  for (uint32_t k = 0; k < sc.nempty; k++) {
    if (sc.empty[k].id_mask >= sc.cap || got[sc.empty[k].id_mask]++) return 4;
    int real = 0;
    for (uint32_t i = 0; i < n && !real; i++) real = rplLive(&l[i]) && l[i].blas == sc.empty[k].blas;
    if (!real) return 5;
  }
  return used + sc.nempty == sc.cap ? 0 : 6;
}
// The worst that can come: 10,000 objects of one mesh, a share of them moved, far apart or all in a heap. No plan may look more often than RPP_MOST and a bit.
static void worst(void) {
  enum { W = 10000 };
  static RplDesc l[W], o[W];
  double most = 0; uint64_t looks = 0;
  for (int kind = 0; kind < 6; kind++) {
    const float wide = kind & 1 ? 0.4f : 300.0f;
    const uint32_t movers = kind < 2 ? W : kind < 4 ? W / 5u : W / 20u;
    RppScene q = {0};
    for (uint32_t i = 0; i < W; i++) object(&l[i], 7u, rnd(wide), rnd(wide), rnd(wide));
    rppPlan(&q, l, W, solid, 0);
    for (int f = 0; f < 6; f++) {
      for (uint32_t i = 0; i < movers; i++) { RplDesc *d = &l[(i * 7u + (uint32_t)f) % W]; d->row[3] += rnd(3); d->row[7] += rnd(3); }
      memcpy(o, l, sizeof o); for (uint32_t i = 0; i < W; i++) l[i] = o[(i * 1009u + 5u) % W];
      const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); rppPlan(&q, l, W, solid, 1); const double t = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e3;
      if (t > most) most = t;
      if (q.steps > looks) looks = q.steps;
      CHECK(q.steps < RPP_MOST + 8u * 2u * W + 9u * RPP_LOOK && (q.full || q.steps <= RPP_MOST), "kind %d: %llu looks, full %d", kind, (unsigned long long)q.steps, q.full);
      static uint8_t got[2 * W]; memset(got, 0, sizeof got); uint32_t bad = 0;
      for (uint32_t i = 0; i < W; i++) bad += q.place[i] >= q.cap || got[q.place[i]]++ || memcmp(&q.at[q.place[i]], &l[i], sizeof *l);
      CHECK(!bad && q.norder + q.nempty == q.cap, "kind %d: %u objects without a place of their own", kind, bad);
    }
    rppFree(&q);
  }
  printf("worst: %.0f us, %llu looks at most, for 10000 objects of one mesh (built with checks)\n", most, (unsigned long long)looks);
}
// Downtown at night: 3,000 objects of one mesh, the list in another order every time, some of them moved. Both searches side by side.
static void night(void) {
  static RplDesc l[M], o[M];
  RppScene q = {0}, w = {.slow = 1};
  double t[2] = {0, 0}, most = 0;
  for (uint32_t i = 0; i < M; i++) object(&l[i], i < 300 ? 1000u + i : i < 3300 ? 7u : i % 90u, rnd(400), rnd(400), rnd(30));
  rppPlan(&q, l, M, solid, 0); rppPlan(&w, l, M, solid, 0);
  uint32_t looks = 0, slow = 0;
  for (int f = 1; f <= 24; f++) {
    const uint32_t movers = f % 3 ? 800u : 0u;
    for (uint32_t i = 0; i < M; i++) { l[i].row[3] -= 0.5f; l[i].row[7] += 0.25f; }
    for (uint32_t i = 0; i < M; i++) if (l[i].blas == (uint64_t)(7u + 300u) << 8 && i % 3300u < movers + 300u) l[i].row[3] += 0.4f;
    if (f % 2) { memcpy(o, l, sizeof o); for (uint32_t i = 0; i < M; i++) l[i] = o[(i * 1009u) % M]; }
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    rppPlan(&q, l, M, solid, 1); const double a = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e3;
    memcpy(&sc, &q, sizeof sc); CHECK(!sound(l, M), "quick, frame %d: %d", f, sound(l, M));
    t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    rppPlan(&w, l, M, solid, 1); t[1] += (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e3;
    t[0] += a; if (a > most) most = a;
    CHECK(q.full == w.full && q.still == w.still, "frame %d: still %u, the slow search %u, full %d and %d", f, q.still, w.still, q.full, w.full);
    if (!q.full) { CHECK(q.news <= w.news + 5u, "frame %d: new %u, the slow search %u", f, q.news, w.news); if (q.steps > looks) looks = (uint32_t)q.steps; if (w.steps > slow) slow = (uint32_t)w.steps; }
  }
  CHECK(looks && looks < 200u * M && slow > looks, "looks %u, the slow search %u", looks, slow);
  // Hundreds in the same spot, and a position that is no number: it must come back, and quickly.
  for (uint32_t i = 300; i < 3300; i++) object(&l[i], 7u, 5, 5, 5);
  l[40].row[3] = NAN; l[41].row[7] = INFINITY; l[42].row[11] = 1e30f;
  rppPlan(&q, l, M, solid, 0); rppPlan(&q, l, M, solid, 1);
  memcpy(&sc, &q, sizeof sc); CHECK(!sound(l, M) && q.steps < 100u * M, "one spot: %d, %llu looks", sound(l, M), (unsigned long long)q.steps);
  printf("night: %.0f us in the middle, %.0f at most, %u looks at most; the slow search %.0f us, %u looks (built with checks)\n", t[0] / 24, most, looks, t[1] / 24, slow);
  memset(&sc, 0, sizeof sc); rppFree(&q); rppFree(&w);
}
static void places(void) {
  for (uint32_t i = 0; i < M; i++) object(&game[i], i < 300 ? 1000u + i : i % 90u, rnd(400), rnd(400), rnd(30));
  game[17].id_mask = 0; game[18].row[0] = 0; game[19].blas = 0;
  CHECK(!rppPlan(&sc, game, 100, solid, 0), "a small scene stays as it is");
  CHECK(rppPlan(&sc, game, M, solid, 1) && sc.full && !strcmp(sc.why, "first") && !sound(game, M), "first: %s, %d", sc.why, sound(game, M));
  static uint32_t before[M];
  // Driving: 1 m a frame, 100 cars, 6 new for 6 gone. Eight updates, then a full build, with everybody else on their own place.
  uint32_t n = M;
  for (int f = 1; f <= 40; f++) {
    memcpy(before, sc.place, sizeof before);
    for (uint32_t i = 0; i < n; i++) { game[i].row[3] -= 1.0f; game[i].row[7] += 0.25f; }
    for (uint32_t i = 400; i < 500; i++) game[i].row[3] += 0.7f;
    for (uint32_t k = 0; k < 6; k++) object(&game[1000 + 50 * f + k], 2000u + k, rnd(400), rnd(400), 0);
    const uint32_t had = sc.updates;
    CHECK(rppPlan(&sc, game, n, solid, 1), "plan");
    CHECK(sc.full == (had == 8), "frame %d: %s after %u", f, sc.why, had);
    CHECK(!sound(game, n), "frame %d: %d", f, sound(game, n));
    if (sc.full) continue;
    CHECK(sc.news == 6 && sc.gone == 6 && sc.moved == 100, "frame %d: new %u gone %u moved %u", f, sc.news, sc.gone, sc.moved);
    uint32_t other = 0;
    for (uint32_t i = 0; i < n; i++) other += sc.place[i] != before[i] && (i < 1000 + 50u * f || i >= 1006 + 50u * f);
    CHECK(other == 0, "frame %d: %u objects lost their place", f, other);
  }
  // The list comes in another order, and one shorter: places stay with the objects.
  rppPlan(&sc, game, n, solid, 0);
  memcpy(seen, game, sizeof seen); memcpy(before, sc.place, sizeof before);
  for (uint32_t i = 0; i < n; i++) game[i] = seen[(i * 1009u) % n];
  rppPlan(&sc, game, n - 1, solid, 1);
  uint32_t lost = 0;
  for (uint32_t i = 0; i < n - 1; i++) lost += sc.place[i] != before[(i * 1009u) % n];
  CHECK(!sc.full && lost == 0 && !sound(game, n - 1), "other order: %u lost, %s, %d", lost, sc.why, sound(game, n - 1));
  // 40 new three times: the third is too many since the last full build.
  memcpy(game, seen, sizeof seen); rppPlan(&sc, game, n, solid, 0);
  for (int k = 0; k < 3; k++) {
    for (uint32_t i = 0; i < 40; i++) object(&game[n + i], 3000u + i, rnd(400), rnd(400), 0);
    n += 40; rppPlan(&sc, game, n, solid, 1);
    CHECK(sc.full == (k == 2) && !sound(game, n), "40 new, %d: %s, %d", k, sc.why, sound(game, n));
  }
  // All of a mesh go: its free places take a mesh that is still there. A jump of everything is a full build.
  for (uint32_t i = 0; i < 50; i++) game[i].id_mask = 0;
  rppPlan(&sc, game, n, solid, 1); CHECK(!sc.full && !sound(game, n), "meshes gone: %s, %d", sc.why, sound(game, n));
  for (uint32_t i = 0; i < n; i++) object(&game[i], i % 90u, rnd(400), rnd(400), 0);
  rppPlan(&sc, game, n, solid, 1); CHECK(sc.full && !strcmp(sc.why, "new") && !sound(game, n), "another place: %s", sc.why);
  double most = 0, sum = 0;
  for (int f = 0; f < 200; f++) {
    for (uint32_t i = 0; i < n; i++) game[i].row[3] -= 1.0f;
    for (uint32_t i = 400; i < 500; i++) game[i].row[3] += 0.7f;
    for (uint32_t k = 0; k < 10; k++) object(&game[(uint32_t)(f * 13 + 300 * k) % n], 2000u + k, rnd(400), rnd(400), 0);
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); rppPlan(&sc, game, n, solid, 1); const double t = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e3;
    sum += t; if (t > most) most = t;
  }
  printf("places: %.0f us in the middle, %.0f at most, for %u objects (built with checks)\n", sum / 200, most, n);
  rppFree(&sc);
}

int main(void) {
  RplDesc d = {.row = {1, 0, 0, 5, 0, 1, 0, 6, 0, 0, 1, 7}, .id_mask = 0xff000012u, .contribution_flags = 0x01000003u, .blas = 0x123456700ull};
  GpuRtInstMeta m = {.inst_node_ptr = ~0u, .word0 = d.id_mask, .word1 = d.contribution_flags, .blas_base_shr8 = 0x1234567u}, none = {0};
  int part;
  float rows[12];
  memcpy(rows, d.row, sizeof rows);
  CHECK(rplDiffer(&d, &m, rows, &part) == 0 && part == 0, "equal");
  for (int k = 0; k < 12; k++) { rows[k] += 1; CHECK(rplDiffer(&d, &m, rows, &part) == RPL_ROWS, "row %d", k); rows[k] = d.row[k]; }
  m.word0 ^= 1; CHECK(rplDiffer(&d, &m, rows, &part) == RPL_ID, "id"); m.word0 ^= 1;
  m.word1 ^= 1; CHECK(rplDiffer(&d, &m, rows, &part) == RPL_FLAGS, "flags"); m.word1 ^= 1;
  m.blas_base_shr8 ^= 1; CHECK(rplDiffer(&d, &m, rows, &part) == RPL_MESH, "mesh"); m.blas_base_shr8 ^= 1;
  CHECK(rplDiffer(&d, &none, rows, &part) == 0 && part == 1, "mesh not known: the rows still tell");
  rows[3] = 9; CHECK(rplDiffer(&d, &none, rows, &part) == RPL_ROWS, "mesh not known, other rows"); rows[3] = 5;
  d.id_mask &= 0xffffffu; CHECK(!rplLive(&d) && rplDiffer(&d, &m, rows, &part) == RPL_ON, "off here, on there");
  CHECK(rplDiffer(&d, &none, rows, &part) == 0 && part == 2, "off in both");

  RplMatch r;
  city(); drive(0, 0, 0); shuffle(b, N); CHECK(rplMatch(a, N, b, N, &r), "memory");
  SAME(r, N, 0, 0, 0, 0);
  city(); drive(-0.6f, 11.0f, 0.02f); shuffle(b, N); rplMatch(a, N, b, N, &r);
  SAME(r, N, 0, 0, 0, 0); CHECK(r.sure == 300 && fabsf(r.cam[1] - 11.0f) < 0.001f, "camera %u %.3f %.3f %.3f", r.sure, r.cam[0], r.cam[1], r.cam[2]);
  // 40 cars move by 2 m, 5 jump 20 m, 7 go, 9 come, 11 meshes are built again.
  city(); drive(0.5f, -0.5f, 0);
  for (int i = 10; i < 50; i++) b[i].p[1] += 2.0f;
  for (int i = 50; i < 55; i++) b[i].p[1] += 20.0f;
  for (int i = 100; i < 111; i++) b[i].map += 1000;
  for (int i = 0; i < 9; i++) b[N + i] = (RplObj){.mesh = 50000u + (uint32_t)i, .p = {rnd(100), rnd(100), 0}, .map = 1};
  memmove(b + 200, b + 207, (N + 9 - 207) * sizeof *b);
  shuffle(b, N + 2); rplMatch(a, N, b, N + 2, &r);
  SAME(r, N - 7 - 45, 40, 14, 12, 11);
  CHECK(fabsf(r.farthest - 2.0f) < 0.01f, "farthest %.3f", r.farthest);
  // Planted: without the camera's motion hardly anything stands still, so the median does the work.
  city(); drive(0, 1.0f, 0); for (uint32_t i = 0; i < N; i++) if (b[i].mesh >= 1000u) b[i].mesh = 7; for (uint32_t i = 0; i < N; i++) if (a[i].mesh >= 1000u) a[i].mesh = 7;
  rplMatch(a, N, b, N, &r); CHECK(r.sure < 3 && r.still < N / 100, "sure %u still %u", r.sure, r.still);
  // The one standing still keeps its place although one that moves comes nearer to it first.
  RplObj w[2] = {{.mesh = 1, .p = {0, 0, 0}, .map = 1}, {.mesh = 1, .p = {5, 0, 0}, .map = 1}}, v[2] = {{.mesh = 1, .p = {0.2f, 0, 0}, .map = 1}, {.mesh = 1, .p = {0, 0, 0}, .map = 1}};
  rplMatch(w, 2, v, 2, &r); SAME(r, 1, 1, 0, 0, 0);
  rplMatch(w, 0, v, 2, &r); SAME(r, 0, 0, 2, 0, 0);
  rplMatch(w, 2, v, 0, &r); SAME(r, 0, 0, 0, 2, 0);

  night();
  worst();
  places();
  double t = 0;
  for (int i = 0; i < 50; i++) {
    city(); drive(0.4f, 0.3f, 0); shuffle(b, N); memcpy(s, a, sizeof s);
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); rplMatch(s, N, b, N, &r); t += (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
  }
  printf("test_rt_places: %s, %.2f ms for %d objects\n", fails ? "FAILED" : "ok", t / 50e6, N);
  return fails != 0;
}
