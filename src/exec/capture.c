// capture.c: frame capture driver over src/replay/fcap.h. No raw struct dumps and no host pointers on disk; fails closed on missing
// resources or I/O errors.
#include "capture.h"
#include "exec_dev.h"
#include "fcap_msaa.h"
#include "mem.h"

_Static_assert((uint32_t)FCAP_PRESENT2_DO_NOT_WAIT == (uint32_t)EXEC_PRESENT2_DO_NOT_WAIT,
               "FCAP_PRESENT2_DO_NOT_WAIT must match EXEC_PRESENT2_DO_NOT_WAIT");
_Static_assert((uint32_t)FCAP_PRESENT2_HDR10 == (uint32_t)EXEC_PRESENT2_HDR10 && (uint32_t)FCAP_PRESENT2_KNOWN_MASK == (uint32_t)EXEC_PRESENT2_KNOWN,
               "the capture knows every present flag");

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  CAP_PAGE_RUN_MAX = 4096u,
  CAP_MAX_ANCHORS_CAP = 32u,
  CAP_FENCE_INIT_CAP = 64u,
  CAP_USED_TEX = 1u,
  CAP_USED_PIPE = 2u,
  CAP_P1_MSAA_UNCHECKED = 4u,
};

// DXGI R24G8_TYPELESS, D24_UNORM_S8_UINT, R24_UNORM_X8_TYPELESS, X24_TYPELESS_G8_UINT.
static int isDepth24(uint32_t dxgi) { return dxgi >= 44u && dxgi <= 47u; }

// Fills *r from one registry twin; returns 0 for a twin that has no valid placement (not written).
static int captureTwinRec(const ExecCaptureProvider *prov, const XnCohTwinInfo *t, const uint8_t *used,
                          uint32_t max_h, FcapTwinRec *r) {
  memset(r, 0, sizeof(*r));
  if (!t->handle) return 0;
  ExecTexSnapshot ts;
  memset(&ts, 0, sizeof(ts));
  int have = prov->get_tex(prov->ctx, t->handle, &ts);
  r->handle = t->handle;
  r->stencil_handle = t->stencil;
  r->va = t->va;
  r->bytes = t->bytes;
  r->format = t->format;
  r->mode = t->mode;
  r->dim = t->dim;
  r->width = t->width;
  r->height = t->height;
  r->depth = t->depth;
  r->levels = t->levels;
  r->slices = t->slices;
  r->samples = (have && ts.samples) ? ts.samples : 1u;
  r->planes = t->planes;
  r->nmeta = t->nmeta;
  r->family = t->family;
  r->plane0_e = t->plane0_e;
  r->plane0_block = t->plane0_block;
  for (uint32_t i = 0; i < 2u; i++) {
    r->plane_at[i] = t->plane_at[i];
    r->plane_bytes[i] = t->plane_bytes[i];
    r->meta_at[i] = t->meta_at[i];
    r->meta_bytes[i] = t->meta_bytes[i];
  }
  r->usage = have ? ts.usage : 0u;
  r->sparse_first_tail = t->sparse_first_tail;
  r->ntex = t->ntex;
  r->nslots = t->nslots;
  r->parts_cpu = t->n_cpu;
  r->parts_gpu = t->n_gpu;
  r->parts_both = t->n_both;
  r->parts_stale = t->n_stale;
  r->parts_meta = t->n_meta;
  if (t->writable) r->flags |= FCAP_TWIN_FLAG_WRITABLE;
  if (have && ts.lazy) r->flags |= FCAP_TWIN_FLAG_LAZY;
  if (t->sparse_first_tail != UINT32_MAX) r->flags |= FCAP_TWIN_FLAG_SPARSE;
  if (r->samples > 1u || t->nmeta || isDepth24(t->format)) r->flags |= FCAP_TWIN_FLAG_OPAQUE;
  if (t->gpu_lost) r->flags |= FCAP_TWIN_FLAG_GPU_LOST;
  if (t->handle <= max_h && (used[t->handle] & CAP_USED_TEX)) r->flags |= FCAP_TWIN_FLAG_IN_FRAME;
  return r->bytes && r->planes >= 1u && r->planes <= 2u && r->nmeta <= 2u && r->width && r->height &&
         r->depth && r->levels && r->levels <= 15u && r->slices;
}

static FcapStatus setErr(FcapErr *err, FcapStatus st, const char *fmt, ...) {
  if (err) {
    err->status = st;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err->what, sizeof(err->what), fmt, ap);
    va_end(ap);
  }
  return st;
}

static int mulSize(size_t a, size_t b, size_t *out) {
  if (a != 0 && b > SIZE_MAX / a) return 0;
  *out = a * b;
  return 1;
}

static int mulU64(uint64_t a, uint64_t b, uint64_t *out) {
  if (a != 0 && b > UINT64_MAX / a) return 0;
  *out = a * b;
  return 1;
}

static uint32_t mipDim(uint32_t v, uint32_t level) {
  uint32_t d = (level < 32u) ? (v >> level) : 0u;
  return d ? d : 1u;
}

static int pageIsZero(const uint8_t *p) {
  for (size_t off = 0; off < MEM_PAGE; off += sizeof(uint64_t)) {
    uint64_t v = 0;
    memcpy(&v, p + off, sizeof(v));
    if (v != 0) return 0;
  }
  return 1;
}

static uint32_t mixU32(uint32_t x) {
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  x ^= x >> 16;
  return x;
}

// open-addressed physical page deduplication table

typedef struct {
  uint32_t phys_id; // MEM_NONE => empty slot
  uint32_t is_zero;
  uint64_t data_offset;
} PhysSlot;

typedef struct {
  PhysSlot *slots;
  size_t cap; // power of 2
  size_t len;
} PhysMap;

static int physMapInit(PhysMap *m, size_t init_cap) {
  size_t cap = 1024;
  while (cap < init_cap && cap < (SIZE_MAX >> 1)) cap <<= 1;
  m->slots = (PhysSlot *)malloc(cap * sizeof(PhysSlot));
  if (!m->slots) return 0;
  for (size_t i = 0; i < cap; i++) {
    m->slots[i].phys_id = MEM_NONE;
    m->slots[i].is_zero = 0;
    m->slots[i].data_offset = 0;
  }
  m->cap = cap;
  m->len = 0;
  return 1;
}

static void physMapFree(PhysMap *m) {
  free(m->slots);
  m->slots = NULL;
  m->cap = 0;
  m->len = 0;
}

static int physMapGrow(PhysMap *m) {
  if (m->cap > SIZE_MAX / (2u * sizeof(PhysSlot))) return 0;
  size_t ncap = m->cap << 1;
  PhysSlot *ns = (PhysSlot *)malloc(ncap * sizeof(PhysSlot));
  if (!ns) return 0;
  for (size_t i = 0; i < ncap; i++) {
    ns[i].phys_id = MEM_NONE;
    ns[i].is_zero = 0;
    ns[i].data_offset = 0;
  }
  size_t mask = ncap - 1u;
  for (size_t i = 0; i < m->cap; i++) {
    if (m->slots[i].phys_id == MEM_NONE) continue;
    size_t idx = (size_t)mixU32(m->slots[i].phys_id) & mask;
    while (ns[idx].phys_id != MEM_NONE) idx = (idx + 1u) & mask;
    ns[idx] = m->slots[i];
  }
  free(m->slots);
  m->slots = ns;
  m->cap = ncap;
  return 1;
}

static const PhysSlot *physMapFind(const PhysMap *m, uint32_t phys_id) {
  if (!m->slots || phys_id == MEM_NONE) return NULL;
  size_t mask = m->cap - 1u;
  size_t idx = (size_t)mixU32(phys_id) & mask;
  while (m->slots[idx].phys_id != MEM_NONE) {
    if (m->slots[idx].phys_id == phys_id) return &m->slots[idx];
    idx = (idx + 1u) & mask;
  }
  return NULL;
}

static int physMapPut(PhysMap *m, uint32_t phys_id, uint32_t is_zero, uint64_t data_offset) {
  if (phys_id == MEM_NONE) return 0;
  if ((m->len + 1u) * 10u >= m->cap * 6u) {
    if (!physMapGrow(m)) return 0;
  }
  size_t mask = m->cap - 1u;
  size_t idx = (size_t)mixU32(phys_id) & mask;
  while (m->slots[idx].phys_id != MEM_NONE) {
    if (m->slots[idx].phys_id == phys_id) {
      m->slots[idx].is_zero = is_zero;
      m->slots[idx].data_offset = data_offset;
      return 1;
    }
    idx = (idx + 1u) & mask;
  }
  m->slots[idx].phys_id = phys_id;
  m->slots[idx].is_zero = is_zero;
  m->slots[idx].data_offset = data_offset;
  m->len++;
  return 1;
}

// Fence pointer -> sequential 1-based fence_id.

typedef struct {
  const ExecFence **ptrs;
  uint32_t count;
  uint32_t cap;
} FenceMap;

static void fenceMapFree(FenceMap *fm) {
  free(fm->ptrs);
  fm->ptrs = NULL;
  fm->count = 0;
  fm->cap = 0;
}

static uint64_t fenceMapId(FenceMap *fm, const ExecFence *ptr) {
  if (!ptr) return 0;
  for (uint32_t i = 0; i < fm->count; i++) {
    if (fm->ptrs[i] == ptr) return (uint64_t)(i + 1u);
  }
  if (fm->count == fm->cap) {
    uint32_t ncap = fm->cap ? fm->cap * 2u : CAP_FENCE_INIT_CAP;
    if (ncap <= fm->cap) return 0;
    const ExecFence **np = (const ExecFence **)realloc(fm->ptrs, (size_t)ncap * sizeof(*np));
    if (!np) return 0;
    fm->ptrs = np;
    fm->cap = ncap;
  }
  fm->ptrs[fm->count++] = ptr;
  return (uint64_t)fm->count;
}

typedef struct {
  FcapAnchorKind kind;
  FcapOpId op_id;
  int32_t slot;
  uint32_t tex_handle;
  uint32_t root_handle;
  uint16_t level;
  uint16_t slice;
  uint32_t layers;
  uint64_t order_seq;
  int valid;
  int overwritten;
  int has_src_rect;
  int32_t src_rect[4];
  char name[64];
} PlannedAnchor;

// Deep copy of a queued item, taken in a single walk.

typedef struct {
  ExecCaptureQueued q;
  int is_split_cont;
  int is_tapped_convert;
  ExecStream owned_stream;
  ExecOp *ops;
  ExecPass *passes;
  ExecDraw *draws;
  ExecDispatch *dispatches;
  ExecCopy *copies;
  ExecClear *clears;
  ExecRect *rects;
  ExecBarrier *barriers;
  ExecBarRange *bar_ranges;
  ExecLabel *labels;
  ExecResolve *resolves;
  ExecMap *maps;
  uint32_t *page_list;
  ExecRaster *rasters;
  ExecBind *binds;
  uint8_t *upload;
  ExecBuildAS *build_as;
  ExecCopyAS *copy_as;
  ExecRtGeom *rt_geoms;
  GpuConvertJob *jobs;
} QueuedSnap;

typedef struct {
  QueuedSnap *items;
  uint32_t count;
  uint32_t cap;
  FcapStatus err_st;
  FcapErr *err;
} QueuedSnapList;

typedef struct {
  uint64_t lo;
  uint64_t hi;
} MappedVaRun;

struct ExecCaptureSession {
  ExecCaptureProvider prov;
  void *owned_ctx;
  void (*owned_ctx_free)(void *ctx);
  FcapWriter *writer;
  ExecCaptureStats stats;
  int record_anchors;
  uint32_t max_attachment_anchors;
  uint64_t start_converts;
  uint64_t expected_converts;
  PlannedAnchor *anchors;
  uint32_t nanchors;
  uint32_t cap_anchors;
  // Set by execCaptureLiveBegin, so that map_run's .mapped conversions can be spliced into qsnaps before anchor planning & Pass 2 item
  // write).
  int defer_items;
  uint64_t va_lo;
  uint64_t va_hi;
  // Exact sorted disjoint runs of VA pages actually captured in Phase 1 (non-MEM_NONE).
  MappedVaRun *p1_mapped_runs;
  size_t np1_mapped_runs;
  size_t cap_p1_mapped_runs;
  QueuedSnapList qsnaps;
  FenceMap fmap;
  uint8_t *used;
  uint32_t max_h;
  // Frozen Phase-1 texture metadata table (sorted ascending by handle) for every handle
  // in used[] so deferred Phase-2 anchor planning never queries post-drain dead handles.
  ExecTexSnapshot *p1_tex_snaps;
  uint32_t np1_tex_snaps;
};

static int addP1MappedPage(ExecCaptureSession *sess, uint64_t va) {
  if (sess->np1_mapped_runs > 0u && sess->p1_mapped_runs[sess->np1_mapped_runs - 1u].hi == va) {
    sess->p1_mapped_runs[sess->np1_mapped_runs - 1u].hi = va + MEM_PAGE;
    return 1;
  }
  if (sess->np1_mapped_runs == sess->cap_p1_mapped_runs) {
    size_t ncap = sess->cap_p1_mapped_runs ? sess->cap_p1_mapped_runs * 2u : 64u;
    size_t bytes = 0;
    if (ncap <= sess->cap_p1_mapped_runs || !mulSize(ncap, sizeof(MappedVaRun), &bytes)) return 0;
    MappedVaRun *nr = (MappedVaRun *)realloc(sess->p1_mapped_runs, bytes);
    if (!nr) return 0;
    sess->p1_mapped_runs = nr;
    sess->cap_p1_mapped_runs = ncap;
  }
  sess->p1_mapped_runs[sess->np1_mapped_runs++] = (MappedVaRun){.lo = va, .hi = va + MEM_PAGE};
  return 1;
}

static int p1MappedHasPage(const ExecCaptureSession *sess, uint64_t pg_va) {
  size_t lo = 0u, hi = sess->np1_mapped_runs;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2u;
    const MappedVaRun *r = &sess->p1_mapped_runs[mid];
    if (pg_va < r->lo) hi = mid;
    else if (pg_va >= r->hi) lo = mid + 1u;
    else return (pg_va + MEM_PAGE <= r->hi) ? 1 : 0;
  }
  return 0;
}

static int addPlannedAnchor(ExecCaptureSession *sess, const PlannedAnchor *pa) {
  if (sess->nanchors == sess->cap_anchors) {
    uint32_t ncap = sess->cap_anchors ? sess->cap_anchors * 2u : 16u;
    if (ncap <= sess->cap_anchors) return 0;
    PlannedAnchor *np = (PlannedAnchor *)realloc(sess->anchors, (size_t)ncap * sizeof(*np));
    if (!np) return 0;
    sess->anchors = np;
    sess->cap_anchors = ncap;
  }
  sess->anchors[sess->nanchors++] = *pa;
  return 1;
}

static void queuedSnapFree(QueuedSnap *sn) {
  if (!sn) return;
  free(sn->ops);
  free(sn->passes);
  free(sn->draws);
  free(sn->dispatches);
  free(sn->copies);
  free(sn->clears);
  free(sn->rects);
  free(sn->barriers);
  free(sn->bar_ranges);
  free(sn->labels);
  free(sn->resolves);
  free(sn->maps);
  free(sn->page_list);
  free(sn->rasters);
  free(sn->binds);
  free(sn->upload);
  free(sn->build_as);
  free(sn->copy_as);
  free(sn->rt_geoms);
  free(sn->jobs);
  memset(sn, 0, sizeof(*sn));
}

static void queuedSnapListFree(QueuedSnapList *sl) {
  if (!sl) return;
  for (uint32_t i = 0; i < sl->count; i++) queuedSnapFree(&sl->items[i]);
  free(sl->items);
  memset(sl, 0, sizeof(*sl));
}

static int dupPodArray(const void *src, size_t count, size_t elem_sz, void **out,
                       const char *what, FcapStatus *err_st, FcapErr *err) {
  *out = NULL;
  if (count == 0u) return 1;
  if (!src) {
    *err_st = setErr(err, FCAP_E_SYNTAX, "%s has count=%zu with NULL pointer", what, count);
    return 0;
  }
  size_t bytes = 0;
  if (!mulSize(count, elem_sz, &bytes)) {
    *err_st = setErr(err, FCAP_E_NOMEM, "%s byte size overflow", what);
    return 0;
  }
  void *p = malloc(bytes);
  if (!p) {
    *err_st = setErr(err, FCAP_E_NOMEM, "oom copying %s (%zu bytes)", what, bytes);
    return 0;
  }
  memcpy(p, src, bytes);
  *out = p;
  return 1;
}

static int queuedSnapListGrow(QueuedSnapList *sl) {
  if (sl->count < sl->cap) return 1;
  uint32_t ncap = sl->cap ? sl->cap * 2u : 32u;
  size_t bytes = 0;
  if (ncap <= sl->cap || !mulSize(ncap, sizeof(QueuedSnap), &bytes)) {
    sl->err_st = setErr(sl->err, FCAP_E_NOMEM, "queued snapshot capacity overflow");
    return 0;
  }
  QueuedSnap *ni = (QueuedSnap *)realloc(sl->items, bytes);
  if (!ni) {
    sl->err_st = setErr(sl->err, FCAP_E_NOMEM, "oom growing queued snapshot");
    return 0;
  }
  sl->items = ni;
  sl->cap = ncap;
  return 1;
}

