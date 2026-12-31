// XNATIVE_QUICK_BIND (default 0), and QUICK_BIND in a control script: a stage's tables are made straight from the game's
// descriptors, with no memo and nothing written down for a repeat. Exec thread only; included by exec_metal.m.
//   1 on; 2 every one is also made the old way and compared, the old one is bound; 3 as 2, and one in 1024 is made wrong on purpose.
//
// Why: the memo (exec_bind_memo.h) finds three binds in four again, for 0.28 us each. The rest costs 1.8 us, mostly for what a repeat
// would need (dependencies, a log, the entry). Here every bind reads its descriptors, so nothing kept can be out of date, except
// for what a texture's row stands for: that is kept by row (QbRow) and holds for as long as the row's version, the words' generation and the objects do.
// The game writes its descriptors to new places all the time, but the rows stay.
//
// Only the plain cases. Whatever would need a view made, be reported or be refused is left to the old way, before anything is noted.
// The rules are msc_bind_stage_core's; a change there belongs here as well (mode 2 finds a difference).

uint32_t g_xn_quick_bind = 1u;   // XNATIVE_QUICK_BIND=0 or QUICK_BIND 0 in a control script turns it off
extern _Atomic uint64_t g_exec_deaths;   // exec.c: counts objects that stopped living, after each

typedef struct QbRow {
  _Alignas(64) uint64_t read;
  uint64_t write;
  uint32_t ver, gen, word1, word3;
  ExecHandle vh, wh;
  uint8_t known, vty, wty, vcls;         // the types of the two objects; 0xff: no such object
  uint64_t deaths;                       // g_exec_deaths when both were last seen alive
} QbRow;
_Static_assert(sizeof(QbRow) == 64, "one line a row");

enum {   // why a stage or a bind is left to the old way
  QB_OK, QB_S_PLAN, QB_S_1D, QB_S_ATOMIC, QB_S_KIND, QB_S_SLOT, QB_S_SPACE, QB_S_LAST,
  QB_B_USER = QB_S_LAST, QB_B_READ, QB_B_CB, QB_B_ROW, QB_B_NOROW, QB_B_SAMPLER, QB_B_NULL, QB_B_CLASS, QB_B_TYPE, QB_B_BUFFER, QB_B_SMALL, QB_B_ENV, QB_B_ROOM, QB_B_1D, QB_B_ATOMIC, QB_N
};
static const char *const kQbWhy[QB_N] = { "ok", "plan", "1d", "atomic", "kind", "slot", "space", "user", "read", "cb", "row", "norow", "sampler", "null", "class", "type", "buffer", "small", "env", "room", "copy_1d", "atomic_kind" };
static struct { _Atomic uint64_t made[3], why[QB_N], ns, n, fills, rechecks, cmp, bad, moved, planted, found; } g_qb;

typedef struct { uint64_t bound; uint32_t at; uint8_t tex, uav, ty; } QbAcc;   // tex: `at` is the row; else the descriptor in QbWork.w
typedef struct {
  MscMemoOut m;
  uint32_t w[MSC_MEMO_MAX_REFS][8];      // the descriptors, in the order of the plan
  QbAcc acc[DXIL_MAX_RES_HEAP];          // what a compute bind's access list gets, in the order of the entries
  uint32_t nacc;
  uint32_t nrow, nuav, nslw;
  uint32_t row[MSC_MEMO_MAX_REFS + DXIL_MAX_RES_HEAP], uav[DXIL_MAX_RES_HEAP], slw[DXIL_MAX_RES_HEAP];
  int guard, shape;
} QbWork;

static void qb_print(void) {
  uint64_t n = 0u;
  for (int i = 0; i < 3; i++) n += mscMemoStatGet(&g_qb.made[i]);
  uint64_t left = 0u;
  for (int i = 1; i < QB_N; i++) left += mscMemoStatGet(&g_qb.why[i]);
  if (!n && !left) return;
  char l[900];
  int k = snprintf(l, sizeof l, "[QUICK_BIND] mode=%u made=%llu(mesh/vertex=%llu pixel=%llu compute=%llu) ns=%llu left=%.2f%%(", __atomic_load_n(&g_xn_quick_bind, __ATOMIC_RELAXED),
                   (unsigned long long)n, (unsigned long long)mscMemoStatGet(&g_qb.made[0]), (unsigned long long)mscMemoStatGet(&g_qb.made[1]), (unsigned long long)mscMemoStatGet(&g_qb.made[2]),
                   (unsigned long long)(mscMemoStatGet(&g_qb.n) ? mscMemoStatGet(&g_qb.ns) / mscMemoStatGet(&g_qb.n) : 0u), 100.0 * (double)left / (double)(n + left));
  for (int i = 1; i < QB_N && k < (int)sizeof l - 200; i++)
    if (mscMemoStatGet(&g_qb.why[i])) k += snprintf(l + k, sizeof l - (size_t)k, "%s=%llu ", kQbWhy[i], (unsigned long long)mscMemoStatGet(&g_qb.why[i]));
  char bad[32] = "not-measured";
  if (mscMemoStatGet(&g_qb.cmp)) snprintf(bad, sizeof bad, "%llu", (unsigned long long)mscMemoStatGet(&g_qb.bad));
  snprintf(l + k, sizeof l - (size_t)k, ") rows(filled=%llu asked_again=%llu) compared=%llu different=%s moved_between=%llu planted=%llu found=%llu",
           (unsigned long long)mscMemoStatGet(&g_qb.fills), (unsigned long long)mscMemoStatGet(&g_qb.rechecks), (unsigned long long)mscMemoStatGet(&g_qb.cmp), bad,
           (unsigned long long)mscMemoStatGet(&g_qb.moved), (unsigned long long)mscMemoStatGet(&g_qb.planted), (unsigned long long)mscMemoStatGet(&g_qb.found));
  fprintf(stderr, "%s\n", l);
}

