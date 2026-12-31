// xn_pass_prof_obs.c: the encoder-level pass profile (PASS_PROF `enc`) as an observer (include/xn_observer.h). Pure C11.
#include "xn_pass_prof_obs.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  PP_OBS_KIND_MAX         = 9u, // matches XN_OBS_PASS_KIND_RENDER..PRESENT (0..8)
  PP_OBS_MAX_SUM_SPANS    = 65536u,
  PP_OBS_MAX_SUM_BUCKETS  = 4096u,
};

static const char *const kObsKindNames[PP_OBS_KIND_MAX] = {
  "render", "clear", "compute", "jobs", "blit", "clamp", "rt", "mfx", "present"
};

// MTLPixelFormat values as numbers; must match exec_metal.m pp_fmt_name.
static const char *obs_fmt_name(uint32_t fmt, char buf[16]) {
  switch (fmt) {
  case 10u:  return "R8";
  case 30u:  return "RG8";
  case 70u:  return "RGBA8";
  case 71u:  return "RGBA8s";
  case 80u:  return "BGRA8";
  case 81u:  return "BGRA8s";
  case 90u:  return "RGB10A2";
  case 92u:  return "RG11B10F";
  case 20u:  return "R16";
  case 60u:  return "RG16";
  case 110u: return "RGBA16";
  case 25u:  return "R16F";
  case 65u:  return "RG16F";
  case 115u: return "RGBA16F";
  case 55u:  return "R32F";
  case 105u: return "RG32F";
  case 125u: return "RGBA32F";
  case 13u:  return "R8U";
  case 23u:  return "R16U";
  case 53u:  return "R32U";
  case 63u:  return "RG16U";
  case 103u: return "RG32U";
  case 73u:  return "RGBA8U";
  case 113u: return "RGBA16U";
  case 123u: return "RGBA32U";
  case 250u: return "D16";
  case 252u: return "D32F";
  case 260u: return "D32S8";
  case 253u:
  case 261u: return "S8";
  default:   snprintf(buf, 16, "f%u", fmt); return buf;
  }
}

typedef struct {
  uint32_t pass_index;
  uint32_t kind;
  uint32_t kind_mask;
  uint32_t flags;
  uint32_t first_op;
  uint32_t op_count;
  uint32_t pipeline;
  uint32_t pipe_key32;
  uint32_t alt_pipe_key32;
  uint32_t distinct_pipes;
  uint32_t draws_or_disps;
  uint32_t indirect_count;
  uint32_t barriers;
  uint32_t width;
  uint32_t height;
  uint32_t rt_count;
  uint32_t rt_fmt[4];
  uint32_t ds_fmt;
  uint32_t pipe_max_tg;
  uint32_t pipe_tg_mem_bytes;
  uint64_t tg_total;
  uint32_t max_grid[3];
} PpObsPass;

typedef struct PpObsTicket {
  uint64_t ticket;
  uint64_t frame_label;
  uint32_t hw_queue;
  PpObsPass *passes;
  uint32_t npasses;
  uint32_t cap_passes;
  uint32_t encode_oom;
  struct PpObsTicket *next;
} PpObsTicket;

typedef struct {
  double s;
  double e;
} PpObsSpan;

typedef struct {
  uint8_t kind;
  uint8_t mesh;
  uint8_t is_mixed;
  uint32_t pipe;
  uint32_t key32;
  uint32_t max_tg;
  uint32_t tgm;
  uint16_t res_w;
  uint16_t res_h;
  uint32_t calls;
  uint32_t disps;
  uint32_t ind;
  uint32_t bars;
  uint32_t mixed_segs;
  uint64_t total_tg;
  uint32_t max_g[3];
  double total_ms;
} PpObsBucket;

struct XnPassProfObs {
  pthread_mutex_t mu;
  uint64_t target_frame;
  int record_segs;
  int print_lines;

  PpObsTicket *open_head;

  uint64_t frame_label;
  uint32_t submitted;
  uint32_t completed;
  uint32_t ok_tickets;
  uint32_t segs;
  uint32_t drop_segs;
  uint32_t drop_buckets;
  uint32_t drop_spans;
  uint32_t drop_seg_records;
  uint32_t alloc_failed;
  int frame_ended;
  int summary_emitted;
  _Atomic int summary_done;

  double sum_ticket_ms;
  double sum_seg_ms;

  PpObsSpan *t_spans;
  uint32_t n_t_spans;
  uint32_t cap_t_spans;

  PpObsSpan *s_spans;
  uint32_t n_s_spans;
  uint32_t cap_s_spans;

  PpObsBucket *buckets;
  uint32_t n_buckets;
  uint32_t cap_buckets;

  ExecPassProfSeg *seg_list;
  uint32_t n_seg_list;
  uint32_t cap_seg_list;
};

