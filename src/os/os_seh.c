// .pdata/.xdata: table checks, decoder, one-frame virtual unwinder.
#include "os_internal.h"
#define LL(x) ((unsigned long long)(x))
enum { MAX_CHAIN = 32 };

static OsErr table(const OsImage *m, const uint8_t **p, uint32_t *n, OsDiag *d) {
  OsDir x = m->dir[OS_DIR_EXCEPTION]; *p = NULL; *n = 0;
  if (!x.size) return OS_OK;
  if (x.size % 12 || x.rva & 3) return osFail(d, OS_E_PDATA_SIZE, x.rva, x.size, "exception directory 0x%x + 0x%x is not whole aligned 12-byte entries", x.rva, x.size);
  if (!(*p = osPePtr(m, x.rva, x.size))) return osFail(d, OS_E_PDATA_RANGE, x.rva, x.size, "exception directory 0x%x + 0x%x is not file-backed", x.rva, x.size);
  *n = x.size / 12;
  return OS_OK;
}
static OsRuntimeFunction entryAt(const uint8_t *p, uint32_t i) { p += 12ull * i; return (OsRuntimeFunction){rd32(p), rd32(p + 4), rd32(p + 8)}; }
// What is wrong with one entry, given the one before it.
static OsErr checkEntry(const OsImage *m, uint32_t i, OsRuntimeFunction f, uint32_t before, OsDiag *d) {
  if (f.begin >= f.end) return osFail(d, OS_E_PDATA_RANGE, f.begin, f.end, ".pdata %u: [0x%x, 0x%x) is empty or reversed", i, f.begin, f.end);
  const OsSection *s = osPeSection(m, f.begin);
  if (!s || !(s->rights & OS_X) || f.end - s->va > s->map_size) return osFail(d, OS_E_PDATA_RANGE, f.begin, f.end, ".pdata %u: [0x%x, 0x%x) is not inside one executable section", i, f.begin, f.end);
  if (f.begin < before) return osFail(d, OS_E_PDATA_ORDER, f.begin, before, ".pdata %u: 0x%x is before the previous entry's end 0x%x", i, f.begin, before);
  if (f.unwind & 1) return osFail(d, OS_E_UNWIND_INDIRECT, f.unwind, i, ".pdata %u: indirect entry 0x%x is not supported", i, f.unwind);
  if (f.unwind & 3) return osFail(d, OS_E_UNWIND_RANGE, f.unwind, i, ".pdata %u: unwind info 0x%x is not 4-aligned", i, f.unwind);
  return OS_OK;
}
OsErr osSehTable(const OsImage *m, uint32_t *functions, OsDiag *d) {
  const uint8_t *p; uint32_t n, before = 0; OsErr e = table(m, &p, &n, d);
  if (e) return e;
  for (uint32_t i = 0; i < n; i++) { OsRuntimeFunction f = entryAt(p, i); if ((e = checkEntry(m, i, f, before, d))) return e; before = f.end; }
  if (functions) *functions = n;
  return osOkay(d);
}
OsErr osSehLookup(const OsImage *m, uint32_t rva, OsRuntimeFunction *f, int *found, OsDiag *d) {
  const uint8_t *p; uint32_t n; OsErr e = table(m, &p, &n, d); *found = 0;
  if (e) return e;
  for (uint32_t lo = 0, hi = n; lo < hi;) {
    uint32_t i = lo + (hi - lo) / 2; OsRuntimeFunction g = entryAt(p, i);
    if (rva < g.begin) hi = i; else if (rva >= g.end) lo = i + 1; else { *f = g; *found = 1; return osOkay(d); }
  }
  return osOkay(d);
}
OsErr osSehDecode(const OsImage *m, uint32_t rva, OsUnwindInfo *u, OsDiag *d) {
  u->nops = u->handler_rva = u->handler_data_rva = 0; u->chain = (OsRuntimeFunction){0};
  const uint8_t *p = rva & 3 ? NULL : osPePtr(m, rva, 4);
  if (!p) return osFail(d, OS_E_UNWIND_RANGE, rva, 4, "unwind info 0x%x is unaligned or not file-backed", rva);
  uint32_t count = p[2], codes = rva + 4, after = codes + 2 * ((count + 1) & ~1u);
  u->version = p[0] & 7; u->flags = p[0] >> 3; u->prolog = p[1]; u->frame_reg = p[3] & 15; u->frame_offset = (p[3] >> 4) * 16u;
  if (u->version != 1 && u->version != 2) return osFail(d, OS_E_UNWIND_VERSION, rva, u->version, "unwind info 0x%x has version %u", rva, u->version);
  if (u->flags & ~7u || (u->flags & UNW_FLAG_CHAININFO && u->flags & 3)) return osFail(d, OS_E_UNWIND_FLAGS, rva, u->flags, "unwind info 0x%x has flags 0x%x", rva, u->flags);
  const uint8_t *c = p + 4; // all of it must lie in one section
  if (!osPePtr(m, rva, after - rva)) return osFail(d, OS_E_UNWIND_RANGE, codes, count, "unwind info 0x%x: its %u codes are not file-backed", rva, count);
  uint32_t last = 255; int fp = 0, epilogs = 0, others = 0, mach = 0;
  for (uint32_t i = 0; i < count;) {
    const uint8_t *q = c + 2 * i; OsUnwindOp o = {q[0], q[1] & 15, q[1] >> 4, 0}; uint32_t slots = 1; int bad = 0;
    switch (o.op) {
      case UWOP_PUSH_NONVOL: bad = o.info == OS_RSP; break;
      case UWOP_ALLOC_LARGE: slots = o.info == 0 ? 2 : 3; bad = o.info > 1; break;
      case UWOP_ALLOC_SMALL: o.value = o.info * 8u + 8; break;
      case UWOP_SET_FPREG: fp++; break;
      case UWOP_SAVE_NONVOL: slots = 2; bad = o.info == OS_RSP; break;
      case UWOP_SAVE_NONVOL_FAR: slots = 3; bad = o.info == OS_RSP; break;
      case UWOP_EPILOG: bad = u->version != 2; break;
      case UWOP_SAVE_XMM128: slots = 2; break;
      case UWOP_SAVE_XMM128_FAR: slots = 3; break;
      case UWOP_PUSH_MACHFRAME: bad = o.info > 1; break;
      default: bad = 1;
    }
    if (bad) return osFail(d, OS_E_UNWIND_OPCODE, rva, o.op, "unwind info 0x%x: code %u, opcode %u with operand %u, is not supported in version %u", rva, i, o.op, o.info, u->version);
    if (slots > count - i) return osFail(d, OS_E_UNWIND_CODES, rva, i, "unwind info 0x%x: code %u needs %u slots, %u are left", rva, i, slots, count - i);
    uint32_t w = slots == 2 ? rd16(q + 2) : slots == 3 ? rd32(q + 2) : 0;
    switch (o.op) {
      case UWOP_ALLOC_LARGE: o.value = slots == 2 ? w * 8 : w; if (o.value & 7 || !o.value) return osFail(d, OS_E_UNWIND_CODES, rva, o.value, "unwind info 0x%x: allocation of %u bytes", rva, o.value); break;
      case UWOP_SAVE_NONVOL: o.value = w * 8; break;
      case UWOP_SAVE_XMM128: o.value = w * 16; break;
      case UWOP_SAVE_NONVOL_FAR: case UWOP_SAVE_XMM128_FAR: o.value = w; if (w & (o.op == UWOP_SAVE_NONVOL_FAR ? 7 : 15)) return osFail(d, OS_E_UNWIND_CODES, rva, w, "unwind info 0x%x: save offset 0x%x is unaligned", rva, w); break;
      case UWOP_EPILOG: // the first holds the epilogs' size and whether one is at the very end, the rest their distances from the end
        if (others) return osFail(d, OS_E_UNWIND_CODES, rva, i, "unwind info 0x%x: epilog code %u follows a prolog code", rva, i);
        o.value = epilogs++ ? o.offset | (uint32_t)o.info << 8 : o.offset;
        break;
      default: break;
    }
    if (o.op != UWOP_EPILOG) {
      if (o.offset > u->prolog && !(u->flags & UNW_FLAG_CHAININFO && !u->prolog)) return osFail(d, OS_E_UNWIND_PROLOG, rva, o.offset, "unwind info 0x%x: code %u at offset %u is past the %u-byte prolog", rva, i, o.offset, u->prolog);
      if (o.offset > last) return osFail(d, OS_E_UNWIND_PROLOG, rva, o.offset, "unwind info 0x%x: code %u at offset %u is out of order", rva, i, o.offset);
      if (mach) return osFail(d, OS_E_UNWIND_CODES, rva, i, "unwind info 0x%x: a code follows the machine frame", rva);
      mach = o.op == UWOP_PUSH_MACHFRAME; last = o.offset; others++;
    }
    u->ops[u->nops++] = o; i += slots;
  }
  if (fp > 1 || (fp && !u->frame_reg) || u->frame_reg == OS_RSP) return osFail(d, OS_E_UNWIND_FRAME, rva, u->frame_reg, "unwind info 0x%x: %d frame-pointer codes with frame register %u", rva, fp, u->frame_reg);
  if (u->flags & UNW_FLAG_CHAININFO) {
    const uint8_t *q = osPePtr(m, rva, after - rva + 12) ? p + (after - rva) : NULL;
    if (!q) return osFail(d, OS_E_UNWIND_RANGE, after, 12, "unwind info 0x%x: its chained entry is not file-backed", rva);
    u->chain = entryAt(q, 0);
    if (u->chain.unwind & 1) return osFail(d, OS_E_UNWIND_INDIRECT, u->chain.unwind, 0, "unwind info 0x%x: indirect chained entry", rva);
    if (u->chain.unwind & 3 || u->chain.begin >= u->chain.end || !osExecutable(m, u->chain.begin)) return osFail(d, OS_E_UNWIND_CHAIN, rva, u->chain.begin, "unwind info 0x%x: chained entry [0x%x, 0x%x) is malformed", rva, u->chain.begin, u->chain.end);
  } else if (u->flags & 3) {
    const uint8_t *q = osPePtr(m, rva, after - rva + 4) ? p + (after - rva) : NULL;
    if (!q) return osFail(d, OS_E_UNWIND_RANGE, after, 4, "unwind info 0x%x: its handler is not file-backed", rva);
    u->handler_rva = rd32(q); u->handler_data_rva = after + 4;
    if (!osExecutable(m, u->handler_rva)) return osFail(d, OS_E_UNWIND_HANDLER, rva, u->handler_rva, "unwind info 0x%x: handler 0x%x is not executable code", rva, u->handler_rva);
  }
  return osOkay(d);
}
// The primary entry at the top of a function's chain.
static OsErr primary(const OsImage *m, OsRuntimeFunction f, OsRuntimeFunction *top, OsDiag *d) {
  OsUnwindInfo u; OsErr e;
  for (int k = 0; k <= MAX_CHAIN; k++) {
    if ((e = osSehDecode(m, f.unwind, &u, d))) return e;
    if (!(u.flags & UNW_FLAG_CHAININFO)) { *top = f; return OS_OK; }
    OsRuntimeFunction g; int found;
    if ((e = osSehLookup(m, u.chain.begin, &g, &found, d))) return e;
    if (!found || g.begin != u.chain.begin || g.end != u.chain.end || g.unwind != u.chain.unwind) return osFail(d, OS_E_UNWIND_CHAIN, f.unwind, u.chain.begin, "unwind info 0x%x chains to [0x%x, 0x%x), which is not a table entry", f.unwind, u.chain.begin, u.chain.end);
    f = u.chain;
  }
  return osFail(d, OS_E_UNWIND_CHAIN, f.unwind, MAX_CHAIN, "unwind info chain at 0x%x is cyclic or longer than %d", f.unwind, MAX_CHAIN);
}

