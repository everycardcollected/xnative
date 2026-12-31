// Indirect DispatchMesh as the console writes it (src/exec/exec_ind_plan.h): one dimension, {X, 0, 0, 0}, where Metal reads a 3-D grid. Every
// indirect mesh draw must go through exec's `over` kernel (kind 4, {X, 1, 1}); a compute DispatchIndirect (kind 1) keeps D3D12's three dimensions.
// Checked against tables written here, and against a model of what Metal launches. --neg plants one fault at a time in the wrappers below; each must
// fail a check. Exits 1 printing "NEG CONTROL DETECTED ALL N/N".
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec_ind_plan.h"

enum {
  NEG_MESH_AS_GROUPS = 1u << 0,  // mesh indirect still recorded as kind 1 (3-D) with mesh_ind_1d on
  NEG_DIRECT_MESH = 1u << 1,     // direct mode allowed when any_mesh_ind && mesh_ind_1d
  NEG_NO_HOIST_MESH = 1u << 2,   // hoisted pre-clamp skipped for mesh-only runs
  NEG_CLOBBER_GROUPS = 1u << 3,  // compute kind 1 forced to Y = Z = 1
  NEG_DROP_ZMUL = 1u << 4,       // wave_split Z multiplier lost
  NEG_NULL_FAULT = 1u << 5,      // unmapped args counted as a fault
  NEG_NO_BOUND = 1u << 6,        // 1-D X not bounded
  NEG_RECT_DIRECT = 1u << 7,     // rect-list indirect allowed direct
  NEG_1D_IGNORES_TOGGLE = 1u << 8, // XNATIVE_MESH_IND_1D=0 still normalizes
  NEG_DRAW_OVER_ALL = 1u << 9,   // mixed pass forces plain VS indirect draw through over when clamp=0
  NEG_ZERO_DISP_IND = 1u << 10   // indirect compute dispatch wrongly treated as direct-zero
};
static uint32_t g_neg, g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; if (!g_neg) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

// wrappers (the only place negative controls are planted)
static uint32_t w_kind(uint32_t flags, uint32_t topo, int m1d) {
  if ((g_neg & NEG_MESH_AS_GROUPS) && (flags & EXEC_DRAW_MESH)) return EXEC_IND_KIND_GROUPS;
  if ((g_neg & NEG_1D_IGNORES_TOGGLE) && (flags & EXEC_DRAW_MESH)) return EXEC_IND_KIND_MESH_1D;
  return xn_ind_record_kind(flags, topo, m1d);
}
static int w_direct(int clamp, int rect, int mesh, int m1d, int pre) {
  if (g_neg & NEG_DIRECT_MESH) mesh = 0;
  if (g_neg & NEG_RECT_DIRECT) rect = 0;
  return xn_ind_use_direct(clamp, rect, mesh, m1d, pre);
}
static int w_hoist(uint32_t total, int clamp, int rect, int mesh, int m1d) {
  if (g_neg & NEG_NO_HOIST_MESH) mesh = 0;
  if (g_neg & NEG_RECT_DIRECT) rect = 0;
  return xn_ind_hoist_run(total, clamp, rect, mesh, m1d);
}
static int w_draw_over(int clamp, uint32_t flags, uint32_t topo, int m1d) {
  if ((g_neg & NEG_DRAW_OVER_ALL) && !clamp && !(flags & EXEC_DRAW_MESH) && topo != 17u) return 1;
  return xn_ind_draw_needs_over(clamp, flags, topo, m1d);
}
static int w_disp_zero(uint32_t flags, uint32_t cx, uint32_t cy, uint32_t cz) {
  if ((g_neg & NEG_ZERO_DISP_IND) && (flags & EXEC_DRAW_INDIRECT)) return 1;
  return xn_disp_is_direct_zero(flags, cx, cy, cz);
}
static void w_over(uint32_t kind, const uint32_t *src, uint32_t dst[5], uint32_t *fc, uint32_t *fmin, uint32_t op) {
  if ((g_neg & NEG_DROP_ZMUL) && (kind & 0xffu) == 1u) kind = 1u;
  if ((g_neg & NEG_NULL_FAULT) && !src) { dst[0] = dst[1] = dst[2] = 0u; (*fc)++; if (op < *fmin) *fmin = op; return; }
  if ((g_neg & NEG_NO_BOUND) && (kind & 0xffu) == 4u && src) { dst[0] = src[0]; dst[1] = 1u; dst[2] = 1u; return; }
  xn_ind_over_eval(kind, src, dst, fc, fmin, op);
  if ((g_neg & NEG_CLOBBER_GROUPS) && (kind & 0xffu) == 1u) { dst[1] = 1u; dst[2] = 1u; }
}

