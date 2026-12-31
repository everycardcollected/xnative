// api-ms-win-crt-* other than stdio, over macOS libc and libm. wchar_t is uint16_t; long is 32 bits; errno is per thread, in title memory.
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <xlocale.h>
#include "host_int.h"
#define A(i) hostArg(c, i)
void setErrno(HostCall *c, int e) { p32(c, c->t->block + HB_ERRNO, (uint32_t)e); }
int msErrno(int e) { // the C runtime's documented numbers; the first 34 are POSIX's old ones except EAGAIN and EDEADLK
  switch (e) { case EAGAIN: return 11; case EDEADLK: return 36; case ENAMETOOLONG: return 38; case ENOSYS: return 40; case ENOTEMPTY: return 41; case EILSEQ: return 42; case EOVERFLOW: return 132; case ELOOP: return 114; case ETIMEDOUT: return 138; }
  return e <= 34 ? e : 22;
}
void invalidParam(HostCall *c, int err) { // the documented order: errno, then the handler, and without one the process ends
  setErrno(c, err);
  if (c->rt->invalid_handler) { uint64_t a[5] = {0}; hostCallGuest(c, c->rt->invalid_handler, a, 5); return; }
  hostExit(c, "fastfail", 5, "invalid parameter (FAST_FAIL_INVALID_ARG)");
}
// math: a NaN from numbers is EDOM, an infinity from finite numbers is ERANGE
static double chk(HostCall *c, double r, double a, double b) { if (isnan(r) && !isnan(a) && !isnan(b)) setErrno(c, 33); else if (isinf(r) && isfinite(a) && isfinite(b)) setErrno(c, 34); return r; }
#define D1(f) static void m_##f(HostCall *c) { double a = hostArgD(c, 0); retD(c, chk(c, f(a), a, 0)); }
#define F1(f) static void m_##f(HostCall *c) { float a = hostArgF(c, 0); retF(c, (float)chk(c, (double)f(a), (double)a, 0)); }
#define D2(f) static void m_##f(HostCall *c) { double a = hostArgD(c, 0), b = hostArgD(c, 1); retD(c, chk(c, f(a, b), a, b)); }
#define F2(f) static void m_##f(HostCall *c) { float a = hostArgF(c, 0), b = hostArgF(c, 1); retF(c, (float)chk(c, (double)f(a, b), (double)a, (double)b)); }
D1(acos) F1(acosf) D1(asin) F1(asinf) D1(atan) F1(atanf) F1(cbrtf) F1(ceilf) D1(cos) F1(cosf) F1(erff) D1(exp) D1(exp2) F1(exp2f) F1(expf) D1(log) F1(log10f) D1(log2) F1(log2f) F1(logf) D1(sin) F1(sinf) F1(sinhf) D1(tan) F1(tanf)
D2(atan2) F2(atan2f) D2(fmod) F2(fmodf) D2(pow) F2(powf) F2(remainderf) F2(nextafterf)
static void m_nexttowardf(HostCall *c) { float a = hostArgF(c, 0); double b = hostArgD(c, 1); retF(c, (float)chk(c, (double)nexttowardf(a, (long double)b), (double)a, b)); }
static void m_lroundf(HostCall *c) { float a = hostArgF(c, 0); double r = round((double)a); if (!(r >= -2147483648.0 && r <= 2147483647.0)) { setErrno(c, 33); ret32(c, 0x80000000u); } else ret32(c, (uint32_t)(int32_t)r); }
static void m_modf(HostCall *c) { double a = hostArgD(c, 0), i, f = modf(a, &i); gwrite(c, A(1), &i, 8); retD(c, f); }
static void m_modff(HostCall *c) { float a = hostArgF(c, 0), i, f = modff(a, &i); gwrite(c, A(1), &i, 4); retF(c, f); }
static int kind(int f) { return f == FP_NAN ? 2 : f == FP_INFINITE ? 1 : f == FP_ZERO ? 0 : f == FP_SUBNORMAL ? -2 : -1; }
static void m_dtest(HostCall *c) { double v = 0; gread(c, A(0), &v, 8); ret32(c, (uint32_t)kind(fpclassify(v))); }
static void m_fdtest(HostCall *c) { float v = 0; gread(c, A(0), &v, 4); ret32(c, (uint32_t)kind(fpclassify(v))); }
static void m_fdsign(HostCall *c) { ret32(c, signbit(hostArgF(c, 0)) ? 0x8000 : 0); }
static void m_isnan(HostCall *c) { ret32(c, isnan(hostArgD(c, 0)) ? 1 : 0); }
static void m_setuser(HostCall *c) { c->rt->math_handler = A(0); } // recorded; the functions above report through errno, as under the default handler

