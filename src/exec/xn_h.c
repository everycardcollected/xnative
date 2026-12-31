// xn_h.c: compares guest memory with the textures that claim to hold it (include/xn_h.h).
// A mismatch is first a suspect (counted h1/h2/h3/h0 by its class at first sight). The suspect's part is probed again at the next sample:
// still mismatching with the same change counter (no engine state change in between) = confirmed (conf_*); agreeing, or with the counter
// moved = cleared (transient: an in-flight GPU write the engine records or settles later, or a probe that ran between another queue's
// write and its record). The probe runs on MAINT, which is not ordered against the title queues, so only confirmed violations count.
#include "xn_h.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_CAND = 1024, MAX_PARTS = 4096, MAX_JOBS = 256, MAX_DETAIL = 48, HIST_BITS = 16, MAX_SEEDED = 4096 };
enum { CLS_RECHECK = 0, CLS_SETTLED = 1, CLS_WRITTEN = 2, CLS_ROUND = 3, NCAND = 3 };
enum { V_H1 = 0, V_H2 = 1, V_H3 = 2, V_H0 = 3 };
static const char *const kClass[4] = {"H1 stale guest after a GPU write", "H2 missed import", "H3 mismatch right after a copy",
                                      "H0 unattributed"};
static const char *const kCand[7] = {"recheck", "settled", "written", "round", "inlane_use", "inlane_up", "inlane_wb"};

typedef struct {
  uint32_t handle;
  uint8_t retries;
  uint64_t lo, hi;
} CandEnt;

typedef struct {               // a part's images at its last agreeing sample
  uint64_t key, hg, ht;
} Hist;

typedef struct {               // a suspect: a part's first mismatch, waiting for its re-probe
  uint64_t key, seq, fno;
  uint8_t cls;
} Sus;

struct XnH;
typedef struct Probe {
  struct Probe *next;
  struct XnH *h;
  uint64_t ticket;             // 0 until committed; ~0: refused
  int committed;
  uint32_t handle, cls, nparts, njobs;
  uint64_t ring_hi;            // end of the ring bytes it holds (FIFO order)
  uint64_t fno;                // the frame that queued it
  XnHPart *parts;
  GpuConvertJob *jobs;
  XnHDst *dst;
  char pre_exec[256];          // diagnostic: exec state before t_h_jobs runs
  uint8_t left_out[MAX_JOBS];   // per job: the texture had not got that level, so there is nothing to compare
} Probe;

struct XnH {
  XnHConfig cfg;
  XnHClaims cl;
  XnHExec ex;
  uint8_t *ring;
  uint64_t ring_head, ring_tail;          // monotonic byte counters (alloc at head, free at tail)
  pthread_mutex_t mu, smu;                 // smu: one sampler at a time (present, label release)
  pthread_cond_t cv;
  pthread_t th;
  int stop, has_thread;
  Probe *q_head, *q_tail;                  // FIFO of submitted probes
  uint32_t nqueued;
  CandEnt cand[NCAND][MAX_CAND];
  uint32_t ncand[NCAND];   // candidates by class (recheck, settled, written), deduped
  uint32_t rr_after;                       // round robin position
  uint64_t rng;                            // run start inside a twin's claimed parts
  uint64_t frame_bytes;                    // span bytes queued in the current frame (Present)
  uint32_t frame_twins;
  uint64_t frame_inlane_bytes;             // span bytes queued in-lane during the frame
  uint32_t frame_inlane_twins;
  int frame_ring_full;
  uint64_t fno;
  XnHTotals tot, cur;                      // all, and since the last frame line
  Hist hist[1u << HIST_BITS];
  Sus sus[1u << HIST_BITS];
  uint32_t ndetail, nconf_detail, nconf_inlane_detail;
  uint32_t conf_handles[MAX_DETAIL];
  uint32_t conf_handle_cnt[MAX_DETAIL];
  uint32_t nconf_handles;
};

static XnH *g_h;   // set once after the exec exists, cleared before it drains
XnH *xnHGlobal(void) { return __atomic_load_n(&g_h, __ATOMIC_ACQUIRE); }
void xnHSetGlobal(XnH *h) { __atomic_store_n(&g_h, h, __ATOMIC_RELEASE); }

// Tests can drop every Nth write-back or upload.
static pthread_mutex_t g_seed_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_seed_kind = -1;
static uint64_t g_seed_every, g_seed_n;
typedef struct {
  uint32_t handle;
  uint64_t lo, hi, drop_fno;
  uint32_t re_kept;
  uint8_t kind, sampled, sampled_nz, caught, confirmed, sampled_active_nz, caught_active, logged_miss;
} Seeded;   // handle-exact dropped job
static Seeded g_seeded[MAX_SEEDED];
static uint32_t g_nseeded, g_seed_drop_logs, g_seed_miss_logs;
static int g_seed_active;   // Read without locking when fault injection is disabled.

void xnHSeedConfigure(const char *v) {
  pthread_mutex_lock(&g_seed_mu);
  g_seed_kind = -1;
  g_seed_every = 0;
  g_seed_n = 0;
  g_nseeded = 0;
  g_seed_drop_logs = 0;
  g_seed_miss_logs = 0;
  int active = 0;
  if (v && (!strncmp(v, "wb:", 3) || !strncmp(v, "up:", 3))) {
    g_seed_kind = v[0] == 'w' ? XN_H_SEED_WB : XN_H_SEED_UP;
    g_seed_every = strtoull(v + 3, NULL, 0);
    if (g_seed_every) active = 1;
  }
  __atomic_store_n(&g_seed_active, active, __ATOMIC_RELEASE);
  pthread_mutex_unlock(&g_seed_mu);
}

