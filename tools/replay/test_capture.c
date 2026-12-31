// test_capture.c: CPU unit tests and negative controls for src/exec/capture.{h,c}.
// Compiles and runs under ASan+UBSan with zero Metal dependencies and zero cache side effects.
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "capture.h"
#include "exec_dev.h"
#include "fcap.h"
#include "fcap_msaa.h"
#include "fcap_cmp.h"
#include "mem.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, fmt, ...) do { \
  if (cond) { g_pass++; } \
  else { \
    g_fail++; \
    fprintf(stderr, "[FAIL] %s:%d: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
  } \
} while (0)

static void rmDirContents(const char *dir) {
  DIR *d = opendir(dir);
  if (!d) return;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
    unlink(p);
  }
  closedir(d);
  rmdir(dir);
}

static int countDirEntries(const char *dir) {
  DIR *d = opendir(dir);
  if (!d) return -1;
  int n = 0;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    n++;
  }
  closedir(d);
  return n;
}

// Mock executor + guest memory provider

typedef struct {
  uint32_t queues, view_rows, sampler_rows;
  uint32_t max_handle;

  // Guest memory pages:
  // phys 100 = non-zero page mapped at VA0 and aliased at VA2
  // phys 101 = all-zero page mapped at VA1
  // phys 200 = unmapped physical page referenced only in mid-frame EXEC_OP_MAP
  uint8_t page100[MEM_PAGE];
  uint8_t page101[MEM_PAGE];
  uint8_t page200[MEM_PAGE];
  uint64_t va0, va1, va2, va_map_dst;

  // Textures:
  //  10 = 16x16 RGBA8 color (untouched after pass -> live attachment anchor)
  //  11 = 16x16 RGBA8 color (overwritten by COPY -> invalidated anchor)
  //  12 = 16x16 RGBA8 UAV-writable (followed by DISPATCH -> invalidated anchor)
  //  13 = 8x8 D32S8 (format 260 -> both plane 1 depth & plane 2 stencil)
  //  14 = 8x8 MSAA 4x (samples=4 -> unchecked initial contents)
  //  15 = 8x8 lazy RO texture (lazy=1 -> FCAP_TEX_FLAG_LAZY)
  //  16 = texture view of 10
  //  20 = 16x16 RGBA8 present image (live present anchor)
  //  21 = 16x16 RGBA8 present plane1
  //  22 = 16x16 RGBA8 scale depth, 23 = motion, 24 = reactive
  // Pipelines:
  //  30 = graphics pipeline (geometry + pixel)
  //  31 = compute pipeline (compute + RDNA2 blob)
  uint8_t tex_init[16 * 16 * 4];
  uint8_t tex10_post[16 * 16 * 4];
  uint8_t tex20_post[16 * 16 * 4];
  uint8_t d32_plane1[8 * 8 * 4];
  uint8_t s8_plane2[8 * 8 * 1];
  uint8_t gfx_vs[24], gfx_ps[28], cs_lib[32], cs_rdna[40];

  int post_phase;
  int quiesce_on_cnt, quiesce_off_cnt, quiesce_depth;
  int walk_count;

  // Fault injection knobs for negative/feature controls:
  int fail_get_pipe;
  int partial_pipe_h;
  int fail_page_bytes_id;
  int fail_anchor_read_h;
  int inject_oob_handle;
  int inject_nested_view;
  uint32_t inject_p2_flags;
  int multi_slice_fail0;
  int overwrite_present_after;
  int enable_mapped_jobs;
  int cropped_present;
  int bind_msaa_in_vrow;
  int msaa_d32s8;

  // Built stream storage:
  ExecOp ops_main[8];
  ExecPass passes[2];
  ExecDraw draws[1];
  ExecDispatch disps[1];
  ExecCopy copies[2];
  ExecClear clears[1];
  ExecLabel labels[1];
  ExecResolve resolves[1];
  ExecRaster rasters[1];
  ExecBind binds[2];
  uint8_t upload[64];
  ExecStream st_main;

  ExecOp ops_map[1];
  ExecMap maps[1];
  uint32_t map_pages[2];
  ExecStream st_map;

  GpuConvertJob conv_jobs[1];
  int dummy_fence_a, dummy_fence_b;
} MockEnv;

static void mockInit(MockEnv *m) {
  memset(m, 0, sizeof(*m));
  m->queues = 3u;
  m->view_rows = 1024u;
  m->sampler_rows = XN_RAW_SAMPLER_ROWS + 32u;
  m->max_handle = 31u;

  m->va0        = MEM_LO + 0x100000ull;
  m->va1        = MEM_LO + 0x110000ull;
  m->va2        = MEM_LO + 0x120000ull;
  m->va_map_dst = MEM_LO + 0x140000ull;

  for (size_t i = 0; i < MEM_PAGE; i++) {
    m->page100[i] = (uint8_t)((i * 13u + 7u) & 0xffu);
    m->page101[i] = 0u;
    m->page200[i] = (uint8_t)((i * 29u + 3u) & 0xffu);
  }
  for (size_t i = 0; i < sizeof(m->tex_init); i++) {
    m->tex_init[i]   = (uint8_t)((i + 1u) & 0xffu);
    m->tex10_post[i] = (uint8_t)((i * 5u + 99u) & 0xffu);
    m->tex20_post[i] = (uint8_t)((i * 17u + 42u) & 0xffu);
  }
  for (size_t i = 0; i < sizeof(m->d32_plane1); i++) m->d32_plane1[i] = (uint8_t)(0x40u + (i & 63u));
  for (size_t i = 0; i < sizeof(m->s8_plane2); i++) m->s8_plane2[i] = (uint8_t)(0x80u + (i & 31u));
  for (size_t i = 0; i < sizeof(m->gfx_vs); i++) m->gfx_vs[i] = (uint8_t)(0x10u + i);
  for (size_t i = 0; i < sizeof(m->gfx_ps); i++) m->gfx_ps[i] = (uint8_t)(0x30u + i);
  for (size_t i = 0; i < sizeof(m->cs_lib); i++) m->cs_lib[i] = (uint8_t)(0x50u + i);
  for (size_t i = 0; i < sizeof(m->cs_rdna); i++) m->cs_rdna[i] = (uint8_t)(0x70u + i);
  for (size_t i = 0; i < sizeof(m->upload); i++) m->upload[i] = (uint8_t)(i * 3u);

  // Main stream:
  // op0: PASS0 writing tex 10 (color0), tex 11 (color1), tex 12 (color2, UAV), tex 13 (depth D32S8)
  // op1: PASS1 writing tex 14 (MSAA color0)
  // op2: COPY (MEMORY->TEX) overwriting tex 11
  // op3: COPY_SCALE referencing 20,21,22,23,24
  // op4: DISPATCH (invalidates UAV tex 12)
  // op5: CLEAR buffer
  // op6: LABEL
  // op7: RESOLVE
  m->ops_main[0] = (ExecOp){EXEC_OP_PASS, 0u};
  m->ops_main[1] = (ExecOp){EXEC_OP_PASS, 1u};
  m->ops_main[2] = (ExecOp){EXEC_OP_COPY, 0u};
  m->ops_main[3] = (ExecOp){EXEC_OP_COPY, 1u};
  m->ops_main[4] = (ExecOp){EXEC_OP_DISPATCH, 0u};
  m->ops_main[5] = (ExecOp){EXEC_OP_CLEAR, 0u};
  m->ops_main[6] = (ExecOp){EXEC_OP_LABEL, 0u};
  m->ops_main[7] = (ExecOp){EXEC_OP_RESOLVE, 0u};

  m->passes[0].color[0] = (ExecTarget){.texture = 10u, .load = EXEC_CLEAR};
  m->passes[0].color[1] = (ExecTarget){.texture = 11u, .load = EXEC_LOAD};
  m->passes[0].color[2] = (ExecTarget){.texture = 12u, .load = EXEC_LOAD};
  m->passes[0].depth    = (ExecTarget){.texture = 13u, .load = EXEC_CLEAR};
  m->passes[0].stencil  = (ExecTarget){.texture = 13u, .load = EXEC_CLEAR};
  m->passes[0].width = 16u; m->passes[0].height = 16u; m->passes[0].layers = 1u;
  m->passes[0].first_draw = 0u; m->passes[0].draws = 1u;

  m->passes[1].color[0] = (ExecTarget){.texture = 14u, .load = EXEC_LOAD};
  m->passes[1].width = 8u; m->passes[1].height = 8u; m->passes[1].layers = 1u;

  m->draws[0] = (ExecDraw){.pipeline = 30u, .raster = 0u, .bind = 0u, .count = {3u, 0u, 0u}, .instances = 1u};
  m->rasters[0] = (ExecRaster){.shading_rate = {1u, 1u}};
  m->binds[0].geometry = (ExecStageData){0u, 4u};
  m->binds[1].compute  = (ExecStageData){16u, 4u};
  m->disps[0] = (ExecDispatch){.pipeline = 31u, .bind = 1u, .count = {2u, 1u, 1u}};

  m->copies[0] = (ExecCopy){
    .kind = EXEC_COPY_TO_TEXTURE, .to_texture = 11u, .from_va = m->va0,
    .bytes = 16u * 16u * 4u, .row_bytes = 64u, .size = {16u, 16u, 1u},
  };
  m->copies[1] = (ExecCopy){
    .kind = EXEC_COPY_SCALE, .from_texture = 20u, .to_texture = 21u,
    .from_va = (uint64_t)22u | ((uint64_t)23u << 32),
    .to_va   = (uint64_t)24u | (0xdead0000ull << 32), // upper 32 bits non-handle.
    .size = {16u, 16u, 1u}, .to_origin = {16u, 16u, 1u},
  };
  m->clears[0] = (ExecClear){.to_va = m->va0, .bytes = 64u};
  m->labels[0] = (ExecLabel){.va = m->va0 + 128u, .value = 77u, .bytes = 8u, .clock = 0u};
  m->resolves[0] = (ExecResolve){.first = 0u, .count = 2u, .to_va = m->va0 + 256u};

  m->st_main = (ExecStream){
    .version = EXEC_VERSION,
    .nops = 8u, .ops = m->ops_main,
    .npasses = 2u, .passes = m->passes,
    .ndraws = 1u, .draws = m->draws,
    .ndispatches = 1u, .dispatches = m->disps,
    .ncopies = 2u, .copies = m->copies,
    .nclears = 1u, .clears = m->clears,
    .nlabels = 1u, .labels = m->labels,
    .nresolves = 1u, .resolves = m->resolves,
    .nrasters = 1u, .rasters = m->rasters,
    .nbinds = 2u, .binds = m->binds,
    .upload = m->upload, .upload_bytes = sizeof(m->upload),
  };

  // Map-only submission on FCAP_QUEUE_MAPS (15) mapping unmapped phys 200 + MEM_NONE.
  m->ops_map[0] = (ExecOp){EXEC_OP_MAP, 0u};
  m->maps[0] = (ExecMap){.va = m->va_map_dst, .first_page = 0u, .pages = 2u};
  m->map_pages[0] = 200u;
  m->map_pages[1] = MEM_NONE;
  m->st_map = (ExecStream){
    .version = EXEC_VERSION,
    .nops = 1u, .ops = m->ops_map,
    .nmaps = 1u, .maps = m->maps,
    .npage_list = 2u, .page_list = m->map_pages,
  };

  m->conv_jobs[0] = (GpuConvertJob){.kernel = 2u, .texture = 15u, .va = m->va0, .bytes = 256u};
}

static void mkLimits(void *ctx, uint32_t *q, uint32_t *vr, uint32_t *sr) {
  MockEnv *m = (MockEnv *)ctx;
  *q = m->queues; *vr = m->view_rows; *sr = m->sampler_rows;
}
static uint32_t mkMaxHandles(void *ctx) { return ((MockEnv *)ctx)->max_handle; }
static ExecQueueType mkQType(void *ctx, uint32_t q) {
  (void)ctx;
  return q == 0u ? EXEC_QUEUE_DIRECT : q == 1u ? EXEC_QUEUE_COMPUTE : EXEC_QUEUE_COPY;
}
static void mkWalk(void *ctx, ExecCaptureQueuedFn fn, void *cb) {
  MockEnv *m = (MockEnv *)ctx;
  m->walk_count++;
  ExecCaptureQueued q;

  // 1. Map-only submit on MAPS lane 15.
  memset(&q, 0, sizeof(q));
  q.kind = EXEC_CAP_Q_SUBMIT; q.queue = FCAP_QUEUE_MAPS; q.arrival = 1u; q.number = 1u;
  q.stream = &m->st_map;
  fn(cb, &q);

  // 2. Convert on LANE 16.
  memset(&q, 0, sizeof(q));
  q.kind = EXEC_CAP_Q_CONVERT; q.queue = FCAP_QUEUE_LANE; q.arrival = 2u;
  q.jobs = m->conv_jobs; q.njobs = 1u;
  fn(cb, &q);

  // 3. Main submit on queue 0.
  memset(&q, 0, sizeof(q));
  q.kind = EXEC_CAP_Q_SUBMIT; q.queue = 0u; q.arrival = 3u; q.number = 42u;
  q.stream = &m->st_main;
  fn(cb, &q);

  // 4. Signal fence A on queue 0, wait fence A on queue 1, wait label on queue 1, signal fence B.
  memset(&q, 0, sizeof(q));
  q.kind = EXEC_CAP_Q_SIGNAL; q.queue = 0u; q.arrival = 4u;
  q.fence = (const ExecFence *)&m->dummy_fence_a; q.value = 10u; q.cell = 9u;
  fn(cb, &q);

  memset(&q, 0, sizeof(q));
  q.kind = EXEC_CAP_Q_WAIT; q.queue = 1u; q.arrival = 5u;
  q.fence = (const ExecFence *)&m->dummy_fence_a; q.value = 10u; q.cell = 9u;
  fn(cb, &q);

  memset(&q, 0, sizeof(q));
  q.kind = EXEC_CAP_Q_WAIT_LABEL; q.queue = 1u; q.arrival = 6u;
  q.va = m->va0 + 128u; q.word = 8u; q.mask = ~0ull; q.cmp = EXEC_CMP_GE; q.value = 77u;
  fn(cb, &q);

  memset(&q, 0, sizeof(q));
  q.kind = EXEC_CAP_Q_SIGNAL; q.queue = 1u; q.arrival = 7u;
  q.fence = (const ExecFence *)&m->dummy_fence_b; q.value = 3u; q.cell = 2u;
  fn(cb, &q);

  // 5. Present (cropped on request) or Present2 on queue 0 (preserving p2_flags).
  memset(&q, 0, sizeof(q));
  if (m->cropped_present) {
    q.kind = EXEC_CAP_Q_PRESENT; q.queue = 0u; q.arrival = 8u;
    q.image = 20u;
    q.src[0] = 2; q.src[1] = 3; q.src[2] = 10; q.src[3] = 9; // 8x6 crop inside 16x16
    q.interval_us = 16667u; q.token = 99u;
  } else {
    q.kind = EXEC_CAP_Q_PRESENT2; q.queue = 0u; q.arrival = 8u;
    q.plane0 = m->inject_oob_handle ? 999u : 20u;
    q.plane1 = 21u;
    q.frame_no = 5500u;
    q.p2_flags = m->inject_p2_flags ? m->inject_p2_flags : EXEC_PRESENT2_DO_NOT_WAIT;
  }
  fn(cb, &q);

  if (m->overwrite_present_after) {
    // Subsequent submit overwriting plane0 (tex 20) after Present2.
    static ExecOp ow_op = {EXEC_OP_COPY, 0u};
    static ExecCopy ow_cp;
    memset(&ow_cp, 0, sizeof(ow_cp));
    ow_cp.kind = EXEC_COPY_TO_TEXTURE; ow_cp.to_texture = 20u; ow_cp.from_va = m->va0;
    ow_cp.bytes = 16u * 16u * 4u; ow_cp.row_bytes = 64u; ow_cp.size[0] = 16u; ow_cp.size[1] = 16u; ow_cp.size[2] = 1u;
    static ExecStream ow_s;
    memset(&ow_s, 0, sizeof(ow_s));
    ow_s.version = EXEC_VERSION; ow_s.nops = 1u; ow_s.ops = &ow_op; ow_s.ncopies = 1u; ow_s.copies = &ow_cp;
    memset(&q, 0, sizeof(q));
    q.kind = EXEC_CAP_Q_SUBMIT; q.queue = 0u; q.arrival = 9u; q.number = 43u; q.stream = &ow_s;
    fn(cb, &q);
  }
}
static uint32_t mkRows(void *ctx, ExecRowSnapshot *out, uint32_t max) {
  MockEnv *m = (MockEnv *)ctx;
  if (max < 3u) return 0u;
  out[0] = (ExecRowSnapshot){.row = 1u, .generation = 5u, .word1 = 0x11u, .word3 = 0x22u, .read = 16u, .write = 0u};
  out[1] = (ExecRowSnapshot){.row = 2u, .generation = 6u, .word1 = 0x33u, .word3 = 0x44u, .read = 12u, .write = 12u};
  if (m->bind_msaa_in_vrow) {
    out[2] = (ExecRowSnapshot){.row = 3u, .generation = 7u, .word1 = 0x55u, .word3 = 0x66u, .read = 14u, .write = 0u};
    return 3u;
  }
  return 2u;
}
static uint32_t mkSamplers(void *ctx, ExecSamplerSnapshot *out, uint32_t max) {
  (void)ctx;
  if (max < 2u) return 0u;
  out[0] = (ExecSamplerSnapshot){.row = 1u, .w = {1u, 2u, 3u, 4u}};
  out[1] = (ExecSamplerSnapshot){.row = XN_RAW_SAMPLER_ROWS + 5u, .w = {5u, 6u, 7u, 8u}};
  return 2u;
}
static int mkTex(void *ctx, ExecHandle h, ExecTexSnapshot *out) {
  MockEnv *m = (MockEnv *)ctx;
  memset(out, 0, sizeof(*out));
  out->handle = h;
  switch (h) {
    case 10u: case 11u: case 20u: case 21u: case 22u: case 23u: case 24u:
      out->format = 70u; out->type = 2u; out->width = 16u; out->height = 16u;
      out->depth = 1u; out->levels = 1u;
      out->slices = (m->multi_slice_fail0 && h == 22u) ? 2u : 1u;
      out->samples = 1u; out->usage = 5u;
      return 1;
    case 12u:
      out->format = 70u; out->type = 2u; out->width = 16u; out->height = 16u;
      out->depth = 1u; out->levels = 1u; out->slices = 1u; out->samples = 1u; out->usage = 7u; // usage & 2 (UAV)
      return 1;
    case 13u:
      out->format = 260u; out->type = 2u; out->width = 8u; out->height = 8u;
      out->depth = 1u; out->levels = 1u; out->slices = 1u; out->samples = 1u; out->usage = 5u;
      return 1;
    case 14u:
      out->format = m->msaa_d32s8 ? 260u : 70u; out->type = 4u; out->width = 8u; out->height = 8u;
      out->depth = 1u; out->levels = 1u; out->slices = 1u; out->samples = 4u; out->usage = 4u;
      return 1;
    case 15u:
      out->format = 70u; out->type = 2u; out->width = 8u; out->height = 8u;
      out->depth = 1u; out->levels = 1u; out->slices = 1u; out->samples = 1u; out->usage = 1u; out->lazy = 1u;
      return 1;
    case 16u:
      out->format = 70u; out->type = 2u; out->width = 16u; out->height = 16u;
      out->depth = 1u; out->levels = 1u; out->slices = 1u; out->samples = 1u; out->usage = 1u;
      out->view = 1u; out->parent = m->inject_nested_view ? 17u : 10u;
      return 1;
    case 17u:
      if (!m->inject_nested_view) return 0;
      out->format = 70u; out->type = 2u; out->width = 16u; out->height = 16u;
      out->depth = 1u; out->levels = 1u; out->slices = 1u; out->samples = 1u; out->usage = 1u;
      out->view = 1u; out->parent = 16u;
      return 1;
    default:
      return 0;
  }
}
static uint32_t mkFmtBytes(void *ctx, uint32_t fmt, uint32_t plane, uint32_t *blk) {
  (void)ctx;
  *blk = 1u;
  if (fmt == 70u) return plane == 0u ? 4u : 0u;
  if (fmt == 260u) return plane == 1u ? 4u : plane == 2u ? 1u : 0u;
  return 0u;
}
static int mkPipe(void *ctx, ExecHandle h, ExecPipelineSnapshot *out) {
  MockEnv *m = (MockEnv *)ctx;
  if (m->fail_get_pipe && h == (ExecHandle)m->fail_get_pipe) return 0;
  memset(out, 0, sizeof(*out));
  if (h == 30u) {
    void *vs = malloc(sizeof(m->gfx_vs)); void *ps = malloc(sizeof(m->gfx_ps));
    if (!vs || !ps) { free(vs); free(ps); return 0; }
    memcpy(vs, m->gfx_vs, sizeof(m->gfx_vs)); memcpy(ps, m->gfx_ps, sizeof(m->gfx_ps));
    out->desc.geometry_lib = vs; out->desc.geometry_bytes = sizeof(m->gfx_vs);
    if (m->partial_pipe_h == 30) {
      free(ps);
      out->desc.pixel_lib = NULL;
      out->desc.pixel_bytes = sizeof(m->gfx_ps); // simulates partial stage copy failure.
    } else {
      out->desc.pixel_lib = ps;
      out->desc.pixel_bytes = sizeof(m->gfx_ps);
    }
    out->desc.targets = 3u; out->desc.format[0] = 70u; out->desc.depth_format = 260u; out->desc.samples = 1u;
    out->key32 = 0x30303030u;
    return 1;
  }
  if (h == 31u) {
    void *cs = malloc(sizeof(m->cs_lib));
    if (!cs) return 0;
    memcpy(cs, m->cs_lib, sizeof(m->cs_lib));
    out->desc.compute_lib = cs; out->desc.compute_bytes = sizeof(m->cs_lib);
    out->desc.simd = 32u; out->desc.group[0] = 64u; out->desc.group[1] = 1u; out->desc.group[2] = 1u;
    out->key32 = 0x31313131u;
    return 1;
  }
  return 0;
}
static void mkFreePipe(void *ctx, ExecPipelineSnapshot *snap) {
  (void)ctx;
  free((void *)snap->desc.geometry_lib);
  free((void *)snap->desc.pixel_lib);
  free((void *)snap->desc.compute_lib);
  memset(snap, 0, sizeof(*snap));
}
static int mkReadTex(void *ctx, ExecHandle h, uint32_t lv, uint32_t sl, uint32_t pl,
                     const uint32_t reg[6], void *out, size_t bytes) {
  MockEnv *m = (MockEnv *)ctx;
  (void)lv;
  if (!m->post_phase && m->multi_slice_fail0 && h == 22u && sl == 0u) return 0;
  if (m->post_phase && m->fail_anchor_read_h && h == (ExecHandle)m->fail_anchor_read_h) return 0;
  if (h == 13u) {
    if (pl == 1u && bytes == sizeof(m->d32_plane1)) { memcpy(out, m->d32_plane1, bytes); return 1; }
    if (pl == 2u && bytes == sizeof(m->s8_plane2))  { memcpy(out, m->s8_plane2, bytes);  return 1; }
    return 0;
  }
  const uint8_t *src = (m->post_phase && h == 10u) ? m->tex10_post
                     : (m->post_phase && h == 20u) ? m->tex20_post
                     : m->tex_init;
  if (bytes == sizeof(m->tex_init)) {
    memcpy(out, src, bytes);
    return 1;
  }
  if (reg && reg[3] > 0u && reg[4] > 0u && reg[0] + reg[3] <= 16u && reg[1] + reg[4] <= 16u &&
      bytes == (size_t)reg[3] * (size_t)reg[4] * 4u) {
    uint8_t *dst = (uint8_t *)out;
    for (uint32_t y = 0; y < reg[4]; y++) {
      memcpy(dst + (size_t)y * reg[3] * 4u,
             src + ((size_t)(reg[1] + y) * 16u + reg[0]) * 4u,
             (size_t)reg[3] * 4u);
    }
    return 1;
  }
  return 0;
}
static uint32_t mkGpuPage(void *ctx, uint64_t va) {
  MockEnv *m = (MockEnv *)ctx;
  if (va == m->va0) return 100u;
  if (va == m->va1) return 101u;
  if (va == m->va2) return 100u; // alias of phys 100.
  return MEM_NONE;
}
static const void *mkPageBytes(void *ctx, uint32_t pid) {
  MockEnv *m = (MockEnv *)ctx;
  if (m->fail_page_bytes_id && pid == (uint32_t)m->fail_page_bytes_id) return NULL;
  if (pid == 100u) return m->page100;
  if (pid == 101u) return m->page101;
  if (pid == 200u) return m->page200;
  return NULL;
}
static void mkQuiesce(void *ctx, int on) {
  MockEnv *m = (MockEnv *)ctx;
  if (on) { m->quiesce_on_cnt++; m->quiesce_depth++; }
  else    { m->quiesce_off_cnt++; m->quiesce_depth--; }
}
static int mkRdnaBlob(void *ctx, ExecHandle pipe, uint32_t stg,
                      const void **out_data, size_t *out_bytes, char out_name[96]) {
  MockEnv *m = (MockEnv *)ctx;
  if (pipe == 31u && stg == 2u) {
    *out_data = m->cs_rdna;
    *out_bytes = sizeof(m->cs_rdna);
    snprintf(out_name, 96, "mock_cs_kernel");
    return 1;
  }
  return 0;
}