// conversions
static int isSp(int ch) { return ch == ' ' || (ch >= 9 && ch <= 13); }
static uint64_t toInt(HostCall *c, int slot, bool wide, uint64_t va, uint64_t end, int base, bool sgn, int bits) {
  uint64_t n = 0, i = 0, v = 0; bool neg = false, over = false, any = false; const char *s = NULL; const uint16_t *w = NULL;
  if (!va || (base && (base < 2 || base > 36))) { if (end && va) p64(c, end, va); invalidParam(c, 22); return 0; }
  // Fast bounded read (128 chars) avoids O(N^2) scanning when parsing numbers from multi-MB text/XML buffers;
  // falls back to unbounded read if the number/whitespace approaches the window boundary.
  uint64_t lim = 128;
retry_int:
  i = 0; v = 0; neg = false; over = false; any = false;
  if (wide) w = gwstr(c, slot, va, lim, &n); else s = gstr(c, slot, va, lim, &n);
#define CH(k) ((k) >= n ? 0 : wide ? (w[k] < 128 ? (int)w[k] : 0) : (int)(uint8_t)s[k])
  while (isSp(CH(i))) i++;
  if (CH(i) == '-' || CH(i) == '+') { neg = CH(i) == '-'; i++; }
#define DIG(x) ((x) >= '0' && (x) <= '9' ? (x) - '0' : ((x) | 32) >= 'a' && ((x) | 32) <= 'z' ? ((x) | 32) - 'a' + 10 : 99)
  int b = base;
  if ((!b || b == 16) && CH(i) == '0' && (CH(i + 1) | 32) == 'x' && DIG(CH(i + 2)) < 16) { i += 2; b = 16; } else if (!b) b = CH(i) == '0' ? 8 : 10;
  for (int d; (d = DIG(CH(i))) < b; i++) { any = true; if (__builtin_mul_overflow(v, (uint64_t)b, &v) || __builtin_add_overflow(v, (uint64_t)d, &v)) over = true; }
  if (lim != ~0ull && n == lim && i + 4 >= lim) { lim = ~0ull; goto retry_int; }
  if (end) p64(c, end, any ? va + i * (wide ? 2 : 1) : va);
  uint64_t top = 1ull << (bits - 1), all = bits == 64 ? ~0ull : (1ull << bits) - 1;
  if (sgn) { if (over || v > top - !neg) { setErrno(c, 34); return neg ? top : top - 1; } }
  else if (over || v > all) { setErrno(c, 34); return all; }
  return (neg ? 0 - v : v) & all;
}
#define INT(fn, wide, base, endp, sgn, bits) static void fn(HostCall *c) { ret(c, toInt(c, 0, wide, A(0), endp, base, sgn, bits)); }
INT(c_atoi, false, 10, 0, true, 32) INT(c_wtoi, true, 10, 0, true, 32) INT(c_atoll, false, 10, 0, true, 64)
INT(c_strtol, false, argI(c, 2), A(1), true, 32) INT(c_strtoul, false, argI(c, 2), A(1), false, 32) INT(c_strtoll, false, argI(c, 2), A(1), true, 64) INT(c_strtoull, false, argI(c, 2), A(1), false, 64) INT(c_wcstoull, true, argI(c, 2), A(1), false, 64)
static void c_strtod(HostCall *c) {
  uint64_t n = 0; const char *s = gstr(c, 0, A(0), 256, &n); char *e = NULL; errno = 0;
  double v = strtod_l(s, &e, LC_C_LOCALE);
  if (n == 256 && (uint64_t)(e - s) + 16 >= 256) { s = gstr(c, 0, A(0), ~0ull, NULL); errno = 0; v = strtod_l(s, &e, LC_C_LOCALE); }
  if (A(1)) p64(c, A(1), A(0) + (uint64_t)(e - s)); if (errno == ERANGE) setErrno(c, 34); retD(c, v);
}
static void c_strtof(HostCall *c) {
  uint64_t n = 0; const char *s = gstr(c, 0, A(0), 256, &n); char *e = NULL; errno = 0;
  float v = strtof_l(s, &e, LC_C_LOCALE);
  if (n == 256 && (uint64_t)(e - s) + 16 >= 256) { s = gstr(c, 0, A(0), ~0ull, NULL); errno = 0; v = strtof_l(s, &e, LC_C_LOCALE); }
  if (A(1)) p64(c, A(1), A(0) + (uint64_t)(e - s)); if (errno == ERANGE) setErrno(c, 34); retF(c, v);
}
static void c_atof(HostCall *c) {
  uint64_t n = 0; const char *s = gstr(c, 0, A(0), 256, &n); char *e = NULL;
  double v = strtod_l(s, &e, LC_C_LOCALE);
  if (n == 256 && (uint64_t)(e - s) + 16 >= 256) v = strtod_l(gstr(c, 0, A(0), ~0ull, NULL), NULL, LC_C_LOCALE);
  retD(c, v);
}
static void c_itoa(HostCall *c) {
  int32_t v = argI(c, 0); int base = argI(c, 2), n = 70; char b[72]; bool neg = base == 10 && v < 0; uint32_t u = neg ? 0u - (uint32_t)v : (uint32_t)v;
  if (!A(1) || base < 2 || base > 36) { invalidParam(c, 22); return; }
  b[n] = 0; do b[--n] = "0123456789abcdefghijklmnopqrstuvwxyz"[u % (uint32_t)base]; while (u /= (uint32_t)base);
  if (neg) b[--n] = '-';
  gwrite(c, A(1), b + n, (uint64_t)(71 - n)); ret(c, A(1));
}
static void c_wcstombs(HostCall *c) { // "C" locale: a unit above 255 has no byte
  uint64_t n; const uint16_t *w = gwstr(c, 0, A(1), ~0ull, &n); uint64_t max = A(0) ? A(2) : n, k = 0; char *o = hostScratch(c->t, 1, n + 1);
  for (; k < n && k < max; k++) { if (w[k] > 255) { setErrno(c, 42); ret(c, ~0ull); return; } o[k] = (char)w[k]; }
  o[k] = 0; if (A(0)) gwrite(c, A(0), o, k < max ? k + 1 : k);
  ret(c, k);
}
// strings
static int lo(int ch) { return ch >= 'A' && ch <= 'Z' ? ch + 32 : ch; }
static int cmp8(HostCall *c, uint64_t a, uint64_t b, uint64_t max, bool fold) {
  uint64_t done = 0;
  while (done < max) {
    uint64_t step = max - done > 256 ? 256 : max - done;
    uint64_t n = 0, m = 0;
    const uint8_t *x = (const uint8_t *)gstr(c, 0, a + done, step, &n);
    const uint8_t *y = (const uint8_t *)gstr(c, 1, b + done, step, &m);
    if (!ok(c)) return 0;
    for (uint64_t i = 0; i < step; i++) {
      int p = i < n ? x[i] : 0, q = i < m ? y[i] : 0;
      if (fold) p = lo(p), q = lo(q);
      if (p != q) return p < q ? -1 : 1;
      if (!p) return 0;
    }
    if (n < step || m < step) return 0;
    done += step;
  }
  return 0;
}
static int cmp16(HostCall *c, uint64_t a, uint64_t b, uint64_t max, bool fold) { uint64_t n, m; const uint16_t *x = gwstr(c, 0, a, max, &n), *y = gwstr(c, 1, b, max, &m); for (uint64_t i = 0; i < max; i++) { int p = i < n ? x[i] : 0, q = i < m ? y[i] : 0; if (fold) p = lo(p), q = lo(q); if (p != q) return p < q ? -1 : 1; if (!p) break; } return 0; }
#define CMP(fn, f, max, fold) static void fn(HostCall *c) { ret32(c, (uint32_t)f(c, A(0), A(1), max, fold)); }
CMP(s_strcmp, cmp8, ~0ull, false) CMP(s_strncmp, cmp8, A(2), false) CMP(s_stricmp, cmp8, ~0ull, true) CMP(s_strnicmp, cmp8, A(2), true) CMP(s_wcscmp, cmp16, ~0ull, false) CMP(s_wcscoll, cmp16, ~0ull, false) CMP(s_wcsicoll, cmp16, ~0ull, true) CMP(s_wcsnicmp, cmp16, A(2), true)
static void s_strlen(HostCall *c) { uint64_t n; gstr(c, 0, A(0), ~0ull, &n); ret(c, n); }
static void s_wcslen(HostCall *c) { uint64_t n; gwstr(c, 0, A(0), ~0ull, &n); ret(c, n); }
static void s_strcpy(HostCall *c) { uint64_t n; const char *s = gstr(c, 0, A(1), ~0ull, &n); gwrite(c, A(0), s, n + 1); ret(c, A(0)); }
static void s_strcat(HostCall *c) { uint64_t n, m; gstr(c, 0, A(0), ~0ull, &n); const char *s = gstr(c, 1, A(1), ~0ull, &m); gwrite(c, A(0) + n, s, m + 1); ret(c, A(0)); }
static void s_strncat(HostCall *c) { uint64_t n, m; gstr(c, 0, A(0), ~0ull, &n); const char *s = gstr(c, 1, A(1), A(2), &m); gwrite(c, A(0) + n, s, m + 1); ret(c, A(0)); }
static void s_strncpy(HostCall *c) { uint64_t n; const char *s = gstr(c, 0, A(1), A(2), &n); gwrite(c, A(0), s, n); gfill(c, A(0) + n, 0, A(2) - n); ret(c, A(0)); }
static void s_wcsncpy(HostCall *c) { uint64_t n; const uint16_t *s = gwstr(c, 0, A(1), A(2), &n); gwrite(c, A(0), s, 2 * n); gfill(c, A(0) + 2 * n, 0, 2 * (A(2) - n)); ret(c, A(0)); }
// The _s family: w = unit size, at = where the copy starts, max = source limit (~0 - 1 is none), trunc = _TRUNCATE
static void copyS(HostCall *c, int w, bool cat, uint64_t src, uint64_t count) {
  uint64_t d = A(0), cap = A(1), at = 0, n = 0; const void *s; const bool trunc = count == ~0ull;
  if (!d || !cap) { invalidParam(c, 22); ret32(c, 22); return; }
  if (!src) { w == 1 ? p8(c, d, 0) : p16(c, d, 0); invalidParam(c, 22); ret32(c, 22); return; }
  if (cat) { if (w == 1) gstr(c, 1, d, cap, &at); else gwstr(c, 1, d, cap, &at); if (at == cap) { w == 1 ? p8(c, d, 0) : p16(c, d, 0); invalidParam(c, 22); ret32(c, 22); return; } }
  uint64_t lim = cap - at, want = trunc ? lim : count < lim ? count : lim; // read no more than could fit, plus nothing
  s = w == 1 ? (const void *)gstr(c, 0, src, want, &n) : (const void *)gwstr(c, 0, src, want, &n);
  if (n >= lim) { // the terminator does not fit
    if (trunc) { gwrite(c, d + at * (uint64_t)w, s, (lim - 1) * (uint64_t)w); w == 1 ? p8(c, d + cap - 1, 0) : p16(c, d + 2 * (cap - 1), 0); ret32(c, 80); return; }
    w == 1 ? p8(c, d, 0) : p16(c, d, 0); invalidParam(c, 34); ret32(c, 34); return;
  }
  gwrite(c, d + at * (uint64_t)w, s, (n + 1) * (uint64_t)w); ret32(c, 0);
}
static void s_strcpy_s(HostCall *c) { copyS(c, 1, false, A(2), ~0ull - 1); } static void s_wcscpy_s(HostCall *c) { copyS(c, 2, false, A(2), ~0ull - 1); } static void s_strcat_s(HostCall *c) { copyS(c, 1, true, A(2), ~0ull - 1); } static void s_wcscat_s(HostCall *c) { copyS(c, 2, true, A(2), ~0ull - 1); }
static void s_strncpy_s(HostCall *c) { if (!A(0) && !A(1) && !A(3)) { ret32(c, 0); return; } copyS(c, 1, false, A(2), A(3)); }
static void s_span(HostCall *c, bool ptr) {
  const char *r = gstr(c, 1, A(1), ~0ull, NULL);
  uint64_t off = 0;
  for (;;) {
    uint64_t n = 0;
    const char *s = gstr(c, 0, A(0) + off, 256, &n);
    if (!ok(c)) return;
    uint64_t i = strcspn(s, r);
    if (i < n) { ret(c, ptr ? A(0) + off + i : off + i); return; }
    off += n;
    if (n < 256) { ret(c, ptr ? 0 : off); return; }
  }
}
static void s_strcspn(HostCall *c) { s_span(c, false); } static void s_strpbrk(HostCall *c) { s_span(c, true); }
static uint64_t tok(HostCall *c, uint64_t s, uint64_t delim, uint64_t *next) {
  const char *d = gstr(c, 1, delim, ~0ull, NULL);
  uint64_t n = 0, i = 0;
  const char *p = gstr(c, 0, s, 256, &n);
  i = strspn(p, d);
  uint64_t e = i < n ? i + strcspn(p + i, d) : n;
  if (n == 256 && e == n) {
    p = gstr(c, 0, s, ~0ull, &n);
    i = strspn(p, d);
    e = i < n ? i + strcspn(p + i, d) : n;
  }
  if (i == n) { *next = s + n; return 0; }
  if (e < n) p8(c, s + e, 0), *next = s + e + 1; else *next = s + n;
  return s + i;
}
static void s_strtok(HostCall *c) { uint64_t s = A(0) ? A(0) : c->t->strtok; ret(c, s ? tok(c, s, A(1), &c->t->strtok) : 0); }
static void s_strtok_s(HostCall *c) { uint64_t s = A(0), next = 0; if (!A(1) || !A(2)) { invalidParam(c, 22); ret(c, 0); return; } if (!s) s = g64(c, A(2)); if (!s) { invalidParam(c, 22); ret(c, 0); return; } uint64_t r = tok(c, s, A(1), &next); p64(c, A(2), next); ret(c, r); }
static bool has(const uint16_t *d, uint16_t x) { for (; *d; d++) if (*d == x) return true; return false; }
static void s_wcstok_s(HostCall *c) {
  uint64_t s = A(0), n, i = 0, e; if (!A(1) || !A(2)) { invalidParam(c, 22); ret(c, 0); return; } if (!s) s = g64(c, A(2)); if (!s) { invalidParam(c, 22); ret(c, 0); return; }
  const uint16_t *p = gwstr(c, 0, s, ~0ull, &n), *d = gwstr(c, 1, A(1), ~0ull, NULL); while (i < n && has(d, p[i])) i++;
  for (e = i; e < n && !has(d, p[e]);) e++;
  if (i == n) { p64(c, A(2), s + 2 * n); ret(c, 0); return; }
  if (e < n) { p16(c, s + 2 * e, 0); p64(c, A(2), s + 2 * e + 2); } else p64(c, A(2), s + 2 * n);
  ret(c, s + 2 * i);
}
#define IS(fn, test, bits) static void fn(HostCall *c) { int x = argI(c, 0); ret32(c, x >= 0 && x < 128 && (test) ? bits : 0); } // the documented class bits
IS(i_alnum, isalnum(x), (uint32_t)(isdigit(x) ? 4 : isupper(x) ? 0x101 : 0x102)) IS(i_alpha, isalpha(x), (uint32_t)(isupper(x) ? 0x101 : 0x102)) IS(i_digit, x >= '0' && x <= '9', 4) IS(i_lower, x >= 'a' && x <= 'z', 2) IS(i_space, isSp(x), 8) IS(i_xdigit, isxdigit(x), 0x80)
static void i_tolower(HostCall *c) { ret32(c, (uint32_t)lo(argI(c, 0))); }
static void i_toupper(HostCall *c) { int x = argI(c, 0); ret32(c, (uint32_t)(x >= 'a' && x <= 'z' ? x - 32 : x)); }

