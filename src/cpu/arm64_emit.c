#include "arm64_emit.h"
#define U(x) ((uint32_t)(x))

void a_rrr(asmb *a, uint32_t base, int x64, int d, int n, int m) { em(a, base | SF(x64) | U(m) << 16 | U(n) << 5 | U(d)); }
void a_rrr_sh(asmb *a, uint32_t base, int x64, int d, int n, int m, int sh, int amt) {
    em(a, base | SF(x64) | U(sh) << 22 | U(m) << 16 | U(amt) << 10 | U(n) << 5 | U(d));
}
bool a_addsub_imm_ok(uint64_t v) { return v < 4096 || (!(v & 0xfff) && v < (4096ull << 12)); }
void a_addsub_imm(asmb *a, int x64, bool sub, bool s, int d, int n, uint32_t imm) {
    uint32_t sh = 0;
    if (imm >= 4096) { imm >>= 12; sh = 1u << 22; }
    em(a, 0x11000000u | SF(x64) | (sub ? 1u << 30 : 0) | (s ? 1u << 29 : 0) | sh | imm << 10 | U(n) << 5 | U(d));
}
bool a_logimm(uint64_t v, int x64, uint32_t *enc) {
    if (!x64) v = (v & 0xffffffffu) | v << 32;
    if (v == 0 || v == ~0ull) return false;
    unsigned sz = 64;
    while (sz > 2) {
        unsigned h = sz / 2;
        uint64_t m = (1ull << h) - 1;
        if ((v & m) != ((v >> h) & m)) break;
        sz = h;
    }
    uint64_t mask = sz == 64 ? ~0ull : (1ull << sz) - 1, e = v & mask;
    unsigned ones = (unsigned)__builtin_popcountll(e);
    for (unsigned r = 0; r < sz; r++) {
        uint64_t rot = r ? ((e >> r) | (e << (sz - r))) & mask : e;   /* ror by r */
        if (rot == (1ull << ones) - 1) {
            uint32_t immr = (sz - r) & (sz - 1), imms = (U(~(sz * 2 - 1)) & 0x3f) | (ones - 1), N = sz == 64;
            *enc = N << 22 | immr << 16 | imms << 10;
            return true;
        }
    }
    return false;
}
void a_and_imm(asmb *a, int x64, uint32_t base, int d, int n, uint32_t enc) { em(a, base | SF(x64) | enc | U(n) << 5 | U(d)); }
void a_movi32(asmb *a, int d, uint32_t v) {
    if (!(v >> 16)) { em(a, 0x52800000u | v << 5 | U(d)); return; }
    if (!(v & 0xffff)) { em(a, 0x52A00000u | (v >> 16) << 5 | U(d)); return; }
    if ((v >> 16) == 0xffff) { em(a, 0x12800000u | (~v & 0xffff) << 5 | U(d)); return; }
    if ((v & 0xffff) == 0xffff) { em(a, 0x12A00000u | (~v >> 16) << 5 | U(d)); return; }
    em(a, 0x52800000u | (v & 0xffff) << 5 | U(d));
    em(a, 0x72A00000u | (v >> 16) << 5 | U(d));
}
void a_movi(asmb *a, int d, uint64_t v) {
    if (v <= 0xffffffffu) { a_movi32(a, d, U(v)); return; }
    int z = 0, o = 0;
    for (int i = 0; i < 4; i++) { uint32_t h = (v >> (16 * i)) & 0xffff; z += h == 0; o += h == 0xffff; }
    bool inv = o > z, first = true;
    for (int i = 0; i < 4; i++) {
        uint32_t h = (v >> (16 * i)) & 0xffff;
        if (h == (inv ? 0xffffu : 0)) continue;
        if (first) em(a, (inv ? 0x92800000u : 0xD2800000u) | U(i) << 21 | (inv ? ~h & 0xffff : h) << 5 | U(d));
        else em(a, 0xF2800000u | U(i) << 21 | h << 5 | U(d));
        first = false;
    }
    if (first) em(a, 0x92800000u | U(d)); /* all ones */
}
void a_mov(asmb *a, int x64, int d, int m) { a_rrr(a, I_ORR, x64, d, XZR, m); }
void a_mov_sp(asmb *a, int d, int n) { em(a, 0x91000000u | U(n) << 5 | U(d)); }
void a_bfm(asmb *a, int x64, uint32_t base, int d, int n, int immr, int imms) {
    em(a, base | SF(x64) | U(x64) << 22 | U(immr) << 16 | U(imms) << 10 | U(n) << 5 | U(d));
}
void a_ubfx(asmb *a, int x, int d, int n, int lsb, int w) { a_bfm(a, x, 0x53000000u, d, n, lsb, lsb + w - 1); }
void a_sbfx(asmb *a, int x, int d, int n, int lsb, int w) { a_bfm(a, x, 0x13000000u, d, n, lsb, lsb + w - 1); }
void a_bfi(asmb *a, int x, int d, int n, int lsb, int w) { int b = x ? 64 : 32; a_bfm(a, x, 0x33000000u, d, n, (b - lsb) & (b - 1), w - 1); }
void a_lsl_i(asmb *a, int x, int d, int n, int s) { int b = x ? 64 : 32; a_bfm(a, x, 0x53000000u, d, n, (b - s) & (b - 1), b - 1 - s); }
void a_lsr_i(asmb *a, int x, int d, int n, int s) { a_bfm(a, x, 0x53000000u, d, n, s, x ? 63 : 31); }
void a_asr_i(asmb *a, int x, int d, int n, int s) { a_bfm(a, x, 0x13000000u, d, n, s, x ? 63 : 31); }
void a_extr(asmb *a, int x, int d, int n, int m, int lsb) { em(a, 0x13800000u | SF(x) | U(x) << 22 | U(m) << 16 | U(lsb) << 10 | U(n) << 5 | U(d)); }
void a_csel(asmb *a, int x, int d, int n, int m, int cc) { em(a, 0x1A800000u | SF(x) | U(m) << 16 | U(cc) << 12 | U(n) << 5 | U(d)); }
void a_cset(asmb *a, int d, int cc) { em(a, 0x1A9F07E0u | U(cc ^ 1) << 12 | U(d)); }
void a_csetm(asmb *a, int x, int d, int cc) { em(a, 0x5A9F03E0u | SF(x) | U(cc ^ 1) << 12 | U(d)); }
void a_rmif(asmb *a, int n, int ror, int mask) { em(a, 0xBA000400u | U(ror) << 15 | U(n) << 5 | U(mask)); }
void a_ldst(asmb *a, int size, bool load, int t, int n, int64_t off, int tmp) {
    int l = size == 8 ? 3 : size == 4 ? 2 : size == 2 ? 1 : 0;
    uint32_t sz = U(l) << 30;
    if (off >= 0 && !(off & (size - 1)) && (off >> l) < 4096)
        em(a, 0x39000000u | sz | (load ? 1u << 22 : 0) | U(off >> l) << 10 | U(n) << 5 | U(t));
    else if (off >= -256 && off < 256)
        em(a, 0x38000000u | sz | (load ? 1u << 22 : 0) | U(off & 0x1ff) << 12 | U(n) << 5 | U(t));
    else {
        a_movi(a, tmp, (uint64_t)off);
        em(a, 0x38206800u | sz | (load ? 1u << 22 : 0) | U(tmp) << 16 | U(n) << 5 | U(t));
    }
}
void a_ldst_q(asmb *a, int size, bool load, int t, int n, int64_t off, int tmp) {
    int l = size == 16 ? 4 : size == 8 ? 3 : size == 4 ? 2 : size == 2 ? 1 : 0;
    uint32_t sz = U(l & 3) << 30 | (l == 4 ? 1u << 23 : 0) | (load ? 1u << 22 : 0);
    if (off >= 0 && !(off & (size - 1)) && (off >> l) < 4096) em(a, 0x3D000000u | sz | U(off >> l) << 10 | U(n) << 5 | U(t));
    else if (off >= -256 && off < 256) em(a, 0x3C000000u | sz | U(off & 0x1ff) << 12 | U(n) << 5 | U(t));
    else { a_movi(a, tmp, (uint64_t)off); em(a, 0x3C206800u | sz | U(tmp) << 16 | U(n) << 5 | U(t)); }
}
void a_madd(asmb *a, int x, int d, int n, int m, int ra) { em(a, 0x1B000000u | SF(x) | U(m) << 16 | U(ra) << 10 | U(n) << 5 | U(d)); }
void a_cbz(asmb *a, int x, bool nz, int t, int off) { em(a, 0x34000000u | SF(x) | (nz ? 1u << 24 : 0) | (U(off) & 0x7ffff) << 5 | U(t)); }
void a_tbz(asmb *a, bool nz, int t, int bit, int off) {
    em(a, 0x36000000u | (nz ? 1u << 24 : 0) | U(bit >> 5) << 31 | U(bit & 31) << 19 | (U(off) & 0x3fff) << 5 | U(t));
}
void a_bcc(asmb *a, int cc, int off) { em(a, 0x54000000u | (U(off) & 0x7ffff) << 5 | U(cc)); }
void a_b(asmb *a, int off) { em(a, 0x14000000u | (U(off) & 0x3ffffff)); }