static int copyStreamSliceIntoSnap(QueuedSnap *sn, const ExecStream *s, uint32_t op_from, uint32_t op_count,
                                   FcapStatus *err_st, FcapErr *err) {
  if (!s) {
    *err_st = setErr(err, FCAP_E_SYNTAX, "SUBMIT item has null ExecStream");
    return 0;
  }
  if (op_from > s->nops || op_count > s->nops - op_from) {
    *err_st = setErr(err, FCAP_E_SYNTAX, "SUBMIT op slice out of bounds");
    return 0;
  }
  void *p = NULL;
  if (op_count > 0u) {
    if (!dupPodArray(s->ops ? (s->ops + op_from) : NULL, op_count, sizeof(ExecOp), &p, "ops", err_st, err)) return 0;
    sn->ops = (ExecOp *)p;
  }
  if (!dupPodArray(s->passes, s->npasses, sizeof(ExecPass), &p, "passes", err_st, err)) return 0;
  sn->passes = (ExecPass *)p;
  if (!dupPodArray(s->draws, s->ndraws, sizeof(ExecDraw), &p, "draws", err_st, err)) return 0;
  sn->draws = (ExecDraw *)p;
  if (!dupPodArray(s->dispatches, s->ndispatches, sizeof(ExecDispatch), &p, "dispatches", err_st, err)) return 0;
  sn->dispatches = (ExecDispatch *)p;
  if (!dupPodArray(s->copies, s->ncopies, sizeof(ExecCopy), &p, "copies", err_st, err)) return 0;
  sn->copies = (ExecCopy *)p;
  if (!dupPodArray(s->clears, s->nclears, sizeof(ExecClear), &p, "clears", err_st, err)) return 0;
  sn->clears = (ExecClear *)p;
  if (!dupPodArray(s->rects, s->nrects, sizeof(ExecRect), &p, "rects", err_st, err)) return 0;
  sn->rects = (ExecRect *)p;
  if (!dupPodArray(s->barriers, s->nbarriers, sizeof(ExecBarrier), &p, "barriers", err_st, err)) return 0;
  sn->barriers = (ExecBarrier *)p;
  if (!dupPodArray(s->bar_ranges, s->nbar_ranges, sizeof(ExecBarRange), &p, "bar_ranges", err_st, err)) return 0;
  sn->bar_ranges = (ExecBarRange *)p;
  if (!dupPodArray(s->labels, s->nlabels, sizeof(ExecLabel), &p, "labels", err_st, err)) return 0;
  sn->labels = (ExecLabel *)p;
  if (!dupPodArray(s->resolves, s->nresolves, sizeof(ExecResolve), &p, "resolves", err_st, err)) return 0;
  sn->resolves = (ExecResolve *)p;
  if (!dupPodArray(s->maps, s->nmaps, sizeof(ExecMap), &p, "maps", err_st, err)) return 0;
  sn->maps = (ExecMap *)p;
  if (!dupPodArray(s->page_list, s->npage_list, sizeof(uint32_t), &p, "page_list", err_st, err)) return 0;
  sn->page_list = (uint32_t *)p;
  if (!dupPodArray(s->rasters, s->nrasters, sizeof(ExecRaster), &p, "rasters", err_st, err)) return 0;
  sn->rasters = (ExecRaster *)p;
  if (!dupPodArray(s->binds, s->nbinds, sizeof(ExecBind), &p, "binds", err_st, err)) return 0;
  sn->binds = (ExecBind *)p;
  if (s->upload_bytes > (uint64_t)SIZE_MAX) {
    *err_st = setErr(err, FCAP_E_NOMEM, "upload_bytes overflow");
    return 0;
  }
  if (!dupPodArray(s->upload, (size_t)s->upload_bytes, 1u, &p, "upload", err_st, err)) return 0;
  sn->upload = (uint8_t *)p;
  if (!dupPodArray(s->build_as, s->nbuild_as, sizeof(ExecBuildAS), &p, "build_as", err_st, err)) return 0;
  sn->build_as = (ExecBuildAS *)p;
  if (!dupPodArray(s->copy_as, s->ncopy_as, sizeof(ExecCopyAS), &p, "copy_as", err_st, err)) return 0;
  sn->copy_as = (ExecCopyAS *)p;
  if (!dupPodArray(s->rt_geoms, s->nrt_geoms, sizeof(ExecRtGeom), &p, "rt_geoms", err_st, err)) return 0;
  sn->rt_geoms = (ExecRtGeom *)p;

  sn->owned_stream = *s;
  sn->owned_stream.nops = op_count;
  sn->owned_stream.ops = sn->ops;
  sn->owned_stream.passes = sn->passes;
  sn->owned_stream.draws = sn->draws;
  sn->owned_stream.dispatches = sn->dispatches;
  sn->owned_stream.copies = sn->copies;
  sn->owned_stream.clears = sn->clears;
  sn->owned_stream.rects = sn->rects;
  sn->owned_stream.barriers = sn->barriers;
  sn->owned_stream.bar_ranges = sn->bar_ranges;
  sn->owned_stream.labels = sn->labels;
  sn->owned_stream.resolves = sn->resolves;
  sn->owned_stream.maps = sn->maps;
  sn->owned_stream.page_list = sn->page_list;
  sn->owned_stream.rasters = sn->rasters;
  sn->owned_stream.binds = sn->binds;
  sn->owned_stream.upload = sn->upload;
  sn->owned_stream.build_as = sn->build_as;
  sn->owned_stream.copy_as = sn->copy_as;
  sn->owned_stream.rt_geoms = sn->rt_geoms;
  sn->owned_stream.done = NULL;
  sn->owned_stream.ctx = NULL;
  sn->q.stream = &sn->owned_stream;
  return 1;
}

// Called once under the execQueued() lock: a lock-free deep copy that must not call any exec* function.
static void collectQueuedOnItem(void *cb_ctx, const ExecCaptureQueued *q) {
  QueuedSnapList *sl = (QueuedSnapList *)cb_ctx;
  if (sl->err_st != FCAP_OK) return;
  if (!queuedSnapListGrow(sl)) return;
  QueuedSnap *sn = &sl->items[sl->count];
  memset(sn, 0, sizeof(*sn));
  sn->q = *q;
  sn->q.stream = NULL;
  sn->q.jobs = NULL;

  if (q->kind == EXEC_CAP_Q_SUBMIT) {
    if (!q->stream || !copyStreamSliceIntoSnap(sn, q->stream, 0u, q->stream->nops, &sl->err_st, sl->err)) {
      if (!q->stream) sl->err_st = setErr(sl->err, FCAP_E_SYNTAX, "SUBMIT item has null ExecStream");
      queuedSnapFree(sn);
      return;
    }
  } else if (q->kind == EXEC_CAP_Q_CONVERT) {
    void *jp = NULL;
    if (!dupPodArray(q->jobs, q->njobs, sizeof(GpuConvertJob), &jp, "CONVERT.jobs", &sl->err_st, sl->err)) {
      queuedSnapFree(sn);
      return;
    }
    sn->jobs = (GpuConvertJob *)jp;
    sn->q.jobs = sn->jobs;
  }
  sl->count++;
}

// Re-bind self-referential q.stream / q.jobs pointers after any realloc of QueuedSnapList.
static void fixupSnapListPointers(QueuedSnapList *sl) {
  for (uint32_t i = 0; i < sl->count; i++) {
    QueuedSnap *sn = &sl->items[i];
    if (sn->q.kind == EXEC_CAP_Q_SUBMIT) sn->q.stream = &sn->owned_stream;
    else if (sn->q.kind == EXEC_CAP_Q_CONVERT) sn->q.jobs = sn->jobs;
  }
}

// Expand map_run (.mapped) conversions into explicit FCAP_ITEM_CONVERT records right after
// the triggering EXEC_OP_MAP run (splitting the enclosing SUBMIT cleanly so replay preserves order).
static FcapStatus expandMappedConversions(QueuedSnapList *sl, const ExecCaptureProvider *prov,
                                          uint64_t *out_mapped_converts, FcapErr *err) {
  *out_mapped_converts = 0u;
  if (!prov->mapped_jobs) return FCAP_OK;
  QueuedSnapList out = {0};
  out.err = err;
  out.err_st = FCAP_OK;

  for (uint32_t idx = 0; idx < sl->count; idx++) {
    QueuedSnap *src = &sl->items[idx];
    if (src->q.kind != EXEC_CAP_Q_SUBMIT || !src->q.stream ||
        src->q.stream->nmaps == 0u || src->q.stream->nops == 0u) {
      if (!queuedSnapListGrow(&out)) { queuedSnapListFree(&out); return out.err_st; }
      out.items[out.count++] = *src;
      memset(src, 0, sizeof(*src));
      continue;
    }

    const ExecStream *s = src->q.stream;
    uint32_t seg_start = 0u;
    int split_any = 0;

    for (uint32_t i = 0u; i < s->nops; ) {
      if (s->ops[i].op != EXEC_OP_MAP) { i++; continue; }
      uint32_t map_end = i;
      while (map_end < s->nops && s->ops[map_end].op == EXEC_OP_MAP) map_end++;

      // Query prov->mapped_jobs for every EXEC_OP_MAP in this map_run [i, map_end).
      GpuConvertJob *mjobs = NULL;
      uint32_t nmjobs = 0u, cap_mjobs = 0u;
      for (uint32_t j = i; j < map_end; j++) {
        uint32_t mi = s->ops[j].at;
        if (mi >= s->nmaps) {
          free(mjobs);
          queuedSnapListFree(&out);
          return setErr(err, FCAP_E_SYNTAX, "SUBMIT EXEC_OP_MAP index %u >= nmaps %u", mi, s->nmaps);
        }
        const ExecMap *em = &s->maps[mi];
        if (em->first_page > s->npage_list || em->pages > s->npage_list - em->first_page) {
          free(mjobs);
          queuedSnapListFree(&out);
          return setErr(err, FCAP_E_SYNTAX, "SUBMIT map[%u] page range [%u,+%u) exceeds npage_list %u",
                        mi, em->first_page, em->pages, s->npage_list);
        }
        const uint32_t *pages = s->page_list + em->first_page;
        GpuConvertJob batch[256];
        for (uint32_t n = 257u; n > 256u; ) {
          n = prov->mapped_jobs(prov->ctx, em->va, pages, em->pages, batch, 256u);
          uint32_t take = (n > 256u) ? 256u : n;
          if (take > 0u) {
            if (nmjobs + take > cap_mjobs) {
              uint32_t ncap = cap_mjobs ? cap_mjobs * 2u : 32u;
              while (ncap < nmjobs + take) ncap *= 2u;
              GpuConvertJob *nj = (GpuConvertJob *)realloc(mjobs, (size_t)ncap * sizeof(*nj));
              if (!nj) {
                free(mjobs);
                queuedSnapListFree(&out);
                return setErr(err, FCAP_E_NOMEM, "oom collecting mapped conversion jobs");
              }
              mjobs = nj;
              cap_mjobs = ncap;
            }
            memcpy(mjobs + nmjobs, batch, (size_t)take * sizeof(*mjobs));
            nmjobs += take;
          }
        }
      }

      if (nmjobs > 0u) {
        // SUBMIT segment [seg_start, map_end).
        if (!queuedSnapListGrow(&out)) { free(mjobs); queuedSnapListFree(&out); return out.err_st; }
        QueuedSnap *seg = &out.items[out.count];
        memset(seg, 0, sizeof(*seg));
        seg->q = src->q;
        seg->q.stream = NULL;
        seg->is_split_cont = split_any;
        if (!copyStreamSliceIntoSnap(seg, s, seg_start, map_end - seg_start, &out.err_st, err)) {
          queuedSnapFree(seg); free(mjobs); queuedSnapListFree(&out); return out.err_st;
        }
        out.count++;
        split_any = 1;
        seg_start = map_end;

        // The FCAP_ITEM_CONVERT goes on the originating SUBMIT queue right after map_run, so per-queue FIFO order keeps MAP -> CONVERT ->
        // post-MAP.
        if (!queuedSnapListGrow(&out)) { free(mjobs); queuedSnapListFree(&out); return out.err_st; }
        QueuedSnap *cv = &out.items[out.count];
        memset(cv, 0, sizeof(*cv));
        cv->q.kind = EXEC_CAP_Q_CONVERT;
        cv->q.queue = src->q.queue;
        cv->q.arrival = src->q.arrival;
        cv->q.njobs = nmjobs;
        cv->jobs = mjobs;
        cv->q.jobs = mjobs;
        out.count++;
        *out_mapped_converts += nmjobs;
      } else {
        free(mjobs);
      }
      i = map_end;
    }

    if (!split_any) {
      if (!queuedSnapListGrow(&out)) { queuedSnapListFree(&out); return out.err_st; }
      out.items[out.count++] = *src;
      memset(src, 0, sizeof(*src));
    } else if (seg_start < s->nops) {
      if (!queuedSnapListGrow(&out)) { queuedSnapListFree(&out); return out.err_st; }
      QueuedSnap *tail = &out.items[out.count];
      memset(tail, 0, sizeof(*tail));
      tail->q = src->q;
      tail->q.stream = NULL;
      tail->is_split_cont = 1;
      if (!copyStreamSliceIntoSnap(tail, s, seg_start, s->nops - seg_start, &out.err_st, err)) {
        queuedSnapFree(tail); queuedSnapListFree(&out); return out.err_st;
      }
      out.count++;
    }
  }

  queuedSnapListFree(sl);
  *sl = out;
  fixupSnapListPointers(sl);
  return FCAP_OK;
}

// op-id allocator shared by Pass 1 and Pass 2

typedef struct {
  uint64_t last_sub[FCAP_QUEUE_LANE + 1u];
  uint32_t next_list[FCAP_QUEUE_LANE + 1u];
} OpIdTracker;

static void opIdTrackerInit(OpIdTracker *t) {
  memset(t, 0, sizeof(*t));
  for (uint32_t q = 0; q <= FCAP_QUEUE_LANE; q++) t->next_list[q] = 1u;
}

static int opIdNextSnap(OpIdTracker *t, const QueuedSnap *sn, FcapOpId *out) {
  const ExecCaptureQueued *q = &sn->q;
  if (q->queue > FCAP_QUEUE_LANE) return 0;
  out->queue = q->queue;
  out->op_ord = 0u;
  if (q->kind == EXEC_CAP_Q_SUBMIT) {
    if (sn->is_split_cont) {
      out->submission = t->last_sub[q->queue];
      out->list_ord = t->next_list[q->queue]++;
    } else {
      uint64_t sub = q->number ? q->number : (t->last_sub[q->queue] + 1u);
      t->last_sub[q->queue] = sub;
      t->next_list[q->queue] = 1u;
      out->submission = sub;
      out->list_ord = 0u;
    }
  } else {
    out->submission = t->last_sub[q->queue];
    out->list_ord = t->next_list[q->queue]++;
  }
  return 1;
}

// Pass 1 state (runs over the immutable QueuedSnapList).

typedef struct {
  const ExecCaptureProvider *prov;
  uint8_t *used; // optional (NULL during Phase-2 anchor-only pass)
  uint32_t max_handle;
  int collect_map_phys;
  int track_msaa;
  uint32_t *map_phys;
  size_t nmap_phys;
  size_t cap_map_phys;
  OpIdTracker id_track;
  int record_anchors;
  uint64_t explicit_converts;
  // Last-writer attachment table: 2 slots per root handle [root*2 + 0 = color/depth, root*2 + 1 = stencil].
  PlannedAnchor *last_writer;
  uint8_t *root_uav_writable; // 1 if root texture has usage & 2 (shaderWrite)
  PlannedAnchor *presents;
  uint32_t npresents;
  uint32_t cap_presents;
  uint64_t order_seq;
  uint64_t first_scale_seq;
  FcapMsaaTracker msaa;
  FcapStatus err_st;
  FcapErr *err;
} Pass1Ctx;

static int capMsaaLookup(void *ctx, uint32_t handle, FcapMsaaTexInfo *out) {
  const ExecCaptureProvider *prov = (const ExecCaptureProvider *)ctx;
  ExecTexSnapshot ts;
  if (!prov || !prov->get_tex(prov->ctx, handle, &ts)) return 0;
  out->parent     = ts.parent;
  out->format     = ts.format;
  out->type       = ts.type;
  out->width      = ts.width;
  out->height     = ts.height;
  out->depth      = ts.depth;
  out->levels     = ts.levels;
  out->slices     = ts.slices;
  out->samples    = ts.samples;
  out->usage      = ts.usage;
  out->base_level = ts.base_level;
  out->base_slice = ts.base_slice;
  out->is_view    = ts.view ? 1u : 0u;
  return 1;
}

static void markHandle(Pass1Ctx *c, ExecHandle h, uint8_t kind_bit, const char *where) {
  if (!h || !c->used || c->err_st != FCAP_OK) return;
  if (h > c->max_handle) {
    c->err_st = setErr(c->err, FCAP_E_SYNTAX,
                       "%s references handle %u > max_handle %u", where, h, c->max_handle);
    return;
  }
  c->used[h] |= kind_bit;
}

static uint32_t rootTexOf(const ExecCaptureProvider *prov, ExecHandle h, ExecTexSnapshot *out_snap) {
  ExecTexSnapshot snap;
  memset(&snap, 0, sizeof(snap));
  if (!h || !prov->get_tex(prov->ctx, h, &snap)) return 0u;
  if (out_snap) *out_snap = snap;
  return snap.view ? snap.parent : h;
}

