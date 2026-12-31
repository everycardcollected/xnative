// C reference: one-node intersection and traversal. The hardware's box rounding, equal-distance order and numerator bits are not measured; MODE_MODEL
// is a model with parameters that reproduces two known counterexamples, not a claim about the hardware.
#include "bvh_fixture.h"
#include <math.h>
#include <string.h>

float ref_ftz(float f) { uint32_t u = asu(f); return (u & 0x7f800000u) ? f : asf(u & 0x80000000u); }
#define Z ref_ftz
static float mul(float a, float b) { return Z(Z(a) * Z(b)); }
static float sub(float a, float b) { return Z(Z(a) - Z(b)); }
static float add(float a, float b) { return Z(Z(a) + Z(b)); }
static float lo2(float a, float b) { return fminf(a, b); }
static float hi2(float a, float b) { return fmaxf(a, b); }

// Power-of-two scale that brings m into [1,2); exact on every normal value it is applied to.
static float scale_for(float m) {
    uint32_t e = asu(m) >> 23 & 255; if (e == 0 || e > 253) return 1;
    return asf((254 - e) << 23);
}
static bool top_left(float px, float py, float qx, float qy, bool neg) {
    float dx = sub(qx, px), dy = sub(qy, py); if (neg) { dx = -dx; dy = -dy; }
    return dy < 0 || (dy == 0 && dx < 0);
}
void ref_tri(const float v[3][3], const float o[3], const float d[3], int mode, uint32_t out[4]) {
    out[0] = asu(INFINITY); out[1] = asu(1.0f); out[2] = out[3] = 0;
    float ax = fabsf(d[0]), ay = fabsf(d[1]), az = fabsf(d[2]);
    int kz = (az >= ax && az >= ay) ? 2 : (ay >= ax ? 1 : 0), kx = (kz + 1) % 3, ky = (kx + 1) % 3;
    if (d[kz] < 0) { int t = kx; kx = ky; ky = t; }
    float iz = Z(1 / d[kz]), sx = mul(d[kx], iz), sy = mul(d[ky], iz), p[3][3];
    for (int i = 0; i < 3; i++) {
        float z = sub(v[i][kz], o[kz]);
        p[i][0] = sub(sub(v[i][kx], o[kx]), mul(sx, z)); p[i][1] = sub(sub(v[i][ky], o[ky]), mul(sy, z)); p[i][2] = mul(z, iz);
    }
    if (mode == MODE_CONSERVATIVE) {
        float m = 0; for (int i = 0; i < 3; i++) m = hi2(m, hi2(fabsf(p[i][0]), fabsf(p[i][1])));
        float s = scale_for(m); for (int i = 0; i < 3; i++) { p[i][0] = mul(p[i][0], s); p[i][1] = mul(p[i][1], s); }
    }
    float e[3];
    for (int i = 0; i < 3; i++) { const float *a = p[(i + 1) % 3], *b = p[(i + 2) % 3]; e[i] = sub(mul(a[0], b[1]), mul(a[1], b[0])); }
    bool neg = e[0] < 0 || e[1] < 0 || e[2] < 0, pos = e[0] > 0 || e[1] > 0 || e[2] > 0;
    float det = add(add(e[0], e[1]), e[2]);
    if ((neg && pos) || det == 0) return;
    if (mode == MODE_MODEL)
        for (int i = 0; i < 3; i++) if (e[i] == 0) {
            const float *a = p[(i + 1) % 3], *b = p[(i + 2) % 3]; if (!top_left(a[0], a[1], b[0], b[1], det < 0)) return;
        }
    float t = add(add(mul(e[0], p[0][2]), mul(e[1], p[1][2])), mul(e[2], p[2][2]));
    out[0] = asu(t); out[1] = asu(det); out[2] = asu(e[1]); out[3] = asu(e[2]);
}
IsectOut ref_intersect(const uint32_t *base, uint32_t ptr, float tmax, const float o[3], const float d[3],
                       const float inv[3], bool sort, int mode) {
    const uint32_t *n = base + (size_t)(ptr >> 3) * 16; uint32_t type = ptr & 7;
    IsectOut r = { { PTR_NONE, PTR_NONE, PTR_NONE, PTR_NONE } };
    if (type <= T_TRI3) {
        static const uint8_t pick[4][3] = { { 0, 1, 2 }, { 1, 3, 2 }, { 2, 3, 4 }, { 2, 4, 0 } };
        float v[3][3]; for (int i = 0; i < 3; i++) memcpy(v[i], n + pick[type][i] * 3, 12);
        ref_tri(v, o, d, mode, r.w);
    } else if (type == T_BOX16 || type == T_BOX32) {
        float key[4] = { INFINITY, INFINITY, INFINITY, INFINITY };
        int count = 0;
        for (int i = 0; i < 4; i++) {
            if (n[i] == PTR_NONE) { if (!sort) count++; continue; }
            float b[6];
            for (int k = 0; k < 6; k++) {
                if (type == T_BOX32) b[k] = asf(n[4 + i * 6 + k]);
                else { uint16_t u; memcpy(&u, (const char *)(n + 4) + (i * 6 + k) * 2, 2); _Float16 h; memcpy(&h, &u, 2); b[k] = (float)h; }
            }
            float in = 0, ex = INFINITY;
            for (int k = 0; k < 3; k++) {
                float a = mul(sub(b[k], o[k]), inv[k]), c = mul(sub(b[k + 3], o[k]), inv[k]);
                in = hi2(in, lo2(a, c)); ex = lo2(ex, hi2(a, c));
            }
            // The entry is also the sort key: restart needs an order that does not change when tmax shrinks.
            if (mode == MODE_CONSERVATIVE) { in = mul(in, 1 - 0x1p-22f); ex = mul(ex, 1 + 0x1p-22f); }
            bool hit = in <= ex && in <= tmax;
            if (!sort) { r.w[count++] = hit ? n[i] : PTR_NONE; continue; }
            if (!hit) continue;
            int j = count++; while (j > 0 && key[j - 1] > in) { key[j] = key[j - 1]; r.w[j] = r.w[j - 1]; j--; }
            key[j] = in; r.w[j] = n[i];
        }
    }
    return r;                                          // types 6 and 7 yield four invalid pointers
}

