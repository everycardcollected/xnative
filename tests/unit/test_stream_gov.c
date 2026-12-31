// The governor of the game's streaming pool under memory pressure (xn_stream_gov.h). CPU only.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "xn_stream_gov.h"

static uint32_t apply_drop_table(const uint8_t tbl[5][3], uint32_t base_band, uint32_t pressure_level) {
  if (base_band > 3u) base_band = 3u;
  if (pressure_level > 4u) pressure_level = 4u;
  const uint32_t bucket = (base_band <= 1u) ? 0u : (base_band == 2u ? 1u : 2u);
  const uint32_t drop = tbl[pressure_level][bucket];
  return (base_band > drop) ? (base_band - drop) : 0u;
}

// Returns 0 if the 5x4 drop table keeps the rules: 1) it never rises over the pressure levels L0..L4 in any base band 0..3; 2) neighbouring levels
// always differ (so L2 != L3); 3) it never falls over the base bands 0..3 within a level; 4) the nearest band 3 keeps 3 at L0..L3 and drops by at
// most 1 at L4 (>= 2).
static int check_drop_matrix_invariants(uint32_t m[5][4], const char **why_out) {
  for (uint32_t lvl = 0; lvl < 5; lvl++) {
    for (uint32_t b = 0; b < 3; b++) {
      if (m[lvl][b] > m[lvl][b + 1]) {
        if (why_out) *why_out = "non-monotonic across base_band";
        return 1;
      }
    }
  }
  for (uint32_t lvl = 0; lvl < 4; lvl++) {
    int any_strict_drop = 0;
    for (uint32_t b = 0; b < 4; b++) {
      if (m[lvl + 1][b] > m[lvl][b]) {
        if (why_out) *why_out = "non-monotonic pressure escalation";
        return 1;
      }
      if (m[lvl + 1][b] < m[lvl][b]) any_strict_drop = 1;
    }
    if (!any_strict_drop) {
      if (why_out) *why_out = "adjacent pressure levels identical (e.g. L2 == L3)";
      return 1;
    }
  }
  for (uint32_t lvl = 0; lvl <= 3; lvl++) {
    if (m[lvl][3] != 3u) {
      if (why_out) *why_out = "near/hero band 3 not preserved at L0..L3";
      return 1;
    }
  }
  if (m[4][3] < 2u) {
    if (why_out) *why_out = "near/hero band 3 dropped by more than 1 at L4";
    return 1;
  }
  return 0;
}

static int run_neg_controls(void) {
  // Fault 1: L2 and L3 are the same ({1,1,0} and {2,1,0} both give {0,0,1,3}).
  static const uint8_t kBuggyL2EqL3[5][3] = {
    {0u, 0u, 0u}, {1u, 0u, 0u}, {1u, 1u, 0u}, {2u, 1u, 0u}, {2u, 2u, 1u},
  };
  // Fault 2: a step back (L3 gives band 2 more than L2).
  static const uint8_t kBuggyNonMono[5][3] = {
    {0u, 0u, 0u}, {1u, 0u, 0u}, {1u, 2u, 0u}, {1u, 1u, 0u}, {1u, 2u, 1u},
  };
  // Fault 3: the nearest band 3 drops already at L2.
  static const uint8_t kBuggyHeroDrop[5][3] = {
    {0u, 0u, 0u}, {1u, 0u, 0u}, {1u, 1u, 1u}, {1u, 2u, 1u}, {1u, 2u, 2u},
  };
  const uint8_t (*mutants[3])[3] = { kBuggyL2EqL3, kBuggyNonMono, kBuggyHeroDrop };
  const char *names[3] = { "L2==L3 collision", "non-monotonic pressure", "premature hero drop" };
  int caught = 0;
  for (int k = 0; k < 3; k++) {
    uint32_t mat[5][4];
    for (uint32_t lvl = 0; lvl < 5; lvl++)
      for (uint32_t b = 0; b < 4; b++)
        mat[lvl][b] = apply_drop_table(mutants[k], b, lvl);
    const char *why = NULL;
    if (check_drop_matrix_invariants(mat, &why) != 0) {
      printf("  [neg %d] caught %s: %s\n", k + 1, names[k], why ? why : "failed");
      caught++;
    } else {
      fprintf(stderr, "  [neg %d] MISSED %s!\n", k + 1, names[k]);
    }
  }
  if (caught == 3) {
    printf("test_stream_gov --neg: NEG CONTROL DETECTED ALL 3/3\n");
    return 1;
  }
  printf("test_stream_gov --neg: ONLY %d/3 DETECTED\n", caught);
  return 0;
}

