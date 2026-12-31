// Check TLAS refits and overlapping work against independent D3D12 and Metal rules.
// With --neg the test must detect every EXEC_RT_TNEG_* fault.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static uint32_t g_neg, g_fail, g_checks;
#define EXEC_RT_TRIM_NEG(bit) ((g_neg & (bit)) != 0u)
#include "exec_rt_prebuild.h"

#define CHECK(cond, ...)                                                   \
  do {                                                                     \
    g_checks++;                                                            \
    if (!(cond)) {                                                         \
      if (g_fail++ < 8u && !g_neg) {                                       \
        printf("FAIL %s:%d: ", __FILE__, __LINE__);                        \
        printf(__VA_ARGS__);                                               \
        printf("\n");                                                      \
      }                                                                    \
    }                                                                      \
  } while (0)

enum {
  AU = EXEC_RT_BUILD_ALLOW_UPDATE, AC = EXEC_RT_BUILD_ALLOW_COMPACTION, FT = EXEC_RT_BUILD_PREFER_FAST_TRACE,
  FB = EXEC_RT_BUILD_PREFER_FAST_BUILD, MM = EXEC_RT_BUILD_MINIMIZE_MEMORY, PU = EXEC_RT_BUILD_PERFORM_UPDATE
};

// Independent oracle. A native refit of a full guest build is allowed when:
//  - the instance count is the one the source was built with (instanceCount == count, no padded capacity),
//  - no PERFORM_UPDATE (guest update path), ALLOW_COMPACTION, MINIMIZE_MEMORY or unknown bit,
//  - not both PREFER_FAST_TRACE and PREFER_FAST_BUILD (invalid D3D12 combination),
//  - narrow (wide = 0): no ALLOW_UPDATE and no PREFER_FAST_BUILD either,
//  - at least 64 instances, same flags as the source build, fewer than 31 native refits since the last build.
static int oracleEligible(uint32_t flags, uint32_t count, int wide) {
  if (count < 64u || (flags & ~63u) || (flags & (AC | MM | PU)) || ((flags & FT) && (flags & FB))) return 0;
  return wide || !(flags & (AU | FB));
}
static int oracleReuse(uint32_t f, uint32_t n, uint32_t pf, uint32_t pn, uint32_t age, int wide) {
  return oracleEligible(f, n, wide) && f == pf && n == pn && age < 31u;
}

// Reference rules with wide refits disabled.
static int oldRefittable(uint32_t flags, uint32_t count) {
  return count >= 64 && (flags == 0 || flags == EXEC_RT_BUILD_PREFER_FAST_TRACE);
}
static int oldReuse(uint32_t flags, uint32_t count, uint32_t priorFlags, uint32_t priorCount, uint32_t sinceBuild) {
  return oldRefittable(flags, count) && flags == priorFlags && count == priorCount && sinceBuild < 31;
}

static const uint32_t kCounts[] = {0u, 1u, 63u, 64u, 65u, 731u, 4096u, 4097u, 1u << 20};
static const uint32_t kAges[] = {0u, 1u, 30u, 31u, 32u, UINT32_MAX};
#define N(a) (sizeof(a) / sizeof((a)[0]))

static void tFlagsMatrix(void) {
  for (int wide = 0; wide < 2; ++wide)
    for (uint32_t f = 0; f < 256u; ++f)
      for (size_t c = 0; c < N(kCounts); ++c) {
        uint32_t n = kCounts[c];
        int got = execRtTlasRefittableW(f, n, wide);
        CHECK(got == oracleEligible(f, n, wide), "refittable flags=0x%x count=%u wide=%d got=%d", f, n, wide, got);
        if (!wide) CHECK(got == oldRefittable(f, n), "wide=0 differs from baseline flags=0x%x count=%u", f, n);
        // Refit usage of a native TLAS: the guest's ALLOW_UPDATE, or our own refittable full build.
        int usage = execRtTlasRefitUsageW(f, n, wide);
        CHECK(usage == ((f & AU) != 0u || oracleEligible(f, n, wide)), "refit usage flags=0x%x count=%u", f, n);
        if (!wide) CHECK(usage == ((f & AU) != 0u || oldRefittable(f, n)), "wide=0 usage differs flags=0x%x", f);
      }
  const uint32_t odd[] = {1u << 6, 1u << 7, 1u << 31, UINT32_MAX, AU | (1u << 9)};
  for (int wide = 0; wide < 2; ++wide)
    for (size_t i = 0; i < N(odd); ++i)
      CHECK(!execRtTlasRefittableW(odd[i], 4096u, wide), "unknown bits 0x%x accepted wide=%d", odd[i], wide);
}

static void tReuseMatrix(void) {
  uint64_t yes = 0;
  for (int wide = 0; wide < 2; ++wide)
    for (uint32_t f = 0; f < 128u; ++f) {
      const uint32_t priors[] = {f, f ^ AU, f ^ FT, f ^ FB, f ^ PU, f ^ AC, 0u, UINT32_MAX};
      for (size_t p = 0; p < N(priors); ++p)
        for (size_t c = 0; c < N(kCounts); ++c) {
          uint32_t n = kCounts[c];
          const uint32_t pcounts[] = {n, n + 1u, n - 1u, 0u, 1u << 20};
          for (size_t q = 0; q < N(pcounts); ++q)
            for (size_t a = 0; a < N(kAges); ++a) {
              uint32_t pf = priors[p], pn = pcounts[q], age = kAges[a];
              int got = execRtTlasReuseW(f, n, pf, pn, age, wide);
              int want = oracleReuse(f, n, pf, pn, age, wide);
              CHECK(got == want, "reuse f=0x%x n=%u pf=0x%x pn=%u age=%u wide=%d got=%d", f, n, pf, pn, age, wide, got);
              if (!wide) CHECK(got == oldReuse(f, n, pf, pn, age), "wide=0 reuse differs from baseline f=0x%x", f);
              // Never refit a source built without Refit usage (the source was built with (pf, pn) and this wide).
              if (got) CHECK(execRtTlasRefitUsageW(pf, pn, wide), "refit of a non-refittable source pf=0x%x pn=%u", pf, pn);
              // PERFORM_UPDATE is the guest's own path, never a native refit.
              if (f & PU) CHECK(!got, "native refit on PERFORM_UPDATE f=0x%x", f);
              yes += got != 0;
            }
        }
    }
  CHECK(yes >= 200u, "reuse coverage %llu", (unsigned long long)yes);
}

