// exec_rb_slots.h: per-ticket slots for the rows a shader wrote (UAV-dirty bits). Pure C (no Metal) so exec_metal.m and the unit tests
// share it.
// The device keeps EXEC_RB_SLOTS bitsets of EXEC_RB_SLOT_BYTES each (one bit per view row, the layout of the global d->uavDirty) beside
// the global one. A ticket takes a free slot (before its first op that may write an image, exec_rb_slot_op_needs; XNATIVE_RB_SLOT_LAZY=0:
// at begin) or NOSLOT (the global bitset); its MSC shaders' dynamic-row marks (uw[116]), its legacy shaders' env.tag slot marks and its
// completion-handler static-row OR go to that slot only (legacy shaders also mark the global bitset), and gfxEnded(T) drains it after T
// completed. So a slot's bits are exactly T's own UAV rows: gfx stamps them with tk_max[T] (execTicketArrivalHi), not the arrival counter
// now.
// Life of slot k (every call under the caller's lock; the bit words themselves are atomics):
// free (owner 0) --acquire(T)--> owned (owner T, done 0) --done(k, T)--> done (no shader of T runs any more)
// owned/done --drain(T) final chunk / release(T)--> free
// A done slot nobody drained (gfxEnded skipped its drain, or a drain never came) is reclaimed by an acquire that found no free slot: its
// bits are OR'd into the global bitset first, so none are lost, then it is reused. An owned (not done) slot is never reclaimed: its
// shaders may still be writing into it.
// EXEC_UP_NEG_DIRTY_SLOT_SHARED (unit tests only): every ticket gets slot 0 and every drain reports it as the ticket's own.
#ifndef XN_EXEC_RB_SLOTS_H
#define XN_EXEC_RB_SLOTS_H
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

enum { EXEC_RB_SLOTS = 64u, EXEC_RB_SLOT_BYTES = 32768u, EXEC_RB_SLOT_WORDS = EXEC_RB_SLOT_BYTES / 8u };
// 64 slots are 2 MiB; with 32, 10% of tickets found none in bursty frames. Slots are scanned by index, never held in a bitmask, so the
// count is not bounded by a mask width; MSC rows 1056..1056+EXEC_RB_SLOTS-1 are sized from it.
#define EXEC_RB_NOSLOT 0xffffffffu

typedef struct {
  uint64_t owner[EXEC_RB_SLOTS];   // ticket holding slot k (0 = free)
  uint8_t done[EXEC_RB_SLOTS];     // its GPU work finished (or was never submitted): no more writes into the slot
  int shared;                      // EXEC_UP_NEG_DIRTY_SLOT_SHARED (unit tests only)
  uint64_t acquired, noslot, reclaimed;
} ExecRbSlots;

