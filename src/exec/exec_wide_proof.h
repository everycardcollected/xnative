// The only inputs needed here are those that can change the set of
// output buffers. The bound shader still computes every store offset.
#ifndef EXEC_WIDE_PROOF_H
#define EXEC_WIDE_PROOF_H
#include "exec_wide_check.h"
#include "exec.h"
#include "../gpuc/backend/dxil_abi.h"

enum { WC_RECORDS = 1024, WC_FACTS = 6 * WC_RECORDS + 128, WC_BUCKETS = 16384 };
_Static_assert(2 * WC_RECORDS + 4 + WC_LIMIT / MEM_PAGE < WC_BUCKETS, "page table must have space");
enum { WC_UNKNOWN, WC_SKIN, WC_PAIR };
static inline unsigned xnWcFamily(uint64_t shader) {
  switch (shader) {
    case 0x0a7f019b4a473adfull: case 0xcbddad9f5f5b6b97ull:
    case 0xe00f66beb0d3b5ccull: case 0x7b458dd1ffefa57bull:
    case 0xe1d81158cc4b1b7aull: case 0x759b67cd2f24b335ull:
    case 0x8ae60179037f0ae6ull: return WC_SKIN;
    case 0x08b5053687339577ull: case 0xb7fdb6e6111e231cull:
    case 0x7e9c1b84209043f2ull: case 0x0a234ba16425325eull:
    case 0xac0f6df09cf586cfull: return WC_PAIR;
    default: return WC_UNKNOWN;
  }
}

// Each fact compares one word with live memory, the root constant buffer,
// the static descriptor table, or the global heap. Offsets are in bytes.
enum { WC_MEMORY, WC_ROOT, WC_STATIC, WC_HEAP };
typedef struct { uint64_t at; uint32_t kind, value; } XnWcFact;
typedef struct {
  uint32_t normal[4], plant[4], grid[4], n, passed, failed, maxStaticBase;
  XnWcFact facts[WC_FACTS];
} XnWcGate;

// Metal takes an indirect grid in whole groups. For the fault only,
// use the largest divisor that still keeps all SIMD groups intact.
static inline unsigned xnWcGrid(XnWcGate *g, uint32_t x, uint32_t y, uint32_t z, unsigned wide) {
  const uint32_t short_x = (x-1)*32;
  while (wide > 32 && short_x % wide) wide /= 2;
  memset(g->normal, 0, sizeof g->normal);
  memset(g->plant, 0, sizeof g->plant);
  g->grid[0] = x;
  g->grid[1] = y;
  g->grid[2] = z;
  g->grid[3] = short_x / wide;
  return wide;
}
static inline int xnWcVerified(const XnWcGate *g) {
  if (!g->n || g->n > WC_FACTS || g->passed != g->n || g->failed) return 0;
  return g->normal[0] == g->grid[0] && g->plant[0] == g->grid[3] &&
         g->normal[1] == g->grid[1] && g->normal[2] == g->grid[2] &&
         g->plant[1] == g->grid[1] && g->plant[2] == g->grid[2];
}
typedef struct {
  void *ctx;
  const uint32_t *user;
  uint64_t views, samplers;
  uint32_t rows;
  const uint64_t *windows;
  int (*read)(void *, uint64_t, uint32_t *, unsigned);
  uint32_t (*page)(void *, uint64_t);
  XnWcPage copy;
} XnWcMemory;
typedef struct {
  uint32_t nread, nw;
  uint32_t read[2 * WC_RECORDS + 4];
  uint32_t pages[WC_BUCKETS];
  XnBdRange write[WC_RECORDS + 2];
  uint64_t bands[16];
  XnWcGate gate;
} XnWcProof;

static inline int xnWcFact(XnWcProof *p, uint32_t kind, uint64_t at, uint32_t value) {
  XnWcGate *g = &p->gate;
  if (g->n >= WC_FACTS) return 0;
  g->facts[g->n++] = (XnWcFact){at, kind, value};
  return 1;
}
static inline int xnWcHandle(XnWcProof *p, uint32_t kind, uint32_t index, uint64_t gpu, uint32_t size) {
  const uint64_t at = 24ull * index;
  return xnWcFact(p, kind, at, (uint32_t)gpu) && xnWcFact(p, kind, at+4, (uint32_t)(gpu >> 32)) &&
         xnWcFact(p, kind, at+16, size) && xnWcFact(p, kind, at+20, 0);
}
static inline int xnWcBand(XnWcProof *p, const XnWcMemory *m, uint32_t band) {
  uint64_t *bits = &p->bands[band / 64], bit = 1ull << (band % 64);
  if (*bits & bit) return 1;
  *bits |= bit;
  return xnWcHandle(p, WC_HEAP, 2 * m->rows + band, ((uint64_t)band << 30) + m->windows[band], 0x40010000);
}