// 1. record kind
static void t_kind(void) {
  for (int m1d = 0; m1d <= 1; m1d++) {
    const uint32_t mesh_k = m1d ? 4u : 1u;
    CHECK(w_kind(EXEC_DRAW_MESH | EXEC_DRAW_INDIRECT, 0u, m1d) == mesh_k, "mesh m1d=%d", m1d);
    CHECK(w_kind(EXEC_DRAW_MESH | EXEC_DRAW_INDIRECT, 17u, m1d) == mesh_k, "mesh beats rect topology m1d=%d", m1d);
    CHECK(w_kind(EXEC_DRAW_MESH | EXEC_DRAW_INDIRECT | EXEC_DRAW_INDEXED, 4u, m1d) == mesh_k, "mesh+indexed bit m1d=%d", m1d);
    CHECK(w_kind(EXEC_DRAW_INDIRECT, 17u, m1d) == 2u, "rect m1d=%d", m1d);
    CHECK(w_kind(EXEC_DRAW_INDIRECT | EXEC_DRAW_INDEXED, 17u, m1d) == 3u, "rect indexed m1d=%d", m1d);
    CHECK(w_kind(EXEC_DRAW_INDIRECT, 4u, m1d) == 0u, "draw m1d=%d", m1d);
    CHECK(w_kind(EXEC_DRAW_INDIRECT | EXEC_DRAW_INDEXED, 4u, m1d) == 0u, "draw indexed m1d=%d", m1d);
    CHECK(w_kind(EXEC_DRAW_INDIRECT | EXEC_DRAW_INDEXED, 0u, m1d) == 0u, "draw indexed topo 0 m1d=%d", m1d);
  }
  CHECK(EXEC_IND_KIND_DRAW == 0u && EXEC_IND_KIND_GROUPS == 1u && EXEC_IND_KIND_RECT == 2u && EXEC_IND_KIND_RECT_INDEXED == 3u &&
        EXEC_IND_KIND_MESH_1D == 4u, "kind constants match exec_kernels.inc");
}

