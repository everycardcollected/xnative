// test_fcap.c: CPU unit tests and negative controls for fcap and fcap_cmp.
// Compiles and runs under ASan+UBSan with zero Metal dependencies.
//
// Modes:
//   test_fcap                              run full positive + negative-control CPU suite
//   test_fcap --neg [device-loss.log]      run the negative-control suite
//   test_fcap --check-dir <dir>            verify capture dir (rc=0 valid, rc=1 refused)
//   test_fcap --scan-log <file>            scan replay/exec log (rc=0 clean, rc=1 error)
//   test_fcap --compare <ref> <cand> [un]  compare hashes.tsv files (rc=0 pass, rc=1 fail)
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "fcap.h"
#include "fcap_msaa.h"
#include "fcap_cmp.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, ...)                                                     \
  do {                                                                       \
    if (cond) {                                                              \
      g_pass++;                                                              \
    } else {                                                                 \
      g_fail++;                                                              \
      fprintf(stderr, "FAIL [%s:%d]: ", __FILE__, __LINE__);                 \
      fprintf(stderr, __VA_ARGS__);                                          \
      fprintf(stderr, "\n");                                                 \
    }                                                                        \
  } while (0)

// Temp directory helpers

static int makeTempDir(char out[PATH_MAX]) {
  int n = snprintf(out, PATH_MAX, "/tmp/test_fcap_%ld_XXXXXX", (long)getpid());
  if (n <= 0 || (size_t)n >= PATH_MAX) return 0;
  return mkdtemp(out) != NULL;
}

static void removeCaptureFiles(const char *dir) {
  if (!dir || strncmp(dir, "/tmp/test_fcap_", 15) != 0) return;
  DIR *dp = opendir(dir);
  if (dp) {
    struct dirent *de;
    char p[PATH_MAX];
    while ((de = readdir(dp)) != NULL) {
      if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
      int n = snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
      if (n > 0 && (size_t)n < sizeof(p)) unlink(p);
    }
    closedir(dp);
  }
  rmdir(dir);
}

static int countTmpFiles(const char *dir) {
  DIR *dp = opendir(dir);
  if (!dp) return -1;
  int cnt = 0;
  struct dirent *de;
  while ((de = readdir(dp)) != NULL) {
    if (strstr(de->d_name, ".tmp") != NULL) cnt++;
  }
  closedir(dp);
  return cnt;
}

static int fileExists(const char *dir, const char *name) {
  char p[PATH_MAX];
  int n = snprintf(p, sizeof(p), "%s/%s", dir, name);
  if (n <= 0 || (size_t)n >= sizeof(p)) return 0;
  struct stat st;
  return stat(p, &st) == 0;
}

static int writeRawFile(const char *dir, const char *name, const void *buf, size_t len) {
  char p[PATH_MAX];
  int n = snprintf(p, sizeof(p), "%s/%s", dir, name);
  if (n <= 0 || (size_t)n >= sizeof(p)) return 0;
  int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return 0;
  ssize_t w = len ? write(fd, buf, len) : 0;
  close(fd);
  return w == (ssize_t)len;
}

static int readRawFile(const char *dir, const char *name, uint8_t **out_buf, size_t *out_len) {
  char p[PATH_MAX];
  int n = snprintf(p, sizeof(p), "%s/%s", dir, name);
  if (n <= 0 || (size_t)n >= sizeof(p)) return 0;
  int fd = open(p, O_RDONLY);
  if (fd < 0) return 0;
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size < 0) { close(fd); return 0; }
  size_t sz = (size_t)st.st_size;
  uint8_t *buf = (uint8_t *)malloc(sz ? sz : 1);
  if (!buf) { close(fd); return 0; }
  size_t got = 0;
  while (got < sz) {
    ssize_t r = read(fd, buf + got, sz - got);
    if (r <= 0) { free(buf); close(fd); return 0; }
    got += (size_t)r;
  }
  close(fd);
  *out_buf = buf;
  *out_len = sz;
  return 1;
}

static int copyCaptureDir(const char *src, const char *dst) {
  static const char *const FILES[] = {"fcap.bin", "pages.bin", "textures.bin", "blobs.bin", "SHA256SUMS"};
  for (size_t i = 0; i < sizeof(FILES) / sizeof(FILES[0]); i++) {
    uint8_t *buf = NULL;
    size_t len = 0;
    if (!readRawFile(src, FILES[i], &buf, &len)) return 0;
    int ok = writeRawFile(dst, FILES[i], buf, len);
    free(buf);
    if (!ok) return 0;
  }
  return 1;
}

static void putLE32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

// Helper to build a rich valid v2 capture directory

// A 256x256 R8G8B8A8 2D twin in tile mode 9 with one CMASK range.
static FcapTwinRec sampleTwin(void) {
  FcapTwinRec t;
  memset(&t, 0, sizeof(t));
  t.handle = 5; t.stencil_handle = 0; t.va = 0x200010000ull; t.bytes = 0x48000ull;
  t.format = 28; t.mode = 9; t.dim = 3; t.width = 256; t.height = 256; t.depth = 1; t.levels = 9; t.slices = 1;
  t.samples = 1; t.planes = 1; t.nmeta = 1; t.family = 0; t.plane0_e = 2; t.plane0_block = 1;
  t.plane_at[0] = 0; t.plane_bytes[0] = 0x40000ull; t.meta_at[0] = 0x40000ull; t.meta_bytes[0] = 0x2000ull;
  t.flags = FCAP_TWIN_FLAG_WRITABLE | FCAP_TWIN_FLAG_OPAQUE | FCAP_TWIN_FLAG_IN_FRAME;
  t.usage = 5; t.sparse_first_tail = UINT32_MAX; t.ntex = 2; t.nslots = 5;
  t.parts_cpu = 3; t.parts_gpu = 11; t.parts_both = 4; t.parts_stale = 1; t.parts_meta = 1;
  return t;
}

static int writeSampleCapture(const char *dir, FcapHeader *out_hdr, FcapEndRec *out_end) {
  FcapErr err;
  memset(&err, 0, sizeof(err));
  FcapHeader hdr;
  fcapHeaderInitDefault(&hdr, 5, 65536, 512, 6778, "git:27034fb-test", "arm64-macOS-26.4");
  hdr.capture_flags = FCAP_FLAG_HAS_ANCHORS | FCAP_FLAG_HAS_RDNA_BLOBS | FCAP_FLAG_HAS_TWINS;

  FcapWriter *w = fcapWriterOpen(dir, &hdr, &err);
  if (!w) {
    fprintf(stderr, "writeSampleCapture: open failed: %s\n", err.what);
    return 0;
  }

  // 1. Queue types
  FcapQueueTypeRec qt0 = {.queue = 0, .queue_type = EXEC_QUEUE_DIRECT};
  FcapQueueTypeRec qt1 = {.queue = 1, .queue_type = EXEC_QUEUE_COMPUTE};
  FcapQueueTypeRec qt2 = {.queue = 2, .queue_type = EXEC_QUEUE_COPY};
  if (fcapWriteQueueType(w, &qt0, &err) != FCAP_OK ||
      fcapWriteQueueType(w, &qt1, &err) != FCAP_OK ||
      fcapWriteQueueType(w, &qt2, &err) != FCAP_OK) {
    fcapWriterAbort(w);
    return 0;
  }

  // 2. Guest pages (1 non-zero page + 1 aliased reference + 1 all-zero page)
  uint8_t *page = (uint8_t *)malloc(MEM_PAGE);
  if (!page) { fcapWriterAbort(w); return 0; }
  for (size_t i = 0; i < MEM_PAGE; i++) page[i] = (uint8_t)((i * 37u + 13u) & 0xffu);
  uint64_t page_off = 0;
  if (fcapWriterAppendPage(w, page, &page_off, &err) != FCAP_OK) {
    free(page); fcapWriterAbort(w); return 0;
  }
  free(page);

  FcapPageEntry entries[3] = {
      {.phys_id = 10, .is_zero = 0, .data_offset = page_off},
      {.phys_id = 11, .is_zero = 1, .data_offset = 0},
      {.phys_id = 10, .is_zero = 0, .data_offset = page_off}, // aliased VA -> same phys_id
  };
  FcapPageRunRec pr = {.va_base = 0x8600000000ull, .count = 3, .entries = entries};
  if (fcapWritePageRun(w, &pr, &err) != FCAP_OK) { fcapWriterAbort(w); return 0; }

  // 3. Texture + subresource + view
  FcapTextureRec tex = {
      .handle = 42, .format = 70, .type = 2, .width = 4, .height = 4,
      .depth = 1, .levels = 1, .slices = 1, .samples = 1, .usage = 5,
      .flags = FCAP_TEX_FLAG_LAZY,
  };
  if (fcapWriteTexture(w, &tex, &err) != FCAP_OK) { fcapWriterAbort(w); return 0; }

  uint8_t tex_pixels[64];
  for (size_t i = 0; i < sizeof(tex_pixels); i++) tex_pixels[i] = (uint8_t)(i ^ 0x5au);
  uint64_t tex_off = 0;
  FcapHash tex_sha;
  if (fcapWriterAppendTexSub(w, tex_pixels, sizeof(tex_pixels), &tex_off, &tex_sha, &err) != FCAP_OK) {
    fcapWriterAbort(w); return 0;
  }
  FcapTexSubRec ts = {
      .handle = 42, .level = 0, .slice = 0, .plane = 0,
      .width = 4, .height = 4, .depth = 1,
      .row_bytes = 16, .data_offset = tex_off, .data_bytes = sizeof(tex_pixels),
      .sha256 = tex_sha,
  };
  if (fcapWriteTexSub(w, &ts, &err) != FCAP_OK) { fcapWriterAbort(w); return 0; }

  FcapTexViewRec tv = {
      .handle = 43, .parent = 42, .format = 71, .type = 2,
      .level = 0, .levels = 1, .slice = 0, .slices = 1,
  };
  if (fcapWriteTexView(w, &tv, &err) != FCAP_OK) { fcapWriterAbort(w); return 0; }

  // 4. Pipeline with metallib + RDNA2 blobs
  const char lib_blob[]  = "MTLB_FAKE_METALLIB_BYTES_0123456789";
  const char rdna_blob[] = "RDNA2_SHADER_ISA_PAYLOAD_ABCDEF";
  uint64_t lib_off = 0, rdna_off = 0;
  FcapHash lib_sha, rdna_sha;
  if (fcapWriterAppendBlob(w, lib_blob, sizeof(lib_blob), &lib_off, &lib_sha, &err) != FCAP_OK ||
      fcapWriterAppendBlob(w, rdna_blob, sizeof(rdna_blob), &rdna_off, &rdna_sha, &err) != FCAP_OK) {
    fcapWriterAbort(w); return 0;
  }
  FcapPipelineRec pipe;
  memset(&pipe, 0, sizeof(pipe));
  pipe.handle = 7;
  pipe.key32 = 0x12345678u;
  for (int i = 0; i < 32; i++) pipe.key[i] = (uint8_t)(i + 1);
  pipe.simd = 32;
  pipe.group[0] = 8; pipe.group[1] = 8; pipe.group[2] = 1;
  pipe.guest_group[0] = 64; pipe.guest_group[1] = 1; pipe.guest_group[2] = 1;
  pipe.targets = 1;
  pipe.format[0] = 70;
  pipe.depth_format = 252;
  pipe.samples = 1;
  pipe.write_mask[0] = 0xfu;
  pipe.strip_cut = 1;
  pipe.stage[2].lib_offset  = lib_off;
  pipe.stage[2].lib_bytes   = sizeof(lib_blob);
  pipe.stage[2].lib_sha256  = lib_sha;
  pipe.stage[2].rdna_offset = rdna_off;
  pipe.stage[2].rdna_bytes  = sizeof(rdna_blob);
  pipe.stage[2].rdna_sha256 = rdna_sha;
  snprintf(pipe.stage[2].name, sizeof(pipe.stage[2].name), "cs_main");
  if (fcapWritePipeline(w, &pipe, &err) != FCAP_OK) { fcapWriterAbort(w); return 0; }

  // 5. View row + Sampler row (row 270 > legacy 256 limit)
  FcapViewRowRec vr = {.row = 12, .generation = 3, .read_handle = 42, .write_handle = 43,
                       .word1 = 0x11223344u, .word3 = 0x55667788u};
  FcapSamplerRowRec sr = {.row = 270, .w = {0x1111u, 0x2222u, 0x3333u, 0x4444u}};
  if (fcapWriteViewRow(w, &vr, &err) != FCAP_OK ||
      fcapWriteSamplerRow(w, &sr, &err) != FCAP_OK) {
    fcapWriterAbort(w); return 0;
  }

  // 6. All 8 FcapItemKind records
  ExecOp ops[2] = {{.op = EXEC_OP_PASS, .at = 0}, {.op = EXEC_OP_DISPATCH, .at = 0}};
  ExecPass pass;
  memset(&pass, 0, sizeof(pass));
  pass.color[0].texture = 42;
  pass.color[0].load = EXEC_CLEAR;
  pass.color[0].clear[0] = -0.0f; // verify bit-exact float preservation
  pass.color[0].clear[1] = 0.5f;
  pass.color[0].clear[2] = 0.25f;
  pass.color[0].clear[3] = 1.0f;
  pass.width = 4; pass.height = 4; pass.layers = 1; pass.first_draw = 0; pass.draws = 1;
  ExecDraw draw;
  memset(&draw, 0, sizeof(draw));
  draw.pipeline = 7; draw.flags = EXEC_DRAW_INDEXED | EXEC_DRAW_INDIRECT;
  draw.count[0] = 3; draw.instances = 1; draw.args_va = 0x8600001000ull; draw.args_stride = 20; draw.args_max = 1;
  ExecDispatch disp = {.pipeline = 7, .flags = 0, .bind = 0, .count = {4, 2, 1}, .launch = {1, 2},
                       .args_va = 0, .args_stride = 0, .args_max = 0};
  ExecCopy copy;
  memset(&copy, 0, sizeof(copy));
  copy.kind = EXEC_COPY_MEMORY; copy.from_va = 0x8600000000ull; copy.to_va = 0x8600010000ull; copy.bytes = 256;
  ExecClear clr;
  memset(&clr, 0, sizeof(clr));
  clr.texture = 42; clr.words[0] = 0xdeadbeefu; clr.rects = 1;
  ExecRect rect = {.left = 0, .top = 0, .right = 4, .bottom = 4};
  ExecBarrier bar = {.after = EXEC_STAGE_PIXEL | EXEC_BARRIER_WAR_ONLY,
                     .before = EXEC_STAGE_COMPUTE, .first_page = 12, .end_page = 15};
  ExecLabel lbl = {.va = 0x8600002000ull, .value = 99, .bytes = 8, .clock = 0};
  ExecResolve resv = {.first = 0, .count = 1, .to_va = 0x8600003000ull, .binary = 1, .inside = 0};
  ExecMap map = {.va = 0x8600020000ull, .first_page = 0, .pages = 1};
  uint32_t plist[1] = {10};
  ExecRaster rast;
  memset(&rast, 0, sizeof(rast));
  rast.viewport[2] = 4.0f; rast.viewport[3] = 4.0f; rast.viewport[5] = 1.0f;
  rast.scissor[2] = 4; rast.scissor[3] = 4; rast.cull = 1; rast.topology = 4;
  rast.shading_rate[0] = 1; rast.shading_rate[1] = 1;
  ExecBind bind;
  memset(&bind, 0, sizeof(bind));
  bind.geometry.user_at = 0; bind.geometry.user_words = 4;
  bind.view_heap = 0x8600004000ull; bind.nviews = 64; bind.nsamplers = 16;
  uint8_t upload[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
  ExecBuildAS bas;
  memset(&bas, 0, sizeof(bas));
  bas.dst_va = 0x8600080000ull; bas.type = EXEC_RT_TYPE_BLAS; bas.flags = EXEC_RT_BUILD_PREFER_FAST_TRACE;
  bas.first_geom = 0; bas.geom_count = 1;
  ExecCopyAS cas = {.dst_va = 0x8600090000ull, .src_va = 0x8600080000ull, .mode = EXEC_RT_COPY_CLONE, .pad = 0};
  ExecRtGeom rtg;
  memset(&rtg, 0, sizeof(rtg));
  rtg.vertex_va = 0x8600005000ull; rtg.vertex_stride = 12; rtg.vertex_count = 3; rtg.vertex_format = 6;

  FcapItemRec it_sub;
  memset(&it_sub, 0, sizeof(it_sub));
  it_sub.kind = FCAP_ITEM_SUBMIT;
  it_sub.id = (FcapOpId){.queue = 0, .submission = 1, .list_ord = 0, .op_ord = 0};
  it_sub.u.submit.flags = EXEC_ORDER_TOTAL;
  it_sub.u.submit.nops = 2;          it_sub.u.submit.ops = ops;
  it_sub.u.submit.npasses = 1;       it_sub.u.submit.passes = &pass;
  it_sub.u.submit.ndraws = 1;        it_sub.u.submit.draws = &draw;
  it_sub.u.submit.ndispatches = 1;   it_sub.u.submit.dispatches = &disp;
  it_sub.u.submit.ncopies = 1;       it_sub.u.submit.copies = &copy;
  it_sub.u.submit.nclears = 1;       it_sub.u.submit.clears = &clr;
  it_sub.u.submit.nrects = 1;        it_sub.u.submit.rects = &rect;
  it_sub.u.submit.nbarriers = 1;     it_sub.u.submit.barriers = &bar;
  it_sub.u.submit.nlabels = 1;       it_sub.u.submit.labels = &lbl;
  it_sub.u.submit.nresolves = 1;     it_sub.u.submit.resolves = &resv;
  it_sub.u.submit.nmaps = 1;         it_sub.u.submit.maps = &map;
  it_sub.u.submit.npage_list = 1;    it_sub.u.submit.page_list = plist;
  it_sub.u.submit.nrasters = 1;      it_sub.u.submit.rasters = &rast;
  it_sub.u.submit.nbinds = 1;        it_sub.u.submit.binds = &bind;
  it_sub.u.submit.upload_bytes = 16; it_sub.u.submit.upload = upload;
  it_sub.u.submit.nbuild_as = 1;     it_sub.u.submit.build_as = &bas;
  it_sub.u.submit.ncopy_as = 1;      it_sub.u.submit.copy_as = &cas;
  it_sub.u.submit.nrt_geoms = 1;     it_sub.u.submit.rt_geoms = &rtg;

  // Map-only submission on HEAD map lane 15 (FCAP_QUEUE_MAPS, even though hdr.queues == 5)
  ExecOp map_only_op = {.op = EXEC_OP_MAP, .at = 0};
  FcapItemRec it_map_sub;
  memset(&it_map_sub, 0, sizeof(it_map_sub));
  it_map_sub.kind = FCAP_ITEM_SUBMIT;
  it_map_sub.id = (FcapOpId){.queue = FCAP_QUEUE_MAPS, .submission = 1, .list_ord = 0, .op_ord = 0};
  it_map_sub.u.submit.nops = 1;      it_map_sub.u.submit.ops = &map_only_op;
  it_map_sub.u.submit.nmaps = 1;     it_map_sub.u.submit.maps = &map;
  it_map_sub.u.submit.npage_list = 1; it_map_sub.u.submit.page_list = plist;

  GpuConvertJob cjob;
  memset(&cjob, 0, sizeof(cjob));
  cjob.src_kind = GPU_CONV_SRC_LANE_PARTIAL;
  cjob.kernel = 2; cjob.texture = 42; cjob.va = 0x8600000000ull; cjob.bytes = 64; cjob.param[0] = 4;
  // Conversion on HEAD conversion lane 16 (FCAP_QUEUE_LANE, even though hdr.queues == 5)
  FcapItemRec it_conv = {.kind = FCAP_ITEM_CONVERT, .id = {FCAP_QUEUE_LANE, 2, 0, 0},
                         .u.convert = {.njobs = 1, .jobs = &cjob}};
  FcapItemRec it_sig  = {.kind = FCAP_ITEM_SIGNAL, .id = {0, 3, 0, 0},
                         .u.fence = {.fence_id = 1, .value = 100, .initial_cell = 99}};
  FcapItemRec it_wait = {.kind = FCAP_ITEM_WAIT, .id = {1, 1, 0, 0},
                         .u.fence = {.fence_id = 1, .value = 100, .initial_cell = 99}};
  FcapItemRec it_wlbl = {.kind = FCAP_ITEM_WAIT_LABEL, .id = {1, 2, 0, 0},
                         .u.wait_label = {.va = 0x8600002000ull, .mask = 0xffu, .value = 99,
                                          .bytes = 8, .cmp = EXEC_CMP_GE}};
  FcapItemRec it_pres = {.kind = FCAP_ITEM_PRESENT, .id = {0, 4, 0, 0},
                         .u.present = {.image_handle = 42, .src = {0, 0, 4, 4},
                                       .interval_us = 16667, .token = 777}};
  FcapItemRec it_pp   = {.kind = FCAP_ITEM_PRESENT_PLANES, .id = {0, 5, 0, 0},
                         .u.present_planes = {.plane0 = 42, .plane1 = 43, .frame_no = 6778, .p2_flags = 1u}};
  FcapItemRec it_map  = {.kind = FCAP_ITEM_MAP, .id = {FCAP_QUEUE_MAPS, 2, 0, 0},
                         .u.map_op = {.nmaps = 1, .npage_list = 1, .maps = &map, .page_list = plist}};

  const FcapItemRec *items[] = {&it_sub, &it_map_sub, &it_conv, &it_sig,
                                &it_wait, &it_wlbl, &it_pres, &it_pp, &it_map};
  for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
    if (fcapWriteItem(w, items[i], &err) != FCAP_OK) { fcapWriterAbort(w); return 0; }
  }

  // 7. Live anchor + unchecked record
  FcapAnchorRec anc;
  memset(&anc, 0, sizeof(anc));
  anc.kind = FCAP_ANCHOR_PRESENT;
  anc.op_id = (FcapOpId){.queue = 0, .submission = 4, .list_ord = 0, .op_ord = 0};
  anc.slot = -1;
  anc.resource_id = 42;
  anc.width = 4; anc.height = 4; anc.format = 70;
  anc.bytes = sizeof(tex_pixels);
  anc.sha256 = tex_sha;
  snprintf(anc.name, sizeof(anc.name), "present_final");
  if (fcapWriteAnchor(w, &anc, &err) != FCAP_OK) { fcapWriterAbort(w); return 0; }

  FcapUncheckedRec unc;
  memset(&unc, 0, sizeof(unc));
  unc.op_id = (FcapOpId){.queue = 0, .submission = 1, .list_ord = 0, .op_ord = 0};
  snprintf(unc.resource_kind, sizeof(unc.resource_kind), "color");
  snprintf(unc.resource_id, sizeof(unc.resource_id), "tex:99");
  snprintf(unc.sub_id, sizeof(unc.sub_id), "slot1");
  snprintf(unc.reason, sizeof(unc.reason), "msaa_4x_unresolved_in_capture");
  if (fcapWriteUnchecked(w, &unc, &err) != FCAP_OK) { fcapWriterAbort(w); return 0; }
  FcapTwinRec twin = sampleTwin();
  if (fcapWriteTwin(w, &twin, &err) != FCAP_OK) { fcapWriterAbort(w); return 0; }

  FcapEndRec end;
  if (fcapWriterClose(w, &end, &err) != FCAP_OK) {
    fprintf(stderr, "writeSampleCapture: close failed: %s\n", err.what);
    return 0;
  }
  if (out_hdr) *out_hdr = hdr;
  if (out_end) *out_end = end;
  return 1;
}

