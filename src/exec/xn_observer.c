// xn_observer.c: read-only backend observer hub. Pure C11, no Metal/ObjC, no getenv.
#include "xn_observer_hub.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

// The v1 struct layouts are fixed on arm64: no implicit padding.
_Static_assert(sizeof(XnObsTicketBegin) == 56u, "XnObsTicketBegin ABI v1 size changed");
_Static_assert(sizeof(XnObsPassBegin)   == 96u, "XnObsPassBegin ABI v1 size changed");
_Static_assert(sizeof(XnObsPassEnd)     == 184u, "XnObsPassEnd ABI v1 size changed");
_Static_assert(sizeof(XnObsTicketEnd)   == 80u, "XnObsTicketEnd ABI v1 size changed");
_Static_assert(sizeof(XnObsPassTime)    == 40u, "XnObsPassTime ABI v1 size changed");
_Static_assert(sizeof(XnObsTicketDone)  == 112u, "XnObsTicketDone ABI v1 size changed");
_Static_assert(sizeof(XnObserver)       == 72u, "XnObserver ABI v1 size changed");
_Static_assert(XN_OBSERVER_V1_SIZE      == 72u, "XN_OBSERVER_V1_SIZE mismatch");
_Static_assert(XN_OBS_PASS_TIME_V1_SIZE == 40u, "XN_OBS_PASS_TIME_V1_SIZE mismatch");
_Static_assert(_Alignof(XnObsPassTime)  <= 8u,  "xnObsPassTimeAt 8-byte alignment check too narrow");
_Static_assert(XN_OBSERVER_MAX          <= 64u, "slot_mask is 64-bit");

enum {
  SLOT_FREE     = 0u,
  SLOT_ACTIVE   = 1u,
  SLOT_RETIRING = 2u,
};

#define OBS_GEN_MASK ((1ull << 56) - 1ull)

typedef struct {
  uint8_t state;
  uint64_t gen;
  XnObserver obs;
  char *name_copy;
  uint32_t inflight_tickets;
  uint32_t inflight_callbacks;
} ObsSlot;

struct XnObserverHub {
  pthread_mutex_t mu;
  pthread_cond_t  cv;
  _Atomic uint32_t active_count;
  int admission_closed;
  uint32_t active_removers;
  uint64_t next_gen;
  ObsSlot slots[XN_OBSERVER_MAX];
};

// Per-thread callback recursion depth (catches self-remove and A<->B remove cycles).
static _Thread_local uint32_t g_xn_obs_cb_depth = 0u;

static void recompute_hints_locked(XnObserverHub *h) {
  uint32_t cnt = 0u;
  if (!h->admission_closed) {
    for (uint32_t i = 0u; i < XN_OBSERVER_MAX; i++) {
      if (h->slots[i].state == SLOT_ACTIVE) {
        cnt++;
      }
    }
  }
  atomic_store_explicit(&h->active_count, cnt, memory_order_release);
}

static char *dup_name(const char *s) {
  size_t len = strlen(s);
  char *p = (char *)malloc(len + 1u);
  if (p) memcpy(p, s, len + 1u);
  return p;
}

static int hub_any_inflight_locked(const XnObserverHub *h) {
  if (h->active_removers > 0u) return 1;
  for (uint32_t i = 0u; i < XN_OBSERVER_MAX; i++) {
    if (h->slots[i].inflight_tickets > 0u || h->slots[i].inflight_callbacks > 0u) return 1;
  }
  return 0;
}

XnObserverHub *xnObserverHubCreate(void) {
  XnObserverHub *h = (XnObserverHub *)calloc(1u, sizeof *h);
  if (!h) return NULL;
  if (pthread_mutex_init(&h->mu, NULL) != 0) {
    free(h);
    return NULL;
  }
  if (pthread_cond_init(&h->cv, NULL) != 0) {
    pthread_mutex_destroy(&h->mu);
    free(h);
    return NULL;
  }
  atomic_init(&h->active_count, 0u);
  return h;
}

void xnObserverHubClose(XnObserverHub *hub) {
  if (!hub) return;
  pthread_mutex_lock(&hub->mu);
  hub->admission_closed = 1;
  recompute_hints_locked(hub);
  pthread_cond_broadcast(&hub->cv);
  pthread_mutex_unlock(&hub->mu);
}

