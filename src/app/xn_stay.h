// xn_stay.h: pages of the game's streaming pool stay at their address (xnative_stay.inc). Pure code: no
// Metal, no game. Tested by tests/unit/test_stay_put.c (XN_STAY_PLANT: its planted faults).
//
// The game's one function for this (+0xf2c470, xnative_pool.inc) works through a batch of commands: map addresses to pages
// from the front of a queue of free pages, or unmap addresses and put their pages at the back. A page is only ever mapped
// fresh from the queue, so what it holds then counts for nothing. Here an unmapped address KEEPS its page, still mapped,
// and the page is not put into the queue. When the game maps the address again it gets that page, and there is nothing to
// edit. The game's own table is told what it expects either way. What is left of a batch runs in the game's function.
//
// A kept page is used again only once all GPU work that was handed over before the unmap has ended ("proven"). Else its
// address gives the page up and takes a fresh one, as without the switch. The game hands out the address it got back last
// first, so that would be a third of them. Therefore the game's hold on an unmapped address is dropped only once its page is
// proven: until then the game chooses other addresses, whose pages are ready.
//
// Addresses are page numbers inside the game's window. Side A is the address the processor uses, side B the GPU's.
// All of it runs under one lock of the caller's; the calls that touch the game's table also under the game's pool lock.
#ifndef XN_STAY_H
#define XN_STAY_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define XN_STAY_NONE UINT32_MAX
enum { XN_STAY_A = 1, XN_STAY_B = 2, XN_STAY_AB = 3, XN_STAY_KEPT = 4,
       XN_STAY_PEND = 8,    // mapped by this batch and not done yet: its page or one of its sides is still missing
       XN_STAY_ODD = 16 };  // mapped twice without an unmap between: its sides may show different pages, never kept

typedef struct { uint32_t phys, prev, next, epoch; uint8_t side; } XnStayV;
typedef struct { uint32_t v, phys; uint8_t side; } XnStayEdit;   // for the caller: these sides of v
typedef struct { XnStayEdit *at; uint32_t n, cap; } XnStayList;
typedef struct { uint32_t v, epoch; } XnStayDrop;
typedef struct {
  uint64_t maps, hits, unproven, fresh, unmaps, kept, passed, reclaimed, sides_added, odd, refused, batches, empty;
} XnStayStats;
typedef struct {
  XnStayV *v;
  uint32_t nv, np, head, tail, nkept;   // head: kept longest
  XnStayList out, add;                  // sides to unmap (their pages go back to the queue), sides to map, before the batch runs
  uint32_t *cmd, ncmd, ccmd;            // what is left of the batch
  uint32_t *pend, npend, cpend;
  XnStayDrop *drop;                     // ring: addresses whose hold is still to be dropped, in the order of their epochs
  uint32_t ndrop, dropat, cdrop;
  uint32_t need;                        // pages the rest of the batch takes
  int failed;                           // no memory: the caller stops using this
  XnStayStats s;
} XnStay;
typedef struct {
  void *ctx;
  uint32_t (*unmap)(void *ctx, uint32_t v);          // as the game's own, without its last step: forget v's page. NONE: refused
  void (*drop)(void *ctx, uint32_t v);               // the last step: drop the hold on v
  void (*set)(void *ctx, uint32_t v, uint32_t p);    // the game's own: v has page p
  uint32_t (*get)(void *ctx, uint32_t v);            // the page the game's table has for v, or NONE
  int (*proven)(void *ctx, uint32_t epoch);
} XnStayIo;

static inline int xnStayInit(XnStay *s, uint32_t nv, uint32_t np) {
  memset(s, 0, sizeof *s);
  if (!nv || !np || !(s->v = malloc((size_t)nv * sizeof *s->v))) return 0;
  for (uint32_t i = 0; i < nv; i++) s->v[i] = (XnStayV){XN_STAY_NONE, XN_STAY_NONE, XN_STAY_NONE, 0, 0};
  s->nv = nv; s->np = np; s->head = s->tail = XN_STAY_NONE;
  return 1;
}
static inline void xnStayFree(XnStay *s) { free(s->v); free(s->out.at); free(s->add.at); free(s->cmd); free(s->pend); free(s->drop); memset(s, 0, sizeof *s); }