static uint32_t mkMappedJobs(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n,
                             GpuConvertJob *out, uint32_t max) {
  MockEnv *m = (MockEnv *)ctx;
  (void)pages; (void)n;
  if (!m->enable_mapped_jobs || max < 1u || va != m->va_map_dst) return 0u;
  memset(&out[0], 0, sizeof(out[0]));
  out[0].kernel = 2u; out[0].texture = 22u; out[0].va = va; out[0].bytes = 256u;
  return 1u;
}

static ExecCaptureProvider makeProvider(MockEnv *m) {
  return (ExecCaptureProvider){
    .ctx = m, .get_limits = mkLimits, .max_handles = mkMaxHandles, .queue_type = mkQType,
    .walk_queued = mkWalk, .get_rows = mkRows, .get_samplers = mkSamplers, .get_tex = mkTex,
    .format_bytes = mkFmtBytes, .get_pipe = mkPipe, .free_pipe = mkFreePipe,
    .read_tex_plane = mkReadTex, .gpu_page_at = mkGpuPage, .page_bytes = mkPageBytes,
    .quiesce = mkQuiesce, .mapped_jobs = m->enable_mapped_jobs ? mkMappedJobs : NULL,
    .rdna_blob = mkRdnaBlob,
    .va_lo = m->va0, .va_hi = m->va2 + MEM_PAGE,
  };
}

// Test 1: full round-trip capture, verification and live anchor check

// Mock twin registry. Handle 10 is used by the frame, 99 is not, handle 0 must be skipped.
static uint32_t mockTwins(void *ctx, XnCohTwinInfo **out) {
  (void)ctx;
  XnCohTwinInfo *t = (XnCohTwinInfo *)calloc(3u, sizeof(*t));
  if (!t) { *out = NULL; return 0; }
  for (uint32_t i = 0; i < 3u; i++) {
    t[i].va = 0x200000000ull + (uint64_t)i * 0x100000ull; t[i].bytes = 0x10000ull;
    t[i].format = 28; t[i].mode = 9; t[i].dim = 3; t[i].width = 64; t[i].height = 64; t[i].depth = 1;
    t[i].levels = 1; t[i].slices = 1; t[i].planes = 1; t[i].plane0_e = 2; t[i].plane0_block = 1;
    t[i].plane_bytes[0] = 0x4000ull; t[i].sparse_first_tail = UINT32_MAX; t[i].ntex = 1; t[i].nslots = 1;
  }
  t[0].handle = 10; t[0].writable = 1; t[0].nmeta = 1; t[0].meta_at[0] = 0x8000ull; t[0].meta_bytes[0] = 0x100ull;
  t[0].n_gpu = 2; t[0].n_cpu = 1;
  t[1].handle = 99; t[1].sparse_first_tail = 3; t[1].format = 45; // 24-bit depth format -> opaque
  t[2].handle = 0;
  *out = t;
  return 3u;
}