// Named cases: what the street needs to refit, and what must keep rebuilding.
static void tNamed(void) {
  struct { uint32_t f, n, pf, pn, age; int wide, refit; const char *what; } c[] = {
    {0, 64, 0, 64, 0, 1, 1, "baseline flags 0"},
    {FT, 4096, FT, 4096, 30, 1, 1, "baseline FAST_TRACE"},
    {FB, 4096, FB, 4096, 0, 1, 1, "FAST_BUILD (wide)"},
    {FB, 4096, FB, 4096, 0, 0, 0, "FAST_BUILD (narrow)"},
    {AU, 731, AU, 731, 3, 1, 1, "ALLOW_UPDATE full build (wide)"},
    {AU | FB, 731, AU | FB, 731, 3, 1, 1, "ALLOW_UPDATE|FAST_BUILD (wide)"},
    {AU | FT, 731, AU | FT, 731, 3, 1, 1, "ALLOW_UPDATE|FAST_TRACE (wide)"},
    {AU, 731, AU, 731, 3, 0, 0, "ALLOW_UPDATE (narrow)"},
    {FB, 4097, FB, 4096, 0, 1, 0, "count +1 (no padded capacity)"},
    {FB, 4095, FB, 4096, 0, 1, 0, "count -1"},
    {FB, 63, FB, 63, 0, 1, 0, "fewer than 64 instances"},
    {FB, 4096, FT, 4096, 0, 1, 0, "flags changed"},
    {AU, 4096, AU | PU, 4096, 0, 1, 0, "source was a guest update"},
    {AU | PU, 4096, AU | PU, 4096, 0, 1, 0, "guest PERFORM_UPDATE"},
    {FB, 4096, UINT32_MAX, 4096, 0, 1, 0, "copied TLAS"},
    {FB, 4096, FB, 4096, 31, 1, 0, "31 native refits"},
    {AC, 4096, AC, 4096, 0, 1, 0, "ALLOW_COMPACTION"},
    {AU | AC, 4096, AU | AC, 4096, 0, 1, 0, "ALLOW_UPDATE|ALLOW_COMPACTION"},
    {MM, 4096, MM, 4096, 0, 1, 0, "MINIMIZE_MEMORY"},
    {FT | FB, 4096, FT | FB, 4096, 0, 1, 0, "FAST_TRACE|FAST_BUILD"},
    {1u << 6, 4096, 1u << 6, 4096, 0, 1, 0, "unknown bit"},
  };
  for (size_t i = 0; i < N(c); ++i) {
    int got = execRtTlasReuseW(c[i].f, c[i].n, c[i].pf, c[i].pn, c[i].age, c[i].wide);
    CHECK(got == c[i].refit, "%s: got %s", c[i].what, got ? "refit" : "rebuild");
  }
}

static void tFinish(void) {
  RtExtractBlasArgs a[6];
  memset(a, 0, sizeof a);
  for (int i = 0; i < 6; ++i) { a[i].direct_count = 1u + (uint32_t)i; a[i].direct_jobs = 0x1000u * (uint64_t)(i + 1); }
  CHECK(execRtFinishOverlap(a, 6), "all direct + uploaded jobs overlaps");
  CHECK(!execRtFinishOverlap(a, 0), "empty batch");
  for (int k = 0; k < 6; ++k) {
    RtExtractBlasArgs b[6];
    memcpy(b, a, sizeof a);
    b[k].direct_jobs = 0;  // finish zero-fills this job's vertices, which the AS stage reads
    CHECK(!execRtFinishOverlap(b, 6), "job %d without a job array", k);
    memcpy(b, a, sizeof a);
    b[k].direct_count = 0;  // guest extractor fills this job's vertices
    b[k].direct_jobs = 0;
    CHECK(!execRtFinishOverlap(b, 6), "job %d extracted", k);
    memcpy(b, a, sizeof a);
    b[k].direct_count = 0;  // malformed: jobs without a count still go through the extractor
    CHECK(!execRtFinishOverlap(b, 6), "job %d count 0", k);
  }
  // reuse_map / rehydrate / stats never matter: the finish never writes vertices for an uploaded job.
  for (uint32_t m = 0; m < 8u; ++m) {
    RtExtractBlasArgs b[6];
    memcpy(b, a, sizeof a);
    for (int i = 0; i < 6; ++i) { b[i].reuse_map = (m >> (i % 3)) & 1u; b[i].rehydrate = m & 1u; b[i].stats = m; }
    CHECK(execRtFinishOverlap(b, 6), "reuse_map/rehydrate pattern %u", m);
  }
}