// Virtual unwind
typedef struct { const OsSpace *s; OsDiag *d; } Walk;
static OsErr load(const Walk *w, uint64_t va, void *to, uint32_t n) {
  if (osGuestRead(&w->s->mem, va, to, n, NULL)) return osFail(w->d, OS_E_SEH_STACK, va, n, "unwind cannot read %u stack bytes at 0x%llx", n, LL(va));
  return OS_OK;
}
static OsErr pop(const Walk *w, OsX64Context *c, uint64_t *to) {
  uint64_t v; OsErr e = load(w, c->gpr[OS_RSP], &v, 8);
  if (!e) { c->gpr[OS_RSP] += 8; *to = v; } // in this order, for nobody pops RSP
  return e;
}
// Is `rva` inside the epilog of [f.begin, f.end)? The forms the ABI allows: [add rsp, n | lea rsp, [fp + n]], pops, then ret or a jump out.
// With c, also carries it out, up to and not including the return.
static OsErr epilog(const Walk *w, const OsModule *m, OsRuntimeFunction f, const OsUnwindInfo *u, uint32_t rva, int *is, OsX64Context *c) {
  const uint8_t *p = osPePtr(&m->img, rva, f.end - rva), *end; OsErr e; *is = 0;
  if (!p) return osFail(w->d, OS_E_PDATA_RANGE, rva, f.end, "code at 0x%x is not file-backed", rva);
  end = p + (f.end - rva);
#define LEFT(n) ((size_t)(end - p) >= (size_t)(n))
  if (LEFT(4) && p[0] == 0x48 && p[1] == 0x83 && p[2] == 0xc4) { if (c) c->gpr[OS_RSP] += (uint64_t)(int64_t)(int8_t)p[3]; p += 4; }
  else if (LEFT(7) && p[0] == 0x48 && p[1] == 0x81 && p[2] == 0xc4) { if (c) c->gpr[OS_RSP] += (uint64_t)(int64_t)(int32_t)rd32(p + 3); p += 7; }
  else if (LEFT(4) && (p[0] & 0xfe) == 0x48 && p[1] == 0x8d && u->frame_reg && (p[2] & 0x38) == 0x20 && (p[2] & 7) == (u->frame_reg & 7) && (p[0] & 1) == u->frame_reg >> 3) {
    uint32_t mod = p[2] >> 6, sib = (p[2] & 7) == 4, k = 3 + sib; // a base of R12 needs a SIB byte
    if ((mod == 1 || mod == 2) && (!sib || p[3] == 0x24) && LEFT(k + (mod == 1 ? 1 : 4))) {
      int64_t disp = mod == 1 ? (int8_t)p[k] : (int32_t)rd32(p + k);
      if (c) c->gpr[OS_RSP] = c->gpr[u->frame_reg] + (uint64_t)disp;
      p += k + (mod == 1 ? 1 : 4);
    }
  }
  for (;;) {
    uint32_t r;
    if (LEFT(1) && (p[0] & 0xf8) == 0x58) { r = p[0] & 7; p += 1; }
    else if (LEFT(2) && p[0] == 0x41 && (p[1] & 0xf8) == 0x58) { r = (p[1] & 7) | 8; p += 2; }
    else break;
    if (r == OS_RSP) return OS_OK;
    if (c && (e = pop(w, c, &c->gpr[r]))) return e;
  }
  if (LEFT(1) && p[0] == 0xc3) *is = 1;
  else if (LEFT(3) && p[0] == 0xc2) *is = 1;
  else if (LEFT(2) && p[0] == 0xf3 && p[1] == 0xc3) *is = 1;
  else if (LEFT(2) && p[0] == 0xff && p[1] == 0x25) *is = LEFT(6);
  else if (LEFT(3) && p[0] == 0x48 && p[1] == 0xff && (p[2] & 0x38) == 0x20) *is = 1;
  else if ((LEFT(2) && p[0] == 0xeb) || (LEFT(5) && p[0] == 0xe9)) {
    uint32_t at = f.end - (uint32_t)(end - p); int64_t to = p[0] == 0xeb ? at + 2 + (int64_t)(int8_t)p[1] : at + 5 + (int64_t)(int32_t)rd32(p + 1);
    if (to < 0 || to >= m->img.image_size) return OS_OK;
    // A jump to elsewhere in the same function, whichever of its pieces, is no tail call; to its beginning it is.
    OsRuntimeFunction g, top, gtop; int found;
    if (to > f.begin && to < f.end) return OS_OK;
    if ((e = primary(&m->img, f, &top, w->d))) return e;
    if (to == top.begin) { *is = 1; return OS_OK; }
    if ((e = osSehLookup(&m->img, (uint32_t)to, &g, &found, w->d))) return e;
    if (found) { if ((e = primary(&m->img, g, &gtop, w->d))) return e; if (gtop.begin == top.begin) return OS_OK; }
    *is = 1;
  }
#undef LEFT
  return OS_OK;
}
OsErr osSehUnwind(const OsSpace *s, OsX64Context *ctx, OsUnwindResult *out, OsDiag *d) {
  OsX64Context c = *ctx; OsUnwindResult r = {0}; Walk w = {s, d}; OsErr e; int found, is = 0;
  OsModule *m = osModuleAt(s, c.rip);
  if (!m) return osFail(d, OS_E_SEH_NO_MODULE, c.rip, 0, "RIP 0x%llx is in no loaded module", LL(c.rip));
  uint32_t rva = (uint32_t)(c.rip - m->base);
  for (uint32_t i = 0; i < s->nmodules; i++) if (s->module[i] == m) r.module = i;
  if (!osExecutable(&m->img, rva)) return osFail(d, OS_E_SEH_NO_MODULE, c.rip, rva, "RIP 0x%llx (%s + 0x%x) is not executable", LL(c.rip), m->name, rva);
  if ((e = osSehLookup(&m->img, rva, &r.fn, &found, d))) return e;
  if (!found) { r.leaf = 1; r.establisher = c.gpr[OS_RSP]; if ((e = pop(&w, &c, &c.rip))) return e; goto done; } // no entry: a leaf that changed nothing
  OsUnwindInfo u; uint32_t off = rva - r.fn.begin;
  if ((e = osSehDecode(&m->img, r.fn.unwind, &u, d))) return e;
  r.establisher = c.gpr[OS_RSP];
  if (u.version == 2) { // the epilogs are listed; their code must then be one
    uint32_t size = 0, k = 0;
    for (uint32_t i = 0; i < u.nops && u.ops[i].op == UWOP_EPILOG; i++) {
      uint32_t dist = k++ ? u.ops[i].value : (size = u.ops[i].value, u.ops[i].info & 1 ? size : 0), start = r.fn.end - dist;
      if (!dist || dist > r.fn.end - r.fn.begin || rva < start || rva - start >= size) continue;
      OsX64Context t = c;
      if ((e = epilog(&w, m, r.fn, &u, rva, &is, &t))) return e;
      if (!is) return osFail(d, OS_E_SEH_EPILOG, rva, r.fn.unwind, "0x%x is in an epilog of unwind info 0x%x but is not epilog code", rva, r.fn.unwind);
      c = t; break;
    }
  } else if (off >= u.prolog || u.flags & UNW_FLAG_CHAININFO) {
    if ((e = epilog(&w, m, r.fn, &u, rva, &is, NULL))) return e;
    if (is && (e = epilog(&w, m, r.fn, &u, rva, &is, &c))) return e;
  }
  if (is) { r.epilog = 1; if ((e = pop(&w, &c, &c.rip))) return e; goto done; } // handlers do not run in an epilog
  OsRuntimeFunction f = r.fn;
  for (int level = 0;; level++) {
    if (level > MAX_CHAIN) return osFail(d, OS_E_UNWIND_CHAIN, f.unwind, level, "unwind info chain at 0x%x is cyclic or longer than %d", f.unwind, MAX_CHAIN);
    int whole = level || off >= u.prolog, set = whole || u.flags & UNW_FLAG_CHAININFO; // is the frame register set up yet?
    for (uint32_t i = 0; i < u.nops; i++) set |= u.ops[i].op == UWOP_SET_FPREG && off >= u.ops[i].offset;
    uint64_t base = u.frame_reg && set ? c.gpr[u.frame_reg] - u.frame_offset : c.gpr[OS_RSP]; // what saves are relative to
    if (!level) r.establisher = base;
    for (uint32_t i = 0; i < u.nops && !r.machframe; i++) {
      OsUnwindOp *o = &u.ops[i];
      if (o->op == UWOP_EPILOG || (!whole && o->offset > off)) continue;
      switch (o->op) {
        case UWOP_PUSH_NONVOL: e = pop(&w, &c, &c.gpr[o->info]); break;
        case UWOP_ALLOC_LARGE: case UWOP_ALLOC_SMALL: c.gpr[OS_RSP] += o->value; break;
        case UWOP_SET_FPREG: c.gpr[OS_RSP] = c.gpr[u.frame_reg] - u.frame_offset; break;
        case UWOP_SAVE_NONVOL: case UWOP_SAVE_NONVOL_FAR: e = load(&w, base + o->value, &c.gpr[o->info], 8); break;
        case UWOP_SAVE_XMM128: case UWOP_SAVE_XMM128_FAR: e = load(&w, base + o->value, &c.xmm[o->info], 16); break;
        case UWOP_PUSH_MACHFRAME: { // [error code] RIP CS RFLAGS RSP SS
          uint64_t at = c.gpr[OS_RSP] + (o->info ? 8 : 0), ip, sp;
          if (!(e = load(&w, at, &ip, 8)) && !(e = load(&w, at + 24, &sp, 8))) { c.rip = ip; c.gpr[OS_RSP] = sp; r.machframe = 1; }
          break;
        }
        default: return osFail(d, OS_E_UNWIND_OPCODE, f.unwind, o->op, "unwind info 0x%x: opcode %u", f.unwind, o->op);
      }
      if (e) return e;
    }
    if (u.flags & 3 && whole) { r.flags = u.flags; r.handler_rva = u.handler_rva; r.handler_data_rva = u.handler_data_rva; }
    if (r.machframe || !(u.flags & UNW_FLAG_CHAININFO)) break;
    f = u.chain;
    if ((e = osSehDecode(&m->img, f.unwind, &u, d))) return e;
  }
  if (!r.machframe && (e = pop(&w, &c, &c.rip))) return e;
done:
  *ctx = c;
  if (out) *out = r;
  return osOkay(d);
}
