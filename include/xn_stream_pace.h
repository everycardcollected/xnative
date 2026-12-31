// Limits on how much is torn down per call (test_stream_pace.c). A wave of evictions (512 to 1,024 placed textures at once) would otherwise leave the
// GPU without work for 100 to 500 ms: execFinish dropping every handle before retiring the next ticket, t_flush_retired releasing hundreds of
// MTLTextures under the ledger lock, a commit unmapping every queued sparse tile under d->lock, ExecuteCommandLists running every deferred texRemove
// on the render thread. Each of those loops is bounded per call by the caps below; the rest is carried to the next call (a re-posted execFinish, the
// next flush, the next commit, a background worker). Every teardown path stays uncapped.
#ifndef XN_STREAM_PACE_H
#define XN_STREAM_PACE_H

#include <stdint.h>

// 0 = uncapped
enum {
  XN_PACE_FINISH_GONE_CAP = 512,       // retired real-drop Gone nodes per execFinish call (excludes reclaims & row-only drops)
  XN_PACE_DEFER_RES_ASYNC = 8,         // deferred resource releases handed to the worker above
  XN_PACE_LEDGER_REMOVE_COUNT = 512,   // pending ledger removals before a paced flush
};
#define XN_PACE_LEDGER_REMOVE_BYTES (256ull << 20)  // pending removed bytes before a paced ledger flush

// Ledger removal pacing: is a paced (non-forced) flush due with `n` pending removals of `bytes`? count / bytes 0 = that threshold off; both off =
// always due.
static inline int xnPaceLedgerFlushDue(uint64_t n, uint64_t bytes, uint32_t count, uint64_t max_bytes) {
  if (n == 0u) return 0;
  if (count == 0u && max_bytes == 0u) return 1;
  return (count && n >= count) || (max_bytes && bytes >= max_bytes);
}

#endif
