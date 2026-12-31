// Part of exec_metal.m; encoding thread. The game draws people and damaged cars once more into a target of four integers (triangle and
// place on it), for two steps that read it: the decals projected onto moving things (blood, soot, dirt) and burning things. Both look the
// object up in one table, by the number the pixel carries: record + 0x20, low half: its set of marks, + 0x14, high half: its fire. Zero
// means the pixel is left alone (ProjDecalClassify 8f3cb57f, EntityFireClassify d3631435). So a draw whose object has neither leaves
// nothing behind, as long as it doesn't hide another one: see the depth line of the report.
// `set MARK_LOOK 1` counts such draws, 2 leaves them out too, 3 also those whose set of marks is empty (its entry in the list is -1).
// Off: 0.
// Where the words come from, the same in all shaders of these draws: pixel user word 9 a table, + 0x40 its constants, + 0x14 the object;
// geometry user word 8 the scene's table, + 0x560 the objects, + 0x3c0 the sets.
uint32_t g_xn_mark_look;
enum { ML_KEYS = 64, ML_LATE = 8192 };
static struct {
  uint32_t say; uint64_t frame, frames, draws, corners, marks, fire, both, unset, none, none_corners, dirty, unread, why[6], out;
  struct { uint32_t key; uint64_t draws, corners, none, none_corners, marks, fire; } k[ML_KEYS]; uint32_t nk;
  uint64_t zload[3], zread, ztest[2], zwrite[2], zfunc[8], znone;
  struct { uint64_t ticket, va; uint32_t w[4]; uint8_t none; } late[ML_LATE]; uint32_t nlate, late_at; uint64_t same, changed, appeared, lost;
} g_mk;
// Copy guest memory page by page; the other parts of exec_metal.m use it too. 0: some of it isn't there.
static int ml_read(Mem *m, uint64_t va, void *out, uint64_t bytes) {
  uint8_t *o = out;
  while (bytes) {
    const uint64_t at = va & (MEM_PAGE - 1ull), n = MEM_PAGE - at < bytes ? MEM_PAGE - at : bytes;
    const uint32_t p = va >= 0x1000ull && va >= MEM_LO && va < MEM_HI ? memGpuPageAt(m, va) : MEM_NONE;
    const uint8_t *b = p == MEM_NONE ? NULL : memPagePin(m, p);
    if (!b) return 0;
    memcpy(o, b + at, (size_t)n); memPageUnpin(m, p);
    o += n; va += n; bytes -= n;
  }
  return 1;
}
static void ml_say(void) {
  const double f = (double)g_mk.frames;
  fprintf(stderr, "[MARK_LOOK] f3d=%llu frames %.0f: a frame %.1f draws, %.0f corners | with marks %.1f, with fire %.1f, both %.1f, marks but the set is empty %.1f | neither %.1f draws, %.0f corners | under a GPU write %.1f, unreadable %.1f (user words %.1f, descriptors %.1f, constants %.1f, no step %.1f, past the end %.1f, record %.1f), left out %.1f\n",
          (unsigned long long)g_mk.frame, f, g_mk.draws / f, g_mk.corners / f, g_mk.marks / f, g_mk.fire / f, g_mk.both / f, g_mk.unset / f, g_mk.none / f, g_mk.none_corners / f, g_mk.dirty / f, g_mk.unread / f, g_mk.why[0] / f, g_mk.why[1] / f, g_mk.why[2] / f, g_mk.why[3] / f, g_mk.why[4] / f, g_mk.why[5] / f, g_mk.out / f);
  fprintf(stderr, "[MARK_LOOK] depth: loaded %llu, cleared %llu, thrown away %llu, no depth %llu, read only %llu | test on %llu, write on %llu, function (0 never 1 less 2 equal 3 less equal 4 greater 5 not equal 6 greater equal 7 always)", (unsigned long long)g_mk.zload[0], (unsigned long long)g_mk.zload[1], (unsigned long long)g_mk.zload[2], (unsigned long long)g_mk.znone, (unsigned long long)g_mk.zread, (unsigned long long)g_mk.ztest[1], (unsigned long long)g_mk.zwrite[1]);
  for (int i = 0; i < 8; i++) fprintf(stderr, " %llu", (unsigned long long)g_mk.zfunc[i]);
  fprintf(stderr, " | words read again after the GPU: same %llu, changed %llu, of these from neither to something %llu, too late %llu\n", (unsigned long long)g_mk.same, (unsigned long long)g_mk.changed, (unsigned long long)g_mk.appeared, (unsigned long long)g_mk.lost);
  for (uint32_t i = 0; i < g_mk.nk; i++)
    fprintf(stderr, "[MARK_LOOK] key %08x: a frame %.2f draws, %.0f corners; neither %.2f, %.0f; marks %.2f, fire %.2f\n", g_mk.k[i].key, g_mk.k[i].draws / f, g_mk.k[i].corners / f, g_mk.k[i].none / f, g_mk.k[i].none_corners / f, g_mk.k[i].marks / f, g_mk.k[i].fire / f);
}
static void ml_late(__unsafe_unretained ExecMetal *d) {
  const uint64_t ended = d->e ? execEnded(d->e) : 0ull;
  for (; g_mk.late_at < g_mk.nlate; g_mk.late_at++) {
    __typeof__(&g_mk.late[0]) l = &g_mk.late[g_mk.late_at % ML_LATE];
    if (l->ticket > ended) break;
    uint32_t w[4];
    if (ended > l->ticket + 8u || !ml_read(d->mem, l->va, w, sizeof w)) { g_mk.lost++; continue; }
    if ((w[0] ^ l->w[0]) >> 16 || ((w[3] ^ l->w[3]) & 0xffffu)) { g_mk.changed++; g_mk.appeared += l->none && (w[0] >> 16 || (w[3] & 0xffffu)); } else g_mk.same++;
  }
}
// 1: leave the draw out
static int ml_draw(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecPass *p, const ExecDraw *x, const ExecObject *o, const ExecBind *b, uint32_t mode) {
  const uint64_t frame = xnProf3dFrame();
  if (frame != g_mk.frame) {
    if (g_mk.frames >= 60u) {
      ml_say();
      g_mk.frames = 0; g_mk.same = g_mk.changed = g_mk.appeared = g_mk.lost = 0;
      memset(&g_mk.draws, 0, offsetof(__typeof__(g_mk), late) - offsetof(__typeof__(g_mk), draws));
    }
    g_mk.frame = frame; g_mk.frames++;
    ml_late(d);
  }
  const uint64_t corners = (uint64_t)x->count[0] * x->instances;
  g_mk.draws++; g_mk.corners += corners;
  if (!p->depth.texture) g_mk.znone++; else { g_mk.zload[p->depth.load % 3u]++; g_mk.zread += p->depth.read_only != 0; }
  g_mk.ztest[o->depth_test != 0]++; g_mk.zwrite[o->depth_write != 0]++; g_mk.zfunc[o->depth_func & 7u]++;
  uint32_t i = 0;
  while (i < g_mk.nk && g_mk.k[i].key != o->key32) i++;
  if (i == g_mk.nk && i < ML_KEYS) g_mk.k[g_mk.nk++].key = o->key32;
  __typeof__(&g_mk.k[0]) k = i < ML_KEYS ? &g_mk.k[i] : NULL;
  if (k) { k->draws++; k->corners += corners; }
  uint32_t up[10], ug[9], v[4], t[4], l[4], w[4], obj, set = 0;
  const uint64_t vh = b->view_heap, sm = b->sampler_heap, ended = d->e ? execEnded(d->e) : 0ull;
  if (!s->upload || b->pixel.user_words < 10u || b->geometry.user_words < 9u || b->pixel.user_at + sizeof up > s->upload_bytes || b->geometry.user_at + sizeof ug > s->upload_bytes) { g_mk.unread++; g_mk.why[0]++; return 0; }
  memcpy(up, (const uint8_t *)s->upload + b->pixel.user_at, sizeof up); memcpy(ug, (const uint8_t *)s->upload + b->geometry.user_at, sizeof ug);
  const uint64_t cd = execNbDescVa(vh, sm, up[9], 0x40u), od = execNbDescVa(vh, sm, ug[8], 0x560u), sd = execNbDescVa(vh, sm, ug[8], 0x3c0u);
  if (!ml_read(d->mem, cd, v, sizeof v) || !ml_read(d->mem, od, t, sizeof t) || !ml_read(d->mem, sd, l, sizeof l)) { g_mk.unread++; g_mk.why[1]++; return 0; }
  const uint64_t cv = execNbCbGuestVa(v, vh, sm) + 0x14u, step = t[1] >> 16 & 0x3fffu;
  if (!ml_read(d->mem, cv, &obj, 4u)) { g_mk.unread++; g_mk.why[2]++; return 0; }
  if (g_mk.say < 24u) {
    g_mk.say++;
    fprintf(stderr, "[MARK_LOOK] sample key %08x: object word %08x at %llx, constants %08x %08x %08x %08x, objects %08x %08x %08x %08x, sets %08x %08x %08x %08x\n", o->key32, obj, (unsigned long long)cv, v[0], v[1], v[2], v[3], t[0], t[1], t[2], t[3], l[0], l[1], l[2], l[3]);
  }
  obj &= 0xffffu;   // the pixel carries the low half only
  if (!step) { g_mk.unread++; g_mk.why[3]++; return 0; }
  if ((uint64_t)obj * step + 0x24u > execNbCbBytes(t)) { g_mk.unread++; g_mk.why[4]++; return 0; }
  const uint64_t ov = execNbCbGuestVa(t, vh, sm) + (uint64_t)obj * step + 0x14u;
  if (!ml_read(d->mem, ov, w, sizeof w)) { g_mk.unread++; g_mk.why[5]++; return 0; }
  const int dirty = execNbRangeDirty(&d->nbDirty, ended, cd, 16u) || execNbRangeDirty(&d->nbDirty, ended, od, 16u) || execNbRangeDirty(&d->nbDirty, ended, cv, 4u) || execNbRangeDirty(&d->nbDirty, ended, ov, 16u);
  g_mk.dirty += dirty;
  const uint32_t marks = w[3] & 0xffffu, fire = w[0] >> 16;
  const uint64_t sv = execNbCbGuestVa(l, vh, sm) + (uint64_t)marks * (l[1] >> 16 & 0x3fffu);
  const int empty = marks && ml_read(d->mem, sv, &set, 4u) && set == UINT32_MAX && !execNbRangeDirty(&d->nbDirty, ended, sd, 16u) && !execNbRangeDirty(&d->nbDirty, ended, sv, 4u);
  const int none = !marks && !fire;
  g_mk.marks += marks != 0; g_mk.fire += fire != 0; g_mk.both += marks && fire; g_mk.unset += empty; g_mk.none += none; g_mk.none_corners += none ? corners : 0u;
  if (k) { k->none += none; k->none_corners += none ? corners : 0u; k->marks += marks != 0; k->fire += fire != 0; }
  if (g_mk.nlate - g_mk.late_at < ML_LATE) { __typeof__(&g_mk.late[0]) e = &g_mk.late[g_mk.nlate++ % ML_LATE]; e->ticket = d->f->ticket; e->va = ov; memcpy(e->w, w, sizeof w); e->none = (uint8_t)none; }
  const int out = !dirty && ((mode >= 2u && none) || (mode >= 3u && !fire && empty));
  g_mk.out += out;
  return out;
}

