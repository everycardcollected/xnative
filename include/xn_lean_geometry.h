// Geometry shaders that take a shorter form on the converter route. On by default, each set with a switch to turn it off. gfx_pso.c asks for
// SHADER_OPT_LEAN_GEOMETRY, which is part of the cache key.
#pragma once
#include <stdint.h>
#include <stdlib.h>

// Damaged cars, drawn a second time into a target of four whole numbers (XNATIVE_LEAN_DENTS=0: long form). Their data formats are known only at run
// time; the short form (LEAN_FORMAT, dxil_emit.c) branches to the code of the format at hand instead of working out all of them and choosing. The
// results are the same bits.
static const uint64_t kXnLeanDents[] = {
  0x01db7f4148225f21ull, 0x075aa6514ea9d624ull, 0x07faf062a0ee7d52ull, 0x08bd0803133659e1ull,
  0x0acc08302a540ba2ull, 0x0e5249af1f92e341ull, 0x128004ff3449dce9ull, 0x137a54c79eb475f8ull,
  0x1450033e21827ebbull, 0x1867ed692ec25516ull, 0x1f4effb82ba5c915ull, 0x221cf5ee529dd289ull,
  0x2e71c21ba72a74f9ull, 0x2f2b77d6a0bee468ull, 0x30c91f2b27599168ull, 0x4f76a34fb7b92d74ull,
  0x5498891b65a8fad0ull, 0x58661dff7c7fffc0ull, 0x5ba743ad71975c3dull, 0x616644b9dad8720cull,
  0x64b6497a787f9533ull, 0x67dd5895c8a7d1d1ull, 0x7b470dd3c0323495ull, 0x7e57c8f472d90ef9ull,
  0x8dc268833b799979ull, 0x9cde45928b599bb8ull, 0xa227a2d3824044dcull, 0xa8c955e57a161397ull,
  0xac1746944d099dfdull, 0xafb09c5e6c750b4dull, 0xb65bf8bbf5e6c74aull, 0xbbe258432696b640ull,
  0xbc5e35e93072cd08ull, 0xcb91a580d26235f4ull, 0xd0e1e3c99a8dca2full, 0xd1ad099795d091b2ull,
  0xd732098f8dfad282ull, 0xdaabcf062e02a0f0ull, 0xded15170cb73ea53ull, 0xe47defd81436fe39ull,
  0xf98f126102be177full,
};

// Large meshes with many texture reads per vertex can exceed the converter's live value limit.
// XNATIVE_LARGE_MESH selects none (0), the first list (1 or unset), or both lists (2).
static const uint64_t kXnLargeMesh[] = {
  0x0fcb5d2c8772f0a0ull, 0x1126b59da2f5e6f7ull, 0x1c13486cf71a1129ull, 0x3163469a89e2a62dull,
  0x3f74463075c55b7eull, 0x430a0ad587b05214ull, 0x59b2a224b123e1b2ull, 0x72b57c540dff8961ull,
  0xa4e34cad552189ceull, 0xfcb65d9eac4bbbf3ull,
};
// The other 13: not shown to be equal, so only with 2.
static const uint64_t kXnLargeMeshOpen[] = {
  0x19ade565d7866969ull, 0x23aae3d110f33281ull, 0x2c9665181c9db468ull, 0x2e09bd0f79104921ull,
  0x2fc78d5605c5cc5full, 0x30c74dedf367b429ull, 0x4a13baf28d3b43b1ull, 0x5f4214ef52d1edd8ull,
  0x5fa965e769c67f18ull, 0x7507fd1df8f0634full, 0x8701a0fd721c1d10ull, 0x9356441069f458b4ull,
  0xa90206fbb6a76502ull,
};

// XNATIVE_LEAN_BURNT selects the shorter mesh shader for burnt car bodies.
static const uint64_t kXnLeanBurnt[] = { 0x6d254157e64ac8d3ull, 0xab8996afd7585323ull };

