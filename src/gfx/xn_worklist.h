// Whole and torn entries in a list of pipelines (worklist.xnw, worklist.declared.xnw; entries: gfx_internal.h
// XnWorkItemHdr, then up to three shaders). A game that ends inside a write leaves the beginning of an entry, and the next
// one writes behind it. Read by its own length, such an entry swallows the beginning of the next one, and all later ones
// are lost. Here the readers find the next good one. Nothing is ever cut from a list: another game may be writing to it.
// Only pread. tools/play/build_shaders.py has the same rules.
#ifndef XN_WORKLIST_H
#define XN_WORKLIST_H
#include <stdint.h>
#include <string.h>
#include <unistd.h>

enum { XN_WL_HDR = 496, XN_WL_KIND = 4, XN_WL_MESH = 312, XN_WL_LEN = 480, XN_WL_MAX_BLOB = 16 << 20 };   // gfx_pso.c asserts the offsets

static inline int xnWlRead(int fd, void *to, size_t bytes, uint64_t at) {
  for (size_t got = 0; got < bytes;) {
    const ssize_t r = pread(fd, (char *)to + got, bytes - got, (off_t)(at + got));
    if (r <= 0) return 0;
    got += (size_t)r;
  }
  return 1;
}
// The length of the entry at `at` by its own header; 0: no whole header there that the game could have written. n: bytes of the file.
static inline uint64_t xnWlSize(int fd, uint64_t n, uint64_t at) {
  uint8_t h[XN_WL_HDR];
  uint32_t kind, mesh, len[3];
  if (at > n || n - at < XN_WL_HDR || !xnWlRead(fd, h, sizeof h, at) || memcmp(h, "XNW1", 4)) return 0;
  memcpy(&kind, h + XN_WL_KIND, 4); memcpy(&mesh, h + XN_WL_MESH, 4); memcpy(len, h + XN_WL_LEN, 12);
  if (kind > 2 || (kind == 1) != (mesh != 0)) return 0;
  if (len[0] > XN_WL_MAX_BLOB || len[1] > XN_WL_MAX_BLOB || len[2] > XN_WL_MAX_BLOB) return 0;
  if (kind == 2 ? len[0] || len[1] || !len[2] : !len[0] || len[2]) return 0;
  return (uint64_t)XN_WL_HDR + len[0] + len[1] + len[2];
}
// The first header that begins in [from, to); to: none; UINT64_MAX: the file cannot be read.
static inline uint64_t xnWlFind(int fd, uint64_t n, uint64_t from, uint64_t to) {
  uint8_t b[16384];
  const uint64_t top = n - to < 3 ? n : to + 3;   // it may begin in the last bytes before `to`
  while (from < top && top - from >= 4) {
    const size_t k = top - from < sizeof b ? (size_t)(top - from) : sizeof b;
    if (!xnWlRead(fd, b, k, from)) return UINT64_MAX;
    for (const uint8_t *p = b; (p = memmem(p, (size_t)(b + k - p), "XNW1", 4)); p++)
      if (xnWlSize(fd, n, from + (uint64_t)(p - b))) return from + (uint64_t)(p - b);
    from += k - 3;
  }
  return to;
}
// Where the next entry begins, from `at`, the end of the last one: `at` itself, or behind a torn one. An entry is torn when no
// entry follows its end and another begins inside it. With nothing good behind it `at` comes back, and the reader stops there.
static inline uint64_t xnWlNext(int fd, uint64_t n, uint64_t at) {
  for (;;) {
    const uint64_t size = xnWlSize(fd, n, at);
    uint64_t to = n;
    if (size && size <= n - at) {
      to = at + size;
      if (to == n || xnWlSize(fd, n, to)) return at;
    }
    const uint64_t next = xnWlFind(fd, n, at + 1, to);
    if (next >= to) return at;
    at = next;
  }
}
#endif
