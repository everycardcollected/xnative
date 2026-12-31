// native2.metal: Rank 1 binding-time native resource specialization helpers (buffer 1 = NativeRoot).
// ABI matches src/gpuc/v2/access2.h bit-for-bit (verified by static_assert).
struct NativeSlot {
  ulong address_or_read_id;
  ulong write_or_compare_id;
  uint  byte_length;
  uint  stride_format;
  uint  flags;
  uint  generation;
};
struct NativeRoot {
  ulong slot_gpu;
  ulong cb_gpu;
  ulong texture_id_gpu;
  ulong sampler_id_gpu;
  uint  slot_count;
  uint  variant_id;
  uint  epoch_lo;
  uint  epoch_hi;
};
static_assert(sizeof(NativeSlot) == 32u, "NativeSlot ABI size mismatch");
static_assert(sizeof(NativeRoot) == 48u, "NativeRoot ABI size mismatch");

#ifdef V2_READ_IN_CHECK   // XNATIVE_LEAN 1024, for measuring: the read stands in the branch that has its address, so Apple's compiler still sees one address
__attribute__((always_inline)) static inline uint v2_nb_cb1_c(const device NativeSlot &sl, uint o) {
  uint oi = o >> 2;
  if (oi < sl.byte_length) return ((constant uint *)sl.address_or_read_id)[oi];
  return 0u;
}
__attribute__((always_inline)) static inline uint2 v2_nb_cb2_c(const device NativeSlot &sl, uint o) {
  uint oi = o >> 2;
  uint rem = (oi < sl.byte_length) ? (sl.byte_length - oi) : 0u;
  if (rem >= 1u) {
    constant uint *q = (constant uint *)sl.address_or_read_id + oi;
    return select(uint2(0u), uint2(q[0], q[1]), bool2(true, rem >= 2u));
  }
  return uint2(0u);
}
__attribute__((always_inline)) static inline uint4 v2_nb_cb4_c(const device NativeSlot &sl, uint o) {
  uint oi = o >> 2;
  uint rem = (oi < sl.byte_length) ? (sl.byte_length - oi) : 0u;
  if (rem >= 1u) {
    constant uint *q = (constant uint *)sl.address_or_read_id + oi;
    return select(uint4(0u), uint4(q[0], q[1], q[2], q[3]), bool4(true, rem >= 2u, rem >= 3u, rem >= 4u));
  }
  return uint4(0u);
}
#else
__attribute__((always_inline)) static inline uint v2_nb_cb1_c(const device NativeSlot &sl, uint o) {
  uint oi = o >> 2;
  return *(oi < sl.byte_length ? ((constant uint *)sl.address_or_read_id + oi) : v2_zero4_);
}
__attribute__((always_inline)) static inline uint2 v2_nb_cb2_c(const device NativeSlot &sl, uint o) {
  uint oi = o >> 2;
  uint rem = (oi < sl.byte_length) ? (sl.byte_length - oi) : 0u;
  constant uint *q = (rem >= 1u) ? ((constant uint *)sl.address_or_read_id + oi) : v2_zero4_;
  return select(uint2(0u), uint2(q[0], q[1]), bool2(rem >= 1u, rem >= 2u));
}
__attribute__((always_inline)) static inline uint4 v2_nb_cb4_c(const device NativeSlot &sl, uint o) {
  uint oi = o >> 2;
  uint rem = (oi < sl.byte_length) ? (sl.byte_length - oi) : 0u;
  constant uint *q = (rem >= 1u) ? ((constant uint *)sl.address_or_read_id + oi) : v2_zero4_;
  return select(uint4(0u), uint4(q[0], q[1], q[2], q[3]), bool4(rem >= 1u, rem >= 2u, rem >= 3u, rem >= 4u));
}
#endif
__attribute__((always_inline)) static inline uint v2_nb_cb1_d(const device NativeSlot &sl, uint o) {
  uint oi = o >> 2;
  return (oi < sl.byte_length) ? ((const device uint *)sl.address_or_read_id)[oi] : 0u;
}
__attribute__((always_inline)) static inline uint2 v2_nb_cb2_d(const device NativeSlot &sl, uint o) {
  uint oi = o >> 2;
  uint rem = (oi < sl.byte_length) ? (sl.byte_length - oi) : 0u;
  if (__builtin_expect(rem >= 2u, 1)) {
    const device uint *q = (const device uint *)sl.address_or_read_id + oi;
    return uint2(q[0], q[1]);
  }
  return (rem >= 1u) ? uint2(((const device uint *)sl.address_or_read_id)[oi], 0u) : uint2(0u);
}
__attribute__((always_inline)) static inline uint4 v2_nb_cb4_d(const device NativeSlot &sl, uint o) {
  uint oi = o >> 2;
  uint rem = (oi < sl.byte_length) ? (sl.byte_length - oi) : 0u;
  if (__builtin_expect(rem >= 4u, 1)) {
    const device uint *q = (const device uint *)sl.address_or_read_id + oi;
    return uint4(q[0], q[1], q[2], q[3]);
  }
  if (__builtin_expect(rem >= 1u, 0)) {
    const device uint *q = (const device uint *)sl.address_or_read_id + oi;
    return uint4(q[0], rem >= 2u ? q[1] : 0u, rem >= 3u ? q[2] : 0u, 0u);
  }
  return uint4(0u);
}

