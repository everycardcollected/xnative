// exec_rp_keep.h: XNATIVE_RP_KEEP_OPEN, shared by exec_metal.m and test_rp_keep_open.c. Pure C, no Metal.
// render() leaves its MTL4RenderCommandEncoder open, so that the next compatible pass of the same ticket appends its draws to it, instead
// of storing every attachment and loading it back. The engine closes the kept encoder before anything else is encoded into the command
// buffer (work(), shut(), every other render encoder, every command-buffer level command, commit). This header decides (1) whether an
// encoder may be kept at all, (2) whether the next pass is attachment-compatible, and (3) whether the requests that a fresh encoder's
// first_render would turn into queue barriers are provably vacuous.
// K1 Kept: every attachment stores (Store), so the encoder ends as "first part, Store; next part, Load" would: nothing the next part
// writes can be dropped by a DontCare chosen for the first part's draws alone, and the next part's Load reads the tile contents.
// K2 Join: the next pass names the same attachments (handle, level, slice, read-only), the same size and layers, and loads every
// attachment (EXEC_LOAD, as passes_join_metal does). A Clear needs a new encoder. Rasterisation order orders the attachment accesses of
// the two parts.
// K3 Requests: a fresh encoder would wait geom_after / frag_after (first_render). Inside one pass Metal 4 orders earlier draws only by an
// intra-pass encoder barrier (a Fragment -> Geometry flush on a TBDR GPU, the cost this saves), and a consumer queue barrier does not
// order work within the pass (MTL4CommandEncoder.h). So:
// - a non-render producer (Dispatch, Blit, ResourceState, ...) or a ResourceState edge: close;
// - a render producer: vacuous only if (a) every render pass still dirty for a render consumer wrote nothing but its attachments (rs_unk
//   == 0: compiled store summaries known, no MEM / IMG / 1D stores), (b) the next part writes nothing but its attachments, and (c) every
//   barrier into {G, P} since the encoder opened was buffer-only, not aliasing, with a known, unaliased page range. Then RAW / WAW / WAR
//   on buffers is empty on both sides, and no texture transition was asked for.
// K4 Anything that is not a pass + LIST / BARRIER ops (work, a label, a query, a clear, timing / profiling, a commit, another queue's
// sync) closes the encoder first. The close reason is counted.
#ifndef XNATIVE_EXEC_RP_KEEP_H
#define XNATIVE_EXEC_RP_KEEP_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// Off by default; XNATIVE_RP_KEEP_OPEN=1 turns it on.
static inline int xn_rk_env_enabled(const char *env) {
  return (env && env[0]) ? (atoi(env) != 0 ? 1 : 0) : 0;
}

// For test_rp_keep_open --neg. Production builds leave XN_RK_NEG at 0: every branch folds away.
#ifndef XN_RK_NEG
#define XN_RK_NEG 0u
#endif
enum {
  XN_RK_NEG_JOIN = 1u,      // ignore an attachment mismatch
  XN_RK_NEG_NONRENDER = 2u, // ignore a non-render producer in the requests
  XN_RK_NEG_STORES = 4u,    // ignore stores (rs_unk / next_stores)
  XN_RK_NEG_BAR = 8u,       // ignore a non-buffer / aliased barrier
  XN_RK_NEG_STORE_OK = 16u, // keep an encoder whose attachments do not all store
  XN_RK_NEG_RO_WRITE = 32u, // ignore a write/read conflict against a DontCare RO attachment
};

enum {
  XN_RK_OK = 0,
  XN_RK_W_WORK,      // compute / blit work (incl. an `over` clamp, a 1D sync, a texture upgrade) or a jobs batch
  XN_RK_W_INCOMPAT,  // a different attachment set, size, layers or read-only state
  XN_RK_W_BAR,       // a request a fresh encoder would turn into a real barrier (K3)
  XN_RK_W_LABEL,     // a label op
  XN_RK_W_QUERY,     // a visibility query
  XN_RK_W_CLEAR,     // a Clear load action or a pending (deferred) clear
  XN_RK_W_COMMIT,    // ticket end (encode finalize, commit, abort)
  XN_RK_W_OTHER,     // timing / profiling / ordering modes, another queue's sync, a present, a 1D UAV sync, ...
  XN_RK_W_N
};

