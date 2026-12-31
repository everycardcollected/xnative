// Which Metal views a texture gives a shader (src/exec/exec_msc_typeview.h): the plan by view type, the UAV descriptor of a view row (xnLsUavDesc),
// the slot in gpuEnv.tag (xnEnvTag), and when an atomic may be bound with Apple's converter: the parity rule, and for 64 bits xnMscUavBindable
// (static) and xnMscUavBindable64 (by row: Apple9, XNATIVE_MSC_ATOM64, an RG32Uint view over RG32Uint with ShaderAtomic). CPU only. --neg: wrong
// expectations and broken rules must each be caught; prints NEG CONTROL DETECTED ALL n/n and exits 1.
#include "exec_rb_slots.h"
#include "exec_msc_typeview.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

// the plan by view type
static const char *tn(uint32_t t) {
  static const char *n[] = {"1D", "1DArray", "2D", "2DArray", "2DMS", "Cube", "CubeArray", "3D", "2DMSArray", "Buffer"};
  return t < 10u ? n[t] : "?";
}

// The expectation, written out by itself: the supported pairs and their slice counts, for a square single-sample readable texture. Returns the
// expected slice count (> 0) or 0 when the pair must be refused.
static uint32_t oracle(uint32_t src, uint32_t want, uint32_t arr) {
  if (src == XN_TT_2D && want == XN_TT_2D_ARRAY) return arr == 1u ? 1u : 0u;
  if (src == XN_TT_2D_ARRAY && want == XN_TT_2D) return arr == 1u ? 1u : 0u;
  if (src == XN_TT_2D_ARRAY && want == XN_TT_CUBE) return arr == 6u ? 6u : 0u;
  if (src == XN_TT_CUBE && want == XN_TT_2D_ARRAY) return arr == 1u ? 6u : 0u;
  if (src == XN_TT_CUBE && want == XN_TT_CUBE_ARRAY) return arr == 1u ? 6u : 0u;
  if (src == XN_TT_CUBE_ARRAY && want == XN_TT_2D_ARRAY) return 6u * arr;
  if (src == XN_TT_CUBE_ARRAY && want == XN_TT_CUBE) return arr == 1u ? 6u : 0u;
  return 0u;
}

// Full 10 x 10 (source, wanted) matrix over several array lengths.
static void test_tv_matrix(int neg, uint32_t *planted, uint32_t *found) {
  const uint32_t arrs[] = {1u, 2u, 6u, 7u, 12u};
  for (uint32_t src = 0; src < 10u; src++)
    for (uint32_t want = 0; want < 10u; want++)
      for (uint32_t ai = 0; ai < sizeof arrs / sizeof arrs[0]; ai++) {
        const uint32_t arr = arrs[ai];
        XnTvPlan pl;
        int r = xnMscTypeViewPlan(src, want, arr, 64u, 64u, 1u, 1, 0, &pl);
        uint32_t exp = src == want ? 0u : oracle(src, want, arr);
        if (neg && src == XN_TT_2D_ARRAY && want == XN_TT_2D && arr == 2u) {
          (*planted)++;   // planted: the oracle wrongly allows a 2-slice array as 2D
          if (r != XN_TV_OK) (*found)++;
          continue;
        }
        if (neg && src == XN_TT_CUBE && want == XN_TT_CUBE_ARRAY && arr == 1u) {
          (*planted)++;   // planted: the oracle wrongly expects 1 slice
          if (r == XN_TV_OK && pl.slice_count != 1u) (*found)++;
          continue;
        }
        if (neg) continue;
        if (src == want) {
          CHECK(r == XN_TV_SAME, "%s->%s arr=%u: same type must be XN_TV_SAME (got %d)", tn(src), tn(want), arr, r);
        } else if (exp) {
          CHECK(r == XN_TV_OK, "%s->%s arr=%u: want OK, got %d", tn(src), tn(want), arr, r);
          CHECK(pl.slice_base == 0u && pl.slice_count == exp, "%s->%s arr=%u: slices [%u,+%u) want [0,+%u)",
                tn(src), tn(want), arr, pl.slice_base, pl.slice_count, exp);
        } else {
          CHECK(r != XN_TV_OK, "%s->%s arr=%u: must be refused", tn(src), tn(want), arr);
          CHECK(pl.slice_count == 0u, "%s->%s arr=%u: a refused plan must be empty", tn(src), tn(want), arr);
        }
      }
}