int xnHSeedDrop(int kind, uint32_t handle, uint64_t va, uint64_t bytes) {
  if (!__atomic_load_n(&g_seed_active, __ATOMIC_ACQUIRE)) return 0;
  XnH *h = xnHGlobal();
  uint64_t fno = h ? h->fno : 0;
  pthread_mutex_lock(&g_seed_mu);
  int drop = 0;
  if (g_seed_kind == kind && g_seed_every && ++g_seed_n % g_seed_every == 0) {
    drop = 1;
    g_seeded[g_nseeded % MAX_SEEDED] = (Seeded){handle, va, va + bytes, fno, 0, (uint8_t)kind, 0, 0, 0, 0, 0, 0, 0};
    g_nseeded++;
    if (kind == XN_H_SEED_WB && g_seed_drop_logs < 24) {
      g_seed_drop_logs++;
      fprintf(stderr, "H SEED-DROP kind=wb tag=%u fno=%llu handle=%u va=0x%llx (+%llu)\n",
              0u, (unsigned long long)fno, handle, (unsigned long long)va, (unsigned long long)bytes);
    }
  }
  pthread_mutex_unlock(&g_seed_mu);
  return drop;
}

void xnHSeedNoteKept(int kind, uint32_t handle, uint64_t va, uint64_t bytes) {
  if (!__atomic_load_n(&g_seed_active, __ATOMIC_ACQUIRE)) return;
  pthread_mutex_lock(&g_seed_mu);
  if (g_seed_kind == kind && g_nseeded) {
    uint64_t hi = va + bytes;
    uint32_t n = g_nseeded < MAX_SEEDED ? g_nseeded : MAX_SEEDED;
    for (uint32_t k = 0; k < n; k++)
      if (g_seeded[k].handle == handle && g_seeded[k].lo < hi && va < g_seeded[k].hi)
        g_seeded[k].re_kept++;
  }
  pthread_mutex_unlock(&g_seed_mu);
}

// A compared (not raced) part on `handle` over guest [lo, hi): match strictly by exact handle + overlapping VA range.
static int seeded_note_ex(XnH *h, const Probe *p, const XnHPart *pt, uint32_t handle, uint64_t lo, uint64_t hi,
                          int nonzero, int violation, int confirmed, const uint8_t *g0, uint64_t g0_len) {
  int log_miss = 0;
  Seeded snap = {0};
  pthread_mutex_lock(&g_seed_mu);
  int hit = 0;
  uint32_t n = g_nseeded < MAX_SEEDED ? g_nseeded : MAX_SEEDED;
  for (uint32_t k = 0; k < n; k++)
    if (g_seeded[k].handle == handle && g_seeded[k].lo < hi && lo < g_seeded[k].hi) {
      hit = 1;
      g_seeded[k].sampled = 1;
      if (nonzero) g_seeded[k].sampled_nz = 1;
      if (violation) g_seeded[k].caught = 1;
      if (confirmed) g_seeded[k].confirmed = 1;
      if (g_seeded[k].re_kept == 0) {
        if (nonzero) g_seeded[k].sampled_active_nz = 1;
        if (violation) g_seeded[k].caught_active = 1;
      }
      if (!log_miss && g_seeded[k].re_kept == 0 && nonzero && !violation && !g_seeded[k].caught && !g_seeded[k].logged_miss && g_seed_miss_logs < 24) {
        g_seeded[k].logged_miss = 1;
        g_seed_miss_logs++;
        snap = g_seeded[k];
        log_miss = 1;
      }
    }
  pthread_mutex_unlock(&g_seed_mu);
  if (log_miss && h && p && pt) {
    char desc[512] = "";
    if (h->cl.describe) h->cl.describe(h->cl.ctx, handle, pt->page, desc, sizeof desc);
    char hex[64] = "";
    size_t pos = 0;
    uint64_t hn = g0 && g0_len ? (g0_len < 16 ? g0_len : 16) : 0;
    for (uint64_t i = 0; i < hn && pos + 4 < sizeof hex; i++)
      pos += (size_t)snprintf(hex + pos, sizeof hex - pos, "%s%02x", i ? " " : "", g0[i]);
    fprintf(stderr,
            "H SEED-MISS kind=%s tag=%u handle=%u drop_f=%llu probe_f=%llu cand=%s re_kept=%u drop=[0x%llx..0x%llx) part=[0x%llx..0x%llx) pg=%u p%u G0=[%s] | %s\n",
            snap.kind == XN_H_SEED_WB ? "wb" : "up", 0u, handle,
            (unsigned long long)snap.drop_fno, (unsigned long long)p->fno, kCand[p->cls], snap.re_kept,
            (unsigned long long)snap.lo, (unsigned long long)snap.hi,
            (unsigned long long)lo, (unsigned long long)hi, pt->page, pt->part, hex, desc);
  }
  return hit;
}

void xnHSeedStatsEx(uint32_t *dropped, uint32_t *sampled, uint32_t *sampled_nz, uint32_t *caught, uint32_t *confirmed) {
  pthread_mutex_lock(&g_seed_mu);
  uint32_t n = g_nseeded < MAX_SEEDED ? g_nseeded : MAX_SEEDED, s = 0, snz = 0, c = 0, cf = 0;
  for (uint32_t k = 0; k < n; k++) {
    s += g_seeded[k].sampled;
    snz += g_seeded[k].sampled_nz;
    c += g_seeded[k].caught;
    cf += g_seeded[k].confirmed;
  }
  if (dropped) *dropped = g_nseeded;
  if (sampled) *sampled = s;
  if (sampled_nz) *sampled_nz = snz;
  if (caught) *caught = c;
  if (confirmed) *confirmed = cf;
  pthread_mutex_unlock(&g_seed_mu);
}

static uint64_t hash_bytes(const uint8_t *p, uint64_t n, uint64_t h) {
  uint64_t i = 0;
  for (; i + 8 <= n; i += 8) {
    uint64_t w;
    memcpy(&w, p + i, 8);
    h ^= w;
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ull;
  }
  for (; i < n; i++) {
    h ^= (uint64_t)p[i] + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
  }
  return h ^ (h >> 31);
}