static void obs_fmt_rt_str(const PpObsPass *p, char *out, size_t max) {
  if (p->kind != XN_OBS_PASS_KIND_RENDER && p->kind != XN_OBS_PASS_KIND_CLEAR) {
    snprintf(out, max, "-");
    return;
  }
  char tmp[16];
  size_t pos = 0;
  int w = snprintf(out + pos, max - pos, "%u:", p->rt_count);
  if (w > 0 && pos + (size_t)w < max) pos += (size_t)w;
  uint32_t show = p->rt_count < 4u ? p->rt_count : 4u;
  if (show == 0u) {
    w = snprintf(out + pos, max - pos, "-");
    if (w > 0 && pos + (size_t)w < max) pos += (size_t)w;
  } else {
    for (uint32_t i = 0; i < show; i++) {
      w = snprintf(out + pos, max - pos, "%s%s", i ? "," : "", obs_fmt_name(p->rt_fmt[i], tmp));
      if (w > 0 && pos + (size_t)w < max) pos += (size_t)w;
    }
  }
  w = snprintf(out + pos, max - pos, "/%s", p->ds_fmt ? obs_fmt_name(p->ds_fmt, tmp) : "-");
  if (w > 0 && pos + (size_t)w < max) pos += (size_t)w;
}

static int span_cmp(const void *a, const void *b) {
  double sa = ((const PpObsSpan *)a)->s, sb = ((const PpObsSpan *)b)->s;
  return (sa < sb) ? -1 : (sa > sb) ? 1 : 0;
}

static int bucket_cmp(const void *a, const void *b) {
  double ma = ((const PpObsBucket *)a)->total_ms, mb = ((const PpObsBucket *)b)->total_ms;
  return (ma > mb) ? -1 : (ma < mb) ? 1 : 0;
}

static void compute_union_ms(PpObsSpan *sp, uint32_t n, double *out_union_ms, double *out_span_ms) {
  *out_union_ms = 0.0;
  *out_span_ms = 0.0;
  if (!n || !sp) return;
  qsort(sp, n, sizeof *sp, span_cmp);
  double min_s = sp[0].s, max_e = sp[0].e;
  double cs = sp[0].s, ce = sp[0].e, u = 0.0;
  for (uint32_t i = 1; i < n; i++) {
    if (sp[i].e > max_e) max_e = sp[i].e;
    if (sp[i].s <= ce) {
      if (sp[i].e > ce) ce = sp[i].e;
    } else {
      u += (ce - cs);
      cs = sp[i].s;
      ce = sp[i].e;
    }
  }
  u += (ce - cs);
  *out_union_ms = u * 1e3;
  *out_span_ms = (max_e - min_s) * 1e3;
}

static void add_span_locked(XnPassProfObs *obs, PpObsSpan **arr, uint32_t *n, uint32_t *cap,
                            double s, double e) {
  if (!(s > 0.0 && e > s)) return;
  if (*n >= PP_OBS_MAX_SUM_SPANS) { obs->drop_spans++; return; }
  if (*n == *cap) {
    uint32_t nc = *cap ? (*cap * 2u) : 256u;
    if (nc > PP_OBS_MAX_SUM_SPANS) nc = PP_OBS_MAX_SUM_SPANS;
    PpObsSpan *nb = (PpObsSpan *)realloc(*arr, (size_t)nc * sizeof *nb);
    if (!nb) { obs->drop_spans++; return; }
    *arr = nb;
    *cap = nc;
  }
  (*arr)[(*n)++] = (PpObsSpan){ .s = s, .e = e };
}

static uint32_t pass_is_mixed(const PpObsPass *p) {
  uint32_t km = p->kind_mask;
  if (km == 0u && p->kind < PP_OBS_KIND_MAX) km = (1u << p->kind);
  return (p->distinct_pipes > 1u || (p->flags & XN_OBS_PASS_PIPES_SATURATED) ||
          (km & (km - 1u)) != 0u) ? 1u : 0u;
}

