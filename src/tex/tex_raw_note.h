// The note "claimed parts have ranges that were written by address" (tex_store.c: raw_ranges), so that a tidy with nothing to do costs no
// lock. Set by whoever enters ranges, taken by whoever tidies, on any thread.
#pragma once
#include <stdatomic.h>
#include <stdint.h>

// enter(ctx) puts the ranges in. The note is set again behind it: a tidy in between has taken the first one and may have found nothing yet.
static inline void texRawNoteEnter(_Atomic uint32_t *note, void (*enter)(void *ctx), void *ctx) {
  atomic_store_explicit(note, 1, memory_order_release);
  enter(ctx);
  atomic_store_explicit(note, 1, memory_order_release);
}
// tidy(ctx) returns how many parts still have ranges.
static inline void texRawNoteTidy(_Atomic uint32_t *note, uint32_t (*tidy)(void *ctx), void *ctx) {
  if (atomic_exchange_explicit(note, 0, memory_order_acq_rel) && tidy(ctx)) atomic_store_explicit(note, 1, memory_order_release);
}
