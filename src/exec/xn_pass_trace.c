// xn_pass_trace.c: writes the pass trace (xn_pass_trace.h).
#include "xn_pass_trace.h"
#include "xn_observer_hub.h"
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { uint32_t pass, key32, calls; } Use;
typedef struct Ticket {
  struct Ticket *next;
  uint64_t ticket;
  double commit;
  uint32_t n, room;
  XnObsPassEnd *pass;
  float *cpu_us;   // of the encoding thread, since the pass before it ended (or the ticket began)
  double mark;
  Use *use;        // rows K
  uint32_t nuse, room_use;
  // from here on filled when the GPU is done
  uint64_t f3d;
  uint32_t queue, npasses, lost;
  double start, end;
  XnObsPassTime *time;   // one for each of n; not XN_OBS_TIME_VALID: none
} Ticket;

bool g_xn_pass_trace_on, g_xn_pass_trace_stages, g_xn_pass_trace_pipes;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;   // the file and the open tickets
static FILE *g_fp;
static Ticket *g_open;
uint32_t g_xn_pass_rec = 1;   // PASS_REC, live
static uint64_t g_first, g_count, g_ton, g_toff, g_inner;
static double g_slow_s;      // XNATIVE_PASS_TRACE_SLOW; 0: off
static Ticket *g_held;       // finished tickets of frames outside the blocks, until it is known whether a slow present lies near them
enum { HOLD_FRAMES = 8, KEEP = 64 };
static uint64_t g_keep[KEEP], g_now;   // frames to write, by f3d % KEEP; the newest 3D frame presented
static XnPassTraceHashes g_hashes;
static XnObserverId g_id;    // encode thread only, as is g_live
static bool g_live;          // the observer is admitting tickets (g_id set but not live: waiting for its last ones)

static double now_s(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9; }

static void trace_open(const char *path, const char *frames) {
  unsigned long long v[5] = {1, 0, 32, 32, 0};
  if (frames && *frames && (sscanf(frames, "%llu:%llu:%llu:%llu:%llu", &v[0], &v[1], &v[2], &v[3], &v[4]) < 4 || !v[2])) {
    fprintf(stderr, "[PASS_TRACE] off: XNATIVE_PASS_TRACE_FRAMES wants first:count:on:off[:inner], got '%s'\n", frames);
    return;
  }
  g_first = v[0]; g_count = v[1]; g_ton = v[2]; g_toff = v[3]; g_inner = v[4];
  g_fp = path && *path ? fopen(path, "w") : NULL;
  if (path && *path) fprintf(stderr, "[PASS_TRACE] %s %s\n", g_fp ? "to" : "off: cannot write", path);
  if (g_fp) setvbuf(g_fp, NULL, _IOFBF, 1u << 20);
  g_xn_pass_trace_on = g_fp != NULL;
}
__attribute__((constructor)) static void trace_init(void) {
  const char *path = getenv("XNATIVE_PASS_TRACE");
  if (path && *path) trace_open(path, getenv("XNATIVE_PASS_TRACE_FRAMES"));
  const char *slow = getenv("XNATIVE_PASS_TRACE_SLOW"), *pipes = getenv("XNATIVE_PASS_TRACE_PIPES");
  if (g_xn_pass_trace_on && slow && atof(slow) > 0.0) g_slow_s = atof(slow) * 1e-3;
  g_xn_pass_trace_pipes = g_xn_pass_trace_on && pipes && atoi(pipes) > 0;
}

// The pipelines of the pass being encoded on this thread.
enum { USES = 512 };
static __thread struct { uint32_t n; Use u[USES]; } t_use;
void xnPassTraceUse(uint32_t key32, uint32_t calls) {
  for (uint32_t i = t_use.n; i-- > 0;)   // the last ones first: draws come in runs
    if (t_use.u[i].key32 == key32) { t_use.u[i].calls += calls; return; }
  if (t_use.n < USES) t_use.u[t_use.n++] = (Use){0, key32, calls};
  else t_use.u[USES - 1].calls += calls;   // never seen; the sum stays right
}
static void ticket_free(Ticket *t) { if (t) { free(t->pass); free(t->cpu_us); free(t->use); free(t->time); free(t); } }