static inline int xnStayGrow(XnStay *s, void **at, uint32_t n, uint32_t *cap, size_t one) {
  if (n < *cap) return 1;
  const uint32_t c = *cap ? *cap * 2 : 256;
  void *p = realloc(*at, c * one);
  if (!p) { s->failed = 1; return 0; }
  *at = p; *cap = c;
  return 1;
}
static inline void xnStayPut(XnStay *s, XnStayList *l, uint32_t v, uint32_t phys, uint8_t side) {
  if (xnStayGrow(s, (void **)&l->at, l->n, &l->cap, sizeof *l->at)) l->at[l->n++] = (XnStayEdit){v, phys, side};
}
static inline void xnStayUnlink(XnStay *s, uint32_t v) {
  XnStayV *x = &s->v[v];
  if (x->prev == XN_STAY_NONE) s->head = x->next; else s->v[x->prev].next = x->next;
  if (x->next == XN_STAY_NONE) s->tail = x->prev; else s->v[x->next].prev = x->prev;
  x->prev = x->next = XN_STAY_NONE;
  x->side &= (uint8_t)~XN_STAY_KEPT;
  s->nkept--;
}
// v gives its kept page up: the caller unmaps it and puts the page into the queue. again: sides this batch maps anew, where the
// new mapping takes the place of the old one, as it does when the game unmaps and maps an address in one batch.
static inline void xnStayGiveUp(XnStay *s, uint32_t v, uint8_t again) {
  XnStayV *x = &s->v[v];
  xnStayUnlink(s, v);
#if XN_STAY_PLANT == 5   // planted: only the processor's side is unmapped
  xnStayPut(s, &s->out, v, x->phys, x->side & XN_STAY_A & (uint8_t)~again);
#else
  xnStayPut(s, &s->out, v, x->phys, x->side & XN_STAY_AB & (uint8_t)~again);
#endif
  x->phys = XN_STAY_NONE; x->side = 0;
}
static inline void xnStayEmit(XnStay *s, uint32_t kind, uint32_t v) {
  if (s->ncmd) {
    uint32_t *l = &s->cmd[s->ncmd - 1];
    const uint32_t n = (*l & 0xff) + 1;
    if (*l >> 29 == kind && n < 256 && (*l >> 8 & 0x1fffff) + n == v) { ++*l; return; }
  }
  if (xnStayGrow(s, (void **)&s->cmd, s->ncmd, &s->ccmd, sizeof *s->cmd)) s->cmd[s->ncmd++] = kind << 29 | v << 8;
}
static inline void xnStayPend(XnStay *s, uint32_t v) {
  s->v[v].side |= XN_STAY_PEND;
  if (xnStayGrow(s, (void **)&s->pend, s->npend, &s->cpend, sizeof *s->pend)) s->pend[s->npend++] = v;
}
// Kinds 0-2 map (both sides, A, B), 3-5 unmap (both, A, B).
static inline uint8_t xnStaySides(uint32_t kind) { return kind % 3 == 0 ? XN_STAY_AB : kind % 3 == 1 ? XN_STAY_A : XN_STAY_B; }