static void testFullCaptureRoundTrip(void) {
  char tmpl[] = "/tmp/xn_test_cap_ok_XXXXXX";
  char *td = mkdtemp(tmpl);
  CHECK(td != NULL, "mkdtemp failed");
  if (!td) return;

  MockEnv *m = (MockEnv *)calloc(1u, sizeof(*m));
  CHECK(m != NULL, "oom MockEnv");
  if (!m) { rmdir(td); return; }
  mockInit(m);

  ExecCaptureProvider prov = makeProvider(m);
  ExecCaptureConfig cfg = {
    .dir = td, .frame_number = 5500u,
    .build_fingerprint = "test-sha-5500", .machine_fingerprint = "test-mac",
    .max_attachment_anchors = 4u, .record_anchors = 1, .quiesce_memory = 1,
    .twins = mockTwins,
  };

  FcapErr err;
  ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
  CHECK(sess != NULL, "execCaptureBegin failed: %s", err.what);
  if (!sess) { free(m); rmDirContents(td); return; }

  CHECK(m->quiesce_on_cnt == 1 && m->quiesce_off_cnt == 1 && m->quiesce_depth == 0,
        "quiesce balanced: on=%d off=%d depth=%d", m->quiesce_on_cnt, m->quiesce_off_cnt, m->quiesce_depth);
  CHECK(m->walk_count == 1, "single-walk consistency: walk_queued invoked exactly once (got %d)", m->walk_count);

  // Simulate live frame finishing on GPU before reading post-frame anchors.
  m->post_phase = 1;
  // Also exercise explicit custom anchor API (execCaptureAddAnchor).
  static const uint8_t kBufAnchorBytes[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
  FcapAnchorRec custom_anc;
  memset(&custom_anc, 0, sizeof(custom_anc));
  custom_anc.kind = FCAP_ANCHOR_BUFFER;
  custom_anc.op_id = (FcapOpId){0u, 1u, 0u, 0u};
  custom_anc.slot = -1;
  custom_anc.resource_id = 777u;
  custom_anc.bytes = sizeof(kBufAnchorBytes);
  fcapHashBytes(kBufAnchorBytes, sizeof(kBufAnchorBytes), &custom_anc.sha256);
  snprintf(custom_anc.name, sizeof(custom_anc.name), "custom_buf");
  CHECK(execCaptureAddAnchor(sess, &custom_anc, &err) == FCAP_OK, "execCaptureAddAnchor ok");

  ExecCaptureStats stats;
  FcapEndRec end;
  FcapStatus st = execCaptureFinish(sess, 1, &stats, &end, &err);
  CHECK(st == FCAP_OK, "execCaptureFinish failed: %s", err.what);

  CHECK(stats.mapped_pages == 3u, "expected 3 mapped pages (incl. alias), got %llu", (unsigned long long)stats.mapped_pages);
  CHECK(stats.unique_pages == 3u, "expected 3 unique pages (100,101,200), got %llu", (unsigned long long)stats.unique_pages);
  CHECK(stats.zero_pages == 1u, "expected 1 zero page (101), got %llu", (unsigned long long)stats.zero_pages);
  CHECK(stats.map_only_pages == 1u, "expected 1 map-only phys page (200), got %llu", (unsigned long long)stats.map_only_pages);
  CHECK(stats.pages_bytes == 2u * MEM_PAGE, "expected 2 non-zero pages written, got %llu", (unsigned long long)stats.pages_bytes);
  CHECK(stats.textures == 11u, "expected 11 base textures (10..15,20..24), got %u", stats.textures);
  CHECK(stats.tex_views == 1u, "expected 1 view (16), got %u", stats.tex_views);
  CHECK(stats.pipelines == 2u, "expected 2 pipelines (30,31), got %u", stats.pipelines);
  CHECK(stats.view_rows == 2u, "expected 2 view rows, got %u", stats.view_rows);
  CHECK(stats.sampler_rows == 2u, "expected 2 sampler rows, got %u", stats.sampler_rows);
  CHECK(stats.items == 8u, "expected 8 queued items (map-only,conv,submit,sig,wait,wait_lbl,sig,present2), got %u", stats.items);
  CHECK(stats.unchecked == 1u, "expected 1 unchecked record (MSAA tex 14), got %u", stats.unchecked);
  CHECK(stats.unchecked_msaa == 1u, "expected 1 unchecked_msaa record (MSAA tex 14), got %u", stats.unchecked_msaa);
  // Anchors: explicit custom buffer (777) + present plane0 (tex 20) + present plane1 (tex 21)
  // + untouched color0 (tex 10) + untouched depth D32S8 (tex 13 slot8) + untouched stencil S8 (tex 13 slot9) -> 6 anchors.
  // Tex 11 (overwritten by COPY), tex 12 (UAV + DISPATCH), tex 14 (MSAA) must not be anchored.
  CHECK(stats.anchors == 6u,
        "expected 6 live anchors (custom777 + present20 + plane21 + tex10 + depth13 + stencil13), got %u",
        stats.anchors);

  // Full directory + SHA256SUMS + per-slice/blob integrity verification.
  FcapHeader vhdr;
  FcapEndRec vend;
  st = fcapVerifyDir(td, &vhdr, &vend, &err);
  CHECK(st == FCAP_OK, "fcapVerifyDir failed: %s", err.what);
  CHECK(vhdr.format_version == FCAP_FORMAT_VERSION, "version=%u", vhdr.format_version);
  CHECK(vhdr.abi_raw_sampler_rows == XN_RAW_SAMPLER_ROWS, "raw_sampler_rows=%u", vhdr.abi_raw_sampler_rows);
  CHECK((vhdr.capture_flags & FCAP_FLAG_HAS_ANCHORS) != 0u, "HAS_ANCHORS set");
  CHECK((vhdr.capture_flags & FCAP_FLAG_HAS_RDNA_BLOBS) != 0u, "HAS_RDNA_BLOBS set");
  CHECK((vhdr.capture_flags & FCAP_FLAG_HAS_TWINS) != 0u, "HAS_TWINS set");
  CHECK(stats.twins == 2u, "expected 2 twin records (handle 0 skipped), got %u", stats.twins);
  {
    FcapReader *tr = fcapReaderOpen(td, &err);
    CHECK(tr != NULL, "twin reader open: %s", err.what);
    if (tr) {
      fcapReaderWantTwins(tr, 1);
      uint32_t ntw = 0;
      for (;;) {
        uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
        if (fcapReaderNextRaw(tr, &rt, &pl, &pn, &eof, &err) != FCAP_OK || eof) { free(pl); break; }
        if (rt == FCAP_REC_TWIN) {
          FcapTwinRec tw;
          CHECK(fcapDecodeTwin(pl, pn, &tw, &err) == FCAP_OK, "decode twin: %s", err.what);
          if (tw.handle == 10u) {
            CHECK(tw.flags == (FCAP_TWIN_FLAG_WRITABLE | FCAP_TWIN_FLAG_OPAQUE | FCAP_TWIN_FLAG_IN_FRAME),
                  "twin 10 flags 0x%x", tw.flags);
            CHECK(tw.va == 0x200000000ull && tw.mode == 9u && tw.format == 28u && tw.parts_gpu == 2u &&
                  tw.parts_cpu == 1u && tw.meta_bytes[0] == 0x100ull, "twin 10 fields");
          } else {
            CHECK(tw.handle == 99u && tw.flags == (FCAP_TWIN_FLAG_SPARSE | FCAP_TWIN_FLAG_OPAQUE) &&
                  tw.sparse_first_tail == 3u, "twin 99 handle=%u flags 0x%x", tw.handle, tw.flags);
          }
          ntw++;
        }
        free(pl);
      }
      CHECK(ntw == 2u, "read back %u twin records", ntw);
      fcapReaderClose(tr);
    }
  }

  // Decode all records back and verify key invariants.
  FcapReader *r = fcapReaderOpen(td, &err);
  CHECK(r != NULL, "fcapReaderOpen failed: %s", err.what);
  if (r) {
    int saw_map_only_run = 0, saw_alias = 0, saw_d32_p1 = 0, saw_d32_p2 = 0, saw_lazy = 0;
    int saw_map_submit = 0, saw_conv = 0, saw_present2 = 0, saw_rdna = 0, saw_samp_high = 0;
    uint64_t fence_sig_ids[2] = {0, 0};
    int n_sig = 0;
    FcapAnchorRec ancs[8];
    size_t nancs = 0;

    for (;;) {
      uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
      st = fcapReaderNextRaw(r, &rt, &pl, &pn, &eof, &err);
      CHECK(st == FCAP_OK, "nextRaw: %s", err.what);
      if (st != FCAP_OK || eof) { free(pl); break; }
      if (rt == FCAP_REC_PAGE_RUN) {
        FcapPageRunRec pr;
        CHECK(fcapDecodePageRun(pl, pn, &pr, &err) == FCAP_OK, "decode page_run");
        if (pr.va_base == 0u) {
          saw_map_only_run = (pr.count == 1u && pr.entries[0].phys_id == 200u && pr.entries[0].is_zero == 0u);
          uint8_t rb[MEM_PAGE];
          CHECK(fcapReaderReadAux(r, "pages.bin", pr.entries[0].data_offset, MEM_PAGE, NULL, rb, &err) == FCAP_OK &&
                memcmp(rb, m->page200, MEM_PAGE) == 0, "map-only page 200 bytes match");
        } else if (pr.va_base == m->va0 && pr.count == 3u) {
          saw_alias = (pr.entries[0].phys_id == 100u && pr.entries[2].phys_id == 100u &&
                       pr.entries[0].data_offset == pr.entries[2].data_offset &&
                       pr.entries[1].is_zero == 1u && pr.entries[1].data_offset == 0u);
        }
        free(pr.entries);
      } else if (rt == FCAP_REC_TEXTURE) {
        FcapTextureRec tr;
        CHECK(fcapDecodeTexture(pl, pn, &tr, &err) == FCAP_OK, "decode tex");
        if (tr.handle == 15u && (tr.flags & FCAP_TEX_FLAG_LAZY)) saw_lazy = 1;
      } else if (rt == FCAP_REC_TEX_SUB) {
        FcapTexSubRec sr;
        CHECK(fcapDecodeTexSub(pl, pn, &sr, &err) == FCAP_OK, "decode tex_sub");
        if (sr.handle == 13u && sr.plane == 1u) saw_d32_p1 = 1;
        if (sr.handle == 13u && sr.plane == 2u) saw_d32_p2 = 1;
      } else if (rt == FCAP_REC_PIPELINE) {
        FcapPipelineRec pr;
        CHECK(fcapDecodePipeline(pl, pn, &pr, &err) == FCAP_OK, "decode pipe");
        if (pr.handle == 31u && pr.stage[2].rdna_bytes == sizeof(m->cs_rdna) &&
            strcmp(pr.stage[2].name, "mock_cs_kernel") == 0) saw_rdna = 1;
      } else if (rt == FCAP_REC_SAMPLER_ROW) {
        FcapSamplerRowRec sr;
        CHECK(fcapDecodeSamplerRow(pl, pn, &sr, &err) == FCAP_OK, "decode sampler");
        if (sr.row == XN_RAW_SAMPLER_ROWS + 5u) saw_samp_high = 1;
      } else if (rt == FCAP_REC_ITEM) {
        FcapItemRec it;
        CHECK(fcapDecodeItem(pl, pn, &it, &err) == FCAP_OK, "decode item");
        if (it.kind == FCAP_ITEM_SUBMIT && it.id.queue == FCAP_QUEUE_MAPS &&
            it.u.submit.nmaps == 1u && it.u.submit.nops == 1u) saw_map_submit = 1;
        if (it.kind == FCAP_ITEM_CONVERT && it.id.queue == FCAP_QUEUE_LANE) saw_conv = 1;
        if (it.kind == FCAP_ITEM_PRESENT_PLANES && it.u.present_planes.plane0 == 20u &&
            it.u.present_planes.plane1 == 21u &&
            it.u.present_planes.p2_flags == EXEC_PRESENT2_DO_NOT_WAIT) saw_present2 = 1;
        if (it.kind == FCAP_ITEM_SIGNAL && n_sig < 2) fence_sig_ids[n_sig++] = it.u.fence.fence_id;
        fcapItemFree(&it);
      } else if (rt == FCAP_REC_ANCHOR && nancs < 8u) {
        CHECK(fcapDecodeAnchor(pl, pn, &ancs[nancs], &err) == FCAP_OK, "decode anchor");
        nancs++;
      }
      free(pl);
    }
    fcapReaderClose(r);

    CHECK(saw_map_only_run, "map-only backing page 200 stored in va_base=0 run");
    CHECK(saw_alias, "aliased phys 100 deduplicated & zero page 101 elided");
    CHECK(saw_d32_p1 && saw_d32_p2, "D32S8 captured both plane 1 depth and plane 2 stencil");
    CHECK(saw_lazy, "lazy texture 15 flagged FCAP_TEX_FLAG_LAZY");
    CHECK(saw_map_submit, "map-only submission on MAPS lane 15 preserved");
    CHECK(saw_conv, "CONVERT item on LANE 16 preserved");
    CHECK(saw_present2, "PRESENT2 item preserved");
    CHECK(saw_rdna, "RDNA2 blob + shader name preserved");
    CHECK(saw_samp_high, "high sampler row >= XN_RAW_SAMPLER_ROWS preserved");
    CHECK(n_sig == 2 && fence_sig_ids[0] == 1u && fence_sig_ids[1] == 2u,
          "fences mapped to deterministic IDs 1,2 (zero host pointers), got %llu,%llu",
          (unsigned long long)fence_sig_ids[0], (unsigned long long)fence_sig_ids[1]);
    CHECK(nancs == 6u, "decoded 6 live anchors, got %zu", nancs);

    // Build a matching simulated replay FcapRun and verify fcapCheckAnchors passes.
    FcapRun sim;
    fcapRunInit(&sim);
    snprintf(sim.meta.fingerprint, sizeof(sim.meta.fingerprint), "test-mac");
    for (size_t i = 0; i < nancs; i++) {
      FcapOutRec o;
      memset(&o, 0, sizeof(o));
      o.op_id = ancs[i].op_id;
      fcapAnchorToOutKey(&ancs[i], &o.kind, o.resource, o.sub);
      o.status = FCAP_OUT_OK;
      o.bytes = ancs[i].bytes;
      if (ancs[i].resource_id == 777u) fcapHashBytes(kBufAnchorBytes, sizeof(kBufAnchorBytes), &o.sha256);
      else if (ancs[i].resource_id == 20u) fcapHashBytes(m->tex20_post, sizeof(m->tex20_post), &o.sha256);
      else if (ancs[i].resource_id == 21u) fcapHashBytes(m->tex_init, sizeof(m->tex_init), &o.sha256);
      else if (ancs[i].resource_id == 10u) fcapHashBytes(m->tex10_post, sizeof(m->tex10_post), &o.sha256);
      else if (ancs[i].resource_id == 13u && ancs[i].slot == 8) fcapHashBytes(m->d32_plane1, sizeof(m->d32_plane1), &o.sha256);
      else if (ancs[i].resource_id == 13u && ancs[i].slot == 9) fcapHashBytes(m->s8_plane2, sizeof(m->s8_plane2), &o.sha256);
      fcapRunAppend(&sim, &o, &err);
    }
    FcapCmpReport rep;
    CHECK(fcapCheckAnchors(ancs, nancs, &sim, NULL, &rep) == FCAP_CMP_PASS,
          "live anchors (incl. plane1 & stencil) matched simulated replay run (%s)", rep.detail);

    // Mutate 1 byte of the first anchor output (custom buffer anchor at sim.recs[0]) -> must fail closed.
    sim.recs[0].sha256.b[31] ^= 1u;
    CHECK(fcapCheckAnchors(ancs, nancs, &sim, NULL, &rep) == FCAP_CMP_ANCHOR_MISMATCH,
          "mutated anchor hash (sim.recs[0] custom buffer anchor) must fail live anchor check");
    fcapRunFree(&sim);
  }

  free(m);
  rmDirContents(td);
}

// Test 2: negative controls (all must fail closed with no leftover files)

static void testNegativeControls(void) {
  MockEnv *m = (MockEnv *)calloc(1u, sizeof(*m));
  CHECK(m != NULL, "oom");
  if (!m) return;

  // Neg 1: Missing retained pipeline -> FCAP_E_IO + zero leftover files.
  {
    char tmpl[] = "/tmp/xn_test_cap_neg1_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->fail_get_pipe = 31;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess == NULL && err.status == FCAP_E_IO, "neg1 missing pipe -> %s", fcapStatusName(err.status));
    CHECK(countDirEntries(td) == 0, "neg1 cleaned up temp files (left=%d)", countDirEntries(td));
    rmDirContents(td);
  }

  // Neg 2: Out-of-range handle -> FCAP_E_SYNTAX + zero leftover files.
  {
    char tmpl[] = "/tmp/xn_test_cap_neg2_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->inject_oob_handle = 1;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess == NULL && err.status == FCAP_E_SYNTAX, "neg2 oob handle -> %s", fcapStatusName(err.status));
    CHECK(countDirEntries(td) == 0, "neg2 cleaned up temp files");
    rmDirContents(td);
  }

  // Neg 3: Nested/cyclic texture view -> FCAP_E_SYNTAX + zero leftover files.
  {
    char tmpl[] = "/tmp/xn_test_cap_neg3_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->inject_nested_view = 1;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess == NULL && err.status == FCAP_E_SYNTAX, "neg3 nested view -> %s", fcapStatusName(err.status));
    CHECK(countDirEntries(td) == 0, "neg3 cleaned up temp files");
    rmDirContents(td);
  }

  // Neg 4: Legacy sampler_rows < XN_RAW_SAMPLER_ROWS (256 < 272) -> FCAP_E_ABI_MISMATCH.
  {
    char tmpl[] = "/tmp/xn_test_cap_neg4_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->sampler_rows = 256u;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess == NULL && err.status == FCAP_E_ABI_MISMATCH, "neg4 old sampler_rows -> %s", fcapStatusName(err.status));
    CHECK(countDirEntries(td) == 0, "neg4 cleaned up temp files");
    rmDirContents(td);
  }

  // Neg 5: page_bytes NULL mid-scan must restore quiesce(0) & clean up temp files.
  {
    char tmpl[] = "/tmp/xn_test_cap_neg5_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->fail_page_bytes_id = 200;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1, .quiesce_memory = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess == NULL && err.status == FCAP_E_IO, "neg5 null page_bytes -> %s", fcapStatusName(err.status));
    CHECK(m->quiesce_on_cnt == 1 && m->quiesce_off_cnt == 1 && m->quiesce_depth == 0,
          "neg5 restored quiesce on error (on=%d off=%d depth=%d)",
          m->quiesce_on_cnt, m->quiesce_off_cnt, m->quiesce_depth);
    CHECK(countDirEntries(td) == 0, "neg5 cleaned up temp files");
    rmDirContents(td);
  }

  // Neg 6: Present anchor readback failure in execCaptureFinish -> FCAP_E_IO + zero published files.
  {
    char tmpl[] = "/tmp/xn_test_cap_neg6_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->fail_anchor_read_h = 20;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "neg6 begin ok");
    if (sess) {
      m->post_phase = 1;
      FcapStatus st = execCaptureFinish(sess, 1, NULL, NULL, &err);
      CHECK(st == FCAP_E_IO, "neg6 anchor readback fail -> %s", fcapStatusName(st));
    }
    CHECK(countDirEntries(td) == 0, "neg6 left zero published files (left=%d)", countDirEntries(td));
    rmDirContents(td);
  }

  // Neg 7: Explicit execCaptureAbort leaves zero leftover files.
  {
    char tmpl[] = "/tmp/xn_test_cap_neg7_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "neg7 begin ok");
    execCaptureAbort(sess);
    CHECK(countDirEntries(td) == 0, "neg7 abort left zero files (left=%d)", countDirEntries(td));
    rmDirContents(td);
  }

  // Neg 8: Unknown PRESENT2 p2_flags -> FCAP_E_UNSUPPORTED.
  {
    char tmpl[] = "/tmp/xn_test_cap_neg8_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->inject_p2_flags = 0x80u;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess == NULL && err.status == FCAP_E_UNSUPPORTED,
          "neg8 unknown p2_flags -> %s", fcapStatusName(err.status));
    CHECK(countDirEntries(td) == 0, "neg8 left zero files");
    rmDirContents(td);
  }

  // Neg 9: Partial retained pipeline stage copy (pixel_bytes>0 && pixel_lib==NULL) -> FCAP_E_NOMEM.
  {
    char tmpl[] = "/tmp/xn_test_cap_neg9_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->partial_pipe_h = 30;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess == NULL && err.status == FCAP_E_NOMEM,
          "neg9 partial pipeline stage copy -> %s", fcapStatusName(err.status));
    CHECK(countDirEntries(td) == 0, "neg9 left zero files");
    rmDirContents(td);
  }

  // Neg 10: Finish(read_planned_anchors=0) with record_anchors=1 and 0 anchors written -> FCAP_E_SYNTAX.
  {
    char tmpl[] = "/tmp/xn_test_cap_neg10_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "neg10 begin ok");
    if (sess) {
      FcapStatus st = execCaptureFinish(sess, 0, NULL, NULL, &err);
      CHECK(st == FCAP_E_SYNTAX, "neg10 HAS_ANCHORS with 0 written -> %s", fcapStatusName(st));
    }
    CHECK(countDirEntries(td) == 0, "neg10 left zero files");
    rmDirContents(td);
  }

  // Feature 11: a multi-slice texture whose slice 0 fails readback still captures slice 1 and emits UNCHECKED for slice 0.
  {
    char tmpl[] = "/tmp/xn_test_cap_f11_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->multi_slice_fail0 = 1;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "f11 begin ok: %s", sess ? "ok" : err.what);
    if (sess) {
      m->post_phase = 1;
      ExecCaptureStats st_out;
      FcapStatus st = execCaptureFinish(sess, 1, &st_out, NULL, &err);
      CHECK(st == FCAP_OK, "f11 finish ok");
      CHECK(st_out.unchecked == 2u, "f11 recorded MSAA + slice0 readback fail (got %u)", st_out.unchecked);
      CHECK(st_out.unchecked_msaa == 1u, "f11 counted only MSAA in unchecked_msaa (got %u)", st_out.unchecked_msaa);
      // Verify slice 1 of tex 22 was still captured.
      FcapReader *rd = fcapReaderOpen(td, &err);
      int saw_22_s1 = 0;
      if (rd) {
        uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
        while (fcapReaderNextRaw(rd, &rt, &pl, &pn, &eof, &err) == FCAP_OK && !eof) {
          if (rt == FCAP_REC_TEX_SUB) {
            FcapTexSubRec sr;
            if (fcapDecodeTexSub(pl, pn, &sr, &err) == FCAP_OK && sr.handle == 22u && sr.slice == 1u) saw_22_s1 = 1;
          }
          free(pl); pl = NULL;
        }
        fcapReaderClose(rd);
      }
      CHECK(saw_22_s1, "f11 slice 1 of tex 22 was still captured after slice 0 failure");
    }
    rmDirContents(td);
  }

  // Feature 12: a present plane0 overwritten later in the frame emits UNCHECKED rather than a stale post-frame anchor.
  {
    char tmpl[] = "/tmp/xn_test_cap_f12_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->overwrite_present_after = 1;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "f12 begin ok");
    if (sess) {
      m->post_phase = 1;
      ExecCaptureStats st_out;
      FcapStatus st = execCaptureFinish(sess, 1, &st_out, NULL, &err);
      CHECK(st == FCAP_OK, "f12 finish ok");
      CHECK(st_out.unchecked == 2u, "f12 emitted UNCHECKED for overwritten present plane0 (got %u)", st_out.unchecked);
      CHECK(st_out.unchecked_msaa == 1u, "f12 counted only MSAA in unchecked_msaa (got %u)", st_out.unchecked_msaa);
      // plane1 (21) is still anchored, plane0 (20) was not anchored.
      CHECK(st_out.anchors == 1u, "f12 anchored only untouched plane1 (got %u)", st_out.anchors);
    }
    rmDirContents(td);
  }

  // Feature 13: prov->mapped_jobs expands mid-frame EXEC_OP_MAP conversions into
  // FCAP_ITEM_CONVERT on the originating SUBMIT queue (not FCAP_QUEUE_LANE) so FIFO order holds.
  {
    char tmpl[] = "/tmp/xn_test_cap_f13_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->enable_mapped_jobs = 1;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "f13 begin ok: %s", sess ? "ok" : err.what);
    if (sess) {
      m->post_phase = 1;
      ExecCaptureStats st_out;
      FcapStatus st = execCaptureFinish(sess, 1, &st_out, NULL, &err);
      CHECK(st == FCAP_OK, "f13 finish ok");
      // 8 base items + 1 expanded FCAP_ITEM_CONVERT right after map-only SUBMIT -> 9 items.
      CHECK(st_out.items == 9u, "f13 expanded mapped_jobs into 9 items (got %u)", st_out.items);
      FcapReader *rd = fcapReaderOpen(td, &err);
      CHECK(rd != NULL, "f13 open captured dir ok");
      if (rd) {
        uint32_t rt = 0;
        uint8_t *pay = NULL;
        size_t plen = 0;
        int eof = 0;
        uint32_t idx = 0;
        int saw_expanded_on_maps = 0;
        while (fcapReaderNextRaw(rd, &rt, &pay, &plen, &eof, &err) == FCAP_OK && !eof) {
          if (rt == FCAP_REC_ITEM) {
            FcapItemRec ir;
            if (fcapDecodeItem(pay, plen, &ir, &err) == FCAP_OK) {
              if (idx == 1u && ir.kind == FCAP_ITEM_CONVERT && ir.id.queue == FCAP_QUEUE_MAPS) {
                saw_expanded_on_maps = 1;
              }
              fcapItemFree(&ir);
            }
            idx++;
          }
          free(pay);
          if (rt == FCAP_REC_END) break;
        }
        fcapReaderClose(rd);
        CHECK(saw_expanded_on_maps, "f13 expanded .mapped CONVERT sits at item[1] on originating queue %u",
              (unsigned)FCAP_QUEUE_MAPS);
      }
    }
    rmDirContents(td);
  }

  // Feature 14: a cropped PRESENT anchor hashes the exact cropped src rect [2,3..10,9),
  // matching replay's hashTextureRect region and dimensions.
  {
    char tmpl[] = "/tmp/xn_test_cap_f14_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->cropped_present = 1;
    // Populate distinct pixel values across tex20_post so cropped vs full hash is unambiguous.
    for (size_t i = 0; i < sizeof(m->tex20_post); i++) m->tex20_post[i] = (uint8_t)((i * 37u + 11u) & 0xffu);
    uint8_t want_crop[8u * 6u * 4u];
    for (uint32_t y = 0; y < 6u; y++) {
      memcpy(want_crop + (size_t)y * 8u * 4u,
             m->tex20_post + ((size_t)(3u + y) * 16u + 2u) * 4u,
             8u * 4u);
    }
    FcapHash want_sha;
    fcapHashBytes(want_crop, sizeof(want_crop), &want_sha);

    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 1u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "f14 begin ok: %s", sess ? "ok" : err.what);
    if (sess) {
      m->post_phase = 1;
      ExecCaptureStats st_out;
      FcapStatus st = execCaptureFinish(sess, 1, &st_out, NULL, &err);
      CHECK(st == FCAP_OK, "f14 finish ok");
      FcapReader *rd = fcapReaderOpen(td, &err);
      CHECK(rd != NULL, "f14 open ok");
      if (rd) {
        uint32_t rt = 0;
        uint8_t *pay = NULL;
        size_t plen = 0;
        int eof = 0;
        int matched = 0;
        while (fcapReaderNextRaw(rd, &rt, &pay, &plen, &eof, &err) == FCAP_OK && !eof) {
          if (rt == FCAP_REC_ANCHOR) {
            FcapAnchorRec ar;
            if (fcapDecodeAnchor(pay, plen, &ar, &err) == FCAP_OK &&
                ar.kind == FCAP_ANCHOR_PRESENT) {
              CHECK(ar.width == 8u && ar.height == 6u && ar.bytes == sizeof(want_crop),
                    "f14 cropped PRESENT anchor dims=%ux%u bytes=%llu (want 8x6, 192)",
                    ar.width, ar.height, (unsigned long long)ar.bytes);
              CHECK(memcmp(ar.sha256.b, want_sha.b, 32) == 0,
                    "f14 cropped PRESENT anchor sha256 matches exact [2,3..10,9) sub-rect");
              matched = 1;
            }
          }
          free(pay);
          if (rt == FCAP_REC_END) break;
        }
        fcapReaderClose(rd);
        CHECK(matched, "f14 saw cropped PRESENT anchor");
      }
    }
    rmDirContents(td);
  }

  free(m);
}

// Suite 3: Live Exec* + execGate + execQueued + execCaptureLiveBegin (CPU-only mock ExecDev)

struct Mem {
  uint8_t page0[MEM_PAGE];
  uint8_t page_map_only[MEM_PAGE];
  uint64_t va0;
  _Atomic int quiesce_on;
  _Atomic int quiesce_off;
};

static Mem g_live_mem;

MemErr memGpuMap(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t before) {
  (void)m; (void)va; (void)pages; (void)n; (void)before;
  return MEM_OK;
}
uint64_t memGpuAddr(Mem *m, uint64_t va, uint64_t bytes) { (void)m; (void)bytes; return va; }
uint32_t memGpuPageAt(Mem *m, uint64_t va) {
  if (!m) return MEM_NONE;
  if (va == m->va0) return 300u;
  return MEM_NONE;
}
const void *memPageBytes(Mem *m, uint32_t page) {
  if (!m) return NULL;
  if (page == 300u) return m->page0;
  if (page == 301u) return m->page_map_only;
  return NULL;
}
const void *memPagePin(Mem *m, uint32_t page) { return memPageBytes(m, page); }
#include "../../tests/unit/mem_pin_mock.h"
void memPageUnpin(Mem *m, uint32_t page) { (void)m; (void)page; }
int memZeroClean(Mem *m) { (void)m; return 1; }
const char *memText(MemErr e) { (void)e; return "ok"; }
MemErr memGpuSubmit(Mem *m, void *queue, uint64_t ticket, int *barrier) {
  (void)m; (void)queue; (void)ticket;
  if (barrier) *barrier = 0;
  return MEM_OK;
}
MemErr memGpuSubmitEx(Mem *m, void *queue, uint64_t ticket, int *barrier, const MemSubmitHw0 *hw0) { (void)hw0; return memGpuSubmit(m, queue, ticket, barrier); }
void memGpuWaitEdits(Mem *m, void *queue, uint64_t ticket) { (void)m; (void)queue; (void)ticket; }
void memGpuEnded(Mem *m, uint64_t ticket, int failed) { (void)m; (void)ticket; (void)failed; }
void memCaptureQuiesce(Mem *m, int on) {
  if (!m) return;
  if (on) atomic_fetch_add(&m->quiesce_on, 1);
  else atomic_fetch_add(&m->quiesce_off, 1);
}

