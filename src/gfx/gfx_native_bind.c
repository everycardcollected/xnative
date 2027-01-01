// Registry of live native-binding pipelines, on-demand legacy fallback,
// and one thread that specializes hot pipelines with facts.
#include "gfx_native_bind.h"
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "xn_prof.h"
#include "xn_prod_defaults.h"

typedef struct {
  VariantProof stage[2];
} GfxNbProofPair;

typedef struct {
  GfxDevice  *dev;
  GfxPso     *pso;
  ExecHandle  base_pipe;
  ExecHandle  fallback_pipe;
  ExecHandle  spec_pipe;
  ExecHandle  text_pipe;   // our own text made with facts (text_facts.tsv)
  int         want_rect;
  int         in_use;
} NbRegEntry;

enum { NB_SPEC_Q_CAP = 256u };

// nbSpecReqCb stage_mask flag bits (above the 3 stage bits). SYNC (exec_metal.m's MSC compute class repair when no
// legacy fallback exists): build + install inline on the caller (exec's encode thread). ASYNC_REPLACE: the
// same request when a fallback already exists: queued to nbSpecWorker (exec keeps drawing through the fallback), and
// on completion it REPLACES any installed specialization (same prev_h swap + execReleaseAfterQueued as SYNC) instead
// of being dropped because one is already installed. SYNC wins if both are set.
enum { NB_SPEC_F_ASYNC_REPLACE = 0x40000000u, NB_SPEC_F_SYNC = 0x80000000u, NB_SPEC_STAGE_BITS = 7u };
enum { NB_SPEC_F_TEXT = 0x20000000u };   // our own text made with facts (text_facts.tsv): has a place of its own beside the other versions

typedef struct {
  GfxDevice     *dev;
  GfxPso        *pso;
  ExecHandle     base_pipe;
  int            want_rect;
  int            replace;      // NB_SPEC_F_ASYNC_REPLACE job
  int            text;         // NB_SPEC_F_TEXT
  uint32_t       stage_mask;   // stage bits only (NB_SPEC_STAGE_BITS)
  GfxNbProofPair proof;
  PsoClassDefer *classes;
} NbSpecJob;

static pthread_mutex_t g_nb_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_nb_cv = PTHREAD_COND_INITIALIZER;
static NbRegEntry     *g_reg = NULL;
static uint32_t        g_reg_len = 0u;
static uint32_t        g_reg_cap = 0u;

static NbSpecJob       g_spec_q[NB_SPEC_Q_CAP];
static uint32_t        g_spec_head = 0u;
static uint32_t        g_spec_tail = 0u;
static int             g_spec_started = 0;
static pthread_t       g_spec_thr;
static GfxDevice      *g_spec_cur_dev = NULL;

int gfxNativeBindEnabled(void) {
  static _Atomic int cached = -1;
  if (__builtin_expect(cached >= 0, 1)) return cached;
  // Both default on (unset/empty = "1"); an explicit "0" disables.
  const char *g2 = xnProdOr(getenv("XNATIVE_GPUC2"), XN_PROD_GPUC2);
  const char *nb = xnProdOr(getenv("XNATIVE_NATIVE_BIND"), XN_PROD_NATIVE_BIND);
  int g2_on = (g2 && g2[0] && strcmp(g2, "0") != 0) ? 1 : 0;
  int nb_on = (nb && nb[0] && strcmp(nb, "0") != 0) ? 1 : 0;
  cached = (g2_on && nb_on) ? 1 : 0;
  return cached;
}

static NbRegEntry *regFindLocked(ExecHandle base_pipe) {
  for (uint32_t i = 0; i < g_reg_len; i++) {
    if (g_reg[i].in_use && g_reg[i].base_pipe == base_pipe) return &g_reg[i];
  }
  return NULL;
}