static inline void xnStayMap(XnStay *s, const XnStayIo *io, uint32_t kind, uint32_t v) {
  XnStayV *x = &s->v[v];
  const uint8_t want = xnStaySides(kind);
  s->s.maps++;
  if (x->side & XN_STAY_KEPT) {
#if XN_STAY_PLANT == 1   // planted: a kept page is used again while the GPU may still read it
    if (1) {
#else
    if (io->proven(io->ctx, x->epoch)) {
#endif
      xnStayUnlink(s, v);
      const uint8_t more = want & (uint8_t)~x->side;
#if XN_STAY_PLANT == 2   // planted: a side that was not mapped stays unmapped
      if (more) s->s.sides_added++;
#else
      if (more) {   // from here to the end of the batch it is as if just mapped: the side is not there yet
        xnStayPut(s, &s->add, v, x->phys, more);
        s->s.sides_added++;
        xnStayPend(s, v);
      }
#endif
      x->side |= want;
      io->set(io->ctx, v, x->phys);
      s->s.hits++;
      return;
    }
    s->s.unproven++;
    xnStayGiveUp(s, v, want);
  } else if (x->side & XN_STAY_AB) {
    x->side |= XN_STAY_ODD;
    s->s.odd++;
  } else s->s.fresh++;
  xnStayEmit(s, kind, v);
  s->need++;
  x->side |= want;
  xnStayPend(s, v);
}
static inline void xnStayUnmap(XnStay *s, const XnStayIo *io, uint32_t kind, uint32_t v, int keep, uint32_t epoch) {
  XnStayV *x = &s->v[v];
  const uint8_t gone = xnStaySides(kind);
  s->s.unmaps++;
#if XN_STAY_PLANT != 8   // planted: a second unmap goes to the game's function, and the entry stays kept without a page
  if (x->side & XN_STAY_KEPT) { s->s.refused++; return; }   // unmapped already: the game's table has no page for it
#endif
#if XN_STAY_PLANT == 3   // planted: an unmap that follows its map in one batch is taken for an ordinary one
  const int plain = !(x->side & XN_STAY_ODD);
#else
  const int plain = !(x->side & (XN_STAY_ODD | XN_STAY_PEND));
#endif
  if (keep && plain && x->side & XN_STAY_AB && !(x->side & XN_STAY_KEPT)) {
    const uint32_t p = io->unmap(io->ctx, v);
    if (p == XN_STAY_NONE) { s->s.refused++; return; }   // the game does nothing with such an address either, but for a broken queue
    if (p < s->np) {
      x->phys = p;
      x->epoch = epoch;
      x->side |= XN_STAY_KEPT;
      x->prev = s->tail; x->next = XN_STAY_NONE;
      if (s->tail == XN_STAY_NONE) s->head = v; else s->v[s->tail].next = v;
      s->tail = v;
      s->nkept++;
      s->s.kept++;
      if (s->ndrop == s->cdrop) {   // full: straightened out into a longer one
        const uint32_t c = s->cdrop ? s->cdrop * 2 : 1024;
        XnStayDrop *d = malloc(c * sizeof *d);
        if (!d) { s->failed = 1; io->drop(io->ctx, v); return; }
        for (uint32_t i = 0; i < s->ndrop; i++) d[i] = s->drop[(s->dropat + i) % s->cdrop];
        free(s->drop);
        s->drop = d; s->cdrop = c; s->dropat = 0;
      }
      s->drop[(s->dropat + s->ndrop++) % s->cdrop] = (XnStayDrop){v, epoch};
      return;
    }
  }
  // As the game does it. A side that an earlier use left mapped goes as well.
#if XN_STAY_PLANT == 4   // planted: it does not
  uint8_t all = gone;
#else
  uint8_t all = !(x->side & XN_STAY_KEPT) ? (x->side & XN_STAY_AB) | gone : gone;
#endif
  xnStayEmit(s, all == XN_STAY_AB ? 3 : all == XN_STAY_A ? 4 : 5, v);
  s->s.passed++;
  x->side &= (uint8_t)~(XN_STAY_ODD | XN_STAY_PEND | all);
  if (!(x->side & XN_STAY_AB)) x->phys = XN_STAY_NONE;
}

// 1. The batch: what is left of it goes to s->cmd, pages it takes to s->need. 0: a command outside the window, nothing done.
static inline int xnStayBatch(XnStay *s, const XnStayIo *io, const uint32_t *cmd, uint32_t n, int keep, uint32_t epoch) {
  s->out.n = s->add.n = s->ncmd = s->npend = s->need = 0;
  for (uint32_t i = 0; i < n; i++)
    if (cmd[i] >> 29 > 5 || (cmd[i] >> 8 & 0x1fffff) + (cmd[i] & 0xff) >= s->nv) return 0;
  for (; s->ndrop && io->proven(io->ctx, s->drop[s->dropat].epoch); s->ndrop--) {
    io->drop(io->ctx, s->drop[s->dropat].v);
    s->dropat = (s->dropat + 1) % s->cdrop;
  }
  for (uint32_t i = 0; i < n; i++)
    for (uint32_t k = 0, kind = cmd[i] >> 29, v = cmd[i] >> 8 & 0x1fffff; k <= (cmd[i] & 0xff); k++)
      if (kind <= 2) xnStayMap(s, io, kind, v + k); else xnStayUnmap(s, io, kind, v + k, keep, epoch);
  s->s.batches++;
  s->s.empty += !s->ncmd && !s->out.n && !s->add.n;
  return 1;
}
// 2. Takes the pages kept longest back, n of them. The caller unmaps s->out, then puts its pages into the queue.
static inline void xnStayReclaim(XnStay *s, uint32_t n) {
  for (; n && s->head != XN_STAY_NONE && !s->failed; n--) { xnStayGiveUp(s, s->head, 0); s->s.reclaimed++; }
}
// How many kept pages to take back when `shorter` pages are missing from the queue; what that doesn't cover comes from memory the pool
// has not used yet, `left` pages. This is the limit on what keeping pages may cost: the pool only grows while fewer than `cap` pages
// are kept, so it never holds more than the game's own most + cap + one batch and one block. tight: the Mac is short of memory, nothing
// more is taken for kept pages; they are used up first, as without a cap.
enum { XN_STAY_LUMP = 512 };
static inline uint32_t xnStayTakeBack(uint32_t nkept, uint32_t cap, int tight, uint32_t shorter, uint32_t left) {
#if XN_STAY_PLANT == 6   // planted: no limit
  if (!shorter || left >= shorter) return 0;
#elif XN_STAY_PLANT == 7   // planted: a short Mac changes nothing
  if (!shorter || (nkept < cap && left >= shorter)) return 0;
#else
  if (!shorter || (nkept < cap && !tight && left >= shorter)) return 0;
#endif
  (void)nkept; (void)cap; (void)tight;
  return shorter > XN_STAY_LUMP ? shorter : XN_STAY_LUMP;
}
// 3. After the game's function has run what was left.
static inline void xnStayRan(XnStay *s, const XnStayIo *io) {
  for (uint32_t i = 0; i < s->npend; i++) {
    XnStayV *x = &s->v[s->pend[i]];
    if (!(x->side & XN_STAY_PEND)) continue;
    x->side &= (uint8_t)~XN_STAY_PEND;
    x->phys = io->get(io->ctx, s->pend[i]);
  }
  s->npend = 0;
}
// The three counts the game's function sizes its lists by: pages on side A, page runs and commands on side B.
static inline void xnStayCounts(const uint32_t *cmd, uint32_t n, uint32_t out[3]) {
  out[0] = out[1] = out[2] = 0;
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t kind = cmd[i] >> 29, pages = (cmd[i] & 0xff) + 1, side = xnStaySides(kind);
    if (side & XN_STAY_A) out[0] += pages;
    if (side & XN_STAY_B) { out[1] += kind <= 2 ? pages : 1; out[2]++; }
  }
}