// 2. direct / hoist truth tables
static void t_route(void) {
  static const uint32_t totals[] = {0u, 1u, 2048u, 2049u};
  for (int clamp = 0; clamp <= 1; clamp++)
    for (int rect = 0; rect <= 1; rect++)
      for (int mesh = 0; mesh <= 1; mesh++)
        for (int m1d = 0; m1d <= 1; m1d++) {
          const int over = clamp || rect || (mesh && m1d);
          for (int pre = 0; pre <= 1; pre++)
            CHECK(w_direct(clamp, rect, mesh, m1d, pre) == (!pre && !over), "direct clamp=%d rect=%d mesh=%d m1d=%d pre=%d",
                  clamp, rect, mesh, m1d, pre);
          for (unsigned t = 0; t < sizeof totals / sizeof totals[0]; t++) {
            const uint32_t tot = totals[t];
            CHECK(w_hoist(tot, clamp, rect, mesh, m1d) == (tot > 0u && tot <= 2048u && over),
                  "hoist total=%u clamp=%d rect=%d mesh=%d m1d=%d", tot, clamp, rect, mesh, m1d);
          }
        }
  // Built without the clamp: direct unless there is a rectangle, for ranges of draws only.
  CHECK(w_direct(0, 0, 0, 1, 0) == 1, "plain draws stay direct with mesh_ind_1d on");
  CHECK(w_direct(0, 0, 1, 0, 0) == 1, "XNATIVE_MESH_IND_1D=0: mesh direct as before");

  // Per-draw `over` gate for mixed VS + 1-D mesh / rect passes
  CHECK(w_draw_over(0, EXEC_DRAW_INDIRECT, 4u, 1) == 0, "mixed pass: plain VS draw bypasses over when clamp=0");
  CHECK(w_draw_over(0, EXEC_DRAW_INDIRECT | EXEC_DRAW_INDEXED, 4u, 1) == 0, "mixed pass: plain indexed VS draw bypasses over when clamp=0");
  CHECK(w_draw_over(0, EXEC_DRAW_INDIRECT | EXEC_DRAW_MESH, 0u, 1) == 1, "mixed pass: 1-D mesh draw uses over");
  CHECK(w_draw_over(0, EXEC_DRAW_INDIRECT, 17u, 1) == 1, "mixed pass: rect-list draw uses over");
  CHECK(w_draw_over(0, EXEC_DRAW_INDIRECT | EXEC_DRAW_INDEXED, 17u, 1) == 1, "mixed pass: indexed rect-list draw uses over");
  CHECK(w_draw_over(1, EXEC_DRAW_INDIRECT, 4u, 1) == 1, "clamp=1: plain VS draw still uses over");
  CHECK(w_draw_over(0, EXEC_DRAW_INDIRECT | EXEC_DRAW_MESH, 0u, 0) == 0, "m1d=0 clamp=0: mesh draw bypasses over");

  // 0-TG direct compute dispatch early-skip predicate
  CHECK(w_disp_zero(0u, 0u, 1u, 1u) == 1, "direct x=0 skipped");
  CHECK(w_disp_zero(0u, 1u, 0u, 1u) == 1, "direct y=0 skipped");
  CHECK(w_disp_zero(0u, 1u, 1u, 0u) == 1, "direct z=0 skipped");
  CHECK(w_disp_zero(0u, 1u, 1u, 1u) == 0, "direct 1x1x1 runs");
  CHECK(w_disp_zero(EXEC_DRAW_INDIRECT, 0u, 0u, 0u) == 0, "indirect dispatch with count=0,0,0 MUST NOT be skipped");
}