static uint64_t part_key(uint32_t handle, uint32_t slot, uint8_t part) {
  uint64_t k = ((uint64_t)handle << 32 | (uint64_t)slot << 2 | part) * 0x9e3779b97f4a7c15ull;
  return k ? k : 1;
}

static uint32_t slot_of(uint64_t key) { return (uint32_t)((key >> (64 - HIST_BITS)) & ((1u << HIST_BITS) - 1)); }
static Hist *hist_at(XnH *h, uint64_t key) { return &h->hist[slot_of(key)]; }
static Sus *sus_at(XnH *h, uint64_t key) { return &h->sus[slot_of(key)]; }
static void sus_set(XnH *h, Sus *s, Sus v) { pthread_mutex_lock(&h->mu); *s = v; pthread_mutex_unlock(&h->mu); }

// The compare thread.
static void hex_line(const char *tag, uint64_t base_off, const uint8_t *buf, uint64_t n) {
  char line[256];
  size_t pos = (size_t)snprintf(line, sizeof line, "  %s @+0x%llx (%lluB):", tag, (unsigned long long)base_off, (unsigned long long)n);
  for (uint64_t i = 0; i < n && pos + 4 < sizeof line; i++)
    pos += (size_t)snprintf(line + pos, sizeof line - pos, " %02x", buf[i]);
  fprintf(stderr, "%s\n", line);
}

static int allow_conf_detail(XnH *h, uint32_t handle, int inlane) {
  if (inlane) {
    if (h->nconf_inlane_detail >= 16) return 0;
    h->nconf_inlane_detail++;
    return 1;
  }
  if (h->nconf_detail >= MAX_DETAIL) return 0;
  for (uint32_t i = 0; i < h->nconf_handles; i++) {
    if (h->conf_handles[i] == handle) {
      if (h->conf_handle_cnt[i] >= 2) return 0;
      h->conf_handle_cnt[i]++;
      h->nconf_detail++;
      return 1;
    }
  }
  if (h->nconf_handles < MAX_DETAIL) {
    h->conf_handles[h->nconf_handles] = handle;
    h->conf_handle_cnt[h->nconf_handles] = 1;
    h->nconf_handles++;
  }
  h->nconf_detail++;
  return 1;
}

static void detail(XnH *h, const char *what, const char *cls, const Probe *p, const XnHPart *pt, uint64_t va, uint64_t diff,
                   uint64_t first_fno, int dump_bytes) {
  char desc[768] = "";
  if (h->cl.describe) h->cl.describe(h->cl.ctx, p->handle, pt->page, desc, sizeof desc);
  const uint64_t lo = pt->stor_va + pt->lo, hi = pt->stor_va + pt->hi;
  const uint32_t ds = h->cl.ds_hits ? h->cl.ds_hits(h->cl.ctx, lo, hi - lo) : 0;
  fprintf(stderr,
          "H violation %s %s: frame %llu (first seen %llu) cand %s handle %u page %u slot %u part %u va 0x%llx (+%llu): first "
          "difference at +0x%llx, %llu bytes differ ds_hits=%u | %s\n",
          what, cls, (unsigned long long)p->fno, (unsigned long long)first_fno, kCand[p->cls], p->handle, pt->page, pt->slot, pt->part,
          (unsigned long long)lo, (unsigned long long)(hi - lo),
          (unsigned long long)(va - lo), (unsigned long long)diff, ds, desc);
  if (!dump_bytes) return;
  char post_exec[256] = "";
  if (h->ex.inspect) h->ex.inspect(h->ex.ctx, p->handle, post_exec, sizeof post_exec);
  fprintf(stderr, "  exec pre=[%s] post=[%s]\n", p->pre_exec, post_exec);
  if (h->cl.inspect_mem) {
    char mem_desc[512] = "";
    h->cl.inspect_mem(h->cl.ctx, pt->page, pt->part, lo, mem_desc, sizeof mem_desc);
    fprintf(stderr, "  mem=[%s]\n", mem_desc);
  }
  uint64_t g_nz = 0, t_nz = 0, g_fnz = ~0ull, t_fnz = ~0ull;
  int dumped = 0;
  for (uint32_t j = 0; j < p->njobs; j++) {
    const GpuConvertJob *jb = &p->jobs[j];
    const uint64_t a = lo > jb->va ? lo : jb->va, b = hi < jb->va + jb->bytes ? hi : jb->va + jb->bytes;
    if (a >= b) continue;
    const uint8_t *gb = h->ring + p->dst[j].before_off + (a - jb->va), *tb = h->ring + p->dst[j].after_off + (a - jb->va);
    const uint64_t len = b - a;
    for (uint64_t i = 0; i < len; i++) {
      if (gb[i]) { g_nz++; if (g_fnz == ~0ull) g_fnz = (a - lo) + i; }
      if (tb[i]) { t_nz++; if (t_fnz == ~0ull) t_fnz = (a - lo) + i; }
    }
    if (!dumped && va >= a && va < b) {
      dumped = 1;
      fprintf(stderr,
              "  job[%u/%u] va=0x%llx (+%llu) lvl=%u sl=%u k=%u p=[0x%x,%u,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x]\n",
              j, p->njobs, (unsigned long long)jb->va, (unsigned long long)jb->bytes, jb->level, jb->slice, jb->kernel,
              jb->param[0], jb->param[1], jb->param[2], jb->param[3], jb->param[4], jb->param[5], jb->param[6], jb->param[7]);
      const uint64_t n0 = len < 32 ? len : 32;
      hex_line("G0", a - lo, gb, n0);
      hex_line("T0", a - lo, tb, n0);
      const uint64_t rel = va - a;
      const uint64_t f0 = rel >= 16 ? ((rel - 16) & ~15ull) : 0;
      const uint64_t nf = (len - f0) < 48 ? (len - f0) : 48;
      if (f0 > 0 || nf > n0) {
        hex_line("GF", (a - lo) + f0, gb + f0, nf);
        hex_line("TF", (a - lo) + f0, tb + f0, nf);
      }
    }
  }
  fprintf(stderr, "  nz: guest=%llu (first=+0x%llx) twin=%llu (first=+0x%llx) span=%llu\n",
          (unsigned long long)g_nz, (unsigned long long)(g_fnz == ~0ull ? 0 : g_fnz),
          (unsigned long long)t_nz, (unsigned long long)(t_fnz == ~0ull ? 0 : t_fnz),
          (unsigned long long)(hi - lo));
}

