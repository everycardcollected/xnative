// dxil_once.h: what a buffer descriptor out of memory says (where the buffer lies, how far one may read) is worked out once for all reads through it, not again for every read. Part of dxil_emit.c.
// Exact for every descriptor, without a fact from binding:
//   - the readable bytes behind the descriptor's place are ONE number E for all four ways of counting (mode 0: stride + 3, as the old text rounds the rest up to 4 and only whole words are asked for;
//     1 and 2: everything or nothing, `all`; 3: the stride of a swizzled buffer, else the size). Bytes left for a read at `off`: E - off, not below 0.
//   - a read that counts lies inside [place, place + E). If that stretch stays in one 1 GB buffer of the heap, and clear of the two exceptions of dxGuestBandHandleEx (the sampler window, places below
//     4 KB), the buffer is the same for all of them. Every other descriptor is `odd`: such a read takes the old way, in a branch.
//   - a read that does not count gives 0 whatever it brought; its place is kept inside the 1 GB buffer by a mask, as before.
// Several reads in a row share one branch: the first one brings the later ones of its block along (dxOnceBatch), up to anything that writes, waits or reads coherently, and as long as their
// own numbers are known. Any of them odd: all go the old way, which is right for every descriptor. A read that comes earlier by that sees the same memory: nothing in between may order it.
// Make the shared values in the nearest block that comes before all the reads. No data read moves out of its block.
// Vertex programs check the descriptor in the shader. For a plain byte buffer the index has no effect.
// Each read keeps its own offsets and address lookup. Other layouts take the old path, including its bounds.
typedef struct {
  V2Val key[6];                 // the four words, plus the index and scalar offset for compute
  uint32_t home, reads;
  uint8_t made;
  DxVal e, all, low, h, odd;    // readable bytes, ~0 where nothing is counted, place inside the 1 GB buffer, that buffer, takes the old way
  DxVal base;                   // vertex only, before either offset
} DxOnceGroup;
typedef struct {                // one read: what it asks, what it brought
  DxOnceGroup *g;
  DxVal w[4], vidx, voff, soff;
  uint32_t imm; unsigned cnt;
  DxVal parts[4], room;         // the dwords, and how many bytes are left at the first
} DxOnceAsk;
enum { DX_ONCE_ROW = 12 };      // reads that share a branch
typedef struct DxOnce_ { uint32_t n, ngot; uint32_t *of; DxOnceAsk **got; DxOnceGroup g[256]; } DxOnce;
static unsigned dxOnceKeys(const DxEmit *e) { return e->fn->c->p->stage == GPU_VERTEX ? 4u : 6u; }