// Check that small changes in instance count do not make TLAS capacity oscillate.
static void tCapBucket(void) {
  // 1. Kill-switch off (bucketOn=0) ALWAYS returns exact instCount (clamped to 1<<20).
  const uint32_t samples[] = {0u, 1u, 63u, 64u, 255u, 256u, 257u, 512u, 750u, 1024u, 5000u, 1u << 20};
  for (size_t i = 0; i < N(samples); ++i) {
    CHECK(execRtTlasCapCount(samples[i], 0u, FB, 1, 0) == samples[i], "bucketOn=0 exact n=%u", samples[i]);
    CHECK(execRtTlasCapCount(samples[i], 2048u, FB, 1, 0) == samples[i], "bucketOn=0 ignores priorCap n=%u", samples[i]);
  }
  // 2. Zero instances, small (<64), and non-refittable flags stay exact even with bucketOn=1.
  CHECK(execRtTlasCapCount(0u, 0u, FB, 1, 1) == 0u, "0 instances stays 0");
  CHECK(execRtTlasCapCount(0u, 512u, FB, 1, 1) == 0u, "0 instances with priorCap stays 0");
  CHECK(execRtTlasCapCount(1u, 0u, FB, 1, 1) == 1u, "1 instance stays 1");
  CHECK(execRtTlasCapCount(63u, 0u, FB, 1, 1) == 63u, "63 instances stays 63");
  CHECK(execRtTlasCapCount(500u, 0u, AC, 1, 1) == 500u, "ALLOW_COMPACTION stays exact");
  CHECK(execRtTlasCapCount(500u, 0u, MM, 1, 1) == 500u, "MINIMIZE_MEMORY stays exact");
  CHECK(execRtTlasCapCount(500u, 0u, AU | PU, 1, 1) == 500u, "PERFORM_UPDATE stays exact");
  CHECK(execRtTlasCapCount(500u, 0u, FT | FB, 1, 1) == 500u, "FT|FB stays exact");
  CHECK(execRtTlasCapCount(500u, 0u, FB, 0, 1) == 500u, "wide=0 FB stays exact");
  // 3. Initial grow rounds up to 256 with >= 64 headroom (clamped to 1<<20).
  CHECK(execRtTlasCapCount(64u, 0u, FB, 1, 1) == 256u, "64 -> 256");
  CHECK(execRtTlasCapCount(256u, 0u, FB, 1, 1) == 512u, "256 -> 512 (headroom prevents +1 miss)");
  CHECK(execRtTlasCapCount(750u, 0u, FB, 1, 1) == 1024u, "750 -> 1024");
  CHECK(execRtTlasCapCount(768u, 0u, FB, 1, 1) == 1024u, "768 -> 1024");
  CHECK(execRtTlasCapCount(5000u, 0u, FB, 1, 1) == 5376u, "5000 -> 5376");
  CHECK(execRtTlasCapCount(1u << 20, 0u, FB, 1, 1) == (1u << 20), "1<<20 clamps to 1<<20");
  CHECK(execRtTlasCapCount((1u << 20) + 123u, 0u, FB, 1, 1) == (1u << 20), ">1<<20 clamps to 1<<20");
  // 4. Boundary oscillation around 256, 512, 768, 1024: ZERO thrashing!
  {
    uint32_t cap = execRtTlasCapCount(512u, 0u, FB, 1, 1); // 768
    CHECK(cap == 768u, "initial 512 -> 768");
    uint32_t rebuilds = 0u, refits = 0u, age = 0u;
    for (uint32_t f = 0; f < 100u; ++f) {
      // Oscillate +/- 50 around 512 (462..562) every frame.
      uint32_t n = 512u + ((f & 1u) ? 50u : 0u) - ((f & 2u) ? 50u : 0u);
      uint32_t nextCap = execRtTlasCapCount(n, cap, FB, 1, 1);
      CHECK(nextCap == cap, "frame %u n=%u kept cap=%u (got %u)", f, n, cap, nextCap);
      int reuse = execRtTlasReuseW(FB, nextCap, FB, cap, age, 1);
      if (reuse) { refits++; age++; }
      else { rebuilds++; age = 0u; }
      cap = nextCap;
    }
    // 100 frames -> periodic rebuild only at age 31 (frames 31, 63, 95 -> 3 rebuilds, 97 refits!).
    CHECK(rebuilds == 3u && refits == 97u, "oscillation 100 frames: rebuilds=%u refits=%u", rebuilds, refits);
  }
  // 5. Grow across cap boundary and shrink hysteresis (only shrinks when n*2 < priorCap && priorCap > 512).
  {
    uint32_t cap = 512u;
    CHECK(execRtTlasCapCount(64u, cap, FB, 1, 1) == 512u, "priorCap<=512 floor holds at n=64");
    cap = execRtTlasCapCount(513u, cap, FB, 1, 1); // grows to 768
    CHECK(cap == 768u, "513 grows 512 -> 768");
    CHECK(execRtTlasCapCount(512u, cap, FB, 1, 1) == 768u, "drop back to 512 stays 768 (no grow-boundary thrash)");
    CHECK(execRtTlasCapCount(384u, cap, FB, 1, 1) == 768u, "exact half (384*2==768) stays 768");
    cap = execRtTlasCapCount(383u, cap, FB, 1, 1); // 383*2 < 768 -> shrinks to align_up(383+64, 256) = 512
    CHECK(cap == 512u, "383 shrinks 768 -> 512");
    CHECK(execRtTlasCapCount(384u, cap, FB, 1, 1) == 512u, "bounce back to 384 stays 512 (no shrink-boundary thrash)");
    CHECK(execRtTlasCapCount(512u, cap, FB, 1, 1) == 512u, "512 stays 512");
  }
}