// Test 1: hash and OpId primitives (including odd-length tail-byte sensitivity)

static void testPrimitives(void) {
  FcapHash h_empty, h_abc, h_parsed;
  char hex[65];

  fcapHashBytes("", 0, &h_empty);
  fcapHashHex(&h_empty, hex);
  CHECK(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0,
        "empty SHA-256 mismatch: %s", hex);

  fcapHashBytes("abc", 3, &h_abc);
  fcapHashHex(&h_abc, hex);
  CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0,
        "abc SHA-256 mismatch: %s", hex);
  CHECK(fcapHashParseHex(hex, 64, &h_parsed) && fcapHashEqual(&h_abc, &h_parsed),
        "fcapHashParseHex round-trip failed");
  CHECK(!fcapHashParseHex("zzzz", 4, &h_parsed), "short hex must fail");

  // Tail-byte sensitivity on an odd-length 19-byte buffer.
  uint8_t buf_a[19], buf_b[19];
  for (size_t i = 0; i < sizeof(buf_a); i++) buf_a[i] = (uint8_t)(i + 1);
  memcpy(buf_b, buf_a, sizeof(buf_a));
  buf_b[18] ^= 0x01u; // flip 1 bit in the very last trailing byte
  FcapHash ha, hb;
  fcapHashBytes(buf_a, sizeof(buf_a), &ha);
  fcapHashBytes(buf_b, sizeof(buf_b), &hb);
  CHECK(!fcapHashEqual(&ha, &hb), "trailing byte #18 mutation MUST change hash");

  // OpId round-trip and strict rejection
  FcapOpId id = {.queue = 3, .submission = 1234567890123ull, .list_ord = 7, .op_ord = 42};
  FcapOpId parsed;
  char s[64];
  CHECK(fcapOpIdFormat(&id, s, sizeof(s)), "op_id format failed");
  CHECK(strcmp(s, "q3:s1234567890123:l7:o42") == 0, "op_id string unexpected: %s", s);
  CHECK(fcapOpIdParse(s, &parsed) && fcapOpIdEqual(&id, &parsed), "op_id parse round-trip failed");
  CHECK(!fcapOpIdParse("q3:s1:l0:o0x", &parsed), "trailing garbage in op_id must fail");
  CHECK(!fcapOpIdParse("q-1:s1:l0:o0", &parsed), "negative queue in op_id must fail");
  CHECK(!fcapOpIdParse("*", &parsed), "wildcard op_id must fail");
  CHECK(!fcapOpIdParse("q4294967296:s1:l0:o0", &parsed), "u32 overflow queue must fail");
}

// Test 2: Full v2 capture round-trip & abort cleanup

static void testCaptureRoundTrip(void) {
  char dir[PATH_MAX];
  dir[0] = '\0';
  int ok_dir = makeTempDir(dir);
  CHECK(ok_dir, "makeTempDir failed");
  if (!ok_dir) return;

  // Test fcapWriterAbort cleans up unique .tmp.<pid>.<nonce> files without publishing fcap.bin.
  FcapHeader hdr_ab;
  fcapHeaderInitDefault(&hdr_ab, 2, 1024, 512, 1, "ab", "m");
  FcapErr err;
  memset(&err, 0, sizeof(err));
  FcapWriter *wab = fcapWriterOpen(dir, &hdr_ab, &err);
  CHECK(wab != NULL, "abort test writer open failed: %s", err.what);
  if (wab) fcapWriterAbort(wab);
  CHECK(!fileExists(dir, "fcap.bin") && countTmpFiles(dir) == 0,
        "fcapWriterAbort left files behind (tmp_count=%d)", countTmpFiles(dir));

  FcapHeader hdr_w;
  FcapEndRec end_w;
  int ok_cap = writeSampleCapture(dir, &hdr_w, &end_w);
  CHECK(ok_cap, "writeSampleCapture failed");
  if (!ok_cap) { removeCaptureFiles(dir); return; }

  CHECK(fileExists(dir, "fcap.bin") && fileExists(dir, "pages.bin") &&
        fileExists(dir, "textures.bin") && fileExists(dir, "blobs.bin") &&
        fileExists(dir, "SHA256SUMS"), "missing capture files after close");
  CHECK(countTmpFiles(dir) == 0, "temp files leaked after close (%d)", countTmpFiles(dir));

  // Verify opening & aborting a second writer in the same dir does not damage the published capture.
  FcapWriter *wab2 = fcapWriterOpen(dir, &hdr_ab, &err);
  CHECK(wab2 != NULL, "concurrent-dir abort writer open failed: %s", err.what);
  if (wab2) fcapWriterAbort(wab2);
  CHECK(countTmpFiles(dir) == 0, "second abort leaked temp files");

  FcapHeader hdr_v;
  FcapEndRec end_v;
  FcapStatus vst = fcapVerifyDir(dir, &hdr_v, &end_v, &err);
  CHECK(vst == FCAP_OK, "fcapVerifyDir failed: %s (%s)", fcapStatusName(vst), err.what);
  if (vst == FCAP_OK) {
    CHECK(hdr_v.frame_number == 6778 && hdr_v.abi_raw_sampler_rows == XN_RAW_SAMPLER_ROWS,
          "verified header mismatch");
    CHECK(end_v.total_records == end_w.total_records &&
          fcapHashEqual(&end_v.stream_sha256, &end_w.stream_sha256),
          "verified end record mismatch");
  }

  // Stream & decode every record and check key fields + aux reads.
  FcapReader *r = fcapReaderOpen(dir, &err);
  CHECK(r != NULL, "fcapReaderOpen failed: %s", err.what);
  if (r) fcapReaderWantTwins(r, 1);
  if (r) {
    uint32_t seen_types_mask = 0;
    uint32_t item_kinds_mask = 0;
    for (;;) {
      uint32_t rt = 0;
      uint8_t *payload = NULL;
      size_t plen = 0;
      int eof = 0;
      FcapStatus st = fcapReaderNextRaw(r, &rt, &payload, &plen, &eof, &err);
      CHECK(st == FCAP_OK, "fcapReaderNextRaw failed: %s (%s)", fcapStatusName(st), err.what);
      if (st != FCAP_OK || eof) { free(payload); break; }
      seen_types_mask |= (1u << rt);

      if (rt == FCAP_REC_PAGE_RUN) {
        FcapPageRunRec pr;
        FcapStatus dst = fcapDecodePageRun(payload, plen, &pr, &err);
        CHECK(dst == FCAP_OK, "decode page_run failed: %s", err.what);
        if (dst == FCAP_OK) {
          CHECK(pr.count == 3 && pr.entries && pr.entries[0].phys_id == 10 &&
                pr.entries[1].is_zero == 1 && pr.entries[2].phys_id == 10, "page_run fields mismatch");
          uint8_t *pbuf = (uint8_t *)malloc(MEM_PAGE);
          if (pbuf && pr.count >= 1) {
            FcapStatus rst = fcapReaderReadAux(r, "pages.bin", pr.entries[0].data_offset, MEM_PAGE,
                                               NULL, pbuf, &err);
            CHECK(rst == FCAP_OK, "readAux pages.bin failed: %s", err.what);
            if (rst == FCAP_OK) {
              CHECK(pbuf[0] == 13 && pbuf[MEM_PAGE - 1] == (uint8_t)(((MEM_PAGE - 1) * 37u + 13u) & 0xffu),
                    "page_run page data mismatch");
            }
          }
          free(pbuf);
          free(pr.entries);
        }
      } else if (rt == FCAP_REC_TEX_SUB) {
        FcapTexSubRec ts;
        FcapStatus dst = fcapDecodeTexSub(payload, plen, &ts, &err);
        CHECK(dst == FCAP_OK, "decode tex_sub failed: %s", err.what);
        if (dst == FCAP_OK && ts.data_bytes == 64) {
          uint8_t tbuf[64];
          CHECK(fcapReaderReadAux(r, "textures.bin", ts.data_offset, (size_t)ts.data_bytes,
                                  &ts.sha256, tbuf, &err) == FCAP_OK,
                "readAux textures.bin verified read failed: %s", err.what);
          // Negative aux checks: wrong checksum, out-of-bounds, path traversal
          FcapHash bad_sha = ts.sha256;
          bad_sha.b[31] ^= 1u;
          CHECK(fcapReaderReadAux(r, "textures.bin", ts.data_offset, (size_t)ts.data_bytes,
                                  &bad_sha, tbuf, &err) == FCAP_E_CHECKSUM,
                "bad aux sha256 must fail with FCAP_E_CHECKSUM");
          CHECK(fcapReaderReadAux(r, "textures.bin", ts.data_offset + 1, (size_t)ts.data_bytes,
                                  NULL, tbuf, &err) == FCAP_E_TRUNCATED,
                "OOB aux read must fail with FCAP_E_TRUNCATED");
          CHECK(fcapReaderReadAux(r, "../fcap.bin", 0, 4, NULL, tbuf, &err) == FCAP_E_BAD_ARG,
                "path traversal in readAux must fail with FCAP_E_BAD_ARG");
        }
      } else if (rt == FCAP_REC_PIPELINE) {
        FcapPipelineRec p;
        FcapStatus dst = fcapDecodePipeline(payload, plen, &p, &err);
        CHECK(dst == FCAP_OK, "decode pipeline failed: %s", err.what);
        if (dst == FCAP_OK) {
          CHECK(p.handle == 7 && p.key32 == 0x12345678u && strcmp(p.stage[2].name, "cs_main") == 0,
                "pipeline metadata mismatch");
          uint8_t bbuf[64];
          if (p.stage[2].rdna_bytes <= sizeof(bbuf)) {
            CHECK(fcapReaderReadAux(r, "blobs.bin", p.stage[2].rdna_offset, (size_t)p.stage[2].rdna_bytes,
                                    &p.stage[2].rdna_sha256, bbuf, &err) == FCAP_OK,
                  "readAux blobs.bin rdna failed: %s", err.what);
          }
        }
      } else if (rt == FCAP_REC_TWIN) {
        FcapTwinRec tw, want = sampleTwin();
        FcapStatus dst = fcapDecodeTwin(payload, plen, &tw, &err);
        CHECK(dst == FCAP_OK, "decode twin failed: %s", err.what);
        CHECK(dst == FCAP_OK && memcmp(&tw, &want, sizeof(tw)) == 0, "twin record round-trip mismatch");
      } else if (rt == FCAP_REC_SAMPLER_ROW) {
        FcapSamplerRowRec sr;
        FcapStatus dst = fcapDecodeSamplerRow(payload, plen, &sr, &err);
        CHECK(dst == FCAP_OK, "decode sampler_row failed: %s", err.what);
        if (dst == FCAP_OK) CHECK(sr.row == 270 && sr.w[3] == 0x4444u, "sampler_row > 256 mismatch");
      } else if (rt == FCAP_REC_ITEM) {
        FcapItemRec it;
        FcapStatus dst = fcapDecodeItem(payload, plen, &it, &err);
        CHECK(dst == FCAP_OK, "decode item failed: %s", err.what);
        if (dst == FCAP_OK) {
          if (it.kind == FCAP_ITEM_CONVERT)
            CHECK(it.u.convert.njobs == 1 && it.u.convert.jobs[0].src_kind == GPU_CONV_SRC_LANE_PARTIAL &&
                  it.u.convert.jobs[0].to_title == 0, "conversion source or direction lost");
          item_kinds_mask |= (1u << (uint32_t)it.kind);
          if (it.kind == FCAP_ITEM_SUBMIT && it.u.submit.npasses == 1) {
            ExecStream sv = fcapStreamView(&it.u.submit);
            CHECK(sv.version == EXEC_VERSION && sv.nops == 2 && sv.nbuild_as == 1 &&
                  sv.ncopy_as == 1 && sv.nrt_geoms == 1 && sv.upload_bytes == 16,
                  "fcapStreamView mismatch");
            CHECK(sv.nbarriers == 1 && sv.barriers[0].after == EXEC_STAGE_PIXEL &&
                  sv.barriers[0].before == EXEC_STAGE_COMPUTE &&
                  !sv.barriers[0].first_page && !sv.barriers[0].end_page,
                  "live barrier scope leaked into replay");
            // Check -0.0f bit-exact round-trip
            uint32_t bits = 0;
            memcpy(&bits, &sv.passes[0].color[0].clear[0], 4);
            CHECK(bits == 0x80000000u, "-0.0f bit pattern not preserved: 0x%08x", bits);
          }
          if (it.kind == FCAP_ITEM_PRESENT_PLANES) {
            CHECK(it.u.present_planes.plane0 == 42u && it.u.present_planes.plane1 == 43u &&
                  it.u.present_planes.frame_no == 6778ull && it.u.present_planes.p2_flags == 1u,
                  "present_planes round-trip incl. p2_flags mismatch");
          }
          fcapItemFree(&it);
        }
      }
      free(payload);
    }
    fcapReaderClose(r);
    CHECK(seen_types_mask == ((1u << (FCAP_REC_MAX_KNOWN + 1u)) - 2u),
          "expected all 13 record types, got mask=0x%x", seen_types_mask);
    CHECK(item_kinds_mask == 0x1feu, "expected all 8 item kinds, got mask=0x%x", item_kinds_mask);
  }

  removeCaptureFiles(dir);
}

// Twin placement records: compatibility and negative controls

static void testTwinRecordCompat(void) {
  FcapErr err;
  memset(&err, 0, sizeof(err));
  char dir[PATH_MAX];
  if (!makeTempDir(dir)) { CHECK(0, "makeTempDir twin failed"); return; }
  CHECK(writeSampleCapture(dir, NULL, NULL), "writeSampleCapture twin failed");

  // 1. A reader that does not ask for twins never sees them, and still verifies the stream to END.
  FcapReader *r = fcapReaderOpen(dir, &err);
  CHECK(r != NULL, "open failed: %s", err.what);
  if (r) {
    CHECK((fcapReaderHeader(r)->capture_flags & FCAP_FLAG_HAS_TWINS) != 0, "HAS_TWINS flag not round-tripped");
    int saw_twin = 0, saw_end = 0;
    for (;;) {
      uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
      FcapStatus st = fcapReaderNextRaw(r, &rt, &pl, &pn, &eof, &err);
      CHECK(st == FCAP_OK, "default reader NextRaw failed: %s", err.what);
      if (st != FCAP_OK) { free(pl); break; }
      if (eof) { free(pl); break; }
      if (rt == FCAP_REC_TWIN) saw_twin = 1;
      if (rt == FCAP_REC_END) saw_end = 1;
      free(pl);
    }
    CHECK(!saw_twin && saw_end, "default reader must skip twins (saw=%d) and reach END (%d)", saw_twin, saw_end);
    fcapReaderClose(r);
  }
  removeCaptureFiles(dir);

  // 2. An older capture: record table without FCAP_REC_TWIN, no HAS_TWINS flag. It verifies, and a
  //    twin-aware reader simply sees no twin records. Writing a twin into it is refused.
  if (!makeTempDir(dir)) { CHECK(0, "makeTempDir old failed"); return; }
  FcapHeader h;
  fcapHeaderInitDefault(&h, 2, 1024, 512, 1, "old", "m");
  h.rec_table_count = 12; // FCAP_REC_QUEUE_TYPE .. FCAP_REC_END, without the twin record
  FcapWriter *w = fcapWriterOpen(dir, &h, &err);
  CHECK(w != NULL, "old writer open failed: %s", err.what);
  if (w) {
    FcapQueueTypeRec qt = {.queue = 0, .queue_type = EXEC_QUEUE_DIRECT};
    CHECK(fcapWriteQueueType(w, &qt, &err) == FCAP_OK, "old queue type");
    FcapTwinRec t = sampleTwin();
    CHECK(fcapWriteTwin(w, &t, &err) == FCAP_E_UNSUPPORTED_RECORD, "undeclared twin record must be refused");
    CHECK(fcapWriterClose(w, NULL, &err) == FCAP_OK, "old close: %s", err.what);
    FcapHeader vh;
    CHECK(fcapVerifyDir(dir, &vh, NULL, &err) == FCAP_OK, "old capture verify: %s", err.what);
    r = fcapReaderOpen(dir, &err);
    CHECK(r != NULL, "old open: %s", err.what);
    if (r) {
      fcapReaderWantTwins(r, 1);
      CHECK((fcapReaderHeader(r)->capture_flags & FCAP_FLAG_HAS_TWINS) == 0, "old capture must lack HAS_TWINS");
      int ntwin = 0;
      for (;;) {
        uint32_t rt = 0; uint8_t *pl = NULL; size_t pn = 0; int eof = 0;
        if (fcapReaderNextRaw(r, &rt, &pl, &pn, &eof, &err) != FCAP_OK || eof) { free(pl); break; }
        if (rt == FCAP_REC_TWIN) ntwin++;
        free(pl);
      }
      CHECK(ntwin == 0, "old capture yielded %d twin records", ntwin);
      fcapReaderClose(r);
    }
  }
  removeCaptureFiles(dir);

  // 3. Writer and decoder refuse malformed twins.
  if (!makeTempDir(dir)) { CHECK(0, "makeTempDir neg failed"); return; }
  fcapHeaderInitDefault(&h, 2, 1024, 512, 1, "neg", "m");
  w = fcapWriterOpen(dir, &h, &err);
  if (w) {
    FcapTwinRec t = sampleTwin();
    t.flags |= 1u << 30;
    CHECK(fcapWriteTwin(w, &t, &err) == FCAP_E_UNSUPPORTED, "unknown twin flag must be refused");
    t = sampleTwin(); t.planes = 3;
    CHECK(fcapWriteTwin(w, &t, &err) == FCAP_E_SYNTAX, "3 planes must be refused");
    t = sampleTwin(); t.meta_at[0] = t.bytes;
    CHECK(fcapWriteTwin(w, &t, &err) == FCAP_E_SYNTAX, "meta outside twin must be refused");
    t = sampleTwin(); t.plane_at[0] = UINT64_MAX;
    CHECK(fcapWriteTwin(w, &t, &err) == FCAP_E_SYNTAX, "wrapped plane range");
    t = sampleTwin(); t.meta_bytes[0] = UINT64_MAX;
    CHECK(fcapWriteTwin(w, &t, &err) == FCAP_E_SYNTAX, "wrapped metadata range");
    t = sampleTwin(); t.handle = 0;
    CHECK(fcapWriteTwin(w, &t, &err) == FCAP_E_SYNTAX, "handle 0 must be refused");
    fcapWriterAbort(w);
  } else {
    CHECK(0, "neg writer open failed: %s", err.what);
  }
  uint8_t shortp[8] = {0};
  FcapTwinRec dt;
  CHECK(fcapDecodeTwin(shortp, sizeof(shortp), &dt, &err) == FCAP_E_TRUNCATED, "short twin payload must fail");
  removeCaptureFiles(dir);
}

// Test 3: negative controls of the wire format

