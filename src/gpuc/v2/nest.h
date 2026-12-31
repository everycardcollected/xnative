// nest.h: a loop-free piece of the control flow written as nested ifs. Part of emit2.c; tests/unit/test_nest.c includes it alone.
// The same blocks as the numbered ones of e2EmitDagEdge, as nested ifs (SHADER_FORM_TEXT). A block with one way in stands where that way leads to it. A block with several ways in stands behind the block that
// dominates it: whoever wants it falls through to it. Only who wants a later one than the next says so in _dg, and the blocks in between are then passed over.
typedef struct { Emit2 *e; const uint32_t *dag; int n, id; const uint8_t *in; const uint8_t *ways; int32_t end, lhdr, lexit; int skips; } E2Nest;
static void e2NestTree(E2Nest *x, uint32_t blk, int32_t next, int depth);
static void e2NestJump(E2Nest *x, uint32_t from, int32_t to, int32_t next, int depth) {
  Emit2 *e = x->e;
  e2EmitPhiCopies(e, from, (uint32_t)to);
  if (to == x->lhdr) textAdd(e->out, "continue;\n");
  else if (to == x->lexit) textAdd(e->out, "break;\n");
  else if (to == next) return;
  else if (to != x->end && x->ways[to] == 1u) e2NestTree(x, (uint32_t)to, next, depth + 1);
  else { x->skips++; textAdd(e->out, "_dg%d = %uu;\n", x->id, to == x->end ? 0xffffffffu : (uint32_t)to); }
}
static void e2NestTree(E2Nest *x, uint32_t blk, int32_t next, int depth) {
  Emit2 *e = x->e; const V2Func *fn = e->fn; const V2Block *bk = &fn->blocks[blk];
  if (depth > 200) { e2Fail(e, "nested blocks too deep"); return; }
  // The blocks with several ways in whose nearest dominator is this one, in order.
  int32_t *ms = (int32_t *)malloc((size_t)(x->n + 1) * sizeof *ms); int nm = 0;
  if (!ms) { e2Fail(e, "memory"); return; }
  for (int i = 0; i < x->n; i++) if (x->ways[x->dag[i]] > 1u && fn->blocks[x->dag[i]].idom == (int32_t)blk) ms[nm++] = (int32_t)x->dag[i];
  const int32_t first = nm ? ms[0] : next;
  const int before = x->skips;
  if (depth) e2EmitBlockInsts(e, bk);   // the head's are written already
  if (bk->ninst > 0u && !e->err) {
    const V2Inst *t = &fn->insts[bk->insts[bk->ninst - 1u]];
    if (t->kind == V2_OP_END) textAdd(e->out, "END\n");
    else if (t->kind == V2_OP_JUMP) e2NestJump(x, blk, bk->succ[0], first, depth);
    else if (t->kind == V2_OP_BRANCH) {
      char cb[64];
      e2FmtCond(e, blk, t, cb);
      textAdd(e->out, "if (%s%s) {\n", t->aux0 ? "!" : "", cb);
      e2NestJump(x, blk, bk->succ[0], first, depth);
      textAdd(e->out, "} else {\n");
      e2NestJump(x, blk, bk->succ[1], first, depth);
      textAdd(e->out, "}\n");
    }
  }
  for (int i = 0; i < nm && !e->err; i++) {
    const int guard = x->skips > before;
    if (guard) textAdd(e->out, "if (_dg%d == 0xfffffffeu || _dg%d == %uu) {\n_dg%d = 0xfffffffeu;\n", x->id, x->id, (uint32_t)ms[i], x->id);
    e2NestTree(x, (uint32_t)ms[i], i + 1 < nm ? ms[i + 1] : next, depth + 1);
    if (guard) textAdd(e->out, "}\n");
  }
  free(ms);
}
static int e2EmitNested(Emit2 *e, uint32_t blk, const uint32_t *dag, int ndag, int32_t stop, int32_t lhdr, int32_t lexit) {
  const V2Func *fn = e->fn;
  uint8_t *in = (uint8_t *)calloc(fn->nblock + 1u, 1u), *ways = (uint8_t *)calloc(fn->nblock + 1u, 1u);
  int ok = in && ways && ndag > 0;
  if (ok) {
    in[blk] = 1u;
    for (int i = 0; i < ndag; i++) in[dag[i]] = 1u;
    for (int i = -1; i < ndag; i++) {
      const V2Block *b = &fn->blocks[i < 0 ? blk : dag[i]];
      for (unsigned s = 0; s < b->nsucc; s++) if (b->succ[s] >= 0 && in[b->succ[s]] && ways[b->succ[s]] < 255u) ways[b->succ[s]]++;
    }
    for (int i = 0; i < ndag; i++) ok &= fn->blocks[dag[i]].idom >= 0 && in[fn->blocks[dag[i]].idom] && ways[dag[i]] > 0u && fn->blocks[dag[i]].rpo > fn->blocks[blk].rpo;
  }
  if (ok) {
    E2Nest x = { e, dag, ndag, ++e->temp_id, in, ways, stop, lhdr, lexit, 0 };
    textAdd(e->out, "{\nuint _dg%d = 0xfffffffeu;\n", x.id);
    e2NestTree(&x, blk, stop, 0);
    textAdd(e->out, "}\n");
  }
  free(in); free(ways);
  return ok;
}
