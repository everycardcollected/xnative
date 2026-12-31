// The capture of one op out of running work: the real src/exec/exec.c, src/replay/xcap_extract.c and src/replay/xcap.c with a mock ExecDev and Mem.
// CPU only. 1. The spec parser, right and wrong specs (empty, missing dir, bad kind, unknown key, missing '=', not a number, overflow, more than 511
// bytes, max_mb=0). 2. Without a capture exec.c runs batched, without holds or retained objects. 3. One op out of 3: op 0 changes page 1 -> before ==
// op 0's state; op 1 changes it -> after == op 1's state and not op 2's (op 2 runs only after hold(before=0)). 4. A UAV texture with a read and a
// write handle on one view row: the write handle, seen second, makes the subresource an output, and its change is captured and compared. 5. Two guest
// addresses on one physical page record the same backing id. 6. A raster pass with layered targets (layers=2), D32S8 depth and stencil planes through
// execReadTexturePlane without creating a view, and raw pixel samples (XCAP_PIXEL_RAW_SAMPLE, draw/prim/front/bary == 0). 7. A raster pass that
// changes nothing gives XCAP_PIXEL_UNCHANGED. 8. (a) MSAA rows (base and view), lazy and dead rows of the global VIEWS[] that have nothing to do with
// the op are left out and counted (skipped_msaa_rows= and skipped_other_rows= in the manifest's source). (b) A raster pass with an MSAA attachment is
// passed over in pick_cb, and the next one without is captured. (c) rows=writable and rows=none leave out the VIEWS[] rows that don't match. 9. An
// unknown format, a failed read of an attachment, the byte limit and a VIEWS[] row that changes meanwhile each fail by name and turn
// execCaptureRetain off (0). 10. --neg: deletes a captured blob and asserts that xcapVerifyBlobs succeeds (must exit 1 with XCAP_E_BLOB_MISSING).
#include "../../src/exec/exec_dev.h"
#include "../../src/replay/xcap.h"
#include "../../src/replay/xcap_extract.h"
#include "mem.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_fail = 0, g_checks = 0;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

// Minimal mock Mem (CPU-only, 5 VAs backed by 4 physical pages: VA 4 aliases VA 0)
enum { MOCK_VAS = 5, MOCK_PHYS = 4 };
struct Mem {
  uint64_t va[MOCK_VAS];
  uint32_t phys[MOCK_VAS];
  uint8_t data[MOCK_PHYS][MEM_PAGE];
  uint64_t committed;
  pthread_mutex_t q_mu;
  pthread_cond_t q_cv;
  int quiesce;
  uint64_t quiesce_on_calls;
  uint64_t quiesce_off_calls;
};
static Mem g_mem;

void memCaptureQuiesce(Mem *m, int on) {
  pthread_mutex_lock(&m->q_mu);
  if (on) {
    m->quiesce = 1;
    m->quiesce_on_calls++;
  } else {
    if (m->quiesce) m->quiesce_off_calls++;
    m->quiesce = 0;
    pthread_cond_broadcast(&m->q_cv);
  }
  pthread_mutex_unlock(&m->q_mu);
}

typedef struct {
  _Atomic int stop;
  _Atomic uint64_t writes;
} WriterCtx;

static void *guest_writer_thread(void *arg) {
  WriterCtx *w = arg;
  uint64_t seq = 1;
  while (!atomic_load_explicit(&w->stop, memory_order_acquire)) {
    pthread_mutex_lock(&g_mem.q_mu);
    while (g_mem.quiesce && !atomic_load_explicit(&w->stop, memory_order_acquire))
      pthread_cond_wait(&g_mem.q_cv, &g_mem.q_mu);
    if (!atomic_load_explicit(&w->stop, memory_order_acquire)) {
      memcpy(g_mem.data[3], &seq, sizeof seq);
      seq++;
      atomic_fetch_add_explicit(&w->writes, 1, memory_order_relaxed);
    }
    pthread_mutex_unlock(&g_mem.q_mu);
    usleep(50);
  }
  return NULL;
}

MemErr memGpuMap(Mem *m, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t before) {
  (void)m; (void)va; (void)pages; (void)n; (void)before; return MEM_OK;
}
uint64_t memGpuAddr(Mem *m, uint64_t va, uint64_t bytes) {
  (void)m; (void)bytes;
  return (va >= MEM_LO && va < MEM_HI) ? va : 0;
}
uint32_t memGpuPageAt(Mem *m, uint64_t va) {
  for (uint32_t i = 0; i < MOCK_VAS; i++) if (m->va[i] == va) return m->phys[i];
  return MEM_NONE;
}
const void *memPageBytes(Mem *m, uint32_t page) {
  return page < MOCK_PHYS ? m->data[page] : NULL;
}
const void *memPagePin(Mem *m, uint32_t page) { return memPageBytes(m, page); }
#include "mem_pin_mock.h"
void memPageUnpin(Mem *m, uint32_t page) { (void)m; (void)page; }
MemErr memGpuSubmit(Mem *m, void *queue, uint64_t ticket, int *barrier) {
  (void)queue; m->committed = ticket; if (barrier) *barrier = 0; return MEM_OK;
}
MemErr memGpuSubmitEx(Mem *m, void *queue, uint64_t ticket, int *barrier, const MemSubmitHw0 *hw0) {
  (void)hw0; return memGpuSubmit(m, queue, ticket, barrier);
}
void memGpuWaitEdits(Mem *m, void *queue, uint64_t ticket) { (void)m; (void)queue; (void)ticket; }
void memGpuEnded(Mem *m, uint64_t ticket, int failed) { (void)m; (void)ticket; (void)failed; }
int memZeroClean(Mem *m) { (void)m; return 1; }
const char *memText(MemErr e) { (void)e; return "mock"; }