// A read that dxEmitBufLoad or dxEmitBdLoad hands to dxEmitDynBufDwordLoad, coherent ones left out: its descriptor's four words, its index and its scalar offset.
static int dxOnceIsRead(const DxEmit *e, uint32_t iid, V2Val key[6]) {
  const V2Func *fn = e->fn;
  const V2Inst *in = &fn->insts[iid];
  if ((in->kind != V2_OP_BUF_LOAD && in->kind != V2_OP_BD_LOAD) || (in->flags & V2_F_DEAD)) return 0;
  const V2Val *av = fn->args + in->arg_off;
  const unsigned cnt = in->aux1 & 0xffu;
  if (!cnt || cnt > 4u || (cnt == 1u && e->has_dyn_buf_atomic)) return 0;
  if (in->kind == V2_OP_BD_LOAD) {
    if (av[0] >= fn->nval || e->v_bp_slot[av[0]] != DX_SLOT_DYN || fn->def_inst[av[0]] >= fn->ninst) return 0;
    const V2Inst *d = &fn->insts[fn->def_inst[av[0]]];
    if ((d->kind != V2_OP_LOAD_BD && d->kind != V2_OP_LOAD_CB) || d->nargs < 4u) return 0;
    memcpy(key, fn->args + d->arg_off, 4u * sizeof *key);
    key[4] = av[1]; key[5] = av[3];
    return 1;
  }
  const Inst *inst = &fn->c->op[in->aux0].i;
  const char *rest = strchr(inst->row->name, '_');
  if ((in->aux1 & 0x100u) || !rest || strncmp(rest + 1, "load_dword", 10) || inst->row->enc == E_MTBUF || e->inst_bp_slot[iid] != UINT32_MAX) return 0;
  for (uint32_t u = 0; u < e->bp->nuses; u++)
    if (e->bp->uses[u].effect_id == iid && (e->bp->uses[u].flags & BIND_F_STATIC) && e->bp->uses[u].user_word != 0xffffu) return 0;
  memcpy(key, av, 5u * sizeof *key);
  key[5] = av[6];
  return 1;
}
static uint32_t dxOnceMeet(const V2Func *fn, uint32_t a, uint32_t b) {   // the nearest block before both
  for (uint32_t n = 0; a != b && n < 4u * fn->nblock + 4u; n++) {
    uint32_t *x = fn->blocks[a].rpo > fn->blocks[b].rpo ? &a : &b;
    const int32_t up = fn->blocks[*x].idom;
    if (up < 0 || (uint32_t)up == *x) return UINT32_MAX;
    *x = (uint32_t)up;
  }
  return a == b ? a : UINT32_MAX;
}
// Whether a read may move up over this instruction: it neither writes memory nor orders reads.
static int dxOnceMayPass(const DxEmit *e, const V2Inst *in) {
  if (in->kind <= V2_OP_DPP_VALID) return 1;
  switch (in->kind) {
    case V2_OP_BUF_LOAD: case V2_OP_BD_LOAD: case V2_OP_GLOBAL_LOAD: return !e->has_dyn_buf_atomic;   // with atomics some of them are coherent
    case V2_OP_USER_PTR: case V2_OP_RODATA_ADDR: case V2_OP_SMEM_LOAD: case V2_OP_LOAD_WB: case V2_OP_WB_LOAD: case V2_OP_LOAD_CB: case V2_OP_CB_LOAD: case V2_OP_LOAD_BD:
    case V2_OP_RESOLVE_VIEW: case V2_OP_RESOLVE_SAMP: return 1;
    case V2_OP_IMG_OP: { const char *nm = e->fn->c->op[in->aux0].i.row->name; return !strncmp(nm, "image_sample", 12) || !strncmp(nm, "image_gather4", 13); }
    default: return 0;
  }
}
static DxOnce *dxOncePlan(const DxEmit *e, const uint8_t *skip) {
  const V2Func *fn = e->fn;
  if (fn->has_getpc) return NULL;   // a pointer into the program's own code reads elsewhere (dxGuestRawLoadAt)
  DxOnce *o = (DxOnce *)calloc(1, sizeof *o);
  if (!o) return NULL;
  o->of = (uint32_t *)calloc(fn->ninst + 1u, sizeof *o->of); o->got = (DxOnceAsk **)calloc(fn->ninst + 1u, sizeof *o->got);
  o->ngot = fn->ninst;
  if (!o->of || !o->got) { free(o->of); free(o->got); free(o); return NULL; }
  for (uint32_t ri = 0; ri < fn->nrpo; ri++) {
    const V2Block *bk = &fn->blocks[fn->rpo[ri]];
    for (uint32_t k = 0; k < bk->ninst; k++) {
      const uint32_t iid = bk->insts[k];
      V2Val key[6];
      if (skip[iid] || !dxOnceIsRead(e, iid, key)) continue;
      uint32_t i = 0;
      while (i < o->n && memcmp(o->g[i].key, key, dxOnceKeys(e) * sizeof *key)) i++;
      if (i == 256u) continue;
      DxOnceGroup *g = &o->g[i];
      if (i == o->n) { o->n++; memcpy(g->key, key, sizeof key); g->home = bk->id; }
      else if (g->home != UINT32_MAX) g->home = dxOnceMeet(fn, g->home, bk->id);
      g->reads++; o->of[iid] = i + 1u;
    }
  }
  return o;
}
static void dxOnceFree(DxOnce **o) {
  if (!*o) return;
  if ((*o)->got) for (uint32_t i = 0; i < (*o)->ngot; i++) free((*o)->got[i]);
  free((*o)->got); free((*o)->of); free(*o);
}

