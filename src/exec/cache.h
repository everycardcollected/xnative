// cache.h: sharded, checksummed Metal 4 pipeline cache. Plain C; the .m owns every Metal object. All functions are thread safe except
// cacheClose.
#ifndef XNATIVE_CACHE_H
#define XNATIVE_CACHE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { CACHE_VERSION = 1 };

typedef struct Cache Cache;
typedef struct { uint8_t b[32]; } CacheKey;

enum {
  CACHE_SPECIALIZE = 1,        // archive blend/format/mask-unspecialized bases, specialize per variant at run time
  CACHE_READ_ONLY = 2,         // use shards, never write
  CACHE_SHADER_VALIDATION = 4  // enable MTLShaderValidationEnabled explicitly; requires isolated validate/ dir
};

typedef struct {
  uint32_t version;       // CACHE_VERSION
  uint32_t flags;
  const char *dir;        // NULL: memory only
  uint64_t shard_bytes;   // hard cap per .mtl4a file; 0 = 512 MiB
  uint32_t seal_entries;  // seal the open shard after this many pipelines; 0 = 256
  void (*log)(void *ctx, const char *line);  // may be called from any thread
  void *ctx;
  // Optional: 1 when nobody waits for the calling thread's compile. It is counted in compiled_spec too and recorded into a shard of its
  // own, which cacheFlush does not wait for while the compile runs, so an exit flush never stalls behind it. cacheClose still waits.
  int (*speculative)(void);
  // Optional: 1 once somebody waits for the calling thread's speculative compile after all. It then waits for its turn
  // like any other (cache_heavy.h); shard and counting stay speculative. Called under the cache's lock: atomic loads only.
  int (*promoted)(void);
} CacheConfig;

typedef enum { CACHE_COMPUTE, CACHE_RENDER, CACHE_MESH } CacheKind;

// Enumerants are the Metal raw values (MTLPixelFormat, MTLBlendFactor, MTLBlendOperation, MTLColorWriteMask).
typedef struct {
  uint8_t enable, src_rgb, dst_rgb, op_rgb, src_a, dst_a, op_a, mask;
} CacheBlend;

typedef struct {
  const void *lib;    // metallib bytes; borrowed for the call
  size_t bytes;
  const char *name;   // entry point; NULL when the library has exactly one
} CacheStage;

typedef struct {
  uint32_t kind;                 // CacheKind
  CacheStage compute, vertex, fragment, object, mesh;  // unused ones stay zero
  uint32_t group[3];             // required threads per threadgroup (compute, or mesh stage); 0 = none
  uint32_t targets;              // color attachments used, <= 8
  uint32_t format[8];
  CacheBlend blend[8];
  uint32_t samples;              // 0 = 1
  uint32_t topology;             // MTLPrimitiveTopologyClass, vertex pipelines
  uint32_t mapping;              // MTL4LogicalToPhysicalColorAttachmentMappingState
  uint32_t alpha_to_coverage, alpha_to_one;
  uint32_t indirect;             // indirect command buffer support
  uint32_t non_uniform;          // Compute groups can be short at the end of the grid.
} CacheDesc;

typedef struct {
  uint64_t requests, memory_hits, archive_hits, compiled, specialized, failed;
  uint64_t shards, shard_bytes, largest_shard, entries;   // on disk now
  uint64_t sealed, splits, oversize, unpersisted;         // this session
  uint64_t corrupt_shards, archive_miss, manifest_bad, stale, orphans, io_errors;
  uint32_t read_only;
  uint64_t compiled_spec;   // of `compiled`, the speculative ones (CacheConfig.speculative)
  // MTL4Archives open now. None is ever closed, so the last two are always 0.
  uint64_t open_shards, open_bytes;
  // Re-pack into compact shards (XNATIVE_CACHE_REPACK, default 1), this session: archive hits from sparse shards queued for re-capture,
  // pipelines written into compact shards and those shards, hits already served by a compact shard, re-captures that failed, hits left
  // for a later session (backlog cap, exit bound, or a partial shard under 16), and background milliseconds spent.
  uint32_t repack_on;
  uint64_t repack_queued, repack_packed, repack_shards, repack_skipped_compact, repack_failed, repack_dropped, repack_ms;
} CacheStats;

Cache *cacheOpen(void *device, const CacheConfig *, char why[160]);  // device: id<MTLDevice>
// Heavy (>= 64 KiB) cold compiles waiting for or holding a heavy slot, across every cache (lock-free).
uint32_t cacheHeavyQueued(void);
void cacheCompiling(uint32_t *now, uint64_t *begun);   // real compiles, not loads from an archive; every cache of the process, no lock
void cacheClose(Cache *);                                            // flushes; no calls may be in flight
int cacheKeyOf(uint32_t flags, const CacheDesc *, CacheKey *out);
typedef enum {
  CACHE_OUTCOME_FAIL        = 0,
  CACHE_OUTCOME_MEM_HIT     = 1,
  CACHE_OUTCOME_WAIT_HIT    = 2, // coalesced behind an in-flight compile on another thread
  CACHE_OUTCOME_ARCHIVE_HIT = 3,
  CACHE_OUTCOME_COMPILED    = 4,
} CacheOutcome;

// id<MTLComputePipelineState> or id<MTLRenderPipelineState>, borrowed until cacheClose. NULL: see why.
void *cachePipelineWarm(Cache *, const CacheDesc *, char why[160]);
void *cachePipelineEx(Cache *, const CacheDesc *, CacheOutcome *out_outcome, char why[160]);
int cacheFlush(Cache *);                                             // 1: everything so far is durable, except a speculative compile still running
CacheStats cacheStats(Cache *);
// Exit path. Hands buffered hits to the background re-packer, writes the partial compact shard (>= 16 pipelines), and waits at most 1500
// ms for it; the rest is left for a later session. Logs one [CACHE_REPACK] line. 1: drained. Never needed for correctness (cacheClose
// also bounds it).
int cacheRepackFinish(Cache *);

#ifdef __cplusplus
}
#endif
#endif
