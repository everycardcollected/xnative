// xn_xasync.h: a full table of async calls never loses an unfetched result in silence.
#include <stdio.h>
#include "xn_xasync.h"
#define CHECK(c, ...) do { if (!(c)) { printf("FAILED line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); printf("\n"); exit(1); } } while (0)

enum { N = XGR_ASYNC_SLOTS };
static XgrAsyncEntry g_t[N];
static uint64_t g_nr;

// A wrong rule: with a full table the first completed entry goes, whatever it holds.
static XgrAsyncEntry *old_take(XgrAsyncEntry *t, int n, uint64_t block_va, XgrAsyncNote *note) {
  XgrAsyncEntry *e = xgr_async_find(t, n, block_va);
  *note = (XgrAsyncNote){.what = XGR_TAKE_PLAIN};
  for (int i = 0; i < n && !e; i++) if (!t[i].in_use) e = &t[i];
  for (int i = 0; i < n && !e; i++) if (t[i].completed) { e = &t[i]; free(e->result_buf); }
  if (!e || e->block_va == block_va) return e;
  memset(e, 0, sizeof *e);
  e->in_use = 1;
  e->block_va = block_va;
  return e;
}
typedef XgrAsyncEntry *(*Take)(XgrAsyncEntry *, int, uint64_t, XgrAsyncNote *);

// What xgr_async_finish_kept does with the entry. size > 0: a blob read, its bytes are only here.
static XgrAsyncTake finish(Take take, uint64_t block, size_t size) {
  XgrAsyncNote note;
  XgrAsyncEntry *e = take(g_t, N, block, &note);
  if (!e) return note.what;
  xgr_async_clear_result(e);
  e->result_size = size;
  if (size) { e->result_buf = malloc(size); memset(e->result_buf, (int)(block & 0x7f), size); e->result_len = size; }
  e->unfetched = size > 0;
  e->done_nr = ++g_nr;
  e->completed = 1;
  return note.what;
}
static int whole(uint64_t block, size_t size) {   // the result is there, with its bytes
  const XgrAsyncEntry *e = xgr_async_find(g_t, N, block);
  return e && xgr_async_result_there(e, 1, size) && e->result_len == size && e->result_buf[size - 1] == (uint8_t)(block & 0x7f);
}
static void empty(void) {
  for (int i = 0; i < N; i++) free(g_t[i].result_buf);
  memset(g_t, 0, sizeof g_t);
  g_nr = 0;
}

// A read, then 1000 other calls, each with a block of its own, then the fetch.
static int read_survives(Take take) {
  empty();
  finish(take, 1, 5000);
  for (uint64_t b = 2; b < 1002; b++) finish(take, b, 0);
  return whole(1, 5000);
}

// The provider's data against the provider's own stack. rt_cpu_call_body (xnative_run.m) keeps 32 bytes the provider may write to and
// the return address goes below them; whatever the provider pushes lies lower still. Returns the lowest address safe from all that.
static uint64_t above_the_call(uint64_t rsp) { return ((rsp - 0x20) & ~15ull) + 0x20; }
static void provider_stack(void) {
  for (uint64_t rsp = 0x7000000; rsp < 0x7000040; rsp += 8) {
    const uint64_t pd = xgr_provider_data_at(rsp);
    CHECK((pd & 15) == 0 && pd + 32 <= rsp, "the data lies in the caller's frame");
    CHECK(pd >= above_the_call(pd), "the provider writes over its data");
    CHECK(pd < above_the_call(rsp), "called with the old stack pointer it did not: this test shows nothing");
  }
}

int main(void) {
  XgrAsyncNote note;
  CHECK(!read_survives(old_take), "the old rule keeps the read: this test shows nothing");
  CHECK(read_survives(xgr_async_take), "the read is gone");

  // what the log is told: nothing until the table is full, then that the read was spared
  empty();
  CHECK(finish(xgr_async_take, 1, 5000) == XGR_TAKE_PLAIN, "first");
  for (uint64_t b = 2; b <= N; b++) CHECK(finish(xgr_async_take, b, 0) == XGR_TAKE_PLAIN, "block %d", (int)b);
  XgrAsyncEntry *e = xgr_async_take(g_t, N, 1000, &note);
  CHECK(e && note.what == XGR_TAKE_KEPT && note.block_va == 1 && note.bytes == 5000, "kept: %d", (int)note.what);
  CHECK(!xgr_async_find(g_t, N, 2) && xgr_async_find(g_t, N, 3), "the oldest entry nobody needs goes first");
  e->completed = 1;
  e->done_nr = ++g_nr;
  xgr_async_find(g_t, N, 1)->unfetched = 0;   // fetched: an entry like any other, and the oldest
  CHECK(whole(1, 5000), "a second fetch");
  CHECK(finish(xgr_async_take, 1001, 0) == XGR_TAKE_RECYCLED && !xgr_async_find(g_t, N, 1), "a fetched result makes room");

  // only unfetched results: the oldest goes, it is said which, and fetching it is an error
  empty();
  for (uint64_t b = 1; b <= N; b++) finish(xgr_async_take, b, 100 + b);
  finish(xgr_async_take, 1, 77);   // the first entry is now the newest
  CHECK(xgr_async_take(g_t, N, 2000, &note) && note.what == XGR_TAKE_DROPPED && note.block_va == 2 && note.bytes == 102, "dropped");
  CHECK(whole(1, 77) && whole(3, 103), "the others stay");
  CHECK(!xgr_async_result_there(xgr_async_find(g_t, N, 2), 1, 102), "a dropped result reads as success");

  // a block used again
  CHECK(xgr_async_take(g_t, N, 3, &note) && note.what == XGR_TAKE_REUSED && note.bytes == 103, "used again before the fetch");
  xgr_async_find(g_t, N, 4)->unfetched = 0;
  CHECK(xgr_async_take(g_t, N, 4, &note) && note.what == XGR_TAKE_PLAIN, "used again after the fetch");

  // pending calls are never touched
  empty();
  for (uint64_t b = 1; b <= N; b++) CHECK(xgr_async_take(g_t, N, b, &note), "pending");
  CHECK(!xgr_async_take(g_t, N, 3000, &note) && note.what == XGR_TAKE_FULL, "all pending");
  xgr_async_find(g_t, N, 200)->completed = 1;
  CHECK(xgr_async_take(g_t, N, 3000, &note) && !xgr_async_find(g_t, N, 200) && xgr_async_find(g_t, N, 1), "the one that ended");

  // is the result there?
  CHECK(xgr_async_result_there(NULL, 1, 0), "a save without blobs stays a success");
  CHECK(!xgr_async_result_there(NULL, 1, 5000), "gone");
  CHECK(!xgr_async_result_there(NULL, 0, 0), "a block no call of ours ended");
  CHECK(!xgr_async_result_there(&(XgrAsyncEntry){.in_use = 1, .completed = 1, .result_size = 5000}, 1, 5000), "no memory to keep it");
  CHECK(xgr_async_result_there(&(XgrAsyncEntry){.in_use = 1, .completed = 1}, 1, 0), "an empty result");
  empty();
  provider_stack();
  printf("xasync: all passed\n");
  return 0;
}