// Publish spec_h as base_pipe's specialization: registry swap and exec install under g_nb_mu (as
// gfxNbAdoptClassPipe), so with two installers (nbSpecWorker and the synchronous path on exec's encode
// thread) exec's st->spec_pipe always ends at the registry's pipe, never at a handle the other installer released.
// Installs only while the entry still belongs to (dev, pso) and the device is not quiesced; without `replace` only
// when no specialization is installed. On success *prev_h is the replaced pipe (0: none), which the caller releases
// with execReleaseAfterQueued outside g_nb_mu; on failure the caller releases spec_h. Returns 1 when installed.
static int nbInstallSpec(GfxDevice *d, GfxPso *p, ExecHandle base_pipe, ExecHandle spec_h, const GfxNbProofPair *pr,
                         int replace, ExecHandle *prev_h) {
  int installed = 0;
  *prev_h = 0u;
  pthread_mutex_lock(&g_nb_mu);
  NbRegEntry *e = regFindLocked(base_pipe);
  if (e && e->pso == p && e->dev == d && (replace || !e->spec_pipe) &&
      !atomic_load_explicit(&d->pso_quiesced, memory_order_acquire)) {
    *prev_h = e->spec_pipe;
    e->spec_pipe = spec_h;
    execInstallSpecializedPipe(d->exec, base_pipe, spec_h, pr);
    installed = 1;
  }
  pthread_mutex_unlock(&g_nb_mu);
  return installed;
}

static int nbInstallText(GfxDevice *d, GfxPso *p, ExecHandle base_pipe, ExecHandle h) {
  pthread_mutex_lock(&g_nb_mu);
  NbRegEntry *e = regFindLocked(base_pipe);
  const int ok = e && e->pso == p && e->dev == d && !e->text_pipe && !atomic_load_explicit(&d->pso_quiesced, memory_order_acquire);
  if (ok) {
    e->text_pipe = h;
    execInstallSpecializedPipe(d->exec, base_pipe, h, NULL);
  }
  pthread_mutex_unlock(&g_nb_mu);
  if (ok) fprintf(stderr, "[TEXT_FACTS] pipe %u: the version made with facts is ready, pipe %u\n", base_pipe, h);
  return ok;
}

static void *nbSpecWorker(void *arg) {
  (void)arg;
  // Explicit QoS. Created by whichever thread first requests a spec (usually exec's USER_INTERACTIVE encode
  // thread), it would otherwise inherit that class and compete with exec; USER_INITIATED -8 matches the utility prewarm
  // workers (gfx_cmdlist.c): P-core eligible, below demand compiles, never UTILITY/E-core trapped.
  (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, -8);
  gfxPsoCompileScope(GFX_PRIO_SPEC, NULL);   // optional specializations never delay a demand translation
  for (;;) {
    pthread_mutex_lock(&g_nb_mu);
    while (g_spec_head == g_spec_tail) {
      pthread_cond_wait(&g_nb_cv, &g_nb_mu);
    }
    NbSpecJob job = g_spec_q[g_spec_head++ % NB_SPEC_Q_CAP];
    g_spec_cur_dev = job.dev;
    pthread_mutex_unlock(&g_nb_mu);

    ExecHandle spec_h = 0u;
    if (job.dev && job.pso && !job.pso->dropped &&
        !atomic_load_explicit(&job.dev->pso_quiesced, memory_order_acquire)) {
      spec_h = job.classes ? gfxPsoBuildClass(job.dev, job.pso, job.classes)
                           : gfxPsoBuildSpecialized(job.dev, job.pso, job.want_rect, job.proof.stage, job.stage_mask);
    }

    if (spec_h) {
      // A plain async job installs only into an empty slot; an ASYNC_REPLACE job swaps.
      ExecHandle prev_h = 0u;
      if (job.text ? nbInstallText(job.dev, job.pso, job.base_pipe, spec_h) : nbInstallSpec(job.dev, job.pso, job.base_pipe, spec_h, &job.proof, job.replace, &prev_h)) {
        if (prev_h) execReleaseAfterQueued(job.dev->exec, prev_h);
      } else {
        execReleaseAfterQueued(job.dev->exec, spec_h);
      }
    }

    if (job.classes) gfxPsoFreeClass(job.classes);
    if (job.pso) gfxLifeDrop(&job.pso->o);

    pthread_mutex_lock(&g_nb_mu);
    g_spec_cur_dev = NULL;
    pthread_cond_broadcast(&g_nb_cv);
    pthread_mutex_unlock(&g_nb_mu);
  }
}