static void add_totals(XnHTotals *t, const XnHTotals *d) {
  t->parts += d->parts; t->bytes += d->bytes; t->h1 += d->h1; t->h2 += d->h2; t->h3 += d->h3; t->h0 += d->h0;
  t->raced += d->raced; t->unchecked += d->unchecked; t->refused += d->refused; t->seeded_hits += d->seeded_hits; t->agree += d->agree;
  t->conf_h1 += d->conf_h1; t->conf_h2 += d->conf_h2; t->conf_h3 += d->conf_h3; t->conf_h0 += d->conf_h0;
  t->cleared_seq += d->cleared_seq; t->cleared_agree += d->cleared_agree;
  t->inlane_probes += d->inlane_probes; t->inlane_viol += d->inlane_viol; t->bg_viol += d->bg_viol; t->nan_canon += d->nan_canon;
}

// Apple GPUs canonicalize NaN when they write MTLPixelFormatRG11B10Float (DXGI 26): R (11b): exp==31 && mant!=0 -> 0x7e0; G (11b):
// exp==31 && mant!=0 -> 0x7e0; B (10b): exp==31 && mant!=0 -> 0x3f0. Every other channel value must be bit-identical.
static inline int rg11b10f_nan_canon_eq(uint32_t g, uint32_t t) {
  if (g == t) return 1;
  uint32_t gr = g & 0x7ffu, tr = t & 0x7ffu;
  if (gr != tr && !(gr > 0x7c0u && tr == 0x7e0u)) return 0;
  uint32_t gg = (g >> 11) & 0x7ffu, tg = (t >> 11) & 0x7ffu;
  if (gg != tg && !(gg > 0x7c0u && tg == 0x7e0u)) return 0;
  uint32_t gb = (g >> 22) & 0x3ffu, tb = (t >> 22) & 0x3ffu;
  if (gb != tb && !(gb > 0x3e0u && tb == 0x3f0u)) return 0;
  return 1;
}

