// Builds a two-level structure from a procedural height field, and generates rays.
#include "bvh_fixture.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct { float lo[3], hi[3]; } Box;

static float height(float x, float y, float n) {
    float a = x * 12.0f / n, b = y * 12.0f / n;
    return 0.6f * sinf(a) * cosf(b) + 0.15f * sinf(3.1f * a + 1.7f * b);
}
static void vertex(uint32_t n, uint32_t x, uint32_t y, float v[3]) {
    v[0] = (float)x * 8.0f / n - 4.0f; v[1] = (float)y * 8.0f / n - 4.0f; v[2] = height(x, y, n);
}
static Box box_empty(void) { return (Box){ { 1e30f, 1e30f, 1e30f }, { -1e30f, -1e30f, -1e30f } }; }
static void grow(Box *b, const Box *c) {
    for (int k = 0; k < 3; k++) { b->lo[k] = fminf(b->lo[k], c->lo[k]); b->hi[k] = fmaxf(b->hi[k], c->hi[k]); }
}
static void pad(Box *b) {
    for (int k = 0; k < 3; k++) { float e = 1e-4f * (1 + fabsf(b->lo[k]) + fabsf(b->hi[k])); b->lo[k] -= e; b->hi[k] += e; }
}
static uint16_t half_dir(float f, int up) {            // f16 rounded outward
    _Float16 h = (_Float16)f; uint16_t u; memcpy(&u, &h, 2);
    if (up ? (float)h < f : (float)h > f) u += ((u & 0x8000) ? !up : up) ? 1 : -1;
    return u;
}
typedef struct { uint32_t *w; uint32_t next, *parent; } Out;      // next: free unit index within the structure
static uint32_t alloc(Out *o, uint32_t units) { uint32_t n = o->next; o->next += units; return n; }

