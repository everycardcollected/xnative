// xn_xasync.h: the table of async calls behind xnative_xgr.inc: which entry a call gets, and whether a result is still there.
// Everything here runs with the table's lock held.
#ifndef XN_XASYNC_H
#define XN_XASYNC_H
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define XGR_ASYNC_SLOTS       256

typedef struct {
  int in_use;
  uint64_t block_va;
  uint64_t provider_va;
  uint64_t ctx_va;
  uint64_t identity;
  uint32_t hr;
  uint64_t result_size;
  uint64_t result_u64;
  uint8_t *result_buf;
  size_t result_len;
  int completed;
  uint64_t done_nr;    // running number of the completion: the lowest is the oldest
  int unfetched;       // the result can be had only through this entry, and the game has not fetched it yet
} XgrAsyncEntry;

typedef enum {
  XGR_TAKE_PLAIN,      // the block's own entry, or a free one
  XGR_TAKE_RECYCLED,   // an old entry nobody needs
  XGR_TAKE_KEPT,       // the same, but the first completed entry held an unfetched result, which is kept
  XGR_TAKE_DROPPED,    // every completed entry holds an unfetched result: the oldest had to go, fetching it is an error from now on
  XGR_TAKE_REUSED,     // the game starts a new call with a block whose result it has not fetched
  XGR_TAKE_FULL,       // every entry waits for its call to end: none to be had
  XGR_TAKE_KINDS
} XgrAsyncTake;

typedef struct {
  XgrAsyncTake what;
  uint64_t block_va;   // KEPT, DROPPED, REUSED: the block of the unfetched result, and its size
  uint64_t bytes;
} XgrAsyncNote;

static XgrAsyncEntry *xgr_async_find(XgrAsyncEntry *t, int n, uint64_t block_va) {
  for (int i = 0; i < n; i++)
    if (t[i].in_use && t[i].block_va == block_va) return &t[i];
  return NULL;
}

// Forgets the result of the call before; the entry stays the block's.
static void xgr_async_clear_result(XgrAsyncEntry *e) {
  free(e->result_buf);
  e->result_buf = NULL;
  e->result_len = 0;
  e->result_size = e->result_u64 = 0;
  e->unfetched = 0;
}

// The entry for a new call with this block. Entries are never given back, so a full table recycles: the oldest completed one whose
// result is not needed any more, and only when there is none the oldest with an unfetched result.
static XgrAsyncEntry *xgr_async_take(XgrAsyncEntry *t, int n, uint64_t block_va, XgrAsyncNote *note) {
  *note = (XgrAsyncNote){.what = XGR_TAKE_PLAIN};
  XgrAsyncEntry *e = xgr_async_find(t, n, block_va);
  if (e) {
    if (e->unfetched) *note = (XgrAsyncNote){XGR_TAKE_REUSED, e->block_va, e->result_size};
    return e;
  }
  XgrAsyncEntry *first = NULL, *spent = NULL, *held = NULL;
  for (int i = 0; i < n; i++) {
    XgrAsyncEntry *c = &t[i];
    if (!c->in_use) { e = c; break; }
    if (!c->completed) continue;
    if (!first) first = c;
    XgrAsyncEntry **best = c->unfetched ? &held : &spent;
    if (!*best || c->done_nr < (*best)->done_nr) *best = c;
  }
  if (!e) {
    e = spent ? spent : held;
    if (!e) { note->what = XGR_TAKE_FULL; return NULL; }
    const XgrAsyncEntry *about = spent ? first : held;
    note->what = !spent ? XGR_TAKE_DROPPED : first->unfetched ? XGR_TAKE_KEPT : XGR_TAKE_RECYCLED;
    if (about->unfetched) { note->block_va = about->block_va; note->bytes = about->result_size; }
    free(e->result_buf);
  }
  memset(e, 0, sizeof *e);
  e->in_use = 1;
  e->block_va = block_va;
  return e;
}

// 0: the call succeeded but its result is gone (entry recycled, or no memory to keep it), which must be told as an error and never as
// an empty result. Without an entry the block itself still knows how large the result was: block_size, valid when block_ours.
static int xgr_async_result_there(const XgrAsyncEntry *e, int block_ours, uint64_t block_size) {
  if (!e) return block_ours && block_size == 0;
  return e->completed && (uint64_t)e->result_len == e->result_size;
}

// Where the 32 bytes of XAsyncProviderData go, below the stack pointer rsp of the game's call. The provider has to be called with the
// stack pointer at this address: everything below it is the provider's.
static uint64_t xgr_provider_data_at(uint64_t rsp) { return (rsp - 0x60ull) & ~15ull; }
#endif