// The registry is a weak reference. Unregister runs from the destructor
// under g_nb_mu, but the last release may already have decremented life.
static int nbTryPin(GfxPso *p) {
  uint32_t n = atomic_load(&p->o.life);
  while (n && !atomic_compare_exchange_weak(&p->o.life, &n, n + 1)) {}
  return n != 0;
}

// A synchronous legacy fallback build (exec's encode thread, not the utility prewarm): counted, longest
// kept, and one [NB_SYNC_FALLBACK] line (bounded) when it took >= NB_SYNC_LOG_MS.
enum { NB_SYNC_FB_LOG_MAX = 64, NB_SYNC_LOG_MS = 5 };
static void nbNoteSyncFallback(GfxDevice *d, GfxPso *p, uint64_t ns, int built, ExecHandle bound) {
  if (p->compute && built) gfxMissedNote(p, 1);
  atomic_fetch_add_explicit(&d->nb_sync_fb_n, 1, memory_order_relaxed);
  uint64_t cur = atomic_load_explicit(&d->nb_sync_fb_max_ns, memory_order_relaxed);
  while (ns > cur && !atomic_compare_exchange_weak_explicit(&d->nb_sync_fb_max_ns, &cur, ns, memory_order_relaxed,
                                                            memory_order_relaxed)) {}
  if (ns < NB_SYNC_LOG_MS * 1000000ull ||
      atomic_fetch_add_explicit(&d->nb_sync_fb_logged, 1, memory_order_relaxed) >= NB_SYNC_FB_LOG_MAX) return;
  fprintf(stderr, "[NB_SYNC_FALLBACK] f=%u ms=%.1f kind=%s nrt=%u dsv=%u compute=%d built=%d vs=%016llx ps=%016llx cs=%016llx bound=%s asked=%d\n",
          (unsigned)xnProf3dFrame(), (double)ns / 1e6, gfxPsoStrictReasonName(gfxPsoStrictReason(p)), p->nrt, p->dsv,
          p->compute, built, p->lazy ? (unsigned long long)p->lazy->desc.guest_hash[0] : 0ull, p->lazy ? (unsigned long long)p->lazy->desc.guest_hash[1] : 0ull,
          p->lazy ? (unsigned long long)p->lazy->desc.guest_hash[2] : 0ull, bound == p->h ? "normal" : "other", p->lazy ? p->lazy->prewarm_legacy : 0);   // asked=1: it was to be made ahead and was not ready
}

static ExecHandle nbFallback(void *ud, ExecHandle bound_pipe, int *deferred, int sync) {
  GfxDevice *d = (GfxDevice *)ud;
  if (!d || !bound_pipe || atomic_load_explicit(&d->pso_quiesced, memory_order_acquire)) return 0u;
  GfxPso *p = NULL;
  int want_rect = 0;
  ExecHandle existing = 0u;
  pthread_mutex_lock(&g_nb_mu);
  NbRegEntry *e = regFindLocked(bound_pipe);
  if (e && e->dev == d) {
    if (e->fallback_pipe) existing = e->fallback_pipe;
    else if (e->pso && nbTryPin(e->pso)) {
      p = e->pso;
      want_rect = e->want_rect;
    }
  }
  pthread_mutex_unlock(&g_nb_mu);
  if (existing) return existing;
  if (!p) return 0u;

  if (deferred && d->live_pso_budget && p->live_raster && !p->compute &&
      !gfxPsoIsProtectedDisplayRt(p) &&
      (p->live_raster_uav || !atomic_load_explicit(&p->stores_image, memory_order_acquire))) {
    // Only a proven, non-query graphics draw supplies a deferral slot.
    // The worker owns a separate lifetime pin. Saturation retries next draw.
    (void)gfxQueueLiveVariant(d, p, VARIANT_LEGACY | (unsigned)want_rect);
    *deferred = 1;
    atomic_fetch_add_explicit(&d->live_budget_fallback_skipped, 1, memory_order_relaxed);
    gfxDrawLeftOut(p, "draw, its general pipeline is not ready", 1);
    gfxDrawSkipLog(d, p, (unsigned)want_rect, "fallback", NULL);
    gfxLifeDrop(&p->o);
    return 0;
  }

  const uint64_t fb_t0 = sync ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
  ExecHandle fh = gfxPsoBuildLegacyFallback(d, p, want_rect);
  if (sync) {
    const uint64_t fb_t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    nbNoteSyncFallback(d, p, fb_t1 > fb_t0 ? fb_t1 - fb_t0 : 0, fh != 0u, bound_pipe);
  }
  if (fh) {
    ExecHandle built_fh = fh;
    ExecHandle ret_fh = 0u;
    int kept = 0;
    pthread_mutex_lock(&g_nb_mu);
    NbRegEntry *e2 = regFindLocked(bound_pipe);
    if (e2 && e2->pso == p && e2->dev == d) {
      if (!e2->fallback_pipe) {
        e2->fallback_pipe = built_fh;
        ret_fh = built_fh;
        kept = 1;
      } else {
        ret_fh = e2->fallback_pipe;
      }
    }
    pthread_mutex_unlock(&g_nb_mu);
    if (kept) {
      execInstallFallbackPipe(d->exec, bound_pipe, built_fh);
    } else {
      // Another thread or teardown raced; release only our duplicate handle.
      execReleaseAfterQueued(d->exec, built_fh);
    }
    fh = ret_fh;
  }
  gfxLifeDrop(&p->o);
  return fh;
}
static ExecHandle nbFallbackCb(void *ud, ExecHandle bound_pipe, int *deferred) {
  return nbFallback(ud, bound_pipe, deferred, 1);
}