static void on_begin(void *ctx, const XnObsTicketBegin *b) {
  (void)ctx;
  t_use.n = 0;
  Ticket *t = calloc(1, sizeof *t);
  if (!t) return;   // its S line without a T line tells the reader that this ticket is missing
  t->ticket = b->ticket;
  t->mark = now_s();
  pthread_mutex_lock(&g_mu);
  t->next = g_open; g_open = t;
  pthread_mutex_unlock(&g_mu);
}
static Ticket *find_locked(uint64_t ticket, bool take) {
  for (Ticket **p = &g_open; *p; p = &(*p)->next)
    if ((*p)->ticket == ticket) { Ticket *t = *p; if (take) *p = t->next; return t; }
  return NULL;
}
static void on_pass(void *ctx, const XnObsPassEnd *e) {
  (void)ctx;
  pthread_mutex_lock(&g_mu);
  Ticket *t = find_locked(e->ticket, false);
  if (t && t->n == t->room) {
    const uint32_t room = t->room ? t->room * 2 : 32;
    XnObsPassEnd *grown = realloc(t->pass, room * sizeof *grown);
    float *us = grown ? realloc(t->cpu_us, room * sizeof *us) : NULL;
    if (grown) t->pass = grown;
    if (us) { t->cpu_us = us; t->room = room; }
  }
  if (t) {
    const double now = now_s();
    if (t->n < t->room && t_use.n) {
      const uint32_t want = t->nuse + t_use.n;
      if (want > t->room_use) {
        const uint32_t room = want * 2u;
        Use *grown = realloc(t->use, room * sizeof *grown);
        if (grown) { t->use = grown; t->room_use = room; }
      }
      if (want <= t->room_use) for (uint32_t i = 0; i < t_use.n; i++) { t->use[t->nuse] = t_use.u[i]; t->use[t->nuse++].pass = t->n; }
    }
    if (t->n < t->room) { t->cpu_us[t->n] = (float)((now - t->mark) * 1e6); t->pass[t->n++] = *e; }
    t->mark = now;
  }
  pthread_mutex_unlock(&g_mu);
  t_use.n = 0;
}
bool xnPassTraceWhat(uint64_t ticket, uint32_t pass_index, char *out, size_t max) {
  static const char *const kinds[] = {"render", "clear", "compute", "jobs", "blit", "clamp", "rt", "mfx", "present", "other"};
  bool found = false;
  pthread_mutex_lock(&g_mu);
  const Ticket *t = find_locked(ticket, false);
  for (uint32_t i = 0; t && i < t->n && !found; i++) {
    const XnObsPassEnd *p = &t->pass[i];
    if (p->pass_index != pass_index) continue;
    uint64_t gh[3] = {0}, alt[3] = {0};
    if (g_hashes && p->pipe_key32) (void)g_hashes(p->pipe_key32, gh);
    if (g_hashes && p->alt_pipe_key32) (void)g_hashes(p->alt_pipe_key32, alt);
    snprintf(out, max, "%s %ux%u, %u draws or jobs, %u with sizes from memory, groups %" PRIu64 ", largest %ux%ux%u, barriers %u, most used %016" PRIx64 " %016" PRIx64 " %016" PRIx64 ", then %016" PRIx64 " %016" PRIx64,
             kinds[p->kind < 10u ? p->kind : 9u], p->width, p->height, p->draws_or_disps, p->indirect_count, p->tg_total, p->max_grid[0], p->max_grid[1], p->max_grid[2], p->barriers, gh[0], gh[1], gh[2], alt[0], alt[2]);
    found = true;
  }
  pthread_mutex_unlock(&g_mu);
  return found;
}
static void on_end(void *ctx, const XnObsTicketEnd *e) {   // just before the commit
  (void)ctx;
  pthread_mutex_lock(&g_mu);
  Ticket *t = find_locked(e->ticket, false);
  if (t) t->commit = now_s();
  pthread_mutex_unlock(&g_mu);
}
static void pass_line(const XnObsPassEnd *p, const XnObsPassTime *pt) {
  static const char *const kinds[] = {"render", "clear", "compute", "jobs", "blit", "clamp", "rt", "mfx", "present", "other"};
  uint64_t gh[3] = {0}, alt[3] = {0};
  const bool guest = p->kind == XN_OBS_PASS_KIND_RENDER || p->kind == XN_OBS_PASS_KIND_COMPUTE;
  if (guest && g_hashes) {
    if (p->pipe_key32) (void)g_hashes(p->pipe_key32, gh);
    if (p->alt_pipe_key32) (void)g_hashes(p->alt_pipe_key32, alt);
  }
  fprintf(g_fp, "P\t%" PRIu64 "\t%u\t%s\t%.9f\t%.9f\t%u\t%u\t", p->ticket, p->pass_index, p->kind < 10u ? kinds[p->kind] : "other",
          pt->start_s, pt->end_s, p->width, p->height);
  for (uint32_t i = 0; i < p->rt_count && i < 4u; i++) fprintf(g_fp, "%u,", p->rt_fmt[i]);
  fprintf(g_fp, "/%u\t%u\t%u\t%" PRIu64 "\t%u\t%u\t%u\t%u%s\t%u\t%016" PRIx64 "\t%016" PRIx64 "\t%016" PRIx64 "\t%016" PRIx64 "\t%08x\n",
          p->ds_fmt, p->draws_or_disps, p->indirect_count, p->tg_total, p->max_grid[0], p->max_grid[1], p->max_grid[2],
          p->distinct_pipes, (p->flags & XN_OBS_PASS_PIPES_SATURATED) ? "+" : "", p->barriers, gh[0], gh[1], gh[2], alt[2], p->pipe_key32);
}
// The kinds of the block being timed, and of the one before it. Under g_mu. A block's frames follow each other; the next block is some frames later.
static struct { double ms[10]; uint64_t first, last; } g_kind;
static float g_kind_done[10];
static bool g_kind_any;
static void kind_add(uint64_t f3d, uint32_t kind, double ms) {
  if (g_kind.last && (f3d > g_kind.last + 1u || f3d >= g_kind.first + 32u)) {
    for (int i = 0; i < 10; i++) g_kind_done[i] = (float)(g_kind.ms[i] / (double)(g_kind.last - g_kind.first + 1u));
    g_kind_any = true;
    memset(&g_kind, 0, sizeof g_kind);
  }
  if (!g_kind.last) g_kind.first = f3d;
  if (f3d < g_kind.first) return;   // a late ticket of a frame before
  if (f3d > g_kind.last) g_kind.last = f3d;
  g_kind.ms[kind < 10u ? kind : 9u] += ms;
}
bool xnPassTraceKinds(float ms[10]) {
  pthread_mutex_lock(&g_mu);
  const bool any = g_kind_any;
  if (any) memcpy(ms, g_kind_done, sizeof g_kind_done);
  pthread_mutex_unlock(&g_mu);
  return any;
}
static void use_lines(const Ticket *t) {   // under g_mu, uses in the order of the passes
  for (uint32_t i = 0; i < t->nuse;) {
    const uint32_t pass = t->use[i].pass;
    fprintf(g_fp, "K\t%" PRIu64 "\t%u\t", t->ticket, t->pass[pass].pass_index);
    for (; i < t->nuse && t->use[i].pass == pass; i++) {
      uint64_t gh[3] = {0};
      if (g_hashes && t->use[i].key32) (void)g_hashes(t->use[i].key32, gh);
      if (t->pass[pass].kind == XN_OBS_PASS_KIND_RENDER) fprintf(g_fp, "%016" PRIx64 "+%016" PRIx64 ":%u ", gh[0], gh[1], t->use[i].calls);
      else fprintf(g_fp, "%016" PRIx64 ":%u ", gh[2], t->use[i].calls);
    }
    fputc('\n', g_fp);
  }
}
static void ticket_lines(const Ticket *t) {   // under g_mu
  for (uint32_t i = 0; i < t->n; i++) {
    fprintf(g_fp, "E\t%" PRIu64 "\t%u\t%.1f\n", t->ticket, t->pass[i].pass_index, (double)t->cpu_us[i]);
    if (t->time[i].flags & XN_OBS_TIME_VALID) pass_line(&t->pass[i], &t->time[i]);
  }
  if (t->nuse) use_lines(t);
  fprintf(g_fp, "T\t%" PRIu64 "\t%" PRIu64 "\t%u\t%.9f\t%.9f\t%.9f\t%u\t%u\n", t->ticket, t->f3d, t->queue, t->commit, t->start, t->end, t->npasses, t->lost);
}
static bool in_block(uint64_t f3d) { return f3d >= g_first && (!g_count || f3d < g_first + g_count) && (f3d - g_first) % (g_ton + g_toff) < g_ton; }
// Writes or drops the held tickets that are old enough. Under g_mu.
static void held_settle(bool all) {
  for (Ticket **p = &g_held; *p;) {
    Ticket *t = *p;
    if (!all && t->f3d + HOLD_FRAMES > g_now) { p = &t->next; continue; }
    if (g_fp && g_keep[t->f3d % KEEP] == t->f3d) ticket_lines(t);
    *p = t->next;
    ticket_free(t);
  }
}
static void on_done(void *ctx, const XnObsTicketDone *d) {
  (void)ctx;
  pthread_mutex_lock(&g_mu);
  Ticket *t = find_locked(d->ticket, true);
  pthread_mutex_unlock(&g_mu);
  if (!t) return;
  const bool good = !(d->flags & XN_OBS_DONE_FAILED) && (d->flags & XN_OBS_DONE_GPU_SPAN_VALID);
  if (!good || !(t->time = calloc(t->n ? t->n : 1u, sizeof *t->time))) { ticket_free(t); return; }
  uint32_t at = 0u;
  t->f3d = d->frame_3d; t->queue = d->hw_queue; t->npasses = d->npasses; t->start = d->gpu_start_s; t->end = d->gpu_end_s;
  t->lost = d->npasses > t->n ? d->npasses - t->n : 0u;
  for (uint32_t i = 0; i < t->n; i++) {
    // Times come in pass order, but a pass may have none.
    const XnObsPassTime *pt = NULL;
    for (uint32_t k = 0; k < d->npass_times && !pt; k++) {
      const XnObsPassTime *q = xnObsPassTimeAt(d, (at + k) % d->npass_times);
      if (q && q->pass_index == t->pass[i].pass_index) { pt = q; at += k + 1u; }
    }
    if (pt && (pt->flags & XN_OBS_TIME_VALID)) t->time[i] = *pt;
    else { t->time[i].flags = 0; t->lost++; }
  }
  pthread_mutex_lock(&g_mu);
  for (uint32_t i = 0; i < t->n; i++)
    if (t->time[i].flags & XN_OBS_TIME_VALID) kind_add(t->f3d, t->pass[i].kind, (t->time[i].end_s - t->time[i].start_s) * 1e3);
  if (g_slow_s > 0.0 && !in_block(t->f3d)) { t->next = g_held; g_held = t; t = NULL; }
  else if (g_fp) ticket_lines(t);
  pthread_mutex_unlock(&g_mu);
  ticket_free(t);
}