// Mock ExecMetal device hooks
enum {
  MOCK_W = 16, MOCK_H = 16, MOCK_BPP = 4, MOCK_SLICE_BYTES = MOCK_W * MOCK_H * MOCK_BPP,
  MOCK_STENCIL_BYTES = MOCK_W * MOCK_H * 1,
};
typedef struct {
  Exec *e;
  uint64_t cur_ticket;
  uint32_t op_log[64];
  uint32_t nop_log;
  uint8_t rt_slices[2][MOCK_SLICE_BYTES]; // 2-layer RGBA8 render target
  uint8_t uav_pixels[MOCK_SLICE_BYTES];   // UAV read+write texture
  uint8_t d32_plane[2][MOCK_SLICE_BYTES]; // D32S8 plane 1 (2 layers, depth float32)
  uint8_t s8_plane[2][MOCK_STENCIL_BYTES];// D32S8 plane 2 (2 layers, stencil uint8)
  uint8_t read_scratch[MOCK_SLICE_BYTES];
  ExecHandle comp_pipe, rend_pipe, rt_tex, uav_tex, ro_tex, ds_tex, msaa_tex, msaa_view, msaa_parent_view, lazy_tex, badfmt_tex, failread_tex;
  uint8_t comp_lib[64], geom_lib[48], pix_lib[56];
  int retain_enabled;
  int view_created_calls; // must stay 0 during a capture
  int skip_raster_mutate;
  int slow_op_for_quiesce;
  int race_rows_on_op;    // 1 = append unrelated row 8 (benign); 2 = mutate captured row 7 gen (must fail); 3 = remove row 7 (must fail)
  int row_count_override;
  uint32_t uav_row_gen;   // default 3; bumped on race_rows_on_op == 2
  int hide_uav_row;       // set on race_rows_on_op == 3
  int add_skip_rows;      // inject unrelated MSAA base, MSAA view, lazy, dead rows into global VIEWS[]
  int add_ro_row;         // inject read-only SRV row into global VIEWS[]
  ExecHandle extra_row_tex;
} MockDev;
static MockDev g_dev;

void execCaptureRetain(Exec *e, int enable) { (void)e; g_dev.retain_enabled = enable; }
uint32_t execCaptureRows(Exec *e, ExecRowSnapshot *out, uint32_t max) {
  (void)e;
  uint32_t n = 0;
  if (g_dev.extra_row_tex && n < max) {
    out[n++] = (ExecRowSnapshot){.row = 9, .generation = 1, .word1 = 0, .word3 = 0, .read = g_dev.extra_row_tex, .write = 0};
  }
  if (g_dev.add_skip_rows) {
    if (g_dev.msaa_tex && n < max)
      out[n++] = (ExecRowSnapshot){.row = 10, .generation = 1, .word1 = 0, .word3 = 0, .read = g_dev.msaa_tex, .write = 0};
    if (g_dev.msaa_view && n < max)
      out[n++] = (ExecRowSnapshot){.row = 11, .generation = 1, .word1 = 0, .word3 = 0, .read = g_dev.msaa_view, .write = 0};
    if (g_dev.lazy_tex && n < max)
      out[n++] = (ExecRowSnapshot){.row = 12, .generation = 1, .word1 = 0, .word3 = 0, .read = g_dev.lazy_tex, .write = 0};
    if (n < max)
      out[n++] = (ExecRowSnapshot){.row = 13, .generation = 1, .word1 = 0, .word3 = 0, .read = 999999u, .write = 0}; // dead handle
  }
  if (g_dev.add_ro_row && g_dev.ro_tex && n < max) {
    out[n++] = (ExecRowSnapshot){.row = 14, .generation = 2, .word1 = 0, .word3 = 0, .read = g_dev.ro_tex, .write = 0};
  }
  if (g_dev.uav_tex && !g_dev.hide_uav_row && n < max) {
    // Read and write on the same UAV texture.
    uint32_t gen = g_dev.uav_row_gen ? g_dev.uav_row_gen : 3u;
    out[n++] = (ExecRowSnapshot){.row = 7, .generation = gen, .word1 = 0x11, .word3 = 0x22, .read = g_dev.uav_tex, .write = g_dev.uav_tex};
  }
  if (g_dev.row_count_override > 0 && n < max) {
    out[n++] = (ExecRowSnapshot){.row = 8, .generation = 4, .word1 = 0, .word3 = 0, .read = g_dev.rt_tex, .write = 0};
  }
  return n;
}
uint32_t execCaptureSamplers(Exec *e, ExecSamplerSnapshot *out, uint32_t max) {
  (void)e;
  if (!max) return 0;
  out[0] = (ExecSamplerSnapshot){.row = 2, .w = {0x1, 0x2, 0x3, 0x4}};
  return 1;
}
int execCapturePipeline(Exec *e, ExecHandle pipe, ExecPipelineSnapshot *out) {
  (void)e;
  memset(out, 0, sizeof *out);
  if (pipe == g_dev.comp_pipe) {
    out->key32 = 0xCAFEBABEu;
    out->desc.simd = 32; out->desc.group[0] = 64; out->desc.group[1] = out->desc.group[2] = 1;
    out->desc.guest_group[0] = 64; out->desc.guest_group[1] = out->desc.guest_group[2] = 1;
    void *cp = malloc(sizeof g_dev.comp_lib); memcpy(cp, g_dev.comp_lib, sizeof g_dev.comp_lib);
    out->desc.compute_lib = cp; out->desc.compute_bytes = sizeof g_dev.comp_lib;
    return 1;
  }
  if (pipe == g_dev.rend_pipe) {
    out->key32 = 0xDEADBEEFu;
    out->desc.targets = 1; out->desc.format[0] = 70; out->desc.depth_format = 260; out->desc.samples = 1; out->desc.write_mask[0] = 15;
    void *gp = malloc(sizeof g_dev.geom_lib); memcpy(gp, g_dev.geom_lib, sizeof g_dev.geom_lib);
    void *pp = malloc(sizeof g_dev.pix_lib); memcpy(pp, g_dev.pix_lib, sizeof g_dev.pix_lib);
    out->desc.geometry_lib = gp; out->desc.geometry_bytes = sizeof g_dev.geom_lib;
    out->desc.pixel_lib = pp; out->desc.pixel_bytes = sizeof g_dev.pix_lib;
    return 1;
  }
  return 0;
}
void execCapturePipelineFree(ExecPipelineSnapshot *snap) {
  free((void *)snap->desc.compute_lib);
  free((void *)snap->desc.geometry_lib);
  free((void *)snap->desc.pixel_lib);
  memset(snap, 0, sizeof *snap);
}
ExecHandle execTextureViewTyped(Exec *e, ExecHandle of_, uint32_t fmt, uint32_t type, uint32_t l, uint32_t ls, uint32_t s, uint32_t ss) {
  (void)e; (void)of_; (void)fmt; (void)type; (void)l; (void)ls; (void)s; (void)ss;
  g_dev.view_created_calls++;
  return 0;
}