// No wrap or change of address space between forming a table address
// and loading its four words. Static and dynamic loads then agree.
static inline uint64_t xnWcTable(const XnWcMemory *m, unsigned root, uint32_t offset) {
  uint32_t lo = m->user[root] + offset;
  if (lo < m->user[root] || lo < 4096 || (lo & 3) || lo > UINT32_MAX - 15) return 0;
  uint32_t s = (uint32_t)m->samplers;
  int samp = (m->samplers >> 32) && s && lo >= s && lo - s < 65536;
  return ((samp ? m->samplers : m->views) & 0xff00000000ull) | lo;
}
static inline int xnWcRead(XnWcProof *p, const XnWcMemory *m, uint64_t va, uint32_t *w, unsigned n) {
  if (va < MEM_LO || va > MEM_HI - 4*n || (va & 3) || va % MEM_PAGE + 4*n > MEM_PAGE ||
      p->nread >= sizeof p->read / sizeof *p->read) return 0;
  uint32_t page = m->page(m->ctx, va);
  void *buffer = NULL;
  uint64_t off = 0;
  if (page >= MEM_PHYS_PAGES || m->copy(m->ctx, page, &buffer, &off) != WC_OK ||
      !m->read(m->ctx, va, w, n) || !xnWcBand(p, m, (uint32_t)(va >> 30))) return 0;
  p->read[p->nread++] = page;
  for (unsigned i = 0; i < n; i++)
    if (!xnWcFact(p, WC_MEMORY, va + m->windows[va >> 30] + i*4, w[i])) return 0;
  return 1;
}

static inline uint64_t xnWcBase(const uint32_t w[4]) {
  return w[0] | ((uint64_t)(w[1] & 255) << 32);
}
static inline uint32_t xnWcStride(const uint32_t w[4]) { return (w[1] >> 16) & 16383; }
static inline int xnWcLinear(const uint32_t w[4]) {
  return !(w[0] & 3) && !(w[1] >> 31) && !(w[3] & (1u << 23)) && (w[1] & 0xff00) != 0xc500;
}
static inline XnWcSkip xnWcOutput(XnWcProof *p, const XnWcMemory *m, uint64_t va, uint64_t bytes) {
  if (!bytes || (va & 3) || va < MEM_LO || va >= MEM_HI || bytes > MEM_HI - va) return WC_BAD_RANGE;
  if (bytes > WC_LIMIT) return WC_TOO_BIG;
  uint64_t end = va + ((bytes + 3) & ~3ull);
  for (uint32_t b = va >> 30; b <= (end-1) >> 30; b++)
    if (!xnWcBand(p, m, b)) return WC_NO_PROOF;
  // Union the intervals before visiting pages. Many records name one buffer.
  for (unsigned i = 0; i < p->nw;) {
    XnBdRange r = p->write[i];
    if (va > r.hi || r.lo > end) { i++; continue; }
    if (r.lo < va) va = r.lo;
    if (r.hi > end) end = r.hi;
    p->write[i] = p->write[--p->nw];
  }
  if (p->nw == sizeof p->write / sizeof *p->write) return WC_NO_PROOF;
  p->write[p->nw++] = (XnBdRange){va, end};
  return WC_OK;
}

// dxDecodeBufDesc limits the index in modes 0 and 1. A format store
// can touch four words even at the last element. In byte mode, only a
// zero stride bounds the address independently of the index.
static inline XnWcSkip xnWcTyped(XnWcProof *p, const XnWcMemory *m, const uint32_t w[4]) {
  if (!w[2]) return WC_OK;
  uint32_t stride = xnWcStride(w), mode = (w[3] >> 28) & 3;
  if (!xnWcLinear(w) || (stride && mode >= 2)) return WC_PROOF_MODE;
  return xnWcOutput(p, m, xnWcBase(w), (uint64_t)(w[2]-1) * stride + 16);
}

