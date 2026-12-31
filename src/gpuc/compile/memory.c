// Scalar loads, buffers, global memory.
#include "gpuc.h"
static const char *window = "WINDOW";
static const char *add64(C *c, const char *lo, const char *hi) { return tmp(c, "as_type<ulong>(uint2(%s, %s))", lo, hi); }
static int findHmem(const C *c, unsigned reg, int isBuf) {
  if (c->pass != PASS_TEXT) return -1;
  for (unsigned k = 0; k < c->nhmem; k++)
    if (c->hmem[k].isBuf == (uint8_t)isBuf && c->hmem[k].reg == reg && (!c->hmem[k].inLoop || c->hmem[k].inLoop[c->cur])) return (int)k;
  return -1;
}
static int isMemRegsUniform(const C *c, unsigned reg, unsigned n) {
  if (!c->hasUniform) return 0;
  for (unsigned k = 0; k < n; k++) if (reg + k >= R_SCC || c->uni[reg + k] != UNI_UNIF) return 0;
  return 1;
}
static int isSrcUniform(const C *c, unsigned code) {
  if (!c->hasUniform) return 0;
  if (code == R_NULL || code >= 128) return 1;
  return code < R_SCC && c->uni[code] == UNI_UNIF;
}
static int opMemBaseReg(const Op *op, int *isBuf) {
  const Inst *i = &op->i;
  int enc = i->row->enc;
  const char *nm = i->row->name;
  if (enc == E_MUBUF || enc == E_MTBUF) { *isBuf = 1; return (int)(instField(i, 48, 5) * 4u); }
  if (enc == E_SMEM && !strncmp(nm, "s_buffer_load_dword", 19)) { *isBuf = 1; return (int)(instField(i, 0, 6) * 2u); }
  if (enc == E_FLAT_GLBL) {
    unsigned sa = instField(i, 48, 7);
    if (sa != R_NULL && sa < R_SCC) { *isBuf = 0; return (int)sa; }
    return -1;
  }
  if (enc == E_SMEM && !strncmp(nm, "s_load_dword", 12)) { *isBuf = 0; return (int)(instField(i, 0, 6) * 2u); }
  return -1;
}
static int opUsesMemBase(const Op *op, unsigned reg, int isBuf) {
  int b = 0;
  int r = opMemBaseReg(op, &b);
  return r >= 0 && (unsigned)r == reg && b == isBuf;
}
static int strictlyDominates(const C *c, int a, int b) {
  if (b == a || b <= 0) return 0;
  int arpo = c->block[a].rpo;
  int x = c->block[b].idom;
  while (x != a && x > 0 && c->block[x].rpo > arpo) x = c->block[x].idom;
  return x == a;
}
static int seenInsert(int seen[256], int v) {
  unsigned h = ((unsigned)v * 2654435761u) & 255u;
  for (unsigned step = 0; step < 256u; step++) {
    unsigned idx = (h + step) & 255u;
    if (seen[idx] == v) return 0;
    if (seen[idx] < 0) { seen[idx] = v; return 1; }
  }
  return 0;
}
// Count uses of (reg, isBuf) in strictly-dominated unclobbered descendants of blk (capped at want uses / 128 blocks).
static int countDomMemUses(const C *c, int blk, unsigned reg, int isBuf, int want) {
  unsigned nregs = isBuf ? 4u : 2u;
  int q[128], seen[256];
  for (int k = 0; k < 256; k++) seen[k] = -1;
  int qh = 0, qt = 0, uses = 0;
  seenInsert(seen, blk);
  const Block *b = &c->block[blk];
  for (int e = 0; e < 2; e++) {
    int nx = b->next[e];
    if (nx > 0 && nx < c->nblock && seenInsert(seen, nx) && qt < 128) q[qt++] = nx;
  }
  while (qh < qt) {
    int u = q[qh++];
    if (!strictlyDominates(c, blk, u)) continue;
    const Block *bu = &c->block[u];
    int clob = 0;
    for (unsigned k = 0; k < nregs; k++) if (regHas(&bu->clobberFromIdom, reg + k)) { clob = 1; break; }
    if (clob) continue;
    uint32_t uend = bu->first + bu->count;
    for (uint32_t idx = bu->first; idx < uend; idx++) {
      const Op *op = &c->op[idx];
      if (opUsesMemBase(op, reg, isBuf)) {
        if (++uses >= want) return uses;
      }
      for (unsigned k = 0; k < nregs; k++) if (regHas(&op->def, reg + k)) { clob = 1; break; }
      if (clob) break;
    }
    if (clob) continue;
    for (int e = 0; e < 2; e++) {
      int nx = bu->next[e];
      if (nx > 0 && nx < c->nblock && seenInsert(seen, nx) && qt < 128) q[qt++] = nx;
    }
  }
  return uses;
}
// Returns bitmask: bit 0 = later use in same block, bit 1 = later use in a strictly-dominated block.
static int hasLaterMemUse(const C *c, unsigned reg, int isBuf) {
  unsigned nregs = isBuf ? 4u : 2u;
  for (unsigned k = 0; k < nregs; k++) if (regHas(&c->now->def, reg + k)) return 0;
  const Block *b = &c->block[c->cur];
  uint32_t cur = (uint32_t)(c->now - c->op);
  uint32_t end = b->first + b->count;
  int same = 0, clobCur = 0;
  for (uint32_t idx = cur + 1; idx < end; idx++) {
    const Op *op = &c->op[idx];
    if (opUsesMemBase(op, reg, isBuf)) same = 1;
    for (unsigned k = 0; k < nregs; k++) if (regHas(&op->def, reg + k)) { clobCur = 1; break; }
    if (clobCur) break;
  }
  if (clobCur || !c->reducible) return same;
  if (countDomMemUses(c, c->cur, reg, isBuf, 1) >= 1) return same | 2;
  return same;
}
static const char *allocDmem(C *c, unsigned reg, uint32_t ver, int isBuf, int canHoist, int *outUnif) {
  unsigned nregs = isBuf ? 4u : 2u;
  if (isBuf ? c->maxDbd >= 128u : c->maxDwb >= 64u) return NULL;
  unsigned slot = c->ndmem;
  for (unsigned k = 0; k < c->ndmem; k++) {
    if (c->dmem[k].reg == ~0u) { slot = k; break; }
  }
  if (slot >= 128u) return NULL;
  if (slot == c->ndmem) c->ndmem++;
  c->usesMemory = 1;
  for (unsigned k = 0; k < nregs; k++) markS(c, reg + k);
  int unif = isMemRegsUniform(c, reg, nregs);
  int id = (int)(isBuf ? c->maxDbd++ : c->maxDwb++);
  c->dmem[slot].reg = reg;
  c->dmem[slot].version = ver;
  c->dmem[slot].label = id;
  c->dmem[slot].isBuf = (uint8_t)isBuf;
  c->dmem[slot].uniform = (uint8_t)unif;
  if (outUnif) *outUnif = unif;
  const char *stmt = isBuf
    ? tmp(c, "dbd%d_ = %s(uint4(s%u, s%u, s%u, s%u), env);\n",
          id, unif ? "g_bufdesc_u" : "g_bufdesc", reg, reg + 1, reg + 2, reg + 3)
    : tmp(c, "dwb%d_ = %s(as_type<ulong>(uint2(s%u, s%u)), env);\n",
          id, unif ? "g_winbase_u" : "g_winbase", reg, reg + 1);
  if (canHoist) {
    if (c->dual) emitBeforeIsland(c, stmt, strlen(stmt));
    else emitBeforeGuard(c, stmt, strlen(stmt));
  } else {
    emit(c, "%.*s", (int)(strlen(stmt) - 1), stmt);
  }
  return tmp(c, "%s%d_", isBuf ? "dbd" : "dwb", id);
}
// At exit of a dominating block (outside any guard/island), pre-hoist descriptors defined here
// that are reused >= 2 times across strictly-dominated sibling/descendant blocks (e.g. s_load_dwordx4
// followed by a branch tree whose arms all use the loaded buffer descriptor).
void prehoistBlockExitMem(C *c, int n) {
  if (c->pass != PASS_TEXT || !c->reducible || c->whole || c->emitTarget || c->nblock <= 1) return;
  const Block *b = &c->block[n];
  if (b->next[0] < 0 && b->next[1] < 0) return;
  Regs blkDef = {{0}};
  for (uint32_t idx = b->first; idx < b->first + b->count; idx++)
    for (int w = 0; w < 3; w++) blkDef.w[w] |= c->op[idx].def.w[w];
  if (n == 0) for (int w = 0; w < 3; w++) blkDef.w[w] |= b->in.w[w];
  if (!(blkDef.w[0] | blkDef.w[1] | blkDef.w[2])) return;
  // Single quick BFS over up to 64 strictly-dominated descendants to discover candidate base regs.
  Regs seenBuf = {{0}}, seenWb = {{0}};
  int q[64], seen[256];
  for (int k = 0; k < 256; k++) seen[k] = -1;
  int qh = 0, qt = 0;
  seenInsert(seen, n);
  for (int e = 0; e < 2; e++) {
    int nx = b->next[e];
    if (nx > 0 && nx < c->nblock && seenInsert(seen, nx) && qt < 64) q[qt++] = nx;
  }
  while (qh < qt) {
    int u = q[qh++];
    if (!strictlyDominates(c, n, u)) continue;
    const Block *bu = &c->block[u];
    uint32_t uend = bu->first + bu->count;
    for (uint32_t idx = bu->first; idx < uend; idx++) {
      int isBuf = 0;
      int r = opMemBaseReg(&c->op[idx], &isBuf);
      if (r >= 0 && (unsigned)r < R_SCC) {
        if (isBuf) regPut(&seenBuf, (unsigned)r);
        else regPut(&seenWb, (unsigned)r);
      }
    }
    for (int e = 0; e < 2; e++) {
      int nx = bu->next[e];
      if (nx > 0 && nx < c->nblock && seenInsert(seen, nx) && qt < 64) q[qt++] = nx;
    }
  }
  for (int isBuf = 1; isBuf >= 0; isBuf--) {
    const Regs *cand = isBuf ? &seenBuf : &seenWb;
    unsigned nregs = isBuf ? 4u : 2u;
    if (!(cand->w[0] | cand->w[1] | cand->w[2])) continue;
    for (unsigned reg = 0; reg + nregs <= R_SCC; reg++) {
      if (!regHas(cand, reg)) continue;
      int defHere = 0, ok = 1;
      uint32_t ver = 0;
      for (unsigned k = 0; k < nregs; k++) {
        unsigned r = reg + k;
        if (regHas(&blkDef, r)) defHere = 1;
        if (!regHas(&b->out, r) || (r > R_VCC + 1 && r < R_M0) || c->kind[r] == KIND_M) { ok = 0; break; }
        if (c->version[r] > ver) ver = c->version[r];
      }
      if (!defHere || !ok) continue;
      if (findHmem(c, reg, isBuf) >= 0) continue;
      int already = 0;
      for (unsigned k = 0; k < c->ndmem; k++) {
        if (c->dmem[k].isBuf == (uint8_t)isBuf && c->dmem[k].reg == reg && c->dmem[k].version == ver) { already = 1; break; }
      }
      if (already) continue;
      if (countDomMemUses(c, n, reg, isBuf, 2) >= 2) (void)allocDmem(c, reg, ver, isBuf, 0, NULL);
    }
  }
}
static const char *findOrCacheMem(C *c, unsigned reg, int isBuf, int *outUnif) {
  if (c->pass != PASS_TEXT) return NULL;
  int hi = findHmem(c, reg, isBuf);
  if (hi >= 0) {
    if (outUnif) *outUnif = c->hmem[hi].uniform;
    return tmp(c, "%s%d_", isBuf ? "bd" : "wb", c->hmem[hi].label);
  }
  unsigned nregs = isBuf ? 4u : 2u;
  if (c->whole || reg + nregs > R_SCC) return NULL;
  uint32_t ver = 0;
  for (unsigned k = 0; k < nregs; k++) {
    unsigned r = reg + k;
    if ((r > R_VCC + 1 && r < R_M0) || c->kind[r] == KIND_M) return NULL;
    if (c->version[r] > ver) ver = c->version[r];
  }
  for (unsigned k = 0; k < c->ndmem; k++) {
    if (c->dmem[k].isBuf == (uint8_t)isBuf && c->dmem[k].reg == reg && c->dmem[k].version == ver) {
      if (outUnif) *outUnif = c->dmem[k].uniform && isMemRegsUniform(c, reg, nregs);
      return tmp(c, "%s%d_", isBuf ? "dbd" : "dwb", c->dmem[k].label);
    }
  }
  for (unsigned k = 0; k < c->nbmem; k++) {
    if (c->bmem[k].isBuf == (uint8_t)isBuf && c->bmem[k].reg == reg && c->bmem[k].version == ver) {
      if (outUnif) *outUnif = c->bmem[k].uniform;
      return tmp(c, "%s%d_", isBuf ? "bbd" : "bwb", c->bmem[k].label);
    }
  }
  if (c->emitTarget) return NULL;
  int useKind = hasLaterMemUse(c, reg, isBuf);
  if (!useKind) return NULL;
  int inG = c->dual ? c->inIsland : c->guarded;
  int canHoist = inG;
  if (canHoist) {
    for (unsigned k = 0; k < nregs; k++) if (regHas(&c->guardDefS, reg + k)) { canHoist = 0; break; }
  }
  // Cross-block dominator-tree inheritance: only emit when unconditionally executed (!inG || canHoist),
  // using monotonic fresh dwb/dbd slots so sibling branches can never alias.
  if ((useKind & 2) && c->reducible && (!inG || canHoist)) {
    const char *dm = allocDmem(c, reg, ver, isBuf, canHoist, outUnif);
    if (dm) return dm;
  }
  if (!(useKind & 1) || c->nbmem >= 64u) return NULL;
  for (unsigned k = 0; k < nregs; k++) markS(c, reg + k);
  int unif = isMemRegsUniform(c, reg, nregs);
  int id = ++c->label;
  c->bmem[c->nbmem].reg = reg;
  c->bmem[c->nbmem].version = ver;
  c->bmem[c->nbmem].label = id;
  c->bmem[c->nbmem].isBuf = (uint8_t)isBuf;
  c->bmem[c->nbmem].uniform = (uint8_t)unif;
  c->nbmem++;
  if (outUnif) *outUnif = unif;
  const char *stmt = isBuf
    ? tmp(c, "const BufDesc bbd%d_ = %s(uint4(s%u, s%u, s%u, s%u), env);%s\n",
          id, unif ? "g_bufdesc_u" : "g_bufdesc", reg, reg + 1, reg + 2, reg + 3, rxDescHoist(c, tmp(c, "bbd%d_", id)))
    : tmp(c, "const WinBase bwb%d_ = %s(as_type<ulong>(uint2(s%u, s%u)), env);\n",
          id, unif ? "g_winbase_u" : "g_winbase", reg, reg + 1);
  if (canHoist) {
    if (c->dual) emitBeforeIsland(c, stmt, strlen(stmt));
    else emitBeforeGuard(c, stmt, strlen(stmt));
  } else {
    emit(c, "%.*s", (int)(strlen(stmt) - 1), stmt);
  }
  return tmp(c, "%s%d_", isBuf ? "bbd" : "bwb", id);
}
static int scalarLoad(C *c) {
  const char *n = NAME(c);
  int buffer = !strncmp(n, "s_buffer_load_dword", 19), plain = !strncmp(n, "s_load_dword", 12);
  if (!buffer && !plain) {
    if (!strcmp(n, "s_dcache_inv") || !strcmp(n, "s_gl1_inv")) { c->coherent = 1; return 1; }
    return 0;
  }
  const char *x = strrchr(n, 'x');
  unsigned count = x ? (unsigned)atoi(x + 1) : 1, base = F_(0, 6) * 2, dst = F_(6, 7), so = instField(&c->now->i, 57, 7);
  int32_t off = (int32_t)(instField(&c->now->i, 32, 21) << 11) >> 11;
  if (count > 16) refuse(c, "scalar load count %u", count);
  rxPDest(c, dst);  // MC2-RT-GPU POISON-COMPARE: the scalar load's first SGPR (its read sites' words follow in order)
  c->usesMemory = 1;
  int coh = (F_(16, 1) || F_(14, 1)) ? 1 : 0;
  if (coh) { c->shared = 1; c->fencePending |= 2; }
  const char *s = so == R_NULL ? "0u" : src(c, so);
  if (buffer) {
    if (off < 0) refuse(c, "a negative offset");
    int memU = 0;
    const char *bd = findOrCacheMem(c, base, 1, &memU);
    int unif = !coh && (bd ? memU : isMemRegsUniform(c, base, 4)) && isSrcUniform(c, so);
    if (bd) {
      rpMark(c, 0, tmp(c, "g_dot(%s.d, (%s + %uu) & ~3u, 0u)", bd, s, (unsigned)off), tmp(c, "%s.base + ulong((%s + %uu) & ~3u)", bd, s, (unsigned)off), tmp(c, "%uu", count * 4u), 'r');
      const char *sfx = coh ? "_coh_h" : (unif ? (so == R_NULL ? "_hu" : "_hu_dyn") : "_h");
      const char *rxd = tmp(c, "%s.d", bd), *rxo = tmp(c, "((%s + %uu) & ~3u)", s, (unsigned)off), *rxa = tmp(c, "(%s.base + ulong(%s))", bd, rxo);
      c->rxDescName = bd;  // (v-c)
      if (count == 1 && c->readthrough) {  // MC2-RT-GPU: the dword, read through, then the register
        emit(c, "{ uint _x0 = g_sbuf1%s(%s, (%s + %uu) & ~3u, %s);", sfx, bd, s, (unsigned)off, window);
        rxSb(c, rxd, rxo, 1u, rxa, "_x0");
        wrN(c, dst, "_x0");
        emit(c, "}");
      } else if (count == 1) {
        wrN(c, dst, tmp(c, "g_sbuf1%s(%s, (%s + %uu) & ~3u, %s)", sfx, bd, s, (unsigned)off, window));
      } else if (count == 2) {
        emit(c, "{ uint2 _r0 = g_sbuf2%s(%s, (%s + %uu) & ~3u, %s);", sfx, bd, s, (unsigned)off, window);
        rxSb(c, rxd, rxo, 2u, rxa, "_r0");
        wrN(c, dst, "_r0.x"); wrN(c, dst + 1, "_r0.y");
        emit(c, "}");
      } else if (count == 8 && !c->readthrough) {
        emit(c, "{ U4x2 _r = g_sbuf8%s(%s, (%s + %uu) & ~3u, %s);", sfx, bd, s, (unsigned)off, window);
        for (unsigned k = 0; k < 4; k++) wrN(c, dst + k, tmp(c, "_r.a.%c", "xyzw"[k]));
        for (unsigned k = 0; k < 4; k++) wrN(c, dst + 4 + k, tmp(c, "_r.b.%c", "xyzw"[k]));
        emit(c, "}");
      } else if (count == 16 && !c->readthrough) {
        emit(c, "{ U4x4 _r = g_sbuf16%s(%s, (%s + %uu) & ~3u, %s);", sfx, bd, s, (unsigned)off, window);
        for (unsigned k = 0; k < 4; k++) wrN(c, dst + k, tmp(c, "_r.a.%c", "xyzw"[k]));
        for (unsigned k = 0; k < 4; k++) wrN(c, dst + 4 + k, tmp(c, "_r.b.%c", "xyzw"[k]));
        for (unsigned k = 0; k < 4; k++) wrN(c, dst + 8 + k, tmp(c, "_r.c.%c", "xyzw"[k]));
        for (unsigned k = 0; k < 4; k++) wrN(c, dst + 12 + k, tmp(c, "_r.d.%c", "xyzw"[k]));
        emit(c, "}");
      } else {
        emit(c, "{ uint _so = (%s + %uu) & ~3u;", s, (unsigned)off);
        for (unsigned k = 0; k < count; k += 4) {
          emit(c, "uint4 _r%u = g_sbuf4%s(%s, _so + %uu, %s);", k / 4, sfx, bd, k * 4, window);
          rxSb(c, rxd, tmp(c, "(_so + %uu)", k * 4), 4u, tmp(c, "(%s.base + ulong(_so + %uu))", bd, k * 4), tmp(c, "_r%u", k / 4));
        }
        for (unsigned k = 0; k < count; k++) wrN(c, dst + k, tmp(c, "_r%u.%c", k / 4, "xyzw"[k & 3]));
        emit(c, "}");
      }
      return 1;
    }
    const char *d[4];
    for (unsigned k = 0; k < 4; k++) d[k] = rdN(c, base + k);
    rpMark(c, 0, tmp(c, "g_dot(uint4(%s, %s, %s, %s), (%s + %uu) & ~3u, 0u)", d[0], d[1], d[2], d[3], s, (unsigned)off),
           tmp(c, "as_type<ulong>(uint2(%s, %s & 0xffffu)) + ulong((%s + %uu) & ~3u)", d[0], d[1], s, (unsigned)off), tmp(c, "%uu", count * 4u), 'r');
    const char *sfx = coh ? "_coh" : (unif ? "_u" : "");
    const char *rxd = tmp(c, "uint4(%s, %s, %s, %s)", d[0], d[1], d[2], d[3]), *rxo = tmp(c, "((%s + %uu) & ~3u)", s, (unsigned)off);
    c->rxDescName = NULL;
    const char *rxa = tmp(c, "(as_type<ulong>(uint2(%s, %s & 0xffffu)) + ulong(%s))", d[0], d[1], rxo);
    if (count == 1 && c->readthrough) {  // MC2-RT-GPU
      emit(c, "{ uint _x0 = g_sbuf1%s(uint4(%s, %s, %s, %s), (%s + %uu) & ~3u, %s);", sfx, d[0], d[1], d[2], d[3], s, (unsigned)off, window);
      rxSb(c, rxd, rxo, 1u, rxa, "_x0");
      wrN(c, dst, "_x0");
      emit(c, "}");
    } else if (count == 1) {
      wrN(c, dst, tmp(c, "g_sbuf1%s(uint4(%s, %s, %s, %s), (%s + %uu) & ~3u, %s)", sfx, d[0], d[1], d[2], d[3], s, (unsigned)off, window));
    } else if (count == 2) {
      emit(c, "{ uint2 _r0 = g_sbuf2%s(uint4(%s, %s, %s, %s), (%s + %uu) & ~3u, %s);", sfx, d[0], d[1], d[2], d[3], s, (unsigned)off, window);
      rxSb(c, rxd, rxo, 2u, rxa, "_r0");
      wrN(c, dst, "_r0.x"); wrN(c, dst + 1, "_r0.y");
      emit(c, "}");
    } else if (count == 8 && !c->readthrough) {
      emit(c, "{ U4x2 _r = g_sbuf8%s(uint4(%s, %s, %s, %s), (%s + %uu) & ~3u, %s);", sfx, d[0], d[1], d[2], d[3], s, (unsigned)off, window);
      for (unsigned k = 0; k < 4; k++) wrN(c, dst + k, tmp(c, "_r.a.%c", "xyzw"[k]));
      for (unsigned k = 0; k < 4; k++) wrN(c, dst + 4 + k, tmp(c, "_r.b.%c", "xyzw"[k]));
      emit(c, "}");
    } else if (count == 16 && !c->readthrough) {
      emit(c, "{ U4x4 _r = g_sbuf16%s(uint4(%s, %s, %s, %s), (%s + %uu) & ~3u, %s);", sfx, d[0], d[1], d[2], d[3], s, (unsigned)off, window);
      for (unsigned k = 0; k < 4; k++) wrN(c, dst + k, tmp(c, "_r.a.%c", "xyzw"[k]));
      for (unsigned k = 0; k < 4; k++) wrN(c, dst + 4 + k, tmp(c, "_r.b.%c", "xyzw"[k]));
      for (unsigned k = 0; k < 4; k++) wrN(c, dst + 8 + k, tmp(c, "_r.c.%c", "xyzw"[k]));
      for (unsigned k = 0; k < 4; k++) wrN(c, dst + 12 + k, tmp(c, "_r.d.%c", "xyzw"[k]));
      emit(c, "}");
    } else {
      emit(c, "{ uint4 _sd = uint4(%s, %s, %s, %s); uint _so = (%s + %uu) & ~3u;", d[0], d[1], d[2], d[3], s, (unsigned)off);
      for (unsigned k = 0; k < count; k += 4) {
        emit(c, "uint4 _r%u = g_sbuf4%s(_sd, _so + %uu, %s);", k / 4, sfx, k * 4, window);
        rxSb(c, "_sd", tmp(c, "(_so + %uu)", k * 4), 4u, tmp(c, "(as_type<ulong>(uint2(_sd.x, _sd.y & 0xffffu)) + ulong(_so + %uu))", k * 4), tmp(c, "_r%u", k / 4));
      }
      for (unsigned k = 0; k < count; k++) wrN(c, dst + k, tmp(c, "_r%u.%c", k / 4, "xyzw"[k & 3]));
      emit(c, "}");
    }
    return 1;
  }
  int memU = 0;
  const char *wb = findOrCacheMem(c, base, 0, &memU);
  int unif = !coh && (wb ? memU : isMemRegsUniform(c, base, 2)) && isSrcUniform(c, so);
  int desc32 = !coh && unif && !c->coherent && c->opSmemDesc32 && c->opSmemDesc32[c->now - c->op];
  if (wb) {
    rpMark(c, 0, NULL, tmp(c, "(%s.base + ulong(%s) + ulong(long(%d))) & ~3ul", wb, s, off), tmp(c, "%uu", count * 4u), 'r');
    const char *sfx = coh ? "_coh_h" : (unif ? ((so == R_NULL && off >= 0 && off < 65536 && (off & 3) == 0) ? "_hu" : "_hu_dyn") : "_h");
    const char *rxa = tmp(c, "((%s.base + ulong(%s) + ulong(long(%d))) & ~3ul)", wb, s, off);
    if (count == 1 && c->readthrough) {  // MC2-RT-GPU
      emit(c, "{ uint _x0 = g_sload1%s(%s, ulong(%s) + ulong(long(%d)), %s);", sfx, wb, s, off, window);
      rxV(c, 0, rxa, "4u", 1u, "~0u", "_x0");
      wrN(c, dst, "_x0");
      emit(c, "}");
    } else if (count == 1) {
      const char *ld = tmp(c, "g_sload1%s(%s, ulong(%s) + ulong(long(%d)), %s)", sfx, wb, s, off, window);
      wrN(c, dst, c->rtNative ? tmp(c, "g_rt_root(%s, %s, env)", rxa, ld) : ld);
    } else if (count == 2) {
      emit(c, "{ uint2 _r0 = g_sload2%s(%s, ulong(%s) + ulong(long(%d)), %s);", sfx, wb, s, off, window);
      rxV(c, 0, rxa, "4u", 2u, "~0u", "_r0");
      wrN(c, dst, "_r0.x"); wrN(c, dst + 1, "_r0.y");
      emit(c, "}");
    } else if (count == 8 && !c->readthrough) {
      emit(c, "{ U4x2 _r = g_sload8%s(%s, ulong(%s) + ulong(long(%d)), %s);", sfx, wb, s, off, window);
      for (unsigned k = 0; k < 4; k++) wrN(c, dst + k, tmp(c, "_r.a.%c", "xyzw"[k]));
      for (unsigned k = 0; k < 4; k++) wrN(c, dst + 4 + k, tmp(c, "_r.b.%c", "xyzw"[k]));
      emit(c, "}");
    } else if (count == 16 && !c->readthrough) {
      emit(c, "{ ulong _soff = ulong(%s) + ulong(long(%d));", s, off);
      emit(c, "U4x2 _r0 = g_sload8%s(%s, _soff + 0ul, %s);", sfx, wb, window);
      emit(c, "U4x2 _r1 = g_sload8%s(%s, _soff + 32ul, %s);", sfx, wb, window);
      for (unsigned k = 0; k < 4; k++) wrN(c, dst + k, tmp(c, "_r0.a.%c", "xyzw"[k]));
      for (unsigned k = 0; k < 4; k++) wrN(c, dst + 4 + k, tmp(c, "_r0.b.%c", "xyzw"[k]));
      for (unsigned k = 0; k < 4; k++) wrN(c, dst + 8 + k, tmp(c, "_r1.a.%c", "xyzw"[k]));
      for (unsigned k = 0; k < 4; k++) wrN(c, dst + 12 + k, tmp(c, "_r1.b.%c", "xyzw"[k]));
      emit(c, "}");
    } else {
      emit(c, "{ ulong _soff = ulong(%s) + ulong(long(%d));", s, off);
      for (unsigned k = 0; k < count; k += 4) {
        emit(c, "uint4 _r%u = g_sload4%s(%s, _soff + %uul, %s);", k / 4, sfx, wb, k * 4, window);
        c->rxSpanG = (int)(count / 4), c->rxSpanK = (int)(k / 4);
        rxV(c, 0, tmp(c, "((%s.base + _soff + %uul) & ~3ul)", wb, k * 4), "4u", 4u, "~0u", tmp(c, "_r%u", k / 4));
        c->rxSpanG = 0;
      }
      for (unsigned k = 0; k < count; k++) wrN(c, dst + k, tmp(c, "_r%u.%c", k / 4, "xyzw"[k & 3]));
      emit(c, "}");
    }
    return 1;
  }
  const char *lo = rdN(c, base), *hi_r = rdN(c, base + 1);
  rpMark(c, 0, NULL, tmp(c, "(%s + ulong(%s) + ulong(long(%d))) & ~3ul", add64(c, lo, hi_r), s, off), tmp(c, "%uu", count * 4u), 'r');
  if (desc32) c->usesDesc32Smem = 1;
  const char *sfx = coh ? "_coh" : (desc32 ? "_d32u" : (unif ? "_u" : ""));
  const char *rxa = tmp(c, "((%s + ulong(%s) + ulong(long(%d))) & ~3ul)", add64(c, lo, hi_r), s, off);
  if (count == 1 && c->readthrough) {  // MC2-RT-GPU
    emit(c, "{ uint _x0 = g_sload1%s((%s + ulong(%s) + ulong(long(%d))) & ~3ul, %s);", sfx, add64(c, lo, hi_r), s, off, window);
    rxV(c, 0, rxa, "4u", 1u, "~0u", "_x0");
    wrN(c, dst, "_x0");
    emit(c, "}");
  } else if (count == 1) {
    const char *ld = tmp(c, "g_sload1%s((%s + ulong(%s) + ulong(long(%d))) & ~3ul, %s)", sfx, add64(c, lo, hi_r), s, off, window);
    wrN(c, dst, c->rtNative ? tmp(c, "g_rt_root(%s, %s, env)", rxa, ld) : ld);
  } else if (count == 2) {
    emit(c, "{ uint2 _r0 = g_sload2%s((%s + ulong(%s) + ulong(long(%d))) & ~3ul, %s);", sfx, add64(c, lo, hi_r), s, off, window);
    rxV(c, 0, rxa, "4u", 2u, "~0u", "_r0");
    wrN(c, dst, "_r0.x"); wrN(c, dst + 1, "_r0.y");
    emit(c, "}");
  } else if (count == 8 && !c->readthrough) {
    emit(c, "{ U4x2 _r = g_sload8%s((%s + ulong(%s) + ulong(long(%d))) & ~3ul, %s);", sfx, add64(c, lo, hi_r), s, off, window);
    for (unsigned k = 0; k < 4; k++) wrN(c, dst + k, tmp(c, "_r.a.%c", "xyzw"[k]));
    for (unsigned k = 0; k < 4; k++) wrN(c, dst + 4 + k, tmp(c, "_r.b.%c", "xyzw"[k]));
    emit(c, "}");
  } else if (count == 16 && !c->readthrough) {
    emit(c, "{ ulong _sa = (%s + ulong(%s) + ulong(long(%d))) & ~3ul;", add64(c, lo, hi_r), s, off);
    emit(c, "U4x2 _r0 = g_sload8%s(_sa + 0ul, %s);", sfx, window);
    emit(c, "U4x2 _r1 = g_sload8%s(_sa + 32ul, %s);", sfx, window);
    for (unsigned k = 0; k < 4; k++) wrN(c, dst + k, tmp(c, "_r0.a.%c", "xyzw"[k]));
    for (unsigned k = 0; k < 4; k++) wrN(c, dst + 4 + k, tmp(c, "_r0.b.%c", "xyzw"[k]));
    for (unsigned k = 0; k < 4; k++) wrN(c, dst + 8 + k, tmp(c, "_r1.a.%c", "xyzw"[k]));
    for (unsigned k = 0; k < 4; k++) wrN(c, dst + 12 + k, tmp(c, "_r1.b.%c", "xyzw"[k]));
    emit(c, "}");
  } else {
    emit(c, "{ ulong _sa = (%s + ulong(%s) + ulong(long(%d))) & ~3ul;", add64(c, lo, hi_r), s, off);
    for (unsigned k = 0; k < count; k += 4) {
      emit(c, "uint4 _r%u = g_sload4%s(_sa + %uul, %s);", k / 4, sfx, k * 4, window);
      rxV(c, 0, tmp(c, "(_sa + %uul)", k * 4), "4u", 4u, "~0u", tmp(c, "_r%u", k / 4));
    }
    for (unsigned k = 0; k < count; k++) wrN(c, dst + k, tmp(c, "_r%u.%c", k / 4, "xyzw"[k & 3]));
    emit(c, "}");
  }
  return 1;
}
typedef struct { const char *name, *fn; int sign; } Atomic;
static const Atomic atomics[] = {{"swap", "atomic_exchange_explicit", 0}, {"add", "atomic_fetch_add_explicit", 0}, {"sub", "atomic_fetch_sub_explicit", 0}, {"smin", "atomic_fetch_min_explicit", 1}, {"umin", "atomic_fetch_min_explicit", 0},
  {"smax", "atomic_fetch_max_explicit", 1}, {"umax", "atomic_fetch_max_explicit", 0}, {"and", "atomic_fetch_and_explicit", 0}, {"or", "atomic_fetch_or_explicit", 0}, {"xor", "atomic_fetch_xor_explicit", 0}, {"cmpswap", "", 2}, {"fmin", "g_afmin", 3}, {"fmax", "g_afmax", 3}};
