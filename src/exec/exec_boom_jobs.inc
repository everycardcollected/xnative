// Part of exec_metal.m (encoding thread); measuring only, off by default. `set BOOM_JOBS N` in a control script, with the pass times on
// (they give a pipeline its console shader): the inputs of the particle jobs that walk over the triangles of a mesh are written to
// boom_jobs.bin beside the control script, for the N tickets with such jobs that follow; then the switch goes back to 0. Guest memory is
// read as it is at hand-over: what the GPU writes earlier in the same frame may be a frame old.
// Every record: u32 kind, a, b, bytes; u64 address; the bytes. Kinds:
// 1 job (a shader, b job number; 16 user words, 3 counts, indirect, ticket low, ticket high, 2 heap words each), 2 table, 3 emitter, 4
// shapes, 5 mesh records, 6 index buffer descriptor + data, 7 vertex buffer descriptor + data, 8 the descriptors of 6 and 7, 9 counts so
// far, 10 bones (3 x 4), 11 bone map
// 12 shapes and 13 counts (14, 15: an Emit job's own rows) read again once the GPU has ended the ticket (a emitter or 0, b ticket): the
// shapes are written by the GPU in the same frame.
// 16 (exec_boom_list.inc): the thread groups a list took of a counting job (a emitter, b mesh record; address: the ticket; u16 each)
// Buffers of 6 and 7 are written once; later records of the same address have no bytes.
uint32_t g_xn_boom_jobs;
enum { BJ_LATE = 8192, BJ_SEEN = 16384 };
static struct { FILE *f; uint64_t bytes, last; uint32_t left, jobs, off, nlate, late_done; uint64_t seen[BJ_SEEN]; struct { uint64_t ticket, va; uint32_t kind, a, bytes; } late[BJ_LATE]; } g_bj;
static void bj_read(Mem *m, uint64_t va, void *out, uint64_t bytes) {
  uint8_t *o = out;
  while (bytes) {
    const uint64_t at = va & (MEM_PAGE - 1ull), n = MEM_PAGE - at < bytes ? MEM_PAGE - at : bytes;
    const uint32_t p = va >= 0x1000ull && va >= MEM_LO && va < MEM_HI ? memGpuPageAt(m, va) : MEM_NONE;
    const uint8_t *b = p == MEM_NONE ? NULL : memPagePin(m, p);
    if (b) { memcpy(o, b + at, (size_t)n); memPageUnpin(m, p); } else memset(o, 0, (size_t)n);
    o += n; va += n; bytes -= n;
  }
}
static void bj_put(Mem *m, uint32_t kind, uint32_t a, uint32_t b, uint64_t va, uint64_t bytes, const void *have) {
  static uint8_t buf[1u << 20];
  if (!have && bytes > sizeof buf) bytes = sizeof buf;
  if (!have) bj_read(m, va, buf, bytes);
  const uint32_t h[4] = {kind, a, b, (uint32_t)bytes};
  fwrite(h, 1, sizeof h, g_bj.f); fwrite(&va, 1, 8, g_bj.f); fwrite(have ? have : buf, 1, (size_t)bytes, g_bj.f);
  g_bj.bytes += 24u + bytes;
}
static void bj_end(void) {
  if (g_bj.f) { fclose(g_bj.f); g_bj.f = NULL; g_bj.off = 1u; fprintf(stderr, "[BOOM_JOBS] %u jobs, %llu bytes\n", g_bj.jobs, (unsigned long long)g_bj.bytes); }
  __atomic_store_n(&g_xn_boom_jobs, 0u, __ATOMIC_RELAXED);
}
static void bj_late(uint64_t ticket, uint32_t kind, uint32_t a, uint64_t va, uint32_t bytes) {
  for (uint32_t i = g_bj.nlate; i-- > g_bj.late_done && g_bj.late[i].ticket == ticket;) if (g_bj.late[i].kind == kind && g_bj.late[i].a == a) return;
  if (g_bj.nlate < BJ_LATE) { g_bj.late[g_bj.nlate].ticket = ticket; g_bj.late[g_bj.nlate].va = va; g_bj.late[g_bj.nlate].kind = kind; g_bj.late[g_bj.nlate].a = a; g_bj.late[g_bj.nlate++].bytes = bytes; }
}
static int bj_seen(uint64_t va) {
  uint32_t i = (uint32_t)((va * 0x9e3779b97f4a7c15ull) >> 50);
  for (uint32_t k = 0; k < 64u; k++, i = (i + 1u) & (BJ_SEEN - 1u)) { if (g_bj.seen[i] == va) return 1; if (!g_bj.seen[i]) { g_bj.seen[i] = va; return 0; } }
  return 0;
}
static __attribute__((noinline, cold)) void bj_note(__unsafe_unretained ExecMetal *d, const ExecStream *s, const ExecDispatch *x, const ExecObject *o, const ExecBind *b, uint64_t ticket) {
  uint64_t gh[3] = {0u, 0u, 0u};
  if (g_xn_boom_jobs == 99u) return;   // waits for a WRONG of exec_boom_list.inc, then 10 tickets
  if (g_bj.off || !keymap_audit_get(o->key32, gh)) return;
  const uint32_t sh = (uint32_t)(gh[2] >> 32);
  const int counts = sh == 0xf378d3d0u;
  if (!counts && sh != 0x103c8dd0u && sh != 0x95fb86e5u && sh != 0xd7244eb2u && sh != 0xafb969c4u) return;
  if (!g_bj.f) {
    const char *c = getenv("XNATIVE_CONTROL"), *sl = c ? strrchr(c, '/') : NULL;
    char path[1024];
    if (!sl || (size_t)(sl - c) > sizeof path - 32u) { g_bj.off = 1u; return; }
    snprintf(path, sizeof path, "%.*s/boom_jobs.bin", (int)(sl - c), c);
    if (!(g_bj.f = fopen(path, "wb"))) { g_bj.off = 1u; return; }
    g_bj.left = g_xn_boom_jobs; g_bj.last = ticket;
  }
  const uint64_t ended = d->e ? execEnded(d->e) : 0ull;
  for (; g_bj.late_done < g_bj.nlate && g_bj.late[g_bj.late_done].ticket <= ended; g_bj.late_done++)
    bj_put(d->mem, g_bj.late[g_bj.late_done].kind, g_bj.late[g_bj.late_done].a, (uint32_t)g_bj.late[g_bj.late_done].ticket, g_bj.late[g_bj.late_done].va, g_bj.late[g_bj.late_done].bytes, NULL);
  if (ticket != g_bj.last) { g_bj.last = ticket; if (g_bj.left) g_bj.left--; }
  if (!g_bj.left) { if (g_bj.late_done == g_bj.nlate) bj_end(); return; }
  if (g_bj.bytes > 1500000000ull) { bj_end(); return; }
  const ExecStageData *sb = &b->compute;
  uint32_t j[16 + 10] = {0};
  if (!s->upload || sb->user_at > s->upload_bytes) return;
  const uint64_t avail = (s->upload_bytes - sb->user_at) / 4u, nu = avail < 16u ? avail : 16u;
  memcpy(j, (const uint8_t *)s->upload + sb->user_at, (size_t)nu * 4u);
  memcpy(j + 16, x->count, 12); j[19] = (x->flags & EXEC_DRAW_INDIRECT) != 0; memcpy(j + 20, &ticket, 8); memcpy(j + 22, &b->view_heap, 8); memcpy(j + 24, &b->sampler_heap, 8);
  Mem *m = d->mem;
  const uint32_t id = g_bj.jobs++;
  bj_put(m, 1u, sh, id, 0u, sizeof j, j);
  const uint64_t tab = execNbDescVa(b->view_heap, b->sampler_heap, j[5], 0u);
  uint32_t t[0x140 / 4];
  bj_read(m, tab, t, sizeof t);
  bj_put(m, 2u, id, 0u, tab, sizeof t, t);
  const uint64_t vh = b->view_heap, sm = b->sampler_heap;
#define BJ_VA(at) execNbCbGuestVa(t + (at) / 4u, vh, sm)
  if (!counts) {   // what an Emit job knows of its emitter before it starts: 14 the 12-byte rows, 15 the words of +c0, after the GPU has ended the ticket
    bj_late(ticket, 14u, 0u, BJ_VA(0x100), 4096u * 3u);
    bj_late(ticket, 15u, 0u, BJ_VA(0xc0), 4096u);
    return;
  }
  const uint64_t em = BJ_VA(0x60) + (uint64_t)j[6] * 0x58cu;
  uint32_t e[0x58c / 4];
  bj_read(m, em, e, sizeof e);
  bj_put(m, 3u, id, j[6], em, sizeof e, e);
  const uint32_t ns = e[0x220 / 4] < 64u ? e[0x220 / 4] : 64u;
  if (ns) bj_put(m, 4u, id, ns, BJ_VA(0x0) + (uint64_t)j[6] * 16u * 40u, ns * 40u, NULL);
  bj_put(m, 9u, id, 0u, BJ_VA(0x80), 4096u, NULL);
  if (ns) bj_late(ticket, 12u, j[6], BJ_VA(0x0) + (uint64_t)j[6] * 16u * 40u, ns * 40u);   // the descriptor's rows are 40 bytes
  bj_late(ticket, 13u, 0u, BJ_VA(0x80), 4096u);
  const uint64_t bind = execNbDescVa(vh, sm, j[8], 0u), tab2 = execNbDescVa(vh, sm, j[4], 0u);   // the shader clears the upper halves of both
  uint32_t vb[4], vr[4];
  bj_read(m, tab2 + 0xa0u, vb, sizeof vb);
  bj_read(m, tab2 + 0xac0u, vr, sizeof vr);
  const uint32_t nz = x->count[2] < 256u ? x->count[2] : 256u;
  for (uint32_t z = 0; z < nz; z++) {
    const uint64_t rv = BJ_VA(0x20) + (uint64_t)(j[7] + z) * 0xa4u;
    uint32_t r[0xa4 / 4];
    bj_read(m, rv, r, sizeof r);
    bj_put(m, 5u, id, z, rv, sizeof r, r);
    if (!r[12] || r[12] > 1000000u) continue;
    if (r[13] != UINT32_MAX) bj_put(m, 10u, id, z, execNbCbGuestVa(vb, vh, sm) + (uint64_t)r[13] * 48u, 512u * 48u, NULL);
    if (r[14] != UINT32_MAX) bj_put(m, 11u, id, z, execNbCbGuestVa(vr, vh, sm) + r[14], 1024u, NULL);
    for (uint32_t k = 0; k < 2u; k++) {   // the two buffers a mesh names: triangles, corners
      uint32_t v[4];
      bj_read(m, bind + (uint64_t)r[k] * 32u, v, sizeof v);
      const uint64_t at = execNbCbGuestVa(v, vh, sm), n = execNbCbBytes(v);
      bj_put(m, 8u, id, z * 2u + k, at, sizeof v, v);
      bj_put(m, 6u + k, id, z, at, bj_seen(at) ? 0u : n < (1u << 20) ? n : 1u << 20, NULL);
    }
  }
#undef BJ_VA
}