static void compare(XnH *h, Probe *p) {
  XnHTotals d = {0};
  uint32_t recheck[64], nrecheck = 0;
  const int inlane = p->cls >= XN_H_CLS_USE;
  if (p->ticket == ~0ull) { d.refused = 1; goto out; }
  for (uint32_t k = 0; k < p->nparts; k++) {
    const XnHPart *pt = &p->parts[k];
    const uint64_t lo = pt->stor_va + pt->lo, hi = pt->stor_va + pt->hi;
    uint64_t hg = 0x243f6a8885a308d3ull, ht = hg, first = 0, ndiff = 0, covered = 0;
    const uint8_t *first_gb = NULL;
    uint64_t first_gblen = 0;
    int any_nz = 0, left_out = 0;
    for (uint32_t j = 0; j < p->njobs; j++) {
      const GpuConvertJob *jb = &p->jobs[j];
      const uint64_t a = lo > jb->va ? lo : jb->va, b = hi < jb->va + jb->bytes ? hi : jb->va + jb->bytes;
      if (a >= b) continue;
      if (p->left_out[j]) { left_out = 1; continue; }
      const uint8_t *gb = h->ring + p->dst[j].before_off + (a - jb->va), *tb = h->ring + p->dst[j].after_off + (a - jb->va);
      if (!first_gb) { first_gb = gb; first_gblen = b - a; }
      hg = hash_bytes(gb, b - a, hg);
      ht = hash_bytes(tb, b - a, ht);
      covered += b - a;
      if (!any_nz) {
        for (uint64_t i = 0; i < b - a; i++) if (gb[i] | tb[i]) { any_nz = 1; break; }
      }
      if (memcmp(gb, tb, b - a)) {
        if (pt->fmt == 26u && ((a & 3ull) == 0) && (((b - a) & 3ull) == 0)) {
          uint64_t nwords = (b - a) >> 2;
          for (uint64_t w = 0; w < nwords; w++) {
            uint32_t gw, tw;
            memcpy(&gw, gb + w * 4u, 4);
            memcpy(&tw, tb + w * 4u, 4);
            if (gw == tw) continue;
            if (rg11b10f_nan_canon_eq(gw, tw)) {
              d.nan_canon++;
              continue;
            }
            for (uint64_t bi = 0; bi < 4u; bi++)
              if (gb[w * 4u + bi] != tb[w * 4u + bi]) { if (!ndiff++) first = a + w * 4u + bi; }
          }
        } else {
          for (uint64_t i = 0; i < b - a; i++)
            if (gb[i] != tb[i]) { if (!ndiff++) first = a + i; }
        }
      }
    }
    d.unchecked += (uint64_t)left_out;   // its other levels are compared all the same
    if (!covered) continue;
    // The race filter: anything the claim depends on changed since the claim was read.
    if (h->cl.seq_now(h->cl.ctx, p->handle, pt->slot) != pt->seq) { d.raced++; continue; }
    d.parts++;
    d.bytes += covered;
    const uint64_t key = part_key(p->handle, pt->slot, pt->part);
    Hist *e = hist_at(h, key);
    if (inlane) {
      // In-lane probe: ordered on the exact queue after copy / before use (no cross-queue race).
      if (seeded_note_ex(h, p, pt, p->handle, lo, hi, any_nz, ndiff != 0, ndiff != 0, first_gb, first_gblen) && ndiff) d.seeded_hits++;
      if (!ndiff) {
        d.agree++;
        *e = (Hist){key, hg, ht};
        continue;
      }
      const int known = e->key == key;
      uint8_t c;
      if (known && e->ht != ht && e->hg == hg) c = V_H1;
      else if (known && e->hg != hg && e->ht == ht) c = V_H2;
      else if (p->cls == XN_H_CLS_UPLOAD || p->cls == XN_H_CLS_WB) c = V_H3;
      else c = V_H0;
      if (c == V_H1) { d.h1++; d.conf_h1++; }
      else if (c == V_H2) { d.h2++; d.conf_h2++; }
      else if (c == V_H3) { d.h3++; d.conf_h3++; }
      else { d.h0++; d.conf_h0++; }
      d.inlane_viol++;
      if (allow_conf_detail(h, p->handle, 1)) { detail(h, "CONFIRMED", kClass[c], p, pt, first, ndiff, p->fno, 1); }
      continue;
    }
    Sus *s = sus_at(h, key);
    pthread_mutex_lock(&h->mu);   // the sampler reads the suspect table (rechecks)
    Sus sv = *s;
    pthread_mutex_unlock(&h->mu);
    // A suspect's re-probe.
    if (sv.key == key) {
      if (sv.seq != pt->seq) { d.cleared_seq++; sus_set(h, s, (Sus){0}); }        // the engine changed the slot: transient
      else if (!ndiff) { d.cleared_agree++; sus_set(h, s, (Sus){0}); }            // agrees now, no engine change: transient
      else {                                                         // same claim, still wrong: confirmed
        const uint8_t c = sv.cls;
        if (c == V_H1) d.conf_h1++; else if (c == V_H2) d.conf_h2++; else if (c == V_H3) d.conf_h3++; else d.conf_h0++;
        d.bg_viol++;
        if (seeded_note_ex(h, p, pt, p->handle, lo, hi, any_nz, 1, 1, first_gb, first_gblen)) d.seeded_hits++;
        if (allow_conf_detail(h, p->handle, 0)) { detail(h, "CONFIRMED", kClass[c], p, pt, first, ndiff, sv.fno, 1); }
        sus_set(h, s, (Sus){0});
        continue;
      }
    }
    if (seeded_note_ex(h, p, pt, p->handle, lo, hi, any_nz, ndiff != 0, 0, first_gb, first_gblen) && ndiff) d.seeded_hits++;
    if (!ndiff) {
      d.agree++;
      *e = (Hist){key, hg, ht};
      continue;
    }
    const int known = e->key == key;
    uint8_t c;
    if (known && e->ht != ht && e->hg == hg) c = V_H1;
    else if (known && e->hg != hg && e->ht == ht) c = V_H2;
    else if (!known && p->cls == CLS_SETTLED) c = V_H3;
    else c = V_H0;
    if (c == V_H1) d.h1++; else if (c == V_H2) d.h2++; else if (c == V_H3) d.h3++; else d.h0++;
    sus_set(h, s, (Sus){key, pt->seq, p->fno, c});
    if (nrecheck < 64 && (!nrecheck || recheck[nrecheck - 1] != p->handle)) recheck[nrecheck++] = p->handle;
    if (h->ndetail < MAX_DETAIL) { h->ndetail++; detail(h, "suspect", kClass[c], p, pt, first, ndiff, p->fno, h->ndetail <= 16); }
  }
out:
  pthread_mutex_lock(&h->mu);
  add_totals(&h->tot, &d);
  add_totals(&h->cur, &d);
  for (uint32_t k = 0; k < nrecheck; k++) {   // re-probe first at the next sample
    uint32_t n = h->ncand[CLS_RECHECK];
    int seen = 0;
    for (uint32_t i = 0; i < n && !seen; i++) seen = h->cand[CLS_RECHECK][i].handle == recheck[k];
    if (!seen && n < MAX_CAND) h->cand[CLS_RECHECK][h->ncand[CLS_RECHECK]++] = (CandEnt){recheck[k], 0, 0, 0};
  }
  pthread_mutex_unlock(&h->mu);
}

static void probe_free(Probe *p) {
  free(p->parts); free(p->jobs); free(p->dst); free(p);
}

static void *h_thread(void *arg) {
  XnH *h = arg;
  pthread_mutex_lock(&h->mu);
  for (;;) {
    while (!h->stop && !(h->q_head && h->q_head->committed)) pthread_cond_wait(&h->cv, &h->mu);
    if (!(h->q_head && h->q_head->committed)) break;   // stop with nothing committed left
    Probe *p = h->q_head;
    pthread_mutex_unlock(&h->mu);
    if (p->ticket && p->ticket != ~0ull) h->ex.wait(h->ex.ctx, p->ticket);
    compare(h, p);
    pthread_mutex_lock(&h->mu);
    h->q_head = p->next;
    if (!h->q_head) h->q_tail = NULL;
    h->ring_tail = p->ring_hi;
    h->nqueued--;
    probe_free(p);
    pthread_cond_broadcast(&h->cv);
  }
  pthread_mutex_unlock(&h->mu);
  return NULL;
}

// The exec's commit callback (any thread): the probe's ticket, then the compare thread may wait on it.
static void committed(void *ctx, uint64_t ticket) {
  Probe *p = ctx;
  XnH *h = p->h;
  pthread_mutex_lock(&h->mu);
  p->ticket = ticket ? ticket : ~0ull;
  p->committed = 1;
  pthread_cond_broadcast(&h->cv);
  pthread_mutex_unlock(&h->mu);
}