// 3. `over` semantics
typedef struct { uint32_t in[5]; uint32_t out[3]; int fault; } Case3;
static void run_case(uint32_t kind, const uint32_t *in, const uint32_t *want, int want_fault, int words, const char *what) {
  uint32_t dst[5] = {0xdeadbeefu, 0xdeadbeefu, 0xdeadbeefu, 0xdeadbeefu, 0xdeadbeefu}, fc = 0, fmin = 0xffffffffu;
  w_over(kind, in, dst, &fc, &fmin, 7u);
  int ok = 1;
  for (int i = 0; i < words; i++) ok &= dst[i] == want[i];
  if ((kind & 0xffu) == 1u || (kind & 0xffu) == 4u) ok &= dst[3] == 0xdeadbeefu && dst[4] == 0xdeadbeefu; // 12-byte dst only
  CHECK(ok, "%s: got {%u,%u,%u,%u,%u}", what, dst[0], dst[1], dst[2], dst[3], dst[4]);
  CHECK(want_fault ? (fc == 1u && fmin == 7u) : (fc == 0u && fmin == 0xffffffffu), "%s: fault count %u min %u (want %d)", what, fc, fmin, want_fault);
}
static void t_over(void) {
  static const Case3 mesh[] = {
    {{37u, 0u, 0u, 0u, 0u}, {37u, 1u, 1u}, 0}, {{0u, 0u, 0u, 0u, 0u}, {0u, 1u, 1u}, 0}, {{0u, 1u, 1u, 0u, 0u}, {0u, 1u, 1u}, 0},
    {{5u, 1u, 1u, 0u, 0u}, {5u, 1u, 1u}, 0}, {{7u, 3u, 2u, 0u, 0u}, {7u, 1u, 1u}, 0},
    {{0x1000000u, 0u, 0u, 0u, 0u}, {0x1000000u, 1u, 1u}, 0}, {{0x1000001u, 0u, 0u, 0u, 0u}, {0u, 0u, 0u}, 1},
    {{70000u, 0u, 0xabcdu, 0x12345678u, 0u}, {70000u, 1u, 1u}, 0},   // X past Metal's 65,535 / dim: allowed by console (bounded 2^24)
  };
  for (unsigned i = 0; i < sizeof mesh / sizeof mesh[0]; i++) {
    char w[64]; snprintf(w, sizeof w, "mesh1d #%u {%u,%u,%u}", i, mesh[i].in[0], mesh[i].in[1], mesh[i].in[2]);
    run_case(4u, mesh[i].in, mesh[i].out, mesh[i].fault, 3, w);
  }
  static const uint32_t z3[3] = {0u, 0u, 0u}, z5[5] = {0u, 0u, 0u, 0u, 0u};
  run_case(4u, NULL, z3, 0, 3, "mesh1d NULL");
  run_case(1u, NULL, z3, 0, 3, "groups NULL");
  run_case(1u | (4u << 8), NULL, z3, 0, 3, "groups wave_split NULL");
  run_case(0u, NULL, z5, 0, 5, "draw NULL");
  run_case(2u, NULL, z5, 0, 5, "rect NULL");
  run_case(3u, NULL, z5, 0, 5, "rect indexed NULL");

  static const Case3 grp[] = {
    {{7u, 3u, 2u, 0u, 0u}, {7u, 3u, 2u}, 0}, {{37u, 0u, 0u, 0u, 0u}, {37u, 0u, 0u}, 0}, {{0u, 0u, 0u, 0u, 0u}, {0u, 0u, 0u}, 0},
    {{0x1000001u, 1u, 1u, 0u, 0u}, {0u, 0u, 0u}, 1}, {{1u << 14, 1u << 14, 2u, 0u, 0u}, {0u, 0u, 0u}, 1},
  };
  for (unsigned i = 0; i < sizeof grp / sizeof grp[0]; i++) {
    char w[64]; snprintf(w, sizeof w, "groups #%u {%u,%u,%u}", i, grp[i].in[0], grp[i].in[1], grp[i].in[2]);
    run_case(1u, grp[i].in, grp[i].out, grp[i].fault, 3, w);
  }
  { const uint32_t in[5] = {7u, 3u, 2u, 0u, 0u}, out[3] = {7u, 3u, 8u}; run_case(1u | (4u << 8), in, out, 0, 3, "groups wave_split 4"); }
  { const uint32_t in[5] = {7u, 3u, 2u, 0u, 0u}, out[3] = {7u, 3u, 2u}; run_case(1u | (1u << 8), in, out, 0, 3, "groups wave_split 1"); }
  { const uint32_t in[5] = {1u, 1u, 0x800000u, 0u, 0u}, out[3] = {0u, 0u, 0u}; run_case(1u | (4u << 8), in, out, 1, 3, "groups wave_split overflow"); }
  // The kinds for draws.
  { const uint32_t in[5] = {300u, 2u, 10u, 20u, 30u}, out[5] = {300u, 2u, 10u, 20u, 30u}; run_case(0u, in, out, 0, 5, "draw"); }
  { const uint32_t in[5] = {300u, 2u, 10u, 20u, 30u}, out[5] = {600u, 2u, 10u, 30u, 30u}; run_case(3u, in, out, 0, 5, "rect indexed"); }
  { const uint32_t in[5] = {301u, 2u, 10u, 20u, 30u}, out[5] = {600u, 2u, 10u, 20u, 30u}; run_case(2u, in, out, 0, 5, "rect"); }
  { const uint32_t in[5] = {1u << 14, 1u << 13, 10u, 20u, 30u}, out[5] = {0u, 0u, 0u, 0u, 0u}; run_case(0u, in, out, 1, 5, "draw overflow"); }
}

