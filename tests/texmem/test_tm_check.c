// src/exec/xn_tm_check.c with the real H check (src/exec/xn_h.c), CPU only. Fakes: the texture owner (xnTm* below), the second claim source, and the
// exec. A copy holds its bytes in guest layout, so "converting it back" is a memcpy, and a claimed part is right exactly when both byte arrays agree
// over it.
#include "xn_tm_check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PART = 16384, PARTS = 4, BYTES = PARTS * PART, MAXT = 48, RG11B10F = 26 };

typedef struct {
  uint32_t handle;
  int is_new;                                 // the new owner's; else the old engine's
  uint64_t va;
  uint32_t made[PARTS], ver[PARTS];           // new: claimed = made from the version that is current
  uint64_t seq;                               // old: one counter for the whole texture
  uint8_t format;
  uint8_t guest[BYTES], copy[BYTES];
  uint32_t probes;
  uint64_t last_probe;                        // frame
} Tex;
static Tex tx[MAXT];
static int ntx, fails;
static uint64_t g_frame, g_ticket;
static uint8_t *g_ring;
static uint32_t g_njobs = 2;                  // jobs a texture's range is split into (0: the bridge knows none)
static void (*g_after_probe)(void);           // runs between a probe's copy and its comparison
struct XnTm { int unused; };
static XnTm g_tm;
static XnTmStats g_stats;

#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define U(x) (unsigned long long)(x)

static Tex *find(uint32_t handle) {
  for (int k = 0; k < ntx; k++) if (tx[k].handle == handle) return &tx[k];
  return NULL;
}
static Tex *find_of(uint32_t handle, int is_new) {
  Tex *t = find(handle);
  return t && t->is_new == is_new ? t : NULL;
}
// tx[] is ascending by handle.
static uint32_t handles_of(int is_new, uint32_t after, uint32_t *out, uint32_t cap) {
  uint32_t n = 0;
  for (int k = 0; k < ntx && n < cap; k++) if (tx[k].is_new == is_new && tx[k].handle > after) out[n++] = tx[k].handle;
  return n;
}

// the owner
uint32_t xnTmHandles(XnTm *t, uint32_t after, uint32_t *out, uint32_t cap) { (void)t; return handles_of(1, after, out, cap); }
uint32_t xnTmClaims(XnTm *tm, uint32_t handle, uint32_t first, XnTmClaim *out, uint32_t cap) {
  (void)tm;
  const Tex *t = find_of(handle, 1);
  uint32_t n = 0;
  for (uint32_t p = 0; t && p < PARTS; p++) {
    if (t->made[p] != t->ver[p]) continue;
    if (n >= first && n - first < cap)
      out[n - first] = (XnTmClaim){t->va, (uint64_t)p * PART, (uint64_t)(p + 1) * PART, 7, p, p, 0, t->ver[p]};
    n++;
  }
  return n > first ? n - first : 0;
}
uint64_t xnTmClaimVer(XnTm *tm, uint32_t handle, uint32_t index) {
  (void)tm;
  const Tex *t = find_of(handle, 1);
  return t && t->made[index] == t->ver[index] ? t->ver[index] : 0;
}
void xnTmStatsGet(XnTm *t, XnTmStats *s) { (void)t; *s = g_stats; }

// the bridge (both owners use the same jobs here)
static uint32_t f_jobs(void *ctx, uint32_t handle, uint64_t lo, uint64_t hi, GpuConvertJob *out, uint32_t max) {
  (void)ctx;
  const uint64_t step = g_njobs ? ((hi - lo) / g_njobs + 63) & ~63ull : 0;
  uint32_t n = 0;
  for (uint64_t at = lo; step && at < hi; at += step, n++)
    if (n < max) out[n] = (GpuConvertJob){.texture = handle, .to_title = 1, .va = at, .bytes = hi - at < step ? hi - at : step};
  return n;
}
static uint8_t f_format(void *ctx, uint32_t handle) { (void)ctx; return find(handle)->format; }