static inline _Atomic uint64_t *exec_rb_slot_words(_Atomic uint64_t *base, uint32_t k) {
  return base + (size_t)k * EXEC_RB_SLOT_WORDS;
}
// OR slot k's bits into the global bitset (same layout, EXEC_RB_SLOT_WORDS words) and clear them.
static inline void exec_rb_slot_spill(_Atomic uint64_t *base, uint32_t k, _Atomic uint64_t *global) {
  _Atomic uint64_t *w = exec_rb_slot_words(base, k);
  for (uint32_t i = 0; i < EXEC_RB_SLOT_WORDS; i++) {
    if (!atomic_load_explicit(&w[i], memory_order_relaxed)) continue;
    const uint64_t v = atomic_exchange_explicit(&w[i], 0ull, memory_order_acq_rel);
    if (v && global) atomic_fetch_or_explicit(&global[i], v, memory_order_relaxed);
  }
}
static inline uint32_t exec_rb_slot_find(const ExecRbSlots *s, uint64_t ticket) {
  if (s->shared) return 0u;
  if (!ticket) return EXEC_RB_NOSLOT;
  for (uint32_t k = 0; k < EXEC_RB_SLOTS; k++) if (s->owner[k] == ticket) return k;
  return EXEC_RB_NOSLOT;
}
// Ticket `ticket` begins: its slot (an existing one if it already has one), or EXEC_RB_NOSLOT.
// *reclaimed (optional) = the slot index whose undrained bits were spilled to `global` to make room, else
// EXEC_RB_NOSLOT.
static inline uint32_t exec_rb_slot_acquire_ex(ExecRbSlots *s, _Atomic uint64_t *base, _Atomic uint64_t *global,
                                               uint64_t ticket, uint32_t *reclaimed) {
  if (reclaimed) *reclaimed = EXEC_RB_NOSLOT;
  if (!ticket) return EXEC_RB_NOSLOT;
  if (s->shared) { s->owner[0] = ticket; s->done[0] = 0; s->acquired++; return 0u; }
  uint32_t k = exec_rb_slot_find(s, ticket);
  if (k != EXEC_RB_NOSLOT) { s->done[k] = 0; return k; }
  uint32_t victim = EXEC_RB_NOSLOT;
  for (k = 0; k < EXEC_RB_SLOTS; k++) {
    if (!s->owner[k]) break;
    if (s->done[k] && (victim == EXEC_RB_NOSLOT || s->owner[k] < s->owner[victim])) victim = k;
  }
  if (k == EXEC_RB_SLOTS) {
    if (victim == EXEC_RB_NOSLOT) { s->noslot++; return EXEC_RB_NOSLOT; }
    exec_rb_slot_spill(base, victim, global);   // its rows go to the global drain: never lost
    s->reclaimed++;
    k = victim;
    if (reclaimed) *reclaimed = victim;
  }
  s->owner[k] = ticket; s->done[k] = 0; s->acquired++;
  return k;
}
static inline uint32_t exec_rb_slot_acquire(ExecRbSlots *s, _Atomic uint64_t *base, _Atomic uint64_t *global, uint64_t ticket) {
  return exec_rb_slot_acquire_ex(s, base, global, ticket, NULL);
}
// Ticket `ticket`'s GPU work completed (after its static-row OR into slot k), or it was never submitted.
static inline void exec_rb_slot_done(ExecRbSlots *s, uint32_t k, uint64_t ticket) {
  if (k < EXEC_RB_SLOTS && s->owner[k] == ticket) s->done[k] = 1;
}
// Drain up to `max` rows (1 <= row < view_rows) of ticket's slot; *noslot = 1 when it has none. The slot is freed
// on the final chunk (fewer than `max` rows returned). max == 0: release instead (bits spilled to `global`).
static inline uint32_t exec_rb_slot_drain(ExecRbSlots *s, _Atomic uint64_t *base, _Atomic uint64_t *global, uint64_t ticket,
                                          uint32_t *rows, uint32_t max, uint32_t view_rows, int *noslot) {
  const uint32_t k = exec_rb_slot_find(s, ticket);
  if (noslot) *noslot = (k == EXEC_RB_NOSLOT);
  if (k == EXEC_RB_NOSLOT) return 0;
  if (!rows || !max) {
    exec_rb_slot_spill(base, k, global);
    if (!s->shared) { s->owner[k] = 0; s->done[k] = 0; }
    return 0;
  }
  _Atomic uint64_t *w = exec_rb_slot_words(base, k);
  uint32_t out = 0;
  for (uint32_t i = 0; i < EXEC_RB_SLOT_WORDS && out < max; i++) {
    uint64_t v = atomic_load_explicit(&w[i], memory_order_relaxed);
    if (!v) continue;
    v = atomic_exchange_explicit(&w[i], 0ull, memory_order_acq_rel);
    while (v) {
      const unsigned bit = (unsigned)__builtin_ctzll(v);
      v &= v - 1ull;
      const uint32_t row = i * 64u + bit;
      if (!row || row >= view_rows) continue;
      if (out < max) rows[out++] = row;
      else atomic_fetch_or_explicit(&w[i], 1ull << bit, memory_order_relaxed);
    }
  }
  if (out < max && !s->shared) { s->owner[k] = 0; s->done[k] = 0; }
  return out;
}
// Does an op need its ticket's slot? Only a guest-shader op (draw / dispatch) whose program may write an image through a bindless /
// dynamic UAV row: store summary unknown (0 or no XN_STAGE_STORES_KNOWN, 1u) or with XN_STAGE_STORES_IMG (4u: image store or image
// atomic), or one with static UAV rows. Uploads, conversions, copies, clears, resolves, ordinary render-target passes and read-only /
// buffer-only shaders never mark a slot row.
static inline int exec_rb_slot_op_needs(int shader_op, uint32_t stage_stores, uint32_t static_uav_rows) {
  if (!shader_op) return 0;
  if (static_uav_rows) return 1;
  return !(stage_stores & 1u) || (stage_stores & 4u) != 0u;
}
#endif
