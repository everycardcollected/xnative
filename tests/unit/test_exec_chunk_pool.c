// The pool of ring chunks (src/exec/exec_chunk_pool.h), CPU only. 1. The rules alone: size classes, how much larger a chunk may be, when one is taken
// in or thrown out, XNATIVE_RING_POOL_MIB. 2. A model that runs acquire_chunk / recycle_chunks as exec_metal.m does (best fit from the back, least
// recently used out at the front), with tickets whose bytes follow a measured distribution of the game (23,595 frames, steps of 50 MB). It counts new
// Metal buffers and evictions with fixed caps of 64 / 128 MiB and with the defaults, and checks that pooled bytes stay under the cap, the count in
// flight returns to 0, and every chunk fits its request. --neg: with the fixed caps the same load must show chunks made and thrown out all the time.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec_chunk_pool.h"

static int g_fail;
#define CHECK(c) do { if (!(c)) { g_fail++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
#define MIB (1ull << 20)

// pool model
enum { kMaxPool = 4096, kMaxHeld = 512, kLat = 3 };
typedef struct { uint64_t len[kMaxPool]; uint32_t n; uint64_t bytes, cap; } Pool;
typedef struct {
  Pool sh, pr;
  uint64_t alloc, reused, evicted, flight;
} Model;
typedef struct { uint64_t len[kMaxHeld]; uint8_t priv[kMaxHeld]; uint32_t n; } Ticket;

static void out(Model *m, Pool *v) {
  v->bytes -= v->len[0];
  memmove(&v->len[0], &v->len[1], (v->n - 1) * sizeof v->len[0]);
  v->n--;
  m->evicted++;
}
static uint64_t acquire(Model *m, int priv, uint64_t n) {
  Pool *p = priv ? &m->pr : &m->sh;
  uint64_t need = execChunkNeed(n);
  if (need <= EXEC_CHUNK_POOL_MAX_CHUNK) {
    uint32_t best = UINT32_MAX;
    uint64_t best_len = UINT64_MAX;
    for (uint32_t i = p->n; i-- > 0;) {
      uint64_t len = p->len[i];
      if (execChunkFits(len, need) && len < best_len) {
        best = i; best_len = len;
        if (len == need) break;
      }
    }
    if (best != UINT32_MAX) {
      memmove(&p->len[best], &p->len[best + 1], (p->n - best - 1) * sizeof p->len[0]);
      p->n--;
      p->bytes -= best_len;
      m->flight += best_len;
      m->reused++;
      CHECK(best_len >= n);
      return best_len;
    }
  }
  const uint64_t limit = execChunkPoolLimit(m->sh.cap, m->pr.cap);
  for (Pool *v = &m->sh; v; v = v == &m->sh ? &m->pr : NULL)
    while (execChunkPoolMakeRoom(m->sh.bytes + m->pr.bytes + m->flight, need, limit, v->bytes, v->cap)) out(m, v);
  m->alloc++;
  m->flight += need;
  return need;
}
static void recycle(Model *m, int priv, uint64_t len) {
  Pool *p = priv ? &m->pr : &m->sh, *o = priv ? &m->sh : &m->pr;
  const uint64_t cap = execChunkPoolLimit(p->cap, o->cap);
  m->flight -= len;
  if (execChunkPoolAdmissible(len, cap)) {
    if (execChunkPoolEvictFirst(execChunkPoolHeld(p->bytes, o->bytes), len, cap)) {
      while (execChunkPoolHeld(p->bytes, o->bytes) + len > cap) out(m, execChunkPoolOtherGives(p->bytes, o->bytes, o->cap) ? o : p);
    }
    if (execChunkPoolHeld(p->bytes, o->bytes) + len <= cap && p->n < kMaxPool) {
      p->len[p->n++] = len;
      p->bytes += len;
    } else {
      m->evicted++;
    }
  } else {
    m->evicted++;
  }
  CHECK(p->bytes + o->bytes <= p->cap + o->cap);
}

