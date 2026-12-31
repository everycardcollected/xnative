// Memory by title address: masked to 40 bits, then the window's entry is added. Every access goes through g_host.
// For 32-bit descriptor-table/heap addresses (high 32 bits == 0), select addr_hi[1] when inside the
// bound sampler heap window [pad1, pad1 + 64 KiB), otherwise apply env.addr_hi[0] when set.
#define WINDOW env
inline ulong g_host_hi(ulong t, constant gpuEnv &w) {
  t &= 0xfffffffffful;
  return t + ((constant ulong *)w.window)[uint(t >> 30)];
}
#ifdef XN_LEAF_INLINE
inline ulong g_host_lo32(ulong t, constant gpuEnv &w) {
#else
__attribute__((noinline, pure)) static ulong g_host_lo32(ulong t, constant gpuEnv &w) {
#endif
  uint lo = uint(t);
  bool is_samp = (w.addr_hi[1] != 0u) & (w.pad1 != 0u) & (lo >= w.pad1) & ((lo - w.pad1) < 0x10000u);
  uint hi = is_samp ? w.addr_hi[1] : w.addr_hi[0];
  t |= (t >= 0x1000ul) ? (ulong(hi) << 32) : 0ul;
  return t + ((constant ulong *)w.window)[uint(t >> 30)];
}
inline ulong g_host(ulong t, constant gpuEnv &w) {
  t &= 0xfffffffffful;
  uint band = uint(t >> 30);
  if (__builtin_expect(band < 4u, 0)) return g_host_lo32(t, w);
  return t + ((constant ulong *)w.window)[band];
}
__attribute__((noinline, pure)) static ulong g_host_slow(ulong t, constant gpuEnv &w) {
  return g_host(t, w);
}
inline bool g_in_aperture(ulong t) {
  return (uint((t & 0xfffffffffful) >> 30) - 512u) < 508u;
}
inline ulong g_host_put(ulong t, constant gpuEnv &w) {
  t &= 0xfffffffffful;
  uint band = uint(t >> 30);
  if (__builtin_expect((band - 512u) >= 508u, 0)) return 0ul;
  return t + ((constant ulong *)w.window)[band];
}
#ifdef CODE // the program reads its own words (s_getpc): one more place an address can mean
inline uint g_word(ulong t, constant gpuEnv &w) { t &= ~3ul; return (t >> 40 & 0xfful) == 0xc5ul ? (uint(t) >> 2 < CODE ? code_[uint(t) >> 2] : 0u) : *(device const uint *)g_host(t, w); }
inline uint g_word_coh(ulong t, constant gpuEnv &w) { t &= ~3ul; return (t >> 40 & 0xfful) == 0xc5ul ? (uint(t) >> 2 < CODE ? code_[uint(t) >> 2] : 0u) : *(coherent(device) device const uint *)g_host(t, w); }
#else
inline uint g_word(ulong t, constant gpuEnv &w) { return *(device const uint *)g_host(t & ~3ul, w); }
inline uint g_word_coh(ulong t, constant gpuEnv &w) { return *(coherent(device) device const uint *)g_host(t & ~3ul, w); }
#endif
struct Buf { ulong at; uint room, step; bool first; }; // step: from one dword to the next; room: the bytes of the element that are in range
#ifndef BUF_ATTR
#define BUF_ATTR __attribute__((noinline, pure)) static
#endif
inline Buf g_buf_in(uint4 d, uint index, uint offset, uint soffset, uint lane) {
  uint stride = d.y >> 16 & 0x3fffu, oob = d.w >> 28 & 3u;
  bool swizzle = d.y >> 31;
  if (d.w >> 23 & 1u) index += lane;
  bool in = index < d.z;
  uint n = d.z >= soffset ? d.z - soffset : 0u;
  Buf b;
  b.room = oob == 0u ? (in && offset < stride ? (stride - offset + 3u) & ~3u : 0u) : oob == 1u ? (in ? ~0u : 0u) : oob == 2u ? (d.z ? ~0u : 0u)
         : swizzle && stride ? (in && offset < stride ? stride - offset : 0u) : offset < n ? n - offset : 0u;
  b.first = oob == 0u && b.room != 0u;
  ulong base = as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + soffset;
  if (swizzle) {
    uint k = 3u + (d.w >> 21 & 3u), low = index & ((1u << k) - 1u);
    base += ((ulong(index >> k) * stride + (offset & ~3u)) << k) + low * 4u + (offset & 3u);
    b.step = 4u << k;
  } else { base += ulong(index) * stride + offset; b.step = 4u; }
  b.at = base;
  return b;
}
BUF_ATTR Buf g_buf(uint4 d, uint index, uint offset, uint soffset, uint lane, constant gpuEnv &w) {
  (void)w;
  return g_buf_in(d, index, offset, soffset, lane);
}
inline uint g_load(Buf b, uint k, constant gpuEnv &w) { return 4u * k + 4u <= b.room ? g_word(b.at + k * b.step, w) : 0u; }
inline uint g_load_coh(Buf b, uint k, constant gpuEnv &w) { return 4u * k + 4u <= b.room ? g_word_coh(b.at + k * b.step, w) : 0u; }
__attribute__((noinline, pure)) static uint2 g_load_x2_slow(Buf b, constant gpuEnv &w) { return uint2(g_load(b, 0u, w), g_load(b, 1u, w)); }
__attribute__((noinline, pure)) static uint3 g_load_x3_slow(Buf b, constant gpuEnv &w) { return uint3(g_load(b, 0u, w), g_load(b, 1u, w), g_load(b, 2u, w)); }
__attribute__((noinline, pure)) static uint4 g_load_x4_slow(Buf b, constant gpuEnv &w) { return uint4(g_load(b, 0u, w), g_load(b, 1u, w), g_load(b, 2u, w), g_load(b, 3u, w)); }
#if defined(XN_NOSLOW_SMEM) && !defined(CODE)
#define ZERO_DEV_RAW(w) (((constant ulong *)(w).window)[0])
#define ZERO_DEV(w) ((const device uint *)ZERO_DEV_RAW(w))
inline uint2 g_load_x2(Buf b, constant gpuEnv &w) {
  if (__builtin_expect(b.step == 4u, 1)) {
    const device uint *p = (4u <= b.room) ? (const device uint *)g_host(b.at & ~3ul, w) : ZERO_DEV(w);
    return uint2(p[0], select(0u, p[1], 8u <= b.room));
  }
  return uint2(g_load(b, 0u, w), g_load(b, 1u, w));
}
inline uint3 g_load_x3(Buf b, constant gpuEnv &w) {
  if (__builtin_expect(b.step == 4u, 1)) {
    const device uint *p = (4u <= b.room) ? (const device uint *)g_host(b.at & ~3ul, w) : ZERO_DEV(w);
    return uint3(p[0], select(0u, p[1], 8u <= b.room), select(0u, p[2], 12u <= b.room));
  }
  return uint3(g_load(b, 0u, w), g_load(b, 1u, w), g_load(b, 2u, w));
}
inline uint4 g_load_x4(Buf b, constant gpuEnv &w) {
  if (__builtin_expect(b.step == 4u, 1)) {
    const device uint *p = (4u <= b.room) ? (const device uint *)g_host(b.at & ~3ul, w) : ZERO_DEV(w);
    return uint4(p[0], select(0u, p[1], 8u <= b.room),
                 select(0u, p[2], 12u <= b.room), select(0u, p[3], 16u <= b.room));
  }
  return uint4(g_load(b, 0u, w), g_load(b, 1u, w), g_load(b, 2u, w), g_load(b, 3u, w));
}
#else
inline uint2 g_load_x2(Buf b, constant gpuEnv &w) {
#ifdef CODE
  if (b.step == 4u && 8u <= b.room && (b.at >> 40 & 0xfful) != 0xc5ul) {
#else
  if (b.step == 4u && 8u <= b.room) {
#endif
    const device uint *p = (const device uint *)g_host(b.at & ~3ul, w);
    return uint2(p[0], p[1]);
  }
  return g_load_x2_slow(b, w);
}
inline uint3 g_load_x3(Buf b, constant gpuEnv &w) {
#ifdef CODE
  if (b.step == 4u && 12u <= b.room && (b.at >> 40 & 0xfful) != 0xc5ul) {
#else
  if (b.step == 4u && 12u <= b.room) {
#endif
    const device uint *p = (const device uint *)g_host(b.at & ~3ul, w);
    return uint3(p[0], p[1], p[2]);
  }
  return g_load_x3_slow(b, w);
}
inline uint4 g_load_x4(Buf b, constant gpuEnv &w) {
#ifdef CODE
  if (b.step == 4u && 16u <= b.room && (b.at >> 40 & 0xfful) != 0xc5ul) {
#else
  if (b.step == 4u && 16u <= b.room) {
#endif
    const device uint *p = (const device uint *)g_host(b.at & ~3ul, w);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_load_x4_slow(b, w);
}
#endif
inline uint2 g_load_x2_coh(Buf b, constant gpuEnv &w) {
#ifdef CODE
  if (b.step == 4u && 8u <= b.room && (b.at >> 40 & 0xfful) != 0xc5ul) {
#else
  if (b.step == 4u && 8u <= b.room) {
#endif
    coherent(device) device const uint *p = (coherent(device) device const uint *)g_host(b.at & ~3ul, w);
    return uint2(p[0], p[1]);
  }
  return uint2(g_load_coh(b, 0u, w), g_load_coh(b, 1u, w));
}
inline uint3 g_load_x3_coh(Buf b, constant gpuEnv &w) {
#ifdef CODE
  if (b.step == 4u && 12u <= b.room && (b.at >> 40 & 0xfful) != 0xc5ul) {
#else
  if (b.step == 4u && 12u <= b.room) {
#endif
    coherent(device) device const uint *p = (coherent(device) device const uint *)g_host(b.at & ~3ul, w);
    return uint3(p[0], p[1], p[2]);
  }
  return uint3(g_load_coh(b, 0u, w), g_load_coh(b, 1u, w), g_load_coh(b, 2u, w));
}
inline uint4 g_load_x4_coh(Buf b, constant gpuEnv &w) {
#ifdef CODE
  if (b.step == 4u && 16u <= b.room && (b.at >> 40 & 0xfful) != 0xc5ul) {
#else
  if (b.step == 4u && 16u <= b.room) {
#endif
    coherent(device) device const uint *p = (coherent(device) device const uint *)g_host(b.at & ~3ul, w);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return uint4(g_load_coh(b, 0u, w), g_load_coh(b, 1u, w), g_load_coh(b, 2u, w), g_load_coh(b, 3u, w));
}
inline uint g_load1(Buf b, constant gpuEnv &w) { return 1u <= b.room ? uint(*(device const uchar *)g_host(b.at, w)) : 0u; }
inline uint g_load2(Buf b, constant gpuEnv &w) { return 2u <= b.room ? uint(*(device const ushort *)g_host(b.at & ~1ul, w)) : 0u; }
inline uint g_load1_coh(Buf b, constant gpuEnv &w) { return 1u <= b.room ? uint(*(coherent(device) device const uchar *)g_host(b.at, w)) : 0u; }
inline uint g_load2_coh(Buf b, constant gpuEnv &w) { return 2u <= b.room ? uint(*(coherent(device) device const ushort *)g_host(b.at & ~1ul, w)) : 0u; }
inline void g_store(Buf b, uint k, uint v, constant gpuEnv &w) { if (4u * k + 4u <= b.room) *(device uint *)g_host((b.at + k * b.step) & ~3ul, w) = v; }
inline void g_store_x2(Buf b, uint2 v, constant gpuEnv &w) {
  if (b.step == 4u && 8u <= b.room) {
    device uint *p = (device uint *)g_host(b.at & ~3ul, w);
    p[0] = v.x; p[1] = v.y;
  } else { g_store(b, 0u, v.x, w); g_store(b, 1u, v.y, w); }
}
inline void g_store_x3(Buf b, uint3 v, constant gpuEnv &w) {
  if (b.step == 4u && 12u <= b.room) {
    device uint *p = (device uint *)g_host(b.at & ~3ul, w);
    p[0] = v.x; p[1] = v.y; p[2] = v.z;
  } else { g_store(b, 0u, v.x, w); g_store(b, 1u, v.y, w); g_store(b, 2u, v.z, w); }
}
inline void g_store_x4(Buf b, uint4 v, constant gpuEnv &w) {
  if (b.step == 4u && 16u <= b.room) {
    device uint *p = (device uint *)g_host(b.at & ~3ul, w);
    p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w;
  } else { g_store(b, 0u, v.x, w); g_store(b, 1u, v.y, w); g_store(b, 2u, v.z, w); g_store(b, 3u, v.w, w); }
}
inline void g_store1(Buf b, uint v, constant gpuEnv &w) { if (1u <= b.room) *(device uchar *)g_host(b.at, w) = uchar(v); }
inline void g_store2(Buf b, uint v, constant gpuEnv &w) { if (2u <= b.room) *(device ushort *)g_host(b.at & ~1ul, w) = ushort(v); }
#define ATOMIC(t, at) ((device atomic_##t *)g_host((at) & ~3ul, WINDOW))
inline uint g_cas(device atomic_uint *p, uint v, uint want) { uint old = want; while (!atomic_compare_exchange_weak_explicit(p, &old, v, memory_order_relaxed, memory_order_relaxed) && old == want) {} return old; }
inline uint g_afmin(device atomic_uint *p, uint v) { uint old = atomic_load_explicit(p, memory_order_relaxed); while (!atomic_compare_exchange_weak_explicit(p, &old, as_type<uint>(g_min(as_type<float>(old), as_type<float>(v))), memory_order_relaxed, memory_order_relaxed)) {} return old; }
inline uint g_afmax(device atomic_uint *p, uint v) { uint old = atomic_load_explicit(p, memory_order_relaxed); while (!atomic_compare_exchange_weak_explicit(p, &old, as_type<uint>(g_max(as_type<float>(old), as_type<float>(v))), memory_order_relaxed, memory_order_relaxed)) {} return old; }
inline uint g_dot(uint4 d, uint i, uint n) { // a constant buffer's dword: is it there?
  uint stride = d.y >> 16 & 0x3fffu;
  ulong size = stride ? ulong(stride) * d.z : ulong(d.z);
  return ulong(i) + 4u * n + 4u <= size ? 1u : 0u;
}
// Return-by-value SMEM loaders: fast-path inlined on normal shaders with constant-cache SLOAD_PTR
// (when shader has no device stores), with cold noinline slow fallback to keep AIR compact.
#ifndef SLOAD_PTR
#define SLOAD_PTR const device uint *
#endif
#ifndef SLOAD_UPTR
#define SLOAD_UPTR const device uint *
#endif
#ifndef SLOAD_ATTR
#define SLOAD_ATTR inline
#endif
// Hoisted pre-translated window base & decoded buffer descriptor helpers.
// Case A (40-bit aperture [MEM_LO, MEM_HI)): leverages mem.m's 2 GiB overlap tail (limit <= 2 GiB - 256B,
// clamped to MEM_HI - 64B); valid for both reads (wb.limit) and strict writes (wb.wlimit).
// Case B (32-bit descriptor-table/heap VA, band < 4 && m >= 0x1000): resolves env.addr_hi[1] inside
// [pad1, pad1 + 64 KiB) or env.addr_hi[0] outside, clamping wb.limit strictly inside the 1 GiB band,
// sampler-window, and 4 GiB boundaries (64B multi-dword margin), while keeping wb.wlimit = 0u so
// writes NEVER redirect to addr_hi.
struct WinBase { ulong base, host; uint limit, wlimit; };
inline WinBase g_winbase(ulong base, constant gpuEnv &w) {
  WinBase wb = {base, ((constant ulong *)w.window)[0], 0u, 0u};
  ulong m = base & 0xfffffffffful;
  uint band = uint(m >> 30);
#ifdef CODE
  if ((base >> 40 & 0xfful) == 0xc5ul) return wb;
#endif
  if ((band - 512u) < 508u) {
    wb.host = m + ((constant ulong *)w.window)[band];
    ulong rem = 0xff00000000ul - m;
    uint lim = rem >= 0x7fffff40ul ? 0x7fffff00u : (rem > 64ul ? uint(rem - 64ul) : 0u);
    wb.limit = lim;
    wb.wlimit = lim;
  } else if (band < 4u && m >= 0x1000ul) {
    bool hs = (w.addr_hi[1] != 0u && w.pad1 != 0u && w.addr_hi[1] != w.addr_hi[0]);
    if (!(hs && (w.pad1 & 3u) != 0u)) {
      ulong slo = ulong(w.pad1);
      ulong shi = (slo + 0x10000ul < 0x100000000ul) ? (slo + 0x10000ul) : 0x100000000ul;
      bool is = hs && m >= slo && m < shi;
      uint hi = is ? w.addr_hi[1] : w.addr_hi[0];
      if (hi != 0u && hi < 0x100u) {
        ulong m2 = m | (ulong(hi) << 32);
        uint b2 = uint(m2 >> 30);
        if ((b2 - 512u) < 508u) {
          wb.host = m2 + ((constant ulong *)w.window)[b2];
          ulong end32 = is ? shi : ((hs && m < slo) ? slo : 0x100000000ul);
          ulong rem = end32 - m;
          bool same_next = (b2 + 1u < 1020u) && (((constant ulong *)w.window)[b2 + 1u] == ((constant ulong *)w.window)[b2]);
          ulong rb = (same_next ? 0x80000000ul : 0x40000000ul) - (m & 0x3ffffffful);
          if (rb < rem) rem = rb;
          if (rem > 0x7fffff40ul) rem = 0x7fffff40ul;
          wb.limit = rem > 64ul ? uint(rem - 64ul) : 0u;
        }
      }
    }
  }
  return wb;
}
inline WinBase g_winbase_u(ulong base, constant gpuEnv &w) { return g_winbase(G_UNIF64(base), w); }
inline ulong g_host_wb(thread const WinBase &wb, ulong off, ulong amask, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) return (wb.host + off) & amask;
#if defined(XN_NOSLOW_SMEM) && !defined(CODE)
  return g_host((wb.base + off) & amask, w);
#else
  return g_host_slow((wb.base + off) & amask, w);
#endif
}
__attribute__((noinline, pure)) static uint g_word_slow(ulong t, constant gpuEnv &w) { return g_word(t, w); }
__attribute__((noinline)) static uint g_word_coh_slow(ulong t, constant gpuEnv &w) { return g_word_coh(t, w); }
inline uint g_word_wb(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
#if defined(XN_NOSLOW_SMEM) && !defined(CODE)
  return *(device const uint *)(__builtin_expect(off < ulong(wb.limit), 1) ? ((wb.host + off) & ~3ul) : g_host((wb.base + off) & ~3ul, w));
#else
  if (__builtin_expect(off < ulong(wb.limit), 1)) return *(device const uint *)((wb.host + off) & ~3ul);
  return g_word_slow(wb.base + off, w);
#endif
}
inline uint g_word_coh_wb(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) return *(coherent(device) device const uint *)((wb.host + off) & ~3ul);
  return g_word_coh_slow(wb.base + off, w);
}
struct BufDesc {
  uint4 d;
  ulong base, host, size;
  uint limit, fast_lim, stride, flags, fast_cnt, fast_olim; // bit0=swizzle, bit1=add_lane, bits2..3=oob, bits4..6=raw_dw
};
struct U4x2 { uint4 a, b; };
struct U4x4 { uint4 a, b, c, d; };
#ifdef XN_CONST_SMEM
static constant uint kZeroU16_[16] = {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
#define SLOAD_UZERO(w) kZeroU16_
#else
#define SLOAD_UZERO(w) ((const device uint *)(((constant ulong *)(w).window)[0]))
#endif
struct BufH { ulong at, host; uint room, step; bool first, fast; };
inline Buf g_as_buf(BufH b) { return Buf{b.at, b.room, b.step, b.first}; }
inline BufDesc g_bufdesc(uint4 d, constant gpuEnv &w) {
  BufDesc bd;
  bd.d = d;
  bd.base = as_type<ulong>(uint2(d.x, d.y & 0xffffu));
  bd.stride = d.y >> 16 & 0x3fffu;
  bd.size = bd.stride ? ulong(bd.stride) * d.z : ulong(d.z);
  uint oob = d.w >> 28 & 3u;
  uint swizzle = d.y >> 31;
  uint add_lane = d.w >> 23 & 1u;
  uint fmt = d.w >> 12 & 0x7fu, sel = d.w & 0xfffu;
  uint raw_dw = (fmt >= 75u && fmt <= 77u && sel == 0xfacu) ? 4u
              : (fmt >= 72u && fmt <= 74u && (sel & 0x1ffu) == 0x1acu) ? 3u
              : (fmt >= 62u && fmt <= 64u && (sel & 0x3fu) == 0x2cu) ? 2u
              : (fmt >= 20u && fmt <= 22u && (sel & 7u) == 4u) ? 1u : 0u;
  bd.flags = swizzle | (add_lane << 1) | (oob << 2) | (raw_dw << 4);
  ulong m = bd.base & 0xfffffffffful;
  uint band = uint(m >> 30);
#ifdef CODE
  if ((bd.base >> 40 & 0xfful) != 0xc5ul && (band - 512u) < 508u) {
#else
  if ((band - 512u) < 508u) {
#endif
    bd.host = m + ((constant ulong *)w.window)[band];
    ulong rem = 0xff00000000ul - m;
    bd.limit = rem >= 0x7fffff40ul ? 0x7fffff00u : (rem > 64ul ? uint(rem - 64ul) : 0u);
    bd.fast_lim = uint(bd.size < ulong(bd.limit) ? bd.size : ulong(bd.limit));
    bool lin_ok = (swizzle == 0u && add_lane == 0u && bd.size <= ulong(bd.limit));
    bd.fast_cnt = (lin_ok && (oob == 0u || oob == 1u)) ? d.z : 0u;
    if (bd.fast_cnt != 0u) {
      if (oob == 0u) bd.fast_olim = (bd.stride + 3u) & ~3u;
      else {
        ulong slack = ulong(bd.limit) - bd.size + ulong(bd.stride);
        bd.fast_olim = slack > 0x7ffffffful ? 0x7fffffffu : uint(slack);
      }
    } else {
      bd.fast_olim = (swizzle == 0u && add_lane == 0u && oob == 3u && bd.stride == 0u) ? bd.fast_lim : 0u;
    }
  } else {
    bd.host = 0ul;
    bd.limit = 0u;
    bd.fast_lim = 0u;
    bd.fast_cnt = 0u;
    bd.fast_olim = 0u;
  }
  return bd;
}
inline BufDesc g_bufdesc_u(uint4 d, constant gpuEnv &w) { return g_bufdesc(G_UNIF(d), w); }
inline BufH g_buf_h(thread const BufDesc &bd, uint index, uint offset, uint soffset, uint lane) {
  if (bd.flags & 2u) index += lane;
  uint oob = (bd.flags >> 2) & 3u;
  bool swizzle = (bd.flags & 1u) != 0u;
  bool in = index < bd.d.z;
  uint n = bd.d.z >= soffset ? bd.d.z - soffset : 0u;
  BufH b;
  b.room = oob == 0u ? (in && offset < bd.stride ? (bd.stride - offset + 3u) & ~3u : 0u)
         : oob == 1u ? (in ? ~0u : 0u)
         : oob == 2u ? (bd.d.z ? ~0u : 0u)
         : swizzle && bd.stride ? (in && offset < bd.stride ? bd.stride - offset : 0u)
         : offset < n ? n - offset : 0u;
  b.first = oob == 0u && b.room != 0u;
  ulong rel = ulong(soffset);
  if (swizzle) {
    uint k = 3u + (bd.d.w >> 21 & 3u), low = index & ((1u << k) - 1u);
    rel += ((ulong(index >> k) * bd.stride + (offset & ~3u)) << k) + low * 4u + (offset & 3u);
    b.step = 4u << k;
    b.fast = false;
    b.host = 0ul;
  } else {
    rel += ulong(index) * bd.stride + offset;
    b.step = 4u;
    b.fast = rel < ulong(bd.limit);
    b.host = bd.host + rel;
  }
  b.at = bd.base + rel;
  return b;
}
#if defined(XN_NOSLOW_SMEM) && !defined(CODE)
inline uint g_load_h(BufH b, uint k, constant gpuEnv &w) {
  if (4u * k + 4u > b.room) return 0u;
  return *(device const uint *)(__builtin_expect(b.fast, 1) ? ((b.host + 4ul * k) & ~3ul) : g_host((b.at + k * b.step) & ~3ul, w));
}
inline uint g_load_coh_h(BufH b, uint k, constant gpuEnv &w) {
  if (4u * k + 4u > b.room) return 0u;
  if (__builtin_expect(b.fast, 1)) return *(coherent(device) device const uint *)((b.host + 4ul * k) & ~3ul);
  return g_word_coh_slow(b.at + k * b.step, w);
}
inline uint2 g_load_x2_h(BufH b, constant gpuEnv &w) {
  if (__builtin_expect(b.step == 4u, 1)) {
    ulong h = __builtin_expect(b.fast, 1) ? (b.host & ~3ul)
            : ((4u <= b.room) ? g_host(b.at & ~3ul, w) : ZERO_DEV_RAW(w));
    const device uint *p = (4u <= b.room) ? (const device uint *)h : ZERO_DEV(w);
    return uint2(p[0], select(0u, p[1], 8u <= b.room));
  }
  return uint2(4u <= b.room ? g_word(b.at, w) : 0u, 8u <= b.room ? g_word(b.at + b.step, w) : 0u);
}
inline uint3 g_load_x3_h(BufH b, constant gpuEnv &w) {
  if (__builtin_expect(b.step == 4u, 1)) {
    ulong h = __builtin_expect(b.fast, 1) ? (b.host & ~3ul)
            : ((4u <= b.room) ? g_host(b.at & ~3ul, w) : ZERO_DEV_RAW(w));
    const device uint *p = (4u <= b.room) ? (const device uint *)h : ZERO_DEV(w);
    return uint3(p[0], select(0u, p[1], 8u <= b.room), select(0u, p[2], 12u <= b.room));
  }
  return uint3(4u <= b.room ? g_word(b.at, w) : 0u, 8u <= b.room ? g_word(b.at + b.step, w) : 0u,
               12u <= b.room ? g_word(b.at + 2u * b.step, w) : 0u);
}
inline uint4 g_load_x4_h(BufH b, constant gpuEnv &w) {
  if (__builtin_expect(b.step == 4u, 1)) {
    ulong h = __builtin_expect(b.fast, 1) ? (b.host & ~3ul)
            : ((4u <= b.room) ? g_host(b.at & ~3ul, w) : ZERO_DEV_RAW(w));
    const device uint *p = (4u <= b.room) ? (const device uint *)h : ZERO_DEV(w);
    return uint4(p[0], select(0u, p[1], 8u <= b.room),
                 select(0u, p[2], 12u <= b.room), select(0u, p[3], 16u <= b.room));
  }
  return uint4(4u <= b.room ? g_word(b.at, w) : 0u, 8u <= b.room ? g_word(b.at + b.step, w) : 0u,
               12u <= b.room ? g_word(b.at + 2u * b.step, w) : 0u, 16u <= b.room ? g_word(b.at + 3u * b.step, w) : 0u);
}
#else
inline uint g_load_h(BufH b, uint k, constant gpuEnv &w) {
  if (4u * k + 4u > b.room) return 0u;
  if (__builtin_expect(b.fast, 1)) return *(device const uint *)((b.host + 4ul * k) & ~3ul);
  return g_word_slow(b.at + k * b.step, w);
}
inline uint g_load_coh_h(BufH b, uint k, constant gpuEnv &w) {
  if (4u * k + 4u > b.room) return 0u;
  if (__builtin_expect(b.fast, 1)) return *(coherent(device) device const uint *)((b.host + 4ul * k) & ~3ul);
  return g_word_coh_slow(b.at + k * b.step, w);
}
inline uint2 g_load_x2_h(BufH b, constant gpuEnv &w) {
  if (__builtin_expect(b.fast && 8u <= b.room, 1)) {
    const device uint *p = (const device uint *)(b.host & ~3ul);
    return uint2(p[0], p[1]);
  }
  return g_load_x2_slow(g_as_buf(b), w);
}
inline uint3 g_load_x3_h(BufH b, constant gpuEnv &w) {
  if (__builtin_expect(b.fast && 12u <= b.room, 1)) {
    const device uint *p = (const device uint *)(b.host & ~3ul);
    return uint3(p[0], p[1], p[2]);
  }
  return g_load_x3_slow(g_as_buf(b), w);
}
inline uint4 g_load_x4_h(BufH b, constant gpuEnv &w) {
  if (__builtin_expect(b.fast && 16u <= b.room, 1)) {
    const device uint *p = (const device uint *)(b.host & ~3ul);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_load_x4_slow(g_as_buf(b), w);
}
#endif
inline uint2 g_load_x2_coh_h(BufH b, constant gpuEnv &w) {
  if (__builtin_expect(b.fast && 8u <= b.room, 1)) {
    coherent(device) device const uint *p = (coherent(device) device const uint *)(b.host & ~3ul);
    return uint2(p[0], p[1]);
  }
  return g_load_x2_coh(g_as_buf(b), w);
}
inline uint3 g_load_x3_coh_h(BufH b, constant gpuEnv &w) {
  if (__builtin_expect(b.fast && 12u <= b.room, 1)) {
    coherent(device) device const uint *p = (coherent(device) device const uint *)(b.host & ~3ul);
    return uint3(p[0], p[1], p[2]);
  }
  return g_load_x3_coh(g_as_buf(b), w);
}
inline uint4 g_load_x4_coh_h(BufH b, constant gpuEnv &w) {
  if (__builtin_expect(b.fast && 16u <= b.room, 1)) {
    coherent(device) device const uint *p = (coherent(device) device const uint *)(b.host & ~3ul);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_load_x4_coh(g_as_buf(b), w);
}
inline uint g_load1_h(BufH b, constant gpuEnv &w) {
  if (1u > b.room) return 0u;
#if defined(XN_NOSLOW_SMEM) && !defined(CODE)
  return uint(*(device const uchar *)(__builtin_expect(b.fast, 1) ? b.host : g_host(b.at, w)));
#else
  return uint(*(device const uchar *)(__builtin_expect(b.fast, 1) ? b.host : g_host_slow(b.at, w)));
#endif
}
inline uint g_load2_h(BufH b, constant gpuEnv &w) {
  if (2u > b.room) return 0u;
#if defined(XN_NOSLOW_SMEM) && !defined(CODE)
  return uint(*(device const ushort *)(__builtin_expect(b.fast, 1) ? (b.host & ~1ul) : g_host(b.at & ~1ul, w)));
#else
  return uint(*(device const ushort *)(__builtin_expect(b.fast, 1) ? (b.host & ~1ul) : g_host_slow(b.at & ~1ul, w)));
#endif
}
inline uint g_load1_coh_h(BufH b, constant gpuEnv &w) {
  if (1u > b.room) return 0u;
  return uint(*(coherent(device) device const uchar *)(__builtin_expect(b.fast, 1) ? b.host : g_host_slow(b.at, w)));
}
inline uint g_load2_coh_h(BufH b, constant gpuEnv &w) {
  if (2u > b.room) return 0u;
  return uint(*(coherent(device) device const ushort *)(__builtin_expect(b.fast, 1) ? (b.host & ~1ul) : g_host_slow(b.at & ~1ul, w)));
}
#ifndef BLOAD_ATTR
#define BLOAD_ATTR inline
#endif
#ifdef XN_INLINE_BLOAD_SLOW
#define BLOAD_SLOW_ATTR inline
#else
#define BLOAD_SLOW_ATTR __attribute__((noinline, pure)) static
#endif
BLOAD_SLOW_ATTR uint g_bload1_bd_slow(uint4 d, uint i, uint o, uint s, uint l, constant gpuEnv &w) { Buf b = g_buf_in(d, i, o, s, l); return 4u <= b.room ? g_word(b.at, w) : 0u; }
BLOAD_SLOW_ATTR uint2 g_bload2_bd_slow(uint4 d, uint i, uint o, uint s, uint l, constant gpuEnv &w) { Buf b = g_buf_in(d, i, o, s, l); return uint2(g_load(b, 0u, w), g_load(b, 1u, w)); }
BLOAD_SLOW_ATTR uint3 g_bload3_bd_slow(uint4 d, uint i, uint o, uint s, uint l, constant gpuEnv &w) { Buf b = g_buf_in(d, i, o, s, l); return uint3(g_load(b, 0u, w), g_load(b, 1u, w), g_load(b, 2u, w)); }
BLOAD_SLOW_ATTR uint4 g_bload4_bd_slow(uint4 d, uint i, uint o, uint s, uint l, constant gpuEnv &w) { Buf b = g_buf_in(d, i, o, s, l); return uint4(g_load(b, 0u, w), g_load(b, 1u, w), g_load(b, 2u, w), g_load(b, 3u, w)); }
BLOAD_SLOW_ATTR uint g_bloadb_bd_slow(uint4 d, uint i, uint o, uint s, uint l, constant gpuEnv &w) { return g_load1(g_buf_in(d, i, o, s, l), w); }
BLOAD_SLOW_ATTR uint g_bloads_bd_slow(uint4 d, uint i, uint o, uint s, uint l, constant gpuEnv &w) { return g_load2(g_buf_in(d, i, o, s, l), w); }
inline uint g_lin_room(uint dz, uint stride, uint oob, uint i, uint o, uint s) {
  return oob == 0u ? (i < dz && o < stride ? (stride - o + 3u) & ~3u : 0u)
       : oob == 1u ? (i < dz ? ~0u : 0u)
       : oob == 2u ? (dz ? ~0u : 0u)
       : (dz >= s && o < dz - s ? (dz - s) - o : 0u);
}
BLOAD_ATTR uint g_bload1_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, constant gpuEnv &w) {
  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 4ul <= ulong(bd.fast_olim) && s == 0u, 1)) {
    ulong rel = ulong(i) * bd.stride + o;
    return ((const device uint *)(bd.host & ~3ul))[(uint(rel) + (uint(bd.host) & 3u)) >> 2];
  }
  return g_bload1_bd_slow(bd.d, i, o, s, l, w);
}
BLOAD_ATTR uint2 g_bload2_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, constant gpuEnv &w) {
  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 8ul <= ulong(bd.fast_olim) && s == 0u, 1)) {
    ulong rel = ulong(i) * bd.stride + o;
    const device uint *p = ((const device uint *)(bd.host & ~3ul)) + ((uint(rel) + (uint(bd.host) & 3u)) >> 2);
    return uint2(p[0], p[1]);
  }
  return g_bload2_bd_slow(bd.d, i, o, s, l, w);
}
BLOAD_ATTR uint3 g_bload3_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, constant gpuEnv &w) {
  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 12ul <= ulong(bd.fast_olim) && s == 0u, 1)) {
    ulong rel = ulong(i) * bd.stride + o;
    const device uint *p = ((const device uint *)(bd.host & ~3ul)) + ((uint(rel) + (uint(bd.host) & 3u)) >> 2);
    return uint3(p[0], p[1], p[2]);
  }
  return g_bload3_bd_slow(bd.d, i, o, s, l, w);
}
BLOAD_ATTR uint4 g_bload4_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, constant gpuEnv &w) {
  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 16ul <= ulong(bd.fast_olim) && s == 0u, 1)) {
    ulong rel = ulong(i) * bd.stride + o;
    const device uint *p = ((const device uint *)(bd.host & ~3ul)) + ((uint(rel) + (uint(bd.host) & 3u)) >> 2);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_bload4_bd_slow(bd.d, i, o, s, l, w);
}
BLOAD_ATTR uint g_bload1_bd(thread const BufDesc &bd, uint o, uint s, uint l, constant gpuEnv &w) {
  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 4ul <= ulong(bd.fast_olim), 1)) {
    uint rel = s + o;
    return ((const device uint *)(bd.host & ~3ul))[(rel + (uint(bd.host) & 3u)) >> 2];
  }
  return g_bload1_bd_slow(bd.d, 0u, o, s, l, w);
}
BLOAD_ATTR uint2 g_bload2_bd(thread const BufDesc &bd, uint o, uint s, uint l, constant gpuEnv &w) {
  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 8ul <= ulong(bd.fast_olim), 1)) {
    uint rel = s + o;
    const device uint *p = ((const device uint *)(bd.host & ~3ul)) + ((rel + (uint(bd.host) & 3u)) >> 2);
    return uint2(p[0], p[1]);
  }
  return g_bload2_bd_slow(bd.d, 0u, o, s, l, w);
}
BLOAD_ATTR uint3 g_bload3_bd(thread const BufDesc &bd, uint o, uint s, uint l, constant gpuEnv &w) {
  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 12ul <= ulong(bd.fast_olim), 1)) {
    uint rel = s + o;
    const device uint *p = ((const device uint *)(bd.host & ~3ul)) + ((rel + (uint(bd.host) & 3u)) >> 2);
    return uint3(p[0], p[1], p[2]);
  }
  return g_bload3_bd_slow(bd.d, 0u, o, s, l, w);
}
BLOAD_ATTR uint4 g_bload4_bd(thread const BufDesc &bd, uint o, uint s, uint l, constant gpuEnv &w) {
  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 16ul <= ulong(bd.fast_olim), 1)) {
    uint rel = s + o;
    const device uint *p = ((const device uint *)(bd.host & ~3ul)) + ((rel + (uint(bd.host) & 3u)) >> 2);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_bload4_bd_slow(bd.d, 0u, o, s, l, w);
}
BLOAD_ATTR uint g_bloadb_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, constant gpuEnv &w) {
  if (__builtin_expect((bd.flags & 3u) == 0u, 1)) {
    uint room = g_lin_room(bd.d.z, bd.stride, (bd.flags >> 2) & 3u, i, o, s);
    if (1u > room) return 0u;
    ulong rel = ulong(s) + ulong(i) * bd.stride + o;
    if (__builtin_expect(rel < ulong(bd.limit), 1))
      return uint(((const device uchar *)bd.host)[uint(rel)]);
  }
  return g_bloadb_bd_slow(bd.d, i, o, s, l, w);
}
BLOAD_ATTR uint g_bloads_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, constant gpuEnv &w) {
  if (__builtin_expect((bd.flags & 3u) == 0u, 1)) {
    uint room = g_lin_room(bd.d.z, bd.stride, (bd.flags >> 2) & 3u, i, o, s);
    if (2u > room) return 0u;
    ulong rel = ulong(s) + ulong(i) * bd.stride + o;
    if (__builtin_expect(rel < ulong(bd.limit), 1))
      return uint(((const device ushort *)(bd.host & ~1ul))[(uint(rel) + (uint(bd.host) & 1u)) >> 1]);
  }
  return g_bloads_bd_slow(bd.d, i, o, s, l, w);
}
inline uint g_bload1_coh_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, constant gpuEnv &w) { return g_load_coh_h(g_buf_h(bd, i, o, s, l), 0u, w); }
inline uint2 g_bload2_coh_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, constant gpuEnv &w) { return g_load_x2_coh_h(g_buf_h(bd, i, o, s, l), w); }
inline uint3 g_bload3_coh_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, constant gpuEnv &w) { return g_load_x3_coh_h(g_buf_h(bd, i, o, s, l), w); }
inline uint4 g_bload4_coh_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, constant gpuEnv &w) { return g_load_x4_coh_h(g_buf_h(bd, i, o, s, l), w); }
inline uint g_bloadb_coh_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, constant gpuEnv &w) { return g_load1_coh_h(g_buf_h(bd, i, o, s, l), w); }
inline uint g_bloads_coh_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, constant gpuEnv &w) { return g_load2_coh_h(g_buf_h(bd, i, o, s, l), w); }
BLOAD_ATTR uint g_bload1_u4(uint4 d, uint i, uint o, uint s, uint l, constant gpuEnv &w) { Buf b = g_buf_in(d, i, o, s, l); return 4u <= b.room ? g_word(b.at, w) : 0u; }
BLOAD_ATTR uint2 g_bload2_u4(uint4 d, uint i, uint o, uint s, uint l, constant gpuEnv &w) { return g_load_x2(g_buf_in(d, i, o, s, l), w); }
BLOAD_ATTR uint3 g_bload3_u4(uint4 d, uint i, uint o, uint s, uint l, constant gpuEnv &w) { return g_load_x3(g_buf_in(d, i, o, s, l), w); }
BLOAD_ATTR uint4 g_bload4_u4(uint4 d, uint i, uint o, uint s, uint l, constant gpuEnv &w) { return g_load_x4(g_buf_in(d, i, o, s, l), w); }
__attribute__((noinline, pure)) static uint g_sbuf1_slow(uint4 d, uint o, constant gpuEnv &w) {
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
  return g_dot(d, o, 0u) ? g_word(a, w) : 0u;
}
__attribute__((noinline, pure)) static uint2 g_sbuf2_slow(uint4 d, uint o, constant gpuEnv &w) {
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
  return uint2(g_dot(d, o, 0u) ? g_word(a, w) : 0u, g_dot(d, o, 1u) ? g_word(a + 4ul, w) : 0u);
}
__attribute__((noinline, pure)) static uint4 g_sbuf4_slow(uint4 d, uint o, constant gpuEnv &w) {
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
  return uint4(g_dot(d, o, 0u) ? g_word(a, w) : 0u, g_dot(d, o, 1u) ? g_word(a + 4ul, w) : 0u,
               g_dot(d, o, 2u) ? g_word(a + 8ul, w) : 0u, g_dot(d, o, 3u) ? g_word(a + 12ul, w) : 0u);
}
__attribute__((noinline, pure)) static uint2 g_sload2_slow(ulong a, constant gpuEnv &w) {
  return uint2(g_word(a, w), g_word(a + 4ul, w));
}
__attribute__((noinline, pure)) static uint3 g_vload3_slow(ulong a, constant gpuEnv &w) {
  return uint3(g_word(a, w), g_word(a + 4ul, w), g_word(a + 8ul, w));
}
__attribute__((noinline, pure)) static uint4 g_sload4_slow(ulong a, constant gpuEnv &w) {
  return uint4(g_word(a, w), g_word(a + 4ul, w), g_word(a + 8ul, w), g_word(a + 12ul, w));
}
__attribute__((noinline, pure)) static U4x2 g_sload8_slow(ulong a, constant gpuEnv &w) {
  return U4x2{uint4(g_word(a, w), g_word(a + 4ul, w), g_word(a + 8ul, w), g_word(a + 12ul, w)),
              uint4(g_word(a + 16ul, w), g_word(a + 20ul, w), g_word(a + 24ul, w), g_word(a + 28ul, w))};
}
__attribute__((noinline, pure)) static U4x2 g_sbuf8_slow(uint4 d, uint o, constant gpuEnv &w) {
  return U4x2{g_sbuf4_slow(d, o, w), g_sbuf4_slow(d, o + 16u, w)};
}
__attribute__((noinline, pure)) static U4x4 g_sbuf16_slow(uint4 d, uint o, constant gpuEnv &w) {
  return U4x4{g_sbuf4_slow(d, o, w), g_sbuf4_slow(d, o + 16u, w),
              g_sbuf4_slow(d, o + 32u, w), g_sbuf4_slow(d, o + 48u, w)};
}
#if defined(XN_NOSLOW_SMEM) && !defined(CODE)
inline uint2 g_vload2_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  const device uint *p = (const device uint *)(__builtin_expect(off < ulong(wb.limit), 1) ? ((wb.host + off) & ~3ul) : g_host((wb.base + off) & ~3ul, w));
  return uint2(p[0], p[1]);
}
inline uint3 g_vload3_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  const device uint *p = (const device uint *)(__builtin_expect(off < ulong(wb.limit), 1) ? ((wb.host + off) & ~3ul) : g_host((wb.base + off) & ~3ul, w));
  return uint3(p[0], p[1], p[2]);
}
inline uint4 g_vload4_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  const device uint *p = (const device uint *)(__builtin_expect(off < ulong(wb.limit), 1) ? ((wb.host + off) & ~3ul) : g_host((wb.base + off) & ~3ul, w));
  return uint4(p[0], p[1], p[2], p[3]);
}
#else
inline uint2 g_vload2_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    const device uint *p = (const device uint *)((wb.host + off) & ~3ul);
    return uint2(p[0], p[1]);
  }
  return g_sload2_slow((wb.base + off) & ~3ul, w);
}
inline uint3 g_vload3_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    const device uint *p = (const device uint *)((wb.host + off) & ~3ul);
    return uint3(p[0], p[1], p[2]);
  }
  return g_vload3_slow((wb.base + off) & ~3ul, w);
}
inline uint4 g_vload4_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    const device uint *p = (const device uint *)((wb.host + off) & ~3ul);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_sload4_slow((wb.base + off) & ~3ul, w);
}
#endif
inline uint2 g_vload2_coh_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    coherent(device) device const uint *p = (coherent(device) device const uint *)((wb.host + off) & ~3ul);
    return uint2(p[0], p[1]);
  }
  ulong a = (wb.base + off) & ~3ul;
  return uint2(g_word_coh_slow(a, w), g_word_coh_slow(a + 4ul, w));
}
inline uint3 g_vload3_coh_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    coherent(device) device const uint *p = (coherent(device) device const uint *)((wb.host + off) & ~3ul);
    return uint3(p[0], p[1], p[2]);
  }
  ulong a = (wb.base + off) & ~3ul;
  return uint3(g_word_coh_slow(a, w), g_word_coh_slow(a + 4ul, w), g_word_coh_slow(a + 8ul, w));
}
inline uint4 g_vload4_coh_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    coherent(device) device const uint *p = (coherent(device) device const uint *)((wb.host + off) & ~3ul);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  ulong a = (wb.base + off) & ~3ul;
  return uint4(g_word_coh_slow(a, w), g_word_coh_slow(a + 4ul, w), g_word_coh_slow(a + 8ul, w), g_word_coh_slow(a + 12ul, w));
}
#if defined(XN_NOSLOW_SMEM) && !defined(CODE)
SLOAD_ATTR uint g_sbuf1(uint4 d, uint o, constant gpuEnv &w) {
  uint stride = d.y >> 16 & 0x3fffu;
  ulong size = stride ? ulong(stride) * d.z : ulong(d.z);
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
  SLOAD_PTR p = (ulong(o) + 4ul <= size) ? (SLOAD_PTR)g_host(a, w) : ZERO_DEV(w);
  return p[0];
}
SLOAD_ATTR uint2 g_sbuf2(uint4 d, uint o, constant gpuEnv &w) {
  uint stride = d.y >> 16 & 0x3fffu;
  ulong size = stride ? ulong(stride) * d.z : ulong(d.z);
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
  SLOAD_PTR p = (ulong(o) + 4ul <= size) ? (SLOAD_PTR)g_host(a, w) : ZERO_DEV(w);
  return uint2(p[0], select(0u, p[1], ulong(o) + 8ul <= size));
}
SLOAD_ATTR uint4 g_sbuf4(uint4 d, uint o, constant gpuEnv &w) {
  uint stride = d.y >> 16 & 0x3fffu;
  ulong size = stride ? ulong(stride) * d.z : ulong(d.z);
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
  SLOAD_PTR p = (ulong(o) + 4ul <= size) ? (SLOAD_PTR)g_host(a, w) : ZERO_DEV(w);
  return uint4(p[0], select(0u, p[1], ulong(o) + 8ul <= size),
               select(0u, p[2], ulong(o) + 12ul <= size),
               select(0u, p[3], ulong(o) + 16ul <= size));
}
SLOAD_ATTR U4x2 g_sbuf8(uint4 d, uint o, constant gpuEnv &w) {
  uint stride = d.y >> 16 & 0x3fffu;
  ulong size = stride ? ulong(stride) * d.z : ulong(d.z);
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
  SLOAD_PTR p = (ulong(o) + 4ul <= size) ? (SLOAD_PTR)g_host(a, w) : ZERO_DEV(w);
  return U4x2{uint4(p[0], select(0u, p[1], ulong(o) + 8ul <= size),
                    select(0u, p[2], ulong(o) + 12ul <= size),
                    select(0u, p[3], ulong(o) + 16ul <= size)),
              uint4(select(0u, p[4], ulong(o) + 20ul <= size),
                    select(0u, p[5], ulong(o) + 24ul <= size),
                    select(0u, p[6], ulong(o) + 28ul <= size),
                    select(0u, p[7], ulong(o) + 32ul <= size))};
}
SLOAD_ATTR U4x4 g_sbuf16(uint4 d, uint o, constant gpuEnv &w) {
  uint stride = d.y >> 16 & 0x3fffu;
  ulong size = stride ? ulong(stride) * d.z : ulong(d.z);
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
  SLOAD_PTR p = (ulong(o) + 4ul <= size) ? (SLOAD_PTR)g_host(a, w) : ZERO_DEV(w);
  return U4x4{uint4(p[0], select(0u, p[1], ulong(o) + 8ul <= size),
                    select(0u, p[2], ulong(o) + 12ul <= size),
                    select(0u, p[3], ulong(o) + 16ul <= size)),
              uint4(select(0u, p[4], ulong(o) + 20ul <= size),
                    select(0u, p[5], ulong(o) + 24ul <= size),
                    select(0u, p[6], ulong(o) + 28ul <= size),
                    select(0u, p[7], ulong(o) + 32ul <= size)),
              uint4(select(0u, p[8], ulong(o) + 36ul <= size),
                    select(0u, p[9], ulong(o) + 40ul <= size),
                    select(0u, p[10], ulong(o) + 44ul <= size),
                    select(0u, p[11], ulong(o) + 48ul <= size)),
              uint4(select(0u, p[12], ulong(o) + 52ul <= size),
                    select(0u, p[13], ulong(o) + 56ul <= size),
                    select(0u, p[14], ulong(o) + 60ul <= size),
                    select(0u, p[15], ulong(o) + 64ul <= size))};
}
#else
SLOAD_ATTR uint g_sbuf1(uint4 d, uint o, constant gpuEnv &w) {
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return g_dot(d, o, 0u) ? g_word(a, w) : 0u;
#endif
  return g_dot(d, o, 0u) ? *(SLOAD_PTR)g_host(a, w) : 0u;
}
SLOAD_ATTR uint2 g_sbuf2(uint4 d, uint o, constant gpuEnv &w) {
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) != 0xc5ul && g_dot(d, o, 1u))
#else
  if (g_dot(d, o, 1u))