static void dxOnceMake(DxEmit *e, DxOnceGroup *g) {
  DxilMod *m = e->m;
  g->made = 1;
  dxilAddSfi0(m, DX_SFI_INT64_OPS);
#define C(v) dxilConstI32(m, (uint32_t)(v))
#define B32(op, a, b) dxilBinop(m, DX_TY_I32, DX_BIN_##op, a, b, 0u)
#define B64(op, a, b) dxilBinop(m, DX_TY_I64, DX_BIN_##op, a, b, 0u)
#define B1(op, a, b) dxilBinop(m, DX_TY_I1, DX_BIN_##op, a, b, 0u)
#define IS(op, a, b) dxilCmp(m, DX_ICMP_##op, a, b)
#define SEL(c, a, b) dxilSelect(m, DX_TY_I32, c, a, b)
#define Z64(a) dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, a)
  DxVal w[4]; for (int i = 0; i < 4; i++) w[i] = dxGetVal(e, g->key[i]);
  if (e->fn->c->p->stage == GPU_VERTEX) {
    // Zero stride, no swizzle, bounds mode 3. No address, length or branch from the recording is assumed.
    g->odd = B1(OR, IS(UGE, w[1], C(0x10000)), IS(NE, B32(AND, w[3], C(0x30000000)), C(0x30000000)));
    g->base = B64(OR, Z64(w[0]), B64(SHL, Z64(w[1]), dxilConstI64(m, 32)));
    g->e = w[2];
    return;
  }
  const DxVal vidx = dxGetVal(e, g->key[4]), soff = dxGetVal(e, g->key[5]), c0 = C(0);
  const DxVal stride = B32(AND, B32(LSHR, w[1], C(16)), C(0x3fff)), mode = B32(AND, B32(LSHR, w[3], C(28)), C(3));
  const DxVal swiz = IS(NE, B32(LSHR, w[1], C(31)), c0), add_tid = IS(NE, B32(AND, w[3], C(1u << 23)), c0);
  const DxVal lane = (!e->is_pixel && e->fn->c->p->stage != GPU_VERTEX && e->fn->wave64) ? B32(AND, dxGetFlatTid(e), C(63)) : dxGetLaneIdx(e);
  const DxVal idx = SEL(add_tid, B32(ADD, vidx, lane), vidx);
  const DxVal is0 = IS(EQ, mode, c0), is2 = IS(EQ, mode, C(2)), is3 = IS(EQ, mode, C(3)), t = dxilConstI1(m, true);
  const DxVal some = dxilSelect(m, DX_TY_I1, is2, IS(NE, w[2], c0), IS(ULT, idx, w[2]));
  const DxVal size = SEL(IS(UGE, w[2], soff), B32(SUB, w[2], soff), c0);
  const DxVal by_index = SEL(some, SEL(is0, B32(ADD, stride, C(3)), SEL(is3, stride, C(~0u))), c0);
  const DxVal raw = B1(AND, is3, B1(XOR, B1(AND, swiz, IS(NE, stride, c0)), t));
  g->e = SEL(raw, size, by_index);
  g->all = SEL(B1(AND, B1(XOR, B1(OR, is0, is3), t), some), C(~0u), c0);
  // The place, as dxDecodeBufDesc has it for a plain buffer, without the read's own offset.
  DxVal at = B64(OR, Z64(w[0]), B64(SHL, Z64(B32(AND, w[1], C(0xffff))), dxilConstI64(m, 32)));
  at = B64(ADD, B64(ADD, at, Z64(soff)), B64(MUL, Z64(idx), Z64(stride)));
  const DxVal lo = dxilCast(m, DX_TY_I32, DX_CAST_TRUNC, at), hi = B32(AND, dxilCast(m, DX_TY_I32, DX_CAST_TRUNC, B64(LSHR, at, dxilConstI64(m, 32))), C(0xff));
  g->low = B32(AND, lo, C(0x3fffffff));
  const DxVal far = IS(UGT, g->e, B32(SUB, C(0x40000000), g->low));
  // The sampler window [s, s + 64 KB) meets [lo, lo + E): one starts inside the other.
  const DxVal slo = dxGetSampLo(e);
  const DxVal meets = B1(AND, dxGetHasSamp(e), B1(OR, IS(ULT, B32(SUB, lo, slo), C(0x10000)), IS(ULT, B32(SUB, slo, lo), g->e)));
  const DxVal hi0 = IS(EQ, hi, c0), low4k = B1(AND, hi0, B1(OR, IS(ULT, lo, C(0x1000)), meets));
  g->odd = B1(AND, IS(NE, g->e, c0), B1(OR, swiz, B1(OR, far, low4k)));
  const DxVal top = SEL(hi0, B32(AND, dxGetAddrHi0(e), C(0xff)), hi);
  const DxVal band = B32(OR, B32(SHL, top, C(2)), B32(LSHR, lo, C(30)));
  DxVal ch[4] = { C(DXOP_CREATE_HANDLE_HEAP), B32(ADD, dxGetBandBase(e), band), dxilConstI1(m, false), t };
  DxVal ah[3] = { C(DXOP_ANNOTATE_HANDLE), dxilCall(m, DX_FN_CREATE_HANDLE_HEAP, ch, 4u), dxilConstResProps(m, DXRK_RAWBUF, 0u) };
  g->h = dxilCall(m, DX_FN_ANNOTATE_HANDLE, ah, 3u);
}
// The end of block b: groups whose reads all come later.
static void dxOnceAt(DxEmit *e, uint32_t b) {
  if (!e->once) return;
  for (uint32_t i = 0; i < e->once->n; i++) { DxOnceGroup *g = &e->once->g[i]; if (!g->made && g->reads > 1u && g->home == b) dxOnceMake(e, g); }
}
static void dxEmitDynBufDwordOld(DxEmit *e, const DxVal w[4], DxVal vidx, DxVal voff, DxVal soff, uint32_t imm_off, unsigned cnt, uint32_t v2_bb, DxVal parts[4], DxVal *room);
static void dxGuestRawLoad(DxEmit *e, DxVal ea64, unsigned cnt, int non_uniform, DxVal *out_parts);
// n reads, all of groups that are made: one branch for all of them.
static void dxOnceReads(DxEmit *e, DxOnceAsk **q, unsigned n, uint32_t v2_bb) {
  DxilMod *m = e->m;
  const int vertex = e->fn->c->p->stage == GPU_VERTEX;
  DxVal odd = q[0]->g->odd, off[DX_ONCE_ROW];
  for (unsigned i = 0; i < n; i++) {
    const DxOnceGroup *g = q[i]->g;
    unsigned seen = 0; while (q[seen]->g != g) seen++;
    if (i && seen == i) odd = B1(OR, odd, g->odd);
    off[i] = q[i]->imm ? B32(ADD, q[i]->voff, C(q[i]->imm)) : q[i]->voff;
    if (!vertex) q[i]->room = B32(OR, SEL(IS(UGE, g->e, off[i]), B32(SUB, g->e, off[i]), C(0)), g->all);
  }
  const uint32_t from = dxilCurBlock(m), plain = dxilAddBlock(m), old = dxilAddBlock(m), join = dxilAddBlock(m);
  dxilCondBr(m, odd, old, plain);
  DxVal a[DX_ONCE_ROW][4], b[DX_ONCE_ROW][4], room[DX_ONCE_ROW], old_room[DX_ONCE_ROW];
  dxilSetBlock(m, plain);
  for (unsigned i = 0; i < n; i++) {
    if (vertex) {
      // The immediate wraps with the vector offset in 32 bits. Add the scalar offset separately in 64 bits.
      const DxVal s = q[i]->soff, end = q[i]->g->e, left = SEL(IS(UGE, end, s), B32(SUB, end, s), C(0));
      room[i] = SEL(IS(UGE, left, off[i]), B32(SUB, left, off[i]), C(0));
      dxGuestRawLoad(e, B64(ADD, B64(ADD, q[i]->g->base, Z64(s)), Z64(off[i])), q[i]->cnt, 1, a[i]);
    } else dxGuestRawLoadAt(e, q[i]->g->h, B32(AND, B32(ADD, q[i]->g->low, off[i]), C(0x3fffffff)), DX_VAL_NONE, q[i]->cnt, a[i]);
  }
  dxilBr(m, join);
  dxilSetBlock(m, old);
  for (unsigned i = 0; i < n; i++) dxEmitDynBufDwordOld(e, q[i]->w, q[i]->vidx, q[i]->voff, q[i]->soff, q[i]->imm, q[i]->cnt, v2_bb, b[i], &old_room[i]);
  const uint32_t old_end = dxilCurBlock(m);
  dxilBr(m, join);
  dxilSetBlock(m, join);
  e->blk_exit[v2_bb] = join;
  e->band_cache_bb = from == e->band_cache_bb ? join : UINT32_MAX;   // what was looked up before the branch still holds behind it
  if (e->band_cache_bb == UINT32_MAX) e->band_cache_n = 0u;
  if (vertex) for (unsigned i = 0; i < n; i++) {
    q[i]->room = dxilPhi(m, DX_TY_I32);
    dxilPhiAdd(m, q[i]->room, room[i], plain);
    dxilPhiAdd(m, q[i]->room, old_room[i], old_end);
  }
  for (unsigned i = 0; i < n; i++) for (unsigned k = 0; k < q[i]->cnt; k++) {
    const DxVal p = q[i]->parts[k] = dxilPhi(m, DX_TY_I32);
    dxilPhiAdd(m, p, a[i][k], plain); dxilPhiAdd(m, p, b[i][k], old_end);
  }
}
// What instruction iid asks; 0: one of its numbers is not worked out yet at this place.
static int dxOnceVal(DxEmit *e, V2Val v, DxVal *out) {
  const V2Func *fn = e->fn;
  if (v < fn->nval && e->vmap[v] == DX_VAL_NONE) {
    if (fn->def_inst[v] >= fn->ninst || fn->insts[fn->def_inst[v]].kind != V2_OP_CONST || fn->insts[fn->def_inst[v]].type == V2_T_BOOL || fn->insts[fn->def_inst[v]].type == V2_T_U64) return 0;
    *out = dxilConstI32(e->m, (uint32_t)fn->insts[fn->def_inst[v]].imm64);   // a constant that is written further down
    return 1;
  }
  *out = dxGetVal(e, v);
  return 1;
}
static int dxOnceAsk(DxEmit *e, uint32_t iid, DxOnceAsk *q) {
  const V2Func *fn = e->fn;
  const V2Inst *in = &fn->insts[iid];
  const V2Val *av = fn->args + in->arg_off;
  q->g = &e->once->g[e->once->of[iid] - 1u];
  for (unsigned i = 0; i < 4u; i++) if (!dxOnceVal(e, q->g->key[i], &q->w[i])) return 0;
  q->cnt = in->aux1 & 0xffu; q->imm = instField(&fn->c->op[in->aux0].i, 0, 12);
  const unsigned at = in->kind == V2_OP_BD_LOAD ? 1u : 4u;
  return dxOnceVal(e, av[at], &q->vidx) && dxOnceVal(e, av[at + 1u], &q->voff) && dxOnceVal(e, av[at + 2u], &q->soff);
}
// The group's own numbers, if this is the place for them.
static int dxOnceReady(DxEmit *e, DxOnceGroup *g, uint32_t b) {
  if ((g->reads < 2u && e->fn->c->p->stage != GPU_VERTEX) || g->home == UINT32_MAX) return 0;
  if (g->made) return 1;
  DxVal x;
  for (unsigned i = 0; i < dxOnceKeys(e); i++) if (!dxOnceVal(e, g->key[i], &x)) return 0;
  if (g->home != b) return 0;
  dxOnceMake(e, g);
  return 1;
}
// Read iid and the later ones of its block that can come along. Returns 0 where this read is not one of dxOnce's.
static const DxOnceAsk *dxOnceBatch(DxEmit *e, uint32_t iid, uint32_t b) {
  DxOnce *o = e->once;
  if (!o || !o->of[iid]) return NULL;
  if (o->got[iid]) return o->got[iid];
  DxOnceGroup *g = &o->g[o->of[iid] - 1u];
  if ((g->reads < 2u && e->fn->c->p->stage != GPU_VERTEX) || g->home == UINT32_MAX) return NULL;
  DxOnceAsk *q[DX_ONCE_ROW]; unsigned n = 0;
  const V2Block *bk = &e->fn->blocks[b];
  uint32_t k = 0; while (k < bk->ninst && bk->insts[k] != iid) k++;
  for (; k < bk->ninst && n < DX_ONCE_ROW; k++) {
    const uint32_t i = bk->insts[k];
    if (n && !dxOnceMayPass(e, &e->fn->insts[i])) break;
    if (!o->of[i] || o->got[i]) continue;
    DxOnceAsk *x = (DxOnceAsk *)calloc(1, sizeof *x);
    if (!x) { dxFail(e, "memory"); return NULL; }
    if (dxOnceReady(e, &o->g[o->of[i] - 1u], b) && dxOnceAsk(e, i, x)) { o->got[i] = x; q[n++] = x; continue; }
    free(x);
    if (!n) { dxFail(e, "descriptor not ready"); return NULL; }
  }
  dxOnceReads(e, q, n, b);
  return o->got[iid];
}
#undef C
#undef B32
#undef B64
#undef B1
#undef IS
#undef SEL
#undef Z64