static void testFormatNegativeControls(void) {
  char base_dir[PATH_MAX], mut_dir[PATH_MAX];
  int ok_base = makeTempDir(base_dir);
  CHECK(ok_base, "makeTempDir base failed");
  if (!ok_base) return;
  int ok_cap = writeSampleCapture(base_dir, NULL, NULL);
  CHECK(ok_cap, "writeSampleCapture base failed");
  if (!ok_cap) { removeCaptureFiles(base_dir); return; }

  FcapErr err;
  memset(&err, 0, sizeof(err));

  // 1. Legacy format-1 capture directory (info.bin with version=1, sampler_rows=256)
  if (makeTempDir(mut_dir)) {
    uint8_t info1[16];
    putLE32(info1 + 0, 1u);
    putLE32(info1 + 4, 5u);
    putLE32(info1 + 8, 65536u);
    putLE32(info1 + 12, 256u);
    CHECK(writeRawFile(mut_dir, "info.bin", info1, sizeof(info1)), "write info.bin");
    CHECK(fcapReaderOpen(mut_dir, &err) == NULL && err.status == FCAP_E_OLD_FORMAT,
          "format-1 info.bin dir must return FCAP_E_OLD_FORMAT (got %s: %s)",
          fcapStatusName(err.status), err.what);
    // Renamed legacy info.bin -> fcap.bin
    CHECK(writeRawFile(mut_dir, "fcap.bin", info1, sizeof(info1)), "write renamed info.bin");
    CHECK(fcapReaderOpen(mut_dir, &err) == NULL && err.status == FCAP_E_OLD_FORMAT,
          "renamed format-1 fcap.bin must return FCAP_E_OLD_FORMAT (got %s)", fcapStatusName(err.status));
    // Bad magic
    const uint8_t bad_magic[16] = {'B','A','D','M','A','G','I','C', 16, 0, 0, 0, 2, 0, 0, 0};
    CHECK(writeRawFile(mut_dir, "fcap.bin", bad_magic, sizeof(bad_magic)), "write bad magic");
    CHECK(fcapReaderOpen(mut_dir, &err) == NULL && err.status == FCAP_E_MAGIC,
          "bad magic must return FCAP_E_MAGIC (got %s)", fcapStatusName(err.status));
    removeCaptureFiles(mut_dir);
  } else {
    CHECK(0, "makeTempDir mut failed");
  }

  // 2. Header validation negative controls (version 1, version 99, ABI mismatch, unknown flags/records)
  FcapHeader h;
  fcapHeaderInitDefault(&h, 5, 65536, 512, 1, "b", "m");
  h.format_version = 1;
  CHECK(fcapHeaderValidate(&h, &err) == FCAP_E_OLD_FORMAT, "header v1 must return OLD_FORMAT");
  fcapHeaderInitDefault(&h, 5, 65536, 512, 1, "b", "m");
  h.format_version = 99;
  CHECK(fcapHeaderValidate(&h, &err) == FCAP_E_VERSION, "header v99 must return VERSION");
  fcapHeaderInitDefault(&h, 5, 65536, 512, 1, "b", "m");
  h.abi_raw_sampler_rows = 256;
  CHECK(fcapHeaderValidate(&h, &err) == FCAP_E_ABI_MISMATCH, "sampler_rows ABI=256 must return ABI_MISMATCH");
  fcapHeaderInitDefault(&h, 5, 65536, 512, 1, "b", "m");
  h.abi_sizeof_exec_stream = (uint32_t)sizeof(ExecStream) - 8u;
  CHECK(fcapHeaderValidate(&h, &err) == FCAP_E_ABI_MISMATCH, "sizeof(ExecStream) mismatch must return ABI_MISMATCH");
  fcapHeaderInitDefault(&h, 5, 65536, 256, 1, "b", "m");
  CHECK(fcapHeaderValidate(&h, &err) == FCAP_E_ABI_MISMATCH, "sampler_rows=256 < 272 must return ABI_MISMATCH");
  fcapHeaderInitDefault(&h, 5, 65536, 512, 1, "b", "m");
  h.header_flags = 0x80u;
  CHECK(fcapHeaderValidate(&h, &err) == FCAP_E_UNSUPPORTED, "unknown header_flags must return UNSUPPORTED");
  fcapHeaderInitDefault(&h, 5, 65536, 512, 1, "b", "m");
  h.capture_flags = 1u << 15;
  CHECK(fcapHeaderValidate(&h, &err) == FCAP_E_UNSUPPORTED, "unknown capture_flags must return UNSUPPORTED");
  fcapHeaderInitDefault(&h, 5, 65536, 512, 1, "b", "m");
  h.rec_table[0].rec_type = 99;
  CHECK(fcapHeaderValidate(&h, &err) == FCAP_E_UNSUPPORTED_RECORD, "unknown rec_type in table must return UNSUPPORTED_RECORD");

  // 3. On-disk binary mutations of a valid capture:
  // 3a. Format version = 99 on disk -> FCAP_E_VERSION
  uint8_t *raw = NULL; size_t rlen = 0;
  size_t rec0_off = 0;
  if (makeTempDir(mut_dir) && copyCaptureDir(base_dir, mut_dir)) {
    if (readRawFile(mut_dir, "fcap.bin", &raw, &rlen) && rlen > 20) {
      putLE32(raw + 12, 99u); // format_version sits at offset 12 (after 8B magic + 4B header_len)
      CHECK(writeRawFile(mut_dir, "fcap.bin", raw, rlen), "write v99 fcap.bin");
      CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_VERSION,
            "on-disk v99 must fail with FCAP_E_VERSION (got %s)", fcapStatusName(err.status));
    } else {
      CHECK(0, "read fcap.bin 3a failed");
    }
    free(raw); raw = NULL;
    removeCaptureFiles(mut_dir);
  } else {
    CHECK(0, "copy mut_dir 3a failed");
  }

  // 3b. ABI mismatch on disk (abi_raw_sampler_rows = 256 at offset 12 + 4*4 = 28) -> FCAP_E_ABI_MISMATCH
  if (makeTempDir(mut_dir) && copyCaptureDir(base_dir, mut_dir)) {
    if (readRawFile(mut_dir, "fcap.bin", &raw, &rlen) && rlen > 36) {
      putLE32(raw + 28, 256u);
      CHECK(writeRawFile(mut_dir, "fcap.bin", raw, rlen), "write abi256 fcap.bin");
      CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_ABI_MISMATCH,
            "on-disk ABI 256 must fail with FCAP_E_ABI_MISMATCH (got %s)", fcapStatusName(err.status));
    } else {
      CHECK(0, "read fcap.bin 3b failed");
    }
    free(raw); raw = NULL;
    removeCaptureFiles(mut_dir);
  } else {
    CHECK(0, "copy mut_dir 3b failed");
  }

  // 3c. Truncated fcap.bin (missing FCAP_REC_END) -> FCAP_E_TRUNCATED
  if (makeTempDir(mut_dir) && copyCaptureDir(base_dir, mut_dir)) {
    if (readRawFile(mut_dir, "fcap.bin", &raw, &rlen) && rlen > 100) {
      CHECK(writeRawFile(mut_dir, "fcap.bin", raw, rlen - 40), "write truncated fcap.bin");
      CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_TRUNCATED,
            "truncated fcap.bin must fail with FCAP_E_TRUNCATED (got %s)", fcapStatusName(err.status));
    } else {
      CHECK(0, "read fcap.bin 3c failed");
    }
    free(raw); raw = NULL;
    removeCaptureFiles(mut_dir);
  } else {
    CHECK(0, "copy mut_dir 3c failed");
  }

  // 3d. Trailing bytes after FCAP_REC_END -> FCAP_E_SYNTAX
  if (makeTempDir(mut_dir) && copyCaptureDir(base_dir, mut_dir)) {
    if (readRawFile(mut_dir, "fcap.bin", &raw, &rlen) && rlen > 16) {
      uint8_t *ext = (uint8_t *)malloc(rlen + 4);
      if (ext) {
        memcpy(ext, raw, rlen);
        ext[rlen] = 0xde; ext[rlen + 1] = 0xad; ext[rlen + 2] = 0xbe; ext[rlen + 3] = 0xef;
        CHECK(writeRawFile(mut_dir, "fcap.bin", ext, rlen + 4), "write trailing-bytes fcap.bin");
        CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_SYNTAX,
              "trailing bytes after END must fail with FCAP_E_SYNTAX (got %s)", fcapStatusName(err.status));
        free(ext);
      } else {
        CHECK(0, "malloc ext 3d failed");
      }
    } else {
      CHECK(0, "read fcap.bin 3d failed");
    }
    free(raw); raw = NULL;
    removeCaptureFiles(mut_dir);
  } else {
    CHECK(0, "copy mut_dir 3d failed");
  }

  // 3e. Unknown record type injected right after header -> FCAP_E_UNSUPPORTED_RECORD
  if (makeTempDir(mut_dir) && copyCaptureDir(base_dir, mut_dir)) {
    if (readRawFile(mut_dir, "fcap.bin", &raw, &rlen) && rlen > 12) {
      uint32_t hlen = (uint32_t)raw[8] | ((uint32_t)raw[9] << 8) |
                      ((uint32_t)raw[10] << 16) | ((uint32_t)raw[11] << 24);
      rec0_off = 12u + (size_t)hlen;
      CHECK(rec0_off + 8 <= rlen, "rec0 offset valid");
      if (rec0_off + 8 <= rlen) {
        putLE32(raw + rec0_off, 77u);
        CHECK(writeRawFile(mut_dir, "fcap.bin", raw, rlen), "write bad rec_type fcap.bin");
        CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_UNSUPPORTED_RECORD,
              "unknown stream rec_type must fail with FCAP_E_UNSUPPORTED_RECORD (got %s)",
              fcapStatusName(err.status));
      }
    } else {
      CHECK(0, "read fcap.bin 3e failed");
    }
    free(raw); raw = NULL;
    removeCaptureFiles(mut_dir);
  } else {
    CHECK(0, "copy mut_dir 3e failed");
  }

  // 3f. 1-bit flip in fcap.bin payload (flip queue_type low bit, valid value 0->1, caught by SHA-256)
  if (makeTempDir(mut_dir) && copyCaptureDir(base_dir, mut_dir)) {
    if (readRawFile(mut_dir, "fcap.bin", &raw, &rlen) && rec0_off > 0 && rec0_off + 13 <= rlen) {
      raw[rec0_off + 8 + 4] ^= 0x01u; // queue_type 0 -> 1 (still valid enum, so only SHA-256 catches it)
      CHECK(writeRawFile(mut_dir, "fcap.bin", raw, rlen), "write bit-flipped fcap.bin");
      CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_CHECKSUM,
            "1-bit payload flip must fail with FCAP_E_CHECKSUM (got %s)", fcapStatusName(err.status));
    } else {
      CHECK(0, "read fcap.bin 3f failed");
    }
    free(raw); raw = NULL;
    removeCaptureFiles(mut_dir);
  } else {
    CHECK(0, "copy mut_dir 3f failed");
  }

  // 3g. 1-bit flip in pages.bin -> FCAP_E_CHECKSUM
  if (makeTempDir(mut_dir) && copyCaptureDir(base_dir, mut_dir)) {
    if (readRawFile(mut_dir, "pages.bin", &raw, &rlen) && rlen == MEM_PAGE) {
      raw[MEM_PAGE - 1] ^= 0x80u;
      CHECK(writeRawFile(mut_dir, "pages.bin", raw, rlen), "write bit-flipped pages.bin");
      CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_CHECKSUM,
            "1-bit flip in pages.bin must fail with FCAP_E_CHECKSUM (got %s)", fcapStatusName(err.status));
    } else {
      CHECK(0, "read pages.bin 3g failed");
    }
    free(raw); raw = NULL;
    removeCaptureFiles(mut_dir);
  } else {
    CHECK(0, "copy mut_dir 3g failed");
  }

  // 3h. Corrupted SHA256SUMS digest -> FCAP_E_CHECKSUM
  if (makeTempDir(mut_dir) && copyCaptureDir(base_dir, mut_dir)) {
    if (readRawFile(mut_dir, "SHA256SUMS", &raw, &rlen) && rlen > 64) {
      raw[0] = (raw[0] == 'a') ? 'b' : 'a';
      CHECK(writeRawFile(mut_dir, "SHA256SUMS", raw, rlen), "write corrupted SHA256SUMS");
      CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_CHECKSUM,
            "corrupted SHA256SUMS must fail with FCAP_E_CHECKSUM (got %s)", fcapStatusName(err.status));
      // 3i. Embedded NUL in SHA256SUMS -> FCAP_E_SYNTAX
      raw[10] = '\0';
      CHECK(writeRawFile(mut_dir, "SHA256SUMS", raw, rlen), "write NUL SHA256SUMS");
      CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_SYNTAX,
            "embedded NUL in SHA256SUMS must fail with FCAP_E_SYNTAX (got %s)", fcapStatusName(err.status));
      free(raw); raw = NULL;
      // 3j. Missing SHA256SUMS -> fail closed (FCAP_E_IO)
      char sums_p[PATH_MAX];
      snprintf(sums_p, sizeof(sums_p), "%s/SHA256SUMS", mut_dir);
      unlink(sums_p);
      CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_IO,
            "missing SHA256SUMS must fail closed with FCAP_E_IO (got %s)", fcapStatusName(err.status));
      // 3j2. FIFO at SHA256SUMS and at fcap.bin must fail immediately with FCAP_E_IO without hanging.
      CHECK(mkfifo(sums_p, 0644) == 0, "mkfifo SHA256SUMS");
      CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_IO,
            "FIFO at SHA256SUMS must fail non-blocking with FCAP_E_IO (got %s)", fcapStatusName(err.status));
      char fcap_p[PATH_MAX];
      snprintf(fcap_p, sizeof(fcap_p), "%s/fcap.bin", mut_dir);
      unlink(fcap_p);
      CHECK(mkfifo(fcap_p, 0644) == 0, "mkfifo fcap.bin");
      CHECK(fcapReaderOpen(mut_dir, &err) == NULL && err.status == FCAP_E_IO,
            "FIFO at fcap.bin must fail non-blocking with FCAP_E_IO (got %s)", fcapStatusName(err.status));
      CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_IO,
            "fcapVerifyDir on FIFO fcap.bin must fail non-blocking with FCAP_E_IO (got %s)",
            fcapStatusName(err.status));
    } else {
      CHECK(0, "read SHA256SUMS failed");
    }
    removeCaptureFiles(mut_dir);
  } else {
    CHECK(0, "copy mut_dir 3h failed");
  }

  // 3k. Per-slice tex_sub SHA-256 mismatch inside an internally valid capture -> FCAP_E_CHECKSUM
  if (makeTempDir(mut_dir)) {
    FcapHeader bh;
    fcapHeaderInitDefault(&bh, 2, 1024, 512, 1, "b", "m");
    FcapWriter *bw = fcapWriterOpen(mut_dir, &bh, &err);
    CHECK(bw != NULL, "open bad-slice writer");
    if (bw) {
      const uint8_t px[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
      uint64_t off = 0; FcapHash h_ok = {{0}};
      FcapStatus ast = fcapWriterAppendTexSub(bw, px, sizeof(px), &off, &h_ok, &err);
      CHECK(ast == FCAP_OK, "append tex_sub");
      if (ast == FCAP_OK) {
        h_ok.b[0] ^= 0xffu; // tamper per-slice digest before writing record
        FcapTexSubRec bad_ts = {.handle = 1, .width = 2, .height = 2, .depth = 1,
                                .row_bytes = 8, .data_offset = off, .data_bytes = sizeof(px),
                                .sha256 = h_ok};
        CHECK(fcapWriteTexSub(bw, &bad_ts, &err) == FCAP_OK, "write bad tex_sub");
        CHECK(fcapWriterClose(bw, NULL, &err) == FCAP_OK, "close bad-slice writer");
        CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_CHECKSUM,
              "mismatched per-slice tex_sub SHA-256 must fail with FCAP_E_CHECKSUM (got %s)",
              fcapStatusName(err.status));
      } else {
        fcapWriterAbort(bw);
      }
    }
    removeCaptureFiles(mut_dir);
  }

  // 3l. Per-blob pipeline SHA-256 mismatch inside an internally valid capture -> FCAP_E_CHECKSUM
  // Also verifies fcapWriterAppendBlob(len=0) returns offset=0 + zeroed hash.
  if (makeTempDir(mut_dir)) {
    FcapHeader bh;
    fcapHeaderInitDefault(&bh, 2, 1024, 512, 1, "b", "m");
    FcapWriter *bw = fcapWriterOpen(mut_dir, &bh, &err);
    CHECK(bw != NULL, "open bad-blob writer");
    if (bw) {
      uint64_t zoff = 99; FcapHash zsha; memset(&zsha, 0xaa, sizeof(zsha));
      CHECK(fcapWriterAppendBlob(bw, NULL, 0, &zoff, &zsha, &err) == FCAP_OK &&
            zoff == 0 && fcapHashIsZero(&zsha),
            "zero-length appendBlob must return offset=0 and zero hash");
      const char blob[] = "MTLB_BLOB_DATA";
      uint64_t off = 0; FcapHash h_ok = {{0}};
      FcapStatus ast = fcapWriterAppendBlob(bw, blob, sizeof(blob), &off, &h_ok, &err);
      CHECK(ast == FCAP_OK, "append blob");
      if (ast == FCAP_OK) {
        h_ok.b[31] ^= 0x01u;
        FcapPipelineRec bp;
        memset(&bp, 0, sizeof(bp));
        bp.handle = 1;
        bp.stage[2].lib_offset = off;
        bp.stage[2].lib_bytes  = sizeof(blob);
        bp.stage[2].lib_sha256 = h_ok;
        CHECK(fcapWritePipeline(bw, &bp, &err) == FCAP_OK, "write bad pipeline");
        CHECK(fcapWriterClose(bw, NULL, &err) == FCAP_OK, "close bad-blob writer");
        CHECK(fcapVerifyDir(mut_dir, NULL, NULL, &err) == FCAP_E_CHECKSUM,
              "mismatched per-blob pipeline SHA-256 must fail with FCAP_E_CHECKSUM (got %s)",
              fcapStatusName(err.status));
      } else {
        fcapWriterAbort(bw);
      }
    }
    removeCaptureFiles(mut_dir);
  }

  // 4. Decoder trailing-byte, invalid is_zero (no UAF), ExecOp bounds, lane guard, and overflow-bomb rejection
  uint8_t tex_payload[45];
  memset(tex_payload, 0, sizeof(tex_payload));
  FcapTextureRec trec;
  CHECK(fcapDecodeTexture(tex_payload, 45, &trec, &err) == FCAP_E_SYNTAX,
        "trailing byte in texture payload must fail with FCAP_E_SYNTAX");

  // Malformed is_zero=2 in fcapDecodePageRun must fail FCAP_E_SYNTAX cleanly under ASan.
  uint8_t bad_pr[12 + 16];
  memset(bad_pr, 0, sizeof(bad_pr));
  putLE32(bad_pr + 8, 1u);  // count = 1
  putLE32(bad_pr + 12, 7u); // phys_id = 7
  putLE32(bad_pr + 16, 2u); // invalid is_zero = 2
  FcapPageRunRec pr_bad;
  CHECK(fcapDecodePageRun(bad_pr, sizeof(bad_pr), &pr_bad, &err) == FCAP_E_SYNTAX && pr_bad.entries == NULL,
        "malformed is_zero=2 must fail FCAP_E_SYNTAX without UAF");

  uint8_t submit_bomb[104];
  memset(submit_bomb, 0, sizeof(submit_bomb));
  putLE32(submit_bomb + 0, FCAP_ITEM_SUBMIT);
  putLE32(submit_bomb + 28, 0x40000000u); // nops = 1 billion, 0 trailing payload
  FcapItemRec irec;
  CHECK(fcapDecodeItem(submit_bomb, sizeof(submit_bomb), &irec, &err) == FCAP_E_SYNTAX,
        "overflow/oversized count in submit must fail with FCAP_E_SYNTAX");

  // Unknown ExecOpKind and out-of-range ExecOp.at are rejected.
  uint8_t bad_op_submit[104 + 8];
  memset(bad_op_submit, 0, sizeof(bad_op_submit));
  putLE32(bad_op_submit + 0, FCAP_ITEM_SUBMIT);
  putLE32(bad_op_submit + 28, 1u);  // nops = 1
  putLE32(bad_op_submit + 104, 99u); // unknown ExecOpKind = 99
  CHECK(fcapDecodeItem(bad_op_submit, sizeof(bad_op_submit), &irec, &err) == FCAP_E_UNSUPPORTED_RECORD,
        "unknown ExecOpKind must fail FCAP_E_UNSUPPORTED_RECORD");
  putLE32(bad_op_submit + 104, EXEC_OP_PASS);
  putLE32(bad_op_submit + 108, 3u); // at = 3 >= npasses = 0
  CHECK(fcapDecodeItem(bad_op_submit, sizeof(bad_op_submit), &irec, &err) == FCAP_E_SYNTAX,
        "out-of-range ExecOp.at must fail FCAP_E_SYNTAX");

  // Out-of-range RESOLVE query bounds [first..+count) are rejected.
  uint8_t bad_resolve_submit[104 + 8 + 24];
  memset(bad_resolve_submit, 0, sizeof(bad_resolve_submit));
  putLE32(bad_resolve_submit + 0, FCAP_ITEM_SUBMIT);
  putLE32(bad_resolve_submit + 28, 1u); // nops = 1
  putLE32(bad_resolve_submit + 64, 1u); // nresolves = 1 (offset: 24 + 4 + 9*4 = 64)
  putLE32(bad_resolve_submit + 104, EXEC_OP_RESOLVE);
  putLE32(bad_resolve_submit + 108, 0u);
  putLE32(bad_resolve_submit + 112, 16384u); // first = EXEC_QUERIES (out of bounds)
  putLE32(bad_resolve_submit + 116, 1u);     // count = 1
  CHECK(fcapDecodeItem(bad_resolve_submit, sizeof(bad_resolve_submit), &irec, &err) == FCAP_E_SYNTAX,
        "out-of-range RESOLVE query slot must fail FCAP_E_SYNTAX");
  putLE32(bad_resolve_submit + 112, 0u);
  putLE32(bad_resolve_submit + 116, 0u); // count = 0 (invalid)
  CHECK(fcapDecodeItem(bad_resolve_submit, sizeof(bad_resolve_submit), &irec, &err) == FCAP_E_SYNTAX,
        "zero-count RESOLVE must fail FCAP_E_SYNTAX");

  // FCAP_ITEM_PRESENT_PLANES accepts legacy 16-byte v2 payloads (p2_flags=0),
  // 20-byte payloads with known p2_flags, rejects unknown p2_flags, and rejects bad sizes.
  {
    uint8_t pp_legacy[24 + 16];
    memset(pp_legacy, 0, sizeof(pp_legacy));
    putLE32(pp_legacy + 0, FCAP_ITEM_PRESENT_PLANES);
    putLE32(pp_legacy + 24, 10u); // plane0
    putLE32(pp_legacy + 28, 11u); // plane1
    putLE32(pp_legacy + 32, 777u); // frame_no lo
    putLE32(pp_legacy + 36, 0u);   // frame_no hi
    CHECK(fcapDecodeItem(pp_legacy, sizeof(pp_legacy), &irec, &err) == FCAP_OK &&
          irec.u.present_planes.plane0 == 10u && irec.u.present_planes.plane1 == 11u &&
          irec.u.present_planes.frame_no == 777ull && irec.u.present_planes.p2_flags == 0u,
          "legacy 16-byte PRESENT_PLANES decodes cleanly with p2_flags=0");

    uint8_t pp_ext[24 + 20];
    memcpy(pp_ext, pp_legacy, sizeof(pp_legacy));
    putLE32(pp_ext + 40, FCAP_PRESENT2_DO_NOT_WAIT);
    CHECK(fcapDecodeItem(pp_ext, sizeof(pp_ext), &irec, &err) == FCAP_OK &&
          irec.u.present_planes.p2_flags == FCAP_PRESENT2_DO_NOT_WAIT,
          "20-byte PRESENT_PLANES with DO_NOT_WAIT decodes cleanly");

    putLE32(pp_ext + 40, 0x80u); // unknown p2_flags bit
    CHECK(fcapDecodeItem(pp_ext, sizeof(pp_ext), &irec, &err) == FCAP_E_UNSUPPORTED,
          "PRESENT_PLANES with unknown p2_flags fails FCAP_E_UNSUPPORTED");

    CHECK(fcapDecodeItem(pp_ext, 24 + 18, &irec, &err) == FCAP_E_SYNTAX,
          "malformed 18-byte PRESENT_PLANES payload fails FCAP_E_SYNTAX");
  }

  // Illegal queue lane (PRESENT on lane 16) is rejected by the writer.
  if (makeTempDir(mut_dir)) {
    FcapHeader bh;
    fcapHeaderInitDefault(&bh, 5, 1024, 512, 1, "b", "m");
    FcapWriter *bw = fcapWriterOpen(mut_dir, &bh, &err);
    if (bw) {
      FcapItemRec bad_pres = {.kind = FCAP_ITEM_PRESENT, .id = {FCAP_QUEUE_LANE, 1, 0, 0}};
      CHECK(fcapWriteItem(bw, &bad_pres, &err) == FCAP_E_BAD_ARG,
            "PRESENT on conversion lane 16 must fail FCAP_E_BAD_ARG");
      FcapItemRec bad_p2 = {.kind = FCAP_ITEM_PRESENT_PLANES, .id = {0, 1, 0, 0}};
      bad_p2.u.present_planes.p2_flags = 0x40u;
      CHECK(fcapWriteItem(bw, &bad_p2, &err) == FCAP_E_UNSUPPORTED,
            "PRESENT_PLANES writer with unknown p2_flags must fail FCAP_E_UNSUPPORTED");
      fcapWriterAbort(bw);
    }
    removeCaptureFiles(mut_dir);
  }

  removeCaptureFiles(base_dir);
}

// Helper to build a representative baseline FcapRun

static FcapOutRec makeOutRec(uint32_t q, uint64_t sub, uint32_t l, uint32_t o,
                             FcapOutKind kind, const char *res, const char *sub_id,
                             const void *data, size_t len, const char *label) {
  FcapOutRec r;
  memset(&r, 0, sizeof(r));
  r.op_id = (FcapOpId){.queue = q, .submission = sub, .list_ord = l, .op_ord = o};
  r.kind = kind;
  snprintf(r.resource, sizeof(r.resource), "%s", res);
  snprintf(r.sub, sizeof(r.sub), "%s", sub_id);
  r.status = FCAP_OUT_OK;
  r.bytes = (uint64_t)len;
  fcapHashBytes(data, len, &r.sha256);
  snprintf(r.label, sizeof(r.label), "%s", label ? label : "");
  return r;
}

