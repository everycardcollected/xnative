// Compile with MTLMathModeSafe. Invalid active instances poison the whole
// result. The masked fallback keeps speculative Metal builds well-formed.
//
// Keep EXEC_RT_INST_SHARED in the common subset of C and Metal so the CPU test runs the same classifier as the GPU.
//
// rt_inst_options: an object may ask for solid (4) and for not solid (8) at once. Metal has no rule for that; the console's shaders take a
// triangle for solid only when (its own bit | the two flags) is exactly 1, so not solid wins. Metal gets that flag alone, and the object stays.
#include <string.h>

#define EXEC_RT_INST_SHARED(SPACE, BITS) \
enum { \
  RT_INST_ACTIVE = 0u, RT_INST_MISSING = 1u, RT_INST_UNINDEXED = 2u, \
  RT_INST_BAD_XFORM = 3u, RT_INST_BAD_FLAGS = 4u, RT_INST_CLASSES = 5u \
}; \
enum { \
  RT_ST_TOTAL = 1u, RT_ST_RESOLVED = 2u, RT_ST_MISSING = 3u, RT_ST_UNINDEXED = 4u, \
  RT_ST_BAD_XFORM = 5u, RT_ST_BAD_FLAGS = 6u, \
  RT_ST_GUEST_OFF = 8u, RT_ST_NULL_BLAS = 9u, RT_ST_SHADOW_ON = 10u, RT_ST_SHADOW_OFF = 11u, \
  RT_ST_NSAMPLES = 12u, RT_ST_SAMPLES = 16u, RT_ST_SAMPLE_WORDS = 20u, RT_ST_MAX_SAMPLES = 16u, \
  RT_ST_XF_GARBAGE = 7u, RT_ST_XF_LINE = 13u, RT_ST_XF_FLAT = 14u, RT_ST_XF_TINY = 15u, \
  RT_ST_WORDS = 336u, RT_DIAG_SHADOW_MASK = 0xa0u, RT_DIAG_FLAG = 2u \
}; \
static inline unsigned int rt_inst_matrix_ok(SPACE float *m) { \
  for (unsigned int i = 0u; i < 12u; ++i) \
    if ((BITS(m[i]) & 0x7fffffffu) > BITS(1e10f)) return 0u; \
  float det = m[0] * (m[5] * m[10] - m[6] * m[9]) + m[1] * (m[6] * m[8] - m[4] * m[10]) + \
              m[2] * (m[4] * m[9] - m[5] * m[8]); \
  unsigned int mag = BITS(det) & 0x7fffffffu; \
  return mag != 0u && mag < 0x7f800000u ? 1u : 0u; \
} \
static inline unsigned int rt_inst_xform_word(SPACE float *m) { \
  float n[9]; \
  float s = 0.0f; \
  for (unsigned int i = 0u; i < 12u; ++i) { \
    unsigned int mag = BITS(m[i]) & 0x7fffffffu; \
    if (mag > BITS(1e10f)) return RT_ST_XF_GARBAGE; \
  } \
  for (unsigned int i = 0u; i < 9u; ++i) { \
    float v = m[i + i / 3u]; \
    n[i] = v; \
    if (v < 0.0f) v = -v; \
    if (v > s) s = v; \
  } \
  if (!(s > 0.0f)) return RT_ST_XF_LINE; \
  for (unsigned int i = 0u; i < 9u; ++i) n[i] = n[i] / s; \
  float det = n[0] * (n[4] * n[8] - n[5] * n[7]) + n[1] * (n[5] * n[6] - n[3] * n[8]) + \
              n[2] * (n[3] * n[7] - n[4] * n[6]); \
  if (det > 1e-6f || det < -1e-6f) return RT_ST_XF_TINY; \
  for (unsigned int a = 0u; a < 3u; ++a) \
    for (unsigned int b = 0u; b < 3u; ++b) { \
      unsigned int c = (a + 1u) % 3u, d = (b + 1u) % 3u; \
      float q = n[a * 3u + b] * n[c * 3u + d] - n[a * 3u + d] * n[c * 3u + b]; \
      if (q > 1e-6f || q < -1e-6f) return RT_ST_XF_FLAT; \
    } \
  return RT_ST_XF_LINE; \
} \
static inline unsigned int rt_inst_class(unsigned int found, unsigned int blas_flags, unsigned int indexed, \
                                         unsigned int count, unsigned int has_id, unsigned int inst_flags, \
                                         SPACE float *m) { \
  if (found == 0u) return RT_INST_MISSING; \
  if ((blas_flags & 1u) == 0u || (blas_flags & 4u) != 0u || indexed < count || has_id == 0u) \
    return RT_INST_UNINDEXED; \
  if ((inst_flags & 12u) == 12u) return RT_INST_BAD_FLAGS; \
  return rt_inst_matrix_ok(m) != 0u ? RT_INST_ACTIVE : RT_INST_BAD_XFORM; \
} \
static inline unsigned int rt_inst_options(unsigned int word) { \
  unsigned int f = (word >> 24) & 15u; \
  return (f & 12u) == 12u ? f & ~4u : f; \
} \
static inline unsigned int rt_inst_stat_word(unsigned int cls) { return RT_ST_RESOLVED + cls; }

