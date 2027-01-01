// The combined cap covers idle chunks only, since tickets own their chunks until completion.
#ifndef EXEC_CHUNK_POOL_H
#define EXEC_CHUNK_POOL_H

#include <stdint.h>
#include <stdlib.h>

#define EXEC_CHUNK_MIN_BYTES (4ull << 20)                 // kChunkSize
#define EXEC_CHUNK_POOL_MAX_CHUNK (64ull << 20)           // larger chunks are never pooled
#define EXEC_CHUNK_POOL_SHARED_DEFAULT (384ull << 20)
#define EXEC_CHUNK_POOL_PRIVATE_DEFAULT (384ull << 20)
// Size class of a request of n bytes: >= 4 MiB, rounded up to a power of two while poolable.
static inline uint64_t execChunkNeed(uint64_t n) {
  uint64_t need = n > EXEC_CHUNK_MIN_BYTES ? n : EXEC_CHUNK_MIN_BYTES;
  if (need <= EXEC_CHUNK_POOL_MAX_CHUNK) {
    uint64_t p2 = EXEC_CHUNK_MIN_BYTES;
    while (p2 < need) p2 <<= 1;
    need = p2;
  }
  return need;
}
// A pooled chunk of `len` bytes may serve a request of class `need` (never more than 2x the class).
static inline int execChunkFits(uint64_t len, uint64_t need) { return len >= need && len <= need * 2ull; }

// The shared and the private pool have one limit together, the sum of their caps. With a limit each, one throws chunks out and makes new
// ones for the next burst while the other has room.
static inline uint64_t execChunkPoolLimit(uint64_t own_cap, uint64_t other_cap) { return own_cap + other_cap; }
static inline uint64_t execChunkPoolHeld(uint64_t own, uint64_t other) { return own + other; }
// Whose oldest idle chunk goes when both together are full: 1 = the other kind's. Whoever holds more than its own cap gives, so neither can
// push the other below its cap.
static inline int execChunkPoolOtherGives(uint64_t own, uint64_t other, uint64_t other_cap) { return other > other_cap || !own; }
// Before a new chunk of `need` bytes is made: must an idle one of a kind that holds `idle` go first? all: idle and in use, both kinds.
static inline int execChunkPoolMakeRoom(uint64_t all, uint64_t need, uint64_t limit, uint64_t idle, uint64_t cap) { return all + need > limit && idle > cap; }

// recycle_chunks admission for one returning chunk of `len` bytes into pools holding `cur` of `cap` bytes:
// returns 1 if oldest pooled chunks must be evicted first (while cur + len > cap), then the caller admits it when
// cur + len <= cap and drops it otherwise. Unpoolable chunks (len > max chunk or > cap) are dropped (returns 0 and
// execChunkPoolAdmissible() == 0). Which ones: execChunkPoolOtherGives.
static inline int execChunkPoolAdmissible(uint64_t len, uint64_t cap) {
  return len <= EXEC_CHUNK_POOL_MAX_CHUNK && len <= cap;
}
static inline int execChunkPoolEvictFirst(uint64_t cur, uint64_t len, uint64_t cap) {
  return cur + len > cap && len <= cap / 2ull;
}

#endif
