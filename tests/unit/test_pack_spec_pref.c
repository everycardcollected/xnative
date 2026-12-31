// A pipeline specialised for its formats against a stage from the shader pack (src/exec/exec_pack_pref.h), CPU only. Every rule over all its inputs
// against a table written out by itself: xnPackAllowsSpec (2^7), xnPackSpecKeepMask (2^4), xnPackSpecFreeMask and xnPackShouldSkipOptSpecReq (2^4 x 4
// masks), xnPackClassSpecStages (4 x 2 x 4); that a requested specialisation is never refused afterwards (a stage from the pack stays as it is in the
// base, so the pack applies to it again); and some named cases. --neg: broken rules must each be caught; prints NEG CONTROL DETECTED ALL n/n and
// exits 1.
#include "exec_pack_pref.h"

#include <stdio.h>
#include <string.h>

typedef int (*AllowFn)(int, int, int, int, int, int, int);
typedef unsigned (*KeepFn)(int, int, int, int);
typedef unsigned (*FreeFn)(int, int, int, int, unsigned);
typedef int (*SkipFn)(int, int, int, int, unsigned);
typedef unsigned (*StagesFn)(unsigned, int, unsigned);
typedef struct { AllowFn allow; KeepFn keep; FreeFn free_; SkipFn skip; StagesFn stages; } Impl;

// The expectation, as tables: refused only if the pack is on, the specialisation is not preferred, it is optional, and it lacks a stage that the base
// has from the pack.
static int oracle_allow(int act, int pref, int b0, int b1, int s0, int s1, int opt) {
  int loses_stage = (b0 && !s0) || (b1 && !s1);
  return !(act && !pref && opt && loses_stage);
}
// stage k must stay base's own iff the base's pack stage k runs and the pack preference is in force.
static int oracle_kept(int act, int pref, int b0, int b1, int k) { return act && !pref && (k == 0 ? b0 : b1); }
static unsigned oracle_keep(int act, int pref, int b0, int b1) {
  unsigned m = 0u;
  for (int k = 0; k < 2; ++k)
    if (oracle_kept(act, pref, b0, b1, k)) m |= 1u << k;
  return m;
}
static unsigned oracle_free(int act, int pref, int b0, int b1, unsigned want) {
  unsigned m = 0u;
  for (int k = 0; k < 2; ++k)
    if ((want >> k & 1u) && !oracle_kept(act, pref, b0, b1, k)) m |= 1u << k;
  return m;
}
// skip iff there is something to specialise and every wanted stage is a kept pack stage.
static int oracle_skip(int act, int pref, int b0, int b1, unsigned want) {
  int any = 0, all_kept = 1;
  for (int k = 0; k < 2; ++k) {
    if (!(want >> k & 1u)) continue;
    any = 1;
    if (!oracle_kept(act, pref, b0, b1, k)) all_kept = 0;
  }
  return any && all_kept;
}
static unsigned oracle_stages(unsigned keep, int is_cs, unsigned cand) {
  unsigned m = 0u;
  for (int k = 0; k < (is_cs ? 1 : 2); ++k)
    if ((cand >> k & 1u) && !(keep >> k & 1u)) m |= 1u << k;
  return m;
}

