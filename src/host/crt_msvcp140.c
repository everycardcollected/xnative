// msvcp140 for x64: locale, facets, streambuf, ios, streams, throwers. Object layouts follow the public C++ ABI and are asserted below.
#include <fcntl.h>
#include <unistd.h>
#include <wctype.h>
#include <xlocale.h>
#include "host_int.h"
#define A(i) hostArg(c, i)
// Layouts
typedef struct { uint64_t vf, stdstr; int32_t state, except, fmtfl, pad; int64_t prec, wide; uint64_t arr, calls, ploc; } XIosBase;
typedef struct { XIosBase b; uint64_t sb, tie; uint8_t fill[8]; } XIos;
typedef struct { uint64_t vf, gfirst, pfirst, igfirst, ipfirst, gnext, pnext, ignext, ipnext; int32_t gcount, pcount; uint64_t igcount, ipcount, plocale; } XBuf;
typedef struct { uint64_t pad, imp; } XLocale;
typedef struct { uint64_t vf; uint32_t refs, pad; } XFacet;
typedef struct { uint64_t ptr, nul; } XYarn;
typedef struct { XFacet f; uint64_t vec, count; int32_t cat; uint8_t xparent, pad[3]; XYarn name; } XLocimp;
typedef struct { int32_t lock, pad; XYarn days, months, wdays, wmonths, oldname, newname; } XLocinfo;
typedef struct { uint32_t page, mbcurmax; int32_t isc; uint8_t lead[32]; } XCvt;
typedef struct { int64_t off, fpos; uint32_t wchar; uint16_t byte, state; } XFpos;
typedef struct { XFacet f; uint32_t page, pad; uint64_t table; int32_t delfl, pad2; uint64_t name; XCvt cvt; uint32_t pad3; } XCtypeW;
typedef struct { uint64_t vf, what; uint8_t dofree, pad[7]; int32_t code, pad2; uint64_t cat; } XExc;
#define AT(T, m, o) _Static_assert(offsetof(T, m) == (o), #T "." #m)
#define SZ(T, n) _Static_assert(sizeof(T) == (n), "sizeof " #T)
SZ(XIosBase, 0x48); AT(XIosBase, stdstr, 8); AT(XIosBase, state, 0x10); AT(XIosBase, except, 0x14); AT(XIosBase, fmtfl, 0x18); AT(XIosBase, prec, 0x20); AT(XIosBase, wide, 0x28); AT(XIosBase, arr, 0x30); AT(XIosBase, calls, 0x38); AT(XIosBase, ploc, 0x40);
SZ(XIos, 0x60); AT(XIos, sb, 0x48); AT(XIos, tie, 0x50); AT(XIos, fill, 0x58);
SZ(XBuf, 0x68); AT(XBuf, gfirst, 8); AT(XBuf, pfirst, 0x10); AT(XBuf, igfirst, 0x18); AT(XBuf, ipfirst, 0x20); AT(XBuf, gnext, 0x28); AT(XBuf, pnext, 0x30); AT(XBuf, ignext, 0x38); AT(XBuf, ipnext, 0x40); AT(XBuf, gcount, 0x48); AT(XBuf, pcount, 0x4c); AT(XBuf, igcount, 0x50); AT(XBuf, ipcount, 0x58); AT(XBuf, plocale, 0x60);
SZ(XLocale, 0x10); AT(XLocale, imp, 8); SZ(XFacet, 0x10); AT(XFacet, refs, 8); SZ(XLocimp, 0x38); AT(XLocimp, vec, 0x10); AT(XLocimp, count, 0x18); AT(XLocimp, cat, 0x20); AT(XLocimp, xparent, 0x24); AT(XLocimp, name, 0x28);
SZ(XLocinfo, 0x68); AT(XLocinfo, days, 8); AT(XLocinfo, months, 0x18); AT(XLocinfo, wdays, 0x28); AT(XLocinfo, wmonths, 0x38); AT(XLocinfo, oldname, 0x48); AT(XLocinfo, newname, 0x58);
SZ(XCvt, 44); SZ(XFpos, 24); SZ(XCtypeW, 0x60); AT(XCtypeW, table, 0x18); AT(XCtypeW, name, 0x28); AT(XCtypeW, cvt, 0x30); AT(XExc, what, 8); AT(XExc, code, 0x18); AT(XExc, cat, 0x20); SZ(XExc, 0x28);
enum { // vbptr at 0; the virtual base follows a vtordisp at its offset - 4
  IS_IOS = 0x18, OS_IOS = 0x10, IOS_IOS = 0x20, IOS_OS = 0x10, IS_COUNT = 8,
  IS_BYTES = IS_IOS + sizeof(XIos), OS_BYTES = OS_IOS + sizeof(XIos), IOS_BYTES = IOS_IOS + sizeof(XIos)
};
_Static_assert(IS_BYTES == 0x78 && OS_BYTES == 0x70 && IOS_BYTES == 0x80, "stream sizes");
enum { B_DTOR, B_LOCK, B_UNLOCK, B_OVERFLOW, B_PBACKFAIL, B_SHOWMANYC, B_UNDERFLOW, B_UFLOW, B_XSGETN, B_XSPUTN, B_SEEKOFF, B_SEEKPOS, B_SETBUF, B_SYNC, B_IMBUE, B_SLOTS };
enum { GOOD = 0, EOFB = 1, FAIL = 2, BAD = 4, F_SKIPWS = 1, F_UNITBUF = 2, F_UPPER = 4, F_SHOWBASE = 8, F_SHOWPOINT = 0x10, F_SHOWPOS = 0x20, F_LEFT = 0x40, F_INTERNAL = 0x100, F_OCT = 0x400, F_HEX = 0x800, F_SCI = 0x1000, F_FIXED = 0x2000 };
enum { VT_IOSBASE, VT_IOS, VT_WIOS, VT_IS, VT_OS, VT_IOS2, VT_WOS, VT_WIOS2, VT_BUF, VT_WBUF, VT_LOCIMP, VT_CODECVT, VT_CTYPEW, VT_CAT, VT_N };
typedef struct { uint64_t vt[VT_N], vb_is, vb_os, vb_ios0, vb_ios1, idcnt, id_codecvt, id_ctypew, cat; uint64_t exc_vt[THROW_KINDS], exc_ti[THROW_KINDS]; uint64_t syserr[256]; } Msvc;
#define M(c) ((Msvc *)(c)->rt->msvc)
#define OFF(T, m) offsetof(T, m)
static uint64_t vcall(HostCall *c, uint64_t o, int slot, int n, const uint64_t *more) { uint64_t a[8] = {o}; for (int i = 0; i < n; i++) a[1 + i] = more[i]; uint64_t f = g64(c, g64(c, o) + 8ull * (uint64_t)slot); return ok(c) ? hostCallGuest(c, f, a, n + 1) : 0; }
#define VC(o, s, ...) vcall(c, o, s, (int)(sizeof(uint64_t[]){__VA_ARGS__} / 8), (uint64_t[]){__VA_ARGS__})
#define VC0(o, s) vcall(c, o, s, 0, NULL)
// Tables in title memory
typedef struct { const char *name; int contained, m, p, v; } Base;
static uint64_t typeDesc(HostRt *rt, const char *name) { // one per name
  static const uint64_t zero[2] = {0, 0}; uint64_t v = hostData(rt, 16 + strlen(name) + 1, 8); hostWrite(rt, v, zero, 16); hostWrite(rt, v + 16, name, strlen(name) + 1); return v;
}
static uint64_t col(HostRt *rt, const Base *b, int n, uint32_t off, uint32_t cd) { // locator, hierarchy and base descriptors; every RVA from rt->data
#define RVA(x) ((uint32_t)((x) - rt->data))
  uint32_t arr[16], first = 0; uint64_t a = hostData(rt, 4ull * (uint64_t)n, 4), h = hostData(rt, 16, 4), l = hostData(rt, 24, 8);
  for (int i = 0; i < n; i++) { uint64_t t = typeDesc(rt, b[i].name), d = hostData(rt, 28, 4); if (!i) first = RVA(t); uint32_t w[7] = {RVA(t), (uint32_t)b[i].contained, (uint32_t)b[i].m, (uint32_t)b[i].p, (uint32_t)b[i].v, 0x40, RVA(h)}; hostWrite(rt, d, w, 28); arr[i] = RVA(d); }
  bool virt = false; for (int i = 0; i < n; i++) virt |= b[i].p >= 0;
  uint32_t hi[4] = {0, virt ? 3 : 0, (uint32_t)n, RVA(a)}, lo[6] = {1, off, cd, first, RVA(h), RVA(l)}; hostWrite(rt, a, arr, 4ull * (uint64_t)n); hostWrite(rt, h, hi, 16); hostWrite(rt, l, lo, 24); return l;
}
static uint64_t vtable(HostRt *rt, uint64_t locator, const char *const *slot, int n) { uint64_t v = hostData(rt, 8ull * (uint64_t)(n + 1), 8); hostWrite(rt, v, &locator, 8); for (int i = 0; i < n; i++) { uint64_t t = hostThunk(rt, "msvcp", slot[i]); hostWrite(rt, v + 8 + 8ull * (uint64_t)i, &t, 8); } return v + 8; }
// Facets and locales
static void facetRef(HostCall *c, uint64_t f, int by, uint32_t *now) { pthread_mutex_lock(&c->rt->mu); uint32_t n = g32(c, f + 8); if (n != ~0u) { n += (uint32_t)by; p32(c, f + 8, n); } pthread_mutex_unlock(&c->rt->mu); *now = n; }
static void f_incref(HostCall *c) { uint32_t n; facetRef(c, A(0), 1, &n); }
static void f_decref(HostCall *c) { uint32_t n; uint64_t f = A(0); facetRef(c, f, -1, &n); ret(c, n ? 0 : f); }
static void drop(HostCall *c, uint64_t f) { if (!f) return; uint64_t d = VC0(f, 2); if (d) VC(d, 0, 1); }
static void f_dtor(HostCall *c) { if (argU(c, 1) & 1) hostFree(c->rt, A(0)); ret(c, A(0)); }
static void yarnFree(HostCall *c, uint64_t y) { uint64_t p = g64(c, y); if (p && hostSize(c->rt, p) >= 0) hostFree(c->rt, p); p64(c, y, 0); }
static void yarnSet(HostCall *c, uint64_t y, const char *s) { yarnFree(c, y); if (s) p64(c, y, gdup(c, s, strlen(s) + 1)); }
static void li_dtor(HostCall *c) { uint64_t l = A(0), v = g64(c, l + OFF(XLocimp, vec)), n = g64(c, l + OFF(XLocimp, count)); for (uint64_t i = 0; i < n && ok(c); i++) drop(c, g64(c, v + 8 * i)); if (v) hostFree(c->rt, v); yarnFree(c, l + OFF(XLocimp, name)); if (argU(c, 1) & 1) hostFree(c->rt, l); ret(c, l); }
static uint64_t newLocimp(HostCall *c, int xparent, const char *name) { XLocimp l = {.f = {M(c)->vt[VT_LOCIMP], 1, 0}, .xparent = (uint8_t)xparent}; uint64_t v = gdup(c, &l, sizeof l); if (name && v) yarnSet(c, v + OFF(XLocimp, name), name); if (!v) hostThrow(c, THROW_BAD_ALLOC, "bad allocation", 0); return v; }
static uint64_t global(HostCall *c) {
  hostMtxLock(c, 0);
  if (!c->rt->global_locale) { uint64_t l = newLocimp(c, 0, "C"); if (ok(c)) { p32(c, l + OFF(XLocimp, cat), 0x3f); p32(c, l + 8, 2); XLocale k = {0, l}; c->rt->classic_locale = gdup(c, &k, 16); c->rt->global_locale = l; } }
  hostMtxUnlock(c, 0); return c->rt->global_locale;
}
static void l_init(HostCall *c) { uint64_t g = global(c); if (A(0) & 0xff && g) VC0(g, 1); ret(c, g); }
static void l_getglobal(HostCall *c) { ret(c, c->rt->global_locale); }
static void l_classic(HostCall *c) { global(c); ret(c, c->rt->classic_locale); }
static void l_newimp(HostCall *c) { ret(c, newLocimp(c, A(0) & 0xff ? 1 : 0, NULL)); }
static void l_id(HostCall *c) { hostMtxLock(c, 0); uint64_t v = g64(c, A(0)); if (!v && ok(c)) { v = g32(c, M(c)->idcnt) + 1; p32(c, M(c)->idcnt, (uint32_t)v); p64(c, A(0), v); } hostMtxUnlock(c, 0); ret(c, v); }
static void lockit(HostCall *c) { int k = argI(c, 1); if (k < 0 || k > 7) { hostTrap(c, "_Lockit(%d)", k); return; } p32(c, A(0), (uint32_t)k); if (!ok(c)) return; hostMtxLock(c, (uint64_t)k); ret(c, A(0)); }
static void unlockit(HostCall *c) { uint32_t k = g32(c, A(0)); if (!ok(c)) return; if (k > 7) { hostTrap(c, "~_Lockit(%u)", k); return; } hostMtxUnlock(c, k); }
static void yarn_set(HostCall *c) { uint64_t n; if (!A(1)) yarnFree(c, A(0)); else { const char *s = gstr(c, 0, A(1), ~0ull, &n); if (ok(c)) yarnSet(c, A(0), s); } ret(c, A(0)); }
static void li_ctor(HostCall *c) { // _Locinfo(int, const char *)
  XLocinfo z = {0}; const char *s = gstr(c, 0, A(2), 256, NULL); if (!ok(c)) return; if (*s && strcmp(s, "C") && strcmp(s, "*")) { hostTrap(c, "locale \"%s\"", s); return; }
  char n[8]; snprintf(n, sizeof n, "%s", *s == '*' ? "*" : "C"); if (!gwrite(c, A(0), &z, sizeof z)) return; hostMtxLock(c, 0); yarnSet(c, A(0) + OFF(XLocinfo, oldname), "C"); yarnSet(c, A(0) + OFF(XLocinfo, newname), n); ret(c, A(0));
}
static void li_done(HostCall *c) { for (int i = 0; i < 6; i++) yarnFree(c, A(0) + OFF(XLocinfo, days) + 16ull * (uint64_t)i); if (ok(c)) hostMtxUnlock(c, 0); }
static void li_cvt(HostCall *c) { XCvt v = {.mbcurmax = 1, .isc = 1}; gwrite(c, A(1), &v, sizeof v); ret(c, A(1)); }
static void wnames(HostCall *c, size_t y, const char *s) { uint64_t at = A(0) + y, p = g64(c, at); if (!p && ok(c)) { uint16_t w[256]; size_t n = strlen(s) + 1; for (size_t i = 0; i < n; i++) w[i] = (uint8_t)s[i]; p = gdup(c, w, n * 2); p64(c, at, p); } ret(c, p); }
static void li_days(HostCall *c) { wnames(c, OFF(XLocinfo, wdays), ":Sun:Sunday:Mon:Monday:Tue:Tuesday:Wed:Wednesday:Thu:Thursday:Fri:Friday:Sat:Saturday"); }
static void li_months(HostCall *c) { wnames(c, OFF(XLocinfo, wmonths), ":Jan:January:Feb:February:Mar:March:Apr:April:May:May:Jun:June:Jul:July:Aug:August:Sep:September:Oct:October:Nov:November:Dec:December"); }
// codecvt<char, char, _Mbstatet>: no conversion. Slots: dtor, incref, decref, always_noconv, max_length, encoding, in, out, unshift, length
static void cv_getcat(HostCall *c) { if (A(0) && !g64(c, A(0))) { XFacet f = {M(c)->vt[VT_CODECVT], 0, 0}; p64(c, A(0), gdup(c, &f, 16)); } ret(c, 2); } // LC_CTYPE
static void cv_true(HostCall *c) { ret(c, 1); }
static void cv_inout(HostCall *c) { p64(c, A(4), A(2)); p64(c, A(7), A(5)); ret(c, 3); }
static void cv_unshift_(HostCall *c) { p64(c, A(4), A(2)); ret(c, 3); }
static void cv_length(HostCall *c) { uint64_t n = A(3) - A(2), m = A(4); ret32(c, (uint32_t)(n < m ? n : m)); } // (this, state, first, last, max)
static void cv_always(HostCall *c) { ret(c, VC0(A(0), 3) & 0xff); }
static void fwd(HostCall *c, int slot, int n) { uint64_t a[8]; for (int i = 1; i < n; i++) a[i - 1] = A(i); if (ok(c)) ret(c, vcall(c, A(0), slot, n - 1, a)); }
static void cv_in(HostCall *c) { fwd(c, 6, 8); } static void cv_out(HostCall *c) { fwd(c, 7, 8); } static void cv_unshift(HostCall *c) { fwd(c, 8, 5); }
// ctype<wchar_t>. Overloads of one name are in the vtable in reverse order of declaration: the range form first.
static uint16_t cmask(uint16_t w) { uint32_t m = 0; if (w < 128) { char k = (char)w; if (k >= 'A' && k <= 'Z') m |= 0x101; if (k >= 'a' && k <= 'z') m |= 0x102; if (k >= '0' && k <= '9') m |= 4; if (k == ' ' || (k >= 9 && k <= 13)) m |= 8; if (k == ' ' || k == 9) m |= 0x40; if (k < 32 || k == 127) m |= 0x20; if (strchr("0123456789abcdefABCDEF", k) && k) m |= 0x80; if (k > 32 && k < 127 && !(m & 0x107)) m |= 0x10; } else if (iswalpha_l(w, LC_C_LOCALE)) m |= 0x100; return (uint16_t)m; }
static uint16_t cw(HostCall *c, int i) { return (uint16_t)A(i); }
static void ct_getcat(HostCall *c) { if (A(0) && !g64(c, A(0))) { XCtypeW f = {.f = {M(c)->vt[VT_CTYPEW], 0, 0}, .cvt = {.mbcurmax = 1, .isc = 1}}; p64(c, A(0), gdup(c, &f, sizeof f)); } ret(c, 2); }
static void ct_is(HostCall *c) { ret(c, (cmask(cw(c, 2)) & A(1)) != 0); }
static void ct_is_range(HostCall *c) { uint64_t p = A(1); for (; p != A(2) && ok(c); p += 2) p16(c, A(3) + (p - A(1)), cmask(g16(c, p))); ret(c, p); }
static void ct_scan(HostCall *c, bool want) { uint64_t p = A(2); for (; p != A(3) && ok(c); p += 2) if (((cmask(g16(c, p)) & A(1)) != 0) == want) break; ret(c, p); }
static void ct_scan_is(HostCall *c) { ct_scan(c, true); } static void ct_scan_not(HostCall *c) { ct_scan(c, false); }
static uint16_t lower(uint16_t w) { return w >= 'A' && w <= 'Z' ? w + 32 : w; } static uint16_t upper(uint16_t w) { return w >= 'a' && w <= 'z' ? w - 32 : w; }
static void ct_lo(HostCall *c) { ret(c, lower(cw(c, 1))); } static void ct_up(HostCall *c) { ret(c, upper(cw(c, 1))); }
static void ct_lo_r(HostCall *c) { uint64_t p = A(1); for (; p != A(2) && ok(c); p += 2) p16(c, p, lower(g16(c, p))); ret(c, p); }
static void ct_up_r(HostCall *c) { uint64_t p = A(1); for (; p != A(2) && ok(c); p += 2) p16(c, p, upper(g16(c, p))); ret(c, p); }
static void ct_widen(HostCall *c) { ret(c, A(1) & 0xff); }
static void ct_widen_r(HostCall *c) { uint64_t p = A(1), o = A(3); for (; p != A(2) && ok(c); p++, o += 2) p16(c, o, g8(c, p)); ret(c, p); }
static void ct_narrow(HostCall *c) { ret(c, cw(c, 1) < 256 ? cw(c, 1) : A(2) & 0xff); }
static void ct_narrow_r(HostCall *c) { uint64_t p = A(1), o = A(4); for (; p != A(2) && ok(c); p += 2, o++) { uint16_t w = g16(c, p); p8(c, o, w < 256 ? (uint8_t)w : (uint8_t)A(3)); } ret(c, p); }
static void ct_widen_call(HostCall *c) { ret(c, VC(A(0), 12, A(1)) & 0xffff); }
// basic_streambuf. W: units of 2 bytes
#define FLD(m) (b + OFF(XBuf, m))
static uint64_t ind(HostCall *c, uint64_t at) { return g64(c, g64(c, at)); }
static int32_t icount(HostCall *c, uint64_t at) { return (int32_t)g32(c, g64(c, at)); }
static void setIP(HostCall *c, uint64_t at, uint64_t v) { p64(c, g64(c, at), v); }
static void setIC(HostCall *c, uint64_t at, int64_t n) { p32(c, g64(c, at), (uint32_t)n); }
static void setg_(HostCall *c, uint64_t b, uint64_t f, uint64_t n, uint64_t e, int w) { setIP(c, FLD(igfirst), f); setIP(c, FLD(ignext), n); setIC(c, FLD(igcount), (int64_t)(e - n) / w); }
static void setp_(HostCall *c, uint64_t b, uint64_t f, uint64_t n, uint64_t e, int w) { setIP(c, FLD(ipfirst), f); setIP(c, FLD(ipnext), n); setIC(c, FLD(ipcount), (int64_t)(e - n) / w); }
static void bufInit(HostCall *c, uint64_t b) { p64(c, FLD(igfirst), FLD(gfirst)); p64(c, FLD(ipfirst), FLD(pfirst)); p64(c, FLD(ignext), FLD(gnext)); p64(c, FLD(ipnext), FLD(pnext)); p64(c, FLD(igcount), FLD(gcount)); p64(c, FLD(ipcount), FLD(pcount)); setp_(c, b, 0, 0, 0, 1); setg_(c, b, 0, 0, 0, 1); }
static uint64_t newLocale(HostCall *c, uint64_t imp) { XLocale l = {0, imp}; VC0(imp, 1); return gdup(c, &l, 16); }
static void freeLocale(HostCall *c, uint64_t at) { uint64_t l = g64(c, at); if (l && ok(c)) { drop(c, g64(c, l + 8)); hostFree(c->rt, l); p64(c, at, 0); } }
static void bufCtor(HostCall *c, int vt) { uint64_t b = A(0); XBuf z = {.vf = M(c)->vt[vt]}; gwrite(c, b, &z, sizeof z); p64(c, FLD(plocale), newLocale(c, global(c))); bufInit(c, b); ret(c, b); }
static void b_ctor(HostCall *c) { bufCtor(c, VT_BUF); } static void b_wctor(HostCall *c) { bufCtor(c, VT_WBUF); }
static void bufDtor(HostCall *c, int vt) { uint64_t b = A(0); p64(c, b, M(c)->vt[vt]); freeLocale(c, FLD(plocale)); }
static void b_dtor(HostCall *c) { bufDtor(c, VT_BUF); } static void b_wdtor(HostCall *c) { bufDtor(c, VT_WBUF); }
static void b_del(HostCall *c) { bufDtor(c, VT_BUF); if (argU(c, 1) & 1) hostFree(c->rt, A(0)); ret(c, A(0)); } static void b_wdel(HostCall *c) { bufDtor(c, VT_WBUF); if (argU(c, 1) & 1) hostFree(c->rt, A(0)); ret(c, A(0)); }
static void b_init(HostCall *c) { bufInit(c, A(0)); }
#define B const uint64_t b = A(0)
static void b_eback(HostCall *c) { B; ret(c, ind(c, FLD(igfirst))); } static void b_gptr(HostCall *c) { B; ret(c, ind(c, FLD(ignext))); } static void b_pptr(HostCall *c) { B; ret(c, ind(c, FLD(ipnext))); }
static void b_egptr(HostCall *c) { B; ret(c, ind(c, FLD(ignext)) + (uint64_t)(int64_t)icount(c, FLD(igcount))); } static void b_epptr(HostCall *c) { B; ret(c, ind(c, FLD(ipnext)) + (uint64_t)(int64_t)icount(c, FLD(ipcount))); }
static uint64_t inc(HostCall *c, uint64_t n, uint64_t k, int w) { uint64_t p = ind(c, n); setIC(c, k, (int64_t)icount(c, k) - 1); setIP(c, n, p + (uint64_t)w); return p; }
static void b_gninc(HostCall *c) { B; ret(c, inc(c, FLD(ignext), FLD(igcount), 1)); } static void b_pninc(HostCall *c) { B; ret(c, inc(c, FLD(ipnext), FLD(ipcount), 1)); } static void b_wpninc(HostCall *c) { B; ret(c, inc(c, FLD(ipnext), FLD(ipcount), 2)); }
static void b_gbump(HostCall *c) { B; int n = argI(c, 1); setIC(c, FLD(igcount), (int64_t)icount(c, FLD(igcount)) - n); setIP(c, FLD(ignext), ind(c, FLD(ignext)) + (uint64_t)(int64_t)n); }
static void b_setg(HostCall *c) { setg_(c, A(0), A(1), A(2), A(3), 1); } static void b_setp2(HostCall *c) { setp_(c, A(0), A(1), A(1), A(2), 1); } static void b_setp3(HostCall *c) { setp_(c, A(0), A(1), A(2), A(3), 1); }
static uint32_t eofOf(int w) { return w == 1 ? 0xffffffffu : 0xffff; }
static int32_t avail(HostCall *c, uint64_t n, uint64_t k) { if (!ind(c, n)) return 0; int32_t v = icount(c, k); return v > 0 ? v : 0; }
static uint32_t load1(HostCall *c, uint64_t p, int w) { return w == 1 ? g8(c, p) : g16(c, p); }
static uint32_t ch_(uint64_t v, int w) { return w == 1 ? (uint32_t)v : (uint32_t)v & 0xffff; }
static uint32_t sgetc(HostCall *c, uint64_t b, int w) { return avail(c, FLD(ignext), FLD(igcount)) ? load1(c, ind(c, FLD(ignext)), w) : ch_(VC0(b, B_UNDERFLOW), w); }
static uint32_t sbumpc(HostCall *c, uint64_t b, int w) { return avail(c, FLD(ignext), FLD(igcount)) ? load1(c, inc(c, FLD(ignext), FLD(igcount), w), w) : ch_(VC0(b, B_UFLOW), w); }
static uint32_t sputc(HostCall *c, uint64_t b, uint32_t v, int w) { if (!avail(c, FLD(ipnext), FLD(ipcount))) return ch_(VC(b, B_OVERFLOW, w == 1 ? v & 0xff : v & 0xffff), w); uint64_t p = inc(c, FLD(ipnext), FLD(ipcount), w); if (w == 1) p8(c, p, (uint8_t)v); else p16(c, p, (uint16_t)v); return w == 1 ? v & 0xff : v & 0xffff; }
static void b_sbumpc(HostCall *c) { ret32(c, sbumpc(c, A(0), 1)); } static void b_sputc(HostCall *c) { ret32(c, sputc(c, A(0), (uint32_t)A(1), 1)); } static void b_wsputc(HostCall *c) { ret32(c, sputc(c, A(0), (uint32_t)A(1), 2)); }
static void xput(HostCall *c, int w) { B; uint64_t s = A(1); int64_t n = (int64_t)A(2), at = 0; while (at < n && ok(c)) { int64_t k = avail(c, FLD(ipnext), FLD(ipcount)); if (k > 0) { if (k > n - at) k = n - at; uint64_t p = ind(c, FLD(ipnext)); gcopy(c, p, s + (uint64_t)(at * w), (uint64_t)(k * w)); setIP(c, FLD(ipnext), p + (uint64_t)(k * w)); setIC(c, FLD(ipcount), (int64_t)icount(c, FLD(ipcount)) - k); at += k; } else { if (ch_(VC(b, B_OVERFLOW, load1(c, s + (uint64_t)(at * w), w)), w) == eofOf(w)) break; at++; } } ret(c, (uint64_t)at); }
static void xget(HostCall *c, int w) { B; uint64_t s = A(1); int64_t n = (int64_t)A(2), at = 0; while (at < n && ok(c)) { int64_t k = avail(c, FLD(ignext), FLD(igcount)); if (k > 0) { if (k > n - at) k = n - at; uint64_t p = ind(c, FLD(ignext)); gcopy(c, s + (uint64_t)(at * w), p, (uint64_t)(k * w)); setIP(c, FLD(ignext), p + (uint64_t)(k * w)); setIC(c, FLD(igcount), (int64_t)icount(c, FLD(igcount)) - k); at += k; } else { uint32_t v = ch_(VC0(b, B_UFLOW), w); if (v == eofOf(w)) break; if (w == 1) p8(c, s + (uint64_t)at, (uint8_t)v); else p16(c, s + (uint64_t)(2 * at), (uint16_t)v); at++; } } ret(c, (uint64_t)at); }
static void b_xsputn(HostCall *c) { xput(c, 1); } static void b_wxsputn(HostCall *c) { xput(c, 2); } static void b_xsgetn(HostCall *c) { xget(c, 1); } static void b_wxsgetn(HostCall *c) { xget(c, 2); }
static void b_nop(HostCall *c) { (void)c; } // the base class's _Lock, _Unlock and imbue do nothing, by the standard
static void b_zero(HostCall *c) { ret(c, 0); } // showmanyc and sync of the base class
static void b_self(HostCall *c) { ret(c, A(0)); } // setbuf
static void b_eof(HostCall *c) { ret32(c, 0xffffffffu); } static void b_weof(HostCall *c) { ret32(c, 0xffff); } // overflow, underflow, pbackfail
static void uflow(HostCall *c, int w) { B; uint32_t v = ch_(VC0(b, B_UNDERFLOW), w); ret32(c, v == eofOf(w) || !ok(c) ? eofOf(w) : load1(c, inc(c, FLD(ignext), FLD(igcount), w), w)); }
static void b_uflow(HostCall *c) { uflow(c, 1); } static void b_wuflow(HostCall *c) { uflow(c, 2); }
static void b_seek(HostCall *c) { XFpos p = {-1, 0, 0, 0, 0}; gwrite(c, A(1), &p, sizeof p); ret(c, A(1)); } // the failing position
static void giveLocale(HostCall *c, uint64_t at) { uint64_t imp = g64(c, g64(c, at) + 8); VC0(imp, 1); XLocale l = {0, imp}; gwrite(c, A(1), &l, 16); ret(c, A(1)); }
static void b_getloc(HostCall *c) { B; giveLocale(c, FLD(plocale)); }
// ios
#define IO(m) (s + OFF(XIos, m))
#define IB(m) (s + OFF(XIosBase, m))
static void clear(HostCall *c, uint64_t s, int32_t st, bool again) {
  if (!g64(c, IO(sb))) st |= BAD;
  st &= 0x17; p32(c, IB(state), (uint32_t)st); int32_t hit = st & (int32_t)g32(c, IB(except)); if (!hit || !ok(c)) return;
  if (again) { uint64_t p[4] = {0x19930520, 0, 0, 0}; hostRaise(c, 0xe06d7363u, 1, 4, p); return; } // throw;
  hostThrow(c, THROW_IOS_FAILURE, hit & BAD ? "ios_base::badbit set" : hit & FAIL ? "ios_base::failbit set" : "ios_base::eofbit set", 1);
}
static int32_t state(HostCall *c, uint64_t s) { return (int32_t)g32(c, IB(state)); }
static void addState(HostCall *c, uint64_t s, int32_t st) { if (st && ok(c)) clear(c, s, state(c, s) | st, false); }
static void s_clear(HostCall *c) { clear(c, A(0), argI(c, 1), A(2) & 0xff); } static void s_setstate(HostCall *c) { clear(c, A(0), state(c, A(0)) | argI(c, 1), A(2) & 0xff); }
static void s_good(HostCall *c) { ret(c, !(state(c, A(0)) & 0x17)); } static void s_fail(HostCall *c) { ret(c, (state(c, A(0)) & (BAD | FAIL)) != 0); }
static void s_basector(HostCall *c) { p64(c, A(0), M(c)->vt[VT_IOSBASE]); ret(c, A(0)); } static void s_ctor(HostCall *c) { p64(c, A(0), M(c)->vt[VT_IOS]); ret(c, A(0)); }
static void baseDtor(HostCall *c, uint64_t s) { if (g64(c, IB(stdstr))) { hostTrap(c, "a standard stream object is destroyed"); return; } if (g64(c, IB(arr)) | g64(c, IB(calls))) { hostTrap(c, "ios_base with iword storage or callbacks"); return; } freeLocale(c, IB(ploc)); }
static void s_tidy(HostCall *c) { baseDtor(c, A(0)); }
static void iosDtor(HostCall *c, int vt) { p64(c, A(0), M(c)->vt[vt]); baseDtor(c, A(0)); if (ok(c)) p64(c, A(0), M(c)->vt[VT_IOSBASE]); }
static void s_basedtor(HostCall *c) { iosDtor(c, VT_IOSBASE); } static void s_dtor(HostCall *c) { iosDtor(c, VT_IOS); } static void s_wdtor(HostCall *c) { iosDtor(c, VT_WIOS); }
static void s_del(HostCall *c) { baseDtor(c, A(0)); if (argU(c, 1) & 1 && ok(c)) hostFree(c->rt, A(0)); ret(c, A(0)); }
static void init(HostCall *c, uint64_t s, uint64_t sb, int w) { XIos z = {0}; z.b.vf = g64(c, s); z.b.fmtfl = 0x201; z.b.prec = 6; z.sb = sb; z.fill[0] = ' '; (void)w; if (gwrite(c, s, &z, sizeof z)) { p64(c, IB(ploc), newLocale(c, global(c))); clear(c, s, GOOD, false); } }
static void s_init(HostCall *c) { if (A(2) & 0xff) { hostTrap(c, "init as a standard stream"); return; } init(c, A(0), A(1), 1); }
static void s_getloc(HostCall *c) { uint64_t s = A(0); giveLocale(c, IB(ploc)); }
static void s_imbue(HostCall *c) { // (this, result, const locale &): the old locale moves to the result
  uint64_t s = A(0), l = g64(c, IB(ploc)), imp = g64(c, A(2) + 8), sb = g64(c, IO(sb)); if (!ok(c)) return; XLocale old = {0, g64(c, l + 8)}; VC0(imp, 1); p64(c, l + 8, imp); gwrite(c, A(1), &old, 16); if (sb) { VC(sb, B_IMBUE, A(2)); uint64_t bl = g64(c, sb + OFF(XBuf, plocale)); if (bl && bl != l && ok(c)) { uint64_t was = g64(c, bl + 8); VC0(imp, 1); p64(c, bl + 8, imp); drop(c, was); } } ret(c, A(1));
}
// istream, ostream, iostream
static uint64_t ios(HostCall *c, uint64_t o) { return o + (uint64_t)(int64_t)(int32_t)g32(c, g64(c, o) + 4); }
static void setVt(HostCall *c, uint64_t o, int vt, int32_t at) { uint64_t s = ios(c, o); p64(c, s, M(c)->vt[vt]); p32(c, s - 4, (uint32_t)((int32_t)(s - o) - at)); }
static void isCtor(HostCall *c, uint64_t o, uint64_t sb, bool md) { if (md) { p64(c, o, M(c)->vb_is); p64(c, o + IS_IOS, M(c)->vt[VT_IOS]); } setVt(c, o, VT_IS, IS_IOS); p64(c, o + IS_COUNT, 0); if (ok(c)) init(c, ios(c, o), sb, 1); }
static void i_ctor(HostCall *c) { if (A(2) & 0xff) { hostTrap(c, "a standard stream"); return; } isCtor(c, A(0), A(1), argU(c, 3)); ret(c, A(0)); } // hidden last argument: most derived
static void o_ctor(HostCall *c) { uint64_t o = A(0); if (A(2) & 0xff) { hostTrap(c, "a standard stream"); return; } if (argU(c, 3)) { p64(c, o, M(c)->vb_os); p64(c, o + OS_IOS, M(c)->vt[VT_IOS]); } setVt(c, o, VT_OS, OS_IOS); if (ok(c)) init(c, ios(c, o), A(1), 1); ret(c, o); }
static void io_ctor(HostCall *c, int w) { uint64_t o = A(0); if (argU(c, 2)) { p64(c, o, M(c)->vb_ios0); p64(c, o + IOS_OS, M(c)->vb_ios1); p64(c, o + IOS_IOS, M(c)->vt[w == 1 ? VT_IOS : VT_WIOS]); } p64(c, o + IS_COUNT, 0); uint64_t s = ios(c, o); if (ok(c)) init(c, s, A(1), w); setVt(c, o, w == 1 ? VT_IOS2 : VT_WIOS2, IOS_IOS); ret(c, o); }
static void io_ctor1(HostCall *c) { io_ctor(c, 1); } static void io_ctor2(HostCall *c) { io_ctor(c, 2); }
static void i_dtor(HostCall *c) { setVt(c, A(0) - IS_IOS, VT_IS, IS_IOS); } static void o_dtor(HostCall *c) { setVt(c, A(0) - OS_IOS, VT_OS, OS_IOS); } // `this` is where the virtual base would be in the class itself
static void io_dtor(HostCall *c) { setVt(c, A(0) - IOS_IOS, VT_IOS2, IOS_IOS); setVt(c, A(0) - IOS_IOS, VT_IS, IS_IOS); } static void io_wdtor(HostCall *c) { setVt(c, A(0) - IOS_IOS, VT_WIOS2, IOS_IOS); }
static void del(HostCall *c, uint64_t off, int vt) { uint64_t s = A(0); s -= (uint64_t)(int64_t)(int32_t)g32(c, s - 4); if (!ok(c)) return; p64(c, s, M(c)->vt[vt]); baseDtor(c, s); if (argU(c, 1) & 1 && ok(c)) hostFree(c->rt, s - off); ret(c, s - off); }
static void i_del(HostCall *c) { del(c, IS_IOS, VT_IOS); } static void o_del(HostCall *c) { del(c, OS_IOS, VT_IOS); } static void io_del(HostCall *c) { del(c, IOS_IOS, VT_IOS); } static void io_wdel(HostCall *c) { del(c, IOS_IOS, VT_WIOS); }
static uint64_t sbOf(HostCall *c, uint64_t s) { return g64(c, IO(sb)); }
static void flush(HostCall *c, uint64_t o) { uint64_t s = ios(c, o), sb = sbOf(c, s); if (sb && !(state(c, s) & (BAD | FAIL)) && (int32_t)VC0(sb, B_SYNC) == -1) addState(c, s, BAD); }
static void o_flush(HostCall *c) { flush(c, A(0)); ret(c, A(0)); }
static bool enter(HostCall *c, uint64_t s) { uint64_t sb = sbOf(c, s), tie; if (sb) VC0(sb, B_LOCK); if (!ok(c)) return false; if (!(state(c, s) & 0x17) && (tie = g64(c, IO(tie))) && ios(c, tie) != s) flush(c, tie); return ok(c) && !(state(c, s) & 0x17); }
static void osfx(HostCall *c, uint64_t s) { uint64_t sb = sbOf(c, s); if (ok(c) && !(state(c, s) & 0x17) && g32(c, IB(fmtfl)) & F_UNITBUF && sb && (int32_t)VC0(sb, B_SYNC) == -1) addState(c, s, BAD); }
static void leave(HostCall *c, uint64_t s, bool out) { if (out) osfx(c, s); uint64_t sb = ok(c) ? sbOf(c, s) : 0; if (sb) VC0(sb, B_UNLOCK); }
static void o_osfx(HostCall *c) { osfx(c, ios(c, A(0))); }
static void o_write(HostCall *c) { uint64_t o = A(0), s = ios(c, o); if (!ok(c)) return; if (enter(c, s) && (int64_t)VC(sbOf(c, s), B_XSPUTN, A(1), A(2)) != (int64_t)A(2)) addState(c, s, BAD); leave(c, s, true); ret(c, o); }
static void insert(HostCall *c, const char *t, size_t pre) { // formatted text with `pre` sign and base characters, padded to width
  uint64_t o = A(0), s = ios(c, o); if (!ok(c)) return; size_t n = strlen(t);
  if (enter(c, s)) {
    int64_t w = (int64_t)g64(c, IB(wide)), gap = w > (int64_t)n ? w - (int64_t)n : 0; uint32_t fl = g32(c, IB(fmtfl)) & 0x1c0; size_t split = fl == F_LEFT ? n : fl == F_INTERNAL ? pre : 0; uint64_t sb = sbOf(c, s); uint32_t fill = g8(c, IO(fill)); bool bad = false;
    for (size_t i = 0; i <= n && !bad && ok(c); i++) { if (i == split) while (gap-- > 0 && !bad && ok(c)) bad = sputc(c, sb, fill, 1) == ~0u; if (i < n && !bad) bad = sputc(c, sb, (uint8_t)t[i], 1) == ~0u; }
    p64(c, IB(wide), 0); if (bad) addState(c, s, BAD);
  }
  leave(c, s, true); ret(c, o);
}
static void integer(HostCall *c, uint64_t v, bool neg, bool sgn) { // as printf's %d %u %x %o under the flags; the magnitude for decimal, the bits otherwise
  uint32_t fl = g32(c, ios(c, A(0)) + OFF(XIosBase, fmtfl)), b = fl & 0xe00; char t[48], *p = t + 47; *p = 0; unsigned base = b == F_HEX ? 16 : b == F_OCT ? 8 : 10; const uint64_t was = v; do *--p = (fl & F_UPPER ? "0123456789ABCDEF" : "0123456789abcdef")[v % base]; while (v /= base); size_t pre = 0;
  if (base == 10) { if (neg) *--p = '-', pre = 1; else if (sgn && fl & F_SHOWPOS) *--p = '+', pre = 1; } else if (fl & F_SHOWBASE && was) { if (base == 16) *--p = fl & F_UPPER ? 'X' : 'x', pre = 2; *--p = '0'; } insert(c, p, pre);
}
static void int32(HostCall *c) { int32_t v = argI(c, 1); uint32_t b = g32(c, ios(c, A(0)) + OFF(XIosBase, fmtfl)) & 0xe00; bool dec = b != F_HEX && b != F_OCT; integer(c, dec && v < 0 ? 0 - (uint64_t)(int64_t)v : (uint32_t)v, v < 0, true); }
static void o_u64(HostCall *c) { integer(c, A(1), false, false); } static void o_u32(HostCall *c) { integer(c, argU(c, 1), false, false); }
static void o_float(HostCall *c) {
  double v = (double)hostArgF(c, 1); uint64_t s = ios(c, A(0)); uint32_t fl = g32(c, IB(fmtfl)), m = fl & 0x3000; int64_t pr = (int64_t)g64(c, IB(prec)); char f[16], t[1200]; int q = 0; if (!ok(c)) return; if (pr > 1000) { hostTrap(c, "stream precision %lld", (long long)pr); return; }
  f[q++] = '%'; if (fl & F_SHOWPOS) f[q++] = '+'; if (fl & F_SHOWPOINT) f[q++] = '#'; if (m != 0x3000) f[q++] = '.', f[q++] = '*'; f[q++] = m == F_FIXED ? (fl & F_UPPER ? 'F' : 'f') : m == F_SCI ? (fl & F_UPPER ? 'E' : 'e') : m == 0x3000 ? (fl & F_UPPER ? 'A' : 'a') : fl & F_UPPER ? 'G' : 'g'; f[q] = 0;
  if (pr <= 0 && !m) pr = pr < 0 ? 6 : 1; else if (pr < 0) pr = 6;
  if (m == 0x3000) snprintf_l(t, sizeof t, LC_C_LOCALE, f, v); else snprintf_l(t, sizeof t, LC_C_LOCALE, f, (int)pr, v); insert(c, t, *t == '-' || *t == '+');
}
static void o_ptr(HostCall *c) { char t[24]; snprintf(t, sizeof t, "%016llX", (unsigned long long)A(1)); insert(c, t, 0); }
static void pos(HostCall *c, int which) { uint64_t o = A(0), s = ios(c, o); XFpos p = {-1, 0, 0, 0, 0}; gwrite(c, A(1), &p, sizeof p); if (ok(c) && !(state(c, s) & (BAD | FAIL))) VC(sbOf(c, s), B_SEEKOFF, A(1), 0, 1, (uint64_t)which); ret(c, A(1)); } // cur = 1
static void o_tellp(HostCall *c) { pos(c, 2); } static void i_tellg(HostCall *c) { pos(c, 1); }
static void seek(HostCall *c, bool abs) {
  uint64_t o = A(0), s = ios(c, o), tmp = c->t->block + HB_SMALL; if (!ok(c)) return; clear(c, s, state(c, s) & ~EOFB, false);
  if (ok(c) && !(state(c, s) & (BAD | FAIL))) { if (abs) { XFpos p; if (!gread(c, A(1), &p, sizeof p)) return; gwrite(c, tmp + 32, &p, sizeof p); VC(sbOf(c, s), B_SEEKPOS, tmp, tmp + 32, 1); } else VC(sbOf(c, s), B_SEEKOFF, tmp, A(1), argU(c, 2), 1); XFpos r; if (gread(c, tmp, &r, sizeof r) && r.off + r.fpos == -1) addState(c, s, FAIL); } ret(c, o);
}
static void i_seekoff(HostCall *c) { seek(c, false); } static void i_seekpos(HostCall *c) { seek(c, true); }
static bool space(uint32_t v) { return v == ' ' || (v >= 9 && v <= 13); }
static bool ipfx(HostCall *c, uint64_t s, bool noskip) {
  uint64_t sb = sbOf(c, s), tie; if (state(c, s) & 0x17) { addState(c, s, FAIL); return false; } if ((tie = g64(c, IO(tie)))) flush(c, tie);
  if (!noskip && g32(c, IB(fmtfl)) & F_SKIPWS) for (;;) { if (!ok(c)) return false; uint32_t v = sgetc(c, sb, 1); if (v == ~0u) { addState(c, s, EOFB | FAIL); return false; } if (!space(v)) break; sbumpc(c, sb, 1); }
  return ok(c) && !(state(c, s) & 0x17);
}
static void i_ipfx(HostCall *c) { uint64_t s = ios(c, A(0)); ret(c, ok(c) && ipfx(c, s, A(1) & 0xff)); }
static void i_read(HostCall *c) { uint64_t o = A(0), s = ios(c, o), n = 0; if (!ok(c)) return; uint64_t sb = sbOf(c, s); if (sb) VC0(sb, B_LOCK); p64(c, o + IS_COUNT, 0); if (ipfx(c, s, true) && (int64_t)A(2) > 0) { n = VC(sb, B_XSGETN, A(1), A(2)); p64(c, o + IS_COUNT, n); if (n != A(2)) addState(c, s, EOFB | FAIL); } leave(c, s, false); ret(c, o); }
static void i_int(HostCall *c) {
  uint64_t o = A(0), s = ios(c, o); if (!ok(c)) return; uint64_t sb = sbOf(c, s); if (sb) VC0(sb, B_LOCK);
  if (ipfx(c, s, false)) {
    uint32_t b = g32(c, IB(fmtfl)) & 0xe00, v = sgetc(c, sb, 1); int base = b == F_HEX ? 16 : b == F_OCT ? 8 : b ? 10 : 0; bool neg = false, any = false, over = false; uint64_t n = 0; int32_t st = 0;
#define STEP() (sbumpc(c, sb, 1), v = sgetc(c, sb, 1))
    if (v == '-' || v == '+') neg = v == '-', STEP();
    if (v == '0' && base != 10 && base != 8) { any = true; STEP(); if ((v | 32) == 'x' && v != ~0u) { any = false; base = 16; STEP(); } else if (!base) base = 8; } else if (!base) base = 10;
    for (; ok(c) && v != ~0u; STEP()) { int d = v >= '0' && v <= '9' ? (int)v - '0' : (v | 32) >= 'a' && (v | 32) <= 'f' ? (int)(v | 32) - 'a' + 10 : 99; if (d >= base) break; any = true; n = n * (uint64_t)base + (uint64_t)d; if (n > 1ull << 40) over = true, n = 1ull << 40; }
    if (v == ~0u) st |= EOFB;
    if (n > (neg ? 0x80000000ull : 0x7fffffffull)) over = true;
    if (!any) st |= FAIL, n = 0; else if (over) st |= FAIL, n = neg ? 0x80000000ull : 0x7fffffffull;
    if (ok(c)) p32(c, A(1), (uint32_t)(neg ? 0 - n : n)); addState(c, s, st);
  }
  leave(c, s, false); ret(c, o);
}
// Throwers: the exception object and its ThrowInfo are built in title memory; raising them needs the dispatcher
static const struct { const char *td[5]; int n; } kinds[THROW_KINDS] = {
  [THROW_LENGTH] = {{".?AVlength_error@std@@", ".?AVlogic_error@std@@", ".?AVexception@std@@"}, 3}, [THROW_RANGE] = {{".?AVout_of_range@std@@", ".?AVlogic_error@std@@", ".?AVexception@std@@"}, 3},
  [THROW_INVALID_ARG] = {{".?AVinvalid_argument@std@@", ".?AVlogic_error@std@@", ".?AVexception@std@@"}, 3}, [THROW_RUNTIME] = {{".?AVruntime_error@std@@", ".?AVexception@std@@"}, 2}, [THROW_BAD_ALLOC] = {{".?AVbad_alloc@std@@", ".?AVexception@std@@"}, 2},
  [THROW_BAD_FUNCTION] = {{".?AVbad_function_call@std@@", ".?AVexception@std@@"}, 2}, [THROW_BAD_CAST] = {{".?AVbad_cast@std@@", ".?AVexception@std@@"}, 2},
  [THROW_IOS_FAILURE] = {{".?AVfailure@ios_base@std@@", ".?AVsystem_error@std@@", ".?AV_System_error@std@@", ".?AVruntime_error@std@@", ".?AVexception@std@@"}, 5}, [THROW_SYSTEM] = {{".?AVsystem_error@std@@", ".?AV_System_error@std@@", ".?AVruntime_error@std@@", ".?AVexception@std@@"}, 4}, [THROW_RTTI] = {{".?AV__non_rtti_object@std@@", ".?AVbad_typeid@std@@", ".?AVexception@std@@"}, 3}};
