#include "xn_tm_again.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum { PAGES = 1 << 22, PART = 16384, PAGE = 65536, SLOTS = 1 << 21, PROBE = 32 };
typedef struct { uint64_t content; uint32_t used, _pad; } Tag;   // of one part of a page; used: converted since it was read
typedef struct { uint64_t content, va; } Seen;                    // converted at least once, last at va
static Tag *g_tag;    // zero pages until used
static Seen *g_seen;
static XnTmAgain g_n;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static uint64_t mix(uint64_t x) {
  x ^= x >> 32; x *= 0xd6e8feb86659fd93ull;
  x ^= x >> 32; x *= 0xd6e8feb86659fd93ull;
  return x ^ x >> 32;
}
void xnTmAgainRead(uint64_t source, const uint32_t *pages, uint32_t n, uint32_t off, uint32_t len) {
  pthread_mutex_lock(&g_mu);
  if (!g_tag) g_tag = calloc((size_t)PAGES * 4, sizeof *g_tag);
  const uint64_t end = (uint64_t)off + len;
  for (uint64_t at = off / PART * (uint64_t)PART; g_tag && at < end && at / PAGE < n; at += PART) {
    const uint32_t page = pages[at / PAGE];
    if (page >= PAGES) continue;
    const int whole = at >= off && at + PART <= end;
    const uint64_t c = mix(source ^ mix(at - off + 1));
    g_tag[(size_t)page * 4 + at % PAGE / PART] = (Tag){whole ? c | 1 : 0, 0, 0};
  }
  pthread_mutex_unlock(&g_mu);
}
void xnTmAgainConvert(uint32_t page, uint32_t part, uint64_t va, uint32_t bytes) {
  if (page >= PAGES || part > 3) return;
  pthread_mutex_lock(&g_mu);
  if (!g_seen) g_seen = calloc(SLOTS, sizeof *g_seen);
  Tag none = {0}, *t = g_tag ? &g_tag[(size_t)page * 4 + part] : &none;
  uint64_t *n = !t->content ? &g_n.unknown : t->used ? &g_n.first : &g_n.full;
  for (uint32_t i = 0; g_seen && t->content && !t->used && i < PROBE; i++) {
    Seen *s = &g_seen[((t->content >> 1) + i) & (SLOTS - 1)];
    if (s->content && s->content != t->content) continue;
    n = !s->content ? &g_n.first : s->va == va ? &g_n.in_place : &g_n.moved;
    *s = (Seen){t->content, va};
    t->used = 1;
    break;
  }
  *n += bytes;
  g_n.parts++;
  pthread_mutex_unlock(&g_mu);
}
void xnTmAgainSpent(uint64_t ns) {
  pthread_mutex_lock(&g_mu);
  g_n.spent_ns += ns;
  pthread_mutex_unlock(&g_mu);
}
void xnTmAgainGet(XnTmAgain *out) {
  pthread_mutex_lock(&g_mu);
  *out = g_n;
  pthread_mutex_unlock(&g_mu);
}
void xnTmAgainReset(void) {
  pthread_mutex_lock(&g_mu);
  free(g_tag); free(g_seen);
  g_tag = NULL; g_seen = NULL;
  g_n = (XnTmAgain){0};
  pthread_mutex_unlock(&g_mu);
}