void gfxNbPrewarmFallback(GfxDevice *d, ExecHandle bound_pipe) {
  // Use the demand path's registry pin, race handling and atomic publication.
  // A speculative miss leaves the primary usable and demand free to retry.
  (void)nbFallback(d, bound_pipe, NULL, 0);
}

static int nbQueueSpec(GfxDevice *d, ExecHandle bound_pipe, const void *proof_pair, uint32_t stage_mask, PsoClassDefer *classes);
static void nbSpecReqCb(void *ud, ExecHandle bound_pipe, const void *proof_pair, uint32_t stage_mask) {
  GfxDevice *d = (GfxDevice *)ud;
  if (!d || !bound_pipe || !proof_pair || !(stage_mask & NB_SPEC_STAGE_BITS)) return;
  if (atomic_load_explicit(&d->pso_quiesced, memory_order_acquire)) return;
  if (stage_mask & NB_SPEC_F_SYNC) {
    // Synchronous fast-path specialization (used by MSC compute view-class mismatches: ~15ms vs ~5s legacy MSL fallback).
    GfxPso *p = NULL;
    int want_rect = 0;
    pthread_mutex_lock(&g_nb_mu);
    if (!atomic_load_explicit(&d->pso_quiesced, memory_order_acquire)) {
      NbRegEntry *e = regFindLocked(bound_pipe);
      if (e && e->dev == d && e->pso && !e->pso->dropped && nbTryPin(e->pso)) {
        p = e->pso;
        want_rect = e->want_rect;
      }
    }
    pthread_mutex_unlock(&g_nb_mu);
    if (!p) return;
    GfxNbProofPair pr;
    memcpy(&pr, proof_pair, sizeof pr);
    ExecHandle spec_h = gfxPsoBuildSpecialized(d, p, want_rect, pr.stage, stage_mask & NB_SPEC_STAGE_BITS);
    if (spec_h) {
      ExecHandle prev_h = 0u;
      if (nbInstallSpec(d, p, bound_pipe, spec_h, &pr, 1, &prev_h)) {
        if (prev_h) execReleaseAfterQueued(d->exec, prev_h);
      } else {
        execReleaseAfterQueued(d->exec, spec_h);
      }
    }
    gfxLifeDrop(&p->o);
    return;
  }
  (void)nbQueueSpec(d, bound_pipe, proof_pair, stage_mask, NULL);
}

int gfxNbQueueClass(GfxDevice *d, ExecHandle base, PsoClassDefer *job) {
  return nbQueueSpec(d, base, NULL, 1u, job);
}