static void add_bucket_locked(XnPassProfObs *obs, const PpObsPass *p, double ms) {
  int use_res = (p->kind == XN_OBS_PASS_KIND_RENDER || p->kind == XN_OBS_PASS_KIND_CLEAR ||
                 p->kind == XN_OBS_PASS_KIND_MFX || p->kind == XN_OBS_PASS_KIND_PRESENT);
  uint16_t rw = use_res ? (uint16_t)(p->width < 65535u ? p->width : 65535u) : 0u;
  uint16_t rh = use_res ? (uint16_t)(p->height < 65535u ? p->height : 65535u) : 0u;
  uint32_t mixed = pass_is_mixed(p);
  uint32_t b_pipe = mixed ? 0u : p->pipeline;
  uint32_t b_key32 = mixed ? 0u : p->pipe_key32;
  uint8_t b_mixed = mixed ? 1u : 0u;
  uint8_t is_mesh = (p->flags & XN_OBS_PASS_MESH) ? 1u : 0u;
  uint8_t k8 = (uint8_t)(p->kind < PP_OBS_KIND_MAX ? p->kind : 0u);

  for (uint32_t i = 0; i < obs->n_buckets; i++) {
    PpObsBucket *b = &obs->buckets[i];
    if (b->kind == k8 && b->is_mixed == b_mixed && b->pipe == b_pipe && b->key32 == b_key32 &&
        b->res_w == rw && b->res_h == rh) {
      b->calls++;
      b->mixed_segs += mixed;
      b->disps += p->draws_or_disps;
      b->ind += p->indirect_count;
      b->bars += p->barriers;
      b->total_tg += p->tg_total;
      b->total_ms += ms;
      if (is_mesh) b->mesh = 1u;
      if (!b->max_tg && p->pipe_max_tg) b->max_tg = p->pipe_max_tg;
      if (!b->tgm && p->pipe_tg_mem_bytes) b->tgm = p->pipe_tg_mem_bytes;
      for (int j = 0; j < 3; j++) if (p->max_grid[j] > b->max_g[j]) b->max_g[j] = p->max_grid[j];
      return;
    }
  }
  if (obs->n_buckets >= PP_OBS_MAX_SUM_BUCKETS) { obs->drop_buckets++; return; }
  if (obs->n_buckets == obs->cap_buckets) {
    uint32_t nc = obs->cap_buckets ? (obs->cap_buckets * 2u) : 128u;
    if (nc > PP_OBS_MAX_SUM_BUCKETS) nc = PP_OBS_MAX_SUM_BUCKETS;
    PpObsBucket *nb = (PpObsBucket *)realloc(obs->buckets, (size_t)nc * sizeof *nb);
    if (!nb) { obs->drop_buckets++; return; }
    obs->buckets = nb;
    obs->cap_buckets = nc;
  }
  PpObsBucket *b = &obs->buckets[obs->n_buckets++];
  memset(b, 0, sizeof *b);
  b->kind = k8;
  b->mesh = is_mesh;
  b->is_mixed = b_mixed;
  b->pipe = b_pipe;
  b->key32 = b_key32;
  b->max_tg = mixed ? 0u : p->pipe_max_tg;
  b->tgm = mixed ? 0u : p->pipe_tg_mem_bytes;
  b->res_w = rw;
  b->res_h = rh;
  b->calls = 1u;
  b->mixed_segs = mixed;
  b->disps = p->draws_or_disps;
  b->ind = p->indirect_count;
  b->bars = p->barriers;
  b->total_tg = p->tg_total;
  b->total_ms = ms;
  for (int j = 0; j < 3; j++) b->max_g[j] = p->max_grid[j];
}

static void add_seg_locked(XnPassProfObs *obs, uint64_t ticket, uint8_t hw, uint32_t seg_idx,
                           const PpObsPass *p, double ems, double sb, double se, int valid) {
  if (!obs->record_segs) return;
  if (obs->n_seg_list >= PP_OBS_MAX_SUM_SPANS) { obs->drop_seg_records++; return; }
  if (obs->n_seg_list == obs->cap_seg_list) {
    uint32_t nc = obs->cap_seg_list ? (obs->cap_seg_list * 2u) : 256u;
    if (nc > PP_OBS_MAX_SUM_SPANS) nc = PP_OBS_MAX_SUM_SPANS;
    ExecPassProfSeg *nb = (ExecPassProfSeg *)realloc(obs->seg_list, (size_t)nc * sizeof *nb);
    if (!nb) { obs->drop_seg_records++; return; }
    obs->seg_list = nb;
    obs->cap_seg_list = nc;
  }
  ExecPassProfSeg *s = &obs->seg_list[obs->n_seg_list++];
  memset(s, 0, sizeof *s);
  s->ticket = ticket;
  s->hw = hw;
  s->seg_idx = seg_idx;
  s->kind = (uint8_t)(p->kind < PP_OBS_KIND_MAX ? p->kind : 0u);
  s->mesh = (p->flags & XN_OBS_PASS_MESH) ? 1u : 0u;
  s->npipes = (uint8_t)(p->distinct_pipes < 255u ? p->distinct_pipes : 255u);
  s->npipes_sat = (p->flags & XN_OBS_PASS_PIPES_SATURATED) ? 1u : 0u;
  s->bar_pre = (p->flags & XN_OBS_PASS_BAR_PRE) ? 1u : 0u;
  s->valid = valid ? 1u : 0u;
  uint32_t km = p->kind_mask;
  if (km == 0u && p->kind < PP_OBS_KIND_MAX) km = (1u << p->kind);
  s->kmask = (uint16_t)(km & 0xFFFFu);
  s->res_w = (uint16_t)(p->width < 65535u ? p->width : 65535u);
  s->res_h = (uint16_t)(p->height < 65535u ? p->height : 65535u);
  s->first_op = p->first_op;
  s->ops = p->op_count;
  s->pipe = p->pipeline;
  s->key32 = p->pipe_key32;
  s->alt_key32 = p->alt_pipe_key32;
  s->count = p->draws_or_disps;
  s->ind_count = p->indirect_count;
  s->barriers = p->barriers;
  s->total_tg = p->tg_total;
  for (int j = 0; j < 3; j++) s->max_g[j] = p->max_grid[j];
  s->ms = ems;
  s->t0 = sb;
  s->t1 = se;
  obs_fmt_rt_str(p, s->rt, sizeof s->rt);
}