static void test_tv_edges(void) {
  XnTvPlan pl;
  // Never 1D / 1DArray (the MSC 2D-mirror path), 3D, multisample, buffer, or 2D -> Cube.
  CHECK(xnMscTypeViewPlan(XN_TT_1D, XN_TT_2D, 1, 64, 1, 1, 1, 0, &pl) == XN_TV_PAIR, "1D -> 2D refused");
  CHECK(xnMscTypeViewPlan(XN_TT_2D, XN_TT_1D, 1, 64, 1, 1, 1, 0, &pl) == XN_TV_PAIR, "2D -> 1D refused");
  CHECK(xnMscTypeViewPlan(XN_TT_1D_ARRAY, XN_TT_2D_ARRAY, 4, 64, 1, 1, 1, 0, &pl) == XN_TV_PAIR, "1DArray -> 2DArray refused");
  CHECK(xnMscTypeViewPlan(XN_TT_3D, XN_TT_2D_ARRAY, 1, 64, 64, 1, 1, 0, &pl) == XN_TV_PAIR, "3D refused");
  CHECK(xnMscTypeViewPlan(XN_TT_2D, XN_TT_CUBE, 1, 64, 64, 1, 1, 0, &pl) == XN_TV_PAIR, "2D -> Cube refused");
  CHECK(xnMscTypeViewPlan(XN_TT_2D_MS, XN_TT_2D, 1, 64, 64, 4, 1, 0, &pl) == XN_TV_USAGE, "multisample refused");
  CHECK(xnMscTypeViewPlan(XN_TT_BUFFER, XN_TT_2D, 1, 64, 1, 1, 1, 0, &pl) == XN_TV_PAIR, "texture buffer refused");
  CHECK(xnMscTypeViewPlan(XN_TT_2D_ARRAY, XN_TT_CUBE_ARRAY, 6, 64, 64, 1, 1, 0, &pl) == XN_TV_PAIR, "2DArray -> CubeArray outside the matrix");
  // Cubes need square faces.
  CHECK(xnMscTypeViewPlan(XN_TT_2D_ARRAY, XN_TT_CUBE, 6, 64, 32, 1, 1, 0, &pl) == XN_TV_SQUARE, "2DArray[6] non-square -> Cube refused");
  CHECK(xnMscTypeViewPlan(XN_TT_CUBE, XN_TT_2D_ARRAY, 1, 64, 32, 1, 1, 0, &pl) == XN_TV_SQUARE, "non-square cube refused");
  CHECK(xnMscTypeViewPlan(XN_TT_CUBE_ARRAY, XN_TT_2D_ARRAY, 2, 32, 64, 1, 1, 0, &pl) == XN_TV_SQUARE, "non-square cube array refused");
  // Slice counts.
  CHECK(xnMscTypeViewPlan(XN_TT_2D_ARRAY, XN_TT_2D, 4, 64, 64, 1, 1, 0, &pl) == XN_TV_SLICES, "2DArray[4] -> 2D refused");
  CHECK(xnMscTypeViewPlan(XN_TT_2D_ARRAY, XN_TT_CUBE, 12, 64, 64, 1, 1, 0, &pl) == XN_TV_SLICES, "2DArray[12] -> Cube refused");
  CHECK(xnMscTypeViewPlan(XN_TT_CUBE_ARRAY, XN_TT_CUBE, 2, 64, 64, 1, 1, 0, &pl) == XN_TV_SLICES, "CubeArray[2] -> Cube refused");
  CHECK(xnMscTypeViewPlan(XN_TT_CUBE_ARRAY, XN_TT_2D_ARRAY, 0x40000000u, 64, 64, 1, 1, 0, &pl) == XN_TV_SLICES, "6*arr overflow refused");
  CHECK(xnMscTypeViewPlan(XN_TT_CUBE_ARRAY, XN_TT_2D_ARRAY, 3, 64, 64, 1, 1, 0, &pl) == XN_TV_OK && pl.slice_count == 18u, "CubeArray[3] -> 2DArray[18]");
  // Usage: ShaderRead required; framebuffer-only, empty textures refused.
  CHECK(xnMscTypeViewPlan(XN_TT_2D, XN_TT_2D_ARRAY, 1, 64, 64, 1, 0, 0, &pl) == XN_TV_USAGE, "no ShaderRead refused");
  CHECK(xnMscTypeViewPlan(XN_TT_2D, XN_TT_2D_ARRAY, 1, 64, 64, 1, 1, 1, &pl) == XN_TV_USAGE, "framebuffer-only refused");
  CHECK(xnMscTypeViewPlan(XN_TT_2D, XN_TT_2D_ARRAY, 1, 0, 64, 1, 1, 0, &pl) == XN_TV_USAGE, "zero width refused");
  CHECK(xnMscTypeViewPlan(XN_TT_2D, XN_TT_2D_ARRAY, 1, 64, 0, 1, 1, 0, &pl) == XN_TV_USAGE, "zero height refused");
  CHECK(xnMscTypeViewPlan(XN_TT_2D, XN_TT_2D_ARRAY, 0, 64, 64, 1, 1, 0, &pl) == XN_TV_USAGE, "zero arrayLength refused");
  // A 2D source always reports arrayLength 1; anything else is inconsistent and refused.
  CHECK(xnMscTypeViewPlan(XN_TT_2D, XN_TT_2D_ARRAY, 2, 64, 64, 1, 1, 0, &pl) == XN_TV_SLICES, "2D with arrayLength 2 refused");
  // Non-square 2D <-> 2DArray is fine.
  CHECK(xnMscTypeViewPlan(XN_TT_2D, XN_TT_2D_ARRAY, 1, 640, 360, 1, 1, 0, &pl) == XN_TV_OK && pl.slice_count == 1u, "non-square 2D -> 2DArray");
  CHECK(xnMscTypeViewPlan(XN_TT_2D_ARRAY, XN_TT_2D, 1, 640, 360, 1, 1, 0, &pl) == XN_TV_OK && pl.slice_count == 1u, "non-square 2DArray[1] -> 2D");
  // Same type wins over every usage refusal (nothing to make); out may be NULL.
  CHECK(xnMscTypeViewPlan(XN_TT_2D, XN_TT_2D, 1, 0, 0, 4, 0, 1, &pl) == XN_TV_SAME && pl.slice_count == 0u, "same type");
  CHECK(xnMscTypeViewPlan(XN_TT_2D, XN_TT_2D_ARRAY, 1, 64, 64, 1, 1, 0, NULL) == XN_TV_OK, "NULL out");
}

// the levels of a type view (xnTvLevels, xnTvKept)
// By walking: the first and the number of root's levels that are among the shown ones. None is: one level, the nearest.
static void levels_oracle(uint32_t from, uint32_t to, uint32_t held, uint32_t have, uint32_t *at, uint32_t *count) {
  *at = 0; *count = 0;
  for (uint32_t m = 0; m < have; m++) if (held + m >= from && held + m < to) { if (!*count) *at = m; ++*count; }
  if (!*count) { *at = from >= held + have ? have - 1u : 0u; *count = 1u; }
}
static void test_tv_levels(void) {
  uint32_t at, n, wat, wn;
  for (uint32_t held = 0; held < 6; held++)
    for (uint32_t have = 1; have < 11; have++)
      for (uint32_t from = 0; from < 15; from++)
        for (uint32_t to = from + 1; to < 16; to++) {
          const XnTvKey k = {1, 2, (uint8_t)from, (uint8_t)to};
          xnTvLevels(&k, held, have, &at, &n);
          levels_oracle(from, to, held, have, &wat, &wn);
          CHECK(at == wat && n == wn, "shown %u..%u of a texture with %u from %u on: got %u +%u, want %u +%u", from, to, have, held, at, n, wat, wn);
        }
  xnTvLevels(&(XnTvKey){1, 2, 0, 0}, 3, 8, &at, &n);
  CHECK(at == 0 && n == 8, "no range: all levels");
  const XnTvKey k = {1, 2, 3, 11};
  CHECK(xnTvKept(&k, &(XnTvKey){1, 2, 3, 11}), "the same row: kept");
  CHECK(!xnTvKept(&k, &(XnTvKey){1, 2, 2, 11}), "a finer level is shown, the row's ID came back: not kept");
  CHECK(!xnTvKept(&k, &(XnTvKey){1, 2, 3, 10}), "a coarser level is hidden: not kept");
  CHECK(!xnTvKept(&k, &(XnTvKey){1, 9, 3, 11}), "new storage: not kept");
  CHECK(!xnTvKept(&k, &(XnTvKey){9, 2, 3, 11}), "another view in the row: not kept");
}
static void neg_tv_levels(uint32_t *planted, uint32_t *found) {
  const XnTvKey was = {1, 2, 3, 11}, now = {1, 2, 2, 11};   // the range has changed, and the ID came back
  *planted += 1; *found += (was.src == now.src) != xnTvKept(&was, &now);                        // kept by the row's ID alone
  uint32_t at, n;
  xnTvLevels(&was, 1, 10, &at, &n);
  *planted += 2; *found += !(at == 0u && n == 10u); *found += at != was.from;                   // all levels, as before; `held` forgotten
}