static int nbQueueSpec(GfxDevice *d, ExecHandle bound_pipe, const void *proof_pair, uint32_t stage_mask, PsoClassDefer *classes) {
  const int replace = (stage_mask & NB_SPEC_F_ASYNC_REPLACE) != 0u;
  pthread_mutex_lock(&g_nb_mu);
  if (atomic_load_explicit(&d->pso_quiesced, memory_order_acquire)) {
    pthread_mutex_unlock(&g_nb_mu);
    return 0;
  }
  if ((g_spec_tail - g_spec_head) >= NB_SPEC_Q_CAP) {
    pthread_mutex_unlock(&g_nb_mu);
    return 0;
  }
  NbRegEntry *e = regFindLocked(bound_pipe);
  // A plain async request for a pipe that already has a specialization is dropped; an ASYNC_REPLACE request
  // (a newer class-repair proof, exec drawing through the fallback meanwhile) is queued and swaps on completion.
  if (!e || e->dev != d || !e->pso || ((stage_mask & NB_SPEC_F_TEXT) ? e->text_pipe != 0u : (e->spec_pipe && !replace))) {
    pthread_mutex_unlock(&g_nb_mu);
    return 0;
  }
  if (!g_spec_started) {
    if (pthread_create(&g_spec_thr, NULL, nbSpecWorker, NULL) == 0) {
      g_spec_started = 1;
    } else {
      pthread_mutex_unlock(&g_nb_mu);
      return 0;
    }
  }
  if (!nbTryPin(e->pso)) {   // being destroyed
    pthread_mutex_unlock(&g_nb_mu);
    return 0;
  }
  NbSpecJob *j = &g_spec_q[g_spec_tail++ % NB_SPEC_Q_CAP];
  j->dev = d;
  j->pso = e->pso;
  j->base_pipe = bound_pipe;
  j->want_rect = e->want_rect;
  j->replace = replace;
  j->text = (stage_mask & NB_SPEC_F_TEXT) != 0u;
  j->stage_mask = stage_mask & NB_SPEC_STAGE_BITS;
  j->classes = classes;
  if (proof_pair) memcpy(&j->proof, proof_pair, sizeof j->proof);
  else memset(&j->proof, 0, sizeof j->proof);
  pthread_cond_signal(&g_nb_cv);
  pthread_mutex_unlock(&g_nb_mu);
  return 1;
}

void gfxNbAttachDevice(GfxDevice *d) {
  if (!d || !d->exec || !gfxNativeBindEnabled()) return;
  execSetNativeBindHooks(d->exec, nbFallbackCb, nbSpecReqCb, d);
}

// The owner installs this before publishing its base pipeline.
void gfxNbAdoptClassPipe(GfxDevice *d, ExecHandle base, ExecHandle spec) {
  GfxNbProofPair empty = {0};
  pthread_mutex_lock(&g_nb_mu);
  NbRegEntry *e = regFindLocked(base);
  int installed = e && e->dev == d && !e->spec_pipe;
  if (installed) {
    e->spec_pipe = spec;
    execInstallSpecializedPipe(d->exec, base, spec, &empty);
  }
  pthread_mutex_unlock(&g_nb_mu);
  if (!installed) execReleaseAfterQueued(d->exec, spec);
}

void gfxNbRegisterPso(GfxDevice *d, ExecHandle bound_pipe, GfxPso *p, int want_rect) {
  if (!d || !bound_pipe || !p || !gfxNativeBindEnabled()) return;
  pthread_mutex_lock(&g_nb_mu);
  // Reuse any free slot first
  for (uint32_t i = 0; i < g_reg_len; i++) {
    if (!g_reg[i].in_use) {
      g_reg[i] = (NbRegEntry){ d, p, bound_pipe, 0u, 0u, 0u, want_rect, 1 };
      pthread_mutex_unlock(&g_nb_mu);
      return;
    }
  }
  if (g_reg_len == g_reg_cap) {
    uint32_t nc = g_reg_cap ? g_reg_cap * 2u : 256u;
    NbRegEntry *nr = (NbRegEntry *)realloc(g_reg, (size_t)nc * sizeof *nr);
    if (!nr) { pthread_mutex_unlock(&g_nb_mu); return; }
    g_reg = nr;
    g_reg_cap = nc;
  }
  g_reg[g_reg_len++] = (NbRegEntry){ d, p, bound_pipe, 0u, 0u, 0u, want_rect, 1 };
  pthread_mutex_unlock(&g_nb_mu);
}