typedef struct { uint32_t slot, index; } XnWcBinding;
static inline int xnWcBindings(unsigned family, const DxilAbi *abi, const ExecBindSlot *slots,
                               unsigned ns, XnWcBinding bindings[2]) {
  const unsigned need = DXIL_ABI_F_GLOBAL_HEAP | DXIL_ABI_F_GLOBAL_WRITE | DXIL_ABI_F_BUF_SIZES;
  if (!abi || (abi->flags & need) != need || abi->n_res_heap > DXIL_MAX_RES_HEAP) return 0;
  unsigned found = 0;
  for (unsigned i = 0; i < abi->n_res_heap; i++) {
    const DxilResEntry *r = &abi->res_heap[i];
    if (r->kind == DX_BIND_CB || r->kind == DX_BIND_CB_RAW || r->kind == DX_BIND_SRV ||
        r->kind == DX_BIND_TYPED_SRV) continue;
    if (r->kind != DX_BIND_RAW_SRV && r->kind != DX_BIND_RAW_UAV) return 0;
    unsigned root = r->user_word, offset = r->first_byte;
    if (r->bp_slot != 0xfffe) {
      if (!slots || r->bp_slot >= ns || r->bp_slot >= 128 || slots[r->bp_slot].opcode_class != 4) return 0;
      root = slots[r->bp_slot].user_word;
      offset = slots[r->bp_slot].first_byte;
    }
    unsigned k;
    if (r->kind == DX_BIND_RAW_SRV) {
      if (family != WC_SKIN || root != 4 || offset != 448) continue;
      k = 1;
    } else if (family == WC_SKIN && root == 5 && offset == 224) k = 0;
    else if (family == WC_PAIR && root == 4 && (offset == 768 || offset == 800)) k = offset == 800;
    else return 0;
    if (found & (1u << k)) return 0;
    found |= 1u << k;
    bindings[k] = (XnWcBinding){r->bp_slot, i};
  }
  return found == 3;
}

static inline XnWcSkip xnWcDescribe(XnWcProof *p, const XnWcMemory *m, unsigned family,
                                    const XnWcBinding bindings[2]) {
  p->gate.n = p->gate.passed = p->gate.failed = p->nw = p->nread = 0;
  memset(p->bands, 0, sizeof p->bands);
  if (!m->windows || !m->user || (family != WC_PAIR && family != WC_SKIN)) return WC_NO_PROOF;
  for (unsigned i = 4; i <= (family == WC_PAIR ? 4u : 10u); i++)
    if (!xnWcFact(p, WC_ROOT, 4*i, m->user[i])) return WC_NO_PROOF;
  if (!xnWcFact(p, WC_ROOT, 109*4, m->rows) ||
      !xnWcFact(p, WC_ROOT, 111*4, (uint32_t)(m->views >> 32)) ||
      !xnWcFact(p, WC_ROOT, 112*4, (uint32_t)(m->samplers >> 32)) ||
      !xnWcFact(p, WC_ROOT, 113*4, (uint32_t)m->samplers)) return WC_NO_PROOF;
  for (unsigned k = 0; k < 2; k++) {
    unsigned root = family == WC_PAIR ? 4 : 5-k;
    unsigned offset = family == WC_PAIR ? 768 + 32*k : 224 + 224*k;
    uint32_t w[4];
    if (!xnWcRead(p, m, xnWcTable(m, root, offset), w, 4)) return WC_PROOF_INPUT;
    uint32_t stride = xnWcStride(w);
    uint64_t base = xnWcBase(w), length = (uint64_t)w[2] * (stride ? stride : 1);
    length = (length + 3) & ~3ull;
    uint32_t i = bindings[k].index;
    // A zero count gives no room in any dynamic mode. The static
    // stores also need a zero bound in the live root.
    if (!length && (family == WC_PAIR || !k)) {
      if (!xnWcFact(p, WC_ROOT, 4*(512+i), 0)) return WC_NO_PROOF;
      continue;
    }
    if (!xnWcLinear(w)) return WC_PROOF_MODE;
    if (!length || length > 0x7fffff00u || base < MEM_LO || base > MEM_HI - length ||
        !xnWcHandle(p, WC_STATIC, i, base + m->windows[base >> 30], (uint32_t)length) ||
        !xnWcFact(p, WC_ROOT, 4*(512+i), (uint32_t)length)) return WC_NO_PROOF;

    if (family == WC_PAIR || !k) {
      // The pair also writes via a PHI of the two raw descriptors.
      // Mode 3 subtracts both scalar and vector offsets from the size.
      if (family == WC_PAIR && (stride || ((w[3] >> 28) & 3) != 3)) return WC_PROOF_MODE;
      XnWcSkip why = xnWcOutput(p, m, base, length);
      if (why) return why;
      continue;
    }

    // The search returns user[6]+i for i < user[7], or discards the lane.
    // Read every candidate. The selected key is the low 24 bits of
    // word 15. The shader multiplies it by 32 before readfirstlane.
    uint32_t first = m->user[6], count = m->user[7];
    unsigned slot = bindings[k].slot;
    unsigned word = slot == 0xfffe ? 256+i : 128+slot;
    if (!stride || (stride & 3) || !count || count > WC_RECORDS ||
        (uint64_t)first + count > UINT32_MAX ||
        (uint64_t)(first + count - 1) * stride + 64 > length ||
        !xnWcFact(p, WC_ROOT, word*4, stride)) return WC_PROOF_RECORDS;
    for (uint32_t j = 0; j < count; j++) {
      uint32_t key, out[4];
      uint64_t record = base + (uint64_t)(first+j) * stride;
      if (!xnWcRead(p, m, record + 60, &key, 1) ||
          !xnWcRead(p, m, xnWcTable(m, 10, (key & 0xffffff) << 5), out, 4)) return WC_PROOF_INPUT;
      XnWcSkip why = xnWcTyped(p, m, out);
      if (why) return why;
    }
  }
  return WC_OK;
}

