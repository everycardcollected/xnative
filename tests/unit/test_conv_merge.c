// The upload planner of t_jobs (src/exec/exec_conv_merge.h), CPU only. A model of the upload runs in exec_metal.m: the scan for a run, the two
// scratch halves with their barrier at a rewind, the preserve of partial rectangles, one compute wave (as tex_convert_batch), the Dispatch->Blit
// barrier and one blit wave (copyFromBuffer:toTexture:). The model runs the ops between two barriers in reverse order, and a detector reports two of
// them that touch the same bytes (WAW / RAW / WAR). Each case is compared byte for byte with the jobs applied one by one, with merging off and on.
// --neg: a planner without the overlap split, without the alias split, without the rewind barrier, with pad = 0 on a merged group, or that merges
// across a clipped edge must be caught; exits 1 printing "NEG CONTROL DETECTED ALL <n>/<n>".
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec_conv_merge.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)

// textures: a handle names storage (root); a view shares its root's bytes
enum { MAXTEX = 40, MAXSL = 2 };
typedef struct { uint32_t handle, root, W, H, block, ksh, slices; } MTex;
static MTex g_tex[MAXTEX]; static uint32_t g_ntex;
static uint8_t *g_store[MAXTEX]; // by root index
static uint32_t tex_index(uint32_t handle) { for (uint32_t t = 0; t < g_ntex; t++) if (g_tex[t].handle == handle) return t; CHECK(0); return 0; }
static uint32_t root_index(uint32_t handle) { return tex_index(g_tex[tex_index(handle)].root); }
static uint32_t bw_of(const MTex *t) { return (t->W + t->block - 1) / t->block; }
static uint32_t bh_of(const MTex *t) { return (t->H + t->block - 1) / t->block; }
static uint64_t tex_bytes(const MTex *t) { return (uint64_t)bw_of(t) * bh_of(t) * t->slices << t->ksh; }
static uint64_t tex_off(const MTex *t, uint32_t sl, uint32_t bx, uint32_t by) { return ((((uint64_t)sl * bh_of(t) + by) * bw_of(t)) + bx) << t->ksh; }
static void tex_reset(void) {
  for (uint32_t t = 0; t < MAXTEX; t++) { free(g_store[t]); g_store[t] = NULL; }
  g_ntex = 0;
}
static uint32_t tex_add(uint32_t handle, uint32_t root, uint32_t W, uint32_t H, uint32_t block, uint32_t ksh) {
  MTex t = {handle, root ? root : handle, W, H, block, ksh, MAXSL};
  g_tex[g_ntex++] = t;
  if (t.root == handle) {
    uint32_t ti = g_ntex - 1;
    g_store[ti] = malloc(tex_bytes(&t));
    for (uint64_t b = 0; b < tex_bytes(&t); b++) g_store[ti][b] = (uint8_t)(b * 29u + 5u);
  }
  return handle;
}
static uint32_t at_lvl(uint32_t n) { return n ? n : 1; }

// jobs: param[0] eq 1 (tiled: never the direct path); [5] whole; [6] x0|y0; [7] w|h (blocks)
static GpuConvertJob mk(uint32_t tex, uint32_t sl, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, int whole) {
  const MTex *t = &g_tex[tex_index(tex)];
  GpuConvertJob j;
  memset(&j, 0, sizeof j);
  j.kernel = t->ksh; j.texture = tex; j.slice = (uint16_t)sl; j.va = 0x100000ull * tex + 0x1000ull * (y0 + 1) + x0; j.bytes = 0x10000;
  j.param[0] = 1u | (8u << 8); j.param[1] = 1; j.param[5] = whole ? 1u : 0u; j.param[6] = x0 | y0 << 16; j.param[7] = w | h << 16;
  return j;
}
static uint8_t value(uint32_t jid, uint32_t gx, uint32_t gy, uint32_t byte) { return (uint8_t)(jid * 131u + gx * 7u + gy * 13u + byte * 3u + 1u); }
static int covered(const GpuConvertJob *x, uint32_t jid, uint32_t gx, uint32_t gy) { return (x->param[5] & 1u) || ((gx + 2u * gy + jid) % 3u) != 0u; }
// The level's Region of a job (exec_metal.m: MIN(w * block, level - x0 * block)).
static void region_of(const GpuConvertJob *x, uint32_t *sw, uint32_t *sh) {
  const MTex *t = &g_tex[tex_index(x->texture)];
  uint32_t w = x->param[7] & 65535u, h = x->param[7] >> 16, x0 = x->param[6] & 65535u, y0 = x->param[6] >> 16;
  uint32_t lw = at_lvl(t->W) - x0 * t->block, lh = at_lvl(t->H) - y0 * t->block;
  *sw = w * t->block < lw ? w * t->block : lw;
  *sh = h * t->block < lh ? h * t->block : lh;
}

// the simulated GPU
enum { RES_SCRATCH = 100 };
typedef struct { uint32_t res; uint64_t lo, hi; } Rng;
typedef enum { OP_PRESERVE, OP_CONVERT, OP_BLIT } OpKind;
typedef struct {
  OpKind kind; uint32_t interval;
  uint32_t jid, tex, slice, ox, oy, sw, sh;     // tex texel rect (preserve / blit) or job (convert)
  uint64_t soff, srows;                           // scratch offset / bytes per row
  uint32_t pitch;                                 // convert: row pitch (blocks)
  GpuConvertJob job;
  Rng rd[64], wr[64]; uint32_t nrd, nwr;
} Op;
enum { MAXOPS = 4096 };
static Op g_ops[MAXOPS]; static uint32_t g_nops, g_interval;
static uint8_t *g_scratch; static uint64_t g_scratch_cap;
static void barrier(void) { g_interval++; }
static void add_rng(Rng *a, uint32_t *n, uint32_t res, uint64_t lo, uint64_t hi) {
  if (lo >= hi) return;
  if (*n < 64) { a[(*n)++] = (Rng){res, lo, hi}; return; }
  // coalesce into the last range of this resource (conservative: never shrinks)
  Rng *l = &a[63]; if (l->res == res) { if (lo < l->lo) l->lo = lo; if (hi > l->hi) l->hi = hi; } else CHECK(0);
}
static Op *op_new(OpKind k) { CHECK(g_nops < MAXOPS); Op *o = &g_ops[g_nops++]; memset(o, 0, sizeof *o); o->kind = k; o->interval = g_interval; return o; }
// texel rect -> per-row byte ranges in its root storage
static void tex_rows(Op *o, int write, uint32_t tex, uint32_t sl, uint32_t ox, uint32_t oy, uint32_t sw, uint32_t sh) {
  const MTex *t = &g_tex[tex_index(tex)];
  uint32_t ri = root_index(tex), bx = ox / t->block, by = oy / t->block, nbx = (sw + t->block - 1) / t->block, nby = (sh + t->block - 1) / t->block;
  for (uint32_t y = 0; y < nby; y++) {
    uint64_t lo = tex_off(t, sl, bx, by + y), hi = lo + ((uint64_t)nbx << t->ksh);
    if (write) add_rng(o->wr, &o->nwr, ri, lo, hi); else add_rng(o->rd, &o->nrd, ri, lo, hi);
  }
}
static void scratch_rows(Op *o, int write, uint64_t off, uint64_t rows, uint64_t row_bytes, uint32_t nrows) {
  for (uint32_t y = 0; y < nrows; y++) {
    if (write) add_rng(o->wr, &o->nwr, RES_SCRATCH, off + y * rows, off + y * rows + row_bytes);
    else add_rng(o->rd, &o->nrd, RES_SCRATCH, off + y * rows, off + y * rows + row_bytes);
  }
}
static void enc_preserve(uint32_t tex, uint32_t sl, uint32_t ox, uint32_t oy, uint32_t sw, uint32_t sh, uint64_t soff, uint64_t srows) {
  Op *o = op_new(OP_PRESERVE);
  const MTex *t = &g_tex[tex_index(tex)];
  o->tex = tex; o->slice = sl; o->ox = ox; o->oy = oy; o->sw = sw; o->sh = sh; o->soff = soff; o->srows = srows;
  tex_rows(o, 0, tex, sl, ox, oy, sw, sh);
  scratch_rows(o, 1, soff, srows, (uint64_t)((sw + t->block - 1) / t->block) << t->ksh, (sh + t->block - 1) / t->block);
}
static void enc_blit(uint32_t tex, uint32_t sl, uint32_t ox, uint32_t oy, uint32_t sw, uint32_t sh, uint64_t soff, uint64_t srows) {
  Op *o = op_new(OP_BLIT);
  const MTex *t = &g_tex[tex_index(tex)];
  o->tex = tex; o->slice = sl; o->ox = ox; o->oy = oy; o->sw = sw; o->sh = sh; o->soff = soff; o->srows = srows;
  tex_rows(o, 1, tex, sl, ox, oy, sw, sh);
  scratch_rows(o, 0, soff, srows, (uint64_t)((sw + t->block - 1) / t->block) << t->ksh, (sh + t->block - 1) / t->block);
}
static void enc_convert(const GpuConvertJob *x, uint32_t jid, uint64_t rows_off, uint32_t pad) {
  Op *o = op_new(OP_CONVERT);
  uint32_t w = x->param[7] & 65535u, h = x->param[7] >> 16, rp = pad ? pad : w;
  o->job = *x; o->jid = jid; o->soff = rows_off; o->pitch = rp;
  scratch_rows(o, 1, rows_off, (uint64_t)rp << x->kernel, (uint64_t)w << x->kernel, h);
}
static void exec_op(const Op *o) {
  if (o->kind == OP_CONVERT) { // tex_convert_batch: dst = rows + ((gy * rp + gx) << ksh), where the job covers
    const GpuConvertJob *x = &o->job;
    uint32_t w = x->param[7] & 65535u, h = x->param[7] >> 16, eb = 1u << x->kernel;
    for (uint32_t gy = 0; gy < h; gy++)
      for (uint32_t gx = 0; gx < w; gx++) {
        if (!covered(x, o->jid, gx, gy)) continue;
        uint64_t at = o->soff + (((uint64_t)gy * o->pitch + gx) << x->kernel);
        CHECK(at + eb <= g_scratch_cap);
        for (uint32_t b = 0; b < eb; b++) g_scratch[at + b] = value(o->jid, gx, gy, b);
      }
    return;
  }
  const MTex *t = &g_tex[tex_index(o->tex)];
  uint8_t *st = g_store[root_index(o->tex)];
  uint32_t bx = o->ox / t->block, by = o->oy / t->block, nbx = (o->sw + t->block - 1) / t->block, nby = (o->sh + t->block - 1) / t->block;
  uint64_t rb = (uint64_t)nbx << t->ksh;
  for (uint32_t y = 0; y < nby; y++) {
    uint8_t *tp = st + tex_off(t, o->slice, bx, by + y), *sp = g_scratch + o->soff + y * o->srows;
    CHECK(o->soff + y * o->srows + rb <= g_scratch_cap);
    if (o->kind == OP_BLIT) memcpy(tp, sp, rb); else memcpy(sp, tp, rb);
  }
}
static int conflict(const Op *a, const Op *b) {
  for (uint32_t i = 0; i < a->nwr; i++) {
    const Rng *w = &a->wr[i];
    for (uint32_t k = 0; k < b->nwr; k++) if (b->wr[k].res == w->res && b->wr[k].lo < w->hi && w->lo < b->wr[k].hi) return 1;
    for (uint32_t k = 0; k < b->nrd; k++) if (b->rd[k].res == w->res && b->rd[k].lo < w->hi && w->lo < b->rd[k].hi) return 1;
  }
  return 0;
}
// Run all ops, each interval in reverse; returns the number of same-interval conflicts.
static uint32_t gpu_run(void) {
  uint32_t hazards = 0;
  for (uint32_t a = 0; a < g_nops; a++)
    for (uint32_t b = a + 1; b < g_nops && g_ops[b].interval == g_ops[a].interval; b++)
      if (conflict(&g_ops[a], &g_ops[b]) || conflict(&g_ops[b], &g_ops[a])) hazards++;
  for (uint32_t s = 0; s < g_nops;) {
    uint32_t e = s;
    while (e < g_nops && g_ops[e].interval == g_ops[s].interval) e++;
    for (uint32_t x = e; x > s; x--) exec_op(&g_ops[x - 1]);
    s = e;
  }
  return hazards;
}

