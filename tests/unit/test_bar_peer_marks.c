// xnBarPeerMarks (src/exec/exec_bar_vis.h) over sequences of tickets and presents, with the simpler rule beside it that counts presents as marks.
//
// Queue 0 waits for work of queues 1 and 2. The wait is only the order; the first readers behind it also need a cache barrier, and they get one
// when the ticket that asks for the wait marks its barrier state. A present waits on queue 0 as well, but has no barrier state to mark.
#include <stdint.h>
#include <stdio.h>
#include "exec_bar_vis.h"

static uint32_t g_checks, g_fails;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct { uint64_t waited[3], marked[3]; int own; uint32_t missed; } Queue0;
static void waits(Queue0 *q, uint32_t src, uint64_t v) { if (v > q->waited[src]) q->waited[src] = v; }   // hw_emit_waits_ex: also when the work has already ended
// A ticket that asks for `v` of queue `src`, begun and committed. Is the peer's work marked?
static int ticket(Queue0 *q, uint32_t src, uint64_t v) {
  uint64_t want[3] = {0, 0, 0};
  want[src] = v;
  const uint32_t m = xnBarPeerMarks(0u, 3u, want, q->waited, q->marked, q->own, &q->missed);
  if ((m & 1u << src) && v > q->marked[src]) q->marked[src] = v;
  waits(q, src, v);
  return m == 1u << src;
}

int main(void) {
  for (int own = 0; own < 2; own++) {
    for (uint32_t src = 1; src < 3; src++) {
      // An upload (or compute) ends as 100, nothing in between: both rules mark it, once.
      Queue0 q = {.own = own};
      CHECK(ticket(&q, src, 100) && !q.missed, "own %d: the first ticket marks", own);
      CHECK(!ticket(&q, src, 100) && !q.missed, "own %d: the second does not", own);
      CHECK(ticket(&q, src, 101), "own %d: newer work is marked again", own);
      // The present waits for it first. The simpler rule leaves the ticket behind it without the mark.
      q = (Queue0){.own = own};
      waits(&q, src, 100);
      CHECK(ticket(&q, src, 100) == own && q.missed == 1u << src, "own %d: behind a present", own);
      CHECK(!ticket(&q, src, 100) && (q.missed != 0) == !own, "own %d: once is enough", own);
      // Marked up to 90; the present takes 99, and the game's own wait for 99 comes a ticket later (which waits for nothing new itself).
      q = (Queue0){.own = own};
      CHECK(ticket(&q, src, 90), "own %d: 90", own);
      waits(&q, src, 99);
      CHECK(!ticket(&q, src, 90) && !q.missed, "own %d: a ticket that asks for nothing new is not marked", own);
      CHECK(ticket(&q, src, 99) == own, "own %d: the wait that comes late", own);
      // Never less than the simpler rule: a new queue after a GPU error has waited for nothing, whatever the marks say.
      q = (Queue0){.own = own, .marked = {200, 200, 200}};
      CHECK(ticket(&q, src, 100), "own %d: not waited for is always marked", own);
    }
    // Its own queue is no peer, and each peer stands for itself.
    const uint64_t want[3] = {500, 10, 20}, waited[3] = {0, 10, 20}, marked[3] = {0, 10, 5};
    uint32_t missed = 0;
    const uint32_t m = xnBarPeerMarks(0u, 3u, want, waited, marked, own, &missed);
    CHECK(m == (own ? 4u : 0u) && missed == 4u, "own %d: only queue 2 (%#x, %#x)", own, m, missed);
  }
  printf("test_bar_peer_marks: %u checks, %u failed\n", g_checks, g_fails);
  return g_fails != 0;
}
