// Content-addressed, refcounted store for guest shader bytecode.
// Every lazy PSO keeps its DXIL stages for later variant builds (rect, stipple, legacy, specialization); interning
// shares one copy per distinct blob instead of one per PSO and per format variant. The bytes are immutable once
// interned: callers only read them and give their reference back with gfxBlobRelease. Thread safe.
#ifndef XNATIVE_GFX_BLOB_H
#define XNATIVE_GFX_BLOB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint64_t live_psos;           // lazy PSOs (bases and format variants) alive now
  uint64_t logical_blobs;       // references held (what a private copy per PSO would allocate)
  uint64_t logical_blob_bytes;
  uint64_t unique_blobs;        // distinct blobs stored
  uint64_t unique_blob_bytes;
} GfxPsoMemStats;

// A read-only copy of data[0..len), shared with every equal blob (16-byte aligned). NULL when len is 0 or on OOM.
const void *gfxBlobIntern(const void *data, size_t len);
// Same, with the caller's hash (tests force collisions with it). Equality is always decided by length + memcmp.
const void *gfxBlobInternHashed(const void *data, size_t len, uint64_t hash);
// Another reference to an interned blob (NULL passes through).
const void *gfxBlobRetain(const void *blob);
// Drop a reference; the last one frees the bytes. NULL is ignored.
void gfxBlobRelease(const void *blob);
void gfxBlobPsoLive(int delta);
void gfxPsoMemStats(GfxPsoMemStats *out);

#ifdef __cplusplus
}
#endif
#endif