static void m_begin(void *self, uint32_t hw, uint64_t ticket, int barrier, const uint64_t wait_ev[EXEC_HW_QUEUES]) {
  (void)hw; (void)barrier; (void)wait_ev;
  MockDev *d = self; d->cur_ticket = ticket;
}
static void m_ops(void *self, const ExecStream *s, const ExecEncoder *plan, uint32_t n, uint32_t from, uint32_t to, uint32_t queue, uint64_t sub) {
  (void)plan; (void)n; (void)queue; (void)sub;
  MockDev *d = self;
  for (uint32_t op = from; op < to; op++) {
    if (d->nop_log < 64) d->op_log[d->nop_log++] = op;
    ExecOp eo = s->ops[op];
    if (d->slow_op_for_quiesce) usleep(15000);
    if (d->race_rows_on_op == 1) d->row_count_override = 1;
    else if (d->race_rows_on_op == 2) d->uav_row_gen = 99u;
    else if (d->race_rows_on_op == 3) d->hide_uav_row = 1;
    if (eo.op == EXEC_OP_DISPATCH) {
      // Distinct marker per op index so strict isolation can verify pre == op0, post == op1 != op2.
      memset(g_mem.data[1], (int)(0x50 + op), 64);
      // Op 1 changes the UAV texture too.
      if (op == 1) d->uav_pixels[0] ^= 0x7Fu;
    } else if (eo.op == EXEC_OP_PASS && !d->skip_raster_mutate) {
      // Mutate 4x4 block (16 pixels) in slice 0 AND a pixel in slice 1 (layered) + D32S8 depth & stencil.
      for (uint32_t y = 6; y < 10; y++) {
        for (uint32_t x = 4; x < 8; x++) {
          uint8_t *px = d->rt_slices[0] + ((size_t)y * MOCK_W + x) * MOCK_BPP;
          px[0] = (uint8_t)(x * 10); px[1] = (uint8_t)(y * 10); px[2] = 0xCC; px[3] = 0xFF;
        }
      }
      d->rt_slices[1][0] ^= 0xAA;
      d->d32_plane[0][0] ^= 0x11;
      d->s8_plane[0][0] ^= 0x05;
    }
  }
}
static void m_commit(void *self) { MockDev *d = self; execTicketEnded(d->e, d->cur_ticket, 0, NULL, 0, 0); }
static void m_post(void *self) { MockDev *d = self; execFinish(d->e); }
static int m_read_plane(void *self, ExecHandle h, uint32_t level, uint32_t slice, uint32_t plane, const uint32_t r[6], size_t bytes) {
  (void)level; (void)r;
  MockDev *d = self;
  if (h == d->rt_tex && slice < 2 && bytes == MOCK_SLICE_BYTES) {
    memcpy(d->read_scratch, d->rt_slices[slice], bytes);
    return 1;
  }
  if (h == d->uav_tex && slice == 0 && bytes == MOCK_SLICE_BYTES) {
    memcpy(d->read_scratch, d->uav_pixels, bytes);
    return 1;
  }
  if (h == d->ro_tex && slice == 0 && bytes == MOCK_SLICE_BYTES) {
    memset(d->read_scratch, 0x77, bytes);
    return 1;
  }
  if (h == d->ds_tex && slice < 2) {
    if (plane == 1 && bytes == MOCK_SLICE_BYTES) { memcpy(d->read_scratch, d->d32_plane[slice], bytes); return 1; }
    if (plane == 2 && bytes == MOCK_STENCIL_BYTES) { memcpy(d->read_scratch, d->s8_plane[slice], bytes); return 1; }
  }
  return 0;
}
static int m_read(void *self, ExecHandle h, uint32_t level, uint32_t slice, const uint32_t r[6], size_t bytes) {
  return m_read_plane(self, h, level, slice, 0u, r, bytes);
}
static void m_read_out(void *self, void *out, size_t bytes) {
  MockDev *d = self;
  memcpy(out, d->read_scratch, bytes);
}
static void m_drop(void *self, ExecObject *o) { (void)self; (void)o; }
static void m_row(void *self, uint32_t row) { (void)self; (void)row; }
static void m_faults(void *self) { (void)self; }
static void m_destroy(void *self) { (void)self; }

static void rm_rf(const char *dir) {
  char cmd[1200]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
  if (system(cmd) != 0) {}
}

static void test_spec_parser(void) {
  XcapExtractSpec sp; char why[160];
  CHECK(xcapParseSpec("kind=both,frame=100,key=cafebabe,min_groups=16,min_draws=3,min_w=640,skip=2,sample_pixels=32,tol=2,max_mb=64", "/tmp/x", &sp, why), "valid spec: %s", why);
  CHECK(sp.want_compute == 1 && sp.want_raster == 1 && sp.min_frame == 100 && sp.match_key32 == 0xCAFEBABEu &&
        sp.min_groups == 16 && sp.min_draws == 3 && sp.min_w == 640 && sp.skip == 2 && sp.sample_pixels == 32 &&
        sp.raster_tol == 2 && sp.max_bytes == 64ull * 1024ull * 1024ull, "parsed fields");
  CHECK(!xcapParseSpec("", "/tmp/x", &sp, why), "empty spec refused");
  CHECK(!xcapParseSpec("kind=compute", NULL, &sp, why), "missing dir refused");
  CHECK(!xcapParseSpec("kind=bogus", "/tmp/x", &sp, why), "bad kind refused");
  CHECK(!xcapParseSpec("unknown=1", "/tmp/x", &sp, why), "unknown key refused");
  CHECK(!xcapParseSpec("noequals", "/tmp/x", &sp, why), "missing '=' refused");
  CHECK(!xcapParseSpec("frame=abc", "/tmp/x", &sp, why), "non-numeric frame refused");
  CHECK(!xcapParseSpec("key=zzzz", "/tmp/x", &sp, why), "non-hex key refused");
  CHECK(!xcapParseSpec("max_mb=0", "/tmp/x", &sp, why), "max_mb=0 refused");
  CHECK(xcapParseSpec("kind=compute,rows=all", "/tmp/x", &sp, why), "rows=all accepted: %s", why);
  CHECK(xcapParseSpec("kind=compute,rows=writable", "/tmp/x", &sp, why), "rows=writable accepted: %s", why);
  CHECK(xcapParseSpec("kind=compute,rows=none", "/tmp/x", &sp, why), "rows=none accepted: %s", why);
  CHECK(!xcapParseSpec("kind=compute,rows=bogus", "/tmp/x", &sp, why), "rows=bogus refused");
  char big[600]; memset(big, 'a', sizeof big - 1); big[sizeof big - 1] = 0;
  CHECK(!xcapParseSpec(big, "/tmp/x", &sp, why), ">511B spec refused");
}