// Is every resource of the stage of a kind made here? Asked once a plan (MscBindPlan.quick = 1 + QB_*).
static uint32_t qb_plan_why(const ExecObject *o, int stage, const MscBindPlan *p, const DxilAbi *abi, const ExecBindSlot *slots, uint32_t nslots) {
  if (p->bypass || (nslots && !slots) || abi->n_res_heap > DXIL_MAX_RES_HEAP) return QB_S_PLAN;
  if (p->static_byp != 0xffu) return QB_S_1D;
  uint32_t vsb = 0u, grid = 0u;
  for (uint32_t k = 0; k < nslots; k++) {
    if (slots[k].space != BIND_SPACE_RESOURCE && slots[k].space != BIND_SPACE_SAMPLER) return QB_S_SPACE;
    if (slots[k].opcode_class < BIND_OP_CB || slots[k].opcode_class > BIND_OP_BUFFER) return QB_S_SPACE;
  }
  for (uint32_t i = 0; i < abi->n_res_heap; i++) {
    const DxilResEntry *re = &abi->res_heap[i];
    uint32_t want = 0u;
    switch (re->kind) {
      case DX_BIND_CB: case DX_BIND_CB_RAW: want = BIND_OP_CB; break;
      case DX_BIND_UAV: if (!xnMscUavBindable(re->atomic_u32, 0, 0)) return QB_S_ATOMIC;   // fallthrough
      case DX_BIND_SRV: {
        const uint32_t ty = msc_dim_to_mtl_type(re->dim);
        if (ty >= 8u || (re->kind == DX_BIND_UAV && (ty == MTLTextureType1D || ty == MTLTextureType1DArray))) return QB_S_1D;
        want = BIND_OP_VIEW;
        break;
      }
      case DX_BIND_RAW_SRV: case DX_BIND_RAW_UAV: case DX_BIND_TYPED_SRV: case DX_BIND_TYPED_UAV: want = BIND_OP_BUFFER; break;
      case DX_BIND_VS_BASES: if (stage != 0 || o->mesh || ++vsb > MSC_MEMO_MAX_VSB) return QB_S_KIND; continue;
      case DX_BIND_MESH_GRID: if (stage == 1 || ++grid > 1u) return QB_S_KIND; continue;   // stage 2: the work list (xn_group_list.h)
      case DX_BIND_USER_CB: continue;
      default: return QB_S_KIND;
    }
    if (re->bp_slot != 0xfffeu && (re->bp_slot >= nslots || slots[re->bp_slot].opcode_class != want)) return QB_S_SLOT;
  }
  for (uint32_t i = 0; i < abi->n_samp_heap; i++) {
    const DxilSampEntry *se = &abi->samp_heap[i];
    if (se->kind == DX_SBIND_CONST) continue;
    if (se->kind != DX_SBIND_SLOT || se->bp_slot >= nslots || slots[se->bp_slot].opcode_class != BIND_OP_SAMPLER) return QB_S_SLOT;
  }
  return QB_OK;
}

static __attribute__((noinline)) const QbRow *qb_row_fill(__unsafe_unretained ExecMetal *d, QbRow *e, uint32_t row, uint32_t gen) {
  mscMemoStatAdd(&g_qb.fills, 1u);
  e->known = 0u;
  const uint64_t deaths = atomic_load_explicit(&g_exec_deaths, memory_order_acquire);   // before the objects are looked at
  const uint32_t ver = execNbRowVerRead(&d->rowVer[row]);
  if (execNbRowVerBusy(ver)) return NULL;
  const GpuViewRow *sr = &d->viewShadow[row];
  if (__atomic_load_n(&sr->generation, __ATOMIC_ACQUIRE) != gen) return NULL;
  e->read = sr->read; e->write = sr->write; e->word1 = sr->word1; e->word3 = sr->word3; e->gen = gen;
  e->vh = d->rowMeta[row].view_h; e->wh = d->rowMeta[row].write_h;
  const ExecObject *vo = e->vh ? execObject(e->vh) : NULL, *wo = e->wh ? execObject(e->wh) : NULL;
  e->vty = vo ? (uint8_t)vo->type : 0xffu;
  e->wty = wo ? (uint8_t)wo->type : 0xffu;
  e->vcls = (uint8_t)(msc_vcls_host(e->word1) & 3u);
  __atomic_thread_fence(__ATOMIC_ACQUIRE);
  if (__atomic_load_n(&sr->generation, __ATOMIC_ACQUIRE) != gen || execNbRowVerRead(&d->rowVer[row]) != ver) return NULL;
  e->ver = ver;
  e->deaths = deaths;
  e->known = 1u;
  return e;
}
// What the row stands for now, if the words that name it carry its generation; else NULL.
static inline const QbRow *qb_row(__unsafe_unretained ExecMetal *d, uint32_t row, uint32_t gen, uint64_t deaths) {
  QbRow *e = &d->qbRows[row];
  if (__builtin_expect(!e->known || e->gen != gen || e->ver != execNbRowVerRead(&d->rowVer[row]), 0)) return qb_row_fill(d, e, row, gen);
  if (__builtin_expect(e->deaths != deaths, 0)) {
    mscMemoStatAdd(&g_qb.rechecks, 1u);
    if ((e->vty != 0xffu && !execObject(e->vh)) || (e->wty != 0xffu && !execObject(e->wh))) return qb_row_fill(d, e, row, gen);
    e->deaths = deaths;
  }
  return e;
}

