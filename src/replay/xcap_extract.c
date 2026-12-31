// xcap_extract.c: captures a fixture (xcap.h) from a running game. Pure C (no Metal): reads guest pages through mem, textures through
// execReadTexturePlane (never changing a live texture's usage), and row/sampler/pipeline snapshots through execCapture*. Runs inside the
// quiescent before/after hold callbacks installed via execCaptureSet(). Refuses incomplete or unsupported state by name.
#include "xcap_extract.h"
#include "xcap.h"
#include "gpu_abi.h"
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum {
  kMaxRows = 262144,
  kMaxSamplers = 4096,
  kD32S8 = 260,     // MTLPixelFormatDepth32Float_Stencil8
  kTex3D = 7,       // MTLTextureType3D
  kDefaultMaxMB = 2048,
};

static uint32_t at_mip(uint32_t v, uint32_t l) { return (v >> l) ? (v >> l) : 1u; }
static uint32_t slices_at(const ExecTexSnapshot *t) {
  return t->type == kTex3D ? 1u : (t->slices ? t->slices : 1u);
}
static uint32_t depth_at(const ExecTexSnapshot *t, uint32_t l) {
  return t->type == kTex3D ? at_mip(t->depth ? t->depth : 1u, l) : 1u;
}
static int is_zero_page(const uint8_t *p) {
  const uint64_t *q = (const uint64_t *)p;
  for (size_t i = 0; i < XCAP_PAGE / 8u; i++) if (q[i]) return 0;
  return 1;
}

static int parse_u64_strict(const char *s, int base, uint64_t *out) {
  if (!s || !*s || *s == '-' || *s == '+') return 0;
  char *end = NULL;
  errno = 0;
  unsigned long long v = strtoull(s, &end, base);
  if (errno || !end || *end != 0) return 0;
  *out = (uint64_t)v;
  return 1;
}
static int parse_u32_strict(const char *s, int base, uint32_t *out) {
  uint64_t v = 0;
  if (!parse_u64_strict(s, base, &v) || v > UINT32_MAX) return 0;
  *out = (uint32_t)v;
  return 1;
}

int xcapParseSpec(const char *spec_str, const char *dir, XcapExtractSpec *out, char why[160]) {
  if (why) why[0] = 0;
  if (!out || !spec_str || !spec_str[0]) {
    if (why) snprintf(why, 160, "empty capture spec");
    return 0;
  }
  if (strlen(spec_str) >= 512) {
    if (why) snprintf(why, 160, "capture spec exceeds 511 bytes");
    return 0;
  }
  if (!dir || !dir[0]) {
    if (why) snprintf(why, 160, "capture requires --capture-dir <dir>");
    return 0;
  }
  if (strlen(dir) >= sizeof out->dir) {
    if (why) snprintf(why, 160, "capture dir path exceeds %zu bytes", sizeof out->dir - 1);
    return 0;
  }
  memset(out, 0, sizeof *out);
  out->want_compute = 1;
  out->min_groups = 1;
  out->min_draws = 1;
  out->min_w = 1;
  out->sample_pixels = 64;
  out->raster_tol = 1;
  out->max_bytes = (uint64_t)kDefaultMaxMB * 1024ull * 1024ull;
  snprintf(out->dir, sizeof out->dir, "%s", dir);

  char buf[512];
  memcpy(buf, spec_str, strlen(spec_str) + 1);
  char *tok = buf;
  while (tok && *tok) {
    char *comma = strchr(tok, ',');
    if (comma) *comma = 0;
    char *eq = strchr(tok, '=');
    if (!eq) {
      if (why) snprintf(why, 160, "spec token '%s' missing '='", tok);
      return 0;
    }
    *eq = 0;
    const char *k = tok, *v = eq + 1;
    if (!strcmp(k, "kind")) {
      if (!strcmp(v, "compute")) { out->want_compute = 1; out->want_raster = 0; }
      else if (!strcmp(v, "raster")) { out->want_compute = 0; out->want_raster = 1; }
      else if (!strcmp(v, "both")) { out->want_compute = 1; out->want_raster = 1; }
      else { if (why) snprintf(why, 160, "unknown kind '%s' (want compute|raster|both)", v); return 0; }
    } else if (!strcmp(k, "frame")) {
      if (!parse_u64_strict(v, 0, &out->min_frame)) { if (why) snprintf(why, 160, "invalid frame='%s'", v); return 0; }
    } else if (!strcmp(k, "key")) {
      if (!parse_u32_strict(v, 16, &out->match_key32)) { if (why) snprintf(why, 160, "invalid key='%s'", v); return 0; }
    } else if (!strcmp(k, "min_groups")) {
      if (!parse_u32_strict(v, 0, &out->min_groups)) { if (why) snprintf(why, 160, "invalid min_groups='%s'", v); return 0; }
    } else if (!strcmp(k, "min_draws")) {
      if (!parse_u32_strict(v, 0, &out->min_draws)) { if (why) snprintf(why, 160, "invalid min_draws='%s'", v); return 0; }
    } else if (!strcmp(k, "min_w")) {
      if (!parse_u32_strict(v, 0, &out->min_w)) { if (why) snprintf(why, 160, "invalid min_w='%s'", v); return 0; }
    } else if (!strcmp(k, "skip")) {
      if (!parse_u32_strict(v, 0, &out->skip)) { if (why) snprintf(why, 160, "invalid skip='%s'", v); return 0; }
    } else if (!strcmp(k, "sample_pixels")) {
      if (!parse_u32_strict(v, 0, &out->sample_pixels)) { if (why) snprintf(why, 160, "invalid sample_pixels='%s'", v); return 0; }
    } else if (!strcmp(k, "tol")) {
      if (!parse_u32_strict(v, 0, &out->raster_tol)) { if (why) snprintf(why, 160, "invalid tol='%s'", v); return 0; }
    } else if (!strcmp(k, "max_mb")) {
      uint64_t mb = 0;
      if (!parse_u64_strict(v, 0, &mb) || mb == 0 || mb > (1ull << 20)) { if (why) snprintf(why, 160, "invalid max_mb='%s'", v); return 0; }
      out->max_bytes = mb * 1024ull * 1024ull;
    } else if (!strcmp(k, "rows")) {
      if (!strcmp(v, "all")) out->rows_mode = XCAP_ROWS_ALL;
      else if (!strcmp(v, "writable")) out->rows_mode = XCAP_ROWS_WRITABLE;
      else if (!strcmp(v, "none")) out->rows_mode = XCAP_ROWS_NONE;
      else { if (why) snprintf(why, 160, "unknown rows='%s' (want all|writable|none)", v); return 0; }
    } else {
      if (why) snprintf(why, 160, "unknown spec key '%s'", k);
      return 0;
    }
    tok = comma ? comma + 1 : NULL;
  }
  return 1;
}