// the model of t_jobs_live (upload runs)
typedef struct {
  int merge; uint64_t max_scratch;
  int neg_no_overlap, neg_no_alias, neg_no_rewind_barrier, neg_pad0, neg_loose, neg_no_rev_origin; // deliberately broken planners
  int keyed;   // XNATIVE_CONV_COALESCE: groups by key (execConvMergeKeyed)
} Cfg;
typedef struct { uint32_t waves, blits, groups, merged, rewinds, barriers, max_run, alias_splits; uint64_t max_run_scratch; } Stats;
static uint64_t g_bump;
static uint64_t take(uint64_t n) { uint64_t off = (g_bump + 255u) & ~255ull; g_bump = off + n; CHECK(g_bump <= g_scratch_cap); return off; }
// The plain scan without merging, as reference, optionally without its overlap split (--neg).
static uint32_t old_scan(const GpuConvertJob *j, uint32_t i, uint32_t n, uint32_t group, uint64_t max, uint64_t *rs, int no_overlap) {
  ExecUploadSet seen = {{0}};
  execUploadMayOverlap(&seen, &j[i]);
  uint64_t run_scratch = execConvJobScratchBytes(&j[i], 1);
  uint32_t k;
  for (k = i + 1; k < n && k - i < group && j[k].to_title == j[i].to_title; k++) {
    uint64_t jb = execConvJobScratchBytes(&j[k], 1);
    if (max && run_scratch > 0 && run_scratch + jb > max) break;
    int apart = 0;
    if (!no_overlap && execUploadMayOverlap(&seen, &j[k])) {
      for (uint32_t m = i; m < k && !apart; m++) apart = execConvOverlap(&j[m], &j[k]);
    }
    if (apart) break;
    run_scratch += jb;
  }
  *rs = run_scratch;
  return k;
}
static int merge_try_loose(ExecConvMergeGroup *g, const ExecConvMergeJob *j, uint32_t *ox, uint32_t *oy) { // neg: ignores the height
  ExecConvMergeJob jj = *j; jj.h = g->g.h; jj.sh = g->g.sh;
  ExecConvMergeGroup c = *g;
  if (!execConvMergeTry(&c, &jj, ox, oy) || !*ox) return 0;
  g->g.w += j->w; g->g.sw += j->sw; g->n++;
  return 1;
}
static Stats sim_call(const GpuConvertJob *j, uint32_t n, const Cfg *cfg, uint32_t group_max) {
  Stats st; memset(&st, 0, sizeof st);
  g_nops = 0; g_interval = 0; g_bump = 0;
  const uint64_t max = cfg->max_scratch, budget = max ? 2 * max : 0, run_cap = execConvRunCap(cfg->merge, max);
  uint32_t *roots = NULL;
  if (cfg->merge && !cfg->neg_no_alias) {
    roots = malloc(n * sizeof *roots);
    for (uint32_t m = 0; m < n; m++) roots[m] = g_tex[tex_index(j[m].texture)].root;
  }
  uint64_t window = 0; int prev_blit = 0;
  uint32_t *grp = calloc(n, 4), *gx0 = calloc(n, 4), *gy0 = calloc(n, 4), *gw = calloc(n, 4), *gh = calloc(n, 4), *gn = calloc(n, 4);
  uint32_t *rsw = calloc(n, 4), *rsh = calloc(n, 4);
  uint64_t *soff = calloc(n, 8), *srows = calloc(n, 8);
  for (uint32_t i = 0, k; i < n; i = k) {
    uint64_t run_scratch;
    if (cfg->merge && !cfg->neg_no_overlap) {
      ExecConvRun run;
      k = execConvRunEnd(j, i, n, group_max, 1, run_cap, max, roots, &run);
      run_scratch = run.run_scratch;
      if (run.why == EXEC_CONV_END_ALIAS) st.alias_splits++;
    } else {
      k = old_scan(j, i, n, group_max, run_cap, &run_scratch, cfg->neg_no_overlap);
    }
    if (k - i > st.max_run) st.max_run = k - i;
    if (run_scratch > st.max_run_scratch) st.max_run_scratch = run_scratch;
    if (budget && window > 0 && run_scratch > 0 && window + run_scratch > budget) {
      if (!cfg->neg_no_rewind_barrier) { barrier(); st.barriers++; }
      g_bump = 0; window = 0; prev_blit = 0; st.rewinds++;
    }
    st.waves++;
    ExecConvMergeGroup mg; memset(&mg, 0, sizeof mg);
    uint32_t mg_last = UINT32_MAX;
    ExecConvMergeKeyed mk; execConvMergeKeyedReset(&mk);
    int did_step1 = 0;
    uint64_t actual = 0;
    for (uint32_t m = i; m < k; m++) {
      const MTex *t = &g_tex[tex_index(j[m].texture)];
      region_of(&j[m], &rsw[m], &rsh[m]);
      if (!(j[m].param[5] & 1u)) did_step1 = 1;
      grp[m] = m; gx0[m] = j[m].param[6] & 65535u; gy0[m] = j[m].param[6] >> 16;
      gw[m] = j[m].param[7] & 65535u; gh[m] = j[m].param[7] >> 16; gn[m] = 1;
      if (!cfg->merge) continue;
      ExecConvMergeJob mj = execConvMergeJobOf(&j[m], t->block, rsw[m], rsh[m], 1);
      uint32_t ox = 0, oy = 0;
      if (cfg->keyed) {   // exec_metal.m t_jobs_live, XNATIVE_CONV_COALESCE=1
        ExecConvMergeGroup *kg = execConvMergeKeyedTry(&mk, &mj, &ox, &oy);
        if (kg) {
          uint32_t L = kg->lead; grp[m] = L;
          if (!cfg->neg_no_rev_origin) { gx0[L] = kg->g.x0; gy0[L] = kg->g.y0; }
          gw[L] = kg->g.w; gh[L] = kg->g.h; gn[L] = kg->n; rsw[L] = kg->g.sw; rsh[L] = kg->g.sh;
          st.merged++; mk.last_lead = L;
        } else {
          execConvMergeKeyedStart(&mk, m, &mj);
        }
        continue;
      }
      int joined = mg_last != UINT32_MAX && mg_last + 1u == m &&
                   (cfg->neg_loose ? merge_try_loose(&mg, &mj, &ox, &oy) : execConvMergeTry(&mg, &mj, &ox, &oy));
      if (joined) {
        uint32_t L = mg.lead; grp[m] = L;
        if (!cfg->neg_no_rev_origin) { gx0[L] = mg.g.x0; gy0[L] = mg.g.y0; }
        gw[L] = mg.g.w; gh[L] = mg.g.h; gn[L] = mg.n; rsw[L] = mg.g.sw; rsh[L] = mg.g.sh;
        st.merged++;
      } else {
        execConvMergeStart(&mg, m, &mj);
      }
      mg_last = m;
    }
    for (uint32_t m = i; m < k; m++) {
      if (grp[m] != m) continue;
      uint64_t gr = (uint64_t)gw[m] << j[m].kernel, gi = gr * gh[m];
      soff[m] = take(gi); srows[m] = gr; actual += (gi + 255u) & ~255ull;
      if (gn[m] > 1) st.groups++;
    }
    if (did_step1) {
      if (prev_blit) { barrier(); st.barriers++; }
      for (uint32_t m = i; m < k; m++)
        if (grp[m] == m && !(j[m].param[5] & 1u))
          enc_preserve(j[m].texture, j[m].slice, gx0[m] * g_tex[tex_index(j[m].texture)].block,
                       gy0[m] * g_tex[tex_index(j[m].texture)].block, rsw[m], rsh[m], soff[m], srows[m]);
      barrier(); st.barriers++; // Blit -> Dispatch
    }
    for (uint32_t m = i; m < k; m++) { // ONE compute wave
      uint32_t L = grp[m];
      uint32_t pad = (gn[L] > 1 && !cfg->neg_pad0) ? gw[L] : 0;
      uint32_t jx = j[m].param[6] & 65535u, jy = j[m].param[6] >> 16;
      uint32_t ox = (cfg->neg_no_rev_origin && jx < gx0[L]) ? 0u : execConvMergeMemberOx(&j[m], gx0[L]);
      uint32_t oy = (cfg->neg_no_rev_origin && jy < gy0[L]) ? 0u : execConvMergeMemberOy(&j[m], gy0[L]);
      enc_convert(&j[m], m, soff[L] + execConvMergeRowsOff(ox, oy, gw[L], j[m].kernel), pad);
    }
    barrier(); st.barriers++; // Dispatch | Blit -> Blit
    for (uint32_t m = i; m < k; m++) { // ONE blit wave
      if (grp[m] != m) continue;
      const MTex *t = &g_tex[tex_index(j[m].texture)];
      enc_blit(j[m].texture, j[m].slice, gx0[m] * t->block, gy0[m] * t->block, rsw[m], rsh[m], soff[m], srows[m]);
      st.blits++;
    }
    prev_blit = 1;
    window += actual;
  }
  free(roots); free(grp); free(gx0); free(gy0); free(gw); free(gh); free(gn); free(rsw); free(rsh); free(soff); free(srows);
  return st;
}
// Sequential reference: each job, in order, writes the texels it covers.
static void reference(const GpuConvertJob *j, uint32_t n, uint8_t **out) {
  for (uint32_t t = 0; t < g_ntex; t++) {
    if (!g_store[t]) { out[t] = NULL; continue; }
    out[t] = malloc(tex_bytes(&g_tex[t]));
    memcpy(out[t], g_store[t], tex_bytes(&g_tex[t]));
  }
  for (uint32_t m = 0; m < n; m++) {
    const MTex *t = &g_tex[tex_index(j[m].texture)];
    uint8_t *st = out[root_index(j[m].texture)];
    uint32_t sw, sh; region_of(&j[m], &sw, &sh);
    uint32_t x0 = j[m].param[6] & 65535u, y0 = j[m].param[6] >> 16, nbx = (sw + t->block - 1) / t->block, nby = (sh + t->block - 1) / t->block;
    for (uint32_t gy = 0; gy < nby; gy++)
      for (uint32_t gx = 0; gx < nbx; gx++) {
        if (!covered(&j[m], m, gx, gy)) continue;
        uint8_t *p = st + tex_off(t, j[m].slice, x0 + gx, y0 + gy);
        for (uint32_t b = 0; b < (1u << t->ksh); b++) p[b] = value(m, gx, gy, b);
      }
  }
}
typedef struct { Stats st; uint32_t hazards, mismatches; } Outcome;
// Runs the jobs on a fresh copy of the current textures; restores them afterwards.
static Outcome run_case(const GpuConvertJob *j, uint32_t n, const Cfg *cfg, uint32_t group_max) {
  uint8_t *save[MAXTEX] = {0}, *ref[MAXTEX] = {0};
  for (uint32_t t = 0; t < g_ntex; t++) if (g_store[t]) { save[t] = malloc(tex_bytes(&g_tex[t])); memcpy(save[t], g_store[t], tex_bytes(&g_tex[t])); }
  reference(j, n, ref);
  Outcome oc; memset(&oc, 0, sizeof oc);
  oc.st = sim_call(j, n, cfg, group_max);
  oc.hazards = gpu_run();
  for (uint32_t t = 0; t < g_ntex; t++) {
    if (!g_store[t]) continue;
    if (memcmp(ref[t], g_store[t], tex_bytes(&g_tex[t]))) oc.mismatches++;
    memcpy(g_store[t], save[t], tex_bytes(&g_tex[t]));
    free(save[t]); free(ref[t]);
  }
  return oc;
}
static const Cfg OFF = {0, 1u << 20, 0, 0, 0, 0, 0, 0, 0}, ON = {1, 1u << 20, 0, 0, 0, 0, 0, 0, 0}, KEYED = {1, 1u << 20, 0, 0, 0, 0, 0, 0, 1};
static void expect_clean(const char *what, const Outcome *o) {
  if (o->hazards || o->mismatches) { fprintf(stderr, "FAIL %s: hazards=%u mismatches=%u\n", what, o->hazards, o->mismatches); exit(2); }
}