// 4. end to end: what Metal launches for a pass (render(): routing + `over`, or the raw guest record)
typedef struct { uint32_t flags, topo; const uint32_t *args; } Dr;
static void launch(const Dr *d, uint32_t n, int clamp, int m1d, uint32_t out[][3]) {
  int rect = 0, mesh = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (!(d[i].flags & EXEC_DRAW_INDIRECT)) continue;
    if (d[i].flags & EXEC_DRAW_MESH) mesh = 1; else if (d[i].topo == 17u) rect = 1;
  }
  const int direct = w_direct(clamp, rect, mesh, m1d, 0);
  for (uint32_t i = 0; i < n; i++) {
    uint32_t dst[5] = {0}, fc = 0, fmin = ~0u;
    if (direct || !w_draw_over(clamp, d[i].flags, d[i].topo, m1d)) { if (d[i].args) memcpy(dst, d[i].args, 12); }
    else w_over(w_kind(d[i].flags, d[i].topo, m1d), d[i].args, dst, &fc, &fmin, i);
    memcpy(out[i], dst, 12);
  }
}
static void t_e2e(void) {
  static const uint32_t xb[4] = {37u, 0u, 0u, 0u}, xb2[4] = {900u, 0u, 0u, 0u}, dr[5] = {36u, 1u, 0u, 0u, 0u};
  const Dr pass[] = {{EXEC_DRAW_MESH | EXEC_DRAW_INDIRECT, 0u, xb}, {EXEC_DRAW_INDIRECT, 4u, dr}, {EXEC_DRAW_MESH | EXEC_DRAW_INDIRECT, 0u, xb2},
                     {EXEC_DRAW_MESH | EXEC_DRAW_INDIRECT, 0u, NULL}};
  uint32_t out[4][3];
  for (int clamp = 0; clamp <= 1; clamp++) {
    launch(pass, 4, clamp, 1, out);
    CHECK(out[0][0] * out[0][1] * out[0][2] == 37u, "e2e clamp=%d: console {37,0,0} launches 37 groups (got %u*%u*%u)", clamp, out[0][0], out[0][1], out[0][2]);
    CHECK(out[2][0] * out[2][1] * out[2][2] == 900u, "e2e clamp=%d: console {900,0,0} launches 900 groups", clamp);
    CHECK(out[1][0] == 36u && out[1][1] == 1u, "e2e clamp=%d: draw args pass through", clamp);
    CHECK(!out[3][0] && !out[3][1] && !out[3][2], "e2e clamp=%d: unmapped args launch nothing", clamp);
  }
  // XNATIVE_MESH_IND_1D=0, clamp off: raw guest record (the A/B baseline that renders 0 groups).
  launch(pass, 4, 0, 0, out);
  CHECK(out[0][0] == 37u && out[0][1] == 0u && out[0][2] == 0u, "e2e m1d=0: raw guest record reaches Metal");
  // Compute indirect (kind 1) keeps 3-D: {37,0,0} is 0 groups, as on D3D12.
  { uint32_t dst[5] = {0}, fc = 0, fmin = ~0u; w_over(1u, xb, dst, &fc, &fmin, 0u);
    CHECK(dst[0] * dst[1] * dst[2] == 0u && dst[1] == 0u, "e2e compute DispatchIndirect {37,0,0} stays 3-D"); }
  // ops() hoist: a run of mesh-only passes, clamp off, shares one `over` dispatch.
  CHECK(w_hoist(3u, 0, 0, 1, 1), "e2e: mesh-only run hoisted with clamp off");
  CHECK(!w_hoist(3u, 0, 0, 1, 0), "e2e: mesh-only run not hoisted with XNATIVE_MESH_IND_1D=0");
  // The clamp of a pass with attachments only is moved up across barriers of render and private textures.
  CHECK(xn_ind_clamp_hoist_bar_ok_ex(1, 1, EXEC_STAGE_PIXEL | EXEC_BARRIER_TEX_ONLY, EXEC_STAGE_PIXEL, 0, NULL) == 1,
        "w17c: attachment-only P1 -> PIXEL->PIXEL barrier allows clamp hoist");
  CHECK(xn_ind_clamp_hoist_bar_ok_ex(1, 0, EXEC_STAGE_PIXEL | EXEC_BARRIER_TEX_ONLY, EXEC_STAGE_PIXEL, 0, NULL) == -1,
        "w17c neg: buffer-writing/unknown P1 MUST refuse clamp hoist");
  CHECK(xn_ind_clamp_hoist_bar_ok_ex(0, 1, EXEC_STAGE_PIXEL | EXEC_BARRIER_TEX_ONLY, EXEC_STAGE_PIXEL, 0, NULL) == -1,
        "w17c neg: XNATIVE_CLAMP_HOIST_RO_BAR=0 refuses render barrier hoist");
  CHECK(xn_rp_merge_ro_buf_bar_ok(1, 1, 1, EXEC_STAGE_PIXEL | EXEC_BARRIER_BUFFER_ONLY, 1) == 1,
        "w17c: Step 2 allows merge across vacuous unaliased BUFFER_ONLY barrier");
  CHECK(xn_rp_merge_ro_buf_bar_ok(1, 1, 1, EXEC_STAGE_PIXEL | EXEC_BARRIER_TEX_ONLY, 1) == 0,
        "w17c neg: Step 2 refuses merge across texture render->render barrier");
}