static void x_del(HostCall *c) { uint64_t w = g64(c, A(0) + 8); if (ok(c) && g8(c, A(0) + 16)) hostFree(c->rt, w); if (argU(c, 1) & 1) hostFree(c->rt, A(0)); ret(c, A(0)); }
static void x_what(HostCall *c) { ret(c, g64(c, A(0) + 8)); }
static void makeThrowInfo(HostRt *rt, Msvc *m, int k) {
  static const char *const slots[2] = {"??_Gexception@std@@UEAAPEAXI@Z", "?what@exception@std@@UEBAPEBDXZ"}; Base b[5]; uint32_t cta[6] = {(uint32_t)kinds[k].n}; const uint32_t size = k == THROW_SYSTEM || k == THROW_IOS_FAILURE ? 40 : 24; uint64_t a = 0, t;
  for (int i = 0; i < kinds[k].n; i++) { b[i] = (Base){kinds[k].td[i], kinds[k].n - 1 - i, 0, -1, 0}; uint64_t ty = typeDesc(rt, kinds[k].td[i]), ct = hostData(rt, 28, 4); uint32_t w[7] = {0, RVA(ty), 0, 0xffffffffu, 0, i + 2 < kinds[k].n && size == 40 ? 40 : 24, 0}; hostWrite(rt, ct, w, 28); cta[1 + i] = RVA(ct); }
  a = hostData(rt, 4ull * (uint64_t)(1 + kinds[k].n), 4); hostWrite(rt, a, cta, 4ull * (uint64_t)(1 + kinds[k].n)); t = hostData(rt, 16, 8); uint32_t ti[4] = {0, 0, 0, RVA(a)}; hostWrite(rt, t, ti, 16); m->exc_ti[k] = t; m->exc_vt[k] = vtable(rt, col(rt, b, kinds[k].n, 0, 0), slots, 2);
}
void hostThrow(HostCall *c, int k, const char *what, int code) {
  if (!ok(c)) return;
  if (!c->rt->o.eh.raise) { hostTrap(c, "throws %s(\"%s\"): HostEhOps.raise is not set", kinds[k].td[0] + 4, what); return; }
  XExc x = {.vf = M(c)->exc_vt[k], .what = gdup(c, what, strlen(what) + 1), .dofree = 1, .code = code, .cat = M(c)->cat}; uint64_t p[4] = {0x19930520, gdup(c, &x, sizeof x), M(c)->exc_ti[k], c->rt->data}; hostRaise(c, 0xe06d7363u, 1, 4, p);
}
static void thr(HostCall *c, int k) { char b[512]; const char *s = A(0) ? gstr(c, 0, A(0), 500, NULL) : ""; if (!ok(c)) return; snprintf(b, sizeof b, "%s", s); hostThrow(c, k, b, 0); }
static void x_length(HostCall *c) { thr(c, THROW_LENGTH); } static void x_range(HostCall *c) { thr(c, THROW_RANGE); } static void x_invalid(HostCall *c) { thr(c, THROW_INVALID_ARG); } static void x_runtime(HostCall *c) { thr(c, THROW_RUNTIME); }
static void x_alloc(HostCall *c) { hostThrow(c, THROW_BAD_ALLOC, "bad allocation", 0); } static void x_func(HostCall *c) { hostThrow(c, THROW_BAD_FUNCTION, "bad function call", 0); }
static void x_cpp(HostCall *c) { // _Throw_Cpp_error(code): the documented std::errc for each
  static const struct { int e; const char *s; } t[7] = {{36, "device or resource busy"}, {22, "invalid argument"}, {3, "no such process"}, {12, "not enough memory"}, {1, "operation not permitted"}, {36, "resource deadlock would occur"}, {11, "resource unavailable try again"}}; uint32_t k = argU(c, 0); if (k > 6) k = 1; hostThrow(c, THROW_SYSTEM, t[k].s, t[k].e);
}
static void x_c(HostCall *c) { // _Throw_C_error(thrd code): success 0, nomem 1, timedout 2, busy 3, error 4
  uint32_t k = argU(c, 0); if (k == 1) hostThrow(c, THROW_SYSTEM, "resource unavailable try again", 11); else if (k == 3) hostThrow(c, THROW_SYSTEM, "device or resource busy", 16); else if (k == 4) hostThrow(c, THROW_SYSTEM, "invalid argument", 22); else hostExit(c, "abort", 3, "_Throw_C_error with a code that is not an error");
}
static void x_uncaught(HostCall *c) { ret(c, c->t->uncaught > 0); }
// The rest
static void m_qpc(HostCall *c) { ret(c, hostQpc()); } static void m_qpf(HostCall *c) { ret(c, 10000000); } static void m_yield(HostCall *c) { (void)c; sched_yield(); } static void m_ticks(HostCall *c) { ret(c, hostFiletime() - 116444736000000000ull); } static void m_random(HostCall *c) { ret32(c, arc4random()); }
static void m_syserr(HostCall *c) { uint32_t e = argU(c, 0), i = e < 255 ? e : 255; hostMtxLock(c, 7); uint64_t v = M(c)->syserr[i]; if (!v) { uint64_t a[1] = {e < 43 ? e : 0x7fffffff}, p = hostCallGuest(c, hostThunk(c->rt, "ucrt", "strerror"), a, 1), n; const char *s = gstr(c, 0, p, 200, &n); if (e >= 43) s = "unknown error", n = 13; v = M(c)->syserr[i] = gdup(c, s, n + 1); } hostMtxUnlock(c, 7); ret(c, v); }
static void m_winerr(HostCall *c) { // Win32 error -> errno, 0 when there is none
  static const uint16_t t[][2] = {{2, 2}, {3, 2}, {4, 24}, {5, 13}, {6, 22}, {8, 12}, {14, 12}, {15, 19}, {16, 13}, {17, 18}, {19, 13}, {20, 19}, {21, 11}, {25, 5}, {29, 5}, {30, 5}, {32, 13}, {33, 39}, {39, 28}, {80, 17}, {82, 13}, {87, 22}, {110, 5}, {111, 38}, {112, 28}, {123, 22}, {131, 22}, {145, 41}, {170, 16}, {183, 17}, {267, 22}, {995, 105}, {998, 13}, {1237, 11}, {1460, 138}}; uint32_t e = argU(c, 0), v = 0; for (size_t i = 0; i < sizeof t / sizeof *t; i++) if (t[i][0] == e) v = t[i][1]; ret32(c, v);
}
static void fiopen(HostCall *c, bool wide) { // (path, openmode, protection)
  int md = argI(c, 1), core = md & 0x1f & ~4; static const struct { int m; const char *s; } t[] = {{1, "r"}, {2, "w"}, {0x12, "w"}, {0xa, "a"}, {8, "a"}, {3, "r+"}, {0x13, "w+"}, {0xb, "a+"}, {9, "a+"}}; const char *s = NULL; for (size_t i = 0; i < sizeof t / sizeof *t; i++) if (t[i].m == core) s = t[i].s;
  if (!s) { ret(c, 0); return; } char m[8]; snprintf(m, sizeof m, "%s%s", s, md & 0x20 ? "b" : "t"); char *p = wide ? hostPathW(c, A(0)) : hostPathA(c, A(0)); if (!ok(c)) return; if (!p) { ret(c, 0); return; } bool there = !access(p, F_OK); if ((md & 0x40 && core & 0xa && !there) || (md & 0x80 && core & 0xa && there)) { free(p); ret(c, 0); return; }
  uint64_t f = hostFopen(c, p, m); if (f && md & 4) { HostFile *h = hostFileOf(c, f); fseeko(h->f, 0, SEEK_END); } ret(c, f);
}
static void m_fiopenA(HostCall *c) { fiopen(c, false); } static void m_fiopenW(HostCall *c) { fiopen(c, true); }
static void cat_slot(HostCall *c) { hostTrap(c, "error_category method of a runtime-made system_error"); }