#if defined(V2_HAS_NBD_LOAD) || defined(V2_HAS_NBD_STORE)
__attribute__((always_inline)) static inline uint4 v2_nb_raw_bd(ulong p) {
  const device uint *q = (const device uint *)p;
  return uint4(q[0], q[1], q[2], q[3]);
}
#endif

#ifdef V2_HAS_NBD_LOAD
__attribute__((always_inline)) static inline uint v2_nb_bd_load1(const device NativeSlot &sl, uint i, uint o, uint s, uint l, constant gpuEnv &env) {
  if (__builtin_expect(i < sl.generation && ulong(o) + 4ul <= ulong(sl.byte_length) && s == 0u, 1)) {
    ulong rel = ulong(i) * ulong(sl.stride_format) + ulong(o);
    return ((const device uint *)(sl.address_or_read_id & ~3ul))[(uint(rel) + (uint(sl.address_or_read_id) & 3u)) >> 2];
  }
  return v2_bload1_slow(v2_nb_raw_bd(sl.write_or_compare_id), i, o, s, l, env);
}
__attribute__((always_inline)) static inline uint2 v2_nb_bd_load2(const device NativeSlot &sl, uint i, uint o, uint s, uint l, constant gpuEnv &env) {
  if (__builtin_expect(i < sl.generation && ulong(o) + 8ul <= ulong(sl.byte_length) && s == 0u, 1)) {
    ulong rel = ulong(i) * ulong(sl.stride_format) + ulong(o);
    const device uint *p = ((const device uint *)(sl.address_or_read_id & ~3ul)) + ((uint(rel) + (uint(sl.address_or_read_id) & 3u)) >> 2);
    return uint2(p[0], p[1]);
  }
  return v2_bload2_slow(v2_nb_raw_bd(sl.write_or_compare_id), i, o, s, l, env);
}
__attribute__((always_inline)) static inline uint3 v2_nb_bd_load3(const device NativeSlot &sl, uint i, uint o, uint s, uint l, constant gpuEnv &env) {
  if (__builtin_expect(i < sl.generation && ulong(o) + 12ul <= ulong(sl.byte_length) && s == 0u, 1)) {
    ulong rel = ulong(i) * ulong(sl.stride_format) + ulong(o);
    const device uint *p = ((const device uint *)(sl.address_or_read_id & ~3ul)) + ((uint(rel) + (uint(sl.address_or_read_id) & 3u)) >> 2);
    return uint3(p[0], p[1], p[2]);
  }
  return v2_bload3_slow(v2_nb_raw_bd(sl.write_or_compare_id), i, o, s, l, env);
}
__attribute__((always_inline)) static inline uint4 v2_nb_bd_load4(const device NativeSlot &sl, uint i, uint o, uint s, uint l, constant gpuEnv &env) {
  if (__builtin_expect(i < sl.generation && ulong(o) + 16ul <= ulong(sl.byte_length) && s == 0u, 1)) {
    ulong rel = ulong(i) * ulong(sl.stride_format) + ulong(o);
    const device uint *p = ((const device uint *)(sl.address_or_read_id & ~3ul)) + ((uint(rel) + (uint(sl.address_or_read_id) & 3u)) >> 2);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return v2_bload4_slow(v2_nb_raw_bd(sl.write_or_compare_id), i, o, s, l, env);
}
__attribute__((always_inline)) static inline uint v2_nb_bd_load1_0(const device NativeSlot &sl, uint o, uint s, uint l, constant gpuEnv &env) {
  if (__builtin_expect((sl.generation == 0u || s == 0u) && ulong(s) + ulong(o) + 4ul <= ulong(sl.byte_length), 1)) {
    return ((const device uint *)(sl.address_or_read_id & ~3ul))[(s + o + (uint(sl.address_or_read_id) & 3u)) >> 2];
  }
  return v2_bload1_slow(v2_nb_raw_bd(sl.write_or_compare_id), 0u, o, s, l, env);
}
__attribute__((always_inline)) static inline uint2 v2_nb_bd_load2_0(const device NativeSlot &sl, uint o, uint s, uint l, constant gpuEnv &env) {
  if (__builtin_expect((sl.generation == 0u || s == 0u) && ulong(s) + ulong(o) + 8ul <= ulong(sl.byte_length), 1)) {
    const device uint *p = ((const device uint *)(sl.address_or_read_id & ~3ul)) + ((s + o + (uint(sl.address_or_read_id) & 3u)) >> 2);
    return uint2(p[0], p[1]);
  }
  return v2_bload2_slow(v2_nb_raw_bd(sl.write_or_compare_id), 0u, o, s, l, env);
}
__attribute__((always_inline)) static inline uint3 v2_nb_bd_load3_0(const device NativeSlot &sl, uint o, uint s, uint l, constant gpuEnv &env) {
  if (__builtin_expect((sl.generation == 0u || s == 0u) && ulong(s) + ulong(o) + 12ul <= ulong(sl.byte_length), 1)) {
    const device uint *p = ((const device uint *)(sl.address_or_read_id & ~3ul)) + ((s + o + (uint(sl.address_or_read_id) & 3u)) >> 2);
    return uint3(p[0], p[1], p[2]);
  }
  return v2_bload3_slow(v2_nb_raw_bd(sl.write_or_compare_id), 0u, o, s, l, env);
}
__attribute__((always_inline)) static inline uint4 v2_nb_bd_load4_0(const device NativeSlot &sl, uint o, uint s, uint l, constant gpuEnv &env) {
  if (__builtin_expect((sl.generation == 0u || s == 0u) && ulong(s) + ulong(o) + 16ul <= ulong(sl.byte_length), 1)) {
    const device uint *p = ((const device uint *)(sl.address_or_read_id & ~3ul)) + ((s + o + (uint(sl.address_or_read_id) & 3u)) >> 2);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return v2_bload4_slow(v2_nb_raw_bd(sl.write_or_compare_id), 0u, o, s, l, env);
}
#endif

#ifdef V2_HAS_NBD_STORE
__attribute__((always_inline)) static inline void v2_nb_bd_store1(const device NativeSlot &sl, uint i, uint o, uint s, uint l, uint v, constant gpuEnv &env) {
  if (__builtin_expect(i < sl.generation && ulong(o) + 4ul <= ulong(sl.byte_length) && s == 0u, 1)) {
    ulong rel = ulong(i) * ulong(sl.stride_format) + ulong(o);
    ((device uint *)(sl.address_or_read_id & ~3ul))[(uint(rel) + (uint(sl.address_or_read_id) & 3u)) >> 2] = v;
    return;
  }
  if (__builtin_expect(sl.generation != 0u && i >= sl.generation, 1)) return;
  v2_bstore1_slow(v2_nb_raw_bd(sl.write_or_compare_id), i, o, s, l, v, env);
}
__attribute__((always_inline)) static inline void v2_nb_bd_store2(const device NativeSlot &sl, uint i, uint o, uint s, uint l, uint2 v, constant gpuEnv &env) {
  if (__builtin_expect(i < sl.generation && ulong(o) + 8ul <= ulong(sl.byte_length) && s == 0u, 1)) {
    ulong rel = ulong(i) * ulong(sl.stride_format) + ulong(o);
    device uint *p = ((device uint *)(sl.address_or_read_id & ~3ul)) + ((uint(rel) + (uint(sl.address_or_read_id) & 3u)) >> 2);
    p[0] = v.x; p[1] = v.y;
    return;
  }
  if (__builtin_expect(sl.generation != 0u && i >= sl.generation, 1)) return;
  v2_bstore2_slow(v2_nb_raw_bd(sl.write_or_compare_id), i, o, s, l, v, env);
}
__attribute__((always_inline)) static inline void v2_nb_bd_store3(const device NativeSlot &sl, uint i, uint o, uint s, uint l, uint3 v, constant gpuEnv &env) {
  if (__builtin_expect(i < sl.generation && ulong(o) + 12ul <= ulong(sl.byte_length) && s == 0u, 1)) {
    ulong rel = ulong(i) * ulong(sl.stride_format) + ulong(o);
    device uint *p = ((device uint *)(sl.address_or_read_id & ~3ul)) + ((uint(rel) + (uint(sl.address_or_read_id) & 3u)) >> 2);
    p[0] = v.x; p[1] = v.y; p[2] = v.z;
    return;
  }
  if (__builtin_expect(sl.generation != 0u && i >= sl.generation, 1)) return;
  v2_bstore3_slow(v2_nb_raw_bd(sl.write_or_compare_id), i, o, s, l, v, env);
}
__attribute__((always_inline)) static inline void v2_nb_bd_store4(const device NativeSlot &sl, uint i, uint o, uint s, uint l, uint4 v, constant gpuEnv &env) {
  if (__builtin_expect(i < sl.generation && ulong(o) + 16ul <= ulong(sl.byte_length) && s == 0u, 1)) {
    ulong rel = ulong(i) * ulong(sl.stride_format) + ulong(o);
    device uint *p = ((device uint *)(sl.address_or_read_id & ~3ul)) + ((uint(rel) + (uint(sl.address_or_read_id) & 3u)) >> 2);
    p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w;
    return;
  }
  if (__builtin_expect(sl.generation != 0u && i >= sl.generation, 1)) return;
  v2_bstore4_slow(v2_nb_raw_bd(sl.write_or_compare_id), i, o, s, l, v, env);
}
__attribute__((always_inline)) static inline void v2_nb_bd_store1_0(const device NativeSlot &sl, uint o, uint s, uint l, uint v, constant gpuEnv &env) {
  if (__builtin_expect((sl.generation == 0u || s == 0u) && ulong(s) + ulong(o) + 4ul <= ulong(sl.byte_length), 1)) {
    ((device uint *)(sl.address_or_read_id & ~3ul))[(s + o + (uint(sl.address_or_read_id) & 3u)) >> 2] = v;
    return;
  }
  v2_bstore1_slow(v2_nb_raw_bd(sl.write_or_compare_id), 0u, o, s, l, v, env);
}
__attribute__((always_inline)) static inline void v2_nb_bd_store2_0(const device NativeSlot &sl, uint o, uint s, uint l, uint2 v, constant gpuEnv &env) {
  if (__builtin_expect((sl.generation == 0u || s == 0u) && ulong(s) + ulong(o) + 8ul <= ulong(sl.byte_length), 1)) {
    device uint *p = ((device uint *)(sl.address_or_read_id & ~3ul)) + ((s + o + (uint(sl.address_or_read_id) & 3u)) >> 2);
    p[0] = v.x; p[1] = v.y;
    return;
  }
  v2_bstore2_slow(v2_nb_raw_bd(sl.write_or_compare_id), 0u, o, s, l, v, env);
}
__attribute__((always_inline)) static inline void v2_nb_bd_store3_0(const device NativeSlot &sl, uint o, uint s, uint l, uint3 v, constant gpuEnv &env) {
  if (__builtin_expect((sl.generation == 0u || s == 0u) && ulong(s) + ulong(o) + 12ul <= ulong(sl.byte_length), 1)) {
    device uint *p = ((device uint *)(sl.address_or_read_id & ~3ul)) + ((s + o + (uint(sl.address_or_read_id) & 3u)) >> 2);
    p[0] = v.x; p[1] = v.y; p[2] = v.z;
    return;
  }
  v2_bstore3_slow(v2_nb_raw_bd(sl.write_or_compare_id), 0u, o, s, l, v, env);
}
__attribute__((always_inline)) static inline void v2_nb_bd_store4_0(const device NativeSlot &sl, uint o, uint s, uint l, uint4 v, constant gpuEnv &env) {
  if (__builtin_expect((sl.generation == 0u || s == 0u) && ulong(s) + ulong(o) + 16ul <= ulong(sl.byte_length), 1)) {
    device uint *p = ((device uint *)(sl.address_or_read_id & ~3ul)) + ((s + o + (uint(sl.address_or_read_id) & 3u)) >> 2);
    p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w;
    return;
  }
  v2_bstore4_slow(v2_nb_raw_bd(sl.write_or_compare_id), 0u, o, s, l, v, env);
}
#endif