static int psoByAddr(const void *a, const void *b) {
  const uintptr_t x = (uintptr_t)*(GfxPso *const *)a, y = (uintptr_t)*(GfxPso *const *)b;
  return x < y ? -1 : x > y;
}
uint32_t gfxNbPinPsos(GfxDevice *d, GfxPso ***out) {
  uint32_t n = 0, m = 0;
  pthread_mutex_lock(&g_nb_mu);      // an entry goes before its PSO's memory does (gfxNbUnregisterPso in psoDestroy)
  GfxPso **v = malloc((size_t)(g_reg_len ? g_reg_len : 1u) * sizeof *v);
  for (uint32_t i = 0; v && i < g_reg_len; i++) if (g_reg[i].in_use && g_reg[i].dev == d) v[n++] = g_reg[i].pso;
  if (n) qsort(v, n, sizeof *v, psoByAddr);
  for (uint32_t i = 0; i < n; i++) {
    if (m && v[m - 1] == v[i]) continue;
    uint32_t cur = atomic_load_explicit(&v[i]->o.life, memory_order_acquire);
    while (cur && !atomic_compare_exchange_weak_explicit(&v[i]->o.life, &cur, cur + 1u, memory_order_acq_rel, memory_order_acquire)) {}
    if (cur) v[m++] = v[i];
  }
  pthread_mutex_unlock(&g_nb_mu);
  *out = v;
  return m;
}
void gfxNbUnregisterPso(GfxDevice *d, GfxPso *p) {
  if (!p) return;
  ExecHandle rel[12];
  for (uint32_t i = 0, nrel; ; ) {   // twelve at a time: the lock is not held while they are released
    nrel = 0u;
    pthread_mutex_lock(&g_nb_mu);
    for (; i < g_reg_len && nrel + 3u <= 12u; i++) {
      if (!g_reg[i].in_use || g_reg[i].pso != p) continue;
      if (g_reg[i].fallback_pipe) rel[nrel++] = g_reg[i].fallback_pipe;
      if (g_reg[i].spec_pipe) rel[nrel++] = g_reg[i].spec_pipe;
      if (g_reg[i].text_pipe) rel[nrel++] = g_reg[i].text_pipe;
      g_reg[i].in_use = 0;
    }
    const int more = i < g_reg_len;
    pthread_mutex_unlock(&g_nb_mu);
    for (uint32_t k = 0; d && d->exec && k < nrel; k++) execReleaseAfterQueued(d->exec, rel[k]);
    if (!more) break;
  }
}

void gfxNbStopDevice(GfxDevice *d) {
  if (!d) return;
  if (d->exec) execSetNativeBindHooks(d->exec, NULL, NULL, NULL);

  // Drain any queued specialization jobs belonging to `d` and wait for any active one on `d`.
  GfxPso *drops[NB_SPEC_Q_CAP];
  PsoClassDefer *classes[NB_SPEC_Q_CAP];
  uint32_t ndrops = 0u;
  pthread_mutex_lock(&g_nb_mu);
  while (g_spec_cur_dev == d) {
    pthread_cond_wait(&g_nb_cv, &g_nb_mu);
  }
  uint32_t qn = g_spec_tail - g_spec_head;
  uint32_t kept = 0u;
  NbSpecJob tmp[NB_SPEC_Q_CAP];
  for (uint32_t i = 0; i < qn; i++) {
    NbSpecJob j = g_spec_q[(g_spec_head + i) % NB_SPEC_Q_CAP];
    if (j.dev == d) {
      classes[ndrops] = j.classes;
      drops[ndrops++] = j.pso;
    } else {
      tmp[kept++] = j;
    }
  }
  g_spec_head = 0u;
  g_spec_tail = kept;
  for (uint32_t i = 0; i < kept; i++) g_spec_q[i] = tmp[i];
  pthread_mutex_unlock(&g_nb_mu);

  for (uint32_t i = 0; i < ndrops; i++) {
    if (classes[i]) gfxPsoFreeClass(classes[i]);
    if (drops[i]) gfxLifeDrop(&drops[i]->o);
  }
}