static void buildBaselineRun(FcapRun *run) {
  fcapRunInit(run);
  snprintf(run->meta.fingerprint, sizeof(run->meta.fingerprint), "test-fp-v1");
  FcapErr err;
  memset(&err, 0, sizeof(err));

  // 19-byte attachment (odd length to test tail bytes)
  const uint8_t att0[19] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19};
  const char uav0[] = "compute_uav_output_bytes_0123456";
  const uint8_t ind0[20] = {3,0,0,0, 1,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0};
  const char att1[] = "pass_two_pixels!";
  const char pres[] = "presented_final_frame_rgba_pixels_0123456789abcdef0123456789abcd";

  FcapOutRec r0 = makeOutRec(0, 1, 0, 0, FCAP_OUT_COLOR,    "tex:100", "slot0",    att0, sizeof(att0),     "pass0_rt0");
  FcapOutRec r1 = makeOutRec(1, 1, 0, 0, FCAP_OUT_TEX_UAV,  "tex:200", "mip0",     uav0, sizeof(uav0) - 1, "cs_uav");
  FcapOutRec r2 = makeOutRec(0, 1, 0, 1, FCAP_OUT_INDIRECT, "buf:300", "args0",    ind0, sizeof(ind0),     "indirect_args");
  FcapOutRec r3 = makeOutRec(0, 2, 0, 0, FCAP_OUT_COLOR,    "tex:101", "slot0",    att1, sizeof(att1) - 1, "pass1_rt0");
  FcapOutRec r4 = makeOutRec(0, 3, 0, 0, FCAP_OUT_PRESENT,  "tex:101", "present",  pres, sizeof(pres) - 1, "present_final");

  fcapRunAppend(run, &r0, &err);
  fcapRunAppend(run, &r1, &err);
  fcapRunAppend(run, &r2, &err);
  fcapRunAppend(run, &r3, &err);
  fcapRunAppend(run, &r4, &err);
}

// Test 4: fail-closed comparator, unstable.txt, anchors, log parser

static void testComparatorAndLogParser(void) {
  char dir[PATH_MAX];
  int ok_dir = makeTempDir(dir);
  CHECK(ok_dir, "makeTempDir cmp failed");
  if (!ok_dir) return;
  FcapErr err;
  memset(&err, 0, sizeof(err));
  FcapCmpReport rep;

  FcapRun ref, cand;
  buildBaselineRun(&ref);
  buildBaselineRun(&cand);

  // Positive: identical runs PASS + TSV round-trip PASS
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_PASS && rep.checked_count == 5,
        "identical runs must PASS (got %s: %s)", fcapCmpReasonName(rep.reason), rep.detail);

  char ref_path[PATH_MAX], cand_path[PATH_MAX], un_path[PATH_MAX];
  snprintf(ref_path, sizeof(ref_path), "%s/ref.tsv", dir);
  snprintf(cand_path, sizeof(cand_path), "%s/cand.tsv", dir);
  snprintf(un_path, sizeof(un_path), "%s/unstable.txt", dir);
  CHECK(fcapRunWriteTsv(ref_path, &ref, &err) == FCAP_OK, "write ref.tsv failed: %s", err.what);
  CHECK(fcapRunWriteTsv(cand_path, &cand, &err) == FCAP_OK, "write cand.tsv failed: %s", err.what);
  CHECK(fcapCompareFiles(ref_path, cand_path, NULL, 0, &rep) == FCAP_CMP_PASS,
        "fcapCompareFiles identical must PASS: %s", rep.detail);

  // Neg 1: One trailing byte (#18 of 19) of attachment changed -> HASH_MISMATCH at exact op_id
  uint8_t mut_att[19] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19 ^ 0x01u};
  fcapHashBytes(mut_att, sizeof(mut_att), &cand.recs[0].sha256);
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_HASH_MISMATCH &&
        rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &ref.recs[0].op_id),
        "trailing byte mutation must fail HASH_MISMATCH at op0 (got %s: %s)",
        fcapCmpReasonName(rep.reason), rep.detail);
  fcapRunFree(&cand);

  // Neg 2: One compute write dropped -> MISSING_ID at exact compute op_id
  buildBaselineRun(&cand);
  memmove(&cand.recs[1], &cand.recs[2], (cand.count - 2) * sizeof(FcapOutRec));
  cand.count--;
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_MISSING_ID &&
        rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &ref.recs[1].op_id),
        "dropped compute write must fail MISSING_ID at cs op (got %s: %s)",
        fcapCmpReasonName(rep.reason), rep.detail);
  fcapRunFree(&cand);

  // Neg 3: Indirect argument buffer mutated -> HASH_MISMATCH at indirect op_id
  buildBaselineRun(&cand);
  cand.recs[2].sha256.b[0] ^= 0xffu;
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_HASH_MISMATCH &&
        rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &ref.recs[2].op_id),
        "indirect args mutation must fail HASH_MISMATCH at op2 (got %s: %s)",
        fcapCmpReasonName(rep.reason), rep.detail);
  fcapRunFree(&cand);

  // Neg 4a: Two op IDs swapped in same queue (q0:s1:l0:o1 <-> q0:s2:l0:o0) -> REORDERED_ID
  // must fail both under default serial mode and under ALLOW_CROSS_QUEUE_REORDER.
  buildBaselineRun(&cand);
  FcapOutRec tmp = cand.recs[2];
  cand.recs[2] = cand.recs[3];
  cand.recs[3] = tmp;
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_REORDERED_ID,
        "intra-queue swap must fail REORDERED_ID (serial)");
  CHECK(fcapCompareRuns(&ref, &cand, NULL, FCAP_CMP_FLAG_ALLOW_CROSS_QUEUE_REORDER, &rep) == FCAP_CMP_REORDERED_ID,
        "intra-queue swap must STILL fail REORDERED_ID under ALLOW_CROSS_QUEUE_REORDER");
  fcapRunFree(&cand);

  // Neg 4b: Cross-queue swap (q0 op0 <-> q1 op1): FAILS serial, PASSES ALLOW_CROSS_QUEUE_REORDER
  buildBaselineRun(&cand);
  tmp = cand.recs[0];
  cand.recs[0] = cand.recs[1];
  cand.recs[1] = tmp;
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_REORDERED_ID,
        "cross-queue swap must fail REORDERED_ID in serial mode");
  CHECK(fcapCompareRuns(&ref, &cand, NULL, FCAP_CMP_FLAG_ALLOW_CROSS_QUEUE_REORDER, &rep) == FCAP_CMP_PASS,
        "cross-queue interleaving should PASS with ALLOW_CROSS_QUEUE_REORDER: %s", rep.detail);
  fcapRunFree(&cand);

  // Neg 5: One pass missing -> MISSING_ID
  buildBaselineRun(&cand);
  cand.recs[3] = cand.recs[4];
  cand.count--;
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_MISSING_ID &&
        fcapOpIdEqual(&rep.first_op_id, &ref.recs[3].op_id),
        "missing pass must fail MISSING_ID at pass1");
  fcapRunFree(&cand);

  // Neg 6: One extra pass -> EXTRA_ID
  buildBaselineRun(&cand);
  const uint8_t ex[8] = {9,9,9,9,9,9,9,9};
  FcapOutRec extra = makeOutRec(0, 99, 0, 0, FCAP_OUT_COLOR, "tex:999", "slot0", ex, sizeof(ex), "extra_pass");
  fcapRunAppend(&cand, &extra, &err);
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_EXTRA_ID &&
        fcapOpIdEqual(&rep.first_op_id, &extra.op_id),
        "extra pass must fail EXTRA_ID");
  fcapRunFree(&cand);

  // Neg 7: Coverage regression ok -> unchecked must fail COVERAGE_REGRESSION even with unstable.txt
  buildBaselineRun(&cand);
  cand.recs[0].status = FCAP_OUT_UNCHECKED;
  memset(&cand.recs[0].sha256, 0, sizeof(cand.recs[0].sha256));
  const char *un_unc = "q0:s1:l0:o0\tcolor\ttex:100\tslot0\tunchecked\tknown_msaa\n";
  FcapUnstableList ul;
  CHECK(fcapUnstableParse(un_unc, strlen(un_unc), &ul, &err) == FCAP_OK, "parse unstable unchecked");
  CHECK(fcapCompareRuns(&ref, &cand, &ul, 0, &rep) == FCAP_CMP_COVERAGE_REGRESSION,
        "ok -> unchecked regression must ALWAYS fail COVERAGE_REGRESSION (got %s)",
        fcapCmpReasonName(rep.reason));
  fcapRunFree(&cand);

  // Neg 8: Unlisted unchecked write -> UNCHECKED_WRITE; listed unchecked write -> PASS;
  // listed unchecked write with differing byte size -> SIZE_MISMATCH.
  FcapRun ref_u, cand_u;
  buildBaselineRun(&ref_u);
  buildBaselineRun(&cand_u);
  ref_u.recs[0].status = FCAP_OUT_UNCHECKED;
  cand_u.recs[0].status = FCAP_OUT_UNCHECKED;
  CHECK(fcapCompareRuns(&ref_u, &cand_u, NULL, 0, &rep) == FCAP_CMP_UNCHECKED_WRITE,
        "unwaived unchecked write must fail UNCHECKED_WRITE");
  CHECK(fcapCompareRuns(&ref_u, &cand_u, &ul, 0, &rep) == FCAP_CMP_PASS && rep.waived_count == 1,
        "explicitly listed unchecked write must PASS with waived_count=1: %s", rep.detail);
  cand_u.recs[0].bytes += 8;
  CHECK(fcapCompareRuns(&ref_u, &cand_u, &ul, 0, &rep) == FCAP_CMP_SIZE_MISMATCH &&
        rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &ref_u.recs[0].op_id),
        "waived unchecked row with differing bytes must fail SIZE_MISMATCH");
  fcapUnstableFree(&ul);
  fcapRunFree(&ref_u);
  fcapRunFree(&cand_u);

  // Neg 9: Size mismatch -> SIZE_MISMATCH
  buildBaselineRun(&cand);
  cand.recs[3].bytes += 4;
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_SIZE_MISMATCH,
        "size mismatch must fail SIZE_MISMATCH");
  fcapRunFree(&cand);

  // Neg 10: Runtime errors (device_error, not_idle, descriptor_faults, dropped_ops, unsupported_records, unknown_objects)
  for (int m = 0; m < 6; m++) {
    buildBaselineRun(&cand);
    if (m == 0) cand.meta.device_error = 1;
    if (m == 1) cand.meta.not_idle = 1;
    if (m == 2) cand.meta.descriptor_faults = 1;
    if (m == 3) cand.meta.dropped_ops = 1;
    if (m == 4) cand.meta.unsupported_records = 1;
    if (m == 5) cand.meta.unknown_objects = 1;
    CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_RUNTIME_ERROR,
          "runtime error case %d must fail RUNTIME_ERROR", m);
    fcapRunFree(&cand);
  }

  // Neg 11: Empty run & duplicate key -> SYNTAX
  FcapRun empty;
  fcapRunInit(&empty);
  CHECK(fcapCompareRuns(&ref, &empty, NULL, 0, &rep) == FCAP_CMP_SYNTAX,
        "empty candidate run must fail SYNTAX");
  buildBaselineRun(&cand);
  FcapOutRec dup = cand.recs[0];
  fcapRunAppend(&cand, &dup, &err);
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_SYNTAX,
        "duplicate key must fail SYNTAX");
  fcapRunFree(&cand);

  // Neg 11b: strict hashes.tsv parser and writer checks
  FcapRun bad_run;
  const char *dup_meta_tsv =
      "# fcap_hashes version=1\n"
      "# meta device_error=1\n"
      "# meta device_error=0\n";
  CHECK(fcapRunParseTsv(dup_meta_tsv, strlen(dup_meta_tsv), &bad_run, &err) == FCAP_E_SYNTAX,
        "duplicate # meta key must fail SYNTAX");
  const char *missing_meta_tsv =
      "# fcap_hashes version=1\n"
      "# meta fingerprint=fp\n"
      "# meta not_idle=0\n"
      "# meta descriptor_faults=0\n"
      "# meta dropped_ops=0\n"
      "# meta unsupported_records=0\n"
      "# meta unknown_objects=0\n"
      "# columns op_id\tkind\tresource\tsub\tstatus\tbytes\tsha256\tlabel\n"
      "q0:s1:l0:o0\tcolor\ttex:1\tslot0\tok\t0\te3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\ta\n";
  CHECK(fcapRunParseTsv(missing_meta_tsv, strlen(missing_meta_tsv), &bad_run, &err) == FCAP_E_SYNTAX,
        "missing # meta device_error must fail SYNTAX");
  const char *meta_before_ver =
      "# meta fingerprint=fp\n"
      "# fcap_hashes version=1\n";
  CHECK(fcapRunParseTsv(meta_before_ver, strlen(meta_before_ver), &bad_run, &err) == FCAP_E_SYNTAX,
        "# meta before version header must fail SYNTAX");
  const char *unknown_hash_line =
      "# fcap_hashes version=1\n"
      "# rogue comment\n"
      "# meta fingerprint=fp\n"
      "# meta device_error=0\n"
      "# meta not_idle=0\n"
      "# meta descriptor_faults=0\n"
      "# meta dropped_ops=0\n"
      "# meta unsupported_records=0\n"
      "# meta unknown_objects=0\n";
  CHECK(fcapRunParseTsv(unknown_hash_line, strlen(unknown_hash_line), &bad_run, &err) == FCAP_E_SYNTAX,
        "unknown # directive in hashes.tsv must fail SYNTAX");
  const char *blank_line_tsv =
      "# fcap_hashes version=1\n"
      "\n"
      "# meta fingerprint=fp\n"
      "# meta device_error=0\n"
      "# meta not_idle=0\n"
      "# meta descriptor_faults=0\n"
      "# meta dropped_ops=0\n"
      "# meta unsupported_records=0\n"
      "# meta unknown_objects=0\n";
  CHECK(fcapRunParseTsv(blank_line_tsv, strlen(blank_line_tsv), &bad_run, &err) == FCAP_E_SYNTAX,
        "blank line in hashes.tsv must fail SYNTAX");
  const char *dup_row_tsv =
      "# fcap_hashes version=1\n"
      "# meta fingerprint=fp\n"
      "# meta device_error=0\n"
      "# meta not_idle=0\n"
      "# meta descriptor_faults=0\n"
      "# meta dropped_ops=0\n"
      "# meta unsupported_records=0\n"
      "# meta unknown_objects=0\n"
      "q0:s1:l0:o0\tcolor\ttex:1\tslot0\tok\t0\te3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\ta\n"
      "q0:s1:l0:o0\tcolor\ttex:1\tslot0\tok\t0\te3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\tb\n";
  CHECK(fcapRunParseTsv(dup_row_tsv, strlen(dup_row_tsv), &bad_run, &err) == FCAP_E_SYNTAX,
        "duplicate output key in standalone fcapRunParseTsv must fail SYNTAX");
  buildBaselineRun(&cand);
  FcapOutRec dup_w = cand.recs[0];
  fcapRunAppend(&cand, &dup_w, &err);
  CHECK(fcapRunWriteTsv(cand_path, &cand, &err) == FCAP_E_SYNTAX,
        "duplicate output key in fcapRunWriteTsv must fail SYNTAX");
  fcapRunFree(&cand);
  // Unterminated resource/sub on duplicate rows must be
  // caught by validateOutRec ("invalid resource/sub field") before checkRunUniqueKeys/qsort
  // runs strcmp or reports "duplicate output key" / "duplicate key in candidate run".
  buildBaselineRun(&cand);
  memset(cand.recs[0].resource, 'A', sizeof(cand.recs[0].resource));
  cand.recs[1] = cand.recs[0];
  memset(&err, 0, sizeof(err));
  CHECK(fcapRunWriteTsv(cand_path, &cand, &err) == FCAP_E_SYNTAX &&
        strstr(err.what, "invalid resource field") != NULL,
        "unterminated resource in fcapRunWriteTsv must report invalid resource field before dup check (got: %s)",
        err.what);
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_SYNTAX &&
        strstr(rep.detail, "invalid resource field") != NULL,
        "unterminated resource in fcapCompareRuns must report invalid resource field before dup check (got: %s)",
        rep.detail);
  fcapRunFree(&cand);
  buildBaselineRun(&cand);
  memset(cand.recs[0].sub, 'S', sizeof(cand.recs[0].sub));
  cand.recs[1] = cand.recs[0];
  memset(&err, 0, sizeof(err));
  CHECK(fcapRunWriteTsv(cand_path, &cand, &err) == FCAP_E_SYNTAX &&
        strstr(err.what, "invalid sub field") != NULL,
        "unterminated sub in fcapRunWriteTsv must report invalid sub field before dup check (got: %s)",
        err.what);
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_SYNTAX &&
        strstr(rep.detail, "invalid sub field") != NULL,
        "unterminated sub in fcapCompareRuns must report invalid sub field before dup check (got: %s)",
        rep.detail);
  fcapRunFree(&cand);
  buildBaselineRun(&cand);
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0x8000u, &rep) == FCAP_CMP_SYNTAX,
        "unknown compare flags must fail closed with SYNTAX");
  fcapRunFree(&cand);

  // Neg 12: unstable.txt validation & scoped tolerance (incl. resource/sub wildcard refusal)
  const char *bad_no_reason = "q0:s1:l0:o0\tcolor\ttex:100\tslot0\tignore\t   \n";
  CHECK(fcapUnstableParse(bad_no_reason, strlen(bad_no_reason), &ul, &err) == FCAP_E_SYNTAX,
        "unstable.txt entry with blank reason must be rejected");
  const char *bad_wildcard = "*\tcolor\ttex:100\tslot0\tignore\tblanket\n";
  CHECK(fcapUnstableParse(bad_wildcard, strlen(bad_wildcard), &ul, &err) == FCAP_E_SYNTAX,
        "unstable.txt wildcard op_id must be rejected");
  const char *bad_res_wild = "q0:s1:l0:o0\tcolor\ttex:*\tslot0\tignore\tblanket_res\n";
  CHECK(fcapUnstableParse(bad_res_wild, strlen(bad_res_wild), &ul, &err) == FCAP_E_SYNTAX,
        "unstable.txt wildcard resource must be rejected");
  const char *bad_sub_wild = "q0:s1:l0:o0\tcolor\ttex:100\tslot?\tignore\tblanket_sub\n";
  CHECK(fcapUnstableParse(bad_sub_wild, strlen(bad_sub_wild), &ul, &err) == FCAP_E_SYNTAX,
        "unstable.txt wildcard sub must be rejected");
  const char *good_un = "# known float reduction order\nq0:s1:l0:o0\tcolor\ttex:100\tslot0\tignore\tatomic_fadd_order\n";
  CHECK(writeRawFile(dir, "unstable.txt", good_un, strlen(good_un)), "write unstable.txt");
  buildBaselineRun(&cand);
  cand.recs[0].sha256.b[0] ^= 1u;
  CHECK(fcapRunWriteTsv(cand_path, &cand, &err) == FCAP_OK, "write cand.tsv with waived diff");
  CHECK(fcapCompareFiles(ref_path, cand_path, un_path, 0, &rep) == FCAP_CMP_PASS && rep.waived_count == 1,
        "waived diff in unstable.txt must PASS: %s", rep.detail);
  // Mutating an unlisted op must still FAIL.
  cand.recs[3].sha256.b[0] ^= 1u;
  CHECK(fcapRunWriteTsv(cand_path, &cand, &err) == FCAP_OK, "write cand.tsv with unwaived diff");
  CHECK(fcapCompareFiles(ref_path, cand_path, un_path, 0, &rep) == FCAP_CMP_HASH_MISMATCH &&
        fcapOpIdEqual(&rep.first_op_id, &ref.recs[3].op_id),
        "unwaived op3 diff must STILL fail HASH_MISMATCH");
  fcapRunFree(&cand);

  // Neg 13: Live anchor checks (non-listed fail closed; explicit unstable.txt ignore waives hash only)
  FcapAnchorRec anc;
  memset(&anc, 0, sizeof(anc));
  anc.kind = FCAP_ANCHOR_PRESENT;
  anc.op_id = ref.recs[4].op_id;
  anc.slot = -1;
  anc.resource_id = 101;
  anc.bytes = ref.recs[4].bytes;
  anc.sha256 = ref.recs[4].sha256;
  snprintf(anc.name, sizeof(anc.name), "present_final");
  FcapAnchorRec anc_det;
  memset(&anc_det, 0, sizeof(anc_det));
  anc_det.kind = FCAP_ANCHOR_ATTACHMENT;
  anc_det.op_id = ref.recs[0].op_id;
  anc_det.slot = 0;
  anc_det.resource_id = 100;
  anc_det.bytes = ref.recs[0].bytes;
  anc_det.sha256 = ref.recs[0].sha256;
  snprintf(anc_det.name, sizeof(anc_det.name), "det_color");

  CHECK(fcapCheckAnchors(&anc, 1, &ref, NULL, &rep) == FCAP_CMP_PASS &&
        rep.checked_count == 1u && rep.waived_count == 0u,
        "matching live anchor must PASS: %s", rep.detail);
  CHECK(fcapCheckAnchors(NULL, 0, &ref, NULL, &rep) == FCAP_CMP_ANCHOR_MISMATCH,
        "0 anchors must fail closed");
  FcapAnchorRec dup_anc[2] = {anc, anc};
  CHECK(fcapCheckAnchors(dup_anc, 2, &ref, NULL, &rep) == FCAP_CMP_SYNTAX,
        "duplicate live anchors must fail SYNTAX");

  // Mutated live anchor without unstable list must fail ANCHOR_MISMATCH.
  anc.sha256.b[31] ^= 1u;
  CHECK(fcapCheckAnchors(&anc, 1, &ref, NULL, &rep) == FCAP_CMP_ANCHOR_MISMATCH &&
        fcapOpIdEqual(&rep.first_op_id, &ref.recs[4].op_id),
        "unlisted mutated live anchor must fail ANCHOR_MISMATCH");

  // Listing tolerance=unchecked must not waive live anchor hash mismatch.
  const char *anc_un_unc = "q0:s3:l0:o0\tpresent\ttex:101\tpresent\tunchecked\twrong_tol_for_anchor\n";
  CHECK(fcapUnstableParse(anc_un_unc, strlen(anc_un_unc), &ul, &err) == FCAP_OK, "parse anchor unchecked unstable");
  CHECK(fcapCheckAnchors(&anc, 1, &ref, &ul, &rep) == FCAP_CMP_ANCHOR_MISMATCH,
        "tolerance=unchecked must NOT waive live anchor hash mismatch");
  fcapUnstableFree(&ul);

  // Listing exact anchor with tolerance=ignore waives only hash on that anchor;
  // unlisted deterministic anchor in the same check must stay bit-exact.
  const char *anc_un_txt = "q0:s3:l0:o0\tpresent\ttex:101\tpresent\tignore\tatomic_meshlet_order\n";
  CHECK(fcapUnstableParse(anc_un_txt, strlen(anc_un_txt), &ul, &err) == FCAP_OK, "parse anchor ignore unstable");
  FcapAnchorRec two_anc[2] = {anc_det, anc};
  CHECK(fcapCheckAnchors(two_anc, 2, &ref, &ul, &rep) == FCAP_CMP_PASS &&
        rep.checked_count == 1u && rep.waived_count == 1u,
        "listed live anchor hash diff with deterministic sibling must PASS: %s", rep.detail);

  // Mutating the unlisted deterministic anchor must still FAIL ANCHOR_MISMATCH.
  two_anc[0].sha256.b[0] ^= 1u;
  CHECK(fcapCheckAnchors(two_anc, 2, &ref, &ul, &rep) == FCAP_CMP_ANCHOR_MISMATCH &&
        fcapOpIdEqual(&rep.first_op_id, &ref.recs[0].op_id),
        "unlisted live anchor must STILL fail ANCHOR_MISMATCH when another anchor is waived");

  // Listed live anchor must still FAIL on byte-size mismatch, unchecked status, missing record, or runtime error.
  FcapAnchorRec anc_bad_sz = anc;
  anc_bad_sz.bytes += 4u;
  CHECK(fcapCheckAnchors(&anc_bad_sz, 1, &ref, &ul, &rep) == FCAP_CMP_ANCHOR_MISMATCH,
        "listed live anchor with wrong byte size must STILL fail ANCHOR_MISMATCH");
  buildBaselineRun(&cand);
  cand.recs[4].status = FCAP_OUT_UNCHECKED;
  CHECK(fcapCheckAnchors(&anc, 1, &cand, &ul, &rep) == FCAP_CMP_ANCHOR_MISMATCH,
        "listed live anchor with UNCHECKED replay status must STILL fail ANCHOR_MISMATCH");
  cand.recs[4].status = FCAP_OUT_OK;
  cand.meta.device_error = 1u;
  CHECK(fcapCheckAnchors(&anc, 1, &cand, &ul, &rep) == FCAP_CMP_RUNTIME_ERROR,
        "listed live anchor with device_error must STILL fail RUNTIME_ERROR");
  cand.meta.device_error = 0u;
  cand.count = 4u; // drop present anchor record
  CHECK(fcapCheckAnchors(&anc, 1, &cand, &ul, &rep) == FCAP_CMP_ANCHOR_MISMATCH,
        "missing listed live anchor must STILL fail ANCHOR_MISMATCH");
  fcapRunFree(&cand);
  fcapUnstableFree(&ul);

  // Neg 14: Log parser (clean vs GPU errors / HEAD exec & gfx faults / second occurrence / empty)
  const char *clean_log =
      "memory: 100 pages\n"
      "exec: tickets 42 committed, 42 ended (finishing=0 again=0 next_state=0)\n"
      "frame: 10 items, 20 draws (0 without pipeline), 5 dispatches (0 without pipeline), "
      "0 descriptor faults, 0 unknown objects, GPU 12.3 ms, wall 15.0 ms\n";
  CHECK(fcapScanLog(clean_log, strlen(clean_log), &rep) == FCAP_CMP_PASS,
        "clean log must PASS: %s", rep.detail);
  CHECK(fcapScanLog("", 0, &rep) == FCAP_CMP_SYNTAX, "empty log must fail closed");

  const char *bad_logs[] = {
      "[exec_metal] GPU ERROR ticket 11103 (wall=9.4ms): Error Domain=MTL4CommandQueueErrorDomain Code=1\n",
      "replay: FAULT device-lost: ticket 11103\n",
      "EXEC FAULT [dead-handle] op 3\n",
      "GFX FAULT [page-map] unsupported 2MB\n",
      "[EXEC FAULT] ticket 42\n",
      "[GFX FAULT] device removed\n",
      "[RED] exec: foreign-descriptor row=12\n",
      "[RED] exec: stale-descriptor row=12\n",
      "[exec] dropped stream on queue 0\n",
      "NOT IDLE\n",
      "exec: tickets 11111 committed, 11111 ended (finishing=0), dead\n",
      "frame: 10 items, 20 draws (0 without pipeline), 5 dispatches (2 without pipeline), 0 descriptor faults, 0 unknown objects\n",
      "frame: 10 items, 0 draws (0 without pipeline), 3 descriptor faults, 0 unknown objects\n",
      "conversion of memory that is not mapped: 0x88622b0000\n",
  };
  for (size_t i = 0; i < sizeof(bad_logs) / sizeof(bad_logs[0]); i++) {
    CHECK(fcapScanLog(bad_logs[i], strlen(bad_logs[i]), &rep) == FCAP_CMP_LOG_ERROR,
          "bad log #%zu must fail LOG_ERROR (got %s)", i, fcapCmpReasonName(rep.reason));
  }

  fcapRunFree(&ref);
  removeCaptureFiles(dir);
}