static void markPresentRootOverwritten(Pass1Ctx *c, uint32_t root) {
  if (!c->record_anchors || !root) return;
  for (uint32_t i = 0; i < c->npresents; i++) {
    if (c->presents[i].root_handle == root) {
      c->presents[i].overwritten = 1;
      c->presents[i].valid = 0;
    }
  }
}

static void invalidateRootAnchor(Pass1Ctx *c, ExecHandle h) {
  if (!c->record_anchors || !c->last_writer || !h) return;
  uint32_t root = rootTexOf(c->prov, h, NULL);
  if (!root) root = h;
  if (root && root <= c->max_handle) {
    c->last_writer[(size_t)root * 2u + 0u].valid = 0;
    c->last_writer[(size_t)root * 2u + 1u].valid = 0;
    markPresentRootOverwritten(c, root);
  }
}

static void invalidateAllUavAnchors(Pass1Ctx *c) {
  if (!c->record_anchors || !c->last_writer || !c->root_uav_writable) return;
  for (uint32_t r = 1u; r <= c->max_handle; r++) {
    if (c->root_uav_writable[r]) {
      c->last_writer[(size_t)r * 2u + 0u].valid = 0;
      c->last_writer[(size_t)r * 2u + 1u].valid = 0;
      markPresentRootOverwritten(c, r);
    }
  }
}

static void pushMapPhys(Pass1Ctx *c, uint32_t phys_id) {
  if (phys_id == MEM_NONE || c->err_st != FCAP_OK) return;
  if (c->nmap_phys == c->cap_map_phys) {
    size_t ncap = c->cap_map_phys ? c->cap_map_phys * 2u : 256u;
    size_t bytes = 0;
    if (ncap <= c->cap_map_phys || !mulSize(ncap, sizeof(uint32_t), &bytes)) {
      c->err_st = setErr(c->err, FCAP_E_NOMEM, "map_phys overflow");
      return;
    }
    uint32_t *np = (uint32_t *)realloc(c->map_phys, bytes);
    if (!np) {
      c->err_st = setErr(c->err, FCAP_E_NOMEM, "oom tracking map_phys");
      return;
    }
    c->map_phys = np;
    c->cap_map_phys = ncap;
  }
  c->map_phys[c->nmap_phys++] = phys_id;
}

static void pushPresentAnchor(Pass1Ctx *c, const FcapOpId *op_id, ExecHandle h, int32_t slot,
                              const int32_t *src_rect, const char *name) {
  if (!c->record_anchors || !h || c->err_st != FCAP_OK) return;
  for (uint32_t i = 0; i < c->npresents; i++) {
    if (fcapOpIdEqual(&c->presents[i].op_id, op_id) &&
        c->presents[i].tex_handle == h && c->presents[i].slot == slot) return;
  }
  if (c->npresents == c->cap_presents) {
    uint32_t ncap = c->cap_presents ? c->cap_presents * 2u : 4u;
    if (ncap <= c->cap_presents) {
      c->err_st = setErr(c->err, FCAP_E_NOMEM, "present anchor overflow");
      return;
    }
    PlannedAnchor *np = (PlannedAnchor *)realloc(c->presents, (size_t)ncap * sizeof(*np));
    if (!np) {
      c->err_st = setErr(c->err, FCAP_E_NOMEM, "oom present anchors");
      return;
    }
    c->presents = np;
    c->cap_presents = ncap;
  }
  ExecTexSnapshot snap;
  uint32_t root = rootTexOf(c->prov, h, &snap);
  if (root && root <= c->max_handle) {
    ExecTexSnapshot rsnap;
    if (c->prov->get_tex(c->prov->ctx, root, &rsnap) && (rsnap.usage & 2u)) {
      c->root_uav_writable[root] = 1u;
    }
  }
  PlannedAnchor pa;
  memset(&pa, 0, sizeof(pa));
  pa.kind = FCAP_ANCHOR_PRESENT;
  pa.op_id = *op_id;
  pa.slot = slot;
  pa.tex_handle = h;
  pa.root_handle = root ? root : h;
  pa.level = 0;
  pa.slice = 0;
  pa.layers = 1;
  pa.order_seq = ++c->order_seq;
  pa.valid = 1;
  pa.overwritten = 0;
  if (src_rect && (src_rect[0] || src_rect[1] || src_rect[2] || src_rect[3])) {
    pa.has_src_rect = 1;
    memcpy(pa.src_rect, src_rect, sizeof(pa.src_rect));
  }
  snprintf(pa.name, sizeof(pa.name), "%s", name ? name : "present");
  c->presents[c->npresents++] = pa;
}

static void pass1OnSnap(Pass1Ctx *c, const QueuedSnap *sn) {
  if (c->err_st != FCAP_OK) return;
  const ExecCaptureQueued *q = &sn->q;

  FcapOpId base_id;
  if (!opIdNextSnap(&c->id_track, sn, &base_id)) {
    c->err_st = setErr(c->err, FCAP_E_SYNTAX, "queued item queue %u exceeds FCAP_QUEUE_LANE (%u)",
                       q->queue, (unsigned)FCAP_QUEUE_LANE);
    return;
  }

  switch (q->kind) {
    case EXEC_CAP_Q_CONVERT:
      if (q->njobs > 0 && !q->jobs) {
        c->err_st = setErr(c->err, FCAP_E_SYNTAX, "CONVERT item has njobs=%u with null jobs", q->njobs);
        return;
      }
      c->explicit_converts += q->njobs;
      for (uint32_t i = 0; i < q->njobs; i++) {
        markHandle(c, q->jobs[i].texture, CAP_USED_TEX, "CONVERT");
        if (c->track_msaa) fcapMsaaNoteConvert(&c->msaa, q->jobs[i].texture);
        invalidateRootAnchor(c, q->jobs[i].texture);
      }
      break;

    case EXEC_CAP_Q_SIGNAL:
    case EXEC_CAP_Q_WAIT:
      if (!q->fence) {
        c->err_st = setErr(c->err, FCAP_E_SYNTAX, "SIGNAL/WAIT item has null fence pointer");
        return;
      }
      break;

    case EXEC_CAP_Q_WAIT_LABEL:
      break;

    case EXEC_CAP_Q_PRESENT:
      markHandle(c, q->image, CAP_USED_TEX, "PRESENT");
      if (c->track_msaa) fcapMsaaNotePresent(&c->msaa, q->queue, q->image);
      pushPresentAnchor(c, &base_id, q->image, -1, q->src, "present");
      break;

    case EXEC_CAP_Q_PRESENT2:
      if (q->p2_flags & ~(uint32_t)EXEC_PRESENT2_KNOWN) {
        c->err_st = setErr(c->err, FCAP_E_UNSUPPORTED,
                           "PRESENT2 item has unknown p2_flags 0x%x", q->p2_flags);
        return;
      }
      markHandle(c, q->plane0, CAP_USED_TEX, "PRESENT2.plane0");
      markHandle(c, q->plane1, CAP_USED_TEX, "PRESENT2.plane1");
      if (c->track_msaa) {
        if (q->plane0) fcapMsaaNotePresent(&c->msaa, q->queue, q->plane0);
        if (q->plane1) fcapMsaaNotePresent(&c->msaa, q->queue, q->plane1);
      }
      if (q->plane0) pushPresentAnchor(c, &base_id, q->plane0, -1, NULL, "present");
      if (q->plane1) {
        int32_t sl = q->plane0 ? -2 : -1;
        pushPresentAnchor(c, &base_id, q->plane1, sl, NULL, q->plane0 ? "plane1" : "present");
      }
      break;

    case EXEC_CAP_Q_SUBMIT: {
      const ExecStream *s = q->stream;
      if (!s) {
        c->err_st = setErr(c->err, FCAP_E_SYNTAX, "SUBMIT item has null ExecStream");
        return;
      }
      for (uint32_t i = 0; i < s->npasses; i++) {
        for (int k = 0; k < 8; k++) markHandle(c, s->passes[i].color[k].texture, CAP_USED_TEX, "PASS.color");
        markHandle(c, s->passes[i].depth.texture, CAP_USED_TEX, "PASS.depth");
        markHandle(c, s->passes[i].stencil.texture, CAP_USED_TEX, "PASS.stencil");
      }
      for (uint32_t i = 0; i < s->ndraws; i++) {
        markHandle(c, s->draws[i].pipeline, CAP_USED_PIPE, "DRAW.pipeline");
      }
      for (uint32_t i = 0; i < s->ndispatches; i++) {
        markHandle(c, s->dispatches[i].pipeline, CAP_USED_PIPE, "DISPATCH.pipeline");
      }
      for (uint32_t i = 0; i < s->ncopies; i++) {
        const ExecCopy *cp = &s->copies[i];
        markHandle(c, cp->from_texture, CAP_USED_TEX, "COPY.from");
        markHandle(c, cp->to_texture, CAP_USED_TEX, "COPY.to");
        if (cp->kind == EXEC_COPY_SCALE) {
          markHandle(c, (ExecHandle)(cp->from_va & 0xffffffffu), CAP_USED_TEX, "COPY_SCALE.depth");
          markHandle(c, (ExecHandle)(cp->from_va >> 32), CAP_USED_TEX, "COPY_SCALE.motion");
          markHandle(c, (ExecHandle)(cp->to_va & 0xffffffffu), CAP_USED_TEX, "COPY_SCALE.reactive");
        }
      }
      for (uint32_t i = 0; i < s->nclears; i++) {
        markHandle(c, s->clears[i].texture, CAP_USED_TEX, "CLEAR.texture");
      }
      if (c->collect_map_phys) {
        for (uint32_t i = 0; i < s->nmaps; i++) {
          const ExecMap *em = &s->maps[i];
          if (em->first_page > s->npage_list || em->pages > s->npage_list - em->first_page) {
            c->err_st = setErr(c->err, FCAP_E_SYNTAX,
                               "SUBMIT map[%u] page range [%u,+%u) exceeds npage_list %u",
                               i, em->first_page, em->pages, s->npage_list);
            return;
          }
          for (uint32_t p = 0; p < em->pages; p++) {
            pushMapPhys(c, s->page_list[em->first_page + p]);
          }
        }
      }

      // Track MSAA initial-contents liveness in exact op execution order (independent of record_anchors).
      if (c->track_msaa) fcapMsaaNoteStream(&c->msaa, q->queue, s);

      // Walk ops in exact execution order to plan valid last-writer attachment anchors (incl. stencil)
      // and detect any post-present overwrites of presented source textures.
      if (c->record_anchors && c->last_writer) {
        for (uint32_t op_i = 0; op_i < s->nops; op_i++) {
          ExecOp op = s->ops[op_i];
          FcapOpId oid = base_id;
          oid.op_ord = op_i;

          if (op.op == EXEC_OP_PASS && op.at < s->npasses) {
            // Any graphics pass's fragment shader could also write to a UAV-writable texture.
            invalidateAllUavAnchors(c);
            const ExecPass *p = &s->passes[op.at];
            for (int slot = 0; slot <= 9; slot++) {
              const ExecTarget *t = (slot < 8) ? &p->color[slot]
                                  : (slot == 8 ? &p->depth : &p->stencil);
              if (!t->texture) continue;
              ExecTexSnapshot snap;
              uint32_t root = rootTexOf(c->prov, t->texture, &snap);
              if (!root || root > c->max_handle) continue;
              size_t lw_idx = (size_t)root * 2u + ((slot == 9) ? 1u : 0u);
              if (!t->read_only) markPresentRootOverwritten(c, root);
              if (t->discard_after || t->read_only) {
                if (!t->read_only) c->last_writer[lw_idx].valid = 0;
                continue;
              }
              ExecTexSnapshot rsnap;
              if (!c->prov->get_tex(c->prov->ctx, root, &rsnap)) continue;
              if (rsnap.usage & 2u) c->root_uav_writable[root] = 1u;
              if (rsnap.samples > 1u || rsnap.lazy != 0u || rsnap.type == 7u) {
                c->last_writer[lw_idx].valid = 0;
                continue;
              }
              uint32_t blk = 0;
              uint32_t pl = (slot == 9)
                          ? ((rsnap.format == 260u) ? 2u : 0u)
                          : ((rsnap.format == 260u) ? 1u : 0u);
              if (!c->prov->format_bytes(c->prov->ctx, rsnap.format, pl, &blk) || blk == 0u) {
                c->last_writer[lw_idx].valid = 0;
                continue;
              }
              PlannedAnchor pa;
              memset(&pa, 0, sizeof(pa));
              pa.kind = FCAP_ANCHOR_ATTACHMENT;
              pa.op_id = oid;
              pa.slot = slot;
              pa.tex_handle = t->texture;
              pa.root_handle = root;
              pa.level = t->level;
              pa.slice = t->slice;
              pa.layers = p->layers ? p->layers : 1u;
              pa.order_seq = ++c->order_seq;
              pa.valid = 1;
              snprintf(pa.name, sizeof(pa.name), "pass_q%u_s%llu_o%u_slot%d",
                       oid.queue, (unsigned long long)oid.submission, oid.op_ord, slot);
              c->last_writer[lw_idx] = pa;
            }
          } else if (op.op == EXEC_OP_COPY && op.at < s->ncopies) {
            const ExecCopy *cp = &s->copies[op.at];
            if (cp->kind == EXEC_COPY_SCALE && c->first_scale_seq == 0u) {
              c->first_scale_seq = ++c->order_seq;
            }
            if (cp->to_texture) invalidateRootAnchor(c, cp->to_texture);
          } else if (op.op == EXEC_OP_CLEAR && op.at < s->nclears) {
            const ExecClear *cl = &s->clears[op.at];
            if (cl->texture) invalidateRootAnchor(c, cl->texture);
          } else if (op.op == EXEC_OP_DISPATCH) {
            // A subsequent compute dispatch could overwrite any UAV-writable texture.
            invalidateAllUavAnchors(c);
          }
        }
      }
      break;
    }

    default:
      c->err_st = setErr(c->err, FCAP_E_UNSUPPORTED, "unknown ExecCaptureQueuedKind %u",
                         (unsigned)q->kind);
      return;
  }
}

// Pass 2 item writer (runs over the same immutable QueuedSnapList).

typedef struct {
  FcapWriter *writer;
  FenceMap *fences;
  OpIdTracker id_track;
  uint32_t items_written;
  FcapStatus err_st;
  FcapErr *err;
} Pass2Ctx;

static void pass2OnSnap(Pass2Ctx *c, const QueuedSnap *sn) {
  if (c->err_st != FCAP_OK) return;
  const ExecCaptureQueued *q = &sn->q;

  FcapItemRec rec;
  memset(&rec, 0, sizeof(rec));
  if (!opIdNextSnap(&c->id_track, sn, &rec.id)) {
    c->err_st = setErr(c->err, FCAP_E_SYNTAX, "queued item queue %u out of range", q->queue);
    return;
  }

  switch (q->kind) {
    case EXEC_CAP_Q_SUBMIT: {
      const ExecStream *s = q->stream;
      if (!s) {
        c->err_st = setErr(c->err, FCAP_E_SYNTAX, "SUBMIT item null stream");
        return;
      }
      rec.kind = FCAP_ITEM_SUBMIT;
      rec.u.submit.flags        = s->flags;
      rec.u.submit.nops         = s->nops;
      rec.u.submit.npasses      = s->npasses;
      rec.u.submit.ndraws       = s->ndraws;
      rec.u.submit.ndispatches  = s->ndispatches;
      rec.u.submit.ncopies      = s->ncopies;
      rec.u.submit.nclears      = s->nclears;
      rec.u.submit.nrects       = s->nrects;
      rec.u.submit.nbarriers    = s->nbarriers;
      rec.u.submit.nlabels      = s->nlabels;
      rec.u.submit.nresolves    = s->nresolves;
      rec.u.submit.nmaps        = s->nmaps;
      rec.u.submit.npage_list   = s->npage_list;
      rec.u.submit.nrasters     = s->nrasters;
      rec.u.submit.nbinds       = s->nbinds;
      rec.u.submit.nbuild_as    = s->nbuild_as;
      rec.u.submit.ncopy_as     = s->ncopy_as;
      rec.u.submit.nrt_geoms    = s->nrt_geoms;
      rec.u.submit.upload_bytes = s->upload_bytes;
      rec.u.submit.ops        = (ExecOp *)(uintptr_t)s->ops;
      rec.u.submit.passes     = (ExecPass *)(uintptr_t)s->passes;
      rec.u.submit.draws      = (ExecDraw *)(uintptr_t)s->draws;
      rec.u.submit.dispatches = (ExecDispatch *)(uintptr_t)s->dispatches;
      rec.u.submit.copies     = (ExecCopy *)(uintptr_t)s->copies;
      rec.u.submit.clears     = (ExecClear *)(uintptr_t)s->clears;
      rec.u.submit.rects      = (ExecRect *)(uintptr_t)s->rects;
      rec.u.submit.barriers   = (ExecBarrier *)(uintptr_t)s->barriers;
      rec.u.submit.labels     = (ExecLabel *)(uintptr_t)s->labels;
      rec.u.submit.resolves   = (ExecResolve *)(uintptr_t)s->resolves;
      rec.u.submit.maps       = (ExecMap *)(uintptr_t)s->maps;
      rec.u.submit.page_list  = (uint32_t *)(uintptr_t)s->page_list;
      rec.u.submit.rasters    = (ExecRaster *)(uintptr_t)s->rasters;
      rec.u.submit.binds      = (ExecBind *)(uintptr_t)s->binds;
      rec.u.submit.upload     = (uint8_t *)(uintptr_t)s->upload;
      rec.u.submit.build_as   = (ExecBuildAS *)(uintptr_t)s->build_as;
      rec.u.submit.copy_as    = (ExecCopyAS *)(uintptr_t)s->copy_as;
      rec.u.submit.rt_geoms   = (ExecRtGeom *)(uintptr_t)s->rt_geoms;
      break;
    }

    case EXEC_CAP_Q_CONVERT:
      rec.kind = FCAP_ITEM_CONVERT;
      rec.u.convert.njobs = q->njobs;
      rec.u.convert.jobs  = (GpuConvertJob *)(uintptr_t)q->jobs;
      break;

    case EXEC_CAP_Q_SIGNAL:
    case EXEC_CAP_Q_WAIT: {
      uint64_t fid = fenceMapId(c->fences, q->fence);
      if (!fid) {
        c->err_st = setErr(c->err, FCAP_E_NOMEM, "failed to assign fence_id");
        return;
      }
      rec.kind = (q->kind == EXEC_CAP_Q_SIGNAL) ? FCAP_ITEM_SIGNAL : FCAP_ITEM_WAIT;
      rec.u.fence.fence_id     = fid;
      rec.u.fence.value        = q->value;
      rec.u.fence.initial_cell = q->cell;
      break;
    }

    case EXEC_CAP_Q_WAIT_LABEL:
      rec.kind = FCAP_ITEM_WAIT_LABEL;
      rec.u.wait_label.va    = q->va;
      rec.u.wait_label.mask  = q->mask;
      rec.u.wait_label.value = q->value;
      rec.u.wait_label.bytes = q->word;
      rec.u.wait_label.cmp   = (uint32_t)q->cmp;
      break;

    case EXEC_CAP_Q_PRESENT:
      rec.kind = FCAP_ITEM_PRESENT;
      rec.u.present.image_handle = q->image;
      memcpy(rec.u.present.src, q->src, sizeof(rec.u.present.src));
      rec.u.present.interval_us  = q->interval_us;
      rec.u.present.token        = q->token;
      break;

    case EXEC_CAP_Q_PRESENT2:
      rec.kind = FCAP_ITEM_PRESENT_PLANES;
      rec.u.present_planes.plane0   = q->plane0;
      rec.u.present_planes.plane1   = q->plane1;
      rec.u.present_planes.frame_no = q->frame_no;
      rec.u.present_planes.p2_flags = q->p2_flags;
      break;

    default:
      c->err_st = setErr(c->err, FCAP_E_UNSUPPORTED, "unknown queued kind %u", (unsigned)q->kind);
      return;
  }

  FcapStatus st = fcapWriteItem(c->writer, &rec, c->err);
  if (st != FCAP_OK) {
    c->err_st = st;
    return;
  }
  c->items_written++;
}

