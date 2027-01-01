#pragma once
#include <cstdint>
#include <cstring>

namespace repeat {
using uint = uint32_t;
using ulong = uint64_t;
using uchar = uint8_t;

// Compile the same layout and cell arithmetic into the reader and the Metal library.
#define BOTH(...) __VA_ARGS__ static constexpr char common[] = #__VA_ARGS__;
BOTH(
struct Plane { ulong at, ref; uint row, unit; };
struct Grid { uint width, height, cols, rows, targets; Plane image[10]; };
struct Counts { uchar bad, previous, zero, written; };
inline uint tileAt(uint cols, uint rows, uint x, uint y, uint layer) {
  return (layer*rows+y)*cols+x;
}
inline uint cellX(uint x, uint c, uint lane) { return x*16+(c%2)*8+lane%8; }
inline uint cellY(uint y, uint c, uint lane) { return y*16+(c/2)*4+lane/8; }
inline uint offset(Plane p, uint x, uint y) { return y*p.row+x*p.unit; }
inline uint bit(uint c) { return 1u<<c; }
// A cell has at most 32 texels, so additions never carry into the next count.
inline uint sampleCounts(bool bad, bool previous, bool zero, bool written) {
  return uint(bad) | (uint(bad && previous)<<8) | (uint(bad && zero)<<16) | (uint(written)<<24);
}
inline Counts countsOf(uint sum) {
  return Counts{uchar(sum),uchar(sum>>8),uchar(sum>>16),uchar(sum>>24)};
}
)
#undef BOTH
static_assert(sizeof(Plane) == 24 && sizeof(Grid) == 264 && sizeof(Counts) == 4);

// A cell that varied in any target is left out of all targets, including the mask comparison.
inline void ignoreChanges(const Grid &g, uint layer, const uchar *ref, const uchar *other, uchar *skip) {
  for (uint j=0; j<g.targets; ++j) {
    Plane p = g.image[j];
    if (!memcmp(ref+p.ref,other+p.ref,g.height*p.row)) continue;
    for (uint y=0; y<g.height; ++y) for (uint x=0; x<g.width; x+=8) {
      ulong at = p.ref+offset(p,x,y);
      if (memcmp(ref+at,other+at,(g.width-x < 8 ? g.width-x : 8)*p.unit))
        skip[tileAt(g.cols,g.rows,x/16,y/16,layer)] |= bit((y%16)/4*2+(x%16)/8);
    }
  }
}
inline char mark(Counts c) {
  return !c.bad ? '.' : c.previous == c.bad ? 'b' : c.zero == c.bad ? '0' : 'x';
}
struct Shape {
  uint mask = 0, written = 0, first = 0;
  bool same = true;
  void add(const Counts *cells) {
    uint m = 0, w = 0;
    for (uint c=0; c<8; ++c) { if (cells[c].bad) m |= bit(c); w += cells[c].written; }
    mask |= m;
    if (w) { if (!written++) first = m; else if (m != first) same = false; }
  }
};

static constexpr char shaders[] = R"metal(
// The offsets are naturally aligned, even when a row ends in a single byte.
uint4 texel(device const uchar *p, uint n) {
  if (n == 1) return uint4(*p,0,0,0);
  if (n == 2) return uint4(*(device const ushort *)p,0,0,0);
  if (n == 4) return uint4(*(device const uint *)p,0,0,0);
  if (n == 8) return uint4(*(device const uint2 *)p,0,0);
  return *(device const uint4 *)p;
}
// One SIMD group per tile. Only a damaged tile needs the third snapshot and counts.
kernel void checkTiles(device const uchar *got [[buffer(0)]], device const uchar *ref [[buffer(1)]],
    device const uchar *prior [[buffer(2)]], constant Grid *grids [[buffer(3)]],
    device const uchar *skip [[buffer(4)]], device uchar *flags [[buffer(5)]],
    device Counts *details [[buffer(6)]], uint3 t [[threadgroup_position_in_grid]],
    uint lane [[thread_index_in_simdgroup]]) {
  constant Grid &g = grids[t.z];
  uint tile = tileAt(g.cols,g.rows,t.x,t.y,t.z), ignore = skip[tile];
  bool changed = false;
  for (uint j=0; j<g.targets; ++j) {
    Plane p = g.image[j];
    for (uint c=0; c<8; ++c) {
      uint x = cellX(t.x,c,lane), y = cellY(t.y,c,lane);
      if (x >= g.width || y >= g.height || (ignore & bit(c))) continue;
      uint i = offset(p,x,y);
      changed |= any(texel(got+p.at+i,p.unit) != texel(ref+p.ref+i,p.unit));
    }
  }
  bool damaged = simd_any(changed);
  if (!lane) flags[tile] = damaged;
  if (!damaged) return;
  for (uint j=0; j<g.targets; ++j) {
    Plane p = g.image[j];
    for (uint c=0; c<8; ++c) {
      uint x = cellX(t.x,c,lane), y = cellY(t.y,c,lane);
      uint v = 0;
      if (x < g.width && y < g.height && !(ignore & bit(c))) {
        uint i = offset(p,x,y);
        uint4 a = texel(got+p.at+i,p.unit), b = texel(ref+p.ref+i,p.unit), d = texel(prior+p.ref+i,p.unit);
        v = sampleCounts(any(a != b),all(a == d),all(a == 0),any(b != d));
      }
      v = simd_sum(v);
      if (!lane) details[(tile*g.targets+j)*8+c] = countsOf(v);
    }
  }
}
vertex float4 corner(uint i [[vertex_id]]) {
  return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1);
}
fragment void discardAll() { discard_fragment(); }
kernel void busy(device uint *data [[buffer(0)]], constant uint &rounds [[buffer(1)]],
                 uint i [[thread_position_in_grid]]) {
  uint x = data[i]+i+1;
  for (uint k=0; k<rounds; ++k) x = (x ^ (x >> 13))*1664525u+1013904223u;
  data[i] = x;
}
)metal";
static constexpr char preamble[] = "#include <metal_stdlib>\nusing namespace metal;\n";
} // namespace repeat