typedef struct {
  Exec *e;
  uint64_t cur_ticket;
  ExecHandle pipe_h;
  ExecHandle gfx_pipe_h;
  ExecHandle tex_h;
  ExecHandle tex_h2;
  ExecHandle msaa_h;
  ExecHandle extra_h;
  ExecHandle release_in_ops;
  ExecHandle materialize_in_ops;
  uint8_t tex_pre[8 * 8 * 4];
  uint8_t tex_post[8 * 8 * 4];
  _Atomic int ops_ran;
  _Atomic int conv_ran;
  _Atomic int read_extra_calls;
  int fail_pipe_lookup;
  int read_any_8x8;
  GpuConvertJob *mapped_jobs;
  uint32_t mapped_total;
  uint32_t mapped_cursor;
} LiveMockDev;

static LiveMockDev g_ldev;

uint32_t execCaptureRows(Exec *e, ExecRowSnapshot *out, uint32_t max) {
  (void)e;
  if (!out || max < 1u) return 0u;
  uint32_t n = 0u;
  out[n++] = (ExecRowSnapshot){.row = 3u, .generation = 1u, .read = g_ldev.tex_h, .write = g_ldev.tex_h, .word1 = 0x11u, .word3 = 0x22u};
  if (g_ldev.msaa_h && n < max) {
    out[n++] = (ExecRowSnapshot){.row = 4u, .generation = 1u, .read = g_ldev.msaa_h, .write = 0u, .word1 = 0x33u, .word3 = 0x44u};
  }
  return n;
}
uint32_t execCaptureSamplers(Exec *e, ExecSamplerSnapshot *out, uint32_t max) {
  (void)e;
  if (!out || max < 1u) return 0u;
  out[0] = (ExecSamplerSnapshot){.row = XN_RAW_SAMPLER_ROWS + 5u, .w = {1u, 2u, 3u, 4u}};
  return 1u;
}
int execCapturePipeline(Exec *e, ExecHandle pipe, ExecPipelineSnapshot *out) {
  (void)e;
  if (g_ldev.fail_pipe_lookup || !out) return 0;
  if (pipe != g_ldev.pipe_h && (g_ldev.gfx_pipe_h == 0u || pipe != g_ldev.gfx_pipe_h)) return 0;
  memset(out, 0, sizeof(*out));
  static const uint8_t fake_lib[] = "MTLB_LIVE_CAPTURE_TEST";
  uint8_t *cp = (uint8_t *)malloc(sizeof(fake_lib));
  if (!cp) return 0;
  memcpy(cp, fake_lib, sizeof(fake_lib));
  if (pipe == g_ldev.gfx_pipe_h) {
    out->desc.geometry_lib = cp;
    out->desc.geometry_bytes = sizeof(fake_lib);
    out->desc.targets = 1u;
    out->desc.format[0] = 70u;
    out->desc.samples = 1u;
    out->key32 = 0x55667788u;
  } else {
    out->desc.compute_lib = cp;
    out->desc.compute_bytes = sizeof(fake_lib);
    out->desc.simd = 32u;
    out->desc.group[0] = 64u; out->desc.group[1] = 1u; out->desc.group[2] = 1u;
    out->key32 = 0x11223344u;
  }
  return 1;
}
void execCapturePipelineFree(ExecPipelineSnapshot *snap) {
  if (!snap) return;
  free((void *)(uintptr_t)snap->desc.geometry_lib);
  free((void *)(uintptr_t)snap->desc.pixel_lib);
  free((void *)(uintptr_t)snap->desc.compute_lib);
  memset(snap, 0, sizeof(*snap));
}

static _Atomic uint32_t g_reset_scalers_calls = 0u;
void execResetScalers(void) {
  atomic_fetch_add_explicit(&g_reset_scalers_calls, 1u, memory_order_acq_rel);
}

static void ldBegin(void *self, uint32_t hw, uint64_t ticket, int barrier, const uint64_t wait_ev[EXEC_HW_QUEUES]) {
  LiveMockDev *d = (LiveMockDev *)self;
  (void)hw; (void)barrier; (void)wait_ev;
  d->cur_ticket = ticket;
}
static int ldJobs(void *self, const ExecConvert *jobs, uint32_t n) {
  LiveMockDev *d = (LiveMockDev *)self;
  (void)jobs;
  atomic_fetch_add(&d->conv_ran, (int)n);
  return 1;
}
static void ldOps(void *self, const ExecStream *s, const ExecEncoder *plan, uint32_t enc,
                  uint32_t from, uint32_t to, uint32_t q, uint64_t sub) {
  LiveMockDev *d = (LiveMockDev *)self;
  (void)s; (void)plan; (void)enc; (void)from; (void)to; (void)q; (void)sub;
  atomic_fetch_add(&d->ops_ran, 1);
  if (d->materialize_in_ops) {
    ExecObject *mo = execObject(d->materialize_in_ops);
    if (mo) __atomic_store_n(&mo->lazy, 0u, __ATOMIC_RELEASE);
  }
  if (d->release_in_ops) {
    ExecObject *ro = execObject(d->release_in_ops);
    if (ro) atomic_store_explicit(&ro->alive, 0u, memory_order_release);
  }
}
static int ldPresent(void *self, ExecHandle image, const int32_t src[4], uint32_t iv, uint64_t tok, uint32_t slot) {
  (void)self; (void)image; (void)src; (void)iv; (void)tok; (void)slot;
  return 1;
}
static void ldCommit(void *self) {
  LiveMockDev *d = (LiveMockDev *)self;
  execTicketEnded(d->e, d->cur_ticket, 0, NULL, 0u, 0u);
}
static void ldPost(void *self) {
  LiveMockDev *d = (LiveMockDev *)self;
  execFinish(d->e);
}
static void ldShow(void *self, uint32_t slot) { (void)self; (void)slot; }
static void ldDrop(void *self, ExecObject *o) { (void)self; (void)o; }
static void ldRow(void *self, uint32_t row) { (void)self; (void)row; }
static int ldRead(void *self, ExecHandle h, uint32_t lv, uint32_t sl, const uint32_t reg[6], size_t bytes) {
  LiveMockDev *d = (LiveMockDev *)self;
  (void)lv; (void)sl; (void)reg;
  if (d->extra_h && h == d->extra_h) atomic_fetch_add(&d->read_extra_calls, 1);
  if ((d->read_any_8x8 || h == d->tex_h || (d->tex_h2 && h == d->tex_h2) ||
       (d->release_in_ops && h == d->release_in_ops) ||
       (d->materialize_in_ops && h == d->materialize_in_ops)) &&
      bytes == sizeof(d->tex_pre)) return 1;
  return 0;
}
static int ldReadPlane(void *self, ExecHandle h, uint32_t lv, uint32_t sl, uint32_t pl,
                       const uint32_t reg[6], size_t bytes) {
  (void)pl;
  return ldRead(self, h, lv, sl, reg, bytes);
}
static void ldReadOut(void *self, void *out, size_t bytes) {
  LiveMockDev *d = (LiveMockDev *)self;
  int ran = atomic_load(&d->ops_ran) > 0;
  memcpy(out, ran ? d->tex_post : d->tex_pre, bytes);
}
static void ldFaults(void *self) { (void)self; }
static void ldDestroy(void *self) { (void)self; }

static uint32_t ldMappedProgrammed(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n,
                                   GpuConvertJob *out, uint32_t max) {
  LiveMockDev *d = (LiveMockDev *)ctx;
  (void)pages; (void)n;
  if (!d || !d->mapped_jobs || d->mapped_cursor >= d->mapped_total) return 0u;
  uint32_t rem = d->mapped_total - d->mapped_cursor;
  uint32_t take = (rem < max) ? rem : max;
  for (uint32_t i = 0; i < take; i++) {
    out[i] = d->mapped_jobs[d->mapped_cursor + i];
    if (out[i].va == 0u) out[i].va = va;
  }
  d->mapped_cursor += take;
  // Mirror texMapped() contract: return total remaining before delivery so exec.c loops when rem > max.
  return rem;
}

static uint32_t ldMappedUncaptured(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n,
                                   GpuConvertJob *out, uint32_t max) {
  (void)ctx; (void)pages; (void)n;
  if (max < 1u) return 0u;
  memset(&out[0], 0, sizeof(out[0]));
  out[0].kernel = 2u; out[0].texture = g_ldev.tex_h; out[0].va = va; out[0].bytes = 256u;
  return 1u;
}

static int runLiveCaptureScenario(int fail_pipe_neg, int inject_uncaptured_mapped, FcapStatus *out_begin_st) {
  memset(&g_live_mem, 0, sizeof(g_live_mem));
  memset(&g_ldev, 0, sizeof(g_ldev));
  g_live_mem.va0 = MEM_LO + 0x200000ull;
  for (size_t i = 0; i < MEM_PAGE; i++) {
    g_live_mem.page0[i] = (uint8_t)((i * 19u + 5u) & 0xffu);
    g_live_mem.page_map_only[i] = (uint8_t)((i * 23u + 9u) & 0xffu);
  }
  for (size_t i = 0; i < sizeof(g_ldev.tex_pre); i++) {
    g_ldev.tex_pre[i] = (uint8_t)(0x10u + (i & 0x3fu));
    g_ldev.tex_post[i] = (uint8_t)(0xc0u ^ (uint8_t)i);
  }
  g_ldev.fail_pipe_lookup = fail_pipe_neg;

  ExecDev dev;
  memset(&dev, 0, sizeof(dev));
  dev.self = &g_ldev;
  dev.hw_queues = 1u;
  dev.begin = ldBegin;
  dev.jobs = ldJobs;
  dev.ops = ldOps;
  dev.present = ldPresent;
  dev.commit = ldCommit;
  dev.post = ldPost;
  dev.show = ldShow;
  dev.drop = ldDrop;
  dev.row = ldRow;
  dev.read = ldRead;
  dev.read_plane = ldReadPlane;
  dev.read_out = ldReadOut;
  dev.faults = ldFaults;
  dev.destroy = ldDestroy;

  ExecConfig ec;
  memset(&ec, 0, sizeof(ec));
  ec.queues = 3u;
  ec.view_rows = 256u;
  ec.sampler_rows = XN_RAW_SAMPLER_ROWS + 32u;
  if (inject_uncaptured_mapped) ec.mapped = ldMappedUncaptured;
  ExecErr ee = EXEC_OK;
  Exec *e = execMake(&dev, &g_live_mem, &ec, &ee);
  if (!e) return 0;
  g_ldev.e = e;
  execSetQueueType(e, 0u, EXEC_QUEUE_DIRECT);
  execSetQueueType(e, 1u, EXEC_QUEUE_COMPUTE);
  execSetQueueType(e, 2u, EXEC_QUEUE_COPY);

  ExecObject po;
  memset(&po, 0, sizeof(po));
  po.kind = EXEC_PIPE_COMPUTE;
  po.group[0] = 64u; po.group[1] = 1u; po.group[2] = 1u;
  po.key32 = 0x11223344u;
  g_ldev.pipe_h = execAdd(e, &po);

  ExecObject to;
  memset(&to, 0, sizeof(to));
  to.kind = EXEC_TEXTURE;
  to.format = 70u; to.type = 2u; to.width = 8u; to.height = 8u; to.depth = 1u;
  to.levels = 1u; to.slices = 1u; to.samples = 1u; to.usage = 3u;
  g_ldev.tex_h = execAdd(e, &to);

  // Shut gate before frame items arrive.
  execGate(e, 1);

  uint32_t map_pg = 301u;
  ExecMap em = {.va = g_live_mem.va0 + MEM_PAGE, .first_page = 0u, .pages = 1u};
  ExecOp mop = {EXEC_OP_MAP, 0u};
  ExecStream map_s = {.version = EXEC_VERSION, .nops = 1u, .ops = &mop,
                      .nmaps = 1u, .maps = &em, .npage_list = 1u, .page_list = &map_pg};
  execSubmit(e, 15u, &map_s); // MAPS lane

  ExecOp dop = {EXEC_OP_DISPATCH, 0u};
  ExecBind dbind;
  memset(&dbind, 0, sizeof(dbind));
  ExecDispatch disp = {.pipeline = g_ldev.pipe_h, .bind = 0u, .count = {1u, 1u, 1u}};
  ExecStream disp_s = {.version = EXEC_VERSION, .nops = 1u, .ops = &dop,
                       .ndispatches = 1u, .dispatches = &disp,
                       .nbinds = 1u, .binds = &dbind};
  execSubmit(e, 1u, &disp_s);

  uint64_t fcell = 41ull;
  ExecFence *f = execFence(e, &fcell);
  execSignal(e, 1u, f, 42ull);
  execWait(e, 0u, f, 42ull);

  GpuConvertJob cj = {.kernel = 2u, .texture = g_ldev.tex_h, .level = 0u, .slice = 0u,
                      .to_title = 0u, .va = g_live_mem.va0, .bytes = 256u};
  execConvert(e, &cj, 1u);

  int32_t psrc[4] = {0, 0, 8, 8};
  execPresent(e, 0u, g_ldev.tex_h, psrc, 16667u, 777ull);

  char tmpl[] = "/tmp/xn_test_live_cap_XXXXXX";
  char *td = mkdtemp(tmpl);
  ExecCaptureConfig cfg = {
    .dir = td, .frame_number = 777u,
    .build_fingerprint = "live-exec-test", .machine_fingerprint = "cpu-mock",
    .max_attachment_anchors = 2u, .record_anchors = 1, .quiesce_memory = 1,
    .va_lo = g_live_mem.va0, .va_hi = g_live_mem.va0 + 2u * MEM_PAGE,
  };
  FcapErr err;
  ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
  if (out_begin_st) *out_begin_st = sess ? FCAP_OK : err.status;

  if (fail_pipe_neg) {
    int ok = (sess == NULL && err.status == FCAP_E_IO && countDirEntries(td) == 0);
    execGate(e, 0);
    execWaitIdleNoFault(e, 5000000000ull);
    execDestroy(e);
    rmDirContents(td);
    return ok;
  }

  CHECK(sess != NULL, "live execCaptureLiveBegin succeeded (%s)", sess ? "ok" : err.what);
  CHECK(atomic_load(&g_ldev.ops_ran) == 0, "live gated work did NOT execute before captureBegin");
  CHECK(atomic_load(&g_live_mem.quiesce_on) == 1 && atomic_load(&g_live_mem.quiesce_off) == 1,
        "live quiesce balanced (on=%d off=%d)",
        atomic_load(&g_live_mem.quiesce_on), atomic_load(&g_live_mem.quiesce_off));

  // Open gate, drain live execution, then finish capture (reads post-frame live anchor).
  execGate(e, 0);
  CHECK(execWaitIdleNoFault(e, 5000000000ull), "live execWaitIdleNoFault succeeded");
  if (inject_uncaptured_mapped) {
    // Conversions from a live map_run (.mapped) on Phase-1 queued SUBMITs
    // are tapped and spliced right after the triggering EXEC_OP_MAP on q15.
    ExecCaptureStats mstats;
    FcapEndRec mend;
    FcapStatus fst = execCaptureFinish(sess, 1, &mstats, &mend, &err);
    if (out_begin_st) *out_begin_st = fst;
    int ok = (fst == FCAP_OK && mstats.items == 7u &&
              atomic_load(&g_ldev.conv_ran) == 2 &&
              fcapVerifyDir(td, NULL, NULL, &err) == FCAP_OK);
    if (ok) {
      FcapReader *rd = fcapReaderOpen(td, &err);
      if (!rd) ok = 0;
      else {
        uint32_t rt = 0, got_items = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
        while (fcapReaderNextRaw(rd, &rt, &pl, &pn, &eof, &err) == FCAP_OK && !eof) {
          if (rt == FCAP_REC_ITEM) {
            FcapItemRec it;
            if (fcapDecodeItem(pl, pn, &it, &err) == FCAP_OK) {
              got_items++;
              if (got_items == 1u && !(it.kind == FCAP_ITEM_SUBMIT && it.id.queue == FCAP_QUEUE_MAPS)) ok = 0;
              if (got_items == 2u && !(it.kind == FCAP_ITEM_CONVERT && it.id.queue == FCAP_QUEUE_MAPS &&
                                       it.id.list_ord == 1u && it.u.convert.njobs == 1u &&
                                       it.u.convert.jobs[0].texture == g_ldev.tex_h)) ok = 0;
              if (got_items == 6u && !(it.kind == FCAP_ITEM_CONVERT && it.id.queue == FCAP_QUEUE_LANE)) ok = 0;
              if (got_items == 7u && !(it.kind == FCAP_ITEM_PRESENT && it.u.present.image_handle == g_ldev.tex_h)) ok = 0;
              fcapItemFree(&it);
            }
          }
          free(pl); pl = NULL;
        }
        if (got_items != 7u) ok = 0;
        fcapReaderClose(rd);
      }
    }
    execDestroy(e);
    rmDirContents(td);
    return ok;
  }
  CHECK(atomic_load(&g_ldev.ops_ran) > 0 && atomic_load(&g_ldev.conv_ran) == 1,
        "live gated items executed after gate open (ops=%d conv=%d)",
        atomic_load(&g_ldev.ops_ran), atomic_load(&g_ldev.conv_ran));

  ExecCaptureStats stats;
  FcapEndRec end;
  FcapStatus fst = execCaptureFinish(sess, 1, &stats, &end, &err);
  CHECK(fst == FCAP_OK, "live execCaptureFinish ok (%s)", fst == FCAP_OK ? "ok" : err.what);
  CHECK(stats.items == 6u, "live captured all 6 queued items (got %u)", stats.items);
  CHECK(stats.mapped_pages == 1u && stats.map_only_pages == 1u,
        "live captured mapped=1 + map_only=1 pages (got %llu/%llu)",
        (unsigned long long)stats.mapped_pages, (unsigned long long)stats.map_only_pages);
  CHECK(stats.anchors == 1u, "live recorded 1 present anchor (got %u)", stats.anchors);
  CHECK(fcapVerifyDir(td, NULL, NULL, &err) == FCAP_OK, "live fcapVerifyDir passed");

  // Verify live present anchor matches post-frame pixels (not pre-frame pixels).
  FcapReader *rd = fcapReaderOpen(td, &err);
  CHECK(rd != NULL, "live fcapReaderOpen ok");
  if (rd) {
    uint32_t rtype = 0;
    size_t plen = 0;
    int eof = 0;
    uint8_t *pay = NULL;
    FcapAnchorRec anc;
    int got_anc = 0;
    uint32_t got_items = 0;
    while (fcapReaderNextRaw(rd, &rtype, &pay, &plen, &eof, &err) == FCAP_OK && !eof) {
      if (rtype == FCAP_REC_ITEM) {
        FcapItemRec it;
        if (fcapDecodeItem(pay, plen, &it, &err) == FCAP_OK) {
          got_items++;
          if (got_items == 1u) CHECK(it.kind == FCAP_ITEM_SUBMIT && it.id.queue == FCAP_QUEUE_MAPS && it.u.submit.nmaps == 1u, "live item 1 map-only SUBMIT on q15");
          if (got_items == 2u) CHECK(it.kind == FCAP_ITEM_SUBMIT && it.id.queue == 1u, "live item 2 SUBMIT on q1");
          if (got_items == 3u) CHECK(it.kind == FCAP_ITEM_SIGNAL && it.u.fence.fence_id == 1u && it.u.fence.initial_cell == 41u, "live item 3 SIGNAL");
          if (got_items == 4u) CHECK(it.kind == FCAP_ITEM_WAIT && it.u.fence.fence_id == 1u, "live item 4 WAIT");
          if (got_items == 5u) CHECK(it.kind == FCAP_ITEM_CONVERT && it.id.queue == FCAP_QUEUE_LANE, "live item 5 CONVERT on lane 16");
          if (got_items == 6u) CHECK(it.kind == FCAP_ITEM_PRESENT && it.u.present.image_handle == g_ldev.tex_h, "live item 6 PRESENT");
          fcapItemFree(&it);
        }
      } else if (rtype == FCAP_REC_ANCHOR) {
        if (fcapDecodeAnchor(pay, plen, &anc, &err) == FCAP_OK) got_anc = 1;
      }
      free(pay);
      pay = NULL;
    }
    CHECK(got_items == 6u && got_anc == 1, "live decoded 6 items + 1 anchor");
    if (got_anc) {
      FcapHash post_h, pre_h;
      fcapHashBytes(g_ldev.tex_post, sizeof(g_ldev.tex_post), &post_h);
      fcapHashBytes(g_ldev.tex_pre, sizeof(g_ldev.tex_pre), &pre_h);
      CHECK(memcmp(anc.sha256.b, post_h.b, 32u) == 0 && memcmp(anc.sha256.b, pre_h.b, 32u) != 0,
            "live anchor matches post-execution pixels and differs from pre-frame pixels");
    }
    fcapReaderClose(rd);
  }

  execDestroy(e);
  rmDirContents(td);
  return 1;
}

