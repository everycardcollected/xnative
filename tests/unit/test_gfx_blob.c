// The store of guest shader blobs (src/gfx/gfx_blob.c): equal blobs kept once, forced hash collisions, blobs of different length with the same
// beginning, retain and release by format variants, growth of the table, and many threads.
#include "gfx_blob.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
  fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static GfxPsoMemStats stats(void) { GfxPsoMemStats s; gfxPsoMemStats(&s); return s; }

static void test_dedup(void) {
  uint8_t a[100], b[100];
  for (int i = 0; i < 100; i++) a[i] = b[i] = (uint8_t)(i * 7);
  const void *x = gfxBlobIntern(a, sizeof a);
  const void *y = gfxBlobIntern(b, sizeof b);
  CHECK(x && x == y, "equal blobs must share storage");
  CHECK(x != (const void *)a && !memcmp(x, a, sizeof a), "interned bytes are a copy");
  CHECK(((uintptr_t)x & 15) == 0, "interned bytes are 16-byte aligned");
  GfxPsoMemStats s = stats();
  CHECK(s.unique_blobs == 1 && s.unique_blob_bytes == 100, "unique %llu/%llu",
        (unsigned long long)s.unique_blobs, (unsigned long long)s.unique_blob_bytes);
  CHECK(s.logical_blobs == 2 && s.logical_blob_bytes == 200, "logical %llu/%llu",
        (unsigned long long)s.logical_blobs, (unsigned long long)s.logical_blob_bytes);
  b[50] ^= 1;
  const void *z = gfxBlobIntern(b, sizeof b);
  CHECK(z && z != x && !memcmp(z, b, sizeof b), "different content, different blob");
  memset(a, 0, sizeof a);
  CHECK(((const uint8_t *)x)[1] == 7, "interned bytes do not alias the source");
  gfxBlobRelease(x); gfxBlobRelease(y); gfxBlobRelease(z);
  s = stats();
  CHECK(s.unique_blobs == 0 && s.logical_blobs == 0 && s.unique_blob_bytes == 0 && s.logical_blob_bytes == 0,
        "all released");
}

static void test_collisions_and_lengths(void) {
  const uint64_t H = 0x1234;   // every blob below lands in one bucket with one hash
  uint8_t p[64]; for (int i = 0; i < 64; i++) p[i] = (uint8_t)i;
  uint8_t q[64]; memcpy(q, p, 64); q[63] = 0xff;
  const void *a = gfxBlobInternHashed(p, 64, H);
  const void *b = gfxBlobInternHashed(q, 64, H);   // same hash + length, different bytes
  const void *c = gfxBlobInternHashed(p, 32, H);   // same hash, a prefix of p
  const void *d = gfxBlobInternHashed(p, 64, H);
  CHECK(a && b && c && a != b && a != c && b != c, "colliding hashes never merge different blobs");
  CHECK(a == d, "equal blob found behind colliding chain");
  CHECK(!memcmp(a, p, 64) && !memcmp(b, q, 64) && !memcmp(c, p, 32), "bytes intact");
  GfxPsoMemStats s = stats();
  CHECK(s.unique_blobs == 3 && s.unique_blob_bytes == 160, "unique %llu/%llu",
        (unsigned long long)s.unique_blobs, (unsigned long long)s.unique_blob_bytes);
  // Release out of insertion order (middle of the chain first).
  gfxBlobRelease(b);
  CHECK(gfxBlobInternHashed(p, 64, H) == a, "chain intact after unlinking a middle entry");
  gfxBlobRelease(a); gfxBlobRelease(d); gfxBlobRelease(c);
  CHECK(stats().unique_blobs == 1, "one ref of a left");
  gfxBlobRelease(a);
  CHECK(stats().unique_blobs == 0 && stats().logical_blobs == 0, "all released");
  CHECK(gfxBlobIntern(p, 0) == NULL && gfxBlobIntern(NULL, 4) == NULL, "empty blobs are not interned");
  CHECK(gfxBlobRetain(NULL) == NULL, "retain NULL");
  gfxBlobRelease(NULL);
}