static void put_box32(uint32_t *n, const uint32_t c[4], const Box b[4]) {
    for (int i = 0; i < 4; i++) {
        n[i] = c[i];
        for (int k = 0; k < 3; k++) { n[4 + i * 6 + k] = asu(b[i].lo[k]); n[4 + i * 6 + 3 + k] = asu(b[i].hi[k]); }
    }
}
static void put_box16(uint32_t *n, const uint32_t c[4], const Box b[4]) {
    uint16_t *h = (uint16_t *)(n + 4);
    for (int i = 0; i < 4; i++) {
        n[i] = c[i];
        for (int k = 0; k < 3; k++) { h[i * 6 + k] = half_dir(b[i].lo[k], 0); h[i * 6 + 3 + k] = half_dir(b[i].hi[k], 1); }
    }
}
// Quadtree over n x n quads (n a power of two).
static uint32_t quad_tree(Out *o, uint32_t n, uint32_t x, uint32_t y, uint32_t s, uint32_t par, Box *out) {
    if (s == 1) {
        uint32_t u = alloc(o, 1), *w = o->w + u * 16; float v[4][3];
        vertex(n, x, y, v[0]); vertex(n, x + 1, y, v[1]); vertex(n, x, y + 1, v[2]); vertex(n, x + 1, y + 1, v[3]);
        *out = box_empty();
        for (int i = 0; i < 4; i++) { memcpy(w + i * 3, v[i], 12); Box p; memcpy(p.lo, v[i], 12); memcpy(p.hi, v[i], 12); grow(out, &p); }
        w[L_FLAGS] = L_PAIR; w[13] = (y * n + x) * 2; w[14] = w[13] + 1; w[15] = 0;
        pad(out); o->parent[u] = par; return u << 3 | T_TRI0;
    }
    bool wide = s > 4;
    uint32_t u = alloc(o, wide ? 2 : 1), ptr = u << 3 | (wide ? T_BOX32 : T_BOX16), c[4]; Box b[4];
    uint32_t h = s / 2;
    for (int i = 0; i < 4; i++) c[i] = quad_tree(o, n, x + (i & 1) * h, y + (i >> 1) * h, h, ptr, &b[i]);
    (wide ? put_box32 : put_box16)(o->w + u * 16, c, b);
    *out = box_empty(); for (int i = 0; i < 4; i++) grow(out, &b[i]);
    o->parent[u] = par; return ptr;
}
static uint32_t finish(Out *o, uint32_t root) {        // writes header and parent table, returns bytes
    o->w[H_ROOT] = root; o->w[H_NODES] = 128; o->w[H_PARENTS] = o->next * 64;
    for (uint32_t i = 2; i < o->next; i++) o->w[o->next * 16 + i - 2] = o->parent[i];
    return (o->next * 64 + (o->next - 2) * 4 + 255) & ~255u;
}
static void world_of(uint32_t i, uint32_t side, float m[9], float t[3]) {   // object->world rotation, translation
    uint32_t x = i % side, y = i / side; float a = (i & 1) ? 0 : 0.37f * (float)i, c = cosf(a), s = sinf(a);
    float q[9] = { c, -s, 0, s, c, 0, 0, 0, 1 }; memcpy(m, q, 36);
    t[0] = ((float)x - 0.5f * (side - 1)) * 9; t[1] = ((float)y - 0.5f * (side - 1)) * 9; t[2] = (float)(i % 5) * 0.7f;
}
static uint32_t inst_tree(Out *o, uint32_t base, uint32_t blas_root, const Box *bb, uint32_t side,
                          uint32_t x, uint32_t y, uint32_t s, uint32_t par, Box *out) {
    if (s == 1) {
        uint32_t i = y * side + x, u = alloc(o, 2), *w = o->w + u * 16; float m[9], t[3]; world_of(i, side, m, t);
        w[I_MASK] = ((i % 3 == 0) ? 0x02u : 0x01u) << 24 | i; w[I_META] = i;
        w[I_ROOT] = blas_root | ((i & 1) ? I_NO_LINEAR : 0); w[I_BASE] = base >> 8;
        for (int r = 0; r < 3; r++) {                  // inverse of a rotation is its transpose
            float q = 0; for (int k = 0; k < 3; k++) { q -= m[k * 3 + r] * t[k]; w[I_M + r * 3 + k] = asu(m[k * 3 + r]); }
            w[I_T + r] = asu(q);
        }
        w[I_PARENT] = par; *out = box_empty();
        for (int c = 0; c < 8; c++) {
            float p[3] = { c & 1 ? bb->hi[0] : bb->lo[0], c & 2 ? bb->hi[1] : bb->lo[1], c & 4 ? bb->hi[2] : bb->lo[2] }; Box q;
            for (int r = 0; r < 3; r++) q.lo[r] = q.hi[r] = m[r * 3] * p[0] + m[r * 3 + 1] * p[1] + m[r * 3 + 2] * p[2] + t[r];
            grow(out, &q);
        }
        pad(out); o->parent[u] = o->parent[u + 1] = par; return u << 3 | T_INST;
    }
    uint32_t u = alloc(o, 2), ptr = u << 3 | T_BOX32, c[4], h = s / 2; Box b[4];
    for (int i = 0; i < 4; i++) c[i] = inst_tree(o, base, blas_root, bb, side, x + (i & 1) * h, y + (i >> 1) * h, h, ptr, &b[i]);
    put_box32(o->w + u * 16, c, b); *out = box_empty(); for (int i = 0; i < 4; i++) grow(out, &b[i]);
    o->parent[u] = par; return ptr;
}
Scene scene_build(uint32_t n, uint32_t side) {
    size_t cap = (size_t)n * n * 64 * 4 + (size_t)side * side * 1024 + 65536;
    Scene s = { calloc(1, cap), 0, 0, side * side, n };
    uint32_t *par = calloc(cap / 64, 4); Box bb;
    uint32_t base = 256;                                // offset 0 is left unused so a zero base is never valid
    Out o = { s.w + base / 4, 2, par };
    uint32_t root = quad_tree(&o, n, 0, 0, n, 0, &bb), len = finish(&o, root);
    s.tlas = base + len; memset(par, 0, cap / 64 * 4);
    Out q = { s.w + s.tlas / 4, 2, par }; Box all;
    uint32_t r = inst_tree(&q, base, root, &bb, side, 0, 0, side, 0, &all);
    s.bytes = (s.tlas + finish(&q, r) + 16383) & ~(size_t)16383;
    if (s.bytes > cap) abort();
    free(par); return s;
}
void scene_free(Scene *s) { free(s->w); s->w = NULL; }
uint32_t scene_tri_count(const Scene *s) { return s->meshn * s->meshn * 2; }
bool scene_tri(const Scene *s, uint32_t inst, uint32_t tri, float v[3][3]) {
    (void)inst; uint32_t q = tri / 2, x = q % s->meshn, y = q / s->meshn, n = s->meshn;
    if (tri & 1) { vertex(n, x + 1, y, v[0]); vertex(n, x + 1, y + 1, v[1]); vertex(n, x, y + 1, v[2]); }
    else { vertex(n, x, y, v[0]); vertex(n, x + 1, y, v[1]); vertex(n, x, y + 1, v[2]); }
    return true;
}
Ray ray_make(float ox, float oy, float oz, float dx, float dy, float dz, float tmax) {
    Ray r = { { ox, oy, oz }, tmax, { dx, dy, dz }, 0xff, { 1 / dx, 1 / dy, 1 / dz }, 0 }; return r;
}
void rays_coherent(Ray *r, uint32_t n, uint32_t width) {
    uint32_t rows = n / width;
    for (uint32_t i = 0; i < n; i++) {
        float x = ((float)(i % width) + 0.5f) / width * 2 - 1, y = ((float)(i / width) + 0.5f) / rows * 2 - 1;
        r[i] = ray_make(0.137f, -60.2f, 30.4f, x * 0.8f, 1.0f, y * 0.5f - 0.5f, 1e30f);
        r[i].mask = (i % 7 == 0) ? 1 : 3;
    }
}
static uint64_t next(uint64_t *s) { uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x; }
static float uni(uint64_t *s) { return (float)(next(s) >> 40) * 0x1p-23f - 1; }
void rays_incoherent(Ray *r, uint32_t n, uint64_t seed) {   // random origins above the field, aimed at random points in it
    for (uint32_t i = 0; i < n; i++) {
        float o[3] = { uni(&seed) * 22, uni(&seed) * 22, uni(&seed) * 3 + 5 };
        float t[3] = { uni(&seed) * 22, uni(&seed) * 22, uni(&seed) + 1 };
        r[i] = ray_make(o[0], o[1], o[2], t[0] - o[0], t[1] - o[1], t[2] - o[2], 1e30f);
        r[i].mask = 3;
    }
}