static FcapStatus emitUnchecked(ExecCaptureSession *sess, const FcapOpId *op_id,
                                const char *kind, const char *res, const char *sub,
                                const char *reason, const ExecTexSnapshot *ts, FcapErr *err) {
  FcapUncheckedRec u;
  memset(&u, 0, sizeof(u));
  if (op_id) u.op_id = *op_id;
  snprintf(u.resource_kind, sizeof(u.resource_kind), "%s", kind ? kind : "tex");
  snprintf(u.resource_id, sizeof(u.resource_id), "%s", res ? res : "");
  snprintf(u.sub_id, sizeof(u.sub_id), "%s", sub ? sub : "");
  snprintf(u.reason, sizeof(u.reason), "%s", reason ? reason : "unsupported");
  FcapStatus st = fcapWriteUnchecked(sess->writer, &u, err);
  if (st == FCAP_OK) {
    sess->stats.unchecked++;
    if (strcmp(u.reason, "msaa_initial_contents_unsupported") == 0) {
      sess->stats.unchecked_msaa++;
    }
    char tex_meta[192] = "";
    if (ts) {
      snprintf(tex_meta, sizeof(tex_meta),
               " (fmt=%u type=%u %ux%ux%u lv=%u sl=%u samples=%u usage=0x%x lazy=%u)",
               ts->format, ts->type, ts->width, ts->height, ts->depth,
               ts->levels, ts->slices, ts->samples, ts->usage, ts->lazy);
    }
    fprintf(stderr,
            "[capture] UNCHECKED #%u op=q%u:s%llu:l%u:o%u kind=%s res=%s sub=%s reason=%s%s\n",
            sess->stats.unchecked,
            u.op_id.queue, (unsigned long long)u.op_id.submission,
            u.op_id.list_ord, u.op_id.op_ord,
            u.resource_kind, u.resource_id, u.sub_id, u.reason, tex_meta);
  }
  return st;
}

static FcapStatus flushPageRun(FcapWriter *w, uint64_t va_base,
                               FcapPageEntry *entries, uint32_t *count, FcapErr *err) {
  if (*count == 0u) return FCAP_OK;
  FcapPageRunRec run = {.va_base = va_base, .count = *count, .entries = entries};
  FcapStatus st = fcapWritePageRun(w, &run, err);
  *count = 0u;
  return st;
}

static int cmpAnchorDesc(const void *a, const void *b) {
  const PlannedAnchor *x = (const PlannedAnchor *)a;
  const PlannedAnchor *y = (const PlannedAnchor *)b;
  if (x->order_seq > y->order_seq) return -1;
  if (x->order_seq < y->order_seq) return 1;
  return 0;
}

// Is the texture already anchored as a presented picture?
static int isPresentAnchor(const Pass1Ctx *p1, uint32_t root) {
  for (uint32_t p = 0; p < p1->npresents; p++)
    if (p1->presents[p].valid && !p1->presents[p].overwritten && p1->presents[p].root_handle == root) return 1;
  return 0;
}

static FcapStatus finalizePlannedAnchors(ExecCaptureSession *sess,
                                         const ExecCaptureProvider *tex_prov,
                                         const Pass1Ctx *p1,
                                         uint32_t max_h, FcapErr *err) {
  if (!sess->record_anchors) return FCAP_OK;
  const ExecCaptureProvider *prov = tex_prov ? tex_prov : &sess->prov;
  for (uint32_t i = 0; i < p1->npresents; i++) {
    if (p1->presents[i].overwritten || !p1->presents[i].valid) {
      char rname[64];
      snprintf(rname, sizeof(rname), "tex:%u", p1->presents[i].tex_handle);
      const char *sub = (p1->presents[i].slot == -2) ? "plane1" : "present";
      ExecTexSnapshot pts;
      const ExecTexSnapshot *ptsp = prov->get_tex(prov->ctx, p1->presents[i].tex_handle, &pts) ? &pts : NULL;
      FcapStatus ust = emitUnchecked(sess, &p1->presents[i].op_id, "present", rname, sub,
                                     "present_source_overwritten_later_in_frame", ptsp, err);
      if (ust != FCAP_OK) return ust;
      continue;
    }
    if (!addPlannedAnchor(sess, &p1->presents[i])) {
      return setErr(err, FCAP_E_NOMEM, "oom storing present anchor");
    }
  }
  uint32_t want_att = sess->max_attachment_anchors;
  if (want_att > CAP_MAX_ANCHORS_CAP) want_att = CAP_MAX_ANCHORS_CAP;
  if (want_att > 0u && p1->last_writer) {
    // Gather all valid last-writer attachment candidates (color/depth + stencil, excluding roots anchored as present).
    uint32_t ncands = 0;
    for (uint32_t r = 1u; r <= max_h; r++) {
      if (isPresentAnchor(p1, r)) continue;
      for (size_t k = 0; k < 2u; k++) {
        if (p1->last_writer[(size_t)r * 2u + k].valid) ncands++;
      }
    }
    if (ncands > 0u) {
      PlannedAnchor *cands = (PlannedAnchor *)malloc((size_t)ncands * sizeof(*cands));
      if (!cands) return setErr(err, FCAP_E_NOMEM, "oom collecting attachment anchors");
      uint32_t widx = 0;
      for (uint32_t r = 1u; r <= max_h; r++) {
        if (isPresentAnchor(p1, r)) continue;
        for (size_t k = 0; k < 2u; k++) {
          if (p1->last_writer[(size_t)r * 2u + k].valid) {
            cands[widx++] = p1->last_writer[(size_t)r * 2u + k];
          }
        }
      }
      qsort(cands, ncands, sizeof(*cands), cmpAnchorDesc);
      if (p1->first_scale_seq > 0u && ncands > want_att) {
        // Reserve half of the attachment anchor budget for pre-SCALE passes when EXEC_COPY_SCALE
        // is present so live anchors verify both pre-upscale 3D rendering and post-upscale passes.
        // cands[] is sorted descending by order_seq: [0..npost) are post-SCALE, [npost..ncands) pre-SCALE.
        uint32_t npost = 0u;
        while (npost < ncands && cands[npost].order_seq > p1->first_scale_seq) npost++;
        uint32_t npre = ncands - npost;
        uint32_t pre_quota = want_att / 2u;
        uint32_t take_pre = (npre < pre_quota) ? npre : pre_quota;
        uint32_t post_quota = want_att - take_pre;
        uint32_t take_post = (npost < post_quota) ? npost : post_quota;
        if (take_post + take_pre < want_att && take_pre < npre) {
          uint32_t extra = want_att - (take_post + take_pre);
          if (extra > npre - take_pre) extra = npre - take_pre;
          take_pre += extra;
        }
        for (uint32_t i = 0; i < take_post; i++) {
          if (!addPlannedAnchor(sess, &cands[i])) {
            free(cands);
            return setErr(err, FCAP_E_NOMEM, "oom adding post-SCALE attachment anchor");
          }
        }
        for (uint32_t i = 0; i < take_pre; i++) {
          if (!addPlannedAnchor(sess, &cands[npost + i])) {
            free(cands);
            return setErr(err, FCAP_E_NOMEM, "oom adding pre-SCALE attachment anchor");
          }
        }
      } else {
        uint32_t take = (ncands < want_att) ? ncands : want_att;
        for (uint32_t i = 0; i < take; i++) {
          if (!addPlannedAnchor(sess, &cands[i])) {
            free(cands);
            return setErr(err, FCAP_E_NOMEM, "oom adding attachment anchor");
          }
        }
      }
      free(cands);
    }
  }
  return FCAP_OK;
}