// What the GPU itself finds: `set MARK_LOOK 1` copies every such draw's constant and the tables in front of the pass, in the same GPU
// work, and looks the objects up when the GPU has ended. known: the processor read the same object number before the draw was handed
// over; only such a draw could be left out.
enum { ML_RECS = 4096 };
// The classify step 8f3cb57f looks the object up through its own user word 4; whether that is the drawing's table is part of the question, so its tables are taken too.
enum { ML_CLASSIFY = 0x8f3cb57fu };   // only the mark of its records here
static void ml_snapshot(__unsafe_unretained ExecMetal *d, const ExecStream *s, uint32_t from, uint32_t to) {
  ExecFrame *f = d->f;
  if (!f || !s->upload) return;
  id<MTL4ComputeCommandEncoder> c = nil;
  for (uint32_t i = from; i < to; i++) if (s->ops[i].op == EXEC_OP_DISPATCH) {
    const ExecDispatch *x = &s->dispatches[s->ops[i].at];
    const ExecObject *o = execObject(x->pipeline);
    if (!o || !o->marks) continue;
    const ExecBind *b = &s->binds[x->bind];
    uint32_t uc[5], t[4], l[4];
    if (b->compute.user_words < 5u || b->compute.user_at + sizeof uc > s->upload_bytes) continue;
    memcpy(uc, (const uint8_t *)s->upload + b->compute.user_at, sizeof uc);
    const uint64_t vh = b->view_heap, sm = b->sampler_heap;
    if (!ml_read(d->mem, execNbDescVa(vh, sm, uc[4], 0x560u), t, sizeof t) || !ml_read(d->mem, execNbDescVa(vh, sm, uc[4], 0x3c0u), l, sizeof l)) continue;
    if (!f->marks && !(f->marks = calloc(ML_RECS, sizeof *f->marks))) return;
    if (f->nMarks == ML_RECS) return;
    if (!c) { d->pendingForBlit |= kAll; point(d); c = need_stage(d, MTLStageBlit); if (!c) return; }
    MarkRec *r = &f->marks[f->nMarks++];
    *r = (MarkRec){.key = ML_CLASSIFY, .user = uc[4], .step = t[1] >> 16 & 0x3fffu, .recs = MIN(t[2], 65536u), .sstep = l[1] >> 16 & 0x3fffu, .srecs = MIN(l[2], 8192u)};
    memcpy(r->wd, t, sizeof t);
    uint64_t so = 0;
    #define ML_COPY(va, n, out) do { const uint64_t nn = (n); id<MTLBuffer> sb = nn ? buffer(d, (va), nn, &so) : nil; Piece pc = nn ? take(d, d->f->upload, nn) : (Piece){0}; if (sb && pc.cpu) { [c copyFromBuffer:sb sourceOffset:so toBuffer:pc.buffer destinationOffset:pc.offset size:nn]; out = pc.cpu; } } while (0)
    ML_COPY(execNbCbGuestVa(t, vh, sm), (uint64_t)r->recs * r->step, r->table);
    ML_COPY(execNbCbGuestVa(l, vh, sm), (uint64_t)r->srecs * r->sstep, r->sets);
  }
  uint64_t tva = 0, sva = 0; const uint8_t *tcpu = NULL, *scpu = NULL;
  for (uint32_t i = from; i < to; i++) if (s->ops[i].op == EXEC_OP_PASS) {
    const ExecPass *p = &s->passes[s->ops[i].at];
    for (uint32_t k = p->first_draw; k < p->first_draw + p->draws; k++) {
      const ExecDraw *x = &s->draws[k];
      const ExecObject *o = execObject(x->pipeline);
      if (!o || !o->marks) continue;
      const ExecBind *b = &s->binds[x->bind];
      uint32_t up[10], ug[9], v[4], t[4], l[4], known = 0;
      if (b->pixel.user_words < 10u || b->geometry.user_words < 9u || b->pixel.user_at + sizeof up > s->upload_bytes || b->geometry.user_at + sizeof ug > s->upload_bytes) continue;
      memcpy(up, (const uint8_t *)s->upload + b->pixel.user_at, sizeof up); memcpy(ug, (const uint8_t *)s->upload + b->geometry.user_at, sizeof ug);
      const uint64_t vh = b->view_heap, sm = b->sampler_heap, ended = d->e ? execEnded(d->e) : 0ull, cd = execNbDescVa(vh, sm, up[9], 0x40u);
      if (!ml_read(d->mem, cd, v, sizeof v) || !ml_read(d->mem, execNbDescVa(vh, sm, ug[8], 0x560u), t, sizeof t) || !ml_read(d->mem, execNbDescVa(vh, sm, ug[8], 0x3c0u), l, sizeof l)) continue;
      if (!f->marks && !(f->marks = calloc(ML_RECS, sizeof *f->marks))) return;
      if (f->nMarks == ML_RECS) return;
      if (!c) { d->pendingForBlit |= kAll; point(d); c = need_stage(d, MTLStageBlit); if (!c) return; }
      const uint64_t cv = execNbCbGuestVa(v, vh, sm) + 0x14u, ta = execNbCbGuestVa(t, vh, sm), sa = execNbCbGuestVa(l, vh, sm);
      MarkRec *r = &f->marks[f->nMarks++];
      *r = (MarkRec){.key = o->key32, .corners = (uint64_t)x->count[0] * x->instances, .step = t[1] >> 16 & 0x3fffu, .recs = MIN(t[2], 4096u), .sstep = l[1] >> 16 & 0x3fffu, .srecs = MIN(l[2], 8192u)};
      memcpy(r->wd, v, sizeof v); r->user = ug[8]; memcpy(r->tab, t, sizeof t);
      r->read = (uint8_t)ml_read(d->mem, cv, &known, 4u); r->known = known;
      r->dirty = (uint8_t)execNbRangeDirty(&d->nbDirty, ended, cv, 4u);
      for (uint32_t q = 0; q < s->ncopies && !r->copied; q++) r->copied = s->copies[q].kind == EXEC_COPY_MEMORY && s->copies[q].to_va <= cv && s->copies[q].to_va + s->copies[q].bytes > cv;
      uint64_t so = 0;
      ML_COPY(cv, 4ull, r->obj); ML_COPY(cd, 16ull, r->desc);
      if (ta != tva) { tcpu = NULL; ML_COPY(ta, (uint64_t)r->recs * r->step, tcpu); tva = ta; }
      if (sa != sva) { scpu = NULL; ML_COPY(sa, (uint64_t)r->srecs * r->sstep, scpu); sva = sa; }
      #undef ML_COPY
      r->table = tcpu; r->sets = scpu;
    }
  }
  if (c) { d->pendingForDisp |= kAll; d->pendingForBlit |= kAll; d->pendingForGeom |= kAll; d->pendingForFrag |= kAll; point(d); }
}
static struct { uint8_t *table, *sets; uint32_t recs, step, srecs, sstep; } g_ct;   // the classify step's tables, last seen
typedef struct { uint64_t cs_seen, cs_past, cs_none, cs_none_corners, cs_marks, cs_fire, cs_empty, draws, corners, bad, past, none, none_corners, marks, fire, empty, empty_corners, known, none_known, none_known_corners, dirty, copied, desc, unread; } MlTrue;
static void ml_true_say(const char *name, const MlTrue *q, double f) {
  fprintf(stderr, "[MARK_TRUE] %s: a frame %.2f draws, %.0f corners | neither %.2f, %.0f corners; marks %.2f, fire %.2f, set empty and no fire %.2f, %.0f corners; past the end of the table %.2f | the processor knew the object %.2f, of the draws with neither %.2f, %.0f corners | constant under a GPU write %.2f, copied in this list %.2f, not there %.2f, descriptor changed %.2f, no copy %.2f\n", name,
          q->draws / f, q->corners / f, q->none / f, q->none_corners / f, q->marks / f, q->fire / f, q->empty / f, q->empty_corners / f, q->past / f, q->known / f, q->none_known / f, q->none_known_corners / f, q->dirty / f, q->copied / f, q->unread / f, q->desc / f, q->bad / f);
  fprintf(stderr, "[MARK_TRUE] %s, by the classify step's own tables: looked up %.2f | neither %.2f, %.0f corners; marks %.2f, fire %.2f, set empty and no fire %.2f; past the end %.2f\n", name, q->cs_seen / f, q->cs_none / f, q->cs_none_corners / f, q->cs_marks / f, q->cs_fire / f, q->cs_empty / f, q->cs_past / f);
}
static void ml_ticket(const ExecFrame *f) {
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  static MlTrue all, by[ML_KEYS]; static uint32_t key[ML_KEYS], nk, shown; static uint64_t first;
  pthread_mutex_lock(&mu);
  const uint64_t frame = xnProf3dFrame();
  if (!first || frame > first + 400u) { first = frame; memset(&all, 0, sizeof all); memset(by, 0, sizeof by); nk = 0; }
  static uint32_t told;
  for (uint32_t i = 0; i < f->nMarks; i++) {
    const MarkRec *r = &f->marks[i];
    if (r->key != ML_CLASSIFY || !r->table || !r->sets) continue;
    if (told < 12u) { told++; fprintf(stderr, "[MARK_TRUE] classify step: user word 4 %08x, objects %08x %08x %08x %08x, %u of %u bytes, sets %u of %u bytes\n", r->user, r->wd[0], r->wd[1], r->wd[2], r->wd[3], r->recs, r->step, r->srecs, r->sstep); }
    free(g_ct.table); free(g_ct.sets);
    const size_t tb = (size_t)r->recs * r->step, sb = (size_t)r->srecs * r->sstep;
    g_ct.table = malloc(tb); g_ct.sets = malloc(sb);
    if (!g_ct.table || !g_ct.sets) { free(g_ct.table); free(g_ct.sets); memset(&g_ct, 0, sizeof g_ct); continue; }
    memcpy(g_ct.table, r->table, tb); memcpy(g_ct.sets, r->sets, sb);
    g_ct.recs = r->recs; g_ct.step = r->step; g_ct.srecs = r->srecs; g_ct.sstep = r->sstep;
  }
  for (uint32_t i = 0; i < f->nMarks; i++) {
    const MarkRec *r = &f->marks[i];
    if (r->key == ML_CLASSIFY) continue;
    uint32_t k = 0;
    while (k < nk && key[k] != r->key) k++;
    if (k == nk && nk < ML_KEYS) key[nk++] = r->key;
    MlTrue *const at[2] = {&all, k < ML_KEYS ? &by[k] : NULL};
    const int ok = r->obj && r->desc && r->table && r->sets;
    const uint32_t obj = ok ? *r->obj & 0xffffu : 0u, moved = ok && memcmp(r->desc, r->wd, 16) != 0, past = ok && obj >= r->recs, same = ok && r->read && r->known == *r->obj;
    uint32_t fire = 0, marks = 0, set = 0;
    if (ok && !past) { memcpy(&fire, r->table + (uint64_t)obj * r->step + 0x14u, 4); memcpy(&marks, r->table + (uint64_t)obj * r->step + 0x20u, 4); fire >>= 16; marks &= 0xffffu; }
    if (marks && marks < r->srecs) memcpy(&set, r->sets + (uint64_t)marks * r->sstep, 4);
    if (shown < 40u && (i % 37u) == shown % 37u) { shown++; fprintf(stderr, "[MARK_TRUE] sample key %08x: object %08x, the processor read %08x; fire %u, marks %u, set %08x%s\n", r->key, r->obj ? *r->obj : 0u, r->known, fire, marks, set, moved ? ", descriptor changed" : ""); }
    // the same by the classify step's tables; past the end reads as zero, as on the console
    const int cs = r->obj && g_ct.table && g_ct.step >= 0x24u, cpast = cs && (*r->obj & 0xffffu) >= g_ct.recs;
    uint32_t cfire = 0, cmarks = 0, cset = 0;
    if (cs && !cpast) { const uint8_t *q = g_ct.table + (uint64_t)(*r->obj & 0xffffu) * g_ct.step; memcpy(&cfire, q + 0x14u, 4); memcpy(&cmarks, q + 0x20u, 4); cfire >>= 16; cmarks &= 0xffffu; }
    if (cmarks && cmarks < g_ct.srecs && g_ct.sstep >= 4u) memcpy(&cset, g_ct.sets + (uint64_t)cmarks * g_ct.sstep, 4);
    static uint32_t tolds;
    if (tolds < 12u && i % 29u == 0u) { tolds++; fprintf(stderr, "[MARK_TRUE] draw tables: user word 8 %08x, objects %08x %08x %08x %08x; object %08x, by the classify step's table: marks %u, fire %u, set %08x%s\n", r->user, r->tab[0], r->tab[1], r->tab[2], r->tab[3], r->obj ? *r->obj : 0u, cmarks, cfire, cset, cpast ? ", past the end" : ""); }
    for (int a = 0; a < 2; a++) if (at[a]) {
      { MlTrue *q = at[a]; const int cn = cs && !cfire && !cmarks; q->cs_seen += cs; q->cs_past += cpast; q->cs_none += cn; q->cs_none_corners += cn ? r->corners : 0u; q->cs_marks += cmarks != 0; q->cs_fire += cfire != 0; q->cs_empty += cs && !cfire && cmarks && cset == UINT32_MAX; }
      MlTrue *q = at[a];
      const int none = ok && !fire && !marks, empty = ok && !fire && marks && set == UINT32_MAX;
      q->draws++; q->corners += r->corners; q->bad += !ok; q->past += past; q->none += none; q->none_corners += none ? r->corners : 0u; q->marks += marks != 0; q->fire += fire != 0; q->empty += empty; q->empty_corners += empty ? r->corners : 0u;
      q->known += same; q->none_known += none && same; q->none_known_corners += none && same ? r->corners : 0u; q->dirty += r->dirty; q->copied += r->copied; q->desc += moved; q->unread += !r->read;
    }
  }
  if (frame >= first + 60u) {
    char n[32]; const double fr = (double)(frame - first);
    ml_true_say("ALL", &all, fr);
    for (uint32_t k = 0; k < nk; k++) { snprintf(n, sizeof n, "key %08x", key[k]); ml_true_say(n, &by[k], fr); }
    first = frame; memset(&all, 0, sizeof all); memset(by, 0, sizeof by); nk = 0;
  }
  pthread_mutex_unlock(&mu);
}
