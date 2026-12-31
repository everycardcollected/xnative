#include "bvh_cases.h"
#include <math.h>
#include <string.h>
static void tri(uint32_t *m, uint32_t u, const float *v, int n) { memcpy(m + u * 16, v, (size_t)n * 12); }
static void box32(uint32_t *m, uint32_t u, int i, uint32_t child, const float b[6]) { m[u * 16 + i] = child; memcpy(m + u * 16 + 4 + i * 6, b, 24); }
static void box16(uint32_t *m, uint32_t u, int i, uint32_t child, const float b[6]) {
    _Float16 h[6]; for (int k = 0; k < 6; k++) h[k] = (_Float16)b[k];
    m[u * 16 + i] = child; memcpy((char *)(m + u * 16 + 4) + i * 12, h, 12);
}
static Case *add(Case *c, uint32_t *n, const char *name, uint32_t ptr, const float o[3], const float d[3], float tmax, int hm, int hc) {
    Case *k = &c[(*n)++]; memset(k, 0, sizeof *k); k->name = name; k->ptr = ptr; k->sort = 1; k->tmax = tmax;
    memcpy(k->o, o, 12); memcpy(k->d, d, 12); for (int i = 0; i < 3; i++) k->inv[i] = 1 / d[i];
    k->hit_model = hm; k->hit_cons = hc; return k;
}
uint32_t cases_build(uint32_t *m, Case *c) {
    uint32_t n = 0; memset(m, 0xff, 64 * CASE_UNITS);
    const float O[3] = { 0, 0, 0 }, Zp[3] = { 0, 0, 1 };
    // The box is touched at exactly t = 1; the Y exit rounds to just below 1.
    const float bx[6] = { 1, 0, -1, 2, 41, 1 }, bd[3] = { 1, 41, 0 };
    box32(m, 2, 0, 5 << 3 | 5, bx);
    Case *k = add(c, &n, "box t=1 counterexample, box32", 2 << 3 | T_BOX32, O, bd, 1, 0, 1); k->inv[1] = 0x1.8f9c18p-6f; k->inv[2] = INFINITY;
    box16(m, 4, 0, 5 << 3 | 4, bx);
    k = add(c, &n, "box t=1 counterexample, box16", 4 << 3 | T_BOX16, O, bd, 1, 0, 1); k->inv[1] = 0x1.8f9c18p-6f; k->inv[2] = INFINITY;
    // A shared vertex: both triangles at it.
    const float sv0[9] = { 0, 0, 1, 1, 0, 1, 1, 1, 1 }, sv1[9] = { 0, 0, 1, 1, 1, 1, 0, 1, 1 };
    tri(m, 5, sv0, 3); tri(m, 6, sv1, 3);
    add(c, &n, "shared vertex, triangle A", 5 << 3, O, Zp, 10, 0, 1);
    add(c, &n, "shared vertex, triangle B", 6 << 3, O, Zp, 10, 0, 1);
    // An interior hit whose denominator underflows to zero.
    const float ud[9] = { 0, 0, 1, 0x1p-80f, 0, 1, 0, 0x1p-80f, 1 }, uo[3] = { 0x1p-82f, 0x1p-82f, 0 };
    tri(m, 7, ud, 3); add(c, &n, "underflowing denominator", 7 << 3, uo, Zp, 10, 0, 1);
    // Shared-edge (not vertex) ray: exactly one of the two triangles under the model rule, both when conservative.
    const float eo[3] = { 0.5f, 0.5f, 0 };
    add(c, &n, "shared edge, triangle A", 5 << 3, eo, Zp, 10, 1, 1);
    add(c, &n, "shared edge, triangle B", 6 << 3, eo, Zp, 10, 0, 1);
    // Clean hit and miss, both windings.
    const float io[3] = { 0.75f, 0.25f, 0 }, mo[3] = { 0.25f, 0.75f, 0 };
    k = add(c, &n, "interior hit t=1", 5 << 3, io, Zp, 10, 1, 1); k->check_want = 1; k->want[0] = asu(1); k->want[1] = asu(1);
    k->want[2] = asu(0.5f); k->want[3] = asu(0.25f);
    add(c, &n, "outside", 5 << 3, mo, Zp, 10, 0, 0);
    // The four triangle types of one five-vertex fan; each probe hits one of them only.
    const float fan[15] = { 0, 0, 1, 1, 0, 1, 0, 1, 1, 1, 1, 1, -1, 1.5f, 1 }; tri(m, 8, fan, 5);
    const float p0[3] = { 0.2f, 0.2f, 0 }, p1[3] = { 0.8f, 0.8f, 0 }, p3[3] = { -0.2f, 0.6f, 0 };
    add(c, &n, "type 0 probe 0", 8 << 3 | 0, p0, Zp, 10, 1, 1); add(c, &n, "type 0 probe 1", 8 << 3 | 0, p1, Zp, 10, 0, 0);
    add(c, &n, "type 1 probe 1", 8 << 3 | 1, p1, Zp, 10, 1, 1); add(c, &n, "type 1 probe 0", 8 << 3 | 1, p0, Zp, 10, 0, 0);
    add(c, &n, "type 2 probe 0", 8 << 3 | 2, p0, Zp, 10, 0, 0); add(c, &n, "type 3 probe 3", 8 << 3 | 3, p3, Zp, 10, 1, 1);
    add(c, &n, "type 3 probe 0", 8 << 3 | 3, p0, Zp, 10, 0, 0);
    // Sorting: children stored far, near, missed, middle.
    const float b[4][6] = { { -1, -1, 8, 1, 1, 9 }, { -1, -1, 2, 1, 1, 3 }, { 5, 5, 1, 6, 6, 2 }, { -1, -1, 4, 1, 1, 5 } };
    uint32_t ch[4] = { 20 << 3 | 5, 22 << 3 | 5, 24 << 3 | 5, 26 << 3 | 4 };
    const float so[3] = { 0.1f, 0.2f, 0 }, sd[3] = { 0x1p-20f, 0x1p-20f, 1 };
    for (int i = 0; i < 4; i++) box32(m, 10, i, ch[i], b[i]);
    for (int i = 0; i < 4; i++) box16(m, 12, i, ch[i], b[i]);
    for (int w = 0; w < 2; w++) {
        uint32_t p = w ? 12 << 3 | T_BOX16 : 10 << 3 | T_BOX32;
        k = add(c, &n, w ? "box16 sorted" : "box32 sorted", p, so, sd, 100, 1, 1); k->check_want = 1;
        k->want[0] = ch[1]; k->want[1] = ch[3]; k->want[2] = ch[0]; k->want[3] = PTR_NONE;
        k = add(c, &n, w ? "box16 unsorted" : "box32 unsorted", p, so, sd, 100, 1, 1); k->sort = 0; k->check_want = 1;
        k->want[0] = ch[0]; k->want[1] = ch[1]; k->want[2] = PTR_NONE; k->want[3] = ch[3];
        k = add(c, &n, w ? "box16 tmax cull" : "box32 tmax cull", p, so, sd, 3.5f, 1, 1); k->check_want = 1;
        k->want[0] = ch[1]; k->want[1] = k->want[2] = k->want[3] = PTR_NONE;
    }
    // Types 6 and 7 are issued to the instruction by the loop; their results must be inert.
    add(c, &n, "type 6 inert", 10 << 3 | T_INST, so, sd, 100, 0, 0);
    add(c, &n, "type 7 inert", 10 << 3 | T_USER, so, sd, 100, 0, 0);
    return n;
}
bool case_hit(uint32_t ptr, const uint32_t r[4], float tmax) {
    if ((ptr & 7) < 4) { float t = asf(r[0]) / asf(r[1]); return t >= 0 && t < tmax; }
    for (int i = 0; i < 4; i++) if (r[i] != PTR_NONE) return true;
    return false;
}