void xnObserverHubDrain(XnObserverHub *hub) {
  if (!hub) return;
  // A callback thread must not wait here: it would deadlock.
  if (g_xn_obs_cb_depth > 0u) return;
  char *to_free[XN_OBSERVER_MAX];
  uint32_t nfree = 0u;
  pthread_mutex_lock(&hub->mu);
  hub->admission_closed = 1;
  recompute_hints_locked(hub);
  for (uint32_t i = 0u; i < XN_OBSERVER_MAX; i++) {
    if (hub->slots[i].state == SLOT_ACTIVE) hub->slots[i].state = SLOT_RETIRING;
  }
  while (hub_any_inflight_locked(hub)) {
    pthread_cond_wait(&hub->cv, &hub->mu);
  }
  for (uint32_t i = 0u; i < XN_OBSERVER_MAX; i++) {
    ObsSlot *s = &hub->slots[i];
    if (s->name_copy) {
      to_free[nfree++] = s->name_copy;
      s->name_copy = NULL;
    }
    memset(&s->obs, 0, sizeof s->obs);
    s->state = SLOT_FREE;
  }
  pthread_mutex_unlock(&hub->mu);
  for (uint32_t i = 0u; i < nfree; i++) free(to_free[i]);
}

void xnObserverHubDestroy(XnObserverHub *hub) {
  if (!hub) return;
  if (g_xn_obs_cb_depth > 0u) return;
  xnObserverHubClose(hub);
  xnObserverHubDrain(hub);
  pthread_cond_destroy(&hub->cv);
  pthread_mutex_destroy(&hub->mu);
  free(hub);
}

uint32_t xnObserverHubActive(const XnObserverHub *hub) {
  if (!hub) return 0u;
  return atomic_load_explicit((_Atomic uint32_t *)&hub->active_count, memory_order_acquire);
}

XnObserverId xnObserverHubAdd(XnObserverHub *hub, const XnObserver *obs, int *out_err) {
  if (out_err) *out_err = 0;
  if (!hub || !obs) {
    if (out_err) *out_err = -EINVAL;
    return 0u;
  }
  if (obs->struct_size < XN_OBSERVER_V1_SIZE ||
      obs->abi_version != XN_OBSERVER_ABI_VERSION ||
      obs->flags != 0u ||
      (obs->caps & ~XN_OBS_CAP_KNOWN_MASK) != 0u ||
      !obs->name || !obs->name[0]) {
    if (out_err) *out_err = -EINVAL;
    return 0u;
  }
  // Unknown tail bytes beyond sizeof(XnObserver) must be zero.
  if (obs->struct_size > sizeof(XnObserver)) {
    const uint8_t *tail = (const uint8_t *)obs + sizeof(XnObserver);
    size_t tail_len = (size_t)obs->struct_size - sizeof(XnObserver);
    for (size_t i = 0u; i < tail_len; i++) {
      if (tail[i] != 0u) {
        if (out_err) *out_err = -EINVAL;
        return 0u;
      }
    }
  }

  XnObserver copy;
  memset(&copy, 0, sizeof copy);
  size_t copy_len = obs->struct_size < sizeof(XnObserver) ? (size_t)obs->struct_size : sizeof(XnObserver);
  memcpy(&copy, obs, copy_len);
  copy.struct_size = (uint32_t)sizeof(XnObserver);

  char *ncopy = dup_name(obs->name);
  if (!ncopy) {
    if (out_err) *out_err = -ENOMEM;
    return 0u;
  }

  pthread_mutex_lock(&hub->mu);
  if (hub->admission_closed) {
    pthread_mutex_unlock(&hub->mu);
    free(ncopy);
    if (out_err) *out_err = -ESHUTDOWN;
    return 0u;
  }
  uint32_t free_idx = XN_OBSERVER_MAX;
  for (uint32_t i = 0u; i < XN_OBSERVER_MAX; i++) {
    ObsSlot *s = &hub->slots[i];
    if (s->state != SLOT_FREE && s->name_copy && strcmp(s->name_copy, ncopy) == 0) {
      pthread_mutex_unlock(&hub->mu);
      free(ncopy);
      if (out_err) *out_err = -EEXIST;
      return 0u;
    }
    if (s->state == SLOT_FREE && free_idx == XN_OBSERVER_MAX) free_idx = i;
  }
  if (free_idx == XN_OBSERVER_MAX) {
    pthread_mutex_unlock(&hub->mu);
    free(ncopy);
    if (out_err) *out_err = -ENOSPC;
    return 0u;
  }

  uint64_t gen = (hub->next_gen + 1ull) & OBS_GEN_MASK;
  if (gen == 0ull) gen = 1ull;
  hub->next_gen = gen;

  ObsSlot *s = &hub->slots[free_idx];
  s->state = SLOT_ACTIVE;
  s->gen = gen;
  s->obs = copy;
  s->obs.name = ncopy;
  s->name_copy = ncopy;
  s->inflight_tickets = 0u;
  s->inflight_callbacks = 0u;
  recompute_hints_locked(hub);
  pthread_mutex_unlock(&hub->mu);
  return (gen << 8) | (uint64_t)free_idx;
}