// heap
static void h_malloc(HostCall *c) { uint64_t v = hostMalloc(c->rt, A(0)); if (!v) setErrno(c, 12); ret(c, v); }
static void h_calloc(HostCall *c) { uint64_t n = 0, v = 0; if (!__builtin_mul_overflow(A(0), A(1), &n)) v = hostMalloc(c->rt, n); if (v) gfill(c, v, 0, n); else setErrno(c, 12); ret(c, v); }
static bool owned(HostCall *c, uint64_t v) { if (hostSize(c->rt, v) >= 0) return true; hostTrap(c, "0x%llx is not a live heap block", (unsigned long long)v); return false; }
static void h_free(HostCall *c) { uint64_t v = A(0); if (v && owned(c, v)) hostFree(c->rt, v); }
static void h_realloc(HostCall *c) { uint64_t v = A(0), n = A(1), r; if (!v) { h_malloc(c); return; } if (!owned(c, v)) return; if (!n) { hostFree(c->rt, v); ret(c, 0); return; } r = hostRealloc(c->rt, v, n); if (!r) setErrno(c, 12); ret(c, r); }
static void h_callnewh(HostCall *c) { ret32(c, 0); } // no new handler is installed: _set_new_handler is not among the imports
static void h_newmode(HostCall *c) { int m = argI(c, 0); if (m != 0 && m != 1) { invalidParam(c, 22); ret32(c, 0xffffffffu); return; } uint32_t o = c->rt->new_mode; c->rt->new_mode = (uint32_t)m; ret32(c, o); }
// utility
static void u_bsearch(HostCall *c) { // (key, base, n, size, compare)
  uint64_t lo_ = 0, hi = A(2), f = A(4); while (lo_ < hi && ok(c)) { uint64_t k = lo_ + (hi - lo_) / 2, e = A(1) + k * A(3), a[2] = {A(0), e}; int32_t r = (int32_t)hostCallGuest(c, f, a, 2); if (!r) { ret(c, e); return; } if (r < 0) hi = k; else lo_ = k + 1; } ret(c, 0);
}
static void swap(HostCall *c, uint64_t a, uint64_t b, uint64_t n) { char x[512], y[512]; for (uint64_t at = 0, k; at < n; at += k) { k = n - at < 512 ? n - at : 512; if (!gread(c, a + at, x, k) || !gread(c, b + at, y, k) || !gwrite(c, a + at, y, k) || !gwrite(c, b + at, x, k)) return; } }
static void sift(HostCall *c, uint64_t i, uint64_t n, uint64_t base, uint64_t z, uint64_t f) {
  for (uint64_t k; (k = 2 * i + 1) < n && ok(c); i = k) {
    uint64_t a[2] = {base + k * z, base + (k + 1) * z}; if (k + 1 < n && (int32_t)hostCallGuest(c, f, a, 2) < 0) k++;
    a[0] = base + i * z; a[1] = base + k * z; if ((int32_t)hostCallGuest(c, f, a, 2) >= 0) return; swap(c, a[0], a[1], z);
  }
}
static void u_qsort(HostCall *c) { // heapsort in place: the comparison gets title addresses
  uint64_t base = A(0), n = A(1), z = A(2), f = A(3); if (n < 2) return; if (!z || !f || !base) { invalidParam(c, 22); return; }
  for (uint64_t i = n / 2; i-- > 0 && ok(c);) sift(c, i, n, base, z, f);
  for (uint64_t k = n; --k > 0 && ok(c);) { swap(c, base, base + k * z, z); sift(c, 0, k, base, z, f); }
}
static void u_rand(HostCall *c) { c->t->rand = (uint32_t)(c->t->rand * 214013u + 2531011u); ret32(c, (uint32_t)(c->t->rand >> 16) & 0x7fff); } // 0..RAND_MAX
static void u_srand(HostCall *c) { c->t->rand = argU(c, 0); }
// time. struct tm is nine ints.
static bool tmIn(HostCall *c, uint64_t va, struct tm *t) { int32_t v[9]; if (!gread(c, va, v, 36)) return false; *t = (struct tm){.tm_sec = v[0], .tm_min = v[1], .tm_hour = v[2], .tm_mday = v[3], .tm_mon = v[4], .tm_year = v[5], .tm_wday = v[6], .tm_yday = v[7], .tm_isdst = v[8]}; return true; }
static void tmOut(HostCall *c, uint64_t va, const struct tm *t) { int32_t v[9] = {t->tm_sec, t->tm_min, t->tm_hour, t->tm_mday, t->tm_mon, t->tm_year, t->tm_wday, t->tm_yday, t->tm_isdst}; gwrite(c, va, v, 36); }
static bool tRange(int64_t t) { return t >= 0 && t <= 32535215999ll + 86399; } // 1970 .. 3000
static void t_time(HostCall *c) { int64_t t = time(NULL); if (A(0)) p64(c, A(0), (uint64_t)t); ret(c, (uint64_t)t); }
static void t_diff(HostCall *c) { int64_t a = (int64_t)A(0), b = (int64_t)A(1); if (a < 0 || b < 0) { invalidParam(c, 22); retD(c, 0); return; } retD(c, (double)(a - b)); }
static void t_ftime(HostCall *c) { struct timeval v; struct timezone z; gettimeofday(&v, &z); struct { int64_t t; uint16_t ms; int16_t zone, dst, pad; } b = {v.tv_sec, (uint16_t)(v.tv_usec / 1000), (int16_t)z.tz_minuteswest, (int16_t)z.tz_dsttime, 0}; gwrite(c, A(0), &b, 14); }
static void t_gmtime(HostCall *c) { int64_t t = (int64_t)g64(c, A(0)); struct tm m; time_t tt = t; if (!tRange(t)) { setErrno(c, 22); ret(c, 0); return; } gmtime_r(&tt, &m); tmOut(c, c->t->block + HB_TM, &m); ret(c, c->t->block + HB_TM); }
static void tmS(HostCall *c, bool local) { if (!A(0) || !A(1)) { invalidParam(c, 22); ret32(c, 22); return; } int64_t t = (int64_t)g64(c, A(1)); struct tm m; time_t tt = t; if (!ok(c)) return; if (!tRange(t)) { gfill(c, A(0), 0xff, 36); setErrno(c, 22); ret32(c, 22); return; } if (local) localtime_r(&tt, &m); else gmtime_r(&tt, &m); tmOut(c, A(0), &m); ret32(c, 0); }
static void t_gmtime_s(HostCall *c) { tmS(c, false); } static void t_localtime_s(HostCall *c) { tmS(c, true); }
static void mk(HostCall *c, bool local) { struct tm m; if (!tmIn(c, A(0), &m)) return; time_t t = local ? mktime(&m) : timegm(&m); if (!tRange(t)) { setErrno(c, 22); ret(c, ~0ull); return; } tmOut(c, A(0), &m); ret(c, (uint64_t)t); }
static void t_mktime(HostCall *c) { mk(c, true); } static void t_mkgmtime(HostCall *c) { mk(c, false); }
static void t_strftime(HostCall *c) {
  struct tm m; uint64_t cap = A(1), n; if (!A(0) || !cap || !A(2) || !A(3)) { invalidParam(c, 22); ret(c, 0); return; } const char *f = gstr(c, 0, A(2), ~0ull, &n); if (!tmIn(c, A(3), &m)) return;
  for (const char *p = f; *p; p++) if (*p == '%') { if (p[1] == '#' || !p[1] || !strchr("aAbBcCdDeFgGhHIjmMnprRStTuUVwWxXyYzZ%", p[1])) { hostTrap(c, "strftime %%%c", p[1]); return; } p++; }
  if (cap > 1 << 20) cap = 1 << 20;
  char *b = hostScratch(c->t, 1, cap); size_t k = *f ? strftime_l(b, cap, f, &m, LC_C_LOCALE) : 0; if (!k && *f) { p8(c, A(0), 0); setErrno(c, 34); ret(c, 0); return; } b[k] = 0; gwrite(c, A(0), b, k + 1); ret(c, k);
}
// locale: only "C"
static void l_thread(HostCall *c) { int t = argI(c, 0); if (t != 0 && t != 1 && t != 2 && t != -1) { invalidParam(c, 22); ret32(c, 0xffffffffu); return; } ret32(c, 2); } // _DISABLE_PER_THREAD_LOCALE was in force; with one locale both modes are the same
static void l_conv(HostCall *c) { // struct lconv: 10 char *, 8 char, 8 wchar_t *
  HostRt *rt = c->rt; pthread_mutex_lock(&rt->mu);
  if (!rt->lconv_va) { uint64_t dot = gdup(c, ".\0\0\0\0\0\0", 8), wdot = gdup(c, u".\0\0\0", 8), e = dot + 1, we = wdot + 2, p[19]; for (int i = 0; i < 10; i++) p[i] = i ? e : dot; memset(&p[10], 127, 8); for (int i = 0; i < 8; i++) p[11 + i] = i ? we : wdot; rt->lconv_va = gdup(c, p, sizeof p); }
  pthread_mutex_unlock(&rt->mu); ret(c, rt->lconv_va);
}
// filesystem
static void f_wstat(HostCall *c) { // struct _stat64, 56 bytes
  char *p = hostPathW(c, A(0)); struct stat s; if (!p && !ok(c)) return; int e = p ? stat(p, &s) : -1; free(p); if (e) { setErrno(c, 2); ret32(c, 0xffffffffu); return; }
  struct { uint32_t dev; uint16_t ino, mode; int16_t nlink, uid, gid, pad; uint32_t rdev; int64_t size, a, m, ct; } o = {.mode = (uint16_t)((S_ISDIR(s.st_mode) ? 0x4000 | 0111 * 1 : 0x8000) | 0444 | (s.st_mode & S_IWUSR ? 0222 : 0)), .nlink = 1, .size = S_ISDIR(s.st_mode) ? 0 : s.st_size, .a = s.st_atime, .m = s.st_mtime, .ct = s.st_birthtime};
  _Static_assert(sizeof o == 56 && offsetof(__typeof__(o), size) == 24, "_stat64"); gwrite(c, A(1), &o, 56); ret32(c, 0);
}
static void f_remove(HostCall *c) { char *p = hostPathA(c, A(0)); if (!p && !ok(c)) return; struct stat s; int e = p ? 0 : ENOENT; if (p && stat(p, &s)) e = errno; else if (p && S_ISDIR(s.st_mode)) e = EACCES; else if (p && unlink(p)) e = errno; free(p); if (e) setErrno(c, msErrno(e)); ret32(c, e ? 0xffffffffu : 0); }
static void f_lock(HostCall *c) { HostFile *f = hostFileOf(c, A(0)); if (f) pthread_mutex_lock(&f->mu); }
static void f_unlock(HostCall *c) { HostFile *f = hostFileOf(c, A(0)); if (f && pthread_mutex_unlock(&f->mu)) hostTrap(c, "the stream is not locked by this thread"); }
// runtime
static void r_errno(HostCall *c) { ret(c, c->t->block + HB_ERRNO); }
static void r_get_errno(HostCall *c) { if (!A(0)) { invalidParam(c, 22); ret32(c, 22); return; } p32(c, A(0), g32(c, c->t->block + HB_ERRNO)); ret32(c, 0); }
static void r_set_errno(HostCall *c) { setErrno(c, argI(c, 0)); ret32(c, 0); }
static void r_initterm(HostCall *c) { for (uint64_t p = A(0), e = A(1); p < e && ok(c); p += 8) { uint64_t f = g64(c, p); if (f) hostCallGuest(c, f, NULL, 0); } }
static void r_initterm_e(HostCall *c) { for (uint64_t p = A(0), e = A(1); p < e && ok(c); p += 8) { uint64_t f = g64(c, p); uint32_t r = f ? (uint32_t)hostCallGuest(c, f, NULL, 0) : 0; if (r) { ret32(c, r); return; } } ret32(c, 0); }
static void push(HostCall *c, uint64_t **v, uint32_t *n, uint32_t *cap, uint64_t f) { pthread_mutex_lock(&c->rt->mu); if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *v = realloc(*v, *cap * 8ull); } (*v)[(*n)++] = f; pthread_mutex_unlock(&c->rt->mu); }
static void r_atexit(HostCall *c) { if (!A(0)) { ret32(c, 0xffffffffu); return; } push(c, &c->rt->atexit, &c->rt->natexit, &c->rt->catexit, A(0)); ret32(c, 0); }
static void r_quick(HostCall *c) { if (!A(0)) { ret32(c, 0xffffffffu); return; } push(c, &c->rt->quick, &c->rt->nquick, &c->rt->cquick, A(0)); ret32(c, 0); }
void hostRunAtexit(HostCall *c) { for (;;) { pthread_mutex_lock(&c->rt->mu); uint64_t f = c->rt->natexit ? c->rt->atexit[--c->rt->natexit] : 0; pthread_mutex_unlock(&c->rt->mu); if (!f || !ok(c)) return; hostCallGuest(c, f, NULL, 0); } }
// _onexit_table_t: first, last, end. The pointers are stored plainly: nothing but these functions reads them.
static void o_init(HostCall *c) { uint64_t z[3] = {0}; if (!A(0)) { ret32(c, 0xffffffffu); return; } gwrite(c, A(0), z, 24); ret32(c, 0); }
static void o_add(HostCall *c) {
  uint64_t t[3]; if (!A(0)) { ret32(c, 0xffffffffu); return; } pthread_mutex_lock(&c->rt->mu);
  if (gread(c, A(0), t, 24)) {
    if (t[1] == t[2]) { uint64_t n = t[1] - t[0], m = n ? n * 2 : 256, v = t[0] ? hostRealloc(c->rt, t[0], m) : hostMalloc(c->rt, m); if (v) t[0] = v, t[1] = v + n, t[2] = v + m; }
    if (t[1] == t[2]) ret32(c, 0xffffffffu); else { p64(c, t[1], A(1)); t[1] += 8; gwrite(c, A(0), t, 24); ret32(c, 0); }
  }
  pthread_mutex_unlock(&c->rt->mu);
}
static void o_run(HostCall *c) {
  uint64_t t[3], z[3] = {0}; if (!A(0)) { ret32(c, 0xffffffffu); return; } if (!gread(c, A(0), t, 24)) return; ret32(c, 0); if (!t[0]) return;
  for (;;) { if (!gread(c, A(0), t, 24)) return; if (t[1] == t[0]) break; uint64_t f = g64(c, t[1] - 8); p64(c, A(0) + 8, t[1] - 8); if (f) hostCallGuest(c, f, NULL, 0); if (!ok(c)) return; }
  hostFree(c->rt, t[0]); gwrite(c, A(0), z, 24); ret32(c, 0);
}
static void r_exit(HostCall *c) { int code = argI(c, 0); if (c->t->thread_exit_cb) { uint64_t a[3] = {0, 0, 0}; hostCallGuest(c, c->t->thread_exit_cb, a, 3); } hostRunAtexit(c); fflush(NULL); hostExit(c, "exit", code, NULL); }
static void r__exit(HostCall *c) { hostExit(c, "_exit", argI(c, 0), NULL); }
static void r_cexit(HostCall *c) { hostRunAtexit(c); fflush(NULL); }
static void r_c_exit(HostCall *c) { (void)c; fflush(NULL); } // quick cleanup: flush, run nothing
static void r_abort(HostCall *c) { hostExit(c, "abort", 3, NULL); }
static void r_terminate(HostCall *c) { hostExit(c, "terminate", 3, NULL); }
static void r_invalid(HostCall *c) { if (c->rt->invalid_handler) { uint64_t a[5] = {0}; hostCallGuest(c, c->rt->invalid_handler, a, 5); } else hostExit(c, "fastfail", 5, "invalid parameter"); }
static void r_invalid_nr(HostCall *c) { r_invalid(c); if (ok(c)) hostExit(c, "fastfail", 5, "invalid parameter, noreturn"); }
static void r_watson(HostCall *c) { hostExit(c, "fastfail", 5, "_invoke_watson"); }
static void r_wassert(HostCall *c) { uint64_t n; char b[900], f[300]; const uint16_t *w = gwstr(c, 0, A(0), 200, &n); b[utf16to8(w, n, b, 700, NULL)] = 0; w = gwstr(c, 0, A(1), 80, &n); f[utf16to8(w, n, f, 299, NULL)] = 0; if (!ok(c)) return; size_t k = strlen(b); snprintf(b + k, sizeof b - k, ", %s:%u", f, argU(c, 2)); hostExit(c, "abort", 3, b); }
static void r_set_invalid(HostCall *c) { uint64_t o = c->rt->invalid_handler; c->rt->invalid_handler = A(0); ret(c, o); }
static void r_apptype(HostCall *c) { c->rt->app_type = argU(c, 0); }
static void r_threadcb(HostCall *c) { c->t->thread_exit_cb = A(0); }
static void r_filter_exe(HostCall *c) { ret32(c, 0); } // EXCEPTION_CONTINUE_SEARCH: no signal() action is installed (signal is not imported)
static void r_filter_dll(HostCall *c) { ret32(c, 0); }
static void r_strerror(HostCall *c) {
  static const char *const t[43] = {"No error", "Operation not permitted", "No such file or directory", "No such process", "Interrupted function call", "Input/output error", "No such device or address", "Arg list too long", "Exec format error", "Bad file descriptor", "No child processes", "Resource temporarily unavailable", "Not enough space", "Permission denied", "Bad address", "Unknown error", "Resource device", "File exists", "Improper link", "No such device", "Not a directory", "Is a directory", "Invalid argument", "Too many open files in system", "Too many open files", "Inappropriate I/O control operation", "Unknown error", "File too large", "No space left on device", "Invalid seek", "Read-only file system", "Too many links", "Broken pipe", "Domain error", "Result too large", "Unknown error", "Resource deadlock avoided", "Unknown error", "Filename too long", "No locks available", "Function not implemented", "Directory not empty", "Illegal byte sequence"};
  int e = argI(c, 0); const char *s = e >= 0 && e < 43 ? t[e] : "Unknown error"; gwrite(c, c->t->block + HB_STRERROR, s, strlen(s) + 1); ret(c, c->t->block + HB_STRERROR);
}
static void argv(HostCall *c) { // the documented command line rules: quotes, and backslashes before a quote
  HostRt *rt = c->rt; pthread_mutex_lock(&rt->mu);
  if (!rt->argc_va) {
    const char *s = rt->o.command_line; char *b = malloc(strlen(s) + 2); uint64_t v[128]; uint32_t n = 0;
    while (*s && n < 127) { while (*s == ' ' || *s == '\t') s++; if (!*s) break; size_t k = 0; bool q = false;
      for (; *s && (q || (*s != ' ' && *s != '\t'));) { size_t bs = 0; while (n && *s == '\\') bs++, s++; if (*s == '"') { for (size_t i = 0; i < bs / 2; i++) b[k++] = '\\'; if (bs & 1) b[k++] = '"'; else q = !q; s++; } else { while (bs--) b[k++] = '\\'; if (*s && (q || (*s != ' ' && *s != '\t'))) b[k++] = *s++; } }
      b[k] = 0; v[n++] = gdup(c, b, k + 1); }
    free(b); v[n] = 0; uint64_t arr = gdup(c, v, (n + 1) * 8ull), cell[2] = {n, arr}; rt->argv_va = gdup(c, cell, 16) ; rt->argc_va = rt->argv_va; rt->argv_va += 8;
  }
  pthread_mutex_unlock(&rt->mu);
}
static void r_argc(HostCall *c) { argv(c); ret(c, c->rt->argc_va); }
static void r_argv(HostCall *c) { argv(c); ret(c, c->rt->argv_va); }
static void r_conf(HostCall *c) { if (argU(c, 0) > 2) { invalidParam(c, 22); ret32(c, 22); return; } argv(c); ret32(c, 0); }
static void r_env(HostCall *c) { ret32(c, 0); } // the environment is empty: no getenv or environ is imported
static void r_winmain(HostCall *c) { // the command line past the program's name
  HostRt *rt = c->rt; const char *s = rt->o.command_line; bool q = false; while (*s && (q || *s > ' ')) { if (*s == '"') q = !q; s++; } while (*s == ' ' || *s == '\t') s++;
  pthread_mutex_lock(&rt->mu); if (!rt->cmdw_va) rt->cmdw_va = gdup(c, s, strlen(s) + 1); pthread_mutex_unlock(&rt->mu); ret(c, rt->cmdw_va);
}
#define U(n, f) D("ucrt", n, f)
#define UM(f) D("ucrt", #f, m_##f)
const HostDef host_ucrt_defs[] = {
  UM(acos), UM(acosf), UM(asin), UM(asinf), UM(atan), UM(atan2), UM(atan2f), UM(atanf), UM(cbrtf), UM(ceilf), UM(cos), UM(cosf), UM(erff), UM(exp), UM(exp2), UM(exp2f), UM(expf), UM(fmod), UM(fmodf), UM(log), UM(log10f), UM(log2), UM(log2f), UM(logf),
  UM(lroundf), UM(modf), UM(modff), UM(nextafterf), UM(nexttowardf), UM(pow), UM(powf), UM(remainderf), UM(sin), UM(sinf), UM(sinhf), UM(tan), UM(tanf), U("_dtest", m_dtest), U("_fdtest", m_fdtest), U("_fdsign", m_fdsign), U("_isnan", m_isnan), U("__setusermatherr", m_setuser),
  U("atoi", c_atoi), U("_wtoi", c_wtoi), U("atoll", c_atoll), U("strtol", c_strtol), U("strtoul", c_strtoul), U("strtoll", c_strtoll), U("strtoull", c_strtoull), U("_strtoi64", c_strtoll), U("_strtoui64", c_strtoull), U("wcstoull", c_wcstoull), U("strtod", c_strtod), U("strtof", c_strtof), U("atof", c_atof), U("_itoa", c_itoa), U("wcstombs", c_wcstombs),
  U("strcmp", s_strcmp), U("strncmp", s_strncmp), U("_stricmp", s_stricmp), U("_strnicmp", s_strnicmp), U("wcscmp", s_wcscmp), U("wcscoll", s_wcscoll), U("_wcsicoll", s_wcsicoll), U("_wcsnicmp", s_wcsnicmp), U("strlen", s_strlen), U("wcslen", s_wcslen), U("strcpy", s_strcpy), U("strcat", s_strcat), U("strncat", s_strncat), U("strncpy", s_strncpy), U("wcsncpy", s_wcsncpy),
  U("strcpy_s", s_strcpy_s), U("wcscpy_s", s_wcscpy_s), U("strcat_s", s_strcat_s), U("wcscat_s", s_wcscat_s), U("strncpy_s", s_strncpy_s), U("strcspn", s_strcspn), U("strpbrk", s_strpbrk), U("strtok", s_strtok), U("strtok_s", s_strtok_s), U("wcstok_s", s_wcstok_s), U("isalnum", i_alnum), U("isalpha", i_alpha), U("isdigit", i_digit), U("islower", i_lower), U("isspace", i_space), U("isxdigit", i_xdigit), U("tolower", i_tolower), U("toupper", i_toupper),
  U("malloc", h_malloc), U("calloc", h_calloc), U("free", h_free), U("realloc", h_realloc), U("_callnewh", h_callnewh), U("_set_new_mode", h_newmode), U("bsearch", u_bsearch), U("qsort", u_qsort), U("rand", u_rand), U("srand", u_srand),
  U("_time64", t_time), U("_difftime64", t_diff), U("_ftime64", t_ftime), U("_gmtime64", t_gmtime), U("_gmtime64_s", t_gmtime_s), U("_localtime64_s", t_localtime_s), U("_mktime64", t_mktime), U("_mkgmtime64", t_mkgmtime), U("strftime", t_strftime), U("_configthreadlocale", l_thread), U("localeconv", l_conv),
  U("_wstat64", f_wstat), U("remove", f_remove), U("_lock_file", f_lock), U("_unlock_file", f_unlock),
  U("_errno", r_errno), U("_get_errno", r_get_errno), U("_set_errno", r_set_errno), U("_initterm", r_initterm), U("_initterm_e", r_initterm_e), U("_crt_atexit", r_atexit), U("_crt_at_quick_exit", r_quick), U("_initialize_onexit_table", o_init), U("_register_onexit_function", o_add), U("_execute_onexit_table", o_run),
  U("exit", r_exit), U("_exit", r__exit), U("_cexit", r_cexit), U("_c_exit", r_c_exit), U("abort", r_abort), U("terminate", r_terminate), U("_invalid_parameter_noinfo", r_invalid), U("_invalid_parameter_noinfo_noreturn", r_invalid_nr), U("_invoke_watson", r_watson), U("_wassert", r_wassert), U("_set_invalid_parameter_handler", r_set_invalid), U("_set_app_type", r_apptype),
  U("_register_thread_local_exe_atexit_callback", r_threadcb), U("_seh_filter_exe", r_filter_exe), U("_seh_filter_dll", r_filter_dll), U("strerror", r_strerror), U("__p___argc", r_argc), U("__p___argv", r_argv), U("_configure_narrow_argv", r_conf), U("_initialize_narrow_environment", r_env), U("_get_narrow_winmain_command_line", r_winmain), {0}};
