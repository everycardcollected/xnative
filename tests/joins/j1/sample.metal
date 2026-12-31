#include <metal_stdlib>
using namespace metal;

// The leading fields of gpuEnv and gpuViewRow, at buffer 0 and env.views.
struct Env {
    ulong user, window, views;
};
struct View {
    texture2d<float> read;
    ulong write;
    uint word1, word3, levels, generation;
};
struct Args {
    ulong out;
    uint row, width, height, pad;
};

kernel void read_twin(constant Env &env [[buffer(0)]], uint2 xy [[thread_position_in_grid]]) {
    const device Args &args = *(const device Args *)env.user;
    if (xy.x >= args.width || xy.y >= args.height) return;
    const device View &view = ((const device View *)env.views)[args.row];
    constexpr sampler nearest(coord::pixel, address::clamp_to_edge, filter::nearest);
    uint4 rgba = uint4(round(view.read.sample(nearest, float2(xy) + 0.5f, level(0.0f)) * 255.0f));
    const device ulong *window = (const device ulong *)env.window;
    device uint *out = (device uint *)(args.out + window[args.out >> 30]);
    out[xy.y * args.width + xy.x] = rgba.x | rgba.y << 8 | rgba.z << 16 | rgba.w << 24;
}