static void testLiveExecCaptureRoundTrip(void) {
  FcapStatus st = FCAP_OK;
  runLiveCaptureScenario(0, 0, &st);
  CHECK(st == FCAP_OK, "live capture positive status OK");
  int neg_ok = runLiveCaptureScenario(1, 0, &st);
  CHECK(neg_ok && st == FCAP_E_IO, "live capture missing pipeline fails closed (%s)", fcapStatusName(st));
  int map_ok = runLiveCaptureScenario(0, 1, &st);
  CHECK(map_ok && st == FCAP_OK,
        "live capture taps and splices map_run (.mapped) conversion on q15 (%s)", fcapStatusName(st));
}

// Helper: init a fresh live mock Exec + Mem with optional programmed .mapped callback.
static Exec *makeLiveTapExec(int with_mapped, int with_msaa_dummy) {
  memset(&g_live_mem, 0, sizeof(g_live_mem));
  memset(&g_ldev, 0, sizeof(g_ldev));
  g_live_mem.va0 = MEM_LO + 0x200000ull;
  for (size_t i = 0; i < MEM_PAGE; i++) {
    g_live_mem.page0[i] = (uint8_t)((i * 17u + 3u) & 0xffu);
    g_live_mem.page_map_only[i] = (uint8_t)((i * 29u + 7u) & 0xffu);
  }
  for (size_t i = 0; i < sizeof(g_ldev.tex_pre); i++) {
    g_ldev.tex_pre[i] = (uint8_t)(0x10u + (i & 0x3fu));
    g_ldev.tex_post[i] = (uint8_t)(0xd0u ^ (uint8_t)i);
  }
  ExecDev dev;
  memset(&dev, 0, sizeof(dev));
  dev.self = &g_ldev; dev.hw_queues = 1u;
  dev.begin = ldBegin; dev.jobs = ldJobs; dev.ops = ldOps; dev.present = ldPresent;
  dev.commit = ldCommit; dev.post = ldPost; dev.show = ldShow; dev.drop = ldDrop;
  dev.row = ldRow; dev.read = ldRead; dev.read_plane = ldReadPlane; dev.read_out = ldReadOut;
  dev.faults = ldFaults; dev.destroy = ldDestroy;

  ExecConfig ec;
  memset(&ec, 0, sizeof(ec));
  ec.queues = 2u; ec.view_rows = 256u; ec.sampler_rows = XN_RAW_SAMPLER_ROWS + 32u;
  if (with_mapped) { ec.mapped = ldMappedProgrammed; ec.ctx = &g_ldev; }
  ExecErr ee = EXEC_OK;
  Exec *e = execMake(&dev, &g_live_mem, &ec, &ee);
  if (!e) return NULL;
  g_ldev.e = e;
  execSetQueueType(e, 0u, EXEC_QUEUE_DIRECT);
  execSetQueueType(e, 1u, EXEC_QUEUE_COMPUTE);

  ExecObject po; memset(&po, 0, sizeof(po));
  po.kind = EXEC_PIPE_COMPUTE; po.group[0] = 64u; po.group[1] = 1u; po.group[2] = 1u; po.key32 = 0x11223344u;
  g_ldev.pipe_h = execAdd(e, &po);

  ExecObject gpo; memset(&gpo, 0, sizeof(gpo));
  gpo.kind = EXEC_PIPE_GRAPHICS; gpo.key32 = 0x55667788u;
  gpo.targets = 2u; gpo.color[0] = 70u; gpo.color[1] = 70u; gpo.samples = 1u;
  g_ldev.gfx_pipe_h = execAdd(e, &gpo);

  ExecObject to; memset(&to, 0, sizeof(to));
  to.kind = EXEC_TEXTURE; to.format = 70u; to.type = 2u; to.width = 8u; to.height = 8u;
  to.depth = 1u; to.levels = 1u; to.slices = 1u; to.samples = 1u; to.usage = 5u;
  g_ldev.tex_h = execAdd(e, &to);
  g_ldev.tex_h2 = execAdd(e, &to);

  if (with_msaa_dummy) {
    ExecObject mo; memset(&mo, 0, sizeof(mo));
    mo.kind = EXEC_TEXTURE; mo.format = 70u; mo.type = 4u; mo.width = 1u; mo.height = 1u;
    mo.depth = 1u; mo.levels = 1u; mo.slices = 1u; mo.samples = 4u; mo.usage = 5u;
    g_ldev.msaa_h = execAdd(e, &mo);
  }
  return e;
}