typedef struct {
  uint32_t live;
  uint32_t cap;       // 0 = empty hash slot (all assigned ids start at 1)
  XcapHash pre_hash;
  XcapHash post_hash;
  uint8_t has_pre;
  uint8_t has_post;
} MapEntry;
typedef struct {
  MapEntry *items;    // open-addressed hash table, size == cap (power of 2)
  uint32_t n, cap;
} IdMap;
static uint32_t map_hash(uint32_t k) {
  k ^= k >> 16; k *= 0x7feb352du; k ^= k >> 15; k *= 0x846ca68bu; k ^= k >> 16;
  return k;
}
static MapEntry *map_find_entry(const IdMap *m, uint32_t live) {
  if (!m->cap) return NULL;
  uint32_t mask = m->cap - 1u, idx = map_hash(live) & mask;
  while (m->items[idx].cap) {
    if (m->items[idx].live == live) return &m->items[idx];
    idx = (idx + 1u) & mask;
  }
  return NULL;
}
static uint32_t map_find(const IdMap *m, uint32_t live) {
  MapEntry *e = map_find_entry(m, live);
  return e ? e->cap : 0u;
}
static MapEntry *map_add_entry(IdMap *m, uint32_t live, uint32_t cap) {
  if (!cap) return NULL;
  if (!m->cap || (uint64_t)(m->n + 1u) * 2ull > m->cap) {
    uint32_t next_cap = m->cap ? m->cap * 2u : 64u;
    MapEntry *grown = calloc(next_cap, sizeof *grown);
    if (!grown) return NULL;
    uint32_t mask = next_cap - 1u;
    for (uint32_t i = 0; i < m->cap; i++) {
      if (!m->items[i].cap) continue;
      uint32_t idx = map_hash(m->items[i].live) & mask;
      while (grown[idx].cap) idx = (idx + 1u) & mask;
      grown[idx] = m->items[i];
    }
    free(m->items);
    m->items = grown; m->cap = next_cap;
  }
  uint32_t mask = m->cap - 1u, idx = map_hash(live) & mask;
  while (m->items[idx].cap) {
    if (m->items[idx].live == live) { m->items[idx].cap = cap; return &m->items[idx]; }
    idx = (idx + 1u) & mask;
  }
  m->items[idx] = (MapEntry){.live = live, .cap = cap};
  m->n++;
  return &m->items[idx];
}
static uint32_t map_add(IdMap *m, uint32_t live, uint32_t cap) {
  return map_add_entry(m, live, cap) ? cap : 0u;
}

typedef struct {
  uint32_t sub_idx;      // index in fx.subs
  ExecHandle live_tex;
  uint32_t plane;
} TrackedSub;

struct XcapExtractor {
  Exec *exec;
  Mem *mem;
  XcapExtractSpec spec;
  const _Atomic uint64_t *frame_ptr;
  uint32_t skip_compute, skip_raster;
  _Atomic int got_compute, got_raster, fail_once, failed;
  char fail_why[320];

  // In-flight single-op capture state (valid between before=1 and before=0 holds).
  int active;
  int quiesced;
  int active_kind;
  char active_dir[640];
  XcapFixture fx;
  IdMap tex_map;       // live ExecHandle (tex or view) -> capture handle
  IdMap pipe_map;      // live pipeline ExecHandle -> capture pipe id
  IdMap backing_map;   // live Mem physical page -> capture backing id (+ pre/post hash cache)
  uint32_t next_tex_id;
  uint32_t next_pipe_id;
  uint32_t next_backing_id;
  uint64_t bytes_written;
  TrackedSub *tracked;
  uint32_t ntracked, cap_tracked;
  uint32_t primary_rt_sub; // sub index of first color attachment (or UINT32_MAX)
  uint8_t *primary_rt_pre;
  size_t primary_rt_bytes;
  // Captured VIEWS[] rows at capture_before so we detect concurrent guest CPU mutations on captured slots.
  ExecRowSnapshot *pre_rows;
  uint32_t npre_rows;
};

static uint64_t cur_frame(const XcapExtractor *ex) {
  return ex->frame_ptr ? atomic_load_explicit(ex->frame_ptr, memory_order_relaxed) : 0ull;
}

