// ApuAlloc and ApuFree without the game: the table (xn_apu_blocks.h) and the decoder's answer whether a block is still in use (xnXmaLetGo).
#include "xn_apu_blocks.h"
#include "xnative_codec.h"
#include <stdio.h>

static int fails;
#define CHECK(x, ...) do { if (!(x)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define PAGE 65536ull
#define VA0  0x10000000ull

static XnApuBlocks T;
static uint32_t add(uint64_t va, uint64_t size, uint32_t align) { return xnApuAdd(&T, va, (size + PAGE - 1) & ~(PAGE - 1), size, align, 0); }
static void leave(uint64_t va) {   // an ApuFree with no decoder
  XnApuBlock b = {0};
  CHECK(xnApuFreed(&T, va), "0x%llx was not freed", (unsigned long long)va);
  while (xnApuLeaving(&T, b.apu, &b)) { XnApuBlock *p = xnApuAt(&T, b.apu); CHECK(p, "a leaving block is not found"); if (!p) return; p->state = XN_APU_IDLE; }
}
static void clear(void) { free(T.b); T = (XnApuBlocks){0}; }
static void in_order(const char *when) {
  for (uint32_t i = 0; i < T.n; i++) {
    const XnApuBlock *b = &T.b[i];
    CHECK(b->apu >= XN_APU_BASE && b->apu + xnApuSpan(b->size) <= XN_APU_TOP, "%s: block %u is outside", when, i);
    CHECK(!i || T.b[i - 1].apu + xnApuSpan(T.b[i - 1].size) <= b->apu, "%s: blocks %u and %u overlap", when, i - 1, i);
  }
}

// The table before: 512 places, never given back, and the call succeeded without one.
static struct { uint64_t va; uint32_t apu, size; } was[512]; static uint32_t nwas, was_next = XN_APU_BASE;
static uint32_t was_add(uint64_t va, uint32_t size) {
  const uint32_t apu = was_next; was_next += (uint32_t)xnApuSpan(size);
  if (nwas < 512) { was[nwas].va = va; was[nwas].apu = apu; was[nwas++].size = size; }
  return apu;
}
static uint64_t was_va(uint32_t apu) { for (uint32_t i = 0; i < nwas; i++) if (apu - was[i].apu < was[i].size) return was[i].va + (apu - was[i].apu); return 0; }

