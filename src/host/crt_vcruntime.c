// vcruntime140 and vcruntime140_1: memory and string primitives, setjmp/longjmp, RTTI casts, exception objects, and the seam to the dispatcher.
#include "host_int.h"
#define A(i) hostArg(c, i)
static void v_memcpy(HostCall *c) { gcopy(c, A(0), A(1), A(2)); ret(c, A(0)); }
static void v_memset(HostCall *c) { gfill(c, A(0), (uint8_t)A(1), A(2)); ret(c, A(0)); }
static void v_memcmp(HostCall *c) {
  char x[16384], y[16384]; uint64_t a = A(0), b = A(1), n = A(2);
  for (uint64_t at = 0, k; at < n; at += k) { k = n - at < sizeof x ? n - at : sizeof x; if (!gread(c, a + at, x, k) || !gread(c, b + at, y, k)) return; int r = memcmp(x, y, k); if (r) { ret32(c, r < 0 ? 0xffffffffu : 1); return; } }
  ret32(c, 0);
}
static void v_memchr(HostCall *c) { // like the real one it need not be given more bytes than up to the match
  char b[4096]; uint64_t a = A(0), n = A(2); int ch = (uint8_t)A(1);
  for (uint64_t at = 0, k; at < n; at += k) { k = 4096 - (a + at) % 4096; if (k > n - at) k = n - at; if (!gread(c, a + at, b, k)) return; char *p = memchr(b, ch, k); if (p) { ret(c, a + at + (uint64_t)(p - b)); return; } }
  ret(c, 0);
}
static void v_strchr(HostCall *c) { uint64_t n; const char *s = gstr(c, 0, A(0), ~0ull, &n), *p = memchr(s, (uint8_t)A(1), n + 1); ret(c, p ? A(0) + (uint64_t)(p - s) : 0); }
static void v_strrchr(HostCall *c) { const char *s = gstr(c, 0, A(0), ~0ull, NULL), *p = strrchr(s, (uint8_t)A(1)); ret(c, p ? A(0) + (uint64_t)(p - s) : 0); }
static void v_strstr(HostCall *c) { const char *s = gstr(c, 0, A(0), ~0ull, NULL), *t = gstr(c, 1, A(1), ~0ull, NULL), *p = strstr(s, t); ret(c, p ? A(0) + (uint64_t)(p - s) : 0); }
static void v_wcsrchr(HostCall *c) { uint64_t n; const uint16_t *s = gwstr(c, 0, A(0), ~0ull, &n); uint16_t ch = (uint16_t)A(1); for (uint64_t i = n + 1; i-- > 0;) if (s[i] == ch) { ret(c, A(0) + 2 * i); return; } ret(c, 0); }