// the old engine
static uint32_t o_handles(void *ctx, uint32_t after, uint32_t *out, uint32_t cap) { (void)ctx; return handles_of(0, after, out, cap); }
static uint32_t o_claims(void *ctx, uint32_t handle, uint32_t first, XnHPart *out, uint32_t cap, int32_t *found) {
  (void)ctx;
  const Tex *t = find_of(handle, 0);
  *found = t != NULL;
  for (uint32_t p = first; t && p < PARTS && p - first < cap; p++)
    out[p - first] = (XnHPart){.stor_va = t->va, .lo = (uint64_t)p * PART, .hi = (uint64_t)(p + 1) * PART, .seq = t->seq, .part = (uint8_t)p};
  return t && first < PARTS ? PARTS - first : 0;
}
static uint64_t o_seq(void *ctx, uint32_t handle, uint32_t slot) {
  (void)ctx; (void)slot;
  const Tex *t = find_of(handle, 0);
  return t ? t->seq : 0;
}

// the exec
static void *f_ring(void *ctx, uint64_t bytes) { (void)ctx; free(g_ring); return g_ring = calloc(1, bytes); }
static void f_probe(void *ctx, uint32_t queue, const GpuConvertJob *j, const XnHDst *dst, uint32_t n, void (*done)(void *, uint64_t), void *cctx) {
  (void)ctx; (void)queue;
  Tex *t = find(j[0].texture);
  for (uint32_t k = 0; k < n; k++) {
    memcpy(g_ring + dst[k].before_off, t->guest + (j[k].va - t->va), j[k].bytes);
    memcpy(g_ring + dst[k].after_off, t->copy + (j[k].va - t->va), j[k].bytes);
  }
  t->probes++;
  t->last_probe = g_frame;
  if (g_after_probe) g_after_probe();
  done(cctx, ++g_ticket);
}
static void f_wait(void *ctx, uint64_t ticket) { (void)ctx; (void)ticket; }

// setup
static XnTmCheck g_check;
static XnTmJoin g_join;

// nold textures of the old engine and nnew copies of the new owner. mixed: their handles alternate; else old ones first.
static void reset(int nold, int nnew, int mixed) {
  memset(tx, 0, sizeof tx);
  ntx = nold + nnew;
  int o = 0;
  for (int k = 0; k < ntx; k++) {
    Tex *t = &tx[k];
    t->is_new = o == nold || (mixed && k % 2);
    o += !t->is_new;
    t->handle = 100 + 10 * (uint32_t)k;
    t->va = 0x100000000ull + (uint64_t)k * BYTES;
    t->seq = 1;
    for (int p = 0; p < PARTS; p++) t->made[p] = t->ver[p] = 1;
    for (int i = 0; i < BYTES; i++) t->guest[i] = t->copy[i] = (uint8_t)(i * 7 + k + 1);
  }
  g_frame = 0;
  g_njobs = 2;
  g_after_probe = NULL;
}
static XnH *make(uint32_t twins) {
  g_check = (XnTmCheck){.tm = &g_tm, .jobs = f_jobs, .format = f_format};
  g_join = (XnTmJoin){{NULL, o_handles, o_claims, o_seq, f_jobs, NULL, NULL, NULL}, xnTmCheckClaims(&g_check)};
  const XnHConfig c = {twins, 1u << 30, 64u << 20, 1};
  const XnHClaims cl = xnTmCheckJoin(&g_join);
  const XnHExec ex = {NULL, f_ring, f_probe, f_wait, NULL};
  XnH *h = xnHCreate(&c, &cl, &ex);
  if (!h) { fprintf(stderr, "no H\n"); exit(1); }
  return h;
}
static XnHTotals step(XnH *h) {
  XnHTotals t;
  xnHFrame(h, ++g_frame);
  xnHDrain(h);
  xnHTotalsGet(h, &t);
  return t;
}
static uint64_t confirmed(const XnHTotals *t) { return t->conf_h0 + t->conf_h1 + t->conf_h2 + t->conf_h3; }
static uint64_t suspects(const XnHTotals *t) { return t->h0 + t->h1 + t->h2 + t->h3; }

