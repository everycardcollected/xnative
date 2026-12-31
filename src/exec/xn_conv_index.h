// xn_conv_index.h: which unfinished conversions does an upload meet? The index beside Exec.conv_vas, all under Exec.lock.
//
// What a conversion adds to an upload's wait hangs on its ticket alone, and all jobs of one item (one conv_tag) have one ticket. So the
// upload needs the set of items it meets, in any order: those with a job on one of its textures or their storage, and those with a job
// on bytes it reads. Conversions into guest memory (to_title) are the exception: their test spends a budget, so their order counts. They
// are few, and stay a list in the order they came.
//
// Bytes: a job stands in the cells its range covers, at the first level where these are at most four. An asker looks into every cell its
// own ranges cover, at each level in use. A cell keeps the job's whole range, and the answer comes from that range, never from the cell.
// Gone items are only marked. When more than half is gone, the rest is packed.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { XN_CX_TAGS = 4096, XN_CX_LEVELS = 12, XN_CX_PACK = 4096 };
#define XN_CX_NONE UINT32_MAX
typedef struct { uint64_t tag, ticket; uint32_t next, nodes, seen; uint8_t gone; } XnCxItem;   // ticket UINT64_MAX: not committed yet
typedef struct { uint64_t key, lo, hi; uint32_t item, next; } XnCxNode;
typedef struct { uint64_t va, bytes; uint32_t texture, root, item; } XnCxTitle;
typedef struct XnConvIndex {
  XnCxItem *item; uint32_t nitem, cap_item, gone_items, first;   // before `first` all are gone
  XnCxNode *node; uint32_t nnode, cap_node, gone_nodes;
  uint32_t *head, heads;                                         // heads: a power of two
  XnCxTitle *title; uint32_t ntitle, cap_title;
  uint32_t *hit, cap_hit, ask, at_level[XN_CX_LEVELS];
  uint64_t looked, packed;                                       // nodes looked at, and packings, ever
  uint32_t tags[XN_CX_TAGS];                                     // 1 + the newest item of the tag's chain, 0: none
} XnConvIndex;

