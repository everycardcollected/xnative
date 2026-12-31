// Exercise the same classifier that rt_registry_instances uses and check how each verdict is counted.
#include "exec_rt_instances.inc"
#include <math.h>
#include <stdio.h>
#include <string.h>

typedef unsigned int (*MatrixFn)(const float *m);
typedef unsigned int (*ClassFn)(unsigned int found, unsigned int blas_flags, unsigned int indexed, unsigned int count,
                                unsigned int has_id, unsigned int inst_flags, const float *m);
typedef unsigned int (*WordFn)(unsigned int cls);
typedef struct { const char *name; MatrixFn matrix; ClassFn cls; WordFn word, options; } Impl;

static int g_fail;
#define CHECK(c) do { if (!(c)) { ++g_fail; if (verbose) fprintf(stderr, "  FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

// Row-major 3x4: rows (m0 m1 m2 | m3), (m4 m5 m6 | m7), (m8 m9 m10 | m11).
static void setRows(float *m, float a, float b, float c, float tx, float d, float e, float f, float ty,
                    float g, float h, float i, float tz) {
  const float v[12] = {a, b, c, tx, d, e, f, ty, g, h, i, tz};
  memcpy(m, v, sizeof v);
}

static void checkMatrix(const Impl *x, int verbose) {
  float m[12];
  setRows(m, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0);
  CHECK(x->matrix(m));                                   // identity
  // A car: yaw 30 deg + world translation in the thousands (Street / Yard coordinates).
  float c = 0.8660254f, s = 0.5f;
  setRows(m, c, 0, s, -1834.25f, 0, 1, 0, 27.5f, -s, 0, c, 4410.75f);
  CHECK(x->matrix(m));
  setRows(m, -1, 0, 0, 12, 0, 1, 0, 0, 0, 0, 1, 0);      // mirrored (negative determinant)
  CHECK(x->matrix(m));
  setRows(m, c, 0, -s, 5, 0, -1, 0, 0, -s, 0, -c, 9);    // rotation x mirror, det = +1 after two flips
  CHECK(x->matrix(m));
  setRows(m, 0.01f, 0, 0, 0, 0, 0.01f, 0, 0, 0, 0, 0.01f, 0); // det 1e-6
  CHECK(x->matrix(m));
  setRows(m, 100, 0, 0, 0, 0, 40, 0, 0, 0, 0, 3, 0);     // non-uniform scale
  CHECK(x->matrix(m));
  setRows(m, 1, 0.75f, 0, 0, 0, 1, 0.25f, 0, 0, 0, 1, 0); // shear
  CHECK(x->matrix(m));
  setRows(m, 1, 0, 0, 9.5e9f, 0, 1, 0, 0, 0, 0, 1, -1e10f); // translation at the 1e10 limit
  CHECK(x->matrix(m));
  setRows(m, 1e-3f, 0, 0, 0, 0, 1e-3f, 0, 0, 0, 0, 1e-3f, 0); // det 1e-9: still a valid (tiny) caster
  CHECK(x->matrix(m));

  memset(m, 0, sizeof m);
  CHECK(!x->matrix(m));                                  // all zero (collapsed)
  setRows(m, 1, 0, 0, 3, 0, 0, 0, 4, 0, 0, 1, 5);        // y scale 0: singular
  CHECK(!x->matrix(m));
  setRows(m, -0.0f, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0);    // det -0
  CHECK(!x->matrix(m));
  setRows(m, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0);
  m[5] = NAN;
  CHECK(!x->matrix(m));
  m[5] = 1; m[7] = NAN;                                  // NaN translation
  CHECK(!x->matrix(m));
  m[7] = INFINITY;
  CHECK(!x->matrix(m));
  m[7] = -2e10f;                                         // beyond the 1e10 bound
  CHECK(!x->matrix(m));
  m[7] = 0; m[0] = 1.0000001e10f;
  CHECK(!x->matrix(m));
  CHECK(execRtInstBits(1e10f) == 0x501502f9u);           // the exact bound the GPU compares against
}

enum { V = 1u, BAD = 4u, OPQ = 8u, DIRECT = 16u };

