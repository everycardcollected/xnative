// What the ledger has committed out of a residency set, on its way to its last release (mem.m). Until that release Metal still has the memory, and the
// ledger no longer counts it: this is where it can be seen. A serial queue of the class UTILITY lets go of one batch after the other, in the order
// they came. Pure C with libdispatch, header only.
#ifndef XN_RELEASE_H
#define XN_RELEASE_H
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include "xn_ledger.h"   // XnReleaseStats

typedef struct XnReleaseBatch { struct XnReleaseBatch *next; void *what; uint64_t n, bytes, at; } XnReleaseBatch;
typedef struct XnRelease {
  pthread_mutex_t mu;
  XnReleaseBatch *head, *last;   // head is the one under way, if any
  XnReleaseStats s;              // without oldest_ns
  dispatch_queue_t q;
  void (*let_go)(void *what);
} XnRelease;

static uint64_t xnReleaseNow(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static int xnReleaseInit(XnRelease *r, void (*let_go)(void *what)) {
  *r = (XnRelease){.let_go = let_go};
  pthread_mutex_init(&r->mu, NULL);
  r->q = dispatch_queue_create("mem.ledger.release", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
  return r->q != NULL;
}
static void xnReleaseOne(void *arg) {
  XnRelease *r = arg;
  pthread_mutex_lock(&r->mu);
  XnReleaseBatch *b = r->head;   // stays the head: only this queue takes it off
  pthread_mutex_unlock(&r->mu);
  r->let_go(b->what);
  pthread_mutex_lock(&r->mu);
  if (!(r->head = b->next)) r->last = NULL;
  r->s.waiting -= b->n; r->s.waiting_bytes -= b->bytes;
  pthread_mutex_unlock(&r->mu);
  free(b);
}
// Hands over n objects of `bytes` in all, as one batch.
static void xnReleasePut(XnRelease *r, void *what, uint64_t n, uint64_t bytes) {
  XnReleaseBatch *b = malloc(sizeof *b);
  if (!b) { r->let_go(what); return; }
  *b = (XnReleaseBatch){NULL, what, n, bytes, xnReleaseNow()};
  pthread_mutex_lock(&r->mu);
  if (r->last) r->last->next = b; else r->head = b;
  r->last = b;
  r->s.batches++; r->s.objects += n;
  r->s.waiting += n; r->s.waiting_bytes += bytes;
  if (r->s.waiting_bytes > r->s.most_bytes) r->s.most_bytes = r->s.waiting_bytes;
  pthread_mutex_unlock(&r->mu);
  dispatch_async_f(r->q, r, xnReleaseOne);
}
// Until all that was handed over before the call is let go. Not from inside let_go.
static void xnReleaseNothing(void *arg) { (void)arg; }
static void xnReleaseWait(XnRelease *r) { dispatch_sync_f(r->q, NULL, xnReleaseNothing); }
static XnReleaseStats xnReleaseStatsGet(XnRelease *r) {
  pthread_mutex_lock(&r->mu);
  XnReleaseStats s = r->s;
  if (r->head) s.oldest_ns = xnReleaseNow() - r->head->at;
  pthread_mutex_unlock(&r->mu);
  return s;
}
#endif
