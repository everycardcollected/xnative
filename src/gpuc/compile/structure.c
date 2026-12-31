// Blocks to nested Metal text: Ramsey's algorithm over the dominator tree ("Beyond Relooper", 2022). Metal has no goto and no labelled break: an exit
// over more than one construct sets `go` to the number of the construct it wants and leaves them one by one. No block is written twice, no loop is bounded.
#include "gpuc.h"
typedef struct { int loop, block, id, noDo, escaped, hitParent, escapedFurther; } Frame; // a loop with its header, or the place before a block
typedef struct {
  unsigned nrow, ndmem;
  int execTrue;
  uint32_t version[R_COUNT];
  struct { unsigned reg, sampler, version; int label; uint8_t uniform, hasCls; } row[64];
  struct { unsigned reg, version; int label; uint8_t isBuf, uniform; } dmem[128];
} RowState;
typedef struct {
  C *c; Frame *f; int n, ifDepth;
  RowState **exitRow;
  int *domIn, *domOut, *domOrder, *mergeLast;
} S;
static void loadRowState(C *c, const RowState *rs) {
  if (!rs) { c->nrow = 0; c->ndmem = 0; c->execTrue = 0; return; }
  c->nrow = rs->nrow;
  c->ndmem = rs->ndmem;
  c->execTrue = rs->execTrue;
  memcpy(c->version, rs->version, sizeof c->version);
  memcpy(c->row, rs->row, sizeof c->row);
  memcpy(c->dmem, rs->dmem, sizeof c->dmem);
}
static RowState *saveRowState(const C *c) {
  RowState *rs = malloc(sizeof *rs);
  if (!rs) return NULL;
  rs->nrow = c->nrow;
  rs->ndmem = c->ndmem;
  rs->execTrue = c->execTrue;
  memcpy(rs->version, c->version, sizeof rs->version);
  memcpy(rs->row, c->row, sizeof rs->row);
  memcpy(rs->dmem, c->dmem, sizeof rs->dmem);
  return rs;
}
static int findInheritedRow(const C *c, const Block *bh, unsigned reg, unsigned sampler) {
  unsigned n = sampler ? 4u : 8u;
  for (unsigned j = 0; j < n; j++)
    if (regHas(&bh->clobberFromIdom, reg + j)) return -1;
  uint32_t mv = 0;
  for (unsigned j = 0; j < n; j++) if (c->version[reg + j] > mv) mv = c->version[reg + j];
  for (unsigned k = 0; k < c->nrow; k++) {
    if (c->row[k].reg == reg && c->row[k].sampler == sampler && c->row[k].version == mv) return (int)k;
  }
  return -1;
}
static int findInheritedMem(const C *c, const Block *bh, unsigned reg, int isBuf) {
  unsigned n = isBuf ? 4u : 2u;
  for (unsigned j = 0; j < n; j++)
    if (regHas(&bh->clobberFromIdom, reg + j)) return -1;
  uint32_t mv = 0;
  for (unsigned j = 0; j < n; j++) if (c->version[reg + j] > mv) mv = c->version[reg + j];
  for (unsigned k = 0; k < c->ndmem; k++) {
    if (c->dmem[k].reg == reg && c->dmem[k].isBuf == (uint8_t)isBuf && c->dmem[k].version == mv) return (int)k;
  }
  return -1;
}
int computeDominators(C *c) {
  c->block[0].idom = 0;
  for (int k = 1; k < c->norder; k++) c->block[c->order[k]].idom = -1;
  for (int changed = 1; changed;) {
    changed = 0;
    for (int k = 1; k < c->norder; k++) {
      Block *b = &c->block[c->order[k]];
      int d = -1;
      for (int p = 0; p < b->nprev; p++) {
        int x = b->prev[p];
        if (c->block[x].idom < 0) continue;
        if (d < 0) { d = x; continue; }
        while (x != d) { while (c->block[x].rpo > c->block[d].rpo) x = c->block[x].idom; while (c->block[d].rpo > c->block[x].rpo) d = c->block[d].idom; }
      }
      if (d != b->idom) b->idom = d, changed = 1;
    }
  }
  for (int k = 0; k < c->norder; k++) {
    int b = c->order[k], forward = 0;
    c->block[b].header = 0;
    for (int p = 0; p < c->block[b].nprev; p++) {
      int x = c->block[b].prev[p];
      if (c->block[x].rpo < c->block[b].rpo) { forward++; continue; }
      int d = x;
      while (d != b && d != 0) d = c->block[d].idom;
      if (d != b) return 0;
      c->block[b].header = 1;
    }
    c->block[b].merge = forward > 1;
  }
  return 1;
}
static const char *notCond(C *c, const char *s) {
  size_t n = strlen(s);
  if (n >= 4 && s[0] == '!' && s[1] == '(' && s[n - 1] == ')') {
    int d = 0, ok = 1;
    for (size_t i = 1; i + 1 < n; i++) {
      if (s[i] == '(') d++;
      else if (s[i] == ')') { d--; if (d == 0) { ok = 0; break; } }
    }
    if (ok && d == 1) return tmp(c, "%.*s", (int)(n - 3), s + 2);
  }
  return tmp(c, "!(%s)", s);
}
static void line(C *c, const char *s) { if (c->inIsland) closeIsland(c); else if (c->guarded) closeGuard(c); textAdd(&c->body, "%s\n", s); }
static void beginBlock(C *c, int b) {
  Block *x = &c->block[b];
  memcpy(c->kind, x->kind, sizeof c->kind), memcpy(c->full, x->full, sizeof c->full), memcpy(c->written, x->written, sizeof c->written), memcpy(c->uni, x->uni, sizeof c->uni), c->mode = x->mode;
  lowerBlock(c, b);
}
static int loopInvRegs(const C *c, const Block *bh, const Regs *loopDef, unsigned base, unsigned count, uint8_t *outUnif) {
  uint8_t u = c->hasUniform ? 1u : 0u;
  if (base + count > R_SCC) return 0;
  for (unsigned k = 0; k < count; k++) {
    unsigned r = base + k;
    if (r > R_VCC + 1 && r < R_M0) return 0;
    if (regHas(loopDef, r) || !regHas(&bh->in, r) || bh->kind[r] == KIND_M) return 0;
    if (bh->uni[r] != UNI_UNIF) u = 0u;
  }
  *outUnif = u;
  return 1;
}
static int isPreheaderStaticSampler(const C *c, const Block *bh, unsigned ss) {
  if (bh->nprev <= 0 || ss + 4 > R_SCC) return 0;
  uint32_t w[4] = {0};
  int have = 0;
  for (int p = 0; p < bh->nprev; p++) {
    const Block *pr = &c->block[bh->prev[p]];
    if (pr->rpo >= bh->rpo) continue;
    if (!pr->loweredConst) return 0;
    for (unsigned k = 0; k < 4; k++) {
      if (!pr->exitConstOk[ss + k]) return 0;
      if (!have) w[k] = pr->exitConst[ss + k];
      else if (w[k] != pr->exitConst[ss + k]) return 0;
    }
    have = 1;
  }
  if (!have) return 0;
  if (w[3] == 0x53230001u || (w[0] >> 24 == 0x5eu && w[1] == ~w[0] && !w[2])) return 0;
  if (w[0] == 0u && w[1] == 0u && w[2] == 0u && w[3] == 0u) return 0;
  return 1;
}
static void hoistFuncEntry(C *c) {
  if (c->whole || !c->reducible || !c->norder) return;
  const Block *b0 = &c->block[0];
  Regs fnDef = {{0}};
  uint8_t *inAnyLoop = calloc((size_t)c->nblock, 1);
  int *q = malloc((size_t)c->nblock * sizeof *q);
  if (!inAnyLoop || !q) { free(inAnyLoop); free(q); return; }
  for (int k = 0; k < c->norder; k++) {
    int b = c->order[k];
    const Block *bu = &c->block[b];
    for (uint32_t oi = 0; oi < bu->count; oi++)
      for (int w = 0; w < 3; w++) fnDef.w[w] |= c->op[bu->first + oi].def.w[w];
    if (bu->header) {
      uint8_t *vis = calloc((size_t)c->nblock, 1);
      if (vis) {
        int qh = 0, qt = 0;
        vis[b] = 1;
        for (int p = 0; p < bu->nprev; p++) {
          int pr = bu->prev[p];
          if (c->block[pr].rpo >= bu->rpo && !vis[pr]) { vis[pr] = 1; q[qt++] = pr; }
        }
        while (qh < qt) {
          int u = q[qh++];
          for (int p = 0; p < c->block[u].nprev; p++) {
            int pr = c->block[u].prev[p];
            if (!vis[pr]) { vis[pr] = 1; q[qt++] = pr; }
          }
        }
        for (int u = 0; u < c->nblock; u++) inAnyLoop[u] |= vis[u];
        free(vis);
      }
    }
  }
  free(q);
  uint16_t bufUse[R_SCC] = {0}, wbUse[R_SCC] = {0}, viewUse[R_SCC] = {0}, samUse[R_SCC][2] = {{0}};
  uint8_t bufLoop[R_SCC] = {0}, wbLoop[R_SCC] = {0}, viewLoop[R_SCC] = {0}, samLoop[R_SCC][2] = {{0}};
  uint8_t viewKhr[R_SCC] = {0}, viewMhr[R_SCC] = {0};
  for (int k = 0; k < c->norder; k++) {
    int u = c->order[k];
    const Block *bu = &c->block[u];
    uint8_t lp = inAnyLoop[u];
    for (uint32_t oi = 0; oi < bu->count; oi++) {
      const Inst *i = &c->op[bu->first + oi].i;
      int enc = i->row->enc;
      const char *nm = i->row->name;
      if (enc == E_MUBUF || enc == E_MTBUF || (enc == E_SMEM && !strncmp(nm, "s_buffer_load_dword", 19))) {
        unsigned rs = (enc == E_SMEM) ? instField(i, 0, 6) * 2 : instField(i, 48, 5) * 4;
        if (rs < R_SCC) { if (bufUse[rs] < 65535u) bufUse[rs]++; bufLoop[rs] |= lp; }
      } else if (enc == E_FLAT_GLBL || (enc == E_SMEM && !strncmp(nm, "s_load_dword", 12))) {
        unsigned sa = (enc == E_SMEM) ? instField(i, 0, 6) * 2 : instField(i, 48, 7);
        if (sa != R_NULL && sa < R_SCC) { if (wbUse[sa] < 65535u) wbUse[sa]++; wbLoop[sa] |= lp; }
      } else if (enc == E_MIMG && strncmp(nm, "image_bvh", 9) && !instField(i, 15, 1)) {
        unsigned rs = instField(i, 48, 5) * 4;
        if (rs < R_SCC) {
          if (viewUse[rs] < 65535u) viewUse[rs]++;
          viewLoop[rs] |= lp;
          if (!strcmp(nm, "image_load") || !strcmp(nm, "image_load_mip") || !strncmp(nm, "image_gather4", 13) ||
              (!strcmp(nm, "image_get_resinfo") && instField(i, 63, 1))) viewKhr[rs] = 1;
          if (!strcmp(nm, "image_store") || !strncmp(nm, "image_atomic_", 13)) { viewKhr[rs] = 1; viewMhr[rs] = 1; }
        }
        int needSam = !strncmp(nm, "image_sample", 12) || !strncmp(nm, "image_gather4", 13) || !strcmp(nm, "image_get_lod");
        if (needSam) {
          unsigned ss = instField(i, 53, 5) * 4;
          unsigned si = (strstr(nm, "_c") != NULL) ? 1u : 0u;
          if (ss < R_SCC) { if (samUse[ss][si] < 65535u) samUse[ss][si]++; samLoop[ss][si] |= lp; }
        }
      }
    }
  }
  free(inAnyLoop);
  for (unsigned rs = 0; rs < R_SCC && c->nhmem < 16; rs++) {
    uint8_t unif = 0;
    if ((bufUse[rs] >= 2u || bufLoop[rs]) && loopInvRegs(c, b0, &fnDef, rs, 4, &unif)) {
      int id = ++c->label;
      c->usesMemory = 1;
      for (unsigned rk = 0; rk < 4; rk++) markS(c, rs + rk);
      c->hmem[c->nhmem].reg = rs;
      c->hmem[c->nhmem].label = id;
      c->hmem[c->nhmem].isBuf = 1;
      c->hmem[c->nhmem].uniform = unif;
      c->hmem[c->nhmem].inLoop = NULL;
      c->nhmem++;
      line(c, tmp(c, "const BufDesc bd%d_ = %s(uint4(s%u, s%u, s%u, s%u), env);%s",
                  id, unif ? "g_bufdesc_u" : "g_bufdesc", rs, rs + 1, rs + 2, rs + 3, rxDescHoist(c, tmp(c, "bd%d_", id))));
    }
  }
  for (unsigned sa = 0; sa < R_SCC && c->nhmem < 16; sa++) {
    uint8_t unif = 0;
    if ((wbUse[sa] >= 2u || wbLoop[sa]) && loopInvRegs(c, b0, &fnDef, sa, 2, &unif)) {
      int id = ++c->label;
      c->usesMemory = 1;
      markS(c, sa); markS(c, sa + 1);
      c->hmem[c->nhmem].reg = sa;
      c->hmem[c->nhmem].label = id;
      c->hmem[c->nhmem].isBuf = 0;
      c->hmem[c->nhmem].uniform = unif;
      c->hmem[c->nhmem].inLoop = NULL;
      c->nhmem++;
      line(c, tmp(c, "const WinBase wb%d_ = %s(as_type<ulong>(uint2(s%u, s%u)), env);",
                  id, unif ? "g_winbase_u" : "g_winbase", sa, sa + 1));
    }
  }
  for (unsigned rs = 0; rs < R_SCC && c->nhrow < 8; rs++) {
    uint8_t unif = 0;
    if ((viewUse[rs] >= 2u || viewLoop[rs]) && loopInvRegs(c, b0, &fnDef, rs, 8, &unif)) {
      int id = ++c->label;
      c->usesViews = 1;
      if (viewKhr[rs]) c->usesViewCls = 1;
      for (unsigned rk = 0; rk < 8; rk++) markS(c, rs + rk);
      c->hrow[c->nhrow].reg = rs;
      c->hrow[c->nhrow].sampler = 0;
      c->hrow[c->nhrow].label = id;
      c->hrow[c->nhrow].uniform = unif;
      c->hrow[c->nhrow].inLoop = NULL;
      c->nhrow++;
      if (viewKhr[rs] && viewMhr[rs]) {
        line(c, tmp(c, "const uint hr%d_ = %s(uint4(s%u, s%u, s%u, s%u), uint4(s%u, s%u, s%u, s%u), env, false), khr%d_ = hr%d_ ? g_vcls(G_LK(s%u != 0u) ? s%u : %s[hr%d_].word1) : 0u; uint mhr%d_ = 0u; (void)khr%d_; (void)mhr%d_;",
                    id, unif ? "g_view_u" : "g_view", rs, rs + 1, rs + 2, rs + 3, rs + 4, rs + 5, rs + 6, rs + 7,
                    id, id, rs + 1, rs + 1, unif ? "VIEWS_U" : "VIEWS", id, id, id, id));
      } else if (viewKhr[rs]) {
        line(c, tmp(c, "const uint hr%d_ = %s(uint4(s%u, s%u, s%u, s%u), uint4(s%u, s%u, s%u, s%u), env, false), khr%d_ = hr%d_ ? g_vcls(G_LK(s%u != 0u) ? s%u : %s[hr%d_].word1) : 0u; (void)khr%d_;",
                    id, unif ? "g_view_u" : "g_view", rs, rs + 1, rs + 2, rs + 3, rs + 4, rs + 5, rs + 6, rs + 7,
                    id, id, rs + 1, rs + 1, unif ? "VIEWS_U" : "VIEWS", id, id));
      } else {
        line(c, tmp(c, "const uint hr%d_ = %s(uint4(s%u, s%u, s%u, s%u), uint4(s%u, s%u, s%u, s%u), env, false);",
                    id, unif ? "g_view_u" : "g_view", rs, rs + 1, rs + 2, rs + 3, rs + 4, rs + 5, rs + 6, rs + 7));
      }
    }
  }
  for (unsigned ss = 0; ss < R_SCC && c->nhrow < 8; ss++) {
    for (unsigned si = 0; si < 2 && c->nhrow < 8; si++) {
      uint8_t unif = 0;
      if ((samUse[ss][si] >= 2u || samLoop[ss][si]) && loopInvRegs(c, b0, &fnDef, ss, 4, &unif)) {
        int id = ++c->label;
        unsigned sam = si + 1u;
        c->usesSamplers = 1;
        for (unsigned rk = 0; rk < 4; rk++) markS(c, ss + rk);
        c->hrow[c->nhrow].reg = ss;
        c->hrow[c->nhrow].sampler = sam;
        c->hrow[c->nhrow].label = id;
        c->hrow[c->nhrow].uniform = unif;
        c->hrow[c->nhrow].inLoop = NULL;
        c->nhrow++;
        line(c, tmp(c, "const uint hr%d_ = %s(uint4(s%u, s%u, s%u, s%u), env, false, %s);",
                    id, unif ? "g_sampler_u" : "g_sampler", ss, ss + 1, ss + 2, ss + 3, sam == 2u ? "true" : "false"));
      }
    }
  }
}
static uint8_t *hoistLoopPreheader(C *c, int b) {
  if (c->whole || !c->reducible) return NULL;
  const Block *bh = &c->block[b];
  uint8_t *inLoop = calloc((size_t)c->nblock, 1);
  int *q = malloc((size_t)c->nblock * sizeof *q);
  if (!inLoop || !q) { free(inLoop); free(q); return NULL; }
  int qh = 0, qt = 0;
  inLoop[b] = 1;
  for (int p = 0; p < bh->nprev; p++) {
    int pr = bh->prev[p];
    if (c->block[pr].rpo >= bh->rpo && !inLoop[pr]) { inLoop[pr] = 1; q[qt++] = pr; }
  }
  while (qh < qt) {
    int u = q[qh++];
    for (int p = 0; p < c->block[u].nprev; p++) {
      int pr = c->block[u].prev[p];
      if (!inLoop[pr]) { inLoop[pr] = 1; q[qt++] = pr; }
    }
  }
  free(q);
  Regs loopDef = {{0}};
  for (int u = 0; u < c->nblock; u++) {
    if (!inLoop[u]) continue;
    const Block *bu = &c->block[u];
    for (uint32_t oi = 0; oi < bu->count; oi++)
      for (int w = 0; w < 3; w++) loopDef.w[w] |= c->op[bu->first + oi].def.w[w];
  }
  for (int u = 0; u < c->nblock; u++) {
    if (!inLoop[u]) continue;
    const Block *bu = &c->block[u];
    for (uint32_t oi = 0; oi < bu->count; oi++) {
      const Inst *i = &c->op[bu->first + oi].i;
      int enc = i->row->enc;
      const char *nm = i->row->name;
      if (enc == E_MIMG) {
        if (!strncmp(nm, "image_bvh", 9) || instField(i, 15, 1)) continue;
        unsigned rs = instField(i, 48, 5) * 4;
        uint8_t unif = 0;
        if (c->nhrow < 48 && loopInvRegs(c, bh, &loopDef, rs, 8, &unif)) {
          int dup = 0;
          for (unsigned k = 0; k < c->nhrow; k++)
            if (c->hrow[k].reg == rs && c->hrow[k].sampler == 0 && (!c->hrow[k].inLoop || c->hrow[k].inLoop[b])) { dup = 1; break; }
          if (!dup) {
            int needKhr = 0, needMhr = 0;
            for (int bu2 = 0; bu2 < c->nblock; bu2++) {
              if (!inLoop[bu2]) continue;
              const Block *bk2 = &c->block[bu2];
              for (uint32_t oj = 0; oj < bk2->count; oj++) {
                const Inst *ij = &c->op[bk2->first + oj].i;
                if (ij->row->enc != E_MIMG || !strncmp(ij->row->name, "image_bvh", 9) || instField(ij, 15, 1)) continue;
                if (instField(ij, 48, 5) * 4u != rs) continue;
                const char *nj = ij->row->name;
                if (!strcmp(nj, "image_load") || !strcmp(nj, "image_load_mip") || !strncmp(nj, "image_gather4", 13) ||
                    (!strcmp(nj, "image_get_resinfo") && instField(ij, 63, 1))) needKhr = 1;
                if (!strcmp(nj, "image_store") || !strncmp(nj, "image_atomic_", 13)) { needKhr = 1; needMhr = 1; }
              }
            }
            int inh = findInheritedRow(c, bh, rs, 0);
            if (inh >= 0) {
              if (needKhr && !c->row[inh].hasCls) {
                c->row[inh].hasCls = 1;
                c->usesViewCls = 1;
                c->usesKrMask |= 1ull << (unsigned)inh;
                line(c, tmp(c, "kr%d_ = r%d_ ? g_vcls(G_LK(s%u != 0u) ? s%u : %s[r%d_].word1) : 0u;", inh, inh, rs + 1, rs + 1, c->row[inh].uniform ? "VIEWS_U" : "VIEWS", inh));
              }
              goto done_mimg_view;
            }
            int id = ++c->label;
            c->usesViews = 1;
            for (unsigned rk = 0; rk < 8; rk++) markS(c, rs + rk);
            c->hrow[c->nhrow].reg = rs;
            c->hrow[c->nhrow].sampler = 0;
            c->hrow[c->nhrow].label = id;
            c->hrow[c->nhrow].uniform = unif;
            c->hrow[c->nhrow].inLoop = inLoop;
            c->nhrow++;
            if (needKhr && needMhr) {
              line(c, tmp(c, "const uint hr%d_ = %s(uint4(s%u, s%u, s%u, s%u), uint4(s%u, s%u, s%u, s%u), env, false), khr%d_ = hr%d_ ? g_vcls(G_LK(s%u != 0u) ? s%u : %s[hr%d_].word1) : 0u; uint mhr%d_ = 0u; (void)khr%d_; (void)mhr%d_;",
                          id, unif ? "g_view_u" : "g_view", rs, rs + 1, rs + 2, rs + 3, rs + 4, rs + 5, rs + 6, rs + 7,
                          id, id, rs + 1, rs + 1, unif ? "VIEWS_U" : "VIEWS", id, id, id, id));
            } else if (needKhr) {
              line(c, tmp(c, "const uint hr%d_ = %s(uint4(s%u, s%u, s%u, s%u), uint4(s%u, s%u, s%u, s%u), env, false), khr%d_ = hr%d_ ? g_vcls(G_LK(s%u != 0u) ? s%u : %s[hr%d_].word1) : 0u; (void)khr%d_;",
                          id, unif ? "g_view_u" : "g_view", rs, rs + 1, rs + 2, rs + 3, rs + 4, rs + 5, rs + 6, rs + 7,
                          id, id, rs + 1, rs + 1, unif ? "VIEWS_U" : "VIEWS", id, id));
            } else {
              line(c, tmp(c, "const uint hr%d_ = %s(uint4(s%u, s%u, s%u, s%u), uint4(s%u, s%u, s%u, s%u), env, false);",
                          id, unif ? "g_view_u" : "g_view", rs, rs + 1, rs + 2, rs + 3, rs + 4, rs + 5, rs + 6, rs + 7));
            }
          }
        }
done_mimg_view:
        int needSam = !strncmp(nm, "image_sample", 12) || !strncmp(nm, "image_gather4", 13) || !strcmp(nm, "image_get_lod");
        if (needSam && c->nhrow < 48) {
          unsigned ss = instField(i, 53, 5) * 4;
          unsigned sam = (strstr(nm, "_c") != NULL) ? 2u : 1u;
          if (!isPreheaderStaticSampler(c, bh, ss) && loopInvRegs(c, bh, &loopDef, ss, 4, &unif)) {
            int dup = 0;
            for (unsigned k = 0; k < c->nhrow; k++)
              if (c->hrow[k].reg == ss && c->hrow[k].sampler == sam && (!c->hrow[k].inLoop || c->hrow[k].inLoop[b])) { dup = 1; break; }
            if (!dup && findInheritedRow(c, bh, ss, sam) < 0) {
              int id = ++c->label;
              c->usesSamplers = 1;
              for (unsigned rk = 0; rk < 4; rk++) markS(c, ss + rk);
              c->hrow[c->nhrow].reg = ss;
              c->hrow[c->nhrow].sampler = sam;
              c->hrow[c->nhrow].label = id;
              c->hrow[c->nhrow].uniform = unif;
              c->hrow[c->nhrow].inLoop = inLoop;
              c->nhrow++;
              line(c, tmp(c, "const uint hr%d_ = %s(uint4(s%u, s%u, s%u, s%u), env, false, %s);",
                          id, unif ? "g_sampler_u" : "g_sampler", ss, ss + 1, ss + 2, ss + 3, sam == 2u ? "true" : "false"));
            }
          }
        }
      } else if (enc == E_MUBUF || enc == E_MTBUF || (enc == E_SMEM && !strncmp(nm, "s_buffer_load_dword", 19))) {
        unsigned rs = (enc == E_SMEM) ? instField(i, 0, 6) * 2 : instField(i, 48, 5) * 4;
        uint8_t unif = 0;
        if (c->nhmem < 48 && loopInvRegs(c, bh, &loopDef, rs, 4, &unif)) {
          int dup = 0;
          for (unsigned k = 0; k < c->nhmem; k++)
            if (c->hmem[k].isBuf && c->hmem[k].reg == rs && (!c->hmem[k].inLoop || c->hmem[k].inLoop[b])) { dup = 1; break; }
          if (!dup && findInheritedMem(c, bh, rs, 1) < 0) {
            int id = ++c->label;
            c->usesMemory = 1;
            for (unsigned rk = 0; rk < 4; rk++) markS(c, rs + rk);
            c->hmem[c->nhmem].reg = rs;
            c->hmem[c->nhmem].label = id;
            c->hmem[c->nhmem].isBuf = 1;
            c->hmem[c->nhmem].uniform = unif;
            c->hmem[c->nhmem].inLoop = inLoop;
            c->nhmem++;
            line(c, tmp(c, "const BufDesc bd%d_ = %s(uint4(s%u, s%u, s%u, s%u), env);%s",
                        id, unif ? "g_bufdesc_u" : "g_bufdesc", rs, rs + 1, rs + 2, rs + 3, rxDescHoist(c, tmp(c, "bd%d_", id))));
          }
        }
      } else if (enc == E_FLAT_GLBL || (enc == E_SMEM && !strncmp(nm, "s_load_dword", 12))) {
        unsigned sa = (enc == E_SMEM) ? instField(i, 0, 6) * 2 : instField(i, 48, 7);
        uint8_t unif = 0;
        if (sa != R_NULL && c->nhmem < 48 && loopInvRegs(c, bh, &loopDef, sa, 2, &unif)) {
          int dup = 0;
          for (unsigned k = 0; k < c->nhmem; k++)
            if (!c->hmem[k].isBuf && c->hmem[k].reg == sa && (!c->hmem[k].inLoop || c->hmem[k].inLoop[b])) { dup = 1; break; }
          if (!dup && findInheritedMem(c, bh, sa, 0) < 0) {
            int id = ++c->label;
            c->usesMemory = 1;
            markS(c, sa); markS(c, sa + 1);
            c->hmem[c->nhmem].reg = sa;
            c->hmem[c->nhmem].label = id;
            c->hmem[c->nhmem].isBuf = 0;
            c->hmem[c->nhmem].uniform = unif;
            c->hmem[c->nhmem].inLoop = inLoop;
            c->nhmem++;
            line(c, tmp(c, "const WinBase wb%d_ = %s(as_type<ulong>(uint2(s%u, s%u)), env);",
                        id, unif ? "g_winbase_u" : "g_winbase", sa, sa + 1));
          }
        }
      }
    }
  }
  return inLoop;
}
// A loop with several entries uses a block number in place of nested loops.
static void dispatch(C *c) {
  if (c->whole) refuse(c, "control flow in a fragment of instructions");
  c->usesGo = 1;
  c->r.loops++;
  line(c, "for (;;) { switch (go) {");
  for (int k = 0; k < c->norder; k++) {
    int b = c->order[k];
    Block *x = &c->block[b];
    line(c, tmp(c, "case %d: {", b));
    beginBlock(c, b);
    if (!x->nnext) line(c, "END");
    else {
      uint8_t kind[R_COUNT];
      if (x->nnext == 2) {
        line(c, tmp(c, "if (%s) {", branchIf(c, b)));
        memcpy(kind, c->kind, sizeof kind);
      }
      for (int edge = 0; edge < x->nnext; edge++) {
        if (edge) { line(c, "}"); memcpy(c->kind, kind, sizeof kind); }
        endBlock(c, x->next[edge]);
        line(c, tmp(c, "go = %d; break;", x->next[edge]));
      }
    }
    line(c, "}");
  }
  line(c, "} }");
}
static int inDom(const S *s, int anc, int node) {
  return anc >= 0 && node >= 0 && s->domIn[anc] >= 0 && s->domIn[node] >= 0 &&
         s->domIn[anc] <= s->domIn[node] && s->domIn[node] < s->domOut[anc];
}
static int isTreeChild(const C *c, int from, int to) {
  return to >= 0 && c->block[to].rpo > c->block[from].rpo && !c->block[to].merge && c->block[to].idom == from;
}
static int isTailNoMerges(const S *s, int u, int y, int depth);
static int isTailTo(const S *s, int u, int y, int depth) {
  const C *c = s->c;
  if (depth > 16 || c->block[u].header) return 0;
  int ml = s->mergeLast[u];
  if (ml >= 0) {
    // Every non-END edge from dom(u) \ dom(ml) must stay strictly inside dom(u) (no jump to y or outside u).
    for (int t = s->domIn[u]; t < s->domOut[u]; t++) {
      if (t >= s->domIn[ml] && t < s->domOut[ml]) { t = s->domOut[ml] - 1; continue; }
      int v = s->domOrder[t];
      const Block *bv = &c->block[v];
      for (int e = 0; e < bv->nnext; e++) {
        if (!inDom(s, u, bv->next[e])) return 0;
      }
    }
    return isTailTo(s, ml, y, depth + 1);
  }
  return isTailNoMerges(s, u, y, depth);
}
static int isTailNoMerges(const S *s, int u, int y, int depth) {
  const C *c = s->c;
  if (depth > 16) return 0;
  const Block *x = &c->block[u];
  if (!x->nnext) return 1;
  if (x->nnext == 1) {
    int w = x->next[0];
    if (w == y) return 1;
    if (isTreeChild(c, u, w)) return isTailTo(s, w, y, depth + 1);
    return 0;
  }
  int w0 = x->next[0], w1 = x->next[1];
  if (w0 == y && w1 == y) return 1;
  if (w0 == y && isTreeChild(c, u, w1)) return isTailTo(s, w1, y, depth + 1);
  if (w1 == y && isTreeChild(c, u, w0)) return isTailTo(s, w0, y, depth + 1);
  if (isTreeChild(c, u, w0) && isTreeChild(c, u, w1))
    return isTailTo(s, w0, y, depth + 1) && isTailTo(s, w1, y, depth + 1);
  return 0;
}
static int canOmitMergeDo(const S *s, int b, const int *ys, int n) {
  const C *c = s->c;
  if (c->rtLoop || s->ifDepth >= 48 || n <= 0) return 0;
  int y = ys[n - 1];
  if (n == 1) return isTailNoMerges(s, b, y, 0);
  int prev_y = ys[n - 2];
  // Region before prev_y is dom(b) \ (dom(y) U dom(prev_y)); no edge may jump to y, back to loop header b, or outside dom(b).
  for (int t = s->domIn[b]; t < s->domOut[b]; t++) {
    if (t >= s->domIn[y] && t < s->domOut[y]) { t = s->domOut[y] - 1; continue; }
    if (t >= s->domIn[prev_y] && t < s->domOut[prev_y]) { t = s->domOut[prev_y] - 1; continue; }
    int v = s->domOrder[t];
    const Block *bv = &c->block[v];
    for (int e = 0; e < bv->nnext; e++) {
      int w = bv->next[e];
      if (!inDom(s, b, w) || inDom(s, y, w) || (c->block[b].header && w == b)) return 0;
    }
  }
  return isTailTo(s, prev_y, y, 0);
}
static void tree(S *, int b, int tailPos);
static void leave(S *s, int target, int tailPos) { // the edge's end: to a construct around us
  C *c = s->c;
  int k = s->n - 1;
  while (k >= 0 && s->f[k].block != target) k--;
  if (k < 0) refuse(c, "0x%04x structure", c->block[target].at * 4);
  if (k == s->n - 1) {
    if (s->f[k].noDo) {
      if (!tailPos) refuse(c, "internal noDo non-tail leave");
      return;
    }
    line(c, s->f[k].loop ? "continue;" : "break;");
  } else {
    for (int j = k + 1; j < s->n; j++) {
      if (s->f[j].noDo) refuse(c, "internal noDo escaped leave");
      s->f[j].escaped = 1;
      if (j == k + 1) s->f[j].hitParent = 1;
      else s->f[j].escapedFurther = 1;
    }
    c->usesGo = 1;
    line(c, tmp(c, "go = %d; break;", s->f[k].id));
  }
}
static void edge(S *s, int from, int to, int tailPos) {
  C *c = s->c;
  endBlock(c, to);
  if (c->block[to].rpo <= c->block[from].rpo || c->block[to].merge) leave(s, to, tailPos);
  else tree(s, to, tailPos);
}
static void after(S *s, const Frame *popped) { // behind a construct: does someone want one further out?
  C *c = s->c;
  if (!s->n || !popped->escaped) return;
  Frame *f = &s->f[s->n - 1];
  if (popped->hitParent && popped->escapedFurther)
    line(c, tmp(c, "if (go) { if (go == %d) { go = 0; %s } break; }", f->id, f->loop ? "continue;" : "break;"));
  else if (popped->hitParent)
    line(c, tmp(c, "if (go) { go = 0; %s }", f->loop ? "continue;" : "break;"));
  else
    line(c, "if (go) break;");
}
static void within(S *s, int b, const int *ys, int n, int tailPos) {
  C *c = s->c;
  if (n) {
    int y = ys[n - 1];
    int noDo = canOmitMergeDo(s, b, ys, n);
    s->f[s->n++] = (Frame){0, y, ++c->label, noDo, 0, 0, 0};
    if (!noDo) line(c, "do {");
    within(s, b, ys, n - 1, noDo ? 1 : 0);
    Frame popped = s->f[--s->n];
    if (!noDo) {
      line(c, "} while (0);");
      after(s, &popped);
    } else if (popped.escaped) {
      refuse(c, "internal noDo escaped construct");
    }
    tree(s, y, tailPos);
    return;
  }
  Block *x = &c->block[b];
  const RtLoop *rt = (const RtLoop *)c->rtLoop;
  int rtSkip = rt && rt->phase12Blocks && rt->phase12Blocks[b];
  if (rt && b == rt->triMergeBlock) {
    if (c->inIsland) closeIsland(c); else if (c->guarded) closeGuard(c);
    rtEmitTriMerge(c, rt);
    if (rt->is32) {
      leave(s, rt->innerHeader, 0);
      line(c, "}");
    }
  }
  RowState *entryRow = rtSkip ? saveRowState(c) : NULL;
  if (rtSkip) line(c, tmp(c, "if (!rt_hw_%d_) {", rt->id));
  beginBlock(c, b);
  s->exitRow[b] = rtSkip ? entryRow : saveRowState(c);
  if (rtSkip) line(c, "}");
  if (!x->nnext && c->whole) for (int r = 0; r < R_SCC; r++) if (r < R_VCC + 2 || r == R_M0 || r >= R_EXEC) needKind(c, r, KIND_N);
  if (!x->nnext) { line(c, "END"); return; }
  const char *cond = branchIf(c, b);
  if (x->nnext == 1) {
    if (rtSkip) line(c, tmp(c, "if (!rt_hw_%d_) {", rt->id));
    endBlock(c, x->next[0]);
    if (rtSkip) line(c, "}");
    if (c->block[x->next[0]].rpo <= c->block[b].rpo || c->block[x->next[0]].merge) leave(s, x->next[0], tailPos);
    else tree(s, x->next[0], tailPos);
    return;
  }
  uint8_t kind[R_COUNT];
  char *keep = strdup(cond);
  // what both ways need is made before the branch, where a wave is surely together
  if (rtSkip) line(c, tmp(c, "if (!rt_hw_%d_) {", rt->id));
  for (int k = 0; k < 2; k++) endBlock(c, x->next[k]);
  if (rtSkip) line(c, "}");
  memcpy(kind, c->kind, sizeof kind);
  // An arm that only leaves needs no `else`: avoids hitting Metal's 256-level nesting limit (fixes tile light culler).
  int leaves[2];
  for (int k = 0; k < 2; k++) { const Block *t = &c->block[x->next[k]]; leaves[k] = t->rpo <= c->block[b].rpo || t->merge; }
  int first = !leaves[0] && leaves[1];
  if (tailPos && s->n > 0 && s->f[s->n - 1].noDo && !rt && !rtSkip &&
      leaves[first] && x->next[first] == s->f[s->n - 1].block) {
    if (leaves[!first] && x->next[!first] == s->f[s->n - 1].block) {
      free(keep);
      return;
    }
    line(c, tmp(c, "if (%s) {", first ? keep : notCond(c, keep)));
    free(keep);
    s->ifDepth++;
    edge(s, b, x->next[!first], 1);
    s->ifDepth--;
    line(c, "}");
    return;
  }
  // The end of a walk's loop that lanes leave one by one: marked, so that rtMoreAll (rt_more.c) can put its further turns into a function of their own.
  if (c->rtBranch && x->laneLoopAt && rt && !rt->is32 && !rt->onlyHit && !rt->oneByOne && c->rtWords && !tailPos && s->n && s->f[s->n - 1].loop && s->f[s->n - 1].block == rt->header && !strcmp(keep, "scc")) {
    const int stay = c->op[x->first + x->count - 1u].i.row->op == 5 ? 0 : 1;   // s_cbranch_scc1, scc0
    if (c->inIsland) closeIsland(c); else if (c->guarded) closeGuard(c);
    memcpy(kind, c->kind, sizeof kind);
    const Block *exit = &c->block[x->next[!stay]];
    if (exit->count && c->opLiveV) {   // which registers nobody reads again from there on
      const Op *f = &c->op[exit->first]; const uint64_t *lv = c->opLiveV[exit->first];
      line(c, tmp(c, "//@dead %d ", rt->id));
      for (unsigned v = 0; v < 256u; v += 8u) {   // a few to a line: one //@dead line would be too long for a line's buffer
        char some[96]; int at = 0;
        for (unsigned k = v; k < v + 8u; k++) if (!(lv[k >> 6] >> (k & 63u) & 1u) && !readsVector(f, k)) at += snprintf(some + at, sizeof some - (size_t)at, "v%u ", k);
        if (at) line(c, tmp(c, "//@dead %d %s", rt->id, some));
      }
      for (unsigned r = 0; r < R_SCC; r++) if (r != R_EXEC && r != R_EXEC + 1u && !regHas(&f->after, r) && !regHas(&f->use, r)) line(c, tmp(c, "//@dead %d s%u m%u ", rt->id, r, r));
    }
    line(c, tmp(c, "//@end %d\nif (%s) {", rt->id, stay ? "!(scc)" : "scc"));
    edge(s, b, x->next[stay], 0);
    if (c->inIsland) closeIsland(c); else if (c->guarded) closeGuard(c);
    memcpy(c->kind, kind, sizeof kind);
    line(c, tmp(c, "//@out %d\n} else {", rt->id));
    edge(s, b, x->next[!stay], 0);
    if (c->inIsland) closeIsland(c); else if (c->guarded) closeGuard(c);
    line(c, tmp(c, "//@done %d\n}", rt->id));
    free(keep);
    return;
  }
  if (rt && rt->steer && rt->steer[b]) {
    int want = (int)rt->steer[b] - 1;
    const char *bc = first ? notCond(c, keep) : keep;
    if (want == first)
      line(c, tmp(c, "if (rt_hw_%d_ || (%s)) {", rt->id, bc));
    else
      line(c, tmp(c, "if (!rt_hw_%d_ && (%s)) {", rt->id, bc));
  } else if (rtSkip && leaves[first]) {
    const char *bc = first ? notCond(c, keep) : keep;
    if (b == rt->phase2Block) {
      const int alone = x->laneHitTo == x->next[first] + 1;
      if (!alone) c->anyMask = 1;
      line(c, tmp(c, alone ? "if (rt_hw_%d_ ? !(rt_hit_%d_) : (%s)) {" : "if (rt_hw_%d_ ? !(ANY(rt_hit_%d_)) : (%s)) {", rt->id, rt->id, bc));
    } else
      line(c, tmp(c, "if (rt_hw_%d_ || (%s)) {", rt->id, bc));
  } else {
    line(c, tmp(c, "if (%s) {", first ? notCond(c, keep) : keep));
  }
  free(keep);
  if (leaves[first]) {
    s->ifDepth++;
    edge(s, b, x->next[first], 0);
    s->ifDepth--;
    memcpy(c->kind, kind, sizeof kind);
    line(c, "}");
    edge(s, b, x->next[!first], tailPos);
    return;
  }
  s->ifDepth++;
  edge(s, b, x->next[first], tailPos);
  memcpy(c->kind, kind, sizeof kind);
  line(c, "} else {");
  edge(s, b, x->next[!first], tailPos);
  s->ifDepth--;
  line(c, "}");
}
static void tree(S *s, int b, int tailPos) {
  C *c = s->c;
  loadRowState(c, b != 0 && c->block[b].idom >= 0 ? s->exitRow[c->block[b].idom] : NULL);
  if (b == 0 || c->block[b].merge || c->block[b].header || c->rtLoop || c->dual || c->whole ||
      c->readthrough || c->rawpages || c->block[b].kind[R_EXEC] != KIND_M) {
    c->execTrue = 0;
  } else if (c->block[b].nprev == 1 && c->block[b].idom >= 0 && c->block[b].prev[0] == c->block[b].idom) {
    const Block *d = &c->block[c->block[b].idom];
    if (d->nnext == 2 && d->count && d->exitKind[R_EXEC] == KIND_M) {
      const Op *last = &c->op[d->first + d->count - 1];
      if (isBranch(&last->i) && last->i.row->enc == E_SOPP &&
          (last->i.row->op == 8 || last->i.row->op == 9)) {
        int nz_tgt = (last->i.row->op == 8) ? d->next[1] : d->next[0];
        int zero_tgt = (last->i.row->op == 8) ? d->next[0] : d->next[1];
        if (b == zero_tgt) c->execTrue = 0;
        else if (b == nz_tgt && (d->laneExecBranch || (!c->tg64 && c->hasUniform && d->exitUniExec))) c->execTrue = 1;
      }
    }
  }
  int n = 0, *ys = malloc(c->norder * sizeof(int));
  for (int k = 0; k < c->norder; k++) { int y = c->order[k]; if (y && c->block[y].merge && c->block[y].idom == b) ys[n++] = y; }
  // the one furthest on is the outermost construct: from inside it every earlier one can reach it
  if (c->block[b].header) {
    s->f[s->n++] = (Frame){1, b, ++c->label, 0, 0, 0, 0};
    c->r.loops++;
    unsigned save_hrow = c->nhrow, save_hmem = c->nhmem;
    void *outerRt = c->rtLoop;
    const RtLoop *curRt = (const RtLoop *)outerRt;
    // A second trace whose blocks come after this loop but are written inside its braces is a loop of its own.
    if (c->rtNative && curRt && curRt->body && !curRt->body[b]) { curRt = NULL; c->rtLoop = NULL; }
    int isInnerRt = (curRt && curRt->is32 && b == curRt->innerHeader);
    int isSkipLoop = (curRt && !isInnerRt && curRt->phase12Blocks && curRt->phase12Blocks[b]);
    uint8_t *inLoop = (isInnerRt || isSkipLoop) ? NULL : hoistLoopPreheader(c, b);
    RtLoop rt;
    int hasRt = (!c->rtLoop && rtAnalyzeLoop(c, b, inLoop, &rt));
    int rtId = hasRt ? rt.id : 0;
    int rtPostMerge = (hasRt && rt.is32) ? rt.postMerge : -1;
    if (hasRt) {
      if (c->inIsland) closeIsland(c); else if (c->guarded) closeGuard(c);
      rtEmitPreLoop(c, &rt);
      rt.body = inLoop;
      c->rtLoop = &rt;
    }
    if (isSkipLoop) line(c, tmp(c, "if (!rt_hw_%d_) {", curRt->id));
    line(c, "for (;;) {");
    if (hasRt && c->rtBranch && c->rtWords) line(c, tmp(c, "//@turn %d %d", rt.id, rt.acceptFirstHit));
    if (hasRt) rtEmitLoopTop(c, &rt);
    if (isInnerRt) rtEmitInnerTop(c, curRt);
    within(s, b, ys, n, 0);
    line(c, "}");
    if (isSkipLoop) line(c, "}");
    c->rtLoop = outerRt;
    if (hasRt) rtFreeLoop(&rt);
    c->nhrow = save_hrow;
    c->nhmem = save_hmem;
    free(inLoop);
    Frame popped = s->f[--s->n];
    after(s, &popped);
    if (rtPostMerge >= 0) {
      line(c, tmp(c, "if (rt_hw_%d_) {", rtId));
      leave(s, rtPostMerge, 0);
      line(c, "}");
    }
    if (isInnerRt) {
      line(c, tmp(c, "if (rt_hw_%d_) {", curRt->id));
      leave(s, curRt->header, 0);
      line(c, "}");
    }
  } else within(s, b, ys, n, tailPos);
  free(s->exitRow[b]);
  s->exitRow[b] = NULL;
  free(ys);
}
static void buildDomEuler(S *s) {
  const C *c = s->c;
  int nb = c->nblock;
  int *head = malloc((size_t)nb * sizeof(int));
  int *next = malloc((size_t)nb * sizeof(int));
  int *stkNode = malloc((size_t)(nb + 1) * sizeof(int));
  int *stkChild = malloc((size_t)(nb + 1) * sizeof(int));
  if (!head || !next || !stkNode || !stkChild) {
    free(head); free(next); free(stkNode); free(stkChild);
    refuse(s->c, "oom in buildDomEuler");
  }
  for (int i = 0; i < nb; i++) { head[i] = -1; next[i] = -1; s->domIn[i] = -1; s->domOut[i] = -1; s->mergeLast[i] = -1; }
  for (int k = c->norder - 1; k >= 1; k--) {
    int u = c->order[k], d = c->block[u].idom;
    if (d >= 0 && d != u) { next[u] = head[d]; head[d] = u; }
  }
  for (int k = 1; k < c->norder; k++) {
    int y = c->order[k];
    if (c->block[y].merge && c->block[y].idom >= 0) s->mergeLast[c->block[y].idom] = y;
  }
  int timer = 0, sp = 0;
  if (c->norder > 0) {
    int root = c->order[0];
    s->domIn[root] = timer;
    s->domOrder[timer++] = root;
    stkNode[sp] = root;
    stkChild[sp] = head[root];
    sp++;
    while (sp > 0) {
      int ch = stkChild[sp - 1];
      if (ch >= 0) {
        stkChild[sp - 1] = next[ch];
        s->domIn[ch] = timer;
        s->domOrder[timer++] = ch;
        stkNode[sp] = ch;
        stkChild[sp] = head[ch];
        sp++;
      } else {
        s->domOut[stkNode[--sp]] = timer;
      }
    }
  }
  free(head); free(next); free(stkNode); free(stkChild);
}
void structure(C *c) {
  c->pass = PASS_TEXT;
  c->execTrue = 0;
  if (c->rtBranch) rtPlanWords(c);
  if (!c->reducible) { dispatch(c); return; }
  hoistFuncEntry(c);
  S s = {
    c,
    calloc(2 * c->nblock + 2, sizeof(Frame)),
    0, 0,
    calloc((size_t)c->nblock, sizeof(RowState *)),
    malloc((size_t)c->nblock * sizeof(int)),
    malloc((size_t)c->nblock * sizeof(int)),
    malloc((size_t)c->nblock * sizeof(int)),
    malloc((size_t)c->nblock * sizeof(int)),
  };
  if (!s.f || !s.exitRow || !s.domIn || !s.domOut || !s.domOrder || !s.mergeLast) {
    free(s.domIn); free(s.domOut); free(s.domOrder); free(s.mergeLast);
    free(s.exitRow); free(s.f);
    refuse(c, "oom in structure");
  }
  buildDomEuler(&s);
  tree(&s, 0, 0);
  free(s.domIn); free(s.domOut); free(s.domOrder); free(s.mergeLast);
  free(s.exitRow);
  free(s.f);
}
