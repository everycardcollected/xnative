// See gfx_blob.h. One allocation per distinct blob, chained hash table, one mutex.
#include "gfx_blob.h"

#include <pthread.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct Entry {
  struct Entry *next;
  uint64_t hash;
  size_t len;
  uint64_t refs;
  alignas(16) unsigned char bytes[];
} Entry;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static Entry **g_buckets;
static size_t g_nbuckets;   // power of two, or 0 before the first intern
static uint64_t g_unique, g_unique_bytes, g_logical, g_logical_bytes;
static _Atomic int64_t g_live_psos;

static uint64_t blobHash(const void *p, size_t n) {   // the gfxHash function (FNV-1a over 8-byte words)
  const uint8_t *b = p; uint64_t h = 0xcbf29ce484222325ull, w;
  for (; n >= 8; b += 8, n -= 8) { memcpy(&w, b, 8); h = (h ^ w) * 0x100000001b3ull; h ^= h >> 29; }
  for (; n; b++, n--) h = (h ^ *b) * 0x100000001b3ull;
  return h;
}

static Entry *entryOf(const void *blob) {
  return (Entry *)(void *)((unsigned char *)(uintptr_t)blob - offsetof(Entry, bytes));
}

// g_mu held. Doubles the table; a failed allocation just leaves longer chains.
static void grow(void) {
  size_t n = g_nbuckets ? g_nbuckets * 2 : 4096;
  Entry **nb = calloc(n, sizeof *nb);
  if (!nb) return;
  for (size_t i = 0; i < g_nbuckets; i++) {
    for (Entry *e = g_buckets[i], *next; e; e = next) {
      next = e->next;
      Entry **slot = &nb[e->hash & (n - 1)];
      e->next = *slot;
      *slot = e;
    }
  }
  free(g_buckets);
  g_buckets = nb;
  g_nbuckets = n;
}

const void *gfxBlobInternHashed(const void *data, size_t len, uint64_t hash) {
  if (!data || !len) return NULL;
  pthread_mutex_lock(&g_mu);
  if (g_unique >= g_nbuckets) grow();
  if (!g_nbuckets) { pthread_mutex_unlock(&g_mu); return NULL; }
  Entry **slot = &g_buckets[hash & (g_nbuckets - 1)];
  for (Entry *e = *slot; e; e = e->next) {
    if (e->hash == hash && e->len == len && !memcmp(e->bytes, data, len)) {
      e->refs++;
      g_logical++; g_logical_bytes += len;
      pthread_mutex_unlock(&g_mu);
      return e->bytes;
    }
  }
  Entry *e = malloc(sizeof *e + len);
  if (!e) { pthread_mutex_unlock(&g_mu); return NULL; }
  e->hash = hash; e->len = len; e->refs = 1;
  memcpy(e->bytes, data, len);
  e->next = *slot;
  *slot = e;
  g_unique++; g_unique_bytes += len;
  g_logical++; g_logical_bytes += len;
  pthread_mutex_unlock(&g_mu);
  return e->bytes;
}

const void *gfxBlobIntern(const void *data, size_t len) {
  if (!data || !len) return NULL;
  return gfxBlobInternHashed(data, len, blobHash(data, len));
}

const void *gfxBlobRetain(const void *blob) {
  if (!blob) return NULL;
  Entry *e = entryOf(blob);
  pthread_mutex_lock(&g_mu);
  e->refs++;
  g_logical++; g_logical_bytes += e->len;
  pthread_mutex_unlock(&g_mu);
  return blob;
}

void gfxBlobRelease(const void *blob) {
  if (!blob) return;
  Entry *e = entryOf(blob);
  pthread_mutex_lock(&g_mu);
  g_logical--; g_logical_bytes -= e->len;
  if (--e->refs) { pthread_mutex_unlock(&g_mu); return; }
  Entry **pp = &g_buckets[e->hash & (g_nbuckets - 1)];
  while (*pp != e) pp = &(*pp)->next;   // e is in its bucket while it has references
  *pp = e->next;
  g_unique--; g_unique_bytes -= e->len;
  pthread_mutex_unlock(&g_mu);
  free(e);
}

void gfxBlobPsoLive(int delta) { atomic_fetch_add_explicit(&g_live_psos, delta, memory_order_relaxed); }

void gfxPsoMemStats(GfxPsoMemStats *out) {
  if (!out) return;
  int64_t live = atomic_load_explicit(&g_live_psos, memory_order_relaxed);
  pthread_mutex_lock(&g_mu);
  out->live_psos = live > 0 ? (uint64_t)live : 0;
  out->logical_blobs = g_logical;
  out->logical_blob_bytes = g_logical_bytes;
  out->unique_blobs = g_unique;
  out->unique_blob_bytes = g_unique_bytes;
  pthread_mutex_unlock(&g_mu);
}
