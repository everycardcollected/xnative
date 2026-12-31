#include <metal_stdlib>
using namespace metal;

struct GpuEnv {
  ulong user, window, views, samplers;
  uint nviews, nsamplers;
  ulong fault;
  uint addr_hi[2];
  ulong reserved;
  uint dispatch[3], tag;
  uint group_base[3], pad1;
};

struct ViewRow {
  ulong read, write;
  uint word1, word3, levels, generation;
};

struct SamplerRow {
  ulong sampler, compare;
  uint generation, pad[3];
};

struct VsOut {
  float4 pos [[position]];
  float2 uv;
};

static inline ulong translate_va(ulong va, constant GpuEnv &env) {
  va &= 0xfffffffffful;
  return va + ((constant ulong *)env.window)[va >> 30];
}

fragment float4 main0(VsOut in [[stage_in]], constant GpuEnv &env [[buffer(0)]]) {
  const device uint *u = (const device uint *)env.user;
  ulong view_va = (ulong(env.addr_hi[0]) << 32) | ulong(u[0]);
  ulong samp_va = (ulong(env.addr_hi[1]) << 32) | ulong(u[1]);
  const device uint *iw = (const device uint *)translate_va(view_va, env);
  const device uint *sw = (const device uint *)translate_va(samp_va, env);

  // Image descriptor words, as in images.metal.
  uint vrow = iw[4] & 0xffffffu;
  const device ViewRow *views = (const device ViewRow *)env.views;
  bool vok = (iw[0] == 0x54230001u && iw[7] == 0xabdcfffeu && iw[6] == ~iw[4] &&
              vrow != 0u && vrow < env.nviews && views[vrow].generation == iw[5]);
  // Also verify RDNA2 T# w1/w2 carry the real texture dimensions (>0)
  uint tw = ((iw[1] >> 30) | ((iw[2] & 0x3fffu) << 2)) + 1u;
  uint th = ((iw[2] >> 14) & 0x3fffu) + 1u;
  if (!vok || tw != 16u || th != 16u) return float4(1.0f, 0.0f, 1.0f, 1.0f);

  // Sampler descriptor words, as in images.metal and exec_metal.m.
  uint srow = sw[0] & 0xffffffu;
  bool sok = (sw[3] == 0x53230001u && sw[1] == ~sw[0] && (sw[0] >> 24) == 0x5eu &&
              sw[2] == 0u && srow != 0u && srow < env.nsamplers);
  if (!sok) return float4(1.0f, 1.0f, 0.0f, 1.0f);

  const device SamplerRow *samps = (const device SamplerRow *)env.samplers;
  texture2d<float> tex = *(const device texture2d<float> *)&views[vrow].read;
  sampler smp = *(const device sampler *)&samps[srow].sampler;
  return tex.sample(smp, clamp(in.uv, 0.0f, 1.0f), level(0.0f));
}