// Epochs: one for each batch that keeps something. Proven in order.
typedef struct { uint64_t arrival, ticket; int ready; } XnStayEpoch;
enum { XN_STAY_EPOCHS = 512 };
typedef struct { XnStayEpoch e[XN_STAY_EPOCHS]; uint32_t next, done; } XnStayClock;   // epochs [done, next) are open
typedef struct { void *ctx; int (*ready)(void *, uint64_t arrival, uint64_t *ticket); int (*ended)(void *, uint64_t ticket); } XnStayGpu;
static inline void xnStayPump(XnStayClock *c, const XnStayGpu *g) {
  for (uint32_t i = c->done; i != c->next; i++) {
    XnStayEpoch *e = &c->e[i % XN_STAY_EPOCHS];
    if (!e->ready && !(e->ready = g->ready(g->ctx, e->arrival, &e->ticket))) break;
  }
  while (c->done != c->next && c->e[c->done % XN_STAY_EPOCHS].ready && g->ended(g->ctx, c->e[c->done % XN_STAY_EPOCHS].ticket)) c->done++;
}
static inline uint32_t xnStayEpochOpen(XnStayClock *c, uint64_t arrival) {
  if (c->next - c->done == XN_STAY_EPOCHS) {   // full: the newest one stands for this batch too, from now on
    XnStayEpoch *e = &c->e[(c->next - 1) % XN_STAY_EPOCHS];
    *e = (XnStayEpoch){arrival, 0, 0};
    return c->next - 1;
  }
  c->e[c->next % XN_STAY_EPOCHS] = (XnStayEpoch){arrival, 0, 0};
  return c->next++;
}
static inline int xnStayProven(const XnStayClock *c, uint32_t epoch) { return (int32_t)(epoch - c->done) < 0; }
#endif