XnH *xnHCreate(const XnHConfig *c, const XnHClaims *cl, const XnHExec *ex) {
  XnH *h = calloc(1, sizeof *h);
  if (!h) return NULL;
  h->cfg = *c;
  h->cl = *cl;
  h->ex = *ex;
  h->rng = 0x9e3779b97f4a7c15ull;
  h->cfg.ring = (h->cfg.ring + 16383) & ~16383ull;
  if (!h->cfg.ring || !(h->ring = h->ex.ring(h->ex.ctx, h->cfg.ring))) { free(h); return NULL; }
  pthread_mutex_init(&h->mu, NULL);
  pthread_mutex_init(&h->smu, NULL);
  pthread_cond_init(&h->cv, NULL);
  h->has_thread = pthread_create(&h->th, NULL, h_thread, h) == 0;
  if (!h->has_thread) { free(h); return NULL; }   // the ring is the executor's (it lives as long as the device)
  return h;
}

void xnHDrain(XnH *h) {
  if (!h) return;
  pthread_mutex_lock(&h->mu);
  while (h->q_head) pthread_cond_wait(&h->cv, &h->mu);   // the compare thread broadcasts after each compared probe
  pthread_mutex_unlock(&h->mu);
}

void xnHTotalsGet(XnH *h, XnHTotals *out) {
  pthread_mutex_lock(&h->mu);
  *out = h->tot;
  pthread_mutex_unlock(&h->mu);
}

static void print_totals(const char *what, const XnHTotals *t, uint32_t pending) {
  fprintf(stderr,
          "H %s frames=%llu probes=%llu (inlane=%llu) parts=%llu bytes=%llu agree=%llu h1=%llu h2=%llu h3=%llu h0=%llu "
          "conf_h1=%llu conf_h2=%llu conf_h3=%llu conf_h0=%llu (inlane_viol=%llu bg_viol=%llu nan_canon=%llu) cleared_seq=%llu cleared_agree=%llu "
          "raced=%llu unchecked=%llu skip_budget=%llu skip_ring=%llu refused=%llu seeded_hits=%llu pending_probes=%u\n",
          what, (unsigned long long)t->frames, (unsigned long long)t->probes, (unsigned long long)t->inlane_probes,
          (unsigned long long)t->parts, (unsigned long long)t->bytes,
          (unsigned long long)t->agree, (unsigned long long)t->h1, (unsigned long long)t->h2, (unsigned long long)t->h3,
          (unsigned long long)t->h0, (unsigned long long)t->conf_h1, (unsigned long long)t->conf_h2, (unsigned long long)t->conf_h3,
          (unsigned long long)t->conf_h0, (unsigned long long)t->inlane_viol, (unsigned long long)t->bg_viol, (unsigned long long)t->nan_canon,
          (unsigned long long)t->cleared_seq, (unsigned long long)t->cleared_agree,
          (unsigned long long)t->raced, (unsigned long long)t->unchecked, (unsigned long long)t->skip_budget, (unsigned long long)t->skip_ring,
          (unsigned long long)t->refused, (unsigned long long)t->seeded_hits, pending);
  uint32_t sd, ss, snz, sc, scf;
  xnHSeedStatsEx(&sd, &ss, &snz, &sc, &scf);
  if (sd) {
    uint32_t act_nz = 0, act_c = 0;
    pthread_mutex_lock(&g_seed_mu);
    uint32_t n = g_nseeded < MAX_SEEDED ? g_nseeded : MAX_SEEDED;
    for (uint32_t k = 0; k < n; k++) {
      act_nz += g_seeded[k].sampled_active_nz;
      act_c += g_seeded[k].caught_active;
    }
    pthread_mutex_unlock(&g_seed_mu);
    double pct = snz ? (100.0 * (double)sc / (double)snz) : 0.0;
    double apct = act_nz ? (100.0 * (double)act_c / (double)act_nz) : 0.0;
    fprintf(stderr,
            "H seeds dropped=%u sampled=%u sampled_nz=%u caught=%u confirmed=%u catch_nz=%.1f%% | active_nz=%u active_caught=%u active_catch=%.1f%% (handle-exact, over the last %u dropped)\n",
            sd, ss, snz, sc, scf, pct, act_nz, act_c, apct, sd < MAX_SEEDED ? sd : MAX_SEEDED);
  }
}

void xnHReport(XnH *h, const char *why) {
  if (!h) return;
  // An exit path: never wait (the compare thread or a sampler may hold the lock); a busy lock reports what it reads anyway.
  int locked = 0;
  for (int i = 0; i < 100 && !(locked = !pthread_mutex_trylock(&h->mu)); i++) sched_yield();
  XnHTotals t = h->tot;
  uint32_t pending = h->nqueued;
  if (locked) pthread_mutex_unlock(&h->mu);
  char what[64];
  snprintf(what, sizeof what, "totals (%s)", why ? why : "report");
  print_totals(what, &t, pending);
  fflush(stderr);
}

void xnHDestroy(XnH *h) {
  if (!h) return;
  xnHDrain(h);
  pthread_mutex_lock(&h->mu);
  h->stop = 1;
  pthread_cond_broadcast(&h->cv);
  pthread_mutex_unlock(&h->mu);
  if (h->has_thread) pthread_join(h->th, NULL);
  print_totals("totals", &h->tot, 0);
  pthread_mutex_destroy(&h->mu);
  pthread_mutex_destroy(&h->smu);
  pthread_cond_destroy(&h->cv);
  if (xnHGlobal() == h) xnHSetGlobal(NULL);
  free(h);
}

static void note_ex(XnH *h, int cls, uint32_t handle, uint64_t lo, uint64_t hi, uint8_t retries) {
  if (!h || !handle) return;
  pthread_mutex_lock(&h->mu);
  uint32_t n = h->ncand[cls];
  for (uint32_t k = 0; k < n; k++) {
    if (h->cand[cls][k].handle == handle) {
      if (lo < hi) {
        if (h->cand[cls][k].lo >= h->cand[cls][k].hi) { h->cand[cls][k].lo = lo; h->cand[cls][k].hi = hi; }
        else {
          if (lo < h->cand[cls][k].lo) h->cand[cls][k].lo = lo;
          if (hi > h->cand[cls][k].hi) h->cand[cls][k].hi = hi;
        }
      }
      if (retries > h->cand[cls][k].retries) h->cand[cls][k].retries = retries;
      pthread_mutex_unlock(&h->mu);
      return;
    }
  }
  if (n < MAX_CAND) h->cand[cls][h->ncand[cls]++] = (CandEnt){handle, retries, lo, hi};
  pthread_mutex_unlock(&h->mu);
}
void xnHNoteSettled(XnH *h, uint32_t handle) { note_ex(h, CLS_SETTLED, handle, 0, 0, 4); }
void xnHNoteSettledRange(XnH *h, uint32_t handle, uint64_t lo_va, uint64_t hi_va) { note_ex(h, CLS_SETTLED, handle, lo_va, hi_va, 4); }