// The histogram groups ring_flt_mb values into 50 MB buckets starting at zero.
static const uint32_t kHist[10] = {3958, 1560, 2103, 2767, 7943, 5598, 2196, 425, 57, 3};
static uint64_t g_rng = 0x243f6a8885a308d3ull;
static uint64_t rnd(uint64_t mod) {
  g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
  return g_rng % mod;
}
static uint64_t sample_flight_mb(void) {
  uint32_t tot = 0;
  for (int i = 0; i < 10; i++) tot += kHist[i];
  uint64_t r = rnd(tot);
  for (int i = 0; i < 10; i++) {
    if (r < kHist[i]) return (uint64_t)i * 50u + rnd(50);
    r -= kHist[i];
  }
  return 0;
}

typedef struct { uint64_t alloc, evicted, reused, frames, max_pool, alloc_steady; } Run;

// Each frame submits tickets holding ~(target in-flight / kLat) bytes of chunks (55% shared uploads, 45% private
// scratch; mostly 4 MiB pieces, some 8-32 MiB conversion images, rarely a 48 MiB one), retired kLat frames later.
static Run run_model(uint64_t sh_cap, uint64_t pr_cap, uint32_t frames, uint64_t seed) {
  static Ticket ring[kLat];
  memset(ring, 0, sizeof ring);
  static Model m;
  memset(&m, 0, sizeof m);
  m.sh.cap = sh_cap;
  m.pr.cap = pr_cap;
  g_rng = seed;
  Run r = {0};
  uint64_t target = sample_flight_mb();
  for (uint32_t f = 0; f < frames; f++) {
    Ticket *t = &ring[f % kLat];
    for (uint32_t k = 0; k < t->n; k++) recycle(&m, t->priv[k], t->len[k]);
    t->n = 0;
    if (f % 30u == 0) target = sample_flight_mb();   // the driving phase changes every ~second
    uint64_t want = (target * MIB) / kLat, got = 0;
    while (got < want && t->n < kMaxHeld) {
      int priv = rnd(100) < 45;
      uint64_t q = rnd(100), n = q < 80 ? 1 + rnd(4 * MIB) : q < 97 ? 4 * MIB + rnd(28 * MIB) : 40 * MIB + rnd(8 * MIB);
      uint64_t len = acquire(&m, priv, n);
      t->len[t->n] = len;
      t->priv[t->n] = (uint8_t)priv;
      t->n++;
      got += len;
    }
    uint64_t pool = m.sh.bytes + m.pr.bytes;
    if (pool > r.max_pool) r.max_pool = pool;
    if (f == frames / 4) r.alloc_steady = m.alloc;   // allocations after warm-up = alloc - alloc_steady
  }
  for (uint32_t s = 0; s < kLat; s++) {
    for (uint32_t k = 0; k < ring[s].n; k++) recycle(&m, ring[s].priv[k], ring[s].len[k]);
    ring[s].n = 0;
  }
  CHECK(m.flight == 0);
  CHECK(m.sh.bytes + m.pr.bytes <= sh_cap + pr_cap);
  r.alloc = m.alloc; r.evicted = m.evicted; r.reused = m.reused; r.frames = frames;
  r.alloc_steady = m.alloc - r.alloc_steady;
  return r;
}