#endif
  { SLOAD_PTR p = (SLOAD_PTR)g_host(a, w); return uint2(p[0], p[1]); }
  return g_sbuf2_slow(d, o, w);
}
SLOAD_ATTR uint4 g_sbuf4(uint4 d, uint o, constant gpuEnv &w) {
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) != 0xc5ul && g_dot(d, o, 3u))
#else
  if (g_dot(d, o, 3u))
#endif
  { SLOAD_PTR p = (SLOAD_PTR)g_host(a, w); return uint4(p[0], p[1], p[2], p[3]); }
  return g_sbuf4_slow(d, o, w);
}
SLOAD_ATTR U4x2 g_sbuf8(uint4 d, uint o, constant gpuEnv &w) {
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) != 0xc5ul && g_dot(d, o, 7u))
#else
  if (g_dot(d, o, 7u))
#endif
  { SLOAD_PTR p = (SLOAD_PTR)g_host(a, w); return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])}; }
  return g_sbuf8_slow(d, o, w);
}
SLOAD_ATTR U4x4 g_sbuf16(uint4 d, uint o, constant gpuEnv &w) {
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) != 0xc5ul && g_dot(d, o, 15u))
#else
  if (g_dot(d, o, 15u))
#endif
  { SLOAD_PTR p = (SLOAD_PTR)g_host(a, w); return U4x4{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7]), uint4(p[8], p[9], p[10], p[11]), uint4(p[12], p[13], p[14], p[15])}; }
  return g_sbuf16_slow(d, o, w);
}
#endif
SLOAD_ATTR uint g_sload1(ulong a, constant gpuEnv &w) {
  a &= ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return g_word(a, w);
#endif
  return *(SLOAD_PTR)g_host(a, w);
}
SLOAD_ATTR uint2 g_sload2(ulong a, constant gpuEnv &w) {
  a &= ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return g_sload2_slow(a, w);
#endif
  SLOAD_PTR p = (SLOAD_PTR)g_host(a, w); return uint2(p[0], p[1]);
}
SLOAD_ATTR uint4 g_sload4(ulong a, constant gpuEnv &w) {
  a &= ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return g_sload4_slow(a, w);
#endif
  SLOAD_PTR p = (SLOAD_PTR)g_host(a, w); return uint4(p[0], p[1], p[2], p[3]);
}
SLOAD_ATTR U4x2 g_sload8(ulong a, constant gpuEnv &w) {
  a &= ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return g_sload8_slow(a, w);
#endif
  SLOAD_PTR p = (SLOAD_PTR)g_host(a, w); return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
}
// Uniform & loop-hoisted SMEM loaders (route to constant cache via SLOAD_UPTR when read-only & non-coherent).
#if defined(XN_NOSLOW_SMEM) && !defined(CODE)
SLOAD_ATTR uint g_sbuf1_u(uint4 d, uint o, constant gpuEnv &w) {
  d = G_UNIF(d); o = G_UNIF(o);
  uint stride = d.y >> 16 & 0x3fffu;
  ulong size = stride ? ulong(stride) * d.z : ulong(d.z);
  if (__builtin_expect(ulong(o) + 4ul <= size, 1)) {
    ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
    return *(SLOAD_UPTR)g_host(a, w);
  }
  return 0u;
}
SLOAD_ATTR uint2 g_sbuf2_u(uint4 d, uint o, constant gpuEnv &w) {
  d = G_UNIF(d); o = G_UNIF(o);
  uint stride = d.y >> 16 & 0x3fffu;
  ulong size = stride ? ulong(stride) * d.z : ulong(d.z);
  if (__builtin_expect(ulong(o) + 8ul <= size, 1)) {
    ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
    SLOAD_UPTR p = (SLOAD_UPTR)g_host(a, w);
    return uint2(p[0], p[1]);
  }
  return g_sbuf2_slow(d, o, w);
}
SLOAD_ATTR uint4 g_sbuf4_u(uint4 d, uint o, constant gpuEnv &w) {
  d = G_UNIF(d); o = G_UNIF(o);
  uint stride = d.y >> 16 & 0x3fffu;
  ulong size = stride ? ulong(stride) * d.z : ulong(d.z);
  if (__builtin_expect(ulong(o) + 16ul <= size, 1)) {
    ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
    SLOAD_UPTR p = (SLOAD_UPTR)g_host(a, w);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_sbuf4_slow(d, o, w);
}
SLOAD_ATTR U4x2 g_sbuf8_u(uint4 d, uint o, constant gpuEnv &w) {
  d = G_UNIF(d); o = G_UNIF(o);
  uint stride = d.y >> 16 & 0x3fffu;
  ulong size = stride ? ulong(stride) * d.z : ulong(d.z);
  if (__builtin_expect(ulong(o) + 32ul <= size, 1)) {
    ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
    SLOAD_UPTR p = (SLOAD_UPTR)g_host(a, w);
    return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
  }
  return g_sbuf8_slow(d, o, w);
}
SLOAD_ATTR U4x4 g_sbuf16_u(uint4 d, uint o, constant gpuEnv &w) {
  d = G_UNIF(d); o = G_UNIF(o);
  uint stride = d.y >> 16 & 0x3fffu;
  ulong size = stride ? ulong(stride) * d.z : ulong(d.z);
  if (__builtin_expect(ulong(o) + 64ul <= size, 1)) {
    ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
    SLOAD_UPTR p = (SLOAD_UPTR)g_host(a, w);
    return U4x4{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7]),
                uint4(p[8], p[9], p[10], p[11]), uint4(p[12], p[13], p[14], p[15])};
  }
  return g_sbuf16_slow(d, o, w);
}
#else
SLOAD_ATTR uint g_sbuf1_u(uint4 d, uint o, constant gpuEnv &w) {
  d = G_UNIF(d); o = G_UNIF(o);
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return g_dot(d, o, 0u) ? g_word(a, w) : 0u;
#endif
  return g_dot(d, o, 0u) ? *(SLOAD_UPTR)g_host(a, w) : 0u;
}
SLOAD_ATTR uint2 g_sbuf2_u(uint4 d, uint o, constant gpuEnv &w) {
  d = G_UNIF(d); o = G_UNIF(o);
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) != 0xc5ul && g_dot(d, o, 1u))
#else
  if (g_dot(d, o, 1u))