static void run_all(void) { t_kind(); t_route(); t_over(); t_e2e(); }

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) {
    static const struct { uint32_t bit; const char *name; } negs[] = {
      {NEG_MESH_AS_GROUPS, "MESH_AS_GROUPS"}, {NEG_DIRECT_MESH, "DIRECT_MESH"}, {NEG_NO_HOIST_MESH, "NO_HOIST_MESH"},
      {NEG_CLOBBER_GROUPS, "CLOBBER_GROUPS"}, {NEG_DROP_ZMUL, "DROP_ZMUL"}, {NEG_NULL_FAULT, "NULL_FAULT"},
      {NEG_NO_BOUND, "NO_BOUND"}, {NEG_RECT_DIRECT, "RECT_DIRECT"}, {NEG_1D_IGNORES_TOGGLE, "1D_IGNORES_TOGGLE"},
      {NEG_DRAW_OVER_ALL, "DRAW_OVER_ALL"}, {NEG_ZERO_DISP_IND, "ZERO_DISP_IND"},
    };
    uint32_t caught = 0, total = (uint32_t)(sizeof negs / sizeof negs[0]);
    for (uint32_t k = 0; k < total; k++) {
      g_neg = negs[k].bit; g_fail = 0; g_checks = 0;
      run_all();
      printf("neg %-18s failed_checks=%u/%u -> %s\n", negs[k].name, g_fail, g_checks, g_fail ? "caught" : "MISSED");
      caught += g_fail != 0;
    }
    if (caught == total) { printf("test_exec_ind_1d --neg: NEG CONTROL DETECTED ALL %u/%u\n", caught, total); return 1; }
    printf("test_exec_ind_1d --neg: NEG CONTROL MISSED %u/%u\n", total - caught, total);
    return 2;
  }
  run_all();
  if (g_fail) { printf("test_exec_ind_1d: FAIL %u/%u checks\n", g_fail, g_checks); return 1; }
  printf("test_exec_ind_1d: OK %u checks\n", g_checks);
  return 0;
}