static void fail_capture(XcapExtractor *ex, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void fail_capture(XcapExtractor *ex, const char *fmt, ...) {
  if (!atomic_exchange_explicit(&ex->fail_once, 1, memory_order_acq_rel)) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(ex->fail_why, sizeof ex->fail_why, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[XCAP] FAIL: %s\n", ex->fail_why);
    fflush(stderr);
  }
  if (ex->quiesced) {
    memCaptureQuiesce(ex->mem, 0);
    ex->quiesced = 0;
  }
  execCaptureSet(ex->exec, NULL, NULL, NULL);
  execCaptureRetain(ex->exec, 0);
  atomic_store_explicit(&ex->failed, 1, memory_order_release);
}

static void reset_active(XcapExtractor *ex) {
  if (ex->quiesced) {
    memCaptureQuiesce(ex->mem, 0);
    ex->quiesced = 0;
  }
  xcapFree(&ex->fx);
  free(ex->tex_map.items); ex->tex_map = (IdMap){0};
  free(ex->pipe_map.items); ex->pipe_map = (IdMap){0};
  free(ex->backing_map.items); ex->backing_map = (IdMap){0};
  free(ex->tracked); ex->tracked = NULL; ex->ntracked = ex->cap_tracked = 0;
  free(ex->primary_rt_pre); ex->primary_rt_pre = NULL; ex->primary_rt_bytes = 0;
  free(ex->pre_rows); ex->pre_rows = NULL; ex->npre_rows = 0;
  ex->primary_rt_sub = UINT32_MAX;
  ex->next_tex_id = 1;
  ex->next_pipe_id = 1;
  ex->next_backing_id = 1;
  ex->bytes_written = 0;
  ex->active = 0;
}

static int put_blob_capped(XcapExtractor *ex, const void *p, size_t n, XcapHash *out, const char *what) {
  xcapHashBytes(p, n, out);
  char path[1100], hex[65];
  snprintf(path, sizeof path, "%s/blobs/%s", ex->active_dir, xcapHashHex(out, hex));
  struct stat st;
  if (!stat(path, &st) && (uint64_t)st.st_size == (uint64_t)n) return 1; // deduplicated on disk
  if (ex->spec.max_bytes && ex->bytes_written + n > ex->spec.max_bytes) {
    fail_capture(ex, "capture byte cap exceeded (%llu + %zu > %llu bytes) while writing %s",
                 (unsigned long long)ex->bytes_written, n, (unsigned long long)ex->spec.max_bytes, what);
    return 0;
  }
  XcapErr err;
  if (xcapBlobPut(ex->active_dir, p, n, out, &err) != XCAP_OK) {
    fail_capture(ex, "blob put %s: %s", what, err.what);
    return 0;
  }
  ex->bytes_written += n;
  return 1;
}

static int target_is_msaa(ExecHandle h, uint32_t *out_samples) {
  ExecTexSnapshot ts;
  if (!h || !execCaptureTex(h, &ts)) return 0;
  if (ts.samples > 1) { if (out_samples) *out_samples = ts.samples; return 1; }
  if (ts.view && ts.parent) {
    ExecTexSnapshot pts;
    if (execCaptureTex(ts.parent, &pts) && pts.samples > 1) {
      if (out_samples) *out_samples = pts.samples;
      return 1;
    }
  }
  return 0;
}

enum {
  ROW_KEEP = 0,
  ROW_SKIP_MSAA = 1,
  ROW_SKIP_OTHER = 2,
  ROW_SKIP_FILTERED = 3,
};

static int classify_global_handle(ExecHandle h, uint32_t rows_mode, int is_write_row) {
  if (!h) return ROW_KEEP;
  ExecTexSnapshot ts;
  if (!execCaptureTex(h, &ts)) return ROW_SKIP_OTHER;
  if (ts.samples > 1) return ROW_SKIP_MSAA;
  if (ts.lazy) return ROW_SKIP_OTHER;
  ExecTexSnapshot base = ts;
  if (ts.view && ts.parent) {
    if (!execCaptureTex(ts.parent, &base)) return ROW_SKIP_OTHER;
    if (base.samples > 1) return ROW_SKIP_MSAA;
    if (base.lazy) return ROW_SKIP_OTHER;
  }
  if (rows_mode == XCAP_ROWS_WRITABLE) {
    // MTLTextureUsageShaderWrite (2) | MTLTextureUsageRenderTarget (4)
    if (!is_write_row && !(base.usage & (2u | 4u))) return ROW_SKIP_FILTERED;
  }
  return ROW_KEEP;
}

static int32_t pick_cb(void *ctx, uint32_t queue, uint64_t submission, const ExecStream *s) {
  (void)queue; (void)submission;
  XcapExtractor *ex = ctx;
  if (atomic_load_explicit(&ex->failed, memory_order_acquire)) return -1;
  int need_c = ex->spec.want_compute && !atomic_load_explicit(&ex->got_compute, memory_order_acquire);
  int need_r = ex->spec.want_raster && !atomic_load_explicit(&ex->got_raster, memory_order_acquire);
  if (!need_c && !need_r) return -1;
  if (cur_frame(ex) < ex->spec.min_frame) return -1;

  for (uint32_t op = 0; op < s->nops; op++) {
    ExecOp o = s->ops[op];
    if (need_c && o.op == EXEC_OP_DISPATCH) {
      const ExecDispatch *d = &s->dispatches[o.at];
      if (d->flags & EXEC_DRAW_INDIRECT) {
        if (ex->spec.min_groups > 1 && !ex->spec.match_key32) continue;
      } else {
        uint64_t g = (uint64_t)d->count[0] * d->count[1] * d->count[2];
        if (g < ex->spec.min_groups) continue;
      }
      if (ex->spec.match_key32 && execCaptureKey32(d->pipeline) != ex->spec.match_key32) continue;
      if (ex->skip_compute < ex->spec.skip) { ex->skip_compute++; continue; }
      return (int32_t)op;
    }
    if (need_r && o.op == EXEC_OP_PASS) {
      const ExecPass *p = &s->passes[o.at];
      if (p->draws < ex->spec.min_draws || p->width < ex->spec.min_w) continue;
      if (ex->spec.match_key32) {
        int hit = 0;
        for (uint32_t k = 0; k < p->draws; k++) {
          if (execCaptureKey32(s->draws[p->first_draw + k].pipeline) == ex->spec.match_key32) { hit = 1; break; }
        }
        if (!hit) continue;
      }
      int msaa_skip = 0;
      for (int k = 0; k < 10; k++) {
        const ExecTarget *t = k < 8 ? &p->color[k] : k == 8 ? &p->depth : &p->stencil;
        uint32_t nsamp = 0;
        if (t->texture && target_is_msaa(t->texture, &nsamp)) {
          fprintf(stderr, "[XCAP] skip op %u (q=%u sub=%llu, MSAA attachment slot=%d handle=%u samples=%u)\n",
                  op, queue, (unsigned long long)submission, k, t->texture, nsamp);
          msaa_skip = 1;
          break;
        }
      }
      if (msaa_skip) continue;
      if (ex->skip_raster < ex->spec.skip) { ex->skip_raster++; continue; }
      return (int32_t)op;
    }
  }
  return -1;
}

static uint32_t ensure_tex(XcapExtractor *ex, ExecHandle h) {
  if (!h) return 0;
  uint32_t id = map_find(&ex->tex_map, h);
  if (id) return id;
  ExecTexSnapshot ts;
  if (!execCaptureTex(h, &ts)) {
    fail_capture(ex, "dead or unknown texture handle %u", h);
    return 0;
  }
  if (ts.samples > 1) {
    fail_capture(ex, "unsupported MSAA texture handle %u (samples=%u)", h, ts.samples);
    return 0;
  }
  if (ts.view && ts.parent) {
    uint32_t pid = ensure_tex(ex, ts.parent);
    if (!pid) return 0;
    id = ex->next_tex_id++;
    XcapView *v = xcapAddView(&ex->fx);
    if (!v || !map_add(&ex->tex_map, h, id)) { fail_capture(ex, "out of memory adding view %u", h); return 0; }
    v->handle = id; v->parent = pid;
    v->format = ts.format; v->type = ts.type;
    v->level = ts.base_level; v->levels = ts.levels;
    v->slice = ts.base_slice; v->slices = ts.slices ? ts.slices : 1u;
    return id;
  }
  id = ex->next_tex_id++;
  XcapTex *t = xcapAddTex(&ex->fx);
  if (!t || !map_add(&ex->tex_map, h, id)) { fail_capture(ex, "out of memory adding tex %u", h); return 0; }
  t->handle = id; t->format = ts.format; t->type = ts.type;
  t->width = ts.width; t->height = ts.height; t->depth = ts.depth ? ts.depth : 1u;
  t->levels = ts.levels ? ts.levels : 1u; t->slices = ts.slices ? ts.slices : 1u;
  t->samples = ts.samples ? ts.samples : 1u; t->usage = ts.usage;
  t->flags = ts.lazy ? XCAP_TEX_LAZY : 0u;
  return id;
}

static uint32_t ensure_pipe(XcapExtractor *ex, ExecHandle h, int is_compute) {
  uint32_t id = map_find(&ex->pipe_map, h);
  if (id) return id;
  ExecPipelineSnapshot snap;
  if (!execCapturePipeline(ex->exec, h, &snap)) {
    fail_capture(ex, "pipeline handle %u not retained (was execCaptureRetain active?)", h);
    return 0;
  }
  id = ex->next_pipe_id++;
  XcapPipe *p = xcapAddPipe(&ex->fx);
  if (!p) { execCapturePipelineFree(&snap); fail_capture(ex, "out of memory adding pipe %u", h); return 0; }
  const ExecPipelineDesc *d = &snap.desc;
  p->id = id;
  p->kind = is_compute ? XCAP_PIPE_COMPUTE : XCAP_PIPE_RENDER;
  memcpy(p->key, d->key, 32);
  p->simd = d->simd; p->mesh = d->mesh; p->targets = d->targets;
  p->depth_format = d->depth_format; p->samples = d->samples; p->strip_cut = d->strip_cut;
  memcpy(p->group, d->group, sizeof p->group);
  memcpy(p->guest_group, d->guest_group, sizeof p->guest_group);
  memcpy(p->format, d->format, sizeof p->format);
  memcpy(p->blend, d->blend, sizeof p->blend);
  memcpy(p->depth, d->depth, sizeof p->depth);
  memcpy(p->stencil_front, d->stencil_front, 4);
  memcpy(p->stencil_back, d->stencil_back, 4);
  memcpy(p->write_mask, d->write_mask, sizeof p->write_mask);
  const void *libs[XCAP_STAGES] = {d->compute_lib, d->geometry_lib, d->pixel_lib};
  size_t lens[XCAP_STAGES] = {d->compute_bytes, d->geometry_bytes, d->pixel_bytes};
  for (int st = 0; st < XCAP_STAGES; st++) {
    if (!libs[st] || !lens[st]) continue;
    if (!put_blob_capped(ex, libs[st], lens[st], &p->lib[st], "pipeline metallib")) {
      execCapturePipelineFree(&snap);
      return 0;
    }
    p->lib_bytes[st] = lens[st];
  }
  // Lazy PSOs leave ExecPipelineDesc.key all-zero; derive a deterministic 32-byte key whose
  // leading 4 bytes carry big-endian key32 (so manifest key prefix matches --capture key=HEX8).
  int key_zero = 1;
  for (int i = 0; i < 32; i++) if (p->key[i]) { key_zero = 0; break; }
  if (key_zero) {
    XcapHash kh;
    struct {
      uint32_t key32, kind, simd, mesh, targets, depth_format, samples, strip_cut;
      uint32_t group[3], guest_group[3], format[8], write_mask[8];
      uint8_t blend[8][8], depth[8], sf[4], sb[4];
      XcapHash libs_h[XCAP_STAGES];
    } kbuf;
    memset(&kbuf, 0, sizeof kbuf);
    kbuf.key32 = snap.key32; kbuf.kind = p->kind; kbuf.simd = p->simd; kbuf.mesh = p->mesh;
    kbuf.targets = p->targets; kbuf.depth_format = p->depth_format; kbuf.samples = p->samples; kbuf.strip_cut = p->strip_cut;
    memcpy(kbuf.group, p->group, sizeof kbuf.group);
    memcpy(kbuf.guest_group, p->guest_group, sizeof kbuf.guest_group);
    memcpy(kbuf.format, p->format, sizeof kbuf.format);
    memcpy(kbuf.write_mask, p->write_mask, sizeof kbuf.write_mask);
    memcpy(kbuf.blend, p->blend, sizeof kbuf.blend);
    memcpy(kbuf.depth, p->depth, sizeof kbuf.depth);
    memcpy(kbuf.sf, p->stencil_front, 4);
    memcpy(kbuf.sb, p->stencil_back, 4);
    memcpy(kbuf.libs_h, p->lib, sizeof kbuf.libs_h);
    xcapHashBytes(&kbuf, sizeof kbuf, &kh);
    p->key[0] = (uint8_t)(snap.key32 >> 24);
    p->key[1] = (uint8_t)(snap.key32 >> 16);
    p->key[2] = (uint8_t)(snap.key32 >> 8);
    p->key[3] = (uint8_t)(snap.key32);
    memcpy(p->key + 4, kh.b, 28);
  }
  execCapturePipelineFree(&snap);
  if (!map_add(&ex->pipe_map, h, id)) { fail_capture(ex, "out of memory mapping pipe %u", h); return 0; }
  return id;
}

static uint32_t add_bind(XcapExtractor *ex, const ExecStream *s, uint32_t bind_idx, int is_compute) {
  const ExecBind *b = &s->binds[bind_idx];
  uint32_t id = ex->fx.nbinds + 1u;
  XcapBind *xb = xcapAddBind(&ex->fx);
  if (!xb) { fail_capture(ex, "out of memory adding bind %u", bind_idx); return 0; }
  xb->id = id;
  xb->view_heap = b->view_heap;
  xb->sampler_heap = b->sampler_heap;
  xb->nviews = b->nviews;
  xb->nsamplers = b->nsamplers;
  const ExecStageData *sd[XCAP_STAGES] = {&b->compute, &b->geometry, &b->pixel};
  int lo = is_compute ? XCAP_STAGE_COMPUTE : XCAP_STAGE_GEOMETRY;
  int hi = is_compute ? XCAP_STAGE_COMPUTE : XCAP_STAGE_PIXEL;
  for (int st = lo; st <= hi; st++) {
    if (!sd[st]->user_words) continue;
    uint64_t bytes = (uint64_t)sd[st]->user_words * 4ull;
    if (sd[st]->user_at + bytes > s->upload_bytes) {
      fail_capture(ex, "bind %u stage %d user words out of upload bounds", bind_idx, st);
      return 0;
    }
    if (!put_blob_capped(ex, s->upload + sd[st]->user_at, (size_t)bytes, &xb->user[st], "bind user words"))
      return 0;
    xb->user_words[st] = sd[st]->user_words;
  }
  return id;
}

// Read a subresource plane via execReadTexturePlane (no view is made, the live texture's usage stays).
static int read_subresource(XcapExtractor *ex, ExecHandle live_tex, const ExecTexSnapshot *ts,
                            uint32_t level, uint32_t slice, uint32_t plane,
                            uint8_t **out_buf, uint64_t *out_bytes, uint64_t *out_row) {
  if (ts->samples > 1) {
    fail_capture(ex, "unsupported MSAA texture %u (samples=%u)", live_tex, ts->samples);
    return 0;
  }
  uint32_t block = 0;
  uint32_t bpp = execCaptureFormatBytes(ts->format, plane, &block);
  if (!bpp || !block) {
    fail_capture(ex, "unsupported texture %u format=%u plane=%u (unknown bytes/block)", live_tex, ts->format, plane);
    return 0;
  }
  uint32_t w = at_mip(ts->width, level), h = at_mip(ts->height, level), dep = depth_at(ts, level);
  uint64_t row = (uint64_t)((w + block - 1u) / block) * bpp;
  uint64_t total = row * ((h + block - 1u) / block) * dep;
  uint8_t *buf = malloc((size_t)total);
  if (!buf) { fail_capture(ex, "out of memory allocating %llu bytes for texture %u", (unsigned long long)total, live_tex); return 0; }
  uint32_t reg[6] = {0, 0, 0, w, h, dep};
  int ok = execReadTexturePlane(ex->exec, live_tex, level, slice, plane, reg, buf, (size_t)total);
  if (!ok) {
    free(buf);
    fail_capture(ex, "execReadTexturePlane failed for tex=%u fmt=%u l=%u s=%u plane=%u (%ux%ux%u)",
                 live_tex, ts->format, level, slice, plane, w, h, dep);
    return 0;
  }
  *out_buf = buf; *out_bytes = total; *out_row = row;
  return 1;
}

static int track_sub(XcapExtractor *ex, uint32_t sub_idx, ExecHandle live_tex, uint32_t plane) {
  for (uint32_t i = 0; i < ex->ntracked; i++) {
    if (ex->tracked[i].sub_idx == sub_idx) return 1; // already tracked for post readback
  }
  if (ex->ntracked == ex->cap_tracked) {
    uint32_t next_cap = ex->cap_tracked ? ex->cap_tracked * 2u : 32u;
    TrackedSub *grown = realloc(ex->tracked, next_cap * sizeof *grown);
    if (!grown) { fail_capture(ex, "out of memory growing tracked subresources"); return 0; }
    ex->tracked = grown; ex->cap_tracked = next_cap;
  }
  ex->tracked[ex->ntracked++] = (TrackedSub){sub_idx, live_tex, plane};
  return 1;
}

// Capture subresources of a base texture. If a subresource was already captured as read-only and is now referenced as an output (e.g.,
// UAV write handle on a row whose read handle was seen first, or D32S8 depth RO + stencil RW), upgrade it to tracked output (and update
// tolerance/primary RT if needed).
static int capture_tex_subs(XcapExtractor *ex, ExecHandle live_tex, uint32_t cap_handle,
                            int is_output, int is_color_rt, uint32_t first_level, uint32_t n_levels,
                            uint32_t first_slice, uint32_t n_slices, uint32_t only_plane, int all_subs) {
  ExecTexSnapshot ts;
  if (!execCaptureTex(live_tex, &ts)) {
    fail_capture(ex, "dead texture %u during subresource capture", live_tex);
    return 0;
  }
  if (ts.view) {
    fail_capture(ex, "internal: capture_tex_subs called on view handle %u instead of base", live_tex);
    return 0;
  }
  if (ts.samples > 1) {
    fail_capture(ex, "unsupported MSAA texture %u (samples=%u)", live_tex, ts.samples);
    return 0;
  }
  if (ts.lazy) return 1; // explicitly flagged XCAP_TEX_LAZY; exec shows dummy texture

  uint32_t total_levels = ts.levels ? ts.levels : 1u;
  uint32_t l0 = all_subs ? 0u : first_level;
  uint32_t l1 = all_subs ? total_levels : first_level + (n_levels ? n_levels : 1u);
  if (l1 > total_levels) {
    fail_capture(ex, "texture %u subresource level range [%u,%u) out of bounds (%u)", live_tex, l0, l1, total_levels);
    return 0;
  }
  uint32_t planes[2] = {0, 0}, nplanes = 1;
  if (ts.format == kD32S8) {
    if (only_plane == 1 || only_plane == 2) { planes[0] = only_plane; nplanes = 1; }
    else { planes[0] = 1; planes[1] = 2; nplanes = 2; }
  }
  for (uint32_t l = l0; l < l1; l++) {
    uint32_t total_slices = slices_at(&ts);
    uint32_t s0 = all_subs ? 0u : first_slice;
    uint32_t s1 = all_subs ? total_slices : first_slice + (n_slices ? n_slices : 1u);
    if (ts.type == kTex3D && !all_subs && (first_slice > 0 || n_slices > 1)) {
      // 3D texture is captured as a full 3D subresource (slice=0, depth=depth_at(ts, l)).
      s0 = 0; s1 = 1;
    }
    if (s1 > total_slices) {
      fail_capture(ex, "texture %u subresource slice range [%u,%u) out of bounds (%u)", live_tex, s0, s1, total_slices);
      return 0;
    }
    for (uint32_t s = s0; s < s1; s++) {
      for (uint32_t pi = 0; pi < nplanes; pi++) {
        uint32_t pl = planes[pi];
        int found = -1;
        for (uint32_t i = 0; i < ex->fx.nsubs; i++) {
          const XcapSub *e = &ex->fx.subs[i];
          if (e->handle == cap_handle && e->level == l && e->slice == s && e->plane == pl) { found = (int)i; break; }
        }
        if (found >= 0) {
          if (is_output) {
            if (!track_sub(ex, (uint32_t)found, live_tex, pl)) return 0;
            if (is_color_rt) {
              XcapSub *sub = &ex->fx.subs[found];
              XcapFormat fmt = xcapFormat(ts.format);
              if (ex->spec.raster_tol > 0 && fmt.bytes && fmt.kind != XCAP_FMT_UINT && fmt.kind != XCAP_FMT_SINT) {
                sub->cmp = XCAP_CMP_TOL; sub->tol = ex->spec.raster_tol;
              }
              if (ex->primary_rt_sub == UINT32_MAX && ex->spec.sample_pixels > 0) {
                void *pre_p = NULL; size_t pre_n = 0; XcapErr e2;
                if (xcapBlobGet(ex->active_dir, &sub->pre, sub->bytes, &pre_p, &pre_n, &e2) == XCAP_OK) {
                  ex->primary_rt_sub = (uint32_t)found;
                  ex->primary_rt_pre = pre_p;
                  ex->primary_rt_bytes = pre_n;
                }
              }
            }
          }
          continue;
        }
        uint8_t *buf = NULL; uint64_t bytes = 0, row = 0;
        if (!read_subresource(ex, live_tex, &ts, l, s, pl, &buf, &bytes, &row)) return 0;
        XcapSub *sub = xcapAddSub(&ex->fx);
        if (!sub) { free(buf); fail_capture(ex, "out of memory adding subresource"); return 0; }
        uint32_t sub_idx = ex->fx.nsubs - 1u;
        sub->handle = cap_handle; sub->level = l; sub->slice = s; sub->plane = pl;
        sub->width = at_mip(ts.width, l); sub->height = at_mip(ts.height, l); sub->depth = depth_at(&ts, l);
        sub->bytes = bytes; sub->row_bytes = row;
        uint32_t eff_fmt = (ts.format == kD32S8) ? (pl == 1 ? 252u : 253u) : ts.format;
        XcapFormat fmt = xcapFormat(eff_fmt);
        if (is_color_rt && ex->spec.raster_tol > 0 && fmt.bytes && fmt.kind != XCAP_FMT_UINT && fmt.kind != XCAP_FMT_SINT) {
          sub->cmp = XCAP_CMP_TOL; sub->tol = ex->spec.raster_tol;
        } else {
          sub->cmp = XCAP_CMP_EXACT; sub->tol = 0;
        }
        if (!put_blob_capped(ex, buf, (size_t)bytes, &sub->pre, "texture pre subresource")) { free(buf); return 0; }
        if (is_output) {
          if (is_color_rt && ex->primary_rt_sub == UINT32_MAX && ex->spec.sample_pixels > 0) {
            ex->primary_rt_sub = sub_idx;
            ex->primary_rt_pre = buf;
            ex->primary_rt_bytes = (size_t)bytes;
            buf = NULL;
          }
          if (!track_sub(ex, sub_idx, live_tex, pl)) { free(buf); return 0; }
        }
        free(buf);
      }
    }
  }
  return 1;
}

// Sample up to spec.sample_pixels coordinates where the primary render target changed (post != pre), evenly distributed across the
// changed region. Sets XCAP_PIXEL_RAW_SAMPLE and leaves draw/prim/front/bary = 0.
static void collect_sampled_pixels(XcapExtractor *ex, const uint8_t *post, size_t bytes) {
  if (ex->primary_rt_sub == UINT32_MAX || !ex->primary_rt_pre || bytes != ex->primary_rt_bytes) return;
  const XcapSub *s = &ex->fx.subs[ex->primary_rt_sub];
  const XcapTex *t = xcapFindTex(&ex->fx, s->handle);
  if (!t || !s->width || !s->height) return;
  XcapFormat fmt = xcapFormat(t->format);
  uint32_t bpp = fmt.bytes ? fmt.bytes : (uint32_t)(s->row_bytes / s->width);
  if (!bpp) return;

  uint64_t changed = 0;
  for (uint32_t y = 0; y < s->height; y++) {
    const uint8_t *a = ex->primary_rt_pre + (size_t)y * s->row_bytes;
    const uint8_t *b = post + (size_t)y * s->row_bytes;
    for (uint32_t x = 0; x < s->width; x++) {
      if (memcmp(a + (size_t)x * bpp, b + (size_t)x * bpp, bpp) != 0) changed++;
    }
  }
  uint32_t want = ex->spec.sample_pixels;
  if (!want) return;
  if (!changed) {
    XcapPixel *p = xcapAddPixel(&ex->fx);
    if (p) { p->x = s->width / 2u; p->y = s->height / 2u; p->flags = XCAP_PIXEL_UNCHANGED; }
    return;
  }
  uint64_t step = changed > want ? changed / want : 1u;
  uint64_t seen = 0;
  for (uint32_t y = 0; y < s->height && ex->fx.npixels < want; y++) {
    const uint8_t *a = ex->primary_rt_pre + (size_t)y * s->row_bytes;
    const uint8_t *b = post + (size_t)y * s->row_bytes;
    for (uint32_t x = 0; x < s->width && ex->fx.npixels < want; x++) {
      if (memcmp(a + (size_t)x * bpp, b + (size_t)x * bpp, bpp) == 0) continue;
      if ((seen % step) == 0) {
        XcapPixel *p = xcapAddPixel(&ex->fx);
        if (p) {
          p->x = x; p->y = y; p->sample = 0;
          p->flags = XCAP_PIXEL_RAW_SAMPLE;
        }
      }
      seen++;
    }
  }
}

static void capture_before(XcapExtractor *ex, uint32_t queue, uint64_t submission, uint32_t op, const ExecStream *s) {
  if (atomic_load_explicit(&ex->failed, memory_order_acquire)) return;
  reset_active(ex);
  // Hold off guest CPU writes across [capture_before .. single GPU op .. capture_after] so guest CPU mutations never corrupt pre/post
  // snapshots or create false page diffs on replay.
  memCaptureQuiesce(ex->mem, 1);
  ex->quiesced = 1;
  ExecOp eo = s->ops[op];
  int is_compute = (eo.op == EXEC_OP_DISPATCH);
  ex->active_kind = is_compute ? XCAP_KIND_COMPUTE : XCAP_KIND_RASTER;
  if (ex->spec.want_compute && ex->spec.want_raster)
    snprintf(ex->active_dir, sizeof ex->active_dir, "%s/%s", ex->spec.dir, is_compute ? "compute" : "raster");
  else
    snprintf(ex->active_dir, sizeof ex->active_dir, "%s", ex->spec.dir);
  mkdir(ex->spec.dir, 0755);
  mkdir(ex->active_dir, 0755);

  xcapInit(&ex->fx);
  ex->fx.kind = (uint32_t)ex->active_kind;
  ex->fx.synthetic = 0;
  ex->fx.queue = queue; ex->fx.submission = submission; ex->fx.op = op; ex->fx.frame = cur_frame(ex);
  execCaptureLimits(ex->exec, &ex->fx.view_rows, &ex->fx.sampler_rows);
  snprintf(ex->fx.source, sizeof ex->fx.source, "live capture q=%u sub=%llu op=%u frame=%llu",
           queue, (unsigned long long)submission, op, (unsigned long long)ex->fx.frame);

  if (is_compute) {
    const ExecDispatch *d = &s->dispatches[eo.at];
    uint32_t pid = ensure_pipe(ex, d->pipeline, 1);
    if (!pid) return;
    uint32_t bid = add_bind(ex, s, d->bind, 1);
    if (!bid) return;
    XcapDispatch *xd = xcapAddDispatch(&ex->fx);
    if (!xd) { fail_capture(ex, "out of memory adding dispatch"); return; }
    xd->pipe = pid; xd->bind = bid; xd->d = *d;
    xd->d.pipeline = 0; xd->d.bind = 0;
  } else {
    const ExecPass *p = &s->passes[eo.at];
    ex->fx.pass = *p;
    ex->fx.pass.first_draw = 0;
    ex->fx.pass.draws = p->draws;
    uint32_t *rmap = calloc(s->nrasters + 1u, sizeof *rmap);
    uint32_t *bmap = calloc(s->nbinds + 1u, sizeof *bmap);
    if (!rmap || !bmap) { free(rmap); free(bmap); fail_capture(ex, "out of memory allocating pass maps"); return; }
    for (uint32_t k = 0; k < p->draws; k++) {
      const ExecDraw *d = &s->draws[p->first_draw + k];
      uint32_t pid = ensure_pipe(ex, d->pipeline, 0);
      if (!pid) { free(rmap); free(bmap); return; }
      uint32_t bid = bmap[d->bind];
      if (!bid) { bid = add_bind(ex, s, d->bind, 0); if (!bid) { free(rmap); free(bmap); return; } bmap[d->bind] = bid; }
      uint32_t rid = rmap[d->raster];
      if (!rid) {
        ExecRaster *xr = xcapAddRaster(&ex->fx);
        if (!xr) { free(rmap); free(bmap); fail_capture(ex, "out of memory adding raster"); return; }
        *xr = s->rasters[d->raster];
        rid = ex->fx.nrasters;
        rmap[d->raster] = rid;
      }
      XcapDraw *xd = xcapAddDraw(&ex->fx);
      if (!xd) { free(rmap); free(bmap); fail_capture(ex, "out of memory adding draw"); return; }
      xd->pipe = pid; xd->bind = bid; xd->d = *d;
      xd->d.pipeline = 0; xd->d.bind = 0; xd->d.raster = rid - 1u;
    }
    free(rmap); free(bmap);
    uint32_t layers = p->layers ? p->layers : 1u;
    for (int k = 0; k < 10; k++) {
      ExecTarget *t = k < 8 ? &ex->fx.pass.color[k] : k == 8 ? &ex->fx.pass.depth : &ex->fx.pass.stencil;
      if (!t->texture) continue;
      ExecHandle live_h = t->texture;
      uint32_t cid = ensure_tex(ex, live_h);
      if (!cid) return;
      t->texture = cid;
      ExecTexSnapshot ts;
      if (!execCaptureTex(live_h, &ts)) { fail_capture(ex, "pass target %d handle %u dead", k, live_h); return; }
      ExecHandle base_live = (ts.view && ts.parent) ? ts.parent : live_h;
      uint32_t base_cap = map_find(&ex->tex_map, base_live);
      uint32_t abs_l = (ts.view ? ts.base_level : 0u) + t->level;
      uint32_t abs_s = (ts.view ? ts.base_slice : 0u) + t->slice;
      uint32_t only_plane = (k == 8) ? 1u : (k == 9) ? 2u : 0u;
      if (!capture_tex_subs(ex, base_live, base_cap, !t->read_only, k < 8, abs_l, 1u, abs_s, layers, only_plane, 0))
        return;
    }
  }

  // Snapshot live view rows & referenced textures (compact captured rows into pre_rows to detect concurrent guest CPU mutations on
  // captured slots while allowing unrelated new rows at unused slots). Unrelated global VIEWS[] rows referencing MSAA (samples > 1),
  // lazy, or dead handles are omitted rather than aborting or faking textures (if the replayed op touches an omitted row, replay faults).
  ExecRowSnapshot *rows = malloc((size_t)kMaxRows * sizeof *rows);
  if (!rows) { fail_capture(ex, "out of memory allocating row snapshot"); return; }
  uint32_t nrows = execCaptureRows(ex->exec, rows, kMaxRows);
  ex->pre_rows = rows; ex->npre_rows = 0;
  uint32_t skipped_msaa_rows = 0, skipped_other_rows = 0, skipped_filtered_rows = 0;
  for (uint32_t i = 0; i < nrows; i++) {
    ExecRowSnapshot rs = rows[i];
    if (!rs.read && !rs.write) continue;
    if (ex->spec.rows_mode == XCAP_ROWS_NONE) { skipped_filtered_rows++; continue; }
    int is_w = rs.write != 0;
    int cr = classify_global_handle(rs.read, ex->spec.rows_mode, is_w);
    int cw = classify_global_handle(rs.write, ex->spec.rows_mode, is_w);
    if (cr == ROW_SKIP_MSAA || cw == ROW_SKIP_MSAA) { skipped_msaa_rows++; continue; }
    if (cr == ROW_SKIP_OTHER || cw == ROW_SKIP_OTHER) { skipped_other_rows++; continue; }
    if (cr == ROW_SKIP_FILTERED || cw == ROW_SKIP_FILTERED) { skipped_filtered_rows++; continue; }
    uint32_t rc = rs.read ? ensure_tex(ex, rs.read) : 0;
    if (rs.read && !rc) return;
    uint32_t wc = rs.write ? ensure_tex(ex, rs.write) : 0;
    if (rs.write && !wc) return;
    if (!rc && !wc) continue;
    XcapRow *xr = xcapAddRow(&ex->fx);
    if (!xr) { fail_capture(ex, "out of memory adding row %u", rs.row); return; }
    xr->row = rs.row; xr->generation = rs.generation;
    xr->read = rc; xr->write = wc; xr->word1 = rs.word1; xr->word3 = rs.word3;
    ex->pre_rows[ex->npre_rows++] = rs;
    for (int rw = 0; rw < 2; rw++) {
      ExecHandle lh = rw ? rs.write : rs.read;
      if (!lh) continue;
      ExecTexSnapshot ts;
      if (!execCaptureTex(lh, &ts)) { fail_capture(ex, "row %u texture handle %u dead", rs.row, lh); return; }
      ExecHandle base_live = (ts.view && ts.parent) ? ts.parent : lh;
      uint32_t base_cap = map_find(&ex->tex_map, base_live);
      if (!base_cap) { fail_capture(ex, "row %u missing base texture %u", rs.row, base_live); return; }
      if (!capture_tex_subs(ex, base_live, base_cap, rw != 0, 0, 0, 0, 0, 0, 0, 1)) return;
    }
  }
  snprintf(ex->fx.source, sizeof ex->fx.source,
           "live capture q=%u sub=%llu op=%u frame=%llu skipped_msaa_rows=%u skipped_other_rows=%u skipped_filtered_rows=%u",
           queue, (unsigned long long)submission, op, (unsigned long long)ex->fx.frame,
           skipped_msaa_rows, skipped_other_rows, skipped_filtered_rows);

  ExecSamplerSnapshot *samps = malloc((size_t)kMaxSamplers * sizeof *samps);
  if (!samps) { fail_capture(ex, "out of memory allocating sampler snapshot"); return; }
  uint32_t nsamps = execCaptureSamplers(ex->exec, samps, kMaxSamplers);
  for (uint32_t i = 0; i < nsamps; i++) {
    XcapSampler *xs = xcapAddSampler(&ex->fx);
    if (!xs) { free(samps); fail_capture(ex, "out of memory adding sampler"); return; }
    xs->row = samps[i].row;
    memcpy(xs->w, samps[i].w, 16);
  }
  free(samps);

  // Snapshot all GPU-mapped guest pages in [MEM_LO, MEM_HI), preserving physical page aliasing via backing id. Reading twice catches torn
  // snapshots from concurrent guest CPU writes.
  XcapHash zero_hash = {{0}};
  int have_zero_hash = 0;
  uint8_t *copy_buf = malloc(MEM_PAGE);
  if (!copy_buf) { fail_capture(ex, "out of memory allocating page scratch"); return; }
  uint32_t ngr = (uint32_t)((MEM_HI - MEM_LO) / MEM_PAGE);
  for (uint32_t g = 0; g < ngr; g++) {
    uint64_t va = MEM_LO + (uint64_t)g * MEM_PAGE;
    uint32_t pg = memGpuPageAt(ex->mem, va);
    if (pg == MEM_NONE) continue;
    XcapPage *xp = xcapAddPage(&ex->fx);
    if (!xp) { free(copy_buf); fail_capture(ex, "out of memory adding page"); return; }
    xp->va = va;
    MapEntry *be = map_find_entry(&ex->backing_map, pg);
    if (be && be->has_pre) {
      xp->backing = be->cap;
      xp->pre = be->pre_hash;
      continue;
    }
    const uint8_t *b = memPageBytes(ex->mem, pg);
    if (!b) { free(copy_buf); fail_capture(ex, "mapped page va=0x%llx pg=%u returned NULL bytes", (unsigned long long)va, pg); return; }
    int stable = 0;
    for (int tries = 0; tries < 3; tries++) {
      memcpy(copy_buf, b, MEM_PAGE);
      if (memcmp(copy_buf, b, MEM_PAGE) == 0) { stable = 1; break; }
    }
    if (!stable) {
      free(copy_buf);
      fail_capture(ex, "concurrent guest CPU write race on page va=0x%llx during before-snapshot", (unsigned long long)va);
      return;
    }
    if (!be) {
      uint32_t bid = ex->next_backing_id++;
      be = map_add_entry(&ex->backing_map, pg, bid);
      if (!be) { free(copy_buf); fail_capture(ex, "out of memory mapping backing"); return; }
    }
    xp->backing = be->cap;
    if (is_zero_page(copy_buf)) {
      if (!have_zero_hash) {
        if (!put_blob_capped(ex, copy_buf, MEM_PAGE, &zero_hash, "zero page")) { free(copy_buf); return; }
        have_zero_hash = 1;
      }
      xp->pre = zero_hash;
    } else {
      if (!put_blob_capped(ex, copy_buf, MEM_PAGE, &xp->pre, "guest pre page")) { free(copy_buf); return; }
    }
    be->pre_hash = xp->pre;
    be->has_pre = 1;
  }
  free(copy_buf);
  ex->active = 1;
  fprintf(stderr, "[XCAP] BEFORE %s q=%u sub=%llu op=%u frame=%llu: %u pages, %u texs, %u subs, %u rows (skipped_msaa_rows=%u skipped_other_rows=%u skipped_filtered_rows=%u), %u samplers -> %s\n",
          is_compute ? "compute" : "raster", queue, (unsigned long long)submission, op, (unsigned long long)ex->fx.frame,
          ex->fx.npages, ex->fx.ntexs, ex->fx.nsubs, ex->fx.nrows, skipped_msaa_rows, skipped_other_rows, skipped_filtered_rows, ex->fx.nsamplers, ex->active_dir);
}

static void capture_after(XcapExtractor *ex) {
  if (!ex->active || atomic_load_explicit(&ex->failed, memory_order_acquire)) { reset_active(ex); return; }
  uint32_t changed_pages = 0, changed_subs = 0;

  // Coherence check: ensure guest CPU did not mutate or remove any captured VIEWS[] row while the op executed (unrelated new rows
  // appended at unused slots by streaming threads are benign).
  if (ex->npre_rows) {
    ExecRowSnapshot *post_rows = malloc((size_t)kMaxRows * sizeof *post_rows);
    uint32_t *post_idx = malloc((size_t)kMaxRows * sizeof *post_idx);
    if (!post_rows || !post_idx) {
      free(post_rows); free(post_idx);
      fail_capture(ex, "out of memory verifying post rows");
      reset_active(ex);
      return;
    }
    uint32_t npost = execCaptureRows(ex->exec, post_rows, kMaxRows);
    memset(post_idx, 0xFF, (size_t)kMaxRows * sizeof *post_idx);
    for (uint32_t i = 0; i < npost; i++) {
      if (post_rows[i].row < kMaxRows) post_idx[post_rows[i].row] = i;
    }
    uint32_t raced_row = 0;
    const char *race_why = NULL;
    for (uint32_t i = 0; i < ex->npre_rows; i++) {
      const ExecRowSnapshot *pre = &ex->pre_rows[i];
      uint32_t pi = (pre->row < kMaxRows) ? post_idx[pre->row] : UINT32_MAX;
      if (pi == UINT32_MAX) { raced_row = pre->row; race_why = "removed"; break; }
      if (memcmp(&post_rows[pi], pre, sizeof *pre) != 0) { raced_row = pre->row; race_why = "mutated"; break; }
    }
    free(post_idx);
    free(post_rows);
    if (race_why) {
      fail_capture(ex, "concurrent guest CPU mutation of captured VIEWS[] row %u (%s during op capture)", raced_row, race_why);
      reset_active(ex);
      return;
    }
  }

  // Compare post-op pages against pre hashes; only write blobs for modified pages (cache per physical page).
  uint8_t *copy_buf = malloc(MEM_PAGE);
  if (!copy_buf) { fail_capture(ex, "out of memory allocating post page scratch"); reset_active(ex); return; }
  for (uint32_t i = 0; i < ex->fx.npages; i++) {
    XcapPage *xp = &ex->fx.pages[i];
    uint32_t pg = memGpuPageAt(ex->mem, xp->va);
    if (pg == MEM_NONE) { free(copy_buf); fail_capture(ex, "page va=0x%llx unmapped during op capture", (unsigned long long)xp->va); reset_active(ex); return; }
    MapEntry *be = map_find_entry(&ex->backing_map, pg);
    if (be && be->has_post) {
      xp->post = be->post_hash;
      if (memcmp(xp->post.b, xp->pre.b, 32) != 0) changed_pages++;
      continue;
    }
    const uint8_t *b = memPageBytes(ex->mem, pg);
    if (!b) { free(copy_buf); fail_capture(ex, "page va=0x%llx NULL bytes during post snapshot", (unsigned long long)xp->va); reset_active(ex); return; }
    int stable = 0;
    for (int tries = 0; tries < 3; tries++) {
      memcpy(copy_buf, b, MEM_PAGE);
      if (memcmp(copy_buf, b, MEM_PAGE) == 0) { stable = 1; break; }
    }
    if (!stable) { free(copy_buf); fail_capture(ex, "concurrent guest CPU write race on page va=0x%llx during post-snapshot", (unsigned long long)xp->va); reset_active(ex); return; }
    XcapHash h; xcapHashBytes(copy_buf, MEM_PAGE, &h);
    if (!memcmp(h.b, xp->pre.b, 32)) {
      xp->post = xp->pre;
    } else {
      if (!put_blob_capped(ex, copy_buf, MEM_PAGE, &xp->post, "guest post page")) { free(copy_buf); reset_active(ex); return; }
      changed_pages++;
    }
    if (be) { be->post_hash = xp->post; be->has_post = 1; }
  }
  free(copy_buf);

  // Read post-op contents of every tracked output subresource (render targets + UAV textures).
  for (uint32_t i = 0; i < ex->ntracked; i++) {
    const TrackedSub *tr = &ex->tracked[i];
    XcapSub *sub = &ex->fx.subs[tr->sub_idx];
    ExecTexSnapshot ts;
    if (!execCaptureTex(tr->live_tex, &ts)) { fail_capture(ex, "tracked texture %u died during op", tr->live_tex); reset_active(ex); return; }
    uint8_t *buf = NULL; uint64_t bytes = 0, row = 0;
    if (!read_subresource(ex, tr->live_tex, &ts, sub->level, sub->slice, tr->plane, &buf, &bytes, &row)) { reset_active(ex); return; }
    XcapHash h; xcapHashBytes(buf, (size_t)bytes, &h);
    if (!memcmp(h.b, sub->pre.b, 32)) {
      sub->post = sub->pre;
    } else {
      if (!put_blob_capped(ex, buf, (size_t)bytes, &sub->post, "texture post subresource")) { free(buf); reset_active(ex); return; }
      changed_subs++;
    }
    if (tr->sub_idx == ex->primary_rt_sub) collect_sampled_pixels(ex, buf, (size_t)bytes);
    free(buf);
  }

  XcapErr err;
  int wrote_ok = 0;
  int kind = ex->active_kind;
  if (xcapWrite(ex->active_dir, &ex->fx, &err) != XCAP_OK) {
    fail_capture(ex, "xcapWrite(%s): %s", ex->active_dir, err.what);
  } else {
    fprintf(stderr, "[XCAP] WROTE %s (%s): %u changed pages, %u changed subs, %u sampled pixels (%.1f MiB)\n",
            ex->active_dir, kind == XCAP_KIND_COMPUTE ? "compute" : "raster",
            changed_pages, changed_subs, ex->fx.npixels, (double)ex->bytes_written / (1024.0 * 1024.0));
    fflush(stderr);
    wrote_ok = 1;
  }
  reset_active(ex);

  if (wrote_ok) {
    int c_done = !ex->spec.want_compute || kind == XCAP_KIND_COMPUTE || atomic_load_explicit(&ex->got_compute, memory_order_acquire);
    int r_done = !ex->spec.want_raster  || kind == XCAP_KIND_RASTER  || atomic_load_explicit(&ex->got_raster, memory_order_acquire);
    if (c_done && r_done) {
      // Disarm before publishing done so external watchers (e.g. clean early exit) see a fully settled extractor.
      execCaptureSet(ex->exec, NULL, NULL, NULL);
      execCaptureRetain(ex->exec, 0);
    }
    if (kind == XCAP_KIND_COMPUTE) atomic_store_explicit(&ex->got_compute, 1, memory_order_release);
    else atomic_store_explicit(&ex->got_raster, 1, memory_order_release);
  }
}

static void hold_cb(void *ctx, int before, uint32_t queue, uint64_t submission, uint32_t op, const ExecStream *s) {
  XcapExtractor *ex = ctx;
  if (before) capture_before(ex, queue, submission, op, s);
  else capture_after(ex);
}

XcapExtractor *xcapExtractStart(Exec *exec, Mem *mem, const XcapExtractSpec *spec,
                                const _Atomic uint64_t *frame_ptr) {
  if (!exec || !mem || !spec) return NULL;
  XcapExtractor *ex = calloc(1, sizeof *ex);
  if (!ex) return NULL;
  ex->exec = exec; ex->mem = mem; ex->spec = *spec; ex->frame_ptr = frame_ptr;
  ex->primary_rt_sub = UINT32_MAX;
  execCaptureRetain(exec, 1);
  execCaptureSet(exec, pick_cb, hold_cb, ex);
  fprintf(stderr, "[XCAP] armed: compute=%u raster=%u frame>=%llu key=%08x min_groups=%u min_draws=%u min_w=%u skip=%u sample_pixels=%u rows=%s max_mb=%llu -> %s\n",
          spec->want_compute, spec->want_raster, (unsigned long long)spec->min_frame, spec->match_key32,
          spec->min_groups, spec->min_draws, spec->min_w, spec->skip, spec->sample_pixels,
          spec->rows_mode == XCAP_ROWS_NONE ? "none" : spec->rows_mode == XCAP_ROWS_WRITABLE ? "writable" : "all",
          (unsigned long long)(spec->max_bytes / (1024ull * 1024ull)), spec->dir);
  return ex;
}

int xcapExtractDone(const XcapExtractor *ex) {
  if (!ex) return 1;
  int c_ok = !ex->spec.want_compute || atomic_load_explicit(&ex->got_compute, memory_order_acquire);
  int r_ok = !ex->spec.want_raster || atomic_load_explicit(&ex->got_raster, memory_order_acquire);
  return c_ok && r_ok;
}

int xcapExtractFailed(const XcapExtractor *ex) {
  return ex ? atomic_load_explicit(&ex->failed, memory_order_acquire) : 0;
}

const char *xcapExtractError(const XcapExtractor *ex) {
  return ex ? ex->fail_why : "";
}

void xcapExtractStop(XcapExtractor *ex) {
  if (!ex) return;
  execCaptureSet(ex->exec, NULL, NULL, NULL);
  execCaptureRetain(ex->exec, 0);
  reset_active(ex);
  free(ex);
}
