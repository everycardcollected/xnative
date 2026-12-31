// Part of exec_metal.m, always on. Every compute job of the second queue and every particle job leaves a line in a ring when it is
// encoded; nothing is read or printed until the first ticket the GPU really stopped in. Then its sizes, live counts and emitter records
// are read on the processor and the wild ones named (xn_hang_names.h). Tickets that only went down with it (InnocentVictim,
// SubmissionsIgnored) don't count. `set HANG_NAMES N`: the same lines for the next N good tickets with InitFrameCompute, to see what is
// usual.
#include "xn_hang_names.h"
uint32_t g_xn_hang_names;
static HnJob *_Atomic g_hn;
static uint32_t g_hn_at;                  // encoding thread
static _Atomic uint64_t g_hn_init;        // the last ticket with InitFrameCompute
static void hn_note(const ExecStream *s, const ExecDispatch *x, const ExecObject *o, const ExecBind *b, uint64_t ticket, uint32_t op, int ind, uint32_t list) {
  HnJob *r = atomic_load_explicit(&g_hn, memory_order_relaxed);
  if (!r) { if (!(r = calloc(HN_RING, sizeof *r))) return; atomic_store_explicit(&g_hn, r, memory_order_release); }
  HnJob *j = &r[g_hn_at++ & (HN_RING - 1u)];
  atomic_store_explicit(&j->ticket, 0ull, memory_order_relaxed); atomic_thread_fence(memory_order_release);
  j->view_heap = b ? b->view_heap : 0ull; j->sampler_heap = b ? b->sampler_heap : 0ull; j->args = ind ? x->args_va : 0ull;
  j->key = o->key32; j->pipe = x->pipeline; j->op = op; j->count[0] = x->count[0]; j->count[1] = x->count[1]; j->count[2] = x->count[2]; j->list = list; j->part = o->part; j->ind = (uint8_t)ind;
  uint32_t n = b ? b->compute.user_words : 0u; if (n > HN_WORDS) n = HN_WORDS;
  if (!b || !s->upload || b->compute.user_at + (uint64_t)n * 4u > s->upload_bytes) n = 0u;
  if (n) memcpy(j->user, (const uint8_t *)s->upload + b->compute.user_at, n * 4u);
  if (n < HN_WORDS) memset(j->user + n, 0, (HN_WORDS - n) * 4u);
  atomic_store_explicit(&j->ticket, ticket, memory_order_release);
  if (o->part == 1u) atomic_store_explicit(&g_hn_init, ticket, memory_order_relaxed);
}
static int hn_read(void *m, uint64_t va, void *out, uint64_t bytes) { return ml_read(m, va, out, bytes); }
// A ticket has ended; why: its error, or NULL. Any thread.
static void hn_ended(Mem *m, uint64_t ticket, const char *why) {
  static _Atomic uint32_t said; static _Atomic uint64_t shown;
  HnJob *const r = atomic_load_explicit(&g_hn, memory_order_acquire);
  if (why) {
    if (strstr(why, "InnocentVictim") || strstr(why, "SubmissionsIgnored") || atomic_exchange_explicit(&said, 1u, memory_order_acq_rel)) return;
    fprintf(stderr, "[HANG_NAMES] the first ticket the GPU stopped in is %" PRIu64 "\n", ticket);
    if (r) hnSay(stderr, r, ticket, hn_read, m);
    return;
  }
  if (__builtin_expect(!__atomic_load_n(&g_xn_hang_names, __ATOMIC_RELAXED), 1) || !r || atomic_load_explicit(&g_hn_init, memory_order_relaxed) < ticket) return;
  int has = 0; for (uint32_t i = 0; i < HN_RING && !has; i++) has = atomic_load_explicit(&r[i].ticket, memory_order_acquire) == ticket && r[i].part == 1u;
  if (!has || atomic_exchange(&shown, ticket) == ticket) return;
  __atomic_sub_fetch(&g_xn_hang_names, 1u, __ATOMIC_RELAXED);
  hnSay(stderr, r, ticket, hn_read, m);
}