// Why a transform is refused. Each kind is told apart by one planted transform; no kind may take another's.
static void checkXformKind(const Impl *x, int verbose) {
  static const struct { unsigned int want; float m[12]; } k[] = {
    {RT_ST_XF_LINE, {0, 0, 0, 5, 0, 0, 0, 6, 0, 0, 0, 7}},                   // a point
    {RT_ST_XF_LINE, {0, 0, 0, 5, 0, 3, 0, 6, 0, 0, 0, 7}},                   // one axis left
    {RT_ST_XF_LINE, {1, 2, 3, 0, 2, 4, 6, 0, 3, 6, 9, 0}},                   // all axes on one line, none zero
    {RT_ST_XF_FLAT, {1, 0, 0, 5, 0, 0, 0, 6, 0, 0, 1, 7}},                   // one axis zero
    {RT_ST_XF_FLAT, {1, 0, 1, 0, 0, 1, 1, 0, 0, 0, 0, 0}},                   // three axes in one plane, none zero
    {RT_ST_XF_FLAT, {1e-15f, 0, 0, 0, 0, 1e-15f, 0, 0, 0, 0, 0, 0}},         // the same, very small
    {RT_ST_XF_TINY, {1e-16f, 0, 0, 0, 0, 1e-16f, 0, 0, 0, 0, 1e-16f, 0}},    // a volume the test rounds to zero
    {RT_ST_XF_GARBAGE, {1, 0, 0, NAN, 0, 1, 0, 0, 0, 0, 1, 0}},
    {RT_ST_XF_GARBAGE, {2e10f, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}},
  };
  for (unsigned int i = 0; i < sizeof k / sizeof *k; ++i) {
    CHECK(!x->matrix(k[i].m));
    const unsigned int got = rt_inst_xform_word(k[i].m);
    if (got != k[i].want && verbose) fprintf(stderr, "  transform %u: word %u, not %u\n", i, got, k[i].want);
    CHECK(got == k[i].want);
  }
  const float thin[12] = {1, 0, 0, 0, 0, 1e-6f, 0, 0, 0, 0, 1, 0};           // thin, not flat: stays in the scene
  CHECK(x->matrix(thin));
}

static void checkClass(const Impl *x, int verbose) {
  float ok[12], bad[12] = {0};
  setRows(ok, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0);
  unsigned int live = V | 2u | DIRECT;                   // flags of a registered direct BLAS
  CHECK(x->cls(1, live, 900, 900, 1, 0, ok) == RT_INST_ACTIVE);
  CHECK(x->cls(1, live | OPQ, 900, 900, 1, 1u | 2u | 4u, ok) == RT_INST_ACTIVE); // cull-disable|ccw|opaque
  CHECK(x->cls(1, live, 900, 900, 1, 8u, ok) == RT_INST_ACTIVE);                  // force non-opaque
  CHECK(x->cls(0, 0, 0, 0, 0, 0, ok) == RT_INST_MISSING);
  CHECK(x->cls(0, 0, 0, 0, 0, 0, bad) == RT_INST_MISSING);                        // missing wins
  CHECK(x->cls(1, live, 899, 900, 1, 0, ok) == RT_INST_UNINDEXED);                // decode failed / pending
  CHECK(x->cls(1, live, 0, 900, 1, 0, ok) == RT_INST_UNINDEXED);
  CHECK(x->cls(1, live, 900, 900, 0, 0, ok) == RT_INST_UNINDEXED);                // no resource id
  CHECK(x->cls(1, 0, 900, 900, 1, 0, ok) == RT_INST_UNINDEXED);                   // tombstoned / not valid
  CHECK(x->cls(1, V | BAD, 1, 1, 1, 0, ok) == RT_INST_UNINDEXED);                 // permanent bad sentinel
  CHECK(x->cls(1, live, 0, 900, 1, 12u, bad) == RT_INST_UNINDEXED);               // unindexed wins
  CHECK(x->cls(1, live, 900, 900, 1, 12u, ok) == RT_INST_BAD_FLAGS);              // FORCE_OPAQUE|FORCE_NON_OPAQUE
  CHECK(x->cls(1, live, 900, 900, 1, 12u, bad) == RT_INST_BAD_FLAGS);             // flags before matrix
  CHECK(x->cls(1, live, 900, 900, 1, 0, bad) == RT_INST_BAD_XFORM);
  CHECK(x->cls(1, V | 2u, 1, 1, 1, 0, ok) == RT_INST_ACTIVE);                     // legacy (non-direct) entry
}