// mutants (negative control)
static int m_allow_ignore_pref(int a, int p, int b0, int b1, int s0, int s1, int o) { (void)p; return xnPackAllowsSpec(a, 0, b0, b1, s0, s1, o); }
static int m_allow_ignore_mandatory(int a, int p, int b0, int b1, int s0, int s1, int o) { (void)o; return xnPackAllowsSpec(a, p, b0, b1, s0, s1, 1); }
static int m_allow_ignore_active(int a, int p, int b0, int b1, int s0, int s1, int o) { (void)a; return xnPackAllowsSpec(1, p, b0, b1, s0, s1, o); }
static int m_allow_only_p0(int a, int p, int b0, int b1, int s0, int s1, int o) { (void)b1; (void)s1; return xnPackAllowsSpec(a, p, b0, 0, s0, 0, o); }
static int m_allow_only_p1(int a, int p, int b0, int b1, int s0, int s1, int o) { (void)b0; (void)s0; return xnPackAllowsSpec(a, p, 0, b1, 0, s1, o); }
static int m_allow_any_base_pack(int a, int p, int b0, int b1, int s0, int s1, int o) {   // ignores spec's own pack
  (void)s0; (void)s1; return xnPackAllowsSpec(a, p, b0, b1, 0, 0, o);
}
static int m_allow_old_behaviour(int a, int p, int b0, int b1, int s0, int s1, int o) {   // the specialisation always wins
  (void)a; (void)p; (void)b0; (void)b1; (void)s0; (void)s1; (void)o; return 1;
}
static unsigned m_keep_ignore_pref(int a, int p, int b0, int b1) { (void)p; return xnPackSpecKeepMask(a, 0, b0, b1); }
static unsigned m_keep_swapped(int a, int p, int b0, int b1) { return xnPackSpecKeepMask(a, p, b1, b0); }
static unsigned m_keep_both_if_any(int a, int p, int b0, int b1) {   // one stage from the pack keeps both
  return xnPackSpecKeepMask(a, p, b0, b1) ? 3u : 0u;
}
static unsigned m_free_ignore_keep(int a, int p, int b0, int b1, unsigned w) { (void)a; (void)p; (void)b0; (void)b1; return w & 3u; }
static unsigned m_free_whole_or_nothing(int a, int p, int b0, int b1, unsigned w) {
  return xnPackSpecKeepMask(a, p, b0, b1) ? 0u : (w & 3u);
}
static int m_skip_pre_r86_55(int a, int p, int b0, int b1, unsigned w) {   // any stage from the pack skips all
  (void)w; return a && !p && (b0 || b1);
}
static int m_skip_ignore_want(int a, int p, int b0, int b1, unsigned w) { (void)w; return xnPackShouldSkipOptSpecReq(a, p, b0, b1, 3u); }
static int m_skip_ignore_pref(int a, int p, int b0, int b1, unsigned w) { (void)p; return xnPackShouldSkipOptSpecReq(a, 0, b0, b1, w); }
static int m_skip_ignore_active(int a, int p, int b0, int b1, unsigned w) { (void)a; return xnPackShouldSkipOptSpecReq(1, p, b0, b1, w); }
static int m_skip_both_needed(int a, int p, int b0, int b1, unsigned w) { (void)w; return a && !p && b0 && b1; }
static int m_skip_never(int a, int p, int b0, int b1, unsigned w) { (void)a; (void)p; (void)b0; (void)b1; (void)w; return 0; }
static unsigned m_stages_ignore_keep(unsigned k, int c, unsigned m) { (void)k; return xnPackClassSpecStages(0u, c, m); }
static unsigned m_stages_ignore_cs(unsigned k, int c, unsigned m) { (void)c; return xnPackClassSpecStages(k, 0, m); }
static unsigned m_stages_all_or_none(unsigned k, int c, unsigned m) {   // loadClassPipelines without the keep mask
  return k ? 0u : xnPackClassSpecStages(0u, c, m);
}
static unsigned m_stages_ignore_cand(unsigned k, int c, unsigned m) { (void)m; return xnPackClassSpecStages(k, c, 3u); }

static const Impl REAL = {xnPackAllowsSpec, xnPackSpecKeepMask, xnPackSpecFreeMask, xnPackShouldSkipOptSpecReq,
                          xnPackClassSpecStages};

static int g_checks;
#define CHECK(cond, ...)                                    \
  do {                                                      \
    g_checks++;                                             \
    if (!(cond)) {                                          \
      bad++;                                                \
      if (verbose) fprintf(stderr, "FAIL " __VA_ARGS__);    \
    }                                                       \
  } while (0)