#define TD ".?AV"
#define CH "@DU?$char_traits@D@std@@@std@@"
#define WC "@_WU?$char_traits@_W@std@@@std@@"
#define G_IOSB "??_Gios_base@std@@UEAAPEAXI@Z"
#define G_IOS "??_G?$basic_ios" CH "UEAAPEAXI@Z"
#define G_IS "??_G?$basic_istream" CH "UEAAPEAXI@Z"
#define G_OS "??_G?$basic_ostream" CH "UEAAPEAXI@Z"
#define G_IO "??_G?$basic_iostream" CH "UEAAPEAXI@Z"
#define G_WIO "??_G?$basic_iostream" WC "UEAAPEAXI@Z"
#define SB(w) "?" w "@?$basic_streambuf"
#define CVT "?$codecvt@DDU_Mbstatet@@@std@@"
#define CTW "?$ctype@_W@std@@"
int hostMsvcInit(HostRt *rt) {
  Msvc *m = rt->msvc = calloc(1, sizeof *m);
  const Base iosb[] = {{TD "ios_base@std@@", 0, 0, -1, 0}}, io1[] = {{TD "?$basic_ios" CH, 1, 0, -1, 0}, {TD "ios_base@std@@", 0, 0, -1, 0}}, io2[] = {{TD "?$basic_ios" WC, 1, 0, -1, 0}, {TD "ios_base@std@@", 0, 0, -1, 0}};
  const Base is[] = {{TD "?$basic_istream" CH, 2, 0, -1, 0}, {TD "?$basic_ios" CH, 1, 0, 0, 4}, {TD "ios_base@std@@", 0, 0, 0, 4}}, os[] = {{TD "?$basic_ostream" CH, 2, 0, -1, 0}, {TD "?$basic_ios" CH, 1, 0, 0, 4}, {TD "ios_base@std@@", 0, 0, 0, 4}}, wos[] = {{TD "?$basic_ostream" WC, 2, 0, -1, 0}, {TD "?$basic_ios" WC, 1, 0, 0, 4}, {TD "ios_base@std@@", 0, 0, 0, 4}};
#define IOB(X) {{TD "?$basic_iostream" X, 6, 0, -1, 0}, {TD "?$basic_istream" X, 2, 0, -1, 0}, {TD "?$basic_ios" X, 1, 0, 0, 4}, {TD "ios_base@std@@", 0, 0, 0, 4}, {TD "?$basic_ostream" X, 2, IOS_OS, -1, 0}, {TD "?$basic_ios" X, 1, 0, 0, 4}, {TD "ios_base@std@@", 0, 0, 0, 4}}
  const Base ios1[] = IOB(CH), ios2[] = IOB(WC), buf[] = {{TD "?$basic_streambuf" CH, 0, 0, -1, 0}}, wbuf[] = {{TD "?$basic_streambuf" WC, 0, 0, -1, 0}}, li[] = {{TD "_Locimp@locale@std@@", 1, 0, -1, 0}, {TD "facet@locale@std@@", 0, 0, -1, 0}}, cv[] = {{TD "?$codecvt@DDU_Mbstatet@@@std@@", 1, 0, -1, 0}, {TD "facet@locale@std@@", 0, 0, -1, 0}}, ct[] = {{TD "?$ctype@_W@std@@", 1, 0, -1, 0}, {TD "facet@locale@std@@", 0, 0, -1, 0}};
  const char *const giosb[] = {G_IOSB}, *const gios[] = {G_IOS}, *const gis[] = {G_IS}, *const gos[] = {G_OS}, *const gio[] = {G_IO}, *const gwio[] = {G_WIO};
  m->vt[VT_IOSBASE] = vtable(rt, col(rt, iosb, 1, 0, 0), giosb, 1); m->vt[VT_IOS] = vtable(rt, col(rt, io1, 2, 0, 0), gios, 1); m->vt[VT_WIOS] = vtable(rt, col(rt, io2, 2, 0, 0), gios, 1);
  m->vt[VT_IS] = vtable(rt, col(rt, is, 3, IS_IOS, 4), gis, 1); m->vt[VT_OS] = vtable(rt, col(rt, os, 3, OS_IOS, 4), gos, 1); m->vt[VT_WOS] = vtable(rt, col(rt, wos, 3, OS_IOS, 4), gos, 1); m->vt[VT_IOS2] = vtable(rt, col(rt, ios1, 7, IOS_IOS, 4), gio, 1); m->vt[VT_WIOS2] = vtable(rt, col(rt, ios2, 7, IOS_IOS, 4), gwio, 1);
#define BUFV(X, g, over, pback, under, U, xs) {"??_G?$basic_streambuf" X "UEAAPEAXI@Z", SB("_Lock") X "UEAAXXZ", SB("_Unlock") X "UEAAXXZ", over, pback, SB("showmanyc") X "MEAA_JXZ", under, SB("uflow") X U, g, xs, SB("seekoff") X "MEAA?AV?$fpos@U_Mbstatet@@@2@_JHH@Z", SB("seekpos") X "MEAA?AV?$fpos@U_Mbstatet@@@2@V32@H@Z", NULL, SB("sync") X "MEAAHXZ", SB("imbue") X "MEAAXAEBVlocale@2@@Z"}
  const char *b1[B_SLOTS] = BUFV(CH, SB("xsgetn") CH "MEAA_JPEAD_J@Z", SB("overflow") CH "MEAAHH@Z", SB("pbackfail") CH "MEAAHH@Z", SB("underflow") CH "MEAAHXZ", "MEAAHXZ", SB("xsputn") CH "MEAA_JPEBD_J@Z"), *b2[B_SLOTS] = BUFV(WC, SB("xsgetn") WC "MEAA_JPEA_W_J@Z", SB("overflow") WC "MEAAGG@Z", SB("pbackfail") WC "MEAAGG@Z", SB("underflow") WC "MEAAGXZ", "MEAAGXZ", SB("xsputn") WC "MEAA_JPEB_W_J@Z");
  b1[B_SETBUF] = SB("setbuf") CH "MEAAPEAV12@PEAD_J@Z"; b2[B_SETBUF] = SB("setbuf") WC "MEAAPEAV12@PEA_W_J@Z"; m->vt[VT_BUF] = vtable(rt, col(rt, buf, 1, 0, 0), b1, B_SLOTS); m->vt[VT_WBUF] = vtable(rt, col(rt, wbuf, 1, 0, 0), b2, B_SLOTS);
#define FV "?_Incref@facet@locale@std@@UEAAXXZ", "?_Decref@facet@locale@std@@UEAAPEAV_Facet_base@3@XZ"
  const char *const l[] = {"??_G_Locimp@locale@std@@MEAAPEAXI@Z", FV}, *const k[] = {"??_Gfacet@locale@std@@MEAAPEAXI@Z", FV, "codecvt::do_always_noconv", "codecvt::do_max_length", "codecvt::do_encoding", "codecvt::do_in", "codecvt::do_out", "codecvt::do_unshift", "codecvt::do_length"}, *const w[] = {"??_Gfacet@locale@std@@MEAAPEAXI@Z", FV, "ctypew::do_is(range)", "ctypew::do_is", "ctypew::do_scan_is", "ctypew::do_scan_not", "ctypew::do_tolower(range)", "ctypew::do_tolower", "ctypew::do_toupper(range)", "ctypew::do_toupper", "ctypew::do_widen(range)", "ctypew::do_widen", "ctypew::do_narrow(range)", "ctypew::do_narrow"};
  m->vt[VT_LOCIMP] = vtable(rt, col(rt, li, 2, 0, 0), l, 3); m->vt[VT_CODECVT] = vtable(rt, col(rt, cv, 2, 0, 0), k, 10);
  m->vt[VT_CTYPEW] = vtable(rt, col(rt, ct, 2, 0, 0), w, 15);
  int32_t vb[4][2] = {{0, IS_IOS}, {0, OS_IOS}, {0, IOS_IOS}, {0, IOS_IOS - IOS_OS}}; uint64_t v = hostData(rt, 32, 8); hostWrite(rt, v, vb, 32); m->vb_is = v; m->vb_os = v + 8; m->vb_ios0 = v + 16; m->vb_ios1 = v + 24;
  m->idcnt = hostData(rt, 4, 8); m->id_codecvt = hostData(rt, 8, 8); m->id_ctypew = hostData(rt, 8, 8); const char *cs[8]; for (int i = 0; i < 8; i++) cs[i] = "error_category::slot"; m->vt[VT_CAT] = vtable(rt, 0, cs, 8); m->cat = hostData(rt, 16, 8); hostWrite(rt, m->cat, &m->vt[VT_CAT], 8);
  for (int i = 0; i < THROW_KINDS; i++) makeThrowInfo(rt, m, i);
  return 0;
}
void hostMsvcDone(HostRt *rt) { free(rt->msvc); }
int hostData_resolve(HostRt *rt, const char *n, uint64_t *va) {
  const Msvc *m = rt->msvc; const struct { const char *n; uint64_t v; } t[] = {{"?_Id_cnt@id@locale@std@@0HA", m->idcnt}, {"?id@" CVT "2V0locale@2@A", m->id_codecvt}, {"?id@" CTW "2V0locale@2@A", m->id_ctypew}, {"??_7ios_base@std@@6B@", m->vt[VT_IOSBASE]}, {"??_7?$basic_ios" CH "6B@", m->vt[VT_IOS]}, {"??_7?$basic_ios" WC "6B@", m->vt[VT_WIOS]}};
  for (size_t i = 0; i < sizeof t / sizeof *t; i++) if (!strcmp(t[i].n, n)) { *va = t[i].v; return 1; }
  return 0;
}
#define P(n, f) D("msvcp", n, f)
#define X(n, f) {"msvcp", n, f, HOST_F_HOOK, "M3.1 exception dispatcher"}
#define DATA(n) {"msvcp", n, NULL, HOST_F_DATA, NULL}
#define IOS1 "@?$basic_ios" CH
#define IS1 "@?$basic_istream" CH
#define OS1 "@?$basic_ostream" CH
const HostDef host_msvcp_defs[] = {
  DATA("?_Id_cnt@id@locale@std@@0HA"), DATA("?id@" CVT "2V0locale@2@A"), DATA("?id@" CTW "2V0locale@2@A"), DATA("??_7ios_base@std@@6B@"), DATA("??_7?$basic_ios" CH "6B@"), DATA("??_7?$basic_ios" WC "6B@"),
  P("_Query_perf_counter", m_qpc), P("_Query_perf_frequency", m_qpf), P("_Thrd_yield", m_yield), P("_Xtime_get_ticks", m_ticks), P("?_Random_device@std@@YAIXZ", m_random), P("?_Syserror_map@std@@YAPEBDH@Z", m_syserr), P("?_Winerror_map@std@@YAHH@Z", m_winerr), P("?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z", m_fiopenA), P("?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z", m_fiopenW),
  X("?_Xlength_error@std@@YAXPEBD@Z", x_length), X("?_Xout_of_range@std@@YAXPEBD@Z", x_range), X("?_Xinvalid_argument@std@@YAXPEBD@Z", x_invalid), X("?_Xruntime_error@std@@YAXPEBD@Z", x_runtime), X("?_Xbad_alloc@std@@YAXXZ", x_alloc), X("?_Xbad_function_call@std@@YAXXZ", x_func), X("?_Throw_C_error@std@@YAXH@Z", x_c), X("?_Throw_Cpp_error@std@@YAXH@Z", x_cpp), P("?uncaught_exception@std@@YA_NXZ", x_uncaught),
  P("?_Getcat@" CVT "SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", cv_getcat), P("?always_noconv@codecvt_base@std@@QEBA_NXZ", cv_always), P("?in@" CVT "QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z", cv_in), P("?out@" CVT "QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z", cv_out), P("?unshift@" CVT "QEBAHAEAU_Mbstatet@@PEAD1AEAPEAD@Z", cv_unshift), P("?_Getcat@" CTW "SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", ct_getcat), P("?widen@" CTW "QEBA_WD@Z", ct_widen_call),
  P("??Bid@locale@std@@QEAA_KXZ", l_id), P("?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z", l_init), P("?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ", l_getglobal), P("?classic@locale@std@@SAAEBV12@XZ", l_classic), P("?_New_Locimp@_Locimp@locale@std@@CAPEAV123@_N@Z", l_newimp), P("??0_Lockit@std@@QEAA@H@Z", lockit), P("??1_Lockit@std@@QEAA@XZ", unlockit), P("??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z", yarn_set),
  P("??0_Locinfo@std@@QEAA@HPEBD@Z", li_ctor), P("??1_Locinfo@std@@QEAA@XZ", li_done), P("?_Getcvt@_Locinfo@std@@QEBA?AU_Cvtvec@@XZ", li_cvt), P("?_W_Getdays@_Locinfo@std@@QEBAPEBGXZ", li_days), P("?_W_Getmonths@_Locinfo@std@@QEBAPEBGXZ", li_months),
#define BP(w, X_, t, f) P("?" w "@?$basic_streambuf" X_ t, f)
  P("??0?$basic_streambuf" CH "IEAA@XZ", b_ctor), P("??0?$basic_streambuf" WC "IEAA@XZ", b_wctor), P("??1?$basic_streambuf" CH "UEAA@XZ", b_dtor), P("??1?$basic_streambuf" WC "UEAA@XZ", b_wdtor), BP("_Init", CH, "IEAAXXZ", b_init), BP("eback", CH, "IEBAPEADXZ", b_eback), BP("gptr", CH, "IEBAPEADXZ", b_gptr), BP("egptr", CH, "IEBAPEADXZ", b_egptr), BP("pptr", CH, "IEBAPEADXZ", b_pptr), BP("epptr", CH, "IEBAPEADXZ", b_epptr),
  BP("_Gninc", CH, "IEAAPEADXZ", b_gninc), BP("_Pninc", CH, "IEAAPEADXZ", b_pninc), BP("_Pninc", WC, "IEAAPEA_WXZ", b_wpninc), BP("gbump", CH, "IEAAXH@Z", b_gbump), BP("setg", CH, "IEAAXPEAD00@Z", b_setg), BP("setp", CH, "IEAAXPEAD0@Z", b_setp2), BP("setp", CH, "IEAAXPEAD00@Z", b_setp3), BP("sbumpc", CH, "QEAAHXZ", b_sbumpc), BP("sputc", CH, "QEAAHD@Z", b_sputc), BP("sputc", WC, "QEAAG_W@Z", b_wsputc), BP("getloc", CH, "QEBA?AVlocale@2@XZ", b_getloc),
  BP("_Lock", CH, "UEAAXXZ", b_nop), BP("_Lock", WC, "UEAAXXZ", b_nop), BP("_Unlock", CH, "UEAAXXZ", b_nop), BP("_Unlock", WC, "UEAAXXZ", b_nop), BP("showmanyc", CH, "MEAA_JXZ", b_zero), BP("showmanyc", WC, "MEAA_JXZ", b_zero), BP("sync", CH, "MEAAHXZ", b_zero), BP("sync", WC, "MEAAHXZ", b_zero), BP("imbue", CH, "MEAAXAEBVlocale@2@@Z", b_nop), BP("imbue", WC, "MEAAXAEBVlocale@2@@Z", b_nop),
  BP("setbuf", CH, "MEAAPEAV12@PEAD_J@Z", b_self), BP("setbuf", WC, "MEAAPEAV12@PEA_W_J@Z", b_self), BP("uflow", CH, "MEAAHXZ", b_uflow), BP("uflow", WC, "MEAAGXZ", b_wuflow), BP("xsgetn", CH, "MEAA_JPEAD_J@Z", b_xsgetn), BP("xsgetn", WC, "MEAA_JPEA_W_J@Z", b_wxsgetn), BP("xsputn", CH, "MEAA_JPEBD_J@Z", b_xsputn), BP("xsputn", WC, "MEAA_JPEB_W_J@Z", b_wxsputn),
  P("??0ios_base@std@@IEAA@XZ", s_basector), P("??1ios_base@std@@UEAA@XZ", s_basedtor), P("?_Ios_base_dtor@ios_base@std@@CAXPEAV12@@Z", s_tidy), P("?good@ios_base@std@@QEBA_NXZ", s_good), P("?fail@ios_base@std@@QEBA_NXZ", s_fail), P("?getloc@ios_base@std@@QEBA?AVlocale@2@XZ", s_getloc), P("??0?$basic_ios" CH "IEAA@XZ", s_ctor), P("??1?$basic_ios" CH "UEAA@XZ", s_dtor), P("??1?$basic_ios" WC "UEAA@XZ", s_wdtor),
  P("?clear" IOS1 "QEAAXH_N@Z", s_clear), P("?setstate" IOS1 "QEAAXH_N@Z", s_setstate), P("?setstate@?$basic_ios" WC "QEAAXH_N@Z", s_setstate), P("?init" IOS1 "IEAAXPEAV?$basic_streambuf@DU?$char_traits@D@std@@@2@_N@Z", s_init), P("?imbue" IOS1 "QEAA?AVlocale@2@AEBV32@@Z", s_imbue),
  P("??0?$basic_istream" CH "QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z", i_ctor), P("??0?$basic_ostream" CH "QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z", o_ctor), P("??0?$basic_iostream" CH "QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z", io_ctor1), P("??0?$basic_iostream" WC "QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@@Z", io_ctor2),
  P("??1?$basic_istream" CH "UEAA@XZ", i_dtor), P("??1?$basic_ostream" CH "UEAA@XZ", o_dtor), P("??1?$basic_iostream" CH "UEAA@XZ", io_dtor), P("??1?$basic_iostream" WC "UEAA@XZ", io_wdtor), P("?_Ipfx" IS1 "QEAA_N_N@Z", i_ipfx), P("?_Osfx" OS1 "QEAAXXZ", o_osfx), P("?_Osfx@?$basic_ostream" WC "QEAAXXZ", o_osfx), P("?flush" OS1 "QEAAAEAV12@XZ", o_flush), P("?flush@?$basic_ostream" WC "QEAAAEAV12@XZ", o_flush), P("?write" OS1 "QEAAAEAV12@PEBD_J@Z", o_write), P("?read" IS1 "QEAAAEAV12@PEAD_J@Z", i_read),
  P("?seekg" IS1 "QEAAAEAV12@_JH@Z", i_seekoff), P("?seekg" IS1 "QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z", i_seekpos), P("?tellg" IS1 "QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", i_tellg), P("?tellp" OS1 "QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", o_tellp), P("??5?$basic_istream" CH "QEAAAEAV01@AEAH@Z", i_int),
  P("??6?$basic_ostream" CH "QEAAAEAV01@_K@Z", o_u64), P("??6?$basic_ostream" CH "QEAAAEAV01@H@Z", int32), P("??6?$basic_ostream" CH "QEAAAEAV01@I@Z", o_u32), P("??6?$basic_ostream" CH "QEAAAEAV01@J@Z", int32), P("??6?$basic_ostream" CH "QEAAAEAV01@M@Z", o_float), P("??6?$basic_ostream" CH "QEAAAEAV01@PEBX@Z", o_ptr),
  P(G_IOSB, s_del), P(G_IOS, s_del), P(G_IS, i_del), P(G_OS, o_del), P(G_IO, io_del), P(G_WIO, io_wdel), P("??_G?$basic_streambuf" CH "UEAAPEAXI@Z", b_del), P("??_G?$basic_streambuf" WC "UEAAPEAXI@Z", b_wdel), BP("overflow", CH, "MEAAHH@Z", b_eof), BP("overflow", WC, "MEAAGG@Z", b_weof), BP("pbackfail", CH, "MEAAHH@Z", b_eof), BP("pbackfail", WC, "MEAAGG@Z", b_weof), BP("underflow", CH, "MEAAHXZ", b_eof), BP("underflow", WC, "MEAAGXZ", b_weof),
  BP("seekoff", CH, "MEAA?AV?$fpos@U_Mbstatet@@@2@_JHH@Z", b_seek), BP("seekoff", WC, "MEAA?AV?$fpos@U_Mbstatet@@@2@_JHH@Z", b_seek), BP("seekpos", CH, "MEAA?AV?$fpos@U_Mbstatet@@@2@V32@H@Z", b_seek), BP("seekpos", WC, "MEAA?AV?$fpos@U_Mbstatet@@@2@V32@H@Z", b_seek),
  P("??_G_Locimp@locale@std@@MEAAPEAXI@Z", li_dtor), P("??_Gfacet@locale@std@@MEAAPEAXI@Z", f_dtor), P("?_Incref@facet@locale@std@@UEAAXXZ", f_incref), P("?_Decref@facet@locale@std@@UEAAPEAV_Facet_base@3@XZ", f_decref), P("codecvt::do_always_noconv", cv_true), P("codecvt::do_max_length", cv_true), P("codecvt::do_encoding", cv_true), P("codecvt::do_in", cv_inout), P("codecvt::do_out", cv_inout), P("codecvt::do_unshift", cv_unshift_), P("codecvt::do_length", cv_length),
  P("ctypew::do_is(range)", ct_is_range), P("ctypew::do_is", ct_is), P("ctypew::do_scan_is", ct_scan_is), P("ctypew::do_scan_not", ct_scan_not), P("ctypew::do_tolower(range)", ct_lo_r), P("ctypew::do_tolower", ct_lo), P("ctypew::do_toupper(range)", ct_up_r), P("ctypew::do_toupper", ct_up), P("ctypew::do_widen", ct_widen), P("ctypew::do_widen(range)", ct_widen_r), P("ctypew::do_narrow", ct_narrow), P("ctypew::do_narrow(range)", ct_narrow_r),
  P("??_Gexception@std@@UEAAPEAXI@Z", x_del), P("?what@exception@std@@UEBAPEBDXZ", x_what), {"msvcp", "error_category::slot", cat_slot, HOST_F_HOOK, "M3.1 exception dispatcher"}, {0}};