static void testLiveMapConvertTap(void) {
  // 1. Multi-batch (>256 jobs coalesced into one CONVERT) + split SUBMIT shifting post-MAP PASS
  //    attachment anchor op_id accurately to q0:s1:l2:o0.
  {
    Exec *e = makeLiveTapExec(1, 0);
    CHECK(e != NULL, "tap1: execMake ok");
    GpuConvertJob jobs[300];
    memset(jobs, 0, sizeof(jobs));
    for (uint32_t i = 0; i < 300u; i++) {
      jobs[i].kernel = 2u; jobs[i].texture = g_ldev.tex_h;
      jobs[i].bytes = 256u; jobs[i].param[5] = 1u; jobs[i].param[7] = 8u | (8u << 16);
    }
    g_ldev.mapped_jobs = jobs; g_ldev.mapped_total = 300u; g_ldev.mapped_cursor = 0u;

    execGate(e, 1);
    uint32_t map_pg = 301u;
    ExecMap em = {.va = g_live_mem.va0 + MEM_PAGE, .first_page = 0u, .pages = 1u};
    ExecRaster rast; memset(&rast, 0, sizeof(rast));
    rast.viewport[2] = 8.f; rast.viewport[3] = 8.f; rast.viewport[5] = 1.f;
    rast.scissor[2] = 8; rast.scissor[3] = 8;
    rast.shading_rate[0] = 1u; rast.shading_rate[1] = 1u; rast.topology = 4u;
    ExecBind dbind; memset(&dbind, 0, sizeof(dbind));
    ExecDraw dr; memset(&dr, 0, sizeof(dr));
    dr.pipeline = g_ldev.gfx_pipe_h; dr.count[0] = 3u; dr.instances = 1u;
    ExecPass ps; memset(&ps, 0, sizeof(ps));
    ps.color[0].texture = g_ldev.tex_h2;
    ps.color[0].load = EXEC_CLEAR;
    ps.color[1].texture = g_ldev.tex_h;
    ps.color[1].load = EXEC_CLEAR;
    ps.color[1].discard_after = 1u;
    ps.width = 8u; ps.height = 8u; ps.layers = 1u; ps.draws = 1u;
    ExecOp ops[2] = {{EXEC_OP_MAP, 0u}, {EXEC_OP_PASS, 0u}};
    ExecStream s = {.version = EXEC_VERSION, .nops = 2u, .ops = ops,
                    .nmaps = 1u, .maps = &em, .npage_list = 1u, .page_list = &map_pg,
                    .npasses = 1u, .passes = &ps, .ndraws = 1u, .draws = &dr,
                    .nrasters = 1u, .rasters = &rast, .nbinds = 1u, .binds = &dbind};
    execSubmit(e, 0u, &s);

    char tmpl[] = "/tmp/xn_test_tap1_XXXXXX";
    char *td = mkdtemp(tmpl);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 801u, .max_attachment_anchors = 4u,
                             .record_anchors = 1, .va_lo = g_live_mem.va0, .va_hi = g_live_mem.va0 + 2u * MEM_PAGE};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
    CHECK(sess != NULL, "tap1: begin ok (%s)", sess ? "ok" : err.what);
    execGate(e, 0);
    CHECK(execWaitIdleNoFault(e, 5000000000ull), "tap1: drain ok");
    ExecCaptureStats st_out;
    FcapStatus fst = execCaptureFinish(sess, 1, &st_out, NULL, &err);
    CHECK(fst == FCAP_OK, "tap1: finish ok (%s)", fst == FCAP_OK ? "ok" : err.what);
    CHECK(st_out.items == 3u && st_out.anchors == 1u,
          "tap1: split into 3 items (MAP + 300-job CONVERT + PASS) + 1 anchor (got %u/%u)",
          st_out.items, st_out.anchors);
    CHECK(fcapVerifyDir(td, NULL, NULL, &err) == FCAP_OK, "tap1: fcapVerifyDir ok");

    FcapReader *rd = fcapReaderOpen(td, &err);
    CHECK(rd != NULL, "tap1: reader open ok");
    if (rd) {
      uint32_t rt = 0, ii = 0, got_anc = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
      FcapAnchorRec anc; memset(&anc, 0, sizeof(anc));
      while (fcapReaderNextRaw(rd, &rt, &pl, &pn, &eof, &err) == FCAP_OK && !eof) {
        if (rt == FCAP_REC_ITEM) {
          FcapItemRec it;
          if (fcapDecodeItem(pl, pn, &it, &err) == FCAP_OK) {
            ii++;
            if (ii == 1u) CHECK(it.kind == FCAP_ITEM_SUBMIT && it.id.queue == 0u && it.id.submission == 1u && it.id.list_ord == 0u && it.u.submit.nops == 1u, "tap1: item 1 MAP q0:s1:l0");
            if (ii == 2u) CHECK(it.kind == FCAP_ITEM_CONVERT && it.id.queue == 0u && it.id.submission == 1u && it.id.list_ord == 1u && it.u.convert.njobs == 300u, "tap1: item 2 coalesced 300-job CONVERT q0:s1:l1");
            if (ii == 3u) CHECK(it.kind == FCAP_ITEM_SUBMIT && it.id.queue == 0u && it.id.submission == 1u && it.id.list_ord == 2u && it.u.submit.nops == 1u && it.u.submit.ops[0].op == EXEC_OP_PASS, "tap1: item 3 post-MAP PASS q0:s1:l2");
            fcapItemFree(&it);
          }
        } else if (rt == FCAP_REC_ANCHOR) {
          if (fcapDecodeAnchor(pl, pn, &anc, &err) == FCAP_OK) got_anc++;
        }
        free(pl); pl = NULL;
      }
      CHECK(ii == 3u && got_anc == 1u, "tap1: decoded 3 items + 1 anchor");
      CHECK(anc.op_id.queue == 0u && anc.op_id.submission == 1u &&
            anc.op_id.list_ord == 2u && anc.op_id.op_ord == 0u &&
            anc.resource_id == g_ldev.tex_h2,
            "tap1: anchor op_id matches exact post-split PASS q0:s1:l2:o0 (got q%u:s%llu:l%u:o%u)",
            anc.op_id.queue, (unsigned long long)anc.op_id.submission, anc.op_id.list_ord, anc.op_id.op_ord);
      fcapReaderClose(rd);
    }
    execDestroy(e);
    rmDirContents(td);
  }

  // 2. Textures discovered in Phase 2:
  //    (2a) Phase-1 lazy rowless texture with partial-tile CONVERT -> metadata-only FCAP_REC_TEXTURE
  //         (FCAP_TEX_FLAG_LAZY, 0 FCAP_REC_TEX_SUB, 0 post-frame read_tex_plane calls)
  //    (2b) Dead-handle job mixed in -> dropped cleanly while ran == expected_converts.
  {
    Exec *e = makeLiveTapExec(1, 0);
    ExecObject lo; memset(&lo, 0, sizeof(lo));
    lo.kind = EXEC_TEXTURE; lo.format = 70u; lo.type = 2u; lo.width = 8u; lo.height = 8u;
    lo.depth = 1u; lo.levels = 1u; lo.slices = 1u; lo.samples = 1u; lo.usage = 3u; lo.lazy = 1u;
    ExecHandle lazy_h = execAdd(e, &lo);
    g_ldev.extra_h = lazy_h;

    GpuConvertJob jobs[2];
    memset(jobs, 0, sizeof(jobs));
    // Partial-tile (whole=0, 4x4 of 8x8) into lazy rowless texture: valid because lazy had 0 pre-frame pixels.
    jobs[0].kernel = 2u; jobs[0].texture = lazy_h; jobs[0].bytes = 64u;
    jobs[0].param[5] = 0u; jobs[0].param[6] = 0u; jobs[0].param[7] = 4u | (4u << 16);
    // Dead handle job (999999u): t_jobs drops it while e->n.converts increments.
    jobs[1].kernel = 2u; jobs[1].texture = 999999u; jobs[1].bytes = 64u;
    g_ldev.mapped_jobs = jobs; g_ldev.mapped_total = 2u; g_ldev.mapped_cursor = 0u;

    execGate(e, 1);
    uint32_t map_pg = 301u;
    ExecMap em = {.va = g_live_mem.va0 + MEM_PAGE, .first_page = 0u, .pages = 1u};
    ExecOp mop = {EXEC_OP_MAP, 0u};
    ExecStream ms = {.version = EXEC_VERSION, .nops = 1u, .ops = &mop,
                     .nmaps = 1u, .maps = &em, .npage_list = 1u, .page_list = &map_pg};
    execSubmit(e, 15u, &ms);
    int32_t psrc[4] = {0, 0, 8, 8};
    execPresent(e, 0u, g_ldev.tex_h, psrc, 16667u, 802ull);

    char tmpl[] = "/tmp/xn_test_tap2_XXXXXX";
    char *td = mkdtemp(tmpl);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 802u, .record_anchors = 1,
                             .va_lo = g_live_mem.va0, .va_hi = g_live_mem.va0 + 2u * MEM_PAGE};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
    CHECK(sess != NULL, "tap2: begin ok");
    execGate(e, 0);
    CHECK(execWaitIdleNoFault(e, 5000000000ull), "tap2: drain ok");
    ExecCaptureStats st_out;
    FcapStatus fst = execCaptureFinish(sess, 1, &st_out, NULL, &err);
    CHECK(fst == FCAP_OK, "tap2: lazy rowless + dead-handle job finish ok (%s)", fst == FCAP_OK ? "ok" : err.what);
    CHECK(atomic_load(&g_ldev.read_extra_calls) == 0,
          "tap2: ZERO post-Phase-2 read_tex_plane calls on Phase-2-discovered lazy texture");
    CHECK(fcapVerifyDir(td, NULL, NULL, &err) == FCAP_OK, "tap2: fcapVerifyDir ok");

    FcapReader *rd = fcapReaderOpen(td, &err);
    if (rd) {
      uint32_t rt = 0, got_lazy_tex = 0, got_lazy_sub = 0, conv_njobs = 0;
      uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
      while (fcapReaderNextRaw(rd, &rt, &pl, &pn, &eof, &err) == FCAP_OK && !eof) {
        if (rt == FCAP_REC_TEXTURE) {
          FcapTextureRec tr;
          if (fcapDecodeTexture(pl, pn, &tr, &err) == FCAP_OK && tr.handle == lazy_h) {
            got_lazy_tex++;
            CHECK((tr.flags & FCAP_TEX_FLAG_LAZY) != 0u, "tap2: Phase-2 lazy texture emitted with FCAP_TEX_FLAG_LAZY");
          }
        } else if (rt == FCAP_REC_TEX_SUB) {
          FcapTexSubRec sr;
          if (fcapDecodeTexSub(pl, pn, &sr, &err) == FCAP_OK && sr.handle == lazy_h) got_lazy_sub++;
        } else if (rt == FCAP_REC_ITEM) {
          FcapItemRec it;
          if (fcapDecodeItem(pl, pn, &it, &err) == FCAP_OK) {
            if (it.kind == FCAP_ITEM_CONVERT) conv_njobs += it.u.convert.njobs;
            fcapItemFree(&it);
          }
        }
        free(pl); pl = NULL;
      }
      CHECK(got_lazy_tex == 1u && got_lazy_sub == 0u && conv_njobs == 1u,
            "tap2: 1 lazy tex meta, 0 lazy tex_sub, 1 live job (dead job dropped): got %u/%u/%u",
            got_lazy_tex, got_lazy_sub, conv_njobs);
      fcapReaderClose(rd);
    }
    execDestroy(e);
    rmDirContents(td);
  }

  // 3. Phase-1 non-lazy unreferenced (not in Phase-1 used[] / view_rows / passes) texture:
  //    (mode 0) Full-subresource 2-band whole overwrite -> PASS (FCAP_TEX_FLAG_LAZY, 0 TEX_SUB, 0 reads)
  //    (mode 1) Partial-tile (whole=0) write-only streaming CONVERT (e.g. future-frame tex:117256)
  //             -> PASS (FCAP_TEX_FLAG_LAZY, 0 TEX_SUB, 0 post-frame reads).
  //    (mode 2) to_title=1 reading unsnapshotted rowless texture -> FAIL CLOSED (FCAP_E_UNSUPPORTED).
  //    (mode 3) Unsupported format on unsnapshotted rowless texture -> FAIL CLOSED (FCAP_E_UNSUPPORTED).
  //    (mode 4) Unsnapshotted texture view -> FAIL CLOSED (FCAP_E_UNSUPPORTED).
  for (int mode = 0; mode < 5; mode++) {
    Exec *e = makeLiveTapExec(1, /*with_msaa_dummy=*/1);
    ExecObject ro; memset(&ro, 0, sizeof(ro));
    ro.kind = EXEC_TEXTURE; ro.format = (mode == 3) ? 99999u : 70u; ro.type = 2u; ro.width = 8u; ro.height = 8u;
    ro.depth = 1u; ro.levels = 1u; ro.slices = 1u; ro.samples = 1u; ro.usage = 3u; ro.lazy = 0u;
    ExecHandle rowless_h = execAdd(e, &ro);
    ExecHandle target_h = rowless_h;
    if (mode == 4) {
      ExecObject vw; memset(&vw, 0, sizeof(vw));
      vw.kind = EXEC_TEXTURE; vw.view = 1u; vw.parent = rowless_h; vw.format = 70u; vw.type = 2u;
      vw.width = 8u; vw.height = 8u; vw.depth = 1u; vw.levels = 1u; vw.slices = 1u; vw.samples = 1u;
      target_h = execAdd(e, &vw);
    }
    g_ldev.extra_h = target_h;

    GpuConvertJob jobs[2];
    memset(jobs, 0, sizeof(jobs));
    if (mode == 0) {
      // 2 whole-block horizontal bands covering [0,4) and [4,8) of 8x8 -> full subresource.
      jobs[0].kernel = 2u; jobs[0].texture = target_h; jobs[0].bytes = 128u;
      jobs[0].param[5] = 1u; jobs[0].param[6] = 0u; jobs[0].param[7] = 8u | (4u << 16);
      jobs[1].kernel = 2u; jobs[1].texture = target_h; jobs[1].bytes = 128u;
      jobs[1].param[5] = 1u; jobs[1].param[6] = (4u << 16); jobs[1].param[7] = 8u | (4u << 16);
      g_ldev.mapped_total = 2u;
    } else if (mode == 1) {
      // Partial-tile (whole=0, rows [2..6) of 8x8) write-only streaming into unreferenced texture -> PASS (LAZY).
      jobs[0].kernel = 2u; jobs[0].texture = target_h; jobs[0].bytes = 128u;
      jobs[0].param[5] = 0u; jobs[0].param[6] = (2u << 16); jobs[0].param[7] = 8u | (4u << 16);
      g_ldev.mapped_total = 1u;
    } else if (mode == 2) {
      // to_title=1 reading unsnapshotted rowless texture -> fail closed.
      jobs[0].kernel = 2u; jobs[0].texture = target_h; jobs[0].to_title = 1u; jobs[0].bytes = 256u;
      jobs[0].param[5] = 1u; jobs[0].param[6] = 0u; jobs[0].param[7] = 8u | (8u << 16);
      g_ldev.mapped_total = 1u;
    } else {
      // mode 3 (unsupported format) or mode 4 (unsnapshotted view) -> fail closed.
      jobs[0].kernel = 2u; jobs[0].texture = target_h; jobs[0].bytes = 128u;
      jobs[0].param[5] = 0u; jobs[0].param[6] = 0u; jobs[0].param[7] = 8u | (4u << 16);
      g_ldev.mapped_total = 1u;
    }
    g_ldev.mapped_jobs = jobs; g_ldev.mapped_cursor = 0u;

    execGate(e, 1);
    uint32_t map_pg = 301u;
    ExecMap em = {.va = g_live_mem.va0 + MEM_PAGE, .first_page = 0u, .pages = 1u};
    ExecOp mop = {EXEC_OP_MAP, 0u};
    ExecStream ms = {.version = EXEC_VERSION, .nops = 1u, .ops = &mop,
                     .nmaps = 1u, .maps = &em, .npage_list = 1u, .page_list = &map_pg};
    execSubmit(e, 15u, &ms);
    int32_t psrc[4] = {0, 0, 8, 8};
    execPresent(e, 0u, g_ldev.tex_h, psrc, 16667u, 803ull + (uint64_t)mode);

    char tmpl[] = "/tmp/xn_test_tap3_XXXXXX";
    char *td = mkdtemp(tmpl);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 803u + (uint32_t)mode, .record_anchors = 1,
                             .va_lo = g_live_mem.va0, .va_hi = g_live_mem.va0 + 2u * MEM_PAGE};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
    CHECK(sess != NULL, "tap3[%d]: begin ok", mode);
    execGate(e, 0);
    CHECK(execWaitIdleNoFault(e, 5000000000ull), "tap3[%d]: drain ok", mode);
    ExecCaptureStats st_out;
    memset(&st_out, 0, sizeof(st_out));
    FcapStatus fst = execCaptureFinish(sess, 1, &st_out, NULL, &err);
    if (mode == 0 || mode == 1) {
      CHECK(fst == FCAP_OK && atomic_load(&g_ldev.read_extra_calls) == 0 &&
            fcapVerifyDir(td, NULL, NULL, &err) == FCAP_OK,
            "tap3[%d]: write-only unreferenced non-lazy streaming CONVERT PASS (%s)",
            mode, fst == FCAP_OK ? "ok" : err.what);
      FcapReader *rd = fcapReaderOpen(td, &err);
      if (rd) {
        uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
        int saw_lazy_tex = 0, saw_sub_for_extra = 0;
        while (fcapReaderNextRaw(rd, &rt, &pl, &pn, &eof, &err) == FCAP_OK && !eof) {
          if (rt == FCAP_REC_TEXTURE) {
            FcapTextureRec tr;
            if (fcapDecodeTexture(pl, pn, &tr, &err) == FCAP_OK && tr.handle == target_h) {
              if (tr.flags == FCAP_TEX_FLAG_LAZY) saw_lazy_tex++;
            }
          } else if (rt == FCAP_REC_TEX_SUB) {
            FcapTexSubRec sr;
            if (fcapDecodeTexSub(pl, pn, &sr, &err) == FCAP_OK && sr.handle == target_h) {
              saw_sub_for_extra++;
            }
          }
          free(pl); pl = NULL;
        }
        CHECK(saw_lazy_tex == 1 && saw_sub_for_extra == 0,
              "tap3[%d]: decoded FCAP_TEX_FLAG_LAZY=%d and 0 TEX_SUB=%d for unreferenced streaming tex",
              mode, saw_lazy_tex, saw_sub_for_extra);
        fcapReaderClose(rd);
      }
    } else {
      CHECK(fst == FCAP_E_UNSUPPORTED && countDirEntries(td) == 0,
            "tap3[%d]: unsafe Phase-2 rowless CONVERT fails closed (%s)", mode, fcapStatusName(fst));
      // *out_stats must be populated even on failure (reports Phase-1 MSAA dummy unchecked=1).
      CHECK(st_out.unchecked == 1u && st_out.unchecked_msaa == 1u,
            "tap3[%d]: out_stats populated on failure (unchecked=%u msaa=%u)",
            mode, st_out.unchecked, st_out.unchecked_msaa);
    }
    execDestroy(e);
    rmDirContents(td);
  }

  // 4. execCaptureAbort disarms the tap: a subsequent map_run must not use freed memory.
  {
    Exec *e = makeLiveTapExec(1, 0);
    GpuConvertJob job; memset(&job, 0, sizeof(job));
    job.kernel = 2u; job.texture = g_ldev.tex_h; job.bytes = 256u;
    g_ldev.mapped_jobs = &job; g_ldev.mapped_total = 1u; g_ldev.mapped_cursor = 0u;

    execGate(e, 1);
    uint32_t map_pg = 301u;
    ExecMap em = {.va = g_live_mem.va0 + MEM_PAGE, .first_page = 0u, .pages = 1u};
    ExecOp mop = {EXEC_OP_MAP, 0u};
    ExecStream ms = {.version = EXEC_VERSION, .nops = 1u, .ops = &mop,
                     .nmaps = 1u, .maps = &em, .npage_list = 1u, .page_list = &map_pg};
    execSubmit(e, 15u, &ms);

    char tmpl[] = "/tmp/xn_test_tap4_XXXXXX";
    char *td = mkdtemp(tmpl);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 806u, .record_anchors = 0,
                             .va_lo = g_live_mem.va0, .va_hi = g_live_mem.va0 + 2u * MEM_PAGE};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
    CHECK(sess != NULL, "tap4: begin ok");
    execCaptureAbort(sess); // must disarm tap before freeing LiveCaptureCtx.
    execGate(e, 0);
    CHECK(execWaitIdleNoFault(e, 5000000000ull), "tap4: post-abort map_run drained cleanly with zero UAF");
    CHECK(atomic_load(&g_ldev.conv_ran) == 1 && countDirEntries(td) == 0,
          "tap4: map_run still executed (conv=%d) and dir stays empty", atomic_load(&g_ldev.conv_ran));
    execDestroy(e);
    rmDirContents(td);
  }

  // 5. Uncaptured extra execConvert or post-begin execMapSync still fails closed + populates *out_stats.
  for (int neg_mode = 0; neg_mode < 2; neg_mode++) {
    Exec *e = makeLiveTapExec(1, /*with_msaa_dummy=*/1);
    GpuConvertJob job; memset(&job, 0, sizeof(job));
    job.kernel = 2u; job.texture = g_ldev.tex_h; job.bytes = 256u;
    g_ldev.mapped_jobs = &job; g_ldev.mapped_total = (neg_mode == 1) ? 1u : 0u; g_ldev.mapped_cursor = 0u;

    execGate(e, 1);
    int32_t psrc[4] = {0, 0, 8, 8};
    execPresent(e, 0u, g_ldev.tex_h, psrc, 16667u, 807ull + (uint64_t)neg_mode);

    char tmpl[] = "/tmp/xn_test_tap5_XXXXXX";
    char *td = mkdtemp(tmpl);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 807u + (uint32_t)neg_mode, .record_anchors = 1,
                             .va_lo = g_live_mem.va0, .va_hi = g_live_mem.va0 + 2u * MEM_PAGE};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
    CHECK(sess != NULL, "tap5[%d]: begin ok", neg_mode);
    execGate(e, 0);
    if (neg_mode == 0) {
      // Sneak in an extra execConvert not in Phase-1 qsnaps.
      GpuConvertJob extra = {.kernel = 2u, .texture = g_ldev.tex_h, .va = g_live_mem.va0, .bytes = 256u};
      execConvert(e, &extra, 1u);
    } else {
      // Sneak in a new execMapSync not in Phase-1 qsnaps that fires .mapped.
      uint32_t pg = 301u;
      ExecMap em = {.va = g_live_mem.va0 + MEM_PAGE, .first_page = 0u, .pages = 1u};
      execMapSync(e, &em, 1u, &pg, 1u);
    }
    CHECK(execWaitIdleNoFault(e, 5000000000ull), "tap5[%d]: drain ok", neg_mode);
    ExecCaptureStats st_out;
    memset(&st_out, 0, sizeof(st_out));
    FcapStatus fst = execCaptureFinish(sess, 1, &st_out, NULL, &err);
    CHECK(fst == FCAP_E_UNSUPPORTED && countDirEntries(td) == 0,
          "tap5[%d]: uncaptured post-begin conversion/map_run fails closed (%s: %s)",
          neg_mode, fcapStatusName(fst), err.what);
    CHECK(st_out.unchecked == 1u && st_out.unchecked_msaa == 1u,
          "tap5[%d]: out_stats reports Phase-1 MSAA unchecked=1 even on failure (got %u/%u)",
          neg_mode, st_out.unchecked, st_out.unchecked_msaa);
    execDestroy(e);
    rmDirContents(td);
  }

  // 6. Spliced CONVERT invalidates earlier PASS anchor on same texture while keeping untouched sibling.
  {
    Exec *e = makeLiveTapExec(1, 0);
    GpuConvertJob job; memset(&job, 0, sizeof(job));
    job.kernel = 2u; job.texture = g_ldev.tex_h; job.bytes = 256u;
    job.param[5] = 1u; job.param[7] = 8u | (8u << 16);
    g_ldev.mapped_jobs = &job; g_ldev.mapped_total = 1u; g_ldev.mapped_cursor = 0u;

    execGate(e, 1);
    uint32_t map_pg = 301u;
    ExecMap em = {.va = g_live_mem.va0 + MEM_PAGE, .first_page = 0u, .pages = 1u};
    ExecRaster rast; memset(&rast, 0, sizeof(rast));
    rast.viewport[2] = 8.f; rast.viewport[3] = 8.f; rast.viewport[5] = 1.f;
    rast.scissor[2] = 8; rast.scissor[3] = 8;
    rast.shading_rate[0] = 1u; rast.shading_rate[1] = 1u; rast.topology = 4u;
    ExecBind dbind; memset(&dbind, 0, sizeof(dbind));
    ExecDraw dr; memset(&dr, 0, sizeof(dr));
    dr.pipeline = g_ldev.gfx_pipe_h; dr.count[0] = 3u; dr.instances = 1u;
    ExecPass ps; memset(&ps, 0, sizeof(ps));
    ps.color[0].texture = g_ldev.tex_h;  ps.color[0].load = EXEC_CLEAR;
    ps.color[1].texture = g_ldev.tex_h2; ps.color[1].load = EXEC_CLEAR;
    ps.width = 8u; ps.height = 8u; ps.layers = 1u; ps.draws = 1u;
    // PASS writes tex_h & tex_h2 at op 0, then EXEC_OP_MAP at op 1 fires CONVERT overwriting tex_h.
    ExecOp ops[2] = {{EXEC_OP_PASS, 0u}, {EXEC_OP_MAP, 0u}};
    ExecStream s = {.version = EXEC_VERSION, .nops = 2u, .ops = ops,
                    .npasses = 1u, .passes = &ps, .ndraws = 1u, .draws = &dr,
                    .nrasters = 1u, .rasters = &rast, .nbinds = 1u, .binds = &dbind,
                    .nmaps = 1u, .maps = &em, .npage_list = 1u, .page_list = &map_pg};
    execSubmit(e, 0u, &s);

    char tmpl[] = "/tmp/xn_test_tap6_XXXXXX";
    char *td = mkdtemp(tmpl);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 809u, .max_attachment_anchors = 4u,
                             .record_anchors = 1, .va_lo = g_live_mem.va0, .va_hi = g_live_mem.va0 + 2u * MEM_PAGE};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
    CHECK(sess != NULL, "tap6: begin ok");
    execGate(e, 0);
    CHECK(execWaitIdleNoFault(e, 5000000000ull), "tap6: drain ok");
    ExecCaptureStats st_out;
    FcapStatus fst = execCaptureFinish(sess, 1, &st_out, NULL, &err);
    CHECK(fst == FCAP_OK && st_out.anchors == 1u,
          "tap6: finish ok with exactly 1 anchor (tex_h invalidated by spliced CONVERT; got %u)", st_out.anchors);
    FcapReader *rd = fcapReaderOpen(td, &err);
    if (rd) {
      uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
      FcapAnchorRec anc; memset(&anc, 0, sizeof(anc));
      while (fcapReaderNextRaw(rd, &rt, &pl, &pn, &eof, &err) == FCAP_OK && !eof) {
        if (rt == FCAP_REC_ANCHOR) fcapDecodeAnchor(pl, pn, &anc, &err);
        free(pl); pl = NULL;
      }
      CHECK(anc.resource_id == g_ldev.tex_h2 && anc.slot == 1 &&
            anc.op_id.queue == 0u && anc.op_id.submission == 1u &&
            anc.op_id.list_ord == 0u && anc.op_id.op_ord == 0u,
            "tap6: surviving anchor is tex_h2 slot1 at q0:s1:l0:o0 (got tex=%u slot=%d)",
            anc.resource_id, anc.slot);
      fcapReaderClose(rd);
    }
    execDestroy(e);
    rmDirContents(td);
  }

  // 7. PASS writing through a view that is released during Phase-2 drain before Finish
  //    must still resolve view -> live root from frozen Phase-1 metadata and mark PRESENT overwritten.
  {
    Exec *e = makeLiveTapExec(0, 0);
    ExecObject vo; memset(&vo, 0, sizeof(vo));
    vo.kind = EXEC_TEXTURE; vo.format = 70u; vo.type = 2u; vo.width = 8u; vo.height = 8u;
    vo.depth = 1u; vo.levels = 1u; vo.slices = 1u; vo.samples = 1u; vo.usage = 5u;
    vo.view = 1u; vo.parent = g_ldev.tex_h;
    ExecHandle view_h = execAdd(e, &vo);
    g_ldev.release_in_ops = view_h;

    execGate(e, 1);
    int32_t psrc[4] = {0, 0, 8, 8};
    execPresent(e, 0u, g_ldev.tex_h, psrc, 16667u, 810ull);

    ExecRaster rast; memset(&rast, 0, sizeof(rast));
    rast.viewport[2] = 8.f; rast.viewport[3] = 8.f; rast.viewport[5] = 1.f;
    rast.scissor[2] = 8; rast.scissor[3] = 8;
    rast.shading_rate[0] = 1u; rast.shading_rate[1] = 1u; rast.topology = 4u;
    ExecBind dbind; memset(&dbind, 0, sizeof(dbind));
    ExecDraw dr; memset(&dr, 0, sizeof(dr));
    dr.pipeline = g_ldev.gfx_pipe_h; dr.count[0] = 3u; dr.instances = 1u;
    ExecPass ps; memset(&ps, 0, sizeof(ps));
    ps.color[0].texture = view_h;       ps.color[0].load = EXEC_CLEAR; ps.color[0].discard_after = 1u;
    ps.color[1].texture = g_ldev.tex_h2; ps.color[1].load = EXEC_CLEAR;
    ps.width = 8u; ps.height = 8u; ps.layers = 1u; ps.draws = 1u;
    ExecOp op = {EXEC_OP_PASS, 0u};
    ExecStream s = {.version = EXEC_VERSION, .nops = 1u, .ops = &op,
                    .npasses = 1u, .passes = &ps, .ndraws = 1u, .draws = &dr,
                    .nrasters = 1u, .rasters = &rast, .nbinds = 1u, .binds = &dbind};
    execSubmit(e, 0u, &s);

    char tmpl[] = "/tmp/xn_test_tap7_XXXXXX";
    char *td = mkdtemp(tmpl);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 810u, .max_attachment_anchors = 4u,
                             .record_anchors = 1, .va_lo = g_live_mem.va0, .va_hi = g_live_mem.va0 + 2u * MEM_PAGE};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
    CHECK(sess != NULL, "tap7 B1a: begin ok");
    execGate(e, 0);
    CHECK(execWaitIdleNoFault(e, 5000000000ull), "tap7 B1a: drain ok");
    CHECK(execObject(view_h) == NULL, "tap7 B1a: view_h is dead BEFORE execCaptureFinish");
    ExecCaptureStats st_out;
    FcapStatus fst = execCaptureFinish(sess, 1, &st_out, NULL, &err);
    CHECK(fst == FCAP_OK && st_out.anchors == 1u && st_out.unchecked == 1u && st_out.unchecked_msaa == 0u,
          "tap7 B1a: dead view still marked present overwritten + kept tex_h2 anchor (st=%s anc=%u unch=%u)",
          fcapStatusName(fst), st_out.anchors, st_out.unchecked);
    FcapReader *rd = fcapReaderOpen(td, &err);
    if (rd) {
      uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
      int saw_overwritten = 0, saw_tex2_anc = 0, saw_present_anc = 0;
      while (fcapReaderNextRaw(rd, &rt, &pl, &pn, &eof, &err) == FCAP_OK && !eof) {
        if (rt == FCAP_REC_UNCHECKED) {
          FcapUncheckedRec ur;
          if (fcapDecodeUnchecked(pl, pn, &ur, &err) == FCAP_OK &&
              strcmp(ur.reason, "present_source_overwritten_later_in_frame") == 0) saw_overwritten++;
        } else if (rt == FCAP_REC_ANCHOR) {
          FcapAnchorRec ar;
          if (fcapDecodeAnchor(pl, pn, &ar, &err) == FCAP_OK) {
            if (ar.kind == FCAP_ANCHOR_PRESENT) saw_present_anc++;
            if (ar.kind == FCAP_ANCHOR_ATTACHMENT && ar.resource_id == g_ldev.tex_h2) saw_tex2_anc++;
          }
        }
        free(pl); pl = NULL;
      }
      CHECK(saw_overwritten == 1 && saw_present_anc == 0 && saw_tex2_anc == 1,
            "tap7 B1a: present_overwritten=%d present_anc=%d tex_h2_anc=%d",
            saw_overwritten, saw_present_anc, saw_tex2_anc);
      fcapReaderClose(rd);
    }
    execDestroy(e);
    rmDirContents(td);
  }

  // 8. Transient PASS attachment target released during Phase-2 drain before Finish
  //    must still be planned from frozen Phase-1 metadata and emit attachment_released_before_drain.
  {
    Exec *e = makeLiveTapExec(0, 0);
    ExecObject tr; memset(&tr, 0, sizeof(tr));
    tr.kind = EXEC_TEXTURE; tr.format = 70u; tr.type = 2u; tr.width = 8u; tr.height = 8u;
    tr.depth = 1u; tr.levels = 1u; tr.slices = 1u; tr.samples = 1u; tr.usage = 5u;
    ExecHandle transient_h = execAdd(e, &tr);
    g_ldev.release_in_ops = transient_h;

    execGate(e, 1);
    ExecRaster rast; memset(&rast, 0, sizeof(rast));
    rast.viewport[2] = 8.f; rast.viewport[3] = 8.f; rast.viewport[5] = 1.f;
    rast.scissor[2] = 8; rast.scissor[3] = 8;
    rast.shading_rate[0] = 1u; rast.shading_rate[1] = 1u; rast.topology = 4u;
    ExecBind dbind; memset(&dbind, 0, sizeof(dbind));
    ExecDraw dr; memset(&dr, 0, sizeof(dr));
    dr.pipeline = g_ldev.gfx_pipe_h; dr.count[0] = 3u; dr.instances = 1u;
    ExecPass ps; memset(&ps, 0, sizeof(ps));
    ps.color[0].texture = transient_h;   ps.color[0].load = EXEC_CLEAR;
    ps.color[1].texture = g_ldev.tex_h2; ps.color[1].load = EXEC_CLEAR;
    ps.width = 8u; ps.height = 8u; ps.layers = 1u; ps.draws = 1u;
    ExecOp op = {EXEC_OP_PASS, 0u};
    ExecStream s = {.version = EXEC_VERSION, .nops = 1u, .ops = &op,
                    .npasses = 1u, .passes = &ps, .ndraws = 1u, .draws = &dr,
                    .nrasters = 1u, .rasters = &rast, .nbinds = 1u, .binds = &dbind};
    execSubmit(e, 0u, &s);

    char tmpl[] = "/tmp/xn_test_tap8_XXXXXX";
    char *td = mkdtemp(tmpl);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 811u, .max_attachment_anchors = 4u,
                             .record_anchors = 1, .va_lo = g_live_mem.va0, .va_hi = g_live_mem.va0 + 2u * MEM_PAGE};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
    CHECK(sess != NULL, "tap8 B1b: begin ok");
    execGate(e, 0);
    CHECK(execWaitIdleNoFault(e, 5000000000ull), "tap8 B1b: drain ok");
    CHECK(execObject(transient_h) == NULL, "tap8 B1b: transient_h is dead BEFORE execCaptureFinish");
    ExecCaptureStats st_out;
    FcapStatus fst = execCaptureFinish(sess, 1, &st_out, NULL, &err);
    CHECK(fst == FCAP_OK && st_out.anchors == 1u && st_out.unchecked == 1u && st_out.unchecked_msaa == 0u,
          "tap8 B1b: released transient attachment emitted UNCHECKED (st=%s anc=%u unch=%u)",
          fcapStatusName(fst), st_out.anchors, st_out.unchecked);
    FcapReader *rd = fcapReaderOpen(td, &err);
    if (rd) {
      uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
      int saw_released = 0;
      while (fcapReaderNextRaw(rd, &rt, &pl, &pn, &eof, &err) == FCAP_OK && !eof) {
        if (rt == FCAP_REC_UNCHECKED) {
          FcapUncheckedRec ur;
          if (fcapDecodeUnchecked(pl, pn, &ur, &err) == FCAP_OK &&
              strcmp(ur.reason, "attachment_released_before_drain") == 0) saw_released++;
        }
        free(pl); pl = NULL;
      }
      CHECK(saw_released == 1, "tap8 B1b: decoded attachment_released_before_drain (%d)", saw_released);
      fcapReaderClose(rd);
    }
    execDestroy(e);
    rmDirContents(td);
  }

  // 9. Strict ran != expected_converts (ran < expected fails closed) and
  //    all-dead unmatched post-begin execMapSync still fails closed.
  {
    // 9a: ran=0 < expected=1 (explicit CONVERT never ran because gate stayed shut)
    Exec *e = makeLiveTapExec(0, 0);
    execGate(e, 1);
    GpuConvertJob cj = {.kernel = 2u, .texture = g_ldev.tex_h, .va = g_live_mem.va0, .bytes = 256u};
    execConvert(e, &cj, 1u);
    int32_t psrc[4] = {0, 0, 8, 8};
    execPresent(e, 0u, g_ldev.tex_h, psrc, 16667u, 812ull);
    char tmpl[] = "/tmp/xn_test_tap9a_XXXXXX";
    char *td = mkdtemp(tmpl);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 812u, .record_anchors = 1,
                             .va_lo = g_live_mem.va0, .va_hi = g_live_mem.va0 + 2u * MEM_PAGE};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
    CHECK(sess != NULL, "tap9a B2: begin ok");
    // Do not open gate before finish -> ran=0 < expected=1.
    ExecCaptureStats st_out; memset(&st_out, 0, sizeof(st_out));
    FcapStatus fst = execCaptureFinish(sess, 0, &st_out, NULL, &err);
    CHECK(fst == FCAP_E_UNSUPPORTED && strstr(err.what, "fewer conversion") != NULL && countDirEntries(td) == 0,
          "tap9a B2: ran < expected fails closed (%s: %s)", fcapStatusName(fst), err.what);
    execGate(e, 0);
    execWaitIdleNoFault(e, 5000000000ull);
    execDestroy(e);
    rmDirContents(td);
  }
  {
    // 9b: post-begin execMapSync whose only tapped job targets a dead handle must still fail closed.
    Exec *e = makeLiveTapExec(1, 0);
    GpuConvertJob dead_job; memset(&dead_job, 0, sizeof(dead_job));
    dead_job.kernel = 2u; dead_job.texture = 999999u; dead_job.bytes = 64u;
    g_ldev.mapped_jobs = &dead_job; g_ldev.mapped_total = 1u; g_ldev.mapped_cursor = 0u;

    execGate(e, 1);
    int32_t psrc[4] = {0, 0, 8, 8};
    execPresent(e, 0u, g_ldev.tex_h, psrc, 16667u, 813ull);
    char tmpl[] = "/tmp/xn_test_tap9b_XXXXXX";
    char *td = mkdtemp(tmpl);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 813u, .record_anchors = 1,
                             .va_lo = g_live_mem.va0, .va_hi = g_live_mem.va0 + 2u * MEM_PAGE};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
    CHECK(sess != NULL, "tap9b B2: begin ok");
    execGate(e, 0);
    uint32_t pg = 301u;
    ExecMap em = {.va = g_live_mem.va0 + MEM_PAGE, .first_page = 0u, .pages = 1u};
    execMapSync(e, &em, 1u, &pg, 1u);
    CHECK(execWaitIdleNoFault(e, 5000000000ull), "tap9b B2: drain ok");
    ExecCaptureStats st_out; memset(&st_out, 0, sizeof(st_out));
    FcapStatus fst = execCaptureFinish(sess, 1, &st_out, NULL, &err);
    CHECK(fst == FCAP_E_UNSUPPORTED && strstr(err.what, "does not match any Phase-1") != NULL &&
          countDirEntries(td) == 0,
          "tap9b B2: all-dead unmatched post-begin execMapSync fails closed (%s: %s)",
          fcapStatusName(fst), err.what);
    execDestroy(e);
    rmDirContents(td);
  }

  // 10. Address checks of tapped CONVERTs, and the D32S8 stencil plane:
  //     (mode 0) Tapped CONVERT VA outside restricted [va_lo, va_hi) and outside EXEC_OP_MAP -> FAIL CLOSED.
  //     (mode 1) Tapped CONVERT VA outside restricted [va_lo, va_hi) BUT inside triggering EXEC_OP_MAP +
  //              D32S8 stencil plane (fmt=260, param[5]=1|(2<<1)) full-subresource -> PASS.
  //     (mode 2) Tapped CONVERT VA inside [va_lo, va_hi) on a Phase-1 MEM_NONE hole -> FAIL CLOSED.
  //     (mode 3) Tapped CONVERT VA mapped in Phase 1 (va0) then unmapped (MEM_NONE) by EXEC_OP_MAP -> FAIL CLOSED.
  for (int mode = 0; mode < 4; mode++) {
    Exec *e = makeLiveTapExec(1, 0);
    ExecObject ds; memset(&ds, 0, sizeof(ds));
    ds.kind = EXEC_TEXTURE; ds.format = 260u; ds.type = 2u; ds.width = 8u; ds.height = 8u;
    ds.depth = 1u; ds.levels = 1u; ds.slices = 1u; ds.samples = 1u; ds.usage = 3u; ds.lazy = 0u;
    ExecHandle d32s8_h = execAdd(e, &ds);

    GpuConvertJob job; memset(&job, 0, sizeof(job));
    job.kernel = 0u; // 1 byte per stencil texel
    job.texture = d32s8_h;
    if (mode == 0) job.va = g_live_mem.va0 + 4u * MEM_PAGE;
    else if (mode == 1 || mode == 2) job.va = g_live_mem.va0 + MEM_PAGE;
    else job.va = g_live_mem.va0; // mode 3: mapped in Phase 1, then unmapped by EXEC_OP_MAP.
    job.bytes = 64u;
    job.param[5] = 1u | (2u << 1); // whole=1, plane=2 (stencil of D32S8)
    job.param[6] = 0u;
    job.param[7] = 8u | (8u << 16);
    g_ldev.mapped_jobs = &job; g_ldev.mapped_total = 1u; g_ldev.mapped_cursor = 0u;

    execGate(e, 1);
    uint32_t map_pg = (mode == 3) ? MEM_NONE : 301u;
    uint64_t map_va = (mode == 2) ? (g_live_mem.va0 + 3u * MEM_PAGE)
                    : (mode == 3) ? g_live_mem.va0
                                  : (g_live_mem.va0 + MEM_PAGE);
    ExecMap em = {.va = map_va, .first_page = 0u, .pages = 1u};
    ExecOp mop = {EXEC_OP_MAP, 0u};
    ExecStream ms = {.version = EXEC_VERSION, .nops = 1u, .ops = &mop,
                     .nmaps = 1u, .maps = &em, .npage_list = 1u, .page_list = &map_pg};
    execSubmit(e, 15u, &ms);
    int32_t psrc[4] = {0, 0, 8, 8};
    execPresent(e, 0u, g_ldev.tex_h, psrc, 16667u, 814ull + (uint64_t)mode);

    char tmpl[] = "/tmp/xn_test_tap10_XXXXXX";
    char *td = mkdtemp(tmpl);
    // Modes 0/1: restricted [va0, va0 + MEM_PAGE); modes 2/3: wider [va0, va0 + 2*MEM_PAGE)
    // where va0 is mapped (300) and va0 + MEM_PAGE is a Phase-1 MEM_NONE hole.
    uint64_t scan_hi = (mode < 2) ? (g_live_mem.va0 + MEM_PAGE) : (g_live_mem.va0 + 2u * MEM_PAGE);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 814u + (uint32_t)mode, .record_anchors = 1,
                             .va_lo = g_live_mem.va0, .va_hi = scan_hi};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
    CHECK(sess != NULL, "tap10[%d] B3: begin ok", mode);
    execGate(e, 0);
    CHECK(execWaitIdleNoFault(e, 5000000000ull), "tap10[%d] B3: drain ok", mode);
    ExecCaptureStats st_out; memset(&st_out, 0, sizeof(st_out));
    FcapStatus fst = execCaptureFinish(sess, 1, &st_out, NULL, &err);
    if (mode == 1) {
      CHECK(fst == FCAP_OK && fcapVerifyDir(td, NULL, NULL, &err) == FCAP_OK,
            "tap10[1] B3+D32S8: EXEC_OP_MAP-covered VA + D32S8 stencil plane PASS (%s)",
            fst == FCAP_OK ? "ok" : err.what);
    } else {
      CHECK(fst == FCAP_E_UNSUPPORTED && strstr(err.what, "unmapped or uncaptured") != NULL &&
            countDirEntries(td) == 0,
            "tap10[%d] B3: uncovered/hole/unmapped tapped CONVERT VA fails closed (%s: %s)",
            mode, fcapStatusName(fst), err.what);
      if (mode == 3) {
        CHECK(strstr(err.what, "found_map=1") != NULL,
              "tap10[3] B3: prior EXEC_OP_MAP MEM_NONE unmap honored (%s)", err.what);
      }
    }
    execDestroy(e);
    rmDirContents(td);
  }

  // 11. Anchor retention of lazily materialized PASS attachments:
  //     (mode 0) Phase-1 lazy==1 target materialized during PASS -> retains PASS attachment anchor.
  //     (mode 1) Phase-1 lazy==1 target still unmaterialized post-drain -> skipped cleanly.
  for (int mode = 0; mode < 2; mode++) {
    Exec *e = makeLiveTapExec(0, 0);
    ExecObject lz; memset(&lz, 0, sizeof(lz));
    lz.kind = EXEC_TEXTURE; lz.format = 70u; lz.type = 2u; lz.width = 8u; lz.height = 8u;
    lz.depth = 1u; lz.levels = 1u; lz.slices = 1u; lz.samples = 1u; lz.usage = 5u; lz.lazy = 1u;
    ExecHandle lazy_rt = execAdd(e, &lz);
    if (mode == 0) g_ldev.materialize_in_ops = lazy_rt;

    execGate(e, 1);
    ExecRaster rast; memset(&rast, 0, sizeof(rast));
    rast.viewport[2] = 8.f; rast.viewport[3] = 8.f; rast.viewport[5] = 1.f;
    rast.scissor[2] = 8; rast.scissor[3] = 8;
    rast.shading_rate[0] = 1u; rast.shading_rate[1] = 1u; rast.topology = 4u;
    ExecBind dbind; memset(&dbind, 0, sizeof(dbind));
    ExecDraw dr; memset(&dr, 0, sizeof(dr));
    dr.pipeline = g_ldev.gfx_pipe_h; dr.count[0] = 3u; dr.instances = 1u;
    ExecPass ps; memset(&ps, 0, sizeof(ps));
    ps.color[0].texture = lazy_rt;       ps.color[0].load = EXEC_CLEAR;
    ps.color[1].texture = g_ldev.tex_h2; ps.color[1].load = EXEC_CLEAR;
    ps.width = 8u; ps.height = 8u; ps.layers = 1u; ps.draws = 1u;
    ExecOp op = {EXEC_OP_PASS, 0u};
    ExecStream s = {.version = EXEC_VERSION, .nops = 1u, .ops = &op,
                    .npasses = 1u, .passes = &ps, .ndraws = 1u, .draws = &dr,
                    .nrasters = 1u, .rasters = &rast, .nbinds = 1u, .binds = &dbind};
    execSubmit(e, 0u, &s);

    char tmpl[] = "/tmp/xn_test_tap11_XXXXXX";
    char *td = mkdtemp(tmpl);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 818u + (uint32_t)mode, .max_attachment_anchors = 4u,
                             .record_anchors = 1, .va_lo = g_live_mem.va0, .va_hi = g_live_mem.va0 + 2u * MEM_PAGE};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
    CHECK(sess != NULL, "tap11[%d] B1-lazy: begin ok", mode);
    execGate(e, 0);
    CHECK(execWaitIdleNoFault(e, 5000000000ull), "tap11[%d] B1-lazy: drain ok", mode);
    ExecCaptureStats st_out; memset(&st_out, 0, sizeof(st_out));
    FcapStatus fst = execCaptureFinish(sess, 1, &st_out, NULL, &err);
    uint32_t want_anc = (mode == 0) ? 2u : 1u;
    CHECK(fst == FCAP_OK && st_out.anchors == want_anc && st_out.unchecked == 0u,
          "tap11[%d] B1-lazy: expected %u anchor(s), got %u (st=%s unch=%u)",
          mode, want_anc, st_out.anchors, fcapStatusName(fst), st_out.unchecked);
    FcapReader *rd = fcapReaderOpen(td, &err);
    if (rd) {
      uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
      int saw_lazy_anc = 0, saw_tex2_anc = 0;
      while (fcapReaderNextRaw(rd, &rt, &pl, &pn, &eof, &err) == FCAP_OK && !eof) {
        if (rt == FCAP_REC_ANCHOR) {
          FcapAnchorRec ar;
          if (fcapDecodeAnchor(pl, pn, &ar, &err) == FCAP_OK) {
            if (ar.resource_id == lazy_rt) saw_lazy_anc++;
            if (ar.resource_id == g_ldev.tex_h2) saw_tex2_anc++;
          }
        }
        free(pl); pl = NULL;
      }
      CHECK(saw_lazy_anc == (mode == 0 ? 1 : 0) && saw_tex2_anc == 1,
            "tap11[%d] B1-lazy: lazy_anc=%d tex2_anc=%d", mode, saw_lazy_anc, saw_tex2_anc);
      fcapReaderClose(rd);
    }
    execDestroy(e);
    rmDirContents(td);
  }
}

