// cache_repack.h: manifest layout, newest-shard-wins key routing and the compact-shard re-pack decisions used by cache.m. No Metal, no
// Foundation: tests/unit/test_cache_repack.c drives the same code.
// Manifest (CACHE_VERSION 1): XnManHead | XnManShard[shards] | XnManEntry[entries] | SHA-256 of everything before it.
// Bit 0 of XnManEntry.flags (XN_MAN_ENTRY_COMPACT) marks an entry of a shard written by the re-packer; flags 0 is a sparse shard's.
#ifndef XNATIVE_CACHE_REPACK_H
#define XNATIVE_CACHE_REPACK_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint32_t magic, version; uint8_t identity[32]; uint32_t shards, entries; } XnManHead;
typedef struct { uint8_t sha[32]; uint64_t bytes; } XnManShard;   // file name is the hex of sha
typedef struct { uint8_t key[32]; uint32_t shard, flags; } XnManEntry;
_Static_assert(sizeof(XnManHead) == 48, "manifest head layout is frozen");
_Static_assert(sizeof(XnManShard) == 40, "manifest shard layout is frozen");
_Static_assert(sizeof(XnManEntry) == 40, "manifest entry layout is frozen");

enum { XN_MAN_ENTRY_COMPACT = 1u, XN_MAN_DIGEST = 32u };

// Manifest view: layout only; the caller checks digest, magic, version and identity.

typedef struct { XnManHead head; const uint8_t *shards, *entries; } XnManView;

// d/len: the whole manifest including its trailing digest. 1 when the counts match the length exactly.
static inline int xn_man_view(const uint8_t *d, size_t len, XnManView *v) {
  if (!d || !v || len < sizeof(XnManHead) + XN_MAN_DIGEST) return 0;
  size_t body = len - XN_MAN_DIGEST;
  memcpy(&v->head, d, sizeof v->head);
  if ((uint64_t)v->head.shards > body / sizeof(XnManShard) || (uint64_t)v->head.entries > body / sizeof(XnManEntry)) return 0;
  uint64_t want = sizeof(XnManHead) + (uint64_t)v->head.shards * sizeof(XnManShard) +
                  (uint64_t)v->head.entries * sizeof(XnManEntry);
  if (want != body) return 0;
  v->shards = d + sizeof(XnManHead);
  v->entries = v->shards + (size_t)v->head.shards * sizeof(XnManShard);
  return 1;
}
static inline XnManShard xn_man_shard_at(const XnManView *v, uint32_t i) {
  XnManShard s; memcpy(&s, v->shards + (size_t)i * sizeof s, sizeof s); return s;
}
static inline XnManEntry xn_man_entry_at(const XnManView *v, uint32_t i) {
  XnManEntry e; memcpy(&e, v->entries + (size_t)i * sizeof e, sizeof e); return e;
}
// Every entry names an existing shard.
static inline int xn_man_entries_ok(const XnManView *v) {
  for (uint32_t i = 0; i < v->head.entries; i++)
    if (xn_man_entry_at(v, i).shard >= v->head.shards) return 0;
  return 1;
}
static inline XnManEntry xn_man_entry_make(const uint8_t key[32], uint32_t shard, int compact) {
  XnManEntry e; memcpy(e.key, key, 32); e.shard = shard; e.flags = compact ? XN_MAN_ENTRY_COMPACT : 0u; return e;
}
static inline int xn_man_entry_compact(const XnManEntry *e) { return (e->flags & XN_MAN_ENTRY_COMPACT) != 0; }

// compact[s] = 1 when shard s has any entry flagged compact (the writer flags all of a shard's entries or none).
static inline void xn_man_fold_compact(const XnManView *v, uint8_t *compact) {
  memset(compact, 0, v->head.shards ? v->head.shards : 1);
  for (uint32_t i = 0; i < v->head.entries; i++) {
    XnManEntry e = xn_man_entry_at(v, i);
    if (e.shard < v->head.shards && xn_man_entry_compact(&e)) compact[e.shard] = 1;
  }
}

static inline int xn_man_route_cmp(const XnManView *v, uint32_t a, uint32_t b) {
  XnManEntry x = xn_man_entry_at(v, a), y = xn_man_entry_at(v, b);
  int k = memcmp(x.key, y.key, 32);
  if (k) return k;
  if (x.shard != y.shard) return x.shard < y.shard ? -1 : 1;
  return a < b ? -1 : (a > b);
}
// win[i] = 1 for exactly one entry per distinct key: the one in the highest-indexed (newest: the manifest lists shards
// in seal order) shard with good[shard] != 0, the last such entry on a tie. Entries in bad shards never win; a key whose
// every shard is bad has no winner. scratch: 2 * entries uint32. Returns the number of winners. Deterministic.
static inline uint32_t xn_man_route(const XnManView *v, const uint8_t *good, uint8_t *win, uint32_t *scratch) {
  uint32_t n = v->head.entries;
  if (!n) return 0;
  uint32_t *a = scratch, *b = scratch + n;
  for (uint32_t i = 0; i < n; i++) { a[i] = i; win[i] = 0; }
  for (uint32_t w = 1; w < n; w *= 2) {   // bottom-up stable merge sort by (key, shard, index)
    for (uint32_t lo = 0; lo < n; lo += 2 * w) {
      uint32_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n, i = lo, j = mid, k = lo;
      while (i < mid && j < hi) b[k++] = xn_man_route_cmp(v, a[i], a[j]) <= 0 ? a[i++] : a[j++];
      while (i < mid) b[k++] = a[i++];
      while (j < hi) b[k++] = a[j++];
    }
    uint32_t *t = a; a = b; b = t;
  }
  uint32_t wins = 0;
  for (uint32_t g = 0; g < n;) {
    uint32_t end = g + 1;
    XnManEntry first = xn_man_entry_at(v, a[g]);
    while (end < n) {
      XnManEntry e = xn_man_entry_at(v, a[end]);
      if (memcmp(e.key, first.key, 32)) break;
      end++;
    }
    for (uint32_t i = end; i-- > g;) {
      if (good[xn_man_entry_at(v, a[i]).shard]) { win[a[i]] = 1; wins++; break; }
    }
    g = end;
  }
  return wins;
}