int xnObserverHubRemove(XnObserverHub *hub, XnObserverId id) {
  if (!hub || !id) return -EINVAL;
  // Before taking the lock or changing state: from inside a callback this would deadlock.
  if (g_xn_obs_cb_depth > 0u) return -EDEADLK;

  uint32_t idx = (uint32_t)(id & 0xFFu);
  uint64_t gen = (id >> 8) & OBS_GEN_MASK;
  if (idx >= XN_OBSERVER_MAX || gen == 0ull) return -ENOENT;

  char *old_name = NULL;
  pthread_mutex_lock(&hub->mu);
  ObsSlot *s = &hub->slots[idx];
  if (s->state == SLOT_FREE || s->gen != gen) {
    int rc = hub->admission_closed ? -ESHUTDOWN : -ENOENT;
    pthread_mutex_unlock(&hub->mu);
    return rc;
  }
  if (s->state == SLOT_ACTIVE) {
    s->state = SLOT_RETIRING;
    recompute_hints_locked(hub);
  }
  // Track concurrent external removers so Drain waits for us and co-removers join cleanly.
  hub->active_removers++;
  while (s->state == SLOT_RETIRING && s->gen == gen &&
         (s->inflight_tickets > 0u || s->inflight_callbacks > 0u)) {
    pthread_cond_wait(&hub->cv, &hub->mu);
  }
  if (s->state == SLOT_RETIRING && s->gen == gen) {
    old_name = s->name_copy;
    s->name_copy = NULL;
    memset(&s->obs, 0, sizeof s->obs);
    s->state = SLOT_FREE;
    pthread_cond_broadcast(&hub->cv);
  }
  hub->active_removers--;
  if (hub->active_removers == 0u) pthread_cond_broadcast(&hub->cv);
  pthread_mutex_unlock(&hub->mu);
  free(old_name);
  return 0;
}

int xnObserverHubTryRemove(XnObserverHub *hub, XnObserverId id) {
  if (!hub || !id) return 1;
  uint32_t idx = (uint32_t)(id & 0xFFu);
  uint64_t gen = (id >> 8) & OBS_GEN_MASK;
  if (idx >= XN_OBSERVER_MAX || gen == 0ull) return 1;

  char *old_name = NULL;
  int removed = 0;
  pthread_mutex_lock(&hub->mu);
  ObsSlot *s = &hub->slots[idx];
  if (s->state == SLOT_FREE || s->gen != gen) {
    removed = 1;
  } else {
    if (s->state == SLOT_ACTIVE) {
      s->state = SLOT_RETIRING;
      recompute_hints_locked(hub);
    }
    if (s->inflight_tickets == 0u && s->inflight_callbacks == 0u) {
      old_name = s->name_copy;
      s->name_copy = NULL;
      memset(&s->obs, 0, sizeof s->obs);
      s->state = SLOT_FREE;
      pthread_cond_broadcast(&hub->cv);
      removed = 1;
    }
  }
  pthread_mutex_unlock(&hub->mu);
  free(old_name);
  return removed;
}