// The four flags as Metal gets them, for every value of the byte and with the bits below it planted.
static void checkOptions(const Impl *x, int verbose) {
  float ok[12];
  setRows(ok, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0);
  for (unsigned int b = 0; b < 256u; ++b)
    for (unsigned int low = 0; low < 2u; ++low) {
      const unsigned int word = b << 24 | (low ? 0xffffffu : 0u), o = x->options(word);
      CHECK((o & 3u) == (b & 3u) && o < 16u);              // culling and winding as the game says
      CHECK((o & 12u) != 12u);                              // Metal never sees both
      CHECK(((o & 12u) != 0u) == ((b & 12u) != 0u));        // and no flag gets lost or made up
      for (unsigned int tri = 0; tri < 2u; ++tri) {
        const unsigned int console = (tri | (word >> 26 & 3u)) == 1u;           // what the game's shaders ask
        const unsigned int metal = o & 8u ? 0u : o & 4u ? 1u : tri;
        CHECK(console == metal);
      }
      CHECK(x->cls(1, V | 2u | DIRECT, 9, 9, 1, o, ok) == RT_INST_ACTIVE);      // so the object stays in the scene
    }
}

// Mirror of rt_registry_instances' counting for an active guest instance (mask != 0, BLAS VA set).
typedef struct { unsigned int found, blas_flags, indexed, count, has_id, mask, inst_flags; float m[12]; } Inst;

static void countInst(const Impl *x, const Inst *in, unsigned int n, unsigned int *w) {
  memset(w, 0, RT_ST_WORDS * sizeof *w);
  for (unsigned int i = 0; i < n; ++i) {
    unsigned int cls = x->cls(in[i].found, in[i].blas_flags, in[i].indexed, in[i].count, in[i].has_id,
                              in[i].inst_flags, in[i].m);
    w[RT_ST_TOTAL]++;
    w[x->word(cls)]++;
    if (in[i].mask & RT_DIAG_SHADOW_MASK) w[cls == RT_INST_ACTIVE ? RT_ST_SHADOW_ON : RT_ST_SHADOW_OFF]++;
  }
}

static void checkStats(const Impl *x, int verbose) {
  // Header words keep the RtMissBuf names (exec_rt.m asserts the offsets too).
  CHECK(RT_ST_TOTAL == 1 && RT_ST_RESOLVED == 2 && RT_ST_MISSING == 3 && RT_ST_UNINDEXED == 4);
  CHECK(RT_ST_SAMPLES + RT_ST_MAX_SAMPLES * RT_ST_SAMPLE_WORDS == RT_ST_WORDS && RT_ST_NSAMPLES < RT_ST_SAMPLES);
  unsigned int seen = 0;
  for (unsigned int c = 0; c < RT_INST_CLASSES; ++c) {
    unsigned int w = x->word(c);
    CHECK(w >= RT_ST_RESOLVED && w <= RT_ST_BAD_FLAGS && w < RT_ST_GUEST_OFF);
    CHECK((w == RT_ST_RESOLVED) == (c == RT_INST_ACTIVE));
    if (w < 32) seen |= 1u << w;
  }
  CHECK(seen == ((1u << RT_ST_RESOLVED) | (1u << RT_ST_MISSING) | (1u << RT_ST_UNINDEXED) |
                 (1u << RT_ST_BAD_XFORM) | (1u << RT_ST_BAD_FLAGS)));

  // A street frame: 3 resolved casters (one is the player car, shadow mask 0xa0), plus the failure modes.
  Inst in[8];
  memset(in, 0, sizeof in);
  for (unsigned int i = 0; i < 8; ++i) {
    in[i] = (Inst){1, V | 2u | DIRECT, 64, 64, 1, 0xffu, 0, {0}};
    setRows(in[i].m, 1, 0, 0, (float)i, 0, 1, 0, 0, 0, 0, 1, 0);
  }
  in[1].mask = 0xa0u;                                    // player car: active caster
  in[3].mask = 0xa0u; memset(in[3].m, 0, sizeof in[3].m); in[3].m[3] = 7; // singular, translated: bad xform
  in[4].found = 0;                                       // BLAS never registered
  in[5].indexed = 0;                                     // decode rejected
  in[6].inst_flags = 12u;                                // contradictory opacity
  in[7].mask = 0x10u;                                    // active, but not shadow-eligible
  unsigned int w[RT_ST_WORDS];
  countInst(x, in, 8, w);
  CHECK(w[RT_ST_TOTAL] == 8 && w[RT_ST_RESOLVED] == 4);
  CHECK(w[RT_ST_MISSING] == 1 && w[RT_ST_UNINDEXED] == 1 && w[RT_ST_BAD_XFORM] == 1 && w[RT_ST_BAD_FLAGS] == 1);
  CHECK(w[RT_ST_RESOLVED] + w[RT_ST_MISSING] + w[RT_ST_UNINDEXED] + w[RT_ST_BAD_XFORM] + w[RT_ST_BAD_FLAGS] ==
        w[RT_ST_TOTAL]);
  // mask 0xff counts as shadow-eligible too: 0,2 active + 4,5,6 dropped; 1 active, 3 dropped (0xa0); 7 no.
  CHECK(w[RT_ST_SHADOW_ON] == 3 && w[RT_ST_SHADOW_OFF] == 4);
}

