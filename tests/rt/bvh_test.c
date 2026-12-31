// CPU checks. Default: all must pass. --neg: every single-bit mutation must be detected.
#include "bvh_cases.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NRAY 3000
static int fails, checks; static bool quiet;
static void ck(bool ok, const char *fmt, const char *what) { checks++; if (!ok) { fails++; if (!quiet) printf(fmt, what); } }

static void run_cases(const uint32_t *m, const Case *c, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) for (int mode = 0; mode < 2; mode++) {
        IsectOut r = ref_intersect(m, c[i].ptr, c[i].tmax, c[i].o, c[i].d, c[i].inv, c[i].sort, mode);
        ck(case_hit(c[i].ptr, r.w, c[i].tmax) == (mode ? c[i].hit_cons : c[i].hit_model), mode ? "FAIL cons %s\n" : "FAIL model %s\n", c[i].name);
        bool tri = c[i].ptr % 8 < 4;                      // conservative scaling changes numerators; compare the ratios
        if (c[i].check_want && tri) { float q = asf(r.w[1]);
            for (int k = 0; k < 4; k++) ck(fabsf(asf(r.w[k]) / q - asf(c[i].want[k]) / asf(c[i].want[1])) < 1e-6f, "FAIL value %s\n", c[i].name);
        } else if (c[i].check_want) ck(!memcmp(r.w, c[i].want, 16), "FAIL value %s\n", c[i].name);
    }
}
// Oracle: every triangle of every instance in double precision, from the generator rather than the nodes.
typedef struct { double t; } Best;
static double brute(const Scene *s, const Ray *r) {
    double best = INFINITY; uint32_t side = (uint32_t)sqrt(s->ninst), nt = scene_tri_count(s);
    for (uint32_t i = 0; i < s->ninst; i++) {
        if (!((i % 3 == 0 ? 2u : 1u) & r->mask)) continue;
        double a = (i & 1) ? 0 : (double)(0.37f * (float)i), cs = cosf((float)a), sn = sinf((float)a);
        double t[3] = { ((float)(i % side) - 0.5f * (side - 1)) * 9, ((float)(i / side) - 0.5f * (side - 1)) * 9, (float)(i % 5) * 0.7f };
        double q[3] = { r->o[0] - t[0], r->o[1] - t[1], r->o[2] - t[2] };
        double o[3] = { cs * q[0] + sn * q[1], -sn * q[0] + cs * q[1], q[2] }, d[3] = { cs * r->d[0] + sn * r->d[1], -sn * r->d[0] + cs * r->d[1], r->d[2] };
        for (uint32_t k = 0; k < nt; k++) {
            float v[3][3]; scene_tri(s, i, k, v); double e1[3], e2[3], p[3], c[3];
            for (int j = 0; j < 3; j++) { e1[j] = (double)v[1][j] - v[0][j]; e2[j] = (double)v[2][j] - v[0][j]; c[j] = o[j] - v[0][j]; }
            p[0] = d[1] * e2[2] - d[2] * e2[1]; p[1] = d[2] * e2[0] - d[0] * e2[2]; p[2] = d[0] * e2[1] - d[1] * e2[0];
            double det = e1[0] * p[0] + e1[1] * p[1] + e1[2] * p[2]; if (fabs(det) < 1e-30) continue;
            double u = (c[0] * p[0] + c[1] * p[1] + c[2] * p[2]) / det; if (u < 0 || u > 1) continue;
            double w[3] = { c[1] * e1[2] - c[2] * e1[1], c[2] * e1[0] - c[0] * e1[2], c[0] * e1[1] - c[1] * e1[0] };
            double vv = (d[0] * w[0] + d[1] * w[1] + d[2] * w[2]) / det; if (vv < 0 || u + vv > 1) continue;
            double tt = (e2[0] * w[0] + e2[1] * w[1] + e2[2] * w[2]) / det; if (tt >= 0 && tt < best) best = tt;
        }
    }
    return best;
}
static double oracle[NRAY]; static Ray rays[NRAY]; static uint32_t hitcount;
static int scene_errors(const uint32_t *w, uint32_t tlas, const Ray *r, uint32_t ring, uint32_t *restarts) {
    int bad = 0;
    for (int i = 0; i < NRAY; i++) {
        Hit h = ref_trace(w, tlas, &r[i], MODE_CONSERVATIVE, ring, restarts);
        bool hit = h.leaf != PTR_NONE, want = oracle[i] < 1e29;
        if (hit != want || (hit && fabs(h.t - oracle[i]) > 2e-4 * (1 + oracle[i]))) bad++;
    }
    return bad;
}
static Hit one(const uint32_t *w, const Scene *s, const Ray *r, uint32_t ring) { return ref_trace(w, s->tlas, r, MODE_CONSERVATIVE, ring, NULL); }

