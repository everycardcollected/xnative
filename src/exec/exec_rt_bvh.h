// Parse the guest BVH4 header to size a triangle build.
#ifndef XNATIVE_EXEC_RT_BVH_H
#define XNATIVE_EXEC_RT_BVH_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  EXEC_RT_BVH_MAX_BYTES = 0x20000000u, // 512 MiB sanity cap (fits RDNA2 29-bit node pointer range)
  EXEC_RT_BVH_MAX_TRIS  = 2097152u,    // 2M triangles per single BLAS safety cap
  EXEC_RT_BVH_ERR_BAD_HDR    = 4u,     // invalid/unusable header or out-of-bounds node pointer
  EXEC_RT_BVH_ERR_OPQ_MISMATCH = 6u,   // leaf opaque bit count/mask disagreed with CPU geom_flags split
};

typedef struct {
  int is_empty;       // 1 if BLAS has 0 live triangles (can bind dummy 0-tri BLAS)
  int has_valid_root; // 1 if root_ptr points to a valid box or triangle node
  uint32_t root_ptr;  // sanitized root node pointer (or 0xffffffff if none)
  uint32_t est_tris;  // estimated triangle capacity to allocate for extraction
} ExecRtBvhHeader;

// 64-bit header signature to detect reuse of a VA. Must match rt_blas_hdr_sig() in exec_kernels.inc.
static inline uint64_t execRtBvhHdrSig(uint32_t h0, uint32_t h3, uint32_t h10, uint32_t h12, uint32_t h13) {
  uint64_t a = ((uint64_t)h0) | ((uint64_t)h10 << 32);
  uint64_t b = ((uint64_t)h3) | ((uint64_t)h12 << 32);
  uint64_t c = ((uint64_t)h13) * 0x9e3779b97f4a7c15ull;
  uint64_t x = a ^ (b * 0xbf58476d1ce4e5b9ull) ^ c;
  x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
  x ^= x >> 27; x *= 0x94d049bb133111ebull;
  x ^= x >> 31;
  return x ? x : 1ull; // never 0 (0 = unset)
}

static inline int execRtIsValidNodePtr(uint32_t ptr) {
  if (ptr == 0u || ptr == 0xffffffffu || ptr == 0x3fffffffu) return 0;
  uint32_t ntype = ptr & 7u;
  if (ntype > 5u) return 0;
  uint32_t off = (ptr >> 3) << 6;
  return off >= 0x40u && off <= (EXEC_RT_BVH_MAX_BYTES - 64u);
}

static inline int execRtParseBvhHeader(uint32_t hdr0, uint32_t num_prims, uint32_t end_off,
                                       uint32_t root_ptr, uint32_t leaf_off, ExecRtBvhHeader *out) {
  if (!out) return 0;
  memset(out, 0, sizeof *out);
  out->root_ptr = 0xffffffffu;

  int leaf_range_ok = (leaf_off >= 0x40u && (leaf_off & 63u) == 0u &&
                       end_off > leaf_off && (end_off - leaf_off) <= EXEC_RT_BVH_MAX_BYTES);
  uint32_t nleaves = leaf_range_ok ? ((end_off - leaf_off) >> 6) : 0u;

  int root_explicit_empty = (root_ptr == 0xffffffffu || root_ptr == 0x3fffffffu);
  int root_ok = execRtIsValidNodePtr(root_ptr);
  if (root_ok) {
    out->has_valid_root = 1;
    out->root_ptr = root_ptr;
  }

  int is_blas_bit = (hdr0 & 0x80000000u) != 0u;
  if (!is_blas_bit && !root_ok) return 0;
  if (num_prims > EXEC_RT_BVH_MAX_TRIS && !root_ok) return 0;

  if (root_explicit_empty || (num_prims == 0u && !root_ok && nleaves == 0u)) {
    out->is_empty = 1;
    out->est_tris = 0u;
    return 1;
  }

  if (!root_ok && nleaves == 0u) return 0;

  uint32_t est = num_prims;
  if (est == 0u) est = nleaves * 2u;
  if (est == 0u || est > EXEC_RT_BVH_MAX_TRIS) return 0;

  out->is_empty = 0;
  out->est_tris = est;
  return 1;
}

#ifdef __cplusplus
}
#endif

#endif // XNATIVE_EXEC_RT_BVH_H