static uint32_t parent_of(const uint32_t *st, uint32_t ptr) {
    return st[(ptr >> 3) - (st[H_NODES] >> 6) + (st[H_PARENTS] >> 2)];
}
Hit ref_trace(const uint32_t *mem, uint32_t tlas, const Ray *r, int mode, uint32_t ring, uint32_t *restarts) {
    Hit h = { r->tmax, PTR_NONE, PTR_NONE, 0 };
    const uint32_t *top = mem + tlas / 4, *st = top;
    uint32_t stack[16], sp = 0, lo = 0, base_sp = 0, inst = 0, cur = top[H_ROOT], last = cur;
    bool in_blas = false, tlost = false, blost = false;
    float o[3], d[3], inv[3]; memcpy(o, r->o, 12); memcpy(d, r->d, 12); memcpy(inv, r->inv, 12);
    for (; h.steps < 65535; h.steps++) {
        uint32_t type = cur & 7, nextp = PTR_NONE;
        IsectOut x = ref_intersect(st, cur, h.t, o, d, inv, true, mode);
        const uint32_t *n = st + (size_t)(cur >> 3) * 16;
        if (type == T_BOX16 || type == T_BOX32) {
            uint32_t k[4];
            for (uint32_t i = 0; i < 4; i++) k[i] = x.w[i] == PTR_NONE ? PTR_NONE : (x.w[i] & PTR_MASK) | ((x.w[i] >> 2 & 1) << 31) | i << 29;
            for (int i = 1; i < 4; i++) { uint32_t v = k[i]; int j = i; while (j > 0 && k[j - 1] > v) { k[j] = k[j - 1]; j--; } k[j] = v; }
            uint32_t from = 0;
            if (last != cur) { from = 4; for (uint32_t i = 0; i < 4; i++) if (k[i] != PTR_NONE && (k[i] & PTR_MASK) == last) { from = i + 1; break; } }
            last = cur;
            if (from < 4 && k[from] != PTR_NONE) {
                nextp = k[from] & PTR_MASK; if (nextp & 4) last = nextp;
                for (uint32_t i = 3; i > from; i--) if (k[i] != PTR_NONE) {
                    stack[sp++ % ring] = k[i] & PTR_MASK;
                    if (sp - lo > ring) { lo = sp - ring; tlost = true; if (in_blas && lo > base_sp) blost = true; }
                }
            }
        } else if (type == T_INST) {
            if ((n[I_MASK] & r->mask << 24) && (n[I_ROOT] & I_ROOT_MASK) != I_ROOT_MASK) {
                inst = cur; base_sp = sp; in_blas = true; blost = false;
                float t[3], m[9]; memcpy(t, n + I_T, 12); memcpy(m, n + I_M, 36);
                float oo[3], dd[3];
                for (int i = 0; i < 3; i++) {
                    if (n[I_ROOT] & I_NO_LINEAR) { oo[i] = o[i] + t[i]; dd[i] = d[i]; }
                    else {
                        oo[i] = fmaf(m[i * 3 + 2], o[2], fmaf(m[i * 3 + 1], o[1], m[i * 3] * o[0])) + t[i];
                        dd[i] = fmaf(m[i * 3 + 2], d[2], fmaf(m[i * 3 + 1], d[1], m[i * 3] * d[0]));
                    }
                }
                for (int i = 0; i < 3; i++) { o[i] = oo[i]; d[i] = dd[i]; inv[i] = 1.0f / dd[i]; }
                st = mem + (size_t)n[I_BASE] * 64; nextp = last = n[I_ROOT] & I_ROOT_MASK;
            }
        } else if (type <= T_TRI3) {
            float den = asf(x.w[1]), t = asf(x.w[0]) / den; int s = den < 0 ? -1 : 1;
            if (t >= 0 && t < h.t && s * r->cull >= 0) { h.t = t; h.inst = inst; h.leaf = cur; }
            if (type == T_TRI0 && (n[L_FLAGS] & L_PAIR)) nextp = cur | 1;
        }
        while (nextp == PTR_NONE) {                    // pop, leave the instance, or restart from the parent table
            if (sp > lo && !(in_blas && sp == base_sp)) {
                nextp = stack[--sp % ring]; if (nextp & 4) last = nextp; break;
            }
            if (in_blas && !blost) {
                in_blas = false; st = top; last = inst; memcpy(o, r->o, 12); memcpy(d, r->d, 12); memcpy(inv, r->inv, 12); continue;
            }
            if (!in_blas && !tlost) return h;
            if (restarts) ++*restarts;
            nextp = parent_of(st, last);
            if ((int32_t)nextp < 1) {
                if (!in_blas) return h;
                in_blas = false; st = top; last = inst; memcpy(o, r->o, 12); memcpy(d, r->d, 12); memcpy(inv, r->inv, 12);
                nextp = top[(size_t)(inst >> 3) * 16 + I_PARENT];
                if ((int32_t)nextp < 1) return h;
            }
        }
        cur = nextp;
    }
    return h;
}