int xnObserverHubTicketBegin(XnObserverHub *hub, XnObsTicketBegin *b, XnObsTicketToken *out_tok) {
  if (out_tok) memset(out_tok, 0, sizeof *out_tok);
  if (!hub || !b || !out_tok) return 0;

  XnObserver cbs[XN_OBSERVER_MAX];
  uint32_t idxs[XN_OBSERVER_MAX];
  uint32_t ncbs = 0u;

  pthread_mutex_lock(&hub->mu);
  if (hub->admission_closed) {
    pthread_mutex_unlock(&hub->mu);
    return 0;
  }
  for (uint32_t i = 0u; i < XN_OBSERVER_MAX; i++) {
    ObsSlot *s = &hub->slots[i];
    if (s->state != SLOT_ACTIVE) continue;
    out_tok->slot_mask |= (1ull << i);
    out_tok->gens[i] = s->gen;
    out_tok->active_caps |= s->obs.caps;
    s->inflight_tickets++;
    if (s->obs.ticket_begin) {
      s->inflight_callbacks++;
      cbs[ncbs] = s->obs;
      idxs[ncbs] = i;
      ncbs++;
    }
  }
  pthread_mutex_unlock(&hub->mu);

  if (out_tok->slot_mask == 0ull) return 0;
  b->active_caps = out_tok->active_caps;

  if (ncbs > 0u) {
    g_xn_obs_cb_depth++;
    for (uint32_t k = 0u; k < ncbs; k++) cbs[k].ticket_begin(cbs[k].ctx, b);
    g_xn_obs_cb_depth--;

    pthread_mutex_lock(&hub->mu);
    int wake = 0;
    for (uint32_t k = 0u; k < ncbs; k++) {
      ObsSlot *s = &hub->slots[idxs[k]];
      if (s->inflight_callbacks > 0u) s->inflight_callbacks--;
      if (s->inflight_callbacks == 0u && s->inflight_tickets == 0u) wake = 1;
    }
    if (wake) pthread_cond_broadcast(&hub->cv);
    pthread_mutex_unlock(&hub->mu);
  }
  return 1;
}

static uint32_t gather_token_callbacks(XnObserverHub *hub, const XnObsTicketToken *tok,
                                       int which, XnObserver out_cbs[XN_OBSERVER_MAX],
                                       uint32_t out_idxs[XN_OBSERVER_MAX]) {
  uint32_t n = 0u;
  uint64_t mask = tok->slot_mask;
  pthread_mutex_lock(&hub->mu);
  for (uint32_t i = 0u; i < XN_OBSERVER_MAX && mask; i++) {
    if (!(mask & (1ull << i))) continue;
    mask &= ~(1ull << i);
    ObsSlot *s = &hub->slots[i];
    if (s->state == SLOT_FREE || s->gen != tok->gens[i]) continue;
    int has_fn = 0;
    if (which == 0) has_fn = (s->obs.pass_begin != NULL);
    else if (which == 1) has_fn = (s->obs.pass_end != NULL);
    else if (which == 2) has_fn = (s->obs.ticket_end != NULL);
    else if (which == 3) has_fn = (s->obs.ticket_completed != NULL);
    if (!has_fn) continue;
    s->inflight_callbacks++;
    out_cbs[n] = s->obs;
    out_idxs[n] = i;
    n++;
  }
  pthread_mutex_unlock(&hub->mu);
  return n;
}

static void release_callback_refs(XnObserverHub *hub, const uint32_t idxs[XN_OBSERVER_MAX], uint32_t n) {
  if (!n) return;
  pthread_mutex_lock(&hub->mu);
  int wake = 0;
  for (uint32_t k = 0u; k < n; k++) {
    ObsSlot *s = &hub->slots[idxs[k]];
    if (s->inflight_callbacks > 0u) s->inflight_callbacks--;
    if (s->inflight_callbacks == 0u && s->inflight_tickets == 0u) wake = 1;
  }
  if (wake) pthread_cond_broadcast(&hub->cv);
  pthread_mutex_unlock(&hub->mu);
}

void xnObserverHubPassBegin(XnObserverHub *hub, const XnObsTicketToken *tok, const XnObsPassBegin *p) {
  if (!hub || !tok || !tok->slot_mask || !p) return;
  XnObserver cbs[XN_OBSERVER_MAX];
  uint32_t idxs[XN_OBSERVER_MAX];
  uint32_t n = gather_token_callbacks(hub, tok, 0, cbs, idxs);
  if (!n) return;
  g_xn_obs_cb_depth++;
  for (uint32_t k = 0u; k < n; k++) cbs[k].pass_begin(cbs[k].ctx, p);
  g_xn_obs_cb_depth--;
  release_callback_refs(hub, idxs, n);
}