// A refit keeps the last full build sequence, and a topology change forces a full build.
// Only a guest update can change the active count within the padded capacity.
static void tTopoAndSeq(void) {
  // 1. tlasLastBuildSeq advances ONLY on full build (!canRefit), NEVER on refit (canRefit).
  {
    uint32_t seq = 100u;
    uint32_t lastBuild = 100u;
    // Refit at seq=101..105 must NOT advance lastBuild!
    for (uint32_t i = 0; i < 5u; ++i) {
      seq++;
      lastBuild = execRtTlasLastBuildSeqNext(lastBuild, seq, /*canRefit=*/1);
      CHECK(lastBuild == 100u, "refit #%u must not advance lastBuildSeq (got %u)", i, lastBuild);
    }
    // Simulated compaction swap at seq=105: retire_after_seq = 105.
    uint32_t retireAfter = seq;
    // Another refit at seq=106 still has lastBuild=100 <= retireAfter (105) -> oldAs MUST NOT retire!
    seq++;
    lastBuild = execRtTlasLastBuildSeqNext(lastBuild, seq, /*canRefit=*/1);
    CHECK(lastBuild == 100u && lastBuild <= retireAfter,
          "compacted oldAs must stay alive while TLAS only refits (lastBuild=%u retireAfter=%u)", lastBuild, retireAfter);
    // Full build (!canRefit) at seq=107 advances lastBuild to 107 > retireAfter (105) -> oldAs may retire safely!
    seq++;
    lastBuild = execRtTlasLastBuildSeqNext(lastBuild, seq, /*canRefit=*/0);
    CHECK(lastBuild == 107u && lastBuild > retireAfter,
          "full build must advance lastBuildSeq past retireAfter (lastBuild=%u retireAfter=%u)", lastBuild, retireAfter);
  }

  // 2. topologyGen bump forces full build (!canRefit) on BOTH !isUpdate wide-refit and genuine isUpdate,
  //    then subsequent identical-topology frames refit cleanly.
  {
    uint64_t topoGen = 1ull;
    uint64_t builtTopo = 1ull;
    // Identical topology: wide-refit and genuine isUpdate both refit cleanly.
    CHECK(execRtTlasCanRefit(0, 1, 1, 0, FB, 750u, 750u, FB, 750u, 750u, 0u, builtTopo, topoGen, 1) == 1,
          "wide-refit allowed when topoGen matches");
    CHECK(execRtTlasCanRefit(1, 1, 1, 1, AU | PU, 750u, 1024u, AU, 750u, 1024u, 0u, builtTopo, topoGen, 1) == 1,
          "genuine isUpdate allowed within padded capCount when topoGen matches");
    CHECK(execRtTlasMissWhyEx(1, FB, 750u, 750u, FB, 750u, 750u, 0u, builtTopo, topoGen, 1) == kRtTlasMissN,
          "no miss when topoGen and counts match");

    // Bump topologyGen (e.g. drainCompactBlases swap or BLAS create/replace/evict).
    topoGen++;
    CHECK(execRtTlasCanRefit(0, 1, 1, 0, FB, 750u, 750u, FB, 750u, 750u, 0u, builtTopo, topoGen, 1) == 0,
          "topologyGen bump must force full build on !isUpdate wide-refit");
    CHECK(execRtTlasCanRefit(1, 1, 1, 1, AU | PU, 750u, 1024u, AU, 750u, 1024u, 0u, builtTopo, topoGen, 1) == 0,
          "topologyGen bump must force full build on genuine isUpdate");
    CHECK(execRtTlasCanRefit(0, 1, 1, 0, FT, 750u, 750u, FT, 750u, 750u, 0u, builtTopo, topoGen, 0) == 0,
          "topologyGen bump must force full build on narrow refit too");
    CHECK(execRtTlasMissWhyEx(1, FB, 750u, 750u, FB, 750u, 750u, 0u, builtTopo, topoGen, 1) == kRtTlasMissTopo,
          "miss reason must be kRtTlasMissTopo after topologyGen bump");

    // After the forced full build updates builtTopo = topoGen, subsequent identical-topology frames refit cleanly!
    builtTopo = topoGen;
    CHECK(execRtTlasCanRefit(0, 1, 1, 0, FB, 750u, 750u, FB, 750u, 750u, 0u, builtTopo, topoGen, 1) == 1,
          "wide-refit resumes after full build catches up to topologyGen");
    CHECK(execRtTlasCanRefit(1, 1, 1, 1, AU | PU, 750u, 1024u, AU, 750u, 1024u, 0u, builtTopo, topoGen, 1) == 1,
          "isUpdate refit resumes after full build catches up to topologyGen");
  }

  // 3. !isUpdate wide-refit refuses active-count changes (instCount != priorInstCount) even when capCount == priorCap,
  //    AND execRtTlasCapCountForOp keeps exact instCount on !isUpdate while genuine isUpdate still refits within capCount.
  {
    // Even if a caller passes matching padded capCount=1024, active count 750 -> 755 or 750 -> 745 MUST refuse refit!
    CHECK(execRtTlasCanRefit(0, 1, 1, 0, FB, 755u, 1024u, FB, 750u, 1024u, 0u, 5ull, 5ull, 1) == 0,
          "!isUpdate wide-refit must refuse instCount grow (750->755) via padded capCount=1024");
    CHECK(execRtTlasCanRefit(0, 1, 1, 0, FB, 745u, 1024u, FB, 750u, 1024u, 0u, 5ull, 5ull, 1) == 0,
          "!isUpdate wide-refit must refuse instCount shrink (750->745) via padded capCount=1024");
    CHECK(execRtTlasMissWhyEx(1, FB, 755u, 1024u, FB, 750u, 1024u, 0u, 5ull, 5ull, 1) == kRtTlasMissCount,
          "active-count mismatch reports kRtTlasMissCount");
    // execRtTlasCapCountForOp never pads !isUpdate even when bucketOn=1.
    CHECK(execRtTlasCapCountForOp(750u, 1024u, FB, /*isUpdate=*/0, 1, 1) == 750u,
          "!isUpdate capCount stays exact even with bucketOn=1");
    CHECK(execRtTlasCapCountForOp(755u, 1024u, FB, /*isUpdate=*/0, 1, 1) == 755u,
          "!isUpdate capCount stays exact on +5 churn");
    // Genuine isUpdate refits cleanly within padded capCount (same src/dst or out-of-place src!=dst).
    CHECK(execRtTlasCanRefit(1, 1, 1, 1, AU | PU, 750u, 1024u, AU, 750u, 1024u, 0u, 5ull, 5ull, 1) == 1,
          "genuine in-place isUpdate refits within padded capCount");
    CHECK(execRtTlasCanRefit(1, 1, 0, 1, AU | PU, 750u, 1024u, AU, 750u, 1024u, 0u, 5ull, 5ull, 1) == 1,
          "genuine out-of-place isUpdate refits within padded capCount");
    // Genuine isUpdate still refuses when srcAllowUpdate=0, capCount mismatches, or instCount != priorInstCount.
    CHECK(execRtTlasCanRefit(1, 1, 1, 0, AU | PU, 750u, 1024u, 0, 750u, 1024u, 0u, 5ull, 5ull, 1) == 0,
          "isUpdate refuses non-updatable source");
    CHECK(execRtTlasCanRefit(1, 1, 1, 1, AU | PU, 750u, 750u, AU, 750u, 1024u, 0u, 5ull, 5ull, 1) == 0,
          "isUpdate refuses capCount mismatch");
    CHECK(execRtTlasCanRefit(1, 1, 1, 1, AU | PU, 755u, 1024u, AU, 750u, 1024u, 0u, 5ull, 5ull, 1) == 0,
          "isUpdate refuses active instCount change");
  }
}