// setjmp: the x64 _JUMP_BUFFER
typedef struct { uint64_t frame, rbx, rsp, rbp, rsi, rdi, r12, r13, r14, r15, rip; uint32_t mxcsr; uint16_t fpcsr, spare; uint64_t xmm[10][2]; } JumpBuf;
_Static_assert(sizeof(JumpBuf) == 256 && offsetof(JumpBuf, rip) == 0x50 && offsetof(JumpBuf, xmm) == 0x60, "_JUMP_BUFFER");
static void v_setjmp(HostCall *c) {
  const uint64_t *g = c->r->gpr; JumpBuf b = {g[OS_RDX], g[OS_RBX], g[OS_RSP] + 8, g[OS_RBP], g[OS_RSI], g[OS_RDI], g[12], g[13], g[14], g[15], g64(c, g[OS_RSP]), 0x1f80, 0x27f, 0, {{0}}};
  memcpy(b.xmm, c->r->xmm[6], 160); gwrite(c, A(0), &b, sizeof b); ret32(c, 0);
}
static void v_longjmp(HostCall *c) {
  JumpBuf b; HostRegs *r = c->r; uint32_t val = argU(c, 1); if (!gread(c, A(0), &b, sizeof b)) return;
  if (b.frame) { // the documented form unwinds: the frames left must have nothing to run
    const OsSpace *s = c->rt->o.space; OsX64Context u; OsUnwindResult k; OsDiag d; if (!s) { hostTrap(c, "longjmp with unwinding and HostOptions.space is not set"); return; }
    memcpy(u.gpr, r->gpr, 128); memcpy(u.xmm, r->xmm, 256); u.rip = g64(c, u.gpr[OS_RSP]); u.gpr[OS_RSP] += 8; if (!ok(c)) return;
    for (int i = 0; u.gpr[OS_RSP] < b.rsp; i++) {
      if (i == 4096 || osSehUnwind(s, &u, &k, &d)) { hostTrap(c, "longjmp cannot unwind: %s", i == 4096 ? "too many frames" : d.text); return; }
      if (k.flags & UNW_FLAG_UHANDLER && !k.epilog && !k.leaf) { hostTrap(c, "longjmp leaves a frame with an unwind handler (%s+0x%x): needs the exception dispatcher", s->module[k.module]->name, k.fn.begin); return; }
    }
    if (u.gpr[OS_RSP] != b.rsp) { hostTrap(c, "longjmp target is not a frame of this stack"); return; }
  }
  r->gpr[OS_RBX] = b.rbx; r->gpr[OS_RSP] = b.rsp; r->gpr[OS_RBP] = b.rbp; r->gpr[OS_RSI] = b.rsi; r->gpr[OS_RDI] = b.rdi; r->gpr[12] = b.r12; r->gpr[13] = b.r13; r->gpr[14] = b.r14; r->gpr[15] = b.r15; memcpy(r->xmm[6], b.xmm, 160);
  r->rip = b.rip; ret32(c, val ? val : 1); c->st = HOST_JUMP;
}
// exception objects. __std_exception_data: { const char *what; bool do_free }
static void v_copy(HostCall *c) { // (from, to)
  uint64_t what = g64(c, A(0)), n; uint8_t own = g8(c, A(0) + 8); if (!ok(c)) return; if (own && what) { const char *s = gstr(c, 0, what, ~0ull, &n); if (!ok(c)) return; what = gdup(c, s, n + 1); own = what != 0; } else own = 0; p64(c, A(1), what); p8(c, A(1) + 8, own);
}
static void v_destroy(HostCall *c) { uint64_t what = g64(c, A(0)); uint8_t own = g8(c, A(0) + 8); if (!ok(c)) return; if (own) hostFree(c->rt, what); p64(c, A(0), 0); p8(c, A(0) + 8, 0); }
static void v_exc(HostCall *c) { ret(c, c->t->block + HB_EXC); }
static void v_ctx(HostCall *c) { ret(c, c->t->block + HB_CTX); }
static void v_terminate(HostCall *c) { hostExit(c, "terminate", 3, NULL); }
static void v_purecall(HostCall *c) { if (c->rt->purecall) hostCallGuest(c, c->rt->purecall, NULL, 0); if (ok(c)) hostExit(c, "abort", 3, "pure virtual call"); }
static void v_set_purecall(HostCall *c) { uint64_t o = c->rt->purecall; c->rt->purecall = A(0); ret(c, o); }
static void v_ti_cmp(HostCall *c) { // __std_type_info_data: { undecorated, char decorated[] }; the first decorated character is a dot
  if (A(0) == A(1)) { ret32(c, 0); return; } const char *a = gstr(c, 0, A(0) + 9, ~0ull, NULL), *b = gstr(c, 1, A(1) + 9, ~0ull, NULL); int r = strcmp(a, b); ret32(c, r < 0 ? 0xffffffffu : r > 0);
}
static void v_ti_free(HostCall *c) { uint64_t a[1] = {A(0)}, e = hostCallGuest(c, hostThunk(c->rt, "kernel32", "InterlockedFlushSList"), a, 1); while (e && ok(c)) { uint64_t n = g64(c, e); hostFree(c->rt, e); e = n; } }
// RTTI. COL: signature, offset, cdOffset, type, hierarchy, self (RVAs). Base class descriptor: type, contained, mdisp, pdisp, vdisp, attributes.
static uint64_t place(HostCall *c, uint64_t obj, const int32_t d[3]) { uint64_t p = obj; if (d[1] >= 0) { uint64_t vb = g64(c, obj + (uint64_t)d[1]); p += (uint64_t)d[1] + (uint64_t)(int64_t)(int32_t)g32(c, vb + (uint64_t)d[2]); } return p + (uint64_t)(int64_t)d[0]; }
static bool sameType(HostCall *c, uint64_t a, uint64_t b) { return a == b || !strcmp(gstr(c, 0, a + 16, 4096, NULL), gstr(c, 1, b + 16, 4096, NULL)); }
static void v_cast(HostCall *c) { // (object, vfdelta, source type, target type, is reference)
  uint64_t in = A(0), src = A(2), dst = A(3), out = 0; const bool refr = A(4) & 0xff; uint32_t col[6], hi[4]; if (!in) { ret(c, 0); return; }
  uint64_t l = g64(c, g64(c, in) - 8); if (!gread(c, l, col, 24)) return; if (col[0] != 1) { hostTrap(c, "complete object locator signature %u", col[0]); return; }
  uint64_t base = l - col[5], obj = in - col[1], sub = in - (uint64_t)(int64_t)(int32_t)A(1); if (col[2]) obj -= (uint64_t)(int64_t)(int32_t)g32(c, in - col[2]);
  if (!gread(c, base + col[4], hi, 16) || hi[2] > 1024) { hostTrap(c, "class hierarchy"); return; }
  int32_t b[64][6]; uint64_t bt[64]; uint32_t n = hi[2]; if (n > 64) { hostTrap(c, "%u base classes", n); return; }
  for (uint32_t i = 0; i < n && ok(c); i++) { uint32_t r = g32(c, base + hi[3] + 4ull * i); gread(c, base + r, b[i], 24); bt[i] = base + (uint32_t)b[i][0]; }
  uint32_t targets = 0; uint64_t only = 0; bool public_src = false;
  for (uint32_t i = 0; i < n && !out && ok(c); i++) if (sameType(c, bt[i], dst)) { // down: a target that contains this very source
    uint64_t at = place(c, obj, &b[i][2]); if (!(b[i][5] & 1)) { if (!targets || at != only) targets++; only = at; }
    for (uint32_t j = i; j <= i + (uint32_t)b[i][1] && j < n && ok(c); j++) if (sameType(c, bt[j], src) && place(c, obj, &b[j][2]) == sub && !(b[j][5] & 4)) { out = at; break; }
  }
  if (!out && targets == 1) { // across: the source is a public base of the whole object and the target is an unambiguous one
    for (uint32_t j = 0; j < n && ok(c); j++) if (sameType(c, bt[j], src) && place(c, obj, &b[j][2]) == sub && !(b[j][5] & 9)) public_src = true;
    if (public_src) out = only;
  }
  if (!ok(c)) return;
  if (!out && refr) { hostThrow(c, THROW_BAD_CAST, "Bad dynamic_cast!", 0); return; }
  ret(c, out);
}
// The exception seam
void hostRaise(HostCall *c, uint32_t code, uint32_t flags, uint32_t n, const uint64_t *p) {
  if (!ok(c)) return;
  if (c->rt->o.eh.raise) c->st = c->rt->o.eh.raise(c->rt->o.eh.ctx, c, code, flags, n, p);
  else hostTrap(c, "exception 0x%08x: HostEhOps.raise is not set", code);
}
static void v_throw(HostCall *c) { // (object, ThrowInfo): 0xE06D7363 with the magic number, the object, its ThrowInfo and that image's base
  const uint64_t ti = A(1); const OsModule *m = c->rt->o.space ? osModuleAt(c->rt->o.space, ti) : NULL;
  uint64_t p[4] = {0x19930520, A(0), ti, m ? m->base : ti >= c->rt->data && ti - c->rt->data < c->rt->data_bytes ? c->rt->data : 0}; hostRaise(c, 0xe06d7363u, 1, 4, p);
}
static void v_personality(HostCall *c) { if (c->rt->o.eh.personality) c->st = c->rt->o.eh.personality(c->rt->o.eh.ctx, c); else hostTrap(c, "HostEhOps.personality is not set"); }
#define V(n, f) D("vcruntime", n, f)
#define E(n, f) {"vcruntime", n, f, HOST_F_HOOK, "M3.1 exception dispatcher"}
const HostDef host_vcrt_defs[] = {
  V("memcpy", v_memcpy), V("memmove", v_memcpy), V("memset", v_memset), V("memcmp", v_memcmp), V("memchr", v_memchr), V("strchr", v_strchr), V("strrchr", v_strrchr), V("strstr", v_strstr), V("wcsrchr", v_wcsrchr), V("__intrinsic_setjmp", v_setjmp), V("longjmp", v_longjmp),
  V("__std_exception_copy", v_copy), V("__std_exception_destroy", v_destroy), V("__current_exception", v_exc), V("__current_exception_context", v_ctx), V("__std_terminate", v_terminate), V("_purecall", v_purecall), V("_set_purecall_handler", v_set_purecall),
  V("__std_type_info_compare", v_ti_cmp), V("__std_type_info_destroy_list", v_ti_free), V("__RTDynamicCast", v_cast), E("_CxxThrowException", v_throw), E("__C_specific_handler", v_personality), E("__CxxFrameHandler3", v_personality), E("__CxxFrameHandler4", v_personality), {0}};