// Helper: decode a published v2 capture dir and run fcapCheckPerfRepeatMsaa() identically to replay.m.
static int verifyCapturedDirPerfRepeatMsaa(const char *dir, char why[320]) {
  FcapErr err;
  FcapReader *rd = fcapReaderOpen(dir, &err);
  if (!rd) { if (why) snprintf(why, 320, "open failed: %s", err.what); return -1; }
  FcapTextureRec texs[64]; uint32_t ntexs = 0;
  FcapTexViewRec views[64]; uint32_t nviews = 0;
  FcapViewRowRec vrows[64]; uint32_t nvrows = 0;
  FcapItemRec items[64]; uint32_t nitems = 0;
  FcapUncheckedRec unch[64]; uint32_t nunch = 0;
  uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
  while (fcapReaderNextRaw(rd, &rt, &pl, &pn, &eof, &err) == FCAP_OK && !eof) {
    if (rt == FCAP_REC_TEXTURE && ntexs < 64u) {
      if (fcapDecodeTexture(pl, pn, &texs[ntexs], &err) == FCAP_OK) ntexs++;
    } else if (rt == FCAP_REC_TEX_VIEW && nviews < 64u) {
      if (fcapDecodeTexView(pl, pn, &views[nviews], &err) == FCAP_OK) nviews++;
    } else if (rt == FCAP_REC_VIEW_ROW && nvrows < 64u) {
      if (fcapDecodeViewRow(pl, pn, &vrows[nvrows], &err) == FCAP_OK) nvrows++;
    } else if (rt == FCAP_REC_ITEM && nitems < 64u) {
      if (fcapDecodeItem(pl, pn, &items[nitems], &err) == FCAP_OK) nitems++;
    } else if (rt == FCAP_REC_UNCHECKED && nunch < 64u) {
      if (fcapDecodeUnchecked(pl, pn, &unch[nunch], &err) == FCAP_OK) nunch++;
    }
    free(pl); pl = NULL;
  }
  fcapReaderClose(rd);
  int ok = fcapCheckPerfRepeatMsaa(texs, ntexs, views, nviews, vrows, nvrows,
                                   items, nitems, unch, nunch, why);
  for (uint32_t i = 0; i < nitems; i++) fcapItemFree(&items[i]);
  return ok;
}

// Test 4: liveness of initial MSAA contents in the capture driver