#define EQ(a, b) do { \
  uint64_t _a = (uint64_t)(a), _b = (uint64_t)(b); \
  if (_a != _b) { \
    fprintf(stderr, "FAIL %s:%d: %s (%llu) != %s (%llu)\n", __FILE__, __LINE__, #a, \
            (unsigned long long)_a, #b, (unsigned long long)_b); \
    return 1; \
  } \
} while (0)

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) {
    return run_neg_controls();
  }
  // 1. Env enable default ON (1), explicit 0 disables.
  EQ(xnStreamGovEnabled(NULL), 1);
  EQ(xnStreamGovEnabled(""), 1);
  EQ(xnStreamGovEnabled("1"), 1);
  EQ(xnStreamGovEnabled("0"), 0);

  // 2. Band threshold math (`d2 * scale` vs thresholds[0..n-1]).
  const float thr[3] = {100.0f, 400.0f, 1600.0f};
  EQ(xnStreamGovBaseBand(50.0f, thr, 3, 1.0f), 3);    // x=50 < 100 -> i=0 -> band 3 (finest)
  EQ(xnStreamGovBaseBand(100.0f, thr, 3, 1.0f), 2);   // x=100 not < 100, < 400 -> i=1 -> band 2
  EQ(xnStreamGovBaseBand(200.0f, thr, 3, 2.0f), 1);   // x=400 -> i=2 -> band 1
  EQ(xnStreamGovBaseBand(800.0f, thr, 3, 2.0f), 0);   // x=1600 -> i=3 -> band 0
  EQ(xnStreamGovBaseBand(9999.0f, thr, 3, 1.0f), 0);  // beyond all thresholds -> band 0
  EQ(xnStreamGovBaseBand(50.0f, thr, 0, 1.0f), 3);    // n=0 -> i=0 -> band 3
  EQ(xnStreamGovBaseBand(50.0f, NULL, 3, 1.0f), 3);   // null ptr -> safe fallback band 3
  EQ(xnStreamGovBaseBand(NAN, thr, 3, 1.0f), 0);      // NaN fails `>` -> i=3 -> band 0
  const float thr5[5] = {10.0f, 20.0f, 30.0f, 40.0f, 50.0f};
  EQ(xnStreamGovBaseBand(45.0f, thr5, 5, 1.0f), 0);   // i=4 >= 3 -> band 0

  // 3. The drop table from far to near over all 5 levels x 4 bands (L0..L4 all different).
  static const uint32_t kExpect[5][4] = {
    {0, 1, 2, 3}, // Level 0: (0, 0, 0) full quality
    {0, 0, 2, 3}, // Level 1: (1, 0, 0) far only
    {0, 0, 1, 3}, // Level 2: (1, 1, 0) far + mid -1; near/hero band 3 preserved
    {0, 0, 0, 3}, // Level 3: (1, 2, 0) far + mid clamped; near/hero band 3 preserved
    {0, 0, 0, 2}, // Level 4: (1, 2, 1) emergency; near/hero drops at most 1
  };
  uint32_t actual[5][4];
  for (uint32_t lvl = 0; lvl < 5; lvl++) {
    for (uint32_t band = 0; band < 4; band++) {
      actual[lvl][band] = xnStreamGovApplyDrop(band, lvl);
      EQ(actual[lvl][band], kExpect[lvl][band]);
    }
  }
  const char *inv_why = NULL;
  EQ(check_drop_matrix_invariants(actual, &inv_why), 0);
  // L2 != L3 in the middle band 2, while band 3 stays.
  if (xnStreamGovApplyDrop(2, 2) == xnStreamGovApplyDrop(2, 3)) {
    fprintf(stderr, "FAIL: L2 and L3 must differ on band 2\n");
    return 1;
  }
  EQ(xnStreamGovApplyDrop(99, 99), 2); // clamped safely to (band=3, lvl=4) -> 2

  // 4. The thresholds on a Mac with 48 GiB (rec = 36 GiB and 37.44 GiB): exactly {24.0, 26.0, 28.0, 30.0} GiB with a dead band of 0.75 GiB ({23.25,
  // 25.25, 27.25, 29.25} GiB) and comp {8.0, 11.0, 14.0, 17.0} GiB; Macs with less memory (< 32 GiB ws) stay careful ({41, 44, 47, 51}/72 and comp
  // {4.0, 6.0, 8.5, 11.0} GiB).
  const uint64_t G = 1ull << 30;
  const uint64_t M = 1ull << 20;
  uint64_t up[4] = {0}, comp_up[4] = {0}, db = 0;
  xnStreamGovThresholds(36ull * G, 48ull * G, up, &db);
  EQ(up[0], 24ull * G);
  EQ(up[1], 26ull * G);
  EQ(up[2], 28ull * G);
  EQ(up[3], 30ull * G);
  EQ(db, 768ull * M);
  xnStreamGovCompThresholds(36ull * G, 48ull * G, comp_up);
  EQ(comp_up[0], 8ull * G);
  EQ(comp_up[1], 11ull * G);
  EQ(comp_up[2], 14ull * G);
  EQ(comp_up[3], 17ull * G);

  xnStreamGovThresholds(37440ull * M, 48ull * G, up, &db);
  EQ(up[0], 24ull * G);
  EQ(up[1], 26ull * G);
  EQ(up[2], 28ull * G);
  EQ(up[3], 30ull * G);
  EQ(db, 768ull * M);

  // Conservative scaling on 24 GiB working set (32 GiB Mac -> keeps original conservative ratios + comp).
  xnStreamGovThresholds(24ull * G, 32ull * G, up, &db);
  EQ(up[0], (24ull * G * 41ull) / 72ull);
  EQ(up[3], (24ull * G * 51ull) / 72ull);
  EQ(db, 512ull * M);
  xnStreamGovCompThresholds(24ull * G, 32ull * G, comp_up);
  EQ(comp_up[0], 4ull * G);
  EQ(comp_up[1], 6ull * G);
  EQ(comp_up[2], 8ull * G + 512ull * M);
  EQ(comp_up[3], 11ull * G);

  // 5. Fast step-up & slow (12s dead-banded) calm-down hysteresis across all 5 signals on 48 GiB Mac.
  XnStreamGov gov = {0};
  const uint64_t phys = 48ull * G, rec = 36ull * G;
  const uint64_t S = 1000000000ull;

  // Healthy driving headroom (mtl=19.04..23.5 GiB, avail=6.04 GiB, comp=4.24..7.5 GiB, gcomp=0, vm=normal) -> level 0.
  EQ(xnStreamGovStep(&gov, 1 * S, 19 * G, rec, phys, 6 * G, 4 * G + 256 * M, 0, 1), 0);
  EQ(xnStreamGovStep(&gov, 1 * S + 1, 22 * G, rec, phys, 6 * G, 7 * G + 512 * M, 0, 1), 0);
  EQ(xnStreamGovStep(&gov, 1 * S + 2, 23 * G + 512 * M, rec, phys, 6 * G, 7 * G + 512 * M, 0, 1), 0);
  // Signal 1 (Metal): 24.0 -> L1, 26.0 -> L2, 28.0 -> L3, 30.0 -> L4.
  EQ(xnStreamGovStep(&gov, 2 * S, 24 * G, rec, phys, 8 * G, 1 * G, 0, 1), 1);
  EQ(xnStreamGovStep(&gov, 3 * S, 26 * G, rec, phys, 8 * G, 1 * G, 0, 1), 2);
  EQ(xnStreamGovStep(&gov, 4 * S, 28 * G, rec, phys, 8 * G, 1 * G, 0, 1), 3);
  EQ(xnStreamGovStep(&gov, 5 * S, 30 * G, rec, phys, 8 * G, 1 * G, 0, 1), 4);

  // Inside Metal dead-band (mtl=29.5 GiB >= 29.25 GiB): must not calm down even after 30s.
  EQ(xnStreamGovStep(&gov, 6 * S, 29 * G + 512 * M, rec, phys, 8 * G, 1 * G, 0, 1), 4);
  EQ(xnStreamGovStep(&gov, 36 * S, 29 * G + 512 * M, rec, phys, 8 * G, 1 * G, 0, 1), 4);

  // Clear all 5 dead-bands completely (mtl=22 GiB < 23.25 GiB, avail=8 GiB, comp=1 GiB, gcomp=0, vm=normal):
  // starts calm timer at t=40s, stays 4 at t=51s (< 12s), drops 4->3 at t=52s.
  EQ(xnStreamGovStep(&gov, 40 * S, 22 * G, rec, phys, 8 * G, 1 * G, 0, 1), 4);
  EQ(xnStreamGovStep(&gov, 51 * S, 22 * G, rec, phys, 8 * G, 1 * G, 0, 1), 4);
  EQ(xnStreamGovStep(&gov, 52 * S, 22 * G, rec, phys, 8 * G, 1 * G, 0, 1), 3);
  // Next step-down 3->2 at t=64s, 2->1 at t=76s, 1->0 at t=88s.
  EQ(xnStreamGovStep(&gov, 63 * S, 22 * G, rec, phys, 8 * G, 1 * G, 0, 1), 3);
  EQ(xnStreamGovStep(&gov, 64 * S, 22 * G, rec, phys, 8 * G, 1 * G, 0, 1), 2);
  EQ(xnStreamGovStep(&gov, 76 * S, 22 * G, rec, phys, 8 * G, 1 * G, 0, 1), 1);
  EQ(xnStreamGovStep(&gov, 88 * S, 22 * G, rec, phys, 8 * G, 1 * G, 0, 1), 0);

  // Signal 2 (host_avail): up {4.0, 2.5, 1.5, 0.8} GiB, down {5.0, 3.2, 2.0, 1.2} GiB.
  EQ(xnStreamGovStep(&gov, 100 * S, 10 * G, rec, phys, 4 * G - 1, 0, 0, 1), 1);
  EQ(xnStreamGovStep(&gov, 101 * S, 10 * G, rec, phys, (25 * G) / 10 - 1, 0, 0, 1), 2);
  EQ(xnStreamGovStep(&gov, 102 * S, 10 * G, rec, phys, (15 * G) / 10 - 1, 0, 0, 1), 3);
  EQ(xnStreamGovStep(&gov, 103 * S, 10 * G, rec, phys, (8 * G) / 10 - 1, 0, 0, 1), 4);
  // Dead-band hold at L4: avail = 1.0 GiB (< 1.2 GiB) must hold L4 indefinitely.
  EQ(xnStreamGovStep(&gov, 110 * S, 10 * G, rec, phys, 1 * G, 0, 0, 1), 4);
  EQ(xnStreamGovStep(&gov, 140 * S, 10 * G, rec, phys, 1 * G, 0, 0, 1), 4);
  // Clear L4 dead-band (avail = 1.3 GiB >= 1.2 GiB) -> steps 4->3 after 12s, then holds L3 (1.3 < 2.0 GiB).
  EQ(xnStreamGovStep(&gov, 150 * S, 10 * G, rec, phys, (13 * G) / 10, 0, 0, 1), 4);
  EQ(xnStreamGovStep(&gov, 162 * S, 10 * G, rec, phys, (13 * G) / 10, 0, 0, 1), 3);
  EQ(xnStreamGovStep(&gov, 200 * S, 10 * G, rec, phys, (19 * G) / 10, 0, 0, 1), 3);
  // Reset back to 0 cleanly.
  gov = (XnStreamGov){0};

  // Signal 3 (the system's memory compressor, `comp_bytes`) on a Mac with 48 GiB: up at {8.0, 11.0, 14.0, 17.0} GiB, down again below kCompUp[idx].
  EQ(xnStreamGovStep(&gov, 299 * S, 10 * G, rec, phys, 8 * G, 7 * G + 512 * M, 0, 1), 0);
  EQ(xnStreamGovStep(&gov, 300 * S, 10 * G, rec, phys, 8 * G, 8 * G, 0, 1), 1);
  EQ(xnStreamGovStep(&gov, 301 * S, 10 * G, rec, phys, 8 * G, 11 * G, 0, 1), 2);
  EQ(xnStreamGovStep(&gov, 302 * S, 10 * G, rec, phys, 8 * G, 14 * G, 0, 1), 3);
  EQ(xnStreamGovStep(&gov, 303 * S, 10 * G, rec, phys, 8 * G, 17 * G, 0, 1), 4);
  // Below L4 threshold (comp = 15.5 GiB < 17.0 GiB) -> steps 4->3 after 12s, then holds L3 (15.5 >= 14.0 GiB).
  EQ(xnStreamGovStep(&gov, 310 * S, 10 * G, rec, phys, 8 * G, 15 * G + 512 * M, 0, 1), 4);
  EQ(xnStreamGovStep(&gov, 322 * S, 10 * G, rec, phys, 8 * G, 15 * G + 512 * M, 0, 1), 3);
  EQ(xnStreamGovStep(&gov, 340 * S, 10 * G, rec, phys, 8 * G, 15 * G + 512 * M, 0, 1), 3);
  // Cold guest pages at 12.5 GiB (< 14.0 GiB, L3's threshold) must let L3 go to L2 after 12s.
  EQ(xnStreamGovStep(&gov, 350 * S, 10 * G, rec, phys, 8 * G, 12 * G + 512 * M, 0, 1), 3);
  EQ(xnStreamGovStep(&gov, 362 * S, 10 * G, rec, phys, 8 * G, 12 * G + 512 * M, 0, 1), 2);
  // Holds L2 while comp = 12.5 GiB (>= 11.0 GiB), then steps 2->1 once comp < 11.0 GiB.
  EQ(xnStreamGovStep(&gov, 400 * S, 10 * G, rec, phys, 8 * G, 12 * G + 512 * M, 0, 1), 2);
  EQ(xnStreamGovStep(&gov, 410 * S, 10 * G, rec, phys, 8 * G, 9 * G, 0, 1), 2);
  EQ(xnStreamGovStep(&gov, 422 * S, 10 * G, rec, phys, 8 * G, 9 * G, 0, 1), 1);
  gov = (XnStreamGov){0};

  // Signal 3b: Smaller-RAM Mac (32 GiB phys / 24 GiB rec) keeps conservative comp thresholds {4.0, 6.0, 8.5, 11.0} GiB.
  EQ(xnStreamGovStep(&gov, 430 * S, 10 * G, 24 * G, 32 * G, 8 * G, 4 * G, 0, 1), 1);
  EQ(xnStreamGovStep(&gov, 431 * S, 10 * G, 24 * G, 32 * G, 8 * G, 6 * G, 0, 1), 2);
  EQ(xnStreamGovStep(&gov, 432 * S, 10 * G, 24 * G, 32 * G, 8 * G, 8 * G + 512 * M, 0, 1), 3);
  EQ(xnStreamGovStep(&gov, 433 * S, 10 * G, 24 * G, 32 * G, 8 * G, 11 * G, 0, 1), 4);
  gov = (XnStreamGov){0};

  // Signal 4 (graphics compressed `gfx_comp_bytes`): up {0.25, 0.75, 1.50, 2.25} GiB, down {0.10, 0.40, 0.90, 1.60} GiB.
  EQ(xnStreamGovStep(&gov, 500 * S, 10 * G, rec, phys, 8 * G, 0, 256 * M, 1), 1);
  EQ(xnStreamGovStep(&gov, 501 * S, 10 * G, rec, phys, 8 * G, 0, 768 * M, 1), 2);
  EQ(xnStreamGovStep(&gov, 502 * S, 10 * G, rec, phys, 8 * G, 0, 1536 * M, 1), 3);
  EQ(xnStreamGovStep(&gov, 503 * S, 10 * G, rec, phys, 8 * G, 0, 2304 * M, 1), 4);
  // Dead-band hold at L4: gcomp = 1.7 GiB (>= 1.60 GiB) holds L4 indefinitely.
  EQ(xnStreamGovStep(&gov, 510 * S, 10 * G, rec, phys, 8 * G, 0, (17 * G) / 10, 1), 4);
  EQ(xnStreamGovStep(&gov, 540 * S, 10 * G, rec, phys, 8 * G, 0, (17 * G) / 10, 1), 4);
  // Clear L4 dead-band (gcomp = 1.4 GiB < 1.60 GiB) -> steps 4->3 after 12s, holds L3 (1.4 >= 0.90 GiB).
  EQ(xnStreamGovStep(&gov, 550 * S, 10 * G, rec, phys, 8 * G, 0, (14 * G) / 10, 1), 4);
  EQ(xnStreamGovStep(&gov, 562 * S, 10 * G, rec, phys, 8 * G, 0, (14 * G) / 10, 1), 3);
  EQ(xnStreamGovStep(&gov, 590 * S, 10 * G, rec, phys, 8 * G, 0, (95 * G) / 100, 1), 3);
  // Clear all the way down to L0 with gcomp = 0.05 GiB (< 0.10 GiB).
  EQ(xnStreamGovStep(&gov, 600 * S, 10 * G, rec, phys, 8 * G, 0, 50 * M, 1), 3);
  EQ(xnStreamGovStep(&gov, 612 * S, 10 * G, rec, phys, 8 * G, 0, 50 * M, 1), 2);
  EQ(xnStreamGovStep(&gov, 624 * S, 10 * G, rec, phys, 8 * G, 0, 50 * M, 1), 1);
  EQ(xnStreamGovStep(&gov, 636 * S, 10 * G, rec, phys, 8 * G, 0, 50 * M, 1), 0);

  // Signal 5 (VM pressure): WARN(2) -> level 1, CRITICAL(4) -> level 3; stays >= 3 while CRITICAL persists.
  EQ(xnStreamGovStep(&gov, 700 * S, 10 * G, rec, phys, 8 * G, 0, 0, 2), 1);
  EQ(xnStreamGovStep(&gov, 701 * S, 10 * G, rec, phys, 8 * G, 0, 0, 4), 3);
  EQ(xnStreamGovStep(&gov, 730 * S, 10 * G, rec, phys, 8 * G, 0, 0, 4), 3);

  printf("test_stream_gov: OK\n");
  return 0;
}