static ExecCaptureSession *captureBeginImpl(const ExecCaptureProvider *prov,
                                            const ExecCaptureConfig *cfg,
                                            int defer_items,
                                            FcapErr *err) {
  if (!prov || !cfg || !cfg->dir || !cfg->dir[0]) {
    setErr(err, FCAP_E_BAD_ARG, "execCaptureBegin: null provider/config/dir");
    return NULL;
  }
  if (!prov->get_limits || !prov->max_handles || !prov->queue_type || !prov->walk_queued ||
      !prov->get_rows || !prov->get_samplers || !prov->get_tex || !prov->format_bytes ||
      !prov->get_pipe || !prov->free_pipe || !prov->read_tex_plane ||
      !prov->gpu_page_at || !prov->page_bytes) {
    setErr(err, FCAP_E_BAD_ARG, "execCaptureBegin: incomplete ExecCaptureProvider callbacks");
    return NULL;
  }

  uint32_t queues = 0, view_rows = 0, sampler_rows = 0;
  prov->get_limits(prov->ctx, &queues, &view_rows, &sampler_rows);
  if (queues == 0u || queues > FCAP_MAX_QUEUES || view_rows == 0u ||
      sampler_rows < XN_RAW_SAMPLER_ROWS) {
    setErr(err, FCAP_E_ABI_MISMATCH,
           "execCaptureBegin: invalid limits queues=%u view_rows=%u sampler_rows=%u (min samplers=%u)",
           queues, view_rows, sampler_rows, (unsigned)XN_RAW_SAMPLER_ROWS);
    return NULL;
  }

  uint64_t va_lo = cfg->va_lo ? cfg->va_lo : (prov->va_lo ? prov->va_lo : MEM_LO);
  uint64_t va_hi = cfg->va_hi ? cfg->va_hi : (prov->va_hi ? prov->va_hi : MEM_HI);
  if (va_lo < MEM_LO || va_hi > MEM_HI || va_lo > va_hi ||
      (va_lo & (MEM_PAGE - 1u)) != 0u || (va_hi & (MEM_PAGE - 1u)) != 0u) {
    setErr(err, FCAP_E_BAD_ARG, "execCaptureBegin: invalid VA scan range [0x%llx, 0x%llx)",
           (unsigned long long)va_lo, (unsigned long long)va_hi);
    return NULL;
  }

  ExecCaptureSession *sess = (ExecCaptureSession *)calloc(1, sizeof(*sess));
  if (!sess) {
    setErr(err, FCAP_E_NOMEM, "execCaptureBegin: out of memory");
    return NULL;
  }
  sess->prov = *prov;
  sess->record_anchors = cfg->record_anchors ? 1 : 0;
  sess->max_attachment_anchors = cfg->max_attachment_anchors;
  sess->defer_items = defer_items ? 1 : 0;
  sess->va_lo = va_lo;
  sess->va_hi = va_hi;

  FcapHeader hdr;
  fcapHeaderInitDefault(&hdr, queues, view_rows, sampler_rows, cfg->frame_number,
                        cfg->build_fingerprint, cfg->machine_fingerprint);
  if (sess->record_anchors) hdr.capture_flags |= FCAP_FLAG_HAS_ANCHORS;
  if (prov->rdna_blob) hdr.capture_flags |= FCAP_FLAG_HAS_RDNA_BLOBS;
  if (cfg->twins) hdr.capture_flags |= FCAP_FLAG_HAS_TWINS;

  sess->writer = fcapWriterOpen(cfg->dir, &hdr, err);
  if (!sess->writer) {
    free(sess);
    return NULL;
  }

  uint32_t max_h = prov->max_handles(prov->ctx);
  uint8_t *used = (uint8_t *)calloc((size_t)max_h + 1u, 1u);
  ExecRowSnapshot *rows = NULL;
  ExecSamplerSnapshot *samplers = NULL;
  FcapPageEntry *run_buf = NULL;
  PhysMap pmap = {0};
  FenceMap fmap = {0};
  QueuedSnapList qsnaps = {0};
  qsnaps.err = err;
  qsnaps.err_st = FCAP_OK;
  Pass1Ctx p1;
  memset(&p1, 0, sizeof(p1));
  int quiesced = 0;

  if (!used) {
    setErr(err, FCAP_E_NOMEM, "execCaptureBegin: oom allocating used[%u]", max_h);
    goto fail;
  }

  // Record initial cumulative conversion count so execCaptureFinish can detect uncaptured conversions.
  if (prov->get_converts) {
    sess->start_converts = prov->get_converts(prov->ctx);
  }

  // Queue types for 0..queues-1.
  for (uint32_t q = 0; q < queues; q++) {
    FcapQueueTypeRec qt = {.queue = q, .queue_type = (uint32_t)prov->queue_type(prov->ctx, q)};
    if (fcapWriteQueueType(sess->writer, &qt, err) != FCAP_OK) goto fail;
  }

  // One atomic walk of the queued items, so both passes see the same list.
  prov->walk_queued(prov->ctx, collectQueuedOnItem, &qsnaps);
  if (qsnaps.err_st != FCAP_OK) goto fail;
  fixupSnapListPointers(&qsnaps);

  uint64_t mapped_converts = 0u;
  if (expandMappedConversions(&qsnaps, prov, &mapped_converts, err) != FCAP_OK) goto fail;

  // Pass 1 over the snapshot: mark used handles, map phys pages, MSAA liveness, and (in non-deferred mode) plan live anchors.
  p1.prov = prov;
  p1.used = used;
  p1.max_handle = max_h;
  p1.collect_map_phys = 1;
  p1.track_msaa = 1;
  p1.record_anchors = (!defer_items && sess->record_anchors) ? 1 : 0;
  p1.err_st = FCAP_OK;
  p1.err = err;
  opIdTrackerInit(&p1.id_track);
  if (!fcapMsaaTrackerInit(&p1.msaa, max_h, capMsaaLookup, (void *)prov)) {
    setErr(err, FCAP_E_NOMEM, "oom allocating MSAA liveness tracker");
    goto fail;
  }
  if (p1.record_anchors) {
    size_t lw_slots = 0, lw_bytes = 0;
    if (!mulSize((size_t)max_h + 1u, 2u, &lw_slots) ||
        !mulSize(lw_slots, sizeof(PlannedAnchor), &lw_bytes)) {
      setErr(err, FCAP_E_NOMEM, "last_writer size overflow");
      goto fail;
    }
    p1.last_writer = (PlannedAnchor *)calloc(1u, lw_bytes);
    p1.root_uav_writable = (uint8_t *)calloc((size_t)max_h + 1u, 1u);
    if (!p1.last_writer || !p1.root_uav_writable) {
      setErr(err, FCAP_E_NOMEM, "oom allocating anchor tracker");
      goto fail;
    }
  }
  for (uint32_t i = 0; i < qsnaps.count; i++) {
    pass1OnSnap(&p1, &qsnaps.items[i]);
    if (p1.err_st != FCAP_OK) goto fail;
  }
  sess->expected_converts = p1.explicit_converts; // includes any mapped_converts expanded into CONVERT items

  // Snapshot active view rows and samplers; mark handles named by view rows.
  size_t rows_bytes = 0, samp_bytes = 0;
  if (!mulSize((size_t)view_rows, sizeof(ExecRowSnapshot), &rows_bytes) ||
      !mulSize((size_t)sampler_rows, sizeof(ExecSamplerSnapshot), &samp_bytes)) {
    setErr(err, FCAP_E_NOMEM, "row/sampler snapshot size overflow");
    goto fail;
  }
  rows = (ExecRowSnapshot *)calloc(1u, rows_bytes);
  samplers = (ExecSamplerSnapshot *)calloc(1u, samp_bytes);
  if (!rows || !samplers) {
    setErr(err, FCAP_E_NOMEM, "oom allocating row/sampler snapshots");
    goto fail;
  }
  uint32_t nrows = prov->get_rows(prov->ctx, rows, view_rows);
  if (nrows > view_rows) nrows = view_rows;
  uint32_t nsamplers = prov->get_samplers(prov->ctx, samplers, sampler_rows);
  if (nsamplers > sampler_rows) nsamplers = sampler_rows;

  for (uint32_t i = 0; i < nrows; i++) {
    if (!rows[i].generation) continue;
    if (rows[i].read) {
      if (rows[i].read > max_h) {
        setErr(err, FCAP_E_SYNTAX, "view row %u read handle %u > max_handle %u",
               rows[i].row, rows[i].read, max_h);
        goto fail;
      }
      used[rows[i].read] |= CAP_USED_TEX;
    }
    if (rows[i].write) {
      if (rows[i].write > max_h) {
        setErr(err, FCAP_E_SYNTAX, "view row %u write handle %u > max_handle %u",
               rows[i].row, rows[i].write, max_h);
        goto fail;
      }
      used[rows[i].write] |= CAP_USED_TEX;
    }
    fcapMsaaNoteViewRow(&p1.msaa, rows[i].read, rows[i].write);
  }

  // Close texture views -> parent textures (detect cycles / invalid parents fail-closed).
  for (uint32_t pass = 0; pass < 4u; pass++) {
    int changed = 0;
    for (uint32_t h = 1u; h <= max_h; h++) {
      if (!(used[h] & CAP_USED_TEX)) continue;
      ExecTexSnapshot ts;
      if (!prov->get_tex(prov->ctx, h, &ts) || !ts.view) continue;
      if (!ts.parent || ts.parent == h || ts.parent > max_h) {
        setErr(err, FCAP_E_SYNTAX, "texture view %u has invalid parent %u", h, ts.parent);
        goto fail;
      }
      ExecTexSnapshot ps;
      if (!prov->get_tex(prov->ctx, ts.parent, &ps)) {
        setErr(err, FCAP_E_SYNTAX, "texture view %u parent %u is not a live texture", h, ts.parent);
        goto fail;
      }
      if (ps.view) {
        setErr(err, FCAP_E_SYNTAX, "texture view %u parent %u is itself a view (nested/cyclic view)", h, ts.parent);
        goto fail;
      }
      if (!(used[ts.parent] & CAP_USED_TEX)) {
        used[ts.parent] |= CAP_USED_TEX;
        changed = 1;
      }
    }
    if (!changed) break;
  }

  // Record Phase-1 texture metadata snapshots (for used[] handles, sorted by handle) so
  // deferred Finish-time anchor planning never queries post-drain dead handles.
  if (defer_items) {
    uint32_t nused_tex = 0u;
    for (uint32_t h = 1u; h <= max_h; h++) {
      if (used[h] & CAP_USED_TEX) nused_tex++;
    }
    if (nused_tex > 0u) {
      size_t sbytes = 0;
      if (!mulSize(nused_tex, sizeof(ExecTexSnapshot), &sbytes)) {
        setErr(err, FCAP_E_NOMEM, "Phase-1 texture snapshot table size overflow");
        goto fail;
      }
      sess->p1_tex_snaps = (ExecTexSnapshot *)malloc(sbytes);
      if (!sess->p1_tex_snaps) {
        setErr(err, FCAP_E_NOMEM, "oom allocating Phase-1 texture snapshot table");
        goto fail;
      }
      uint32_t widx = 0u;
      for (uint32_t h = 1u; h <= max_h; h++) {
        if (!(used[h] & CAP_USED_TEX)) continue;
        ExecTexSnapshot ts;
        if (!prov->get_tex(prov->ctx, h, &ts)) {
          setErr(err, FCAP_E_IO, "missing live texture handle %u referenced by frame", h);
          goto fail;
        }
        ts.handle = h;
        sess->p1_tex_snaps[widx++] = ts;
      }
      sess->np1_tex_snaps = widx;
    }
  } else if (sess->record_anchors) {
    // Non-deferred mode: finalize planned anchors now over the final qsnaps.
    if (finalizePlannedAnchors(sess, &sess->prov, &p1, max_h, err) != FCAP_OK) goto fail;
  }

  // Guest memory pages: mapped [va_lo, va_hi) + unmapped EXEC_OP_MAP physical pages.
  if (!physMapInit(&pmap, 4096u)) {
    setErr(err, FCAP_E_NOMEM, "oom allocating PhysMap");
    goto fail;
  }
  run_buf = (FcapPageEntry *)malloc((size_t)CAP_PAGE_RUN_MAX * sizeof(FcapPageEntry));
  if (!run_buf) {
    setErr(err, FCAP_E_NOMEM, "oom allocating page run buffer");
    goto fail;
  }

  if (cfg->quiesce_memory && prov->quiesce) {
    prov->quiesce(prov->ctx, 1);
    quiesced = 1;
  }

  uint64_t cur_run_va = 0;
  uint32_t cur_run_n = 0;
  for (uint64_t va = va_lo; va < va_hi; va += MEM_PAGE) {
    uint32_t pg = prov->gpu_page_at(prov->ctx, va);
    if (pg == MEM_NONE) {
      if (cur_run_n > 0u) {
        if (flushPageRun(sess->writer, cur_run_va, run_buf, &cur_run_n, err) != FCAP_OK) goto fail;
      }
      continue;
    }
    const PhysSlot *existing = physMapFind(&pmap, pg);
    uint32_t is_zero = 0;
    uint64_t data_off = 0;
    if (existing) {
      is_zero = existing->is_zero;
      data_off = existing->data_offset;
    } else {
      const uint8_t *bytes = (const uint8_t *)prov->page_bytes(prov->ctx, pg);
      if (!bytes) {
        setErr(err, FCAP_E_IO, "page_bytes returned NULL for mapped phys_id %u at VA 0x%llx",
               pg, (unsigned long long)va);
        goto fail;
      }
      if (pageIsZero(bytes)) {
        is_zero = 1u;
        data_off = 0u;
        sess->stats.zero_pages++;
      } else {
        if (fcapWriterAppendPage(sess->writer, bytes, &data_off, err) != FCAP_OK) goto fail;
        is_zero = 0u;
        sess->stats.pages_bytes += MEM_PAGE;
      }
      if (!physMapPut(&pmap, pg, is_zero, data_off)) {
        setErr(err, FCAP_E_NOMEM, "oom growing PhysMap");
        goto fail;
      }
      sess->stats.unique_pages++;
    }
    sess->stats.mapped_pages++;
    if (defer_items) {
      if (!addP1MappedPage(sess, va)) {
        setErr(err, FCAP_E_NOMEM, "oom tracking Phase-1 mapped VA runs");
        goto fail;
      }
    }

    if (cur_run_n == 0u) cur_run_va = va;
    run_buf[cur_run_n++] = (FcapPageEntry){
      .phys_id = pg,
      .is_zero = is_zero,
      .data_offset = data_off,
    };
    if (cur_run_n == CAP_PAGE_RUN_MAX) {
      if (flushPageRun(sess->writer, cur_run_va, run_buf, &cur_run_n, err) != FCAP_OK) goto fail;
    }
  }
  if (cur_run_n > 0u) {
    if (flushPageRun(sess->writer, cur_run_va, run_buf, &cur_run_n, err) != FCAP_OK) goto fail;
  }

  // Emit any physical pages referenced only by mid-frame EXEC_OP_MAP page lists (va_base = 0).
  cur_run_n = 0u;
  for (size_t i = 0; i < p1.nmap_phys; i++) {
    uint32_t pg = p1.map_phys[i];
    if (physMapFind(&pmap, pg)) continue;
    const uint8_t *bytes = (const uint8_t *)prov->page_bytes(prov->ctx, pg);
    if (!bytes) {
      setErr(err, FCAP_E_IO, "page_bytes returned NULL for EXEC_OP_MAP phys_id %u", pg);
      goto fail;
    }
    uint32_t is_zero = 0u;
    uint64_t data_off = 0u;
    if (pageIsZero(bytes)) {
      is_zero = 1u;
      sess->stats.zero_pages++;
    } else {
      if (fcapWriterAppendPage(sess->writer, bytes, &data_off, err) != FCAP_OK) goto fail;
      sess->stats.pages_bytes += MEM_PAGE;
    }
    if (!physMapPut(&pmap, pg, is_zero, data_off)) {
      setErr(err, FCAP_E_NOMEM, "oom growing PhysMap for EXEC_OP_MAP");
      goto fail;
    }
    sess->stats.unique_pages++;
    sess->stats.map_only_pages++;
    run_buf[cur_run_n++] = (FcapPageEntry){
      .phys_id = pg,
      .is_zero = is_zero,
      .data_offset = data_off,
    };
    if (cur_run_n == CAP_PAGE_RUN_MAX) {
      if (flushPageRun(sess->writer, 0u, run_buf, &cur_run_n, err) != FCAP_OK) goto fail;
    }
  }
  if (cur_run_n > 0u) {
    if (flushPageRun(sess->writer, 0u, run_buf, &cur_run_n, err) != FCAP_OK) goto fail;
  }

  if (quiesced) {
    prov->quiesce(prov->ctx, 0);
    quiesced = 0;
  }

  // Base textures & initial subresource bytes, then views.
  for (uint32_t h = 1u; h <= max_h; h++) {
    if (!(used[h] & CAP_USED_TEX)) continue;
    ExecTexSnapshot ts;
    if (!prov->get_tex(prov->ctx, h, &ts)) {
      setErr(err, FCAP_E_IO, "missing live texture handle %u referenced by frame", h);
      goto fail;
    }
    if (ts.view) continue;

    FcapTextureRec trec = {
      .handle  = h,
      .format  = ts.format,
      .type    = ts.type,
      .width   = ts.width,
      .height  = ts.height,
      .depth   = ts.depth ? ts.depth : 1u,
      .levels  = ts.levels ? ts.levels : 1u,
      .slices  = ts.slices ? ts.slices : 1u,
      .samples = ts.samples ? ts.samples : 1u,
      .usage   = ts.usage,
      .flags   = ts.lazy ? FCAP_TEX_FLAG_LAZY : 0u,
    };
    if (fcapWriteTexture(sess->writer, &trec, err) != FCAP_OK) goto fail;
    sess->stats.textures++;

    if (ts.lazy) continue;
    if (trec.samples > 1u) {
      if (fcapMsaaNeedsInit(&p1.msaa, h)) {
        char rname[64];
        snprintf(rname, sizeof(rname), "tex:%u", h);
        if (emitUnchecked(sess, NULL, "tex", rname, "init",
                          "msaa_initial_contents_unsupported", &ts, err) != FCAP_OK) goto fail;
        used[h] |= CAP_P1_MSAA_UNCHECKED;
      }
      continue;
    }

    uint32_t planes[2];
    uint32_t nplanes = 1u;
    if (trec.format == 260u) {
      planes[0] = 1u; // Depth32Float
      planes[1] = 2u; // Stencil8
      nplanes = 2u;
    } else {
      planes[0] = 0u;
    }

    for (uint32_t pi = 0; pi < nplanes; pi++) {
      uint32_t plane = planes[pi];
      uint32_t block = 0u;
      uint32_t tb = prov->format_bytes(prov->ctx, trec.format, plane, &block);
      if (!tb || !block) {
        char rname[64], sname[64];
        snprintf(rname, sizeof(rname), "tex:%u", h);
        snprintf(sname, sizeof(sname), "plane%u", plane);
        if (emitUnchecked(sess, NULL, "tex", rname, sname,
                          "unsupported_format", &ts, err) != FCAP_OK) goto fail;
        continue;
      }
      for (uint32_t lv = 0; lv < trec.levels; lv++) {
        uint32_t W = mipDim(trec.width, lv);
        uint32_t H = mipDim(trec.height, lv);
        uint32_t D = (trec.type == 7u) ? mipDim(trec.depth, lv) : 1u;
        uint64_t bw = ((uint64_t)W + block - 1u) / block;
        uint64_t bh = ((uint64_t)H + block - 1u) / block;
        uint64_t row_bytes = 0, slice_bytes = 0, total_bytes = 0;
        if (!mulU64(bw, tb, &row_bytes) ||
            !mulU64(row_bytes, bh, &slice_bytes) ||
            !mulU64(slice_bytes, D, &total_bytes) ||
            total_bytes == 0u || total_bytes > (uint64_t)SIZE_MAX) {
          setErr(err, FCAP_E_SYNTAX, "texture %u level %u byte size overflow", h, lv);
          goto fail;
        }
        uint8_t *buf = (uint8_t *)malloc((size_t)total_bytes);
        if (!buf) {
          setErr(err, FCAP_E_NOMEM, "oom reading texture %u level %u (%llu bytes)",
                 h, lv, (unsigned long long)total_bytes);
          goto fail;
        }
        for (uint32_t sl = 0; sl < trec.slices; sl++) {
          uint32_t reg[6] = {0u, 0u, 0u, W, H, D};
          if (!prov->read_tex_plane(prov->ctx, h, lv, sl, plane, reg, buf, (size_t)total_bytes)) {
            char rname[64], sname[64];
            snprintf(rname, sizeof(rname), "tex:%u", h);
            snprintf(sname, sizeof(sname), "l%u:s%u:p%u", lv, sl, plane);
            if (emitUnchecked(sess, NULL, "tex", rname, sname,
                              "read_tex_plane_failed", &ts, err) != FCAP_OK) {
              free(buf);
              goto fail;
            }
            continue;
          }
          uint64_t sub_off = 0;
          FcapHash sub_sha;
          if (fcapWriterAppendTexSub(sess->writer, buf, (size_t)total_bytes,
                                     &sub_off, &sub_sha, err) != FCAP_OK) {
            free(buf);
            goto fail;
          }
          FcapTexSubRec srec = {
            .handle      = h,
            .level       = lv,
            .slice       = sl,
            .plane       = plane,
            .width       = W,
            .height      = H,
            .depth       = D,
            .row_bytes   = row_bytes,
            .data_offset = sub_off,
            .data_bytes  = total_bytes,
            .sha256      = sub_sha,
          };
          if (fcapWriteTexSub(sess->writer, &srec, err) != FCAP_OK) {
            free(buf);
            goto fail;
          }
          sess->stats.tex_subs++;
          sess->stats.textures_bytes += total_bytes;
        }
        free(buf);
      }
    }
  }

  for (uint32_t h = 1u; h <= max_h; h++) {
    if (!(used[h] & CAP_USED_TEX)) continue;
    ExecTexSnapshot ts;
    if (!prov->get_tex(prov->ctx, h, &ts) || !ts.view) continue;
    FcapTexViewRec vrec = {
      .handle = h,
      .parent = ts.parent,
      .format = ts.format,
      .type   = ts.type,
      .level  = ts.base_level,
      .levels = ts.levels ? ts.levels : 1u,
      .slice  = ts.base_slice,
      .slices = ts.slices ? ts.slices : 1u,
    };
    if (fcapWriteTexView(sess->writer, &vrec, err) != FCAP_OK) goto fail;
    sess->stats.tex_views++;
  }

  // Twin placement records: every live twin of the coherence registry at frame start.
  if (cfg->twins) {
    XnCohTwinInfo *tw = NULL;
    uint32_t ntw = cfg->twins(cfg->twins_ctx, &tw);
    for (uint32_t i = 0; i < ntw; i++) {
      FcapTwinRec r;
      if (!captureTwinRec(prov, &tw[i], used, max_h, &r)) continue;
      if (fcapWriteTwin(sess->writer, &r, err) != FCAP_OK) {
        free(tw);
        goto fail;
      }
      sess->stats.twins++;
    }
    free(tw);
  }

  // Retained pipelines (metallib + optional RDNA2 blobs).
  for (uint32_t h = 1u; h <= max_h; h++) {
    if (!(used[h] & CAP_USED_PIPE)) continue;

    ExecPipelineSnapshot psnap;
    memset(&psnap, 0, sizeof(psnap));
    if (!prov->get_pipe(prov->ctx, h, &psnap)) {
      setErr(err, FCAP_E_IO,
             "missing retained pipeline handle %u (enable execCaptureRetain before frame)", h);
      goto fail;
    }

    FcapPipelineRec prec;
    memset(&prec, 0, sizeof(prec));
    prec.handle       = h;
    prec.key32        = psnap.key32;
    memcpy(prec.key, psnap.desc.key, sizeof(prec.key));
    prec.simd         = psnap.desc.simd;
    memcpy(prec.group, psnap.desc.group, sizeof(prec.group));
    memcpy(prec.guest_group, psnap.desc.guest_group, sizeof(prec.guest_group));
    prec.mesh         = psnap.desc.mesh;
    prec.targets      = psnap.desc.targets;
    memcpy(prec.format, psnap.desc.format, sizeof(prec.format));
    prec.depth_format = psnap.desc.depth_format;
    prec.samples      = psnap.desc.samples;
    memcpy(prec.blend, psnap.desc.blend, sizeof(prec.blend));
    memcpy(prec.depth, psnap.desc.depth, sizeof(prec.depth));
    memcpy(prec.stencil_front, psnap.desc.stencil_front, sizeof(prec.stencil_front));
    memcpy(prec.stencil_back, psnap.desc.stencil_back, sizeof(prec.stencil_back));
    memcpy(prec.write_mask, psnap.desc.write_mask, sizeof(prec.write_mask));
    prec.strip_cut    = psnap.desc.strip_cut;

    const void *libs[3] = {psnap.desc.geometry_lib, psnap.desc.pixel_lib, psnap.desc.compute_lib};
    size_t lbytes[3] = {psnap.desc.geometry_bytes, psnap.desc.pixel_bytes, psnap.desc.compute_bytes};
    int has_any_lib = 0;
    for (uint32_t stg = 0; stg < 3u; stg++) {
      if (lbytes[stg] > 0u && !libs[stg]) {
        prov->free_pipe(prov->ctx, &psnap);
        setErr(err, FCAP_E_NOMEM,
               "pipeline handle %u stage %u snapshot copy failed (bytes=%zu, lib=NULL)",
               h, stg, lbytes[stg]);
        goto fail;
      }
      if (libs[stg] && lbytes[stg] > 0u) {
        uint64_t boff = 0;
        FcapHash bsha;
        if (fcapWriterAppendBlob(sess->writer, libs[stg], lbytes[stg], &boff, &bsha, err) != FCAP_OK) {
          prov->free_pipe(prov->ctx, &psnap);
          goto fail;
        }
        prec.stage[stg].lib_offset = boff;
        prec.stage[stg].lib_bytes  = lbytes[stg];
        prec.stage[stg].lib_sha256 = bsha;
        sess->stats.blobs_bytes += lbytes[stg];
        has_any_lib = 1;
      }
      if (prov->rdna_blob) {
        const void *rdata = NULL;
        size_t rlen = 0;
        char sname[96];
        memset(sname, 0, sizeof(sname));
        if (prov->rdna_blob(prov->ctx, h, stg, &rdata, &rlen, sname) && rdata && rlen > 0u) {
          uint64_t roff = 0;
          FcapHash rsha;
          if (fcapWriterAppendBlob(sess->writer, rdata, rlen, &roff, &rsha, err) != FCAP_OK) {
            prov->free_pipe(prov->ctx, &psnap);
            goto fail;
          }
          prec.stage[stg].rdna_offset = roff;
          prec.stage[stg].rdna_bytes  = rlen;
          prec.stage[stg].rdna_sha256 = rsha;
          snprintf(prec.stage[stg].name, sizeof(prec.stage[stg].name), "%s", sname);
          sess->stats.blobs_bytes += rlen;
        }
      }
    }
    prov->free_pipe(prov->ctx, &psnap);
    if (!has_any_lib) {
      setErr(err, FCAP_E_IO, "pipeline handle %u has zero retained stage metallibs", h);
      goto fail;
    }
    if (fcapWritePipeline(sess->writer, &prec, err) != FCAP_OK) goto fail;
    sess->stats.pipelines++;
  }

  for (uint32_t i = 0; i < nrows; i++) {
    if (!rows[i].generation) continue;
    FcapViewRowRec vr = {
      .row          = rows[i].row,
      .generation   = rows[i].generation,
      .read_handle  = rows[i].read,
      .write_handle = rows[i].write,
      .word1        = rows[i].word1,
      .word3        = rows[i].word3,
    };
    if (fcapWriteViewRow(sess->writer, &vr, err) != FCAP_OK) goto fail;
    sess->stats.view_rows++;
  }
  for (uint32_t i = 0; i < nsamplers; i++) {
    FcapSamplerRowRec sr;
    sr.row = samplers[i].row;
    memcpy(sr.w, samplers[i].w, sizeof(sr.w));
    if (fcapWriteSamplerRow(sess->writer, &sr, err) != FCAP_OK) goto fail;
    sess->stats.sampler_rows++;
  }

  // Pass 2: emit queued items now in direct mode, or keep qsnaps/fmap/used until execCaptureFinish() splices the conversions tapped from
  // map_run.
  if (!defer_items) {
    Pass2Ctx p2;
    memset(&p2, 0, sizeof(p2));
    p2.writer = sess->writer;
    p2.fences = &fmap;
    p2.err_st = FCAP_OK;
    p2.err = err;
    opIdTrackerInit(&p2.id_track);
    for (uint32_t i = 0; i < qsnaps.count; i++) {
      pass2OnSnap(&p2, &qsnaps.items[i]);
      if (p2.err_st != FCAP_OK) goto fail;
    }
    sess->stats.items = p2.items_written;
    queuedSnapListFree(&qsnaps);
    fenceMapFree(&fmap);
    free(used);
  } else {
    sess->qsnaps = qsnaps;
    sess->fmap = fmap;
    sess->used = used;
    sess->max_h = max_h;
    memset(&qsnaps, 0, sizeof(qsnaps));
    memset(&fmap, 0, sizeof(fmap));
    used = NULL;
  }

  physMapFree(&pmap);
  free(run_buf);
  free(rows);
  free(samplers);
  free(p1.map_phys);
  free(p1.last_writer);
  free(p1.root_uav_writable);
  free(p1.presents);
  fcapMsaaTrackerFree(&p1.msaa);
  return sess;

fail:
  if (quiesced && prov->quiesce) prov->quiesce(prov->ctx, 0);
  queuedSnapListFree(&qsnaps);
  fenceMapFree(&fmap);
  physMapFree(&pmap);
  free(run_buf);
  free(rows);
  free(samplers);
  free(p1.map_phys);
  free(p1.last_writer);
  free(p1.root_uav_writable);
  free(p1.presents);
  fcapMsaaTrackerFree(&p1.msaa);
  free(used);
  execCaptureAbort(sess);
  return NULL;
}