#endif
  { SLOAD_UPTR p = (SLOAD_UPTR)g_host(a, w); return uint2(p[0], p[1]); }
  return g_sbuf2_slow(d, o, w);
}
SLOAD_ATTR uint4 g_sbuf4_u(uint4 d, uint o, constant gpuEnv &w) {
  d = G_UNIF(d); o = G_UNIF(o);
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) != 0xc5ul && g_dot(d, o, 3u))
#else
  if (g_dot(d, o, 3u))
#endif
  { SLOAD_UPTR p = (SLOAD_UPTR)g_host(a, w); return uint4(p[0], p[1], p[2], p[3]); }
  return g_sbuf4_slow(d, o, w);
}
SLOAD_ATTR U4x2 g_sbuf8_u(uint4 d, uint o, constant gpuEnv &w) {
  d = G_UNIF(d); o = G_UNIF(o);
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) != 0xc5ul && g_dot(d, o, 7u))
#else
  if (g_dot(d, o, 7u))
#endif
  { SLOAD_UPTR p = (SLOAD_UPTR)g_host(a, w); return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])}; }
  return g_sbuf8_slow(d, o, w);
}
SLOAD_ATTR U4x4 g_sbuf16_u(uint4 d, uint o, constant gpuEnv &w) {
  d = G_UNIF(d); o = G_UNIF(o);
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) != 0xc5ul && g_dot(d, o, 15u))
#else
  if (g_dot(d, o, 15u))