static void checkMslText(int verbose) {
  const char *t = exec_rt_instances;
  CHECK(strstr(t, "static inline unsigned int rt_inst_class(") != NULL);
  CHECK(strstr(t, "rt_inst_matrix_ok(const device float *m)") != NULL);
  CHECK(strstr(t, "as_type<unsigned int>(1e10f)") != NULL);
  CHECK(strstr(t, "RT_DIAG_SHADOW_MASK = 0xa0u") != NULL);
  CHECK(strstr(t, "stats + rt_inst_stat_word(cls)") != NULL);
  CHECK(strstr(t, "flags = rt_inst_options(src.contribution_flags);") != NULL && strstr(t, "d.options = flags;") != NULL);
  CHECK(strstr(t, "kernel void rt_registry_instances(") != NULL && strstr(t, "kernel void rt_direct_instances(") != NULL);
  CHECK(strstr(t, "inline bool rt_valid_matrix(const device float *m) { return rt_inst_matrix_ok(m) != 0u; }") != NULL);
}

// ---- mutants ------------------------------------------------------------------------------------------------
static unsigned int realMatrix(const float *m) { return rt_inst_matrix_ok(m); }
static unsigned int realClass(unsigned int a, unsigned int b, unsigned int c, unsigned int d, unsigned int e,
                              unsigned int f, const float *m) { return rt_inst_class(a, b, c, d, e, f, m); }
static unsigned int realOptions(unsigned int w) { return rt_inst_options(w); }
static unsigned int bothKept(unsigned int w) { return w >> 24 & 15u; }
static unsigned int solidWins(unsigned int w) { unsigned int f = w >> 24 & 15u; return (f & 12u) == 12u ? f & ~8u : f; }
static unsigned int bothGone(unsigned int w) { unsigned int f = w >> 24 & 15u; return (f & 12u) == 12u ? f & 3u : f; }
static unsigned int realWord(unsigned int c) { return rt_inst_stat_word(c); }