typedef struct {
  int enabled;            // XNATIVE_CACHE_REPACK (default 1; 0 = kill switch); 0 when read only or validation
  uint32_t batch;         // hits handed to the background queue together (64)
  uint32_t shard_max;     // pipelines per compact shard (256)
  uint32_t min_partial;   // a final partial shard is written only with at least this many (default 16)
  uint32_t pending_cap;   // queued + in-flight hits retaining descriptors; beyond it hits wait for the next session
  uint32_t exit_ms;       // cacheRepackFinish wait bound (1500)
  uint32_t slow_ms, slow_max;   // a re-capture slower than slow_ms is a suspected lookup miss; slow_max of them stop it
  uint64_t shard_bytes;   // compact shard byte cap (default 64 MiB: seals around 48 MiB)
} XnRepackCfg;

static inline XnRepackCfg xn_repack_cfg(const char *env_on, int read_only, int validation, int has_dir) {
  XnRepackCfg r;
  r.enabled = !(env_on && *env_on && strtol(env_on, NULL, 0) == 0) && !read_only && !validation && has_dir;
  r.shard_max = 256u;
  r.batch = 64u;
  r.min_partial = 16u;
  r.pending_cap = 8192u;
  r.exit_ms = 1500u;
  r.slow_ms = 500u;
  r.slow_max = 3u;
  r.shard_bytes = 64ull << 20;
  return r;
}

typedef enum {
  XN_RP_QUEUE = 0,     // re-capture it into a compact shard
  XN_RP_OFF,           // disabled, read only, or stopped
  XN_RP_COMPACT,       // already in a compact shard: never re-packed again (counted as repack_skipped_compact)
  XN_RP_DUP,           // queued already this session
  XN_RP_FULL           // backlog at pending_cap: left for a later session (counted as repack_dropped)
} XnRepackVerdict;

// An archive hit on a key served from a shard (src_compact: that shard is compact). seen: the key was queued this
// session. pending: hits queued or in flight. stopped: cancelled at exit or tripped by slow re-captures.
static inline XnRepackVerdict xn_repack_verdict(const XnRepackCfg *c, int read_only, int stopped, int src_compact,
                                                int seen, uint32_t pending) {
  if (!c->enabled || read_only || stopped) return XN_RP_OFF;
  if (src_compact) return XN_RP_COMPACT;
  if (seen) return XN_RP_DUP;
  if (pending >= c->pending_cap) return XN_RP_FULL;
  return XN_RP_QUEUE;
}
// Hand the buffered hits to the background queue.
static inline int xn_repack_batch_ready(const XnRepackCfg *c, uint32_t buffered) { return buffered >= c->batch; }
// Effective byte cap for a compact shard: bounded by both the cache file cap and r.shard_bytes (64 MiB default).
static inline uint64_t xn_repack_shard_cap(const XnRepackCfg *c, uint64_t cap) {
  if (!c->shard_bytes) return cap;
  return (!cap || c->shard_bytes < cap) ? c->shard_bytes : cap;
}
// Seal the compact shard being filled: at shard_max pipelines, or when the size estimate reaches 3/4 of the file cap
// (as for ordinary shards, so a compact shard never needs the split path).
static inline int xn_repack_shard_full(const XnRepackCfg *c, uint32_t entries, uint64_t est, uint64_t cap) {
  return entries >= c->shard_max || (uint64_t)entries * est > cap / 4 * 3;
}
// At exit, a partial compact shard is written only when it is worth a file; otherwise its keys stay in their sparse
// shards and are queued again next session.
static inline int xn_repack_final_keep(const XnRepackCfg *c, uint32_t entries) { return entries >= c->min_partial; }
// A re-capture of ms milliseconds; returns 1 when the re-packer must stop for this session (slow re-captures mean the
// lookup archive missed and Metal compiled from source).
static inline int xn_repack_slow_trip(const XnRepackCfg *c, uint32_t *slow, uint64_t ms) {
  if (ms < c->slow_ms) return 0;
  return ++*slow >= c->slow_max;
}

#endif