// Test 5: comparator with documented MSAA entries, and FcapMsaaTracker

typedef struct {
  FcapMsaaTexInfo info[32];
  uint8_t present[32];
} MockMsaaTable;

static int mockMsaaLookup(void *ctx, uint32_t h, FcapMsaaTexInfo *out) {
  const MockMsaaTable *mt = (const MockMsaaTable *)ctx;
  if (!mt || h >= 32u || !mt->present[h]) return 0;
  *out = mt->info[h];
  return 1;
}

static FcapOutRec makeUncheckedRec(uint32_t q, uint64_t sub, uint32_t l, uint32_t o,
                                   FcapOutKind kind, const char *res, const char *sub_id,
                                   const char *label) {
  FcapOutRec r;
  memset(&r, 0, sizeof(r));
  r.op_id = (FcapOpId){.queue = q, .submission = sub, .list_ord = l, .op_ord = o};
  r.kind = kind;
  snprintf(r.resource, sizeof(r.resource), "%s", res);
  snprintf(r.sub, sizeof(r.sub), "%s", sub_id);
  r.status = FCAP_OUT_UNCHECKED;
  r.bytes = 0u;
  snprintf(r.label, sizeof(r.label), "%s", label ? label : "");
  return r;
}

static void testMsaaManifestAndLiveness(void) {
  char dir[PATH_MAX];
  int ok_dir = makeTempDir(dir);
  CHECK(ok_dir, "makeTempDir msaa failed");
  if (!ok_dir) return;
  FcapErr err;
  memset(&err, 0, sizeof(err));
  FcapCmpReport rep;

  // 1. Standalone self-check & --against TSV round-trip with documented MSAA manifest entries -> PASS.
  FcapRun base, cand;
  buildBaselineRun(&base);
  FcapOutRec m_init  = makeUncheckedRec(0, 0, 0, 0, FCAP_OUT_TEX_UAV, "tex:14", "cap_unchecked:init",
                                        "msaa_initial_contents_unsupported");
  FcapOutRec m_color = makeUncheckedRec(0, 4, 0, 0, FCAP_OUT_COLOR, "tex:14", "slot0",
                                        "msaa_samples_gt_1");
  FcapOutRec m_depth = makeUncheckedRec(0, 4, 0, 0, FCAP_OUT_DEPTH, "tex:15", "slot8",
                                        "msaa_samples_gt_1");
  FcapOutRec m_uav   = makeUncheckedRec(0, 4, 0, 1, FCAP_OUT_TEX_UAV, "tex:14", "l0:s0:p0",
                                        "msaa_samples_gt_1");
  FcapOutRec m_conv  = makeUncheckedRec(FCAP_QUEUE_LANE, 0, 1, 0, FCAP_OUT_TEX_UAV, "tex:14", "conv0",
                                        "msaa_samples_gt_1");
  FcapOutRec m_pres  = makeUncheckedRec(0, 4, 1, 0, FCAP_OUT_PRESENT, "tex:14", "present",
                                        "msaa_samples_gt_1");
  CHECK(fcapRunAppend(&base, &m_init, &err) == FCAP_OK, "append msaa init");
  CHECK(fcapRunAppend(&base, &m_color, &err) == FCAP_OK, "append msaa color");
  CHECK(fcapRunAppend(&base, &m_depth, &err) == FCAP_OK, "append msaa depth");
  CHECK(fcapRunAppend(&base, &m_uav, &err) == FCAP_OK, "append msaa uav");
  CHECK(fcapRunAppend(&base, &m_conv, &err) == FCAP_OK, "append msaa conv");
  CHECK(fcapRunAppend(&base, &m_pres, &err) == FCAP_OK, "append msaa present");

  CHECK(fcapCompareRuns(&base, &base, NULL, 0, &rep) == FCAP_CMP_PASS &&
        rep.checked_count == 5u && rep.waived_count == 6u,
        "standalone self-check with documented MSAA must PASS (checked=%u waived=%u reason=%s detail=%s)",
        rep.checked_count, rep.waived_count, fcapCmpReasonName(rep.reason), rep.detail);

  char ref_tsv[PATH_MAX], cand_tsv[PATH_MAX];
  snprintf(ref_tsv, sizeof(ref_tsv), "%s/msaa_ref.tsv", dir);
  snprintf(cand_tsv, sizeof(cand_tsv), "%s/msaa_cand.tsv", dir);
  CHECK(fcapRunWriteTsv(ref_tsv, &base, &err) == FCAP_OK, "write msaa_ref.tsv: %s", err.what);
  CHECK(fcapRunWriteTsv(cand_tsv, &base, &err) == FCAP_OK, "write msaa_cand.tsv: %s", err.what);
  CHECK(fcapCompareFiles(ref_tsv, cand_tsv, NULL, 0, &rep) == FCAP_CMP_PASS &&
        rep.checked_count == 5u && rep.waived_count == 6u,
        "TSV round-trip --against with documented MSAA must PASS (%s)", rep.detail);

  // 2. NEG: baseline covered (OK) -> candidate MSAA UNCHECKED must fail COVERAGE_REGRESSION
  buildBaselineRun(&cand);
  FcapRun cov_ref;
  buildBaselineRun(&cov_ref);
  cand.recs[0].status = FCAP_OUT_UNCHECKED;
  cand.recs[0].bytes = 0u;
  memset(&cand.recs[0].sha256, 0, sizeof(cand.recs[0].sha256));
  snprintf(cand.recs[0].label, sizeof(cand.recs[0].label), "msaa_samples_gt_1");
  CHECK(fcapCompareRuns(&cov_ref, &cand, NULL, 0, &rep) == FCAP_CMP_COVERAGE_REGRESSION &&
        rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &cov_ref.recs[0].op_id),
        "baseline OK -> candidate msaa_samples_gt_1 MUST fail COVERAGE_REGRESSION (got %s: %s)",
        fcapCmpReasonName(rep.reason), rep.detail);
  fcapRunFree(&cand);

  // Also test baseline OK -> candidate msaa_initial_contents_unsupported -> COVERAGE_REGRESSION.
  FcapRun cov_init_ref, cov_init_cand;
  buildBaselineRun(&cov_init_ref);
  buildBaselineRun(&cov_init_cand);
  const uint8_t init_px[4] = {1, 2, 3, 4};
  FcapOutRec ok_init = makeOutRec(0, 0, 0, 0, FCAP_OUT_TEX_UAV, "tex:14", "cap_unchecked:init",
                                  init_px, sizeof(init_px), "covered_init");
  fcapRunAppend(&cov_init_ref, &ok_init, &err);
  fcapRunAppend(&cov_init_cand, &m_init, &err);
  CHECK(fcapCompareRuns(&cov_init_ref, &cov_init_cand, NULL, 0, &rep) == FCAP_CMP_COVERAGE_REGRESSION &&
        rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &ok_init.op_id),
        "baseline OK -> candidate msaa_initial_contents_unsupported MUST fail COVERAGE_REGRESSION (got %s)",
        fcapCmpReasonName(rep.reason));
  fcapRunFree(&cov_init_ref);
  fcapRunFree(&cov_init_cand);
  fcapRunFree(&cov_ref);

  // 3. NEG: non-MSAA unchecked reasons must fail UNCHECKED_WRITE on both self-check and --against.
  const char *non_msaa_reasons[] = {"readback_failed", "unsupported_format", "lazy_texture", "msaa_other"};
  for (size_t i = 0; i < sizeof(non_msaa_reasons) / sizeof(non_msaa_reasons[0]); i++) {
    FcapRun nr;
    buildBaselineRun(&nr);
    FcapOutRec u = makeUncheckedRec(0, 5, 0, 0, FCAP_OUT_COLOR, "tex:20", "slot0", non_msaa_reasons[i]);
    fcapRunAppend(&nr, &u, &err);
    CHECK(fcapCompareRuns(&nr, &nr, NULL, 0, &rep) == FCAP_CMP_UNCHECKED_WRITE &&
          rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &u.op_id),
          "non-MSAA reason '%s' MUST fail UNCHECKED_WRITE (got %s)",
          non_msaa_reasons[i], fcapCmpReasonName(rep.reason));
    fcapRunFree(&nr);
  }

  // 4. NEG: mismatched UNCHECKED reason (msaa_samples_gt_1 vs readback_failed) -> UNCHECKED_WRITE.
  {
    FcapRun ra, rb;
    buildBaselineRun(&ra);
    buildBaselineRun(&rb);
    FcapOutRec ua = makeUncheckedRec(0, 5, 0, 0, FCAP_OUT_COLOR, "tex:14", "slot0", "msaa_samples_gt_1");
    FcapOutRec ub = makeUncheckedRec(0, 5, 0, 0, FCAP_OUT_COLOR, "tex:14", "slot0", "readback_failed");
    fcapRunAppend(&ra, &ua, &err);
    fcapRunAppend(&rb, &ub, &err);
    CHECK(fcapCompareRuns(&ra, &rb, NULL, 0, &rep) == FCAP_CMP_UNCHECKED_WRITE,
          "mismatched UNCHECKED reasons must fail UNCHECKED_WRITE (got %s)", fcapCmpReasonName(rep.reason));
    fcapRunFree(&ra);
    fcapRunFree(&rb);
  }

  // 5. NEG: forged MSAA labels on non-texture kind, non-zero op_id/wrong sub for init, or non-zero bytes/sha.
  {
    FcapRun forged;
    buildBaselineRun(&forged);
    FcapOutRec bad_buf = makeUncheckedRec(0, 5, 0, 0, FCAP_OUT_BUF, "buf:10", "range0", "msaa_samples_gt_1");
    fcapRunAppend(&forged, &bad_buf, &err);
    CHECK(fcapCompareRuns(&forged, &forged, NULL, 0, &rep) == FCAP_CMP_UNCHECKED_WRITE,
          "forged msaa_samples_gt_1 on FCAP_OUT_BUF must fail UNCHECKED_WRITE");
    fcapRunFree(&forged);

    buildBaselineRun(&forged);
    FcapOutRec bad_init_op = makeUncheckedRec(0, 1, 0, 0, FCAP_OUT_TEX_UAV, "tex:14", "cap_unchecked:init",
                                              "msaa_initial_contents_unsupported");
    fcapRunAppend(&forged, &bad_init_op, &err);
    CHECK(fcapCompareRuns(&forged, &forged, NULL, 0, &rep) == FCAP_CMP_UNCHECKED_WRITE,
          "msaa_initial_contents_unsupported on non-zero op_id must fail UNCHECKED_WRITE");
    fcapRunFree(&forged);

    buildBaselineRun(&forged);
    FcapOutRec bad_bytes = m_color;
    bad_bytes.bytes = 16u;
    fcapRunAppend(&forged, &bad_bytes, &err);
    CHECK(fcapCompareRuns(&forged, &forged, NULL, 0, &rep) == FCAP_CMP_UNCHECKED_WRITE,
          "msaa_samples_gt_1 with non-zero bytes must fail UNCHECKED_WRITE");
    fcapRunFree(&forged);

    buildBaselineRun(&forged);
    FcapOutRec bad_sha = m_color;
    bad_sha.sha256.b[0] = 1u;
    fcapRunAppend(&forged, &bad_sha, &err);
    CHECK(fcapCompareRuns(&forged, &forged, NULL, 0, &rep) == FCAP_CMP_UNCHECKED_WRITE,
          "msaa_samples_gt_1 with non-zero sha256 must fail UNCHECKED_WRITE");
    fcapRunFree(&forged);

    // Forged msaa_samples_gt_1 op_id / subkey contract violations must fail UNCHECKED_WRITE.
    FcapOutRec forged_msaa_cases[] = {
      makeUncheckedRec(0, 0, 0, 0, FCAP_OUT_COLOR, "tex:14", "slot0", "msaa_samples_gt_1"), // zero op_id
      makeUncheckedRec(FCAP_QUEUE_LANE + 1u, 1, 0, 0, FCAP_OUT_COLOR, "tex:14", "slot0", "msaa_samples_gt_1"), // bad queue
      makeUncheckedRec(0, 4, 0, 0, FCAP_OUT_COLOR, "tex:14", "slot8", "msaa_samples_gt_1"), // slot8 on COLOR
      makeUncheckedRec(0, 4, 0, 0, FCAP_OUT_DEPTH, "tex:15", "depth", "msaa_samples_gt_1"), // arbitrary sub on DEPTH
      makeUncheckedRec(0, 4, 0, 0, FCAP_OUT_DEPTH, "tex:15", "slot0", "msaa_samples_gt_1"), // slot0 on DEPTH
      makeUncheckedRec(0, 4, 0, 0, FCAP_OUT_TEX_UAV, "tex:14", "cap_unchecked:init", "msaa_samples_gt_1"), // forged sub on TEX_UAV
      makeUncheckedRec(0, 4, 0, 0, FCAP_OUT_TEX_UAV, "tex:14", "l0:s0:p0x", "msaa_samples_gt_1"), // trailing junk
      makeUncheckedRec(0, 4, 0, 0, FCAP_OUT_PRESENT, "tex:14", "slot0", "msaa_samples_gt_1"), // bad present sub
      makeUncheckedRec(FCAP_QUEUE_LANE, 0, 1, 0, FCAP_OUT_COLOR, "tex:14", "slot0", "msaa_samples_gt_1"), // COLOR on lane 16
      makeUncheckedRec(FCAP_QUEUE_LANE, 0, 1, 0, FCAP_OUT_DEPTH, "tex:15", "slot8", "msaa_samples_gt_1"), // DEPTH on lane 16
      makeUncheckedRec(FCAP_QUEUE_LANE, 0, 1, 0, FCAP_OUT_PRESENT, "tex:14", "present", "msaa_samples_gt_1"), // PRESENT on lane 16
      makeUncheckedRec(FCAP_QUEUE_LANE, 0, 1, 0, FCAP_OUT_TEX_UAV, "tex:14", "l0:s0:p0", "msaa_samples_gt_1"), // l:s:p on lane 16
    };
    for (size_t fi = 0; fi < sizeof(forged_msaa_cases) / sizeof(forged_msaa_cases[0]); fi++) {
      buildBaselineRun(&forged);
      fcapRunAppend(&forged, &forged_msaa_cases[fi], &err);
      CHECK(fcapCompareRuns(&forged, &forged, NULL, 0, &rep) == FCAP_CMP_UNCHECKED_WRITE,
            "B3 forged msaa_samples_gt_1 case %zu must fail UNCHECKED_WRITE (got %s)",
            fi, fcapCmpReasonName(rep.reason));
      fcapRunFree(&forged);
    }

    // Ref UNCHECKED (msaa) vs Cand OK -> UNCHECKED_WRITE (fail-closed status mismatch).
    FcapRun ru, co;
    buildBaselineRun(&ru);
    buildBaselineRun(&co);
    fcapRunAppend(&ru, &m_color, &err);
    FcapOutRec ok_c = makeOutRec(0, 4, 0, 0, FCAP_OUT_COLOR, "tex:14", "slot0", init_px, sizeof(init_px), "ok");
    fcapRunAppend(&co, &ok_c, &err);
    CHECK(fcapCompareRuns(&ru, &co, NULL, 0, &rep) == FCAP_CMP_UNCHECKED_WRITE,
          "ref UNCHECKED(msaa) vs cand OK must fail UNCHECKED_WRITE");
    fcapRunFree(&ru);
    fcapRunFree(&co);
  }
  fcapRunFree(&base);

  // 6. FcapMsaaTracker conservative liveness tests (shared by capture.c and replay.m --perf).
  MockMsaaTable mt;
  memset(&mt, 0, sizeof(mt));
  // h=1: 8x8 RGBA8 4x MSAA, 1 slice; h=2: 8x8 D32S8 4x MSAA, 1 slice;
  // h=3: 8x8 RGBA8 4x MSAA, 2 slices; h=4: view of h=3 slice 1; h=5: 8x8 1x single-sample target
  mt.present[1] = 1; mt.info[1] = (FcapMsaaTexInfo){.format=70u,.type=4u,.width=8u,.height=8u,.depth=1u,.levels=1u,.slices=1u,.samples=4u,.usage=4u};
  mt.present[2] = 1; mt.info[2] = (FcapMsaaTexInfo){.format=260u,.type=4u,.width=8u,.height=8u,.depth=1u,.levels=1u,.slices=1u,.samples=4u,.usage=4u};
  mt.present[3] = 1; mt.info[3] = (FcapMsaaTexInfo){.format=70u,.type=5u,.width=8u,.height=8u,.depth=1u,.levels=1u,.slices=2u,.samples=4u,.usage=4u};
  mt.present[4] = 1; mt.info[4] = (FcapMsaaTexInfo){.parent=3u,.format=70u,.type=4u,.width=8u,.height=8u,.depth=1u,.levels=1u,.slices=1u,.samples=4u,.base_slice=1u,.is_view=1u};
  mt.present[5] = 1; mt.info[5] = (FcapMsaaTexInfo){.format=70u,.type=2u,.width=8u,.height=8u,.depth=1u,.levels=1u,.slices=1u,.samples=1u,.usage=5u};

  // 6a. Unused -> needs_init=0; invalid/OOB handle -> fail-closed 1.
  {
    FcapMsaaTracker tr;
    CHECK(fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt), "init tr");
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 0, "unused MSAA needs_init=0");
    CHECK(fcapMsaaNeedsInit(&tr, 0u) == 1 && fcapMsaaNeedsInit(&tr, 99u) == 1, "invalid/OOB handle fails closed");
    fcapMsaaTrackerFree(&tr);
  }
  // 6b. Full-dim EXEC_CLEAR -> EXEC_LOAD -> EXEC_COPY_BLIT resolve -> needs_init=0.
  {
    FcapMsaaTracker tr;
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    ExecOp ops[3] = {{EXEC_OP_PASS, 0}, {EXEC_OP_PASS, 1}, {EXEC_OP_COPY, 0}};
    ExecPass ps[2] = {0};
    ps[0].color[0] = (ExecTarget){.texture = 1u, .load = EXEC_CLEAR}; ps[0].width = 8u; ps[0].height = 8u;
    ps[1].color[0] = (ExecTarget){.texture = 1u, .load = EXEC_LOAD};  ps[1].width = 8u; ps[1].height = 8u;
    ExecCopy cp = {.kind = EXEC_COPY_BLIT, .from_texture = 1u, .to_texture = 5u};
    ExecStream s = {.nops = 3, .ops = ops, .npasses = 2, .passes = ps, .ncopies = 1, .copies = &cp};
    fcapMsaaNoteStream(&tr, 0u, &s);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 0, "CLEAR -> LOAD -> BLIT resolve on same queue needs_init=0");
    fcapMsaaTrackerFree(&tr);
  }
  // 6c. Full-dim EXEC_DISCARD -> needs_init=0; EXEC_LOAD first -> 1; read_only with EXEC_CLEAR -> 1.
  {
    FcapMsaaTracker tr;
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    ExecOp op0 = {EXEC_OP_PASS, 0};
    ExecPass p = {0};
    p.color[0] = (ExecTarget){.texture = 1u, .load = EXEC_DISCARD}; p.width = 8u; p.height = 8u;
    ExecStream s = {.nops = 1, .ops = &op0, .npasses = 1, .passes = &p};
    fcapMsaaNoteStream(&tr, 0u, &s);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 0, "EXEC_DISCARD full-dim needs_init=0");
    fcapMsaaTrackerFree(&tr);

    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    p.color[0] = (ExecTarget){.texture = 1u, .load = EXEC_LOAD};
    fcapMsaaNoteStream(&tr, 0u, &s);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 1, "EXEC_LOAD first needs_init=1");
    fcapMsaaTrackerFree(&tr);

    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    p.color[0] = (ExecTarget){.texture = 1u, .load = EXEC_CLEAR, .read_only = 1u};
    fcapMsaaNoteStream(&tr, 0u, &s);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 1, "read_only attachment needs_init=1");
    fcapMsaaTrackerFree(&tr);

    // EXEC_DISCARD -> EXEC_LOAD and EXEC_CLEAR(discard_after=1) -> EXEC_LOAD must set needs_init=1.
    ExecOp ops2[2] = {{EXEC_OP_PASS, 0}, {EXEC_OP_PASS, 1}};
    ExecPass ps2[2] = {0};
    ps2[0].color[0] = (ExecTarget){.texture = 1u, .load = EXEC_DISCARD}; ps2[0].width = 8u; ps2[0].height = 8u;
    ps2[1].color[0] = (ExecTarget){.texture = 1u, .load = EXEC_LOAD};    ps2[1].width = 8u; ps2[1].height = 8u;
    ExecStream s2 = {.nops = 2, .ops = ops2, .npasses = 2, .passes = ps2};
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    fcapMsaaNoteStream(&tr, 0u, &s2);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 1, "EXEC_DISCARD followed by EXEC_LOAD must set needs_init=1");
    fcapMsaaTrackerFree(&tr);

    ps2[0].color[0] = (ExecTarget){.texture = 1u, .load = EXEC_CLEAR, .discard_after = 1u};
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    fcapMsaaNoteStream(&tr, 0u, &s2);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 1, "EXEC_CLEAR(discard_after=1) followed by EXEC_LOAD must set needs_init=1");
    fcapMsaaTrackerFree(&tr);

    // P1(EXEC_CLEAR, discard_after=0) -> P2(EXEC_LOAD, discard_after=1) -> P3(EXEC_LOAD) must set needs_init=1
    // (exec_metal.m passes_join_metal merges P1+P2 with MTLStoreActionDontCare so RAM is never written).
    ExecOp ops3[3] = {{EXEC_OP_PASS, 0}, {EXEC_OP_PASS, 1}, {EXEC_OP_PASS, 2}};
    ExecPass ps3[3] = {0};
    ps3[0].color[0] = (ExecTarget){.texture = 1u, .load = EXEC_CLEAR, .discard_after = 0u}; ps3[0].width = 8u; ps3[0].height = 8u;
    ps3[1].color[0] = (ExecTarget){.texture = 1u, .load = EXEC_LOAD,  .discard_after = 1u}; ps3[1].width = 8u; ps3[1].height = 8u;
    ps3[2].color[0] = (ExecTarget){.texture = 1u, .load = EXEC_LOAD,  .discard_after = 0u}; ps3[2].width = 8u; ps3[2].height = 8u;
    ExecStream s2_ok = {.nops = 2, .ops = ops3, .npasses = 3, .passes = ps3};
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    fcapMsaaNoteStream(&tr, 0u, &s2_ok);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 0, "B1 P1(CLEAR) -> P2(LOAD, discard_after=1) with no P3 stays 0");
    fcapMsaaTrackerFree(&tr);

    ExecStream s3_bad = {.nops = 3, .ops = ops3, .npasses = 3, .passes = ps3};
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    fcapMsaaNoteStream(&tr, 0u, &s3_bad);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 1, "B1 P1(CLEAR) -> P2(LOAD, discard_after=1) -> P3(LOAD) MUST set needs_init=1");
    fcapMsaaTrackerFree(&tr);
  }
  // 6d. Partial pass dims (4x8 < 8x8) followed by EXEC_LOAD -> needs_init=1.
  {
    FcapMsaaTracker tr;
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    ExecOp ops[2] = {{EXEC_OP_PASS, 0}, {EXEC_OP_PASS, 1}};
    ExecPass ps[2] = {0};
    ps[0].color[0] = (ExecTarget){.texture = 1u, .load = EXEC_CLEAR}; ps[0].width = 4u; ps[0].height = 8u;
    ps[1].color[0] = (ExecTarget){.texture = 1u, .load = EXEC_LOAD};  ps[1].width = 8u; ps[1].height = 8u;
    ExecStream s = {.nops = 2, .ops = ops, .npasses = 2, .passes = ps};
    fcapMsaaNoteStream(&tr, 0u, &s);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 1, "partial-dim CLEAR then LOAD needs_init=1");
    fcapMsaaTrackerFree(&tr);
  }
  // 6e. Same-pass conflict: color[0] CLEAR + color[1] LOAD on same MSAA root -> needs_init=1.
  {
    FcapMsaaTracker tr;
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    ExecOp op0 = {EXEC_OP_PASS, 0};
    ExecPass p = {0};
    p.color[0] = (ExecTarget){.texture = 1u, .load = EXEC_CLEAR};
    p.color[1] = (ExecTarget){.texture = 1u, .load = EXEC_LOAD};
    p.width = 8u; p.height = 8u;
    ExecStream s = {.nops = 1, .ops = &op0, .npasses = 1, .passes = &p};
    fcapMsaaNoteStream(&tr, 0u, &s);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 1, "same-pass CLEAR+LOAD conflict needs_init=1");
    fcapMsaaTrackerFree(&tr);
  }
  // 6f. Bindless view_row (even on a view handle) overrides CLEAR -> needs_init=1.
  {
    FcapMsaaTracker tr;
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    ExecOp op0 = {EXEC_OP_PASS, 0};
    ExecPass p = {0};
    p.color[0] = (ExecTarget){.texture = 3u, .load = EXEC_CLEAR}; p.width = 8u; p.height = 8u; p.layers = 2u;
    ExecStream s = {.nops = 1, .ops = &op0, .npasses = 1, .passes = &p};
    fcapMsaaNoteStream(&tr, 0u, &s);
    CHECK(fcapMsaaNeedsInit(&tr, 3u) == 0, "cleared 2-slice MSAA before view_row -> 0");
    fcapMsaaNoteViewRow(&tr, 4u, 0u); // view handle 4 -> parent 3.
    CHECK(fcapMsaaNeedsInit(&tr, 3u) == 1, "bindless view_row on view of MSAA -> needs_init=1");
    fcapMsaaTrackerFree(&tr);
  }
  // 6g. Combined D32S8 (format=260): depth cleared, stencil loaded -> 1; depth cleared & stencil unused -> 0.
  {
    FcapMsaaTracker tr;
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    ExecOp ops[2] = {{EXEC_OP_PASS, 0}, {EXEC_OP_PASS, 1}};
    ExecPass ps[2] = {0};
    ps[0].depth   = (ExecTarget){.texture = 2u, .load = EXEC_CLEAR}; ps[0].width = 8u; ps[0].height = 8u;
    ps[1].stencil = (ExecTarget){.texture = 2u, .load = EXEC_LOAD};  ps[1].width = 8u; ps[1].height = 8u;
    ExecStream s1 = {.nops = 1, .ops = ops, .npasses = 2, .passes = ps};
    fcapMsaaNoteStream(&tr, 0u, &s1);
    CHECK(fcapMsaaNeedsInit(&tr, 2u) == 0, "D32S8 depth CLEAR only (stencil never touched) -> 0");
    ExecStream s2 = {.nops = 2, .ops = ops, .npasses = 2, .passes = ps};
    fcapMsaaNoteStream(&tr, 0u, &s2);
    CHECK(fcapMsaaNeedsInit(&tr, 2u) == 1, "D32S8 depth CLEAR then stencil LOAD -> needs_init=1");
    fcapMsaaTrackerFree(&tr);
  }
  // 6h. Cross-queue clear (q0) then load (q1) -> needs_init=1.
  {
    FcapMsaaTracker tr;
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    ExecOp op0 = {EXEC_OP_PASS, 0};
    ExecPass p0 = {0}, p1 = {0};
    p0.color[0] = (ExecTarget){.texture = 1u, .load = EXEC_CLEAR}; p0.width = 8u; p0.height = 8u;
    p1.color[0] = (ExecTarget){.texture = 1u, .load = EXEC_LOAD};  p1.width = 8u; p1.height = 8u;
    ExecStream s0 = {.nops = 1, .ops = &op0, .npasses = 1, .passes = &p0};
    ExecStream s1 = {.nops = 1, .ops = &op0, .npasses = 1, .passes = &p1};
    fcapMsaaNoteStream(&tr, 0u, &s0);
    fcapMsaaNoteStream(&tr, 1u, &s1);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 1, "cross-queue MSAA touch -> needs_init=1");
    fcapMsaaTrackerFree(&tr);
  }
  // 6i. Multi-slice: slice 0 cleared, slice 1 (via view 4) loaded -> needs_init=1.
  {
    FcapMsaaTracker tr;
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    ExecOp ops[2] = {{EXEC_OP_PASS, 0}, {EXEC_OP_PASS, 1}};
    ExecPass ps[2] = {0};
    ps[0].color[0] = (ExecTarget){.texture = 3u, .slice = 0u, .load = EXEC_CLEAR}; ps[0].width = 8u; ps[0].height = 8u;
    ps[1].color[0] = (ExecTarget){.texture = 4u, .slice = 0u, .load = EXEC_LOAD};  ps[1].width = 8u; ps[1].height = 8u;
    ExecStream s = {.nops = 2, .ops = ops, .npasses = 2, .passes = ps};
    fcapMsaaNoteStream(&tr, 0u, &s);
    CHECK(fcapMsaaNeedsInit(&tr, 3u) == 1, "multi-slice: slice 0 cleared, slice 1 loaded via view -> needs_init=1");
    fcapMsaaTrackerFree(&tr);
  }
  // 6j. EXEC_OP_CLEAR full-slice -> 0; partial rect -> 1; CONVERT -> 1.
  {
    FcapMsaaTracker tr;
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    ExecOp ops[2] = {{EXEC_OP_CLEAR, 0}, {EXEC_OP_PASS, 0}};
    ExecClear cl = {.texture = 1u, .level = 0u, .slice = 0u, .plane = 0u, .rects = 0u};
    ExecPass p = {0}; p.color[0] = (ExecTarget){.texture = 1u, .load = EXEC_LOAD}; p.width = 8u; p.height = 8u;
    ExecStream s = {.nops = 2, .ops = ops, .npasses = 1, .passes = &p, .nclears = 1, .clears = &cl};
    fcapMsaaNoteStream(&tr, 0u, &s);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 0, "full-slice EXEC_OP_CLEAR then LOAD -> 0");
    fcapMsaaTrackerFree(&tr);

    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    cl.rects = 1u;
    fcapMsaaNoteStream(&tr, 0u, &s);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 1, "partial-rect EXEC_OP_CLEAR -> needs_init=1");
    fcapMsaaTrackerFree(&tr);

    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    fcapMsaaNoteConvert(&tr, 1u);
    CHECK(fcapMsaaNeedsInit(&tr, 1u) == 1, "CONVERT on MSAA -> needs_init=1");
    fcapMsaaTrackerFree(&tr);

    // One-plane D32S8 (format=260) EXEC_OP_CLEAR loads the untouched plane in exec_metal.m.
    ExecOp op_cl = {EXEC_OP_CLEAR, 0};
    ExecClear cl_ds = {.texture = 2u, .level = 0u, .slice = 0u, .plane = 1u, .rects = 0u};
    ExecStream s_cl = {.nops = 1, .ops = &op_cl, .nclears = 1, .clears = &cl_ds};
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    fcapMsaaNoteStream(&tr, 0u, &s_cl);
    CHECK(fcapMsaaNeedsInit(&tr, 2u) == 1, "B1 D32S8 one-plane EXEC_OP_CLEAR(plane=1) with uncleared stencil -> needs_init=1");
    fcapMsaaTrackerFree(&tr);

    cl_ds.plane = 2u;
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    fcapMsaaNoteStream(&tr, 0u, &s_cl);
    CHECK(fcapMsaaNeedsInit(&tr, 2u) == 1, "B1 D32S8 one-plane EXEC_OP_CLEAR(plane=2) with uncleared depth -> needs_init=1");
    fcapMsaaTrackerFree(&tr);

    cl_ds.plane = 0u; // clears both planes -> 0.
    fcapMsaaTrackerInit(&tr, 10u, mockMsaaLookup, &mt);
    fcapMsaaNoteStream(&tr, 0u, &s_cl);
    CHECK(fcapMsaaNeedsInit(&tr, 2u) == 0, "B1 D32S8 both-plane EXEC_OP_CLEAR(plane=0) -> needs_init=0");
    fcapMsaaTrackerFree(&tr);
  }

  // 7. fcapCheckPerfRepeatMsaa (exact gate called by replay.m --perf multi-repeat restore).
  {
    FcapTextureRec texs[2] = {
      {.handle = 1u, .format = 70u, .type = 4u, .width = 8u, .height = 8u, .depth = 1u, .levels = 1u, .slices = 1u, .samples = 4u, .usage = 4u},
      {.handle = 5u, .format = 70u, .type = 2u, .width = 8u, .height = 8u, .depth = 1u, .levels = 1u, .slices = 1u, .samples = 1u, .usage = 5u},
    };
    ExecOp op0 = {EXEC_OP_PASS, 0};
    ExecPass p_clr = {0}, p_load = {0};
    p_clr.color[0]  = (ExecTarget){.texture = 1u, .load = EXEC_CLEAR}; p_clr.width = 8u; p_clr.height = 8u;
    p_load.color[0] = (ExecTarget){.texture = 1u, .load = EXEC_LOAD};  p_load.width = 8u; p_load.height = 8u;
    FcapItemRec it_clr = {.kind = FCAP_ITEM_SUBMIT, .id = {0, 1, 0, 0},
                          .u.submit = {.nops = 1, .ops = &op0, .npasses = 1, .passes = &p_clr}};
    FcapItemRec it_load = {.kind = FCAP_ITEM_SUBMIT, .id = {0, 1, 0, 0},
                           .u.submit = {.nops = 1, .ops = &op0, .npasses = 1, .passes = &p_load}};
    char why[320] = {0};

    // Cleared MSAA (no unchecked) -> PASS.
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, NULL, 0, NULL, 0, &it_clr, 1, NULL, 0, why) == 1,
          "perf-repeat cleared MSAA must PASS (%s)", why);

    // Cleared MSAA with legacy capture msaa_initial_contents_unsupported (sub_id="init") -> PASS.
    FcapUncheckedRec u_msaa;
    memset(&u_msaa, 0, sizeof(u_msaa));
    snprintf(u_msaa.resource_kind, sizeof(u_msaa.resource_kind), "tex");
    snprintf(u_msaa.resource_id, sizeof(u_msaa.resource_id), "tex:1");
    snprintf(u_msaa.sub_id, sizeof(u_msaa.sub_id), "init");
    snprintf(u_msaa.reason, sizeof(u_msaa.reason), "msaa_initial_contents_unsupported");
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, NULL, 0, NULL, 0, &it_clr, 1, &u_msaa, 1, why) == 1,
          "perf-repeat cleared MSAA with msaa_initial_contents_unsupported must PASS (%s)", why);

    // Loaded MSAA -> refused.
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, NULL, 0, NULL, 0, &it_load, 1, NULL, 0, why) == 0,
          "perf-repeat loaded MSAA must be REFUSED");

    // Cleared MSAA bound in active view_row -> refused.
    FcapViewRowRec vr = {.row = 1u, .generation = 1u, .read_handle = 1u, .write_handle = 0u};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, NULL, 0, &vr, 1, &it_clr, 1, NULL, 0, why) == 0,
          "perf-repeat MSAA in active view_row must be REFUSED");

    // Non-MSAA unchecked initial texture -> refused.
    FcapUncheckedRec u_non = u_msaa;
    snprintf(u_non.resource_id, sizeof(u_non.resource_id), "tex:5");
    snprintf(u_non.sub_id, sizeof(u_non.sub_id), "l0:s0:p0");
    snprintf(u_non.reason, sizeof(u_non.reason), "read_tex_plane_failed");
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, NULL, 0, NULL, 0, &it_clr, 1, &u_non, 1, why) == 0,
          "perf-repeat non-MSAA unchecked tex must be REFUSED");

    // Forged msaa_initial_contents_unsupported pointing to non-MSAA tex:5 -> refused.
    FcapUncheckedRec u_forge = u_msaa;
    snprintf(u_forge.resource_id, sizeof(u_forge.resource_id), "tex:5");
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, NULL, 0, NULL, 0, &it_clr, 1, &u_forge, 1, why) == 0,
          "perf-repeat forged MSAA unchecked pointing to 1x tex:5 must be REFUSED");

    // Malformed resource_id or wrong sub_id -> refused.
    FcapUncheckedRec u_badid = u_msaa;
    snprintf(u_badid.resource_id, sizeof(u_badid.resource_id), "tex:1x");
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, NULL, 0, NULL, 0, &it_clr, 1, &u_badid, 1, why) == 0,
          "perf-repeat malformed tex:1x must be REFUSED");
    FcapUncheckedRec u_badsub = u_msaa;
    snprintf(u_badsub.sub_id, sizeof(u_badsub.sub_id), "l0:s0:p0");
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, NULL, 0, NULL, 0, &it_clr, 1, &u_badsub, 1, why) == 0,
          "perf-repeat non-init sub_id must be REFUSED");

    // generation == 0 view row on a written MSAA texture must still be refused.
    FcapViewRowRec vr_gen0 = {.row = 2u, .generation = 0u, .read_handle = 1u, .write_handle = 0u};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, NULL, 0, &vr_gen0, 1, &it_clr, 1, NULL, 0, why) == 0,
          "B2 perf-repeat MSAA in generation==0 view_row written by pass must be REFUSED");

    // A never-written read-only MSAA dummy texture (bound via read_handle
    // only, direct or via MSAA view, with or without msaa_initial_contents_unsupported) cannot mutate
    // across --perf repeats -> must pass.
    FcapTexViewRec v_msaa = {.handle = 2u, .parent = 1u, .format = 70u, .type = 4u,
                             .level = 0u, .levels = 1u, .slice = 0u, .slices = 1u};
    FcapViewRowRec vr_ro_base = {.row = 23u, .generation = 1u, .read_handle = 1u, .write_handle = 0u};
    FcapViewRowRec vr_ro_view = {.row = 23u, .generation = 1u, .read_handle = 2u, .write_handle = 0u};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, NULL, 0, &vr_ro_base, 1, NULL, 0, NULL, 0, why) == 1,
          "never-written read-only MSAA base in view_row must PASS --perf repeats (%s)", why);
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, &v_msaa, 1, &vr_ro_view, 1, NULL, 0, &u_msaa, 1, why) == 1,
          "never-written read-only MSAA view + msaa_initial_contents_unsupported must PASS --perf repeats (%s)", why);

    // Negative controls: any write path targeting an MSAA base or view must still fail closed.
    // (a) UAV write_handle != 0 (both direct base handle and MSAA view)
    FcapViewRowRec vr_uav_base = {.row = 24u, .generation = 1u, .read_handle = 0u, .write_handle = 1u};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, NULL, 0, &vr_uav_base, 1, NULL, 0, &u_msaa, 1, why) == 0,
          "MSAA base with write_handle != 0 in view_row must be REFUSED on --perf repeats");
    FcapViewRowRec vr_uav_view = {.row = 24u, .generation = 1u, .read_handle = 2u, .write_handle = 2u};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, &v_msaa, 1, &vr_uav_view, 1, NULL, 0, &u_msaa, 1, why) == 0,
          "MSAA view with write_handle != 0 in view_row must be REFUSED on --perf repeats");
    // (b) EXEC_OP_COPY destination (TEXTURE / SCALE) targeting MSAA view
    ExecOp op_cp = {EXEC_OP_COPY, 0};
    ExecCopy cp_to_msaa = {.kind = EXEC_COPY_TEXTURE, .from_texture = 5u, .to_texture = 2u};
    FcapItemRec it_cp = {.kind = FCAP_ITEM_SUBMIT, .id = {0, 1, 0, 0},
                         .u.submit = {.nops = 1, .ops = &op_cp, .ncopies = 1, .copies = &cp_to_msaa}};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, &v_msaa, 1, &vr_ro_view, 1, &it_cp, 1, &u_msaa, 1, why) == 0,
          "MSAA view written by EXEC_OP_COPY while bound in view_row must be REFUSED");
    ExecCopy cp_scale_msaa = {.kind = EXEC_COPY_SCALE, .from_texture = 5u, .to_texture = 2u};
    FcapItemRec it_cps = {.kind = FCAP_ITEM_SUBMIT, .id = {0, 1, 0, 0},
                          .u.submit = {.nops = 1, .ops = &op_cp, .ncopies = 1, .copies = &cp_scale_msaa}};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, &v_msaa, 1, &vr_ro_view, 1, &it_cps, 1, &u_msaa, 1, why) == 0,
          "MSAA view written by EXEC_COPY_SCALE while bound in view_row must be REFUSED");
    // (c) EXEC_OP_CLEAR targeting MSAA base
    ExecOp op_cl = {EXEC_OP_CLEAR, 0};
    ExecClear cl_msaa = {.texture = 1u, .level = 0u, .slice = 0u, .plane = 0u};
    FcapItemRec it_cl = {.kind = FCAP_ITEM_SUBMIT, .id = {0, 1, 0, 0},
                         .u.submit = {.nops = 1, .ops = &op_cl, .nclears = 1, .clears = &cl_msaa}};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, &v_msaa, 1, &vr_ro_view, 1, &it_cl, 1, &u_msaa, 1, why) == 0,
          "MSAA base written by EXEC_OP_CLEAR while bound in view_row must be REFUSED");
    // (d) FCAP_ITEM_CONVERT touching MSAA view
    GpuConvertJob cj_msaa = {.texture = 2u, .to_title = 0u};
    FcapItemRec it_cv = {.kind = FCAP_ITEM_CONVERT, .id = {16, 1, 0, 0},
                         .u.convert = {.njobs = 1, .jobs = &cj_msaa}};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, &v_msaa, 1, &vr_ro_view, 1, &it_cv, 1, &u_msaa, 1, why) == 0,
          "MSAA view touched by FCAP_ITEM_CONVERT must be REFUSED");
    // (e) MSAA texture written by pass (color, depth, or stencil) via view handle without full clear
    ExecPass p_load_msaa_v = {0};
    p_load_msaa_v.color[0] = (ExecTarget){.texture = 2u, .load = EXEC_LOAD};
    p_load_msaa_v.width = 8u; p_load_msaa_v.height = 8u;
    FcapItemRec it_load_mv = {.kind = FCAP_ITEM_SUBMIT, .id = {0, 1, 0, 0},
                              .u.submit = {.nops = 1, .ops = &op0, .npasses = 1, .passes = &p_load_msaa_v}};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, &v_msaa, 1, NULL, 0, &it_load_mv, 1, NULL, 0, why) == 0,
          "MSAA written via color view handle with EXEC_LOAD must be REFUSED");
    ExecPass p_depth_msaa = {0};
    p_depth_msaa.depth = (ExecTarget){.texture = 2u, .load = EXEC_LOAD};
    p_depth_msaa.width = 8u; p_depth_msaa.height = 8u;
    FcapItemRec it_depth_m = {.kind = FCAP_ITEM_SUBMIT, .id = {0, 1, 0, 0},
                              .u.submit = {.nops = 1, .ops = &op0, .npasses = 1, .passes = &p_depth_msaa}};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, &v_msaa, 1, NULL, 0, &it_depth_m, 1, NULL, 0, why) == 0,
          "MSAA written via depth view handle with EXEC_LOAD must be REFUSED");
    ExecPass p_stencil_msaa = {0};
    p_stencil_msaa.stencil = (ExecTarget){.texture = 1u, .load = EXEC_LOAD};
    p_stencil_msaa.width = 8u; p_stencil_msaa.height = 8u;
    FcapItemRec it_stencil_m = {.kind = FCAP_ITEM_SUBMIT, .id = {0, 1, 0, 0},
                                .u.submit = {.nops = 1, .ops = &op0, .npasses = 1, .passes = &p_stencil_msaa}};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, NULL, 0, NULL, 0, &it_stencil_m, 1, NULL, 0, why) == 0,
          "MSAA written via stencil base handle with EXEC_LOAD must be REFUSED");

    // Same-handle view overriding non-MSAA base handle 5 with a view of MSAA handle 1 -> refused when loaded.
    FcapTexViewRec v_override = {.handle = 5u, .parent = 1u, .format = 70u, .type = 4u, .level = 0u, .levels = 1u, .slice = 0u, .slices = 1u};
    ExecPass p_load_v = {0};
    p_load_v.color[0] = (ExecTarget){.texture = 5u, .load = EXEC_LOAD}; p_load_v.width = 8u; p_load_v.height = 8u;
    FcapItemRec it_load_v = {.kind = FCAP_ITEM_SUBMIT, .id = {0, 1, 0, 0},
                             .u.submit = {.nops = 1, .ops = &op0, .npasses = 1, .passes = &p_load_v}};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, &v_override, 1, NULL, 0, &it_load_v, 1, NULL, 0, why) == 0,
          "B2 same-handle view overriding 1x handle 5 with view of MSAA 1 must be REFUSED on load");
    // View handle shadowing any base texture handle (even a read-only MSAA view with zero writes)
    // must be refused up front so repeat restore cannot collide with handle_map[5].
    FcapViewRowRec vr_ro_override = {.row = 25u, .generation = 1u, .read_handle = 5u, .write_handle = 0u};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, &v_override, 1, &vr_ro_override, 1, NULL, 0, &u_msaa, 1, why) == 0,
          "B1 read-only MSAA view shadowing 1x base handle 5 must be REFUSED even with zero writes");
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, &v_override, 1, NULL, 0, NULL, 0, NULL, 0, why) == 0,
          "B1 view shadowing 1x base handle 5 with no items must be REFUSED unconditionally");

    // View-of-view chain (6 -> 4 -> 1) and cyclic view (1 -> 1) must be refused.
    FcapTexViewRec v_chain[2] = {
      {.handle = 4u, .parent = 1u, .format = 70u, .type = 4u, .levels = 1u, .slices = 1u},
      {.handle = 6u, .parent = 4u, .format = 70u, .type = 4u, .levels = 1u, .slices = 1u},
    };
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, v_chain, 2, NULL, 0, &it_clr, 1, NULL, 0, why) == 0,
          "B2 view-of-view chain must be REFUSED");
    // Separate cyclic-view test (1x handle 5 -> 5) from MSAA-base-shadowing test (handle 1 -> 5)
    // and verify table validation runs unconditionally even without any non-lazy MSAA texture.
    FcapTexViewRec v_cyc_1x = {.handle = 5u, .parent = 5u, .format = 70u, .type = 2u, .levels = 1u, .slices = 1u};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, &v_cyc_1x, 1, NULL, 0, &it_clr, 1, NULL, 0, why) == 0,
          "B2 cyclic view on 1x handle 5 must be REFUSED");
    CHECK(fcapCheckPerfRepeatMsaa(&texs[1], 1, &v_cyc_1x, 1, NULL, 0, NULL, 0, NULL, 0, why) == 0,
          "B2 malformed view table must be REFUSED even when no non-lazy MSAA tex exists");
    FcapTexViewRec v_shadow_only = {.handle = 1u, .parent = 5u, .format = 70u, .type = 2u, .levels = 1u, .slices = 1u};
    CHECK(fcapCheckPerfRepeatMsaa(texs, 2, &v_shadow_only, 1, NULL, 0, &it_clr, 1, NULL, 0, why) == 0,
          "B2 view shadowing MSAA base handle 1 must be REFUSED independently");
    FcapTextureRec texs_lazy_msaa[2] = {texs[0], texs[1]};
    texs_lazy_msaa[0].flags = FCAP_TEX_FLAG_LAZY;
    CHECK(fcapCheckPerfRepeatMsaa(texs_lazy_msaa, 2, &v_shadow_only, 1, NULL, 0, NULL, 0, NULL, 0, why) == 0,
          "B2 view shadowing lazy MSAA base handle 1 must be REFUSED unconditionally");

    // Valid 1x-only capture with sparse handle > 16777216u must pass without hitting the dense ceiling,
    // while a cyclic view at handle > 16777216u is still refused.
    FcapTextureRec hi_1x = {.handle = 16777217u, .format = 70u, .type = 2u, .width = 8u, .height = 8u,
                            .depth = 1u, .levels = 1u, .slices = 1u, .samples = 1u, .usage = 5u};
    FcapTexViewRec hi_view = {.handle = 16777218u, .parent = 16777217u, .format = 70u, .type = 2u,
                              .levels = 1u, .slices = 1u};
    CHECK(fcapCheckPerfRepeatMsaa(&hi_1x, 1, &hi_view, 1, NULL, 0, NULL, 0, NULL, 0, why) == 1,
          "B2 valid 1x capture with handle 16777217 must PASS (%s)", why);
    FcapTexViewRec hi_cyc = {.handle = 16777217u, .parent = 16777217u, .format = 70u, .type = 2u,
                             .levels = 1u, .slices = 1u};
    CHECK(fcapCheckPerfRepeatMsaa(&hi_1x, 1, &hi_cyc, 1, NULL, 0, NULL, 0, NULL, 0, why) == 0,
          "B2 cyclic view at handle 16777217 must still be REFUSED");

    // fcapValidateCaptureUncheckedMsaa: positive and negative controls.
    CHECK(fcapValidateCaptureUncheckedMsaa(&u_msaa, texs, 2, NULL, 0) == 1,
          "B3 valid MSAA capture unchecked record passes");
    CHECK(fcapValidateCaptureUncheckedMsaa(&u_forge, texs, 2, NULL, 0) == 0,
          "B3 1x non-MSAA handle rejected");
    FcapUncheckedRec u_badkind = u_msaa;
    snprintf(u_badkind.resource_kind, sizeof(u_badkind.resource_kind), "bogus");
    CHECK(fcapValidateCaptureUncheckedMsaa(&u_badkind, texs, 2, NULL, 0) == 0,
          "B3 unknown resource_kind rejected");
    FcapUncheckedRec u_emptysub = u_msaa;
    u_emptysub.sub_id[0] = '\0';
    CHECK(fcapValidateCaptureUncheckedMsaa(&u_emptysub, texs, 2, NULL, 0) == 0,
          "B3 empty sub_id rejected");
    FcapUncheckedRec u_nonzero_op = u_msaa;
    u_nonzero_op.op_id.submission = 1u;
    CHECK(fcapValidateCaptureUncheckedMsaa(&u_nonzero_op, texs, 2, NULL, 0) == 0,
          "B3 non-zero op_id rejected");
    FcapTexViewRec v_shadow_msaa = {.handle = 1u, .parent = 5u, .format = 70u, .type = 2u, .levels = 1u, .slices = 1u};
    CHECK(fcapValidateCaptureUncheckedMsaa(&u_msaa, texs, 2, &v_shadow_msaa, 1) == 0,
          "B3 view shadowing MSAA base handle rejected");
  }

  removeCaptureFiles(dir);
}