// view-row UAV descriptors (xnLsUavDesc)
enum { VIEW_ROWS = 8192u, MAX_R = EXEC_RB_SLOT_BYTES * 8u };

// One guest descriptor as the stage would read it: read_ok and its 8 words.
typedef struct { int read_ok; uint32_t w[8]; } Desc;
static Desc d_row(uint32_t row, uint32_t gen) {
  Desc d = {1, {XN_LS_VIEW_MAGIC, 0, 0, 0, row, gen, ~row, 0}};
  return d;
}
static Desc d_null(void) { Desc d = {1, {0}}; return d; }
static Desc d_unread(void) { Desc d = {0, {0}}; return d; }
static Desc d_foreign(void) { Desc d = {1, {0x12345678u, 0x9u, 0x3fff3fffu, 0u, 0u, 0u, 0u, 0u}}; return d; }

static void test_uav_desc(void) {
  uint32_t row = 77u;
  Desc x = d_unread();
  CHECK(xnLsUavDesc(x.read_ok, x.w, VIEW_ROWS, MAX_R, &row) == XN_LSF_DESC && row == 0u, "unreadable descriptor refused");
  x = d_null();
  CHECK(xnLsUavDesc(x.read_ok, x.w, VIEW_ROWS, MAX_R, &row) == XN_LSF_OK && row == 0u, "all-zero descriptor: null UAV");
  x = d_foreign();
  CHECK(xnLsUavDesc(x.read_ok, x.w, VIEW_ROWS, MAX_R, &row) == XN_LSF_FOREIGN, "foreign T# refused");
  x = d_row(700u, 5u); x.w[6] ^= 1u;
  CHECK(xnLsUavDesc(x.read_ok, x.w, VIEW_ROWS, MAX_R, &row) == XN_LSF_FOREIGN, "broken ~row check refused");
  x = d_row(700u, 5u); x.w[0] ^= 0x100u;
  CHECK(xnLsUavDesc(x.read_ok, x.w, VIEW_ROWS, MAX_R, &row) == XN_LSF_FOREIGN, "wrong magic refused");
  x = d_row(0u, 5u);
  CHECK(xnLsUavDesc(x.read_ok, x.w, VIEW_ROWS, MAX_R, &row) == XN_LSF_ROW, "row 0 refused");
  x = d_row(VIEW_ROWS, 5u);
  CHECK(xnLsUavDesc(x.read_ok, x.w, VIEW_ROWS, MAX_R, &row) == XN_LSF_ROW, "row >= view_rows refused");
  x = d_row(100u, 5u);
  CHECK(xnLsUavDesc(x.read_ok, x.w, VIEW_ROWS, 100u, &row) == XN_LSF_ROW, "row >= slot bits refused");
  x = d_row(4435u, 0xdeadu);
  CHECK(xnLsUavDesc(x.read_ok, x.w, VIEW_ROWS, MAX_R, &row) == XN_LSF_OK && row == 4435u, "view row (any generation)");
  x = d_row(0x01000005u, 1u);   // high byte above the 24-bit row field
  CHECK(xnLsUavDesc(x.read_ok, x.w, VIEW_ROWS, MAX_R, &row) == XN_LSF_OK && row == 5u, "row is the low 24 bits");
  CHECK(xnLsUavDesc(1, NULL, VIEW_ROWS, MAX_R, &row) == XN_LSF_DESC, "NULL words refused");
  x = d_row(5000u, 1u);
  CHECK(xnLsUavDesc(x.read_ok, x.w, VIEW_ROWS, UINT32_MAX, &row) == XN_LSF_OK && row == 5000u, "UINT32_MAX: no extra bound");
}

// The gpuEnv.tag slot field
static void test_env_tag(void) {
  // env.tag: the op, + slot1 in bits 31..25 (the MSL reads tag >> 25 and accepts 1..64).
  CHECK(xnEnvTag(1234u, 0u) == 1234u, "no slot: tag == op");
  CHECK(xnEnvTag(1234u, 6u) >> 25 == 6u && (xnEnvTag(1234u, 6u) & XN_ENV_TAG_OP_MASK) == 1234u, "slot 5 + op");
  CHECK(xnEnvTag(77u, 65u) == 77u, "an out-of-range slot is never encoded");
  CHECK(xnEnvTag(0x03000005u, 2u) >> 25 == 2u, "a huge op keeps its slot field (op masked)");
  CHECK((XN_ENV_TAG_SLOT_MAX + 1u) << 25 >> 25 == XN_ENV_TAG_SLOT_MAX + 1u && EXEC_RB_SLOTS <= XN_ENV_TAG_SLOT_MAX,
        "64 slots fit the 7-bit field");
}

