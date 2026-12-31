// src/exec/xn_retire.h against the list it replaces. test_retire.py plants faults. CPU only.
// Random work on three hardware queues whose tickets end out of order; objects, rows and callbacks are released in between, some naming a later
// ticket, and come back to be reclaimed. After each step both must let the same ones go, and post execFinish in the same cases. Apart from
// the old list, what goes may not be used by any queued work or by any ticket that has not ended; and in the end nothing may be left.
// With a cap on objects the two may choose different ones, but as many.
#define XN_RETIRE_RING 8u   // small, so that tickets go round it
#include "xn_retire.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { LANES = 5, STEPS = 700, MAX_ID = STEPS + 1, MAX_T = 8192, ROOM = 4096 };
typedef struct { uint64_t arrival; uint32_t use[3]; } Work;
typedef struct { uint64_t ticket[16]; uint32_t nt, queued, released, went; } Thing;   // queued: work that uses it and is not encoded
static struct { Work w[STEPS]; uint32_t head, tail; } lane[LANES];
static Thing thing[MAX_ID];
static uint8_t done[MAX_T], hw[MAX_T];
static uint64_t seed, arrivals, running, committed, open_ticket, ended;
static uint32_t things, cap, open_hw, open_items;
static Gone *old;
static XnRetire new;
static int bad;
#define CHECK(x, ...) do { if (!(x) && bad++ < 5) { printf("FAIL " __VA_ARGS__); printf(": %s\n", #x); } } while (0)
static uint32_t rnd(uint32_t n) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (uint32_t)((seed >> 11) % n); }

// the plain list that retired objects are compared with
static uint64_t oldest(void) {
  uint64_t m = running ? running : UINT64_MAX;
  for (uint32_t l = 0; l < LANES; l++) if (lane[l].head < lane[l].tail && lane[l].w[lane[l].head].arrival < m) m = lane[l].w[lane[l].head].arrival;
  return m;
}
static uint64_t retire_ticket(void) { return open_ticket ? open_ticket : committed; }
static int old_resolve(void) {
  const uint64_t rt = retire_ticket();
  for (Gone *g = old; g; g = g->next) if (g->deferred && !(oldest() <= g->after_arrival)) { g->deferred = 0; if (rt > g->ticket) g->ticket = rt; }
  for (Gone *g = old; g; g = g->next) if (!g->deferred && g->ticket <= ended) return 1;
  return 0;
}
static void add(Gone g) {   // to both
  Gone *a = malloc(sizeof *a), *b = malloc(sizeof *b);
  if (!a || !b) abort();
  if (g.deferred) {
    g.after_arrival = arrivals;
    if (!(oldest() <= arrivals)) { g.deferred = 0; if (retire_ticket() > g.ticket) g.ticket = retire_ticket(); }
  }
  *a = g; a->next = old; old = a;
  *b = g;
  if (b->deferred) xnRetireWait(&new, b); else xnRetirePut(&new, b, ended);
}

