// xn_retire.h: what waits to be let go (exec.c: released objects, rows, callbacks, storage to reclaim), sorted by what it waits for, so that
// nobody looks at an entry that cannot be due. All of it under Exec.lock.
//   wait: until every item queued before the release is encoded. In the order of release, so the first one that has to stay ends the look.
//   at:   its last ticket has not ended, by ticket. One number is enough for all hardware queues: `ended` only passes a ticket once every
//         ticket before it, on any queue, has ended (execFinish).
//   due:  to be let go by execFinish, by kind, the newest first. Rows and reclaims are not capped, objects and callbacks are.
#ifndef XN_RETIRE_H
#define XN_RETIRE_H
#include "exec.h"
#ifndef XN_RETIRE_RING
#define XN_RETIRE_RING 1024u   // more than EXEC_MAX_INFLIGHT + 256, the farthest that reclaim_gone looks ahead; a later ticket stays for another turn
#endif
typedef struct Gone { struct Gone *next; uint64_t ticket, after_arrival; ExecHandle handle; uint32_t row, row_gen; int deferred; void (*defer_fn)(void *); void *defer_ctx; uint32_t reclaim, tries; } Gone;  // reclaim: the storage reclaim of the dropped
                                                                                                                                                                                                              // `handle`
enum { XN_RETIRE_RECLAIM, XN_RETIRE_ROW, XN_RETIRE_OBJECT, XN_RETIRE_KINDS };
typedef struct { Gone *wait, *wait_last, *at[XN_RETIRE_RING], *due[XN_RETIRE_KINDS]; uint32_t n, objects; } XnRetire;   // n: all of them; objects: in due[XN_RETIRE_OBJECT]

static inline uint32_t xnRetireKind(const Gone *g) { return g->reclaim ? XN_RETIRE_RECLAIM : !g->defer_fn && !g->handle ? XN_RETIRE_ROW : XN_RETIRE_OBJECT; }
static inline void xnRetirePlace_(XnRetire *r, Gone *g, uint64_t ended) {
  const uint32_t k = xnRetireKind(g);
  const int now = g->ticket <= ended;
  Gone **const to = now ? &r->due[k] : &r->at[g->ticket % XN_RETIRE_RING];
  if (now && k == XN_RETIRE_OBJECT) r->objects++;
  g->deferred = 0; g->next = *to; *to = g;
}
static inline void xnRetirePut(XnRetire *r, Gone *g, uint64_t ended) { r->n++; xnRetirePlace_(r, g, ended); }   // g->ticket is known
static inline void xnRetireWait(XnRetire *r, Gone *g) {   // g->after_arrival: the newest arrival that exists, so never less than the last one's
  r->n++;
  g->deferred = 1; g->next = NULL;
  if (r->wait) r->wait_last->next = g; else r->wait = g;
  r->wait_last = g;
}
// oldest: the oldest arrival that is not encoded yet, UINT64_MAX: none. rt: the ticket that ends last of all that exist. Returns the entries looked at.
static inline uint32_t xnRetireResolve(XnRetire *r, uint64_t oldest, uint64_t rt, uint64_t ended) {
  uint32_t looked = 0;
  for (Gone *g; (g = r->wait); ) {
    looked++;
    if (g->after_arrival >= oldest) break;
    r->wait = g->next;
    if (rt > g->ticket) g->ticket = rt;   // the release may already name a later ticket (dev.row_retiring)
    xnRetirePlace_(r, g, ended);
  }
  return looked;
}
// `ended` has become t: call it for every ticket, one after the other.
static inline uint32_t xnRetireEnded(XnRetire *r, uint64_t t) {
  Gone *first[XN_RETIRE_KINDS] = {NULL}, **last[XN_RETIRE_KINDS];
  uint32_t looked = 0;
  for (uint32_t k = 0; k < XN_RETIRE_KINDS; k++) last[k] = &first[k];
  for (Gone **at = &r->at[t % XN_RETIRE_RING]; *at; looked++) {
    Gone *g = *at;
    if (g->ticket > t) { at = &g->next; continue; }
    const uint32_t k = xnRetireKind(g);
    *at = g->next; g->next = NULL;
    *last[k] = g; last[k] = &g->next;
    if (k == XN_RETIRE_OBJECT) r->objects++;
  }
  for (uint32_t k = 0; k < XN_RETIRE_KINDS; k++) { *last[k] = r->due[k]; r->due[k] = first[k]; }
  return looked;
}
static inline int xnRetireDue(const XnRetire *r) { return r->due[XN_RETIRE_RECLAIM] || r->due[XN_RETIRE_ROW] || r->due[XN_RETIRE_OBJECT]; }
// At most `most` of the due ones of kind k, as a list that is the caller's. *n: how many.
static inline Gone *xnRetireTake(XnRetire *r, uint32_t k, uint32_t most, uint32_t *n) {
  Gone *list = r->due[k], **at = &list;
  uint32_t got = 0;
  while (*at && got < most) { at = &(*at)->next; got++; }
  r->due[k] = *at; *at = NULL;
  r->n -= got;
  if (k == XN_RETIRE_OBJECT) r->objects -= got;
  *n = got;
  return list;
}
static inline void xnRetirePutAll(XnRetire *r, Gone *list, uint64_t ended) { for (Gone *g; (g = list); ) { list = g->next; xnRetirePut(r, g, ended); } }
static inline Gone *xnRetireEverything(XnRetire *r) {   // for the end: nothing is left, whatever it waited for
  Gone *all = NULL;
  for (uint32_t i = 0; i < XN_RETIRE_RING + XN_RETIRE_KINDS + 1u; i++) {
    Gone **const from = i < XN_RETIRE_RING ? &r->at[i] : i < XN_RETIRE_RING + XN_RETIRE_KINDS ? &r->due[i - XN_RETIRE_RING] : &r->wait;
    for (Gone *g; (g = *from); ) { *from = g->next; g->next = all; all = g; }
  }
  r->n = r->objects = 0;
  return all;
}
#endif