// Check compaction timing, eviction order and the memory budget.
static void tW7cCompactAndLru(void) {
  // Check the compaction limits.
  CHECK(execRtCompactPctVal(NULL) == 0u && execRtCompactPctVal("") == 0u, "compactPct default 0");
  CHECK(execRtCompactPctVal("abc") == 0u, "compactPct non-numeric falls back to 0");
  CHECK(execRtCompactPctVal("0") == 0u && execRtCompactPctVal("-5") == 0u, "compactPct <=0 -> 0 (always)");
  CHECK(execRtCompactPctVal("50") == 50u && execRtCompactPctVal("100") == 100u, "compactPct 50/100 exact");
  CHECK(execRtCompactPctVal("150") == 100u, "compactPct >100 clamps to 100");

  CHECK(execRtCompactIntervalVal(NULL) == 16u && execRtCompactIntervalVal("") == 16u, "compactInterval default 16");
  CHECK(execRtCompactIntervalVal("xyz") == 16u, "compactInterval non-numeric falls back to 16");
  CHECK(execRtCompactIntervalVal("0") == 0u && execRtCompactIntervalVal("-1") == 0u, "compactInterval <=0 -> 0");
  CHECK(execRtCompactIntervalVal("32") == 32u && execRtCompactIntervalVal("2048") == 1024u, "compactInterval clamps [0,1024]");

  // 2. execRtShouldCompact: exact threshold boundaries + pct=0 always-on + UINT64_MAX overflow safety.
  const uint64_t b4g = 4096ull << 20;
  const uint64_t t75 = 3072ull << 20; // exact 75% of 4 GiB
  CHECK(execRtShouldCompact(0ull, b4g, 75u) == 0, "0B < 75%% of 4GiB skips compaction");
  CHECK(execRtShouldCompact(t75 - 1ull, b4g, 75u) == 0, "75%%-1B skips compaction");
  CHECK(execRtShouldCompact(t75, b4g, 75u) == 1, "exact 75%% enables compaction");
  CHECK(execRtShouldCompact(b4g, b4g, 75u) == 1, "100%% enables compaction");
  CHECK(execRtShouldCompact(0ull, b4g, 0u) == 1, "pct=0 always compacts even at 0B");
  CHECK(execRtShouldCompact(b4g - 1ull, b4g, 100u) == 0, "pct=100 skips below budget");
  CHECK(execRtShouldCompact(b4g, b4g, 100u) == 1, "pct=100 compacts at budget");
  CHECK(execRtShouldCompact(UINT64_MAX - 1ull, UINT64_MAX, 100u) == 0, "UINT64_MAX pct=100 no overflow");
  CHECK(execRtShouldCompact(UINT64_MAX, UINT64_MAX, 100u) == 1, "UINT64_MAX exact at 100%%");
  CHECK(execRtShouldCompact(UINT64_MAX / 2ull, UINT64_MAX, 75u) == 0, "UINT64_MAX 50%% < 75%%");
  CHECK(execRtShouldCompact(UINT64_MAX, UINT64_MAX, 75u) == 1, "UINT64_MAX 100%% >= 75%%");

  // 3. execRtCompactBatchReady: budget gate, interval deferral, full-batch / half-ring / 85%% urgent flush.
  const uint64_t t80 = (b4g * 80ull) / 100ull;
  const uint64_t t85 = (b4g * 85ull) / 100ull;
  CHECK(execRtCompactBatchReady(t80, b4g, 75u, 0u, 1024u, 128u, 5000u, 0u, 16u) == 0, "0 pending never flushes");
  CHECK(execRtCompactBatchReady(t75 - 1ull, b4g, 75u, 200u, 1024u, 128u, 5000u, 0u, 16u) == 0,
        "below budget gate never flushes even with 200 pending");
  CHECK(execRtCompactBatchReady(t80, b4g, 75u, 1u, 1024u, 128u, 5010u, 5000u, 0u) == 1,
        "interval=0 flushes immediately");
  CHECK(execRtCompactBatchReady(t80, b4g, 75u, 10u, 1024u, 128u, 5015u, 5000u, 16u) == 0,
        "defers within interval (15 < 16) when below 85%% and <batchMax");
  CHECK(execRtCompactBatchReady(t80, b4g, 75u, 10u, 1024u, 128u, 5016u, 5000u, 16u) == 1,
        "flushes when interval elapses (16 >= 16)");
  CHECK(execRtCompactBatchReady(t80, b4g, 75u, 128u, 1024u, 128u, 5005u, 5000u, 16u) == 1,
        "flushes immediately on full batch (>=128)");
  CHECK(execRtCompactBatchReady(t80, b4g, 75u, 512u, 1024u, 1024u, 5005u, 5000u, 16u) == 1,
        "flushes immediately when ring >=50%% full");
  CHECK(execRtCompactBatchReady(t85, b4g, 75u, 1u, 1024u, 128u, 5001u, 5000u, 16u) == 1,
        "flushes immediately under urgent >=85%% budget pressure");

  // 4. LRU recency & live-pinning: v1356 regression (freshly built or in-place reused BLAS with rawLu=0
  //    must NEVER sort ahead of ancient cold BLASes last traced thousands of TLAS builds ago).
  uint32_t ancientSeq = execRtBlasEffectiveSeq(/*rawLu=*/100u, /*luFloor=*/0u, /*built=*/50u);
  uint32_t freshSeq   = execRtBlasEffectiveSeq(/*rawLu=*/0u, /*luFloor=*/0u, /*built=*/62980u);
  uint32_t reusedSeq  = execRtBlasEffectiveSeq(/*rawLu=*/0u, /*luFloor=*/62990u, /*built=*/62990u);
  uint32_t activeSeq  = execRtBlasEffectiveSeq(/*rawLu=*/63000u, /*luFloor=*/0u, /*built=*/50u);
  CHECK(ancientSeq == 100u && freshSeq == 62980u && reusedSeq == 62990u && activeSeq == 63000u,
        "effective seq values: ancient=%u fresh=%u reused=%u active=%u", ancientSeq, freshSeq, reusedSeq, activeSeq);
  CHECK(ancientSeq < freshSeq && freshSeq < reusedSeq && reusedSeq < activeSeq,
        "LRU ordering strictly protects fresh/reused/active BLASes over ancient cold BLAS");

  CHECK(execRtBlasIsLivePinned(63000u, 100u, 0u, 50u, 128u, 32u) == 0, "ancient BLAS is cold (evictable pass 0)");
  CHECK(execRtBlasIsLivePinned(63000u, 62872u, 0u, 50u, 128u, 32u) == 1, "traced at exact livePinWindow boundary pinned");
  CHECK(execRtBlasIsLivePinned(63000u, 62871u, 0u, 50u, 128u, 32u) == 0, "traced past livePinWindow unpinned");
  CHECK(execRtBlasIsLivePinned(63000u, 0u, 0u, 62968u, 128u, 32u) == 1, "fresh build within recentBuildWindow pinned");
  CHECK(execRtBlasIsLivePinned(63000u, 0u, 0u, 62967u, 128u, 32u) == 0, "stale unreferenced build past recentBuildWindow unpinned");
  CHECK(execRtBlasIsLivePinned(63000u, 0u, 62950u, 100u, 128u, 32u) == 1, "in-place reused luFloor pins BLAS");

  // 5. Host-scaled default RT budget (1536 MiB physical RT budget on >=12 GiB Macs).
  CHECK(execRtDefaultBudgetMb(36ull << 30) == 1536ull, "48GB Mac (~36GiB working set) defaults to 1536 MiB");
  CHECK(execRtDefaultBudgetMb(24ull << 30) == 1536ull, "24GiB working set defaults to 1536 MiB");
  CHECK(execRtDefaultBudgetMb(16ull << 30) == 1536ull, "16GiB working set defaults to 1536 MiB");
  CHECK(execRtDefaultBudgetMb(8ull << 30) == 1024ull, "8GiB working set defaults to 1024 MiB");
  CHECK(execRtDefaultBudgetMb(0ull) == 1536ull, "unknown working set defaults to 1536 MiB");
}