static void block_line(const char *what, uint64_t f3d) {
  pthread_mutex_lock(&g_mu);
  if (g_fp) fprintf(g_fp, "B\t%s\t%" PRIu64 "\t%.9f\n", what, f3d, now_s());
  pthread_mutex_unlock(&g_mu);
}
void xnPassTraceTick(XnObserverHub *hub, uint64_t f3d, XnPassTraceHashes hashes) {
  if (!g_xn_pass_trace_on || !hub) return;
  const bool want = __atomic_load_n(&g_xn_pass_rec, __ATOMIC_RELAXED) && (g_slow_s > 0.0 ? f3d >= g_first : in_block(f3d));
  g_xn_pass_trace_stages = want && g_inner && ((f3d - g_first) / g_inner) % 2 == 0;
  if (g_id && !(want && g_live)) {
    if (g_live) { g_live = false; block_line("off", f3d); }
    if (xnObserverHubTryRemove(hub, g_id)) g_id = 0;   // never waits: asked again at the next ticket
  }
  if (want && !g_id) {
    g_hashes = hashes;
    const XnObserver o = {.struct_size = sizeof o, .abi_version = XN_OBSERVER_ABI_VERSION, .caps = XN_OBS_CAP_TIMESTAMPS,
                          .name = "xn.pass_trace", .ticket_begin = on_begin, .pass_end = on_pass, .ticket_end = on_end,
                          .ticket_completed = on_done};
    g_id = xnObserverHubAdd(hub, &o, NULL);
    if (g_id) { g_live = true; block_line("on", f3d); }
  }
}
void xnPassTraceFrame(uint64_t present, uint64_t f3d, uint64_t draws) {
  if (!g_xn_pass_trace_on) return;
  pthread_mutex_lock(&g_mu);
  if (g_fp) {
    const double now = now_s();
    if (g_slow_s > 0.0) {
      static double last;
      // a present carries the count of finished 3D frames: the command buffers of the frame it ends carry f3d - 1
      if (draws >= 50u && last > 0.0 && now - last >= g_slow_s) for (uint64_t k = f3d > 4u ? f3d - 4u : 0u; k <= f3d; k++) g_keep[k % KEEP] = k;
      last = now; g_now = f3d;
      held_settle(false);
    }
    fprintf(g_fp, "F\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%.9f\n", present, f3d, draws, now);
    fflush(g_fp);
  }
  pthread_mutex_unlock(&g_mu);
}
void xnPassTraceSpan(const char *what, uint64_t ticket, double start_s, double end_s) {
  if (!g_xn_pass_trace_on || !(start_s > 0.0 && end_s > start_s)) return;
  pthread_mutex_lock(&g_mu);
  if (g_fp) fprintf(g_fp, "S\t%s\t%" PRIu64 "\t%.9f\t%.9f\n", what, ticket, start_s, end_s);
  pthread_mutex_unlock(&g_mu);
}
void xnPassTraceTicket(uint64_t ticket, double start_s, double end_s, const XnPassTraceHand *h) {
  if (!g_xn_pass_trace_on || !(start_s > 0.0 && end_s > start_s)) return;
  pthread_mutex_lock(&g_mu);
  if (g_fp) fprintf(g_fp, "S\tticket\t%" PRIu64 "\t%.9f\t%.9f\t%.9f\t%u\t%" PRIu64 "\t%.9f\t%.9f\t%.9f\n", ticket, start_s, end_s, (double)h->commit_ns * 1e-9, h->queue,
                    h->f3d, (double)h->arrived_ns * 1e-9, (double)h->encoding_ns * 1e-9, (double)h->asleep_ns * 1e-9);
  pthread_mutex_unlock(&g_mu);
}
void xnPassTraceStages(uint64_t ticket, uint32_t pass_index, double geometry_end, double pixel_start, uint32_t mesh_draws) {
  pthread_mutex_lock(&g_mu);
  if (g_fp) fprintf(g_fp, "G\t%" PRIu64 "\t%u\t%.9f\t%.9f\t%u\n", ticket, pass_index, geometry_end, pixel_start, mesh_draws);
  pthread_mutex_unlock(&g_mu);
}
static uint64_t thread_no(void) {   // under g_mu
  static __thread uint64_t me;
  if (!me) {
    char name[64] = "";
    (void)pthread_threadid_np(NULL, &me);
    (void)pthread_getname_np(pthread_self(), name, sizeof name);
    fprintf(g_fp, "N\t%" PRIu64 "\t%s\n", me, name[0] ? name : "?");
  }
  return me;
}
enum { NOTE_NS = 50000, CALLS_NS = 1000000 };
void xnPassTraceNote(const char *what, uint32_t arg, uint64_t t0, uint64_t t1) {
  if (t1 < t0 + NOTE_NS) return;
  pthread_mutex_lock(&g_mu);
  if (g_fp) { const uint64_t me = thread_no(); fprintf(g_fp, "X\t%" PRIu64 "\t%s\t%u\t%.9f\t%.9f\n", me, what, arg, (double)t0 * 1e-9, (double)t1 * 1e-9); }
  pthread_mutex_unlock(&g_mu);
}
void xnPassTraceCall(const char *what, uint32_t slot, int always, uint64_t t0, uint64_t t1) {
  static __thread uint64_t from, in, n, cpu;
  if (!from) { from = t0; cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }
  in += t1 - t0; n++;
  const int note = always || t1 >= t0 + NOTE_NS, flush = t1 >= from + CALLS_NS;
  if (!note && !flush) return;
  const uint64_t c = flush ? clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) : cpu;
  pthread_mutex_lock(&g_mu);
  if (g_fp) {
    const uint64_t me = thread_no();
    if (note) fprintf(g_fp, "X\t%" PRIu64 "\t%s\t%u\t%.9f\t%.9f\n", me, what, slot, (double)t0 * 1e-9, (double)t1 * 1e-9);
    if (flush) fprintf(g_fp, "C\t%" PRIu64 "\t%.9f\t%.9f\t%.9f\t%" PRIu64 "\t%.9f\n", me, (double)from * 1e-9, (double)t1 * 1e-9, (double)in * 1e-9, n, (double)(c - cpu) * 1e-9);
  }
  pthread_mutex_unlock(&g_mu);
  if (flush) { from = t1; in = n = 0; cpu = c; }
}
void xnPassTraceSupply(uint64_t ticket, uint64_t arrived, uint64_t encoding, uint64_t asleep) {
  pthread_mutex_lock(&g_mu);
  if (g_fp) fprintf(g_fp, "U\t%" PRIu64 "\t%.9f\t%.9f\t%.9f\n", ticket, (double)arrived * 1e-9, (double)encoding * 1e-9, (double)asleep * 1e-9);
  pthread_mutex_unlock(&g_mu);
}
void xnPassTraceMaps(uint64_t t0, uint64_t t1, uint32_t pages, const char *runs) {
  pthread_mutex_lock(&g_mu);
  if (g_fp) fprintf(g_fp, "M\t%.9f\t%.9f\t%u\t%s\n", (double)t0 * 1e-9, (double)t1 * 1e-9, pages, runs);
  pthread_mutex_unlock(&g_mu);
}
void xnPassTraceTestOpen(const char *path, const char *frames) {
  pthread_mutex_lock(&g_mu);
  held_settle(true);
  if (g_fp) fclose(g_fp);
  g_slow_s = 0.0; g_now = 0; g_xn_pass_trace_pipes = false; memset(g_keep, 0, sizeof g_keep);
  g_fp = NULL; g_id = 0; g_live = false; g_xn_pass_trace_on = g_xn_pass_trace_stages = false;
  if (path && *path) trace_open(path, frames);
  pthread_mutex_unlock(&g_mu);
}
void xnPassTraceTestMore(double slow_ms, bool pipes) { g_slow_s = slow_ms * 1e-3; g_xn_pass_trace_pipes = pipes; }