#define EXEC_RT_INST_STR_(...) #__VA_ARGS__
#define EXEC_RT_INST_STR(...) EXEC_RT_INST_STR_(__VA_ARGS__)

static const char exec_rt_instances[] = R"(
#include <metal_stdlib>
using namespace metal;
)" EXEC_RT_INST_STR(EXEC_RT_INST_SHARED(const device, as_type<unsigned int>)) R"(
struct RtInstanceJob {
  ulong instances, bindings, output, contributions, errors, fallback_id;
  uint count, binding_count;
};
struct RtBinding { ulong guest_va, resource_id; };
struct RtGuestInstance {
  float row[12];
  uint id_mask, contribution_flags;
  ulong va;
};
struct RtIndirectInstance {
  float row[12];
  uint options, mask, offset, user_id;
  ulong resource_id;
};
static_assert(sizeof(RtInstanceJob) == 56 && sizeof(RtBinding) == 16, "rt_direct_instances ABI");
static_assert(sizeof(RtGuestInstance) == 64 && sizeof(RtIndirectInstance) == 72, "instance stride");

inline ulong rt_resolve_instance(const device RtBinding *table, uint count, ulong key) {
  uint lo = 0, hi = count;
  while (lo < hi) {
    uint mid = lo + ((hi - lo) >> 1);
    ulong addr = table[mid].guest_va;
    if (addr < key) lo = mid + 1;
    else hi = mid;
  }
  return lo < count && table[lo].guest_va == key ? table[lo].resource_id : 0ul;
}

// Finite, |element| <= 1e10 and a nonzero 3x3 determinant. Mirrored
// (negative determinant), scaled and sheared transforms are valid.
inline bool rt_valid_matrix(const device float *m) { return rt_inst_matrix_ok(m) != 0u; }

kernel void rt_direct_instances(const device RtInstanceJob &job [[buffer(0)]],
                                uint i [[thread_position_in_grid]]) {
  if (i >= job.count) return;
  const device RtGuestInstance &s = ((const device RtGuestInstance *)job.instances)[i];
  device RtIndirectInstance &d = ((device RtIndirectInstance *)job.output)[i];
  uint mask = s.id_mask >> 24;
  // The console-only high bits are not Metal instance options. Reject
  // any other unknown or contradictory option on an active instance.
  uint flags = (s.contribution_flags >> 24) & 0x3fu;
  ulong id = 0;
  bool collapsed = false;
  if (mask) {
    id = rt_resolve_instance((const device RtBinding *)job.bindings, job.binding_count, s.va);
    uint error = id ? 0u : 1u;
    if (flags > 15 || (flags & 12) == 12) error |= 2u;
    if (!rt_valid_matrix(s.row)) {
      // An all-zero transform collapses every triangle to one point.
      // The guest also produces a zero object ray direction, so the
      // triangle determinant is zero. Keep the index, ID, flags and
      // mask, and use the empty BLAS with an invertible matrix.
      collapsed = true;
      for (uint j = 0; j < 12; ++j)
        if (as_type<uint>(s.row[j]) != 0) collapsed = false;
      if (!collapsed) error |= 4u;
    }
    if (error) {
      atomic_fetch_or_explicit((device atomic_uint *)job.errors, error, memory_order_relaxed);
      mask = 0;
    }
  }
  for (uint j = 0; j < 12; ++j)
    d.row[j] = mask && !collapsed ? s.row[j] : float(j == 0 || j == 5 || j == 10);
  d.options = mask ? flags : 0;
  d.mask = mask;
  d.offset = 0;
  d.user_id = s.id_mask & 0xffffffu;
  d.resource_id = mask && !collapsed ? id : job.fallback_id;
  ((device uint *)job.contributions)[i] = s.contribution_flags & 0xffffffu;
}

// The live registry is GPU-ordered and carries indexing state. The test
// snapshot above has only VA/ID pairs, so it cannot represent this lookup.
// ptr_array bit 0: D3D12 array-of-pointers layout. Bit 1 (RT_DIAG_FLAG,
// only-mode XNATIVE_HW_RT_DIAG / _TRACE): extra shadow-mask counters and
// dropped-instance samples. stats words: see RT_ST_* (the RtMissBuf ring
// slot; only mode never uses its miss items).
struct RtRegistryJob {
  ulong window, instances, hash, aux, output, meta, guest, flags, fallback, stats;
  uint count, ptr_array, mask, sequence, cap_count, pad;
  ulong places, empty, lost;   // RT_PLACES: object -> place; what stands in the places without one; how many objects had none and needed one
  uint empty_count, pad2;
  ulong none;   // the mesh without a triangle; `fallback` is one with a triangle when there are places
};
struct RtRegistryBlas {
  ulong va, id, map, bases;
  uint split, count, flags, indexed;
};
struct RtRegistryMeta {
  uint node, id_mask, contribution_flags, blas;
  ulong map, bases;
  uint split, count;
  ulong pad;
};
static_assert(sizeof(RtRegistryJob) == 144 && sizeof(RtRegistryBlas) == 48 &&
              sizeof(RtRegistryMeta) == 48, "GpuRtTable instance conversion");
inline ulong rt_registry_addr(ulong va, constant ulong *win) {
  va &= 0xfffffffffful;
  return va + win[uint(va >> 30)];
}
inline bool rt_registry_find(ulong hash, uint mask, ulong key, thread uint &slot) {
  ulong h = key >> 8;
  h ^= h >> 33; h *= 0xff51afd7ed558ccdul;
  h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ul;
  h ^= h >> 33;
  slot = 0;
  for (uint p = 0; p < 128; ++p) {
    slot = (uint(h) + p) & mask;
    ulong bva = ((const device RtRegistryBlas *)hash)[slot].va;
    if (!bva) break;
    if (bva == key) return true;
  }
  return false;
}
kernel void rt_registry_instances(constant RtRegistryJob &a [[buffer(0)]],
                                  uint i [[thread_position_in_grid]]) {
  uint cap = a.cap_count ? a.cap_count : a.count;
  uint at = i;
  if (a.places != 0ul) {
    // The threads behind the list's objects write the free places: a real mesh and matrix that no ray may meet. An empty mesh there would
    // give the tree a box without size, and whatever comes to that place later would have to grow it.
    if (i >= a.count) {
      if (i - a.count >= a.empty_count) return;
      const device RtGuestInstance &e = ((const device RtGuestInstance *)a.empty)[i - a.count];
      device RtIndirectInstance &f = ((device RtIndirectInstance *)a.output)[e.id_mask];
      uint slot = 0;
      bool found = rt_registry_find(a.hash, a.mask, e.va & 0xffffffff00ul, slot);
      const device RtRegistryBlas &b = ((const device RtRegistryBlas *)a.hash)[slot];
      bool real = found && b.id != 0ul && b.id != a.none && (b.flags & 5u) == 1u;
      for (uint j = 0; j < 12; ++j) f.row[j] = e.row[j];
      f.options = f.offset = f.mask = f.user_id = 0;
      f.resource_id = real ? b.id : a.fallback;
      return;
    }
    at = min(((const device uint *)a.places)[i], cap);   // [cap] is no place: room for the objects without one
  } else if (i >= cap) return;
  device RtIndirectInstance &d = ((device RtIndirectInstance *)a.output)[at];
  for (uint j = 0; j < 12; ++j) d.row[j] = float(j == 0 || j == 5 || j == 10);
  d.resource_id = a.fallback;
  d.options = d.offset = d.mask = d.user_id = 0;
  if (i >= a.count) return;
  constant ulong *win = (constant ulong *)a.window;
  bool ptrs = (a.ptr_array & 1u) != 0u;
  device atomic_uint *stats = (device atomic_uint *)a.stats;
  device atomic_uint *diag = (a.ptr_array & RT_DIAG_FLAG) != 0u ? stats : nullptr;
  ulong va = a.instances + ulong(i) * (ptrs ? 8 : 64);
  if (ptrs) va = *(const device ulong *)rt_registry_addr(va, win);
  device RtRegistryMeta &m = ((device RtRegistryMeta *)a.meta)[i];
  m = RtRegistryMeta{};
  if (va < 0x10000ul) {
    if (diag) atomic_fetch_add_explicit(diag + RT_ST_NULL_BLAS, 1u, memory_order_relaxed);
    return;
  }
  const device RtGuestInstance &src = *(const device RtGuestInstance *)rt_registry_addr(va, win);
  uint mask = src.id_mask >> 24, flags = rt_inst_options(src.contribution_flags);
  ulong key = src.va & 0xffffffff00ul;
  // Guest-disabled (mask 0) and D3D12-inactive (null BLAS) instances.
  if (!mask || key < 0x10000ul) {
    if (diag) atomic_fetch_add_explicit(diag + (mask ? RT_ST_NULL_BLAS : RT_ST_GUEST_OFF), 1u, memory_order_relaxed);
    return;
  }
  if (stats) atomic_fetch_add_explicit(stats + RT_ST_TOTAL, 1u, memory_order_relaxed);
  uint slot = 0, found = rt_registry_find(a.hash, a.mask, key, slot) ? 1u : 0u;
  const device RtRegistryBlas &b = ((const device RtRegistryBlas *)a.hash)[slot];
  uint bflags = found ? b.flags : 0u, indexed = found ? b.indexed : 0u, count = found ? b.count : 0u;
  uint cls = rt_inst_class(found, bflags, indexed, count, found && b.id ? 1u : 0u, flags, src.row);
  if (a.pad != 0u) {
    device float *rows = (device float *)(a.meta + ulong(a.count) * sizeof(RtRegistryMeta)) + ulong(i) * 12ul;
    for (uint j = 0; j < 12; ++j) rows[j] = src.row[j];
  }
  // An object that has a place but no triangle yet: its mesh comes later or is empty. The place keeps the stand-in's triangle, masked, where the
  // object is. The builder leaves an object without triangles out of its tree, and an update would not bring the place back.
  bool bare = a.places != 0ul && at < cap && (cls != RT_INST_ACTIVE || b.id == a.none);
  if (bare && rt_inst_matrix_ok(src.row) != 0u)
    for (uint j = 0; j < 12; ++j) d.row[j] = src.row[j];
  if (cls == RT_INST_ACTIVE || cls == RT_INST_BAD_XFORM) {
    atomic_fetch_max_explicit((device atomic_uint *)a.aux + slot * 4 + 3, a.sequence, memory_order_relaxed);
    // A transform that fails rt_inst_matrix_ok keeps the masked identity
    // instance. It is counted separately and never as resolved.
    if (cls == RT_INST_ACTIVE && !bare) {
      for (uint j = 0; j < 12; ++j) d.row[j] = src.row[j];
      d.options = flags;
      d.mask = mask;
      d.resource_id = b.id;
      d.user_id = i;   // the object's number in the game's list: every ray shader looks up its row with it
      if (a.places != 0ul && at >= cap) atomic_fetch_add_explicit((device atomic_uint *)a.lost, 1u, memory_order_relaxed);
    }
    m = RtRegistryMeta{0xffffffffu, src.id_mask, src.contribution_flags, uint(key >> 8),
                       b.map, b.bases, b.split, b.count, 1ul | ((b.flags & 8u) >> 2)};
  } else {
    // Mask the unresolved instance and distinguish partial coverage from invalidation.
    atomic_fetch_and_explicit((device atomic_uint *)a.flags, ~1u, memory_order_relaxed);
    atomic_fetch_or_explicit((device atomic_uint *)a.flags, 4u, memory_order_relaxed);
  }
  if (stats) atomic_fetch_add_explicit(stats + rt_inst_stat_word(cls), 1u, memory_order_relaxed);
  if (!diag) return;
  if (mask & RT_DIAG_SHADOW_MASK)
    atomic_fetch_add_explicit(diag + (cls == RT_INST_ACTIVE ? RT_ST_SHADOW_ON : RT_ST_SHADOW_OFF), 1u,
                              memory_order_relaxed);
  if (cls == RT_INST_ACTIVE) return;
  // Why the transform was refused: garbage, no more than a line, a flat sheet, or a volume too small for the test.
  if (cls == RT_INST_BAD_XFORM) atomic_fetch_add_explicit(diag + rt_inst_xform_word(src.row), 1u, memory_order_relaxed);
  uint n = atomic_fetch_add_explicit(diag + RT_ST_NSAMPLES, 1u, memory_order_relaxed);
  if (n >= RT_ST_MAX_SAMPLES) return;
  device uint *e = (device uint *)a.stats + RT_ST_SAMPLES + n * RT_ST_SAMPLE_WORDS;
  e[0] = i;
  e[1] = uint(key >> 8);
  e[2] = cls | (mask << 8) | (flags << 16);
  e[3] = found ? bflags : 0xffffffffu;
  e[4] = indexed;
  e[5] = count;
  e[6] = src.id_mask;
  e[7] = src.contribution_flags;
  for (uint j = 0; j < 12; ++j) e[8 + j] = as_type<uint>(src.row[j]);
}
)";

// C instantiation of the shared classifier (exec_rt.m statistics, CPU tests).
static inline unsigned int execRtInstBits(float f) {
  unsigned int u;
  memcpy(&u, &f, sizeof u);
  return u;
}
EXEC_RT_INST_SHARED(const, execRtInstBits)