// Changing one BLAS must leave unrelated scenes eligible for refit.
static void tPerTlasTopo(void) {
  // 1. Fail-closed on unbuilt / unknown seq=0.
  CHECK(execRtTlasAffectedByBlas(0u, 0u, 1, 100u, 0u) == 1, "seq=0 fails closed");
  CHECK(execRtTlasAffectedByBlas(0u, 50u, 1, 100u, 0u) == 1, "lastBuildSeq=0 fails closed");
  CHECK(execRtTlasAffectedByBlas(50u, 0u, 1, 100u, 0u) == 1, "lastTlasSeq=0 fails closed");

  // 2. Birth-order disjointness: TLAS whose latest build/refit <= blasBirthSeq never saw that BLAS AS (even in-flight!).
  CHECK(execRtTlasAffectedByBlas(90u, 100u, 0, 100u, 0u) == 0, "exact birth boundary exempt even in-flight");
  CHECK(execRtTlasAffectedByBlas(90u, 99u, 0, 100u, 200u) == 0, "strictly before birth exempt even in-flight");
  CHECK(execRtTlasAffectedByBlas(90u, 101u, 0, 100u, 0u) == 1, "in-flight TLAS past birth must fail closed");

  // 3. Use-order disjointness: completed TLAS with lastBuildSeq > blasLu provably never referenced that BLAS AS.
  CHECK(execRtTlasAffectedByBlas(500u, 505u, 1, 100u, 0u) == 0, "completed TLAS exempt when blasLu==0");
  CHECK(execRtTlasAffectedByBlas(500u, 505u, 1, 100u, 499u) == 0, "completed TLAS exempt when lastBuildSeq > blasLu");
  CHECK(execRtTlasAffectedByBlas(500u, 505u, 1, 100u, 500u) == 1, "exact boundary lastBuildSeq == blasLu is affected");
  CHECK(execRtTlasAffectedByBlas(500u, 505u, 1, 100u, 505u) == 1, "refit-used BLAS (blasLu==lastTlasSeq) is affected");
  // In-flight refit after completed full build: lastBuildSeq=500 > blasLu=80, but refit at 505 is NOT completed!
  CHECK(execRtTlasAffectedByBlas(500u, 505u, 0, 50u, 80u) == 1, "in-flight refit fails closed for pre-existing BLAS");

  // 4. Brand-new BLAS registration (no oldAs retired): only partial/missing TLASes (or in-flight beside mode) affected.
  CHECK(execRtTlasAffectedByNewBlas(/*only=*/1, /*completed=*/1, /*hadMiss=*/0, 0x3u) == 0, "only-mode clean completed exempt");
  CHECK(execRtTlasAffectedByNewBlas(/*only=*/1, /*completed=*/0, /*hadMiss=*/0, 0x3u) == 0, "only-mode clean in-flight exempt");
  CHECK(execRtTlasAffectedByNewBlas(/*only=*/1, /*completed=*/1, /*hadMiss=*/1, 0x3u) == 1, "only-mode hadMissing affected");
  CHECK(execRtTlasAffectedByNewBlas(/*only=*/1, /*completed=*/1, /*hadMiss=*/0, 0x6u) == 1, "only-mode partial gpuFlags(4) affected");
  CHECK(execRtTlasAffectedByNewBlas(/*only=*/0, /*completed=*/1, /*hadMiss=*/0, 0x3u) == 0, "beside-mode clean completed exempt");
  CHECK(execRtTlasAffectedByNewBlas(/*only=*/0, /*completed=*/0, /*hadMiss=*/0, 0x3u) == 1, "beside-mode in-flight fails closed");
  CHECK(execRtTlasAffectedByNewBlas(/*only=*/0, /*completed=*/1, /*hadMiss=*/0, 0x4u) == 1, "beside-mode partial gpuFlags affected");

  // 5. Multi-TLAS (5 sites) isolation simulation: unrelated BLAS compaction/eviction/create never invalidates clean TLASes.
  struct { uint64_t topoGen, builtTopoGen; uint32_t lastBuildSeq, lastSeq; int completed; } t[5] = {
    {1ull, 1ull, 500u, 500u, 1},
    {1ull, 1ull, 501u, 501u, 1},
    {1ull, 1ull, 502u, 502u, 1},
    {1ull, 1ull, 503u, 503u, 1},
    {1ull, 1ull, 504u, 504u, 1},
  };
  // Event A: brand-new BLAS in only-mode with missing=0 -> 0 of 5 TLASes bumped!
  for (int i = 0; i < 5; ++i) {
    if (execRtTlasAffectedByNewBlas(1, t[i].completed, 0, 0x3u)) t[i].topoGen++;
    CHECK(execRtTlasCanRefit(0, 1, 1, 0, FT, 750u, 750u, FT, 750u, 750u, 1u, t[i].builtTopoGen, t[i].topoGen, 1) == 1,
          "TLAS %d still refits after clean only-mode wasNew", i);
  }
  // Event B: cold BLAS eviction (born 50, last_use 100) -> 0 of 5 TLASes bumped!
  for (int i = 0; i < 5; ++i) {
    if (execRtTlasAffectedByBlas(t[i].lastBuildSeq, t[i].lastSeq, t[i].completed, 50u, 100u)) t[i].topoGen++;
    CHECK(execRtTlasCanRefit(0, 1, 1, 0, FT, 750u, 750u, FT, 750u, 750u, 2u, t[i].builtTopoGen, t[i].topoGen, 1) == 1,
          "TLAS %d still refits after cold BLAS eviction", i);
  }
  // Event C: BLAS used ONLY by T0 (born 400, last_use 500) is compacted -> ONLY T0 bumped; T1..T4 keep refitting!
  for (int i = 0; i < 5; ++i) {
    if (execRtTlasAffectedByBlas(t[i].lastBuildSeq, t[i].lastSeq, t[i].completed, 400u, 500u)) t[i].topoGen++;
    int can = execRtTlasCanRefit(0, 1, 1, 0, FT, 750u, 750u, FT, 750u, 750u, 3u, t[i].builtTopoGen, t[i].topoGen, 1);
    CHECK(can == (i == 0 ? 0 : 1), "TLAS %d after T0-only BLAS compact: expected canRefit=%d got %d", i, i == 0 ? 0 : 1, can);
    if (i == 0) {
      CHECK(execRtTlasMissWhyEx(1, FT, 750u, 750u, FT, 750u, 750u, 3u, t[i].builtTopoGen, t[i].topoGen, 1) == kRtTlasMissTopo,
            "T0 reports kRtTlasMissTopo");
    }
  }
  // Event D: BLAS born at 502 while T0..T4 are in-flight -> T0..T2 exempt by birth order, T3..T4 fail closed!
  for (int i = 0; i < 5; ++i) {
    int aff = execRtTlasAffectedByBlas(t[i].lastBuildSeq, t[i].lastSeq, /*completed=*/0, 502u, 0u);
    CHECK(aff == (i <= 2 ? 0 : 1), "TLAS %d birth=502 in-flight: expected aff=%d got %d", i, i <= 2 ? 0 : 1, aff);
  }
}