ExecCaptureSession *execCaptureBegin(const ExecCaptureProvider *prov,
                                     const ExecCaptureConfig *cfg,
                                     FcapErr *err) {
  return captureBeginImpl(prov, cfg, 0, err);
}

FcapStatus execCaptureAddAnchor(ExecCaptureSession *sess, const FcapAnchorRec *anc, FcapErr *err) {
  if (!sess || !sess->writer || !anc) {
    return setErr(err, FCAP_E_BAD_ARG, "execCaptureAddAnchor: null argument");
  }
  FcapStatus st = fcapWriteAnchor(sess->writer, anc, err);
  if (st == FCAP_OK) sess->stats.anchors++;
  return st;
}

static FcapStatus readAndWriteAnchor(ExecCaptureSession *sess, const PlannedAnchor *pa, FcapErr *err) {
  const ExecCaptureProvider *prov = &sess->prov;
  ExecTexSnapshot snap;
  if (!prov->get_tex(prov->ctx, pa->tex_handle, &snap)) {
    if (pa->kind == FCAP_ANCHOR_ATTACHMENT) {
      // Transient render targets released before frame drain finishes cannot be read back; record an UNCHECKED marker instead.
      char rname[64], sname[64];
      snprintf(rname, sizeof(rname), "tex:%u", pa->tex_handle);
      snprintf(sname, sizeof(sname), "slot%d", pa->slot);
      const char *kind_str = (pa->slot == 8 || pa->slot == 9) ? "depth" : "color";
      return emitUnchecked(sess, &pa->op_id, kind_str, rname, sname,
                           "attachment_released_before_drain", NULL, err);
    }
    return setErr(err, FCAP_E_IO, "anchor '%s' texture handle %u disappeared",
                  pa->name, pa->tex_handle);
  }
  ExecHandle read_h = pa->tex_handle;
  uint32_t level = pa->level;
  uint32_t slice = pa->slice;
  uint32_t fmt = snap.format;
  uint32_t base_w = snap.width;
  uint32_t base_h = snap.height;
  uint32_t samples = snap.samples;
  uint32_t max_slices = snap.slices ? snap.slices : 1u;
  if (snap.view && snap.parent) {
    ExecTexSnapshot psnap;
    if (prov->get_tex(prov->ctx, snap.parent, &psnap)) {
      read_h = snap.parent;
      level = snap.base_level + pa->level;
      slice = snap.base_slice + pa->slice;
      fmt = psnap.format;
      base_w = psnap.width;
      base_h = psnap.height;
      samples = psnap.samples;
      max_slices = psnap.slices ? psnap.slices : 1u;
    }
  }
  if (samples > 1u) {
    return setErr(err, FCAP_E_UNSUPPORTED, "anchor '%s' tex %u is MSAA (samples=%u)",
                  pa->name, pa->tex_handle, samples);
  }
  uint32_t plane = (pa->slot == 9)
                 ? ((fmt == 260u) ? 2u : 0u)
                 : ((fmt == 260u) ? 1u : 0u);
  uint32_t block = 0u;
  uint32_t tb = prov->format_bytes(prov->ctx, fmt, plane, &block);
  if (!tb || !block) {
    return setErr(err, FCAP_E_UNSUPPORTED, "anchor '%s' tex %u unsupported format %u",
                  pa->name, pa->tex_handle, fmt);
  }
  uint32_t W = mipDim(base_w, level);
  uint32_t H = mipDim(base_h, level);
  uint32_t rx = 0u, ry = 0u, rw = W, rh = H;
  if (pa->kind == FCAP_ANCHOR_PRESENT && pa->has_src_rect) {
    if (pa->src_rect[0] < 0 || pa->src_rect[1] < 0 ||
        pa->src_rect[2] <= pa->src_rect[0] || pa->src_rect[3] <= pa->src_rect[1] ||
        (uint32_t)pa->src_rect[2] > W || (uint32_t)pa->src_rect[3] > H) {
      return setErr(err, FCAP_E_SYNTAX,
                    "anchor '%s' invalid present src rect [%d,%d,%d,%d] for %ux%u",
                    pa->name, pa->src_rect[0], pa->src_rect[1],
                    pa->src_rect[2], pa->src_rect[3], W, H);
    }
    if (!(pa->src_rect[0] == 0 && pa->src_rect[1] == 0 &&
          (uint32_t)pa->src_rect[2] == W && (uint32_t)pa->src_rect[3] == H)) {
      if (block != 1u) {
        return setErr(err, FCAP_E_UNSUPPORTED,
                      "anchor '%s' cropped present on block-compressed format %u",
                      pa->name, fmt);
      }
      rx = (uint32_t)pa->src_rect[0];
      ry = (uint32_t)pa->src_rect[1];
      rw = (uint32_t)(pa->src_rect[2] - pa->src_rect[0]);
      rh = (uint32_t)(pa->src_rect[3] - pa->src_rect[1]);
    }
  }
  uint32_t layers = pa->layers ? pa->layers : 1u;
  if (slice >= max_slices || layers > max_slices - slice) {
    return setErr(err, FCAP_E_SYNTAX, "anchor '%s' slice range [%u,+%u) exceeds slices %u",
                  pa->name, slice, layers, max_slices);
  }
  uint64_t bw = ((uint64_t)rw + block - 1u) / block;
  uint64_t bh = ((uint64_t)rh + block - 1u) / block;
  uint64_t row_bytes = 0, slice_bytes = 0, total_bytes = 0;
  if (!mulU64(bw, tb, &row_bytes) ||
      !mulU64(row_bytes, bh, &slice_bytes) ||
      !mulU64(slice_bytes, layers, &total_bytes) ||
      total_bytes == 0u || total_bytes > (uint64_t)SIZE_MAX) {
    return setErr(err, FCAP_E_SYNTAX, "anchor '%s' byte size overflow", pa->name);
  }
  uint8_t *buf = (uint8_t *)malloc((size_t)total_bytes);
  if (!buf) {
    return setErr(err, FCAP_E_NOMEM, "oom reading anchor '%s' (%llu bytes)",
                  pa->name, (unsigned long long)total_bytes);
  }
  for (uint32_t l = 0; l < layers; l++) {
    uint32_t reg[6] = {rx, ry, 0u, rw, rh, 1u};
    if (!prov->read_tex_plane(prov->ctx, read_h, level, slice + l, plane, reg,
                              buf + (size_t)l * (size_t)slice_bytes, (size_t)slice_bytes)) {
      free(buf);
      return setErr(err, FCAP_E_IO, "read_tex_plane failed for anchor '%s' tex %u (l=%u s=%u)",
                    pa->name, read_h, level, slice + l);
    }
  }
  FcapAnchorRec rec;
  memset(&rec, 0, sizeof(rec));
  rec.kind        = pa->kind;
  rec.op_id       = pa->op_id;
  rec.slot        = pa->slot;
  rec.resource_id = pa->tex_handle;
  rec.width       = rw;
  rec.height      = rh;
  rec.format      = fmt;
  rec.bytes       = total_bytes;
  fcapHashBytes(buf, (size_t)total_bytes, &rec.sha256);
  snprintf(rec.name, sizeof(rec.name), "%s", pa->name);
  free(buf);

  FcapStatus st = fcapWriteAnchor(sess->writer, &rec, err);
  if (st == FCAP_OK) sess->stats.anchors++;
  return st;
}

// Live exec/mem provider adapter and the tap on map_run's .mapped conversions (execCaptureLiveBegin).

_Static_assert((int)EXEC_CAP_Q_SUBMIT == (int)EXEC_Q_SUBMIT, "ExecQueuedKind SUBMIT parity");
_Static_assert((int)EXEC_CAP_Q_SIGNAL == (int)EXEC_Q_SIGNAL, "ExecQueuedKind SIGNAL parity");
_Static_assert((int)EXEC_CAP_Q_WAIT == (int)EXEC_Q_WAIT, "ExecQueuedKind WAIT parity");
_Static_assert((int)EXEC_CAP_Q_WAIT_LABEL == (int)EXEC_Q_WAIT_LABEL, "ExecQueuedKind WAIT_LABEL parity");
_Static_assert((int)EXEC_CAP_Q_PRESENT == (int)EXEC_Q_PRESENT, "ExecQueuedKind PRESENT parity");
_Static_assert((int)EXEC_CAP_Q_PRESENT2 == (int)EXEC_Q_PRESENT2, "ExecQueuedKind PRESENT2 parity");
_Static_assert((int)EXEC_CAP_Q_CONVERT == (int)EXEC_Q_CONVERT, "ExecQueuedKind CONVERT parity");

typedef struct {
  GpuConvertJob job;
  ExecTexSnapshot snap; // lock-free pre-t_jobs snapshot from execCaptureTex inside tap
} TappedJob;

typedef struct {
  uint32_t queue;
  uint64_t submission;
  uint32_t op_from;
  uint32_t op_to;
  TappedJob *jobs;
  uint32_t njobs;
  uint32_t cap_jobs;
} TappedMapRun;

typedef struct {
  Exec *exec;
  Mem *mem;
  int tap_armed;
  int tap_mu_init;
  pthread_mutex_t tap_mu;
  TappedMapRun *runs;
  uint32_t nruns;
  uint32_t cap_runs;
  uint64_t dropped_dead_converts;
  int tap_oom;
} LiveCaptureCtx;

static void liveCaptureDisarmTap(LiveCaptureCtx *c) {
  if (!c || !c->tap_armed) return;
  execSetMapConvertTap(c->exec, NULL, NULL);
  c->tap_armed = 0;
}

static void liveCaptureCtxFree(void *vctx) {
  LiveCaptureCtx *c = (LiveCaptureCtx *)vctx;
  if (!c) return;
  liveCaptureDisarmTap(c);
  for (uint32_t i = 0; i < c->nruns; i++) free(c->runs[i].jobs);
  free(c->runs);
  if (c->tap_mu_init) {
    pthread_mutex_destroy(&c->tap_mu);
    c->tap_mu_init = 0;
  }
  free(c);
}