// Count a masked instance as resolved to check that a bad transform is detected.
static unsigned int oldWord(unsigned int c) { return c == RT_INST_BAD_XFORM ? RT_ST_RESOLVED : rt_inst_stat_word(c); }
// Over-strict: rejects mirrored vehicles (det < 0).
static unsigned int mirrorStrict(const float *m) {
  float det = m[0] * (m[5] * m[10] - m[6] * m[9]) + m[1] * (m[6] * m[8] - m[4] * m[10]) +
              m[2] * (m[4] * m[9] - m[5] * m[8]);
  return rt_inst_matrix_ok(m) && det > 0.0f;
}
// Over-strict: an "orthonormal" tolerance check rejects scaled / sheared transforms.
static unsigned int unitStrict(const float *m) {
  float det = m[0] * (m[5] * m[10] - m[6] * m[9]) + m[1] * (m[6] * m[8] - m[4] * m[10]) +
              m[2] * (m[4] * m[9] - m[5] * m[8]);
  return rt_inst_matrix_ok(m) && fabsf(fabsf(det) - 1.0f) < 1e-3f;
}
// Under-strict: no determinant test.
static unsigned int noDet(const float *m) {
  for (unsigned int i = 0; i < 12; ++i) if ((execRtInstBits(m[i]) & 0x7fffffffu) > execRtInstBits(1e10f)) return 0;
  return 1;
}
// Under-strict: float compare lets NaN through.
static unsigned int nanBlind(const float *m) {
  for (unsigned int i = 0; i < 12; ++i) if (fabsf(m[i]) > 1e10f) return 0;
  return rt_inst_matrix_ok(m) || m[5] != m[5] || m[7] != m[7];
}
static unsigned int noIndexed(unsigned int a, unsigned int b, unsigned int c, unsigned int d, unsigned int e,
                              unsigned int f, const float *m) { (void)c; return rt_inst_class(a, b, d, d, e, f, m); }
static unsigned int noFlags(unsigned int a, unsigned int b, unsigned int c, unsigned int d, unsigned int e,
                            unsigned int f, const float *m) { (void)f; return rt_inst_class(a, b, c, d, e, 0, m); }
// Classifier built on a mutant matrix predicate.
static MatrixFn g_mx;
static unsigned int mxClass(unsigned int a, unsigned int b, unsigned int c, unsigned int d, unsigned int e,
                            unsigned int f, const float *m) {
  unsigned int r = rt_inst_class(a, b, c, d, e, f, m);
  if (r == RT_INST_ACTIVE || r == RT_INST_BAD_XFORM) r = g_mx(m) ? RT_INST_ACTIVE : RT_INST_BAD_XFORM;
  return r;
}

static int runAll(const Impl *x, int verbose) {
  g_fail = 0;
  if (x->cls == mxClass) g_mx = x->matrix;
  checkMatrix(x, verbose);
  checkXformKind(x, verbose);
  checkClass(x, verbose);
  checkOptions(x, verbose);
  checkStats(x, verbose);
  return g_fail;
}

int main(int argc, char **argv) {
  const Impl real = {"real", realMatrix, realClass, realWord, realOptions};
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    const Impl mutants[] = {
      {"old-resolved-counter", realMatrix, realClass, oldWord, realOptions},
      {"mirror-strict", mirrorStrict, mxClass, realWord, realOptions},
      {"unit-det-strict", unitStrict, mxClass, realWord, realOptions},
      {"no-det", noDet, mxClass, realWord, realOptions},
      {"nan-blind", nanBlind, mxClass, realWord, realOptions},
      {"no-indexed", realMatrix, noIndexed, realWord, realOptions},
      {"no-flags", realMatrix, noFlags, realWord, realOptions},
      {"both-kept", realMatrix, realClass, realWord, bothKept},
      {"solid-wins", realMatrix, realClass, realWord, solidWins},
      {"both-gone", realMatrix, realClass, realWord, bothGone},
    };
    unsigned int n = sizeof mutants / sizeof *mutants, caught = 0;
    for (unsigned int i = 0; i < n; ++i) {
      int f = runAll(&mutants[i], 0);
      printf("  mutant %-22s %s (%d checks failed)\n", mutants[i].name, f ? "DETECTED" : "MISSED", f);
      caught += f != 0;
    }
    if (caught == n) {
      printf("NEG CONTROL DETECTED ALL %u/%u\n", caught, n);
      return 1;
    }
    printf("NEG CONTROL MISSED %u/%u\n", n - caught, n);
    return 2;
  }
  int f = runAll(&real, 1);
  g_fail = 0;
  checkMslText(1);
  f += g_fail;
  if (f) {
    fprintf(stderr, "test_rt_inst_diag: %d check(s) FAILED\n", f);
    return 1;
  }
  puts("test_rt_inst_diag: transform predicate, verdict table, verdict counters and MSL embedding passed");
  return 0;
}