// scenarios
static uint32_t sc_hstrip(GpuConvertJob *j) { // 4 abutting 16x16 rects of one RGBA8 row (+ a partial strip below)
  tex_reset(); tex_add(1, 0, 64, 40, 1, 2);
  uint32_t n = 0;
  for (uint32_t x = 0; x < 64; x += 16) j[n++] = mk(1, 0, x, 0, 16, 16, 1);
  for (uint32_t x = 0; x < 64; x += 32) j[n++] = mk(1, 0, x, 16, 32, 8, 0);
  return n;
}
static uint32_t sc_interleave(GpuConvertJob *j) { // Two textures' 16x16 strips, interleaved (A B A B ...)
  tex_reset(); tex_add(1, 0, 64, 16, 1, 2); tex_add(2, 0, 64, 16, 1, 2);
  uint32_t n = 0;
  for (uint32_t x = 0; x < 64; x += 16) { j[n++] = mk(1, 0, x, 0, 16, 16, 1); j[n++] = mk(2, 0, x, 0, 16, 16, 1); }
  return n;
}
static uint32_t sc_vstrip(GpuConvertJob *j) { // BC-like (4x4 blocks of 16 B): rows of blocks stacked
  tex_reset(); tex_add(1, 0, 64, 64, 4, 4);
  uint32_t n = 0;
  for (uint32_t y = 0; y < 16; y += 4) j[n++] = mk(1, 1, 0, y, 16, 4, 1);
  return n;
}
static uint32_t sc_clip(GpuConvertJob *j) { // 60x60 texels of 4x4 blocks: the right / bottom blocks are clipped
  tex_reset(); tex_add(1, 0, 60, 60, 4, 3);
  uint32_t n = 0;
  j[n++] = mk(1, 0, 0, 0, 8, 4, 1);  // sw 32
  j[n++] = mk(1, 0, 8, 0, 8, 4, 1);  // sw 28 (clipped): joins (the group's right edge is unclipped)
  j[n++] = mk(1, 0, 8, 4, 8, 4, 0);  // next group: x-clipped lead
  j[n++] = mk(1, 0, 8, 8, 8, 4, 0);  // joins vertically: same clip in x
  j[n++] = mk(1, 0, 0, 12, 16, 4, 1); // bottom row of blocks: clipped in y
  return n;
}
static uint32_t sc_steps(GpuConvertJob *j) { // abutting in x with unequal heights: never one rect
  tex_reset(); tex_add(1, 0, 64, 32, 1, 2);
  uint32_t n = 0;
  j[n++] = mk(1, 0, 0, 0, 16, 16, 1); j[n++] = mk(1, 0, 16, 0, 16, 8, 1); j[n++] = mk(1, 0, 32, 0, 16, 16, 1);
  return n;
}
static uint32_t sc_disjoint(GpuConvertJob *j) { // three textures, disjoint: one run
  tex_reset(); tex_add(1, 0, 32, 32, 1, 2); tex_add(2, 0, 64, 64, 4, 4); tex_add(3, 0, 16, 16, 1, 0);
  uint32_t n = 0;
  j[n++] = mk(1, 0, 0, 0, 32, 8, 1); j[n++] = mk(2, 0, 0, 0, 16, 4, 1); j[n++] = mk(3, 1, 4, 4, 8, 8, 0);
  j[n++] = mk(1, 1, 0, 8, 32, 8, 1); j[n++] = mk(2, 1, 4, 4, 4, 4, 0); j[n++] = mk(3, 0, 0, 0, 16, 16, 1);
  return n;
}
static uint32_t sc_overlap(GpuConvertJob *j) { // abutting pair, then a job over both: its bytes must win
  tex_reset(); tex_add(1, 0, 64, 16, 1, 2);
  uint32_t n = 0;
  j[n++] = mk(1, 0, 0, 0, 16, 16, 1); j[n++] = mk(1, 0, 16, 0, 16, 16, 1);
  j[n++] = mk(1, 0, 8, 0, 16, 16, 0); j[n++] = mk(1, 0, 8, 0, 16, 16, 1); // partial, then whole, same rect
  j[n++] = mk(1, 0, 24, 0, 8, 16, 1); j[n++] = mk(1, 0, 32, 0, 16, 16, 1);
  return n;
}
static uint32_t sc_alias(GpuConvertJob *j) { // handle 2 is a view of 1 (one storage): different handles, same bytes
  tex_reset(); tex_add(1, 0, 32, 32, 1, 2); tex_add(2, 1, 32, 32, 1, 2); tex_add(3, 0, 32, 32, 1, 2);
  uint32_t n = 0;
  j[n++] = mk(1, 0, 0, 0, 16, 16, 1); j[n++] = mk(3, 0, 0, 0, 32, 32, 1);
  j[n++] = mk(2, 0, 0, 0, 16, 16, 1); j[n++] = mk(2, 0, 16, 0, 16, 16, 1);
  return n;
}
static uint32_t sc_cap(GpuConvertJob *j) { // 48 16x16 RGBA8 rects (1 KiB each): 4 KiB cap -> many runs, rewinds
  tex_reset(); tex_add(1, 0, 128, 96, 1, 2);
  uint32_t n = 0;
  for (uint32_t y = 0; y < 96; y += 16)
    for (uint32_t x = 0; x < 128; x += 16) j[n++] = mk(1, 0, x, y, 16, 16, (x / 16) & 1);
  return n;
}
static uint32_t sc_random(GpuConvertJob *j, uint32_t seed, int with_alias) {
  tex_reset(); tex_add(1, 0, 64, 64, 1, 2); tex_add(2, 0, 60, 60, 4, 4); tex_add(3, with_alias ? 1 : 0, 64, 64, 1, 2);
  uint32_t n = 8 + seed % 40, s = seed * 2654435761u + 1u;
#define RND() (s = s * 1103515245u + 12345u, (s >> 16) & 0x7fffu)
  for (uint32_t m = 0; m < n; m++) {
    uint32_t tex = 1 + RND() % 3, sl = RND() % 2;
    const MTex *t = &g_tex[tex_index(tex)];
    uint32_t bw = bw_of(t), bh = bh_of(t), cell = 4 + 4 * (RND() % 2);
    uint32_t x0 = (RND() % (bw / cell)) * cell, y0 = (RND() % (bh / cell)) * cell;
    uint32_t w = cell * (1 + RND() % 2), h = cell;
    if (RND() % 4 == 0) h = cell * 2;
    if (x0 + w > bw) w = bw - x0;
    if (y0 + h > bh) h = bh - y0;
    if (m && RND() % 2) { // continue the previous rect to the right or below (merge candidates)
      const GpuConvertJob *p = &j[m - 1];
      const MTex *pt = &g_tex[tex_index(p->texture)];
      uint32_t pbw = bw_of(pt), pbh = bh_of(pt);
      uint32_t px = p->param[6] & 65535u, py = p->param[6] >> 16, pw = p->param[7] & 65535u, ph = p->param[7] >> 16;
      if (RND() % 2 && px + pw < pbw) { tex = p->texture; sl = p->slice; x0 = px + pw; y0 = py; h = ph; w = (pbw - x0) < pw ? (pbw - x0) : pw; }
      else if (py + ph < pbh) { tex = p->texture; sl = p->slice; x0 = px; y0 = py + ph; w = pw; h = (pbh - y0) < ph ? (pbh - y0) : ph; }
    }
    j[m] = mk(tex, sl, x0, y0, w, h, RND() % 3 != 0);
  }
#undef RND
  return n;
}