// Called on exec's worker thread right before e->dev.jobs in map_run(). By the contract in exec_dev.h it copies the borrowed `jobs`
// buffer and only calls the lock-free execCaptureTex(): anything that waits for the worker would deadlock.
static void liveMapConvertTap(void *vctx, uint32_t queue, uint64_t submission,
                              uint32_t op_from, uint32_t op_to,
                              const ExecConvert *jobs, uint32_t count) {
  LiveCaptureCtx *c = (LiveCaptureCtx *)vctx;
  if (!c || !jobs || count == 0u) return;
  pthread_mutex_lock(&c->tap_mu);
  if (c->tap_oom) {
    pthread_mutex_unlock(&c->tap_mu);
    return;
  }
  TappedMapRun *run = NULL;
  if (c->nruns > 0u) {
    TappedMapRun *last = &c->runs[c->nruns - 1u];
    if (last->queue == queue && last->submission == submission &&
        last->op_from == op_from && last->op_to == op_to) {
      run = last;
    }
  }
  // Always record the (queue, submission, op_from, op_to) run even if all jobs target dead handles, so spliceTappedRuns() still validates
  // that this map_run belonged to a Phase-1 SUBMIT.
  if (!run) {
    if (c->nruns == c->cap_runs) {
      uint32_t ncap = c->cap_runs ? c->cap_runs * 2u : 16u;
      size_t bytes = 0;
      if (ncap <= c->cap_runs || !mulSize(ncap, sizeof(TappedMapRun), &bytes)) {
        c->tap_oom = 1;
        pthread_mutex_unlock(&c->tap_mu);
        return;
      }
      TappedMapRun *nr = (TappedMapRun *)realloc(c->runs, bytes);
      if (!nr) {
        c->tap_oom = 1;
        pthread_mutex_unlock(&c->tap_mu);
        return;
      }
      c->runs = nr;
      c->cap_runs = ncap;
    }
    run = &c->runs[c->nruns++];
    memset(run, 0, sizeof(*run));
    run->queue = queue;
    run->submission = submission;
    run->op_from = op_from;
    run->op_to = op_to;
  }
  for (uint32_t i = 0; i < count; i++) {
    ExecTexSnapshot ts;
    memset(&ts, 0, sizeof(ts));
    // Match exec_metal.m t_jobs(): handles die only on this thread, so !execCaptureTex()
    // means t_jobs() will drop this dead-handle job as a no-op while e->n.converts still counts it.
    if (!execCaptureTex(jobs[i].texture, &ts)) {
      c->dropped_dead_converts++;
      continue;
    }
    if (run->njobs == run->cap_jobs) {
      uint32_t ncap = run->cap_jobs ? run->cap_jobs * 2u : 32u;
      size_t bytes = 0;
      if (ncap <= run->cap_jobs || !mulSize(ncap, sizeof(TappedJob), &bytes)) {
        c->tap_oom = 1;
        break;
      }
      TappedJob *nj = (TappedJob *)realloc(run->jobs, bytes);
      if (!nj) { c->tap_oom = 1; break; }
      run->jobs = nj;
      run->cap_jobs = ncap;
    }
    run->jobs[run->njobs].job = jobs[i];
    run->jobs[run->njobs].snap = ts;
    run->njobs++;
  }
  pthread_mutex_unlock(&c->tap_mu);
}

static uint32_t convertNormPlane(uint32_t format, uint32_t param5) {
  uint32_t pl = (param5 >> 1) & 3u;
  if (format == 260u) return pl ? pl : 1u;
  return 0u;
}

static int u32ListHas(const uint32_t *arr, uint32_t n, uint32_t val) {
  for (uint32_t i = 0; i < n; i++) if (arr[i] == val) return 1;
  return 0;
}

static int u32ListPush(uint32_t **arr, uint32_t *n, uint32_t *cap, uint32_t val) {
  if (*n == *cap) {
    uint32_t ncap = *cap ? *cap * 2u : 32u;
    size_t bytes = 0;
    if (ncap <= *cap || !mulSize(ncap, sizeof(uint32_t), &bytes)) return 0;
    uint32_t *na = (uint32_t *)realloc(*arr, bytes);
    if (!na) return 0;
    *arr = na;
    *cap = ncap;
  }
  (*arr)[(*n)++] = val;
  return 1;
}

static FcapStatus spliceTappedRuns(QueuedSnapList *sl, const LiveCaptureCtx *lctx,
                                   uint64_t *out_emitted_converts, FcapErr *err) {
  *out_emitted_converts = 0u;
  if (!lctx || lctx->nruns == 0u) return FCAP_OK;

  uint8_t *matched = (uint8_t *)calloc(lctx->nruns, 1u);
  if (!matched) return setErr(err, FCAP_E_NOMEM, "oom allocating tapped run match table");

  QueuedSnapList out = {0};
  out.err = err;
  out.err_st = FCAP_OK;

  for (uint32_t idx = 0; idx < sl->count; idx++) {
    QueuedSnap *src = &sl->items[idx];
    if (src->q.kind != EXEC_CAP_Q_SUBMIT || !src->q.stream || src->q.number == 0u) {
      if (!queuedSnapListGrow(&out)) { free(matched); queuedSnapListFree(&out); return out.err_st; }
      out.items[out.count++] = *src;
      memset(src, 0, sizeof(*src));
      continue;
    }

    const ExecStream *s = src->q.stream;
    uint32_t seg_start = 0u;
    int split_any = 0;
    uint32_t prev_op_to = 0u;

    for (uint32_t ri = 0; ri < lctx->nruns; ri++) {
      const TappedMapRun *run = &lctx->runs[ri];
      if (run->queue != src->q.queue || run->submission != src->q.number) continue;
      if (run->op_from >= run->op_to || run->op_to > s->nops || run->op_from < prev_op_to) {
        free(matched);
        queuedSnapListFree(&out);
        return setErr(err, FCAP_E_SYNTAX,
                      "tapped map_run batch (q=%u sub=%llu ops=[%u,%u)) out of order or exceeds nops=%u (prev_to=%u)",
                      run->queue, (unsigned long long)run->submission,
                      run->op_from, run->op_to, s->nops, prev_op_to);
      }
      for (uint32_t op_i = run->op_from; op_i < run->op_to; op_i++) {
        if (s->ops[op_i].op != EXEC_OP_MAP) {
          free(matched);
          queuedSnapListFree(&out);
          return setErr(err, FCAP_E_SYNTAX,
                        "tapped map_run batch (q=%u sub=%llu ops=[%u,%u)) references non-MAP op %u (kind=%u)",
                        run->queue, (unsigned long long)run->submission,
                        run->op_from, run->op_to, op_i, (unsigned)s->ops[op_i].op);
        }
      }
      matched[ri] = 1u;
      prev_op_to = run->op_to;

      // All-dead batch: run identity was validated against qsnaps above; skip splitting/empty CONVERT.
      if (run->njobs == 0u) continue;

      // SUBMIT segment [seg_start, run->op_to).
      if (!queuedSnapListGrow(&out)) { free(matched); queuedSnapListFree(&out); return out.err_st; }
      QueuedSnap *seg = &out.items[out.count];
      memset(seg, 0, sizeof(*seg));
      seg->q = src->q;
      seg->q.stream = NULL;
      seg->is_split_cont = split_any;
      if (!copyStreamSliceIntoSnap(seg, s, seg_start, run->op_to - seg_start, &out.err_st, err)) {
        queuedSnapFree(seg); free(matched); queuedSnapListFree(&out); return out.err_st;
      }
      out.count++;
      split_any = 1;
      seg_start = run->op_to;

      // The FCAP_ITEM_CONVERT goes on the originating queue right after the EXEC_OP_MAP run.
      size_t jbytes = 0;
      if (!mulSize(run->njobs, sizeof(GpuConvertJob), &jbytes)) {
        free(matched); queuedSnapListFree(&out);
        return setErr(err, FCAP_E_NOMEM, "tapped CONVERT jobs byte size overflow");
      }
      GpuConvertJob *mjobs = (GpuConvertJob *)malloc(jbytes);
      if (!mjobs) {
        free(matched); queuedSnapListFree(&out);
        return setErr(err, FCAP_E_NOMEM, "oom copying tapped CONVERT jobs");
      }
      for (uint32_t j = 0; j < run->njobs; j++) mjobs[j] = run->jobs[j].job;

      if (!queuedSnapListGrow(&out)) { free(mjobs); free(matched); queuedSnapListFree(&out); return out.err_st; }
      QueuedSnap *cv = &out.items[out.count];
      memset(cv, 0, sizeof(*cv));
      cv->is_tapped_convert = 1;
      cv->q.kind = EXEC_CAP_Q_CONVERT;
      cv->q.queue = src->q.queue;
      cv->q.arrival = src->q.arrival;
      cv->q.njobs = run->njobs;
      cv->jobs = mjobs;
      cv->q.jobs = mjobs;
      out.count++;
      *out_emitted_converts += run->njobs;
    }

    if (!split_any) {
      if (!queuedSnapListGrow(&out)) { free(matched); queuedSnapListFree(&out); return out.err_st; }
      out.items[out.count++] = *src;
      memset(src, 0, sizeof(*src));
    } else if (seg_start < s->nops) {
      if (!queuedSnapListGrow(&out)) { free(matched); queuedSnapListFree(&out); return out.err_st; }
      QueuedSnap *tail = &out.items[out.count];
      memset(tail, 0, sizeof(*tail));
      tail->q = src->q;
      tail->q.stream = NULL;
      tail->is_split_cont = 1;
      if (!copyStreamSliceIntoSnap(tail, s, seg_start, s->nops - seg_start, &out.err_st, err)) {
        queuedSnapFree(tail); free(matched); queuedSnapListFree(&out); return out.err_st;
      }
      out.count++;
    }
  }

  for (uint32_t ri = 0; ri < lctx->nruns; ri++) {
    if (!matched[ri]) {
      const TappedMapRun *run = &lctx->runs[ri];
      free(matched);
      queuedSnapListFree(&out);
      return setErr(err, FCAP_E_UNSUPPORTED,
                    "live map_run (.mapped) conversion batch (q=%u sub=%llu ops=[%u,%u) jobs=%u) "
                    "does not match any Phase-1 queued SUBMIT",
                    run->queue, (unsigned long long)run->submission,
                    run->op_from, run->op_to, run->njobs);
    }
  }

  free(matched);
  queuedSnapListFree(sl);
  *sl = out;
  fixupSnapListPointers(sl);
  return FCAP_OK;
}

static FcapStatus verifyConvertCount(const ExecCaptureSession *sess, FcapErr *err) {
  if (!sess->prov.get_converts) return FCAP_OK;
  uint64_t end_converts = sess->prov.get_converts(sess->prov.ctx);
  if (end_converts < sess->start_converts) {
    return setErr(err, FCAP_E_SYNTAX,
                  "conversion counter regressed during capture (end=%llu < start=%llu)",
                  (unsigned long long)end_converts, (unsigned long long)sess->start_converts);
  }
  uint64_t ran = end_converts - sess->start_converts;
  if (ran > sess->expected_converts) {
    return setErr(err, FCAP_E_UNSUPPORTED,
                  "live frame executed %llu uncaptured conversion job(s) "
                  "(ran=%llu expected=%llu)",
                  (unsigned long long)(ran - sess->expected_converts),
                  (unsigned long long)ran, (unsigned long long)sess->expected_converts);
  }
  if (ran < sess->expected_converts) {
    return setErr(err, FCAP_E_UNSUPPORTED,
                  "live frame executed %llu fewer conversion job(s) than captured "
                  "(ran=%llu expected=%llu)",
                  (unsigned long long)(sess->expected_converts - ran),
                  (unsigned long long)ran, (unsigned long long)sess->expected_converts);
  }
  return FCAP_OK;
}

// Verify every tapped CONVERT job's guest VA range [va, va+bytes) is covered by an actual
// Phase-1 captured page (p1_mapped_runs, excluding MEM_NONE holes) or a prior non-MEM_NONE
// EXEC_OP_MAP in qsnaps (honoring any prior MEM_NONE unmap).
static FcapStatus verifyTappedConvertVaCoverage(const ExecCaptureSession *sess, FcapErr *err) {
  for (uint32_t qi = 0; qi < sess->qsnaps.count; qi++) {
    const QueuedSnap *sn = &sess->qsnaps.items[qi];
    if (sn->q.kind != EXEC_CAP_Q_CONVERT || !sn->is_tapped_convert) continue;
    for (uint32_t ji = 0; ji < sn->q.njobs; ji++) {
      const GpuConvertJob *cj = &sn->q.jobs[ji];
      if (cj->bytes == 0u) continue;
      if (cj->va > UINT64_MAX - cj->bytes) {
        return setErr(err, FCAP_E_SYNTAX,
                      "tapped map_run CONVERT job[%u] VA+bytes overflow (va=0x%llx bytes=%llu)",
                      ji, (unsigned long long)cj->va, (unsigned long long)cj->bytes);
      }
      uint64_t j_lo = cj->va;
      uint64_t j_hi = cj->va + cj->bytes;
      if (j_lo < MEM_LO || j_hi > MEM_HI) {
        return setErr(err, FCAP_E_UNSUPPORTED,
                      "tapped map_run CONVERT job[%u] range [0x%llx, 0x%llx) outside [MEM_LO, MEM_HI)",
                      ji, (unsigned long long)j_lo, (unsigned long long)j_hi);
      }
      uint64_t first_pg = j_lo & ~(uint64_t)(MEM_PAGE - 1u);
      for (uint64_t pg_va = first_pg; pg_va < j_hi; pg_va += MEM_PAGE) {
        int found_map = 0;
        int covered = 0;
        for (uint32_t pk = qi; pk-- > 0u && !found_map; ) {
          const QueuedSnap *prev = &sess->qsnaps.items[pk];
          if (prev->q.kind != EXEC_CAP_Q_SUBMIT || !prev->q.stream || prev->q.stream->nmaps == 0u) continue;
          const ExecStream *s = prev->q.stream;
          for (uint32_t oi = s->nops; oi-- > 0u; ) {
            if (s->ops[oi].op != EXEC_OP_MAP) continue;
            uint32_t mi = s->ops[oi].at;
            if (mi >= s->nmaps) continue;
            const ExecMap *em = &s->maps[mi];
            if (em->pages == 0u || (em->va & (MEM_PAGE - 1u)) != 0u || pg_va < em->va) continue;
            uint64_t rel = (pg_va - em->va) / MEM_PAGE;
            if (rel >= (uint64_t)em->pages) continue;
            if (em->first_page <= s->npage_list && rel < (uint64_t)(s->npage_list - em->first_page)) {
              found_map = 1;
              covered = (s->page_list[em->first_page + (uint32_t)rel] != MEM_NONE);
              break;
            }
          }
        }
        if (!found_map) {
          covered = p1MappedHasPage(sess, pg_va);
        }
        if (!covered) {
          return setErr(err, FCAP_E_UNSUPPORTED,
                        "tapped map_run CONVERT range [0x%llx, 0x%llx) page 0x%llx is unmapped or "
                        "uncaptured (found_map=%d, Phase-1 scan [0x%llx, 0x%llx))",
                        (unsigned long long)j_lo, (unsigned long long)j_hi,
                        (unsigned long long)pg_va, found_map,
                        (unsigned long long)sess->va_lo, (unsigned long long)sess->va_hi);
        }
      }
    }
  }
  return FCAP_OK;
}

// Frozen texture metadata provider for Phase-2 deferred anchor planning: reads frozen Phase-1 p1_tex_snaps + pre-t_jobs tap snapshots so
// released handles stay visible; for lazy textures it checks live post-drain lazy state so textures materialized during the frame keep
// their PASS attachment anchors and unmaterialized ones are skipped.
typedef struct {
  const ExecTexSnapshot *p1;
  uint32_t np1;
  const LiveCaptureCtx *lctx;
  const ExecCaptureProvider *base_prov;
} FrozenTexCtx;

static int frozenGetTex(void *vctx, ExecHandle h, ExecTexSnapshot *out) {
  const FrozenTexCtx *fc = (const FrozenTexCtx *)vctx;
  if (!fc || !h || !out) return 0;
  uint32_t lo = 0u, hi = fc->np1;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2u;
    uint32_t mh = fc->p1[mid].handle;
    if (mh == h) {
      *out = fc->p1[mid];
      if (out->lazy != 0u && fc->base_prov && fc->base_prov->get_tex) {
        ExecTexSnapshot live_ts;
        // Clear lazy if materialized during Phase 2 or released after use; keep it only when the handle is still alive and unmaterialized
        // post-drain.
        if (!fc->base_prov->get_tex(fc->base_prov->ctx, h, &live_ts) || live_ts.lazy == 0u) {
          out->lazy = 0u;
        }
      }
      return 1;
    }
    if (mh < h) lo = mid + 1u;
    else hi = mid;
  }
  if (fc->lctx) {
    for (uint32_t ri = 0; ri < fc->lctx->nruns; ri++) {
      const TappedMapRun *run = &fc->lctx->runs[ri];
      for (uint32_t ji = 0; ji < run->njobs; ji++) {
        if (run->jobs[ji].job.texture == h) {
          *out = run->jobs[ji].snap;
          return 1;
        }
      }
    }
  }
  return 0;
}

static uint32_t frozenFormatBytes(void *vctx, uint32_t fmt, uint32_t plane, uint32_t *block) {
  const FrozenTexCtx *fc = (const FrozenTexCtx *)vctx;
  return fc->base_prov->format_bytes(fc->base_prov->ctx, fmt, plane, block);
}

