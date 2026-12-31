// The memory the title gets from ApuAlloc, and the 32-bit addresses the sound decoder knows it by. Only the table: the caller has the lock, reserves
// the memory and asks the decoder (xnXmaLetGo) before a block goes from LEAVING to IDLE.
// LIVE: given to the title.
// LEAVING: freed by the title, but a running decode context still points into it, so the decoder still finds it.
// IDLE: free. Nobody finds it, its memory stays mapped and the next ApuAlloc of about its size gets it. As in the console's sound heap, a late read
// by the title still finds memory, and what is mapped follows what the title had at the same time, not all it ever asked for.
#ifndef XN_APU_BLOCKS_H
#define XN_APU_BLOCKS_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define XN_APU_BASE 0x00100000u
#define XN_APU_TOP  0xfff00000u
enum { XN_APU_LIVE, XN_APU_LEAVING, XN_APU_IDLE };
typedef struct { uint64_t va, bytes; uint32_t apu, size; uint8_t state, own; } XnApuBlock;   // bytes: what is mapped; own: ours (the decode contexts), never freed
typedef struct {
  XnApuBlock *b;         // by apu, without overlaps
  uint32_t n, cap, next; // next: behind every address given so far, so one that was freed comes back as late as possible
} XnApuBlocks;

static inline uint64_t xnApuSpan(uint64_t size) { return (size + 255u) & ~255ull; }

// Enters a block and returns its address, 0: no room. align: a power of two. With 0 the caller must not hand the memory out: the decoder could not find it.
static inline uint32_t xnApuAdd(XnApuBlocks *t, uint64_t va, uint64_t bytes, uint64_t size, uint32_t align, int own) {
  const uint64_t span = xnApuSpan(size), mask = (uint64_t)align - 1;
  uint64_t at = ((t->next ? t->next : XN_APU_BASE) + mask) & ~mask;
  uint32_t i = t->n;
  if (at + span > XN_APU_TOP) {   // once round: the first gap
    at = (XN_APU_BASE + mask) & ~mask;
    for (i = 0; i < t->n && at + span > t->b[i].apu; i++) {
      const uint64_t end = t->b[i].apu + xnApuSpan(t->b[i].size);
      if (end > at) at = (end + mask) & ~mask;
    }
    if (at + span > XN_APU_TOP) return 0;
  }
  if (t->n == t->cap) {
    const uint32_t cap = t->cap ? t->cap * 2 : 256;
    XnApuBlock *b = realloc(t->b, cap * sizeof *b);
    if (!b) return 0;
    t->b = b; t->cap = cap;
  }
  memmove(t->b + i + 1, t->b + i, (t->n - i) * sizeof *t->b);
  t->b[i] = (XnApuBlock){va, bytes, (uint32_t)at, (uint32_t)size, XN_APU_LIVE, (uint8_t)own};
  t->n++;
  if (at + span > t->next) t->next = (uint32_t)(at + span);
  return (uint32_t)at;
}
static inline void xnApuDrop(XnApuBlocks *t, XnApuBlock *b) {
  const uint32_t i = (uint32_t)(b - t->b);
  memmove(b, b + 1, (--t->n - i) * sizeof *b);
}
// The block an address of the decoder lies in, idle ones too; NULL: none.
static inline XnApuBlock *xnApuAt(XnApuBlocks *t, uint32_t apu) {
  uint32_t lo = 0, hi = t->n;
  while (lo < hi) { const uint32_t m = lo + (hi - lo) / 2; if (t->b[m].apu <= apu) lo = m + 1; else hi = m; }
  return lo && apu - t->b[lo - 1].apu < t->b[lo - 1].size ? &t->b[lo - 1] : NULL;
}
static inline uint64_t xnApuToVa(XnApuBlocks *t, uint32_t apu) {
  const XnApuBlock *b = xnApuAt(t, apu);
  return b && b->state != XN_APU_IDLE ? b->va + (apu - b->apu) : 0;
}
static inline uint32_t xnApuFromVa(const XnApuBlocks *t, uint64_t va) {
  for (uint32_t i = 0; i < t->n; i++) if (t->b[i].state != XN_APU_IDLE && va - t->b[i].va < t->b[i].size) return t->b[i].apu + (uint32_t)(va - t->b[i].va);
  return 0;
}
// ApuFree: 1 = the block is leaving now, 0 = no block of the title begins there.
static inline int xnApuFreed(XnApuBlocks *t, uint64_t va) {
  for (uint32_t i = 0; i < t->n; i++) if (t->b[i].va == va && t->b[i].state == XN_APU_LIVE && !t->b[i].own) { t->b[i].state = XN_APU_LEAVING; return 1; }
  return 0;
}
// The next leaving block above `apu` (0: from the start). A copy: the table may change.
static inline int xnApuLeaving(const XnApuBlocks *t, uint32_t apu, XnApuBlock *out) {
  for (uint32_t i = 0; i < t->n; i++) if (t->b[i].apu > apu && t->b[i].state == XN_APU_LEAVING) { *out = t->b[i]; return 1; }
  return 0;
}
// Takes the idle block that fits best out of the table: 1 = its memory is the caller's now. More than twice too large stays for something larger.
static inline int xnApuReuse(XnApuBlocks *t, uint64_t bytes, uint64_t va_align, uint64_t *va, uint64_t *got) {
  XnApuBlock *best = NULL;
  for (uint32_t i = 0; i < t->n; i++) {
    XnApuBlock *b = &t->b[i];
    if (b->state == XN_APU_IDLE && b->bytes >= bytes && b->bytes <= 2 * bytes && !(b->va & (va_align - 1)) && (!best || b->bytes < best->bytes)) best = b;
  }
  if (!best) return 0;
  *va = best->va; *got = best->bytes;
  xnApuDrop(t, best);
  return 1;
}
#endif