// Read the default in a child because the process caches the setting on first use.
// Returns bits: 1 = host wide (FAST_BUILD), 2 = host narrow (FAST_TRACE), 4 = genuine guest update.
static int refitBits(void) {
  return (execRtTlasCanRefit(0, 1, 1, 0, FB, 750u, 750u, FB, 750u, 750u, 0u, 5ull, 5ull, 1) ? 1 : 0) |
         (execRtTlasCanRefit(0, 1, 1, 0, FT, 750u, 750u, FT, 750u, 750u, 0u, 5ull, 5ull, 0) ? 2 : 0) |
         (execRtTlasCanRefit(1, 1, 1, 1, AU | PU, 750u, 1024u, AU, 750u, 1024u, 0u, 5ull, 5ull, 1) ? 4 : 0);
}
static int g_child_bits[3];   // env unset / "0" / "1", each read by a fresh process
static void readChildren(void) {
  const char *const v[3] = {NULL, "0", "1"};
  for (int i = 0; i < 3; ++i) {
    pid_t p = fork();
    if (p == 0) {
      if (v[i]) setenv("XNATIVE_HW_RT_WIDE_REFIT_UNGUARDED", v[i], 1);
      else unsetenv("XNATIVE_HW_RT_WIDE_REFIT_UNGUARDED");
      _exit(refitBits());
    }
    int st = 0;
    g_child_bits[i] = p > 0 && waitpid(p, &st, 0) == p && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
  }
}
static void tHostRefitDefaultOff(void) {
  CHECK(g_child_bits[0] == 4, "default: guest updates only, got bits %d", g_child_bits[0]);
  CHECK(g_child_bits[1] == 4, "\"0\": guest updates only, got bits %d", g_child_bits[1]);
  CHECK(g_child_bits[2] == 7, "\"1\": host refits opt in, got bits %d", g_child_bits[2]);
  CHECK(!execRtTlasHostRefitVal(NULL) && !execRtTlasHostRefitVal("") && !execRtTlasHostRefitVal("0") &&
        execRtTlasHostRefitVal("1"), "env parsing");
  // Off refuses every host refit the opt-in would allow (all flags, ages); a guest update never depends on it.
  uint32_t allowed = 0;
  for (uint32_t f = 0; f < 64u; ++f)
    for (uint32_t age = 0; age < 34u; ++age)
      for (int wide = 0; wide < 2; ++wide) {
        allowed += execRtTlasCanRefitEx(0, 1, 1, 1, f, 750u, 750u, f, 750u, 750u, age, 5ull, 5ull, wide, 1) != 0;
        CHECK(!execRtTlasCanRefitEx(0, 1, 1, 1, f, 750u, 750u, f, 750u, 750u, age, 5ull, 5ull, wide, 0),
              "host refit off: flags=%u age=%u wide=%d", f, age, wide);
        CHECK(execRtTlasCanRefitEx(1, 1, 1, 1, f | PU, 750u, 1024u, f, 750u, 1024u, age, 5ull, 5ull, wide, 0) ==
              execRtTlasCanRefitEx(1, 1, 1, 1, f | PU, 750u, 1024u, f, 750u, 1024u, age, 5ull, 5ull, wide, 1),
              "guest update independent of the switch: flags=%u", f);
      }
  CHECK(allowed > 0u, "the opt-in side of the sweep allows something");
}