#define XN_RK_NATT 10u
#define XN_RK_MAX_DEFER_LABELS 16u
// Loads (caller's EXEC_LOAD / EXEC_CLEAR / anything else).
enum { XN_RK_LOAD = 0u, XN_RK_CLEAR = 1u, XN_RK_DONTCARE = 2u };

typedef struct {
  uint64_t lo, hi;
  uint8_t queue_only; // 1 = standalone queue WriteValueX (s->nops == 1), 0 = in-stream WriteBufferImmediate
  uint8_t pad[7];
} XnRkDeferLabel;

// One pass's attachments, as the join sees them (ExecPass: color[0..7], depth, stencil).
typedef struct {
  uint32_t tex[XN_RK_NATT];          // handle, 0 = none
  uint16_t level[XN_RK_NATT], slice[XN_RK_NATT];
  uint8_t ro[XN_RK_NATT], load[XN_RK_NATT], discard[XN_RK_NATT];
  uint8_t pad[2];
  uint32_t width, height, layers;
  // 10-bit attachment masks (bits 0..7 color, 8 depth, 9 stencil). On the open encoder (`k->sig`): `store_dc_mask` marks attachments kept
  // with storeAction=DontCare (read-only / non-written, !clear, !discard, !memoryless); `load_dc_mask` marks the subset whose loadAction
  // became DontCare too (untested & unwritten DS). On a candidate next pass (`next`): `write_mask` / `read_mask` mark attachments the
  // pass may write / test.
  uint16_t store_dc_mask, load_dc_mask;
  uint16_t write_mask, read_mask;
} XnRkPass;

typedef struct {
  uint64_t on, opened, kept, kept_draws, vacuous;
  uint64_t deferred_labels, deferred_label_flushes;
  uint64_t closed[XN_RK_W_N];
  uint64_t refused[XN_RK_W_N]; // an encoder render() did not keep, by the first reason
} XnRkStats;

typedef struct {
  uint8_t open;           // an encoder is kept (the engine holds it)
  uint8_t bar_nonbuf;     // K3(c) failed for a barrier noted since the encoder opened
  uint8_t rs_unk;         // K3(a): some render work still dirty for {G, P} may store outside its attachments (or unknown)
  uint8_t n_defer_labels; // non-clock EXEC_OP_LABEL writes deferred until rk_close()
  uint8_t label_bar;      // a barrier ordered a deferred label before render -> must flush before next pass
  uint8_t pad[3];
  XnRkPass sig;           // the kept encoder's last pass (all of its passes share the attachments)
  XnRkDeferLabel defer_labels[XN_RK_MAX_DEFER_LABELS];
  XnRkStats *st;
} XnRk;

static inline void xn_rk_init(XnRk *k, XnRkStats *st) {
  memset(k, 0, sizeof *k);
  k->rs_unk = 1u; // nothing is known about render work from before
  k->st = st;
}

// K2. open: the kept encoder's last pass; next: a pass to append. 0 or XN_RK_W_INCOMPAT / XN_RK_W_CLEAR.
static inline uint32_t xn_rk_join(const XnRkPass *open, const XnRkPass *next) {
  if (open->width != next->width || open->height != next->height || open->layers != next->layers) return XN_RK_W_INCOMPAT;
  uint32_t any = 0u, clear = 0u;
  for (uint32_t i = 0; i < XN_RK_NATT; i++) {
    if (open->tex[i] != next->tex[i] && !(XN_RK_NEG & XN_RK_NEG_JOIN)) return XN_RK_W_INCOMPAT;
    if (!open->tex[i]) continue;
    any = 1u;
    if (open->level[i] != next->level[i] || open->slice[i] != next->slice[i] || open->ro[i] != next->ro[i] ||
        open->discard[i]) return XN_RK_W_INCOMPAT;
    if (next->load[i] == XN_RK_CLEAR) clear = 1u;
    else if (next->load[i] != XN_RK_LOAD) return XN_RK_W_INCOMPAT;
  }
  if (!any) return XN_RK_W_INCOMPAT; // an attachment-less pass sizes itself from the descriptor alone
  if (clear) return XN_RK_W_CLEAR;
  // A kept encoder with storeAction=DontCare on attachment k cannot accept a pass that writes k, and one with loadAction=DontCare on k
  // cannot accept a pass that tests/reads or writes k.
  if (!(XN_RK_NEG & XN_RK_NEG_RO_WRITE)) {
    if ((open->store_dc_mask & next->write_mask) != 0u) return XN_RK_W_INCOMPAT;
    if ((open->load_dc_mask & (next->read_mask | next->write_mask)) != 0u) return XN_RK_W_INCOMPAT;
  }
  return XN_RK_OK;
}