// The --neg runner

static int runNegSuite(const char *arg_log) {
  int use_synthetic = 0;
  if (!arg_log || !arg_log[0]) {
    fprintf(stderr, "usage: test_fcap --neg <device-loss.log> | --neg --synthetic\n");
    return 2;
  }
  if (strcmp(arg_log, "--synthetic") == 0) {
    use_synthetic = 1;
  }

  char dir[PATH_MAX], trunc_dir[PATH_MAX];
  if (!makeTempDir(dir) || !makeTempDir(trunc_dir)) {
    fprintf(stderr, "NEG setup error: mkdtemp failed\n");
    return 128;
  }
  if (!writeSampleCapture(dir, NULL, NULL) || !copyCaptureDir(dir, trunc_dir)) {
    fprintf(stderr, "NEG setup error: writeSampleCapture failed\n");
    removeCaptureFiles(dir);
    removeCaptureFiles(trunc_dir);
    return 128;
  }

  int failures = 0;
  FcapRun ref, cand;
  buildBaselineRun(&ref);
  FcapCmpReport rep;
  FcapErr err;
  memset(&err, 0, sizeof(err));

  // 1. One trailing byte of an attachment changed
  buildBaselineRun(&cand);
  uint8_t mut_att[19] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19 ^ 0x01u};
  fcapHashBytes(mut_att, sizeof(mut_att), &cand.recs[0].sha256);
  if (fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_HASH_MISMATCH &&
      rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &ref.recs[0].op_id)) {
    printf("[NEG-OK] trailing_byte_mutated -> %s: %s\n", fcapCmpReasonName(rep.reason), rep.detail);
  } else {
    fprintf(stderr, "[NEG-FAIL] trailing_byte_mutated expected HASH_MISMATCH at op0, got %s (%s)\n",
            fcapCmpReasonName(rep.reason), rep.detail);
    failures++;
  }
  fcapRunFree(&cand);

  // 2. One compute write dropped
  buildBaselineRun(&cand);
  memmove(&cand.recs[1], &cand.recs[2], (cand.count - 2) * sizeof(FcapOutRec));
  cand.count--;
  if (fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_MISSING_ID &&
      rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &ref.recs[1].op_id)) {
    printf("[NEG-OK] compute_write_dropped -> %s: %s\n", fcapCmpReasonName(rep.reason), rep.detail);
  } else {
    fprintf(stderr, "[NEG-FAIL] compute_write_dropped expected MISSING_ID at op1, got %s (%s)\n",
            fcapCmpReasonName(rep.reason), rep.detail);
    failures++;
  }
  fcapRunFree(&cand);

  // 3. Two operation IDs swapped
  buildBaselineRun(&cand);
  FcapOutRec tmp = cand.recs[2];
  cand.recs[2] = cand.recs[3];
  cand.recs[3] = tmp;
  if (fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_REORDERED_ID &&
      rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &ref.recs[2].op_id)) {
    printf("[NEG-OK] op_ids_swapped -> %s: %s\n", fcapCmpReasonName(rep.reason), rep.detail);
  } else {
    fprintf(stderr, "[NEG-FAIL] op_ids_swapped expected REORDERED_ID at op2, got %s (%s)\n",
            fcapCmpReasonName(rep.reason), rep.detail);
    failures++;
  }
  fcapRunFree(&cand);

  // 4. One pass missing
  buildBaselineRun(&cand);
  cand.recs[3] = cand.recs[4];
  cand.count--;
  if (fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_MISSING_ID &&
      rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &ref.recs[3].op_id)) {
    printf("[NEG-OK] pass_missing -> %s: %s\n", fcapCmpReasonName(rep.reason), rep.detail);
  } else {
    fprintf(stderr, "[NEG-FAIL] pass_missing expected MISSING_ID at op3, got %s (%s)\n",
            fcapCmpReasonName(rep.reason), rep.detail);
    failures++;
  }
  fcapRunFree(&cand);

  // 5. One extra pass
  buildBaselineRun(&cand);
  const uint8_t ex[8] = {7,7,7,7,7,7,7,7};
  FcapOutRec extra = makeOutRec(0, 99, 0, 0, FCAP_OUT_COLOR, "tex:999", "slot0", ex, sizeof(ex), "extra_pass");
  fcapRunAppend(&cand, &extra, &err);
  if (fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_EXTRA_ID &&
      rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &extra.op_id)) {
    printf("[NEG-OK] pass_extra -> %s: %s\n", fcapCmpReasonName(rep.reason), rep.detail);
  } else {
    fprintf(stderr, "[NEG-FAIL] pass_extra expected EXTRA_ID at extra op, got %s (%s)\n",
            fcapCmpReasonName(rep.reason), rep.detail);
    failures++;
  }
  fcapRunFree(&cand);

  // 6. Truncated capture
  uint8_t *raw = NULL; size_t rlen = 0;
  if (!readRawFile(trunc_dir, "fcap.bin", &raw, &rlen) || rlen < 64 ||
      !writeRawFile(trunc_dir, "fcap.bin", raw, rlen - 32)) {
    free(raw);
    fcapRunFree(&ref);
    removeCaptureFiles(dir);
    removeCaptureFiles(trunc_dir);
    return 128;
  }
  free(raw);
  FcapStatus tst = fcapVerifyDir(trunc_dir, NULL, NULL, &err);
  if (tst == FCAP_E_TRUNCATED) {
    printf("[NEG-OK] truncated_capture -> %s: %s\n", fcapStatusName(tst), err.what);
  } else {
    fprintf(stderr, "[NEG-FAIL] truncated_capture expected TRUNCATED, got %s\n", fcapStatusName(tst));
    failures++;
  }

  // 7. Device-loss log through the result parser (a real log is required for the full 7/7)
  if (!use_synthetic) {
    FcapCmpReason lr = fcapScanLogFile(arg_log, &rep);
    if (lr == FCAP_CMP_LOG_ERROR &&
        (strstr(rep.detail, "[LOST]") != NULL ||
         strstr(rep.detail, "GPU ERROR") != NULL ||
         strstr(rep.detail, "device-lost") != NULL)) {
      printf("[NEG-OK] device_loss_log(%s) -> %s: %s\n", arg_log, fcapCmpReasonName(lr), rep.detail);
    } else {
      fprintf(stderr, "[NEG-FAIL] device_loss_log(%s) expected device-loss LOG_ERROR ([LOST]/GPU ERROR/device-lost), got %s (%s)\n",
              arg_log, fcapCmpReasonName(lr), rep.detail);
      failures++;
    }
  } else {
    const char *synth_r26 =
        "[LOST] ticket 11103 kIOGPUCommandBufferCallbackErrorInnocentVictim\n"
        "[RED] mem: GPU work failed: no memory is given back from now on\n"
        "replay: FAULT device-lost: ticket 11103\n"
        "NOT IDLE\n"
        "exec: tickets 11111 committed, 11111 ended (finishing=0), dead\n";
    FcapCmpReason lr = fcapScanLog(synth_r26, strlen(synth_r26), &rep);
    if (lr == FCAP_CMP_LOG_ERROR) {
      printf("[NEG-OK] device_loss_log(synthetic) -> %s: %s\n", fcapCmpReasonName(lr), rep.detail);
    } else {
      fprintf(stderr, "[NEG-FAIL] device_loss_log(synthetic) expected LOG_ERROR, got %s\n", fcapCmpReasonName(lr));
      failures++;
    }
  }

  // 8. Baseline covered (OK) -> candidate MSAA unchecked must fail COVERAGE_REGRESSION.
  buildBaselineRun(&cand);
  cand.recs[0].status = FCAP_OUT_UNCHECKED;
  cand.recs[0].bytes = 0u;
  memset(&cand.recs[0].sha256, 0, sizeof(cand.recs[0].sha256));
  snprintf(cand.recs[0].label, sizeof(cand.recs[0].label), "msaa_samples_gt_1");
  if (fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_COVERAGE_REGRESSION &&
      rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &ref.recs[0].op_id)) {
    printf("[NEG-OK] msaa_baseline_covered_regression -> %s: %s\n", fcapCmpReasonName(rep.reason), rep.detail);
  } else {
    fprintf(stderr, "[NEG-FAIL] msaa_baseline_covered_regression expected COVERAGE_REGRESSION at op0, got %s (%s)\n",
            fcapCmpReasonName(rep.reason), rep.detail);
    failures++;
  }
  fcapRunFree(&cand);

  // 9. Non-MSAA unchecked reason must fail UNCHECKED_WRITE without unstable.txt.
  {
    FcapRun non_msaa;
    buildBaselineRun(&non_msaa);
    FcapOutRec bad_u = makeUncheckedRec(0, 9, 0, 0, FCAP_OUT_COLOR, "tex:20", "slot0", "readback_failed");
    fcapRunAppend(&non_msaa, &bad_u, &err);
    if (fcapCompareRuns(&non_msaa, &non_msaa, NULL, 0, &rep) == FCAP_CMP_UNCHECKED_WRITE &&
        rep.has_first_op_id && fcapOpIdEqual(&rep.first_op_id, &bad_u.op_id)) {
      printf("[NEG-OK] non_msaa_unchecked -> %s: %s\n", fcapCmpReasonName(rep.reason), rep.detail);
    } else {
      fprintf(stderr, "[NEG-FAIL] non_msaa_unchecked expected UNCHECKED_WRITE, got %s (%s)\n",
              fcapCmpReasonName(rep.reason), rep.detail);
      failures++;
    }
    fcapRunFree(&non_msaa);
  }

  fcapRunFree(&ref);
  removeCaptureFiles(dir);
  removeCaptureFiles(trunc_dir);
  if (failures == 0) {
    if (use_synthetic) {
      printf("test_fcap --neg --synthetic: 8/8 capture/cmp + synthetic log passed (real device-loss log NOT tested)\n");
    } else {
      printf("test_fcap --neg: ALL 9 negative controls failed as expected\n");
    }
    return 0;
  }
  return 1;
}