// The table has room for every input page and 256 MiB of outputs.
// The high bit marks pages whose contents select a destination.
static inline uint32_t *xnWcBucket(uint32_t *pages, uint32_t pg) {
  uint32_t i = ((pg ^ (pg >> 14)) * 2654435761u) % WC_BUCKETS;
  while (pages[i] && (pages[i] & 0x7fffffffu) != pg+1) i = (i+1) % WC_BUCKETS;
  return &pages[i];
}

// Physical page numbers catch a second address for a table or record.
// Copy whole pages so even the first and last partial words are saved.
static inline XnWcSkip xnWcPages(XnWcProof *p, const XnWcMemory *m, XnWcPlan *plan) {
  plan->count = plan->bytes = 0;
  uint32_t *pages = p->pages;
  memset(pages, 0, sizeof p->pages);
  for (unsigned i = 0; i < p->nread; i++)
    *xnWcBucket(pages, p->read[i]) = (p->read[i]+1) | 0x80000000u;
  for (unsigned i = 0; i < p->nw; i++) {
    XnBdRange r = p->write[i];
    for (uint64_t at = r.lo & ~(MEM_PAGE-1); at < r.hi; at += MEM_PAGE) {
      uint32_t pg = m->page(m->ctx, at);
      if (pg == MEM_NONE) continue;
      if (pg >= MEM_PHYS_PAGES) return WC_UNMAPPED;
      uint32_t *bucket = xnWcBucket(pages, pg);
      if (*bucket & 0x80000000u) return WC_PROOF_ALIAS;
      if (*bucket) continue;
      if (plan->bytes == WC_LIMIT) return WC_TOO_BIG;
      *bucket = pg+1;
      uint64_t off = 0;
      void *buffer = NULL;
      XnWcSkip why = m->copy(m->ctx, pg, &buffer, &off);
      if (why) return why;
      if (!buffer || off % MEM_PAGE || off > UINT64_MAX - MEM_PAGE) return WC_UNMAPPED;
      XnWcPiece *prev = plan->count ? &plan->pieces[plan->count-1] : NULL;
      if (prev && prev->buffer == buffer && prev->offset + prev->bytes == off) prev->bytes += MEM_PAGE;
      else plan->pieces[plan->count++] = (XnWcPiece){buffer, off, plan->bytes, MEM_PAGE};
      plan->bytes += MEM_PAGE;
    }
  }
  return plan->bytes ? WC_OK : WC_UNMAPPED;
}
#endif