typedef struct {
  uint64_t frame_label;
  int print_lines;
  uint32_t submitted;
  uint32_t completed;
  uint32_t ok_tickets;
  uint32_t segs;
  uint32_t drop_segs;
  uint32_t drop_buckets;
  uint32_t drop_spans;
  uint32_t drop_seg_records;
  uint32_t alloc_failed;
  double sum_ticket_ms;
  double sum_seg_ms;
  PpObsSpan *t_spans;
  uint32_t n_t_spans;
  PpObsSpan *s_spans;
  uint32_t n_s_spans;
  PpObsBucket *buckets;
  uint32_t n_buckets;
  ExecPassProfSeg *seg_list;
  uint32_t n_seg_list;
} DetachedSummary;

static void detach_summary_locked(XnPassProfObs *obs, DetachedSummary *ds) {
  memset(ds, 0, sizeof *ds);
  ds->frame_label = obs->frame_label ? obs->frame_label : (obs->target_frame ? obs->target_frame : 1ull);
  ds->print_lines = obs->print_lines;
  ds->submitted = obs->submitted;
  ds->completed = obs->completed;
  ds->ok_tickets = obs->ok_tickets;
  ds->segs = obs->segs;
  ds->drop_segs = obs->drop_segs;
  ds->drop_buckets = obs->drop_buckets;
  ds->drop_spans = obs->drop_spans;
  ds->drop_seg_records = obs->drop_seg_records;
  ds->alloc_failed = obs->alloc_failed;
  ds->sum_ticket_ms = obs->sum_ticket_ms;
  ds->sum_seg_ms = obs->sum_seg_ms;

  ds->t_spans = obs->t_spans; ds->n_t_spans = obs->n_t_spans;
  obs->t_spans = NULL; obs->n_t_spans = obs->cap_t_spans = 0u;

  ds->s_spans = obs->s_spans; ds->n_s_spans = obs->n_s_spans;
  obs->s_spans = NULL; obs->n_s_spans = obs->cap_s_spans = 0u;

  ds->buckets = obs->buckets; ds->n_buckets = obs->n_buckets;
  obs->buckets = NULL; obs->n_buckets = obs->cap_buckets = 0u;

  ds->seg_list = obs->seg_list; ds->n_seg_list = obs->n_seg_list;
  obs->seg_list = NULL; obs->n_seg_list = obs->cap_seg_list = 0u;

  obs->summary_emitted = 1;
  obs->frame_ended = 1;
  atomic_store_explicit(&obs->summary_done, 1, memory_order_release);
}