// what goes
static void allowed(const Gone *g) {   // knows nothing of either list
  const uint32_t id = g->handle ? g->handle : g->row;
  Thing *t = &thing[id];
  CHECK(!t->queued, "%s %u goes while queued work uses it", g->reclaim ? "storage" : "thing", id);
  for (uint32_t i = 0; i < t->nt; i++) CHECK(done[t->ticket[i]], "thing %u goes before ticket %llu has ended", id, (unsigned long long)t->ticket[i]);
  if (g->reclaim) CHECK(t->went, "storage of %u goes before the object", id); else { CHECK(t->released && !t->went, "thing %u goes twice", id); t->went = 1; }
}
static int by_id(const void *a, const void *b) { const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return (x > y) - (x < y); }
static uint64_t id_of(const Gone *g) { return (uint64_t)xnRetireKind(g) << 32 | (g->handle ? g->handle : g->row); }
static uint32_t kind_was(const Gone *g) {   // as exec.c told them apart, not xnRetireKind
  if (g->reclaim) return XN_RETIRE_RECLAIM;
  const int row_only = (!g->defer_fn && g->handle == 0u);
  return row_only ? XN_RETIRE_ROW : XN_RETIRE_OBJECT;
}
static uint32_t pass(uint32_t *took) {   // one of execFinish's: how many went
  static uint64_t a[ROOM], b[ROOM];
  uint32_t na[XN_RETIRE_KINDS] = {0}, nb[XN_RETIRE_KINDS] = {0}, n = 0, m = 0, left = 0, had = *took;
  (void)old_resolve();
  for (Gone **at = &old; *at; ) {
    Gone *g = *at;
    const uint32_t k = kind_was(g);
    if (g->deferred || g->ticket > ended) { at = &g->next; continue; }
    if (k == XN_RETIRE_OBJECT && cap && had >= cap) { left++; at = &g->next; continue; }
    had += k == XN_RETIRE_OBJECT;
    na[k]++; a[n++] = id_of(g);
    *at = g->next; free(g);
  }
  (void)xnRetireResolve(&new, oldest(), retire_ticket(), ended);
  Gone *list[XN_RETIRE_KINDS];
  for (uint32_t k = 0; k < XN_RETIRE_KINDS; k++) list[k] = xnRetireTake(&new, k, k != XN_RETIRE_OBJECT || !cap ? UINT32_MAX : cap - *took, &nb[k]);
  *took += nb[XN_RETIRE_OBJECT];
  CHECK(new.objects == left, "%u objects left at the cap, not %u", new.objects, left);
  for (uint32_t k = 0; k < XN_RETIRE_KINDS; k++) {
    CHECK(na[k] == nb[k], "kind %u: %u go, not %u", k, nb[k], na[k]);
    for (Gone *g; (g = list[k]); ) {
      list[k] = g->next;
      allowed(g);
      b[m++] = id_of(g);
      if (k == XN_RETIRE_OBJECT && g->handle) add((Gone){.handle = g->handle, .deferred = 1, .reclaim = 1});
      if (k == XN_RETIRE_RECLAIM && g->tries < 3) add((Gone){.handle = g->handle, .reclaim = 1, .tries = g->tries + 1, .ticket = ended + (2ull << g->tries)});
      free(g);
    }
  }
  if (!cap && n == m) { qsort(a, n, 8, by_id); qsort(b, m, 8, by_id); CHECK(!memcmp(a, b, n * 8u), "others go than before"); }
  return m;
}
static void finish(void) {
  uint32_t took = 0;
  for (;;) {
    while (pass(&took) && !bad) {}
    const uint64_t t = ended + 1;
    if (t > committed) break;
    if (!done[t]) break;
    ended = t;
    (void)xnRetireEnded(&new, t);
  }
}
static void resolve(void) {   // behind every item
  const int was = old_resolve();
  (void)xnRetireResolve(&new, oldest(), retire_ticket(), ended);
  CHECK(xnRetireDue(&new) == was, "execFinish is posted: %d, not %d", xnRetireDue(&new), was);
}

