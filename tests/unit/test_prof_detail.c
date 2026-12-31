// Src/exec/exec_prof_detail.h ([MSC_PS_MISS] table) against a brute-force oracle. Pure CPU.
//   test_prof_detail          all checks; prints PASS and exits 0
//   test_prof_detail --neg    runs each check against a deliberately broken variant (the mutant must be caught);
//                             prints "NEG CONTROL DETECTED n/n" and exits 1 when every mutant is caught
#include "exec_prof_detail.h"
#include "xn_prof.h"   // XnProfTexConvDelivered (static inline; nothing linked)
#include <stdio.h>
#include <math.h>

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { if (!g_quiet) { fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } g_fail++; } } while (0)
static int g_quiet;
static uint64_t g_rng = 0x59b59b59bull;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)g_rng; }

// Faults (--neg): 1 the key of a pixel shader miss ignores the reason; 2 tex_conv counts what texSync returned (all that was queued).
static int g_mut;

// [MSC_PS_MISS]
typedef struct { uint32_t key32, pipe, reason; uint64_t n; } RefMiss;
static void note_mut(XnPsMissTab *t, uint32_t k, uint32_t p, uint32_t r) { xn_psmiss_note(t, k, p, g_mut == 1 ? 0u : r); }
static int ref_before(const RefMiss *a, const RefMiss *b) {
  if (a->n != b->n) return a->n > b->n;
  if (a->key32 != b->key32) return a->key32 < b->key32;
  if (a->pipe != b->pipe) return a->pipe < b->pipe;
  return a->reason < b->reason;
}
static void test_psmiss(void) {
  for (int round = 0; round < 40; round++) {
    static XnPsMissTab t;
    memset(&t, 0, sizeof t);
    RefMiss ref[600]; uint32_t nref = 0; uint64_t total = 0;
    const uint32_t distinct = round < 30 ? 1u + rnd() % 200u : 300u + rnd() % 200u;   // > CAP: overflow rounds
    RefMiss pool[600];
    for (uint32_t i = 0; i < distinct; i++)
      pool[i] = (RefMiss){0x14412774u ^ (rnd() % 64u), 1000u + rnd() % 8u, (uint32_t[]){7u, 8u, 10u, 6u}[rnd() % 4u], 0};
    const uint32_t notes = 1u + rnd() % 20000u;
    for (uint32_t i = 0; i < notes; i++) {
      const RefMiss *p = &pool[(rnd() % distinct + rnd() % distinct) / 2u];   // skewed
      note_mut(&t, p->key32, p->pipe, p->reason);
      total++;
      uint32_t j = 0;
      while (j < nref && !(ref[j].key32 == p->key32 && ref[j].pipe == p->pipe && ref[j].reason == p->reason)) j++;
      if (j == nref) ref[nref++] = (RefMiss){p->key32, p->pipe, p->reason, 0};
      ref[j].n++;
    }
    CHECK(t.total == total, "total %llu != %llu", (unsigned long long)t.total, (unsigned long long)total);
    uint64_t sum = t.dropped;
    for (uint32_t i = 0; i < XN_PSMISS_CAP; i++) sum += t.e[i].n;
    CHECK(sum == total, "attributed+dropped %llu != total %llu", (unsigned long long)sum, (unsigned long long)total);
    if (nref <= XN_PSMISS_CAP) {
      CHECK(t.dropped == 0u && t.used == nref, "dropped=%llu used=%u nref=%u", (unsigned long long)t.dropped, t.used, nref);
      // every (key, pipe, reason) count is exact
      for (uint32_t j = 0; j < nref; j++) {
        uint64_t got = 0;
        for (uint32_t i = 0; i < XN_PSMISS_CAP; i++)
          if (t.e[i].n && t.e[i].key32 == ref[j].key32 && t.e[i].pipe == ref[j].pipe && t.e[i].reason == ref[j].reason) got += t.e[i].n;
        CHECK(got == ref[j].n, "count key=%08x pipe=%u reason=%u got %llu want %llu", ref[j].key32, ref[j].pipe,
              ref[j].reason, (unsigned long long)got, (unsigned long long)ref[j].n);
      }
      // top-32 equals the brute-force ranking
      for (uint32_t a = 0; a < nref; a++)
        for (uint32_t b = a + 1u; b < nref; b++)
          if (ref_before(&ref[b], &ref[a])) { RefMiss x = ref[a]; ref[a] = ref[b]; ref[b] = x; }
      uint32_t idx[XN_PSMISS_TOP];
      const uint32_t nt = xn_psmiss_top(&t, idx, XN_PSMISS_TOP);
      CHECK(nt == (nref < XN_PSMISS_TOP ? nref : XN_PSMISS_TOP), "top n %u", nt);
      for (uint32_t k = 0; k < nt && k < nref; k++) {
        const XnPsMissEnt *e = &t.e[idx[k]];
        CHECK(e->key32 == ref[k].key32 && e->pipe == ref[k].pipe && e->reason == ref[k].reason && e->n == ref[k].n,
              "top[%u] %08x/%u/%u n=%llu want %08x/%u/%u n=%llu", k, e->key32, e->pipe, e->reason,
              (unsigned long long)e->n, ref[k].key32, ref[k].pipe, ref[k].reason, (unsigned long long)ref[k].n);
      }
    } else {
      CHECK(t.used == XN_PSMISS_CAP || t.dropped == 0u, "overflow used=%u", t.used);
    }
  }
}