void xnObserverHubPassEnd(XnObserverHub *hub, const XnObsTicketToken *tok, const XnObsPassEnd *p) {
  if (!hub || !tok || !tok->slot_mask || !p) return;
  XnObserver cbs[XN_OBSERVER_MAX];
  uint32_t idxs[XN_OBSERVER_MAX];
  uint32_t n = gather_token_callbacks(hub, tok, 1, cbs, idxs);
  if (!n) return;
  g_xn_obs_cb_depth++;
  for (uint32_t k = 0u; k < n; k++) cbs[k].pass_end(cbs[k].ctx, p);
  g_xn_obs_cb_depth--;
  release_callback_refs(hub, idxs, n);
}

void xnObserverHubTicketEnd(XnObserverHub *hub, const XnObsTicketToken *tok, const XnObsTicketEnd *e) {
  if (!hub || !tok || !tok->slot_mask || !e) return;
  XnObserver cbs[XN_OBSERVER_MAX];
  uint32_t idxs[XN_OBSERVER_MAX];
  uint32_t n = gather_token_callbacks(hub, tok, 2, cbs, idxs);
  if (!n) return;
  g_xn_obs_cb_depth++;
  for (uint32_t k = 0u; k < n; k++) cbs[k].ticket_end(cbs[k].ctx, e);
  g_xn_obs_cb_depth--;
  release_callback_refs(hub, idxs, n);
}

static void complete_detached_token(XnObserverHub *hub, const XnObsTicketToken *local, const XnObsTicketDone *d) {
  XnObserver cbs[XN_OBSERVER_MAX];
  uint32_t idxs[XN_OBSERVER_MAX];
  uint32_t n = gather_token_callbacks(hub, local, 3, cbs, idxs);
  if (n > 0u) {
    g_xn_obs_cb_depth++;
    for (uint32_t k = 0u; k < n; k++) cbs[k].ticket_completed(cbs[k].ctx, d);
    g_xn_obs_cb_depth--;
  }
  pthread_mutex_lock(&hub->mu);
  int wake = 0;
  for (uint32_t k = 0u; k < n; k++) {
    ObsSlot *s = &hub->slots[idxs[k]];
    if (s->inflight_callbacks > 0u) s->inflight_callbacks--;
  }
  uint64_t mask = local->slot_mask;
  for (uint32_t i = 0u; i < XN_OBSERVER_MAX && mask; i++) {
    if (!(mask & (1ull << i))) continue;
    mask &= ~(1ull << i);
    ObsSlot *s = &hub->slots[i];
    if (s->state != SLOT_FREE && s->gen == local->gens[i] && s->inflight_tickets > 0u) {
      s->inflight_tickets--;
      if (s->inflight_tickets == 0u && s->inflight_callbacks == 0u) wake = 1;
    }
  }
  if (wake) pthread_cond_broadcast(&hub->cv);
  pthread_mutex_unlock(&hub->mu);
}

void xnObserverHubTicketComplete(XnObserverHub *hub, XnObsTicketToken *tok, const XnObsTicketDone *d) {
  if (!hub || !tok || !d || !tok->slot_mask) return;
  XnObsTicketToken local = *tok;
  memset(tok, 0, sizeof *tok);
  complete_detached_token(hub, &local, d);
}

void xnObserverHubTicketAbort(XnObserverHub *hub, XnObsTicketToken *tok,
                              uint64_t ticket, uint64_t frame_3d, uint32_t hw_queue,
                              uint32_t npasses, const char *reason_text) {
  if (!tok) return;
  XnObsTicketToken local = *tok;
  memset(tok, 0, sizeof *tok);
  if (!hub || !local.slot_mask) return;
  XnObsTicketDone ad;
  memset(&ad, 0, sizeof ad);
  ad.struct_size = (uint32_t)sizeof ad;
  ad.flags = XN_OBS_DONE_FAILED | XN_OBS_DONE_ABORTED;
  ad.ticket = ticket;
  ad.frame_3d = frame_3d;
  ad.hw_queue = hw_queue;
  ad.npasses = npasses;
  ad.fault_count = 0u;
  ad.fault_op = UINT32_MAX;
  ad.wall_ms = 0.0;
  ad.error_text = reason_text;
  ad.pass_times = NULL;
  ad.npass_times = 0u;
  ad.pass_time_stride = 0u;
  complete_detached_token(hub, &local, &ad);
}
