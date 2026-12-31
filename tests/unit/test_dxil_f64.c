// backend/dxil_f64.h against the processor's own doubles and against the functions of compile/prelude.metal, which it must equal bit for bit.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define F64_Q uint64_t
#define F64_I uint32_t
#define F64_B int
#define F64_FN(n) c##n
#define F64_CTX
#ifndef FAULT
#define FAULT 0
#endif
static uint64_t shq(uint64_t s) { if (s > 63) { printf("shift %llu\n", (unsigned long long)s); __builtin_trap(); } return s; }
#define QK(k) ((uint64_t)(k))
#define IK(k) ((uint32_t)(k))
#define QAND(a, b) ((a) & (b))
#define QOR(a, b) ((a) | (b))
#define QXOR(a, b) ((a) ^ (b))
#define QADD(a, b) ((a) + (b))
#define QSUB(a, b) ((a) - (b))
#define QSHL(a, b) ((a) << shq(b))
#define QSHR(a, b) ((a) >> shq(b))
#define QLT(a, b) ((a) < (b))
#if FAULT
#define QGT(a, b) ((a) >= (b))
#else
#define QGT(a, b) ((a) > (b))
#endif
#define QGE(a, b) ((a) >= (b))
#define QEQ(a, b) ((a) == (b))
#define QNE(a, b) ((a) != (b))
#define ILT(a, b) ((a) < (b))
#define IGT(a, b) ((a) > (b))
#define IEQ(a, b) ((a) == (b))
#define INE(a, b) ((a) != (b))
#define QSEL(c, a, b) ((c) ? (a) : (b))
#define ISEL(c, a, b) ((c) ? (a) : (b))
#define BAND(a, b) ((a) & (b))
#define BOR(a, b) ((a) | (b))
#define QLO(a) ((uint32_t)(a))
#define QHI(a) ((uint32_t)((a) >> 32))
#define QOFI(a) ((uint64_t)(a))
#define IAND(a, b) ((a) & (b))
#define IOR(a, b) ((a) | (b))
#define IADD(a, b) ((a) + (b))
#define ISUB(a, b) ((a) - (b))
#define ISHL(a, b) ((a) << shq(b))
#define ISHR(a, b) ((a) >> shq(b))
#define ICLZ(a) ((a) ? (uint32_t)__builtin_clz(a) : ~0u)
#include "../../src/gpuc/backend/dxil_f64.h"

static double d(uint64_t u) { double x; memcpy(&x, &u, 8); return x; }
static uint64_t ub(double x) { uint64_t u; memcpy(&u, &x, 8); return u; }
static uint32_t uf(float x) { uint32_t u; memcpy(&u, &x, 4); return u; }
static int isnanq(uint64_t u) { return (u & ~(1ull << 63)) > 0x7ff0000000000000ull; }
static uint64_t g_s = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) { g_s ^= g_s << 13; g_s ^= g_s >> 7; g_s ^= g_s << 17; return g_s * 0x2545f4914f6cdd1dull; }
static unsigned long g_n, g_bad;
static void bad(const char *w, uint64_t a, uint64_t b, uint64_t r, uint64_t want) {
  if (g_bad++ < 8) printf("%s %016llx %016llx: %016llx, expected %016llx\n", w, (unsigned long long)a, (unsigned long long)b, (unsigned long long)r, (unsigned long long)want);
}
static void add(uint64_t a, uint64_t b) {
  volatile double x = d(a), y = d(b); uint64_t want = isnanq(ub(x + y)) ? 0x7ff8000000000000ull : ub(x + y), r = cAddF64(a, b);
  g_n++; if (r != want) bad("add", a, b, r, want);
}
static void cvt(uint64_t a) {
  volatile double x = d(a); uint32_t want = uf((float)x), sign = (uint32_t)(a >> 32) & 0x80000000u;
  if (isnanq(a)) want = sign | 0x7fc00000u;
  if ((a & 0x7ff0000000000000ull) == 0) want = sign;
  uint32_t flush = (want & 0x7f800000u) ? want : sign;
  g_n += 2; if (cF64ToF32(a, 1) != want) bad("keep", a, 0, cF64ToF32(a, 1), want);
  if (cF64ToF32(a, 0) != flush) bad("flush", a, 0, cF64ToF32(a, 0), flush);
}
int main(void) {
  static const uint64_t fr[] = {0, 1, 2, 3, 0xfffffffffffffull, 0xffffffffffffeull, 0x8000000000000ull, 0x8000000000001ull, 0x7ffffffffffffull, 0x10000000ull, 0x30000000ull, 0x10000001ull, 0xfffffffull, 0xfffffe0000000ull, 0xffffff0000000ull};
  static const unsigned ex[] = {0, 1, 2, 3, 51, 52, 53, 54, 55, 56, 57, 58, 60, 100, 869, 870, 871, 872, 873, 874, 895, 896, 897, 898, 1022, 1023, 1024, 1149, 1150, 1151, 2044, 2045, 2046, 2047};
  enum { NF = sizeof fr / sizeof *fr, NE = sizeof ex / sizeof *ex };
  static uint64_t v[2 * NF * NE]; unsigned nv = 0;
  for (unsigned s = 0; s < 2; s++) for (unsigned i = 0; i < NE; i++) for (unsigned j = 0; j < NF; j++) v[nv++] = (uint64_t)s << 63 | (uint64_t)ex[i] << 52 | fr[j];
  for (unsigned i = 0; i < nv; i++) { cvt(v[i]); for (unsigned j = 0; j < nv; j++) add(v[i], v[j]); }
  for (unsigned i = 0; i < 20000000u; i++) {
    uint64_t a = rnd(), b = rnd(), r = rnd();
    if (r & 1) b = (b & 0x800fffffffffffffull) | ((((a >> 52) & 0x7ff) + (r >> 8) % 120 - 60) & 0x7ff) << 52;   // exponents that meet
    if ((r & 6) == 6) b = a ^ (1ull << 63) ^ (r >> 40 & 0xff);                                                  // almost all cancels
    if (r & 8) { a &= ~0ull << (r >> 16 & 63); b &= ~0ull << (r >> 24 & 63); }                                    // halves and exact sums
    add(a, b); cvt(a); cvt((a & 0x800fffffffffffffull) | (uint64_t)(860 + (r >> 32) % 300) << 52);
  }
  printf("%lu comparisons, %lu wrong\n", g_n, g_bad);
  return g_bad ? 1 : 0;
}