static void test_run_cap(void) {
  CHECK(execConvRunCap(0, 16u << 20) == (16u << 20) && execConvRunCap(1, 16u << 20) == (32u << 20) && execConvRunCap(1, 0) == 0);
}
static void test_kernel_source(void) {
  const char *src = texKernelSource();
  CHECK(strstr(src, "const uint rp = it.pad ? it.pad : w;"));
  CHECK(strstr(src, "it.rows + ((ulong(gy + dy) * rp + gx + dx) << ksh)"));
  CHECK(strstr(src, "it.rows + ((ulong(gy) * rp + gx) << ksh)"));
  CHECK(!strstr(src, "ulong(gy) * w + gx") && !strstr(src, "ulong(gy + dy) * w + gx"));
  CHECK(strstr(src, "if (gx >= w || gy >= h) return;")); // the item's own extent still bounds it
}
static void test_planner_rules(void) {
  tex_reset(); tex_add(1, 0, 64, 64, 1, 2); tex_add(2, 0, 64, 64, 1, 2);
  ExecConvMergeGroup g; uint32_t ox, oy;
  GpuConvertJob a = mk(1, 0, 0, 0, 16, 8, 1), b = mk(1, 0, 16, 0, 16, 8, 1);
  ExecConvMergeJob ja = execConvMergeJobOf(&a, 1, 16, 8, 1), jb = execConvMergeJobOf(&b, 1, 16, 8, 1);
  execConvMergeStart(&g, 0, &ja);
  CHECK(execConvMergeTry(&g, &jb, &ox, &oy) && ox == 16 && oy == 0 && g.g.w == 32 && g.g.sw == 32 && g.n == 2);
  ExecConvMergeJob jc = execConvMergeJobOf(&(GpuConvertJob){0}, 1, 0, 0, 1);
  CHECK(!jc.ok); // zero-size
  struct { GpuConvertJob j; const char *why; } no[] = {
    {mk(2, 0, 16, 0, 16, 8, 1), "texture"}, {mk(1, 1, 16, 0, 16, 8, 1), "slice"}, {mk(1, 0, 16, 0, 16, 8, 0), "whole"},
    {mk(1, 0, 17, 0, 16, 8, 1), "gap"}, {mk(1, 0, 8, 0, 16, 8, 1), "overlap"}, {mk(1, 0, 16, 1, 16, 8, 1), "y shift"},
    {mk(1, 0, 16, 0, 16, 4, 1), "height"}, {mk(1, 0, 0, 0, 16, 8, 1), "same rect"},
  };
  for (uint32_t t = 0; t < sizeof no / sizeof *no; t++) {
    execConvMergeStart(&g, 0, &ja);
    ExecConvMergeJob jn = execConvMergeJobOf(&no[t].j, 1, (no[t].j.param[7] & 65535u), no[t].j.param[7] >> 16, 1);
    if (execConvMergeTry(&g, &jn, &ox, &oy)) { fprintf(stderr, "FAIL merged across %s\n", no[t].why); exit(2); }
  }
  { GpuConvertJob l = mk(1, 0, 16, 0, 16, 8, 1); l.level = 1; ExecConvMergeJob jl = execConvMergeJobOf(&l, 1, 16, 8, 1);
    execConvMergeStart(&g, 0, &ja); CHECK(!execConvMergeTry(&g, &jl, &ox, &oy)); }
  { GpuConvertJob kk = mk(1, 0, 16, 0, 16, 8, 1); kk.kernel = 3; ExecConvMergeJob jk = execConvMergeJobOf(&kk, 1, 16, 8, 1);
    execConvMergeStart(&g, 0, &ja); CHECK(!execConvMergeTry(&g, &jk, &ox, &oy)); }
  { GpuConvertJob pl = mk(1, 0, 16, 0, 16, 8, 1); pl.param[5] |= 2u << 1; ExecConvMergeJob jp = execConvMergeJobOf(&pl, 1, 16, 8, 1);
    execConvMergeStart(&g, 0, &ja); CHECK(!execConvMergeTry(&g, &jp, &ox, &oy)); }
  { GpuConvertJob up = mk(1, 0, 16, 0, 16, 8, 1); up.to_title = 1; ExecConvMergeJob ju = execConvMergeJobOf(&up, 1, 16, 8, 1);
    execConvMergeStart(&g, 0, &ja); CHECK(!execConvMergeTry(&g, &ju, &ox, &oy)); } // exports never merge
  { ExecConvMergeJob in = execConvMergeJobOf(&b, 1, 16, 8, 0); execConvMergeStart(&g, 0, &ja); CHECK(!execConvMergeTry(&g, &in, &ox, &oy)); }
  // clipped: a group whose right edge is clipped cannot grow to the right; vertical growth needs an unclipped bottom
  ExecConvMergeJob cl = execConvMergeJobOf(&a, 1, 12, 8, 1);
  execConvMergeStart(&g, 0, &cl); CHECK(!execConvMergeTry(&g, &jb, &ox, &oy));
  GpuConvertJob v = mk(1, 0, 0, 8, 16, 8, 1);
  ExecConvMergeJob jv = execConvMergeJobOf(&v, 1, 16, 8, 1), cly = execConvMergeJobOf(&a, 1, 16, 6, 1);
  execConvMergeStart(&g, 0, &cly); CHECK(!execConvMergeTry(&g, &jv, &ox, &oy));
  execConvMergeStart(&g, 0, &ja); CHECK(execConvMergeTry(&g, &jv, &ox, &oy) && ox == 0 && oy == 8 && g.g.h == 16 && g.g.sh == 16);
  CHECK(execConvMergeRowsOff(16, 0, 32, 2) == 64 && execConvMergeRowsOff(0, 8, 16, 4) == 8u * 16u * 16u && execConvMergeRowsOff(3, 2, 10, 0) == 23);
}
// Keyed merge: interleaved (texture, level, slice) keys each keep one open group; a job joins the group it
// abuts; a full table replaces its oldest group (a later abutting job then leads a fresh one); the pairwise rules hold.
static void test_keyed_merge(void) {
  tex_reset(); tex_add(1, 0, 64, 64, 1, 2); tex_add(2, 0, 64, 64, 1, 2);
  ExecConvMergeKeyed k; uint32_t ox, oy;
  execConvMergeKeyedReset(&k);
  CHECK(k.n == 0 && k.last_lead == UINT32_MAX);
  GpuConvertJob a0 = mk(1, 0, 0, 0, 16, 8, 1), b0 = mk(2, 0, 0, 0, 16, 8, 1), a1 = mk(1, 0, 16, 0, 16, 8, 1),
                b1 = mk(2, 0, 16, 0, 16, 8, 1), a2 = mk(1, 0, 32, 0, 16, 8, 1), s1 = mk(1, 1, 48, 0, 16, 8, 1);
  ExecConvMergeJob ja0 = execConvMergeJobOf(&a0, 1, 16, 8, 1), jb0 = execConvMergeJobOf(&b0, 1, 16, 8, 1),
                   ja1 = execConvMergeJobOf(&a1, 1, 16, 8, 1), jb1 = execConvMergeJobOf(&b1, 1, 16, 8, 1),
                   ja2 = execConvMergeJobOf(&a2, 1, 16, 8, 1), js1 = execConvMergeJobOf(&s1, 1, 16, 8, 1);
  CHECK(!execConvMergeKeyedTry(&k, &ja0, &ox, &oy)); execConvMergeKeyedStart(&k, 0, &ja0);
  CHECK(!execConvMergeKeyedTry(&k, &jb0, &ox, &oy)); execConvMergeKeyedStart(&k, 1, &jb0);
  ExecConvMergeGroup *g = execConvMergeKeyedTry(&k, &ja1, &ox, &oy);
  CHECK(g == &k.g[0] && ox == 16 && oy == 0 && g->n == 2);
  g = execConvMergeKeyedTry(&k, &jb1, &ox, &oy);
  CHECK(g == &k.g[1] && ox == 16 && g->n == 2);
  g = execConvMergeKeyedTry(&k, &ja2, &ox, &oy);
  CHECK(g == &k.g[0] && ox == 32 && g->n == 3 && g->g.w == 48 && k.n == 2);
  CHECK(!execConvMergeKeyedTry(&k, &js1, &ox, &oy));   // another slice never joins
  // full table: 8 more keys (slice 2..9 of texture 1) replace the oldest groups; texture 1 slice 0 is gone
  execConvMergeKeyedReset(&k);
  execConvMergeKeyedStart(&k, 0, &ja0);
  for (uint32_t s = 2; s < 2 + EXEC_CONV_KEYED_MAX; s++) {
    GpuConvertJob x = mk(1, s, 0, 0, 16, 8, 1); ExecConvMergeJob jx = execConvMergeJobOf(&x, 1, 16, 8, 1);
    CHECK(!execConvMergeKeyedTry(&k, &jx, &ox, &oy)); execConvMergeKeyedStart(&k, s, &jx);
  }
  CHECK(k.n == EXEC_CONV_KEYED_MAX && k.last_lead == 1u + EXEC_CONV_KEYED_MAX);
  CHECK(!execConvMergeKeyedTry(&k, &ja1, &ox, &oy));   // its group was replaced: ja1 leads a new one
  ExecConvMergeJob bad = execConvMergeJobOf(&(GpuConvertJob){0}, 1, 0, 0, 1);
  CHECK(!execConvMergeKeyedTry(&k, &bad, &ox, &oy));
}
// LROW (multi-row partial-row piece) keys merge groups and widens the sparse rect to the full block row.
// Model: a 64 x 64-texel level of 4 x 4-texel layout blocks (bw = bh = 2, block = 1), pitch 16 blocks; residency =
// the texels the sparse rect covers (clipped to the level, as the pool clips). A group's residency is
// execUploadSparseRect of its lead on the union rect; it must equal the union of its members' own residencies.
enum { LR_W = 64, LR_H = 64 };
static GpuConvertJob lr_job(uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint32_t p5) {
  GpuConvertJob j = mk(1, 0, x0, y0, w, h, 1);
  j.param[0] = 3u | (8u << 8) | (2u << 13) | (2u << 18);
  j.param[1] = 16; j.param[5] = p5;
  return j;
}
static void lr_cover(uint8_t *m, const GpuConvertJob *lead, uint32_t x, uint32_t y, uint32_t w, uint32_t h, int strip_lrow) {
  GpuConvertJob j = *lead;
  if (strip_lrow) j.param[5] &= ~EXEC_CONV_P5_LROW;
  (void)execUploadSparseRect(&j, 1, &x, &y, &w, &h);
  for (uint32_t yy = y; yy < y + h && yy < LR_H; yy++)
    for (uint32_t xx = x; xx < x + w && xx < LR_W; xx++) m[yy * LR_W + xx] = 1;
}
// Keyed merge of jobs j[0..n) (key without LROW when strip_key), then each group's residency; 1: equal to the members'.
static int lr_residency_same(const GpuConvertJob *j, uint32_t n, int strip_key, int strip_rect, uint32_t *merges) {
  static uint8_t a[LR_W * LR_H], b[LR_W * LR_H];
  memset(a, 0, sizeof a); memset(b, 0, sizeof b);
  ExecConvMergeKeyed k; execConvMergeKeyedReset(&k);
  uint32_t grp[16], gx[16], gy[16], gw[16], gh[16], ox, oy;
  *merges = 0;
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t x = j[i].param[6] & 65535u, y = j[i].param[6] >> 16, w = j[i].param[7] & 65535u, h = j[i].param[7] >> 16;
    lr_cover(a, &j[i], x, y, w, h, 0);   // the member alone (per-job conv_sparse_ensure)
    ExecConvMergeJob mj = execConvMergeJobOf(&j[i], 1, w, h, 1);
    if (strip_key) mj.whole &= ~EXEC_CONV_P5_LROW;
    ExecConvMergeGroup *g = execConvMergeKeyedTry(&k, &mj, &ox, &oy);
    if (g) { grp[i] = g->lead; gx[g->lead] = g->g.x0; gy[g->lead] = g->g.y0; gw[g->lead] = g->g.sw; gh[g->lead] = g->g.sh; ++*merges; }
    else { execConvMergeKeyedStart(&k, i, &mj); grp[i] = i; gx[i] = x; gy[i] = y; gw[i] = w; gh[i] = h; }
  }
  for (uint32_t i = 0; i < n; i++) if (grp[i] == i) lr_cover(b, &j[i], gx[i], gy[i], gw[i], gh[i], strip_rect);
  return !memcmp(a, b, sizeof a);
}
static const uint32_t LR_P = 1u | EXEC_CONV_P5_LBLOCK, LR_R = 1u | EXEC_CONV_P5_LBLOCK | EXEC_CONV_P5_LROW;
static void test_lrow_merge(void) {
  tex_reset(); tex_add(1, 0, LR_W, LR_H, 1, 2);
  ExecConvMergeGroup g; uint32_t ox, oy, merges;
  // Key: LROW never shares a group with a non-LROW piece (either order, horizontal or vertical), LROW joins LROW.
  GpuConvertJob p0 = lr_job(0, 0, 8, 4, LR_P), r1 = lr_job(8, 0, 8, 4, LR_R), r2 = lr_job(16, 0, 8, 4, LR_R);
  GpuConvertJob pv = lr_job(8, 4, 8, 4, LR_P), w0 = lr_job(0, 0, 8, 4, 1u);
  ExecConvMergeJob mp0 = execConvMergeJobOf(&p0, 1, 8, 4, 1), mr1 = execConvMergeJobOf(&r1, 1, 8, 4, 1),
                   mr2 = execConvMergeJobOf(&r2, 1, 8, 4, 1), mpv = execConvMergeJobOf(&pv, 1, 8, 4, 1),
                   mw0 = execConvMergeJobOf(&w0, 1, 8, 4, 1);
  CHECK(mr1.whole == LR_R && mp0.whole == LR_P);
  execConvMergeStart(&g, 0, &mp0); CHECK(!execConvMergeTry(&g, &mr1, &ox, &oy));   // LBLOCK lead, LROW right
  execConvMergeStart(&g, 0, &mr1); CHECK(!execConvMergeTry(&g, &mpv, &ox, &oy));   // LROW lead, LBLOCK below
  execConvMergeStart(&g, 0, &mw0); CHECK(!execConvMergeTry(&g, &mr1, &ox, &oy));   // plain whole lead
  execConvMergeStart(&g, 0, &mr1); CHECK(execConvMergeTry(&g, &mr2, &ox, &oy) && ox == 8 && g.g.w == 16 && g.g.whole == LR_R);
  // Sparse rect: an LROW piece covers its whole block row(s) (x 0 .. pitch * 4 = 64, clipped to the level).
  { uint32_t x = 8, y = 0, w = 8, h = 3; CHECK(execUploadSparseRect(&r1, 1, &x, &y, &w, &h) == 0 && x == 0 && y == 0 && w == 64 && h == 4); }
  { uint32_t x = 8, y = 0, w = 8, h = 3; CHECK(execUploadSparseRect(&p0, 1, &x, &y, &w, &h) == 0 && x == 8 && w == 8 && h == 4); }
  { uint32_t x = 8, y = 0, w = 8, h = 3; GpuConvertJob t = r1; t.to_title = 1;   // exports: untouched
    CHECK(execUploadSparseRect(&t, 1, &x, &y, &w, &h) == 1 && x == 8 && w == 8 && h == 3); }
  // Residency of keyed groups = the members' union: a split multi-row job (tail of row 0, whole row 1, head of row 2)
  // plus a neighbour's LROW head on row 0 and an LBLOCK piece on row 3; LROW groups of two jobs on one row.
  GpuConvertJob set[8] = {
    lr_job(0, 0, 40, 4, LR_R),                                                           // a neighbour's row-0 head
    lr_job(40, 0, 24, 4, LR_R), lr_job(0, 4, 64, 4, LR_P), lr_job(0, 8, 20, 4, LR_R),   // the split job
    lr_job(20, 8, 12, 4, LR_R),                                                          // a neighbour's row-2 tail
    lr_job(8, 12, 8, 4, LR_P), lr_job(16, 12, 8, 4, LR_R),                               // LBLOCK | LROW on row 3
  };
  CHECK(lr_residency_same(set, 7, 0, 0, &merges) && merges >= 2);
}
// 32-key interleaved keyed merge, reverse-order left/above abutting merges (including clipped edges),
// and intra-batch shadowed/exact-dup upload deduplication with sparse-rect and alias guards.
static uint32_t sc_rev_merge(GpuConvertJob *j) {
  tex_reset();
  tex_add(1, 0, 64, 64, 1, 2);
  tex_add(2, 0, 26, 22, 4, 3);   // BC8 clipped right & bottom edges (7x6 blocks, last block clipped to 2x2)
  uint32_t n = 0;
  // Texture 1: 2x2 tile merged in reverse order (bottom-right -> bottom-left -> top-row)
  j[n++] = mk(1, 0, 16, 8, 16, 8, 1);
  j[n++] = mk(1, 0, 0, 8, 16, 8, 1);
  j[n++] = mk(1, 0, 0, 0, 32, 8, 1);
  // Texture 1 partial reverse horizontal + vertical
  j[n++] = mk(1, 0, 48, 32, 16, 8, 0);
  j[n++] = mk(1, 0, 32, 32, 16, 8, 0);
  j[n++] = mk(1, 0, 32, 24, 32, 8, 0);
  // Texture 2 (clipped BC): clipped rightmost block first, then unclipped block to its left; clipped bottom first, then above
  j[n++] = mk(2, 0, 4, 0, 3, 2, 1);   // x=16..26 (clipped sw=10), y=0..8
  j[n++] = mk(2, 0, 0, 0, 4, 2, 1);   // x=0..16 (unclipped sw=16) joins left-of -> sw=26.
  j[n++] = mk(2, 0, 0, 4, 4, 2, 1);   // x=0..16, y=16..22 (clipped sh=6)
  j[n++] = mk(2, 0, 0, 2, 4, 2, 1);   // x=0..16, y=8..16 (unclipped sh=8) joins above-of -> sh=14.
  return n;
}
static int dedup_sparse_residency_same(const GpuConvertJob *orig, uint32_t n, int ignore_sparse, uint32_t *dropped_out) {
  static uint8_t a[LR_W * LR_H], b[LR_W * LR_H];
  memset(a, 0, sizeof a); memset(b, 0, sizeof b);
  for (uint32_t i = 0; i < n; i++) {
    lr_cover(a, &orig[i], orig[i].param[6] & 65535u, orig[i].param[6] >> 16,
             orig[i].param[7] & 65535u, orig[i].param[7] >> 16, 0);
  }
  GpuConvertJob copy[16];
  CHECK(n <= 16u);
  memcpy(copy, orig, n * sizeof *copy);
  uint32_t m = execConvDedupCompact(copy, n, NULL, ignore_sparse, dropped_out);
  for (uint32_t i = 0; i < m; i++) {
    lr_cover(b, &copy[i], copy[i].param[6] & 65535u, copy[i].param[6] >> 16,
             copy[i].param[7] & 65535u, copy[i].param[7] >> 16, 0);
  }
  return !memcmp(a, b, sizeof a);
}
static void test_32key_rev_and_dedup(void) {
  CHECK(EXEC_CONV_KEYED_MAX == 32);
  // 1. 32-texture interleaved keyed merge: 64 jobs (2 strips per texture, interleaved) -> 32 blits, 32 merged.
  {
    tex_reset();
    GpuConvertJob j[64];
    for (uint32_t t = 0; t < 32u; t++) tex_add(t + 1u, 0, 32, 16, 1, 2);
    for (uint32_t t = 0; t < 32u; t++) j[t] = mk(t + 1u, 0, 0, 0, 16, 8, 1);
    for (uint32_t t = 0; t < 32u; t++) j[32u + t] = mk(t + 1u, 0, 16, 0, 16, 8, 1);
    Outcome ky = run_case(j, 64u, &KEYED, 512);
    expect_clean("keyed-32", &ky);
    CHECK(ky.st.blits == 32 && ky.st.merged == 32 && ky.st.groups == 32 && ky.st.waves == 1);
  }
  // 2. Reverse-order left/above abutting merges (whole, partial, and clipped BC edges): exact byte match & 0 hazards.
  {
    GpuConvertJob j[32];
    uint32_t n = sc_rev_merge(j);
    Outcome on = run_case(j, n, &ON, 512), ky = run_case(j, n, &KEYED, 512);
    expect_clean("rev-merge on", &on);
    expect_clean("rev-merge keyed", &ky);
    CHECK(on.st.blits == 4 && on.st.merged == 6 && on.st.groups == 4);
    CHECK(ky.st.blits == 4 && ky.st.merged == 6 && ky.st.groups == 4);
  }
  // 3. Shadowed & exact-duplicate upload dedup (execConvDedupCompact):
  {
    tex_reset(); tex_add(1, 0, LR_W, LR_H, 1, 2); tex_add(2, 1, LR_W, LR_H, 1, 2); // tex 2 aliases tex 1
    // (a) Exact dup + whole subsumption on plain uploads -> drops both earlier jobs
    GpuConvertJob d1[4] = {
      mk(1, 0, 4, 4, 8, 8, 0),   // partial, shadowed by d1[2] whole
      mk(1, 0, 0, 0, 16, 16, 1), // exact dup of d1[2]
      mk(1, 0, 0, 0, 16, 16, 1), // surviving whole
      mk(1, 0, 32, 0, 8, 8, 1),  // disjoint, kept
    };
    uint32_t roots1[4] = {1, 1, 1, 1}, drop = 0;
    uint32_t m = execConvDedupCompact(d1, 4, roots1, 0, &drop);
    CHECK(drop == 2 && m == 2 && (d1[0].param[6] & 65535u) == 0 && (d1[1].param[6] & 65535u) == 32);

    // (b) Alias barrier: different-handle view (tex 2, root 1) between two identical tex 1 uploads blocks dedup.
    GpuConvertJob d2[3] = {
      mk(1, 0, 0, 0, 16, 16, 1),
      mk(2, 0, 0, 0, 16, 16, 1),
      mk(1, 0, 0, 0, 16, 16, 1),
    };
    uint32_t roots2[3] = {1, 1, 1};
    m = execConvDedupCompact(d2, 3, roots2, 0, &drop);
    CHECK(drop == 0 && m == 3);

    // (c) Sparse-coverage guard: A has LROW (covers full block row x=0..64, y=0..4); B is plain whole on x=8..16, y=0..4.
    // B covers A's element rect, not A's LROW sparse rect -> must REFUSE drop (drop == 0), residency preserved.
    GpuConvertJob sp_refuse[2] = { lr_job(8, 0, 8, 4, LR_R), lr_job(8, 0, 8, 4, 1u) };
    CHECK(dedup_sparse_residency_same(sp_refuse, 2, 0, &drop) && drop == 0);

    // (d) Sparse-coverage satisfied: B is plain whole covering full row x=0..64, y=0..4 -> MAY drop A (drop == 1),
    // residency identical.
    GpuConvertJob sp_ok[2] = { lr_job(8, 0, 8, 4, LR_R), lr_job(0, 0, 64, 4, 1u) };
    CHECK(dedup_sparse_residency_same(sp_ok, 2, 0, &drop) && drop == 1);

    // (e) Writeback barrier: never shadow across a to_title=1 writeback.
    GpuConvertJob wb[3] = { mk(1, 0, 0, 0, 16, 16, 1), mk(1, 0, 0, 0, 16, 16, 1), mk(1, 0, 0, 0, 16, 16, 1) };
    wb[1].to_title = 1;
    m = execConvDedupCompact(wb, 3, NULL, 0, &drop);
    CHECK(drop == 0 && m == 3);
  }
}
// With merging off the scan gives the plain scan's result, bit for bit (k and run_scratch), on random lists.
static void test_scan_regression(void) {
  GpuConvertJob j[64];
  for (uint32_t seed = 1; seed < 400; seed++) {
    uint32_t n = sc_random(j, seed, 1);
    if (seed % 5 == 0) for (uint32_t m = 0; m < n; m += 3) j[m].to_title = 1;
    for (uint32_t i = 0; i < n;) {
      uint64_t rs0, cap = (seed % 3) ? 4096u : 0u;
      uint32_t k0 = old_scan(j, i, n, 1 + seed % 9, cap, &rs0, 0);
      ExecConvRun run;
      uint32_t k1 = execConvRunEnd(j, i, n, 1 + seed % 9, 1, cap, cap, NULL, &run);
      CHECK(k0 == k1 && rs0 == run.run_scratch && run.cap_splits_avoided == 0);
      i = k1;
    }
  }
}
static void test_scenarios(void) {
  GpuConvertJob j[128];
  Outcome off, on;
  uint32_t n;
  n = sc_hstrip(j); off = run_case(j, n, &OFF, 512); on = run_case(j, n, &ON, 512);
  expect_clean("hstrip off", &off); expect_clean("hstrip on", &on);
  CHECK(off.st.blits == 6 && on.st.blits == 2 && on.st.groups == 2 && on.st.merged == 4 && on.st.waves == 1);
  n = sc_vstrip(j); off = run_case(j, n, &OFF, 512); on = run_case(j, n, &ON, 512);
  expect_clean("vstrip off", &off); expect_clean("vstrip on", &on);
  CHECK(off.st.blits == 4 && on.st.blits == 1 && on.st.merged == 3);
  n = sc_clip(j); off = run_case(j, n, &OFF, 512); on = run_case(j, n, &ON, 512);
  expect_clean("clip off", &off); expect_clean("clip on", &on);
  CHECK(on.st.blits == 3 && on.st.groups == 2);
  n = sc_steps(j); off = run_case(j, n, &OFF, 512); on = run_case(j, n, &ON, 512);
  expect_clean("steps off", &off); expect_clean("steps on", &on);
  CHECK(on.st.blits == 3 && on.st.merged == 0);
  n = sc_disjoint(j); off = run_case(j, n, &OFF, 512); on = run_case(j, n, &ON, 512);
  expect_clean("disjoint off", &off); expect_clean("disjoint on", &on);
  // compute wave -> one barrier -> blit wave: 1 run; barriers = Blit->Dispatch (partials) + Dispatch->Blit
  CHECK(on.st.waves == 1 && on.st.barriers == 2 && on.st.blits == 6 && off.st.waves == 1);
  n = sc_overlap(j); off = run_case(j, n, &OFF, 512); on = run_case(j, n, &ON, 512);
  expect_clean("overlap off", &off); expect_clean("overlap on", &on);
  CHECK(on.st.waves >= 3 && on.st.waves == off.st.waves); // the overlapping jobs stay in later runs, in order
  n = sc_alias(j); off = run_case(j, n, &OFF, 512); on = run_case(j, n, &ON, 512);
  expect_clean("alias on", &on);
  CHECK(on.st.alias_splits >= 1 && on.st.waves == 2);
  printf("  alias (pre-existing, merge off): view+parent in one blit wave: hazards=%u mismatches=%u (merge on: split, 0/0)\n",
         off.hazards, off.mismatches);
  CHECK(off.hazards > 0); // the plain scan does not see aliasing through a view; XNATIVE_CONV_MERGE=1 does
  Cfg capon = ON, capoff = OFF; capon.max_scratch = capoff.max_scratch = 4096;
  n = sc_cap(j); off = run_case(j, n, &capoff, 512); on = run_case(j, n, &capon, 512);
  expect_clean("cap off", &off); expect_clean("cap on", &on);
  CHECK(off.st.max_run_scratch <= 4096 && on.st.max_run_scratch <= 8192 && on.st.waves < off.st.waves && on.st.rewinds > 0 && off.st.rewinds > 0);
  CHECK(on.st.blits <= off.st.blits); // whole alternates: no merges here, only fewer runs
  // kGroup-limited runs
  n = sc_cap(j); on = run_case(j, n, &ON, 5); expect_clean("group5 on", &on); CHECK(on.st.max_run <= 5);
  // Keyed: the strips of two textures in turns: merging neighbours finds nothing, groups by key merge both
  n = sc_interleave(j); on = run_case(j, n, &ON, 512); Outcome ky = run_case(j, n, &KEYED, 512);
  expect_clean("interleave on", &on); expect_clean("interleave keyed", &ky);
  CHECK(on.st.blits == 8 && on.st.merged == 0 && ky.st.blits == 2 && ky.st.merged == 6 && ky.st.waves == 1);
  for (uint32_t sc = 0; sc < 3; sc++) {   // the adjacent-only shapes: keyed is never worse
    n = sc == 0 ? sc_hstrip(j) : sc == 1 ? sc_vstrip(j) : sc_clip(j);
    on = run_case(j, n, &ON, 512); ky = run_case(j, n, &KEYED, 512);
    expect_clean("keyed shape", &ky); CHECK(ky.st.blits <= on.st.blits);
  }
  // fuzz
  uint64_t blits_off = 0, blits_on = 0, blits_keyed = 0;
  for (uint32_t seed = 1; seed <= 600; seed++) {
    int alias = seed % 4 == 0;
    n = sc_random(j, seed, alias);
    Cfg a = ON, b = OFF; a.max_scratch = b.max_scratch = (seed % 3 == 0) ? 2048 : (1u << 20);
    on = run_case(j, n, &a, (seed % 7 == 0) ? 3 : 512);
    if (on.hazards || on.mismatches) { fprintf(stderr, "FAIL fuzz seed %u (on): hazards=%u mismatches=%u\n", seed, on.hazards, on.mismatches); exit(2); }
    Cfg kc = a; kc.keyed = 1;
    Outcome ko = run_case(j, n, &kc, (seed % 7 == 0) ? 3 : 512);
    if (ko.hazards || ko.mismatches) { fprintf(stderr, "FAIL fuzz seed %u (keyed): hazards=%u mismatches=%u\n", seed, ko.hazards, ko.mismatches); exit(2); }
    if (!alias) blits_keyed += ko.st.blits;
    if (!alias) {
      off = run_case(j, n, &b, (seed % 7 == 0) ? 3 : 512);
      if (off.hazards || off.mismatches) { fprintf(stderr, "FAIL fuzz seed %u (off): hazards=%u mismatches=%u\n", seed, off.hazards, off.mismatches); exit(2); }
      blits_off += off.st.blits; blits_on += on.st.blits;
    }
  }
  printf("  fuzz: 600 cases exact and hazard-free (off/on/keyed); blits off=%llu on=%llu keyed=%llu\n",
         (unsigned long long)blits_off, (unsigned long long)blits_on, (unsigned long long)blits_keyed);
}
// ExecTjChain: VIS barriers chained from one t_jobs_live to the next, and runs of kGroup=2048
static void test_tj_chain_and_kgroup2048(void) {
  ExecTjChain *ch = calloc(1, sizeof *ch);
  assert(ch != NULL);
  GpuConvertJob j1[2] = {0}, j2[2] = {0}, j_ov[1] = {0}, j_wb[1] = {0};
  j1[0].texture = 10; j1[1].texture = 11;
  j2[0].texture = 20; j2[1].texture = 21;
  j_ov[0].texture = 10;
  j_wb[0].texture = 30; j_wb[0].to_title = 1;
  uint32_t r1[2] = {10, 11}, r2[2] = {20, 21}, r_ov[1] = {10}, r_wb[1] = {30}, r_view[1] = {11};

  // Fresh chain is inactive.
  assert(!execTjChainCanChain(ch, 1, 0, 1, 5, 0, 4096, 0, 0, j1, r1, 2));
  // Record call 1 (enc_seq=5, saved=0/0, cur=0/4096, scratch_used=4096).
  execTjChainRecord(ch, 5, 0, 0, 0, 4096, 4096, 1, r1, 2);
  assert(ch->active && ch->nused == 2u);
  assert(execTjChainCanRewindScratch(ch, 0, 4096));
  // Disjoint pure guest->twin call 2 chains cleanly.
  assert(execTjChainCanChain(ch, 1, 0, 1, 5, 0, 4096, 0, 0, j2, r2, 2));
  // Overlapping root (direct or view sharing root 11) must not chain.
  assert(!execTjChainCanChain(ch, 1, 0, 1, 5, 0, 4096, 0, 0, j_ov, r_ov, 1));
  assert(!execTjChainCanChain(ch, 1, 0, 1, 5, 0, 4096, 0, 0, j2, r_view, 1));
  // Writeback (to_title=1) must not chain.
  assert(!execTjChainCanChain(ch, 1, 0, 1, 5, 0, 4096, 0, 0, j_wb, r_wb, 1));
  // Non-guest src_kind must not chain.
  GpuConvertJob j_ng = j2[0]; j_ng.src_kind = 1;
  assert(!execTjChainCanChain(ch, 1, 0, 1, 5, 0, 4096, 0, 0, &j_ng, r2, 1));
  // Intervening encoder op (enc_seq != 5) must not chain.
  assert(!execTjChainCanChain(ch, 1, 0, 1, 6, 0, 4096, 0, 0, j2, r2, 2));
  // Scratch cursor mutated by another op prevents chaining AND prevents unsafe rewind.
  assert(!execTjChainCanChain(ch, 1, 0, 1, 5, 0, 4352, 0, 0, j2, r2, 2));
  assert(!execTjChainCanRewindScratch(ch, 0, 4352));
  // prev_dirty_any / war_or_scoped_any / max_barriers / conv_merge=0 / no_enc must not chain.
  assert(!execTjChainCanChain(ch, 1, 0, 1, 5, 0, 4096, 1, 0, j2, r2, 2));
  assert(!execTjChainCanChain(ch, 1, 0, 1, 5, 0, 4096, 0, 1, j2, r2, 2));
  assert(!execTjChainCanChain(ch, 1, 1, 1, 5, 0, 4096, 0, 0, j2, r2, 2));
  assert(!execTjChainCanChain(ch, 0, 0, 1, 5, 0, 4096, 0, 0, j2, r2, 2));
  assert(!execTjChainCanChain(ch, 1, 0, 0, 5, 0, 4096, 0, 0, j2, r2, 2));
  // Chain call 2 -> roots accumulate (4 total), call 3 touching root 10 OR root 20 is rejected.
  execTjChainRecord(ch, 7, 0, 0, 0, 8192, 8192, 1, r2, 2);
  assert(ch->active && ch->nused == 4u);
  assert(!execTjChainCanChain(ch, 1, 0, 1, 7, 0, 8192, 0, 0, j_ov, r_ov, 1));
  assert(!execTjChainCanChain(ch, 1, 0, 1, 7, 0, 8192, 0, 0, j2, r2, 2));
  // Reset clears all roots cleanly.
  execTjChainReset(ch);
  assert(!ch->active && ch->nused == 0u);
  assert(!execTjChainHasRoot(ch, 10) && !execTjChainHasRoot(ch, 20));
  // Saturation (> EXEC_TJ_CHAIN_MAX_ROOTS) fails closed cleanly.
  uint32_t many[EXEC_TJ_CHAIN_MAX_ROOTS + 1u];
  for (uint32_t k = 0; k <= EXEC_TJ_CHAIN_MAX_ROOTS; k++) many[k] = 1000u + k;
  execTjChainRecord(ch, 9, 0, 0, 0, 4096, 4096, 1, many, EXEC_TJ_CHAIN_MAX_ROOTS + 1u);
  assert(!ch->active && ch->nused == 0u);
  free(ch);

  // Verify execConvRunEnd handles kGroup = 2048 in one single run.
  GpuConvertJob *big = calloc(2048, sizeof *big);
  uint32_t *roots = calloc(2048, sizeof *roots);
  assert(big && roots);
  for (uint32_t k = 0; k < 2048u; k++) {
    big[k].texture = 100u + k;
    big[k].kernel = 3; // 8 B
    big[k].param[7] = 4u | (4u << 16);
    roots[k] = 100u + k;
  }
  ExecConvRun run = {0};
  uint32_t end = execConvRunEnd(big, 0, 2048u, 2048u, 1, 64ull << 20, 32ull << 20, roots, &run);
  assert(end == 2048u && run.why == EXEC_CONV_END_LAST);
  free(roots);
  free(big);
  printf("  r86_79b: tj_chain (disjoint/overlap/wb/seq/scratch/saturation) + kGroup=2048 passed\n");
}
// The linear scans (ExecConvScan) give exactly the plain scans' answers.
static uint32_t w28_rnd(uint32_t *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }
static void w28_jobs(GpuConvertJob *j, uint32_t *root, uint32_t n, uint32_t seed) {
  uint32_t r = seed * 2654435761u + 1u;
  const uint32_t ntex = 1u + w28_rnd(&r) % (seed % 3u == 0u ? 8u : seed % 3u == 1u ? 200u : 3000u);
  const uint32_t alias = seed % 4u, wb = seed % 5u == 0u ? 40u : 0u, grid = 1u + w28_rnd(&r) % 32u;
  for (uint32_t k = 0; k < n; k++) {
    GpuConvertJob x;
    if (k && w28_rnd(&r) % 16u == 0u) {   // an exact duplicate of a recent job
      const uint32_t back = 1u + w28_rnd(&r) % (k < 64u ? k : 64u);
      j[k] = j[k - back]; root[k] = root[k - back];
      continue;
    }
    memset(&x, 0, sizeof x);
    x.texture = 1u + w28_rnd(&r) % ntex;
    x.level = (uint16_t)(w28_rnd(&r) % 3u); x.slice = (uint16_t)(w28_rnd(&r) % 2u);
    x.kernel = w28_rnd(&r) % 64u == 0u ? 8u : 3u;
    x.va = 0x100000ull * x.texture + 0x1000ull * (w28_rnd(&r) % 16u); x.bytes = 0x1000;
    x.param[0] = 1u | (8u << 8) | (4u << 13) | (4u << 18); x.param[1] = 2u;
    x.param[5] = (w28_rnd(&r) & 1u) | (w28_rnd(&r) % 8u == 0u ? 2u : 0u) | (w28_rnd(&r) % 6u == 0u ? EXEC_CONV_P5_LBLOCK : 0u);
    if (x.param[5] & EXEC_CONV_P5_LBLOCK && w28_rnd(&r) & 1u) x.param[5] |= EXEC_CONV_P5_LROW;
    x.param[6] = (w28_rnd(&r) % grid) * 4u | ((w28_rnd(&r) % grid) * 4u) << 16;
    x.param[7] = (1u + w28_rnd(&r) % 8u) | (1u + w28_rnd(&r) % 8u) << 16;
    if (wb && w28_rnd(&r) % wb == 0u) x.to_title = 1;
    if (w28_rnd(&r) % 200u == 0u) x.src_kind = 1;
    j[k] = x;
    root[k] = alias && w28_rnd(&r) % (alias * 20u) == 0u ? 1u + w28_rnd(&r) % ntex : x.texture;
  }
}
// neg: 1 = the hashed side does not see aliases. Returns the number of differing answers.
static uint32_t w28_compare(uint32_t cases, int neg, uint64_t *drops, uint64_t *whys) {
  enum { N = 2048 };
  ExecConvScan *sc = calloc(1, sizeof *sc);
  GpuConvertJob *j = malloc(N * sizeof *j);
  uint32_t *root = malloc(N * sizeof *root), *own = malloc(N * sizeof *own), bad = 0;
  uint8_t *a = malloc(N), *b = malloc(N);
  CHECK(sc && j && root && own && a && b);
  sc->gen = UINT32_MAX - 50u;   // the generation wraps during the run
  for (uint32_t seed = 1; seed <= cases; seed++) {
    uint32_t r = seed * 77u + 5u, n = 1u + w28_rnd(&r) % (seed % 4u ? 300u : N);
    w28_jobs(j, root, n, seed);
    for (uint32_t k = 0; k < n; k++) own[k] = j[k].texture;
    const uint32_t *ra = seed % 7u ? root : NULL, *rb = ra && neg ? own : ra;
    const uint32_t da = execConvDedupMask(j, n, ra, a, 0), db = execConvDedupMaskEx(sc, j, n, rb, b, 0);
    if (da != db || memcmp(a, b, n)) bad++;
    *drops += da;
    const uint32_t gm = seed % 3u ? 2048u : 1u + seed % 200u;
    const uint64_t cap = seed % 2u ? 0u : 4096u;
    for (uint32_t i = 0; i < n;) {
      ExecConvRun x = {0}, y = {0};
      const uint32_t e0 = execConvRunEnd(j, i, n, gm, 1, 2u * cap, cap, ra, &x);
      const uint32_t e1 = execConvRunEndEx(sc, j, i, n, gm, 1, 2u * cap, cap, rb, &y);
      if (e0 != e1 || x.run_scratch != y.run_scratch || x.cap_splits_avoided != y.cap_splits_avoided || x.why != y.why) bad++;
      whys[x.why]++;
      i = e0;
    }
  }
  free(sc); free(j); free(root); free(own); free(a); free(b);
  return bad;
}
static void test_linear_scans(void) {
  uint64_t drops = 0, whys[8] = {0};
  CHECK(w28_compare(4000u, 0, &drops, whys) == 0u);
  CHECK(drops > 1000u);
  for (int w = EXEC_CONV_END_LAST; w <= EXEC_CONV_END_ALIAS; w++) CHECK(whys[w] > 100u);   // every ending was exercised
  printf("  w28: linear scans == plain scans on 4000 random calls (drops=%llu; ends last=%llu group=%llu dir=%llu cap=%llu "
         "overlap=%llu alias=%llu)\n", (unsigned long long)drops, (unsigned long long)whys[0], (unsigned long long)whys[1],
         (unsigned long long)whys[2], (unsigned long long)whys[3], (unsigned long long)whys[4], (unsigned long long)whys[5]);
}
// Each broken planner must be caught (a hazard or a byte mismatch).
static int run_neg(void) {
  GpuConvertJob j[128];
  uint32_t n, caught = 0, total = 0;
  Outcome o;
  Cfg c;
#define NEG(name, cond) do { total++; if (cond) { caught++; printf("  neg %-22s caught\n", name); } else printf("  neg %-22s MISSED\n", name); } while (0)
  c = ON; c.neg_no_overlap = 1; n = sc_overlap(j); o = run_case(j, n, &c, 512); NEG("no-overlap-split", o.hazards || o.mismatches);
  c = ON; c.neg_no_alias = 1; n = sc_alias(j); o = run_case(j, n, &c, 512); NEG("no-alias-split", o.hazards || o.mismatches);
  c = ON; c.neg_no_rewind_barrier = 1; c.max_scratch = 4096; n = sc_cap(j); o = run_case(j, n, &c, 512); NEG("no-rewind-barrier", o.hazards || o.mismatches);
  c = ON; c.neg_pad0 = 1; n = sc_hstrip(j); o = run_case(j, n, &c, 512); NEG("merged-pad0", o.hazards || o.mismatches);
  c = ON; c.neg_loose = 1; n = sc_steps(j); o = run_case(j, n, &c, 512); NEG("merge-unequal-height", o.hazards || o.mismatches);
  c = KEYED; c.neg_pad0 = 1; n = sc_interleave(j); o = run_case(j, n, &c, 512); NEG("keyed-pad0", o.hazards || o.mismatches);
  {   // LROW dropped from the merge key / from execUploadSparseRect must change a group's residency.
    tex_reset(); tex_add(1, 0, LR_W, LR_H, 1, 2);
    GpuConvertJob s2[2] = {lr_job(8, 12, 8, 4, LR_P), lr_job(16, 12, 8, 4, LR_R)};
    GpuConvertJob s1[1] = {lr_job(40, 0, 24, 4, LR_R)};
    uint32_t mg;
    NEG("lrow-merge-key", !lr_residency_same(s2, 2, 1, 0, &mg));
    NEG("lrow-sparse-rect", !lr_residency_same(s1, 1, 0, 1, &mg));
  }
  // Negative controls: reverse-order merge without origin update; dedup ignoring sparse rect coverage.
  c = KEYED; c.neg_no_rev_origin = 1; n = sc_rev_merge(j); o = run_case(j, n, &c, 512);
  NEG("rev-merge-no-origin", o.hazards || o.mismatches);
  {
    tex_reset(); tex_add(1, 0, LR_W, LR_H, 1, 2);
    GpuConvertJob sp_refuse[2] = { lr_job(8, 0, 8, 4, LR_R), lr_job(8, 0, 8, 4, 1u) };
    uint32_t drop = 0;
    NEG("dedup-ignore-sparse", !dedup_sparse_residency_same(sp_refuse, 2, 1, &drop) && drop == 1);
  }
  { uint64_t dr = 0, wh[8] = {0}; NEG("w28-scan-no-alias", w28_compare(400u, 1, &dr, wh) != 0u); }
#undef NEG
  if (caught == total) { printf("test_conv_merge --neg: NEG CONTROL DETECTED ALL %u/%u\n", caught, total); return 1; }
  printf("test_conv_merge --neg: NEG CONTROL MISSED %u/%u\n", total - caught, total);
  return 0;
}
int main(int argc, char **argv) {
  g_scratch_cap = 64u << 20;
  g_scratch = malloc(g_scratch_cap);
  memset(g_scratch, 0xcd, g_scratch_cap);
  if (argc > 1 && !strcmp(argv[1], "--neg")) { int r = run_neg(); tex_reset(); free(g_scratch); return r; }
  test_run_cap();
  test_kernel_source();
  test_planner_rules();
  test_keyed_merge();
  test_lrow_merge();
  test_32key_rev_and_dedup();
  test_tj_chain_and_kgroup2048();
  test_scan_regression();
  test_linear_scans();
  test_scenarios();
  tex_reset();
  free(g_scratch);
  printf("test_conv_merge: ALL PASS\n");
  return 0;
}