// the work
static void use(uint32_t id, uint64_t ticket) { Thing *t = &thing[id]; if (t->nt < 16) t->ticket[t->nt++] = ticket; else abort(); }
static void hand_over(void) { if (!open_ticket) return; committed = open_ticket; hw[committed] = (uint8_t)open_hw; open_ticket = 0; open_items = 0; resolve(); }
static void encode(uint32_t l) {   // the next work of lane l, on hardware queue l % 3
  if (lane[l].head == lane[l].tail) return;
  Work *w = &lane[l].w[lane[l].head];
  if (open_ticket && open_hw != l % 3u) hand_over();
  lane[l].head++;
  running = w->arrival;
  if (rnd(3) == 0) resolve();
  if (!open_ticket) { open_ticket = committed + 1; open_hw = l % 3u; }
  for (uint32_t i = 0; i < 3; i++) if (w->use[i]) { thing[w->use[i]].queued--; use(w->use[i], open_ticket); }
  running = 0;
  resolve();
  if (++open_items > 2 || rnd(3) == 0) hand_over();
}
static void end_one(uint32_t q) {   // the oldest of a hardware queue
  for (uint64_t t = ended + 1; t <= committed; t++) if (hw[t] == q && !done[t]) { done[t] = 1; return; }
}
static void release(uint32_t id) {
  Thing *t = &thing[id];
  t->released = 1;
  Gone g = {.deferred = 1};
  if (id % 4u == 0) g.row = id; else g.handle = id;
  if (rnd(5) == 0 && t->nt < 16) {   // a row change will still use it in a later ticket
    g.ticket = retire_ticket() + 1 + rnd(20);
    use(id, g.ticket);
  } else if (rnd(4) == 0 && !t->queued) {   // the caller knows its last ticket
    g.deferred = 0;
    for (uint32_t i = 0; i < t->nt; i++) if (t->ticket[i] > g.ticket) g.ticket = t->ticket[i];
  }
  add(g);
}
static void one(uint64_t s) {
  memset(lane, 0, sizeof lane); memset(thing, 0, sizeof thing); memset(done, 0, sizeof done); memset(&new, 0, sizeof new);
  seed = s * 0x9E3779B97F4A7C15ull | 1u;
  arrivals = running = committed = open_ticket = ended = 0; things = open_items = 0; old = NULL;
  cap = s % 3u == 0 ? 1 + rnd(4) : 0;
  for (uint32_t i = 0; i < STEPS && !bad; i++) {
    const uint32_t what = rnd(10);
    if (what < 2 && things + 1 < MAX_ID) things++;
    else if (what < 5) {
      const uint32_t l = rnd(LANES);
      Work *w = &lane[l].w[lane[l].tail++];
      w->arrival = ++arrivals;
      for (uint32_t k = 0; k < 3 && things; k++) {
        const uint32_t id = 1 + rnd(things);
        if (!thing[id].released && thing[id].nt + thing[id].queued < 12) { w->use[k] = id; thing[id].queued++; }
      }
    } else if (what < 7) encode(rnd(LANES));
    else if (what < 8 && things) { const uint32_t id = 1 + rnd(things); if (!thing[id].released) release(id); }
    else end_one(rnd(3));
    if (rnd(4) == 0) finish();
  }
  for (uint32_t id = 1; id <= things; id++) if (!thing[id].released) release(id);
  for (uint32_t i = 0; i < 4 * STEPS + 200 && !bad && (old || new.n || i < 40); i++) {   // all work ends, and new tickets keep coming
    uint32_t l = 0;
    while (l < LANES && lane[l].head == lane[l].tail) l++;
    if (l < LANES) encode(l);
    else { if (!open_ticket) { open_ticket = committed + 1; open_hw = rnd(3); } hand_over(); }
    if (committed + 2 >= MAX_T) abort();
    for (uint32_t q = 0; q < 3; q++) end_one(q);
    finish();
  }
  CHECK(!old && !new.n, "%u are never let go", new.n);
  for (uint32_t id = 1; id <= things && !bad; id++) CHECK(thing[id].went, "thing %u is never let go", id);
  if (bad) printf("  seed %llu, cap %u\n", (unsigned long long)s, cap);
}
static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void idle_cost(void) {   // 7,000 that wait for a ticket still running: a look may not touch them
  enum { MANY = 7000, LOOKS = 1000 };
  memset(lane, 0, sizeof lane); memset(&new, 0, sizeof new);
  arrivals = running = ended = open_ticket = 0; committed = 1; old = NULL;
  for (uint32_t i = 0; i < MANY; i++) add((Gone){.handle = 1 + i % 3u, .ticket = 1});
  uint64_t looked = 0, sum = 0, t0 = now_ns();
  for (uint32_t i = 0; i < LOOKS; i++) sum += (uint64_t)old_resolve();
  const uint64_t was = now_ns() - t0;
  t0 = now_ns();
  for (uint32_t i = 0; i < LOOKS; i++) { looked += xnRetireResolve(&new, oldest(), retire_ticket(), ended); sum += (uint64_t)xnRetireDue(&new); }
  const uint64_t is = now_ns() - t0;
  CHECK(!looked && !sum, "%llu entries looked at", (unsigned long long)looked);
  printf("a look at 7,000 that cannot be due: %.0f ns, before %.0f\n", (double)is / LOOKS, (double)was / LOOKS);
  // The teardown gets all of them, whatever they wait for.
  xnRetireWait(&new, calloc(1, sizeof(Gone)));
  uint32_t n = 0;
  for (Gone *g = xnRetireEverything(&new), *next; g; g = next) { next = g->next; free(g); n++; }
  CHECK(n == MANY + 1u && !new.n && !xnRetireDue(&new) && !new.wait, "the teardown gets %u", n);
  for (Gone *g; (g = old); ) { old = g->next; free(g); }
}
int main(int argc, char **argv) {
  const uint64_t from = argc > 1 ? strtoull(argv[1], NULL, 0) : 1, many = argc > 2 ? strtoull(argv[2], NULL, 0) : 600;
  for (uint64_t s = from; s < from + many && !bad; s++) one(s);
  if (!bad) idle_cost();
  printf("test_retire: %s\n", bad ? "FAILED" : "right");
  return bad != 0;
}