// the expression of an atomic at a validated host address `ap` (already 4-byte aligned, non-zero) with the data registers from `v`
static const char *atomic(C *c, const char *op, const char *ap, unsigned v) {
  unsigned k = 0;
  while (k < sizeof atomics / sizeof *atomics && strcmp(atomics[k].name, op)) k++;
  if (k == sizeof atomics / sizeof *atomics) refuse(c, "not supported");
  const Atomic *a = &atomics[k];
  c->shared = 1, c->sharedStore = 1, c->r.stores_memory = 1, c->fencePending |= atomicPends(c, &c->now->i);
  if (a->sign == 2) return tmp(c, "g_cas((device atomic_uint *)(%s), %s, %s)", ap, vop(c, v), vop(c, v + 1));
  if (a->sign == 3) return tmp(c, "%s((device atomic_uint *)(%s), %s)", a->fn, ap, vop(c, v));
  if (a->sign) return tmp(c, "uint(%s((device atomic_int *)(%s), int(%s), memory_order_relaxed))", a->fn, ap, vop(c, v));
  return tmp(c, "%s((device atomic_uint *)(%s), %s, memory_order_relaxed)", a->fn, ap, vop(c, v));
}
static unsigned dwords(const char *n) { const char *x = strstr(n, "dwordx"); return x ? (unsigned)(x[6] - '0') : 1; }
static int buffer(C *c, int typed) {
  const Inst *i = &c->now->i;
  const char *n = NAME(c), *rest = strchr(n, '_') + 1;
  unsigned offen = F_(12, 1), idxen = F_(13, 1), glc = F_(14, 1), dlc = F_(15, 1), vaddr = instField(i, 32, 8), v = instField(i, 40, 8), rs = instField(i, 48, 5) * 4, so = instField(i, 56, 8), tfe = instField(i, 55, 1);
  rxPDest(c, v);  // MC2-RT-GPU POISON-COMPARE: the load's destination (its read sites' words follow in order)
  if (tfe) refuse(c, "TFE");
  if (!typed && F_(16, 1)) refuse(c, "a load to group memory");
  const char *s = src(c, so);
  const char *bd = findOrCacheMem(c, rs, 1, NULL);
  const char *index = idxen ? vop(c, vaddr) : "0u", *off = tmp(c, "%uu%s%s", F_(0, 12), offen ? " + " : "", offen ? vop(c, vaddr + idxen) : "");
  c->usesMemory = 1;
  int coh = (dlc || glc) ? 1 : 0;
  if (coh) { c->shared = 1; c->fencePending |= 2; }
  c->rxDesc = bd ? tmp(c, "%s.d", bd) : "d";  // MC2-RT-GPU counting form: the descriptor of this site
  c->rxDescName = bd;                          // (v-c): its hoisted name, if any
  unsigned st_n, st_row; int st_put;
  const char *st = statedType(c, rs, typed, rest, (int)idxen, (int)offen, so == R_NULL || so == 128u, F_(0, 12), strncmp(rest, "atomic_", 7) ? coh : (int)dlc, &st_n, &st_row, &st_put);
  if (st) {   // stated.h: one comparison, one access
    emitLane(c, "{");
    const char *sd = bd ? bd : tmp(c, "st_");
    if (!bd) {
      const char *d[4];
      for (unsigned k = 0; k < 4; k++) d[k] = rdN(c, rs + k);
      emitLane(c, "const BufDesc st_ = %s(uint4(%s, %s, %s, %s), env);", isMemRegsUniform(c, rs, 4) ? "g_bufdesc_u" : "g_bufdesc", d[0], d[1], d[2], d[3]);
    }
    if (!strcmp(st, "atomic")) {
      const char *op = atomic(c, rest + 7, "ap_", v);
      emitLane(c, "uint r_ = 0u; if (%s < %s.d.z) { ulong ap_ = %s.host + ulong(%s) * %uul + %uul; r_ = %s; }", index, sd, sd, index, st_row, F_(0, 12), op);
      if (glc) emitLane(c, "%s = r_;", vop(c, v));
    } else if (st_put) {
      c->r.stores_memory = 1;
      if (c->shared) c->fencePending |= 1;
      const char *most = !strcmp(st, "uchar") ? "255u" : "65535u";
      if (!strcmp(st, "uint")) emitLane(c, "if (%s < %s.d.z) ((device uint *)%s.host)[%s] = %s;", index, sd, sd, index, vop(c, v));
      else emitLane(c, "if (%s < %s.d.z) ((device %s *)%s.host)[%s] = %s(min(%s, %s));", index, sd, st, sd, index, st, vop(c, v), most);
    } else if (!st_row) emitLane(c, "%s = %s < %s.d.z ? uint(((const device %s *)%s.host)[%s]) : 0u;", vop(c, v), index, sd, st, sd, index);
    else {
      emitLane(c, "const uint i_ = %s;", index);
      for (unsigned k = 0; k < st_n; k++) emitLane(c, "%s = i_ < %s.d.z ? ((const device uint *)%s.host)[i_ * %uu + %uu] : 0u;", vop(c, v + k), sd, sd, st_row / 4u, F_(0, 12) / 4u + k);
    }
    emitLane(c, "}");
    return 1;
  }
  char comp[8];
  const int fused_rd = (c->rawpages != 1 && !c->readthrough);
  const int fused_wr = (!c->rawpages);
  if (fused_rd && !typed && sscanf(rest, "load_format_%7[xyzw]", comp) == 1 && rest[12 + strlen(comp)] == '\0') {
    unsigned count = (unsigned)strlen(comp);
    if (coh) c->coherent = 1;
    c->usesFormats = 1;
    if (bd) {
      if (count == 1) {
        emitLane(c, "%s = g_fetchD1_bd(%s, %s, %s, %s, LANE, %s);", vop(c, v), bd, index, off, s, window);
      } else {
        emitLane(c, "{ uint4 r = g_fetchD_bd(%s, %s, %s, %s, LANE, %u, %s);", bd, index, off, s, count, window);
        for (unsigned k = 0; k < count; k++) emitLane(c, "%s = r[%u];", vop(c, v + k), k);
        emitLane(c, "}");
      }
      return 1;
    } else if (count == 1) {
      const char *d[4];
      for (unsigned k = 0; k < 4; k++) d[k] = rdN(c, rs + k);
      emitLane(c, "%s = g_fetchD1_u4(uint4(%s, %s, %s, %s), %s, %s, %s, LANE, %s);",
               vop(c, v), d[0], d[1], d[2], d[3], index, off, s, window);
      return 1;
    }
  }
  if (fused_rd && !strncmp(rest, "load_dword", 10)) {
    unsigned dw = dwords(rest);
    if (dw >= 1u && dw <= 4u) {
      if (bd) {
        if (!coh && !idxen) {
          if (dw == 1u) {
            emitLane(c, "%s = g_bload1_bd(%s, %s, %s, LANE, %s);", vop(c, v), bd, off, s, window);
          } else {
            emitLane(c, "{ uint%u rv_ = g_bload%u_bd(%s, %s, %s, LANE, %s);", dw, dw, bd, off, s, window);
            for (unsigned k = 0; k < dw; k++) emitLane(c, "%s = rv_.%c;", vop(c, v + k), "xyzw"[k]);
            emitLane(c, "}");
          }
          return 1;
        }
        const char *sfx = coh ? "_coh_bd" : "_bd";
        if (dw == 1u) {
          emitLane(c, "%s = g_bload1%s(%s, %s, %s, %s, LANE, %s);", vop(c, v), sfx, bd, index, off, s, window);
        } else {
          emitLane(c, "{ uint%u rv_ = g_bload%u%s(%s, %s, %s, %s, LANE, %s);", dw, dw, sfx, bd, index, off, s, window);
          for (unsigned k = 0; k < dw; k++) emitLane(c, "%s = rv_.%c;", vop(c, v + k), "xyzw"[k]);
          emitLane(c, "}");
        }
        return 1;
      } else if (!coh) {
        const char *d[4];
        for (unsigned k = 0; k < 4; k++) d[k] = rdN(c, rs + k);
        if (dw == 1u) {
          emitLane(c, "%s = g_bload1_u4(uint4(%s, %s, %s, %s), %s, %s, %s, LANE, %s);",
                   vop(c, v), d[0], d[1], d[2], d[3], index, off, s, window);
        } else {
          emitLane(c, "{ uint%u rv_ = g_bload%u_u4(uint4(%s, %s, %s, %s), %s, %s, %s, LANE, %s);",
                   dw, dw, d[0], d[1], d[2], d[3], index, off, s, window);
          for (unsigned k = 0; k < dw; k++) emitLane(c, "%s = rv_.%c;", vop(c, v + k), "xyzw"[k]);
          emitLane(c, "}");
        }
        return 1;
      }
    }
  } else if (fused_wr && bd && !strncmp(rest, "store_dword", 11)) {
    unsigned dw = dwords(rest);
    if (dw >= 1u && dw <= 4u) {
      c->r.stores_memory = 1;
      if (dlc || glc) c->sharedStore = 1;
      if (c->shared || dlc || glc) c->fencePending |= 1;
      const char *sfx = coh ? "_coh_bd" : "_bd";
      if (!coh && !idxen) {
        if (dw == 1u) emitLane(c, "g_bstore1_bd(%s, %s, %s, LANE, %s, %s);", bd, off, s, vop(c, v), window);
        else if (dw == 2u) emitLane(c, "g_bstore2_bd(%s, %s, %s, LANE, uint2(%s, %s), %s);", bd, off, s, vop(c, v), vop(c, v + 1), window);
        else if (dw == 3u) emitLane(c, "g_bstore3_bd(%s, %s, %s, LANE, uint3(%s, %s, %s), %s);", bd, off, s, vop(c, v), vop(c, v + 1), vop(c, v + 2), window);
        else emitLane(c, "g_bstore4_bd(%s, %s, %s, LANE, uint4(%s, %s, %s, %s), %s);", bd, off, s, vop(c, v), vop(c, v + 1), vop(c, v + 2), vop(c, v + 3), window);
        return 1;
      }
      if (dw == 1u) emitLane(c, "g_bstore1%s(%s, %s, %s, %s, LANE, %s, %s);", sfx, bd, index, off, s, vop(c, v), window);
      else if (dw == 2u) emitLane(c, "g_bstore2%s(%s, %s, %s, %s, LANE, uint2(%s, %s), %s);", sfx, bd, index, off, s, vop(c, v), vop(c, v + 1), window);
      else if (dw == 3u) emitLane(c, "g_bstore3%s(%s, %s, %s, %s, LANE, uint3(%s, %s, %s), %s);", sfx, bd, index, off, s, vop(c, v), vop(c, v + 1), vop(c, v + 2), window);
      else emitLane(c, "g_bstore4%s(%s, %s, %s, %s, LANE, uint4(%s, %s, %s, %s), %s);", sfx, bd, index, off, s, vop(c, v), vop(c, v + 1), vop(c, v + 2), vop(c, v + 3), window);
      return 1;
    }
  } else if (fused_rd && bd && !strcmp(rest, "load_ubyte")) {
    emitLane(c, "%s = g_bloadb%s(%s, %s, %s, %s, LANE, %s);", vop(c, v), coh ? "_coh_bd" : "_bd", bd, index, off, s, window);
    return 1;
  } else if (fused_rd && bd && !strcmp(rest, "load_sbyte")) {
    emitLane(c, "%s = uint(int(g_bloadb%s(%s, %s, %s, %s, LANE, %s) << 24) >> 24);", vop(c, v), coh ? "_coh_bd" : "_bd", bd, index, off, s, window);
    return 1;
  } else if (fused_rd && bd && !strcmp(rest, "load_ushort")) {
    emitLane(c, "%s = g_bloads%s(%s, %s, %s, %s, LANE, %s);", vop(c, v), coh ? "_coh_bd" : "_bd", bd, index, off, s, window);
    return 1;
  } else if (fused_rd && bd && !strcmp(rest, "load_sshort")) {
    emitLane(c, "%s = uint(int(g_bloads%s(%s, %s, %s, %s, LANE, %s) << 16) >> 16);", vop(c, v), coh ? "_coh_bd" : "_bd", bd, index, off, s, window);
    return 1;
  }
  if (bd) {
    emitLane(c, "{ BufH b = g_buf_h(%s, %s, %s, %s, LANE);", bd, index, off, s);
  } else {
    const char *d[4];
    for (unsigned k = 0; k < 4; k++) d[k] = rdN(c, rs + k);
    emitLane(c, "{ uint4 d = uint4(%s, %s, %s, %s); Buf b = g_buf(d, %s, %s, %s, LANE, %s);", d[0], d[1], d[2], d[3], index, off, s, window);
  }
  if (c->rawpages) {  // MC2-RAWPAGES: the element at b.at (b.room == 0: no access); span covers the dwords' steps
    char rk = 0; const char *span = "16u";
    if (strstr(rest, "load_format")) rk = 'r';
    else if (strstr(rest, "store_format")) rk = 'w';
    else if (!strncmp(rest, "load_dword", 10)) { rk = 'r'; span = tmp(c, "(%uu * b.step + 4u)", dwords(rest) - 1u); }
    else if (!strncmp(rest, "store_dword", 11)) { rk = 'w'; span = tmp(c, "(%uu * b.step + 4u)", dwords(rest) - 1u); }
    else if (!strcmp(rest, "load_ubyte") || !strcmp(rest, "load_sbyte")) { rk = 'r'; span = "1u"; }
    else if (!strcmp(rest, "load_ushort") || !strcmp(rest, "load_sshort")) { rk = 'r'; span = "2u"; }
    else if (!strcmp(rest, "store_byte")) { rk = 'w'; span = "1u"; }
    else if (!strcmp(rest, "store_short")) { rk = 'w'; span = "2u"; }
    else if (!strncmp(rest, "atomic_", 7)) { rk = 'a'; span = "4u"; }
    if (rk) rpMark(c, 1, "b.room != 0u", "b.at", span, rk);
  }
  const char *dw_expr = bd ? tmp(c, "%s.d.w", bd) : "d.w";
  const char *b_arg = bd ? "g_as_buf(b)" : "b";
  int d16 = 0;
  if (sscanf(rest, "load_format_%7[xyzw]", comp) == 1 || (sscanf(rest, "load_format_d16_%7[xyzw]", comp) == 1 && (d16 = 1))) {
    if (coh) c->coherent = 1;
    unsigned k, count = (unsigned)strlen(comp);
    c->usesFormats = 1;
    const char *f = typed ? tmp(c, "%uu", F_(19, 7)) : tmp(c, "%s >> 12 & 0x7fu", dw_expr);
    const char *sel = typed ? "0xfacu" : tmp(c, "%s & 0xfffu", dw_expr);
    if (d16 && !typed && count == 4) {
      emitLane(c, "uint2 r2_ = g_fetchD16_4(%s, %s, %s, %s);", f, sel, b_arg, window);
      rxF(c, 16, f, sel, b_arg, 4u, "r2_");
      emitLane(c, "%s = r2_.x;", vop(c, v));
      emitLane(c, "%s = r2_.y;", vop(c, v + 1));
    } else if (d16 && !typed && count == 2) {
      emitLane(c, "%s = g_fetchD16_2(%s, %s, %s, %s);", vop(c, v), f, sel, b_arg, window);
      rxF(c, 2, f, sel, b_arg, 2u, vop(c, v));
    } else {
      if (rxFFuse(c, 4, b_arg)) emitLane(c, "FP_ fp_ = g_fetchDP(%s, %s, %s, %u, %s); uint4 r = fp_.v;", f, sel, b_arg, count, window);
      else emitLane(c, "uint4 r = g_fetchD(%s, %s, %s, %u, %s);", f, sel, b_arg, count, window);
      rxF(c, 4, f, sel, b_arg, count, "r");
      if (!d16) for (k = 0; k < count; k++) emitLane(c, "%s = r[%u];", vop(c, v + k), k);
      else for (k = 0; k < count; k += 2) {
        if (k + 1 < count) emitLane(c, "%s = g_d16(%s, r[%u]) | g_d16(%s, r[%u]) << 16;", vop(c, v + k / 2), f, k, f, k + 1);
        else emitLane(c, "%s = (%s & 0xffff0000u) | g_d16(%s, r[%u]);", vop(c, v + k / 2), vop(c, v + k / 2), f, k);
      }
    }
  } else if (sscanf(rest, "store_format_%7[xyzw]", comp) == 1 || (sscanf(rest, "store_format_d16_%7[xyzw]", comp) == 1 && (d16 = 1))) {
    if (coh) c->coherent = 1;
    unsigned count = (unsigned)strlen(comp);
    const char *x[4] = {"0u", "0u", "0u", "0u"}, *f = typed ? tmp(c, "%uu", F_(19, 7)) : tmp(c, "%s >> 12 & 0x7fu", dw_expr);
    const char *sel = typed ? "0xfacu" : tmp(c, "%s & 0xfffu", dw_expr);
    c->usesFormats = 1, c->r.stores_memory = 1;
    if (dlc || glc) c->sharedStore = 1;
    if (c->shared || dlc || glc) c->fencePending |= 1;
    if (rtPutDirect(c) && !typed && !d16) {   // one address, one range check, the usual formats first (rt.c)
      for (unsigned k = 0; k < count; k++) x[k] = vop(c, v + k);
      emitLane(c, bd ? "ulong p_ = b.fast ? b.host : g_host_w(b.at, %s);" : "ulong p_ = g_host_w(b.at, %s);", window);
      c->putDirect = 1;
      emitLane(c, "g_putQ(%s, %s, uint4(%s, %s, %s, %s), %s, p_, %s);", f, sel, x[0], x[1], x[2], x[3], b_arg, window);
      emitLane(c, "}");
      return 1;
    }
    if (bd) emitLane(c, "if (!b.fast && !g_in_aperture(b.at)) { (void)g_host_w_slow(b.at, %s); b.room = 0u; b.first = false; }", window);
    else emitLane(c, "if (!g_in_aperture(b.at)) { (void)g_host_w(b.at, %s); b.room = 0u; b.first = false; }", window);
    if (d16 && !typed && count == 4) {
      emitLane(c, "g_putD16_4(%s, %s, uint2(%s, %s), %s, %s);", f, sel, vop(c, v), vop(c, v + 1), b_arg, window);
    } else if (d16 && !typed && count == 2) {
      emitLane(c, "g_putD16_2(%s, %s, %s, %s, %s);", f, sel, vop(c, v), b_arg, window);
    } else {
      for (unsigned k = 0; k < count; k++) x[k] = d16 ? tmp(c, "g_un16(%s, %s >> %u)", f, vop(c, v + k / 2), k % 2 * 16) : vop(c, v + k);
      emitLane(c, "g_putD(%s, %s, uint4(%s, %s, %s, %s), %s, %s);", f, sel, x[0], x[1], x[2], x[3], b_arg, window);
    }
  } else if (!strncmp(rest, "load_dword", 10)) {
    unsigned dw = dwords(rest);
    const char *sfx = coh ? (bd ? "_coh_h" : "_coh") : (bd ? "_h" : "");
    if (c->readthrough && dw >= 2 && dw <= 4) {  // MC2-RT-GPU: the vector, then its read-through call, then the scalars
      static const char *const ty[5] = {"", "", "uint2", "uint3", "uint4"};
      emitLane(c, "%s rv_ = g_load_x%u%s(b, %s);", ty[dw], dw, sfx, window);
      rxV(c, 1, "b.at", "b.step", dw, "b.room", "rv_");
      emitLane(c, dw == 2 ? "uint r0 = rv_.x, r1 = rv_.y;" : dw == 3 ? "uint r0 = rv_.x, r1 = rv_.y, r2 = rv_.z;" : "uint r0 = rv_.x, r1 = rv_.y, r2 = rv_.z, r3 = rv_.w;");
    }
    else if (dw == 2) emitLane(c, "uint2 rv_ = g_load_x2%s(b, %s); uint r0 = rv_.x, r1 = rv_.y;", sfx, window);
    else if (dw == 3) emitLane(c, "uint3 rv_ = g_load_x3%s(b, %s); uint r0 = rv_.x, r1 = rv_.y, r2 = rv_.z;", sfx, window);
    else if (dw == 4) emitLane(c, "uint4 rv_ = g_load_x4%s(b, %s); uint r0 = rv_.x, r1 = rv_.y, r2 = rv_.z, r3 = rv_.w;", sfx, window);
    else {
      for (unsigned k = 0; k < dw; k++) emitLane(c, "uint r%u = g_load%s(b, %u, %s);", k, sfx, k, window);
      if (dw == 1) rxV(c, 1, "b.at", "b.step", 1u, "b.room", "r0");
    }
  } else if (!strncmp(rest, "store_dword", 11)) {
    c->r.stores_memory = 1;
    if (dlc || glc) c->sharedStore = 1;
    if (c->shared || dlc || glc) c->fencePending |= 1;
    unsigned dw = dwords(rest);
    const char *sfx = coh ? (bd ? "_coh_h" : "_coh") : (bd ? "_h" : "");
    if (dw == 2) emitLane(c, "g_storew_x2%s(b, uint2(%s, %s), %s);", sfx, vop(c, v), vop(c, v + 1), window);
    else if (dw == 3) emitLane(c, "g_storew_x3%s(b, uint3(%s, %s, %s), %s);", sfx, vop(c, v), vop(c, v + 1), vop(c, v + 2), window);
    else if (dw == 4) emitLane(c, "g_storew_x4%s(b, uint4(%s, %s, %s, %s), %s);", sfx, vop(c, v), vop(c, v + 1), vop(c, v + 2), vop(c, v + 3), window);
    else for (unsigned k = 0; k < dw; k++) emitLane(c, "g_storew%s(b, %u, %s, %s);", sfx, k, vop(c, v + k), window);
  }
  else if (!strcmp(rest, "load_ubyte")) { emitLane(c, "%s = g_load1%s(b, %s);", vop(c, v), coh ? (bd ? "_coh_h" : "_coh") : (bd ? "_h" : ""), window); rxS(c, "b.at", 1u, 0, "1u <= b.room", vop(c, v)); }
  else if (!strcmp(rest, "load_sbyte")) { emitLane(c, "%s = uint(int(g_load1%s(b, %s) << 24) >> 24);", vop(c, v), coh ? (bd ? "_coh_h" : "_coh") : (bd ? "_h" : ""), window); rxS(c, "b.at", 1u, 1, "1u <= b.room", vop(c, v)); }
  else if (!strcmp(rest, "load_ushort")) { emitLane(c, "%s = g_load2%s(b, %s);", vop(c, v), coh ? (bd ? "_coh_h" : "_coh") : (bd ? "_h" : ""), window); rxS(c, "(b.at & ~1ul)", 2u, 0, "2u <= b.room", vop(c, v)); }
  else if (!strcmp(rest, "load_sshort")) { emitLane(c, "%s = uint(int(g_load2%s(b, %s) << 16) >> 16);", vop(c, v), coh ? (bd ? "_coh_h" : "_coh") : (bd ? "_h" : ""), window); rxS(c, "(b.at & ~1ul)", 2u, 1, "2u <= b.room", vop(c, v)); }
  else if (!strcmp(rest, "store_byte")) { c->r.stores_memory = 1; if (dlc || glc) c->sharedStore = 1; if (c->shared || dlc || glc) c->fencePending |= 1; emitLane(c, "g_storew1%s(b, %s, %s);", coh ? (bd ? "_coh_h" : "_coh") : (bd ? "_h" : ""), vop(c, v), window); }
  else if (!strcmp(rest, "store_short")) { c->r.stores_memory = 1; if (dlc || glc) c->sharedStore = 1; if (c->shared || dlc || glc) c->fencePending |= 1; emitLane(c, "g_storew2%s(b, %s, %s);", coh ? (bd ? "_coh_h" : "_coh") : (bd ? "_h" : ""), vop(c, v), window); }
  else if (!strncmp(rest, "atomic_", 7)) {
    const char *op = atomic(c, rest + 7, "ap_", v);
    if (bd) emitLane(c, "uint r_ = 0u; if (4u <= b.room || b.first) { ulong ap_ = __builtin_expect(b.fast, 1) ? (b.host & ~3ul) : g_host_w_slow(b.at & ~3ul, %s); if (ap_) r_ = %s; }", window, op);
    else emitLane(c, "uint r_ = 0u; if (4u <= b.room || b.first) { ulong ap_ = g_host_w(b.at & ~3ul, %s); if (ap_) r_ = %s; }", window, op);
    if (glc) emitLane(c, "%s = r_;", vop(c, v));
  } else refuse(c, "not supported");
  if (!strncmp(rest, "load_dword", 10)) for (unsigned k = 0; k < dwords(rest); k++) emitLane(c, "%s = r%u;", vop(c, v + k), k);
  emitLane(c, "}");
  return 1;
}
static int readsCode(const C *c) { for (uint32_t k = 0; k < c->nop; k++) if (!strcmp(c->op[k].i.row->name, "s_getpc_b64")) return 1; return 0; }
static int global(C *c) {
  const Inst *i = &c->now->i;
  const char *n = NAME(c), *rest = n + 7;
  unsigned a = instField(i, 32, 8), v = instField(i, 40, 8), sa = instField(i, 48, 7), dst = instField(i, 56, 8), glc = F_(16, 1);
  rxPDest(c, dst);  // MC2-RT-GPU POISON-COMPARE
  int off = (int)(F_(0, 12) << 20) >> 20;
  if (F_(13, 1)) refuse(c, "a load to group memory");
  c->usesMemory = 1;
  int coh = (glc || F_(12, 1)) ? 1 : 0;
  if (coh) { c->shared = 1; c->fencePending |= 2; }
  const char *wb = (sa == R_NULL) ? NULL : findOrCacheMem(c, sa, 0, NULL);
  int is_wr = !strncmp(rest, "store_", 6) || !strncmp(rest, "atomic_", 7);
  if (is_wr) c->r.stores_memory = 1;
  const char *devp = coh ? "coherent(device) device" : "device";
  int need_a = (!strncmp(rest, "load_dword", 10) && (dwords(rest) == 1 && !readsCode(c))) ||
               (!strncmp(rest, "store_dword", 11) && dwords(rest) == 1) ||
               !strncmp(rest, "atomic_", 7) || !strcmp(rest, "store_byte") || !strcmp(rest, "store_short") ||
               ((!strcmp(rest, "load_ubyte") || !strcmp(rest, "load_sbyte") || !strcmp(rest, "load_ushort") || !strcmp(rest, "load_sshort")) && !readsCode(c));
  // native ray text, one word, a plain read: rtHitTry or g_rt_read below works its host address out itself, and only when it needs it
  const int rtWord = c->rtNative && !wb && !coh && !strncmp(rest, "load_dword", 10) && dwords(rest) == 1 && !readsCode(c) && !c->readthrough && !c->rawpages;
  if (rtWord) need_a = 0;
  if (wb) {
    if (need_a)
      emitLane(c, "{ ulong o_ = ulong(%s) + ulong(long(%d)), a = %s(%s, o_, ~%uul, %s);", vop(c, a), off,
               is_wr ? "g_host_w_wb" : "g_host_wb", wb, strstr(n, "byte") ? 0 : strstr(n, "short") ? 1 : 3, window);
    else
      emitLane(c, "{ ulong o_ = ulong(%s) + ulong(long(%d));", vop(c, a), off);
  } else {
    const char *at;
    if (sa == R_NULL) at = add64(c, vop(c, a), vop(c, a + 1));
    else { const char *lo = rdN(c, sa), *hi_r = rdN(c, sa + 1); at = tmp(c, "%s + ulong(%s)", add64(c, lo, hi_r), vop(c, a)); }
    if (need_a)
      emitLane(c, "{ ulong t = %s + ulong(long(%d)), a = %s(t & ~%uul, %s);", at, off,
               is_wr ? "g_host_w" : "g_host", strstr(n, "byte") ? 0 : strstr(n, "short") ? 1 : 3, window);
    else
      emitLane(c, "{ ulong t = %s + ulong(long(%d));", at, off);
  }
  if (c->rawpages) {  // MC2-RAWPAGES: the guest VA is t, or wb.base + o_ for a hoisted window base
    char rk = 0; const char *span = "4u";
    if (!strncmp(rest, "load_dword", 10)) { rk = 'r'; span = tmp(c, "%uu", 4u * dwords(rest)); }
    else if (!strncmp(rest, "store_dword", 11)) { rk = 'w'; span = tmp(c, "%uu", 4u * dwords(rest)); }
    else if (!strcmp(rest, "load_ubyte") || !strcmp(rest, "load_sbyte")) { rk = 'r'; span = "1u"; }
    else if (!strcmp(rest, "load_ushort") || !strcmp(rest, "load_sshort")) { rk = 'r'; span = "2u"; }
    else if (!strcmp(rest, "store_byte")) { rk = 'w'; span = "1u"; }
    else if (!strcmp(rest, "store_short")) { rk = 'w'; span = "2u"; }
    else if (!strncmp(rest, "atomic_", 7)) rk = 'a';
    if (rk) rpMark(c, 1, NULL, wb ? tmp(c, "(%s.base + o_)", wb) : "t", span, rk);
  }
  if (!strncmp(rest, "load_dword", 10)) {
    unsigned dw = dwords(rest);
    const char *gva = wb ? tmp(c, "(%s.base + o_)", wb) : "t";  // MC2-RT-GPU: the guest VA of the access
    // native: the words of a hit's nodes come from the query, not from the guest's empty structure
    // one word, a plain read: from the hit, or the look-up and the guest's memory in one function that returns the word (no address of a variable of the shader)
    if (rtWord) {
      if (c->rtWords) {
        const char *own = rtHitWords(c, a, sa, off, dw, gva);
        if (own) emitLane(c, "uint4 n_%s; %s = %s ? n_[0] : g_rt_mem(t, %s);", c->rtFew ? " = uint4(0u)" : "", vop(c, dst), own, window);
        else emitLane(c, "%s = g_rt_mem(t, %s);", vop(c, dst), window);
        emitLane(c, "}");
        return 1;
      }
      const char *hit = rtHitTry(c, a, sa, off, dw, gva);
      if (hit) emitLane(c, "uint4 n_; %s = %s ? n_[0] : g_rt_read(t, rt_seen_, sizeof(rt_seen_) / sizeof(RtSeen), RT_SEES_%d_, %s);", vop(c, dst), hit, rtBlockNow(c), window);
      else emitLane(c, "%s = g_rt_read(t, rt_seen_, sizeof(rt_seen_) / sizeof(RtSeen), RT_SEES_%d_, %s);", vop(c, dst), rtBlockNow(c), window);
      emitLane(c, "}");
      return 1;
    }
    const char *try = c->rtNative && dw <= 4u ? (c->rtWords ? rtHitWords(c, a, sa, off, dw, gva) : rtHitTry(c, a, sa, off, dw, gva)) : NULL;
    const char *seen = c->rtWords ? (try ? tmp(c, "{ uint4 n_%s; if (%s) { ", c->rtFew ? " = uint4(0u)" : "", try) : NULL) : c->rtNative && dw <= 4u ? tmp(c, "{ uint4 n_; if (%s%sg_rt_words(%s, rt_seen_, sizeof(rt_seen_) / sizeof(RtSeen), %uu, n_, RT_SEES_%d_)) { ", try ? try : "", try ? " || " : "", gva, dw, rtBlockNow(c)) : NULL;
    if (seen) {
      emitLane(c, "%s", seen);
      for (unsigned k = 0; k < dw; k++) emitLane(c, "%s = n_[%u];", vop(c, dst + k), k);
      emitLane(c, "} else {");
    }
    if (dw == 1 && !readsCode(c)) {
      emitLane(c, "%s = *(%s const uint *)a;", vop(c, dst), devp);
      rxV(c, 1, gva, "4u", 1u, "~0u", vop(c, dst));
    } else if (dw == 2) {
      if (wb) emitLane(c, "uint2 r_ = %s(%s, o_, %s);", coh ? "g_vload2_coh_h" : "g_vload2_h", wb, window);
      else emitLane(c, "uint2 r_ = %s(t & ~3ul, %s);", coh ? "g_vload2_coh" : "g_vload2", window);
      rxV(c, 1, gva, "4u", 2u, "~0u", "r_");
      emitLane(c, "%s = r_.x;", vop(c, dst));
      emitLane(c, "%s = r_.y;", vop(c, dst + 1));
    } else if (dw == 3) {
      if (wb) emitLane(c, "uint3 r_ = %s(%s, o_, %s);", coh ? "g_vload3_coh_h" : "g_vload3_h", wb, window);
      else emitLane(c, "uint3 r_ = %s(t & ~3ul, %s);", coh ? "g_vload3_coh" : "g_vload3", window);
      rxV(c, 1, gva, "4u", 3u, "~0u", "r_");
      emitLane(c, "%s = r_.x;", vop(c, dst));
      emitLane(c, "%s = r_.y;", vop(c, dst + 1));
      emitLane(c, "%s = r_.z;", vop(c, dst + 2));
    } else if (dw == 4) {
      if (wb) emitLane(c, "uint4 r_ = %s(%s, o_, %s);", coh ? "g_vload4_coh_h" : "g_vload4_h", wb, window);
      else emitLane(c, "uint4 r_ = %s(t & ~3ul, %s);", coh ? "g_vload4_coh" : "g_vload4", window);
      rxV(c, 1, gva, "4u", 4u, "~0u", "r_");
      for (unsigned k = 0; k < 4; k++) emitLane(c, "%s = r_.%c;", vop(c, dst + k), "xyzw"[k]);
    } else {
      if (wb) for (unsigned k = 0; k < dw; k++) emitLane(c, "uint r%u = %s(%s, o_ + %uul, %s);", k, coh ? "g_word_coh_wb" : "g_word_wb", wb, 4 * k, window);
      else for (unsigned k = 0; k < dw; k++) emitLane(c, "uint r%u = %s(t + %uul, %s);", k, coh ? "g_word_coh" : "g_word", 4 * k, window);
      for (unsigned k = 0; k < dw; k++) rxV(c, 1, tmp(c, "(%s + %uul)", gva, 4 * k), "4u", 1u, "~0u", tmp(c, "r%u", k));
      for (unsigned k = 0; k < dw; k++) emitLane(c, "%s = r%u;", vop(c, dst + k), k);
    }
    if (seen) emitLane(c, "} }");
  } else if (!strncmp(rest, "store_dword", 11)) {
    c->r.stores_memory = 1; if (coh) c->sharedStore = 1; if (c->shared || coh) c->fencePending |= 1;
    unsigned dw = dwords(rest);
    if (dw == 1u) emitLane(c, "if (a) *(%s uint *)a = %s;", devp, vop(c, v));
    else if (dw == 2u) {
      if (wb) emitLane(c, "%s(%s, o_, uint2(%s, %s), %s);", coh ? "g_vstorew2_coh_h" : "g_vstorew2_h", wb, vop(c, v), vop(c, v + 1), window);
      else emitLane(c, "%s(t, uint2(%s, %s), %s);", coh ? "g_vstorew2_coh" : "g_vstorew2", vop(c, v), vop(c, v + 1), window);
    } else if (dw == 3u) {
      if (wb) emitLane(c, "%s(%s, o_, uint3(%s, %s, %s), %s);", coh ? "g_vstorew3_coh_h" : "g_vstorew3_h", wb, vop(c, v), vop(c, v + 1), vop(c, v + 2), window);
      else emitLane(c, "%s(t, uint3(%s, %s, %s), %s);", coh ? "g_vstorew3_coh" : "g_vstorew3", vop(c, v), vop(c, v + 1), vop(c, v + 2), window);
    } else if (dw == 4u) {
      if (wb) emitLane(c, "%s(%s, o_, uint4(%s, %s, %s, %s), %s);", coh ? "g_vstorew4_coh_h" : "g_vstorew4_h", wb, vop(c, v), vop(c, v + 1), vop(c, v + 2), vop(c, v + 3), window);
      else emitLane(c, "%s(t, uint4(%s, %s, %s, %s), %s);", coh ? "g_vstorew4_coh" : "g_vstorew4", vop(c, v), vop(c, v + 1), vop(c, v + 2), vop(c, v + 3), window);
    } else if (wb) {
      for (unsigned k = 0; k < dw; k++) emitLane(c, "{ ulong ak_ = g_host_w_wb(%s, o_ + %uul, ~3ul, %s); if (ak_) *(%s uint *)ak_ = %s; }", wb, 4u * k, window, devp, vop(c, v + k));
    } else {
      for (unsigned k = 0; k < dw; k++) emitLane(c, "{ ulong ak_ = g_host_w((t + %uul) & ~3ul, %s); if (ak_) *(%s uint *)ak_ = %s; }", 4u * k, window, devp, vop(c, v + k));
    }
  }
  else if ((!strcmp(rest, "load_ubyte") || !strcmp(rest, "load_sbyte") || !strcmp(rest, "load_ushort") || !strcmp(rest, "load_sshort")) && readsCode(c)) { // table embedded in shader code
    int wide = strstr(rest, "short") != NULL, sgn = rest[5] == 's';
    if (c->readthrough) {  // MC2-RT-GPU: the word, read through, then the same extraction
      emitLane(c, "uint cw_ = %s;", wb ? tmp(c, "%s(%s, o_, %s)", coh ? "g_word_coh_wb" : "g_word_wb", wb, window) : tmp(c, "%s(t, %s)", coh ? "g_word_coh" : "g_word", window));
      rxV(c, 1, wb ? tmp(c, "(%s.base + o_)", wb) : "t", "4u", 1u, "~0u", "cw_");
      const char *xa = tmp(c, "(cw_ >> (8u * uint(%s & %uul)))", wb ? tmp(c, "(%s.base + o_)", wb) : "t", wide ? 2u : 3u);
      if (sgn) emitLane(c, "%s = uint(int(%s << %uu) >> %u);", vop(c, dst), xa, wide ? 16u : 24u, wide ? 16u : 24u);
      else emitLane(c, "%s = %s & %s;", vop(c, dst), xa, wide ? "0xffffu" : "0xffu");
    } else {
    const char *x = wb
      ? tmp(c, "(%s(%s, o_, %s) >> (8u * uint((%s.base + o_) & %uul)))", coh ? "g_word_coh_wb" : "g_word_wb", wb, window, wb, wide ? 2u : 3u)
      : tmp(c, "(%s(t, %s) >> (8u * uint(t & %uul)))", coh ? "g_word_coh" : "g_word", window, wide ? 2u : 3u);
    if (sgn) emitLane(c, "%s = uint(int(%s << %uu) >> %u);", vop(c, dst), x, wide ? 16u : 24u, wide ? 16u : 24u);
    else emitLane(c, "%s = %s & %s;", vop(c, dst), x, wide ? "0xffffu" : "0xffu");
    }
  }
  else if (!strcmp(rest, "load_ubyte")) { emitLane(c, "%s = *(%s const uchar *)a;", vop(c, dst), devp); rxS(c, wb ? tmp(c, "(%s.base + o_)", wb) : "t", 1u, 0, "true", vop(c, dst)); }
  else if (!strcmp(rest, "load_sbyte")) { emitLane(c, "%s = uint(int(*(%s const char *)a));", vop(c, dst), devp); rxS(c, wb ? tmp(c, "(%s.base + o_)", wb) : "t", 1u, 1, "true", vop(c, dst)); }
  else if (!strcmp(rest, "load_ushort")) { emitLane(c, "%s = *(%s const ushort *)a;", vop(c, dst), devp); rxS(c, wb ? tmp(c, "((%s.base + o_) & ~1ul)", wb) : "(t & ~1ul)", 2u, 0, "true", vop(c, dst)); }
  else if (!strcmp(rest, "load_sshort")) { emitLane(c, "%s = uint(int(*(%s const short *)a));", vop(c, dst), devp); rxS(c, wb ? tmp(c, "((%s.base + o_) & ~1ul)", wb) : "(t & ~1ul)", 2u, 1, "true", vop(c, dst)); }
  else if (!strcmp(rest, "store_byte")) { c->r.stores_memory = 1; if (coh) c->sharedStore = 1; if (c->shared || coh) c->fencePending |= 1; emitLane(c, "if (a) *(%s uchar *)a = uchar(%s);", devp, vop(c, v)); }
  else if (!strcmp(rest, "store_short")) { c->r.stores_memory = 1; if (coh) c->sharedStore = 1; if (c->shared || coh) c->fencePending |= 1; emitLane(c, "if (a) *(%s ushort *)a = ushort(%s);", devp, vop(c, v)); }
  else if (!strncmp(rest, "atomic_", 7)) {
    const char *op = atomic(c, rest + 7, "a", v);
    emitLane(c, "uint r_ = a ? %s : 0u;", op);
    if (glc) emitLane(c, "%s = r_;", vop(c, dst));
  } else refuse(c, "not supported");
  emitLane(c, "}");
  return 1;
}
static void emitScopedFence(C *c, uint8_t need) {
  if (!need) return;
  int dev = (need & 3) != 0;
  int tex = (need & 4) != 0;
  if (dev && tex) emit(c, "FENCE");
  else if (dev) emit(c, "FENCE_DEV");
  else emit(c, c->shared ? "FENCE_TEX" : "FENCE_TEX_TG");
}
int lowerMemory(C *c) {
  const char *n = NAME(c);
  int e = c->now->i.row->enc;
  if (e == E_SOPP && !strcmp(n, "s_waitcnt")) { // vmcnt 0: fence only for pending bits that reach a live sink
    unsigned w = F_(0, 16);
    if (!(w & 15) && !(w >> 14 & 3)) {
      uint8_t live = c->opLiveFence ? c->opLiveFence[c->now - c->op] : 7u;
      uint8_t need = (uint8_t)(c->fencePending & waitCovers(c) & live);
      emitScopedFence(c, need);
      c->fencePending &= ~waitCovers(c);
    }
    return 1;
  }
  if (e == E_SOPK && !strncmp(n, "s_waitcnt_", 10)) {
    if (!strcmp(n, "s_waitcnt_vscnt") && !F_(0, 16)) {
      uint8_t live = c->opLiveFence ? c->opLiveFence[c->now - c->op] : 7u;
      uint8_t need = (uint8_t)(c->fencePending & 5u & live);
      emitScopedFence(c, need);
      c->fencePending &= ~5;
    }
    return 1;
  }
  return e == E_SMEM ? scalarLoad(c) : e == E_MUBUF ? buffer(c, 0) : e == E_MTBUF ? buffer(c, 1) : e == E_FLAT_GLBL ? global(c) : 0;
}