// Reserve `n` ring bytes (FIFO); returns the offset or ~0 when the ring is full.
static uint64_t ring_take(XnH *h, uint64_t n) {
  n = (n + 63) & ~63ull;
  uint64_t at = h->ring_head % h->cfg.ring;
  if (at + n > h->cfg.ring) {                       // no wrap inside a region: skip to the start
    if (h->ring_head + (h->cfg.ring - at) + n - h->ring_tail > h->cfg.ring) return ~0ull;
    h->ring_head += h->cfg.ring - at;
    at = 0;
  }
  if (h->ring_head + n - h->ring_tail > h->cfg.ring) return ~0ull;
  h->ring_head += n;
  return at;
}

// One twin: a contiguous run of its claimed parts (within the frame budget; if lo_hint < hi_hint, starts at the first
// claimed part overlapping [lo_hint, hi_hint); else for recheck starts at a suspect part; else pseudo-random).
// Returns >0 if a probe was submitted, 0 if no claimed parts / skipped budget, or -1 if the ring is full.
static int probe_twin_ex(XnH *h, uint32_t queue, uint32_t handle, uint32_t cls, uint64_t lo_hint, uint64_t hi_hint) {
  XnHPart *parts = malloc(MAX_PARTS * sizeof *parts);
  GpuConvertJob *jobs = malloc(MAX_JOBS * sizeof *jobs);
  XnHDst *dst = malloc(MAX_JOBS * sizeof *dst);
  Probe *p = calloc(1, sizeof *p);
  if (!parts || !jobs || !dst || !p) { free(parts); free(jobs); free(dst); free(p); return 0; }
  int32_t found = 0;
  uint32_t n = h->cl.claims(h->cl.ctx, handle, 0, parts, MAX_PARTS, &found);
  if (n > MAX_PARTS) n = MAX_PARTS;
  uint32_t start = 0;
  int hinted = 0;
  if (n && lo_hint < hi_hint) {
    for (uint32_t k = 0; k < n; k++) {
      const uint64_t plo = parts[k].stor_va + parts[k].lo, phi = parts[k].stor_va + parts[k].hi;
      if (plo < hi_hint && lo_hint < phi) { start = k; hinted = 1; break; }
    }
  }
  if (n && !hinted && cls == CLS_RECHECK) {
    int any = 0;
    pthread_mutex_lock(&h->mu);
    for (uint32_t k = 0; k < n && !any; k++) {
      const uint64_t key = part_key(handle, parts[k].slot, parts[k].part);
      if (sus_at(h, key)->key == key) { start = k; any = 1; }
    }
    pthread_mutex_unlock(&h->mu);
    if (!any) n = 0;   // its suspects are gone (no longer claimed): nothing to re-probe
  }
  const int is_inlane = cls >= XN_H_CLS_USE;
  const uint64_t used_bytes = is_inlane ? h->frame_inlane_bytes : h->frame_bytes;
  uint64_t left = h->cfg.budget > used_bytes ? h->cfg.budget - used_bytes : 0, take = 0, all = 0;
  for (uint32_t k = 0; k < n; k++) all += parts[k].hi - parts[k].lo;
  if (n && !hinted && cls != CLS_RECHECK && all > left) {   // not all of it fits: a run from a pseudo-random part
    h->rng ^= h->rng << 13; h->rng ^= h->rng >> 7; h->rng ^= h->rng << 17;
    start = (uint32_t)(h->rng % n);
  }
  uint32_t np = 0;
  while (start + np < n && take + (parts[start + np].hi - parts[start + np].lo) <= left &&
         (!np || parts[start + np].stor_va + parts[start + np].lo == parts[start + np - 1].stor_va + parts[start + np - 1].hi)) {
    take += parts[start + np].hi - parts[start + np].lo;
    np++;
  }
  if (!np) {
    pthread_mutex_lock(&h->mu);
    if (n) { h->tot.skip_budget++; h->cur.skip_budget++; }
    pthread_mutex_unlock(&h->mu);
    free(parts); free(jobs); free(dst); free(p);
    return 0;
  }
  if (start) memmove(parts, parts + start, np * sizeof *parts);
  const uint64_t lo = parts[0].stor_va + parts[0].lo, hi = parts[np - 1].stor_va + parts[np - 1].hi;
  uint32_t nj = h->cl.jobs(h->cl.ctx, handle, lo, hi, jobs, MAX_JOBS);
  if (nj > MAX_JOBS) nj = MAX_JOBS;
  pthread_mutex_lock(&h->mu);
  const uint64_t r0 = h->ring_head;
  int ok = nj > 0;
  for (uint32_t j = 0; j < nj && ok; j++) {
    jobs[j].src_kind = XN_H_SRC_KIND;
    jobs[j].to_title = 1;
    const uint64_t b = ring_take(h, jobs[j].bytes), a = b == ~0ull ? ~0ull : ring_take(h, jobs[j].bytes);
    if (a == ~0ull) ok = 0;
    else dst[j] = (XnHDst){b, a, &p->left_out[j]};
  }
  if (!ok) {
    h->ring_head = r0;
    if (nj) { h->tot.skip_ring++; h->cur.skip_ring++; }
    pthread_mutex_unlock(&h->mu);
    free(parts); free(jobs); free(dst); free(p);
    return nj ? -1 : 0;
  }
  *p = (Probe){NULL, h, 0, 0, handle, cls, np, nj, h->ring_head, h->fno, parts, jobs, dst, "", {0}};
  if (h->ex.inspect) h->ex.inspect(h->ex.ctx, handle, p->pre_exec, sizeof p->pre_exec);
  if (h->q_tail) h->q_tail->next = p; else h->q_head = p;
  h->q_tail = p;
  h->nqueued++;
  if (is_inlane) { h->frame_inlane_bytes += take; h->frame_inlane_twins++; }
  else { h->frame_bytes += take; h->frame_twins++; }
  h->tot.probes++;
  h->cur.probes++;
  if (is_inlane) { h->tot.inlane_probes++; h->cur.inlane_probes++; }
  pthread_mutex_unlock(&h->mu);
  // After this call the probe is the compare thread's (it may be compared and freed at any time): no use of p, parts, jobs.
  h->ex.probe(h->ex.ctx, queue, jobs, dst, nj, committed, p);
  return 1;
}