// MSC atomic parity
// The spec, written out independently of the header: what each (vcls, format, usage, mode) must return.
static int parity_oracle(uint32_t vcls, uint32_t fmt, uint32_t usage, int mode) {
  if (vcls != 1u) return XN_ATOM_REFUSE;
  if (fmt == 53u) return (usage & 0x20u) ? XN_ATOM_NATIVE : XN_ATOM_REFUSE;
  // No RG32 row. A 32-bit MSC atomic on a 64-bit RG32 texel is UB at every mode.
  // R8Uint parity requires ShaderWrite (0x02) so read-only R8Uint rows are never bound as atomic UAVs.
  if (fmt == 13u) return (mode >= 2 && (usage & 0x02u)) ? XN_ATOM_PAR_R8 : XN_ATOM_REFUSE;
  return XN_ATOM_REFUSE;
}
// Broken predicates (negative control only).
static int parity_bug_r8_mode1(uint32_t vcls, uint32_t fmt, uint32_t usage, int mode) {
  if (vcls == 1u && fmt == XN_PF_R8UINT && (usage & XN_TU_SHADER_WRITE) && mode >= 1) return XN_ATOM_PAR_R8;
  return xnMscAtomParityOk(vcls, fmt, usage, mode);
}
static int parity_bug_r8_no_write(uint32_t vcls, uint32_t fmt, uint32_t usage, int mode) {
  if (vcls == 1u && fmt == XN_PF_R8UINT && mode >= 2) return XN_ATOM_PAR_R8;
  return xnMscAtomParityOk(vcls, fmt, usage, mode);
}
static int parity_bug_rg_mode1(uint32_t vcls, uint32_t fmt, uint32_t usage, int mode) {   // XNATIVE_ATOM_PARITY's first mode
  if (vcls == 1u && (fmt == XN_PF_RG32UINT || fmt == XN_PF_RG32SINT) && mode >= 1) return XN_ATOM_PAR_RG;
  return xnMscAtomParityOk(vcls, fmt, usage, mode);
}
static int parity_bug_any_vcls(uint32_t vcls, uint32_t fmt, uint32_t usage, int mode) {
  (void)vcls;
  return xnMscAtomParityOk(1u, fmt, usage, mode);
}
typedef int (*ParityFn)(uint32_t, uint32_t, uint32_t, int);
// Every (vcls, format, usage, mode) of the matrix; returns the number of disagreements with the oracle.
static uint32_t parity_sweep(ParityFn fn, int report) {
  static const uint32_t fmts[] = {13u, 53u, 103u, 104u, 0u, 10u, 54u, 55u, 70u, 105u, 113u, 123u, 124u, 125u};
  static const uint32_t usages[] = {0x0u, 0x1u, 0x2u, 0x5u, 0x7u, 0x20u, 0x27u, 0x37u};
  uint32_t bad = 0;
  for (uint32_t vcls = 0; vcls < 5u; vcls++)
    for (size_t f = 0; f < sizeof fmts / sizeof *fmts; f++)
      for (size_t u = 0; u < sizeof usages / sizeof *usages; u++)
        for (int mode = 0; mode <= 3; mode++) {
          const int want = parity_oracle(vcls, fmts[f], usages[u], mode), got = fn(vcls, fmts[f], usages[u], mode);
          if (want != got) {
            bad++;
            if (report) CHECK(0, "parity vcls=%u fmt=%u usage=0x%x mode=%d: %d, want %d", vcls, fmts[f], usages[u], mode, got, want);
          } else if (report) {
            g_checks++;
          }
        }
  return bad;
}
static void test_atom_parity(void) {
  (void)parity_sweep(xnMscAtomParityOk, 1);
  // The named rows of the spec, explicitly.
  CHECK(xnMscAtomParityOk(1, XN_PF_R32UINT, 0x27u, 0) == XN_ATOM_NATIVE, "R32Uint+Atomic: native at mode 0");
  CHECK(xnMscAtomParityOk(1, XN_PF_R32UINT, 0x07u, 2) == XN_ATOM_REFUSE, "R32Uint without Atomic: refused at mode 2");
  CHECK(xnMscAtomParityOk(1, XN_PF_R8UINT, 0x01u, 2) == XN_ATOM_REFUSE, "read-only R8Uint without ShaderWrite: refused at mode 2");
  for (int m = 0; m <= 2; m++) {
    CHECK(xnMscAtomParityOk(1, XN_PF_RG32UINT, 0x07u, m) == XN_ATOM_REFUSE, "RG32Uint refused at mode %d", m);
    CHECK(xnMscAtomParityOk(1, XN_PF_RG32SINT, 0x07u, m) == XN_ATOM_REFUSE, "RG32Sint refused at mode %d", m);
    CHECK(xnMscAtomParityOk(1, XN_PF_RG32UINT, 0x27u, m) == XN_ATOM_REFUSE, "RG32Uint+Atomic refused at mode %d", m);
    CHECK(xnMscAtomParityOk(1, XN_PF_R8UINT, 0x07u, m) == (m >= 2 ? XN_ATOM_PAR_R8 : XN_ATOM_REFUSE), "R8Uint mode %d", m);
    CHECK(xnMscAtomParityOk(2, XN_PF_RG32UINT, 0x27u, m) == XN_ATOM_REFUSE, "vcls 2 refused at mode %d", m);
    CHECK(xnMscAtomParityOk(0, XN_PF_R32UINT, 0x27u, m) == XN_ATOM_REFUSE, "vcls 0 refused at mode %d", m);
    CHECK(xnMscAtomParityOk(1, 55u /* R32Float */, 0x27u, m) == XN_ATOM_REFUSE, "R32Float refused at mode %d", m);
    CHECK(xnMscAtomParityOk(1, 54u /* R32Sint */, 0x27u, m) == XN_ATOM_REFUSE, "R32Sint refused at mode %d", m);
  }
}