// The 2D copy a 1D image's row is read through; 0: none, or not made yet (the old way decides).
static uint64_t qb_row_1d(__unsafe_unretained ExecMetal *d, uint32_t row) {
  if (!d->rowIds || !d->mscRow2d) return 0ull;
  const uint32_t ver = execNbRowVerRead(&d->rowVer[row]);
  const uint64_t ep = atomic_load_explicit(&d->usageEpoch, memory_order_acquire);
  const XnRowId *k = xnRowIdFind(d->rowIds, row, XN_ROW_ID_1D, ver, 0u, 0ull, ep);
  if (k) return k->id;
  uint64_t made = 0ull;
  [d->lock lock];   // which every writer of the row tables holds
  __unsafe_unretained id<MTLTexture> t = (d->mscRow2dSwiz && d->mscRow2dSwiz[row]) ? (__bridge id<MTLTexture>)d->mscRow2dSwiz[row] : d->mscRow2d[row] ? (__bridge id<MTLTexture>)d->mscRow2d[row] : nil;
  if (t) made = t.gpuResourceID._impl;
  [d->lock unlock];
  if (made && execNbRowVerRead(&d->rowVer[row]) == ver) xnRowIdKeep(d->rowIds, row, XN_ROW_ID_1D, ver, 0u, 0ull, ep, made, 0);
  return made;
}

typedef struct { const QbRow *r; uint32_t row, null, stride; uint64_t a, b; } QbSlot;   // r: a texture's row; a, b: address and bytes, or the two samplers
// The words of a texture. 0: go on (r or null is set), else QB_B_*.
static inline uint32_t qb_view(__unsafe_unretained ExecMetal *d, const uint32_t w[8], uint64_t deaths, QbSlot *q) {
  const uint32_t row = w[4] & 0xffffffu;
  q->r = NULL; q->row = 0u; q->null = 1u; q->stride = 0u;
  if (__builtin_expect(((w[0] ^ 0x54230001u) | (w[6] ^ ~w[4])) != 0u || row == 0u || row >= d->c.view_rows, 0)) return execNbEmptyWhy(w, d->c.view_rows) ? QB_B_NOROW : 0u;
  const QbRow *r = qb_row(d, row, w[5], deaths);
  if (!r || (!r->read && !r->write)) return QB_B_ROW;
  q->r = r; q->row = row; q->null = 0u; q->stride = r->word3;
  return 0u;
}