// Bursts of 440 MiB of shared chunks beside 216 MiB of private ones, as in the game. Nothing is thrown out, nothing made after the first burst.
static void bursts(void) {
  static Model m;
  memset(&m, 0, sizeof m);
  m.sh.cap = EXEC_CHUNK_POOL_SHARED_DEFAULT; m.pr.cap = EXEC_CHUNK_POOL_PRIVATE_DEFAULT;
  uint64_t first = 0;
  for (int r = 0; r < 50; r++) {
    for (int i = 0; i < 110; i++) (void)acquire(&m, 0, 4 * MIB);
    for (int i = 0; i < 54; i++) (void)acquire(&m, 1, 4 * MIB);
    for (int i = 0; i < 110; i++) recycle(&m, 0, 4 * MIB);
    for (int i = 0; i < 54; i++) recycle(&m, 1, 4 * MIB);
    if (!r) first = m.alloc;
  }
  CHECK(first == 164 && m.alloc == first && m.evicted == 0);
}
// One kind has filled the whole limit, then the other needs up to its own cap, again and again: it gets it at once, the first kind's idle chunks
// go, together never more than the limit, and after the first time nothing is made or thrown out any more. Both ways round.
static void starve(void) {
  static Model m;
  for (int one = 0; one < 2; one++) {
    memset(&m, 0, sizeof m);
    m.sh.cap = EXEC_CHUNK_POOL_SHARED_DEFAULT; m.pr.cap = EXEC_CHUNK_POOL_PRIVATE_DEFAULT;
    Pool *a = one ? &m.pr : &m.sh, *b = one ? &m.sh : &m.pr;
    const uint64_t limit = m.sh.cap + m.pr.cap;
    const int all = (int)(limit / (4 * MIB)), part = (int)(b->cap / (4 * MIB));
    for (int i = 0; i < all; i++) (void)acquire(&m, one, 4 * MIB);
    for (int i = 0; i < all; i++) recycle(&m, one, 4 * MIB);
    CHECK(a->bytes == limit && m.evicted == 0);
    for (int r = 0; r < 3; r++) {
      for (int i = 0; i < part; i++) {
        CHECK(acquire(&m, !one, 4 * MIB) == 4 * MIB);
        CHECK(m.sh.bytes + m.pr.bytes + m.flight <= limit);
      }
      for (int i = 0; i < part; i++) recycle(&m, !one, 4 * MIB);
      CHECK(b->bytes == b->cap && a->bytes == a->cap && m.alloc == (uint64_t)(all + part) && m.evicted == (uint64_t)part);
    }
    // Both within their caps and more in use than the limit allows: new ones are still made, no idle one goes.
    const uint64_t gone = m.evicted;
    for (int i = 0; i < part + 8; i++) (void)acquire(&m, !one, 4 * MIB);
    CHECK(m.evicted == gone && a->bytes == a->cap);
    // What comes back above the limit pushes out its own kind, not the other below its cap.
    for (int i = 0; i < part + 8; i++) recycle(&m, !one, 4 * MIB);
    CHECK(a->bytes == a->cap && b->bytes == b->cap && m.evicted == gone + 8 && m.flight == 0);
    // The other kind's chunks are still in use while the first fills the limit: when they come back they are kept, up to their cap.
    memset(&m, 0, sizeof m);
    m.sh.cap = EXEC_CHUNK_POOL_SHARED_DEFAULT; m.pr.cap = EXEC_CHUNK_POOL_PRIVATE_DEFAULT;
    for (int i = 0; i < all; i++) (void)acquire(&m, one, 4 * MIB);
    for (int i = 0; i < part; i++) (void)acquire(&m, !one, 4 * MIB);
    for (int i = 0; i < all; i++) recycle(&m, one, 4 * MIB);
    CHECK(a->bytes == limit && m.evicted == 0);
    for (int i = 0; i < part; i++) recycle(&m, !one, 4 * MIB);
    CHECK(a->bytes == a->cap && b->bytes == b->cap && m.evicted == (uint64_t)part && m.flight == 0);
  }
}
int main(int argc, char **argv) {
  const int neg = argc > 1 && strcmp(argv[1], "--neg") == 0;
  // 1. policy units
  CHECK(execChunkNeed(1) == 4 * MIB);
  CHECK(execChunkNeed(4 * MIB) == 4 * MIB);
  CHECK(execChunkNeed(4 * MIB + 1) == 8 * MIB);
  CHECK(execChunkNeed(48 * MIB) == 64 * MIB);
  CHECK(execChunkNeed(64 * MIB + 1) == 64 * MIB + 1);   // unpoolable: exact size
  CHECK(execChunkFits(4 * MIB, 4 * MIB) && execChunkFits(8 * MIB, 4 * MIB) && !execChunkFits(16 * MIB, 4 * MIB));
  CHECK(!execChunkFits(4 * MIB, 8 * MIB));
  CHECK(execChunkPoolAdmissible(64 * MIB, 384 * MIB) && !execChunkPoolAdmissible(64 * MIB + 1, 384 * MIB));
  CHECK(!execChunkPoolAdmissible(64 * MIB, 32 * MIB));
  CHECK(execChunkPoolEvictFirst(62 * MIB, 4 * MIB, 64 * MIB) && !execChunkPoolEvictFirst(60 * MIB, 4 * MIB, 64 * MIB));
  CHECK(!execChunkPoolEvictFirst(60 * MIB, 64 * MIB, 64 * MIB));   // a chunk > cap/2 never throws others out
  uint64_t s = 0, p = 0;
  execChunkPoolCapsParse(NULL, &s, &p);
  CHECK(s == EXEC_CHUNK_POOL_SHARED_DEFAULT && p == EXEC_CHUNK_POOL_PRIVATE_DEFAULT);
  execChunkPoolCapsParse("", &s, &p);
  CHECK(s == EXEC_CHUNK_POOL_SHARED_DEFAULT && p == EXEC_CHUNK_POOL_PRIVATE_DEFAULT);
  execChunkPoolCapsParse("legacy", &s, &p);
  CHECK(s == 64 * MIB && p == 128 * MIB);
  execChunkPoolCapsParse("0", &s, &p);
  CHECK(s == 64 * MIB && p == 128 * MIB);
  execChunkPoolCapsParse("512", &s, &p);
  CHECK(s == 512 * MIB && p == 512 * MIB);
  execChunkPoolCapsParse("256,640", &s, &p);
  CHECK(s == 256 * MIB && p == 640 * MIB);
  execChunkPoolCapsParse("1", &s, &p);
  CHECK(s == 64 * MIB && p == 64 * MIB);
  execChunkPoolCapsParse("99999", &s, &p);
  CHECK(s == 4096 * MIB && p == 4096 * MIB);
  execChunkPoolCapsParse("junk", &s, &p);
  CHECK(s == EXEC_CHUNK_POOL_SHARED_DEFAULT && p == EXEC_CHUNK_POOL_PRIVATE_DEFAULT);

  bursts();
  starve();
  // 2. workload model
  const uint32_t frames = 23595;
  Run old_r = run_model(EXEC_CHUNK_POOL_SHARED_LEGACY, EXEC_CHUNK_POOL_PRIVATE_LEGACY, frames, 0x9e3779b97f4a7c15ull);
  Run new_r = run_model(EXEC_CHUNK_POOL_SHARED_DEFAULT, EXEC_CHUNK_POOL_PRIVATE_DEFAULT, frames, 0x9e3779b97f4a7c15ull);
  printf("[pool model] %u frames, ring_flt per r86_40 histogram\n", frames);
  printf("  legacy 64/128 MiB : alloc=%llu evicted=%llu reused=%llu steady_alloc=%llu (%.2f/frame) max_pool=%.0f MiB\n",
         (unsigned long long)old_r.alloc, (unsigned long long)old_r.evicted, (unsigned long long)old_r.reused,
         (unsigned long long)old_r.alloc_steady, (double)old_r.alloc_steady / (frames * 3 / 4), (double)old_r.max_pool / MIB);
  printf("  384/384 MiB: alloc=%llu evicted=%llu reused=%llu steady_alloc=%llu (%.2f/frame) max_pool=%.0f MiB\n",
         (unsigned long long)new_r.alloc, (unsigned long long)new_r.evicted, (unsigned long long)new_r.reused,
         (unsigned long long)new_r.alloc_steady, (double)new_r.alloc_steady / (frames * 3 / 4), (double)new_r.max_pool / MIB);
  if (neg) {
    // The planted fault: the fixed caps must make and throw out chunks all the time.
    if (old_r.alloc_steady > 1000 && old_r.evicted > 1000) {
      printf("NEG CONTROL DETECTED: legacy caps churn %llu allocations after warm-up\n", (unsigned long long)old_r.alloc_steady);
      return 1;
    }
    printf("NEG CONTROL MISSED\n");
    return 0;
  }
  CHECK(old_r.alloc_steady > 1000);
  CHECK(new_r.alloc_steady * 20 < old_r.alloc_steady);      // >= 20x fewer steady-state allocations
  CHECK(new_r.evicted * 20 < old_r.evicted);
  CHECK(new_r.max_pool <= EXEC_CHUNK_POOL_SHARED_DEFAULT + EXEC_CHUNK_POOL_PRIVATE_DEFAULT);
  if (g_fail) { printf("%d FAILED\n", g_fail); return 1; }
  printf("test_exec_chunk_pool: OK\n");
  return 0;
}