#endif
  { SLOAD_UPTR p = (SLOAD_UPTR)g_host(a, w); return U4x4{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7]), uint4(p[8], p[9], p[10], p[11]), uint4(p[12], p[13], p[14], p[15])}; }
  return g_sbuf16_slow(d, o, w);
}
#endif
SLOAD_ATTR uint g_sload1_u(ulong a, constant gpuEnv &w) {
  a = G_UNIF64(a) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return g_word(a, w);
#endif
  return *(SLOAD_UPTR)g_host(a, w);
}
SLOAD_ATTR uint2 g_sload2_u(ulong a, constant gpuEnv &w) {
  a = G_UNIF64(a) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return g_sload2_slow(a, w);
#endif
  SLOAD_UPTR p = (SLOAD_UPTR)g_host(a, w); return uint2(p[0], p[1]);
}
SLOAD_ATTR uint4 g_sload4_u(ulong a, constant gpuEnv &w) {
  a = G_UNIF64(a) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return g_sload4_slow(a, w);
#endif
  SLOAD_UPTR p = (SLOAD_UPTR)g_host(a, w); return uint4(p[0], p[1], p[2], p[3]);
}
SLOAD_ATTR U4x2 g_sload8_u(ulong a, constant gpuEnv &w) {
  a = G_UNIF64(a) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return g_sload8_slow(a, w);
#endif
  SLOAD_UPTR p = (SLOAD_UPTR)g_host(a, w); return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
}
#if defined(XN_NOSLOW_SMEM) && !defined(CODE)
#ifdef XN_LEAF_INLINE
#define XN_SBUF_DTAIL_ATTR inline
#else
#define XN_SBUF_DTAIL_ATTR __attribute__((noinline, pure)) static
#endif
XN_SBUF_DTAIL_ATTR uint2 g_sbuf2_hv_tail(ulong host, uint lim, uint uo) {
  if (ulong(uo) + 4ul > ulong(lim)) return uint2(0u);
  return uint2(((SLOAD_PTR)(host & ~3ul))[uo >> 2], 0u);
}
XN_SBUF_DTAIL_ATTR uint4 g_sbuf4_hv_tail(ulong host, uint lim, uint uo) {
  if (ulong(uo) + 4ul > ulong(lim)) return uint4(0u);
  SLOAD_PTR p = ((SLOAD_PTR)(host & ~3ul)) + (uo >> 2);
  return uint4(p[0], ulong(uo) + 8ul <= ulong(lim) ? p[1] : 0u, ulong(uo) + 12ul <= ulong(lim) ? p[2] : 0u, 0u);
}
XN_SBUF_DTAIL_ATTR U4x2 g_sbuf8_hv_tail(ulong host, uint lim, uint uo) {
  SLOAD_PTR b = (SLOAD_PTR)(host & ~3ul);
  uint i0 = uo >> 2;
  uint4 a = (ulong(uo) + 16ul <= ulong(lim)) ? uint4(b[i0], b[i0 + 1u], b[i0 + 2u], b[i0 + 3u]) : g_sbuf4_hv_tail(host, lim, uo);
  return U4x2{a, g_sbuf4_hv_tail(host, lim, uo + 16u)};
}
XN_SBUF_DTAIL_ATTR U4x4 g_sbuf16_hv_tail(ulong host, uint lim, uint uo) {
  SLOAD_PTR b = (SLOAD_PTR)(host & ~3ul);
  uint i0 = uo >> 2;
  uint4 a = (ulong(uo) + 16ul <= ulong(lim)) ? uint4(b[i0], b[i0 + 1u], b[i0 + 2u], b[i0 + 3u]) : g_sbuf4_hv_tail(host, lim, uo);
  uint4 c = (ulong(uo) + 32ul <= ulong(lim)) ? uint4(b[i0 + 4u], b[i0 + 5u], b[i0 + 6u], b[i0 + 7u]) : g_sbuf4_hv_tail(host, lim, uo + 16u);
  uint4 d = (ulong(uo) + 48ul <= ulong(lim)) ? uint4(b[i0 + 8u], b[i0 + 9u], b[i0 + 10u], b[i0 + 11u]) : g_sbuf4_hv_tail(host, lim, uo + 32u);
  return U4x4{a, c, d, g_sbuf4_hv_tail(host, lim, uo + 48u)};
}
SLOAD_ATTR uint g_sbuf1_hv(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; uint uo = o & ~3u;
  if (__builtin_expect(ulong(uo) + 4ul <= ulong(lim), 1)) return ((SLOAD_PTR)(host & ~3ul))[uo >> 2];
  return 0u;
}
SLOAD_ATTR uint2 g_sbuf2_hv(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; uint uo = o & ~3u;
  if (__builtin_expect(ulong(uo) + 8ul <= ulong(lim), 1)) {
    SLOAD_PTR p = ((SLOAD_PTR)(host & ~3ul)) + (uo >> 2);
    return uint2(p[0], p[1]);
  }
  return g_sbuf2_hv_tail(host, lim, uo);
}
SLOAD_ATTR uint4 g_sbuf4_hv(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; uint uo = o & ~3u;
  if (__builtin_expect(ulong(uo) + 16ul <= ulong(lim), 1)) {
    SLOAD_PTR p = ((SLOAD_PTR)(host & ~3ul)) + (uo >> 2);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_sbuf4_hv_tail(host, lim, uo);
}
SLOAD_ATTR U4x2 g_sbuf8_hv(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; uint uo = o & ~3u;
  if (__builtin_expect(ulong(uo) + 32ul <= ulong(lim), 1)) {
    SLOAD_PTR p = ((SLOAD_PTR)(host & ~3ul)) + (uo >> 2);
    return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
  }
  return g_sbuf8_hv_tail(host, lim, uo);
}
SLOAD_ATTR U4x4 g_sbuf16_hv(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; uint uo = o & ~3u;
  if (__builtin_expect(ulong(uo) + 64ul <= ulong(lim), 1)) {
    SLOAD_PTR p = ((SLOAD_PTR)(host & ~3ul)) + (uo >> 2);
    return U4x4{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7]),
                uint4(p[8], p[9], p[10], p[11]), uint4(p[12], p[13], p[14], p[15])};
  }
  return g_sbuf16_hv_tail(host, lim, uo);
}
#define g_sbuf1_h(bd, o, w) g_sbuf1_hv((bd).host, (bd).fast_lim, (o), (w))
#define g_sbuf2_h(bd, o, w) g_sbuf2_hv((bd).host, (bd).fast_lim, (o), (w))
#define g_sbuf4_h(bd, o, w) g_sbuf4_hv((bd).host, (bd).fast_lim, (o), (w))
#define g_sbuf8_h(bd, o, w) g_sbuf8_hv((bd).host, (bd).fast_lim, (o), (w))
#define g_sbuf16_h(bd, o, w) g_sbuf16_hv((bd).host, (bd).fast_lim, (o), (w))
#else
SLOAD_ATTR uint g_sbuf1_h(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  if (__builtin_expect(ulong(o) + 4ul <= ulong(bd.fast_lim), 1)) return *(SLOAD_PTR)((bd.host + ulong(o)) & ~3ul);
  if (ulong(o) + 4ul > bd.size) return 0u;
  return g_sbuf1_slow(bd.d, o, w);
}
SLOAD_ATTR uint2 g_sbuf2_h(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  if (__builtin_expect(ulong(o) + 8ul <= ulong(bd.fast_lim), 1)) {
    SLOAD_PTR p = (SLOAD_PTR)((bd.host + ulong(o)) & ~3ul);
    return uint2(p[0], p[1]);
  }
  return g_sbuf2_slow(bd.d, o, w);
}
SLOAD_ATTR uint4 g_sbuf4_h(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  if (__builtin_expect(ulong(o) + 16ul <= ulong(bd.fast_lim), 1)) {
    SLOAD_PTR p = (SLOAD_PTR)((bd.host + ulong(o)) & ~3ul);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_sbuf4_slow(bd.d, o, w);
}
SLOAD_ATTR U4x2 g_sbuf8_h(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  if (__builtin_expect(ulong(o) + 32ul <= ulong(bd.fast_lim), 1)) {
    SLOAD_PTR p = (SLOAD_PTR)((bd.host + ulong(o)) & ~3ul);
    return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
  }
  return g_sbuf8_slow(bd.d, o, w);
}
SLOAD_ATTR U4x4 g_sbuf16_h(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  if (__builtin_expect(ulong(o) + 64ul <= ulong(bd.fast_lim), 1)) {
    SLOAD_PTR p = (SLOAD_PTR)((bd.host + ulong(o)) & ~3ul);
    return U4x4{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7]),
                uint4(p[8], p[9], p[10], p[11]), uint4(p[12], p[13], p[14], p[15])};
  }
  return g_sbuf16_slow(bd.d, o, w);
}
SLOAD_ATTR uint g_sbuf1_hu_dyn(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  o = G_UNIF(o);
#if defined(XN_CONST_SMEM) && !defined(CODE)
  bool fast = ulong(o) + 4ul <= ulong(bd.fast_lim);
  if (__builtin_expect(fast || ulong(o) + 4ul > bd.size, 1)) {
    SLOAD_UPTR p = fast ? (SLOAD_UPTR)((bd.host + ulong(o)) & ~3ul) : kZeroU16_;
    return p[0];
  }
#else
  if (__builtin_expect(ulong(o) + 4ul <= ulong(bd.fast_lim), 1)) return *(SLOAD_UPTR)((bd.host + ulong(o)) & ~3ul);
  if (ulong(o) + 4ul > bd.size) return 0u;
#endif
  return g_sbuf1_slow(bd.d, o, w);
}
SLOAD_ATTR uint2 g_sbuf2_hu_dyn(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  o = G_UNIF(o);
  if (__builtin_expect(ulong(o) + 8ul <= ulong(bd.fast_lim), 1)) {
    SLOAD_UPTR p = (SLOAD_UPTR)((bd.host + ulong(o)) & ~3ul);
    return uint2(p[0], p[1]);
  }
  return g_sbuf2_slow(bd.d, o, w);
}
SLOAD_ATTR uint4 g_sbuf4_hu_dyn(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  o = G_UNIF(o);
  if (__builtin_expect(ulong(o) + 16ul <= ulong(bd.fast_lim), 1)) {
    SLOAD_UPTR p = (SLOAD_UPTR)((bd.host + ulong(o)) & ~3ul);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_sbuf4_slow(bd.d, o, w);
}
SLOAD_ATTR U4x2 g_sbuf8_hu_dyn(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  o = G_UNIF(o);
  if (__builtin_expect(ulong(o) + 32ul <= ulong(bd.fast_lim), 1)) {
    SLOAD_UPTR p = (SLOAD_UPTR)((bd.host + ulong(o)) & ~3ul);
    return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
  }
  return g_sbuf8_slow(bd.d, o, w);
}
SLOAD_ATTR U4x4 g_sbuf16_hu_dyn(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  o = G_UNIF(o);
  if (__builtin_expect(ulong(o) + 64ul <= ulong(bd.fast_lim), 1)) {
    SLOAD_UPTR p = (SLOAD_UPTR)((bd.host + ulong(o)) & ~3ul);
    return U4x4{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7]),
                uint4(p[8], p[9], p[10], p[11]), uint4(p[12], p[13], p[14], p[15])};
  }
  return g_sbuf16_slow(bd.d, o, w);
}
#endif
#ifdef XN_NOSLOW_SMEM
// Compile-time constant-offset hoisted uniform s_buffer_load_dword*: offset < 2 MiB << 2 GiB limit
// and bd.limit carries a 64B fault-free tail margin, so a single branchless pointer select into
// SLOAD_UZERO(w) (kZeroU16_ for read-only, window[0] nowhere zero page for storing) plus per-lane
// select() gives exact RDNA2 partial-tail zeroing with zero noinline calls, zero stack allocas, and dead bd.d.
#ifndef XN_AI
#define XN_AI
#endif
#ifdef XN_LEAF_INLINE
#define XN_SBUF_TAIL_ATTR inline
#else
#define XN_SBUF_TAIL_ATTR __attribute__((noinline, pure)) static
#endif
XN_SBUF_TAIL_ATTR uint2 g_sbuf2_huv_tail(ulong host, uint lim, uint uo) {
  if (ulong(uo) + 4ul > ulong(lim)) return uint2(0u);
  return uint2(((SLOAD_UPTR)(host & ~3ul))[uo >> 2], 0u);
}
XN_SBUF_TAIL_ATTR uint4 g_sbuf4_huv_tail(ulong host, uint lim, uint uo) {
  if (ulong(uo) + 4ul > ulong(lim)) return uint4(0u);
  SLOAD_UPTR p = ((SLOAD_UPTR)(host & ~3ul)) + (uo >> 2);
  return uint4(p[0], ulong(uo) + 8ul <= ulong(lim) ? p[1] : 0u, ulong(uo) + 12ul <= ulong(lim) ? p[2] : 0u, 0u);
}
XN_SBUF_TAIL_ATTR U4x2 g_sbuf8_huv_tail(ulong host, uint lim, uint uo) {
  SLOAD_UPTR b = (SLOAD_UPTR)(host & ~3ul);
  uint i0 = uo >> 2;
  uint4 a = (ulong(uo) + 16ul <= ulong(lim)) ? uint4(b[i0], b[i0 + 1u], b[i0 + 2u], b[i0 + 3u]) : g_sbuf4_huv_tail(host, lim, uo);
  return U4x2{a, g_sbuf4_huv_tail(host, lim, uo + 16u)};
}
XN_SBUF_TAIL_ATTR U4x4 g_sbuf16_huv_tail(ulong host, uint lim, uint uo) {
  SLOAD_UPTR b = (SLOAD_UPTR)(host & ~3ul);
  uint i0 = uo >> 2;
  uint4 a = (ulong(uo) + 16ul <= ulong(lim)) ? uint4(b[i0], b[i0 + 1u], b[i0 + 2u], b[i0 + 3u]) : g_sbuf4_huv_tail(host, lim, uo);
  uint4 c = (ulong(uo) + 32ul <= ulong(lim)) ? uint4(b[i0 + 4u], b[i0 + 5u], b[i0 + 6u], b[i0 + 7u]) : g_sbuf4_huv_tail(host, lim, uo + 16u);
  uint4 d = (ulong(uo) + 48ul <= ulong(lim)) ? uint4(b[i0 + 8u], b[i0 + 9u], b[i0 + 10u], b[i0 + 11u]) : g_sbuf4_huv_tail(host, lim, uo + 32u);
  return U4x4{a, c, d, g_sbuf4_huv_tail(host, lim, uo + 48u)};
}
XN_AI SLOAD_ATTR uint g_sbuf1_huv(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; o = G_UNIF(o); uint uo = o & ~3u;
  if (__builtin_expect(uo + 4u <= lim, 1)) return ((SLOAD_UPTR)(host & ~3ul))[uo >> 2];
  return 0u;
}
XN_AI SLOAD_ATTR uint2 g_sbuf2_huv(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; o = G_UNIF(o); uint uo = o & ~3u;
  if (__builtin_expect(uo + 8u <= lim, 1)) {
    SLOAD_UPTR p = ((SLOAD_UPTR)(host & ~3ul)) + (uo >> 2);
    return uint2(p[0], p[1]);
  }
  return g_sbuf2_huv_tail(host, lim, uo);
}
XN_AI SLOAD_ATTR uint4 g_sbuf4_huv(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; o = G_UNIF(o); uint uo = o & ~3u;
  if (__builtin_expect(uo + 16u <= lim, 1)) {
    SLOAD_UPTR p = ((SLOAD_UPTR)(host & ~3ul)) + (uo >> 2);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_sbuf4_huv_tail(host, lim, uo);
}
XN_AI SLOAD_ATTR U4x2 g_sbuf8_huv(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; o = G_UNIF(o); uint uo = o & ~3u;
  if (__builtin_expect(uo + 32u <= lim, 1)) {
    SLOAD_UPTR p = ((SLOAD_UPTR)(host & ~3ul)) + (uo >> 2);
    return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
  }
  return g_sbuf8_huv_tail(host, lim, uo);
}
XN_AI SLOAD_ATTR U4x4 g_sbuf16_huv(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; o = G_UNIF(o); uint uo = o & ~3u;
  if (__builtin_expect(uo + 64u <= lim, 1)) {
    SLOAD_UPTR p = ((SLOAD_UPTR)(host & ~3ul)) + (uo >> 2);
    return U4x4{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7]),
                uint4(p[8], p[9], p[10], p[11]), uint4(p[12], p[13], p[14], p[15])};
  }
  return g_sbuf16_huv_tail(host, lim, uo);
}
#define g_sbuf1_hu(bd, o, w) g_sbuf1_huv((bd).host, (bd).fast_lim, (o), (w))
#define g_sbuf2_hu(bd, o, w) g_sbuf2_huv((bd).host, (bd).fast_lim, (o), (w))
#define g_sbuf4_hu(bd, o, w) g_sbuf4_huv((bd).host, (bd).fast_lim, (o), (w))
#define g_sbuf8_hu(bd, o, w) g_sbuf8_huv((bd).host, (bd).fast_lim, (o), (w))
#define g_sbuf16_hu(bd, o, w) g_sbuf16_huv((bd).host, (bd).fast_lim, (o), (w))
#else
SLOAD_ATTR uint g_sbuf1_hu(thread const BufDesc &bd, uint o, constant gpuEnv &w) { return g_sbuf1_hu_dyn(bd, o, w); }
SLOAD_ATTR uint2 g_sbuf2_hu(thread const BufDesc &bd, uint o, constant gpuEnv &w) { return g_sbuf2_hu_dyn(bd, o, w); }
SLOAD_ATTR uint4 g_sbuf4_hu(thread const BufDesc &bd, uint o, constant gpuEnv &w) { return g_sbuf4_hu_dyn(bd, o, w); }
SLOAD_ATTR U4x2 g_sbuf8_hu(thread const BufDesc &bd, uint o, constant gpuEnv &w) { return g_sbuf8_hu_dyn(bd, o, w); }
SLOAD_ATTR U4x4 g_sbuf16_hu(thread const BufDesc &bd, uint o, constant gpuEnv &w) { return g_sbuf16_hu_dyn(bd, o, w); }
#endif
#if defined(XN_NOSLOW_SMEM) && !defined(CODE)
XN_AI SLOAD_ATTR uint g_sbuf1_huv_dyn(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; o = G_UNIF(o); uint uo = o & ~3u;
  if (__builtin_expect(ulong(uo) + 4ul <= ulong(lim), 1)) return ((SLOAD_UPTR)(host & ~3ul))[uo >> 2];
  return 0u;
}
XN_AI SLOAD_ATTR uint2 g_sbuf2_huv_dyn(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; o = G_UNIF(o); uint uo = o & ~3u;
  if (__builtin_expect(ulong(uo) + 8ul <= ulong(lim), 1)) {
    SLOAD_UPTR p = ((SLOAD_UPTR)(host & ~3ul)) + (uo >> 2);
    return uint2(p[0], p[1]);
  }
  return g_sbuf2_huv_tail(host, lim, uo);
}
XN_AI SLOAD_ATTR uint4 g_sbuf4_huv_dyn(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; o = G_UNIF(o); uint uo = o & ~3u;
  if (__builtin_expect(ulong(uo) + 16ul <= ulong(lim), 1)) {
    SLOAD_UPTR p = ((SLOAD_UPTR)(host & ~3ul)) + (uo >> 2);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_sbuf4_huv_tail(host, lim, uo);
}
XN_AI SLOAD_ATTR U4x2 g_sbuf8_huv_dyn(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; o = G_UNIF(o); uint uo = o & ~3u;
  if (__builtin_expect(ulong(uo) + 32ul <= ulong(lim), 1)) {
    SLOAD_UPTR p = ((SLOAD_UPTR)(host & ~3ul)) + (uo >> 2);
    return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
  }
  return g_sbuf8_huv_tail(host, lim, uo);
}
XN_AI SLOAD_ATTR U4x4 g_sbuf16_huv_dyn(ulong host, uint lim, uint o, constant gpuEnv &w) {
  (void)w; o = G_UNIF(o); uint uo = o & ~3u;
  if (__builtin_expect(ulong(uo) + 64ul <= ulong(lim), 1)) {
    SLOAD_UPTR p = ((SLOAD_UPTR)(host & ~3ul)) + (uo >> 2);
    return U4x4{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7]),
                uint4(p[8], p[9], p[10], p[11]), uint4(p[12], p[13], p[14], p[15])};
  }
  return g_sbuf16_huv_tail(host, lim, uo);
}
#define g_sbuf1_hu_dyn(bd, o, w) g_sbuf1_huv_dyn((bd).host, (bd).fast_lim, (o), (w))
#define g_sbuf2_hu_dyn(bd, o, w) g_sbuf2_huv_dyn((bd).host, (bd).fast_lim, (o), (w))
#define g_sbuf4_hu_dyn(bd, o, w) g_sbuf4_huv_dyn((bd).host, (bd).fast_lim, (o), (w))
#define g_sbuf8_hu_dyn(bd, o, w) g_sbuf8_huv_dyn((bd).host, (bd).fast_lim, (o), (w))
#define g_sbuf16_hu_dyn(bd, o, w) g_sbuf16_huv_dyn((bd).host, (bd).fast_lim, (o), (w))
#endif
#if defined(XN_NOSLOW_SMEM) && !defined(CODE)
SLOAD_ATTR uint g_sload1_hv(ulong host, ulong base, uint lim, ulong off, constant gpuEnv &w) {
  return *(SLOAD_PTR)(__builtin_expect(off < ulong(lim), 1) ? ((host + off) & ~3ul) : g_host((base + off) & ~3ul, w));
}
SLOAD_ATTR uint2 g_sload2_hv(ulong host, ulong base, uint lim, ulong off, constant gpuEnv &w) {
  SLOAD_PTR p = (SLOAD_PTR)(__builtin_expect(off < ulong(lim), 1) ? ((host + off) & ~3ul) : g_host((base + off) & ~3ul, w));
  return uint2(p[0], p[1]);
}
SLOAD_ATTR uint4 g_sload4_hv(ulong host, ulong base, uint lim, ulong off, constant gpuEnv &w) {
  SLOAD_PTR p = (SLOAD_PTR)(__builtin_expect(off < ulong(lim), 1) ? ((host + off) & ~3ul) : g_host((base + off) & ~3ul, w));
  return uint4(p[0], p[1], p[2], p[3]);
}
SLOAD_ATTR U4x2 g_sload8_hv(ulong host, ulong base, uint lim, ulong off, constant gpuEnv &w) {
  SLOAD_PTR p = (SLOAD_PTR)(__builtin_expect(off < ulong(lim), 1) ? ((host + off) & ~3ul) : g_host((base + off) & ~3ul, w));
  return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
}
SLOAD_ATTR uint g_sload1_huv_dyn(ulong host, ulong base, uint lim, ulong off, constant gpuEnv &w) {
  off = G_UNIF64(off);
  return *(SLOAD_UPTR)(__builtin_expect(off < ulong(lim), 1) ? ((host + off) & ~3ul) : g_host((base + off) & ~3ul, w));
}
SLOAD_ATTR uint2 g_sload2_huv_dyn(ulong host, ulong base, uint lim, ulong off, constant gpuEnv &w) {
  off = G_UNIF64(off);
  SLOAD_UPTR p = (SLOAD_UPTR)(__builtin_expect(off < ulong(lim), 1) ? ((host + off) & ~3ul) : g_host((base + off) & ~3ul, w));
  return uint2(p[0], p[1]);
}
SLOAD_ATTR uint4 g_sload4_huv_dyn(ulong host, ulong base, uint lim, ulong off, constant gpuEnv &w) {
  off = G_UNIF64(off);
  SLOAD_UPTR p = (SLOAD_UPTR)(__builtin_expect(off < ulong(lim), 1) ? ((host + off) & ~3ul) : g_host((base + off) & ~3ul, w));
  return uint4(p[0], p[1], p[2], p[3]);
}
SLOAD_ATTR U4x2 g_sload8_huv_dyn(ulong host, ulong base, uint lim, ulong off, constant gpuEnv &w) {
  off = G_UNIF64(off);
  SLOAD_UPTR p = (SLOAD_UPTR)(__builtin_expect(off < ulong(lim), 1) ? ((host + off) & ~3ul) : g_host((base + off) & ~3ul, w));
  return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
}
#define g_sload1_h(wb, off, w) g_sload1_hv((wb).host, (wb).base, (wb).limit, (off), (w))
#define g_sload2_h(wb, off, w) g_sload2_hv((wb).host, (wb).base, (wb).limit, (off), (w))
#define g_sload4_h(wb, off, w) g_sload4_hv((wb).host, (wb).base, (wb).limit, (off), (w))
#define g_sload8_h(wb, off, w) g_sload8_hv((wb).host, (wb).base, (wb).limit, (off), (w))
#define g_sload1_hu_dyn(wb, off, w) g_sload1_huv_dyn((wb).host, (wb).base, (wb).limit, (off), (w))
#define g_sload2_hu_dyn(wb, off, w) g_sload2_huv_dyn((wb).host, (wb).base, (wb).limit, (off), (w))
#define g_sload4_hu_dyn(wb, off, w) g_sload4_huv_dyn((wb).host, (wb).base, (wb).limit, (off), (w))
#define g_sload8_hu_dyn(wb, off, w) g_sload8_huv_dyn((wb).host, (wb).base, (wb).limit, (off), (w))
#else
SLOAD_ATTR uint g_sload1_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) return *(SLOAD_PTR)((wb.host + off) & ~3ul);
  return g_word_slow((wb.base + off) & ~3ul, w);
}
SLOAD_ATTR uint2 g_sload2_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    SLOAD_PTR p = (SLOAD_PTR)((wb.host + off) & ~3ul);
    return uint2(p[0], p[1]);
  }
  return g_sload2_slow((wb.base + off) & ~3ul, w);
}
SLOAD_ATTR uint4 g_sload4_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    SLOAD_PTR p = (SLOAD_PTR)((wb.host + off) & ~3ul);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_sload4_slow((wb.base + off) & ~3ul, w);
}
SLOAD_ATTR U4x2 g_sload8_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    SLOAD_PTR p = (SLOAD_PTR)((wb.host + off) & ~3ul);
    return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
  }
  return g_sload8_slow((wb.base + off) & ~3ul, w);
}
SLOAD_ATTR uint g_sload1_hu_dyn(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  off = G_UNIF64(off);
  if (__builtin_expect(off < ulong(wb.limit), 1)) return *(SLOAD_UPTR)((wb.host + off) & ~3ul);
  return g_word_slow((wb.base + off) & ~3ul, w);
}
SLOAD_ATTR uint2 g_sload2_hu_dyn(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  off = G_UNIF64(off);
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    SLOAD_UPTR p = (SLOAD_UPTR)((wb.host + off) & ~3ul);
    return uint2(p[0], p[1]);
  }
  return g_sload2_slow((wb.base + off) & ~3ul, w);
}
SLOAD_ATTR uint4 g_sload4_hu_dyn(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  off = G_UNIF64(off);
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    SLOAD_UPTR p = (SLOAD_UPTR)((wb.host + off) & ~3ul);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  return g_sload4_slow((wb.base + off) & ~3ul, w);
}
SLOAD_ATTR U4x2 g_sload8_hu_dyn(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  off = G_UNIF64(off);
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    SLOAD_UPTR p = (SLOAD_UPTR)((wb.host + off) & ~3ul);
    return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
  }
  return g_sload8_slow((wb.base + off) & ~3ul, w);
}
#endif
#ifdef XN_NOSLOW_SMEM
// Compile-time constant 4B-aligned non-negative offset [0, 65536) hoisted uniform s_load_dword*:
// (off & 3) == 0 ensures (wb.host + off) & ~3 == (wb.host & ~3) + off for any wb.host alignment.
#ifndef XN_AI
#define XN_AI
#endif
XN_AI SLOAD_ATTR uint g_sload1_huv(ulong host, uint lim, ulong off, constant gpuEnv &w) {
  (void)lim; (void)w; off = G_UNIF64(off);
  return ((SLOAD_UPTR)(host & ~3ul))[uint(off) >> 2];
}
XN_AI SLOAD_ATTR uint2 g_sload2_huv(ulong host, uint lim, ulong off, constant gpuEnv &w) {
  (void)lim; (void)w; off = G_UNIF64(off);
  SLOAD_UPTR p = ((SLOAD_UPTR)(host & ~3ul)) + (uint(off) >> 2);
  return uint2(p[0], p[1]);
}
XN_AI SLOAD_ATTR uint4 g_sload4_huv(ulong host, uint lim, ulong off, constant gpuEnv &w) {
  (void)lim; (void)w; off = G_UNIF64(off);
  SLOAD_UPTR p = ((SLOAD_UPTR)(host & ~3ul)) + (uint(off) >> 2);
  return uint4(p[0], p[1], p[2], p[3]);
}
XN_AI SLOAD_ATTR U4x2 g_sload8_huv(ulong host, uint lim, ulong off, constant gpuEnv &w) {
  (void)lim; (void)w; off = G_UNIF64(off);
  SLOAD_UPTR p = ((SLOAD_UPTR)(host & ~3ul)) + (uint(off) >> 2);
  return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
}
#define g_sload1_hu(wb, off, w) g_sload1_huv((wb).host, (wb).limit, (off), (w))
#define g_sload2_hu(wb, off, w) g_sload2_huv((wb).host, (wb).limit, (off), (w))
#define g_sload4_hu(wb, off, w) g_sload4_huv((wb).host, (wb).limit, (off), (w))
#define g_sload8_hu(wb, off, w) g_sload8_huv((wb).host, (wb).limit, (off), (w))
#else
SLOAD_ATTR uint g_sload1_hu(thread const WinBase &wb, ulong off, constant gpuEnv &w) { return g_sload1_hu_dyn(wb, off, w); }
SLOAD_ATTR uint2 g_sload2_hu(thread const WinBase &wb, ulong off, constant gpuEnv &w) { return g_sload2_hu_dyn(wb, off, w); }
SLOAD_ATTR uint4 g_sload4_hu(thread const WinBase &wb, ulong off, constant gpuEnv &w) { return g_sload4_hu_dyn(wb, off, w); }
SLOAD_ATTR U4x2 g_sload8_hu(thread const WinBase &wb, ulong off, constant gpuEnv &w) { return g_sload8_hu_dyn(wb, off, w); }
#endif
inline uint g_sbuf1_coh_h(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  if (__builtin_expect(ulong(o) + 4ul <= ulong(bd.fast_lim), 1)) return *(coherent(device) device const uint *)((bd.host + ulong(o)) & ~3ul);
  ulong a = (bd.base + ulong(o)) & ~3ul;
  return ulong(o) + 4ul <= bd.size ? g_word_coh_slow(a, w) : 0u;
}
inline uint2 g_sbuf2_coh_h(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  if (__builtin_expect(ulong(o) + 8ul <= ulong(bd.fast_lim), 1)) {
    coherent(device) device const uint *p = (coherent(device) device const uint *)((bd.host + ulong(o)) & ~3ul);
    return uint2(p[0], p[1]);
  }
  ulong a = (bd.base + ulong(o)) & ~3ul;
  return uint2(g_dot(bd.d, o, 0u) ? g_word_coh_slow(a, w) : 0u, g_dot(bd.d, o, 1u) ? g_word_coh_slow(a + 4ul, w) : 0u);
}
inline uint4 g_sbuf4_coh_h(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  if (__builtin_expect(ulong(o) + 16ul <= ulong(bd.fast_lim), 1)) {
    coherent(device) device const uint *p = (coherent(device) device const uint *)((bd.host + ulong(o)) & ~3ul);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  ulong a = (bd.base + ulong(o)) & ~3ul;
  return uint4(g_dot(bd.d, o, 0u) ? g_word_coh_slow(a, w) : 0u, g_dot(bd.d, o, 1u) ? g_word_coh_slow(a + 4ul, w) : 0u,
               g_dot(bd.d, o, 2u) ? g_word_coh_slow(a + 8ul, w) : 0u, g_dot(bd.d, o, 3u) ? g_word_coh_slow(a + 12ul, w) : 0u);
}
inline U4x2 g_sbuf8_coh_h(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  if (__builtin_expect(ulong(o) + 32ul <= ulong(bd.fast_lim), 1)) {
    coherent(device) device const uint *p = (coherent(device) device const uint *)((bd.host + ulong(o)) & ~3ul);
    return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
  }
  return U4x2{g_sbuf4_coh_h(bd, o, w), g_sbuf4_coh_h(bd, o + 16u, w)};
}
inline U4x4 g_sbuf16_coh_h(thread const BufDesc &bd, uint o, constant gpuEnv &w) {
  if (__builtin_expect(ulong(o) + 64ul <= ulong(bd.fast_lim), 1)) {
    coherent(device) device const uint *p = (coherent(device) device const uint *)((bd.host + ulong(o)) & ~3ul);
    return U4x4{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7]),
                uint4(p[8], p[9], p[10], p[11]), uint4(p[12], p[13], p[14], p[15])};
  }
  return U4x4{g_sbuf4_coh_h(bd, o, w), g_sbuf4_coh_h(bd, o + 16u, w),
              g_sbuf4_coh_h(bd, o + 32u, w), g_sbuf4_coh_h(bd, o + 48u, w)};
}
inline uint g_sload1_coh_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) return *(coherent(device) device const uint *)((wb.host + off) & ~3ul);
  return g_word_coh_slow((wb.base + off) & ~3ul, w);
}
inline uint2 g_sload2_coh_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    coherent(device) device const uint *p = (coherent(device) device const uint *)((wb.host + off) & ~3ul);
    return uint2(p[0], p[1]);
  }
  ulong a = (wb.base + off) & ~3ul;
  return uint2(g_word_coh_slow(a, w), g_word_coh_slow(a + 4ul, w));
}
inline uint4 g_sload4_coh_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    coherent(device) device const uint *p = (coherent(device) device const uint *)((wb.host + off) & ~3ul);
    return uint4(p[0], p[1], p[2], p[3]);
  }
  ulong a = (wb.base + off) & ~3ul;
  return uint4(g_word_coh_slow(a, w), g_word_coh_slow(a + 4ul, w), g_word_coh_slow(a + 8ul, w), g_word_coh_slow(a + 12ul, w));
}
inline U4x2 g_sload8_coh_h(thread const WinBase &wb, ulong off, constant gpuEnv &w) {
  if (__builtin_expect(off < ulong(wb.limit), 1)) {
    coherent(device) device const uint *p = (coherent(device) device const uint *)((wb.host + off) & ~3ul);
    return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
  }
  return U4x2{g_sload4_coh_h(wb, off, w), g_sload4_coh_h(wb, off + 16ul, w)};
}
// Scoped coherent (glc/dlc) SMEM & vector loaders: bypass L1 only for coherent ops, never shader-wide.
inline uint g_sbuf1_coh(uint4 d, uint o, constant gpuEnv &w) {
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
  return g_dot(d, o, 0u) ? g_word_coh(a, w) : 0u;
}
inline uint2 g_sbuf2_coh(uint4 d, uint o, constant gpuEnv &w) {
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) != 0xc5ul && g_dot(d, o, 1u))
#else
  if (g_dot(d, o, 1u))