// Per-attachment K1 store check with optional read-only / non-written depth-stencil relaxation. Returns 1 if attachment `att_idx` is
// compatible with keeping the encoder open (updating *store_dc_mask / *load_dc_mask when storeAction == DontCare), or 0 if it must
// refuse.
static inline int xn_rk_att_store_ok(int ro_relax, int store_is_store, int load_is_dont_care, int no_write,
                                     int is_clear, int discard_after, int memoryless, uint32_t att_idx,
                                     uint16_t *store_dc_mask, uint16_t *load_dc_mask) {
  if (store_is_store) return 1;
  if (!ro_relax) return 0;
  if (att_idx < 8u || att_idx >= XN_RK_NATT) return 0;
  if (!no_write || is_clear || discard_after || memoryless) return 0;
  const uint16_t bit = (uint16_t)(1u << att_idx);
  if (store_dc_mask) *store_dc_mask |= bit;
  if (load_is_dont_care && load_dc_mask) *load_dc_mask |= bit;
  return 1;
}

// K1: store_ok: every attachment of the encoder render() just encoded stores. flags_why: anything else that forbids
// keeping (a deferred tail, a query, timing / profiling, a 1D UAV sync, ...), as an XN_RK_W_* reason.
static inline uint32_t xn_rk_keepable(int on, int store_ok, uint32_t flags_why) {
  if (!on) return XN_RK_W_OTHER;
  if (flags_why) return flags_why;
  if (!store_ok && !(XN_RK_NEG & XN_RK_NEG_STORE_OK)) return XN_RK_W_INCOMPAT;
  return XN_RK_OK;
}

static inline void xn_rk_keep(XnRk *k, const XnRkPass *sig) {
  k->open = 1u;
  k->bar_nonbuf = 0u;
  k->n_defer_labels = 0u;
  k->label_bar = 0u;
  k->sig = *sig;
  if (k->st) k->st->opened++;
}
static inline void xn_rk_refused(XnRk *k, uint32_t why) {
  if (k->st && why < XN_RK_W_N) k->st->refused[why]++;
}
static inline void xn_rk_closed(XnRk *k, uint32_t why) {
  if (!k->open) return;
  if (k->n_defer_labels && k->st) k->st->deferred_label_flushes++;
  k->open = 0u;
  k->bar_nonbuf = 0u;
  k->n_defer_labels = 0u;
  k->label_bar = 0u;
  if (k->st) k->st->closed[why < XN_RK_W_N ? why : XN_RK_W_OTHER]++;
}

// Defer a non-clock EXEC_OP_LABEL [lo, hi) across an open kept render encoder. Returns 1 if recorded, 0 if queue full / invalid / not
// open (caller must close & emit immediately).
static inline int xn_rk_defer_label(XnRk *k, uint64_t lo, uint64_t hi, int queue_only) {
  if (!k->open || hi <= lo || k->n_defer_labels >= XN_RK_MAX_DEFER_LABELS) return 0;
  XnRkDeferLabel *dl = &k->defer_labels[k->n_defer_labels++];
  dl->lo = lo;
  dl->hi = hi;
  dl->queue_only = queue_only ? 1u : 0u;
  if (k->st) k->st->deferred_labels++;
  return 1;
}

// Does appending the next pass conflict with a deferred non-clock label? Yes on:
// - `label_bar`: an intervening COPY/overlapping/non-buffer barrier into {G, P} ordered a deferred label before render
// - `next_stores`: the next pass may store outside its attachments (WAW against the label's VA)
// - overlap between a deferred label [lo, hi) and a listed buffer read of the next pass (args_va, count_va, index_va, exact reads)
// - an in-stream (non-queue_only) label when `next_buf_r_all != 0` (a shader could read the WriteBufferImmediate target)
static inline int xn_rk_label_conflict(const XnRk *k, int next_stores, int next_buf_r_all,
                                       const uint64_t (*next_br)[2], uint32_t n_next_br) {
  if (!k->open || !k->n_defer_labels) return 0;
  if (k->label_bar || next_stores) return 1;
  for (uint32_t i = 0u; i < k->n_defer_labels; i++) {
    const XnRkDeferLabel *dl = &k->defer_labels[i];
    if (!dl->queue_only && next_buf_r_all) return 1;
    for (uint32_t j = 0u; j < n_next_br; j++) {
      if (next_br[j][0] < dl->hi && dl->lo < next_br[j][1]) return 1;
    }
  }
  return 0;
}