// The bytes of a bind into rheap, sheap and uw (zeroed, uw may be NULL), without the words that hang on the draw (msc_fill_dyn), and what has to be
// noted if it is used. Nothing is noted here. 0, or QB_B_*.
static uint32_t qb_make(__unsafe_unretained ExecMetal *d, const ExecObject *o, const MscBindPlan *p, const DxilAbi *abi, const ExecBindSlot *slots, const ExecBind *b,
                        const ExecStageData *sb, int stage, const ExecStream *s, uint64_t stage_args, const gpuEnv *ce, __unsafe_unretained XNPackedStage *guard, QbWork *W,
                        MscDescEntry *rheap, MscDescEntry *sheap, uint32_t *uw) {
  const uint32_t nslots = W->m.nslots, nres = abi->n_res_heap, nsamp = abi->n_samp_heap;
  if (!s->upload || sb->user_at > s->upload_bytes) return QB_B_USER;
  const uint32_t *user = (const uint32_t *)((const uint8_t *)s->upload + sb->user_at);
  const uint32_t avail = (uint32_t)((s->upload_bytes - sb->user_at) / 4u);
  const uint32_t nuser = (sb->user_words > 0u && sb->user_words < avail) ? sb->user_words : avail;
  if (p->nkw && p->kw_uw[p->nkw - 1u] >= nuser) return QB_B_USER;
  const uint64_t *win = memGpuWindowTableHost(d->mem);
  if (!win) return QB_B_USER;
  const uint64_t vh = b->view_heap, sh = b->sampler_heap;
  uint64_t va[MSC_MEMO_MAX_REFS];
  uint8_t nw[MSC_MEMO_MAX_REFS];
  uint32_t (*const w)[8] = W->w;
  for (uint32_t i = 0; i < p->nref; i++) {
    const MscMemoRef *r = &p->ref[i];
    va[i] = execNbDescVa(vh, sh, user[p->kw_uw[r->kwi]], r->first_byte);
    nw[i] = r->nbytes / 4u;
  }
  // One acquire load before the rows are read: an object that dies later is as alive as it is for the old way.
  const uint64_t deaths = atomic_load_explicit(&g_exec_deaths, memory_order_acquire);
  if (p->nref && !execNbReadDescsChecked(d->mem, &d->nbDirty, execEnded(d->e), p->nref, va, nw, w)) return QB_B_READ;
  const BOOL note_slots = d->curHw != 2u && d->nHw > 2u;
  W->nrow = W->nuav = W->nslw = W->nacc = 0u;
#define QB_VBUF(v_, n_, uav_) (W->acc[W->nacc++] = (QbAcc){ .bound = (n_), .at = (uint32_t)((v_) - w[0]) / 8u, .uav = (uint8_t)(uav_) })
  QbSlot q[128];
  uint32_t why;
  for (uint32_t k = 0; k < nslots; k++) {
    QbSlot *const c = &q[k];
    switch (slots[k].opcode_class) {
      case BIND_OP_CB: {
        uint32_t lim;
        execNbCbDecode(w[k], vh, sh, win, &c->a, &lim);
        c->b = (uint64_t)lim * 4ull;
        c->stride = 0u;
        if (c->b > 0x3fffff00ull || (!lim && (w[k][0] | w[k][1] | w[k][2] | w[k][3]))) return QB_B_CB;
        break;
      }
      case BIND_OP_VIEW:
        if ((why = qb_view(d, w[k], deaths, c))) return why;
        if (c->row && note_slots) W->row[W->nrow++] = c->row;
        break;
      case BIND_OP_SAMPLER: {
        const uint32_t row = w[k][0] & 0xffffffu;
        if ((w[k][1] ^ ~w[k][0]) | ((w[k][0] >> 24) ^ 0x5eu) | w[k][2] || !row || row >= d->c.sampler_rows || !d->mscLiveSamplers) return QB_B_SAMPLER;
        const GpuSamplerRow *sr = &d->mscLiveSamplers[row];
        if (!__atomic_load_n(&sr->generation, __ATOMIC_ACQUIRE)) return QB_B_SAMPLER;
        c->a = sr->sampler; c->b = sr->compare; c->stride = 0u;
        break;
      }
      default: {
        NativeSlot sl;
        execNbBufDecode(w[k], win, &sl);
        c->stride = sl.stride_format;
        c->null = (sl.flags & NATIVE_SLOT_F_NULL) != 0u;
        c->a = (sl.flags & NATIVE_SLOT_F_LINEAR) ? sl.address_or_read_id : 0ull;
        c->b = sl.generation && sl.stride_format ? (uint64_t)sl.generation * (uint64_t)sl.stride_format : (uint64_t)sl.byte_length;
        break;
      }
    }
  }
  uint32_t modes_[DXIL_MAX_RES_HEAP], sizes_[DXIL_MAX_RES_HEAP];
  uint32_t *const mode = uw ? uw + 256u : modes_, *const size = uw && p->buf_sizes ? uw + 512u : sizes_;
  const int classes = (abi->flags & DXIL_ABI_F_SLOT_CLASSES) != 0u;
  uint32_t direct = nslots, matched = 0u;   // the heap-direct entries' words follow the slots', in the order of the entries (msc_memo_plan)
  W->m.n_vsb = 0u;
  for (uint32_t i = 0; i < nres; i++) {
    const DxilResEntry *re = &abi->res_heap[i];
    const int dir = re->bp_slot == 0xfffeu;
    switch (re->kind) {
      case DX_BIND_CB: case DX_BIND_CB_RAW: {
        uint64_t a, n;
        const uint32_t *v = dir ? w[direct++] : w[re->bp_slot];
        if (dir) {
          uint32_t lim;
          execNbCbDecode(v, vh, sh, win, &a, &lim);
          n = (uint64_t)lim * 4ull;
          if (n > 0x3fffff00ull) return QB_B_CB;
        } else { a = q[re->bp_slot].a; n = q[re->bp_slot].b; }
        if (n < re->min_bytes) return QB_B_SMALL;
        if (!n || !a) {
          if (re->min_bytes || !win[0]) return QB_B_SMALL;
          rheap[i] = (MscDescEntry){ win[0], 0ull, 0x3fffff00ull };
          break;
        }
        size[i] = (uint32_t)n;
        QB_VBUF(v, n, 0);
        rheap[i] = (MscDescEntry){ a, 0ull, n };
        break;
      }
      case DX_BIND_SRV: case DX_BIND_UAV: {
        const int uav = re->kind == DX_BIND_UAV;
        QbSlot own;
        const QbSlot *c = &own;
        if (dir) { if ((why = qb_view(d, w[direct++], deaths, &own))) return why; }
        else c = &q[re->bp_slot];
        const uint32_t ty = msc_dim_to_mtl_type(re->dim), hty = msc_type_for_1d(ty);   // hty: what stands in the table, a 1D image's 2D copy
        const int any = re->comp_ty == 3u;
        const uint8_t want = re->comp_ty < 3u ? re->comp_ty : 0u;
        if (c->null) {
          if (uav && re->atomic_u32) {   // the shader asks for its size first and leaves the atomic out
            if (!xnMscUavNullAsZero(re->atomic_u32)) return QB_B_NULL;
            break;
          }
          if (classes && !xnClassEmptyOk(re)) return QB_B_NULL;   // an atomic image has left above
          uint64_t id;
          if (uav) id = msc_null_uav_id(d, hty, want);
          else {
            id = d->dummyTexId[hty][want];
            if (!id) id = d->dummyTexId[hty][0];
            if (!id) id = d->dummyTexId[MTLTextureType2D][want];
          }
          if (!id) return QB_B_NULL;
          xnAlarmLooked(XN_ALARM_EMPTY_BINDING, 1);
          rheap[i] = (MscDescEntry){ 0ull, id, 0ull };
          break;
        }
        const QbRow *r = c->r;
        uint64_t id = uav ? r->write : r->read;
        if (!id) return QB_B_NULL;
        if (any) mode[i] = r->vcls;
        else if (r->vcls != want) return QB_B_CLASS;
        if (!uav && classes && !dir && (re->atomic_u32 == DX_SRV_NORM_UNORM || re->atomic_u32 == DX_SRV_NORM_SNORM) && v2ViewNormKind(r->word1) != re->atomic_u32) return QB_B_CLASS;
        const uint32_t have = uav ? r->wty : r->vty;
        if (have == 0xffu) return QB_B_TYPE;
        uint64_t view = 0ull;
        if (__builtin_expect(have != ty, 0)) {
          if (uav || !d->mscTypeView) return QB_B_TYPE;
          const ExecObject *vo = execObject(r->vh);
          if (!vo || !(view = msc_typeview_known(d, c->row, r->vh, vo, ty, id))) return QB_B_TYPE;
        }
        if (guard) {
          const ExecObject *go = execObject(uav ? r->wh : r->vh);
          if (!go) return QB_B_TYPE;
          matched += msc_pack_guard_match(d, d->rowPackCache, guard, i, c->row, go, id, uav ? YES : NO);
        }
        if (__builtin_expect(hty != ty, 0) && !(view = qb_row_1d(d, c->row))) return QB_B_1D;
        if (hty != ty) W->m.needs_1d = 1u;
        if (uav && re->atomic_u32) {
          const ExecObject *wo = execObject(r->wh), *bo = wo && msc_r32_atomic_fix_on() && wo->view && wo->parent ? execObject(wo->parent) : wo;
          if (!wo || xnMscAtomParityOk(r->vcls, (uint32_t)wo->format, (uint32_t)__atomic_load_n(bo ? &bo->usage : &wo->usage, __ATOMIC_ACQUIRE), msc_atom_parity_mode()) != XN_ATOM_NATIVE) return QB_B_ATOMIC;
        }
        if (uav) { W->slw[W->nslw++] = (uint32_t)r->wh; W->uav[W->nuav++] = c->row; }
        if (dir) W->row[W->nrow++] = c->row;
        W->acc[W->nacc++] = (QbAcc){ .at = c->row, .tex = 1u, .uav = (uint8_t)uav, .ty = (uint8_t)ty };
        rheap[i] = (MscDescEntry){ 0ull, view ? view : id, 0ull };
        break;
      }
      case DX_BIND_RAW_SRV: case DX_BIND_RAW_UAV: {
        const uint32_t *v = dir ? w[direct++] : w[re->bp_slot];
        QbSlot *const c = dir ? NULL : &q[re->bp_slot];
        if (c && c->null) {
          const uint64_t z = msc_get_null_buf_gpu(d);
          if (re->min_bytes || !z) return QB_B_SMALL;
          rheap[i] = (MscDescEntry){ z, 0ull, 0ull };
          break;
        }
        if (c && c->a) {
          if (c->b > 0x7fffff00ull) return QB_B_BUFFER;
          rheap[i] = (MscDescEntry){ c->a, 0ull, c->b };
        } else {
          uint32_t stride = 0u;
          if (!msc_resolve_raw_buf_desc(d, v, &rheap[i], &stride, 0)) return QB_B_BUFFER;
          if (dir) mode[i] = stride;
          else if (stride) c->stride = stride;
        }
        size[i] = (uint32_t)rheap[i].metadata;
        if (rheap[i].metadata < re->min_bytes) return QB_B_SMALL;
        QB_VBUF(v, rheap[i].metadata, re->kind == DX_BIND_RAW_UAV);
        if (stage != 2 && re->kind == DX_BIND_RAW_UAV) msc_note_render_uav_vbuf_sl(d, v, rheap[i].metadata);   // a note too many is harmless
        break;
      }
      case DX_BIND_TYPED_SRV: case DX_BIND_TYPED_UAV: {
        const uint32_t *v = dir ? w[direct++] : w[re->bp_slot];
        uint32_t md = 0u, sz = 0u;
        if (!msc_resolve_typed_buf_raw(d, v, &rheap[i], &md, &sz, re->dim, 0)) return QB_B_BUFFER;
        if (dxTypedMiss(re->dim, re->atomic_u32, md, sz)) return QB_B_CLASS;
        mode[i] = md; size[i] = sz;
        QB_VBUF(v, rheap[i].metadata, re->kind == DX_BIND_TYPED_UAV);
        if (stage != 2 && re->kind == DX_BIND_TYPED_UAV) msc_note_render_uav_vbuf_sl(d, v, rheap[i].metadata);
        break;
      }
      case DX_BIND_VS_BASES:
        if (!stage_args) return QB_B_ENV;
        W->m.vsb[W->m.n_vsb++] = (uint16_t)i;
        break;
      case DX_BIND_MESH_GRID:
        if (!ce) return QB_B_ENV;
        W->m.mesh_grid = i;
        break;
      default:   // DX_BIND_USER_CB
        W->m.user_cb_idx = i;
        break;
    }
  }
  const uint64_t *sids = stage == 0 ? o->geom_msc_const_samp_ids : o->msc_const_samp_ids;
  const uint32_t *bias = stage == 0 ? o->geom_msc_const_samp_bias : o->msc_const_samp_bias;
  for (uint32_t i = 0; i < nsamp; i++) {
    const DxilSampEntry *se = &abi->samp_heap[i];
    const int fixed = se->kind == DX_SBIND_CONST;
    const uint64_t id = fixed ? (sids ? sids[i] : 0ull) : se->cmp ? q[se->bp_slot].b : q[se->bp_slot].a;
    if (!id) return QB_B_SAMPLER;
    sheap[i] = (MscDescEntry){ id, 0ull, fixed && bias ? (uint64_t)bias[i] : 0ull };
  }
  W->guard = guard != nil;
  if (guard) {
    W->shape = matched == guard->textures;
    for (uint32_t i = 0; i < guard->count; ++i) {
      const uint32_t bytes = guard->slots[i].bytes;
      if (bytes && (!rheap[i].gpuVA || rheap[i].metadata != bytes)) W->shape = 0;
    }
  }
  if (uw) {
    memcpy(uw, user, (size_t)(nuser > 104u ? 104u : nuser) * 4u);
    if (W->m.use_global) {
      uw[109] = d->mscViewRows;
      uw[110] = d->mscSampRows;
      uw[111] = (uint32_t)(vh >> 32);
      uw[112] = (uint32_t)(sh >> 32);
      uw[113] = (uint32_t)sh;
      uw[114] = d->mscViewRows * 2u + 1024u;
      uw[115] = d->mscViewRows * 2u + 1048u;
    }
    for (uint32_t k = 0; k < nslots; k++) uw[128u + k] = q[k].stride;
  }
  return 0u;
}
static void qb_collect(__unsafe_unretained ExecMetal *d, const ExecObject *o, const QbWork *W, XnBdAcc *a) {
  for (uint32_t i = 0; i < W->nacc; i++) {
    const QbAcc *c = &W->acc[i];
    if (c->tex) bd_coll_tex(d, a, o, c->at, c->uav ? YES : NO, c->ty);
    else bd_coll_vbuf(d, a, W->w[c->at], c->bound, c->uav && bd_wmem(d, o));
  }
}
// The parts of W->m that hang on the pipeline alone. The user CB's index is set by qb_make and asked for before: has_ucb looks for it.
static void qb_shape(QbWork *W, const ExecObject *o, const DxilAbi *abi, int stage, uint32_t nslots, const gpuEnv *ce) {
  MscMemoOut *m = &W->m;
  memset(m, 0, sizeof *m);
  m->user_cb_idx = m->mesh_grid = UINT32_MAX;
  m->nres = abi->n_res_heap; m->nsamp = abi->n_samp_heap; m->nslots = nslots;
  m->use_global = (abi->flags & DXIL_ABI_F_GLOBAL_HEAP) != 0u;
  int ucb = m->use_global;
  for (uint32_t i = 0; i < m->nres && !ucb; i++) ucb = abi->res_heap[i].kind == DX_BIND_USER_CB;
  m->has_ucb = (uint8_t)ucb;
  m->mesh_dyn = (uint8_t)(ucb && stage == 0 && o->mesh && ce);
  m->glob_res = (uint8_t)(m->use_global && stage == 2 && ce && ce->reserved);
  m->needs_1d = (abi->flags & DXIL_ABI_F_HAS_1D_OP) ? 1u : 0u;
  m->nr_alloc = m->nres ? m->nres : 1u;
  m->ns_alloc = m->nsamp ? m->nsamp : 1u;
  if (ucb) {
    uint32_t n = (abi->flags & DXIL_ABI_F_BUF_SIZES) ? 512u + m->nres : 256u + m->nres;
    if (128u + nslots > n) n = 128u + nslots;
    m->ubytes = (n * 4u + 15u) & ~15u;
  }
}
static __attribute__((noinline)) void qb_bad(const ExecObject *o, int stage, const char *what, uint32_t at, uint64_t mine, uint64_t old) {
  static _Atomic uint32_t said;
  if (atomic_fetch_add_explicit(&said, 1u, memory_order_relaxed) < 24u)
    fprintf(stderr, "[QUICK_BIND] DIFFERENT shader=%08x stage=%d %s at %u: %llx, the old way %llx\n", o->key32, stage, what, at, (unsigned long long)mine, (unsigned long long)old);
}
// The first difference between what qb_make made (scratch) and the old way's bind R; NULL: none.
static const char *qb_differs(const QbWork *W, const MscMemoRec *R, const uint8_t *r, const uint8_t *sm, const uint8_t *u, uint32_t *at, uint64_t *mine, uint64_t *old) {
  const MscMemoOut *m = &W->m, *f = &R->out;
  *at = 0u; *mine = m->ubytes; *old = f->ubytes;
  if (m->ubytes != f->ubytes || m->nres != f->nres || m->nsamp != f->nsamp || m->user_cb_idx != f->user_cb_idx || m->mesh_grid != f->mesh_grid || m->n_vsb != f->n_vsb ||
      m->mesh_dyn != f->mesh_dyn || m->glob_res != f->glob_res || m->has_ucb != f->has_ucb || m->use_global != f->use_global || m->needs_1d != f->needs_1d) return "layout";
  const struct { const char *name; const uint8_t *a, *b; uint32_t n; } part[3] = {
    { "resources", r, f->rheap_cpu, m->nr_alloc * (uint32_t)sizeof(MscDescEntry) }, { "samplers", sm, f->sheap_cpu, m->ns_alloc * (uint32_t)sizeof(MscDescEntry) },
    { "words", u, (const uint8_t *)f->uw_cpu, m->ubytes } };
  for (int k = 0; k < 3; k++)
    for (uint32_t i = 0; i < part[k].n; i += 8u) {
      memcpy(mine, part[k].a + i, 8u); memcpy(old, part[k].b + i, 8u);
      if (*mine != *old) { *at = i; return part[k].name; }
    }
  *mine = (uint64_t)W->shape; *old = f->pack_shape;
  if ((W->guard != 0) != (f->has_guard != 0u) || (W->guard && (W->shape != 0) != (f->pack_shape != 0u))) return "pack";
  uint32_t nr = 0u, nl = 0u, nu = 0u;
  const uint8_t *p = R->logbuf, *end = p + mscMemoLogLen(&R->log);
  MscMemoOp op;
  while (p < end && mscMemoLogNext(&p, end, &op)) {
    if (op.op == MSC_OP_ROW) { *at = nr; *mine = nr < W->nrow ? W->row[nr] : 0u; *old = op.u32; if (*mine != *old) return "row note"; nr++; }
    else if (op.op == MSC_OP_SLW) { *at = nl; *mine = nl < W->nslw ? W->slw[nl] : 0u; *old = op.u32; if (*mine != *old) return "written texture"; nl++; }
    else if (op.op == MSC_OP_UAVROWS) { nu = op.u32; *mine = W->nuav; *old = nu; if (nu != W->nuav || memcmp(op.rows, W->uav, nu * 4u)) return "written rows"; }
  }
  *at = nr; *mine = W->nrow + W->nslw + W->nuav; *old = nr + nl + nu;
  return *mine != *old ? "number of notes" : NULL;
}
static const char *qb_acc_differs(const XnBdAcc *a, const XnBdAcc *b, uint64_t *mine, uint64_t *old) {
  *mine = (uint64_t)a->nbr << 24 | (uint64_t)a->nbw << 16 | (uint64_t)a->ntr << 8 | a->ntw; *old = (uint64_t)b->nbr << 24 | (uint64_t)b->nbw << 16 | (uint64_t)b->ntr << 8 | b->ntw;
  if (*mine != *old || memcmp(a, b, XN_BD_ACC_HDR)) return "access list";
  if (memcmp(a->br, b->br, (size_t)a->nbr * sizeof a->br[0]) || memcmp(a->bw, b->bw, (size_t)a->nbw * sizeof a->bw[0])) return "buffers in the access list";
  if (memcmp(a->tr, b->tr, (size_t)a->ntr * sizeof a->tr[0]) || memcmp(a->trb, b->trb, (size_t)a->ntr * sizeof a->trb[0]) ||
      memcmp(a->tw, b->tw, (size_t)a->ntw * sizeof a->tw[0]) || memcmp(a->twb, b->twb, (size_t)a->ntw * sizeof a->twb[0])) return "textures in the access list";
  return NULL;
}
static uint32_t qb_scratch(__unsafe_unretained ExecMetal *d, QbWork *W, uint8_t **r, uint8_t **sm, uint8_t **u) {
  const uint32_t rb = W->m.nr_alloc * (uint32_t)sizeof(MscDescEntry), sbz = W->m.ns_alloc * (uint32_t)sizeof(MscDescEntry);
  if ((uint64_t)rb + sbz + W->m.ubytes > MSC_MEMO_SCRATCH_BYTES) return QB_B_ROOM;
  *r = d->memoScratch; *sm = *r + rb; *u = *sm + sbz;
  memset(*r, 0, (size_t)rb + sbz + W->m.ubytes);
  return 0u;
}
// 1: bound (fb_reason and pack_shape as the old way leaves them), 0: refused by the old way, -1: not a bind for here, nothing was noted.
static int qb_bind(__unsafe_unretained ExecMetal *d, const ExecObject *o, const ExecBind *b, const ExecStageData *sb, int stage, const ExecStream *s, const gpuEnv *ce,
                   uint64_t stage_args, __unsafe_unretained id<MTL4ArgumentTable> t, uint32_t *fb_reason, BOOL *pack_shape, XnBdAcc *bdc, uint32_t mode) {
  // Whatever wants to see every bind gets the old way.
  if (__builtin_expect(!d->qbRows || !d->viewShadow || !d->rowMeta || d->mscVerbose || __atomic_load_n(&g_xn_fixed_wrong, __ATOMIC_RELAXED) ||
                       execNbDumpFactsEnabled() || rta_shared_active(d) || g_execNbPlant != NULL, 0)) return -1;
  const int timed = (++d->qbTick & 1023u) == 0u && mode == 1u;
  const uint64_t t0 = timed ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0ull;
  const int geom = stage == 0, is_pixel = stage == 1;
  const DxilAbi *abi = geom ? o->geom_msc_abi : o->msc_abi;
  const ExecBindSlot *slots = geom ? o->geom_bind_slots : is_pixel ? o->pixel_bind_slots : o->bind_slots;
  const uint32_t nslots = geom ? o->ngeom_bind_slots : is_pixel ? o->npixel_bind_slots : o->nbind_slots;
  const MscBindPlan *p = msc_memo_plan(o, stage, abi, slots, nslots);
  uint32_t why = p ? (uint32_t)p->quick - 1u : QB_S_PLAN;
  if (why) { mscMemoStatAdd(&g_qb.why[why], 1u); return -1; }
  __unsafe_unretained XNPackedStage *guard = pack_shape ? (__bridge XNPackedStage *)o->pack_stage[0] : nil;
  if (guard && !guard->count) guard = nil;
  QbWork W;
  qb_shape(&W, o, abi, stage, nslots, ce);
  MscMemoOut *const m = &W.m;
  if (m->use_global && (!d->mscViews || !d->mscSamplers)) return -1;
  if (__builtin_expect(mode != 1u, 0)) {   // made in the scratch, then the old way, which is the one that counts
    uint8_t *r, *sm, *u;
    if (!(why = qb_scratch(d, &W, &r, &sm, &u))) why = qb_make(d, o, p, abi, slots, b, sb, stage, s, stage_args, ce, guard, &W, (MscDescEntry *)r, (MscDescEntry *)sm, m->has_ucb ? (uint32_t *)u : NULL);
    if (why) { mscMemoStatAdd(&g_qb.why[why], 1u); return -1; }
    XnBdAcc mineacc;
    const int bdc_ro = bdc && bdc->buf_r_all;   // set by the caller already
    if (bdc) { xn_bd_acc_copy(&mineacc, bdc); qb_collect(d, o, &W, &mineacc); }
    MscMemoRec *R = d->memoRec;
    memo_rec_reset(R, d);
    const int ok = msc_bind_stage_core(d, o, b, sb, stage, s, ce, stage_args, t, fb_reason, NULL, pack_shape, R);
    mscMemoStatAdd(&g_qb.made[stage], 1u);
    mscMemoStatAdd(&g_qb.cmp, 1u);
    if (ok && R->log.ovf) return ok;
    const int plant = mode == 3u && (d->qbTick & 1023u) == 0u && m->nres;
    if (plant) mscMemoStatAdd(&g_qb.planted, 1u);
    uint32_t at = 0u;
    uint64_t mine = 0ull, old = 0ull;
    const char *what = "refused";
    for (int turn = 0; turn < 2; turn++) {   // the game may have written between the two: then a second look agrees
      if (turn && (qb_scratch(d, &W, &r, &sm, &u) || qb_make(d, o, p, abi, slots, b, sb, stage, s, stage_args, ce, guard, &W, (MscDescEntry *)r, (MscDescEntry *)sm, m->has_ucb ? (uint32_t *)u : NULL))) {
        if (!ok) { mscMemoStatAdd(&g_qb.moved, 1u); return ok; }
        break;
      }
      if (!ok) { old = *fb_reason; continue; }
      if (turn && bdc) { xn_bd_acc_clear(&mineacc); if (bdc_ro) xn_bd_widen_buf(&mineacc, 0, XN_BD_WHY_INEX_GLOB); qb_collect(d, o, &W, &mineacc); }
      uint64_t top[8] = { 0u };
      msc_fill_dyn(m, &R->out.dyn, m->has_ucb ? (uint32_t *)u : NULL, R->out.uw_gpu, (MscDescEntry *)r, top, R->out.static_res_base, R->out.static_samp_base);
      if (plant) ((MscDescEntry *)r)[(d->qbTick >> 10) % m->nres].metadata ^= 4u;
      what = qb_differs(&W, R, r, sm, u, &at, &mine, &old);
      if (!what && bdc) what = qb_acc_differs(&mineacc, bdc, &mine, &old);
      if (!what) { if (turn) mscMemoStatAdd(&g_qb.moved, 1u); return ok; }
      if (plant) { mscMemoStatAdd(&g_qb.found, 1u); return ok; }
    }
    mscMemoStatAdd(&g_qb.bad, 1u);
    qb_bad(o, stage, what, at, mine, old);
    return ok;
  }
  MscDescEntry *rheap, *sheap;
  uint64_t *top, rg, sg, tg;
  const uint64_t ra = ((uint64_t)m->nr_alloc * sizeof(MscDescEntry) + 15ull) & ~15ull, sa = ((uint64_t)m->ns_alloc * sizeof(MscDescEntry) + 15ull) & ~15ull;
  uint32_t *uw = NULL, srb = 0u, ssb = 0u;
  uint64_t ug = 0ull;
  if (!m->use_global) {
    const UpPiece hp = take_up(d, ra + sa + 64ull, 256ull);
    if (!hp.cpu || !hp.gpu) return -1;
    memset(hp.cpu, 0, (size_t)(ra + sa + 64ull));
    rheap = (MscDescEntry *)hp.cpu;
    sheap = (MscDescEntry *)((uint8_t *)hp.cpu + ra);
    top = (uint64_t *)((uint8_t *)hp.cpu + ra + sa);
    rg = hp.gpu; sg = hp.gpu + ra; tg = hp.gpu + ra + sa;
  } else {
    const UpPiece tp = take_up(d, 64ull, 256ull);
    if (!tp.cpu || !tp.gpu) return -1;
    memset(tp.cpu, 0, 64u);
    srb = d->mscStaticResBase + mscMemoRingTake(&d->mscResRingCur, m->nr_alloc, kMscStaticRingRes, &d->mscRingLap);
    ssb = d->mscStaticSampBase + mscMemoRingTake(&d->mscSampRingCur, m->ns_alloc, kMscStaticRingSamp, &d->mscRingLap);
    hunt_ring(d, 0, srb - d->mscStaticResBase); hunt_ring(d, 1, ssb - d->mscStaticSampBase);
    rheap = (MscDescEntry *)d->mscResCpu + srb;
    sheap = (MscDescEntry *)d->mscSampCpu + ssb;
    memset(rheap, 0, (size_t)m->nr_alloc * sizeof(MscDescEntry));
    memset(sheap, 0, (size_t)m->ns_alloc * sizeof(MscDescEntry));
    top = (uint64_t *)tp.cpu;
    rg = d->mscResGpu; sg = d->mscSampGpu; tg = tp.gpu;
  }
  if (m->has_ucb) {
    const UpPiece up = take_up(d, m->ubytes, 256ull);
    if (!up.cpu || !up.gpu) return -1;
    memset(up.cpu, 0, m->ubytes);
    uw = (uint32_t *)up.cpu; ug = up.gpu;
  }
  why = qb_make(d, o, p, abi, slots, b, sb, stage, s, stage_args, ce, guard, &W, rheap, sheap, uw);
  if (why) { mscMemoStatAdd(&g_qb.why[why], 1u); return -1; }   // the pieces taken are not used
  if (m->use_global) msc_sync_mem_bands(d);   // after the descriptors were read, as the old way
  if (m->has_ucb) rb_slot_lazy(d, o, W.nuav);   // before uw[116] names the ticket's slot
  MscMemoDyn dy;
  msc_memo_dyn(&dy, d, stage, ce, stage_args, m);
  msc_fill_dyn(m, &dy, uw, ug, rheap, top, srb, ssb);
  for (uint32_t i = 0; i < W.nrow; i++) nb_on_view_row((__bridge void *)d, W.row[i]);
  for (uint32_t i = 0; i < W.nslw; i++) {   // as MSC_OP_SLW
    const ExecObject *wo = execObject((ExecHandle)W.slw[i]);
    if (!wo || !(__atomic_load_n(&wo->shared_lin, __ATOMIC_ACQUIRE) || wo->lin)) continue;
    if (stage != 2) sl_note_render_touch(d);
    else if (bd_wimg(d, o)) { if (bdc) sl_note_disp_touch(d); else sl_note_disp_touch_untracked(d); }
  }
  if (bdc) qb_collect(d, o, &W, bdc);
  msc_append_uav_rows(d, W.uav, W.nuav);
  ++d->nbEpoch;
  if (stage == 2) d->mscLast1dUavCount = 0u;
  d->mscNeeds1dSync = m->needs_1d;
  if (guard) *pack_shape = W.shape ? YES : NO;
  [t setAddress:rg atIndex:0];
  [t setAddress:sg atIndex:1];
  [t setAddress:tg atIndex:2];
  mscMemoStatAdd(&g_qb.made[stage], 1u);
  if (timed) { mscMemoStatAdd(&g_qb.ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0); mscMemoStatAdd(&g_qb.n, 1u); }
  return 1;
}
// Unit tests, with nothing queued: the mode from the next stream on, and the counts so far.
void execTestQuickBind(uint32_t mode, ExecTestQuick *o) {
  *o = (ExecTestQuick){.compared = mscMemoStatGet(&g_qb.cmp), .differ = mscMemoStatGet(&g_qb.bad), .moved = mscMemoStatGet(&g_qb.moved), .planted = mscMemoStatGet(&g_qb.planted), .found = mscMemoStatGet(&g_qb.found)};
  for (int i = 0; i < 3; i++) o->made += mscMemoStatGet(&g_qb.made[i]);
  for (int i = 1; i < QB_N; i++) o->left += mscMemoStatGet(&g_qb.why[i]);
  __atomic_store_n(&g_xn_quick_bind, mode, __ATOMIC_RELAXED);
}