static FcapStatus planAnchorsFromSnaps(ExecCaptureSession *sess, const LiveCaptureCtx *lctx, FcapErr *err) {
  if (!sess->record_anchors) return FCAP_OK;
  uint32_t max_h = sess->max_h;
  if (lctx) {
    for (uint32_t ri = 0; ri < lctx->nruns; ri++) {
      const TappedMapRun *run = &lctx->runs[ri];
      for (uint32_t ji = 0; ji < run->njobs; ji++) {
        if (run->jobs[ji].job.texture > max_h) max_h = run->jobs[ji].job.texture;
      }
    }
  }

  FrozenTexCtx fctx = {
    .p1 = sess->p1_tex_snaps,
    .np1 = sess->np1_tex_snaps,
    .lctx = lctx,
    .base_prov = &sess->prov,
  };
  ExecCaptureProvider snap_prov = sess->prov;
  snap_prov.ctx = &fctx;
  snap_prov.get_tex = frozenGetTex;
  snap_prov.format_bytes = frozenFormatBytes;

  Pass1Ctx ap;
  memset(&ap, 0, sizeof(ap));
  ap.prov = &snap_prov;
  ap.used = NULL;
  ap.max_handle = max_h;
  ap.collect_map_phys = 0;
  ap.track_msaa = 0;
  ap.record_anchors = 1;
  ap.err_st = FCAP_OK;
  ap.err = err;
  opIdTrackerInit(&ap.id_track);

  size_t lw_slots = 0, lw_bytes = 0;
  if (!mulSize((size_t)max_h + 1u, 2u, &lw_slots) ||
      !mulSize(lw_slots, sizeof(PlannedAnchor), &lw_bytes)) {
    return setErr(err, FCAP_E_NOMEM, "last_writer size overflow");
  }
  ap.last_writer = (PlannedAnchor *)calloc(1u, lw_bytes);
  ap.root_uav_writable = (uint8_t *)calloc((size_t)max_h + 1u, 1u);
  if (!ap.last_writer || !ap.root_uav_writable) {
    free(ap.last_writer);
    free(ap.root_uav_writable);
    return setErr(err, FCAP_E_NOMEM, "oom allocating Phase-2 anchor tracker");
  }

  for (uint32_t i = 0; i < sess->qsnaps.count; i++) {
    pass1OnSnap(&ap, &sess->qsnaps.items[i]);
    if (ap.err_st != FCAP_OK) break;
  }
  FcapStatus st = ap.err_st;
  if (st == FCAP_OK) {
    st = finalizePlannedAnchors(sess, &snap_prov, &ap, max_h, err);
  }
  free(ap.last_writer);
  free(ap.root_uav_writable);
  free(ap.presents);
  return st;
}

static FcapStatus finishDeferredLiveTap(ExecCaptureSession *sess, const LiveCaptureCtx *lctx, FcapErr *err) {
  if (!lctx) return setErr(err, FCAP_E_BAD_ARG, "finishDeferredLiveTap: null LiveCaptureCtx");
  if (lctx->tap_oom) {
    return setErr(err, FCAP_E_NOMEM, "live map_run (.mapped) tap ran out of memory");
  }

  uint64_t tapped_emitted = 0u;
  FcapStatus st = spliceTappedRuns(&sess->qsnaps, lctx, &tapped_emitted, err);
  if (st != FCAP_OK) return st;

  sess->expected_converts += tapped_emitted + lctx->dropped_dead_converts;

  st = verifyConvertCount(sess, err);
  if (st != FCAP_OK) return st;

  // Fails if any tapped CONVERT source VA range falls outside Phase-1 VA scan & EXEC_OP_MAPs.
  st = verifyTappedConvertVaCoverage(sess, err);
  if (st != FCAP_OK) return st;

  // Metadata-only FCAP_REC_TEXTURE for any texture first discovered in tapped map_run jobs. Never an FCAP_REC_TEX_SUB: its pixels would
  // be from after the frame.
  uint32_t *extra_texs = NULL;
  uint32_t nextra = 0u, cap_extra = 0u;
  for (uint32_t ri = 0; ri < lctx->nruns && st == FCAP_OK; ri++) {
    const TappedMapRun *run = &lctx->runs[ri];
    for (uint32_t ji = 0; ji < run->njobs; ji++) {
      const GpuConvertJob *cj = &run->jobs[ji].job;
      const ExecTexSnapshot *ts = &run->jobs[ji].snap;
      ExecHandle h = cj->texture;

      if (h <= sess->max_h && (sess->used[h] & CAP_USED_TEX)) {
        // Already snapshotted in Phase 1; verify MSAA manifest soundness if samples > 1.
        uint32_t root = (ts->view && ts->parent) ? ts->parent : h;
        if (ts->samples > 1u &&
            !(root <= sess->max_h && (sess->used[root] & CAP_P1_MSAA_UNCHECKED))) {
          st = setErr(err, FCAP_E_UNSUPPORTED,
                      "tapped map_run CONVERT targets MSAA texture %u without Phase-1 MSAA manifest", h);
          break;
        }
        continue;
      }

      // First discovered in Phase 2: nothing in frame N can read h. A to_title == 0 non-view 1x CONVERT into it is streaming work for a
      // later frame, so metadata-only FCAP_TEX_FLAG_LAZY is exact for frame N and the same on every repeat.
      if (cj->to_title != 0u) {
        st = setErr(err, FCAP_E_UNSUPPORTED,
                    "tapped map_run to_title CONVERT reads unsnapshotted texture %u", h);
        break;
      }
      if (ts->view != 0u) {
        st = setErr(err, FCAP_E_UNSUPPORTED,
                    "tapped map_run CONVERT targets unsnapshotted texture view %u", h);
        break;
      }
      if (ts->samples > 1u || ts->type == 4u || ts->type >= 8u) {
        st = setErr(err, FCAP_E_UNSUPPORTED,
                    "tapped map_run CONVERT targets unsnapshotted MSAA/unsupported texture %u (samples=%u type=%u)",
                    h, ts->samples, ts->type);
        break;
      }
      if (ts->width == 0u || ts->height == 0u || ts->levels == 0u) {
        st = setErr(err, FCAP_E_SYNTAX,
                    "tapped map_run CONVERT targets texture %u with invalid dimensions %ux%u lv=%u",
                    h, ts->width, ts->height, ts->levels);
        break;
      }
      uint32_t max_lv = ts->levels ? ts->levels : 1u;
      uint32_t max_sl = (ts->type == 7u) ? mipDim(ts->depth ? ts->depth : 1u, cj->level)
                                         : (ts->slices ? ts->slices : 1u);
      if (cj->level >= max_lv || cj->slice >= max_sl) {
        st = setErr(err, FCAP_E_SYNTAX,
                    "tapped map_run CONVERT subresource out of range for texture %u (lv=%u/%u sl=%u/%u)",
                    h, cj->level, max_lv, cj->slice, max_sl);
        break;
      }
      uint32_t fb_plane = convertNormPlane(ts->format, cj->param[5]);
      uint32_t block = 0u;
      if (!sess->prov.format_bytes(sess->prov.ctx, ts->format, fb_plane, &block) || !block) {
        st = setErr(err, FCAP_E_UNSUPPORTED,
                    "tapped map_run CONVERT targets unsnapshotted texture %u with unsupported format %u plane %u",
                    h, ts->format, fb_plane);
        break;
      }

      if (!u32ListHas(extra_texs, nextra, h)) {
        FcapTextureRec trec = {
          .handle  = h,
          .format  = ts->format,
          .type    = ts->type,
          .width   = ts->width,
          .height  = ts->height,
          .depth   = ts->depth ? ts->depth : 1u,
          .levels  = ts->levels ? ts->levels : 1u,
          .slices  = ts->slices ? ts->slices : 1u,
          .samples = ts->samples ? ts->samples : 1u,
          .usage   = ts->usage,
          .flags   = FCAP_TEX_FLAG_LAZY,
        };
        st = fcapWriteTexture(sess->writer, &trec, err);
        if (st != FCAP_OK) break;
        sess->stats.textures++;
        if (!u32ListPush(&extra_texs, &nextra, &cap_extra, h)) {
          st = setErr(err, FCAP_E_NOMEM, "oom tracking Phase-2 discovered textures");
          break;
        }
      }
    }
  }
  free(extra_texs);
  if (st != FCAP_OK) return st;

  // Plan anchors over the spliced qsnaps using frozen Phase-1 + tap metadata so dead handles released during drain still invalidate and
  // keep their anchors.
  st = planAnchorsFromSnaps(sess, lctx, err);
  if (st != FCAP_OK) return st;

  Pass2Ctx p2;
  memset(&p2, 0, sizeof(p2));
  p2.writer = sess->writer;
  p2.fences = &sess->fmap;
  p2.err_st = FCAP_OK;
  p2.err = err;
  opIdTrackerInit(&p2.id_track);
  for (uint32_t i = 0; i < sess->qsnaps.count; i++) {
    pass2OnSnap(&p2, &sess->qsnaps.items[i]);
    if (p2.err_st != FCAP_OK) return p2.err_st;
  }
  sess->stats.items = p2.items_written;
  return FCAP_OK;
}

static void captureSessionFree(ExecCaptureSession *sess) {
  if (!sess) return;
  queuedSnapListFree(&sess->qsnaps);
  fenceMapFree(&sess->fmap);
  free(sess->used);
  free(sess->p1_tex_snaps);
  free(sess->p1_mapped_runs);
  if (sess->owned_ctx_free) sess->owned_ctx_free(sess->owned_ctx);
  else free(sess->owned_ctx);
  free(sess->anchors);
  free(sess);
}

FcapStatus execCaptureFinish(ExecCaptureSession *sess, int read_planned_anchors,
                             ExecCaptureStats *out_stats, FcapEndRec *out_end, FcapErr *err) {
  if (!sess) return setErr(err, FCAP_E_BAD_ARG, "execCaptureFinish: null session");
  FcapStatus st = FCAP_OK;

  // Disarm the map_run tap before touching its data or tearing down.
  LiveCaptureCtx *lctx = sess->defer_items ? (LiveCaptureCtx *)sess->owned_ctx : NULL;
  if (lctx) liveCaptureDisarmTap(lctx);

  if (sess->defer_items) {
    st = finishDeferredLiveTap(sess, lctx, err);
  } else {
    st = verifyConvertCount(sess, err);
  }

  if (st == FCAP_OK && read_planned_anchors && sess->record_anchors) {
    for (uint32_t i = 0; i < sess->nanchors; i++) {
      const PlannedAnchor *pa = &sess->anchors[i];
      // Present anchors fail the capture; transient attachments that are gone emit UNCHECKED.
      FcapStatus ast = readAndWriteAnchor(sess, pa, err);
      if (ast != FCAP_OK) {
        st = ast;
        break;
      }
    }
  }
  if (st == FCAP_OK && sess->record_anchors && sess->stats.anchors == 0u) {
    st = setErr(err, FCAP_E_SYNTAX,
                "execCaptureFinish: FCAP_FLAG_HAS_ANCHORS set in header but 0 anchors written");
  }
  if (st == FCAP_OK) {
    st = fcapWriterClose(sess->writer, out_end, err);
    sess->writer = NULL;
  } else {
    fcapWriterAbort(sess->writer);
    sess->writer = NULL;
  }
  // Filled in on failure too.
  if (out_stats) *out_stats = sess->stats;
  captureSessionFree(sess);
  return st;
}

void execCaptureAbort(ExecCaptureSession *sess) {
  if (!sess) return;
  if (sess->writer) {
    fcapWriterAbort(sess->writer);
    sess->writer = NULL;
  }
  captureSessionFree(sess);
}

typedef struct {
  ExecCaptureQueuedFn fn;
  void *cb_ctx;
} LiveWalkAdapt;

static void liveLimits(void *vctx, uint32_t *queues, uint32_t *view_rows, uint32_t *sampler_rows) {
  LiveCaptureCtx *c = (LiveCaptureCtx *)vctx;
  const ExecConfig *ec = execConfigOf(c->exec);
  if (queues) *queues = ec ? ec->queues : 0u;
  if (view_rows) *view_rows = ec ? ec->view_rows : 0u;
  if (sampler_rows) *sampler_rows = ec ? ec->sampler_rows : 0u;
}

static uint32_t liveMaxHandles(void *vctx) {
  (void)vctx;
  return execHandles();
}

static ExecQueueType liveQueueType(void *vctx, uint32_t q) {
  LiveCaptureCtx *c = (LiveCaptureCtx *)vctx;
  return execQueueType(c->exec, q);
}

static void liveWalkTrampoline(void *vctx, const ExecQueued *eq) {
  LiveWalkAdapt *ad = (LiveWalkAdapt *)vctx;
  ExecCaptureQueued q;
  memset(&q, 0, sizeof(q));
  q.kind        = (ExecCaptureQueuedKind)eq->kind;
  q.queue       = eq->queue;
  q.arrival     = eq->arrival;
  q.number      = eq->number;
  q.stream      = eq->stream;
  q.jobs        = eq->jobs;
  q.njobs       = eq->njobs;
  q.fence       = eq->fence;
  q.value       = eq->value;
  q.cell        = eq->cell;
  q.va          = eq->va;
  q.mask        = eq->mask;
  q.word        = eq->word;
  q.cmp         = eq->cmp;
  q.image       = eq->image;
  memcpy(q.src, eq->src, sizeof(q.src));
  q.interval_us = eq->interval_us;
  q.token       = eq->token;
  q.plane0      = eq->plane0;
  q.plane1      = eq->plane1;
  q.frame_no    = eq->frame_no;
  q.p2_flags    = eq->p2_flags;
  ad->fn(ad->cb_ctx, &q);
}

static void liveWalkQueued(void *vctx, ExecCaptureQueuedFn fn, void *cb_ctx) {
  LiveCaptureCtx *c = (LiveCaptureCtx *)vctx;
  LiveWalkAdapt ad = {.fn = fn, .cb_ctx = cb_ctx};
  execQueued(c->exec, liveWalkTrampoline, &ad);
}

static uint32_t liveGetRows(void *vctx, ExecRowSnapshot *out, uint32_t max) {
  LiveCaptureCtx *c = (LiveCaptureCtx *)vctx;
  return execCaptureRows(c->exec, out, max);
}

static uint32_t liveGetSamplers(void *vctx, ExecSamplerSnapshot *out, uint32_t max) {
  LiveCaptureCtx *c = (LiveCaptureCtx *)vctx;
  return execCaptureSamplers(c->exec, out, max);
}

static int liveGetTex(void *vctx, ExecHandle h, ExecTexSnapshot *out) {
  (void)vctx;
  return execCaptureTex(h, out);
}

static uint32_t liveFormatBytes(void *vctx, uint32_t fmt, uint32_t plane, uint32_t *block) {
  (void)vctx;
  return execCaptureFormatBytes(fmt, plane, block);
}

static int liveGetPipe(void *vctx, ExecHandle h, ExecPipelineSnapshot *out) {
  LiveCaptureCtx *c = (LiveCaptureCtx *)vctx;
  return execCapturePipeline(c->exec, h, out);
}

static void liveFreePipe(void *vctx, ExecPipelineSnapshot *snap) {
  (void)vctx;
  execCapturePipelineFree(snap);
}

static int liveReadTexPlane(void *vctx, ExecHandle h, uint32_t level, uint32_t slice,
                            uint32_t plane, const uint32_t reg[6], void *out, size_t bytes) {
  LiveCaptureCtx *c = (LiveCaptureCtx *)vctx;
  return execReadTexturePlane(c->exec, h, level, slice, plane, reg, out, bytes);
}

static uint32_t liveGpuPageAt(void *vctx, uint64_t va) {
  LiveCaptureCtx *c = (LiveCaptureCtx *)vctx;
  return memGpuPageAt(c->mem, va);
}

static const void *livePageBytes(void *vctx, uint32_t phys_id) {
  LiveCaptureCtx *c = (LiveCaptureCtx *)vctx;
  return memPageBytes(c->mem, phys_id);
}

static void liveQuiesce(void *vctx, int on) {
  LiveCaptureCtx *c = (LiveCaptureCtx *)vctx;
  memCaptureQuiesce(c->mem, on);
}

static uint64_t liveGetConverts(void *vctx) {
  LiveCaptureCtx *c = (LiveCaptureCtx *)vctx;
  return execCount(c->exec).converts;
}

ExecCaptureSession *execCaptureLiveBegin(Exec *e, Mem *m,
                                         const ExecCaptureConfig *cfg,
                                         FcapErr *err) {
  if (!e || !m || !cfg) {
    setErr(err, FCAP_E_BAD_ARG, "execCaptureLiveBegin: null exec/mem/cfg");
    return NULL;
  }
  LiveCaptureCtx *lctx = (LiveCaptureCtx *)calloc(1u, sizeof(*lctx));
  if (!lctx) {
    setErr(err, FCAP_E_NOMEM, "execCaptureLiveBegin: out of memory");
    return NULL;
  }
  if (pthread_mutex_init(&lctx->tap_mu, NULL) != 0) {
    free(lctx);
    setErr(err, FCAP_E_NOMEM, "execCaptureLiveBegin: pthread_mutex_init failed");
    return NULL;
  }
  lctx->tap_mu_init = 1;
  lctx->exec = e;
  lctx->mem = m;
  ExecCaptureProvider prov = {
    .ctx            = lctx,
    .get_limits     = liveLimits,
    .max_handles    = liveMaxHandles,
    .queue_type     = liveQueueType,
    .walk_queued    = liveWalkQueued,
    .get_rows       = liveGetRows,
    .get_samplers   = liveGetSamplers,
    .get_tex        = liveGetTex,
    .format_bytes   = liveFormatBytes,
    .get_pipe       = liveGetPipe,
    .free_pipe      = liveFreePipe,
    .read_tex_plane = liveReadTexPlane,
    .gpu_page_at    = liveGpuPageAt,
    .page_bytes     = livePageBytes,
    .quiesce        = liveQuiesce,
    .mapped_jobs    = NULL,
    .get_converts   = liveGetConverts,
    .rdna_blob      = NULL,
    .va_lo          = cfg->va_lo,
    .va_hi          = cfg->va_hi,
  };
  ExecCaptureSession *sess = captureBeginImpl(&prov, cfg, 1, err);
  if (!sess) {
    liveCaptureCtxFree(lctx);
    return NULL;
  }
  sess->owned_ctx = lctx;
  sess->owned_ctx_free = liveCaptureCtxFree;
  lctx->tap_armed = 1;
  execSetMapConvertTap(e, liveMapConvertTap, lctx);
  // Live capture and replay both start the MetalFX temporal scalers from a reset history (fx.reset = YES).
  execResetScalers();
  return sess;
}