static int room(XnH *h) { return !h->frame_ring_full && h->frame_twins < h->cfg.twins && h->frame_bytes < h->cfg.budget; }
static int room_inlane(XnH *h) { return !h->frame_ring_full && h->frame_inlane_twins < h->cfg.twins && h->frame_inlane_bytes < h->cfg.budget; }

void xnHProbeInLane(XnH *h, uint32_t queue, uint32_t handle, uint32_t cls, uint64_t lo_hint, uint64_t hi_hint) {
  if (!h || !handle) return;
  if (pthread_mutex_trylock(&h->smu)) return;   // never block guest submit behind Present
  if (room_inlane(h)) {
    if (probe_twin_ex(h, queue, handle, cls, lo_hint, hi_hint) < 0) h->frame_ring_full = 1;
  }
  pthread_mutex_unlock(&h->smu);
}

static void sample(XnH *h) {
  // Classes in priority order: rechecks of suspects, settled (a), written (b), then the round robin (c).
  for (int cls = 0; cls < NCAND; cls++) {
    CandEnt ents[MAX_CAND];
    uint32_t n;
    pthread_mutex_lock(&h->mu);
    n = h->ncand[cls];
    memcpy(ents, h->cand[cls], n * sizeof *ents);
    h->ncand[cls] = 0;
    pthread_mutex_unlock(&h->mu);
    uint32_t k = 0;
    for (; k < n && room(h); k++) {
      int r = probe_twin_ex(h, XN_H_QUEUE_MAINT, ents[k].handle, (uint32_t)cls, ents[k].lo, ents[k].hi);
      if (r < 0) { h->frame_ring_full = 1; break; }
      if (r == 0 && cls == CLS_SETTLED && ents[k].retries > 0) {
        // Eager write-back still in flight (Gpu -> Both happens at ended_begin): retry next frame.
        note_ex(h, CLS_SETTLED, ents[k].handle, ents[k].lo, ents[k].hi, (uint8_t)(ents[k].retries - 1));
      }
    }
    if (cls == CLS_RECHECK || cls == CLS_SETTLED) {
      for (; k < n; k++)
        if (cls == CLS_RECHECK || ents[k].retries > 0)
          note_ex(h, cls, ents[k].handle, ents[k].lo, ents[k].hi, ents[k].retries);
    }
  }
  // The round robin: from where it stopped, at most once around.
  const uint32_t start = h->rr_after;
  int wrapped = 0;
  while (room(h)) {
    uint32_t ids[16];
    uint32_t n = h->cl.handles(h->cl.ctx, h->rr_after, ids, 16);
    if (!n) {
      h->rr_after = 0;
      if (wrapped || !start) break;
      wrapped = 1;
      continue;
    }
    for (uint32_t k = 0; k < n && room(h); k++) {
      if (wrapped && ids[k] > start) return;   // once around: start itself is visited again last
      if (probe_twin_ex(h, XN_H_QUEUE_MAINT, ids[k], CLS_ROUND, 0, 0) < 0) { h->frame_ring_full = 1; break; }
      h->rr_after = ids[k];
    }
  }
}

void xnHFrame(XnH *h, uint64_t fno) {
  if (!h) return;
  pthread_mutex_lock(&h->smu);   // lock order: smu, then mu (probe_twin takes mu under smu)
  pthread_mutex_lock(&h->mu);
  XnHTotals c = h->cur;
  memset(&h->cur, 0, sizeof h->cur);
  h->tot.frames++;
  h->frame_bytes = 0;
  h->frame_twins = 0;
  h->frame_inlane_bytes = 0;
  h->frame_inlane_twins = 0;
  h->frame_ring_full = 0;
  h->fno = fno;
  pthread_mutex_unlock(&h->mu);
  if (!h->cfg.quiet)
    fprintf(stderr,
            "H frame=%llu probes=%llu parts=%llu bytes=%llu h1=%llu h2=%llu h3=%llu h0=%llu conf=%llu cleared=%llu raced=%llu "
            "unchecked=%llu skip_budget=%llu skip_ring=%llu seeded_hits=%llu\n",
            (unsigned long long)fno, (unsigned long long)c.probes, (unsigned long long)c.parts, (unsigned long long)c.bytes,
            (unsigned long long)c.h1, (unsigned long long)c.h2, (unsigned long long)c.h3, (unsigned long long)c.h0,
            (unsigned long long)(c.conf_h1 + c.conf_h2 + c.conf_h3 + c.conf_h0), (unsigned long long)(c.cleared_seq + c.cleared_agree),
            (unsigned long long)c.raced, (unsigned long long)c.unchecked, (unsigned long long)c.skip_budget, (unsigned long long)c.skip_ring,
            (unsigned long long)c.seeded_hits);
  sample(h);
  pthread_mutex_unlock(&h->smu);
}