// Metal MTLTextureUsageShaderAtomic eligibility & XNATIVE_MSC_R32_ATOMIC_FIX resolve
static int shader_atomic_oracle(uint32_t fmt, uint32_t ty, uint32_t samples, int apple9, int sl) {
  if (samples > 1u) return 0;
  const int ty_ok = (ty == 0u || ty == 1u || ty == 2u || ty == 3u || ty == 5u || ty == 6u || ty == 7u);
  if (!ty_ok) return 0;
  if (sl && ty != 2u) return 0;
  if (fmt == 53u || fmt == 54u) return 1;
  if (fmt == 103u) return apple9 && !sl;
  return 0;
}
typedef int (*ShaderAtomicFn)(uint32_t, uint32_t, uint32_t, int, int);
static int sa_bug_r8uint(uint32_t f, uint32_t t, uint32_t s, int a9, int sl) {
  if (f == 13u && t == 2u && s == 1u) return 1;
  return xnTexAllowsShaderAtomic(f, t, s, a9, sl);
}
static int sa_bug_rg32sint(uint32_t f, uint32_t t, uint32_t s, int a9, int sl) {
  if (f == 104u && a9 && !sl && t == 2u && s == 1u) return 1;
  return xnTexAllowsShaderAtomic(f, t, s, a9, sl);
}
static int sa_bug_float(uint32_t f, uint32_t t, uint32_t s, int a9, int sl) {
  if (f == 55u && t == 2u && s == 1u) return 1;
  return xnTexAllowsShaderAtomic(f, t, s, a9, sl);
}
static int sa_bug_rgba8(uint32_t f, uint32_t t, uint32_t s, int a9, int sl) {
  if (f == 70u && t == 2u && s == 1u) return 1;
  return xnTexAllowsShaderAtomic(f, t, s, a9, sl);
}
static int sa_bug_bc7(uint32_t f, uint32_t t, uint32_t s, int a9, int sl) {
  if (f == 152u && t == 2u && s == 1u) return 1;
  return xnTexAllowsShaderAtomic(f, t, s, a9, sl);
}
static int sa_bug_depth(uint32_t f, uint32_t t, uint32_t s, int a9, int sl) {
  if (f == 252u && t == 2u && s == 1u) return 1;
  return xnTexAllowsShaderAtomic(f, t, s, a9, sl);
}
static int sa_bug_msaa(uint32_t f, uint32_t t, uint32_t s, int a9, int sl) {
  return xnTexAllowsShaderAtomic(f, t == 4u ? 2u : t, 1u, a9, sl) && (s >= 1u);
}
static int sa_bug_rg32_no_apple9(uint32_t f, uint32_t t, uint32_t s, int a9, int sl) {
  (void)a9;
  return xnTexAllowsShaderAtomic(f, t, s, 1, sl);
}
static int sa_bug_rg32_sl(uint32_t f, uint32_t t, uint32_t s, int a9, int sl) {
  if (f == 103u && a9 && sl && t == 2u && s == 1u) return 1;
  return xnTexAllowsShaderAtomic(f, t, s, a9, sl);
}
static int sa_bug_sl_non2d(uint32_t f, uint32_t t, uint32_t s, int a9, int sl) {
  (void)sl;
  return xnTexTypeAllowsShaderAtomic(t, s) && xnMtlFmtAllowsShaderAtomic(f, a9, 0);
}
static uint32_t shader_atomic_sweep(ShaderAtomicFn fn, int report) {
  static const uint32_t fmts[] = {
    0u, 10u, 13u, 23u, 53u, 54u, 55u, 70u, 80u, 81u, 103u, 104u, 105u, 123u,
    130u /* BC1 */, 134u /* BC3 */, 152u /* BC7 */, 250u /* D16 */, 252u /* D32F */, 253u /* S8 */, 260u /* D32S8 */
  };
  static const uint32_t samples[] = {1u, 2u, 4u, 8u};
  uint32_t bad = 0;
  for (size_t f = 0; f < sizeof fmts / sizeof *fmts; f++)
    for (uint32_t ty = 0; ty <= 10u; ty++)
      for (size_t s = 0; s < sizeof samples / sizeof *samples; s++)
        for (int a9 = 0; a9 <= 1; a9++)
          for (int sl = 0; sl <= 1; sl++) {
            const int want = shader_atomic_oracle(fmts[f], ty, samples[s], a9, sl);
            const int got = fn(fmts[f], ty, samples[s], a9, sl) != 0;
            if (want != got) {
              bad++;
              if (report && bad <= 8u)
                CHECK(0, "shader_atomic(fmt=%u ty=%u sc=%u a9=%d sl=%d)=%d want %d", fmts[f], ty, samples[s], a9, sl, got, want);
              else if (report) g_fail++;
            } else if (report) {
              g_checks++;
            }
          }
  return bad;
}
static int resolve_oracle(int explicit_p, int fix_on) {
  if (explicit_p >= 0) return explicit_p <= 0 ? 0 : explicit_p >= 2 ? 2 : 1;
  return fix_on ? 2 : 0;
}
typedef int (*ResolveFn)(int, int);
static int resolve_bug_ignore_fix_off(int ep, int fix_on) { (void)fix_on; return xnMscAtomParityResolve(ep, 1); }
static int resolve_bug_ignore_explicit_zero(int ep, int fix_on) { return xnMscAtomParityResolve(ep == 0 ? -1 : ep, fix_on); }
static uint32_t resolve_sweep(ResolveFn fn, int report) {
  static const int eps[] = {-1, 0, 1, 2, 3};
  uint32_t bad = 0;
  for (size_t i = 0; i < sizeof eps / sizeof *eps; i++)
    for (int fx = 0; fx <= 1; fx++) {
      const int want = resolve_oracle(eps[i], fx), got = fn(eps[i], fx);
      if (want != got) {
        bad++;
        if (report) CHECK(0, "resolve(%d, %d)=%d want %d", eps[i], fx, got, want);
      } else if (report) {
        g_checks++;
      }
    }
  return bad;
}
static void test_shader_atomic_elig(void) {
  (void)shader_atomic_sweep(xnTexAllowsShaderAtomic, 1);
  (void)resolve_sweep(xnMscAtomParityResolve, 1);
  // Named positive cases: R32Uint / R32Sint across 1D/2D/2DArray/Cube/3D private and 2D SharedLinear.
  CHECK(xnTexAllowsShaderAtomic(XN_PF_R32UINT, XN_TT_2D, 1u, 0, 0), "R32Uint 2D private allowed");
  CHECK(xnTexAllowsShaderAtomic(XN_PF_R32UINT, XN_TT_2D_ARRAY, 1u, 0, 0), "R32Uint 2DArray private allowed");
  CHECK(xnTexAllowsShaderAtomic(XN_PF_R32UINT, XN_TT_3D, 1u, 0, 0), "R32Uint 3D private allowed");
  CHECK(xnTexAllowsShaderAtomic(XN_PF_R32SINT, XN_TT_2D, 1u, 0, 0), "R32Sint 2D private allowed");
  CHECK(xnTexAllowsShaderAtomic(XN_PF_R32SINT, XN_TT_3D, 1u, 0, 0), "R32Sint 3D private allowed");
  CHECK(xnTexAllowsShaderAtomic(XN_PF_R32UINT, XN_TT_2D, 1u, 0, 1), "R32Uint 2D SharedLinear allowed");
  CHECK(xnTexAllowsShaderAtomic(XN_PF_R32SINT, XN_TT_2D, 1u, 0, 1), "R32Sint 2D SharedLinear allowed");
  CHECK(xnTexAllowsShaderAtomic(XN_PF_RG32UINT, XN_TT_2D, 1u, 1, 0), "RG32Uint 2D private Apple9 allowed");
  // Named negative cases: Metal-invalid formats / MSAA / SharedLinear RG32Uint / non-2D SharedLinear.
  CHECK(!xnTexAllowsShaderAtomic(XN_PF_R8UINT, XN_TT_2D, 1u, 1, 0), "R8Uint NEVER gets ShaderAtomic");
  CHECK(!xnTexAllowsShaderAtomic(XN_PF_R8UINT, XN_TT_2D, 1u, 1, 1), "R8Uint SharedLinear NEVER gets ShaderAtomic");
  CHECK(!xnTexAllowsShaderAtomic(XN_PF_RG32SINT, XN_TT_2D, 1u, 1, 0), "RG32Sint NEVER gets ShaderAtomic");
  CHECK(!xnTexAllowsShaderAtomic(XN_PF_RG32UINT, XN_TT_2D, 1u, 0, 0), "RG32Uint pre-Apple9 refused");
  CHECK(!xnTexAllowsShaderAtomic(XN_PF_RG32UINT, XN_TT_2D, 1u, 1, 1), "RG32Uint SharedLinear refused (swaps to PrivateTwin)");
  CHECK(!xnTexAllowsShaderAtomic(55u /* R32Float */, XN_TT_2D, 1u, 1, 0), "R32Float refused");
  CHECK(!xnTexAllowsShaderAtomic(70u /* RGBA8 */, XN_TT_2D, 1u, 1, 0), "RGBA8 refused");
  CHECK(!xnTexAllowsShaderAtomic(152u /* BC7 */, XN_TT_2D, 1u, 1, 0), "BC7 compressed refused");
  CHECK(!xnTexAllowsShaderAtomic(252u /* D32F */, XN_TT_2D, 1u, 1, 0), "Depth32Float refused");
  CHECK(!xnTexAllowsShaderAtomic(260u /* D32S8 */, XN_TT_2D, 1u, 1, 0), "Depth32Float_Stencil8 refused");
  CHECK(!xnTexAllowsShaderAtomic(XN_PF_R32UINT, XN_TT_2D, 4u, 1, 0), "MSAA samples=4 refused");
  CHECK(!xnTexAllowsShaderAtomic(XN_PF_R32UINT, XN_TT_2D_MS, 1u, 1, 0), "2DMultisample refused");
  CHECK(!xnTexAllowsShaderAtomic(XN_PF_R32UINT, XN_TT_2D_MS_ARRAY, 1u, 1, 0), "2DMultisampleArray refused");
  CHECK(!xnTexAllowsShaderAtomic(XN_PF_R32UINT, XN_TT_3D, 1u, 1, 1), "SharedLinear 3D refused");
  // The switch by name: on by default, =0 turns it off, an explicit ATOM_PARITY always wins.
  CHECK(xnMscAtomParityResolve(-1, 1) == 2, "default enables R8Uint parity (mode 2)");
  CHECK(xnMscAtomParityResolve(-1, 0) == 0, "XNATIVE_MSC_R32_ATOMIC_FIX=0 reverts to mode 0");
  CHECK(xnMscAtomParityResolve(0, 1) == 0, "explicit XNATIVE_MSC_ATOM_PARITY=0 overrides fix=1");
  CHECK(xnMscAtomParityResolve(2, 0) == 2, "explicit XNATIVE_MSC_ATOM_PARITY=2 overrides fix=0");
}