// [FRAME_PROF] tex_conv jobs = jobs delivered. texSync's deliver() hands out min(queued, max) jobs and returns `queued`, the number before that
// limit; sync_tex_all (gfx_queue.c) calls it again while that is > CHUNK. This model is that loop, with jobs that may arrive between calls. The
// profiler must add up exactly what was handed out.
static uint32_t texconv_count_mut(uint32_t queued, uint32_t max) {
  return g_mut == 2 ? queued : xnProfTexConvDelivered(queued, max);
}
static uint64_t model_sync_tex_all(uint32_t first, const uint32_t *arrive, uint32_t narrive, uint32_t chunk,
                                   uint64_t *delivered) {
  uint64_t q = first, prof = 0;
  *delivered = 0;
  for (uint32_t call = 0;; call++) {
    if (call && call - 1u < narrive) q += arrive[call - 1u];   // appended by the next texSync's jobs_of_changes
    const uint32_t nj = (uint32_t)q;                             // deliver() returns `all`
    const uint32_t n = nj < chunk ? nj : chunk;
    q -= n;
    *delivered += n;
    if (nj) prof += texconv_count_mut(nj, chunk);                // texSync: xnProfAddTexConv(dt, ...)
    if (!nj || nj <= chunk) break;                               // sync_tex_all: `if (nj <= CHUNK) break;`
  }
  return prof;
}
static void test_texconv_count(void) {
  uint64_t del = 0;
  // 5,000 queued at 2,048 a call = 2,048 + 2,048 + 904 delivered
  CHECK(model_sync_tex_all(5000u, NULL, 0, 2048u, &del) == 5000u && del == 5000u, "5000 jobs counted as %llu",
        (unsigned long long)model_sync_tex_all(5000u, NULL, 0, 2048u, &del));
  // adding up `queued` instead gives 5,000 + 2,952 + 904 = 8,856
  {
    const int sv = g_mut;
    g_mut = 2;
    const uint64_t old = model_sync_tex_all(5000u, NULL, 0, 2048u, &del);
    g_mut = sv;
    CHECK(old == 8856u && del == 5000u, "pre-fix formula: %llu for %llu delivered (want 8856 for 5000)",
          (unsigned long long)old, (unsigned long long)del);
  }
  CHECK(xnProfTexConvDelivered(5000u, 2048u) == 2048u && xnProfTexConvDelivered(2952u, 2048u) == 2048u &&
        xnProfTexConvDelivered(904u, 2048u) == 904u, "delivered per chunk");
  // edges: empty, exactly one chunk, one over
  CHECK(model_sync_tex_all(0u, NULL, 0, 2048u, &del) == 0u && del == 0u, "empty");
  CHECK(model_sync_tex_all(2048u, NULL, 0, 2048u, &del) == 2048u && del == 2048u, "one full chunk");
  CHECK(model_sync_tex_all(2049u, NULL, 0, 2048u, &del) == 2049u && del == 2049u, "one over a chunk");
  // random queues and arrivals: profiled == delivered, every time
  for (int round = 0; round < 2000; round++) {
    uint32_t arrive[8];
    const uint32_t na = rnd() % 9u;
    for (uint32_t i = 0; i < na; i++) arrive[i] = rnd() % 3000u;
    const uint32_t chunk = (round & 1) ? 2048u : 1u + rnd() % 4096u;
    const uint32_t first = rnd() % 20000u;
    const uint64_t prof = model_sync_tex_all(first, arrive, na, chunk, &del);
    CHECK(prof == del, "round %d: profiled %llu != delivered %llu (first=%u chunk=%u)", round, (unsigned long long)prof,
          (unsigned long long)del, first, chunk);
  }
}

static int run_all(void) {
  g_fail = 0; g_rng = 0x59b59b59bull;
  test_psmiss();
  test_texconv_count();
  return g_fail;
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    static const char *const what[] = {"", "PS miss key without reason", "tex_conv counts queued jobs"};
    int det = 0;
    g_quiet = 1;
    for (g_mut = 1; g_mut <= 2; g_mut++) {
      const int f = run_all();
      printf("NEG %d (%s): %s\n", g_mut, what[g_mut], f ? "DETECTED" : "MISSED");
      det += f ? 1 : 0;
    }
    printf("NEG CONTROL DETECTED %d/2\n", det);
    return det == 2 ? 1 : 0;
  }
  const int f = run_all();
  if (f) { printf("FAIL (%d)\n", f); return 1; }
  printf("PASS test_prof_detail (psmiss 40 rounds, tex_conv delivered 2000 rounds)\n");
  return 0;
}