#endif
  { coherent(device) device const uint *p = (coherent(device) device const uint *)g_host(a, w); return uint2(p[0], p[1]); }
  return uint2(g_dot(d, o, 0u) ? g_word_coh(a, w) : 0u, g_dot(d, o, 1u) ? g_word_coh(a + 4ul, w) : 0u);
}
inline uint4 g_sbuf4_coh(uint4 d, uint o, constant gpuEnv &w) {
  ulong a = (as_type<ulong>(uint2(d.x, d.y & 0xffffu)) + o) & ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) != 0xc5ul && g_dot(d, o, 3u))
#else
  if (g_dot(d, o, 3u))
#endif
  { coherent(device) device const uint *p = (coherent(device) device const uint *)g_host(a, w); return uint4(p[0], p[1], p[2], p[3]); }
  return uint4(g_dot(d, o, 0u) ? g_word_coh(a, w) : 0u, g_dot(d, o, 1u) ? g_word_coh(a + 4ul, w) : 0u,
               g_dot(d, o, 2u) ? g_word_coh(a + 8ul, w) : 0u, g_dot(d, o, 3u) ? g_word_coh(a + 12ul, w) : 0u);
}
inline U4x2 g_sbuf8_coh(uint4 d, uint o, constant gpuEnv &w) {
  return U4x2{g_sbuf4_coh(d, o, w), g_sbuf4_coh(d, o + 16u, w)};
}
inline U4x4 g_sbuf16_coh(uint4 d, uint o, constant gpuEnv &w) {
  return U4x4{g_sbuf4_coh(d, o, w), g_sbuf4_coh(d, o + 16u, w),
              g_sbuf4_coh(d, o + 32u, w), g_sbuf4_coh(d, o + 48u, w)};
}
inline uint g_sload1_coh(ulong a, constant gpuEnv &w) { return g_word_coh(a & ~3ul, w); }
inline uint2 g_sload2_coh(ulong a, constant gpuEnv &w) {
  a &= ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return uint2(g_word_coh(a, w), g_word_coh(a + 4ul, w));
#endif
  coherent(device) device const uint *p = (coherent(device) device const uint *)g_host(a, w); return uint2(p[0], p[1]);
}
inline uint4 g_sload4_coh(ulong a, constant gpuEnv &w) {
  a &= ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return uint4(g_word_coh(a, w), g_word_coh(a + 4ul, w), g_word_coh(a + 8ul, w), g_word_coh(a + 12ul, w));
#endif
  coherent(device) device const uint *p = (coherent(device) device const uint *)g_host(a, w); return uint4(p[0], p[1], p[2], p[3]);
}
inline U4x2 g_sload8_coh(ulong a, constant gpuEnv &w) {
  a &= ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return U4x2{g_sload4_coh(a, w), g_sload4_coh(a + 16ul, w)};
#endif
  coherent(device) device const uint *p = (coherent(device) device const uint *)g_host(a, w);
  return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};
}
// Vector global memory loaders (divergent per-lane addresses: always device address space).
SLOAD_ATTR uint2 g_vload2(ulong a, constant gpuEnv &w) {
  a &= ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return uint2(g_word(a, w), g_word(a + 4ul, w));
#endif
  const device uint *p = (const device uint *)g_host(a, w);
  return uint2(p[0], p[1]);
}
SLOAD_ATTR uint3 g_vload3(ulong a, constant gpuEnv &w) {
  a &= ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return uint3(g_word(a, w), g_word(a + 4ul, w), g_word(a + 8ul, w));
#endif
  const device uint *p = (const device uint *)g_host(a, w);
  return uint3(p[0], p[1], p[2]);
}
SLOAD_ATTR uint4 g_vload4(ulong a, constant gpuEnv &w) {
  a &= ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return uint4(g_word(a, w), g_word(a + 4ul, w), g_word(a + 8ul, w), g_word(a + 12ul, w));
#endif
  const device uint *p = (const device uint *)g_host(a, w);
  return uint4(p[0], p[1], p[2], p[3]);
}
inline uint2 g_vload2_coh(ulong a, constant gpuEnv &w) {
  a &= ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return uint2(g_word_coh(a, w), g_word_coh(a + 4ul, w));
#endif
  coherent(device) device const uint *p = (coherent(device) device const uint *)g_host(a, w);
  return uint2(p[0], p[1]);
}
inline uint3 g_vload3_coh(ulong a, constant gpuEnv &w) {
  a &= ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return uint3(g_word_coh(a, w), g_word_coh(a + 4ul, w), g_word_coh(a + 8ul, w));
#endif
  coherent(device) device const uint *p = (coherent(device) device const uint *)g_host(a, w);
  return uint3(p[0], p[1], p[2]);
}
inline uint4 g_vload4_coh(ulong a, constant gpuEnv &w) {
  a &= ~3ul;
#ifdef CODE
  if ((a >> 40 & 0xfful) == 0xc5ul) return uint4(g_word_coh(a, w), g_word_coh(a + 4ul, w), g_word_coh(a + 8ul, w), g_word_coh(a + 12ul, w));
#endif
  coherent(device) device const uint *p = (coherent(device) device const uint *)g_host(a, w);
  return uint4(p[0], p[1], p[2], p[3]);
}
