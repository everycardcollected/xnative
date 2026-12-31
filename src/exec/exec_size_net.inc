// Part of exec_metal.m. A wild number of particles must not hang the GPU. Three shaders of the game turn a count into the size of an
// emitter's jobs, (count + 63) / 64 thread groups, 32 bytes an emitter: InitFrameCompute (living particles: update, draw, collision),
// Emit_AppendGenerateIndirectDispatchArgs (new ones of the static shapes) and PreRenderBegin (sprites to be drawn). Right behind each of
// them one small job of ours sets a size over the limit to 0 and logs it. Such an emitter stands still. The limit is far above the most
// seen in explosions (1,612 living particles in an emitter, 26 groups).
// Behind the first two it also looks at the emitter's record, how often the loops of those shaders run: shapes (+ 0x220, at most 16 fit)
// and a second count (+ 0x4e4, at most 10 seen). Broken: size 0 too. The emitting jobs with a size of their own don't pass here:
// exec_boom_skip.inc leaves them out for more than 16 shapes.
// This hides a cause, so the first 40 tickets it acts in are a line each.
enum { SN_GROUPS = 16384, SN_EMITTERS = 4096, SN_SECOND = 256, SN_SAID = 64, SN_SAY = 32, SN_AHEAD = 1024 };   // 1,048,576 particles in one emitter; SN_SAID: where in the frame's status buffer the answers stand, SN_SAY bytes a writer
static const char *const kSnName[3] = {"living particles", "new particles of static shapes", "sprites"};
// The emitter records: the first job behind this one that names them. They are written by the processor, before the hand-over.
static uint64_t sn_records(__unsafe_unretained ExecMetal *d, const ExecStream *s, uint32_t op, uint32_t *have) {
  for (uint32_t i = op + 1u; i < s->nops && i < op + SN_AHEAD; i++) {
    if (s->ops[i].op != EXEC_OP_DISPATCH) continue;
    const ExecDispatch *x = &s->dispatches[s->ops[i].at];
    const ExecObject *o = execObject(x->pipeline);
    if (!o || !kHnPart[o->part].table) continue;
    const ExecBind *b = &s->binds[x->bind];
    uint32_t user[6], w[4];
    if (b->compute.user_words < 6u || b->compute.user_at + sizeof user > s->upload_bytes) return 0u;
    memcpy(user, (const uint8_t *)s->upload + b->compute.user_at, sizeof user);
    const uint64_t tv = execNbDescVa(b->view_heap, b->sampler_heap, user[5], 0u);
    if (tv < 0x1000u || !ml_read(d->mem, tv + kHnPart[o->part].table, w, sizeof w) || (w[1] >> 16 & 0x3fffu) != HN_REC) return 0u;
    *have = MIN(w[2], (uint32_t)SN_EMITTERS);
    return *have ? memGpuAddr(d->mem, execNbCbGuestVa(w, b->view_heap, b->sampler_heap), *have * (uint64_t)HN_REC) : 0u;
  }
  return 0u;
}
// Does the buffer of living particles, which lasts from frame to frame, ever get another place? One line for each place not seen before.
static void sn_place(__unsafe_unretained ExecMetal *d, uint64_t va) {
  static struct { uint64_t va, gpu; } seen[8]; static uint32_t n;
  const uint64_t gpu = memGpuAddr(d->mem, va, 4u);
  for (uint32_t i = 0; i < n && i < 8u; i++) if (seen[i].va == va && seen[i].gpu == gpu) return;
  seen[n & 7u].va = va; seen[n & 7u].gpu = gpu;
  if (n++ < 40u) fprintf(stderr, "[SIZE_NET] ticket %llu f3d=%llu: the living particle counts are at %llx (GPU %llx), place number %u\n", (unsigned long long)d->f->ticket, (unsigned long long)xnProf3dFrame(), (unsigned long long)va, (unsigned long long)gpu, n);
}
static void sn_after(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecDispatch *x, uint32_t op, uint8_t part) {
  static uint32_t told;
  const uint32_t who = part == 1u ? 0u : part == HN_APPEND_ARGS ? 1u : 2u;
  if (!d->sizeNet || !d->f) return;
  const ExecBind *b = &s->binds[x->bind];
  const uint64_t vh = b->view_heap, sm = b->sampler_heap;
  uint32_t user[5], w[4], cb[4], n = who == 1u ? x->count[0] * 64u : 512u;
  if (!s->upload || b->compute.user_words < 5u || b->compute.user_at + sizeof user > s->upload_bytes) return;
  memcpy(user, (const uint8_t *)s->upload + b->compute.user_at, sizeof user);
  const uint64_t tv = execNbDescVa(vh, sm, user[4], 0u);
  int ok = tv >= 0x1000u && ml_read(d->mem, tv + (who == 0u ? 0x40u : who == 1u ? 0x20u : 0x60u), w, sizeof w);
  if (who == 0u) {
    uint32_t v[4];
    ok = ok && ml_read(d->mem, tv + 0x100u, cb, sizeof cb) && ml_read(d->mem, execNbCbGuestVa(cb, vh, sm) + 4u, &n, 4u);
    if (ok && ml_read(d->mem, tv + 0xc0u, v, sizeof v)) sn_place(d, execNbCbGuestVa(v, vh, sm));
  }
  if (ok && !n) return;
  const uint64_t room = ok ? execNbCbBytes(w) / 32u : 0u;
  const uint32_t all = n; n = (uint32_t)MIN(MIN((uint64_t)n, room), (uint64_t)SN_EMITTERS);
  const uint64_t at = n ? memGpuAddr(d->mem, execNbCbGuestVa(w, vh, sm), n * 32ull) : 0ull;
  uint32_t have = 0u;
  const uint64_t rec = who < 2u && at ? sn_records(d, s, op, &have) : 0ull;
  if ((!at || n < all) && told++ < 4u) fprintf(stderr, "[SIZE_NET] ticket %llu, %s: sizes of %u of %u emitters are looked at\n", (unsigned long long)d->f->ticket, kSnName[who], at ? n : 0u, all);
  static uint32_t blind; if (who == 0u && at && !rec && blind++ < 4u) fprintf(stderr, "[SIZE_NET] ticket %llu: no emitter records found behind this job, only the sizes are looked at\n", (unsigned long long)d->f->ticket);
  if (!at) return;
  const uint32_t c[4] = {SN_GROUPS, rec ? have : 0u, HN_SHAPES, SN_SECOND};
  Piece p = put(d, c, sizeof c);
  d->pendingForDisp |= kAll; point(d);
  if (!need_stage(d, MTLStageDispatch)) return;
  kernel(d, d->sizeNet, (uint64_t[]){at, p.gpu, d->f->status.gpuAddress + SN_SAID + who * SN_SAY, rec ? rec : p.gpu}, 4, MTLSizeMake(n, 1, 1));
  d->pendingForDisp |= kAll; d->pendingForBlit |= kAll; d->pendingForGeom |= kAll; d->pendingForFrag |= kAll; point(d);
}
static void sn_ended(uint32_t *status, uint64_t ticket) {   // the GPU has ended the ticket
  static _Atomic uint32_t told;
  for (uint32_t who = 0; who < 3u; who++) {
    uint32_t *r = status + (SN_SAID + who * SN_SAY) / 4u;
    if (__builtin_expect(!(r[0] | r[4]), 1)) continue;
    if (r[0] && atomic_fetch_add_explicit(&told, 1u, memory_order_relaxed) < 40u) fprintf(stderr, "[SIZE_NET] ticket %llu, %s: %u emitters asked for more thread groups than there can be, set to 0 | one of them: emitter %u with %u (0x%x)\n", (unsigned long long)ticket, kSnName[who], r[0], r[1], r[2], r[2]);
    if (r[4] && atomic_fetch_add_explicit(&told, 1u, memory_order_relaxed) < 40u) fprintf(stderr, "[SIZE_NET] ticket %llu, %s: %u emitters with a broken record, their jobs set to 0 | one of them: emitter %u, %u shapes, second count %u (0x%x)\n", (unsigned long long)ticket, kSnName[who], r[4], r[5], r[6], r[7], r[7]);
    memset(r, 0, SN_SAY);
  }
}