int main(int argc, char **argv) {
  int neg = argc > 1 && !strcmp(argv[1], "--neg");
  char base[512]; snprintf(base, sizeof base, "%s/test_xcap_extract.%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
  rm_rf(base); mkdir(base, 0755);

  test_spec_parser();

  memset(&g_mem, 0, sizeof g_mem);
  pthread_mutex_init(&g_mem.q_mu, NULL);
  pthread_cond_init(&g_mem.q_cv, NULL);
  for (uint32_t i = 0; i < MOCK_VAS; i++) {
    g_mem.va[i] = MEM_LO + (uint64_t)i * MEM_PAGE;
    g_mem.phys[i] = (i == 4) ? 0u : i; // VA 4 shows physical page 0 too
  }
  memset(g_mem.data[0], 0x11, MEM_PAGE);
  memset(g_mem.data[1], 0x22, MEM_PAGE);
  memset(g_mem.data[2], 0x00, MEM_PAGE);
  memset(g_mem.data[3], 0x44, MEM_PAGE);

  memset(&g_dev, 0, sizeof g_dev);
  for (size_t i = 0; i < sizeof g_dev.comp_lib; i++) g_dev.comp_lib[i] = (uint8_t)(0xA0 + i);
  for (size_t i = 0; i < sizeof g_dev.geom_lib; i++) g_dev.geom_lib[i] = (uint8_t)(0xB0 + i);
  for (size_t i = 0; i < sizeof g_dev.pix_lib; i++) g_dev.pix_lib[i] = (uint8_t)(0xC0 + i);
  memset(g_dev.rt_slices, 0x33, sizeof g_dev.rt_slices);
  memset(g_dev.uav_pixels, 0x44, sizeof g_dev.uav_pixels);
  memset(g_dev.d32_plane, 0x55, sizeof g_dev.d32_plane);
  memset(g_dev.s8_plane, 0x66, sizeof g_dev.s8_plane);

  ExecDev dev = {
    .self = &g_dev, .hw_queues = 1,
    .begin = m_begin, .ops = m_ops, .commit = m_commit, .post = m_post,
    .drop = m_drop, .row = m_row, .read = m_read, .read_plane = m_read_plane, .read_out = m_read_out,
    .faults = m_faults, .destroy = m_destroy,
  };
  ExecConfig cfg = {.flags = EXEC_CHECK_FATAL, .queues = 2, .view_rows = 64, .sampler_rows = 16};
  ExecErr ee = EXEC_OK;
  g_dev.e = execMake(&dev, &g_mem, &cfg, &ee);
  CHECK(g_dev.e && ee == EXEC_OK, "execMake");

  ExecObject comp_o = {.kind = EXEC_PIPE_COMPUTE, .group = {64, 1, 1}, .guest_group = {64, 1, 1}, .key32 = 0xCAFEBABEu};
  ExecObject rend_o = {.kind = EXEC_PIPE_GRAPHICS, .targets = 1, .color = {70}, .key32 = 0xDEADBEEFu};
  ExecObject rt_o   = {.kind = EXEC_TEXTURE, .format = 70, .type = 3, .width = MOCK_W, .height = MOCK_H, .depth = 1, .levels = 1, .slices = 2, .samples = 1, .usage = 5};
  ExecObject uav_o  = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = MOCK_W, .height = MOCK_H, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 3};
  ExecObject ro_o   = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = MOCK_W, .height = MOCK_H, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1};
  ExecObject ds_o   = {.kind = EXEC_TEXTURE, .format = 260, .type = 3, .width = MOCK_W, .height = MOCK_H, .depth = 1, .levels = 1, .slices = 2, .samples = 1, .usage = 4};
  ExecObject msaa_o = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = MOCK_W, .height = MOCK_H, .depth = 1, .levels = 1, .slices = 1, .samples = 4, .usage = 4};
  ExecObject lazy_o = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = MOCK_W, .height = MOCK_H, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1, .lazy = 1};
  ExecObject bad_o  = {.kind = EXEC_TEXTURE, .format = 99999, .type = 2, .width = MOCK_W, .height = MOCK_H, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 1};
  ExecObject fr_o   = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = MOCK_W, .height = MOCK_H, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 4};
  g_dev.comp_pipe    = execAdd(g_dev.e, &comp_o);
  g_dev.rend_pipe    = execAdd(g_dev.e, &rend_o);
  g_dev.rt_tex       = execAdd(g_dev.e, &rt_o);
  g_dev.uav_tex      = execAdd(g_dev.e, &uav_o);
  g_dev.ro_tex       = execAdd(g_dev.e, &ro_o);
  g_dev.ds_tex       = execAdd(g_dev.e, &ds_o);
  g_dev.msaa_tex     = execAdd(g_dev.e, &msaa_o);
  ExecObject mview_o = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = MOCK_W, .height = MOCK_H, .depth = 1, .levels = 1, .slices = 1, .samples = 4, .usage = 4, .view = 1, .parent = g_dev.msaa_tex};
  g_dev.msaa_view    = execAdd(g_dev.e, &mview_o);
  ExecObject mpview_o = {.kind = EXEC_TEXTURE, .format = 70, .type = 2, .width = MOCK_W, .height = MOCK_H, .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 4, .view = 1, .parent = g_dev.msaa_tex};
  g_dev.msaa_parent_view = execAdd(g_dev.e, &mpview_o);
  g_dev.lazy_tex     = execAdd(g_dev.e, &lazy_o);
  g_dev.badfmt_tex   = execAdd(g_dev.e, &bad_o);
  g_dev.failread_tex = execAdd(g_dev.e, &fr_o);

  uint32_t uwords[4] = {0x1111, 0x2222, 0x3333, 0x4444};
  ExecBind binds[1] = {{.compute = {0, 4}, .geometry = {0, 4}, .pixel = {0, 4}, .view_heap = MEM_LO, .sampler_heap = MEM_LO, .nviews = 64, .nsamplers = 16}};
  ExecDispatch disps[3] = {
    {.pipeline = g_dev.comp_pipe, .bind = 0, .count = {2, 1, 1}},
    {.pipeline = g_dev.comp_pipe, .bind = 0, .count = {16, 1, 1}},
    {.pipeline = g_dev.comp_pipe, .bind = 0, .count = {1, 1, 1}},
  };
  ExecOp ops1[3] = {{EXEC_OP_DISPATCH, 0}, {EXEC_OP_DISPATCH, 1}, {EXEC_OP_DISPATCH, 2}};
  ExecStream st1 = {
    .version = EXEC_VERSION, .nops = 3, .ops = ops1, .ndispatches = 3, .dispatches = disps,
    .nbinds = 1, .binds = binds, .upload = (const uint8_t *)uwords, .upload_bytes = sizeof uwords,
  };

  // Without a capture: runs with retain=0 and writes nothing.
  execSubmit(g_dev.e, 0, &st1);
  execDrain(g_dev.e);
  CHECK(g_dev.nop_log == 3 && g_dev.retain_enabled == 0, "unarmed path ran normally");
  g_dev.nop_log = 0;

  // Main armed capture: compute (op 1 of 3) + raster (2 layers + D32S8 depth & stencil).
  _Atomic uint64_t frame = 10;
  char cap_dir[600]; snprintf(cap_dir, sizeof cap_dir, "%s/cap", base);
  XcapExtractSpec sp; char why[160];
  CHECK(xcapParseSpec("kind=both,frame=5,min_groups=8,min_draws=1,min_w=16,sample_pixels=10,tol=1", cap_dir, &sp, why), "parse both: %s", why);
  XcapExtractor *ex = xcapExtractStart(g_dev.e, &g_mem, &sp, &frame);
  CHECK(ex != NULL && g_dev.retain_enabled == 1, "extractor started & retain enabled");

  execSubmit(g_dev.e, 0, &st1);
  execDrain(g_dev.e);
  CHECK(g_dev.nop_log == 3 && g_dev.op_log[0] == 0 && g_dev.op_log[1] == 1 && g_dev.op_log[2] == 2, "all 3 ops executed in order");
  CHECK(!xcapExtractFailed(ex), "compute capture succeeded: %s", xcapExtractError(ex));
  CHECK(!xcapExtractDone(ex), "still waiting for raster");

  // Stream 2: layered raster pass (layers=2) with D32S8 depth (RO) + stencil (RW).
  ExecRaster ras = {.viewport = {0, 0, MOCK_W, MOCK_H, 0, 1}, .scissor = {0, 0, MOCK_W, MOCK_H}, .topology = 4, .shading_rate = {1, 1}};
  ExecDraw dr = {.pipeline = g_dev.rend_pipe, .raster = 0, .bind = 0, .count = {3, 1, 1}, .instances = 1};
  ExecPass pass = {.width = MOCK_W, .height = MOCK_H, .layers = 2, .first_draw = 0, .draws = 1};
  pass.color[0] = (ExecTarget){.texture = g_dev.rt_tex, .load = EXEC_LOAD};
  pass.depth    = (ExecTarget){.texture = g_dev.ds_tex, .load = EXEC_LOAD, .read_only = 1};
  pass.stencil  = (ExecTarget){.texture = g_dev.ds_tex, .load = EXEC_LOAD, .read_only = 0};
  ExecOp ops2[1] = {{EXEC_OP_PASS, 0}};
  ExecStream st2 = {
    .version = EXEC_VERSION, .nops = 1, .ops = ops2, .npasses = 1, .passes = &pass,
    .ndraws = 1, .draws = &dr, .nrasters = 1, .rasters = &ras,
    .nbinds = 1, .binds = binds, .upload = (const uint8_t *)uwords, .upload_bytes = sizeof uwords,
  };
  execSubmit(g_dev.e, 0, &st2);
  execDrain(g_dev.e);
  CHECK(xcapExtractDone(ex) && !xcapExtractFailed(ex), "both captures done: %s", xcapExtractError(ex));
  CHECK(g_dev.retain_enabled == 0, "retain turned off when done");
  CHECK(g_dev.view_created_calls == 0, "zero views created during D32S8 stencil readback");

  // Validate compute fixture: strict op-isolation + UAV read+write upgrade + page aliasing.
  char cdir[700], rdir[700];
  snprintf(cdir, sizeof cdir, "%s/compute", cap_dir);
  snprintf(rdir, sizeof rdir, "%s/raster", cap_dir);
  XcapFixture fc, fr; XcapErr err;
  CHECK(xcapRead(cdir, &fc, &err) == XCAP_OK, "read compute fixture: %s", err.what);
  CHECK(xcapVerifyBlobs(&fc, &err) == XCAP_OK, "verify compute blobs: %s", err.what);
  CHECK(fc.npages == MOCK_VAS && fc.pages[0].backing != 0 && fc.pages[0].backing == fc.pages[4].backing, "VA 0 & VA 4 share backing id");
  {
    void *pre1 = NULL, *post1 = NULL; size_t n1 = 0;
    CHECK(xcapBlobGet(fc.dir, &fc.pages[1].pre, MEM_PAGE, &pre1, &n1, &err) == XCAP_OK, "get page 1 pre");
    CHECK(xcapBlobGet(fc.dir, &fc.pages[1].post, MEM_PAGE, &post1, &n1, &err) == XCAP_OK, "get page 1 post");
    CHECK(pre1 && ((uint8_t *)pre1)[0] == 0x50, "strict isolation: pre == op0 (0x50), got 0x%02x", pre1 ? ((uint8_t *)pre1)[0] : 0);
    CHECK(post1 && ((uint8_t *)post1)[0] == 0x51, "strict isolation: post == op1 (0x51 != op2 0x52), got 0x%02x", post1 ? ((uint8_t *)post1)[0] : 0);
    free(pre1); free(post1);
  }
  CHECK(fc.nsubs == 1 && !xcapHashIsZero(&fc.subs[0].post) && memcmp(&fc.subs[0].pre, &fc.subs[0].post, 32) != 0,
        "UAV texture with read+write handles captured and post-mutated");
  CHECK(fc.npipes == 1 && fc.pipes[0].key[0] == 0xCA && fc.pipes[0].key[1] == 0xFE &&
        fc.pipes[0].key[2] == 0xBA && fc.pipes[0].key[3] == 0xBE,
        "#111: lazy compute pipe key populated from key32 (got %02x%02x%02x%02x)",
        fc.pipes[0].key[0], fc.pipes[0].key[1], fc.pipes[0].key[2], fc.pipes[0].key[3]);

  // Validate raster fixture: 2 color layers + D32S8 plane 1 (RO) + plane 2 (RW mutated) + honest raw pixels.
  CHECK(xcapRead(rdir, &fr, &err) == XCAP_OK, "read raster fixture: %s", err.what);
  CHECK(xcapVerifyBlobs(&fr, &err) == XCAP_OK, "verify raster blobs: %s", err.what);
  int seen_s0 = 0, seen_s1 = 0, seen_d = 0, seen_s = 0;
  for (uint32_t i = 0; i < fr.nsubs; i++) {
    const XcapSub *s = &fr.subs[i];
    if (s->plane == 0 && s->slice == 0 && !xcapHashIsZero(&s->post) && memcmp(&s->pre, &s->post, 32)) seen_s0 = 1;
    if (s->plane == 0 && s->slice == 1 && !xcapHashIsZero(&s->post) && memcmp(&s->pre, &s->post, 32)) seen_s1 = 1;
    if (s->plane == 1) seen_d = 1;
    if (s->plane == 2 && !xcapHashIsZero(&s->post) && memcmp(&s->pre, &s->post, 32)) seen_s = 1;
  }
  CHECK(seen_s0 && seen_s1, "both layers of layered RT captured & mutated");
  CHECK(seen_d && seen_s, "D32S8 depth + stencil planes captured, stencil RW mutated");
  CHECK(fr.npipes == 1 && fr.pipes[0].key[0] == 0xDE && fr.pipes[0].key[1] == 0xAD &&
        fr.pipes[0].key[2] == 0xBE && fr.pipes[0].key[3] == 0xEF,
        "#111: lazy render pipe key populated from key32 (got %02x%02x%02x%02x)",
        fr.pipes[0].key[0], fr.pipes[0].key[1], fr.pipes[0].key[2], fr.pipes[0].key[3]);
  CHECK(fr.npixels == 10, "sampled_pixels=%u (want 10)", fr.npixels);
  for (uint32_t i = 0; i < fr.npixels; i++) {
    CHECK(fr.pixels[i].flags == XCAP_PIXEL_RAW_SAMPLE && fr.pixels[i].front == 0 && fr.pixels[i].draw == 0 && fr.pixels[i].prim == 0,
          "honest raw sample flags=%u front=%u (never fabricated)", fr.pixels[i].flags, fr.pixels[i].front);
    CHECK(fr.pixels[i].x >= 4 && fr.pixels[i].x < 8 && fr.pixels[i].y >= 6 && fr.pixels[i].y < 10, "pixel inside 4x4 rect");
  }
  xcapExtractStop(ex);

  // Unchanged raster pass -> emits XCAP_PIXEL_UNCHANGED sentinel.
  {
    char udir[600]; snprintf(udir, sizeof udir, "%s/unchanged", base);
    XcapExtractSpec usp; CHECK(xcapParseSpec("kind=raster,frame=0,min_draws=1,min_w=16,sample_pixels=10", udir, &usp, why), "parse unchanged");
    g_dev.skip_raster_mutate = 1;
    XcapExtractor *uex = xcapExtractStart(g_dev.e, &g_mem, &usp, &frame);
    execSubmit(g_dev.e, 0, &st2); execDrain(g_dev.e);
    g_dev.skip_raster_mutate = 0;
    CHECK(xcapExtractDone(uex) && !xcapExtractFailed(uex), "unchanged raster done");
    XcapFixture ufx; CHECK(xcapRead(udir, &ufx, &err) == XCAP_OK, "read unchanged");
    CHECK(ufx.npixels == 1 && ufx.pixels[0].flags == XCAP_PIXEL_UNCHANGED, "unchanged sentinel flags=%u", ufx.npixels ? ufx.pixels[0].flags : 0);
    xcapFree(&ufx); xcapExtractStop(uex);
  }

  // Live MSAA / lazy / dead handling:
  {
    char mdir[600]; XcapExtractSpec msp;
    // (1) Global VIEWS[] contains unrelated MSAA base, MSAA view, lazy, and dead rows -> omitted cleanly, capture succeeds.
    snprintf(mdir, sizeof mdir, "%s/skip_global_msaa", base);
    CHECK(xcapParseSpec("kind=compute,frame=0,min_groups=8", mdir, &msp, why), "parse skip_global_msaa: %s", why);
    g_dev.add_skip_rows = 1;
    XcapExtractor *mex = xcapExtractStart(g_dev.e, &g_mem, &msp, &frame);
    execSubmit(g_dev.e, 0, &st1); execDrain(g_dev.e);
    g_dev.add_skip_rows = 0;
    CHECK(xcapExtractDone(mex) && !xcapExtractFailed(mex), "#101: global MSAA/lazy/dead rows omitted without abort: %s", xcapExtractError(mex));
    if (xcapExtractDone(mex) && !xcapExtractFailed(mex)) {
      XcapFixture mfx;
      CHECK(xcapRead(mdir, &mfx, &err) == XCAP_OK, "read skip_global_msaa fixture: %s", err.what);
      CHECK(xcapVerifyBlobs(&mfx, &err) == XCAP_OK, "verify skip_global_msaa blobs: %s", err.what);
      CHECK(mfx.nrows == 1 && mfx.rows[0].row == 7, "#101: only valid row 7 captured (nrows=%u)", mfx.nrows);
      CHECK(mfx.ntexs == 1 && mfx.nviews == 0, "#101: omitted MSAA/lazy/dead texs not added (ntexs=%u nviews=%u)", mfx.ntexs, mfx.nviews);
      CHECK(strstr(mfx.source, "skipped_msaa_rows=2") != NULL, "#101: manifest source records skipped_msaa_rows=2 (got '%s')", mfx.source);
      CHECK(strstr(mfx.source, "skipped_other_rows=2") != NULL, "#101: manifest source records skipped_other_rows=2 (got '%s')", mfx.source);
      xcapFree(&mfx);
    }
    xcapExtractStop(mex);

    // (2) A raster pass with an MSAA attachment (a view of an MSAA parent) is passed over in pick_cb without failing; the next one without (op 1) is
    // captured.
    snprintf(mdir, sizeof mdir, "%s/skip_msaa_pass", base);
    CHECK(xcapParseSpec("kind=raster,frame=0,min_draws=1,min_w=16", mdir, &msp, why), "parse skip_msaa_pass: %s", why);
    ExecPass passes_m[2];
    passes_m[0] = (ExecPass){.width = MOCK_W, .height = MOCK_H, .layers = 1, .first_draw = 0, .draws = 1};
    passes_m[0].color[0] = (ExecTarget){.texture = g_dev.msaa_parent_view, .load = EXEC_LOAD};
    passes_m[1] = pass;
    ExecOp ops_m[2] = {{EXEC_OP_PASS, 0}, {EXEC_OP_PASS, 1}};
    ExecStream st_m = {
      .version = EXEC_VERSION, .nops = 2, .ops = ops_m, .npasses = 2, .passes = passes_m,
      .ndraws = 1, .draws = &dr, .nrasters = 1, .rasters = &ras,
      .nbinds = 1, .binds = binds, .upload = (const uint8_t *)uwords, .upload_bytes = sizeof uwords,
    };
    g_dev.add_skip_rows = 1;
    mex = xcapExtractStart(g_dev.e, &g_mem, &msp, &frame);
    execSubmit(g_dev.e, 0, &st_m); execDrain(g_dev.e);
    g_dev.add_skip_rows = 0;
    CHECK(xcapExtractDone(mex) && !xcapExtractFailed(mex), "#101: skipped MSAA pass and captured non-MSAA op 1: %s", xcapExtractError(mex));
    if (xcapExtractDone(mex) && !xcapExtractFailed(mex)) {
      XcapFixture mfx;
      CHECK(xcapRead(mdir, &mfx, &err) == XCAP_OK, "read skip_msaa_pass fixture: %s", err.what);
      CHECK(xcapVerifyBlobs(&mfx, &err) == XCAP_OK, "verify skip_msaa_pass blobs: %s", err.what);
      CHECK(mfx.op == 1, "#101: captured op 1 after skipping MSAA op 0 (got op=%u)", mfx.op);
      xcapFree(&mfx);
    }
    xcapExtractStop(mex);

    // (3) rows=writable and rows=none filtering (P9-honest: omits uncaptured rows so replay faults if touched).
    g_dev.add_ro_row = 1;
    snprintf(mdir, sizeof mdir, "%s/rows_writable", base);
    if (xcapParseSpec("kind=compute,frame=0,min_groups=8,rows=writable", mdir, &msp, why)) {
      mex = xcapExtractStart(g_dev.e, &g_mem, &msp, &frame);
      execSubmit(g_dev.e, 0, &st1); execDrain(g_dev.e);
      CHECK(xcapExtractDone(mex) && !xcapExtractFailed(mex), "rows=writable done: %s", xcapExtractError(mex));
      if (xcapExtractDone(mex) && !xcapExtractFailed(mex)) {
        XcapFixture mfx; CHECK(xcapRead(mdir, &mfx, &err) == XCAP_OK, "read rows_writable");
        CHECK(mfx.nrows == 1 && mfx.rows[0].row == 7, "rows=writable kept UAV row 7 and omitted RO row 14 (nrows=%u)", mfx.nrows);
        xcapFree(&mfx);
      }
      xcapExtractStop(mex);
    }
    snprintf(mdir, sizeof mdir, "%s/rows_none", base);
    if (xcapParseSpec("kind=raster,frame=0,min_draws=1,min_w=16,rows=none", mdir, &msp, why)) {
      mex = xcapExtractStart(g_dev.e, &g_mem, &msp, &frame);
      execSubmit(g_dev.e, 0, &st2); execDrain(g_dev.e);
      CHECK(xcapExtractDone(mex) && !xcapExtractFailed(mex), "rows=none done: %s", xcapExtractError(mex));
      if (xcapExtractDone(mex) && !xcapExtractFailed(mex)) {
        XcapFixture mfx; CHECK(xcapRead(mdir, &mfx, &err) == XCAP_OK, "read rows_none");
        CHECK(mfx.nrows == 0 && mfx.ntexs == 2, "rows=none omitted global rows but kept 2 pass targets (nrows=%u ntexs=%u)", mfx.nrows, mfx.ntexs);
        xcapFree(&mfx);
      }
      xcapExtractStop(mex);
    }
    g_dev.add_ro_row = 0;
  }

  // Refusal controls: (a) pass attachment readback failure, (b) unknown format, (c) byte cap exceeded, (d) concurrent VIEWS[] race.
  {
    char xdir[600]; XcapExtractSpec xsp;
    // (a) Direct pass attachment readback failure must still fail loudly.
    snprintf(xdir, sizeof xdir, "%s/refuse_readback", base);
    xcapParseSpec("kind=raster,frame=0,min_draws=1,min_w=16", xdir, &xsp, why);
    ExecPass bad_pass = {.width = MOCK_W, .height = MOCK_H, .layers = 1, .first_draw = 0, .draws = 1};
    bad_pass.color[0] = (ExecTarget){.texture = g_dev.failread_tex, .load = EXEC_LOAD};
    ExecOp bad_ops[1] = {{EXEC_OP_PASS, 0}};
    ExecStream st_bad = {
      .version = EXEC_VERSION, .nops = 1, .ops = bad_ops, .npasses = 1, .passes = &bad_pass,
      .ndraws = 1, .draws = &dr, .nrasters = 1, .rasters = &ras,
      .nbinds = 1, .binds = binds, .upload = (const uint8_t *)uwords, .upload_bytes = sizeof uwords,
    };
    XcapExtractor *rex = xcapExtractStart(g_dev.e, &g_mem, &xsp, &frame);
    execSubmit(g_dev.e, 0, &st_bad); execDrain(g_dev.e);
    CHECK(xcapExtractFailed(rex) && strstr(xcapExtractError(rex), "execReadTexturePlane failed") != NULL && g_dev.retain_enabled == 0,
          "#101: pass attachment readback failure refused loudly: %s", xcapExtractError(rex));
    xcapExtractStop(rex);

    // (b) Unknown format
    snprintf(xdir, sizeof xdir, "%s/refuse_fmt", base);
    xcapParseSpec("kind=compute,frame=0,min_groups=1", xdir, &xsp, why);
    g_dev.extra_row_tex = g_dev.badfmt_tex;
    rex = xcapExtractStart(g_dev.e, &g_mem, &xsp, &frame);
    execSubmit(g_dev.e, 0, &st1); execDrain(g_dev.e);
    CHECK(xcapExtractFailed(rex) && strstr(xcapExtractError(rex), "format=99999") != NULL && g_dev.retain_enabled == 0,
          "unknown format refused by name: %s", xcapExtractError(rex));
    g_dev.extra_row_tex = 0; xcapExtractStop(rex);

    // (c) Byte cap exceeded (max_bytes = 64 KiB < 4 non-zero pages)
    snprintf(xdir, sizeof xdir, "%s/refuse_cap", base);
    xcapParseSpec("kind=compute,frame=0,min_groups=1", xdir, &xsp, why);
    xsp.max_bytes = 65536ull;
    rex = xcapExtractStart(g_dev.e, &g_mem, &xsp, &frame);
    execSubmit(g_dev.e, 0, &st1); execDrain(g_dev.e);
    CHECK(xcapExtractFailed(rex) && strstr(xcapExtractError(rex), "byte cap") != NULL,
          "byte cap refused by name: %s", xcapExtractError(rex));
    CHECK(g_mem.quiesce == 0, "#111: quiesce released cleanly on failure");
    xcapExtractStop(rex);

    // (g) Concurrent guest-CPU writer thread held off cleanly across [capture_before .. op .. capture_after]
    {
      char qdir[600]; snprintf(qdir, sizeof qdir, "%s/quiesce_writer", base);
      XcapExtractSpec qsp;
      CHECK(xcapParseSpec("kind=compute,frame=0,min_groups=8", qdir, &qsp, why), "parse quiesce_writer: %s", why);
      uint64_t qon0 = g_mem.quiesce_on_calls, qoff0 = g_mem.quiesce_off_calls;
      WriterCtx wctx = {.stop = 0, .writes = 0};
      pthread_t wthr;
      pthread_create(&wthr, NULL, guest_writer_thread, &wctx);
      while (atomic_load(&wctx.writes) < 5) usleep(100);
      g_dev.slow_op_for_quiesce = 1;
      XcapExtractor *qex = xcapExtractStart(g_dev.e, &g_mem, &qsp, &frame);
      execSubmit(g_dev.e, 0, &st1); execDrain(g_dev.e);
      g_dev.slow_op_for_quiesce = 0;
      uint64_t w_mid = atomic_load(&wctx.writes);
      usleep(3000); // confirm writer thread resumed writing after quiesce ended
      uint64_t w_end = atomic_load(&wctx.writes);
      atomic_store(&wctx.stop, 1);
      pthread_mutex_lock(&g_mem.q_mu); pthread_cond_broadcast(&g_mem.q_cv); pthread_mutex_unlock(&g_mem.q_mu);
      pthread_join(wthr, NULL);
      CHECK(xcapExtractDone(qex) && !xcapExtractFailed(qex), "#111: capture under concurrent writer succeeded: %s", xcapExtractError(qex));
      CHECK(g_mem.quiesce == 0 && g_mem.quiesce_on_calls == qon0 + 1 && g_mem.quiesce_off_calls == qoff0 + 1,
            "#111: quiesce bracket balanced (on=%llu off=%llu active=%d)",
            (unsigned long long)(g_mem.quiesce_on_calls - qon0), (unsigned long long)(g_mem.quiesce_off_calls - qoff0), g_mem.quiesce);
      CHECK(w_end > w_mid, "#111: guest writer resumed after capture (%llu -> %llu)", (unsigned long long)w_mid, (unsigned long long)w_end);
      if (xcapExtractDone(qex) && !xcapExtractFailed(qex)) {
        XcapFixture qfx;
        CHECK(xcapRead(qdir, &qfx, &err) == XCAP_OK && xcapVerifyBlobs(&qfx, &err) == XCAP_OK, "read/verify quiesce fixture");
        CHECK(qfx.npages == MOCK_VAS && memcmp(qfx.pages[3].pre.b, qfx.pages[3].post.b, 32) == 0,
              "#111: page 3 had ZERO false diff despite concurrent guest CPU writer!");
        xcapFree(&qfx);
      }
      xcapExtractStop(qex);
    }

    // (d) Appending an unrelated new row at an unused slot (e.g. guest streaming thread) must succeed.
    snprintf(xdir, sizeof xdir, "%s/benign_row_append", base);
    xcapParseSpec("kind=compute,frame=0,min_groups=1", xdir, &xsp, why);
    g_dev.race_rows_on_op = 1; g_dev.row_count_override = 0;
    rex = xcapExtractStart(g_dev.e, &g_mem, &xsp, &frame);
    execSubmit(g_dev.e, 0, &st1); execDrain(g_dev.e);
    g_dev.race_rows_on_op = 0; g_dev.row_count_override = 0;
    CHECK(xcapExtractDone(rex) && !xcapExtractFailed(rex),
          "#107: benign append of unrelated VIEWS[] row succeeded: %s", xcapExtractError(rex));
    xcapExtractStop(rex);

    // (e) A CAPTURED VIEWS[] row that changes meanwhile (its generation) must still be refused.
    snprintf(xdir, sizeof xdir, "%s/refuse_race_mut", base);
    xcapParseSpec("kind=compute,frame=0,min_groups=1", xdir, &xsp, why);
    g_dev.race_rows_on_op = 2; g_dev.uav_row_gen = 3u;
    rex = xcapExtractStart(g_dev.e, &g_mem, &xsp, &frame);
    execSubmit(g_dev.e, 0, &st1); execDrain(g_dev.e);
    g_dev.race_rows_on_op = 0; g_dev.uav_row_gen = 3u;
    CHECK(xcapExtractFailed(rex) && strstr(xcapExtractError(rex), "VIEWS[]") != NULL && strstr(xcapExtractError(rex), "row 7") != NULL,
          "captured VIEWS[] row mutation refused by name: %s", xcapExtractError(rex));
    xcapExtractStop(rex);

    // (f) So must one that is removed meanwhile.
    snprintf(xdir, sizeof xdir, "%s/refuse_race_del", base);
    xcapParseSpec("kind=compute,frame=0,min_groups=1", xdir, &xsp, why);
    g_dev.race_rows_on_op = 3; g_dev.hide_uav_row = 0;
    rex = xcapExtractStart(g_dev.e, &g_mem, &xsp, &frame);
    execSubmit(g_dev.e, 0, &st1); execDrain(g_dev.e);
    g_dev.race_rows_on_op = 0; g_dev.hide_uav_row = 0;
    CHECK(xcapExtractFailed(rex) && strstr(xcapExtractError(rex), "VIEWS[]") != NULL && strstr(xcapExtractError(rex), "removed") != NULL,
          "captured VIEWS[] row removal refused by name: %s", xcapExtractError(rex));
    xcapExtractStop(rex);
  }

  if (neg) {
    char bpath[1024], hex[65];
    snprintf(bpath, sizeof bpath, "%s/blobs/%s", cdir, xcapHashHex(&fc.pages[1].post, hex));
    unlink(bpath);
    XcapStatus st = xcapVerifyBlobs(&fc, &err);
    CHECK(st == XCAP_OK, "expected verify to fail on deleted blob: %s", err.what);
  }

  xcapFree(&fc); xcapFree(&fr);
  execDestroy(g_dev.e);
  rm_rf(base);
  printf("test_xcap_extract%s: %d checks, %d failed\n", neg ? " --neg" : "", g_checks, g_fail);
  return g_fail ? 1 : 0;
}