// 64-bit (RG32) image atomics
// Oracles written out independently of the header.
static int legacy_only_oracle(uint32_t a, uint32_t b) { return (a & 0x80u) || (b & 0x80u); }
// Plain (0) and 32-bit (1) entries pass the static gate; 64-bit (2) only on Apple9 with the switch on; any
// other value never.
static int bindable_oracle(uint32_t atomic_u32, int apple9, int en) {
  if (atomic_u32 == 2u) return apple9 && en;
  return atomic_u32 == 0u || atomic_u32 == 1u || atomic_u32 == 3u;
}
static int backing_oracle(uint32_t fmt, uint32_t usage) { return fmt == 103u && (usage & 0x20u); }
// A 64-bit entry binds on MSC only to an RG32Uint (103) view over RG32Uint storage with ShaderAtomic (0x20),
// on Apple9, with XNATIVE_MSC_ATOM64 on.
static int bindable64_oracle(uint32_t a, int apple9, int en, uint32_t vf, uint32_t bf, uint32_t use) {
  return a == 2u && apple9 && en && vf == 103u && bf == 103u && (use & 0x20u) != 0u;
}
typedef int (*LegacyOnlyFn)(uint32_t, uint32_t);
typedef int (*BindableFn)(uint32_t, int, int);
typedef int (*BackingFn)(uint32_t, uint32_t);
typedef int (*Bindable64Fn)(uint32_t, int, int, uint32_t, uint32_t, uint32_t);
// Broken predicates (negative control only).
static int legacy_only_bug_a_only(uint32_t a, uint32_t b) { (void)b; return xnMscLegacyOnly(a, 0u); }
static int bindable_bug_always(uint32_t atomic_u32, int apple9, int en) { (void)atomic_u32; (void)apple9; (void)en; return 1; }
static int bindable_bug_no_switch(uint32_t a, int apple9, int en) { (void)en; return xnMscUavBindable(a, apple9, 1); }
static int bindable_bug_u64_never(uint32_t a, int apple9, int en) { return a != 2u && xnMscUavBindable(a, apple9, en); }
static int backing_bug_any_rg(uint32_t fmt, uint32_t usage) {   // RG32Float / no ShaderAtomic accepted
  (void)usage;
  return fmt == 103u || fmt == 104u || fmt == 105u;
}
// The OIT failure mode: the base is checked, the bound view is not (RG32Float row 4437 over an RG32Uint twin accepted).
static int b64_bug_no_view(uint32_t a, int apple9, int en, uint32_t vf, uint32_t bf, uint32_t use) {
  (void)vf; return xnMscUavBindable64(a, apple9, en, 103u, bf, use);
}
static int b64_bug_no_apple9(uint32_t a, int apple9, int en, uint32_t vf, uint32_t bf, uint32_t use) {
  (void)apple9; return xnMscUavBindable64(a, 1, en, vf, bf, use);
}
static int b64_bug_no_switch(uint32_t a, int apple9, int en, uint32_t vf, uint32_t bf, uint32_t use) {
  (void)en; return xnMscUavBindable64(a, apple9, 1, vf, bf, use);
}
static int b64_bug_no_atomic_usage(uint32_t a, int apple9, int en, uint32_t vf, uint32_t bf, uint32_t use) {
  (void)use; return xnMscUavBindable64(a, apple9, en, vf, bf, 0x20u);
}
static int b64_bug_any_entry(uint32_t a, int apple9, int en, uint32_t vf, uint32_t bf, uint32_t use) {
  (void)a; return xnMscUavBindable64(2u, apple9, en, vf, bf, use);
}
static int b64_bug_sint(uint32_t a, int apple9, int en, uint32_t vf, uint32_t bf, uint32_t use) {   // RG32Sint taken
  return xnMscUavBindable64(a, apple9, en, vf == 104u ? 103u : vf, bf == 104u ? 103u : bf, use);
}
// Every (atomic_u32, apple9, enabled, view format, base format, base usage): disagreements with the oracle.
static uint32_t bind64_sweep(Bindable64Fn fn, int report) {
  static const uint32_t fmts[] = {0u, 13u, 53u, 54u, 55u, 103u, 104u, 105u, 113u, 115u, 123u, 125u};
  static const uint32_t usages[] = {0x0u, 0x1u, 0x2u, 0x3u, 0x7u, 0x20u, 0x21u, 0x23u, 0x27u, 0x37u};
  uint32_t bad = 0;
  for (uint32_t a = 0; a < 5u; a++)
    for (int ap = 0; ap <= 1; ap++)
      for (int en = 0; en <= 1; en++)
        for (size_t v = 0; v < sizeof fmts / sizeof *fmts; v++)
          for (size_t f = 0; f < sizeof fmts / sizeof *fmts; f++)
            for (size_t u = 0; u < sizeof usages / sizeof *usages; u++) {
              const int want = bindable64_oracle(a, ap, en, fmts[v], fmts[f], usages[u]);
              const int got = fn(a, ap, en, fmts[v], fmts[f], usages[u]) != 0;
              if (want != got) {
                bad++;
                if (report && bad <= 8u)
                  CHECK(0, "bindable64(%u,%d,%d,vf=%u,bf=%u,use=0x%x)=%d want %d", a, ap, en, fmts[v], fmts[f], usages[u], got, want);
                else if (report) g_fail++;
              } else if (report) {
                g_checks++;
              }
            }
  return bad;
}
static uint32_t atom64_sweep(LegacyOnlyFn lo, BindableFn bd, BackingFn bk, int report) {
  static const uint32_t flags[] = {0x0u, 0x1u, 0x7fu, 0x80u, 0x81u, 0xffu, 0x100u, 0x180u};
  static const uint32_t fmts[] = {0u, 13u, 53u, 54u, 55u, 103u, 104u, 105u, 113u, 123u, 125u};
  static const uint32_t usages[] = {0x0u, 0x7u, 0x20u, 0x27u, 0x37u};
  uint32_t bad = 0;
  for (size_t i = 0; i < sizeof flags / sizeof *flags; i++)
    for (size_t j = 0; j < sizeof flags / sizeof *flags; j++) {
      const int want = legacy_only_oracle(flags[i], flags[j]), got = lo(flags[i], flags[j]) != 0;
      if (want != got) { bad++; if (report) CHECK(0, "legacy_only(0x%x,0x%x)=%d want %d", flags[i], flags[j], got, want); }
      else if (report) g_checks++;
    }
  for (uint32_t a = 0; a < 6u; a++)
    for (int ap = 0; ap <= 1; ap++)
      for (int en = 0; en <= 1; en++) {
        const int want = bindable_oracle(a, ap, en), got = bd(a, ap, en) != 0;
        if (want != got) { bad++; if (report) CHECK(0, "bindable(%u,%d,%d)=%d want %d", a, ap, en, got, want); }
        else if (report) g_checks++;
      }
  for (size_t f = 0; f < sizeof fmts / sizeof *fmts; f++)
    for (size_t u = 0; u < sizeof usages / sizeof *usages; u++) {
      const int want = backing_oracle(fmts[f], usages[u]), got = bk(fmts[f], usages[u]) != 0;
      if (want != got) { bad++; if (report) CHECK(0, "backing(%u,0x%x)=%d want %d", fmts[f], usages[u], got, want); }
      else if (report) g_checks++;
    }
  return bad;
}
static void test_atom64(void) {
  (void)atom64_sweep(xnMscLegacyOnly, xnMscUavBindable, xnAtom64BackingOk, 1);
  // Named rows.
  CHECK(xnMscLegacyOnly(0u, XN_ABI_F_LEGACY_ONLY), "pixel-stage LEGACY_ONLY routes the draw legacy");
  CHECK(!xnMscLegacyOnly(0x7fu, 0x7fu), "base class flags are not LEGACY_ONLY");
  CHECK(xnMscUavBindable(XN_ATOM_U64, 1, 1) && !xnMscUavBindable(XN_ATOM_U64, 0, 1) && !xnMscUavBindable(XN_ATOM_U64, 1, 0),
        "U64 statically bindable only on Apple9 with XNATIVE_MSC_ATOM64 on");
  CHECK(xnMscUavBindable(1u, 0, 0) && xnMscUavBindable(0u, 0, 0) && xnMscUavBindable(XN_ATOM_U32_ONLY, 0, 0) &&
        !xnMscUavBindable(4u, 1, 1),
        "plain / 32-bit / U32_ONLY entries unaffected; unknown atomic_u32 refused");
  // The rule by row: every combination, then the named rows.
  (void)bind64_sweep(xnMscUavBindable64, 1);
  CHECK(xnMscUavBindable64(XN_ATOM_U64, 1, 1, XN_PF_RG32UINT, XN_PF_RG32UINT, 0x27u), "RG32Uint view over RG32Uint+Atomic binds");
  CHECK(!xnMscUavBindable64(XN_ATOM_U64, 1, 1, 105u, XN_PF_RG32UINT, 0x27u), "OIT row 4437: RG32Float view refused (legacy)");
  CHECK(!xnMscUavBindable64(XN_ATOM_U64, 1, 1, 105u, 105u, 0x07u), "RG32Float storage refused");
  CHECK(!xnMscUavBindable64(XN_ATOM_U64, 1, 1, XN_PF_RG32SINT, XN_PF_RG32SINT, 0x27u), "RG32Sint refused");
  CHECK(!xnMscUavBindable64(XN_ATOM_U64, 1, 1, XN_PF_RG32UINT, XN_PF_RG32UINT, 0x07u), "no ShaderAtomic refused");
  CHECK(!xnMscUavBindable64(XN_ATOM_U64, 0, 1, XN_PF_RG32UINT, XN_PF_RG32UINT, 0x27u), "pre-Apple9 refused");
  CHECK(!xnMscUavBindable64(XN_ATOM_U64, 1, 0, XN_PF_RG32UINT, XN_PF_RG32UINT, 0x27u), "XNATIVE_MSC_ATOM64=0 refused");
  CHECK(!xnMscUavBindable64(1u, 1, 1, XN_PF_RG32UINT, XN_PF_RG32UINT, 0x27u), "a 32-bit entry is not a U64 bind");
  CHECK(!xnMscUavBindable64(XN_ATOM_U64, 1, 1, XN_PF_R32UINT, XN_PF_R32UINT, 0x27u), "R32Uint row refused for U64");
  CHECK(xnAtom64BackingOk(103u, 0x27u), "RG32Uint + ShaderAtomic ok");
  CHECK(!xnAtom64BackingOk(104u, 0x20u), "RG32Sint refused (Metal rejects ShaderAtomic on RG32Sint)");
  CHECK(!xnAtom64BackingOk(105u, 0x27u), "RG32Float refused");
  CHECK(!xnAtom64BackingOk(103u, 0x07u), "RG32Uint without ShaderAtomic refused");
  CHECK(XN_MSC_FB_ATOM64 == 12u && XN_MSC_FB_RAY_PACK == 13u && XN_MSC_FB_N == 14u, "reason buckets 12 and 13 of 14");
}