static void emit_detached_summary(DetachedSummary *ds, ExecPassProfSnapshot *out_snap) {
  if (!ds || ds->submitted == 0u) return;
  double t_ugpu = 0.0, t_span = 0.0, s_ugpu = 0.0, s_span = 0.0;
  compute_union_ms(ds->t_spans, ds->n_t_spans, &t_ugpu, &t_span);
  compute_union_ms(ds->s_spans, ds->n_s_spans, &s_ugpu, &s_span);
  double denom = (t_ugpu > 1e-6) ? t_ugpu : ((s_ugpu > 1e-6) ? s_ugpu : ds->sum_seg_ms);

  if (ds->n_buckets && ds->buckets) {
    qsort(ds->buckets, ds->n_buckets, sizeof *ds->buckets, bucket_cmp);
  }
  if (ds->print_lines) {
    fprintf(stderr,
            "[PASS_PROF_SUM f=%llu] tickets=%u segs=%u ugpu=%.3fms span=%.3fms sum_t=%.3fms seg_sum=%.3fms seg_ugpu=%.3fms drop_seg=%u drop_split=0 mode=enc\n",
            (unsigned long long)ds->frame_label, ds->ok_tickets, ds->segs,
            t_ugpu, t_span, ds->sum_ticket_ms, ds->sum_seg_ms, s_ugpu, ds->drop_segs);
    uint32_t top = ds->n_buckets < 25u ? ds->n_buckets : 25u;
    for (uint32_t i = 0; i < top; i++) {
      const PpObsBucket *b = &ds->buckets[i];
      const char *kn = b->kind < PP_OBS_KIND_MAX ? kObsKindNames[b->kind] : "?";
      double pct = denom > 1e-6 ? (100.0 * b->total_ms / denom) : 0.0;
      double avg_tg = b->disps ? ((double)b->total_tg / (double)b->disps) : 0.0;
      fprintf(stderr,
              "[PASS_PROF_TOP f=%llu #%02u] ms=%.3f pct=%.1f%% kind=%s key=%08x pipe=%u max_tg=%u tgm=%u calls=%u disps=%u tg=%llu avg_tg=%.1f maxg=%u,%u,%u ind=%u m=%u bar=%u res=%ux%u mixed_segs=%u\n",
              (unsigned long long)ds->frame_label, i + 1u, b->total_ms, pct, kn, b->key32, b->pipe,
              b->max_tg, b->tgm, b->calls, b->disps, (unsigned long long)b->total_tg, avg_tg,
              b->max_g[0], b->max_g[1], b->max_g[2], b->ind, b->mesh, b->bars,
              b->res_w, b->res_h, b->mixed_segs);
    }
    fflush(stderr);
  }
  if (out_snap) {
    memset(out_snap, 0, sizeof *out_snap);
    out_snap->mode = EXEC_PASS_PROF_ENC;
    out_snap->tickets = ds->ok_tickets;
    out_snap->segs = ds->segs;
    out_snap->drop_segs = ds->drop_segs;
    out_snap->drop_splits = 0u;
    out_snap->drop_buckets = ds->drop_buckets;
    out_snap->drop_spans = ds->drop_spans;
    out_snap->drop_seg_records = ds->drop_seg_records;
    out_snap->alloc_failed = ds->alloc_failed;
    out_snap->ugpu_ms = t_ugpu;
    out_snap->span_ms = t_span;
    out_snap->sum_ticket_ms = ds->sum_ticket_ms;
    out_snap->sum_seg_ms = ds->sum_seg_ms;
    out_snap->seg_ugpu_ms = s_ugpu;
    if (ds->n_buckets && ds->buckets) {
      ExecPassProfBucket *bs = (ExecPassProfBucket *)calloc(ds->n_buckets, sizeof *bs);
      if (bs) {
        for (uint32_t i = 0; i < ds->n_buckets; i++) {
          const PpObsBucket *b = &ds->buckets[i];
          bs[i] = (ExecPassProfBucket){
            .kind = b->kind,
            .mesh = b->mesh,
            .is_mixed = b->is_mixed,
            .pipe = b->pipe,
            .key32 = b->key32,
            .max_tg = b->max_tg,
            .tgm = b->tgm,
            .res_w = b->res_w,
            .res_h = b->res_h,
            .calls = b->calls,
            .disps = b->disps,
            .ind = b->ind,
            .bars = b->bars,
            .mixed_segs = b->mixed_segs,
            .total_tg = b->total_tg,
            .max_g = { b->max_g[0], b->max_g[1], b->max_g[2] },
            .total_ms = b->total_ms,
          };
        }
        out_snap->buckets = bs;
        out_snap->nbuckets = ds->n_buckets;
      } else {
        out_snap->alloc_failed = 1u;
      }
    }
    out_snap->seg_list = ds->seg_list;
    out_snap->nseg_list = ds->n_seg_list;
    ds->seg_list = NULL;
    ds->n_seg_list = 0u;
  }
  free(ds->t_spans);
  free(ds->s_spans);
  free(ds->buckets);
  free(ds->seg_list);
}

static const XnObsPassTime *find_pass_time(const XnObsTicketDone *d, uint32_t pass_index,
                                           uint32_t hint_idx) {
  if (hint_idx < d->npass_times) {
    const XnObsPassTime *pt = xnObsPassTimeAt(d, hint_idx);
    if (pt && pt->pass_index == pass_index) return pt;
  }
  for (uint32_t i = 0; i < d->npass_times; i++) {
    const XnObsPassTime *pt = xnObsPassTimeAt(d, i);
    if (pt && pt->pass_index == pass_index) return pt;
  }
  return NULL;
}