// The lazy-PSO lifecycle: a base interns VS/PS, two format variants retain them, everything is released in any order.
static void test_variants(void) {
  uint8_t vs[300], ps[500];
  for (int i = 0; i < 300; i++) vs[i] = (uint8_t)(i ^ 0x5a);
  for (int i = 0; i < 500; i++) ps[i] = (uint8_t)(i ^ 0xa5);
  const void *base[2] = {gfxBlobIntern(vs, sizeof vs), gfxBlobIntern(ps, sizeof ps)};
  gfxBlobPsoLive(1);
  const void *v1[2] = {gfxBlobRetain(base[0]), gfxBlobRetain(base[1])};
  gfxBlobPsoLive(1);
  const void *v2[2] = {gfxBlobRetain(base[0]), gfxBlobRetain(base[1])};
  gfxBlobPsoLive(1);
  GfxPsoMemStats s = stats();
  CHECK(s.live_psos == 3 && s.unique_blobs == 2 && s.unique_blob_bytes == 800 && s.logical_blob_bytes == 2400,
        "variants share: live=%llu uniq=%llu/%llu log=%llu", (unsigned long long)s.live_psos,
        (unsigned long long)s.unique_blobs, (unsigned long long)s.unique_blob_bytes,
        (unsigned long long)s.logical_blob_bytes);
  // Base destroyed first: variants keep the bytes.
  gfxBlobRelease(base[0]); gfxBlobRelease(base[1]); gfxBlobPsoLive(-1);
  CHECK(!memcmp(v1[0], vs, sizeof vs) && !memcmp(v2[1], ps, sizeof ps), "variants outlive the base");
  gfxBlobRelease(v1[0]); gfxBlobRelease(v1[1]); gfxBlobPsoLive(-1);
  gfxBlobRelease(v2[1]); gfxBlobRelease(v2[0]); gfxBlobPsoLive(-1);
  s = stats();
  CHECK(s.live_psos == 0 && s.unique_blobs == 0 && s.logical_blobs == 0, "variant lifecycle balanced");
}

static void test_growth(void) {
  enum { N = 20000 };
  const void **h = calloc(N, sizeof *h);
  for (uint32_t i = 0; i < N; i++) { uint32_t v[3] = {i, i * 2654435761u, ~i}; h[i] = gfxBlobIntern(v, sizeof v); }
  CHECK(stats().unique_blobs == N, "growth keeps every entry");
  for (uint32_t i = 0; i < N; i++) {
    uint32_t v[3] = {i, i * 2654435761u, ~i};
    const void *x = gfxBlobIntern(v, sizeof v);
    if (x != h[i]) { CHECK(0, "lookup after growth %u", i); break; }
    gfxBlobRelease(x);
  }
  for (uint32_t i = 0; i < N; i++) gfxBlobRelease(h[i]);
  free(h);
  CHECK(stats().unique_blobs == 0 && stats().logical_blob_bytes == 0, "growth released");
}

static void *churn(void *arg) {
  uint32_t seed = (uint32_t)(uintptr_t)arg;
  for (int it = 0; it < 20000; it++) {
    seed = seed * 1664525u + 1013904223u;
    uint32_t v[4] = {seed % 64u, 1, 2, 3};   // 64 distinct blobs shared across threads
    const void *a = gfxBlobIntern(v, sizeof v);
    const void *b = gfxBlobRetain(a);
    if (memcmp(a, v, sizeof v)) { __atomic_fetch_add(&fails, 1, __ATOMIC_RELAXED); break; }
    gfxBlobRelease(a);
    gfxBlobRelease(b);
  }
  return NULL;
}

static void test_threads(void) {
  pthread_t t[8];
  for (uintptr_t i = 0; i < 8; i++) pthread_create(&t[i], NULL, churn, (void *)(i + 1));
  for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
  GfxPsoMemStats s = stats();
  CHECK(s.unique_blobs == 0 && s.logical_blobs == 0, "threaded churn balanced (%llu/%llu)",
        (unsigned long long)s.unique_blobs, (unsigned long long)s.logical_blobs);
}

int main(void) {
  test_dedup();
  test_collisions_and_lengths();
  test_variants();
  test_growth();
  test_threads();
  printf("test_gfx_blob: %s (%d failure%s)\n", fails ? "FAIL" : "ALL PASS", fails, fails == 1 ? "" : "s");
  return fails ? 1 : 0;
}