int main(int argc, char **argv) {
    bool negmode = argc > 1 && !strcmp(argv[1], "--neg");
    static uint32_t m[CASE_UNITS * 16]; Case c[64]; uint32_t n = cases_build(m, c);
    Scene s = scene_build(32, 4);
    rays_incoherent(rays, NRAY, 0x9e3779b97f4a7c15ull);
    for (int i = 0; i < NRAY; i++) { oracle[i] = brute(&s, &rays[i]); hitcount += oracle[i] < 1e29; }
    uint32_t restarts = 0;
    if (!negmode) {
        run_cases(m, c, n);
        int e16 = scene_errors(s.w, s.tlas, rays, 16, &restarts); uint32_t r16 = restarts; restarts = 0;
        int e4 = scene_errors(s.w, s.tlas, rays, 4, &restarts);
        ck(e16 == 0, "FAIL %s\n", "scene vs double oracle, ring 16"); ck(e4 == 0, "FAIL %s\n", "scene vs double oracle, ring 4");
        ck(restarts > 0, "FAIL %s\n", "ring 4 never restarted"); ck(hitcount > 300 && hitcount < NRAY - 300, "FAIL %s\n", "ray set is one-sided");
        int cullbad = 0, modelbad = 0, ringbad = 0;
        for (int i = 0; i < NRAY; i++) {
            Hit a = one(s.w, &s, &rays[i], 16), b = one(s.w, &s, &rays[i], 4);
            ringbad += memcmp(&a.t, &b.t, 4) != 0;
            Ray p = rays[i], q = rays[i]; p.cull = 1; q.cull = -1; Hit x = one(s.w, &s, &p, 16), y = one(s.w, &s, &q, 16);
            cullbad += fminf(x.t, y.t) != a.t;
            Hit md = ref_trace(s.w, s.tlas, &rays[i], MODE_MODEL, 16, NULL); modelbad += md.t != a.t;
        }
        ck(ringbad == 0, "FAIL %s\n", "ring 4 differs from ring 16"); ck(cullbad == 0, "FAIL %s\n", "front+back cull does not recompose");
        printf("cases %u  rays %d  oracle hits %u  errors ring16 %d ring4 %d  restarts ring16 %u ring4 %u  model-vs-cons t diffs %d\n",
               n, NRAY, hitcount, e16, e4, r16, restarts, modelbad);
        printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
        scene_free(&s); return fails != 0;
    }
    // Negative control. Each mutation flips one bit and the normal checks must notice.
    quiet = true; int missed = 0, total = 0;
    #define REPORT(name, det) do { total++; bool d_ = (det); printf("%s  %s\n", d_ ? "detected" : "MISSED  ", name); missed += !d_; } while (0)
    ck(true, "%s", ""); fails = 0; run_cases(m, c, n);
    if (fails || scene_errors(s.w, s.tlas, rays, 16, NULL)) { printf("baseline is not clean\n"); return 2; }
    for (uint32_t i = 0; i < n; i++) {                   // case operands: ray bit and node bit
        static uint32_t mm[CASE_UNITS * 16]; Case k = c[i];
        bool interesting = k.ptr % 8 < 4 ? k.hit_cons : (k.ptr % 8 < 6 && k.check_want);
        if (!interesting) continue;
        char name[96]; fails = 0;
        Case r = k; bool t = k.ptr % 8 < 4; r.d[2] = asf(asu(r.d[2]) ^ 0x80000000u); r.inv[2] = asf(asu(r.inv[2]) ^ 0x80000000u);
        run_cases(m, &r, 1); snprintf(name, sizeof name, "ray dz sign: %s", k.name); REPORT(name, fails > 0);
        memcpy(mm, m, sizeof mm); fails = 0;
        if (t) for (int v = 0; v < 5; v++) mm[(k.ptr >> 3) * 16 + v * 3 + 2] ^= 0x80000000u;   // z sign of every vertex
        else mm[(k.ptr >> 3) * 16 + 1] ^= 1u << 4;                                              // child pointer 1, offset bit
        run_cases(mm, &k, 1); snprintf(name, sizeof name, "%s: %s", t ? "node z signs" : "child pointer bit", k.name); REPORT(name, fails > 0);
    }
    for (int i = 0; i < 2; i++) { Case k = c[i]; fails = 0; k.inv[1] = asf(asu(k.inv[1]) ^ 1u); run_cases(m, &k, 1); REPORT("box t=1: inverse-Y last bit", fails > 0); }
    { fails = 0; Case k = c[4]; static uint32_t mm[CASE_UNITS * 16]; memcpy(mm, m, sizeof mm); mm[7 * 16 + 3] ^= 1u << 29; run_cases(mm, &k, 1); REPORT("underflow triangle: vertex 1 x exponent bit", fails > 0); }
    struct { const char *name; uint32_t word, bit; } sm[] = {
        { "TLAS root box x-min sign", 0, 31 }, { "TLAS root child 0 pointer bit 4", 1, 4 }, { "TLAS root child 0 type bit 0", 1, 0 },
        { "instance visibility bit (clears the matching bit)", 2, 25 }, { "instance BLAS base bit", 3, 0 }, { "instance translation sign", 4, 31 },
        { "instance linear-skip bit", 5, 31 }, { "instance BLAS root pointer bit 5", 6, 5 }, { "leaf pair flag", 7, 7 }, { "leaf vertex x exponent bit", 8, 24 } };
    uint32_t tl = s.tlas / 4, root = s.w[tl + H_ROOT], rn = tl + (root >> 3) * 16;
    uint32_t in = s.w[rn], it = rn; while ((in & 7) != T_INST) { it = tl + (in >> 3) * 16; in = s.w[it]; } (void)it;
    uint32_t inw = tl + (in >> 3) * 16, bl = s.w[inw + I_BASE] * 64;
    uint32_t leaf = s.w[bl + H_ROOT]; while ((leaf & 7) >= 4) leaf = s.w[bl + (leaf >> 3) * 16];
    uint32_t lw = bl + (leaf >> 3) * 16, odd = 0;         // odd: first instance carrying a linear part that matters
    for (uint32_t u = tl + 32; u < s.bytes / 4 && !odd; u += 16) if (s.w[u + I_META] == 2 && s.w[u + I_BASE] == s.w[inw + I_BASE]) odd = u;
    uint32_t words[] = { rn + 4, rn, inw + I_MASK, inw + I_BASE, inw + I_T, odd + I_ROOT, inw + I_ROOT, lw + L_FLAGS, lw + 0 };
    uint32_t *w = malloc(s.bytes);
    // Rays aimed at the mutated leaf so that a single-leaf change is observable.
    for (unsigned i = 0; i < sizeof sm / sizeof *sm; i++) {
        memcpy(w, s.w, s.bytes); w[words[sm[i].word]] ^= 1u << sm[i].bit;
        if (sm[i].word <= 6) REPORT(sm[i].name, scene_errors(w, s.tlas, rays, 16, NULL) > 0);
        else {
            int diff = 0; for (int k = 0; k < 400; k++) {
                uint32_t ci = 1;                            // instance 1 has no rotation
                float x = ((float)(ci % 4) - 1.5f) * 9 - 4 + ((float)(k % 20) + 0.5f) * 0.025f, y = -1.5f * 9 - 4 + ((float)(k / 20) + 0.5f) * 0.025f;
                Ray r = ray_make(x, y, 20, 1e-4f, 1e-4f, -1, 1e30f); Hit a = one(s.w, &s, &r, 16), b = one(w, &s, &r, 16);
                r.mask = 0xff; diff += a.t != b.t;
            }
            REPORT(sm[i].name, diff > 0);
        }
    }
    memcpy(w, s.w, s.bytes);                               // parent table: only ring exhaustion reads it
    uint32_t pt = bl + (w[bl + H_PARENTS] >> 2), cnt = (s.tlas / 4 - pt); for (uint32_t i = 0; i < cnt; i++) if (w[pt + i]) w[pt + i] ^= 1u << 8;
    REPORT("parent table bit, ring 4", scene_errors(w, s.tlas, rays, 4, NULL) > 0);
    static Ray rr[NRAY]; memcpy(rr, rays, sizeof rr); for (int i = 0; i < NRAY; i++) { rr[i].d[0] = -rr[i].d[0]; rr[i].inv[0] = -rr[i].inv[0]; }
    REPORT("scene ray dx sign", scene_errors(s.w, s.tlas, rr, 16, NULL) > 0);
    memcpy(rr, rays, sizeof rr); for (int i = 0; i < NRAY; i++) rr[i].mask ^= 1; REPORT("scene ray mask bit 0", scene_errors(s.w, s.tlas, rr, 16, NULL) > 0);
    printf("%s: %d mutations, %d missed\n", missed ? "FAIL" : "PASS", total, missed);
    free(w); scene_free(&s); return missed != 0;
}