// Test 6: Parallel fcapVerifyDir (multi-threaded mmap slice & 4-file SHA-256 verification)

static void testParallelVerifyDir(void) {
  char dir[PATH_MAX];
  CHECK(makeTempDir(dir) == 1, "par-verify: makeTempDir");

  // Case A: valid capture with 48 x 16 KiB texture slices (768 KiB >= 256 KiB parallel threshold).
  {
    FcapHeader hdr;
    fcapHeaderInitDefault(&hdr, 2u, 64u, XN_RAW_SAMPLER_ROWS, 5510u, "test-par", "arm64");
    FcapErr err;
    FcapWriter *w = fcapWriterOpen(dir, &hdr, &err);
    CHECK(w != NULL, "par-verify: open ok (%s)", err.what);
    if (w) {
      FcapTextureRec trec = {.handle = 1u, .format = 70u, .type = 2u, .width = 64u, .height = 64u,
                             .depth = 1u, .levels = 1u, .slices = 48u, .samples = 1u, .usage = 1u};
      CHECK(fcapWriteTexture(w, &trec, &err) == FCAP_OK, "par-verify: write texture");
      uint8_t slice_buf[16384];
      for (uint32_t s = 0; s < 48u; s++) {
        for (size_t k = 0; k < sizeof(slice_buf); k++) slice_buf[k] = (uint8_t)((s * 31u + k * 7u) & 0xffu);
        uint64_t off = 0;
        FcapHash sha;
        CHECK(fcapWriterAppendTexSub(w, slice_buf, sizeof(slice_buf), &off, &sha, &err) == FCAP_OK,
              "par-verify: append slice %u", s);
        FcapTexSubRec sr = {.handle = 1u, .level = 0u, .slice = s, .plane = 0u,
                            .width = 64u, .height = 64u, .depth = 1u,
                            .row_bytes = 256u, .data_offset = off, .data_bytes = sizeof(slice_buf),
                            .sha256 = sha};
        CHECK(fcapWriteTexSub(w, &sr, &err) == FCAP_OK, "par-verify: write tex_sub %u", s);
      }
      FcapEndRec end;
      CHECK(fcapWriterClose(w, &end, &err) == FCAP_OK, "par-verify: close ok (%s)", err.what);
    }
    FcapHeader vhdr;
    FcapEndRec vend;
    CHECK(fcapVerifyDir(dir, &vhdr, &vend, &err) == FCAP_OK, "par-verify: valid 48-slice dir PASS (%s)", err.what);

    // Flip 1 byte in textures.bin -> fails closed with FCAP_E_CHECKSUM.
    char tpath[PATH_MAX + 32];
    snprintf(tpath, sizeof(tpath), "%s/textures.bin", dir);
    int fd = open(tpath, O_RDWR);
    CHECK(fd >= 0, "par-verify: open textures.bin for corruption");
    if (fd >= 0) {
      uint8_t b = 0;
      CHECK(pread(fd, &b, 1, 37 * 16384 + 123) == 1, "par-verify: pread byte");
      b ^= 0x80u;
      CHECK(pwrite(fd, &b, 1, 37 * 16384 + 123) == 1, "par-verify: flip byte");
      close(fd);
    }
    FcapStatus st = fcapVerifyDir(dir, &vhdr, &vend, &err);
    CHECK(st == FCAP_E_CHECKSUM, "par-verify: corrupted textures.bin -> CHECKSUM (got %s)", fcapStatusName(st));

    // Truncate textures.bin by 1 byte -> fails closed with FCAP_E_TRUNCATED.
    CHECK(truncate(tpath, 48 * 16384 - 1) == 0, "par-verify: truncate textures.bin");
    st = fcapVerifyDir(dir, &vhdr, &vend, &err);
    CHECK(st == FCAP_E_TRUNCATED, "par-verify: truncated textures.bin -> TRUNCATED (got %s)", fcapStatusName(st));
    removeCaptureFiles(dir);
  }

  // Case B: per-slice SHA-256 mismatch caught in multi-threaded verifyAuxSlices with deterministic lowest index.
  {
    CHECK(makeTempDir(dir) == 1, "par-badslice: makeTempDir");
    FcapHeader hdr;
    fcapHeaderInitDefault(&hdr, 2u, 64u, XN_RAW_SAMPLER_ROWS, 5511u, "test-par-badslice", "arm64");
    FcapErr err;
    FcapWriter *w = fcapWriterOpen(dir, &hdr, &err);
    CHECK(w != NULL, "par-badslice: open ok");
    if (w) {
      FcapTextureRec trec = {.handle = 1u, .format = 70u, .type = 2u, .width = 64u, .height = 64u,
                             .depth = 1u, .levels = 1u, .slices = 48u, .samples = 1u, .usage = 1u};
      CHECK(fcapWriteTexture(w, &trec, &err) == FCAP_OK, "par-badslice: write texture");
      uint8_t slice_buf[16384];
      for (uint32_t s = 0; s < 48u; s++) {
        memset(slice_buf, (int)(s + 1u), sizeof(slice_buf));
        uint64_t off = 0;
        FcapHash sha;
        CHECK(fcapWriterAppendTexSub(w, slice_buf, sizeof(slice_buf), &off, &sha, &err) == FCAP_OK,
              "par-badslice: append slice %u", s);
        // Deliberately poison slice[19] and slice[37] expected hashes while textures.bin whole-file SHA matches.
        if (s == 19u || s == 37u) sha.b[0] ^= 0xffu;
        FcapTexSubRec sr = {.handle = 1u, .level = 0u, .slice = s, .plane = 0u,
                            .width = 64u, .height = 64u, .depth = 1u,
                            .row_bytes = 256u, .data_offset = off, .data_bytes = sizeof(slice_buf),
                            .sha256 = sha};
        CHECK(fcapWriteTexSub(w, &sr, &err) == FCAP_OK, "par-badslice: write tex_sub %u", s);
      }
      FcapEndRec end;
      CHECK(fcapWriterClose(w, &end, &err) == FCAP_OK, "par-badslice: close ok");
    }
    FcapHeader vhdr;
    FcapEndRec vend;
    // Run 5x to confirm strict determinism across multi-threaded worker scheduling (always lowest index 19).
    for (int trial = 0; trial < 5; trial++) {
      FcapStatus st = fcapVerifyDir(dir, &vhdr, &vend, &err);
      CHECK(st == FCAP_E_CHECKSUM, "par-badslice[%d]: bad slice SHA caught -> CHECKSUM (got %s)",
            trial, fcapStatusName(st));
      CHECK(strstr(err.what, "slice[19]") != NULL,
            "par-badslice[%d]: must deterministically report lowest failing slice[19] (got '%s')",
            trial, err.what);
    }
    removeCaptureFiles(dir);
  }
}