static void bump_new(void) { for (int k = 0; k < ntx; k++) if (tx[k].is_new) tx[k].made[1] = ++tx[k].ver[1]; }
static void change_owner(void) { tx[0].is_new = 1; }

int main(void) {
  XnH *h;
  XnHTotals t;
  setenv("XNATIVE_MEMGATE", "1", 1);

  // 1. Equal copies: every part of both owners is compared, nothing is reported.
  reset(3, 3, 1);
  h = make(6);
  for (int f = 0; f < 3; f++) t = step(h);
  CHECK(t.agree == 3 * 6 * PARTS && !suspects(&t) && !confirmed(&t) && !t.raced, "equal: agree %llu suspects %llu raced %llu",
        U(t.agree), U(suspects(&t)), U(t.raced));
  CHECK(g_check.asked == 9 && g_check.compared == 9 * PARTS && !g_check.no_jobs && !g_check.gone, "looked at: asked %llu compared %llu",
        U(g_check.asked), U(g_check.compared));
  xnHDestroy(h);

  // 2. Fault A, a write nobody saw: guest bytes change, the version does not. Confirmed at the second look, on that part only.
  reset(1, 2, 1);
  h = make(3);
  t = step(h);
  tx[1].guest[2 * PART + 77] ^= 0x40;
  t = step(h);
  CHECK(suspects(&t) == 1 && !confirmed(&t), "missed write, first look: %llu suspects", U(suspects(&t)));
  t = step(h);
  CHECK(confirmed(&t) == 1 && t.conf_h2 == 1, "missed write: confirmed %llu (h2 %llu)", U(confirmed(&t)), U(t.conf_h2));
  printf("fault A (a write the owner did not see): %s\n", confirmed(&t) == 1 ? "caught" : "MISSED");
  xnHDestroy(h);

  // 3. Fault B, a conversion that was planned and lost: the part counts as made, but the copy holds other bytes.
  reset(1, 2, 1);
  h = make(3);
  memset(tx[1].copy + 3 * PART, 0, PART);
  step(h);
  t = step(h);
  CHECK(confirmed(&t) == 1, "lost conversion: confirmed %llu", U(confirmed(&t)));
  printf("fault B (a conversion that never ran):   %s\n", confirmed(&t) == 1 ? "caught" : "MISSED");
  xnHDestroy(h);

  // A stale part the owner knows about is no claim: not compared, not reported.
  reset(0, 1, 0);
  h = make(1);
  tx[0].guest[5] ^= 1;
  tx[0].ver[0]++;
  t = step(h);
  CHECK(t.parts == PARTS - 1 && !suspects(&t), "known stale: parts %llu suspects %llu", U(t.parts), U(suspects(&t)));
  xnHDestroy(h);

  // 4. The version moves. Between a probe and the next one: cleared. Between a probe's copy and its comparison: raced.
  reset(0, 1, 0);
  h = make(1);
  tx[0].guest[PART + 9] ^= 1;
  t = step(h);
  CHECK(suspects(&t) == 1, "moved: %llu suspects", U(suspects(&t)));
  memcpy(tx[0].copy, tx[0].guest, BYTES);
  tx[0].made[1] = ++tx[0].ver[1];
  t = step(h);
  CHECK(t.cleared_seq == 1 && !confirmed(&t), "moved: cleared %llu confirmed %llu", U(t.cleared_seq), U(confirmed(&t)));
  tx[0].guest[PART + 9] ^= 1;
  g_after_probe = bump_new;
  t = step(h);
  CHECK(t.raced == 1 && !confirmed(&t) && suspects(&t) == 1, "raced %llu suspects %llu", U(t.raced), U(suspects(&t)));
  xnHDestroy(h);

  // A texture that passes from the old engine to the new owner under a probe: same number (1), still not the same claim.
  reset(1, 0, 0);
  h = make(1);
  tx[0].copy[0] ^= 1;
  g_after_probe = change_owner;
  t = step(h);
  CHECK(t.raced == PARTS && !suspects(&t), "owner change: raced %llu suspects %llu", U(t.raced), U(suspects(&t)));
  xnHDestroy(h);

  // 5. Both owners are visited, each texture once per round, however unequal the two are and wherever their handles lie.
  static const int mix[4][3] = {{5, 5, 1}, {2, 40, 0}, {40, 2, 0}, {3, 41, 1}};
  for (int m = 0; m < 4; m++) {
    reset(mix[m][0], mix[m][1], mix[m][2]);
    h = make(2);
    const int round = (ntx + 1) / 2;   // 2 textures a frame
    for (int f = 0; f < round; f++) step(h);
    int missed = 0;
    for (int k = 0; k < ntx; k++) missed += !tx[k].probes;
    for (int f = 0; f < 3 * round; f++) step(h);
    uint32_t lo = ~0u, hi = 0;
    for (int k = 0; k < ntx; k++) { if (tx[k].probes < lo) lo = tx[k].probes; if (tx[k].probes > hi) hi = tx[k].probes; }
    CHECK(!missed && hi - lo <= 1 && lo >= 3, "round robin %d: %d of %d not visited in %d frames, visits %u..%u", m, missed, ntx, round, lo, hi);
    xnHDestroy(h);
  }

  // 6. What was not compared is counted: a texture without jobs, more jobs than H takes, and NaNs by the format.
  reset(0, 1, 0);
  h = make(1);
  g_njobs = 0;
  t = step(h);
  CHECK(!t.parts && !t.skip_ring && g_check.no_jobs >= 1, "no jobs: parts %llu no_jobs %llu", U(t.parts), U(g_check.no_jobs));
  g_njobs = 512;
  t = step(h);
  CHECK(t.parts == PARTS / 2 && g_check.cut_jobs == 1, "512 jobs: parts %llu cut_jobs %llu", U(t.parts), U(g_check.cut_jobs));
  xnHDestroy(h);
  reset(0, 1, 0);
  h = make(1);
  tx[0].format = RG11B10F;
  memcpy(tx[0].guest, (uint32_t[]){0x7ffu}, 4);   // a red NaN, and what the GPU makes of it
  memcpy(tx[0].copy, (uint32_t[]){0x7e0u}, 4);
  t = step(h);
  CHECK(t.nan_canon == 1 && !suspects(&t), "NaN: canon %llu suspects %llu", U(t.nan_canon), U(suspects(&t)));
  xnHDestroy(h);

  // 7. Check when the memory line is due and what it says.
  CHECK(xnTmGateEvery(NULL, "5") == 0 && xnTmGateEvery("0", NULL) == 0 && xnTmGateEvery("1", NULL) == 30 &&
        xnTmGateEvery("1", "5") == 5 && xnTmGateEvery("2", NULL) == 30 && xnTmGateEvery("2", "5") == 5 && xnTmGateEvery("3", NULL) == 30 && xnTmGateEvery("4", NULL) == 0 && xnTmGateEvery("1", "x") == 30, "frames between two memory lines");
  const XnTmGate g = {4711, 25ull << 30, 6236ull << 20, 4096ull << 20, 12.34};
  g_stats = (XnTmStats){.live_bytes = 5000ull << 20, .dead_bytes = (2048ull << 20) + (1u << 19), .releases = 321, .refilled = 3ull << 20,
                        .converted = 9ull << 20, .wasted = 1u << 20, .late = 2, .bad_use = 1};
  char line[512];
  xnTmGateFormat(line, sizeof line, &g, &g_stats);
  printf("%s\n", line);
  CHECK(!strcmp(line, "[MEMGATE] f3d=4711 mtl=25600.0 tex_live=5000.0 tex_dead=2048.5 tex_pool=6236.0 title_used=4096.0 released=321 "
                      "refilled=3.0 conv=9.0 wasted=1.0 wait_ms=12.3 late=2 bad_use=1"), "the memory line changed");

  // 8. The [TM_LEVELS] line: sums and one entry for each frame, and an empty line afterwards.
  XnTmLevelsLine lv = {0};
  const XnTmLevels lf = {.textures = 13000, .whole = 9ull << 30, .named = 7ull << 30, .paged = 4ull << 30, .above = 12, .empty_textures = 3, .empty = 1u << 20,
                         .partly = 5, .mixed = 2, .mixed_bytes = 1u << 19, .finer = 2, .coarser = 1, .kept_bytes = 3072, .kept_pieces = 4, .came_bytes = 1u << 20,
                         .begun = 6, .begun_bytes = 1u << 20, .ended = 7, .looked = 20};
  xnTmLevelsAdd(&lv, &lf, 0.25);
  xnTmLevelsAdd(&lv, &lf, 0.5);
  char big[2048];
  int len = xnTmLevelsFormat(big, sizeof big, 4711, &lv);
  printf("%s\n", big);
  CHECK(!strcmp(big, "[TM_LEVELS] f3d=4711 paged=4096.0 named=7168.0 whole=9216.0 textures=13000 above=12 empty=3/1.0 partly=5 "
                     "mixed=2/0.5 finer=4 coarser=2 kept=0.01 pieces=8 came=2.0 begun=12/2.0 ended=14 looked=40 ms=0.75 max_ms=0.500 left_out=0 "
                     "frame_changes=3,3 frame_kept_kib=3,3 frame_pieces=4,4") && len == (int)strlen(big), "the levels line changed");
  CHECK(!lv.n && !lv.now.finer && lv.ms == 0, "the line was not emptied");
  XnTmLevels huge;
  memset(&huge, 0xff, sizeof huge);
  for (int f = 0; f < 32; f++) xnTmLevelsAdd(&lv, &huge, 1000);
  CHECK(lv.n == 30 && lv.left_out == 2, "frames %u, left out %u", lv.n, lv.left_out);
  len = xnTmLevelsFormat(big, sizeof big, UINT64_MAX, &lv);
  CHECK(len < (int)sizeof big, "the longest line has %d characters", len);
  char cut[300];
  for (int f = 0; f < 30; f++) xnTmLevelsAdd(&lv, &huge, 1000);
  xnTmLevelsFormat(cut, sizeof cut, 1, &lv);
  CHECK(strlen(cut) < sizeof cut, "a short buffer");

  // Not checks: two limits of xn_h.c, measured.
  reset(9, 1, 0);
  h = make(8);
  for (int fr = 0; fr < 500; fr++) {
    for (int k = 0; k < 9; k++) xnHNoteSettled(h, tx[k].handle);   // the old engine converts 9 textures every frame
    step(h);
  }
  printf("limit: with 9 settled textures a frame and 8 probes, the round robin looked at the new copy %u times in 500 frames\n", tx[9].probes);
  xnHDestroy(h);
  reset(0, 1, 0);
  h = make(1);
  tx[0].guest[0] ^= 1;
  step(h);
  tx[0].guest[0] ^= 1;
  t = step(h);
  printf("limit: a copy that was wrong for one frame while claimed: %llu suspects, %llu confirmed\n", U(suspects(&t)), U(confirmed(&t)));
  xnHDestroy(h);

  free(g_ring);
  printf("test_tm_check: %s (%d failures)\n", fails ? "FAIL" : "pass", fails);
  return fails != 0;
}