// --neg: each broken model must be caught by the same expectation the real model meets.
static void neg_models(uint32_t *planted, uint32_t *found) {
  {   // Accepting R8Uint at parity mode 1
    (*planted)++;
    if (parity_sweep(parity_bug_r8_mode1, 0) > 0) (*found)++;
  }
  {   // Accepting read-only R8Uint without ShaderWrite
    (*planted)++;
    if (parity_sweep(parity_bug_r8_no_write, 0) > 0) (*found)++;
  }
  {   // Leaking ShaderAtomic onto invalid formats / MSAA / SharedLinear
    static const ShaderAtomicFn bugs[] = {
      sa_bug_r8uint, sa_bug_rg32sint, sa_bug_float, sa_bug_rgba8, sa_bug_bc7,
      sa_bug_depth, sa_bug_msaa, sa_bug_rg32_no_apple9, sa_bug_rg32_sl, sa_bug_sl_non2d
    };
    for (size_t i = 0; i < sizeof bugs / sizeof *bugs; i++) {
      (*planted)++;
      if (shader_atomic_sweep(bugs[i], 0) > 0) (*found)++;
    }
  }
  {   // Parity resolve ignoring XNATIVE_MSC_R32_ATOMIC_FIX=0 or explicit XNATIVE_MSC_ATOM_PARITY=0
    (*planted)++;
    if (resolve_sweep(resolve_bug_ignore_fix_off, 0) > 0) (*found)++;
    (*planted)++;
    if (resolve_sweep(resolve_bug_ignore_explicit_zero, 0) > 0) (*found)++;
  }
  {   // Accepting any view class
    (*planted)++;
    if (parity_sweep(parity_bug_any_vcls, 0) > 0) (*found)++;
  }
  {   // The retired RG32 parity arm (32-bit MSC atomic on a 64-bit texel) is caught
    (*planted)++;
    if (parity_sweep(parity_bug_rg_mode1, 0) > 0) (*found)++;
  }
  {   // LEGACY_ONLY honoured on one stage only
    (*planted)++;
    if (atom64_sweep(legacy_only_bug_a_only, xnMscUavBindable, xnAtom64BackingOk, 0) > 0) (*found)++;
  }
  {   // The static gate binds anything (pre-Apple9 U64, unknown atomic_u32)
    (*planted)++;
    if (atom64_sweep(xnMscLegacyOnly, bindable_bug_always, xnAtom64BackingOk, 0) > 0) (*found)++;
  }
  {   // The static gate ignores XNATIVE_MSC_ATOM64=0 (no A/B)
    (*planted)++;
    if (atom64_sweep(xnMscLegacyOnly, bindable_bug_no_switch, xnAtom64BackingOk, 0) > 0) (*found)++;
  }
  {   // The static gate still refuses U64
    (*planted)++;
    if (atom64_sweep(xnMscLegacyOnly, bindable_bug_u64_never, xnAtom64BackingOk, 0) > 0) (*found)++;
  }
  {   // row rule: view format unchecked (an RG32Float row over an RG32Uint twin)
    (*planted)++;
    if (bind64_sweep(b64_bug_no_view, 0) > 0) (*found)++;
  }
  {   // row rule: Apple9 unchecked
    (*planted)++;
    if (bind64_sweep(b64_bug_no_apple9, 0) > 0) (*found)++;
  }
  {   // row rule: XNATIVE_MSC_ATOM64 unchecked
    (*planted)++;
    if (bind64_sweep(b64_bug_no_switch, 0) > 0) (*found)++;
  }
  {   // row rule: ShaderAtomic usage unchecked
    (*planted)++;
    if (bind64_sweep(b64_bug_no_atomic_usage, 0) > 0) (*found)++;
  }
  {   // row rule: an entry that is not U64 accepted
    (*planted)++;
    if (bind64_sweep(b64_bug_any_entry, 0) > 0) (*found)++;
  }
  {   // row rule: RG32Sint accepted (Metal rejects ShaderAtomic on it)
    (*planted)++;
    if (bind64_sweep(b64_bug_sint, 0) > 0) (*found)++;
  }
  {   // RG32Float / non-ShaderAtomic backing accepted for the ulong atomic
    (*planted)++;
    if (atom64_sweep(xnMscLegacyOnly, xnMscUavBindable, backing_bug_any_rg, 0) > 0) (*found)++;
  }
}

int main(int argc, char **argv) {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  uint32_t planted = 0, found = 0;
  if (neg) {
    test_tv_matrix(1, &planted, &found);
    neg_models(&planted, &found);
    neg_tv_levels(&planted, &found);
    if (found == planted && planted > 0) printf("NEG CONTROL DETECTED ALL %u/%u\n", found, planted);
    else printf("NEG CONTROL MISSED %u of %u\n", planted - found, planted);
    return found == planted && planted > 0 ? 1 : 0;   // 1: every planted mismatch was caught
  }
  test_tv_matrix(0, &planted, &found);
  test_tv_edges();
  test_tv_levels();
  test_uav_desc();
  test_env_tag();
  test_atom_parity();
  test_shader_atomic_elig();
  test_atom64();
  if (g_fail) { fprintf(stderr, "test_exec_msc_typeview: %d of %d checks FAILED\n", g_fail, g_checks); return 1; }
  printf("test_exec_msc_typeview: all %d checks passed\n", g_checks);
  return 0;
}