static void cb_ticket_begin(void *ctx, const XnObsTicketBegin *b) {
  XnPassProfObs *obs = (XnPassProfObs *)ctx;
  if (!obs || !b) return;
  DetachedSummary ds;
  int do_emit = 0;

  pthread_mutex_lock(&obs->mu);
  if (obs->summary_emitted) {
    pthread_mutex_unlock(&obs->mu);
    return;
  }
  if (obs->target_frame > 0ull) {
    if (b->frame_3d > obs->target_frame) {
      obs->frame_ended = 1;
      if (obs->submitted > 0u && obs->completed >= obs->submitted) {
        detach_summary_locked(obs, &ds);
        do_emit = 1;
      }
      pthread_mutex_unlock(&obs->mu);
      if (do_emit) emit_detached_summary(&ds, NULL);
      return;
    }
    if (b->frame_3d != obs->target_frame) {
      pthread_mutex_unlock(&obs->mu);
      return;
    }
  }
  uint64_t fl = obs->target_frame ? obs->target_frame : 1ull;
  if (obs->submitted == 0u) obs->frame_label = fl;
  PpObsTicket *tk = (PpObsTicket *)calloc(1, sizeof *tk);
  if (tk) {
    tk->ticket = b->ticket;
    tk->frame_label = fl;
    tk->hw_queue = b->hw_queue;
    tk->next = obs->open_head;
    obs->open_head = tk;
    obs->submitted++;
  } else {
    obs->alloc_failed = 1u;
  }
  pthread_mutex_unlock(&obs->mu);
}

static void cb_pass_end(void *ctx, const XnObsPassEnd *pe) {
  XnPassProfObs *obs = (XnPassProfObs *)ctx;
  if (!obs || !pe) return;
  // Empty internal work encoders are skipped.
  if (pe->kind == XN_OBS_PASS_KIND_OTHER && pe->draws_or_disps == 0u) return;

  pthread_mutex_lock(&obs->mu);
  PpObsTicket *tk = obs->open_head;
  while (tk && tk->ticket != pe->ticket) tk = tk->next;
  if (!tk) {
    pthread_mutex_unlock(&obs->mu);
    return;
  }
  if (tk->npasses == tk->cap_passes) {
    uint32_t nc = tk->cap_passes ? (tk->cap_passes * 2u) : 32u;
    PpObsPass *nb = (PpObsPass *)realloc(tk->passes, (size_t)nc * sizeof *nb);
    if (!nb) {
      tk->encode_oom = 1u;
      obs->alloc_failed = 1u;
      obs->drop_seg_records++;
      pthread_mutex_unlock(&obs->mu);
      return;
    }
    tk->passes = nb;
    tk->cap_passes = nc;
  }
  PpObsPass *dst = &tk->passes[tk->npasses++];
  memset(dst, 0, sizeof *dst);
  dst->pass_index = pe->pass_index;
  dst->kind = pe->kind;
  dst->kind_mask = pe->kind_mask;
  dst->flags = pe->flags;
  dst->first_op = pe->first_op;
  dst->op_count = pe->op_count;
  dst->pipeline = pe->pipeline;
  dst->pipe_key32 = pe->pipe_key32;
  dst->alt_pipe_key32 = pe->alt_pipe_key32;
  dst->distinct_pipes = pe->distinct_pipes;
  dst->draws_or_disps = pe->draws_or_disps;
  dst->indirect_count = pe->indirect_count;
  dst->barriers = pe->barriers;
  dst->width = pe->width;
  dst->height = pe->height;
  dst->rt_count = pe->rt_count;
  for (int i = 0; i < 4; i++) dst->rt_fmt[i] = pe->rt_fmt[i];
  dst->ds_fmt = pe->ds_fmt;
  dst->pipe_max_tg = pe->pipe_max_tg;
  dst->pipe_tg_mem_bytes = pe->pipe_tg_mem_bytes;
  dst->tg_total = pe->tg_total;
  for (int i = 0; i < 3; i++) dst->max_grid[i] = pe->max_grid[i];
  pthread_mutex_unlock(&obs->mu);
}