static void many(void) {
  static uint32_t a[2000];
  uint32_t old = 0;
  for (uint32_t i = 0; i < 2000; i++) {
    const uint32_t size = 100 + i % 150;   // never a multiple of 256: behind each block lies an address of nobody
    a[i] = add(VA0 + i * PAGE, size, 16);
    const uint32_t w = was_add(VA0 + i * PAGE, size);
    if (w && was_va(w) == VA0 + i * PAGE) old++;
  }
  CHECK(old == 512, "the old table found %u blocks, 512 expected: the test proves nothing", old);
  for (uint32_t i = 0; i < 2000; i++) {
    const uint64_t va = VA0 + i * PAGE;
    const uint32_t size = 100 + i % 150;
    CHECK(a[i] && xnApuToVa(&T, a[i]) == va && xnApuToVa(&T, a[i] + size - 1) == va + size - 1, "block %u is not found", i);
    CHECK(xnApuToVa(&T, a[i] + size) == 0 && xnApuFromVa(&T, va + 7) == a[i] + 7 && xnApuFromVa(&T, va + size) == 0, "block %u: its ends, or its address by va", i);
  }
  in_order("2000 blocks");
  CHECK(!xnApuToVa(&T, 0) && !xnApuToVa(&T, XN_APU_BASE - 1) && !xnApuToVa(&T, 0xffffffffu), "addresses of nobody");
  clear();
}
static void freed(void) {
  const uint32_t a = add(VA0, 5000, 256), b = add(VA0 + PAGE, 70000, 256);
  const uint32_t ours = xnApuAdd(&T, VA0 + 9 * PAGE, PAGE, 4096, 256, 1);
  CHECK(!(a & 255) && !(b & 255) && ours, "alignment");
  CHECK(!xnApuFreed(&T, VA0 + 16) && !xnApuFreed(&T, VA0 + 9 * PAGE) && !xnApuFreed(&T, 0), "only a block of the title, and by its beginning");
  CHECK(xnApuFreed(&T, VA0) && !xnApuFreed(&T, VA0), "freed once");
  uint64_t va = 0, bytes = 0;
  CHECK(xnApuToVa(&T, a + 4) == VA0 + 4 && !xnApuReuse(&T, PAGE, PAGE, &va, &bytes), "a leaving block: the decoder still finds it, nobody else gets it");
  xnApuAt(&T, a)->state = XN_APU_IDLE;
  CHECK(!xnApuToVa(&T, a + 4) && !xnApuFromVa(&T, VA0 + 4) && xnApuToVa(&T, b) == VA0 + PAGE, "an idle block is nobody's");
  CHECK(!xnApuReuse(&T, 2 * PAGE, PAGE, &va, &bytes) && xnApuReuse(&T, PAGE, PAGE, &va, &bytes) && va == VA0 && bytes == PAGE && T.n == 2, "its memory is used again");
  const uint32_t c = xnApuAdd(&T, va, bytes, 300, 16, 0);
  CHECK(c && c != a && xnApuToVa(&T, c) == VA0 && !xnApuToVa(&T, a), "under a new address: an old one finds nothing");
  leave(VA0 + PAGE);
  CHECK(!xnApuReuse(&T, 2 * PAGE, 4 * PAGE * 4096, &va, &bytes), "not where the alignment is wrong");
  in_order("after freeing");
  clear();
}
// A long session: 3 blocks at a time, 300,000 in all, once and again round the 32-bit addresses.
static void session(void) {
  uint64_t held[3] = {0}, mapped = 0;
  uint32_t most = 0;
  for (uint32_t k = 0; k < 300000; k++) {
    const uint64_t size = 1000 + (k * 7919ull) % 190000, need = (size + PAGE - 1) & ~(PAGE - 1);
    uint64_t *h = &held[k % 3], va = 0, bytes = need;
    if (*h) leave(*h);
    if (!xnApuReuse(&T, need, PAGE, &va, &bytes)) { va = VA0 + mapped; bytes = need; mapped += need; }
    const uint32_t apu = xnApuAdd(&T, va, bytes, size, 256, 0);
    if (!apu || xnApuToVa(&T, apu + 999) != va + 999) { CHECK(0, "allocation %u is not found", k); break; }
    *h = va;
    if (T.n > most) most = T.n;
    if (k % 10007 == 0) in_order("the long session");
  }
  CHECK(most <= 12 && mapped <= 40 * PAGE, "%u blocks, %llu KB mapped for 3 at a time", most, (unsigned long long)(mapped / 1024));
  clear();
  // Once round while old blocks still lie at the beginning; and no room at all.
  const uint32_t a = add(VA0, 4096, 256);
  T.next = XN_APU_TOP - 4096;
  const uint32_t b = add(VA0 + PAGE, 8192, 256), c = add(VA0 + 2 * PAGE, 256, 256);
  CHECK(a == XN_APU_BASE && b == a + 4096 && c == XN_APU_TOP - 4096 && xnApuToVa(&T, b) == VA0 + PAGE && xnApuToVa(&T, c) == VA0 + 2 * PAGE, "the first gap: 0x%x 0x%x 0x%x", a, b, c);
  CHECK(add(VA0 + 3 * PAGE, 0xfff00000ull, 256) == 0 && T.n == 3, "no room is said");
  in_order("once round");
  clear();
}

// the decoder
static uint32_t W[4][16];
#define CTX 0x1000u
static int rd(void *c, uint64_t va, void *p, size_t n) { (void)c; if (va < CTX || va - CTX + n > sizeof W) return 1; memcpy(p, (uint8_t *)W + (va - CTX), n); return 0; }
static int wr(void *c, uint64_t va, const void *p, size_t n) { (void)c; if (va < CTX || va - CTX + n > sizeof W) return 1; memcpy((uint8_t *)W + (va - CTX), p, n); return 0; }
static uint64_t find(void *c, uint32_t apu) { (void)c; return xnApuToVa(&T, apu); }
static int gone;
static void go(void *arg) { gone += *(int *)arg; }
static void in_use(void) {
  const XnCodecMem m = {.read = rd, .write = wr, .apu_va = find};
  XnXma *x = xnXmaCreate(&m, CTX, 4, 0);
  int one = 1;
  CHECK(x, "no contexts"); if (!x) return;
  const uint32_t apu = 0x200000, size = 0x3000;
  for (uint32_t k = 5; k <= 8; k++) {   // both inputs, the ring, the work area
    memset(W, 0, sizeof W); gone = 0;
    W[2][k] = apu + size - 1;
    CHECK(xnXmaLetGo(x, apu, size, go, &one) && gone == 1, "word %u of a context that doesn't run", k);
    xnXmaEnable(x, 2);
    CHECK(!xnXmaLetGo(x, apu, size, go, &one) && gone == 1, "word %u: taken away under a running context", k);
    CHECK(xnXmaLetGo(x, apu + size, size, go, &one) && gone == 2, "word %u: the block behind it", k);
    xnXmaDisable(x, 2);
    CHECK(xnXmaLetGo(x, apu, size, go, &one) && gone == 3, "word %u: after the stop", k);
  }
  xnXmaDestroy(x);
}

int main(void) {
  many(); freed(); session(); in_use();
  printf("test_apu_blocks: %d failures\n", fails);
  return fails != 0;
}
