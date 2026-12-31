// Group memory and the barrier. Out of range reads 0 and writes nothing.
#include "gpuc.h"
static int ldsClass(const char *rest) { return !strncmp(rest, "read", 4) ? 1 : !strncmp(rest, "write", 5) ? 2 : 4; }
static void ordered(C *c, int kind) {
  if (c->pass != PASS_TEXT && !c->trackSync) return;
  if (!c->ldsBoth) {
    int seen = 0;
    for (uint32_t k = 0; k < c->nop; k++) {
      const char *nm = c->op[k].i.row->name;
      if (c->op[k].i.row->enc == E_DS && strcmp(nm, "ds_swizzle_b32") && strcmp(nm, "ds_bpermute_b32") && strchr(nm, '_'))
        seen |= ldsClass(strchr(nm, '_') + 1);
    }
    c->ldsBoth = (seen == 1 || seen == 2 || seen == 4) ? 2 : 3;
  }
  if (c->ldsBoth == 2) return;
  if (c->ldsPending & ~kind) {
    if (c->trackSync) {
      if (c->tg64) c->curHasSync = 1;
      c->ldsPending = kind;
      return;
    }
    if (c->wave64 && !c->dual) {
      if (c->tg64) emit(c, "threadgroup_barrier(mem_flags::mem_threadgroup);");
      else { c->needDual = 1; emit(c, "simdgroup_barrier(mem_flags::mem_threadgroup);"); }
    } else {
      emit(c, "simdgroup_barrier(mem_flags::mem_threadgroup);");
    }
    c->ldsPending = 0;
  }
  c->ldsPending |= kind;
}
static const char *ldsAddr(C *c, const char *at, unsigned off) {
  return off ? tmp(c, "%s + %uu", at, off) : at;
}
int lowerLds(C *c) {
  const char *n = NAME(c);
  const Inst *i = &c->now->i;
  if (i->row->enc == E_SOPP && !strcmp(n, "s_barrier")) {
    if (c->p->stage != GPU_COMPUTE && c->p->stage != GPU_MESH) refuse(c, "outside compute");
    c->barriers = 1;
    if (c->trackSync) c->curHasSync = 1;
    c->ldsPending = 0;
    int rounds = computeNeedsRounds(c);
    unsigned threads = c->p->group[0] * c->p->group[1] * c->p->group[2];
    int single_sg = !rounds && (c->dual ? (threads <= 64u) : (!c->wave64 && threads <= 32u));
    if (c->p->stage == GPU_COMPUTE && c->opBarFlags) {
      uint8_t bf = c->hasDivBarrier ? c->opBarUnion : c->opBarFlags[c->now - c->op];
      int m = ((rounds || c->usesLds || c->tg64) ? 1 : 0) | ((bf & 1) ? 2 : 0) | ((bf & 2) ? 4 : 0);
      const char *fl = barrierFlagsMask(m);
      emit(c, rounds ? "BARRIER_M(%s)"
                     : single_sg ? "simdgroup_barrier(%s);"
                                 : "threadgroup_barrier(%s);", fl);
    } else {
      emit(c, rounds ? "BARRIER"
                     : single_sg ? "simdgroup_barrier(BARRIER_FLAGS);"
                                 : "threadgroup_barrier(BARRIER_FLAGS);");
    }
    return 1;
  }
  if (i->row->enc != E_DS) return 0;
  if (F_(17, 1)) refuse(c, "GDS");
  if (c->p->stage != GPU_COMPUTE && c->p->stage != GPU_MESH) refuse(c, "outside compute");
  if (c->p->lds_bytes > 32768) refuse(c, "host-limit: group memory of %u bytes", c->p->lds_bytes);
  unsigned o0 = F_(0, 8), o1 = F_(8, 8), off = F_(0, 16), a = instField(i, 32, 8), d0 = instField(i, 40, 8), d1 = instField(i, 48, 8), dst = instField(i, 56, 8);
  const char *at = vop(c, a), *rest = n + 3;
  static const struct { const char *n, *f; int sign, rtn; } A[] = {{"add_u32", "add", 0, 0}, {"sub_u32", "sub", 0, 0}, {"min_i32", "min", 1, 0}, {"max_i32", "max", 1, 0}, {"min_u32", "min", 0, 0}, {"max_u32", "max", 0, 0}, {"and_b32", "and", 0, 0}, {"or_b32", "or", 0, 0}, {"xor_b32", "xor", 0, 0},
    {"add_rtn_u32", "add", 0, 1}, {"sub_rtn_u32", "sub", 0, 1}, {"min_rtn_i32", "min", 1, 1}, {"max_rtn_i32", "max", 1, 1}, {"min_rtn_u32", "min", 0, 1}, {"max_rtn_u32", "max", 0, 1}, {"and_rtn_b32", "and", 0, 1}, {"or_rtn_b32", "or", 0, 1}, {"xor_rtn_b32", "xor", 0, 1}};
  int pair = !strncmp(rest, "read2", 5) || !strncmp(rest, "write2", 6), st64 = strstr(rest, "st64") != 0, wide = !strcmp(rest + strlen(rest) - 2, "64");
  unsigned unit = (wide ? 8 : 4) * (st64 ? 64 : 1), w = wide ? 2 : 1;
  if (!c->usesLds) c->usesLds = 1;
  ordered(c, ldsClass(rest));
  if (!strncmp(rest, "read", 4) && !strstr(rest, "addtid") && (pair || !strcmp(rest, "read_b32") || !strcmp(rest, "read_b64"))) {
    int id = ++c->label;
    if (!c->whole && !pair && wide) {
      emitLane(c, "uint2 r%d_ = LDS_R2(%s);", id, ldsAddr(c, at, off));
      emitLane(c, "%s = r%d_.x;", vop(c, dst), id);
      emitLane(c, "%s = r%d_.y;", vop(c, dst + 1), id);
      return 1;
    }
    if (!c->whole && pair && !wide && !st64 && o1 == o0 + 1u) {
      emitLane(c, "uint2 r%d_ = LDS_R2(%s);", id, ldsAddr(c, at, o0 * 4u));
      emitLane(c, "%s = r%d_.x;", vop(c, dst), id);
      emitLane(c, "%s = r%d_.y;", vop(c, dst + 1), id);
      return 1;
    }
    if (!c->whole && pair && !wide && !st64 && o0 == o1 + 1u) {
      emitLane(c, "uint2 r%d_ = LDS_R2(%s);", id, ldsAddr(c, at, o1 * 4u));
      emitLane(c, "%s = r%d_.y;", vop(c, dst), id);
      emitLane(c, "%s = r%d_.x;", vop(c, dst + 1), id);
      return 1;
    }
    if (!c->whole && pair && wide) {
      emitLane(c, "uint2 r%d_0 = LDS_R2(%s);", id, ldsAddr(c, at, o0 * unit));
      emitLane(c, "uint2 r%d_1 = LDS_R2(%s);", id, ldsAddr(c, at, o1 * unit));
      emitLane(c, "%s = r%d_0.x;", vop(c, dst), id);
      emitLane(c, "%s = r%d_0.y;", vop(c, dst + 1), id);
      emitLane(c, "%s = r%d_1.x;", vop(c, dst + 2), id);
      emitLane(c, "%s = r%d_1.y;", vop(c, dst + 3), id);
      return 1;
    }
    for (unsigned p = 0; p < 1u + pair; p++) for (unsigned k = 0; k < w; k++) emitLane(c, "uint r%d_%u = LDS_R(%s);", id, p * w + k, ldsAddr(c, at, (pair ? (p ? o1 : o0) * unit : off) + 4 * k));
    for (unsigned k = 0; k < w * (1 + pair); k++) emitLane(c, "%s = r%d_%u;", vop(c, dst + k), id, k);
    return 1;
  }
  if (!strncmp(rest, "write", 5) && (pair || !strcmp(rest, "write_b32") || !strcmp(rest, "write_b64"))) {
    if (!c->whole && !pair && wide) {
      emitLane(c, "LDS_W2(%s, %s, %s);", ldsAddr(c, at, off), vop(c, d0), vop(c, d0 + 1));
      return 1;
    }
    if (!c->whole && pair && !wide && !st64 && o1 == o0 + 1u) {
      emitLane(c, "LDS_W2(%s, %s, %s);", ldsAddr(c, at, o0 * 4u), vop(c, d0), vop(c, d1));
      return 1;
    }
    if (!c->whole && pair && wide) {
      emitLane(c, "LDS_W2(%s, %s, %s);", ldsAddr(c, at, o0 * unit), vop(c, d0), vop(c, d0 + 1));
      emitLane(c, "LDS_W2(%s, %s, %s);", ldsAddr(c, at, o1 * unit), vop(c, d1), vop(c, d1 + 1));
      return 1;
    }
    for (unsigned p = 0; p < 1u + pair; p++) for (unsigned k = 0; k < w; k++) emitLane(c, "LDS_W(%s, %s);", ldsAddr(c, at, (pair ? (p ? o1 : o0) * unit : off) + 4 * k), vop(c, (p ? d1 : d0) + k));
    return 1;
  }
  // read_{u8,i8,u16}_d16[_hi]: the (u8 zero- / i8 sign-extended) 16-bit value goes to the low (_d16) or high (_d16_hi)
  // half of dst; the other half keeps its value. Out of range reads 0.
  if (!strcmp(rest, "read_u8_d16") || !strcmp(rest, "read_u8_d16_hi") || !strcmp(rest, "read_i8_d16") || !strcmp(rest, "read_i8_d16_hi") ||
      !strcmp(rest, "read_u16_d16") || !strcmp(rest, "read_u16_d16_hi")) {
    int b16 = rest[6] == '1', hi = strstr(rest, "_hi") != 0;
    const char *v = b16 ? "(x & 0xffffu)" : rest[5] == 'i' ? "(uint(int(x << 24) >> 24) & 0xffffu)" : "(x & 0xffu)", *d = vop(c, dst);
    emitLane(c, "{ uint t = %s; uint x = LDS_R(t) >> ((t & %uu) * 8u); %s = %s; }", ldsAddr(c, at, off), b16 ? 2u : 3u, d,
             hi ? tmp(c, "(%s & 0xffffu) | (%s << 16)", d, v) : tmp(c, "(%s & 0xffff0000u) | %s", d, v));
    return 1;
  }
  if (!strcmp(rest, "read_u16") || !strcmp(rest, "read_i16")) { emitLane(c, "{ uint t = %s; uint x = LDS_R(t) >> ((t & 2u) * 8u); %s = %s; }", ldsAddr(c, at, off), vop(c, dst), rest[5] == 'u' ? "x & 0xffffu" : "uint(int(x << 16) >> 16)"); return 1; }
  if (!strcmp(rest, "read_u8") || !strcmp(rest, "read_i8")) { emitLane(c, "{ uint t = %s; uint x = LDS_R(t) >> ((t & 3u) * 8u); %s = %s; }", ldsAddr(c, at, off), vop(c, dst), rest[5] == 'u' ? "x & 0xffu" : "uint(int(x << 24) >> 24)"); return 1; }
  // write_b16 / write_b8 and their _d16_hi forms: the _d16_hi forms store the data's high half (data >> 16), taken once,
  // to the same byte address; the rest is the ordinary narrow write. The other bytes are another lane's: an atomic pair.
  if (!strcmp(rest, "write_b16") || !strcmp(rest, "write_b8") || !strcmp(rest, "write_b16_d16_hi") || !strcmp(rest, "write_b8_d16_hi")) {
    unsigned m = rest[7] == '1' ? 0xffff : 0xff, s = rest[7] == '1' ? 2 : 3;
    const char *d = strstr(rest, "_d16_hi") ? tmp(c, "(%s >> 16)", vop(c, d0)) : vop(c, d0);
    c->usesLds = 2;
    emitLane(c, "{ uint t = %s, s = (t & %uu) * 8u; if ((t >> 2) < LDS_N) LDS_SUB(t >> 2, 0x%xu << s, (%s & 0x%xu) << s); }", ldsAddr(c, at, off), s, m, d, m);
    return 1;
  }
  if (!strcmp(rest, "cmpst_rtn_b32") || !strcmp(rest, "cmpst_b32")) {
    c->usesLds = 2;
    emitLane(c, "{ uint t = (%s) >> 2, old = %s; if (t < LDS_N) { while (!atomic_compare_exchange_weak_explicit(&lds_[t], &old, %s, memory_order_relaxed, memory_order_relaxed) && old == %s) {} } else old = 0u;%s%s%s }", ldsAddr(c, at, off), vop(c, d0), vop(c, d1), vop(c, d0), rest[6] == 'r' ? " " : "", rest[6] == 'r' ? vop(c, dst) : "", rest[6] == 'r' ? " = old;" : "");
    return 1;
  }
  if (!strcmp(rest, "wrxchg_rtn_b32")) { c->usesLds = 2; emitLane(c, "{ uint t = (%s) >> 2, old = 0u; if (t < LDS_N) old = atomic_exchange_explicit(&lds_[t], %s, memory_order_relaxed); %s = old; }", ldsAddr(c, at, off), vop(c, d0), vop(c, dst)); return 1; }
  for (unsigned k = 0; k < sizeof A / sizeof *A; k++)
    if (!strcmp(A[k].n, rest)) {
      c->usesLds = 2;
      emitLane(c, "{ uint t = (%s) >> 2, old = 0u; if (t < LDS_N) old = uint(atomic_fetch_%s_explicit(%s&lds_[t], %s, memory_order_relaxed));%s%s%s }", ldsAddr(c, at, off), A[k].f, A[k].sign ? "(threadgroup atomic_int *)" : "", A[k].sign ? tmp(c, "int(%s)", vop(c, d0)) : vop(c, d0), A[k].rtn ? " " : "", A[k].rtn ? vop(c, dst) : "", A[k].rtn ? " = old;" : "");
      return 1;
    }
  return 0;
}