// Returns the number of mismatches of impl against the oracle, including named scenarios.
static int run_checks(const Impl *I, int verbose) {
  int bad = 0;
  g_checks = 0;
  for (unsigned m = 0; m < 128u; ++m) {
    int a = m & 1, p = (m >> 1) & 1, b0 = (m >> 2) & 1, b1 = (m >> 3) & 1, s0 = (m >> 4) & 1, s1 = (m >> 5) & 1,
        o = (m >> 6) & 1;
    int got = I->allow(a, p, b0, b1, s0, s1, o), want = oracle_allow(a, p, b0, b1, s0, s1, o);
    CHECK(got == want, "allow(act=%d pref=%d b0=%d b1=%d s0=%d s1=%d opt=%d)=%d want %d\n", a, p, b0, b1, s0, s1, o, got, want);
  }
  for (unsigned m = 0; m < 16u; ++m) {
    int a = m & 1, p = (m >> 1) & 1, b0 = (m >> 2) & 1, b1 = (m >> 3) & 1;
    unsigned got = I->keep(a, p, b0, b1), want = oracle_keep(a, p, b0, b1);
    CHECK(got == want, "keep(act=%d pref=%d b0=%d b1=%d)=%u want %u\n", a, p, b0, b1, got, want);
    for (unsigned w = 0; w < 4u; ++w) {
      unsigned gf = I->free_(a, p, b0, b1, w), wf = oracle_free(a, p, b0, b1, w);
      CHECK(gf == wf, "free(act=%d pref=%d b0=%d b1=%d want=%u)=%u want %u\n", a, p, b0, b1, w, gf, wf);
      int gs = I->skip(a, p, b0, b1, w), ws = oracle_skip(a, p, b0, b1, w);
      CHECK(gs == ws, "skip(act=%d pref=%d b0=%d b1=%d want=%u)=%d want %d\n", a, p, b0, b1, w, gs, ws);
      // From end to end: a request that is not skipped specialises exactly the free stages and keeps the others as the base's own (the pack applies
      // again: spec_has_pk = base_has_pk); a specialised stage has no row in the pack (the worst case). xnPackAllowsSpec must accept it, or the
      // request was wasted.
      if (!I->skip(a, p, b0, b1, w) && w) {
        unsigned fr = I->free_(a, p, b0, b1, w);
        int s0 = (fr & 1u) ? 0 : b0, s1 = (fr & 2u) ? 0 : b1;
        CHECK(I->allow(a, p, b0, b1, s0, s1, 1), "requested spec refused (act=%d pref=%d b0=%d b1=%d want=%u free=%u)\n",
              a, p, b0, b1, w, fr);
      }
      // Skip and free agree: skip iff something is wanted and nothing is free.
      CHECK(I->skip(a, p, b0, b1, w) == (w && !I->free_(a, p, b0, b1, w)),
            "skip/free disagree (act=%d pref=%d b0=%d b1=%d want=%u)\n", a, p, b0, b1, w);
    }
  }
  for (unsigned k = 0; k < 4u; ++k)
    for (int c = 0; c < 2; ++c)
      for (unsigned cand = 0; cand < 4u; ++cand) {
        unsigned got = I->stages(k, c, cand), want = oracle_stages(k, c, cand);
        CHECK(got == want, "stages(keep=%u cs=%d cand=%u)=%u want %u\n", k, c, cand, got, want);
      }

  // Named cases.
  struct { const char *name; int a, p, b0, b1, s0, s1, o, want; } sc[] = {
    {"8ae60179 packed CS vs optional class spec -> keep base", 1, 0, 1, 0, 0, 0, 1, 0},
    {"packed CS, base cannot bind (class repair) -> spec", 1, 0, 1, 0, 0, 0, 0, 1},
    {"XNATIVE_PACK_PREFER_SPEC=1 -> spec", 1, 1, 1, 0, 0, 0, 1, 1},
    {"no pack loaded -> spec", 0, 0, 1, 1, 0, 0, 1, 1},
    {"unpacked base -> spec", 1, 0, 0, 0, 0, 0, 1, 1},
    {"packed PS, spec keeps packed PS (geom-only class) -> spec", 1, 0, 0, 1, 0, 1, 1, 1},
    {"packed PS, spec specialises PS -> keep base", 1, 0, 0, 1, 0, 0, 1, 0},
    {"packed MS+PS, spec keeps PS only -> keep base", 1, 0, 1, 1, 0, 1, 1, 0},
    {"pack row for other dispatch mode (b0=0) -> spec", 1, 0, 0, 0, 0, 0, 1, 1},
    {"ms:3f3ccb17 classes row + packed ps:b5d1cfb1 hybrid -> spec", 1, 0, 0, 1, 1, 1, 1, 1},
    {"vs:0f494333 (no row) + packed ps:b5796eb7 hybrid -> spec", 1, 0, 0, 1, 0, 1, 1, 1},
    {"packed MS + PS classes hybrid -> spec", 1, 0, 1, 0, 1, 0, 1, 1},
  };
  for (size_t i = 0; i < sizeof sc / sizeof sc[0]; ++i) {
    int got = I->allow(sc[i].a, sc[i].p, sc[i].b0, sc[i].b1, sc[i].s0, sc[i].s1, sc[i].o);
    CHECK(got == sc[i].want, "scenario '%s': got %d want %d\n", sc[i].name, got, sc[i].want);
  }
  // Named request scenarios: want = stages with a gain / bind slots; free = stages the spec may specialise.
  struct { const char *name; int a, p, b0, b1; unsigned want; int skip; unsigned free_; } ss[] = {
    {"packed CS (mode matches): skip optional request", 1, 0, 1, 0, 1u, 1, 0u},
    {"CS pack row for other dispatch mode: request", 1, 0, 0, 0, 1u, 0, 1u},
    {"p0=0 p1=1 (ms:3f3ccb17 + ps:b5d1cfb1): specialise MS only", 1, 0, 0, 1, 3u, 0, 1u},
    {"p0=0 p1=1, only PS has a gain: skip", 1, 0, 0, 1, 2u, 1, 0u},
    {"p0=1 p1=0: specialise PS only", 1, 0, 1, 0, 3u, 0, 2u},
    {"p0=1 p1=0, only MS has a gain: skip", 1, 0, 1, 0, 1u, 1, 0u},
    {"p0=1 p1=1: skip", 1, 0, 1, 1, 3u, 1, 0u},
    {"p0=0 p1=0: specialise both", 1, 0, 0, 0, 3u, 0, 3u},
    {"prefer spec, p0=1 p1=1: specialise both", 1, 1, 1, 1, 3u, 0, 3u},
    {"no pack, p0=1 p1=1: specialise both", 0, 0, 1, 1, 3u, 0, 3u},
    {"nothing wanted: no skip, nothing free", 1, 0, 1, 1, 0u, 0, 0u},
  };
  for (size_t i = 0; i < sizeof ss / sizeof ss[0]; ++i) {
    int gs = I->skip(ss[i].a, ss[i].p, ss[i].b0, ss[i].b1, ss[i].want);
    unsigned gf = I->free_(ss[i].a, ss[i].p, ss[i].b0, ss[i].b1, ss[i].want);
    CHECK(gs == ss[i].skip && gf == ss[i].free_, "scenario '%s': skip %d free %u, want skip %d free %u\n", ss[i].name,
          gs, gf, ss[i].skip, ss[i].free_);
  }
  // Named class-spec substitution scenarios (loadClassPipelines / precompile wlCompileClasses).
  struct { const char *name; int a, p, b0, b1, cs; unsigned cand, want; } cl[] = {
    {"rec 2049 ms:3f3ccb17 + packed ps:b5d1cfb1: substitute st[0] only", 1, 0, 0, 1, 0, 3u, 1u},
    {"packed MS/VS, unpacked PS: substitute st[1] only", 1, 0, 1, 0, 0, 3u, 2u},
    {"both packed: no spec", 1, 0, 1, 1, 0, 3u, 0u},
    {"neither packed: both", 1, 0, 0, 0, 0, 3u, 3u},
    {"prefer spec, both packed: both", 1, 1, 1, 1, 0, 3u, 3u},
    {"packed PS, MSL (non-MSC) geometry: no spec", 1, 0, 0, 1, 0, 2u, 0u},
    {"packed CS covering every dispatch: no spec", 1, 0, 1, 0, 1, 1u, 0u},
    {"unpacked CS: spec", 1, 0, 0, 0, 1, 1u, 1u},
    {"CS never substitutes a PS bit", 1, 0, 0, 0, 1, 3u, 1u},
  };
  for (size_t i = 0; i < sizeof cl / sizeof cl[0]; ++i) {
    unsigned keep = I->keep(cl[i].a, cl[i].p, cl[i].b0, cl[i].cs ? 0 : cl[i].b1);
    unsigned got = I->stages(keep, cl[i].cs, cl[i].cand);
    CHECK(got == cl[i].want, "scenario '%s': got %u want %u\n", cl[i].name, got, cl[i].want);
  }
  if (verbose) printf("test_pack_spec_pref: %d checks, %d failures\n", g_checks, bad);
  return bad;
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    struct { const char *name; Impl impl; } mut[] = {
      {"allow ignores prefer_spec", REAL},
      {"allow ignores mandatory class repair", REAL},
      {"allow ignores pack_active", REAL},
      {"allow checks stage 0 only", REAL},
      {"allow checks stage 1 only", REAL},
      {"allow ignores spec's own pack stages", REAL},
      {"allow = wrong rule (spec always wins)", REAL},
      {"keep ignores prefer_spec", REAL},
      {"keep swaps stages", REAL},
      {"keep = wrong rule (one packed stage keeps both)", REAL},
      {"free ignores keep", REAL},
      {"free whole-or-nothing", REAL},
      {"skip = wrong rule (any packed stage)", REAL},
      {"skip ignores want mask", REAL},
      {"skip ignores prefer_spec", REAL},
      {"skip ignores pack_active", REAL},
      {"skip needs both stages", REAL},
      {"skip never", REAL},
      {"stages ignore keep", REAL},
      {"stages ignore compute (PS bit on CS)", REAL},
      {"stages = wrong rule (all or none)", REAL},
      {"stages ignore candidates", REAL},
    };
    unsigned i = 0;
    mut[i++].impl.allow = m_allow_ignore_pref;
    mut[i++].impl.allow = m_allow_ignore_mandatory;
    mut[i++].impl.allow = m_allow_ignore_active;
    mut[i++].impl.allow = m_allow_only_p0;
    mut[i++].impl.allow = m_allow_only_p1;
    mut[i++].impl.allow = m_allow_any_base_pack;
    mut[i++].impl.allow = m_allow_old_behaviour;
    mut[i++].impl.keep = m_keep_ignore_pref;
    mut[i++].impl.keep = m_keep_swapped;
    mut[i++].impl.keep = m_keep_both_if_any;
    mut[i++].impl.free_ = m_free_ignore_keep;
    mut[i++].impl.free_ = m_free_whole_or_nothing;
    mut[i++].impl.skip = m_skip_pre_r86_55;
    mut[i++].impl.skip = m_skip_ignore_want;
    mut[i++].impl.skip = m_skip_ignore_pref;
    mut[i++].impl.skip = m_skip_ignore_active;
    mut[i++].impl.skip = m_skip_both_needed;
    mut[i++].impl.skip = m_skip_never;
    mut[i++].impl.stages = m_stages_ignore_keep;
    mut[i++].impl.stages = m_stages_ignore_cs;
    mut[i++].impl.stages = m_stages_all_or_none;
    mut[i++].impl.stages = m_stages_ignore_cand;
    const unsigned n = sizeof mut / sizeof mut[0];
    if (i != n) { fprintf(stderr, "mutant table mismatch %u != %u\n", i, n); return 2; }
    unsigned caught = 0;
    for (i = 0; i < n; ++i) {
      int bad = run_checks(&mut[i].impl, 0);
      printf("  mutant %-48s %s (%d mismatches)\n", mut[i].name, bad ? "caught" : "MISSED", bad);
      caught += bad ? 1u : 0u;
    }
    if (caught == n) { printf("NEG CONTROL DETECTED ALL %u/%u\n", caught, n); return 1; }
    printf("NEG CONTROL MISSED %u/%u\n", n - caught, n);
    return 0;
  }
  int bad = run_checks(&REAL, 1);
  if (bad) return 1;
  printf("test_pack_spec_pref: OK\n");
  return 0;
}