// K3(c): a guest barrier. into_render: before & {G, P}. buffer_only: EXEC_BARRIER_BUFFER_ONLY without NEEDS_ALIAS /
// EXPLICIT_ALIAS. range_ok: the page range is known (non-empty) and no page of it is mapped at another VA / unbacked.
static inline void xn_rk_note_barrier_ex(XnRk *k, int into_render, int buffer_only, int range_ok,
                                         int after_copy, uint64_t bar_lo, uint64_t bar_hi) {
  if (!k->open || !into_render) return;
  if (!buffer_only || !range_ok) k->bar_nonbuf = 1u;
  if (k->n_defer_labels > 0u) {
    if (after_copy || !buffer_only || !range_ok || bar_hi <= bar_lo) {
      k->label_bar = 1u;
    } else {
      for (uint32_t i = 0u; i < k->n_defer_labels; i++) {
        if (bar_lo < k->defer_labels[i].hi && k->defer_labels[i].lo < bar_hi) {
          k->label_bar = 1u;
          break;
        }
      }
    }
  }
}

// K3(a), called by every first_render before it adds its own producer bits: render_clean = no render stage is dirty
// for a Geometry or a Fragment consumer (all earlier render work was waited with full visibility).
static inline void xn_rk_render_open(XnRk *k, int render_clean) { if (render_clean) k->rs_unk = 0u; }
// The new render work's stores (1: may store outside its attachments, or unknown; our own encoders pass 1).
static inline void xn_rk_render_stores(XnRk *k, int stores) { if (stores) k->rs_unk = 1u; }
// Render producer bits became dirty from a source no pass describes (ticket start, queue state swap, cross-queue).
static inline void xn_rk_render_unknown(XnRk *k) { k->rs_unk = 1u; }

// K3. geom_after / frag_after: what first_render would wait for (the requests masked by the dirty stages).
// render: the render producer stage bits. next_stores: the next part may store outside its attachments.
static inline uint32_t xn_rk_requests(const XnRk *k, uint64_t geom_after, uint64_t frag_after, uint64_t render,
                                      int need_rs, int next_stores) {
  if (k->label_bar) return XN_RK_W_LABEL;
  if (need_rs) return XN_RK_W_BAR;
  if (k->bar_nonbuf && !(XN_RK_NEG & XN_RK_NEG_BAR)) return XN_RK_W_BAR;
  const uint64_t r = geom_after | frag_after;
  if (!r) return XN_RK_OK;
  if ((r & ~render) && !(XN_RK_NEG & XN_RK_NEG_NONRENDER)) return XN_RK_W_BAR; // a Dispatch / Blit / RS producer
  if ((k->rs_unk || next_stores) && !(XN_RK_NEG & XN_RK_NEG_STORES)) return XN_RK_W_BAR;
  return XN_RK_OK;
}

// The whole continue decision (K2 then K3). On success the caller appends; counts kept / vacuous.
static inline uint32_t xn_rk_continue(XnRk *k, const XnRkPass *next, uint64_t geom_after, uint64_t frag_after,
                                      uint64_t render, int need_rs, int next_stores) {
  if (!k->open) return XN_RK_W_OTHER;
  uint32_t why = xn_rk_join(&k->sig, next);
  if (why) return why;
  why = xn_rk_requests(k, geom_after, frag_after, render, need_rs, next_stores);
  if (why) return why;
  if (k->st) {
    k->st->kept++;
    if (geom_after | frag_after) k->st->vacuous++;
  }
  const uint16_t keep_sdc = k->sig.store_dc_mask, keep_ldc = k->sig.load_dc_mask;
  k->sig = *next;
  k->sig.store_dc_mask = keep_sdc;
  k->sig.load_dc_mask = keep_ldc;
  return XN_RK_OK;
}

#ifdef __cplusplus
}
#endif
#endif