static inline void *xnCxGrow_(void *p, uint32_t *cap, uint32_t need, size_t size) {
  if (need <= *cap) return p;
  uint32_t c = *cap ? *cap : 256u;
  while (c < need) c *= 2u;
  void *q = realloc(p, (size_t)c * size);
  if (!q) abort();
  *cap = c;
  return q;
}
static inline uint32_t xnCxSlot_(const XnConvIndex *x, uint64_t key) { return (uint32_t)((key * 0x9e3779b97f4a7c15ull) >> 32) & (x->heads - 1u); }
static inline uint64_t xnCxTexKey_(uint32_t h) { return 1ull << 63 | h; }
static inline uint32_t xnCxShift_(uint32_t level) { return 16u + 4u * level; }
static inline uint64_t xnCxCellKey_(uint32_t level, uint64_t cell) { return (uint64_t)level << 56 | cell; }
static inline void xnCxLink_(XnConvIndex *x, uint32_t n) {
  uint32_t *h = &x->head[xnCxSlot_(x, x->node[n].key)];
  x->node[n].next = *h; *h = n;
}
static inline void xnCxRelink_(XnConvIndex *x) {
  memset(x->head, 0xff, (size_t)x->heads * sizeof *x->head);
  for (uint32_t n = 0; n < x->nnode; n++) xnCxLink_(x, n);
}
static inline void xnCxNodeAdd_(XnConvIndex *x, uint32_t item, uint64_t key, uint64_t lo, uint64_t hi) {
  if (x->nnode >= x->heads) {
    const uint32_t c = x->heads ? x->heads * 2u : 1024u;
    uint32_t *h = realloc(x->head, (size_t)c * sizeof *h);
    if (!h) abort();
    x->head = h; x->heads = c;
    xnCxRelink_(x);
  }
  // Jobs of one item mostly follow each other: the same texture again needs nothing, a range that touches the last one lengthens it.
  const uint32_t top = x->head[xnCxSlot_(x, key)];
  if (top != XN_CX_NONE && x->node[top].key == key && x->node[top].item == item) {
    XnCxNode *t = &x->node[top];
    if (lo <= t->hi && t->lo <= hi) {
      if (lo < t->lo) t->lo = lo;
      if (hi > t->hi) t->hi = hi;
      return;
    }
  }
  x->node = xnCxGrow_(x->node, &x->cap_node, x->nnode + 1u, sizeof *x->node);
  x->node[x->nnode] = (XnCxNode){.key = key, .lo = lo, .hi = hi, .item = item};
  x->item[item].nodes++;
  xnCxLink_(x, x->nnode++);
}
static inline uint32_t xnCxItemOf_(XnConvIndex *x, uint64_t tag) {
  uint32_t *h = &x->tags[tag % XN_CX_TAGS];
  for (uint32_t i = *h; i; i = x->item[i - 1u].next)
    if (x->item[i - 1u].tag == tag && !x->item[i - 1u].gone && x->item[i - 1u].ticket == UINT64_MAX) return i - 1u;
  x->item = xnCxGrow_(x->item, &x->cap_item, x->nitem + 1u, sizeof *x->item);
  x->item[x->nitem] = (XnCxItem){.tag = tag, .ticket = UINT64_MAX, .next = *h};
  *h = ++x->nitem;
  return x->nitem - 1u;
}
// The jobs of one item come in one call after the other; bytes and va are not 0.
static inline void xnCxAdd(XnConvIndex *x, uint64_t tag, uint64_t va, uint64_t bytes, uint32_t texture, uint32_t root, int to_title) {
  const uint32_t i = xnCxItemOf_(x, tag);
  if (to_title) {
    x->title = xnCxGrow_(x->title, &x->cap_title, x->ntitle + 1u, sizeof *x->title);
    x->title[x->ntitle++] = (XnCxTitle){va, bytes, texture, root, i};
    return;
  }
  if (texture) xnCxNodeAdd_(x, i, xnCxTexKey_(texture), 0, 0);
  if (texture && root && root != texture) xnCxNodeAdd_(x, i, xnCxTexKey_(root), 0, 0);
  const uint64_t hi = bytes > UINT64_MAX - va ? UINT64_MAX : va + bytes;
  uint32_t l = 0;
  while (l + 1u < XN_CX_LEVELS && ((hi - 1u) >> xnCxShift_(l)) - (va >> xnCxShift_(l)) > 3u) l++;
  x->at_level[l]++;
  for (uint64_t c = va >> xnCxShift_(l); c <= (hi - 1u) >> xnCxShift_(l); c++) xnCxNodeAdd_(x, i, xnCxCellKey_(l, c), va, hi);
}
static inline void xnCxStamp(XnConvIndex *x, uint64_t tag, uint64_t ticket) {
  for (uint32_t i = x->tags[tag % XN_CX_TAGS]; i; i = x->item[i - 1u].next)
    if (x->item[i - 1u].tag == tag && !x->item[i - 1u].gone && x->item[i - 1u].ticket == UINT64_MAX) x->item[i - 1u].ticket = ticket;
}
static inline void xnCxGone_(XnConvIndex *x, uint32_t i) {
  x->item[i].gone = 1; x->gone_items++; x->gone_nodes += x->item[i].nodes;
}
static inline void xnCxSwept_(XnConvIndex *x) {
  uint32_t w = 0;
  for (uint32_t k = 0; k < x->ntitle; k++) if (!x->item[x->title[k].item].gone) x->title[w++] = x->title[k];
  x->ntitle = w;
  while (x->first < x->nitem && x->item[x->first].gone) x->first++;
  if (x->first == x->nitem) {   // nothing left, the usual case in a quiet frame: only the used places are cleared
    for (uint32_t n = 0; n < x->nnode; n++) x->head[xnCxSlot_(x, x->node[n].key)] = XN_CX_NONE;
    for (uint32_t i = 0; i < x->nitem; i++) x->tags[x->item[i].tag % XN_CX_TAGS] = 0;
    memset(x->at_level, 0, sizeof x->at_level);
    x->nitem = x->first = x->gone_items = x->nnode = x->gone_nodes = 0;
    return;
  }
  const int nodes = x->nnode > XN_CX_PACK && x->gone_nodes > x->nnode / 2u, items = x->nitem > XN_CX_PACK && x->gone_items > x->nitem / 2u;
  if (!nodes && !items) return;
  x->packed++;
  uint32_t *to = malloc((size_t)x->nitem * sizeof *to);   // where each item went
  if (!to) abort();
  memset(x->tags, 0, sizeof x->tags);
  w = 0;
  for (uint32_t i = 0; i < x->nitem; i++) {
    to[i] = XN_CX_NONE;
    if (x->item[i].gone) continue;
    uint32_t *h = &x->tags[x->item[i].tag % XN_CX_TAGS];
    x->item[w] = x->item[i]; x->item[w].next = *h; to[i] = w; *h = ++w;
  }
  x->nitem = w; x->first = 0; x->gone_items = 0;
  memset(x->at_level, 0, sizeof x->at_level);
  w = 0;
  for (uint32_t n = 0; n < x->nnode; n++) {
    if (to[x->node[n].item] == XN_CX_NONE) continue;
    x->node[w] = x->node[n]; x->node[w].item = to[x->node[n].item];
    if (!(x->node[w].key >> 63)) x->at_level[x->node[w].key >> 56]++;
    w++;
  }
  x->nnode = w; x->gone_nodes = 0;
  for (uint32_t k = 0; k < x->ntitle; k++) x->title[k].item = to[x->title[k].item];
  free(to);
  if (x->heads) xnCxRelink_(x);
}
static inline void xnCxDrop(XnConvIndex *x, uint64_t tag) {
  int any = 0;
  for (uint32_t i = x->tags[tag % XN_CX_TAGS]; i; i = x->item[i - 1u].next)
    if (x->item[i - 1u].tag == tag && !x->item[i - 1u].gone) { xnCxGone_(x, i - 1u); any = 1; }
  if (any) xnCxSwept_(x);
}
static inline void xnCxPrune(XnConvIndex *x, uint64_t ended) {
  int any = 0;
  for (uint32_t i = x->first; i < x->nitem; i++)
    if (!x->item[i].gone && x->item[i].ticket <= ended) { xnCxGone_(x, i); any = 1; }
  if (any) xnCxSwept_(x);
}
static inline int xnCxNew_(XnConvIndex *x, uint32_t i, uint64_t own) {   // an item that this question has not met yet
  return !x->item[i].gone && x->item[i].seen != x->ask && x->item[i].tag != own;
}
static inline void xnCxHit_(XnConvIndex *x, uint32_t i, uint32_t *n) {
  x->item[i].seen = x->ask;
  x->hit = xnCxGrow_(x->hit, &x->cap_hit, *n + 1u, sizeof *x->hit);
  x->hit[(*n)++] = i;
}
// The items with a job, not into guest memory, on one of the textures (slots of a table, 0: empty) or on bytes of the sorted, merged spans,
// without the item `own`: x->hit[0..n), each once. XN_CX_NONE: the spans are so wide that walking all conversions costs less.
static inline uint32_t xnCxMeets(XnConvIndex *x, const uint32_t *textures, uint32_t slots, const ExecVaSpan *sp, uint32_t nsp, uint64_t own) {
  if (!x->nnode) return 0;
  uint64_t cells = 0;
  for (uint32_t l = 0; l < XN_CX_LEVELS; l++)
    for (uint32_t s = 0; x->at_level[l] && s < nsp; s++) cells += ((sp[s].hi - 1u) >> xnCxShift_(l)) - (sp[s].lo >> xnCxShift_(l)) + 1u;
  if (cells > 1024u + 2ull * x->nnode) return XN_CX_NONE;
  if (!++x->ask) { for (uint32_t i = 0; i < x->nitem; i++) x->item[i].seen = 0; x->ask = 1; }
  uint32_t n = 0;
  uint64_t looked = 0;
  for (uint32_t s = 0; s < slots; s++) {
    if (!textures[s]) continue;
    const uint64_t key = xnCxTexKey_(textures[s]);
    for (uint32_t k = x->head[xnCxSlot_(x, key)]; k != XN_CX_NONE; k = x->node[k].next, looked++)
      if (x->node[k].key == key && xnCxNew_(x, x->node[k].item, own)) xnCxHit_(x, x->node[k].item, &n);
  }
  for (uint32_t l = 0; l < XN_CX_LEVELS; l++) {
    if (!x->at_level[l]) continue;
    uint64_t next = 0;   // cells before it have been looked into: two spans may lie in one
    for (uint32_t s = 0; s < nsp; s++) {
      const uint64_t last = (sp[s].hi - 1u) >> xnCxShift_(l);
      uint64_t c = sp[s].lo >> xnCxShift_(l);
      for (c = c < next ? next : c; c <= last; c++) {
        const uint64_t key = xnCxCellKey_(l, c);
        for (uint32_t k = x->head[xnCxSlot_(x, key)]; k != XN_CX_NONE; k = x->node[k].next, looked++) {
          const XnCxNode *o = &x->node[k];
          if (o->key == key && xnCxNew_(x, o->item, own) && execVaSpansOverlap(sp, nsp, o->lo, o->hi - o->lo)) xnCxHit_(x, o->item, &n);
        }
      }
      if (last + 1u > next) next = last + 1u;
    }
  }
  x->looked += looked;
  return n;
}
static inline void xnCxFree(XnConvIndex *x) {
  free(x->item); free(x->node); free(x->head); free(x->title); free(x->hit);
  memset(x, 0, sizeof *x);
}