static void cb_ticket_completed(void *ctx, const XnObsTicketDone *d) {
  XnPassProfObs *obs = (XnPassProfObs *)ctx;
  if (!obs || !d) return;

  PpObsTicket *tk = NULL;
  int print_lines = 0;
  pthread_mutex_lock(&obs->mu);
  PpObsTicket **pp = &obs->open_head;
  while (*pp) {
    if ((*pp)->ticket == d->ticket) {
      tk = *pp;
      *pp = tk->next;
      tk->next = NULL;
      break;
    }
    pp = &(*pp)->next;
  }
  print_lines = obs->print_lines;
  pthread_mutex_unlock(&obs->mu);
  if (!tk) return;

  int failed = (d->flags & (XN_OBS_DONE_FAILED | XN_OBS_DONE_ABORTED)) != 0u;
  int span_valid = (!failed && (d->flags & XN_OBS_DONE_GPU_SPAN_VALID) != 0u &&
                    d->gpu_start_s > 0.0 && d->gpu_end_s > d->gpu_start_s);
  double ts = span_valid ? d->gpu_start_s : 0.0;
  double te = span_valid ? d->gpu_end_s : 0.0;
  double gpu_ms = span_valid ? (te - ts) * 1e3 : 0.0;
  int complete_oom = (d->flags & XN_OBS_DONE_COMPLETE_OOM) != 0u;
  uint32_t drop_seg = d->dropped_ts_passes + d->dropped_passes;

  // Print outside obs->mu: no I/O under the lock.
  if (!failed && print_lines) {
    fprintf(stderr,
            "[PASS_PROF_T f=%llu t=%llu hw=%u] gpu_s=%.6f gpu_e=%.6f gpu_ms=%.3f segs=%u drop_seg=%u drop_split=0%s\n",
            (unsigned long long)tk->frame_label, (unsigned long long)d->ticket, (unsigned)tk->hw_queue,
            ts, te, gpu_ms, tk->npasses, drop_seg, complete_oom ? " alloc_failed=1" : "");
    if (!complete_oom) {
      for (uint32_t i = 0; i < tk->npasses; i++) {
        const PpObsPass *p = &tk->passes[i];
        const XnObsPassTime *pt = find_pass_time(d, p->pass_index, i);
        int valid = (pt && (pt->flags & XN_OBS_TIME_VALID) && pt->gpu_ns != UINT64_MAX);
        double sb = valid ? pt->start_s : 0.0;
        double se = valid ? pt->end_s : 0.0;
        double ems = valid ? ((double)pt->gpu_ns / 1e6) : 0.0;
        char rtbuf[96];
        obs_fmt_rt_str(p, rtbuf, sizeof rtbuf);
        const char *kn = p->kind < PP_OBS_KIND_MAX ? kObsKindNames[p->kind] : "?";
        char altbuf[160] = "";
        size_t alt_n = 0;
        #define OBS_PP_APPEND(...) do { \
          if (alt_n + 1u < sizeof altbuf) { \
            int _w = snprintf(altbuf + alt_n, sizeof altbuf - alt_n, __VA_ARGS__); \
            if (_w > 0) { \
              size_t _rem = sizeof altbuf - 1u - alt_n; \
              alt_n += ((size_t)_w < _rem) ? (size_t)_w : _rem; \
            } \
          } \
        } while (0)
        int sat = (p->flags & XN_OBS_PASS_PIPES_SATURATED) != 0u;
        if (p->distinct_pipes > 1u && p->alt_pipe_key32 != 0u) {
          OBS_PP_APPEND(" keys=[%08x,%08x](%u%s)", p->pipe_key32, p->alt_pipe_key32,
                        (unsigned)p->distinct_pipes, sat ? "+" : "");
        }
        if (sat) {
          OBS_PP_APPEND(" n_pipes=9+ kinds=");
        } else {
          OBS_PP_APPEND(" n_pipes=%u kinds=", (unsigned)p->distinct_pipes);
        }
        {
          uint32_t km = p->kind_mask;
          if (km == 0u && p->kind < PP_OBS_KIND_MAX) km = (1u << p->kind);
          int first_kind = 1;
          for (uint32_t k = 0; k < PP_OBS_KIND_MAX; k++) {
            if (!(km & (1u << k))) continue;
            OBS_PP_APPEND("%s%s", first_kind ? "" : "+", kObsKindNames[k]);
            first_kind = 0;
          }
          if (first_kind) OBS_PP_APPEND("none");
        }
        #undef OBS_PP_APPEND
        fprintf(stderr,
                "[PASS_PROF f=%llu t=%llu hw=%u i=%u] kind=%s ms=%.3f t0=%.6f t1=%.6f op=%u+%u pipe=%u key=%08x n=%u tg=%llu maxg=%u,%u,%u ind=%u m=%u bar=%u res=%ux%u rt=%s%s\n",
                (unsigned long long)tk->frame_label, (unsigned long long)d->ticket, (unsigned)tk->hw_queue, i,
                kn, ems, sb, se, p->first_op, p->op_count, p->pipeline, p->pipe_key32,
                p->draws_or_disps, (unsigned long long)p->tg_total,
                p->max_grid[0], p->max_grid[1], p->max_grid[2],
                p->indirect_count, (p->flags & XN_OBS_PASS_MESH) ? 1u : 0u, p->barriers,
                p->width, p->height, rtbuf, altbuf);
      }
    }
  }

  DetachedSummary ds;
  int do_emit = 0;
  pthread_mutex_lock(&obs->mu);
  if (!obs->summary_emitted) {
    if (!failed) {
      obs->ok_tickets++;
      if (span_valid) {
        add_span_locked(obs, &obs->t_spans, &obs->n_t_spans, &obs->cap_t_spans, ts, te);
        obs->sum_ticket_ms += gpu_ms;
      }
      obs->drop_segs += drop_seg;
      if (complete_oom || tk->encode_oom || (d->flags & XN_OBS_DONE_ENCODE_OOM)) {
        obs->alloc_failed = 1u;
      }
      if (complete_oom) {
        obs->drop_seg_records += tk->npasses;
      } else {
        for (uint32_t i = 0; i < tk->npasses; i++) {
          const PpObsPass *p = &tk->passes[i];
          const XnObsPassTime *pt = find_pass_time(d, p->pass_index, i);
          int valid = (pt && (pt->flags & XN_OBS_TIME_VALID) && pt->gpu_ns != UINT64_MAX && pt->gpu_ns > 0ull);
          double sb = valid ? pt->start_s : 0.0;
          double se = valid ? pt->end_s : 0.0;
          double ems = valid ? ((double)pt->gpu_ns / 1e6) : 0.0;
          obs->segs++;
          obs->sum_seg_ms += ems;
          if (valid) add_span_locked(obs, &obs->s_spans, &obs->n_s_spans, &obs->cap_s_spans, sb, se);
          add_bucket_locked(obs, p, ems);
          add_seg_locked(obs, d->ticket, (uint8_t)tk->hw_queue, i, p, ems, sb, se, valid);
        }
      }
    }
    obs->completed++;
    if (obs->target_frame > 0ull && obs->frame_ended && obs->completed >= obs->submitted) {
      detach_summary_locked(obs, &ds);
      do_emit = 1;
    }
  }
  pthread_mutex_unlock(&obs->mu);

  free(tk->passes);
  free(tk);
  if (do_emit) emit_detached_summary(&ds, NULL);
}

