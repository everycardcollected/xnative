// Metal implementation of the fixture traversal; mirrors bvh_ref.c operation by operation.
#include <metal_stdlib>
using namespace metal;

constant uint MODE [[function_constant(0)]];       // 0 model, 1 conservative
constant uint RING [[function_constant(1)]];       // 4..16, power of two
constant uint NONE = 0xffffffffu, PMASK = 0x1fffffffu;
struct Ray { packed_float3 o; float tmax; packed_float3 d; uint mask; packed_float3 inv; int cull; };
struct Hit { float t; uint inst, leaf, steps; };
struct Args { uint tlas, count; };

static float Z(float f) { uint u = as_type<uint>(f); return (u & 0x7f800000u) ? f : as_type<float>(u & 0x80000000u); }
static float mulz(float a, float b) { return Z(Z(a) * Z(b)); }
static float subz(float a, float b) { return Z(Z(a) - Z(b)); }
static float addz(float a, float b) { return Z(Z(a) + Z(b)); }

static float scale_for(float m) {
    uint e = as_type<uint>(m) >> 23 & 255; return (e == 0 || e > 253) ? 1.0f : as_type<float>((254 - e) << 23);
}
static bool top_left(float2 p, float2 q, bool neg) {
    float dx = subz(q.x, p.x), dy = subz(q.y, p.y); if (neg) { dx = -dx; dy = -dy; }
    return dy < 0 || (dy == 0 && dx < 0);
}
static uint4 isect_tri(device const uint *n, uint type, float3 o, float3 d) {
    const uint3 pick[4] = { uint3(0, 1, 2), uint3(1, 3, 2), uint3(2, 3, 4), uint3(2, 4, 0) };
    uint4 miss(as_type<uint>(INFINITY), as_type<uint>(1.0f), 0, 0);
    float3 a = fabs(d); uint kz = (a.z >= a.x && a.z >= a.y) ? 2 : (a.y >= a.x ? 1 : 0), kx = (kz + 1) % 3, ky = (kx + 1) % 3;
    if (d[kz] < 0) { uint t = kx; kx = ky; ky = t; }
    float iz = Z(1 / d[kz]), sx = mulz(d[kx], iz), sy = mulz(d[ky], iz); float3 p[3];
    for (uint i = 0; i < 3; i++) {
        uint j = pick[type][i] * 3; float3 v(as_type<float>(n[j]), as_type<float>(n[j + 1]), as_type<float>(n[j + 2]));
        float z = subz(v[kz], o[kz]);
        p[i] = float3(subz(subz(v[kx], o[kx]), mulz(sx, z)), subz(subz(v[ky], o[ky]), mulz(sy, z)), mulz(z, iz));
    }
    if (MODE == 1) {
        float m = 0; for (uint i = 0; i < 3; i++) m = fmax(m, fmax(fabs(p[i].x), fabs(p[i].y)));
        float s = scale_for(m); for (uint i = 0; i < 3; i++) { p[i].x = mulz(p[i].x, s); p[i].y = mulz(p[i].y, s); }
    }
    float3 e;
    for (uint i = 0; i < 3; i++) { float3 q = p[(i + 1) % 3], r = p[(i + 2) % 3]; e[i] = subz(mulz(q.x, r.y), mulz(q.y, r.x)); }
    bool neg = any(e < 0), pos = any(e > 0); float det = addz(addz(e.x, e.y), e.z);
    if ((neg && pos) || det == 0) return miss;
    if (MODE == 0) for (uint i = 0; i < 3; i++)
        if (e[i] == 0 && !top_left(p[(i + 1) % 3].xy, p[(i + 2) % 3].xy, det < 0)) return miss;
    float t = addz(addz(mulz(e.x, p[0].z), mulz(e.y, p[1].z)), mulz(e.z, p[2].z));
    return as_type<uint4>(float4(t, det, e.y, e.z));
}
static uint4 isect_box(device const uint *n, bool wide, float tmax, float3 o, float3 inv, bool sorted) {
    uint4 r(NONE); float key[4]; uint count = 0;
    for (uint i = 0; i < 4; i++) {
        if (n[i] == NONE) { if (!sorted) count++; continue; }
        float3 lo, hi;
        if (wide) { uint j = 4 + i * 6; lo = float3(as_type<float>(n[j]), as_type<float>(n[j + 1]), as_type<float>(n[j + 2])); hi = float3(as_type<float>(n[j + 3]), as_type<float>(n[j + 4]), as_type<float>(n[j + 5])); }
        else { uint j = 4 + i * 3; half2 a = as_type<half2>(n[j]), b = as_type<half2>(n[j + 1]), c = as_type<half2>(n[j + 2]); lo = float3(a.x, a.y, b.x); hi = float3(b.y, c.x, c.y); }
        float in = 0, ex = INFINITY;
        for (uint k = 0; k < 3; k++) {
            float a = mulz(subz(lo[k], o[k]), inv[k]), c = mulz(subz(hi[k], o[k]), inv[k]);
            in = fmax(in, fmin(a, c)); ex = fmin(ex, fmax(a, c));
        }
        if (MODE == 1) { in = mulz(in, 1 - 0x1p-22f); ex = mulz(ex, 1 + 0x1p-22f); }
        bool hit = in <= ex && in <= tmax;
        if (!sorted) { r[count++] = hit ? n[i] : NONE; continue; }
        if (!hit) continue;
        uint j = count++; while (j > 0 && key[j - 1] > in) { key[j] = key[j - 1]; r[j] = r[j - 1]; j--; }
        key[j] = in; r[j] = n[i];
    }
    return r;
}
static uint4 isect(device const uint *st, uint ptr, float tmax, float3 o, float3 d, float3 inv, bool sorted) {
    device const uint *n = st + (ptr >> 3) * 16; uint type = ptr & 7;
    if (type < 4) return isect_tri(n, type, o, d);
    if (type < 6) return isect_box(n, type == 5, tmax, o, inv, sorted);
    return uint4(NONE);
}
static Hit trace(device const uint *mem, uint tlas, Ray r) {
    Hit h = { r.tmax, NONE, NONE, 0 }; device const uint *top = mem + tlas / 4, *st = top;
    uint stack[16], sp = 0, lo = 0, base_sp = 0, inst = 0, cur = top[12], last = cur;
    bool in_blas = false, tlost = false, blost = false; float3 o = r.o, d = r.d, inv = r.inv;
    for (; h.steps < 65535; h.steps++) {
        uint type = cur & 7, nextp = NONE; uint4 x = isect(st, cur, h.t, o, d, inv, true);
        device const uint *n = st + (cur >> 3) * 16;
        if (type == 4 || type == 5) {
            uint4 k = select((x & PMASK) | ((x >> 2 & 1) << 31) | uint4(0, 1, 2, 3) << 29, uint4(NONE), x == NONE);
            for (uint i = 1; i < 4; i++) { uint v = k[i], j = i; while (j > 0 && k[j - 1] > v) { k[j] = k[j - 1]; j--; } k[j] = v; }
            uint from = 0;
            if (last != cur) { from = 4; for (uint i = 0; i < 4; i++) if (k[i] != NONE && (k[i] & PMASK) == last) { from = i + 1; break; } }
            last = cur;
            if (from < 4 && k[from] != NONE) {
                nextp = k[from] & PMASK; if (nextp & 4) last = nextp;
                for (uint i = 3; i > from; i--) if (k[i] != NONE) {
                    stack[sp++ & (RING - 1)] = k[i] & PMASK;
                    if (sp - lo > RING) { lo = sp - RING; tlost = true; if (in_blas && lo > base_sp) blost = true; }
                }
            }
        } else if (type == 6) {
            if ((n[12] & r.mask << 24) && (n[14] & 0x3fffffffu) != 0x3fffffffu) {
                inst = cur; base_sp = sp; in_blas = true; blost = false;
                float3 t(as_type<float>(n[16]), as_type<float>(n[17]), as_type<float>(n[18])), oo, dd;
                for (uint i = 0; i < 3; i++) {
                    if (n[14] >> 31) { oo[i] = o[i] + t[i]; dd[i] = d[i]; }
                    else {
                        float3 m(as_type<float>(n[19 + i * 3]), as_type<float>(n[20 + i * 3]), as_type<float>(n[21 + i * 3]));
                        oo[i] = fma(m.z, o.z, fma(m.y, o.y, m.x * o.x)) + t[i]; dd[i] = fma(m.z, d.z, fma(m.y, d.y, m.x * d.x));
                    }
                }
                o = oo; d = dd; inv = 1.0f / dd; st = mem + n[15] * 64; nextp = last = n[14] & 0x3fffffffu;
            }
        } else if (type < 4) {
            float den = as_type<float>(x.y), t = as_type<float>(x.x) / den; int s = den < 0 ? -1 : 1;
            if (t >= 0 && t < h.t && s * r.cull >= 0) { h.t = t; h.inst = inst; h.leaf = cur; }
            if (type == 0 && (n[12] & 128)) nextp = cur | 1;
        }
        while (nextp == NONE) {
            if (sp > lo && !(in_blas && sp == base_sp)) { nextp = stack[--sp & (RING - 1)]; if (nextp & 4) last = nextp; break; }
            if (in_blas && !blost) { in_blas = false; st = top; last = inst; o = r.o; d = r.d; inv = r.inv; continue; }
            if (!in_blas && !tlost) return h;
            nextp = st[(last >> 3) - (st[13] >> 6) + (st[14] >> 2)];
            if (int(nextp) < 1) {
                if (!in_blas) return h;
                in_blas = false; st = top; last = inst; o = r.o; d = r.d; inv = r.inv;
                nextp = top[(inst >> 3) * 16 + 29]; if (int(nextp) < 1) return h;
            }
        }
        cur = nextp;
    }
    return h;
}
kernel void trace_rays(device const uint *mem [[buffer(0)]], device const Ray *rays [[buffer(1)]],
                       device Hit *hits [[buffer(2)]], constant Args &a [[buffer(3)]], uint id [[thread_position_in_grid]]) {
    hits[id] = trace(mem, a.tlas, rays[id]);
}
// One node intersection per case: mem holds the node, rays the operands; mask = pointer, cull = sort.
kernel void intersect_cases(device const uint *mem [[buffer(0)]], device const Ray *rays [[buffer(1)]],
                            device uint4 *out [[buffer(2)]], constant Args &a [[buffer(3)]], uint id [[thread_position_in_grid]]) {
    Ray r = rays[id]; out[id] = isect(mem, r.mask, r.tmax, r.o, r.d, r.inv, r.cull != 0);
}
