// exec_p2_tiled_core.h: threadgroup tiles for the present2 FG guard (fg_guard_tiled / fg_guard_comp_tiled). One source
// for MSL and C++, like exec_fg_guard_core.h: no preprocessor lines, no string or character literals inside XN_FG_CORE(...).
// tests/unit/test_p2_tiled_math.cpp compiles it as C++ with threadgroup defined empty.
// fg_guard_px reads prev / curr at fixed offsets around its pixel p (a, b and the 3x3 clamp: 20 texel reads per pixel) and at
// motion-dependent places (the motion-compensated endpoints and their 3x3 boxes). A 16x16 threadgroup loads the 18x18 window around its
// block (one-texel halo, coordinates clamped into the image) of each once; reads inside the window come from threadgroup memory, the
// others from the texture.
// Bit-exact: a tile entry is the float3 the texture read returned for that texel, stored and loaded unchanged, and fg_guard_px only reads
// in-image texels and only uses .xyz (fg_c3), so the tile's .w = 0 is never seen. 'generated' stays a texture: the guard reads it once
// per pixel.
#ifndef XN_FG_CORE
#error "include exec_p2_tiled_core.h through exec_fg.inc (MSL) or the CPU shim"
#endif
XN_FG_CORE(
/* The window: the 16x16 block plus a one-texel halo, 18 x 18 = 324 texels, three floats (rgb) each = 972 floats,
   row-major with 18 entries per row. */
template<typename T> struct FgTile {
  T tex;
  threadgroup const float *s;
  int2 org;  /* image position of tile entry (0, 0) = the block origin - 1 */
  uint get_width() const { return tex.get_width(); }
  uint get_height() const { return tex.get_height(); }
  float4 read(uint2 q) const {
    uint2 i = uint2(int2(q) - org);  /* left / above the window wraps to a large value */
    if (i.x < 18u && i.y < 18u) {
      uint k = (i.y * 18u + i.x) * 3u;
      return float4(s[k], s[k + 1u], s[k + 2u], 0.0f);
    }
    return tex.read(q);
  }
};

/* Thread li of n (n = threads in the group) loads entries li, li + n, ... of the window at org. */
template<typename T> inline void fg_tile_load(T tex, threadgroup float *s, int2 org, uint li, uint n) {
  int2 end = int2(int(tex.get_width()) - 1, int(tex.get_height()) - 1);
  for (uint i = li; i < 324u; i += n) {
    int2 q = clamp(org + int2(int(i % 18u), int(i / 18u)), int2(0), end);
    float3 c = fg_c3(tex.read(uint2(q)));
    s[i * 3u] = c.x;
    s[i * 3u + 1u] = c.y;
    s[i * 3u + 2u] = c.z;
  }
}
)