static FcapOutRec makeDirtyPageRec(FcapOpId oid, const char *res, uint8_t seed) {
  FcapOutRec r;
  memset(&r, 0, sizeof(r));
  r.op_id = oid;
  r.kind = FCAP_OUT_BUF;
  snprintf(r.resource, sizeof(r.resource), "%s", res);
  snprintf(r.sub, sizeof(r.sub), "page");
  r.status = FCAP_OUT_OK;
  r.bytes = (uint64_t)MEM_PAGE;
  uint8_t b[16];
  memset(b, seed, sizeof(b));
  fcapHashBytes(b, sizeof(b), &r.sha256);
  snprintf(r.label, sizeof(r.label), "dirty_page");
  return r;
}

static void testUnstableDirtyPages(void) {
  FcapErr err;
  FcapUnstableList ul;
  FcapCmpReport rep;
  memset(&err, 0, sizeof(err));

  // 1. Parser fail-closed checks: dirty_pages must require exact op_id + kind=buf + sub=page + ignore + reason.
  const char *bad_cases[] = {
      "q0:s10:l0:o1\tcolor\tdirty_pages\tpage\tignore\tbad_kind_color\n",
      "q0:s10:l0:o1\ttex_uav\tdirty_pages\tpage\tignore\tbad_kind_uav\n",
      "q0:s10:l0:o1\tpresent\tdirty_pages\tpage\tignore\tbad_kind_present\n",
      "q0:s10:l0:o1\tbuf\tdirty_pages\tcopy\tignore\tbad_sub_copy\n",
      "q0:s10:l0:o1\tbuf\tdirty_pages\tpage\tunchecked\tbad_tol_unchecked\n",
      "*\tbuf\tdirty_pages\tpage\tignore\tbad_wildcard_op\n",
      "q0:s10:l0:o1\tbuf\tdirty_pages\tpage\tignore\t   \n",
      "q0:s10:l0:o1\tbuf\tdirty_pages\tpage\tignore\tdup1\nq0:s10:l0:o1\tbuf\tdirty_pages\tpage\tignore\tdup2\n",
  };
  for (size_t i = 0; i < sizeof(bad_cases) / sizeof(bad_cases[0]); i++) {
    CHECK(fcapUnstableParse(bad_cases[i], strlen(bad_cases[i]), &ul, &err) == FCAP_E_SYNTAX,
          "dirty_pages bad syntax #%zu must be rejected", i);
  }

  const char *good_dp = "q0:s2:l0:o1\tbuf\tdirty_pages\tpage\tignore\tatomic_pool_allocator\n";
  CHECK(fcapUnstableParse(good_dp, strlen(good_dp), &ul, &err) == FCAP_OK, "parse valid dirty_pages unstable");

  FcapOpId op1 = {0, 1, 0, 0};
  FcapOpId op2 = {0, 2, 0, 1};
  FcapOpId op3 = {0, 3, 0, 0};

  // 2. Positive: waived atomic-allocator op varies page set, hashes, and page count (+1 net row)
  //    while surrounding deterministic ops stay 100% bit-exact.
  FcapRun ref, cand;
  fcapRunInit(&ref);
  fcapRunInit(&cand);
  snprintf(ref.meta.fingerprint, sizeof(ref.meta.fingerprint), "fp-test");
  snprintf(cand.meta.fingerprint, sizeof(cand.meta.fingerprint), "fp-test");
  FcapOutRec det_a = makeOutRec(op1.queue, op1.submission, op1.list_ord, op1.op_ord,
                                FCAP_OUT_COLOR, "tex:10", "slot0", "detA", 4, "pass");
  FcapOutRec det_b = makeOutRec(op3.queue, op3.submission, op3.list_ord, op3.op_ord,
                                FCAP_OUT_PRESENT, "tex:20", "present", "detB", 4, "present");
  FcapOutRec dp_r1 = makeDirtyPageRec(op2, "buf:0x8c29d80000", 0x11);
  FcapOutRec dp_r2 = makeDirtyPageRec(op2, "buf:0x8c29d90000", 0x22);
  FcapOutRec dp_c1 = makeDirtyPageRec(op2, "buf:0x8c29d90000", 0x33); // same page, different hash
  FcapOutRec dp_c2 = makeDirtyPageRec(op2, "buf:0x8c29da0000", 0x44); // extra VA page
  FcapOutRec dp_c3 = makeDirtyPageRec(op2, "buf:phys42", 0x55);       // extra phys page

  CHECK(fcapRunAppend(&ref, &det_a, &err) == FCAP_OK &&
        fcapRunAppend(&ref, &dp_r1, &err) == FCAP_OK &&
        fcapRunAppend(&ref, &dp_r2, &err) == FCAP_OK &&
        fcapRunAppend(&ref, &det_b, &err) == FCAP_OK, "build ref dirty_pages run");
  CHECK(fcapRunAppend(&cand, &det_a, &err) == FCAP_OK &&
        fcapRunAppend(&cand, &dp_c1, &err) == FCAP_OK &&
        fcapRunAppend(&cand, &dp_c2, &err) == FCAP_OK &&
        fcapRunAppend(&cand, &dp_c3, &err) == FCAP_OK &&
        fcapRunAppend(&cand, &det_b, &err) == FCAP_OK, "build cand dirty_pages run");

  // Without unstable list: must fail closed (MISSING_ID).
  CHECK(fcapCompareRuns(&ref, &cand, NULL, 0, &rep) == FCAP_CMP_MISSING_ID,
        "dirty_pages diff without unstable.txt must fail MISSING_ID");
  // With dirty_pages waiver: must PASS (2 deterministic checked, 4 waived: 1 missing + 1 hash diff + 2 extra).
  CHECK(fcapCompareRuns(&ref, &cand, &ul, 0, &rep) == FCAP_CMP_PASS &&
        rep.checked_count == 2u && rep.waived_count == 4u,
        "dirty_pages waiver must PASS (checked=%u waived=%u detail=%s)",
        rep.checked_count, rep.waived_count, rep.detail);
  // Also works under ALLOW_CROSS_QUEUE_REORDER.
  CHECK(fcapCompareRuns(&ref, &cand, &ul, FCAP_CMP_FLAG_ALLOW_CROSS_QUEUE_REORDER, &rep) == FCAP_CMP_PASS &&
        rep.checked_count == 2u && rep.waived_count == 4u,
        "dirty_pages waiver with cross-queue reorder flag must PASS: %s", rep.detail);

  // 3. Positive: 0 dirty pages in ref vs 1 in cand (and 1 in ref vs 0 in cand) for waived op.
  FcapRun r_zero, c_one;
  fcapRunInit(&r_zero);
  fcapRunInit(&c_one);
  snprintf(r_zero.meta.fingerprint, sizeof(r_zero.meta.fingerprint), "fp-test");
  snprintf(c_one.meta.fingerprint, sizeof(c_one.meta.fingerprint), "fp-test");
  CHECK(fcapRunAppend(&r_zero, &det_a, &err) == FCAP_OK &&
        fcapRunAppend(&r_zero, &det_b, &err) == FCAP_OK, "build r_zero");
  CHECK(fcapRunAppend(&c_one, &det_a, &err) == FCAP_OK &&
        fcapRunAppend(&c_one, &dp_c2, &err) == FCAP_OK &&
        fcapRunAppend(&c_one, &det_b, &err) == FCAP_OK, "build c_one");
  CHECK(fcapCompareRuns(&r_zero, &c_one, &ul, 0, &rep) == FCAP_CMP_PASS &&
        rep.checked_count == 2u && rep.waived_count == 1u,
        "0->1 waived dirty_pages must PASS: %s", rep.detail);
  CHECK(fcapCompareRuns(&c_one, &r_zero, &ul, 0, &rep) == FCAP_CMP_PASS &&
        rep.checked_count == 2u && rep.waived_count == 1u,
        "1->0 waived dirty_pages must PASS: %s", rep.detail);
  fcapRunFree(&r_zero);
  fcapRunFree(&c_one);

  // 4. Negative: non-dirty_page records on the same op_id must not be waived.
  {
    // 4a. Non-dirty_page label (copy_dst / sub=copy)
    FcapRun r2, c2;
    fcapRunInit(&r2); fcapRunInit(&c2);
    snprintf(r2.meta.fingerprint, sizeof(r2.meta.fingerprint), "fp-test");
    snprintf(c2.meta.fingerprint, sizeof(c2.meta.fingerprint), "fp-test");
    FcapOutRec copy_rec = makeOutRec(op2.queue, op2.submission, op2.list_ord, op2.op_ord,
                                     FCAP_OUT_BUF, "buf:0x8c29d80000", "copy", "cp1", 3, "copy_dst");
    copy_rec.bytes = (uint64_t)MEM_PAGE;
    CHECK(fcapRunAppend(&r2, &det_a, &err) == FCAP_OK && fcapRunAppend(&r2, &copy_rec, &err) == FCAP_OK, "r2");
    CHECK(fcapRunAppend(&c2, &det_a, &err) == FCAP_OK, "c2 missing copy_dst");
    CHECK(fcapCompareRuns(&r2, &c2, &ul, 0, &rep) == FCAP_CMP_MISSING_ID,
          "dirty_pages waiver must NOT waive missing sub=copy buf record");
    fcapRunFree(&r2); fcapRunFree(&c2);

    // 4b. Wrong label on buf page (label != dirty_page)
    fcapRunInit(&r2); fcapRunInit(&c2);
    snprintf(r2.meta.fingerprint, sizeof(r2.meta.fingerprint), "fp-test");
    snprintf(c2.meta.fingerprint, sizeof(c2.meta.fingerprint), "fp-test");
    FcapOutRec bad_lbl = dp_r1;
    snprintf(bad_lbl.label, sizeof(bad_lbl.label), "other_buf");
    CHECK(fcapRunAppend(&r2, &det_a, &err) == FCAP_OK && fcapRunAppend(&r2, &bad_lbl, &err) == FCAP_OK, "r2");
    CHECK(fcapRunAppend(&c2, &det_a, &err) == FCAP_OK, "c2");
    CHECK(fcapCompareRuns(&r2, &c2, &ul, 0, &rep) == FCAP_CMP_MISSING_ID,
          "dirty_pages waiver must NOT waive buf record with label != dirty_page");
    fcapRunFree(&r2); fcapRunFree(&c2);

    // 4c. Wrong byte size (bytes != 65536) and unaligned VA resource
    fcapRunInit(&r2); fcapRunInit(&c2);
    snprintf(r2.meta.fingerprint, sizeof(r2.meta.fingerprint), "fp-test");
    snprintf(c2.meta.fingerprint, sizeof(c2.meta.fingerprint), "fp-test");
    FcapOutRec bad_sz = dp_r1;
    bad_sz.bytes = 4096u;
    CHECK(fcapRunAppend(&r2, &det_a, &err) == FCAP_OK && fcapRunAppend(&r2, &bad_sz, &err) == FCAP_OK, "r2");
    CHECK(fcapRunAppend(&c2, &det_a, &err) == FCAP_OK, "c2");
    CHECK(fcapCompareRuns(&r2, &c2, &ul, 0, &rep) == FCAP_CMP_MISSING_ID,
          "dirty_pages waiver must NOT waive non-64KiB buf record");
    fcapRunFree(&r2); fcapRunFree(&c2);

    fcapRunInit(&r2); fcapRunInit(&c2);
    snprintf(r2.meta.fingerprint, sizeof(r2.meta.fingerprint), "fp-test");
    snprintf(c2.meta.fingerprint, sizeof(c2.meta.fingerprint), "fp-test");
    FcapOutRec bad_va = makeDirtyPageRec(op2, "buf:0x8c29d80004", 0x11);
    CHECK(fcapRunAppend(&r2, &det_a, &err) == FCAP_OK && fcapRunAppend(&r2, &bad_va, &err) == FCAP_OK, "r2");
    CHECK(fcapRunAppend(&c2, &det_a, &err) == FCAP_OK, "c2");
    CHECK(fcapCompareRuns(&r2, &c2, &ul, 0, &rep) == FCAP_CMP_MISSING_ID,
          "dirty_pages waiver must NOT waive unaligned buf VA resource");
    fcapRunFree(&r2); fcapRunFree(&c2);

    fcapRunInit(&r2); fcapRunInit(&c2);
    snprintf(r2.meta.fingerprint, sizeof(r2.meta.fingerprint), "fp-test");
    snprintf(c2.meta.fingerprint, sizeof(c2.meta.fingerprint), "fp-test");
    FcapOutRec lead_zero = makeDirtyPageRec(op2, "buf:0x00010000", 0x11);
    CHECK(fcapRunAppend(&r2, &det_a, &err) == FCAP_OK && fcapRunAppend(&r2, &lead_zero, &err) == FCAP_OK, "r2");
    CHECK(fcapRunAppend(&c2, &det_a, &err) == FCAP_OK, "c2");
    CHECK(fcapCompareRuns(&r2, &c2, &ul, 0, &rep) == FCAP_CMP_MISSING_ID,
          "dirty_pages waiver must NOT waive non-canonical leading-zero VA resource");
    fcapRunFree(&r2); fcapRunFree(&c2);

    // 4d. UNCHECKED unreadable_page on waived op must still FAIL COVERAGE_REGRESSION / UNCHECKED_WRITE.
    fcapRunInit(&r2); fcapRunInit(&c2);
    snprintf(r2.meta.fingerprint, sizeof(r2.meta.fingerprint), "fp-test");
    snprintf(c2.meta.fingerprint, sizeof(c2.meta.fingerprint), "fp-test");
    FcapOutRec unc_pg = dp_r1;
    unc_pg.status = FCAP_OUT_UNCHECKED;
    unc_pg.bytes = 0u;
    memset(&unc_pg.sha256, 0, sizeof(unc_pg.sha256));
    snprintf(unc_pg.label, sizeof(unc_pg.label), "unreadable_page");
    CHECK(fcapRunAppend(&r2, &det_a, &err) == FCAP_OK && fcapRunAppend(&r2, &dp_r1, &err) == FCAP_OK, "r2");
    CHECK(fcapRunAppend(&c2, &det_a, &err) == FCAP_OK && fcapRunAppend(&c2, &unc_pg, &err) == FCAP_OK, "c2");
    CHECK(fcapCompareRuns(&r2, &c2, &ul, 0, &rep) == FCAP_CMP_COVERAGE_REGRESSION,
          "dirty_pages waiver must NOT waive OK->UNCHECKED coverage regression");
    r2.recs[1] = unc_pg;
    CHECK(fcapCompareRuns(&r2, &c2, &ul, 0, &rep) == FCAP_CMP_UNCHECKED_WRITE,
          "dirty_pages waiver must NOT waive UNCHECKED unreadable_page");
    fcapRunFree(&r2); fcapRunFree(&c2);

    // 4e. Unlisted op_id dirty_page diff must still FAIL.
    fcapRunInit(&r2); fcapRunInit(&c2);
    snprintf(r2.meta.fingerprint, sizeof(r2.meta.fingerprint), "fp-test");
    snprintf(c2.meta.fingerprint, sizeof(c2.meta.fingerprint), "fp-test");
    FcapOutRec unlisted_dp = makeDirtyPageRec(op1, "buf:0x8c29d80000", 0x77);
    CHECK(fcapRunAppend(&r2, &det_a, &err) == FCAP_OK && fcapRunAppend(&r2, &unlisted_dp, &err) == FCAP_OK, "r2");
    CHECK(fcapRunAppend(&c2, &det_a, &err) == FCAP_OK, "c2");
    CHECK(fcapCompareRuns(&r2, &c2, &ul, 0, &rep) == FCAP_CMP_MISSING_ID,
          "dirty_pages waiver on op2 must NOT waive dirty_page on unlisted op1");
    fcapRunFree(&r2); fcapRunFree(&c2);
  }

  // 5. Negative: Reordering deterministic ops across a waived dirty_pages op must still FAIL.
  {
    FcapRun c_swap;
    fcapRunInit(&c_swap);
    snprintf(c_swap.meta.fingerprint, sizeof(c_swap.meta.fingerprint), "fp-test");
    CHECK(fcapRunAppend(&c_swap, &det_b, &err) == FCAP_OK &&
          fcapRunAppend(&c_swap, &dp_c1, &err) == FCAP_OK &&
          fcapRunAppend(&c_swap, &dp_c2, &err) == FCAP_OK &&
          fcapRunAppend(&c_swap, &det_a, &err) == FCAP_OK, "build swapped cand");
    CHECK(fcapCompareRuns(&ref, &c_swap, &ul, 0, &rep) == FCAP_CMP_REORDERED_ID,
          "swapped deterministic ops around waived dirty_pages must fail REORDERED_ID");
    fcapRunFree(&c_swap);
  }

  // 6. Negative: Moving a disjoint-page waived op after a later deterministic op must still FAIL.
  {
    FcapRun r_disj, c_disj;
    fcapRunInit(&r_disj); fcapRunInit(&c_disj);
    snprintf(r_disj.meta.fingerprint, sizeof(r_disj.meta.fingerprint), "fp-test");
    snprintf(c_disj.meta.fingerprint, sizeof(c_disj.meta.fingerprint), "fp-test");
    CHECK(fcapRunAppend(&r_disj, &det_a, &err) == FCAP_OK &&
          fcapRunAppend(&r_disj, &dp_r1, &err) == FCAP_OK &&
          fcapRunAppend(&r_disj, &det_b, &err) == FCAP_OK, "r_disj");
    CHECK(fcapRunAppend(&c_disj, &det_a, &err) == FCAP_OK &&
          fcapRunAppend(&c_disj, &det_b, &err) == FCAP_OK &&
          fcapRunAppend(&c_disj, &dp_c2, &err) == FCAP_OK, "c_disj moved op2 after op3");
    CHECK(fcapCompareRuns(&r_disj, &c_disj, &ul, 0, &rep) == FCAP_CMP_REORDERED_ID &&
          fcapOpIdEqual(&rep.first_op_id, &op2) &&
          strstr(rep.detail, "cand_idx=2") != NULL,
          "reordered disjoint-page waived op must fail REORDERED_ID with valid cand_idx (got: %s)",
          rep.detail);
    fcapRunFree(&r_disj); fcapRunFree(&c_disj);
  }

  fcapRunFree(&ref);
  fcapRunFree(&cand);
  fcapUnstableFree(&ul);
}

int main(int argc, char **argv) {
  if (argc >= 2 && strcmp(argv[1], "--neg") == 0) {
    return runNegSuite(argc >= 3 ? argv[2] : NULL);
  }
  if (argc == 3 && strcmp(argv[1], "--check-dir") == 0) {
    FcapHeader hdr;
    FcapEndRec end;
    FcapErr err;
    memset(&err, 0, sizeof(err));
    FcapStatus st = fcapVerifyDir(argv[2], &hdr, &end, &err);
    if (st == FCAP_OK) {
      printf("[FCAP-OK] %s: v%u frame=%llu records=%llu\n",
             argv[2], hdr.format_version, (unsigned long long)hdr.frame_number,
             (unsigned long long)end.total_records);
      return 0;
    }
    fprintf(stderr, "[FCAP-FAIL] %s: %s (%s)\n", argv[2], fcapStatusName(st), err.what);
    return 1;
  }
  if (argc == 3 && strcmp(argv[1], "--scan-log") == 0) {
    FcapCmpReport rep;
    FcapCmpReason r = fcapScanLogFile(argv[2], &rep);
    if (r == FCAP_CMP_PASS) {
      printf("[LOG-OK] %s: %s\n", argv[2], rep.detail);
      return 0;
    }
    fprintf(stderr, "[LOG-FAIL] %s: %s (%s)\n", argv[2], fcapCmpReasonName(r), rep.detail);
    return 1;
  }
  if ((argc == 4 || argc == 5) && strcmp(argv[1], "--compare") == 0) {
    FcapCmpReport rep;
    FcapCmpReason r = fcapCompareFiles(argv[2], argv[3], argc == 5 ? argv[4] : NULL, 0, &rep);
    if (r == FCAP_CMP_PASS) {
      printf("[CMP-OK] %s\n", rep.detail);
      return 0;
    }
    fprintf(stderr, "[CMP-FAIL] %s: %s\n", fcapCmpReasonName(r), rep.detail);
    return 1;
  }
  if (argc != 1) {
    fprintf(stderr, "usage: test_fcap [--neg <device-loss.log> | --neg --synthetic | --check-dir <dir> | --scan-log <file> | --compare <ref> <cand> [unstable]]\n");
    return 2;
  }

  testPrimitives();
  testCaptureRoundTrip();
  testTwinRecordCompat();
  testFormatNegativeControls();
  testComparatorAndLogParser();
  testMsaaManifestAndLiveness();
  testParallelVerifyDir();
  testUnstableDirtyPages();

  printf("test_fcap: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