static void testMsaaInitLiveness(void) {
  MockEnv *m = (MockEnv *)calloc(1u, sizeof(*m));
  CHECK(m != NULL, "oom msaa liveness");
  if (!m) return;

  // 1. Cleared MSAA (EXEC_CLEAR, full 8x8, not in view_rows) -> 0 unchecked and FCAP_REC_TEXTURE still emitted
  // and multi-repeat --perf allowed.
  {
    char tmpl[] = "/tmp/xn_test_cap_msaa1_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->passes[1].color[0] = (ExecTarget){.texture = 14u, .load = EXEC_CLEAR};
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 10u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "msaa1 clear begin ok (%s)", sess ? "ok" : err.what);
    if (sess) {
      m->post_phase = 1;
      ExecCaptureStats st_out;
      CHECK(execCaptureFinish(sess, 1, &st_out, NULL, &err) == FCAP_OK, "msaa1 finish ok");
      CHECK(st_out.unchecked == 0u && st_out.unchecked_msaa == 0u,
            "msaa1 full EXEC_CLEAR emits 0 unchecked (got %u/%u)", st_out.unchecked, st_out.unchecked_msaa);
      FcapReader *rd = fcapReaderOpen(td, &err);
      int saw_tex14 = 0, saw_unch = 0;
      if (rd) {
        uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
        while (fcapReaderNextRaw(rd, &rt, &pl, &pn, &eof, &err) == FCAP_OK && !eof) {
          if (rt == FCAP_REC_TEXTURE) {
            FcapTextureRec tr;
            if (fcapDecodeTexture(pl, pn, &tr, &err) == FCAP_OK && tr.handle == 14u && tr.samples == 4u) saw_tex14 = 1;
          } else if (rt == FCAP_REC_UNCHECKED) {
            saw_unch++;
          }
          free(pl); pl = NULL;
        }
        fcapReaderClose(rd);
      }
      CHECK(saw_tex14 && saw_unch == 0, "msaa1 still emitted FCAP_REC_TEXTURE(14) with 0 unchecked records");
      char why[320] = {0};
      CHECK(verifyCapturedDirPerfRepeatMsaa(td, why) == 1,
            "msaa1 decoded capture allows multi-repeat --perf (%s)", why);
    }
    rmDirContents(td);
  }

  // 2. Discarded MSAA (EXEC_DISCARD, full 8x8, not in view_rows) -> 0 unchecked.
  {
    char tmpl[] = "/tmp/xn_test_cap_msaa2_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->passes[1].color[0] = (ExecTarget){.texture = 14u, .load = EXEC_DISCARD};
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 11u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "msaa2 discard begin ok");
    if (sess) {
      m->post_phase = 1;
      ExecCaptureStats st_out;
      CHECK(execCaptureFinish(sess, 1, &st_out, NULL, &err) == FCAP_OK, "msaa2 finish ok");
      CHECK(st_out.unchecked == 0u && st_out.unchecked_msaa == 0u,
            "msaa2 full EXEC_DISCARD emits 0 unchecked (got %u/%u)", st_out.unchecked, st_out.unchecked_msaa);
    }
    rmDirContents(td);
  }

  // 3. Liveness works unconditionally even when record_anchors == 0 (both CLEAR->0 and LOAD->1).
  for (int do_load = 0; do_load <= 1; do_load++) {
    char tmpl[] = "/tmp/xn_test_cap_msaa3_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->passes[1].color[0] = (ExecTarget){.texture = 14u, .load = do_load ? EXEC_LOAD : EXEC_CLEAR};
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 12u, .record_anchors = 0};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "msaa3 no-anchor begin ok (load=%d)", do_load);
    if (sess) {
      ExecCaptureStats st_out;
      CHECK(execCaptureFinish(sess, 0, &st_out, NULL, &err) == FCAP_OK, "msaa3 finish ok");
      uint32_t exp = do_load ? 1u : 0u;
      CHECK(st_out.unchecked == exp && st_out.unchecked_msaa == exp,
            "msaa3 record_anchors=0 load=%d expected %u/%u got %u/%u",
            do_load, exp, exp, st_out.unchecked, st_out.unchecked_msaa);
      char why[320] = {0};
      CHECK(verifyCapturedDirPerfRepeatMsaa(td, why) == (do_load ? 0 : 1),
            "msaa3 decoded capture perf-repeat load=%d mismatch (%s)", do_load, why);
    }
    rmDirContents(td);
  }

  // 4. Cleared MSAA bound in bindless view_rows -> must still emit msaa_initial_contents_unsupported (1/1).
  {
    char tmpl[] = "/tmp/xn_test_cap_msaa4_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->passes[1].color[0] = (ExecTarget){.texture = 14u, .load = EXEC_CLEAR};
    m->bind_msaa_in_vrow = 1;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 13u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "msaa4 vrow begin ok");
    if (sess) {
      m->post_phase = 1;
      ExecCaptureStats st_out;
      CHECK(execCaptureFinish(sess, 1, &st_out, NULL, &err) == FCAP_OK, "msaa4 finish ok");
      CHECK(st_out.unchecked == 1u && st_out.unchecked_msaa == 1u,
            "msaa4 bindless view_row MSAA MUST keep msaa_initial_contents_unsupported (got %u/%u)",
            st_out.unchecked, st_out.unchecked_msaa);
      char why[320] = {0};
      CHECK(verifyCapturedDirPerfRepeatMsaa(td, why) == 0,
            "msaa4 bindless view_row MSAA MUST refuse multi-repeat --perf");
    }
    rmDirContents(td);
  }

  // 5. Combined D32S8 MSAA: depth CLEAR + stencil LOAD -> 1/1; depth CLEAR + stencil CLEAR -> 0/0.
  for (int st_load = 0; st_load <= 1; st_load++) {
    char tmpl[] = "/tmp/xn_test_cap_msaa5_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->msaa_d32s8 = 1;
    m->passes[1].color[0] = (ExecTarget){0};
    m->passes[1].depth   = (ExecTarget){.texture = 14u, .load = EXEC_CLEAR};
    m->passes[1].stencil = (ExecTarget){.texture = 14u, .load = st_load ? EXEC_LOAD : EXEC_CLEAR};
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 14u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "msaa5 d32s8 begin ok (st_load=%d)", st_load);
    if (sess) {
      m->post_phase = 1;
      ExecCaptureStats st_out;
      CHECK(execCaptureFinish(sess, 1, &st_out, NULL, &err) == FCAP_OK, "msaa5 finish ok");
      uint32_t exp = st_load ? 1u : 0u;
      CHECK(st_out.unchecked == exp && st_out.unchecked_msaa == exp,
            "msaa5 D32S8 st_load=%d expected %u/%u got %u/%u",
            st_load, exp, exp, st_out.unchecked, st_out.unchecked_msaa);
    }
    rmDirContents(td);
  }

  // 6. Cleared MSAA + non-MSAA slice-0 readback failure -> unchecked=1, unchecked_msaa=0.
  {
    char tmpl[] = "/tmp/xn_test_cap_msaa6_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->passes[1].color[0] = (ExecTarget){.texture = 14u, .load = EXEC_CLEAR};
    m->multi_slice_fail0 = 1;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 15u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "msaa6 mixed begin ok");
    if (sess) {
      m->post_phase = 1;
      ExecCaptureStats st_out;
      CHECK(execCaptureFinish(sess, 1, &st_out, NULL, &err) == FCAP_OK, "msaa6 finish ok");
      CHECK(st_out.unchecked == 1u && st_out.unchecked_msaa == 0u,
            "msaa6 cleared MSAA + non-MSAA fail expected 1/0 got %u/%u",
            st_out.unchecked, st_out.unchecked_msaa);
      char why[320] = {0};
      CHECK(verifyCapturedDirPerfRepeatMsaa(td, why) == 0,
            "msaa6 non-MSAA unchecked tex MUST refuse multi-repeat --perf");
    }
    rmDirContents(td);
  }

  // 7. End-to-end capture: P1(EXEC_CLEAR) -> P2(EXEC_LOAD, discard_after=1) -> P3(EXEC_LOAD)
  // must emit msaa_initial_contents_unsupported (1/1) and refuse multi-repeat --perf.
  {
    char tmpl[] = "/tmp/xn_test_cap_msaa7_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    ExecPass ps3[3];
    memset(ps3, 0, sizeof(ps3));
    ps3[0].color[0] = (ExecTarget){.texture = 14u, .load = EXEC_CLEAR, .discard_after = 0u};
    ps3[0].width = 8u; ps3[0].height = 8u; ps3[0].layers = 1u;
    ps3[1].color[0] = (ExecTarget){.texture = 14u, .load = EXEC_LOAD, .discard_after = 1u};
    ps3[1].width = 8u; ps3[1].height = 8u; ps3[1].layers = 1u;
    ps3[2].color[0] = (ExecTarget){.texture = 14u, .load = EXEC_LOAD, .discard_after = 0u};
    ps3[2].width = 8u; ps3[2].height = 8u; ps3[2].layers = 1u;
    ExecOp ops3[3] = {{EXEC_OP_PASS, 0u}, {EXEC_OP_PASS, 1u}, {EXEC_OP_PASS, 2u}};
    m->st_main.nops = 3u; m->st_main.ops = ops3;
    m->st_main.npasses = 3u; m->st_main.passes = ps3;
    m->st_main.ndraws = 0u; m->st_main.ndispatches = 0u;
    m->st_main.ncopies = 0u; m->st_main.nclears = 0u;
    m->st_main.nlabels = 0u; m->st_main.nresolves = 0u;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 16u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "msaa7 B1 discard_after chain begin ok");
    if (sess) {
      m->post_phase = 1;
      ExecCaptureStats st_out;
      CHECK(execCaptureFinish(sess, 1, &st_out, NULL, &err) == FCAP_OK, "msaa7 finish ok");
      CHECK(st_out.unchecked == 1u && st_out.unchecked_msaa == 1u,
            "msaa7 B1 CLEAR->LOAD(discard_after=1)->LOAD expected 1/1 got %u/%u",
            st_out.unchecked, st_out.unchecked_msaa);
      char why[320] = {0};
      CHECK(verifyCapturedDirPerfRepeatMsaa(td, why) == 0,
            "msaa7 B1 discard_after chain MUST refuse multi-repeat --perf");
    }
    rmDirContents(td);
  }

  // 8. End-to-end capture: one-plane D32S8 EXEC_OP_CLEAR(plane=1) must emit 1/1;
  // both-plane D32S8 EXEC_OP_CLEAR(plane=0) must emit 0/0.
  for (uint32_t pl = 0u; pl <= 1u; pl++) {
    char tmpl[] = "/tmp/xn_test_cap_msaa8_XXXXXX";
    char *td = mkdtemp(tmpl);
    mockInit(m);
    m->msaa_d32s8 = 1;
    ExecClear cl = {.texture = 14u, .level = 0u, .slice = 0u, .plane = pl, .rects = 0u};
    ExecOp op_cl = {EXEC_OP_CLEAR, 0u};
    m->st_main.nops = 1u; m->st_main.ops = &op_cl;
    m->st_main.npasses = 0u; m->st_main.ndraws = 0u; m->st_main.ndispatches = 0u;
    m->st_main.ncopies = 0u; m->st_main.nclears = 1u; m->st_main.clears = &cl;
    m->st_main.nlabels = 0u; m->st_main.nresolves = 0u;
    ExecCaptureProvider prov = makeProvider(m);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 17u, .record_anchors = 1};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureBegin(&prov, &cfg, &err);
    CHECK(sess != NULL, "msaa8 B1 D32S8 clear plane=%u begin ok", pl);
    if (sess) {
      m->post_phase = 1;
      ExecCaptureStats st_out;
      CHECK(execCaptureFinish(sess, 1, &st_out, NULL, &err) == FCAP_OK, "msaa8 finish ok");
      uint32_t exp = (pl == 1u) ? 1u : 0u;
      CHECK(st_out.unchecked == exp && st_out.unchecked_msaa == exp,
            "msaa8 B1 D32S8 EXEC_OP_CLEAR plane=%u expected %u/%u got %u/%u",
            pl, exp, exp, st_out.unchecked, st_out.unchecked_msaa);
      char why[320] = {0};
      CHECK(verifyCapturedDirPerfRepeatMsaa(td, why) == ((pl == 1u) ? 0 : 1),
            "msaa8 B1 D32S8 plane=%u perf-repeat check (%s)", pl, why);
    }
    rmDirContents(td);
  }

  free(m);
}

// Test 5: MetalFX scaler reset in execCaptureLiveBegin + pre-SCALE attachment anchor budget

static void testScalerResetAndPreScaleAnchors(void) {
  // 5a. execCaptureLiveBegin calls execResetScalers() on success, not on Phase-1 failure.
  {
    atomic_store_explicit(&g_reset_scalers_calls, 0u, memory_order_release);
    FcapStatus st = FCAP_OK;
    CHECK(runLiveCaptureScenario(0, 0, &st) == 1 && st == FCAP_OK, "scaler-reset: positive live capture ok");
    CHECK(atomic_load_explicit(&g_reset_scalers_calls, memory_order_acquire) == 1u,
          "scaler-reset: execCaptureLiveBegin must call execResetScalers() exactly once on success (got %u)",
          atomic_load_explicit(&g_reset_scalers_calls, memory_order_acquire));

    atomic_store_explicit(&g_reset_scalers_calls, 0u, memory_order_release);
    FcapStatus neg_st = FCAP_OK;
    CHECK(runLiveCaptureScenario(1, 0, &neg_st) == 1 && neg_st == FCAP_E_IO,
          "scaler-reset: negative live capture fails in Phase 1");
    CHECK(atomic_load_explicit(&g_reset_scalers_calls, memory_order_acquire) == 0u,
          "scaler-reset: failed Phase-1 begin must NOT call execResetScalers() (got %u)",
          atomic_load_explicit(&g_reset_scalers_calls, memory_order_acquire));
  }

  // 5b. Pre-SCALE vs post-SCALE attachment anchor split + bidirectional rollover.
  // Case 0: 4 pre + 4 post, max_attachment_anchors=4 -> 2 latest pre (h=3,4) + 2 latest post (h=7,8)
  // Case 1: 1 pre + 4 post, max_attachment_anchors=4 -> 1 pre (h=1) + 3 latest post (h=6,7,8)
  // Case 2: 4 pre + 1 post, max_attachment_anchors=4 -> 3 latest pre (h=2,3,4) + 1 post (h=5)
  const uint32_t pre_counts[3]  = {4u, 1u, 4u};
  const uint32_t post_counts[3] = {4u, 4u, 1u};
  const uint32_t want_pre[3]    = {2u, 1u, 3u};
  const uint32_t want_post[3]   = {2u, 3u, 1u};

  for (int tc = 0; tc < 3; tc++) {
    Exec *e = makeLiveTapExec(0, 0);
    g_ldev.read_any_8x8 = 1;
    ExecHandle pre_h[4] = {0}, post_h[4] = {0};
    ExecHandle scale_out = 0;
    for (uint32_t i = 0; i < pre_counts[tc]; i++) {
      ExecObject td; memset(&td, 0, sizeof(td));
      td.kind = EXEC_TEXTURE; td.format = 70u; td.type = 2u; td.width = 8u; td.height = 8u;
      td.depth = 1u; td.levels = 1u; td.slices = 1u; td.samples = 1u; td.usage = 5u;
      pre_h[i] = execAdd(e, &td);
    }
    {
      ExecObject td; memset(&td, 0, sizeof(td));
      td.kind = EXEC_TEXTURE; td.format = 70u; td.type = 2u; td.width = 8u; td.height = 8u;
      td.depth = 1u; td.levels = 1u; td.slices = 1u; td.samples = 1u; td.usage = 5u;
      scale_out = execAdd(e, &td);
    }
    for (uint32_t i = 0; i < post_counts[tc]; i++) {
      ExecObject td; memset(&td, 0, sizeof(td));
      td.kind = EXEC_TEXTURE; td.format = 70u; td.type = 2u; td.width = 8u; td.height = 8u;
      td.depth = 1u; td.levels = 1u; td.slices = 1u; td.samples = 1u; td.usage = 5u;
      post_h[i] = execAdd(e, &td);
    }

    execGate(e, 1);

    uint32_t np = pre_counts[tc] + post_counts[tc];
    ExecPass passes[8]; memset(passes, 0, sizeof(passes));
    ExecOp ops[16]; memset(ops, 0, sizeof(ops));
    ExecCopy scale_cp; memset(&scale_cp, 0, sizeof(scale_cp));
    scale_cp.kind = EXEC_COPY_SCALE;
    scale_cp.from_texture = pre_h[pre_counts[tc] - 1u];
    scale_cp.to_texture = scale_out;
    scale_cp.from_va = (uint64_t)g_ldev.tex_h | ((uint64_t)g_ldev.tex_h2 << 32);
    scale_cp.to_origin[0] = 8u; scale_cp.to_origin[1] = 8u;
    scale_cp.size[0] = 8u; scale_cp.size[1] = 8u; scale_cp.size[2] = 1u;

    uint32_t op_n = 0u, p_n = 0u;
    for (uint32_t i = 0; i < pre_counts[tc]; i++) {
      passes[p_n].color[0].texture = pre_h[i];
      passes[p_n].color[0].load = EXEC_CLEAR;
      passes[p_n].width = 8u; passes[p_n].height = 8u; passes[p_n].layers = 1u; passes[p_n].draws = 0u;
      ops[op_n++] = (ExecOp){EXEC_OP_PASS, p_n++};
    }
    ops[op_n++] = (ExecOp){EXEC_OP_COPY, 0u};
    for (uint32_t i = 0; i < post_counts[tc]; i++) {
      passes[p_n].color[0].texture = post_h[i];
      passes[p_n].color[0].load = EXEC_CLEAR;
      passes[p_n].width = 8u; passes[p_n].height = 8u; passes[p_n].layers = 1u; passes[p_n].draws = 0u;
      ops[op_n++] = (ExecOp){EXEC_OP_PASS, p_n++};
    }
    ExecStream s = {.version = EXEC_VERSION, .nops = op_n, .ops = ops,
                    .npasses = np, .passes = passes,
                    .ncopies = 1u, .copies = &scale_cp};
    execSubmit(e, 0u, &s);

    char tmpl[] = "/tmp/xn_test_scale_anc_XXXXXX";
    char *td = mkdtemp(tmpl);
    ExecCaptureConfig cfg = {.dir = td, .frame_number = 900u + (uint32_t)tc, .max_attachment_anchors = 4u,
                             .record_anchors = 1, .va_lo = g_live_mem.va0, .va_hi = g_live_mem.va0 + 2u * MEM_PAGE};
    FcapErr err;
    ExecCaptureSession *sess = execCaptureLiveBegin(e, &g_live_mem, &cfg, &err);
    CHECK(sess != NULL, "scale-anc[%d]: begin ok (%s)", tc, err.what);
    execGate(e, 0);
    CHECK(execWaitIdleNoFault(e, 5000000000ull), "scale-anc[%d]: drain ok", tc);
    ExecCaptureStats st_out; memset(&st_out, 0, sizeof(st_out));
    FcapStatus fst = execCaptureFinish(sess, 1, &st_out, NULL, &err);
    CHECK(fst == FCAP_OK && st_out.anchors == 4u,
          "scale-anc[%d]: expected 4 anchors, got %u (st=%s %s)",
          tc, st_out.anchors, fcapStatusName(fst), err.what);

    uint32_t got_pre = 0u, got_post = 0u;
    uint32_t pre_mask = 0u, post_mask = 0u;
    FcapReader *rd = fcapReaderOpen(td, &err);
    if (rd) {
      uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
      while (fcapReaderNextRaw(rd, &rt, &pl, &pn, &eof, &err) == FCAP_OK && !eof) {
        if (rt == FCAP_REC_ANCHOR) {
          FcapAnchorRec ar;
          if (fcapDecodeAnchor(pl, pn, &ar, &err) == FCAP_OK) {
            for (uint32_t i = 0; i < pre_counts[tc]; i++) {
              if (ar.resource_id == pre_h[i]) { got_pre++; pre_mask |= (1u << i); }
            }
            for (uint32_t i = 0; i < post_counts[tc]; i++) {
              if (ar.resource_id == post_h[i]) { got_post++; post_mask |= (1u << i); }
            }
          }
        }
        free(pl); pl = NULL;
      }
      fcapReaderClose(rd);
    }
    // Verify both exact counts and exact latest anchor identities (highest indices in each half).
    uint32_t expect_pre_mask = 0u, expect_post_mask = 0u;
    for (uint32_t i = pre_counts[tc] - want_pre[tc]; i < pre_counts[tc]; i++) expect_pre_mask |= (1u << i);
    for (uint32_t i = post_counts[tc] - want_post[tc]; i < post_counts[tc]; i++) expect_post_mask |= (1u << i);
    CHECK(got_pre == want_pre[tc] && got_post == want_post[tc] &&
          pre_mask == expect_pre_mask && post_mask == expect_post_mask,
          "scale-anc[%d]: expected pre=%u(mask=0x%x) post=%u(mask=0x%x), got pre=%u(mask=0x%x) post=%u(mask=0x%x)",
          tc, want_pre[tc], expect_pre_mask, want_post[tc], expect_post_mask,
          got_pre, pre_mask, got_post, post_mask);

    execDestroy(e);
    rmDirContents(td);
  }
}

int main(int argc, char **argv) {
  if (argc >= 2 && strcmp(argv[1], "--neg") == 0) {
    // Non-tautological behavioral --neg: first assert positive live capture works (rc=2 if broken),
    // then inject an unretained pipeline and verify execCaptureLiveBegin fails closed (rc=1).
    FcapStatus pos_st = FCAP_OK;
    runLiveCaptureScenario(0, 0, &pos_st);
    if (pos_st != FCAP_OK || g_fail != 0) {
      fprintf(stderr, "test_capture --neg: internal precondition failed\n");
      return 2;
    }
    FcapStatus neg_st = FCAP_OK;
    int caught = runLiveCaptureScenario(1, 0, &neg_st);
    if (caught && neg_st == FCAP_E_IO) {
      fprintf(stderr, "TEST_CAPTURE_NEG_CAUGHT: missing pipeline refused with %s\n", fcapStatusName(neg_st));
      return 1;
    }
    fprintf(stderr, "test_capture --neg: FAILED to catch unretained pipeline\n");
    return 0;
  }
  testFullCaptureRoundTrip();
  testNegativeControls();
  testLiveExecCaptureRoundTrip();
  testLiveMapConvertTap();
  testMsaaInitLiveness();
  testScalerResetAndPreScaleAnchors();
  printf("test_capture: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