static void runAll(void) { tHostRefitDefaultOff(); tFlagsMatrix(); tReuseMatrix(); tNamed(); tFinish(); tCapBucket(); tTopoAndSeq(); tW7cCompactAndLru(); tPerTlasTopo(); }

int main(int argc, char **argv) {
  readChildren();
  setenv("XNATIVE_HW_RT_WIDE_REFIT_UNGUARDED", "1", 1);  // before the first execRtTlasCanRefit of this process
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) {
    static const struct { uint32_t bit; const char *name; } negs[] = {
      {EXEC_RT_TNEG_COMPACT, "COMPACT"}, {EXEC_RT_TNEG_PERFORM, "PERFORM"}, {EXEC_RT_TNEG_COUNT, "COUNT"},
      {EXEC_RT_TNEG_SMALL, "SMALL"}, {EXEC_RT_TNEG_FLAGS_CHANGED, "FLAGS_CHANGED"}, {EXEC_RT_TNEG_AGE, "AGE"},
      {EXEC_RT_TNEG_WIDE_OFF, "WIDE_OFF"}, {EXEC_RT_TNEG_BOTH_HINTS, "BOTH_HINTS"}, {EXEC_RT_TNEG_MINMEM, "MINMEM"},
      {EXEC_RT_TNEG_NARROW, "NARROW"}, {EXEC_RT_TNEG_FIN_JOBS, "FIN_JOBS"},
      {EXEC_RT_TNEG_FIN_EXTRACT, "FIN_EXTRACT"},
      {EXEC_RT_TNEG_UNKNOWN, "UNKNOWN"}, {EXEC_RT_TNEG_TOPO, "TOPO"},
      {EXEC_RT_TNEG_WIDE_ACTIVE_COUNT, "WIDE_ACT_CNT"}, {EXEC_RT_TNEG_REFIT_ADVANCES_SEQ, "REFIT_SEQ"},
    };
    uint32_t caught = 0, total = (uint32_t)N(negs);
    for (uint32_t k = 0; k < total; k++) {
      g_neg = negs[k].bit;
      g_fail = g_checks = 0;
      runAll();
      printf("neg %-13s failed_checks=%u/%u -> %s\n", negs[k].name, g_fail, g_checks, g_fail ? "caught" : "MISSED");
      caught += g_fail != 0;
    }
    if (caught == total) {
      printf("test_rt_tlas_refit --neg: NEG CONTROL DETECTED ALL %u/%u\n", caught, total);
      return 1;
    }
    printf("test_rt_tlas_refit --neg: NEG CONTROL MISSED %u/%u\n", total - caught, total);
    return 2;
  }
  runAll();
  if (g_fail) {
    printf("test_rt_tlas_refit: FAIL %u/%u checks\n", g_fail, g_checks);
    return 1;
  }
  printf("test_rt_tlas_refit: OK %u checks\n", g_checks);
  return 0;
}
