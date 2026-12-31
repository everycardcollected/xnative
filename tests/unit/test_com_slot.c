// CPU-only test of proxy publication, concurrent admission and deferred reuse.
#include "../../src/app/xnative_com_slot.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>

enum { WORKERS = 6, ROUNDS = 20000 };
static XnComEntry entry;
static _Atomic unsigned retired, ready, done;
static unsigned objects[2];

static XnComLane lanes[XN_COM_THREADS + 1];
static _Atomic unsigned entered, release, drained;

static void *admit(void *arg) {
  XnComLane *lane = arg;
  assert(xnComEnter(lane) && xnComEnter(lane));
  assert(xnComLeaveOpen(lane));
  atomic_fetch_add(&entered, 1);
  while (!atomic_load(&release)) sched_yield();
  if (!xnComLeaveOpen(lane) && xnComLeaveClosed(lane)) atomic_fetch_add(&drained, 1);
  return NULL;
}

static void testAdmission(void) {
  xnComInitLanes(lanes);
  assert(!xnComBusy(lanes));
  pthread_t threads[WORKERS];
  // One lane remains pinned while overflow callers race shutdown.
  assert(xnComEnter(&lanes[0]));
  for (unsigned i = 0; i < WORKERS; ++i)
    assert(!pthread_create(&threads[i], NULL, admit, &lanes[XN_COM_THREADS]));
  while (atomic_load(&entered) != WORKERS) sched_yield();
  atomic_store(&release, 1);
  xnComCloseLanes(lanes);
  for (unsigned i = 0; i <= XN_COM_THREADS; ++i) assert(!xnComEnter(&lanes[i]));
  for (unsigned i = 0; i < WORKERS; ++i) assert(!pthread_join(threads[i], NULL));
  assert(atomic_load(&drained) <= 1 && xnComBusy(lanes));
  assert(!xnComLeaveOpen(&lanes[0]) && xnComLeaveClosed(&lanes[0]));
  assert(!xnComBusy(lanes));
}

static void drop(void) {
  if (xnComDrop(&entry)) atomic_fetch_add(&retired, 1);
}

static void *reader(void *unused) {
  (void)unused;
  atomic_fetch_add(&ready, 1);
  while (!atomic_load(&done)) {
    if (!xnComTryPin(&entry)) continue;
    unsigned kind = entry.kind;
    assert(kind && kind <= ROUNDS);
    assert(entry.host_ptr == &objects[kind % 2]);
    assert(entry.obj_va == (uint64_t)kind * 64);
    drop();
  }
  return NULL;
}

// The runtime's table: 4096 blocks of 64 places. give_back 0: released blocks are lost.
enum { PLACES = 262144 };
static unsigned listsMade(int give_back, unsigned singles, unsigned want) {
  XnComEntry *table = calloc(PLACES, sizeof *table);
  assert(table);
  XnComLists l;
  xnComListsInit(&l);
  uint32_t used = singles;
  unsigned n = 0;
  for (; n < want; n++) {
    uint32_t idx = xnComListTake(table, &l, &used, PLACES);
    if (idx == UINT32_MAX) break;
    assert(idx >= singles && (idx - singles) % XN_COM_LIST_SLOTS == 0 && idx + XN_COM_LIST_SLOTS <= used && used <= PLACES);
    xnComPublish(&table[idx], 13, &objects[0], (uint64_t)idx * 64);
    xnComClose(&table[idx]);
    assert(xnComDrop(&table[idx]));
    if (give_back) xnComListGive(table, &l, idx);
  }
  if (give_back) assert(used == singles + XN_COM_LIST_WAIT * XN_COM_LIST_SLOTS && l.made == want && l.released == want);
  free(table);
  return n;
}

static void testLists(void) {
  assert(listsMade(0, 0, 100000) == 4096);       // without giving back it runs out
  assert(listsMade(0, 70001, 100000) == 3002);   // sooner beside other objects
  assert(listsMade(1, 0, 100000) == 100000);
  assert(listsMade(1, 70001, 100000) == 100000);

  // Oldest first, not before enough wait; when the table is full any waiting block will do.
  static XnComEntry table[70 * XN_COM_LIST_SLOTS + 5];
  const uint32_t max = sizeof table / sizeof *table;
  XnComLists l;
  xnComListsInit(&l);
  uint32_t used = 0;
  for (uint32_t i = 0; i < 65; i++) assert(xnComListTake(table, &l, &used, max) == i * 64);
  for (uint32_t i = 0; i < 63; i++) xnComListGive(table, &l, (64 - i) * 64);
  assert(xnComListTake(table, &l, &used, max) == 65 * 64);   // 63 wait: a new block
  xnComListGive(table, &l, 0);
  assert(xnComListTake(table, &l, &used, max) == 64 * 64);   // 64 wait: the oldest
  for (uint32_t i = 66; i < 70; i++) assert(xnComListTake(table, &l, &used, max) == i * 64);
  assert(used == 70 * 64 && l.waiting == 63);                // 5 places are left, too few for a block
  for (uint32_t i = 1; i < 63; i++) assert(xnComListTake(table, &l, &used, max) == (64 - i) * 64);
  assert(xnComListTake(table, &l, &used, max) == 0 && !l.waiting);
  assert(xnComListTake(table, &l, &used, max) == UINT32_MAX);
  assert(l.made == 134 && l.released == 64);
  xnComListGive(table, &l, 5 * 64);                          // the emptied queue takes blocks again
  assert(xnComListTake(table, &l, &used, max) == 5 * 64);
}

int main(void) {
  testAdmission();
  testLists();
  assert(!xnComTryPin(&entry));
  xnComPublish(&entry, 1, objects, 64);
  assert(xnComTryPin(&entry));
  xnComClose(&entry);
  assert(!xnComIsOpen(&entry) && !xnComTryPin(&entry));
  assert(!xnComDrop(&entry)); // guest cleared while a method still holds its slot
  assert(entry.host_ptr == objects && xnComDrop(&entry));

  pthread_t threads[WORKERS];
  for (unsigned i = 0; i < WORKERS; i++) assert(!pthread_create(&threads[i], NULL, reader, NULL));
  while (atomic_load(&ready) != WORKERS) sched_yield();
  for (unsigned i = 1; i <= ROUNDS; i++) {
    xnComPublish(&entry, i, &objects[i % 2], (uint64_t)i * 64);
    assert(xnComTryPin(&entry));
    if (i % 2) drop();
    xnComClose(&entry);
    assert(!xnComTryPin(&entry));
    drop();
    if (!(i % 2)) drop();
    while (atomic_load(&retired) < i) sched_yield();
    assert(atomic_load(&retired) == i && !atomic_load(&entry.pins));
  }
  atomic_store(&done, 1);
  for (unsigned i = 0; i < WORKERS; i++) assert(!pthread_join(threads[i], NULL));
  puts("COM slot publication, close, reuse and list blocks passed");
}