// Vertex programs in the second drawing of cars, step 31. Only their optional versions use the new formats.
static const uint64_t kXnCarFormats[] = {
  0x01db7f4148225f21ull, 0x08bd0803133659e1ull, 0x0e5249af1f92e341ull, 0x128004ff3449dce9ull,
  0x137a54c79eb475f8ull, 0x1867ed692ec25516ull, 0x1f4effb82ba5c915ull, 0x2f2b77d6a0bee468ull,
  0x64b6497a787f9533ull, 0x74513dfbe0ddb931ull, 0x7e57c8f472d90ef9ull, 0xa227a2d3824044dcull,
  0xa8c955e57a161397ull, 0xafb09c5e6c750b4dull, 0xb2c3d6782268d6d4ull, 0xbc5e35e93072cd08ull,
  0xd0e1e3c99a8dca2full, 0xfc4570020db638deull,
};

// The ground's tessellation: sand (9135fce2), its neighbour (307e00ea) and their depth for the sun map (7cd53d31). XNATIVE_QUAD_GROUND=0: long form.
// Fixed exchanges between quad corners keep the compiler from spilling as much data to memory.
static const uint64_t kXnQuadGround[] = { 0x9135fce2105a1803ull, 0x307e00ea660b5084ull, 0x7cd53d31bbda0851ull };

static inline int xnLeanSwitch(const char *name) { const char *t = getenv(name); return !t || !t[0] || atoi(t) != 0; }
static inline int xnLeanIn(const uint64_t *set, unsigned n, uint64_t guest) {
  for (unsigned i = 0; i < n; i++) if (set[i] == guest) return 1;
  return 0;
}
static inline int xnLeanDent(uint64_t guest) { return xnLeanIn(kXnLeanDents, sizeof kXnLeanDents / sizeof *kXnLeanDents, guest) && xnLeanSwitch("XNATIVE_LEAN_DENTS"); }
static inline int xnCarFormats(uint64_t guest) { return xnLeanIn(kXnCarFormats, sizeof kXnCarFormats / sizeof *kXnCarFormats, guest) && xnLeanSwitch("XNATIVE_CAR_FORMATS"); }
static inline int xnLeanBurnt(uint64_t guest) { return xnLeanIn(kXnLeanBurnt, sizeof kXnLeanBurnt / sizeof *kXnLeanBurnt, guest) && xnLeanSwitch("XNATIVE_LEAN_BURNT"); }
enum { XN_CAR_RECORDED = 1, XN_CAR_DENT, XN_CAR_BURNT };
static inline int xnCarFormatKind(uint64_t guest, int mesh) {
  if (mesh) return xnLeanIn(kXnLeanBurnt, sizeof kXnLeanBurnt / sizeof *kXnLeanBurnt, guest) &&
                  xnLeanSwitch("XNATIVE_CAR_FORMATS") ? XN_CAR_BURNT : 0;
  if (xnCarFormats(guest)) return XN_CAR_RECORDED;
  return xnLeanIn(kXnLeanDents, sizeof kXnLeanDents / sizeof *kXnLeanDents, guest) &&
         xnLeanSwitch("XNATIVE_CAR_FORMATS") ? XN_CAR_DENT : 0;
}
static inline int xnQuadGround(uint64_t guest) { return xnLeanIn(kXnQuadGround, sizeof kXnQuadGround / sizeof *kXnQuadGround, guest) && xnLeanSwitch("XNATIVE_QUAD_GROUND"); }
static inline int xnLargeMesh(uint64_t guest) {
  if (xnLeanIn(kXnLargeMesh, sizeof kXnLargeMesh / sizeof *kXnLargeMesh, guest)) return xnLeanSwitch("XNATIVE_LARGE_MESH");
  if (!xnLeanIn(kXnLargeMeshOpen, sizeof kXnLargeMeshOpen / sizeof *kXnLargeMeshOpen, guest)) return 0;
  const char *t = getenv("XNATIVE_LARGE_MESH"); return t && atoi(t) == 2;
}