XnPassProfObs *xnPassProfObsCreate(const XnPassProfObsConfig *cfg) {
  XnPassProfObs *obs = (XnPassProfObs *)calloc(1, sizeof *obs);
  if (!obs) return NULL;
  if (pthread_mutex_init(&obs->mu, NULL) != 0) {
    free(obs);
    return NULL;
  }
  if (cfg) {
    obs->target_frame = cfg->target_frame;
    obs->record_segs = cfg->record_segs ? 1 : 0;
    obs->print_lines = cfg->print_lines ? 1 : 0;
  } else {
    obs->print_lines = 1;
  }
  return obs;
}

void xnPassProfObsFillDescriptor(XnPassProfObs *obs, const char *name, XnObserver *out_desc) {
  if (!out_desc) return;
  memset(out_desc, 0, sizeof *out_desc);
  out_desc->struct_size = (uint32_t)sizeof(XnObserver);
  out_desc->abi_version = XN_OBSERVER_ABI_VERSION;
  out_desc->caps = XN_OBS_CAP_TIMESTAMPS;
  out_desc->flags = 0u;
  out_desc->name = (name && *name) ? name : "pass_prof_enc";
  out_desc->ctx = obs;
  out_desc->ticket_begin = cb_ticket_begin;
  out_desc->pass_begin = NULL;
  out_desc->pass_end = cb_pass_end;
  out_desc->ticket_end = NULL;
  out_desc->ticket_completed = cb_ticket_completed;
}

int xnPassProfObsFinish(XnPassProfObs *obs, ExecPassProfSnapshot *out_snap) {
  if (out_snap) memset(out_snap, 0, sizeof *out_snap);
  if (!obs) return 0;
  DetachedSummary ds;
  int have = 0;
  pthread_mutex_lock(&obs->mu);
  if (!obs->summary_emitted && obs->submitted > 0u) {
    detach_summary_locked(obs, &ds);
    have = 1;
  }
  pthread_mutex_unlock(&obs->mu);
  if (!have) return 0;
  emit_detached_summary(&ds, out_snap);
  return 1;
}

int xnPassProfObsIsSummaryEmitted(const XnPassProfObs *obs) {
  if (!obs) return 1;
  return atomic_load_explicit(&obs->summary_done, memory_order_acquire) != 0 ? 1 : 0;
}
uint32_t xnPassProfObsSegCount(const XnPassProfObs *obs) {
  return obs ? obs->segs : 0u;
}

void xnPassProfObsDestroy(XnPassProfObs *obs, int flush_summary) {
  if (!obs) return;
  if (flush_summary) (void)xnPassProfObsFinish(obs, NULL);
  pthread_mutex_lock(&obs->mu);
  PpObsTicket *tk = obs->open_head;
  obs->open_head = NULL;
  free(obs->t_spans); obs->t_spans = NULL;
  free(obs->s_spans); obs->s_spans = NULL;
  free(obs->buckets); obs->buckets = NULL;
  free(obs->seg_list); obs->seg_list = NULL;
  pthread_mutex_unlock(&obs->mu);
  while (tk) {
    PpObsTicket *nx = tk->next;
    free(tk->passes);
    free(tk);
    tk = nx;
  }
  pthread_mutex_destroy(&obs->mu);
  free(obs);
}
