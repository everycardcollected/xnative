// exec.c: queues, holds, tickets, fences, lifetimes. Pure C over exec_dev.h: the device encodes, this decides when and in what order.
// Locks: `lock` guards everything here; no callback and no device call is made under it. exec's thread runs items; Metal's thread (or
// whoever `post`s it) runs execFinish: ended tickets in order, then what waits for them.
#include "exec_dev.h"
#include "exec_batch_idle.h"
#include "exec_exit_drain.h"
#include "exec_ind_plan.h"
#include "exec_maps_hold.h"      // ExecMapsFoldStats, execMapsEpochBound
#include "exec_upload.h"
#include "xn_conv_index.h"
#include "xn_tk_pages.h"
#include "xn_gone_order.h"
#include "xn_retire.h"
#include "xn_pub_tex.h"
#include "mem.h"
#include "xn_observer_hub.h"
#include "xn_pass_prof_obs.h"
#include "xn_prof.h"
#include "xn_waketrace.h"
#include "xn_prod_defaults.h"
#include "xn_mc2rec.h"
#include "xn_rawpages.h"
#include "xn_h.h"
#include "xn_stream_pace.h"
#include "xn_pool_view.h"
#include "xn_alarm.h"
#include <errno.h>
#include <mach/mach.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "xn_texmem_parts.h"
#include "xn_hunt.h"
#include "xn_lockmeter.h"
#include "xn_heavy.h"
int execHeavyAnyFacts(void) { return xnHeavyAnyFacts(); }   // for exec_form_facts.inc
#include "exec_rt_late.h"
// Exec.lock is watched under every function of this file; its other mutexes go straight through.
#define pthread_mutex_lock(m) xnLockExecTake((m), __func__)
#define pthread_mutex_unlock(m) xnLockExecDrop(m)
#define pthread_mutex_trylock(m) xnLockExecTry((m), __func__)
#define pthread_cond_wait(c, m) ({ pthread_mutex_t *lm_ = (m); xnLockExecPause(lm_); const int lr_ = pthread_cond_wait((c), lm_); xnLockExecBack(lm_, __func__); lr_; })
#define pthread_cond_timedwait_relative_np(c, m, t) ({ pthread_mutex_t *lm_ = (m); xnLockExecPause(lm_); const int lr_ = pthread_cond_timedwait_relative_np((c), lm_, (t)); xnLockExecBack(lm_, __func__); lr_; })
__attribute__((weak)) uint32_t xnTexmemParts(void) { return XN_TEXMEM_PARTS; }   // the strong one: src/app/xn_config.c
enum { QUEUES = 16, MAPS = QUEUES - 1, MAINT = QUEUES, CHUNK = 4096 };       // MAPS (15): page maps/unmaps; MAINT (16): maintenance converts/signals/reads
_Static_assert(MAPS == EXEC_MAPS_QUEUE && MAINT == EXEC_MAINT_QUEUE, "Exec reserved queue slot parity");
enum { SUBMIT, SIGNAL, WAIT, WAIT_LABEL, PRESENT, PRESENT2, CONVERT, READ, FAIL_PRODUCER, RESET_QUEUE };
_Static_assert(SUBMIT == EXEC_Q_SUBMIT && SIGNAL == EXEC_Q_SIGNAL && WAIT == EXEC_Q_WAIT &&
               WAIT_LABEL == EXEC_Q_WAIT_LABEL && PRESENT == EXEC_Q_PRESENT &&
               PRESENT2 == EXEC_Q_PRESENT2 && CONVERT == EXEC_Q_CONVERT, "ExecQueuedKind must match Item.kind");
// less: ev without what only uploads into levels that no running shader can see asked for (up_scoped_req_ex, XNATIVE_MEMGATE=1; else the
// same). For counting only: nothing waits by it. It goes wherever ev goes, so what others inherit is known too. Never too low; may be above ev.
typedef struct { uint64_t ev[EXEC_HW_QUEUES], less[EXEC_HW_QUEUES]; } HwSync;
static inline void hwsync_merge(HwSync *dst, const HwSync *src) {
  for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++)
    { if (src->ev[h] > dst->ev[h]) dst->ev[h] = src->ev[h]; if (src->less[h] > dst->less[h]) dst->less[h] = src->less[h]; }
}
static inline void hwsync_set(HwSync *dst, uint32_t hw, uint64_t t) {
  if (hw < EXEC_HW_QUEUES && t > dst->ev[hw]) dst->ev[hw] = t;
  if (hw < EXEC_HW_QUEUES && t > dst->less[hw]) dst->less[hw] = t;
}
typedef struct { uint64_t lo, hi, reset_seq; } FailSpan;
typedef struct Note { struct Note *next; uint64_t value; void (*fn)(void *); ExecFenceNotifyExFn fn_ex; void *ctx; } Note;
struct ExecFence {
  struct ExecFence *next; Exec *e; uint64_t *cell, committed, ticket, cpu_seq, reset_seq;
  uint32_t by, pending; int signalled; HwSync sync; Note *notes;
  FailSpan *fail_spans; uint32_t nfail_spans, cap_fail_spans;
  // Waiters are counted exactly, under e->lock, so that SIGNALs can be coalesced.
  uint32_t queued_waits;   // guarded by e->lock: queued WAIT items naming this fence
  uint32_t waits_on[EXEC_HW_QUEUES + 1];   // the same by hardware queue (wait_slot), for [TICK_F]
  uint32_t in_open_batch;  // guarded by e->lock (atomic release/acquire): coalesced SIGNALs in open TicketBatch
  uint32_t poll_flush;     // atomic: set under e->lock on poll while in_open_batch > 0; cleared when in_open_batch -> 0
};  // committed: what the latest committed signal stores; ticket: behind which; pending: signals not stored yet
// MAINT conversion failure scopes:
// - FENCE (unowned execConvert/execConvertAsync): each live unowned MAINT SIGNAL consumes the oldest outstanding unowned FENCE failure
//   with seq <= its cutoff (one failure per signal).
// - OWNED (execConvertMaintOwned): failure is consumed only by the execSignalMaintOwned that names it.
// - UPLOAD / SYNC: signalless CPU->GPU uploads and synchronous conversions (never fail any fence).
// - BACKGROUND: signalless GPU->CPU writebacks (never fail any fence nor any title SUBMIT).
// Every non-BACKGROUND failure invalidates exactly the one title SUBMIT whose put-order window covers it.
enum { CONV_SCOPE_MAINT_FENCE = 0, CONV_SCOPE_UPLOAD = 1, CONV_SCOPE_SYNC = 2, CONV_SCOPE_OWNED = 3, CONV_SCOPE_BACKGROUND = 4 };
enum { EXEC_RW_SLOTS = 64u };   // raw-write spans per ticket; covers 42+ RT BUILD_AS ops
enum { EXEC_LBL_SLOTS = 64u };  // exact single-page label write points per ticket (lbl_note)
typedef struct Item {
  struct Item *next; uint64_t arrival, number, sum, pulse_ticket, maint_seq, need_maint_seq, maint_lo, own_lo, own_hi, conv_tag; uint32_t kind, queue; uint8_t conv_scope, owned_sig, maint_upload_failed, revive_prio; int held, met, pulsed, ahead, failed; HwSync pulse_sync; // met: a label wait, when last looked at
  ExecHDst *coh_hdst; // a memory check probe's ring offsets (one per job, xn_h.h), in its jobs block (freed with i->jobs)
  // A producer-scoped fault readback (execConvertSyncScoped): the coherence's write epoch, and where the exec thread reports (under
  // e->lock, before *done) that the scoped HW2 lane ran it.
  uint64_t rb_epoch; uint8_t rb_req, rb_all_conv; int *rb_used;   // rb_all_conv: EXEC_RB_ALIAS_VA
  // An execConvertMaintUpload item (parts the title's CPU wrote: tex_store's PartState::Cpu). 0 for execConvertMaintUploadGpuEnded
  // (re-uploads after GPU raw writes), revive uploads, and any boosted / split item.
  uint8_t cpu_authored;
  // DirectStorage early RO upload (execConvertMaintEarlyRo); its HW2 ticket does not go into MAINT.sync.ev[2] at once.
  uint8_t ds_early;
  // Put-time coalescing capacity, total bytes, and row-publication epoch snapshot for MAINT upload items.
  uint32_t jobs_cap; uint64_t jobs_bytes, row_pub_seq;
  // VA map-fence deferral state when map_acquire sees an existing slot.busy holder.
  uint32_t resume_op, map_defer_end; uint64_t resume_ticket;
  uint8_t map_busy_wait, map_fence_held, map_resumed;
  uint8_t rt_late, rl_why, rl_all;   // RT_LATE: XN_RL_HELD / FREE; what ended the hold; the first part was published to all queues
  // XNATIVE_SPLICE_MEMO (revive_conflict_locked): a revive upload's answer so far, under e->lock. sc_state 0: queues before sc_q, and
  // sc_q's items with arrival < sc_from, are proven clear; 1: clear; 2: blocked by sc_blk (still queued, sc_blocks set on it). Valid
  // while sc_gen == e->splice_gen; what is proven clear only while sc_tab == e->splice_tab, by the GPU's page table.
  uint8_t sc_state, sc_blocks, sc_kept; uint32_t sc_q, sc_gen, sc_tab; uint64_t sc_from; struct Item *sc_blk;   // sc_kept: counted in uploads_kept
  // conv_box: the pages (as addresses) and the textures (bx_tlo > bx_thi: none) that a CONVERT's jobs touch, lowest to highest. Right while bx_n == n.
  uint64_t bx_lo, bx_hi; uint32_t bx_tlo, bx_thi, bx_n;
  uint64_t bx_pages[4], bx_tex[2];   // with them, CHOOSE_FAST: a bit for every page and for every texture of the jobs. Items without a common bit share nothing
  // at: what points at this item in its queue (the item before it, or the queue's head), so a split needs no walk to its place. up_listed: its jobs
  // are in up_nodes; up_wb: a job to the title is among them. boost_was: the walk's answer, while it is compared with the lists'. All under e->lock.
  struct Item **at; uint8_t up_listed, up_wb; uint32_t boost_was;
  uint64_t leap_at; uint32_t leap_q;   // map_leap_blocked_locked: what the last answer 1 was about (arrival, 0 = none; its queue)
  // CLOCK_UPTIME_RAW ns when the caller queued this item (put_ex).
  uint64_t submit_ns;

  union { ExecStream *stream; struct { ExecFence *fence; uint64_t value, cpu_seq, reset_seq; }; struct { uint64_t va, at_least, mask; uint32_t word; ExecCmp cmp; };
          struct { ExecHandle image; int32_t src[4]; uint32_t interval; uint64_t token; };
          struct { ExecHandle plane0, plane1; uint64_t frame_no; uint32_t p2_flags; };
          struct { ExecConvert *jobs; uint32_t n; uint64_t *done; ExecConvertCommitFn on_commit; void *on_commit_ctx; void *queued_by; };
          struct { ExecHandle texture; uint32_t level, slice, plane, region[6]; void *out; size_t bytes; int *answer; };
          struct { ExecLabel *fail_labels; uint32_t nfail_labels; }; };
} Item;
// One queued upload item that execBoostMaintUploadForTex may move, in the list of one of its textures (ExecObject.up_first .. up_last, oldest first).
typedef struct { Item *it; uint32_t n, seen, prev, next; } UpNode;   // n: the item's jobs for that texture. seen: up_lists_verify_locked's
typedef struct { Item *head, **tail; uint64_t submitted, ticket; uint32_t hw_class; int need_sync_barrier, producer_failed, dep_failed, dep_signaled; HwSync sync; } Queue;  // ticket: the last one this queue's order hangs on
typedef struct Due { struct Due *next; uint64_t ticket, value, token, cpu_seq, reset_seq; ExecFence *fence; uint32_t queue, slot; int show, failed; } Due;  // a signal or present behind a ticket
typedef struct { uint64_t value; uint32_t bytes; } LabelFail;
typedef struct Label { struct Label *next; uint64_t va, value, ticket; uint32_t bytes, clock; LabelFail *fails; uint32_t nfails, cap_fails; HwSync sync; } Label;
typedef struct { Item *it; ExecStream *s; } BatchSub;
typedef struct { Item *it; int failed; uint64_t prev_ticket; } BatchConv;
enum { EXEC_BATCH_MAX_SIGNALS = 64u };
typedef struct {
  ExecFence *fence;
  uint64_t value, cpu_seq, reset_seq, arrival;
  uint32_t queue, sub_idx;
} BatchSignal;
typedef struct {
  int open, sealed, touched_maint, touched_pub, touched_rt, has_conv_readback, only_revive_uploads, only_ds_early;
  int up_maint;   // a scoped MAINT upload that overtakes in-flight HW1/HW2 work is in it: no guest SUBMIT joins it
  uint32_t hw;
  HwSync wait_sync;
  uint64_t ticket, upload_bytes, revive_wait_start_ns, open_start_ns;
  uint32_t queues_mask, items, ops, draws, conv_jobs, clock_labels, time_slots;
  BatchSub *subs; uint32_t nsubs, cap_subs;
  BatchConv *convs; uint32_t nconvs, cap_convs;
  ExecLabel *labels; uint32_t nlabels, cap_labels;
  BatchSignal signals[EXEC_BATCH_MAX_SIGNALS]; uint32_t nsignals;
  uint32_t fence_why;   // XN_TK_*, for the next flush with FLUSH_FENCE_SIG; 0: XN_TK_ORDER
} TicketBatch;
typedef struct { uint64_t va, bytes, ticket, tag; ExecHandle texture, root; uint8_t to_title; } ExecConvVa;
enum { CONV_IDX_ON, CONV_IDX_CHECK, CONV_IDX_OFF };
// A guest thread blocked in wait_tex_upload (on its stack, linked under e->lock) and the texture it waits for. hit: an upload of tex was
// dequeued and its ticket is not committed yet, so committing it now unblocks the thread.
typedef struct TexWaiter { struct TexWaiter *next; ExecHandle tex; int hit; } TexWaiter;
enum { LABELS = 4096 };
typedef enum {
  FLUSH_DRY = 0,
  FLUSH_HW_SWITCH,
  FLUSH_CROSS_WAIT,
  FLUSH_FENCE_SIG,
  FLUSH_SMALL_UP,
  FLUSH_IDLE_RUNWAY,
  FLUSH_MAP_SYNC,
  FLUSH_PRESENT,
  FLUSH_CAPS,
  FLUSH_OTHER,
  // The three upload flush sites; added at the end so that earlier indices stay. FLUSH_SMALL_UP labels only the pre-upload CONVERT flush
  // whose upload is below the HW2 floor (up_small_under).
  FLUSH_UP_ISO,    // a guest SUBMIT met an open batch holding an isolated scoped upload (b->up_maint), any size
  FLUSH_UP_SYNC,   // post-upload flush of a small HW0 upload: a CPU waiter (i->done), revive waiters, !jok, force_flush
  FLUSH_UP_DRY,    // the exec thread ran dry holding an upload-only HW0 batch
  FLUSH_REASON_N
} FlushReason;
_Static_assert(FLUSH_FENCE_SIG == XN_TK_ORDER && FLUSH_OTHER == 9 && FLUSH_REASON_N == XN_TK_SAME && EXEC_HW_QUEUES == 3, "xn_ticket_count.h");
// [BATCH_DRY_WAKE_F]: one 3D frame in which lists waited for a sleeping exec thread. [3]: main, compute, copy queue.
enum { DRY_RING = 65536u, DRY_LINE = 16u };
typedef struct {
  uint64_t f3d;        // xnProf3dFrame at the wake, as in [START_SPLIT_F]
  uint64_t union_ns;   // a main or compute list waited: time both waited counts once
  uint64_t lists[3], sum_ns[3], held_ns[3], max_ns[3];   // lists; their waits added up; time any waited; the longest wait
} DryFrame;
enum { PUB_FROM = 8 };
// Lazy SIGNAL coalescing. A checked build keeps exact boundaries between touched streams.
#ifdef EXEC_CHECKED
enum { FENCE_SIGNAL_COALESCE = 0 };
#else
enum { FENCE_SIGNAL_COALESCE = 1 };
#endif
struct Exec {
  void (*left_fn)(void *, const ExecConvert *); void *left_ctx;   // execSetLeftOut
  ExecConfig c; ExecDev dev; Mem *mem; pthread_t thread; pthread_mutex_t lock, submit_gate_mu; pthread_cond_t work, moved;   // work: exec's thread; moved: everyone who waits for progress; submit_gate_mu: leaf below lock
  uint64_t last_bind_arrival, last_bind_ticket;
  Queue queue[QUEUES + 1]; Item *maint_tail_item; uint64_t arrivals, news, running_arrival, draw_arrival, shader_ticket, non_read_queued, maint_conv_seq, maint_title_put_seq, maint_batch_hi, conv_tag_next, last_revive_barrier_arrival; uint32_t maint_revive_queued, revive_waiters, maint_norm_upload_queued, drain_waiters, map_busy_waits, map_taken; int sleeping, busy, quit, dead, submit_halted, finishing, again, gate, max_barriers, timed_can_opt;
  // maint_conv_unsorted (under e->lock): MAINT's nonzero maint_seq CONVERTs may be out of list order (set by a gated `ahead` CONVERT
  // insert that is not at the tail, or by execGate promoting ahead items over a non-empty rest). While clear they are non-decreasing in
  // list order, so min_maint_conv_seq_locked returns the first one (O(1) amortised); a full scan that observes sorted order clears it.
  // maint_min_fast / maint_min_slow: counts.
  uint8_t maint_conv_unsorted; uint64_t maint_min_fast, maint_min_slow;
  uint64_t *maint_sig_fails; uint32_t nmaint_sig_fails, cap_maint_sig_fails;       // unowned FENCE-scope failures
  uint64_t *maint_owned_fails; uint32_t nmaint_owned_fails, cap_maint_owned_fails; // OWNED-scope failures
  uint64_t *maint_upload_fails; uint32_t nmaint_upload_fails, cap_maint_upload_fails; // title-relevant failures
  uint32_t worker_mach; uint64_t worker_cpu_final_ns, pass_prof_gen;
  uint32_t batch_depth, title_queues, n_hw, open_hw; int open_barrier, open_used_map_q, open_pub_global, open_rt, prev_serial_only; HwSync open_wait, hw_committed, pub_sync, rt_sync; uint64_t edit_sync_ticket;
  uint64_t committed, open_ticket, ended, ended_ok, pub_ticket, fail_ticket, retire_hold, due_calls, exit_gate_ticket, exit_vetoed_ticket, exit_skipped; uint8_t state[EXEC_FLIGHT], failed[EXEC_FLIGHT]; char text[1024];
  TicketBatch batch;
  Due *due, **due_tail; XnRetire retire; ExecFence *fences; Label *labels[LABELS];
  Gone *parked, **parked_tail; uint32_t nparked; uint64_t park_ticket;   // reclaims past the fast schedule
  ExecConvVa *conv_vas; uint32_t nconv_vas, cap_conv_vas;
  // The same conversions, found by texture and by bytes (xn_conv_index.h). CHECK (XNATIVE_MEMGATE=2, tests): the walk's answer beside it, any
  // difference aborts. OFF: tests only.
  XnConvIndex conv_idx; int conv_idx_mode;
  // Producer-scoped readbacks (under e->lock). tk_lo[t % EXEC_FLIGHT]: a lower bound on the arrival of every item encoded into ticket t
  // (0: none known, every scoped readback waits on t); tk_hw: 1 + its HW queue once submitted (0: not submitted). rb_open_lo: the least
  // arrival dequeued since the last commit (UINT64_MAX: none).
  uint64_t rb_open_lo; uint64_t tk_lo[EXEC_FLIGHT]; uint8_t tk_hw[EXEC_FLIGHT];
  // tk_shd[t % EXEC_FLIGHT]: ticket t encoded a PASS, DISPATCH or LIST op (a guest shader that may write any bindless UAV view row).
  // rb_open_shd: such an op was handed to dev.ops since the last commit (atomic). A UAV-writable readback is scoped (waits every
  // in-flight tk_shd ticket), not a fallback.
  uint8_t tk_shd[EXEC_FLIGHT]; int rb_open_shd;
  // tk_texw[t % EXEC_FLIGHT]: ticket t may write a texture through a bindless UAV view row, i.e. it encoded a program whose compiled
  // store summary is unknown or has XN_STAGE_STORES_IMG (image store / image atomic), or a nested LIST. Stamped at commit like tk_shd
  // (rb_open_texw: the open ticket's, atomic). Dispatches by store summary, passes by their draws' store summaries (attachments, clears
  // and copies stamp last_used_ticket, which rb_scoped_req waits on separately).
  uint8_t tk_texw[EXEC_FLIGHT]; int rb_open_texw;
  // tk_hi[t % EXEC_FLIGHT]: the arrival counter at t's commit, an upper bound on the arrival of every item encoded into t (each was put,
  // so counted, before it was dequeued and encoded, which precedes ++committed).
  // dq_hi: the max arrival ever dequeued for encoding (rb_note_locked; monotonic). tk_max[t % EXEC_FLIGHT]: max(dq_hi, running_arrival)
  // at t's commit, an upper bound on the arrival of every item encoded into t (each was dequeued through rb_note_locked before
  // ++committed) that excludes items only put (queued ahead) by then; tk_hi when nothing was noted since the last commit and nothing is
  // running (completeness unknown: never looser).
  uint64_t tk_hi[EXEC_FLIGHT];
  uint64_t dq_hi; uint64_t tk_max[EXEC_FLIGHT];
  // tk_max_run = max tk_max[t] over every committed ticket (monotonic; under e->lock). A global uavDirty bit can only come from a
  // committed ticket, so this bounds the arrival of every item that set one.
  uint64_t tk_max_run;
  // flush_waiters: execWaitAllCommitted callers (under e->lock): the exec loop closes its open batch instead of
  // lingering or sleeping in it.
  uint32_t flush_waiters;
  ExecRbStats rb; int rb_reported;   // rb: relaxed atomics; rb_reported: atomic
  // up_batch_on: XNATIVE_UPLOAD_BATCH (default 1). up / ub: relaxed atomics, reported once with [RB_SCOPED] (up_reported: atomic). ub_*:
  // the exec thread's scratch for one coalesced t_jobs call (items, their jobs back to back, each item's end, per-item failure).
  int up_batch_on, up_reported; ExecUpStats up; ExecUpBatchStats ub;
  // revive_coal_cap: XNATIVE_REVIVE_COAL_CAP; revive_coal_jobs: jobs coalesced.
  uint32_t revive_coal_cap; uint64_t revive_coal_jobs;
  // Every blocked wait_tex_upload caller, under e->lock (ntex_waiters == revive_waiters unless a waiter without a target exists).
  // tex_waiters_dirty: a conversion was stamped or dropped since the hits were last checked. up_wait_*: relaxed counts for [UP_WAITER]:
  // uploads joined to a call / batches kept open while a thread waits for a texture not in them yet, and flushes made for a waiter.
  TexWaiter *tex_waiters; uint32_t ntex_waiters; int tex_waiters_dirty;
  uint64_t up_wait_joined, up_wait_kept, up_wait_flushes;
  // XNATIVE_MEMGATE=1, [PUB_WAIT]: who waited for a texture, by the address of the call (the last place takes all others). behind: what the last
  // reader was that it waits out: queued work or only tickets. flushed: batches committed for a waiter, by place.
  struct { const void *from; uint64_t n, ns, most, queued, tickets, behind[3], end[3]; } pub[PUB_FROM];
  // [PUB_WHY]: the same waits by why the row could not be staged, and by what the slot had. ok, used: rows staged, and those of them that
  // work put meanwhile may read, through a slot the row was in before; [1]: that had been staged before.
  // newest_bind: the newest work that may read descriptors, also once it has ended.
  struct { uint64_t n, ns, most; } pub_why[PUB_FROM][EXEC_NS_COUNT], pub_old[PUB_FROM][EXEC_OLD_COUNT];
  uint64_t pub_ok[EXEC_OLD_COUNT], pub_used[2], pub_no_wait, newest_bind; uint32_t pub_told; ExecHandle pub_tex[8];
  int pub_on; uint64_t pub_flushed[3];
  XnPubList *pub_list;   // [PUB_TEX]
  int left_on, left_why; XnGone left_by; uint64_t at_arrival;   // left_on: XNATIVE_MEMGATE=1. left_by: xn_gone_order.h, in every run; the item that exec's thread works on
  uint64_t for_readers[3];   // XNATIVE_MEMGATE=1: uploads that waited only for shaders that may read, by dev.levels_seen (relaxed atomics)
  int hold_on; _Atomic uint64_t hold_asks, hold_textures;   // XNATIVE_MEMGATE=1, [EXPORT_HOLD]: see execExportHoldsStorage
  uint64_t edit_freed;   // uploads whose page edit left with a group (try_async_pages), under e->lock
  int held_on; uint64_t held_joins[5], held_met; uint32_t held_most, held_many[65];   // XNATIVE_MEMGATE=1: joins that held_write_locked refused, by HELD_*, and those of them behind waits that were all met
  // up_hw2: XNATIVE_UP_HW2 (default 1; 0 = HW0). up_hw2_min: XNATIVE_UP_HW2_MIN_BYTES (default 65536: most scoped uploads kept on HW0 are
  // in [64 KiB, 256 KiB)). up_hw2_split_min: XNATIVE_UP_HW2_SPLIT_MIN_BYTES (default 512 KiB when splitting an already-open HW0 SUBMIT
  // batch).
  int up_hw2; uint64_t up_hw2_min, up_hw2_split_min;
  // The latest HW2 ticket of an early upload that is not in MAINT.sync.ev[2] yet (it goes in at guest-visibility boundaries).
  uint64_t ds_early_hw2_pending, ds_early_hw2_pending_atomic, ds_early_vis_arrival;
  uint64_t ds_early_last_arrival_atomic, ds_early_vis_arrival_atomic;
  uint64_t ds_early_for_tex;
  uint64_t ds_early_hw2_deferred, ds_early_hw2_promoted_done, ds_early_hw2_promoted_wait, ds_early_hw2_explicit_promoted;
  // XNATIVE_MEMGATE=1, [DS_EARLY_ROW], under e->lock: early tickets kept only for a row, queue 0's waits for one that still ran, which tickets those
  // are, and the last one of HW2 that queue 0 waited for.
  uint64_t early_kept, early_waited, early_seen; uint8_t early_row[EXEC_FLIGHT];
  // The latest committed shader-executing (`tk_shd != 0`) ticket per HW queue (lock-free read at commit).
  // XN_PACE_FINISH_GONE_CAP: retired Gone nodes (handle / row drops, deferred callbacks, reclaim looks) one execFinish call processes
  // before it yields d->ends / finishQ (the rest: a re-posted execFinish), so an eviction burst of 512-1024 drops never holds ticket
  // retirement, fences and presents for 65-198 ms. Teardown (quit) is uncapped; drain_gone_for_destroy drains every node. gone_st:
  // [capped calls, nodes deferred to a re-post (ready ones left at the cap), max nodes in one call].
  uint64_t gone_st[3];
  // up_iso_mode: XNATIVE_UP_ISO (0 = never isolate a scoped upload's ticket; 1 = always when it bypasses in-flight HW1/HW2 work; 2 = skip
  // if superseded by a later HW0 upload; 3 = default: only isolate HW0 batches when a HW1/HW2 SUBMIT is queued and not superseded by an
  // earlier HW0 upload).
  uint32_t up_iso_mode;
  // up_vis_scope: XNATIVE_UP_VIS_SCOPE (default 1: bindless/UAV/ever_written uploads wait for in-flight tk_shd tickets off the target
  // instead of all HW queues, UP_FB_VIS; 0 = all queues).
  int up_vis_scope;
  // up_rowpub: XNATIVE_UP_ROWPUB (default 0): a CPU-authored, non-revive upload passes the row_pub check of up_scoped_req.
  // up_rowpub_samples: [UP_ROWPUB_SAMPLE] lines printed (relaxed atomic; wsrc_on only).
  int up_rowpub; uint32_t up_rowpub_samples;
  // Exec thread, wsrc_on only: the last memGpuSubmit (updateBufferMappings) host span (CLOCK_UPTIME_RAW ns, the CACurrentMediaTime base),
  // its ticket and barrier; read by execTakeVmSubmit.
  uint64_t vm_sub_ticket, vm_sub_s_ns, vm_sub_e_ns; int vm_sub_barrier;
  // Exec thread only: hw0 ticket submission, encode-start, and open-batch sleep timestamps (CLOCK_UPTIME_RAW ns) for [EXEC_STARVE]; taken
  // once by execTakeTicketTimesEx at t_commit.
  uint64_t cur_item_submit_ns, open_times_ticket, open_submit_ns, open_enc_start_ns, open_idle_ns;
  uint32_t up_neg;   // EXEC_UP_NEG_* (unit-test negative controls only: execTestUploadNeg); 0 in every real run
  Item **ub_items; ExecConvert *ub_jobs; uint32_t *ub_ends; uint8_t *ub_fail; uint32_t ub_cap_items, ub_cap_jobs;
  ExecConvert *map_jobs_buf;   // reusable 2048-job chunk buffer for map_run_inner (off thread stack)
  uint32_t *ub_hroot, *ub_htex, *ub_hused, ub_nused;   // the call's storage roots (ub_root_*)
  // Exec thread only. up_prep[0]: the cached UpScopePrep of the last evaluated dequeued upload item, up_prep[1]: an uncacheable one's
  // (map_jobs_narrow_req's stack item). up_prep_gen: bumped around every memGpuSubmitEx (the only GPU-table writer). up_prep_hits /
  // misses: relaxed atomics. up_prep_bypass (evaluate without the cache) / up_prep_neg (UP_PREP_NEG_*: drop one invalidation): unit tests
  // only, 0 in every real run.
  struct UpScopePrep *up_prep; uint64_t up_prep_gen, up_prep_hits, up_prep_misses; uint8_t up_prep_bypass, up_prep_neg;
  _Atomic uint64_t row_pub_seq;   // bumped in execMarkRowPublished, for put-time EarlyRo coalescing
  // The guest VA spans that explicit raw GPU writes (copy to memory / fill / from texture, buffer clear, resolve, label, AS build/copy,
  // map) encoded into the open ticket (rw_*: exec thread, dev_ops; moved under e->lock at commit) and into each committed ticket
  // (tk_rw_*: under e->lock). gfx invalidates the coherence twin parts those writes overlap at put (texInvalidateRawRange: Both -> Cpu),
  // so an upload of such a part may be made while its writer still runs: a scoped upload waits on every in-flight ticket whose spans
  // overlap its source bytes. EXEC_RW_SLOTS spans each (AS ops: [dst_va, +64 KiB) with dev.rt_only, else "anything").
  uint64_t rw_lo[EXEC_RW_SLOTS], rw_hi[EXEC_RW_SLOTS]; uint32_t rw_n;
  uint64_t tk_rw_lo[EXEC_FLIGHT][EXEC_RW_SLOTS], tk_rw_hi[EXEC_FLIGHT][EXEC_RW_SLOTS]; uint8_t tk_rw_n[EXEC_FLIGHT];
  // EXEC_OP_LABEL writes (<= 8 bytes in one MEM_PAGE) as exact points [va, va + 8), deduped, EXEC_LBL_SLOTS per ticket (more, or a wider
  // label, goes to rw_note). Same lifetime / locking as rw_* / tk_rw_*. rw_budget_logs: [UP_RW_BUDGET] lines printed (relaxed atomic;
  // wsrc_on only).
  uint64_t lbl_va[EXEC_LBL_SLOTS]; uint32_t lbl_n;
  uint64_t tk_lbl_va[EXEC_FLIGHT][EXEC_LBL_SLOTS]; uint8_t tk_lbl_n[EXEC_FLIGHT];
  uint32_t rw_budget_logs;
  XnTkPages *tk_pages; XnTkTable tk_table; int tk_pages_mode;   // the pages of tk_rw and tk_lbl (exec thread, under lock); mode: CONV_IDX_*
  // p2: relaxed atomics, reported once ([P2_BUBBLE]).
  // Exec thread only: wsrc_on (XNATIVE_PASS_PROF > 0): req_src: per source HW, the EXEC_WS_* sources of the last computed request;
  // open_wsrc: those of the ticket being begun. req_edit / req_edit_sole: the last request carried an in-flight edit ticket / it alone
  // set HW0.
  int wsrc_on, p2_reported; ExecP2Stats p2;
  uint16_t req_src[EXEC_HW_QUEUES], open_wsrc[EXEC_HW_QUEUES]; uint8_t req_edit, req_edit_sole; uint64_t req_edit_val, edit_seen[EXEC_HW_QUEUES];
  // Exec thread, only with wsrc_on: req_all_*: the EXEC_ALL_SITE_* (site, sub) of the last computed request when it was an all-HW join
  // (site 0: it was not); open_all_*: those of the ticket being begun; tk_all_*: per ticket.
  uint8_t req_all_site, req_all_sub, open_all_site, open_all_sub, tk_all_site[EXEC_FLIGHT], tk_all_sub[EXEC_FLIGHT];
  int batch_idle_reported;
  uint64_t batch_idle_flushes, batch_idle_pre_flushes, batch_idle_post_flushes;
  // Counts why hw0 batches are split.
  int batch_split_reported, sleeping_open_hw0;
  uint64_t hw0_poke_wakes;
  uint64_t hw0_flush_total, hw0_flush_reason[FLUSH_REASON_N];
  // Relaxed atomics. up_small_under[r]: the reason a FLUSH_SMALL_UP-labelled pre-upload flush would carry otherwise (CROSS_WAIT / CAPS /
  // OTHER); up_xwait_hw[h]: of those under CROSS_WAIT, the first peer HW queue whose requirement is newer than the open batch's wait
  // (batch_xwait_hw).
  uint64_t up_small_under[FLUSH_REASON_N], up_xwait_hw[EXEC_HW_QUEUES];
  // Post-map ops of a title-queue stream join a fresh narrowed (empty) edit ticket when their own ticket would begin with the same wait
  // (HW0, no all-HW join, no AS op). map_tq_joined: such joins (relaxed atomic). w22d_neg: W22D_NEG_* unit-test negative controls only
  // (execTestW22dNeg); 0 in every real run.
  uint64_t map_tq_joined; uint32_t w22d_neg;
  // mf: relaxed atomics (all uint64_t). mf_neg: XN_NEG_FOLD_* / XN_NEG_GROUP_* (execTestMapsFoldNeg).
  uint32_t mf_neg; ExecMapsFoldStats mf;
  // XNATIVE_UP_IDX_CHECK (default 0). Fixed at init.
  int up_idx_check, splice_memo; uint32_t splice_gen, splice_tab;
  // CHOOSE_FAST (revive_first_locked), under e->lock: up to sp_cur, itself included, no item of queue[MAINT] is a revive that may overtake: it is
  // none, or an item still queued blocks it. NULL: nothing is known. Right while sp_gen == splice_gen.
  Item *sp_cur; uint32_t sp_gen;
  uint64_t sp_walked, sp_pairs, sp_subs, sp_writes, sp_pages;   // [GROUP_F], [GROUP_W], under e->lock
  // The queued uploads per texture, under e->lock. 0 is no node; the free ones hang on up_node_free by next.
  // up_walk_check: XNATIVE_MEMGATE=2 or XNATIVE_UP_IDX_CHECK=1, every boost asks the walk too and aborts on a difference.
  UpNode *up_nodes; uint32_t up_node_free, up_node_cap, up_node_live; int up_walk_check, up_walk_test;   // up_walk_test: execTestBoostWalk
  // [BATCH_DRY_WAKE], under lock. asleep_dry: the exec thread sleeps with no batch open. dry_*: per class (direct, compute,
  // copy, other): puts inside a batch that found it asleep like that, sleeps they hit, and time from the first one to the
  // wake. cur_*: this sleep.
  int asleep_dry, dry_reported;
  uint64_t dry_puts[4], dry_sleeps[4], dry_ns[4], dry_max_ns[4], dry_since_ns[4], dry_cur_puts[4], dry_cur_put_ns[4];
  uint64_t dry_frames;   // 3D frames with a waiting list so far: dry_ring[(dry_frames - 1) % DRY_RING] is the last
  uint64_t coalesced_signals, coalesced_signal_flushes_wait, coalesced_signal_flushes_cpu;
  // XNATIVE_FRESH_MAP_Q: optional Metal hooks that take pure fresh-map work to its own queue (exec thread only).
  ExecFreshMapBeginFn fresh_map_begin;
  ExecFreshMapEndFn fresh_map_end;
  void *fresh_map_ctx;
  ExecVaProgressFn va_progress_fn; void *va_progress_ctx; uint32_t va_progress_inflight;
  uint32_t shown_busy; uint8_t *rows; uint32_t nrows;    // rows: 0 free, 1 live, 2 released and waiting
  ExecRowFreedFn row_freed_fn; void *row_freed_ctx; uint32_t row_freed_inflight;
  struct { int armed, held, resume; uint32_t queue, op; uint64_t submission; } stop;
  struct { int armed, held, resume, in_cb; pthread_t hold_tid; int has_hold_tid; ExecCapturePickFn pick; ExecCaptureHoldFn on_hold; void *ctx; } cap;
  struct { ExecMapConvertTapFn fn; void *ctx; int active; uint64_t gen, active_gen; uint32_t waiters; } map_tap;
  ExecCounts n; ExecFaultCounts faults; int last_stream_failed; ExecEncoder *plan; uint32_t plan_room;
  // Tests: called where an item's ITEM_RUN is recorded (execTestOnItemRun).
  void (*test_item_run)(void *ctx, uint32_t queue, uint64_t arrival); void *test_item_run_ctx;
  XnObserverHub *obs_hub;
  pthread_mutex_t pp_obs_mu;     // strictly above e->lock, env_pp_mu, and hub->mu; protects runtime PASS_PROF mode
  pthread_mutex_t env_pp_mu;     // taken above hub->mu only (never held across drain_locked); protects env ENC sync
  _Atomic int    pp_runtime_active; // 1 while runtime execSetPassProf(ENC/BARRIER/PIPE) is active (takes precedence over env)
  _Atomic uint64_t env_pp_target;   // >0 while single-frame env XNATIVE_PASS_PROF=<f> (enc) is armed or retiring
  XnPassProfObs *pp_obs;         // active runtime EXEC_PASS_PROF_ENC observer (NULL when OFF/BARRIER/PIPE)
  XnObserverId   pp_obs_id;
  XnPassProfObs *env_pp_obs;     // single-frame env XNATIVE_PASS_PROF=<f> enc observer (registered only on target_frame)
  XnObserverId   env_pp_obs_id;
  int            env_pp_retiring; // 1 while env_pp_obs is retired in hub awaiting inflight == 0 for non-blocking destroy
  int            env_pp_retry_empty; // 1 when XNATIVE_PASS_PROF=<f>+ retries empty (<20 seg) frames
  int            env_pp_retries;
  uint32_t       wait_ticket_waiters; // guarded by e->lock: own-ticket waiters needing out-of-order wakeup
  // RT_LATE: exec's thread, but for the counts (relaxed) and what next() reads (e->lock). rl_item: the held rest, at or behind the head of its queue.
  Item *rl_item; uint64_t rl_since, rl_second; uint32_t rl_shadows, rl_stopped, rl_told; Item rl_waits[QUEUES][4]; uint32_t rl_nwaits[QUEUES]; XnRlStats rl;   // rl_second: the open ticket that holds a rest. rl_shadows: since the last builds
  DryFrame dry_ring[DRY_RING];   // last: 7 MB from calloc, of which only the pages written are ever real
};
// Diagnostics: who queued the conversion jobs exec is running now (1: a page mapping; else execConvert's caller). Exec's thread only.
void *g_exec_jobs_src;
static _Thread_local int g_exec_stream_done_ok = 0;
static _Thread_local uint64_t g_exec_stream_done_ticket = 0;
static void call_stream_done(ExecStream *s, int ok, uint64_t ticket) {
  if (!s || !s->done) return;
  g_exec_stream_done_ok = ok;
  // The committed ticket goes back even on partial failure (ok==0) so that callers know how far work got.
  g_exec_stream_done_ticket = ticket;
  s->done(s, s->ctx);
  g_exec_stream_done_ok = 0;
  g_exec_stream_done_ticket = 0;
}
static int va_spans_overlap(uint64_t a_va, uint64_t a_bytes, uint64_t b_va, uint64_t b_bytes) {
  if (!a_bytes || !b_bytes) return 0;
  uint64_t a_end = (a_bytes > UINT64_MAX - a_va) ? UINT64_MAX : a_va + a_bytes;
  uint64_t b_end = (b_bytes > UINT64_MAX - b_va) ? UINT64_MAX : b_va + b_bytes;
  return a_va < b_end && b_va < a_end;
}
// An item leaves its queue to be encoded (exec thread, under e->lock).
static inline void rb_note_locked(Exec *e, uint64_t arrival) {
  if (arrival && arrival < e->rb_open_lo) e->rb_open_lo = arrival;
  if (arrival > e->dq_hi) e->dq_hi = arrival;
}
// Ticket t is committed (under e->lock, at ++e->committed). Every item encoded into t was dequeued since the last commit (rb_open_lo) or
// is still being encoded: running_arrival is nonzero and <= the arrival of the item being encoded (next() lowers it at dequeue; mid-item
// flushes restore it to that item's arrival; hold loops restore the outer one). No known floor: 0, so scoped readbacks always wait on t.
static inline void rb_commit_locked(Exec *e, uint64_t t) {
  uint64_t ra = __atomic_load_n(&e->running_arrival, __ATOMIC_RELAXED), lo = e->rb_open_lo;
  if (ra && ra < lo) lo = ra;
  e->tk_lo[t % EXEC_FLIGHT] = lo == UINT64_MAX ? 0 : lo;
  e->tk_hi[t % EXEC_FLIGHT] = __atomic_load_n(&e->arrivals, __ATOMIC_SEQ_CST);
  {   // exact producer epoch (see dq_hi). rb_open_lo here is still the pre-commit value.
    uint64_t mx = e->dq_hi;
    if (ra > mx) mx = ra;
    if (e->rb_open_lo == UINT64_MAX && !ra) mx = e->tk_hi[t % EXEC_FLIGHT];
    e->tk_max[t % EXEC_FLIGHT] = mx;
    if (mx > e->tk_max_run) e->tk_max_run = mx;
  }
  e->tk_hw[t % EXEC_FLIGHT] = 0;
  e->rb_open_lo = UINT64_MAX;
  // Every op encoded into t went through dev_ops before this commit closed t (encoding precedes ++committed).
  e->tk_shd[t % EXEC_FLIGHT] = (uint8_t)(__atomic_exchange_n(&e->rb_open_shd, 0, __ATOMIC_ACQ_REL) != 0);
  if (e->tk_shd[t % EXEC_FLIGHT]) __atomic_store_n(&e->shader_ticket, t, __ATOMIC_RELAXED);
  // Likewise every texture-writing op of t (EXEC_UP_NEG_TEXW_STAMP: unit-test negative control).
  e->tk_texw[t % EXEC_FLIGHT] = (uint8_t)(__atomic_exchange_n(&e->rb_open_texw, 0, __ATOMIC_ACQ_REL) != 0 &&
                                          !(__atomic_load_n(&e->up_neg, __ATOMIC_RELAXED) & EXEC_UP_NEG_TEXW_STAMP));
  // Likewise every raw write span of t was noted (dev_ops) before this commit.
  const uint32_t rn = e->rw_n;
  _Static_assert(EXEC_RW_SLOTS <= 255u, "tk_rw_n is a uint8_t");
  for (uint32_t k = 0; k < rn && k < EXEC_RW_SLOTS; k++) { e->tk_rw_lo[t % EXEC_FLIGHT][k] = e->rw_lo[k]; e->tk_rw_hi[t % EXEC_FLIGHT][k] = e->rw_hi[k]; }
  e->tk_rw_n[t % EXEC_FLIGHT] = (uint8_t)rn;
  e->rw_n = 0;
  // Likewise every label point of t.
  const uint32_t ln = e->lbl_n;
  _Static_assert(EXEC_LBL_SLOTS <= 255u, "tk_lbl_n is a uint8_t");
  for (uint32_t k = 0; k < ln && k < EXEC_LBL_SLOTS; k++) e->tk_lbl_va[t % EXEC_FLIGHT][k] = e->lbl_va[k];
  e->tk_lbl_n[t % EXEC_FLIGHT] = (uint8_t)ln;
  e->lbl_n = 0;
}
// Exec thread: note [va, va + bytes) as raw-written by the open ticket. At most EXEC_RW_SLOTS spans: a span that cannot be added widens
// the one it grows least (over-approximation only).
static void rw_note(Exec *e, uint64_t va, uint64_t bytes) {
  if (!bytes) return;
  const uint64_t end = (bytes > UINT64_MAX - va) ? UINT64_MAX : va + bytes;
  uint32_t best = 0; uint64_t grow = UINT64_MAX;
  for (uint32_t k = 0; k < e->rw_n; k++) {
    const uint64_t lo = va < e->rw_lo[k] ? va : e->rw_lo[k], hi = end > e->rw_hi[k] ? end : e->rw_hi[k];
    if (va <= e->rw_hi[k] && e->rw_lo[k] <= end) { e->rw_lo[k] = lo; e->rw_hi[k] = hi; return; }   // touches: join
    const uint64_t g = (hi - lo) - (e->rw_hi[k] - e->rw_lo[k]);
    if (g < grow) { grow = g; best = k; }
  }
  if (e->rw_n < EXEC_RW_SLOTS) { e->rw_lo[e->rw_n] = va; e->rw_hi[e->rw_n] = end; e->rw_n++; return; }
  if (va < e->rw_lo[best]) e->rw_lo[best] = va;
  if (end > e->rw_hi[best]) e->rw_hi[best] = end;
}
// Exec thread: a label write [va, va + bytes) of the open ticket. One within a single MEM_PAGE and <= 8 bytes is kept exactly as the
// point [va, va + 8) (tested as such by up_scoped_req / map_live_req; 8 >= bytes, so a superset): scattered labels must not merge rw_*
// spans across gigabytes. Past EXEC_LBL_SLOTS distinct points, or a wider / page-crossing label: rw_note (an over-approximation).
static void lbl_note(Exec *e, uint64_t va, uint32_t bytes) {
  if (!bytes) bytes = 8u;
  if (bytes <= 8u && va <= UINT64_MAX - 8u && va / MEM_PAGE == (va + 7u) / MEM_PAGE) {
    for (uint32_t k = 0; k < e->lbl_n; k++) if (e->lbl_va[k] == va) return;
    if (e->lbl_n < EXEC_LBL_SLOTS) { e->lbl_va[e->lbl_n++] = va; return; }
  }
  rw_note(e, va, bytes);
}
// A handle's slot is not reclaimed while these counts are nonzero (reclaim_gone). Count from MAINT enqueue through ticket retirement.
// Moving work into a priority item does not change the count. The locked wait remains authoritative on a hit.
int execTexUploadPending(ExecHandle h) {
  ExecObject *o = execObjectRaw(h);
  return o && atomic_load_explicit(&o->pending_uploads, memory_order_acquire) != 0;
}
static void count_upload(ExecHandle h, int to_title, int delta) {
  ExecObject *o = !to_title && h ? execObjectRaw(h) : NULL;
  if (o) {
    if (delta > 0) o->upload_version++;
    atomic_fetch_add_explicit(&o->pending_uploads, delta, memory_order_release);
  }
}
// A copy back to guest memory that is queued or in flight reads the texture: until its ticket has ended nobody may take the
// storage. last_used_ticket knows it only once it is encoded. Counted at the view and at the texture that has the storage.
int execTexExportPending(ExecHandle h) {
  ExecObject *o = execObjectRaw(h);
  return o && atomic_load_explicit(&o->pending_exports, memory_order_acquire) != 0;
}
// The last question of a give-back whose other conditions all hold: does an export keep the storage? Without it the storage would go and
// the export would read nothing. Counts the times it was asked and the textures, each once.
int execExportHoldsStorage(Exec *e, ExecHandle h) {
  if (!execTexExportPending(h)) return 0;
  if (e->hold_on) {
    atomic_fetch_add_explicit(&e->hold_asks, 1u, memory_order_relaxed);
    if (!atomic_exchange_explicit(&execObjectRaw(h)->export_held, 1u, memory_order_relaxed)) atomic_fetch_add_explicit(&e->hold_textures, 1u, memory_order_relaxed);
  }
  return 1;
}
void execExportHoldStats(const Exec *e, uint64_t *asks, uint64_t *textures) {
  *asks = atomic_load_explicit(&e->hold_asks, memory_order_relaxed);
  *textures = atomic_load_explicit(&e->hold_textures, memory_order_relaxed);
}
static void count_export(ExecHandle h, int to_title, int delta) {
  ExecObject *o = to_title && h ? execObjectRaw(h) : NULL;
  if (!o) return;
  ExecObject *p = o->view && o->parent ? execObjectRaw(o->parent) : NULL;
  if (p) atomic_fetch_add_explicit(&p->pending_exports, delta, memory_order_release);
  atomic_fetch_add_explicit(&o->pending_exports, delta, memory_order_release);
}
// [BURST_F], XNATIVE_MEMGATE=1: where the executor's thread spends a frame with many conversions, per 3D frame. One or two time stamps
// per upload item or call, none per job.
static XnBurstFrame g_burst_f[XN_BURST_FRAMES];
static int g_burst_on, g_jobs_on;
XnBurstFrame *xnBurstFrame(void) {
  if (__builtin_expect(!__atomic_load_n(&g_burst_on, __ATOMIC_RELAXED), 1)) return NULL;
  const uint64_t f = xnProf3dFrame();
  return f < XN_BURST_FRAMES ? &g_burst_f[f] : NULL;
}
XnBurstFrame *xnJobsFrame(void) { return __builtin_expect(__atomic_load_n(&g_jobs_on, __ATOMIC_RELAXED), 0) ? xnBurstFrame() : NULL; }
static void burst_lock(Exec *e) {   // e->lock on the executor's thread; a time stamp only if somebody else has it
  XnBurstFrame *const f = xnBurstFrame();
  if (!f) { pthread_mutex_lock(&e->lock); return; }
  if (!pthread_mutex_trylock(&e->lock)) return;
  const int part = xnExPart(XN_EX_G_LOCK);
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  pthread_mutex_lock(&e->lock);
  XN_BURST_ADD(f, lock_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
  xnExLeave(&part);
}
static void burst_materialize(Exec *e, const Item *i) {
  XnBurstFrame *const f = xnBurstFrame();
  const uint64_t t0 = f ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
  (void)e->dev.materialize_upload_targets(e->dev.self, i->jobs, i->n);
  if (f) XN_BURST_ADD(f, make_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
}
// [AHEAD_F] f3d:textures a helper would have had ready/too late/of another shape/left out (XN_AHEAD_*), us that making each kind took, KB of all zero
// fills, then for each XN_FILL_*: levels.KB. [AHEAD]: the whole run.
static void ahead_report(void) {
  static const char *const kind[XN_AHEAD_N] = {"ready", "too late", "another shape", "left out"};
  static const char *const why[XN_FILL_N] = {"FILLED by one job a slice", "FILLED by several jobs", "no job", "a slice is missing", "blocks are missing", "a job keeps what is there",
                                             "export, copied source, plane or view", "several jobs, not block-compressed", "too many jobs to look at", "the call broke off"};
  char wide[16 * 384 + 16];
  uint64_t n[XN_AHEAD_N] = {0}, ns[XN_AHEAD_N] = {0}, zero = 0, fn[XN_FILL_N] = {0}, fb[XN_FILL_N] = {0}, seen = 0;
  uint32_t lines = 0;
  int len = 0;
  for (uint32_t f = 0; f < XN_BURST_FRAMES; f++) {
    XnBurstFrame *x = &g_burst_f[f];
#define N(v) atomic_load_explicit(&x->v, memory_order_relaxed)
#define PUT(...) (len += snprintf(wide + len, sizeof wide - (size_t)len, __VA_ARGS__))
    uint32_t any = N(zero_bytes);
    for (uint32_t k = 0; k < XN_AHEAD_N; k++) any |= N(ahead_n[k]);
    if (!any) continue;
    PUT(" %u:", f);
    for (uint32_t k = 0; k < XN_AHEAD_N; k++) { PUT("%s%u", k ? "/" : "", N(ahead_n[k])); n[k] += N(ahead_n[k]); ns[k] += N(ahead_ns[k]); }
    for (uint32_t k = 0; k < XN_AHEAD_N; k++) PUT("/%u", (N(ahead_ns[k]) + 500u) / 1000u);
    PUT("/%u", (N(zero_bytes) + 512u) / 1024u);
    zero += N(zero_bytes);
    for (uint32_t k = 0; k < XN_FILL_N; k++) { PUT("/%u.%u", N(fill_n[k]), (N(fill_bytes[k]) + 512u) / 1024u); fn[k] += N(fill_n[k]); fb[k] += N(fill_bytes[k]); seen += N(fill_bytes[k]); }
#undef PUT
#undef N
    if (++lines % 16u == 0u) { fprintf(stderr, "[AHEAD_F]%s\n", wide); len = 0; }
  }
  if (len) fprintf(stderr, "[AHEAD_F]%s\n", wide);
  if (!lines) return;
  const int skip = (xnTexmemParts() & XN_TEXMEM_SKIP_ZERO) != 0;   // then the FILLED ones were not zeroed
  const uint64_t left_out = skip ? fb[XN_FILL_ONE] + fb[XN_FILL_PIECES] : 0;
  seen -= left_out;
  for (uint32_t k = 0; k < XN_AHEAD_N; k++) fprintf(stderr, "[AHEAD] textures for conversions, %s: %llu, %.1f ms of making\n", kind[k], (unsigned long long)n[k], ns[k] / 1e6);
  fprintf(stderr, "[AHEAD] zero fills: %.1f MB, %.1f of them not at the start of a conversion call\n", zero / 1048576.0, ((double)zero - (double)seen) / 1048576.0);
  if (skip) fprintf(stderr, "[AHEAD] left out: %.1f MB, the levels called FILLED\n", left_out / 1048576.0);
  for (uint32_t k = 0; k < XN_FILL_N; k++)
    fprintf(stderr, "[AHEAD] zeroed level, %s%s: %llu, %.1f MB, %.1f%% of all zero fills\n", k >= XN_FILL_STAYS ? "zero fill stays, " : "", why[k], (unsigned long long)fn[k], fb[k] / 1048576.0,
            zero + left_out ? 100.0 * fb[k] / (zero + left_out) : 0.0);
}
static inline uint32_t hw_outstanding_count(const Exec *e, uint32_t hw);
static uint32_t wait_slot(const Exec *e, uint32_t q) {   // the hardware queue that a wait on queue q holds up; the last: exec's own queues
  return q >= e->title_queues ? EXEC_HW_QUEUES : e->n_hw > 1 ? __atomic_load_n(&e->queue[q].hw_class, __ATOMIC_ACQUIRE) : 0u;
}
static void wait_left(const Exec *e, ExecFence *f, uint32_t q) { uint32_t *const n = &f->waits_on[wait_slot(e, q)]; if (*n) --*n; }
// [TICK_F] f3d:handed over/render prefixes/retired list: longest/walks behind a handover.entries/behind other items.entries/execFinish's.entries/us of
// the first two/us that execFinish takes to choose, then for each hardware queue and reason: queue+reason=tickets.those that met an empty queue. [TICKETS]: all 3D frames, by tickets in flight.
static void ticket_report(void) {
  static const char *const name[XN_TK_N] = XN_TK_NAMES;
  static char wide[8 * (3 * XN_TK_N * 34 + 192)];
  uint64_t sum[3][XN_TK_N][3] = {{{0}}}, handed = 0, why = 0;
  uint32_t lines = 0;
  int len = 0;
  for (uint32_t f = 0; f < XN_BURST_FRAMES; f++) {
    XnTicketFrame *x = &g_burst_f[f].tk;
#define N(v) ((unsigned)atomic_load_explicit(&x->v, memory_order_relaxed))
#define PUT(...) (len += snprintf(wide + len, sizeof wide - (size_t)len, __VA_ARGS__))
    if (!(N(handed) | N(walks[XN_TK_WALK_ITEM]) | N(walks[XN_TK_WALK_TICKET]))) continue;
    PUT(" %u:%u/%u/%u/%u.%u/%u.%u/%u.%u/%u/%u", f, N(handed), N(prefix), N(longest), N(walks[1]), N(entries[1]), N(walks[0]), N(entries[0]), N(walks[2]), N(entries[2]), (N(walk_ns) + 500u) / 1000u, (N(finish_ns) + 500u) / 1000u);
    handed += N(handed);
    for (uint32_t h = 0; h < 3u; h++)
      for (uint32_t r = 0; r < XN_TK_N; r++) {
        const uint32_t v[3] = {N(why[h][r][0]), N(why[h][r][1]), N(why[h][r][2])}, all = v[0] + v[1] + v[2];
        if (all) PUT(",%u%s=%u.%u", h, name[r], all, v[0]);
        why += all;
        for (uint32_t k = 0; k < 3u && f; k++) sum[h][r][k] += v[k];
      }
#undef PUT
#undef N
    if (++lines % 8u == 0u) { fprintf(stderr, "[TICK_F]%s\n", wide); len = 0; }
  }
  if (len) fprintf(stderr, "[TICK_F]%s\n", wide);
  if (!lines) return;
  fprintf(stderr, "[TICKETS] whole run: %llu handed over, %llu reasons\n", (unsigned long long)handed, (unsigned long long)why);
  for (uint32_t h = 0; h < 3u; h++)
    for (uint32_t r = 0; r < XN_TK_N; r++)
      if (sum[h][r][0] | sum[h][r][1] | sum[h][r][2])
        fprintf(stderr, "[TICKETS] hw%u %s: %llu with none in flight, %llu with one, %llu with more\n", h, name[r], (unsigned long long)sum[h][r][0], (unsigned long long)sum[h][r][1], (unsigned long long)sum[h][r][2]);
}
void xnBurstReport(void) {   // f3d:waiting for e->lock/looking for conversions to wait for/how often/entries/making textures/levels filled/job loop, times in us
  char line[16 * 96 + 16];
  int len = 0;
  uint32_t many = 0;
  for (uint32_t f = 0; f < XN_BURST_FRAMES; f++) {
    XnBurstFrame *x = &g_burst_f[f];
#define US(v) ((unsigned)((atomic_load_explicit(&x->v, memory_order_relaxed) + 500u) / 1000u))
    const unsigned v[7] = {US(lock_ns), US(walk_ns), atomic_load_explicit(&x->walks, memory_order_relaxed), atomic_load_explicit(&x->entries, memory_order_relaxed),
                           US(make_ns), US(levels_ns), US(loop_ns)};
#undef US
    if (!(v[0] | v[1] | v[2] | v[4] | v[5] | v[6])) continue;
    len += snprintf(line + len, sizeof line - (size_t)len, " %u:%u/%u/%u/%u/%u/%u/%u", f, v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
    if (++many % 16u == 0u) { fprintf(stderr, "[BURST_F]%s\n", line); len = 0; }
  }
  if (len) fprintf(stderr, "[BURST_F]%s\n", line);
  // [EX_F] f3d:pick/idle/run/ops/maps/jobs/begin/commit/group, all of the executor's thread, in us (XnExPhase).
  // [JOBS_F] f3d:calls/jobs/ the passes of XN_JP_* in us /made in LEVELS/us/made in LAZY/us/made finer/us.
  char wide[16 * 256 + 16];
  uint32_t ex = 0, jf = 0;
  len = 0;
  for (uint32_t f = 0; f < XN_EX_FRAMES; f++) {
    uint64_t ns[XN_EX_N];
    if (!xnExFrame(f, ns)) continue;
    len += snprintf(wide + len, sizeof wide - (size_t)len, " %u:", f);
    for (uint32_t p = 0; p < XN_EX_N; p++) len += snprintf(wide + len, sizeof wide - (size_t)len, "%s%u", p ? "/" : "", (unsigned)((ns[p] + 500u) / 1000u));
    if (++ex % 16u == 0u) { fprintf(stderr, "[EX_F]%s\n", wide); len = 0; }
  }
  if (len) fprintf(stderr, "[EX_F]%s\n", wide);
  // [GROUP_F] f3d:rest/lock/choose/make/ask/join/after, in us, together [EX_F]'s group /members/walked/pairs/subs (exec_dev.h).
  len = 0;
  uint32_t gr = 0;
  for (uint32_t f = 0; f < XN_EX_FRAMES; f++) {
    uint64_t ns[XN_EX_PARTS];
    if (!xnExFrameGroup(f, ns)) continue;
    const XnBurstFrame *x = &g_burst_f[f];
    len += snprintf(wide + len, sizeof wide - (size_t)len, " %u:", f);
    for (uint32_t p = 0; p < XN_EX_PARTS; p++) len += snprintf(wide + len, sizeof wide - (size_t)len, "%s%u", p ? "/" : "", (unsigned)((ns[p] + 500u) / 1000u));
    len += snprintf(wide + len, sizeof wide - (size_t)len, "/%u/%u/%u/%u", atomic_load_explicit(&x->members, memory_order_relaxed), atomic_load_explicit(&x->walked, memory_order_relaxed),
                    atomic_load_explicit(&x->pairs, memory_order_relaxed), atomic_load_explicit(&x->subs, memory_order_relaxed));
    if (++gr % 16u == 0u) { fprintf(stderr, "[GROUP_F]%s\n", wide); len = 0; }
  }
  if (len) fprintf(stderr, "[GROUP_F]%s\n", wide);
  // [GROUP_W] f3d:writes/pages, for the same frames (exec_dev.h).
  len = 0;
  uint32_t gw = 0;
  for (uint32_t f = 0; f < XN_EX_FRAMES; f++) {
    uint64_t ns[XN_EX_PARTS];
    if (!xnExFrameGroup(f, ns)) continue;
    len += snprintf(wide + len, sizeof wide - (size_t)len, " %u:%u/%u", f, atomic_load_explicit(&g_burst_f[f].writes, memory_order_relaxed), atomic_load_explicit(&g_burst_f[f].pages, memory_order_relaxed));
    if (++gw % 16u == 0u) { fprintf(stderr, "[GROUP_W]%s\n", wide); len = 0; }
  }
  if (len) fprintf(stderr, "[GROUP_W]%s\n", wide);
  len = 0;
  for (uint32_t f = 0; f < XN_BURST_FRAMES; f++) {
    XnBurstFrame *x = &g_burst_f[f];
#define N(v) ((unsigned)atomic_load_explicit(&x->v, memory_order_relaxed))
#define US(v) ((N(v) + 500u) / 1000u)
    if (!N(calls)) continue;
    len += snprintf(wide + len, sizeof wide - (size_t)len, " %u:%u/%u", f, N(calls), N(jobs));
    for (uint32_t p = 0; p < XN_JP_N; p++) len += snprintf(wide + len, sizeof wide - (size_t)len, "/%u", US(pass_ns[p]));
    len += snprintf(wide + len, sizeof wide - (size_t)len, "/%u/%u/%u/%u/%u/%u", N(made_n[0]), US(made_ns[0]), N(made_n[1]), US(made_ns[1]), N(finer_n), US(finer_ns));
#undef US
#undef N
    if (++jf % 16u == 0u) { fprintf(stderr, "[JOBS_F]%s\n", wide); len = 0; }
  }
  if (len) fprintf(stderr, "[JOBS_F]%s\n", wide);
  // [MADE_F] f3d:textures/queued changes they met, together/the steps of XN_MK_* in us (exec_dev.h).
  len = 0;
  uint32_t mk = 0;
  for (uint32_t f = 0; f < XN_BURST_FRAMES; f++) {
    XnBurstFrame *x = &g_burst_f[f];
    const uint32_t n = atomic_load_explicit(&x->mk_n, memory_order_relaxed);
    if (!n) continue;
    len += snprintf(wide + len, sizeof wide - (size_t)len, " %u:%u/%u", f, n, atomic_load_explicit(&x->mk_queue, memory_order_relaxed));
    for (uint32_t p = 0; p < XN_MK_N; p++) len += snprintf(wide + len, sizeof wide - (size_t)len, "/%u", (atomic_load_explicit(&x->mk_ns[p], memory_order_relaxed) + 500u) / 1000u);
    if (++mk % 16u == 0u) { fprintf(stderr, "[MADE_F]%s\n", wide); len = 0; }
  }
  if (len) fprintf(stderr, "[MADE_F]%s\n", wide);
  ahead_report();
  ticket_report();
}
static void count_exports(const ExecConvert *jobs, uint32_t n, int delta) {
  for (uint32_t k = 0; k < n; k++) count_export(jobs[k].texture, jobs[k].to_title, delta);
}
static inline int up_boostable(const Item *it) {   // may a boost move it? Nothing of this changes while it is queued, but revive_prio by the boost itself
  return it->kind == CONVERT && it->conv_scope == CONV_SCOPE_UPLOAD && !it->revive_prio && !it->done && !it->on_commit;
}
static uint32_t up_node_take_locked(Exec *e) {
  if (!e->up_node_free) {
    const uint32_t old = e->up_node_cap, cap = old ? old * 2u : 1024u;
    UpNode *t = realloc(e->up_nodes, (size_t)cap * sizeof *t);
    if (!t) abort();
    e->up_nodes = t; e->up_node_cap = cap;
    for (uint32_t k = cap - 1u; k >= (old ? old : 1u); k--) { t[k].next = e->up_node_free; e->up_node_free = k; }
  }
  const uint32_t x = e->up_node_free;
  e->up_node_free = e->up_nodes[x].next; e->up_node_live++;
  return x;
}
static uint32_t up_node_of(const Exec *e, const ExecObject *o, const Item *it) {   // from the oldest on: exec takes the oldest items first
  uint32_t x = o->up_first;
  while (x && e->up_nodes[x].it != it) x = e->up_nodes[x].next;
  return x;
}
static void up_node_drop_locked(Exec *e, ExecObject *o, uint32_t x) {
  UpNode *t = e->up_nodes;
  if (t[x].prev) t[t[x].prev].next = t[x].next; else o->up_first = t[x].next;
  if (t[x].next) t[t[x].next].prev = t[x].prev; else o->up_last = t[x].prev;
  t[x].it = NULL; t[x].next = e->up_node_free; e->up_node_free = x; e->up_node_live--;
}
// jobs join `it`, which is being queued or is MAINT's last upload item: a texture that has it already has it last.
static void up_list_add_locked(Exec *e, Item *it, const ExecConvert *jobs, uint32_t n) {
  if (!up_boostable(it)) return;
  it->up_listed = 1;
  for (uint32_t k = 0; k < n; k++) {
    if (jobs[k].to_title) { it->up_wb = 1; continue; }
    ExecObject *o = jobs[k].texture ? execObjectRaw(jobs[k].texture) : NULL;
    if (!o) continue;
    if (o->up_last && e->up_nodes[o->up_last].it == it) { e->up_nodes[o->up_last].n++; continue; }
    const uint32_t x = up_node_take_locked(e);
    e->up_nodes[x] = (UpNode){.it = it, .n = 1, .prev = o->up_last};
    if (o->up_last) e->up_nodes[o->up_last].next = x; else o->up_first = x;
    o->up_last = x;
  }
}
static void up_list_drop_locked(Exec *e, Item *it) {   // it leaves queue[MAINT]
  if (!it->up_listed) return;
  it->up_listed = 0;
  for (uint32_t k = 0; k < it->n; k++) {
    ExecObject *o = !it->jobs[k].to_title && it->jobs[k].texture ? execObjectRaw(it->jobs[k].texture) : NULL;
    const uint32_t x = o ? up_node_of(e, o, it) : 0;
    if (x) up_node_drop_locked(e, o, x);   // with all of the texture's jobs; the next ones find none
  }
}
static inline void at_set(Item **at) { if (*at) (*at)->at = at; }   // after every change of *at
// [AHEAD_F]: a texture without storage gets its first upload. One time stamp for each call that has one.
static void ahead_note_locked(const ExecConvert *jobs, uint32_t n) {
  static XnAheadHelper helper;   // of the one Exec a process has
  uint64_t now = 0;
  helper.calls++;
  for (uint32_t k = 0; k < n; k++) {
    ExecObject *o = !jobs[k].to_title && jobs[k].texture ? execObjectRaw(jobs[k].texture) : NULL;
    uint32_t level = jobs[k].level;
    if (o && o->view && o->parent) { level += o->base_level; o = execObjectRaw(o->parent); }
    if (!o || !__atomic_load_n(&o->lazy, __ATOMIC_ACQUIRE) || o->was_demat || o->type < 2u) continue;   // 0, 1: 1D
    if (!now) now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    xnAheadQueued(&helper, &o->ahead_plan, helper.calls, now, level, __atomic_load_n(&o->usage, __ATOMIC_ACQUIRE));
  }
}
static void queue_uploads(const ExecConvert *jobs, uint32_t n, uint64_t arrival) {   // under e->lock
  if (__builtin_expect(__atomic_load_n(&g_burst_on, __ATOMIC_RELAXED), 0)) ahead_note_locked(jobs, n);
  for (uint32_t k = 0; k < n; k++) {
    count_upload(jobs[k].texture, jobs[k].to_title, 1);
    if (!jobs[k].to_title && jobs[k].texture) {
      ExecObject *o = execObjectRaw(jobs[k].texture);
      if (o) {
        if (atomic_load_explicit(&o->queued_last, memory_order_relaxed) < arrival) atomic_store_explicit(&o->queued_last, arrival, memory_order_release);   // before the counts
        if (o->by_level) atomic_fetch_add_explicit(&o->queued_level[jobs[k].level & 15], 1, memory_order_release);
        atomic_fetch_add_explicit(&o->queued_uploads, 1u, memory_order_release);
        atomic_fetch_add_explicit(&o->maint_uploads, 1u, memory_order_release);   // under e->lock (both callers)
      }
    }
  }
}
static void early_uploads(const ExecConvert *jobs, uint32_t n, uint64_t arrival) {   // under e->lock
  for (uint32_t k = 0; k < n; k++) {
    ExecObject *o = jobs[k].texture ? execObjectRaw(jobs[k].texture) : NULL;
    if (o) atomic_store_explicit(&o->early_last, arrival, memory_order_release);
  }
}
// queued_last stays: where they will stand is not known yet, so every draw counts them as before it until they are queued.
void execConvertExpect(const ExecConvert *jobs, uint32_t n) {
  for (uint32_t k = 0; k < n; k++) {
    ExecObject *o = !jobs[k].to_title && jobs[k].texture ? execObjectRaw(jobs[k].texture) : NULL;
    if (o && o->by_level) atomic_fetch_add_explicit(&o->queued_level[jobs[k].level & 15], 1, memory_order_release);
  }
}
// They have been encoded, or never will be. A host that did not announce them has nothing to take off.
static void convert_met(const ExecConvert *jobs, uint32_t n) {
  for (uint32_t k = 0; k < n; k++) {
    ExecObject *o = !jobs[k].to_title && jobs[k].texture ? execObjectRaw(jobs[k].texture) : NULL;
    if (!o || !o->by_level) continue;
    _Atomic uint16_t *q = &o->queued_level[jobs[k].level & 15];
    uint16_t was = atomic_load(q);
    while (was && !atomic_compare_exchange_weak(q, &was, (uint16_t)(was - 1))) {}
  }
}
static void maint_uploads_add_locked(const ExecConvert *jobs, uint32_t n, int delta) {
  for (uint32_t k = 0; jobs && k < n; k++) {
    if (jobs[k].to_title || !jobs[k].texture) continue;
    ExecObject *o = execObjectRaw(jobs[k].texture);
    if (o) atomic_fetch_add_explicit(&o->maint_uploads, (uint32_t)delta, memory_order_release);
  }
}
// XNATIVE_UP_IDX_CHECK=1: every counter named by jobs equals a count over queue[MAINT]. Aborts on a difference.
static void up_idx_verify_locked(const Exec *e, const ExecConvert *jobs, uint32_t n) {
  for (uint32_t k = 0; k < n; k++) {
    const ExecObject *o = !jobs[k].to_title && jobs[k].texture ? execObjectRaw(jobs[k].texture) : NULL;
    if (!o || (k && jobs[k].texture == jobs[k - 1u].texture)) continue;
    uint32_t want = 0;
    for (const Item *it = e->queue[MAINT].head; it; it = it->next)
      for (uint32_t m = 0; it->kind == CONVERT && it->jobs && m < it->n; m++)
        want += !it->jobs[m].to_title && it->jobs[m].texture == jobs[k].texture;
    const uint32_t have = atomic_load_explicit(&o->maint_uploads, memory_order_relaxed);
    if (have == want) continue;
    fprintf(stderr, "[UP_IDX] mismatch: tex %u counter=%u queued=%u\n", (unsigned)jobs[k].texture, have, want);
    abort();
  }
}
// XNATIVE_UP_IDX_CHECK=1: every item of queue[MAINT] knows its place, and the textures' lists hold exactly the queued items a boost may move.
static void up_lists_fail(const char *what, const Item *it) {
  fprintf(stderr, "[UP_LIST] mismatch: %s, item arrival=%llu\n", what, (unsigned long long)it->arrival);
  abort();
}
static void up_lists_verify_locked(const Exec *e) {
  uint32_t nodes = 0;
  for (int pass = 0; pass < 3; pass++)
    for (Item *const *at = &e->queue[MAINT].head; *at; at = &(*at)->next) {
      const Item *it = *at;
      if (it->at != at) up_lists_fail("its place", it);
      if (it->kind != CONVERT || !it->n || !it->jobs) continue;
      if (up_boostable(it) && !it->up_listed) up_lists_fail("not in the lists", it);
      for (uint32_t k = 0; it->up_listed && k < it->n; k++) {
        const ExecObject *o = !it->jobs[k].to_title && it->jobs[k].texture ? execObjectRaw(it->jobs[k].texture) : NULL;
        if (!o) continue;
        const uint32_t x = up_node_of(e, o, it);
        if (!x) up_lists_fail("a texture lacks it", it);
        UpNode *t = &e->up_nodes[x];
        if (pass == 0) nodes += t->seen++ == 0;
        else if (pass == 1 && t->seen != t->n) up_lists_fail("its number of jobs", it);
        else if (pass == 2) t->seen = 0;
      }
    }
  if (nodes == e->up_node_live) return;
  fprintf(stderr, "[UP_LIST] mismatch: %u nodes, %u of queued items\n", e->up_node_live, nodes);
  abort();
}
static void unqueue_uploads(const ExecConvert *jobs, uint32_t n) {
  if (!jobs) return;
  for (uint32_t k = 0; k < n; k++) {
    if (!jobs[k].to_title && jobs[k].texture) {
      ExecObject *o = execObjectRaw(jobs[k].texture);
      if (o && o->by_level) atomic_fetch_sub_explicit(&o->queued_level[jobs[k].level & 15], 1, memory_order_acq_rel);
      if (o) atomic_fetch_sub_explicit(&o->queued_uploads, 1u, memory_order_acq_rel);
    }
  }
}
static inline ExecHandle up_root_handle(ExecHandle h) {
  const ExecObject *o = h ? execObject(h) : NULL;
  return (o && o->parent && (o->view || o->lazy)) ? o->parent : h;
}
__thread XnXsubLookahead g_xn_xsub_la;
static uint64_t up_jobs_total_bytes(const ExecConvert *jobs, uint32_t n) {
  uint64_t sum = 0;
  for (uint32_t k = 0; k < n; k++) sum += jobs[k].bytes;
  return sum;
}
static void conv_vas_add_locked(Exec *e, uint64_t tag, const ExecConvert *jobs, uint32_t n, int maint) {
  if (!jobs || !n) return;
  if (maint) maint_uploads_add_locked(jobs, n, -1);   // the item has just left queue[MAINT]
  if (maint && __builtin_expect(e->up_idx_check, 0)) up_idx_verify_locked(e, jobs, n);
  for (uint32_t k = 0; k < n; k++) {
    if (!jobs[k].va || !jobs[k].bytes) {
      if (maint) count_upload(jobs[k].texture, jobs[k].to_title, -1);
      count_export(jobs[k].texture, jobs[k].to_title, -1);
      continue;
    }
    if (!maint) count_upload(jobs[k].texture, jobs[k].to_title, 1);
    if (e->nconv_vas == e->cap_conv_vas) {
      uint32_t nc = e->cap_conv_vas ? e->cap_conv_vas * 2u : 64u;
      ExecConvVa *nv = realloc(e->conv_vas, (size_t)nc * sizeof *nv);
      if (!nv) abort();
      e->conv_vas = nv;
      e->cap_conv_vas = nc;
    }
    const ExecHandle tex = jobs[k].texture;
    const ExecHandle root = tex ? up_root_handle(tex) : 0u;
    e->conv_vas[e->nconv_vas++] = (ExecConvVa){jobs[k].va, jobs[k].bytes, UINT64_MAX, tag, tex, root, (uint8_t)(jobs[k].to_title != 0)};
    xnCxAdd(&e->conv_idx, tag, jobs[k].va, jobs[k].bytes, tex, root, jobs[k].to_title != 0);
  }
  for (TexWaiter *w = e->tex_waiters; w; w = w->next)
    for (uint32_t k = 0; k < n && !w->hit; k++)
      if (jobs[k].texture == w->tex && !jobs[k].to_title && jobs[k].va && jobs[k].bytes) w->hit = 1;
}
static void conv_vas_stamp_tag_locked(Exec *e, uint64_t tag, uint64_t ticket) {
  if (!tag) return;
  e->tex_waiters_dirty = 1;
  for (uint32_t k = 0; k < e->nconv_vas; k++) {
    if (e->conv_vas[k].tag == tag && e->conv_vas[k].ticket == UINT64_MAX) e->conv_vas[k].ticket = ticket;
  }
  xnCxStamp(&e->conv_idx, tag, ticket);
}
// Stamp every conversion of a committed TicketBatch in one linear pass over e->conv_vas: O(nconv_vas * log(nconvs)) under e->lock instead
// of O(nconvs * nconv_vas).
static void conv_vas_stamp_batch_locked(Exec *e, const BatchConv *convs, uint32_t nconvs, uint64_t ticket) {
  if (!nconvs || !e->nconv_vas) return;
  if (nconvs == 1u) { conv_vas_stamp_tag_locked(e, convs[0].it->conv_tag, ticket); return; }
  e->tex_waiters_dirty = 1;
  uint64_t min_tag = UINT64_MAX, max_tag = 0, prev_tag = 0;
  int mono = 1;
  for (uint32_t k = 0; k < nconvs; k++) {
    const uint64_t tg = convs[k].it->conv_tag;
    if (tg < prev_tag) mono = 0;
    prev_tag = tg;
    if (!tg) continue;
    if (tg < min_tag) min_tag = tg;
    if (tg > max_tag) max_tag = tg;
  }
  if (!max_tag) return;
  for (uint32_t k = 0; k < nconvs; k++) if (convs[k].it->conv_tag) xnCxStamp(&e->conv_idx, convs[k].it->conv_tag, ticket);
  for (uint32_t c = 0; c < e->nconv_vas; c++) {
    if (e->conv_vas[c].ticket != UINT64_MAX) continue;
    const uint64_t tg = e->conv_vas[c].tag;
    if (tg < min_tag || tg > max_tag) continue;
    int hit = 0;
    if (mono) {
      uint32_t lo = 0u, hi = nconvs;
      while (lo < hi) {
        const uint32_t mid = lo + ((hi - lo) >> 1);
        if (convs[mid].it->conv_tag < tg) lo = mid + 1u;
        else hi = mid;
      }
      hit = (lo < nconvs && convs[lo].it->conv_tag == tg);
    } else {
      for (uint32_t k = 0; k < nconvs; k++) {
        if (convs[k].it->conv_tag == tg) { hit = 1; break; }
      }
    }
    if (hit) e->conv_vas[c].ticket = ticket;
  }
}
static void maint_seq_push_locked(uint64_t **arr, uint32_t *n, uint32_t *cap, uint64_t seq) {
  if (!seq) return;
  for (uint32_t k = 0; k < *n; k++) if ((*arr)[k] == seq) return;
  if (*n == *cap) {
    uint32_t nc = *cap ? *cap * 2u : 16u;
    uint64_t *na = realloc(*arr, (size_t)nc * sizeof *na);
    if (!na) abort();
    *arr = na;
    *cap = nc;
  }
  (*arr)[(*n)++] = seq;
}
static int maint_seq_has_range_locked(const uint64_t *arr, uint32_t n, uint64_t lo, uint64_t hi) {
  if (hi <= lo) return 0;
  for (uint32_t k = 0; k < n; k++) {
    if (arr[k] > lo && arr[k] <= hi) return 1;
  }
  return 0;
}
// Remove every entry in (lo, hi]; returns how many were removed.
static uint32_t maint_seq_take_range_locked(uint64_t *arr, uint32_t *n, uint64_t lo, uint64_t hi) {
  if (hi <= lo) return 0;
  uint32_t out = 0, taken = 0;
  for (uint32_t k = 0; k < *n; k++) {
    if (arr[k] > lo && arr[k] <= hi) { taken++; continue; }
    arr[out++] = arr[k];
  }
  *n = out;
  return taken;
}
// Remove the oldest entry <= hi; returns 1 if one was removed.
static int maint_seq_take_oldest_le_locked(uint64_t *arr, uint32_t *n, uint64_t hi) {
  uint32_t best = UINT32_MAX;
  for (uint32_t k = 0; k < *n; k++) {
    if (arr[k] <= hi && (best == UINT32_MAX || arr[k] < arr[best])) best = k;
  }
  if (best == UINT32_MAX) return 0;
  arr[best] = arr[--(*n)];
  return 1;
}
// Prune maint_upload_fails entries that no queued or future title SUBMIT can reach.
static void maint_upload_fails_prune_locked(Exec *e) {
  if (!e->nmaint_upload_fails) return;
  uint32_t out = 0;
  for (uint32_t k = 0; k < e->nmaint_upload_fails; k++) {
    uint64_t seq = e->maint_upload_fails[k];
    int keep = (seq > e->maint_title_put_seq);
    for (uint32_t q = 0; q < MAPS && !keep; q++) {
      for (const Item *it = e->queue[q].head; it; it = it->next) {
        if (it->kind == SUBMIT && seq > it->maint_lo && seq <= it->need_maint_seq) {
          keep = 1;
          break;
        }
      }
    }
    if (keep) e->maint_upload_fails[out++] = seq;
  }
  e->nmaint_upload_fails = out;
}
static int conv_vas_drop_tag_locked(Exec *e, uint64_t tag) {
  if (!tag) return 0;
  e->tex_waiters_dirty = 1;
  uint32_t out = 0, dropped = 0;
  for (uint32_t k = 0; k < e->nconv_vas; k++) {
    if (e->conv_vas[k].tag == tag) {
      count_upload(e->conv_vas[k].texture, e->conv_vas[k].to_title, -1);
      count_export(e->conv_vas[k].texture, e->conv_vas[k].to_title, -1);
      dropped = 1;
      continue;
    }
    e->conv_vas[out++] = e->conv_vas[k];
  }
  e->nconv_vas = out;
  if (dropped) xnCxDrop(&e->conv_idx, tag);
  return dropped;
}
static int conv_vas_prune_locked(Exec *e, uint64_t ended_ticket) {
  uint32_t out = 0, pruned = 0;
  for (uint32_t k = 0; k < e->nconv_vas; k++) {
    if (e->conv_vas[k].ticket <= ended_ticket) {
      count_upload(e->conv_vas[k].texture, e->conv_vas[k].to_title, -1);
      count_export(e->conv_vas[k].texture, e->conv_vas[k].to_title, -1);
      pruned = 1;
      continue;
    }
    e->conv_vas[out++] = e->conv_vas[k];
  }
  e->nconv_vas = out;
  if (pruned) xnCxPrune(&e->conv_idx, ended_ticket);
  return pruned;
}
static void notify_va_progress_locked(Exec *e) {
  ExecVaProgressFn fn = e->va_progress_fn;
  void *ctx = e->va_progress_ctx;
  if (!fn) return;
  e->va_progress_inflight++;
  pthread_mutex_unlock(&e->lock);
  fn(ctx);
  pthread_mutex_lock(&e->lock);
  if (e->va_progress_inflight && --e->va_progress_inflight == 0) pthread_cond_broadcast(&e->moved);
}
static void notify_va_progress(Exec *e) {
  if (!e) return;
  pthread_mutex_lock(&e->lock);
  notify_va_progress_locked(e);
  pthread_mutex_unlock(&e->lock);
}
void execSetVaProgress(Exec *e, ExecVaProgressFn fn, void *ctx) {
  if (!e) return;
  pthread_mutex_lock(&e->lock);
  if (!fn) {
    if (!ctx || e->va_progress_ctx == ctx) {
      e->va_progress_fn = NULL;
      e->va_progress_ctx = NULL;
    }
    while (e->va_progress_inflight > 0) pthread_cond_wait(&e->moved, &e->lock);
    pthread_mutex_unlock(&e->lock);
    return;
  }
  e->va_progress_fn = fn;
  e->va_progress_ctx = ctx;
  pthread_mutex_unlock(&e->lock);
}
int execVaInUse(Exec *e, uint64_t va, uint64_t bytes) {
  if (!e || !va || !bytes) return 0;
  int busy = 0;
  pthread_mutex_lock(&e->lock);
  for (uint32_t q = 0; q <= MAINT && !busy; q++) {
    for (const Item *it = e->queue[q].head; it; it = it->next) {
      if (it->kind == WAIT_LABEL && it->va && va_spans_overlap(va, bytes, it->va, it->word ? it->word : 4u)) {
        busy = 1; break;
      }
      if (it->kind == CONVERT && it->jobs) {
        for (uint32_t k = 0; k < it->n; k++) {
          if (it->jobs[k].va && it->jobs[k].bytes && va_spans_overlap(va, bytes, it->jobs[k].va, it->jobs[k].bytes)) {
            busy = 1; break;
          }
        }
        if (busy) break;
      }
    }
  }
  for (uint32_t k = 0; k < e->nconv_vas && !busy; k++) {
    if (va_spans_overlap(va, bytes, e->conv_vas[k].va, e->conv_vas[k].bytes)) busy = 1;
  }
  pthread_mutex_unlock(&e->lock);
  return busy;
}
// Handles: ids are never reused (handles + 1). The storage is recycled. idx[h] (4 B per id ever made) names a 1-based slot of a chunked
// ExecObject pool; owner[slot] is the id living in it. A dropped id's slot comes back only through execReclaimHandle, which execFinish
// calls for a handle drop once
// (1) dev.drop ran (Metal objects released, intrusive lists unlinked under the device lock),
// (2) a deferred Gone retired: every item queued before the drop was encoded and its retire ticket ended,
// (3) alive == 0, pending/queued uploads and rt_live are 0, no MAINT convert or conv_vas entry names it (under e->lock, so
//     execWaitTexUpload's locked re-check exits before it reads its slot), and dev.reclaim_why is 0.
// Reclaim clears idx[h] and owner[slot] at once (execObject/execObjectRaw(h) return NULL from then on); the slot itself sits in a FIFO
// quarantine for >= POOL_Q_EPOCHS ended tickets and >= POOL_Q_MIN later reclaims before execAdd reuses it: a lock-free reader that looked
// h up before the reclaim has that long to finish with the old contents (execObject also re-checks the owner after its alive load, so it
// never hands out a slot already given to another id). One executor per process.
enum { POOL_Q_EPOCHS = 2, POOL_Q_MIN = 1024 };
_Static_assert(offsetof(ExecObject, alive) == 0 && offsetof(ExecObject, kind) == sizeof(_Atomic uint32_t), "execAdd copies from kind");
static uint32_t *_Atomic idx_chunks[1 << 16];
static ExecObject *_Atomic pool_chunks[1 << 16];
static _Atomic uint32_t *_Atomic owner_chunks[1 << 16];
static uint32_t handles, pool_slots, *pool_free, pool_nfree, pool_capfree;
typedef struct { uint32_t pi; uint64_t epoch, seq; } PoolQ;
static PoolQ *pool_q; static uint32_t pool_qhead, pool_qn, pool_qcap;
static uint64_t pool_reclaimed, pool_reused;
static _Atomic uint64_t pool_epoch, pool_stuck, pool_parked, pool_late, pool_why[EXEC_RW_N];
static pthread_mutex_t handle_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t idx_of(ExecHandle h) {
  if (!h || h >> 28) return 0;
  uint32_t *c = atomic_load_explicit(&idx_chunks[h / CHUNK], memory_order_acquire);
  return c ? __atomic_load_n(&c[h % CHUNK], __ATOMIC_ACQUIRE) : 0;
}
static ExecObject *slot_ow(ExecHandle h, _Atomic uint32_t **own) {
  uint32_t pi = idx_of(h);
  if (!pi--) return NULL;
  _Atomic uint32_t *ow = atomic_load_explicit(&owner_chunks[pi / CHUNK], memory_order_acquire);
  ExecObject *c = atomic_load_explicit(&pool_chunks[pi / CHUNK], memory_order_acquire);
  if (!ow || !c || atomic_load_explicit(&ow[pi % CHUNK], memory_order_acquire) != h) return NULL;  // reclaimed/recycled
  if (own) *own = &ow[pi % CHUNK];
  return &c[pi % CHUNK];
}
_Atomic uint64_t g_exec_deaths;   // one more after every `alive = 0`: who keeps "it lives" asks again when it moved (exec_quick_bind.inc)
static ExecObject *slot(ExecHandle h) { return slot_ow(h, NULL); }
ExecObject *execObject(ExecHandle h) {   // alive, and still h's after the alive load (alive is stored last by execAdd)
  _Atomic uint32_t *own = NULL; ExecObject *o = slot_ow(h, &own);
  return o && atomic_load_explicit(&o->alive, memory_order_acquire) &&
         atomic_load_explicit(own, memory_order_acquire) == h ? o : NULL;
}
ExecObject *execObjectRaw(ExecHandle h) { return slot(h); }   // valid until execReclaimHandle(h); NULL after
// Under handle_lock: a free 1-based slot (quarantine head first when it is old enough), or a new one; 0: full.
static uint32_t pool_take_locked(void) {
  uint64_t ep = atomic_load_explicit(&pool_epoch, memory_order_acquire);
  while (pool_qn) {
    const PoolQ *q = &pool_q[pool_qhead];
    if (ep < q->epoch + POOL_Q_EPOCHS || pool_reclaimed - q->seq < POOL_Q_MIN) break;
    if (pool_nfree == pool_capfree) {
      uint32_t nc = pool_capfree ? pool_capfree * 2u : 4096u;
      uint32_t *nb = realloc(pool_free, (size_t)nc * sizeof *nb);
      if (!nb) break;
      pool_free = nb; pool_capfree = nc;
    }
    pool_free[pool_nfree++] = q->pi;
    pool_qhead = (pool_qhead + 1u) % pool_qcap; pool_qn--;
  }
  if (pool_nfree) { pool_reused++; return pool_free[--pool_nfree]; }
  uint32_t pi = pool_slots;   // 0-based
  if (pi >> 28) return 0;
  if (!atomic_load_explicit(&pool_chunks[pi / CHUNK], memory_order_relaxed)) {
    ExecObject *c = calloc(CHUNK, sizeof(ExecObject));
    _Atomic uint32_t *ow = calloc(CHUNK, sizeof *ow);
    if (!c || !ow) { free(c); free(ow); return 0; }
    atomic_store_explicit(&owner_chunks[pi / CHUNK], ow, memory_order_release);
    atomic_store_explicit(&pool_chunks[pi / CHUNK], c, memory_order_release);
  }
  pool_slots = pi + 1u;
  return pi + 1u;
}
ExecHandle execAdd(Exec *e, const ExecObject *from) {
  (void)e; pthread_mutex_lock(&handle_lock); ExecHandle h = handles + 1;
  if (h >> 28) h = 0;
  if (h && !atomic_load_explicit(&idx_chunks[h / CHUNK], memory_order_relaxed)) {
    uint32_t *c = calloc(CHUNK, sizeof *c);
    if (c) atomic_store_explicit(&idx_chunks[h / CHUNK], c, memory_order_release); else h = 0;
  }
  uint32_t pi = h ? pool_take_locked() : 0;
  if (pi) {
    ExecObject *o = &atomic_load_explicit(&pool_chunks[(pi - 1u) / CHUNK], memory_order_relaxed)[(pi - 1u) % CHUNK];
    // Everything but `alive` (the first field) is copied, then alive is stored: a stale execObject sees 0 or 1, never torn.
    handles = h; memcpy((char *)o + offsetof(ExecObject, kind), (const char *)from + offsetof(ExecObject, kind), sizeof *o - offsetof(ExecObject, kind));
    // The per-handle refcounts start at 0. Their increments and decrements name a handle (count_upload, queue_uploads, rt_entry), so a
    // count copied from `from` has no matching decrement: views are made from `ExecObject v = *o` (exec_metal), and a view made while its
    // parent had uploads queued or in flight would keep the parent's counts forever, so its slot would never be reclaimed.
    atomic_store_explicit(&o->pending_uploads, 0u, memory_order_relaxed);
    atomic_store_explicit(&o->pending_exports, 0u, memory_order_relaxed);
    atomic_store_explicit(&o->export_held, 0u, memory_order_relaxed);
    atomic_store_explicit(&o->queued_uploads, 0u, memory_order_relaxed);
    memset(o->queued_level, 0, sizeof o->queued_level);
    o->leaving = 0;
    atomic_store_explicit(&o->queued_last, 0u, memory_order_relaxed);
    atomic_store_explicit(&o->maint_uploads, 0u, memory_order_relaxed);
    o->up_first = o->up_last = 0;
    atomic_store_explicit(&o->rt_live, 0u, memory_order_relaxed);
    o->owner = e; atomic_store_explicit(&o->alive, 1u, memory_order_release);
    atomic_store_explicit(&atomic_load_explicit(&owner_chunks[(pi - 1u) / CHUNK], memory_order_relaxed)[(pi - 1u) % CHUNK], h, memory_order_release);
    __atomic_store_n(&atomic_load_explicit(&idx_chunks[h / CHUNK], memory_order_relaxed)[h % CHUNK], pi, __ATOMIC_RELEASE);
  } else h = 0;
  pthread_mutex_unlock(&handle_lock); return h;
}
int execReclaimHandle(ExecHandle h) {
  pthread_mutex_lock(&handle_lock);
  uint32_t pi = idx_of(h);
  ExecObject *o = slot(h);
  int ok = o && !atomic_load_explicit(&o->alive, memory_order_acquire);
  if (ok && pool_qn == pool_qcap) {
    uint32_t nc = pool_qcap ? pool_qcap * 2u : 4096u;
    PoolQ *nb = malloc((size_t)nc * sizeof *nb);
    if (!nb) ok = 0;
    else {
      for (uint32_t k = 0; k < pool_qn; k++) nb[k] = pool_q[(pool_qhead + k) % pool_qcap];
      free(pool_q); pool_q = nb; pool_qcap = nc; pool_qhead = 0;
    }
  }
  if (ok) {
    __atomic_store_n(&atomic_load_explicit(&idx_chunks[h / CHUNK], memory_order_relaxed)[h % CHUNK], 0u, __ATOMIC_RELEASE);
    atomic_store_explicit(&atomic_load_explicit(&owner_chunks[(pi - 1u) / CHUNK], memory_order_relaxed)[(pi - 1u) % CHUNK], 0u, memory_order_release);
    pool_q[(pool_qhead + pool_qn) % pool_qcap] = (PoolQ){pi, atomic_load_explicit(&pool_epoch, memory_order_acquire), pool_reclaimed};
    pool_qn++; pool_reclaimed++;
  }
  pthread_mutex_unlock(&handle_lock);
  return ok;
}
void execPoolTick(void) { atomic_fetch_add_explicit(&pool_epoch, 1u, memory_order_acq_rel); }
void execPoolStats(ExecPoolStats *s) {
  if (!s) return;
  pthread_mutex_lock(&handle_lock);
  s->handles = handles; s->slots = pool_slots; s->live = pool_slots - pool_nfree - pool_qn;
  s->free = pool_nfree; s->quarantined = pool_qn; s->reclaimed = pool_reclaimed; s->reused = pool_reused;
  pthread_mutex_unlock(&handle_lock);
  s->stuck = atomic_load_explicit(&pool_stuck, memory_order_relaxed);
  s->parked = atomic_load_explicit(&pool_parked, memory_order_relaxed);
  s->late = atomic_load_explicit(&pool_late, memory_order_relaxed);
  for (uint32_t b = 0; b < EXEC_RW_N; b++) s->why[b] = atomic_load_explicit(&pool_why[b], memory_order_relaxed);
}
const char *execReclaimWhyName(uint32_t bit) {
  static const char *const names[EXEC_RW_N] = {"alive", "pend_up", "queued_up", "rt_live", "upload_ref", "row", "views",
                                               "vlink", "parent", "object", "pend_ex", "m2", "state", "upgrade"};
  return bit < EXEC_RW_N ? names[bit] : "?";
}
uint32_t execHandles(void) {
  pthread_mutex_lock(&handle_lock);
  uint32_t n = handles;
  pthread_mutex_unlock(&handle_lock);
  return n;
}
static inline int dead_load(const Exec *e) { return __atomic_load_n(&e->dead, __ATOMIC_ACQUIRE); }
static inline int quit_load(const Exec *e) { return __atomic_load_n(&e->quit, __ATOMIC_ACQUIRE); }
static inline int submit_halted_load(const Exec *e) { return __atomic_load_n(&e->submit_halted, __ATOMIC_ACQUIRE); }
// Faults are named, counted and scoped; only device-lost sets e->dead.
static void poke(Exec *e);
static void dev_ops(Exec *e, const struct ExecStream *s, uint32_t encoders, uint32_t from, uint32_t to, uint32_t q, uint64_t number);
static void count_fault(Exec *e, const char *name) {
  if (!e) return;
  __atomic_add_fetch(&e->faults.total, 1ull, __ATOMIC_RELAXED);
  if (!name) { __atomic_add_fetch(&e->faults.other, 1ull, __ATOMIC_RELAXED); return; }
  if (strcmp(name, "device-lost") == 0) __atomic_add_fetch(&e->faults.device_lost, 1ull, __ATOMIC_RELAXED);
  else if (strcmp(name, "dead-handle") == 0) __atomic_add_fetch(&e->faults.dead_handle, 1ull, __ATOMIC_RELAXED);
  else if (strcmp(name, "refused-stream") == 0) __atomic_add_fetch(&e->faults.refused_stream, 1ull, __ATOMIC_RELAXED);
  else if (strcmp(name, "ticket-order") == 0) __atomic_add_fetch(&e->faults.ticket_order, 1ull, __ATOMIC_RELAXED);
  else if (strcmp(name, "missing-signal") == 0) __atomic_add_fetch(&e->faults.missing_signal, 1ull, __ATOMIC_RELAXED);
  else if (strcmp(name, "pso-failed") == 0 || strcmp(name, "pso-wait-timeout") == 0) __atomic_add_fetch(&e->faults.pso_failed, 1ull, __ATOMIC_RELAXED);
  else if (strcmp(name, "stream-touched") == 0) __atomic_add_fetch(&e->faults.stream_touched, 1ull, __ATOMIC_RELAXED);
  else if (strcmp(name, "records-over-limit") == 0) __atomic_add_fetch(&e->faults.records_over_limit, 1ull, __ATOMIC_RELAXED);
  else if (strcmp(name, "gpu-store-unmapped") == 0) __atomic_add_fetch(&e->faults.gpu_store_unmapped, 1ull, __ATOMIC_RELAXED);
  else if (strcmp(name, "stale-descriptor") == 0 || strcmp(name, "foreign-descriptor") == 0)
    __atomic_add_fetch(&e->faults.descriptor, 1ull, __ATOMIC_RELAXED);
  else if (strcmp(name, "dead-conv-job") == 0) __atomic_add_fetch(&e->faults.dead_conv_job, 1ull, __ATOMIC_RELAXED);
  else __atomic_add_fetch(&e->faults.other, 1ull, __ATOMIC_RELAXED);
}
static int fence_span_failed_locked(const ExecFence *f, uint64_t value) {
  if (!f) return 0;
  for (uint32_t k = 0; k < f->nfail_spans; k++) {
    const FailSpan *sp = &f->fail_spans[k];
    if (sp->reset_seq == f->reset_seq && value > sp->lo && value <= sp->hi) return 1;
  }
  return 0;
}
static void fence_add_fail_span_locked(ExecFence *f, uint64_t lo, uint64_t hi) {
  if (!f || hi <= lo) return;
  // Coalesce with any overlapping or adjacent span in the current reset epoch.
  uint64_t nlo = lo, nhi = hi;
  uint32_t w = 0;
  for (uint32_t k = 0; k < f->nfail_spans; k++) {
    FailSpan sp = f->fail_spans[k];
    if (sp.reset_seq != f->reset_seq) continue; // prune obsolete reset epochs
    if (sp.hi >= nlo && sp.lo <= nhi) {
      if (sp.lo < nlo) nlo = sp.lo;
      if (sp.hi > nhi) nhi = sp.hi;
      continue;
    }
    f->fail_spans[w++] = sp;
  }
  f->nfail_spans = w;
  if (f->nfail_spans == f->cap_fail_spans) {
    uint32_t nc = f->cap_fail_spans ? f->cap_fail_spans * 2u : 4u;
    FailSpan *ns = realloc(f->fail_spans, (size_t)nc * sizeof *ns);
    if (!ns) abort();
    f->fail_spans = ns;
    f->cap_fail_spans = nc;
  }
  f->fail_spans[f->nfail_spans++] = (FailSpan){nlo, nhi, f->reset_seq};
}
static void fail_fence_locked(Exec *e, ExecFence *f, uint64_t fail_val, uint64_t expect_reset_seq, int is_device_lost, Note ***out_tail) {
  if (!f) return;
  if (!is_device_lost && expect_reset_seq != f->reset_seq) return; // stale queued signal after reset
  uint64_t lo = __atomic_load_n(f->cell, __ATOMIC_ACQUIRE);
  // Preserve earlier healthy in-flight GPU signals on scoped failure; device-lost fails all uncommitted/pending values.
  if (!is_device_lost && f->pending && f->committed > lo) lo = f->committed;
  if (fail_val <= lo) return;
  fence_add_fail_span_locked(f, lo, fail_val);
  for (Note **at = &f->notes; *at; ) {
    Note *n = *at;
    if (n->value > lo && n->value <= fail_val && (is_device_lost || n->fn_ex != NULL)) {
      *at = n->next;
      n->next = NULL;
      **out_tail = n;
      *out_tail = &n->next;
    } else {
      at = &(*at)->next;
    }
  }
  poke(e);
}
static void fail_all_fences_locked(Exec *e, Note ***out_tail) {
  for (ExecFence *f = e->fences; f; f = f->next) {
    fail_fence_locked(e, f, UINT64_MAX, f->reset_seq, 1, out_tail);
  }
}
static void run_failed_notes(Note *list) {
  for (Note *n; (n = list); free(n)) {
    list = n->next;
    // A void-returning fn cannot tell a failure, so it is not called; only fn_ex receives err=1.
    if (n->fn_ex) n->fn_ex(n->ctx, 1);
  }
}
ExecFaultCounts execFaultCounts(Exec *e) {
  ExecFaultCounts c;
  memset(&c, 0, sizeof c);
  if (!e) return c;
  c.total              = __atomic_load_n(&e->faults.total, __ATOMIC_RELAXED);
  c.device_lost        = __atomic_load_n(&e->faults.device_lost, __ATOMIC_RELAXED);
  c.dead_handle        = __atomic_load_n(&e->faults.dead_handle, __ATOMIC_RELAXED);
  c.refused_stream     = __atomic_load_n(&e->faults.refused_stream, __ATOMIC_RELAXED);
  c.ticket_order       = __atomic_load_n(&e->faults.ticket_order, __ATOMIC_RELAXED);
  c.missing_signal     = __atomic_load_n(&e->faults.missing_signal, __ATOMIC_RELAXED);
  c.pso_failed         = __atomic_load_n(&e->faults.pso_failed, __ATOMIC_RELAXED);
  c.stream_touched     = __atomic_load_n(&e->faults.stream_touched, __ATOMIC_RELAXED);
  c.records_over_limit = __atomic_load_n(&e->faults.records_over_limit, __ATOMIC_RELAXED);
  c.gpu_store_unmapped = __atomic_load_n(&e->faults.gpu_store_unmapped, __ATOMIC_RELAXED);
  c.descriptor         = __atomic_load_n(&e->faults.descriptor, __ATOMIC_RELAXED);
  c.dead_conv_job      = __atomic_load_n(&e->faults.dead_conv_job, __ATOMIC_RELAXED);
  c.other              = __atomic_load_n(&e->faults.other, __ATOMIC_RELAXED);
  c.dep_invalidated    = __atomic_load_n(&e->faults.dep_invalidated, __ATOMIC_RELAXED);
  return c;
}
static void discard_dead_show_dues_locked(Exec *e) {
  Due **at = &e->due;
  while (*at) {
    Due *d = *at;
    if (!d->fence && d->show == 1) {
      *at = d->next;
      if (!*at) e->due_tail = at;
      e->shown_busy &= ~(1u << d->slot);
      free(d);
    } else {
      at = &d->next;
    }
  }
}
void execFault(Exec *e, const char *name, const char *format, ...) {
  char detail[512]; va_list v; va_start(v, format); vsnprintf(detail, sizeof detail, format, v); va_end(v);
  if (!e) { fprintf(stderr, "exec: fault %s %s\n", name ? name : "?", detail); return; }
  int fatal = (name && strcmp(name, "device-lost") == 0);
  count_fault(e, name);
  if (!e->c.fault) {
    if (fatal) { fprintf(stderr, "exec: abort %s %s\n", name, detail); abort(); }
    fprintf(stderr, "exec: fault [%s]: %s\n", name ? name : "?", detail);
    return;
  }
  if (fatal) {
    Note *wake = NULL, **wake_tail = &wake;
    pthread_mutex_lock(&e->lock);
    if (!dead_load(e)) __atomic_store_n(&e->dead, 1, __ATOMIC_RELEASE);
    discard_dead_show_dues_locked(e);
    fail_all_fences_locked(e, &wake_tail);
    pthread_cond_broadcast(&e->work);
    pthread_cond_broadcast(&e->moved);
    pthread_mutex_unlock(&e->lock); // nothing of ours runs on behind a device-loss abort
    run_failed_notes(wake);
    if (e->dev.wake_shutdown) e->dev.wake_shutdown(e->dev.self);
    e->c.fault(e->c.ctx, name, detail);
    pthread_mutex_lock(&e->lock);
    __atomic_store_n(&e->dead, 2, __ATOMIC_RELEASE);
    discard_dead_show_dues_locked(e);
    poke(e);
    pthread_cond_broadcast(&e->moved);
    pthread_mutex_unlock(&e->lock);
  } else {
    // Scoped fault: keep executor alive; notify fault callback so that a run fails loudly.
    e->c.fault(e->c.ctx, name, detail);
  }
}
void execFaultCountOnly(Exec *e, const char *name) {
  if (!e) return;
  count_fault(e, name);
}
void execFaultEmitOnly(Exec *e, const char *name, const char *format, ...) {
  char detail[512]; va_list v; va_start(v, format); vsnprintf(detail, sizeof detail, format, v); va_end(v);
  if (!e) { fprintf(stderr, "exec: fault %s %s\n", name ? name : "?", detail); return; }
  if (!e->c.fault) {
    fprintf(stderr, "exec: fault [%s]: %s\n", name ? name : "?", detail);
    return;
  }
  e->c.fault(e->c.ctx, name, detail);
}
void *execDevOf(Exec *e) { return e->dev.self; }
const ExecConfig *execConfigOf(Exec *e) { return &e->c; }
// Diagnostics: submissions so far, and the one exec is running (0: none). running_arrival is exec's own while it runs one.
uint64_t execArrivals(Exec *e) { if (!e) return 0; pthread_mutex_lock(&e->lock); uint64_t a = e->arrivals; pthread_mutex_unlock(&e->lock); return a; }
uint64_t execRunningArrival(Exec *e) { return e ? __atomic_load_n(&e->running_arrival, __ATOMIC_ACQUIRE) : 0; }
uint64_t execEnded(Exec *e) { return e ? __atomic_load_n(&e->ended, __ATOMIC_ACQUIRE) : 0; }
size_t execQueueProgress(Exec *e, char *buf, size_t cap) {
  if (!buf || !cap) return 0;
  buf[0] = 0;
  if (!e || !e->dev.queue_progress) return 0;
  return e->dev.queue_progress(e->dev.self, buf, cap);
}
uint64_t execFirstFailedTicket(Exec *e) { return e ? __atomic_load_n(&e->fail_ticket, __ATOMIC_ACQUIRE) : 0; }
size_t execTicketCrumb(Exec *e, uint64_t t, char *out, size_t max) {
  if (!out || !max) return 0;
  out[0] = 0;
  if (!e || !t || !e->dev.diag) return 0;
  const size_t n = e->dev.diag(e->dev.self, t, out, max);
  return n < max ? n : max - 1;
}
uint64_t execEndedOk(Exec *e) { return e ? __atomic_load_n(&e->ended_ok, __ATOMIC_ACQUIRE) : 0; }
int execHasFailure(Exec *e) {
  if (!e) return 1;
  return dead_load(e) || quit_load(e) || submit_halted_load(e) ||
         __atomic_load_n(&e->fail_ticket, __ATOMIC_ACQUIRE) != 0ull;
}
uint64_t execCommitted(Exec *e) { if (!e) return 0; pthread_mutex_lock(&e->lock); uint64_t c = e->committed; pthread_mutex_unlock(&e->lock); return c; }
void execProgressPeek(Exec *e, uint64_t *committed, uint64_t *ended) {
  *ended = execEnded(e);   // first: a ticket that ends in between then counts as unfinished for one look, not as one never committed
  *committed = e ? __atomic_load_n(&e->committed, __ATOMIC_RELAXED) : 0;
}
void execStallProbe(Exec *e, ExecStallProbe *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!e) return;
  int locked = 0;
  for (int i = 0; i < 50 && !locked; i++) {  // <= ~50 ms: the caller is a stall reporter, never wait on a wedge
    if (pthread_mutex_trylock(&e->lock) == 0) locked = 1;
    else usleep(1000);
  }
  out->ended = __atomic_load_n(&e->ended, __ATOMIC_ACQUIRE);
  out->committed = __atomic_load_n(&e->committed, __ATOMIC_RELAXED);
  out->retire_hold = __atomic_load_n(&e->retire_hold, __ATOMIC_RELAXED);
  out->next = out->ended + 1;
  out->next_state = __atomic_load_n(&e->state[out->next % EXEC_FLIGHT], __ATOMIC_RELAXED);
  out->next_failed = __atomic_load_n(&e->failed[out->next % EXEC_FLIGHT], __ATOMIC_RELAXED);
  out->locked = locked;
  if (locked) pthread_mutex_unlock(&e->lock);
}
static uint64_t retire_ticket_locked(const Exec *e);
uint64_t execRetireTicket(Exec *e) { if (!e) return 0; pthread_mutex_lock(&e->lock); uint64_t c = retire_ticket_locked(e); pthread_mutex_unlock(&e->lock); return c; }
ExecCounts *execCounts(Exec *e) { return &e->n; }
void execSetQueueType(Exec *e, uint32_t q, ExecQueueType type) {
  if (!e || q >= e->title_queues) return;
  uint32_t cls = (uint32_t)type < EXEC_HW_QUEUES ? (uint32_t)type : 0u;
  __atomic_store_n(&e->queue[q].hw_class, cls, __ATOMIC_RELEASE);
}
ExecQueueType execQueueType(Exec *e, uint32_t q) {
  if (!e || q >= e->title_queues) return EXEC_QUEUE_DIRECT;
  return (ExecQueueType)__atomic_load_n(&e->queue[q].hw_class, __ATOMIC_ACQUIRE);
}
static void drain_locked(Exec *e);
void execSetMaxBarriers(Exec *e, int enable) {
  if (!e) return;
  int want = enable ? 1 : 0;
  // Quiesce in-flight tickets, queues, and any open TicketBatch while holding e->lock across both e->max_barriers and
  // dev.set_max_barriers so concurrent callers/worker never see mixed state.
  pthread_mutex_lock(&e->lock);
  drain_locked(e);
  __atomic_store_n(&e->max_barriers, want, __ATOMIC_RELEASE);
  if (e->dev.set_max_barriers) e->dev.set_max_barriers(e->dev.self, want);
  int dead = dead_load(e);
  pthread_mutex_unlock(&e->lock);
  if (!dead) e->dev.faults(e->dev.self);
}
static uint64_t mach_thread_cpu_ns(uint32_t port) {
  if (port == MACH_PORT_NULL) return 0ull;
  thread_basic_info_data_t info;
  mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
  if (thread_info((thread_t)port, THREAD_BASIC_INFO, (thread_info_t)&info, &count) != KERN_SUCCESS) return 0ull;
  uint64_t user_ns = (uint64_t)info.user_time.seconds * 1000000000ull + (uint64_t)info.user_time.microseconds * 1000ull;
  uint64_t sys_ns  = (uint64_t)info.system_time.seconds * 1000000000ull + (uint64_t)info.system_time.microseconds * 1000ull;
  return user_ns + sys_ns;
}
uint64_t execCpuNs(Exec *e) {
  if (!e) return 0ull;
  pthread_mutex_lock(&e->lock);
  uint64_t ns = e->worker_mach ? mach_thread_cpu_ns(e->worker_mach) : e->worker_cpu_final_ns;
  pthread_mutex_unlock(&e->lock);
  return ns;
}
void execSetPassProf(Exec *e, int mode) {
  if (!e) return;
  int clamped = (mode >= EXEC_PASS_PROF_ENC && mode <= EXEC_PASS_PROF_PIPE) ? mode : EXEC_PASS_PROF_OFF;
  pthread_mutex_lock(&e->pp_obs_mu);
  // Runtime profiling takes precedence over single-frame env XNATIVE_PASS_PROF.
  atomic_store_explicit(&e->pp_runtime_active, (clamped != EXEC_PASS_PROF_OFF) ? 1 : 0, memory_order_release);
  if (clamped != EXEC_PASS_PROF_OFF) {
    atomic_store_explicit(&e->env_pp_target, 0ull, memory_order_release);
  }
  // Drain in-flight work first (as execTakePassProf does) so prior observer callbacks finish cleanly.
  pthread_mutex_lock(&e->lock);
  drain_locked(e);
  uint64_t gen = ++e->pass_prof_gen;
  // Encoder-level `enc` runs through XnObserverHub + XnPassProfObs: pass -1 to the backend so that its inline d->passProf stays off and
  // the env XNATIVE_PASS_PROF is suppressed while runtime ENC is active. The mid-encoder `barrier`/`pipe` modes stay in the backend.
  int backend_mode = (clamped == EXEC_PASS_PROF_ENC) ? -1 : clamped;
  if (e->dev.set_pass_prof) e->dev.set_pass_prof(e->dev.self, backend_mode, gen);
  pthread_mutex_unlock(&e->lock);

  // Unregister any prior runtime ENC observer (and any env ENC observer if runtime is active) outside e->lock.
  if (e->pp_obs_id) {
    (void)xnObserverHubRemove(e->obs_hub, e->pp_obs_id);
    e->pp_obs_id = 0u;
  }
  if (e->pp_obs) {
    xnPassProfObsDestroy(e->pp_obs, 0);
    e->pp_obs = NULL;
  }
  if (clamped != EXEC_PASS_PROF_OFF) {
    XnPassProfObs *old_env_obs = NULL;
    XnObserverId old_env_id = 0u;
    pthread_mutex_lock(&e->env_pp_mu);
    old_env_obs = e->env_pp_obs;
    old_env_id = e->env_pp_obs_id;
    e->env_pp_obs = NULL;
    e->env_pp_obs_id = 0u;
    e->env_pp_retiring = 0;
    pthread_mutex_unlock(&e->env_pp_mu);
    if (old_env_id) (void)xnObserverHubRemove(e->obs_hub, old_env_id);
    if (old_env_obs) xnPassProfObsDestroy(old_env_obs, 0);
  }

  if (clamped == EXEC_PASS_PROF_ENC && e->obs_hub) {
    XnPassProfObsConfig cfg = { .target_frame = 0ull, .record_segs = 1, .print_lines = 1 };
    XnPassProfObs *obs = xnPassProfObsCreate(&cfg);
    if (obs) {
      XnObserver desc;
      xnPassProfObsFillDescriptor(obs, "xn.pass_prof.enc", &desc);
      int err = 0;
      XnObserverId id = xnObserverHubAdd(e->obs_hub, &desc, &err);
      if (id) {
        e->pp_obs = obs;
        e->pp_obs_id = id;
      } else {
        xnPassProfObsDestroy(obs, 0);
      }
    }
  }
  pthread_mutex_unlock(&e->pp_obs_mu);
}
int execTakePassProf(Exec *e, ExecPassProfSnapshot *out) {
  if (out) memset(out, 0, sizeof *out);
  if (!e || !out) return 0;
  // Hold pp_obs_mu across both ENC and BARRIER/PIPE detach so concurrent execSetPassProf cannot race between checking pp_obs and
  // detaching the backend's own.
  pthread_mutex_lock(&e->pp_obs_mu);
  if (e->pp_obs_id || e->pp_obs) {
    XnPassProfObs *obs = e->pp_obs;
    XnObserverId id = e->pp_obs_id;
    e->pp_obs = NULL;
    e->pp_obs_id = 0u;
    atomic_store_explicit(&e->pp_runtime_active, 0, memory_order_release);
    pthread_mutex_lock(&e->lock);
    drain_locked(e);
    uint64_t disarm_gen = ++e->pass_prof_gen;
    if (e->dev.set_pass_prof) e->dev.set_pass_prof(e->dev.self, EXEC_PASS_PROF_OFF, disarm_gen);
    pthread_mutex_unlock(&e->lock);
    if (id) (void)xnObserverHubRemove(e->obs_hub, id);
    pthread_mutex_unlock(&e->pp_obs_mu);
    int ok = obs ? xnPassProfObsFinish(obs, out) : 0;
    if (obs) xnPassProfObsDestroy(obs, 0);
    return ok;
  }

  void *state = NULL;
  int detached = 0;
  atomic_store_explicit(&e->pp_runtime_active, 0, memory_order_release);
  pthread_mutex_lock(&e->lock);
  drain_locked(e);
  uint64_t disarm_gen = ++e->pass_prof_gen;
  if (e->dev.detach_pass_prof) detached = e->dev.detach_pass_prof(e->dev.self, disarm_gen, &state);
  pthread_mutex_unlock(&e->lock);
  pthread_mutex_unlock(&e->pp_obs_mu);
  if (!detached) return 0;
  return e->dev.finish_pass_prof ? e->dev.finish_pass_prof(e->dev.self, state, out) : 0;
}
void execRegisterEnvPassProfEnc(Exec *e, uint64_t target_frame) {
  int retry_empty = (target_frame >> 63) != 0ull;
  target_frame &= ~(1ull << 63);
  if (!e || !e->obs_hub || target_frame == 0ull) return;
  pthread_mutex_lock(&e->env_pp_mu);
  if (!atomic_load_explicit(&e->pp_runtime_active, memory_order_acquire)) {
    e->env_pp_retry_empty = retry_empty;
    e->env_pp_retries = 0;
    atomic_store_explicit(&e->env_pp_target, target_frame, memory_order_release);
  }
  pthread_mutex_unlock(&e->env_pp_mu);
}
void execEnvPassProfSync(Exec *e, uint64_t cur_frame_3d) {
  if (!e || !e->obs_hub) return;
  uint64_t target = atomic_load_explicit(&e->env_pp_target, memory_order_acquire);
  if (target == 0ull) return;
  if (atomic_load_explicit(&e->pp_runtime_active, memory_order_acquire)) return;
  // No observer (and no timestamps) before target_frame.
  if (cur_frame_3d < target) return;
  // Lock env_pp_mu only (never held across drain_locked(e)), so an inactive execTakePassProf draining tickets cannot cause target_frame
  // registration to be skipped.
  XnPassProfObs *destroy_obs = NULL;
  pthread_mutex_lock(&e->env_pp_mu);
  target = atomic_load_explicit(&e->env_pp_target, memory_order_acquire);
  if (target == 0ull || atomic_load_explicit(&e->pp_runtime_active, memory_order_acquire)) {
    pthread_mutex_unlock(&e->env_pp_mu);
    return;
  }
  if (e->env_pp_retiring) {
    // Non-blocking retry to reclaim already-retired env observer once prior tickets drain.
    if (!e->env_pp_obs_id || xnObserverHubTryRemove(e->obs_hub, e->env_pp_obs_id)) {
      uint32_t segs = xnPassProfObsSegCount(e->env_pp_obs);
      destroy_obs = e->env_pp_obs;
      e->env_pp_obs = NULL;
      e->env_pp_obs_id = 0u;
      e->env_pp_retiring = 0;
      uint64_t next_t = (e->env_pp_retry_empty && segs < 20u && e->env_pp_retries < 8)
                          ? (++e->env_pp_retries, cur_frame_3d + 1ull) : 0ull;
      atomic_store_explicit(&e->env_pp_target, next_t, memory_order_release);
    }
  } else if (cur_frame_3d == target) {
    if (!e->env_pp_obs) {
      XnPassProfObsConfig cfg = { .target_frame = target, .record_segs = 0, .print_lines = 1 };
      XnPassProfObs *obs = xnPassProfObsCreate(&cfg);
      if (obs) {
        XnObserver desc;
        xnPassProfObsFillDescriptor(obs, "xn.pass_prof.env_enc", &desc);
        int err = 0;
        XnObserverId id = xnObserverHubAdd(e->obs_hub, &desc, &err);
        if (id) {
          e->env_pp_obs = obs;
          e->env_pp_obs_id = id;
        } else {
          xnPassProfObsDestroy(obs, 0);
        }
      }
    }
  } else if (cur_frame_3d > target) {
    // Once target_frame has passed and the summary has been emitted (or no target-frame tickets ever arrived), retire env_pp_obs without
    // blocking via xnObserverHubTryRemove (so the encode thread never blocks on in-flight Metal completions while future tickets
    // immediately see Active==0).
    if (!e->env_pp_obs) {
      uint64_t next_t = (e->env_pp_retry_empty && e->env_pp_retries < 8)
                          ? (++e->env_pp_retries, cur_frame_3d + 1ull) : 0ull;
      atomic_store_explicit(&e->env_pp_target, next_t, memory_order_release);
    } else if (xnPassProfObsIsSummaryEmitted(e->env_pp_obs)) {
      if (!e->env_pp_obs_id || xnObserverHubTryRemove(e->obs_hub, e->env_pp_obs_id)) {
        uint32_t segs = xnPassProfObsSegCount(e->env_pp_obs);
        destroy_obs = e->env_pp_obs;
        e->env_pp_obs = NULL;
        e->env_pp_obs_id = 0u;
        e->env_pp_retiring = 0;
        uint64_t next_t = (e->env_pp_retry_empty && segs < 20u && e->env_pp_retries < 8)
                            ? (++e->env_pp_retries, cur_frame_3d + 1ull) : 0ull;
        atomic_store_explicit(&e->env_pp_target, next_t, memory_order_release);
      } else {
        e->env_pp_retiring = 1;
      }
    }
  }
  pthread_mutex_unlock(&e->env_pp_mu);
  if (destroy_obs) xnPassProfObsDestroy(destroy_obs, 0);
}
uint64_t execPlanDigest(Exec *e, uint64_t *out_tickets) {
  if (out_tickets) *out_tickets = 0ull;
  if (!e || !e->dev.plan_digest) return 0ull;
  return e->dev.plan_digest(e->dev.self, out_tickets);
}
void execFreePassProf(ExecPassProfSnapshot *snap) {
  if (!snap) return;
  free(snap->buckets);
  free(snap->seg_list);
  memset(snap, 0, sizeof *snap);
}
void execSetTimedCanOpt(Exec *e, int enable) {
  if (!e) return;
  int want = enable ? 1 : 0;
  pthread_mutex_lock(&e->lock);
  drain_locked(e);
  __atomic_store_n(&e->timed_can_opt, want, __ATOMIC_RELEASE);
  if (e->dev.set_timed_can_opt) e->dev.set_timed_can_opt(e->dev.self, want);
  pthread_mutex_unlock(&e->lock);
}
uint64_t execPresent2Dropped(Exec *e) {
  return (e && e->dev.present2_dropped) ? e->dev.present2_dropped(e->dev.self) : 0ull;
}
void execSetLeftOut(Exec *e, void (*fn)(void *ctx, const ExecConvert *), void *ctx) {   // before the first conversion
  if (!e) return;
  e->left_ctx = ctx; e->left_fn = fn;
}
void execSetMapConvertTap(Exec *e, ExecMapConvertTapFn fn, void *ctx) {
  if (!e) return;
  pthread_mutex_lock(&e->lock);
  int was_active = e->map_tap.active;
  uint64_t retire_gen = e->map_tap.active_gen;
  __atomic_store_n(&e->map_tap.fn, fn, __ATOMIC_RELEASE);
  e->map_tap.ctx = fn ? ctx : NULL;
  if (was_active && !pthread_equal(pthread_self(), e->thread)) {
    e->map_tap.waiters++;
    while (e->map_tap.active && e->map_tap.active_gen == retire_gen)
      pthread_cond_wait(&e->moved, &e->lock);
    e->map_tap.waiters--;
  }
  pthread_mutex_unlock(&e->lock);
}
uint32_t execMapConvertTapWaiters(Exec *e) {
  if (!e) return 0u;
  pthread_mutex_lock(&e->lock);
  uint32_t w = e->map_tap.waiters;
  pthread_mutex_unlock(&e->lock);
  return w;
}
uint64_t execQueuedCount(Exec *e) {
  if (!e) return 0;
  pthread_mutex_lock(&e->lock);
  uint64_t n = e->non_read_queued;
  pthread_mutex_unlock(&e->lock);
  return n;
}
static int map_only(const ExecStream *s) {
  if (!s || !s->nmaps || s->nops != s->nmaps) return 0;
  for (uint32_t k = 0; k < s->nops; k++) if (s->ops[k].op != EXEC_OP_MAP) return 0;
  return 1;
}
static int valid_queue_for_item(const Exec *e, uint32_t q, const Item *i) {
  if (q < e->title_queues) return i->kind != READ;
  if (q == MAPS)  return i->kind == SUBMIT && map_only(i->stream);
  if (q == MAINT) return i->kind == CONVERT || i->kind == READ || i->kind == SIGNAL;
  return 0;
}
static XnWtWaker g_poke_wk;   // e->lock: who ended the exec thread's idle wait (xn_waketrace.h); its first poke counts
static void poke(Exec *e) { e->news++; if (e->sleeping) { if (xnWtOn() && !g_poke_wk.who) xnWtSignal(XN_WT_EXEC_IDLE, 0, &g_poke_wk); pthread_cond_signal(&e->work); } }        // lock held
static uint64_t put_ex(Exec *e, uint32_t q, Item *i, uint64_t *out_maint_seq);
static uint64_t put(Exec *e, uint32_t q, Item *i) { return put_ex(e, q, i, NULL); }
// Recorder: an item's bulky parts (SUBMIT operands, CONVERT jobs) go out before the lock under a token; the item itself (with its
// arrival) is recorded under the lock, so ITEM records are in arrival order.
static uint64_t rec_item_pre(Item *i) {
  uint64_t tok = xnrecToken();
  if (i->kind == SUBMIT) { xnrecStreamOps(tok, i->stream); xnrecDescRanges(tok, i->stream); }   // no-op unless DESCRANGES is on
  else if (i->kind == CONVERT) xnrecCopies(tok, g_xnrec_reason, i->conv_scope, i->jobs, i->n);
  return tok;
}
static void rec_item_locked(const Item *i, uint32_t q, uint64_t tok) {
  XnrecItem r = {.arrival = i->arrival, .tok = tok, .queue = q, .kind = i->kind};
  switch (i->kind) {
  case SUBMIT: r.a = i->number; r.b = i->stream ? i->stream->nops : 0; r.c = (uint64_t)map_only(i->stream); break;
  case SIGNAL: case WAIT: r.a = (uint64_t)(uintptr_t)i->fence; r.b = i->value; break;
  case WAIT_LABEL: r.a = i->va; r.b = i->mask; r.c = i->at_least; r.d = i->word; r.e = (uint32_t)i->cmp; break;
  case PRESENT: r.a = i->image; r.b = i->token; break;
  case PRESENT2: r.a = i->plane0; r.b = i->plane1; r.c = i->frame_no; break;
  case CONVERT: r.a = i->n; r.d = i->conv_scope; r.e = g_xnrec_reason; break;
  default: break;
  }
  xnrecEmit(XNREC_ITEM, &r, sizeof r);
}
// put_ex's link of i into queue q (under e->lock). Returns 1 when i went in by the gated ahead path (after the queue's leading ahead
// items), else 0 (tail append). An ahead CONVERT linked into MAINT ahead of other items puts the newest maint_seq before older ones:
// maint_conv_unsorted (min_maint_conv_seq_locked's slow path).
static int queue_link_locked(Exec *e, uint32_t q, Item *i) {
  if (__builtin_expect(e->gate && i->ahead, 0)) {
    e->splice_gen++;
    Item **pp = &e->queue[q].head;
    while (*pp && (*pp)->ahead) pp = &(*pp)->next;
    i->next = *pp;
    *pp = i;
    at_set(pp); at_set(&i->next);
    if (!i->next) {
      e->queue[q].tail = &i->next;
      if (q == MAINT) e->maint_tail_item = (i->kind == CONVERT && (i->revive_prio || i->ds_early)) ? i : NULL;
    } else if (q == MAINT && i->kind == CONVERT) {
      e->maint_conv_unsorted = 1;
    }
    return 1;
  }
  i->at = e->queue[q].tail;
  *e->queue[q].tail = i; e->queue[q].tail = &i->next;
  if (q == MAINT) e->maint_tail_item = (i->kind == CONVERT && (i->revive_prio || i->ds_early)) ? i : NULL;
  return 0;
}
// execGate(e, 1)'s promotion of queue q's ahead items to its front, preserving relative order (under e->lock). On MAINT with a non-empty
// rest, older non-ahead CONVERTs then follow newer ahead ones.
static void queue_promote_ahead_locked(Exec *e, uint32_t q) {
  e->splice_gen++;
  Item *ahead_h = NULL, **ahead_t = &ahead_h;
  Item *rest_h = NULL, **rest_t = &rest_h;
  for (Item *it = e->queue[q].head; it; ) {
    Item *nx = it->next;
    it->next = NULL;
    if (it->ahead) { *ahead_t = it; ahead_t = &it->next; }
    else { *rest_t = it; rest_t = &it->next; }
    it = nx;
  }
  if (ahead_h) {
    *ahead_t = rest_h;
    e->queue[q].head = ahead_h;
    e->queue[q].tail = rest_h ? rest_t : ahead_t;
    if (q == MAINT && rest_h) e->maint_conv_unsorted = 1;
  } else {
    e->queue[q].head = rest_h;
    e->queue[q].tail = rest_h ? rest_t : &e->queue[q].head;
  }
  for (Item **at = &e->queue[q].head; *at; at = &(*at)->next) at_set(at);
}
// lock held; the exec thread sleeps with no batch open, and this item was put inside a batch, so nothing woke it.
static void dry_put_locked(Exec *e, uint32_t q, const Item *i) {
  const uint32_t hw = q < e->title_queues ? __atomic_load_n(&e->queue[q].hw_class, __ATOMIC_ACQUIRE) : 3u;
  const uint32_t c = i->kind == SUBMIT && hw < 3u ? hw : 3u;
  e->dry_puts[c]++; e->dry_cur_puts[c]++; e->dry_cur_put_ns[c] += i->submit_ns;
  if (!e->dry_since_ns[c]) e->dry_sleeps[c]++;
  if (!e->dry_since_ns[c] || i->submit_ns < e->dry_since_ns[c]) e->dry_since_ns[c] = i->submit_ns;   // stamped before the lock
}
static void dry_woke_locked(Exec *e) {
  e->asleep_dry = 0;
  uint64_t now = 0, both = 0;
  DryFrame *f = NULL;
  for (uint32_t c = 0; c < 4u; c++) {
    if (!e->dry_since_ns[c]) continue;
    if (!now) now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);   // no put is stamped later: the lock is held
    const uint64_t ns = now - e->dry_since_ns[c];
    e->dry_ns[c] += ns; if (ns > e->dry_max_ns[c]) e->dry_max_ns[c] = ns;
    if (c < 3u) {
      if (!f) {
        const uint64_t f3d = xnProf3dFrame();
        f = &e->dry_ring[(e->dry_frames - 1u) % DRY_RING];
        if (!e->dry_frames || f->f3d != f3d) { f = &e->dry_ring[e->dry_frames++ % DRY_RING]; *f = (DryFrame){.f3d = f3d}; }
      }
      f->lists[c] += e->dry_cur_puts[c]; f->sum_ns[c] += e->dry_cur_puts[c] * now - e->dry_cur_put_ns[c];
      f->held_ns[c] += ns; if (ns > f->max_ns[c]) f->max_ns[c] = ns;
      if (c < 2u && ns > both) both = ns;   // every wait of this sleep ends now, so the longer one covers the other
    }
    e->dry_since_ns[c] = 0; e->dry_cur_puts[c] = 0; e->dry_cur_put_ns[c] = 0;
  }
  if (f) f->union_ns += both;
}
// Is work behind it planned only when exec has done it? A page edit, or a conversion that says so.
static uint64_t put_ex(Exec *e, uint32_t q, Item *i, uint64_t *out_maint_seq) {
  if (out_maint_seq) *out_maint_seq = 0;
  if (!valid_queue_for_item(e, q, i)) {
    if (i->kind == CONVERT) { if (i->on_commit) i->on_commit(i->on_commit_ctx, 0); free(i->jobs); }
    else if (i->kind == FAIL_PRODUCER) free(i->fail_labels);
    free(i); execFault(e, "refused-stream", "queue %u", q); return 0;
  }
  const uint64_t rec_tok = xnrecOn() ? rec_item_pre(i) : 0;
  i->submit_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  i->queue = q; i->next = NULL; pthread_mutex_lock(&e->lock);
  if (dead_load(e) || quit_load(e) || (q == MAINT && i->kind == SIGNAL && submit_halted_load(e))) {
    pthread_mutex_unlock(&e->lock);
    if (i->kind == CONVERT) { if (i->on_commit) i->on_commit(i->on_commit_ctx, 0); free(i->jobs); }
    else if (i->kind == FAIL_PRODUCER) free(i->fail_labels);
    free(i); return 0;
  }
  // Snapshot row_pub_seq before bumping arrivals (SC Dekker pair with execMarkRowPublished) so any row publication with m > i->arrival
  // strictly bumps row_pub_seq above i->row_pub_seq.
  i->row_pub_seq = atomic_load_explicit(&e->row_pub_seq, memory_order_seq_cst);
  i->arrival = __atomic_add_fetch(&e->arrivals, 1ull, __ATOMIC_SEQ_CST); if (i->kind == SUBMIT) i->number = ++e->queue[q].submitted;
  // Track every possible shader-visible heap reader and any conversion
  // outside MAINT (which lacks MAINT's ordering edge to future readers).
  if ((i->kind == SUBMIT && (i->stream->ndraws || i->stream->ndispatches)) ||
      (i->kind == CONVERT && q != MAINT)) e->last_bind_arrival = e->newest_bind = i->arrival;
  if (q == MAPS || q == MAINT || (i->kind == CONVERT) || (i->kind == SUBMIT && map_only(i->stream))) {
    e->last_revive_barrier_arrival = i->arrival;
  }
  if (i->kind == CONVERT) count_exports(i->jobs, i->n, 1);
  if (q == MAINT && i->kind == CONVERT) {
    queue_uploads(i->jobs, i->n, i->arrival);
    up_list_add_locked(e, i, i->jobs, i->n);
    i->maint_seq = ++e->maint_conv_seq;
    if (out_maint_seq) *out_maint_seq = i->maint_seq;
    if (i->revive_prio) e->maint_revive_queued++;
    else if (i->conv_scope == CONV_SCOPE_UPLOAD) __atomic_add_fetch(&e->maint_norm_upload_queued, 1u, __ATOMIC_RELAXED);
    if (i->ds_early) { __atomic_store_n(&e->ds_early_last_arrival_atomic, i->arrival, __ATOMIC_RELEASE); early_uploads(i->jobs, i->n, i->arrival); }
  }
  if (q < MAPS && i->kind == SUBMIT && !map_only(i->stream)) {
    // Put-order window (maint_lo, need_maint_seq]: while execBatchBegin..End is open (multi-list or wait-split ExecuteCommandLists run
    // sharing one sync_tex_all upload), hold maint_title_put_seq until execBatchEnd so every submit in the run shares the upload window.
    i->need_maint_seq = e->maint_conv_seq;
    i->maint_lo = e->maint_title_put_seq;
    if (e->batch_depth > 0) {
      if (i->need_maint_seq > e->maint_batch_hi) e->maint_batch_hi = i->need_maint_seq;
    } else {
      e->maint_title_put_seq = i->need_maint_seq;
    }
  }
  if (q == MAINT && i->kind == SIGNAL) i->need_maint_seq = e->maint_conv_seq;
  if (e->c.edit_queued && i->kind == SUBMIT && i->stream->nmaps)
    for (uint32_t k = 0; k < i->stream->nops; k++) {
      if (i->stream->ops[k].op != EXEC_OP_MAP) continue;
      const ExecMap *m = &i->stream->maps[i->stream->ops[k].at];
      e->c.edit_queued(e->c.ctx, m->va, i->stream->page_list + m->first_page, m->pages);
    }
  if (i->kind != READ && i->kind != FAIL_PRODUCER && i->kind != RESET_QUEUE) e->non_read_queued++;
  if ((i->kind == SIGNAL || i->kind == WAIT) && i->fence) { i->cpu_seq = i->fence->cpu_seq; i->reset_seq = i->fence->reset_seq; }
  if (i->kind == WAIT && i->fence) { i->fence->queued_waits++; i->fence->waits_on[wait_slot(e, q)]++; }
  uint64_t ret = (i->kind == SUBMIT) ? i->number : 1ull;
  if (rec_tok) rec_item_locked(i, q, rec_tok);
  if (queue_link_locked(e, q, i)) {
    poke(e);
  } else {
    if (e->batch_depth == 0 ||
        i->kind == WAIT || i->kind == WAIT_LABEL ||
        (i->kind == SIGNAL && i->fence &&
         (i->fence->notes != NULL || i->fence->queued_waits > 0u ||
          __atomic_load_n(&i->fence->poll_flush, __ATOMIC_ACQUIRE) != 0u)))
      poke(e);
    else if (i->ahead) {
      // Its caller sleeps until it has run (execConvertSync, execMapSync, execReadTexture), maybe with a lock that the thread
      // with the open batch needs before it can close it. So the end of the batch must not be what wakes exec.
      __atomic_add_fetch(&e->n.batch_wakes, 1u, __ATOMIC_RELAXED);
      if (e->sleeping) __atomic_add_fetch(&e->n.batch_wakes_asleep, 1u, __ATOMIC_RELAXED);
      poke(e);
    }
    else {
      if (e->asleep_dry) dry_put_locked(e, q, i);
      e->news++;
    }
  }
  if (__builtin_expect(e->up_idx_check, 0) && q == MAINT) up_lists_verify_locked(e);
  pthread_mutex_unlock(&e->lock); return ret;
}
static Item *item(uint32_t kind) { Item *i = calloc(1, sizeof *i); if (!i) abort(); i->kind = kind; return i; }
static Label **label(Exec *e, uint64_t va) { Label **l = &e->labels[(va >> 2) * 0x9e3779b97f4a7c15ull >> 52]; while (*l && (*l)->va != va) l = &(*l)->next; return l; }
#ifdef EXEC_CHECKED
static uint64_t sum(const ExecStream *s) {
  uint64_t h = 1469598103934665603ull;
#define ADD(p, n) for (size_t k = 0, b = (size_t)(n); k < b; k++) h = (h ^ ((const uint8_t *)(p))[k]) * 1099511628211ull
#define ARR(n, p) if (s->p) ADD(s->p, s->n * sizeof *s->p)
  ADD(s, sizeof *s); ARR(nops, ops); ARR(npasses, passes); ARR(ndraws, draws); ARR(ndispatches, dispatches); ARR(ncopies, copies); ARR(nclears, clears); ARR(nrects, rects); ARR(nbarriers, barriers);
  ARR(nlabels, labels); ARR(nresolves, resolves); ARR(nmaps, maps); ARR(npage_list, page_list); ARR(nrasters, rasters); ARR(nbinds, binds); ARR(upload_bytes, upload);
  ARR(nbuild_as, build_as); ARR(ncopy_as, copy_as); ARR(nrt_geoms, rt_geoms); ARR(nbar_ranges, bar_ranges); return h;
}
#else
static uint64_t sum(const ExecStream *s) { (void)s; return 0; }
#endif
uint64_t execSubmit(Exec *e, uint32_t q, ExecStream *s) { Item *i = item(SUBMIT); i->stream = s; i->sum = sum(s); return put(e, q, i); }
void execQueueFailProducerLabels(Exec *e, uint32_t q, const ExecLabel *labels, uint32_t nlabels) {
  if (!e || q >= e->title_queues) return;
  Item *i = item(FAIL_PRODUCER);
  if (labels && nlabels > 0) {
    i->fail_labels = malloc((size_t)nlabels * sizeof *i->fail_labels);
    if (i->fail_labels) {
      memcpy(i->fail_labels, labels, (size_t)nlabels * sizeof *i->fail_labels);
      i->nfail_labels = nlabels;
    }
  }
  (void)put(e, q, i);
}
void execQueueFailProducer(Exec *e, uint32_t q) {
  execQueueFailProducerLabels(e, q, NULL, 0u);
}
void execQueueReset(Exec *e, uint32_t q) {
  if (!e || q >= e->title_queues) return;
  Item *i = item(RESET_QUEUE);
  (void)put(e, q, i);
}
void execBatchBegin(Exec *e) {
  if (!e) return;
  pthread_mutex_lock(&e->lock);
  e->batch_depth++;
  pthread_mutex_unlock(&e->lock);
}
void execBatchEnd(Exec *e) {
  if (!e) return;
  pthread_mutex_lock(&e->lock);
  if (e->batch_depth > 0 && --e->batch_depth == 0) {
    if (e->maint_batch_hi > e->maint_title_put_seq) e->maint_title_put_seq = e->maint_batch_hi;
    e->maint_batch_hi = 0;
    maint_upload_fails_prune_locked(e);
    poke(e);
  }
  pthread_mutex_unlock(&e->lock);
}
typedef struct {
  Exec *e;
  pthread_mutex_t m;
  pthread_cond_t c;
  int status; // 0=pending, 1=applied, -1=cancelled/dead
} ExecMapWait;
static void map_sync_done(ExecStream *s, void *ctx) {
  (void)s;
  ExecMapWait *w = (ExecMapWait *)ctx;
  pthread_mutex_lock(&w->e->lock);
  int bad = dead_load(w->e) || quit_load(w->e) || w->e->last_stream_failed;
  pthread_mutex_unlock(&w->e->lock);
  pthread_mutex_lock(&w->m);
  w->status = bad ? -1 : 1;
  pthread_cond_signal(&w->c);
  pthread_mutex_unlock(&w->m);
}
int execMapSync(Exec *e, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages) {
  if (!e || !nmaps || !npages) return 1;
  uint64_t t0 = xnProfNowNs();
  ExecOp *ops = malloc((size_t)nmaps * sizeof(ExecOp));
  uint32_t *copy = malloc((size_t)npages * sizeof(uint32_t));
  if (!ops || !copy) { free(ops); free(copy); return 0; }
  for (uint32_t i = 0; i < nmaps; i++) ops[i] = (ExecOp){EXEC_OP_MAP, i};
  if (pages) memcpy(copy, pages, (size_t)npages * sizeof(uint32_t));
  else for (uint32_t i = 0; i < npages; i++) copy[i] = MEM_NONE;
  uint32_t pre_fresh = 0, pre_same = 0, pre_replace = 0, pre_unmap = 0, pre_none = 0;
  int sample_pre = (xnProf3dFrame() >= 1);
  if (sample_pre) {
    for (uint32_t i = 0; i < nmaps; i++) {
      for (uint32_t p = 0; p < maps[i].pages; p++) {
        uint32_t want = pages ? pages[maps[i].first_page + p] : MEM_NONE;
        uint32_t have = memGpuPageAt(e->mem, maps[i].va + (uint64_t)p * MEM_PAGE);
        if (want == MEM_NONE) { if (have == MEM_NONE) pre_none++; else pre_unmap++; }
        else if (have == MEM_NONE) pre_fresh++;
        else if (have == want) pre_same++;
        else pre_replace++;
      }
    }
  }
  ExecMapWait w = {.e = e, .m = PTHREAD_MUTEX_INITIALIZER, .c = PTHREAD_COND_INITIALIZER, .status = 0};
  ExecStream s = {.version = EXEC_VERSION, .nops = nmaps, .ops = ops, .nmaps = nmaps, .maps = maps,
                  .npage_list = npages, .page_list = copy, .done = map_sync_done, .ctx = &w};
  Item *mi = item(SUBMIT); mi->stream = &s; mi->sum = sum(&s); mi->ahead = 1;
  uint64_t sub = put(e, MAPS, mi); // dedicated maps queue so held label waits on queue 0 never deadlock page maps
  if (sub) {
    pthread_mutex_lock(&w.m);
    while (!w.status) pthread_cond_wait(&w.c, &w.m);
    pthread_mutex_unlock(&w.m);
  }
  pthread_mutex_destroy(&w.m);
  pthread_cond_destroy(&w.c);
  free(ops);
  free(copy);
  uint64_t map_dt = xnProfNowNs() - t0;
  xnProfAddMapSync(map_dt);
  if (map_dt >= 15000000ull && xnProf3dFrame() >= 1) {
    static _Atomic uint32_t map_log_n = 0;
    if (atomic_fetch_add_explicit(&map_log_n, 1, memory_order_relaxed) < 40u) {
      pthread_mutex_lock(&e->lock);
      uint64_t inflight = e->committed > e->ended ? (e->committed - e->ended) : 0;
      pthread_mutex_unlock(&e->lock);
      fprintf(stderr, "[MAP_SLOW f3d=%llu] dt=%.1fms nmaps=%u npages=%u fresh=%u same=%u repl=%u unmap=%u none=%u inflight=%llu va0=0x%llx\n",
              (unsigned long long)xnProf3dFrame(), (double)map_dt / 1e6, nmaps, npages,
              pre_fresh, pre_same, pre_replace, pre_unmap, pre_none,
              (unsigned long long)inflight, (unsigned long long)maps[0].va);
    }
  }
  return sub && w.status == 1;
}
typedef struct {
  ExecOp *ops;
  ExecMap *maps;
  uint32_t *pages;
  ExecStream s;
  void (*done)(void *);
  ExecMapAsyncExFn done_ex;
  void *ctx;
  // Written before execSubmit and read by the exec thread only. bounded / bound_A: a conflict-flushed held unmap (execMapsEpochBound).
  // group_pages: the page count of a request that may be grouped (0: never), see maps_group_pages.
  uint64_t bound_A;
  uint32_t group_pages, along;   // along, early: execMapsEpochEarly
  uint8_t bounded, early;
} ExecMapAsyncReq;
// A group is one edit ticket: at most 1,024 pages, 32 requests (try_async_pages) and 256 runs (range_fence's cap).
enum { MAPS_GROUP_PAGES = 1024, MAPS_GROUP_RUNS = 256 };
#define MF_ADD(e, f, n) (void)__atomic_add_fetch(&(e)->mf.f, (uint64_t)(n), __ATOMIC_RELAXED)
// The request's page count if it may share an edit ticket: no unmap entry, within the caps, and its runs name the page list exactly once,
// in order (so runs and pages can be appended to a group as they are). Else 0.
static uint32_t maps_group_pages(const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages) {
  if (!pages || !nmaps || nmaps > MAPS_GROUP_RUNS || !npages || npages > MAPS_GROUP_PAGES) return 0;
  uint32_t at = 0;
  for (uint32_t i = 0; i < nmaps; i++) {
    if (!maps[i].pages || maps[i].pages > npages - at || maps[i].first_page != at) return 0;
    at += maps[i].pages;
  }
  if (at != npages) return 0;
  for (uint32_t i = 0; i < npages; i++) if (pages[i] == MEM_NONE) return 0;
  return npages;
}
static void maps_note_request(Exec *e, const uint32_t *pages, uint32_t npages, int ex) {
  if (ex) { MF_ADD(e, req_ex, 1); return; }
  if (!pages) { MF_ADD(e, req_unmap, 1); return; }
  for (uint32_t i = 0; i < npages; i++) if (pages[i] == MEM_NONE) { MF_ADD(e, req_unmap, 1); return; }
  const int b = npages <= 1u ? 0 : npages <= 4u ? 1 : npages <= 16u ? 2 : npages <= 64u ? 3 : npages <= 256u ? 4 : 5;
  MF_ADD(e, req_hist[b], 1);
}
// See exec_maps_hold.h. Per thread: the hold's sends run on the thread that flushes, inside h->send.
static _Thread_local struct { Exec *e; const ExecMap *maps; uint64_t A; } t_epoch_bound;
void execMapsEpochBound(Exec *e, const ExecMap *maps, uint64_t A) {
  t_epoch_bound.e = maps ? e : NULL; t_epoch_bound.maps = maps; t_epoch_bound.A = A;
}
static _Thread_local struct { uint32_t along; uint8_t kind; } t_epoch_early;
void execMapsEpochEarly(uint32_t along, uint8_t kind) { t_epoch_early.along = along; t_epoch_early.kind = kind; }
uint64_t g_exec_early_edit;
static void map_async_done(ExecStream *s, void *ctx) {
  (void)s;
  ExecMapAsyncReq *r = (ExecMapAsyncReq *)ctx;
  int ok = g_exec_stream_done_ok;
  uint64_t ticket = g_exec_stream_done_ticket;
  if (r->done_ex) r->done_ex(r->ctx, ok, ticket);
  else if (r->done) r->done(r->ctx);
  free(r->ops);
  free(r->maps);
  free(r->pages);
  free(r);
}
static int exec_map_async_impl(Exec *e, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages,
                               void (*done)(void *), ExecMapAsyncExFn done_ex, void *ctx, uint32_t flags,
                               const uint64_t *bound_A) {
  ExecMapAsyncReq *r = calloc(1, sizeof *r);
  if (!r) return 0;
  r->ops = malloc((size_t)nmaps * sizeof(ExecOp));
  r->maps = malloc((size_t)nmaps * sizeof(ExecMap));
  r->pages = malloc((size_t)npages * sizeof(uint32_t));
  if (!r->ops || !r->maps || !r->pages) { free(r->ops); free(r->maps); free(r->pages); free(r); return 0; }
  for (uint32_t i = 0; i < nmaps; i++) r->ops[i] = (ExecOp){EXEC_OP_MAP, i};
  memcpy(r->maps, maps, (size_t)nmaps * sizeof(ExecMap));
  if (pages) memcpy(r->pages, pages, (size_t)npages * sizeof(uint32_t));
  else for (uint32_t i = 0; i < npages; i++) r->pages[i] = MEM_NONE;
  r->done = done; r->done_ex = done_ex; r->ctx = ctx;
  if (bound_A) { r->bounded = 1; r->bound_A = *bound_A; r->along = t_epoch_early.along; r->early = t_epoch_early.kind; }
  if (!done_ex && !flags) r->group_pages = maps_group_pages(maps, nmaps, pages, npages);
  maps_note_request(e, pages, npages, done_ex != NULL);
  r->s = (ExecStream){.version = EXEC_VERSION, .flags = flags, .nops = nmaps, .ops = r->ops, .nmaps = nmaps, .maps = r->maps,
                      .npage_list = npages, .page_list = r->pages, .done = map_async_done, .ctx = r};
  uint64_t sub = execSubmit(e, MAPS, &r->s);
  if (!sub) { free(r->ops); free(r->maps); free(r->pages); free(r); return 0; }
  return 1;
}
int execMapAsync(Exec *e, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages, void (*done)(void *), void *ctx) {
  if (!e || !nmaps || !npages) { if (done) done(ctx); return 1; }
  return exec_map_async_impl(e, maps, nmaps, pages, npages, done, NULL, ctx, 0u, NULL);
}
int execMapAsyncEx(Exec *e, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages,
                   ExecMapAsyncExFn done, void *ctx) {
  if (!e || !maps || !nmaps || !npages) return 0;
  return exec_map_async_impl(e, maps, nmaps, pages, npages, NULL, done, ctx, 0u, NULL);
}
// The only producer of EXEC_MAPS_VA_FREE (gfx_device.c, gfxVaFree's deferred unmaps; see exec_dev.h).
int execMapAsyncVaFree(Exec *e, const ExecMap *maps, uint32_t nmaps, uint32_t npages, int proven,
                       ExecMapAsyncExFn done, void *ctx) {
  if (!e || !maps || !nmaps || !npages) return 0;
  const int ok = exec_map_async_impl(e, maps, nmaps, NULL, npages, NULL, done, ctx, proven ? (uint32_t)EXEC_MAPS_VA_FREE : 0u, NULL);
  if (ok) __atomic_add_fetch(proven ? &e->p2.maps_va_free_proven : &e->p2.maps_va_free_unproven, 1ull, __ATOMIC_RELAXED);
  return ok;
}
// Armed only where map_run_narrow can ever narrow (fixed at init: > 1 HW queue): elsewhere gfx's gate would only
// delay reclamation.
int execMapsLiveNarrowOn(Exec *e) {
  return e && e->n_hw > 1u;
}
// The only producer of EXEC_MAPS_EPOCH (xnative_run.m's held guest pure unmaps; see exec_dev.h).
int execMapAsyncEpoch(Exec *e, const ExecMap *maps, uint32_t nmaps, uint32_t npages, int proven,
                      ExecMapAsyncExFn done, void *ctx) {
  if (!e || !maps || !nmaps || !npages) return 0;
  // The bound is this call's only if the hold set it for exactly this item, on this thread; used once.
  uint64_t A = 0;
  const int bounded = !proven && t_epoch_bound.e == e && t_epoch_bound.maps == maps;
  if (bounded) { A = t_epoch_bound.A; execMapsEpochBound(NULL, NULL, 0); }
  const int ok = exec_map_async_impl(e, maps, nmaps, NULL, npages, NULL, done, ctx, proven ? (uint32_t)EXEC_MAPS_EPOCH : 0u,
                                     bounded ? &A : NULL);
  if (ok && proven) __atomic_add_fetch(&e->p2.maps_epoch_proven, 1ull, __ATOMIC_RELAXED);
  return ok;
}
void execMapsFoldStats(Exec *e, ExecMapsFoldStats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!e) return;
  _Static_assert(sizeof(ExecMapsFoldStats) % sizeof(uint64_t) == 0, "ExecMapsFoldStats is all uint64_t");
  const uint64_t *src = (const uint64_t *)&e->mf; uint64_t *dst = (uint64_t *)out;
  for (size_t k = 0; k < sizeof *out / sizeof(uint64_t); k++) dst[k] = __atomic_load_n(&src[k], __ATOMIC_RELAXED);
}
void execTestMapsFoldNeg(Exec *e, uint32_t mask) { if (e) __atomic_store_n(&e->mf_neg, mask, __ATOMIC_RELAXED); }
void execMapsEpochNote(Exec *e, int why, uint64_t hold_ns) {
  if (!e) return;
  if (why >= 0 && why < EXEC_MEP_WHY_N) __atomic_add_fetch(&e->p2.maps_epoch_unproven[why], 1ull, __ATOMIC_RELAXED);
  uint64_t cur = __atomic_load_n(&e->p2.maps_epoch_hold_ns_max, __ATOMIC_RELAXED);
  while (hold_ns > cur && !__atomic_compare_exchange_n(&e->p2.maps_epoch_hold_ns_max, &cur, hold_ns, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}
int execMapsEpochEnded(Exec *e, uint64_t E) {
  if (!e) return 0;
  if (__atomic_load_n(&e->up_neg, __ATOMIC_RELAXED) & EXEC_UP_NEG_EPOCH_EARLY) return 1;   // negative control only
  return __atomic_load_n(&e->ended, __ATOMIC_ACQUIRE) >= E;
}
void execSignal(Exec *e, uint32_t q, ExecFence *f, uint64_t v) { Item *i = item(SIGNAL); i->fence = f; i->value = v; put(e, q, i); }
int execSignalMaint(Exec *e, ExecFence *f, uint64_t v) {
  if (!e || !f) return 0;
  Item *i = item(SIGNAL); i->fence = f; i->value = v;
  return put(e, MAINT, i) != 0;
}
int execSignalMaintOwned(Exec *e, ExecFence *f, uint64_t v, uint64_t own_lo, uint64_t own_hi) {
  if (!e || !f) return 0;
  Item *i = item(SIGNAL); i->fence = f; i->value = v;
  i->owned_sig = 1;
  if (own_lo && own_hi >= own_lo) { i->own_lo = own_lo; i->own_hi = own_hi; }
  return put(e, MAINT, i) != 0;
}
void execWait(Exec *e, uint32_t q, ExecFence *f, uint64_t v) { Item *i = item(WAIT); i->fence = f; i->value = v; put(e, q, i); }
void execWaitLabelPred(Exec *e, uint32_t q, uint64_t va, uint32_t bytes, uint64_t mask, ExecCmp cmp, uint64_t v) {
  if ((bytes != 4 && bytes != 8) || va % 4) { execFault(e, "refused-stream", "a wait for a label of %u bytes at 0x%llx", bytes, (unsigned long long)va); return; }
  Item *i = item(WAIT_LABEL); i->va = va; i->word = bytes; i->mask = mask; i->cmp = cmp; i->at_least = v; put(e, q, i);
}
void execWaitLabel(Exec *e, uint32_t q, uint64_t va, uint32_t bytes, uint64_t v) {
  execWaitLabelPred(e, q, va, bytes, ~0ull, EXEC_CMP_GE, v);
}
void execPresent(Exec *e, uint32_t q, ExecHandle image, const int32_t src[4], uint32_t interval, uint64_t token) {
  ExecObject *o = execObject(image); if (!o || o->kind != EXEC_TEXTURE) { execFault(e, "dead-handle", "present of %u", image); return; }
  Item *i = item(PRESENT); i->image = image; memcpy(i->src, src, sizeof i->src); i->interval = interval; i->token = token; put(e, q, i);
}
void execPresentPlanesEx(Exec *e, uint32_t q, ExecHandle plane0, ExecHandle plane1, uint64_t frame_no, uint32_t flags) {
  if (!e) return;
  if (flags & ~(uint32_t)EXEC_PRESENT2_KNOWN) {
    execFault(e, "refused-stream", "execPresentPlanesEx unknown flags 0x%x", flags);
    return;
  }
  if (!plane0 && !plane1) return;
  ExecObject *o0 = plane0 ? execObject(plane0) : NULL;
  ExecObject *o1 = plane1 ? execObject(plane1) : NULL;
  ExecHandle h0 = (o0 && o0->kind == EXEC_TEXTURE) ? plane0 : 0;
  ExecHandle h1 = (o1 && o1->kind == EXEC_TEXTURE) ? plane1 : 0;
  if (!h0 && !h1) return;
  Item *i = item(PRESENT2);
  i->plane0 = h0; i->plane1 = h1; i->frame_no = frame_no; i->p2_flags = flags;
  put(e, q, i);
}
void execPresentPlanes(Exec *e, uint32_t q, ExecHandle plane0, ExecHandle plane1, uint64_t frame_no) {
  execPresentPlanesEx(e, q, plane0, plane1, frame_no, 0u);
}
void *execTextureNative(ExecHandle h) {
  ExecObject *o = execObject(h);
  return (o && o->kind == EXEC_TEXTURE) ? o->object : NULL;
}
uint32_t execTextureUsage(ExecHandle h) {
  ExecObject *o = execObject(h);
  return (o && o->kind == EXEC_TEXTURE) ? __atomic_load_n(&o->usage, __ATOMIC_ACQUIRE) : 0u;
}
uint32_t execTextureShows(ExecHandle h, uint32_t level) {
  const ExecObject *o = execObject(h);
  if (!o || o->lazy || !o->object || (o->by_level && o->sh_from >= o->sh_to)) return 0;
  return o->by_level && (level < o->sh_from || level >= o->sh_to) ? 1 : 2;
}
uint32_t execTextureFormat(ExecHandle h) {
  ExecObject *o = execObject(h);
  if (!o || o->kind != EXEC_TEXTURE) return 0u;
  if (o->view && o->parent) {
    ExecObject *p = execObject(o->parent);
    return (p && p->kind == EXEC_TEXTURE) ? p->format : 0u;
  }
  return o->format;
}
int execSupportsAtomic64(Exec *e) { return e && e->dev.atomic64 ? 1 : 0; }
_Thread_local ExecStageSaid t_exec_stage;
static void resolve_readers_locked(Exec *e);
// Can unfinished work read a row that is in a shader-visible slot since `shown`? Which rows work reads is not known, only that work put
// before the row was in a slot cannot.
static int row_in_use_locked(Exec *e, uint64_t shown) {
  if (!shown || e->newest_bind < shown) return 0;
  resolve_readers_locked(e);
  return e->last_bind_arrival || e->last_bind_ticket > e->ended;
}
// [PUB_WHY]: a row was staged. Work put while that was done, by another thread, may have read it already: counted, and the first 8 textures named.
static void pub_staged(Exec *e, ExecHandle upload, uint32_t row, uint64_t shown) {
  const ExecStageSaid said = t_exec_stage;
  pthread_mutex_lock(&e->lock);
  e->pub_ok[said.old]++;
  if (row_in_use_locked(e, shown)) {
    e->pub_used[0]++; e->pub_used[1] += said.again;
    uint32_t k = 0;
    while (k < e->pub_told && e->pub_tex[k] != upload) k++;
    const ExecObject *o = execObjectRaw(upload);
    if (k == e->pub_told && k < 8 && o) {
      e->pub_tex[e->pub_told++] = upload;
      uint64_t va = 0;
      for (uint32_t i = 0; i < e->nconv_vas && !va; i++) if (e->conv_vas[i].texture == upload && !e->conv_vas[i].to_title) va = e->conv_vas[i].va;
      for (const Item *it = e->queue[MAINT].head; it && !va; it = it->next)
        if (it->kind == CONVERT) for (uint32_t i = 0; i < it->n && !va; i++) if (it->jobs[i].texture == upload && !it->jobs[i].to_title) va = it->jobs[i].va;
      fprintf(stderr, "[PUB_WHY] f3d=%llu a staged row may be in use: row %u of texture %u, %ux%u format %u, upload from 0x%llx; in a slot since %llu, newest work %llu, staged before: %u\n",
              (unsigned long long)xnProf3dFrame(), row, upload, o->width, o->height, o->format, (unsigned long long)va, (unsigned long long)shown, (unsigned long long)e->newest_bind, said.again);
    }
  }
  pthread_mutex_unlock(&e->lock);
}
int execStageViewRowForUpload(Exec *e, ExecHandle upload, uint32_t new_row, uint32_t new_gen, uint32_t old_row, uint32_t old_gen, uint64_t shown) {
  const ExecStageSaid before = t_exec_stage;           // a refusal that nobody has waited for yet: gfx's try with the shared row
  t_exec_stage = (ExecStageSaid){.old = old_row ? EXEC_OLD_ROW : old_gen ? EXEC_OLD_UNREAD : EXEC_OLD_EMPTY, .old_row = old_row, .old_gen = old_gen, .upload = upload};
  if (before.why && !shown && before.upload == upload && before.old_row == old_row && before.old_gen == old_gen) { t_exec_stage.first_why = before.why; t_exec_stage.shared = before.pair; }
  if (!e || !upload || !new_row || !e->dev.stage_view_row) return 0;
  pthread_mutex_lock(&e->lock);
  t_exec_stage.at = e->arrivals;
  t_exec_stage.newest = e->newest_bind;
  const int used = row_in_use_locked(e, shown);
  pthread_mutex_unlock(&e->lock);
  if (used) t_exec_stage.why = EXEC_NS_IN_USE;
  if (used && e->pub_on && old_row && e->dev.row_pair) e->dev.row_pair(e->dev.self, old_row, old_gen, new_row, new_gen);
  int ok = !used && e->dev.stage_view_row(e->dev.self, upload, new_row, new_gen, old_row, old_gen);
  if (ok && e->pub_on) pub_staged(e, upload, new_row, shown);
  return ok;
}
static void note_kept_jobs(XnConvSrc src, const ExecConvert *jobs, uint32_t n) {
  uint64_t bytes = 0;
  uint32_t up = 0;
  for (uint32_t i = 0; i < n; i++) if (!jobs[i].to_title) { bytes += jobs[i].bytes; up++; }
  xnProfAddConvSrc(src, bytes, up);
  for (uint32_t i = 0; i < n; i++) {
    xnHSeedNoteKept(jobs[i].to_title ? XN_H_SEED_WB : XN_H_SEED_UP, jobs[i].texture, jobs[i].va, jobs[i].bytes);
  }
}
void execConvert(Exec *e, const ExecConvert *jobs, uint32_t n) {
  if (!n) return;
  note_kept_jobs(XN_CONV_OTHER, jobs, n);
  Item *i = item(CONVERT); i->jobs = malloc(n * sizeof *jobs); if (!i->jobs) abort();
  memcpy(i->jobs, jobs, n * sizeof *jobs); i->n = n; i->done = NULL; i->conv_scope = CONV_SCOPE_MAINT_FENCE; i->queued_by = __builtin_return_address(0); put(e, MAINT, i);
}
void execConvertMaintUpload(Exec *e, const ExecConvert *jobs, uint32_t n) {
  if (!e || !n) return;
  note_kept_jobs(XN_CONV_SUBMIT, jobs, n);
  Item *i = item(CONVERT); i->jobs = malloc(n * sizeof *jobs); if (!i->jobs) abort();
  memcpy(i->jobs, jobs, n * sizeof *jobs); i->n = n; i->done = NULL; i->conv_scope = CONV_SCOPE_UPLOAD; i->cpu_authored = 1; i->queued_by = __builtin_return_address(0); put(e, MAINT, i);
}
uint32_t g_xn_choose_fast = 3;   // bits, see exec.h; XNATIVE_CHOOSE_FAST=0 turns them off
static int g_conv_box_check;   // XNATIVE_UP_IDX_CHECK=1: a kept range is worked out again whenever it is asked for, a difference aborts; and it is there before every change, so that a change which leaves it is found
static const Item *conv_box(const Item *ci);
static int item_append_jobs_locked(Exec *e, Item *ti, const ExecConvert *jobs, uint32_t n, uint64_t add_bytes, uint32_t rcap) {
  const uint32_t need = ti->n + n;
  if (__builtin_expect(g_conv_box_check, 0)) conv_box(ti);
  if (need > ti->jobs_cap) {
    uint32_t nc = ti->jobs_cap ? ti->jobs_cap : ti->n;
    if (nc < 16u) nc = 16u;
    while (nc < need) {
      if (nc >= rcap / 2u) { nc = rcap; break; }
      nc *= 2u;
    }
    if (nc < need) nc = need;
    ExecConvert *nj = realloc(ti->jobs, (size_t)nc * sizeof *nj);
    if (!nj) return 0;
    ti->jobs = nj;
    ti->jobs_cap = nc;
  }
  memcpy(ti->jobs + ti->n, jobs, (size_t)n * sizeof *jobs);
  queue_uploads(jobs, n, ti->arrival);
  up_list_add_locked(e, ti, jobs, n);
  if (ti->ds_early) early_uploads(jobs, n, ti->arrival);
  count_exports(jobs, n, 1);
  ti->n = need;
  if (e->splice_memo != 3) ti->bx_n = 0;   // 3: the --neg control, a range that misses the new jobs
  if (ti->sc_state != 2u) ti->sc_state = 0;   // the new jobs are unproven
  ti->sc_q = 0; ti->sc_from = 0;
  ti->jobs_bytes += add_bytes;
  return 1;
}
void execConvertMaintEarlyRo(Exec *e, const ExecConvert *jobs, uint32_t n) {
  if (!e || !n) return;
  note_kept_jobs(XN_CONV_EARLY, jobs, n);
  // Coalesce consecutive DirectStorage early RO uploads into the tail MAINT item (jobs_cap doubles; only when arrival, row_pub_seq and
  // ds_early_vis_arrival are equivalent).
  const uint32_t rcap = e->revive_coal_cap;
  const uint64_t add_bytes = up_jobs_total_bytes(jobs, n);
  if (!xnrecOn() && n < rcap && add_bytes <= (64ull << 20)) {
    pthread_mutex_lock(&e->lock);
    Item *ti = e->maint_tail_item;
    const uint64_t cur_pub = atomic_load_explicit(&e->row_pub_seq, memory_order_seq_cst);
    if (!dead_load(e) && !quit_load(e) && ti && ti->kind == CONVERT && ti->ds_early && !ti->revive_prio &&
        ti->conv_scope == CONV_SCOPE_UPLOAD && ti->cpu_authored && !ti->done && !ti->on_commit &&
        ti->arrival == e->arrivals &&
        ti->arrival > e->ds_early_vis_arrival && ti->row_pub_seq == cur_pub &&
        ti->n + n <= rcap && ti->jobs_bytes + add_bytes <= (64ull << 20)) {
      if (item_append_jobs_locked(e, ti, jobs, n, add_bytes, rcap)) {
        __atomic_add_fetch(&e->revive_coal_jobs, (uint64_t)n, __ATOMIC_RELAXED);
        if (e->batch_depth == 0) poke(e); else e->news++;
        pthread_mutex_unlock(&e->lock);
        return;
      }
    }
    pthread_mutex_unlock(&e->lock);
  }
  Item *i = item(CONVERT); i->jobs = malloc(n * sizeof *jobs); if (!i->jobs) abort();
  memcpy(i->jobs, jobs, n * sizeof *jobs); i->n = n; i->jobs_cap = n; i->jobs_bytes = add_bytes;
  i->done = NULL; i->conv_scope = CONV_SCOPE_UPLOAD; i->cpu_authored = 1; i->ds_early = 1; i->queued_by = __builtin_return_address(0); put(e, MAINT, i);
}
int execStageOwnHelps(void) {
  const uint8_t w = t_exec_stage.why;
  return w == EXEC_NS_IN_USE || w == EXEC_NS_NEW_PATCH || w == EXEC_NS_OTHER_OLD || w == EXEC_NS_OTHER_EMPTY;
}
uint32_t execStageWhy(void) { return t_exec_stage.why; }
static void promote_ds_early_hw2_locked(Exec *e, int mark_vis) {
  if (mark_vis && e->arrivals > e->ds_early_vis_arrival) {
    e->ds_early_vis_arrival = e->arrivals;
    __atomic_store_n(&e->ds_early_vis_arrival_atomic, e->ds_early_vis_arrival, __ATOMIC_RELEASE);
  }
  uint64_t pend = e->ds_early_hw2_pending;
  if (pend > 0ull) {
    e->ds_early_hw2_pending = 0ull;
    __atomic_store_n(&e->ds_early_hw2_pending_atomic, 0ull, __ATOMIC_RELEASE);
    if (pend <= e->ended) {
      __atomic_add_fetch(&e->ds_early_hw2_promoted_done, 1ull, __ATOMIC_RELAXED);
    } else {
      hwsync_set(&e->queue[MAINT].sync, 2, pend);
      __atomic_add_fetch(&e->ds_early_hw2_promoted_wait, 1ull, __ATOMIC_RELAXED);
    }
  }
}
void execPromoteDsEarlyHw2(Exec *e, int mark_vis) {
  if (!e) return;
  const uint64_t pend_a = __atomic_load_n(&e->ds_early_hw2_pending_atomic, __ATOMIC_ACQUIRE);
  if (!mark_vis) {
    if (pend_a == 0ull) return;
  } else if (pend_a == 0ull) {
    // No lock when no ds_early upload is pending or newer than vis_arrival.
    const uint64_t last_a = __atomic_load_n(&e->ds_early_last_arrival_atomic, __ATOMIC_ACQUIRE);
    const uint64_t vis_a = __atomic_load_n(&e->ds_early_vis_arrival_atomic, __ATOMIC_ACQUIRE);
    if (last_a <= vis_a) return;
  }
  pthread_mutex_lock(&e->lock);
  promote_ds_early_hw2_locked(e, mark_vis);
  pthread_mutex_unlock(&e->lock);
}
uint64_t execDsEarlyForTex(Exec *e) { return e ? __atomic_load_n(&e->ds_early_for_tex, __ATOMIC_RELAXED) : 0ull; }
void execPromoteDsEarlyForTex(Exec *e, ExecHandle h) {
  const ExecObject *o = e && h ? execObject(h) : NULL, *p = o && o->parent ? execObject(o->parent) : NULL;
  if (!o) return;
  uint64_t last = atomic_load_explicit(&o->early_last, memory_order_acquire);
  if (p) { const uint64_t of = atomic_load_explicit(&p->early_last, memory_order_acquire); if (of > last) last = of; }
  if (!last) return;
  // Newer than what was brought back last: its ticket may not be known yet. Else only a ticket can be left out that is known.
  const int fresh = last > __atomic_load_n(&e->ds_early_vis_arrival_atomic, __ATOMIC_ACQUIRE);
  if (!fresh) {
    if (!__atomic_load_n(&e->ds_early_hw2_pending_atomic, __ATOMIC_ACQUIRE)) return;
    // Something is left out: this texture's? flush_batch notes the left out ticket and the textures' stamps under one hold of the lock.
    pthread_mutex_lock(&e->lock);
    uint64_t of = atomic_load_explicit(&o->last_upload_hw2_ev, memory_order_acquire);
    if (p) { const uint64_t t = atomic_load_explicit(&p->last_upload_hw2_ev, memory_order_acquire); if (t > of) of = t; }
    const int mine = e->ds_early_hw2_pending != 0ull && of > e->ended;
    if (mine) promote_ds_early_hw2_locked(e, 0);
    pthread_mutex_unlock(&e->lock);
    if (mine) __atomic_add_fetch(&e->ds_early_for_tex, 1ull, __ATOMIC_RELAXED);
    return;
  }
  __atomic_add_fetch(&e->ds_early_for_tex, 1ull, __ATOMIC_RELAXED);
  execPromoteDsEarlyHw2(e, 1);
}
void execNoteDsEarlyExplicitPromote(Exec *e) {
  if (!e) return;
  __atomic_add_fetch(&e->ds_early_hw2_explicit_promoted, 1ull, __ATOMIC_RELAXED);
}
void execConvertMaintUploadGpuEnded(Exec *e, const ExecConvert *jobs, uint32_t n) {   // cpu_authored = 0
  if (!e || !n) return;
  note_kept_jobs(XN_CONV_GPU, jobs, n);
  Item *i = item(CONVERT); i->jobs = malloc(n * sizeof *jobs); if (!i->jobs) abort();
  memcpy(i->jobs, jobs, n * sizeof *jobs); i->n = n; i->done = NULL; i->conv_scope = CONV_SCOPE_UPLOAD; i->cpu_authored = 0; i->queued_by = __builtin_return_address(0); put(e, MAINT, i);
}
static int written_since_locked(const Exec *e, uint64_t after, const ExecConvert *jobs, uint32_t n);
static int held_write_locked(Exec *e, uint64_t upto, const ExecConvert *jobs, uint32_t n);
void execConvertMaintRevive(Exec *e, const ExecConvert *jobs, uint32_t n) {
  if (!e || !n) return;
  note_kept_jobs(XN_CONV_REVIVE, jobs, n);
  // Coalesce revive uploads into the tail MAINT item (up to revive_coal_cap jobs and 64 MiB) whenever no map edit, MAPS item, MAINT item,
  // or other CONVERT arrived after ti->arrival, so SRV creation bursts do not inflate non_read_queued / max_exec_lag.
  // XNATIVE_REVIVE_COAL_CAP=0 = off. ti->jobs grows by doubling.
  const uint32_t rcap = e->revive_coal_cap;
  const uint64_t add_bytes = up_jobs_total_bytes(jobs, n);
  if (!xnrecOn() && n < rcap && add_bytes <= (64ull << 20)) {
    pthread_mutex_lock(&e->lock);
    Item *ti = e->maint_tail_item;
    if (!dead_load(e) && !quit_load(e) && ti && ti->kind == CONVERT && ti->revive_prio &&
        ti->conv_scope == CONV_SCOPE_UPLOAD && !ti->done && !ti->on_commit &&
        ti->arrival >= e->last_revive_barrier_arrival &&
        ti->n + n <= rcap && ti->jobs_bytes + add_bytes <= (64ull << 20) && !written_since_locked(e, ti->arrival, jobs, n) && !held_write_locked(e, ti->arrival, jobs, n)) {
      if (item_append_jobs_locked(e, ti, jobs, n, add_bytes, rcap)) {
        __atomic_add_fetch(&e->revive_coal_jobs, (uint64_t)n, __ATOMIC_RELAXED);
        if (e->batch_depth == 0) poke(e); else e->news++;
        pthread_mutex_unlock(&e->lock);
        return;
      }
    }
    pthread_mutex_unlock(&e->lock);
  }
  Item *i = item(CONVERT); i->jobs = malloc(n * sizeof *jobs); if (!i->jobs) abort();
  memcpy(i->jobs, jobs, n * sizeof *jobs); i->n = n; i->jobs_cap = n; i->jobs_bytes = add_bytes;
  i->done = NULL; i->conv_scope = CONV_SCOPE_UPLOAD; i->revive_prio = 1; i->queued_by = __builtin_return_address(0); put(e, MAINT, i);
}
// b leaves the queue (or loses jobs): what it blocked is unknown again from b's place on.
static uint32_t splice_unblock_locked(Exec *e, Item *b) {   // how many it was in the way of
  uint32_t n = 0;
  if (__builtin_expect(e->splice_memo == 2, 0)) return 0;   // the --neg control: a missed unblock
  int passed = 0; Item *prev = NULL;   // passed: sp_cur stands before m
  for (Item *m = e->queue[MAINT].head; m; prev = m, m = m->next, e->sp_walked++) {
    if (m->sc_state == 2u && m->sc_blk == b) {
      if (e->sp_cur && !n && !passed && e->splice_memo != 4) e->sp_cur = prev;   // 4: the --neg control, a place that is kept beyond an upload that is free again
      m->sc_state = 0; m->sc_blk = NULL; n++;
    }
    if (m == e->sp_cur) passed = 1;
  }
  b->sc_blocks = 0;
  return n;
}
// Every way out of a queue comes through here, under e->lock and before the item is freed: nothing may find it or wait for it any more.
// Returns how many uploads had waited for it.
static uint32_t item_left_locked(Exec *e, Item *i) {
  up_list_drop_locked(e, i);
  if (e->sp_cur == i) e->sp_cur = NULL;
  return i->sc_blocks ? splice_unblock_locked(e, i) : 0;
}
enum { BOOST_NO, BOOST_ALL, BOOST_SPLIT };   // leave it; move the whole item up; only h's jobs, in an item of their own right before it
static int boost_can_write(ExecHandle t) {   // a texture whose upload keeps its place
  const ExecObject *o = execObject(t);
  return !o || o->kind != EXEC_TEXTURE || o->ever_written || (__atomic_load_n(&o->usage, __ATOMIC_ACQUIRE) & (2u | 4u));
}
// What to do with `it` for h, read from its jobs alone. *nh: h's jobs in it.
static int boost_by_jobs(const Item *it, ExecHandle h, int rec_on, uint32_t *nh) {
  *nh = 0;
  if (!up_boostable(it) || !it->n || !it->jobs) return BOOST_NO;
  int all_ro_up = 1;
  for (uint32_t k = 0; k < it->n; k++) {
    if (it->jobs[k].to_title) return BOOST_NO;
    if (it->jobs[k].texture == h) ++*nh;
    else if (all_ro_up && boost_can_write(it->jobs[k].texture)) all_ro_up = 0;
  }
  if (!*nh) return BOOST_NO;
  if (*nh == it->n || (all_ro_up && it->n <= 32u)) return BOOST_ALL;
  return rec_on ? BOOST_NO : BOOST_SPLIT;
}
// The same for an item of h's list, which knows nh; only a short item's other textures are looked at.
static int boost_by_list(const Item *it, ExecHandle h, int rec_on, uint32_t nh) {
  if (!up_boostable(it) || it->up_wb) return BOOST_NO;
  if (nh == it->n) return BOOST_ALL;
  int all_ro_up = it->n <= 32u;
  for (uint32_t k = 0; all_ro_up && k < it->n; k++)
    if (it->jobs[k].texture != h && boost_can_write(it->jobs[k].texture)) all_ro_up = 0;
  if (all_ro_up) return BOOST_ALL;
  return rec_on ? BOOST_NO : BOOST_SPLIT;
}
// XNATIVE_MEMGATE=2: the walk over all of queue[MAINT] and h's list choose the same items, for the same jobs. A game thread may make another
// texture writable between the two looks, so only a difference that stays is one.
static void boost_compare_locked(Exec *e, ExecHandle h, const ExecObject *ho, int rec_on) {
  const Item *bad = NULL;
  for (int tries = 0; tries < 8; tries++) {
    bad = NULL;
    for (Item *it = e->queue[MAINT].head; it; it = it->next) {
      uint32_t nh;
      const int what = boost_by_jobs(it, h, rec_on, &nh);
      it->boost_was = what ? (uint32_t)what << 30 | nh : 0;
    }
    for (uint32_t x = ho->up_first; x; x = e->up_nodes[x].next) {
      Item *it = e->up_nodes[x].it;
      const int what = boost_by_list(it, h, rec_on, e->up_nodes[x].n);
      if (it->boost_was != (what ? (uint32_t)what << 30 | e->up_nodes[x].n : 0)) bad = it;
      it->boost_was = 0;
    }
    for (Item *it = e->queue[MAINT].head; it; it = it->next) if (it->boost_was) { bad = it; it->boost_was = 0; }
    if (!bad) return;
  }
  fprintf(stderr, "[UP_LIST] mismatch: the walk and the list of tex %u disagree, item arrival=%llu\n", (unsigned)h, (unsigned long long)bad->arrival);
  abort();
}
static int boost_item_locked(Exec *e, Item *it, ExecHandle h, int what, uint32_t nh) {
  if (what == BOOST_NO) return 0;
  e->sp_cur = NULL;   // an upload that may overtake now, perhaps before the place
  if (what == BOOST_ALL) {
    if (e->maint_tail_item == it) e->maint_tail_item = NULL;
    it->revive_prio = 1;
    it->cpu_authored = 0;   // a revive keeps the row_pub check of up_scoped_req (conservative)
    it->ds_early = 0;
    e->maint_revive_queued++;
    uint32_t cur = __atomic_load_n(&e->maint_norm_upload_queued, __ATOMIC_RELAXED);
    if (cur > 0) __atomic_store_n(&e->maint_norm_upload_queued, cur - 1u, __ATOMIC_RELAXED);
    poke(e);
    return 1;
  }
  // Extract only `h`'s RO upload jobs into a small priority item directly before `it` so
  // writable textures or unrelated VA overlaps in a large texSyncAll batch never delay `h`.
  ExecConvert *hjobs = malloc((size_t)nh * sizeof *hjobs);
  if (!hjobs) return 0;
  Item *hi = item(CONVERT);
  hi->queue = MAINT;
  hi->arrival = it->arrival;
  hi->submit_ns = it->submit_ns;
  hi->maint_seq = it->maint_seq;
  hi->ahead = it->ahead;
  hi->jobs = hjobs;
  hi->n = nh;
  hi->done = NULL;
  hi->conv_scope = CONV_SCOPE_UPLOAD;
  hi->revive_prio = 1;
  hi->queued_by = it->queued_by;
  if (__builtin_expect(g_conv_box_check, 0)) conv_box(it);
  uint32_t dst = 0, hdst = 0;
  for (uint32_t k = 0; k < it->n; k++) {
    if (it->jobs[k].texture == h) hjobs[hdst++] = it->jobs[k];
    else it->jobs[dst++] = it->jobs[k];
  }
  it->n = dst;
  it->bx_n = 0;
  if (it->up_listed) {   // hi is in no list: it has its priority
    ExecObject *ho = execObjectRaw(h);
    const uint32_t x = ho ? up_node_of(e, ho, it) : 0;
    if (x) up_node_drop_locked(e, ho, x);
  }
  if (it->sc_blocks) splice_unblock_locked(e, it);   // hi may be what blocks them now
  if (e->maint_tail_item == it) e->maint_tail_item = NULL;
  Item **at = it->at;
  hi->next = it;
  *at = hi;
  at_set(at); at_set(&hi->next);
  e->maint_revive_queued++;
  e->non_read_queued++;
  poke(e);
  return 1;
}
// What is done to one item does not depend on the others, so h's list (oldest first) does what the walk over the whole queue did.
int execBoostMaintUploadForTex(Exec *e, ExecHandle h) {
  if (!e || !h || !__atomic_load_n(&e->maint_norm_upload_queued, __ATOMIC_RELAXED)) return 0;
  ExecObject *ho = execObject(h);
  if (!ho || boost_can_write(h)) return 0;
  if (!atomic_load_explicit(&ho->maint_uploads, memory_order_acquire)) return 0;   // nothing queued for h
  const int rec_on = xnrecOn();
  int boosted = 0;
  const uint64_t st0 = xnStallT0();
  pthread_mutex_lock(&e->lock);
  ho = execObject(h);   // again: its upload may have ended while this thread waited, and the slot may hold another texture. With the lock nobody gives it back
  if (!ho || boost_can_write(h)) { pthread_mutex_unlock(&e->lock); xnStallEnd(XN_ST_UPWALK, st0); return 0; }
  if (__builtin_expect(!e->up_walk_test, 1)) {
    if (__builtin_expect(e->up_walk_check, 0)) boost_compare_locked(e, h, ho, rec_on);
    for (uint32_t x = ho->up_first, nx; x; x = nx) {
      nx = e->up_nodes[x].next;   // a split frees x
      Item *it = e->up_nodes[x].it;
      const uint32_t nh = e->up_nodes[x].n;
      boosted |= boost_item_locked(e, it, h, boost_by_list(it, h, rec_on, nh), nh);
    }
    if (__builtin_expect(e->up_idx_check, 0)) up_lists_verify_locked(e);
  } else {   // unit tests only
    for (Item *it = e->queue[MAINT].head, *nx; it; it = nx) {
      nx = it->next;
      uint32_t nh;
      const int what = boost_by_jobs(it, h, rec_on, &nh);
      boosted |= boost_item_locked(e, it, h, what, nh);
    }
  }
  pthread_mutex_unlock(&e->lock);
  xnStallEnd(XN_ST_UPWALK, st0);
  return boosted;
}
static int maint_queue_has_tex_locked(const Exec *e, ExecHandle h) {
  for (const Item *it = e->queue[MAINT].head; it; it = it->next) {
    if (it->kind != CONVERT || !it->n || !it->jobs) continue;
    for (uint32_t k = 0; k < it->n; k++) {
      if (!it->jobs[k].to_title && it->jobs[k].texture == h) {
        return 1;
      }
    }
  }
  return 0;
}
// The counter answers what the walk would. XNATIVE_UP_IDX_CHECK=1 runs both and aborts on a difference.
static int maint_has_tex_locked(const Exec *e, ExecHandle h) {
  const ExecObject *o = execObjectRaw(h);
  const int has = o && atomic_load_explicit(&o->maint_uploads, memory_order_relaxed) != 0u;
  if (__builtin_expect(e->up_idx_check, 0) && has != maint_queue_has_tex_locked(e, h)) {
    fprintf(stderr, "[UP_IDX] mismatch: tex %u counter=%d walk=%d\n", (unsigned)h, has, !has);
    abort();
  }
  return has;
}
static int tex_upload_pending_locked(const Exec *e, ExecHandle h, int allow_ooo, uint64_t *out_ticket) {
  uint64_t max_t = 0;
  if (maint_has_tex_locked(e, h)) {
    if (out_ticket) *out_ticket = UINT64_MAX;
    return 1;
  }
  for (uint32_t k = 0; k < e->nconv_vas; k++) {
    if (!e->conv_vas[k].to_title && e->conv_vas[k].texture == h) {
      if (e->conv_vas[k].ticket == UINT64_MAX) {
        if (out_ticket) *out_ticket = UINT64_MAX;
        return 1;
      }
      uint64_t ct = e->conv_vas[k].ticket;
      if (ct > e->ended && (!allow_ooo || ct > e->committed || e->state[ct % EXEC_FLIGHT] != 2) && ct > max_t)
        max_t = ct;
    }
  }
  if (out_ticket) *out_ticket = max_t;
  return max_t > e->ended;
}
static int queued_before(Exec *e, uint64_t arrival);
static void resolve_readers_locked(Exec *e) {
  if (e->last_bind_arrival && !queued_before(e, e->last_bind_arrival)) {
    e->last_bind_ticket = retire_ticket_locked(e);
    e->last_bind_arrival = 0;
  }
}
// Whom does a publication wait out: everything up to *arrival (0: nothing that is still queued), and *ticket.
static void readers_locked(const Exec *e, uint64_t *arrival, uint64_t *ticket) {
  *arrival = e->last_bind_arrival; *ticket = e->last_bind_ticket;
}
// What a blocked guest thread needs from the open batch. A thread waiting for texture T gains nothing from committing uploads of other
// textures alone: each such commit is one more ticket ahead of T's. So uploads keep grouping until one of T joins, and that batch commits
// at once.
static int tex_conv_uncommitted_locked(const Exec *e, ExecHandle h) {
  for (uint32_t k = e->nconv_vas; k-- > 0;)
    if (e->conv_vas[k].ticket == UINT64_MAX && e->conv_vas[k].texture == h && !e->conv_vas[k].to_title) return 1;
  return 0;
}
static int tex_waiter_hit_locked(Exec *e) {
  int hit = 0;
  for (TexWaiter *w = e->tex_waiters; w; w = w->next) {
    if (w->hit && e->tex_waiters_dirty) w->hit = tex_conv_uncommitted_locked(e, w->tex);
    hit |= w->hit;
  }
  e->tex_waiters_dirty = 0;
  return hit;
}
// May the open batch take more uploads before it commits? Only a batch of nothing but uploads does while a thread waits
// (one with a SUBMIT may hold the older readers a publication waits out), and only if every waiter named its texture.
static int up_waiters_allow_locked(Exec *e, const TicketBatch *b) {
  const uint32_t n = __atomic_load_n(&e->revive_waiters, __ATOMIC_ACQUIRE);
  if (!n) return 1;
  if (n != e->ntex_waiters || b->nsubs || b->has_conv_readback || b->nlabels || b->nsignals) return 0;
  return !tex_waiter_hit_locked(e);
}
// After an upload was encoded: must its batch commit now for a waiter? A revive upload's batch commits for any waiter that
// up_waiters_allow_locked cannot tell apart.
static int up_waiters_flush(Exec *e, const TicketBatch *b, int revive) {
  if (!__atomic_load_n(&e->revive_waiters, __ATOMIC_ACQUIRE)) return 0;
  pthread_mutex_lock(&e->lock);
  const int hit = tex_waiter_hit_locked(e), f = hit || (revive && !up_waiters_allow_locked(e, b));
  if (e->pub_on && f) e->pub_flushed[!hit]++;
  pthread_mutex_unlock(&e->lock);
  if (f) __atomic_add_fetch(&e->up_wait_flushes, 1ull, __ATOMIC_RELAXED);
  return f;
}
// [PUB_TEX]: a waiting thread is awake. Has the upload been given to the GPU meanwhile, does the change of the slot's old row have a ticket, and has
// that ended? A change that had its ticket when the row was refused counts from the start.
static void pub_tex_look(Exec *e, XnPubTex *p, const ExecStageSaid *said, uint64_t start, uint64_t upload, uint64_t *row_at) {
  const float now = (float)((double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e6);
  if (p->given < 0 && upload != UINT64_MAX) p->given = now;
  if (!said->old_row || !e->dev.row_changed || p->row_ended >= 0) return;
  if (!*row_at) {
    const uint64_t at = e->dev.row_changed(e->dev.self, said->old_row, said->old_gen);
    if (at == UINT64_MAX || !at || (at == said->old_at && at <= p->ended_from)) return;   // the change still waits
    *row_at = at; p->row_first = now;
  }
  if (*row_at <= e->ended) p->row_ended = now;
}
static int wait_tex_upload(Exec *e, ExecHandle h, int publish, const void *from) {
  if (!e || !h) return 0;
  pthread_mutex_lock(&e->lock);
  uint64_t t = 0;
  const ExecStageSaid said = publish ? t_exec_stage : (ExecStageSaid){0};
  if (publish) t_exec_stage = (ExecStageSaid){0};
  if (dead_load(e) || quit_load(e) || e->gate || e->stop.held || !tex_upload_pending_locked(e, h, publish, &t)) {
    e->pub_no_wait += publish != 0;
    pthread_mutex_unlock(&e->lock);
    return 0;
  }
  // Snapshot only the readers that can see this publication unordered.
  // Consumers submitted later are already ordered through MAINT. A new
  // conversion of the same handle invalidates the snapshot.
  uint64_t earlier, ticket;
  readers_locked(e, &earlier, &ticket);
  const ExecObject *obj = publish ? execObjectRaw(h) : NULL;
  uint64_t version = obj ? obj->upload_version : 0;
  uint64_t start = publish ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
  uint32_t who = 0;
  int retired = 0;
  if (e->pub_on && publish) {
    while (who < PUB_FROM - 1 && e->pub[who].from && e->pub[who].from != from) who++;
    e->pub[who].from = who < PUB_FROM - 1 ? from : NULL;
    e->pub[who].n++;
    if (t == UINT64_MAX) e->pub[who].queued++; else e->pub[who].tickets += t - e->ended;
    e->pub[who].behind[earlier ? 0 : 2]++;
  }
  XnPubTex *pt = NULL;
  uint64_t newest = 0;
  if (e->pub_list && publish && e->pub_list->n++ < XN_PUB_TEX) {
    pt = &e->pub_list->of[e->pub_list->n - 1];
    *pt = (XnPubTex){.frame = xnProf3dFrame(), .ended_from = e->ended, .ticket = t, .given = t == UINT64_MAX ? -1.f : 0.f, .row_first = -1.f, .row_ended = -1.f, .why = said.why, .first_why = said.first_why, .old = said.old,
                     .who = (uint8_t)who, .pair = said.pair, .shared = said.shared, .met = (uint8_t)xnPubMet(&said), .now = said.old_row ? said.now : (XnRowNow){.first = XN_LEVEL_NONE, .since = -1}, .new_tex = said.new_tex, .to_first = said.old_row ? said.to_first : XN_LEVEL_NONE,
                     .new_first = said.new_tex ? said.new_first : XN_LEVEL_NONE, .tex = xnPubShape(h), .was = xnPubShape(said.old_tex)};
    newest = e->newest_bind;
  }
  uint64_t row_at = 0;
  const uint64_t st0 = xnStallT0();
  TexWaiter self = {.next = e->tex_waiters, .tex = h, .hit = tex_conv_uncommitted_locked(e, h)};
  e->tex_waiters = &self; e->ntex_waiters++;
  __atomic_add_fetch(&e->revive_waiters, 1u, __ATOMIC_ACQ_REL);
  if (t == UINT64_MAX) poke(e);
  uint64_t wt = 0, wt_on = 0;
  while (!dead_load(e) && !quit_load(e) && !e->gate && !e->stop.held && tex_upload_pending_locked(e, h, publish, &t)) {
    if (obj) {
      if (version != obj->upload_version) {
        version = obj->upload_version;
        readers_locked(e, &earlier, &ticket);
      }
      if (earlier && !queued_before(e, earlier)) {
        ticket = retire_ticket_locked(e);
        earlier = 0;
      }
      if (!earlier && ticket <= e->ended) { retired = 1; break; }
    }
    if (t == UINT64_MAX) poke(e);
    else wt_on = t;
    if (pt) pub_tex_look(e, pt, &said, start, t, &row_at);
    if (!wt) wt = xnWtBegin(XN_WT_TEX_PUB, 0);
    pthread_cond_wait(&e->moved, &e->lock);
  }
  xnWtEnd(wt, XN_WT_TEX_PUB, wt_on, NULL, false);
  if (pt) pub_tex_look(e, pt, &said, start, t, &row_at);
  xnStallEnd(XN_ST_PUBWAIT, st0);
  __atomic_sub_fetch(&e->revive_waiters, 1u, __ATOMIC_ACQ_REL);
  for (TexWaiter **pw = &e->tex_waiters; *pw; pw = &(*pw)->next) if (*pw == &self) { *pw = self.next; e->ntex_waiters--; break; }
  if (publish) {
    const uint64_t took = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
    if (e->pub_on) {
      e->pub[who].ns += took;
      if (took > e->pub[who].most) e->pub[who].most = took;
      e->pub_why[who][said.why].n++; e->pub_why[who][said.why].ns += took; if (took > e->pub_why[who][said.why].most) e->pub_why[who][said.why].most = took;
      e->pub_old[who][said.old].n++; e->pub_old[who][said.old].ns += took; if (took > e->pub_old[who][said.old].most) e->pub_old[who][said.old].most = took;
      const int end = retired ? 1 : tex_upload_pending_locked(e, h, publish, NULL) ? 2 : 0;
      e->pub[who].end[end]++;
      const int about = e->pub_list ? xnPubReason(said.why) : 0;
      if (about) {
        const double ms = (double)took / 1e6; const int met = xnPubMet(&said);
        e->pub_list->sum[about - 1].n++; e->pub_list->sum[about - 1].ms += ms; e->pub_list->sum[about - 1].met += met != 0; e->pub_list->sum[about - 1].met_ms += met ? ms : 0;
      }
      if (pt) { pt->ms = (float)((double)took / 1e6); pt->end = (uint8_t)end; pt->ended_to = e->ended; pt->meanwhile = (uint32_t)(e->newest_bind - newest); }
    }
  }
  pthread_mutex_unlock(&e->lock);
  return 1;
}
int execWaitTexUpload(Exec *e, ExecHandle h) { return wait_tex_upload(e, h, 0, NULL); }
int execWaitTexPublication(Exec *e, ExecHandle h) { return wait_tex_upload(e, h, 1, __builtin_return_address(0)); }
uint64_t execConvertMaintOwned(Exec *e, const ExecConvert *jobs, uint32_t n) {
  if (!e || !n) return 0;
  note_kept_jobs(XN_CONV_SUBMIT, jobs, n);
  Item *i = item(CONVERT); i->jobs = malloc(n * sizeof *jobs); if (!i->jobs) abort();
  memcpy(i->jobs, jobs, n * sizeof *jobs); i->n = n; i->done = NULL; i->conv_scope = CONV_SCOPE_OWNED; i->queued_by = __builtin_return_address(0);
  uint64_t seq = 0;
  if (!put_ex(e, MAINT, i, &seq)) return 0;
  return seq;
}
void execConvertAsyncMaintBackground(Exec *e, const ExecConvert *jobs, uint32_t n, ExecConvertCommitFn on_commit, void *ctx) {
  if (!e || !n) { if (on_commit) on_commit(ctx, 0); return; }
  note_kept_jobs(XN_CONV_OTHER, jobs, n);
  Item *i = item(CONVERT); i->jobs = malloc(n * sizeof *jobs); if (!i->jobs) abort();
  memcpy(i->jobs, jobs, n * sizeof *jobs); i->n = n; i->done = NULL; i->conv_scope = CONV_SCOPE_BACKGROUND; i->queued_by = __builtin_return_address(0);
  i->on_commit = on_commit; i->on_commit_ctx = ctx;
  put(e, MAINT, i);
}
void execConvertAsync(Exec *e, const ExecConvert *jobs, uint32_t n, ExecConvertCommitFn on_commit, void *ctx) {
  if (!n) { if (on_commit) on_commit(ctx, 0); return; }
  note_kept_jobs(XN_CONV_OTHER, jobs, n);
  Item *i = item(CONVERT); i->jobs = malloc(n * sizeof *jobs); if (!i->jobs) abort();
  memcpy(i->jobs, jobs, n * sizeof *jobs); i->n = n; i->done = NULL; i->conv_scope = CONV_SCOPE_MAINT_FENCE; i->queued_by = __builtin_return_address(0);
  i->on_commit = on_commit; i->on_commit_ctx = ctx;
  put(e, MAINT, i);
}
void *execHRing(Exec *e, uint64_t bytes) {
  return e && bytes && e->dev.h_ring ? e->dev.h_ring(e->dev.self, bytes) : NULL;
}
void execConvertHOnQueue(Exec *e, uint32_t queue, const ExecConvert *jobs, const ExecHDst *dst, uint32_t n, ExecConvertCommitFn on_commit, void *ctx) {
  if (!e || !n || !dst || !e->dev.h_dsts) { if (on_commit) on_commit(ctx, 0); return; }
  uint32_t q = (queue == UINT32_MAX) ? MAINT : queue;
  if (q != MAINT && q >= e->title_queues) { if (on_commit) on_commit(ctx, 0); return; }
  size_t jb = ((size_t)n * sizeof *jobs + 15) & ~(size_t)15;
  Item *i = item(CONVERT); i->jobs = malloc(jb + (size_t)n * sizeof *dst); if (!i->jobs) abort();
  memcpy(i->jobs, jobs, n * sizeof *jobs);
  i->coh_hdst = (ExecHDst *)((char *)i->jobs + jb);
  memcpy(i->coh_hdst, dst, n * sizeof *dst);
  i->n = n; i->done = NULL; i->conv_scope = CONV_SCOPE_BACKGROUND; i->queued_by = __builtin_return_address(0);
  i->on_commit = on_commit; i->on_commit_ctx = ctx;
  put(e, q, i);
}
void execHInspectTex(Exec *e, ExecHandle h, char *buf, uint32_t cap) {
  if (!buf || !cap) return;
  buf[0] = 0;
  if (e && e->dev.h_inspect) e->dev.h_inspect(e->dev.self, h, buf, cap);
}
void execConvertAsyncOnQueue(Exec *e, uint32_t q, const ExecConvert *jobs, uint32_t n, ExecConvertCommitFn on_commit, void *ctx) {
  if (!e || !n) { if (on_commit) on_commit(ctx, 0); return; }
  if (q >= e->title_queues) { if (on_commit) on_commit(ctx, 0); execFault(e, "refused-stream", "convert queue %u", q); return; }
  note_kept_jobs(XN_CONV_OTHER, jobs, n);
  Item *i = item(CONVERT); i->jobs = malloc(n * sizeof *jobs); if (!i->jobs) abort();
  memcpy(i->jobs, jobs, n * sizeof *jobs); i->n = n; i->done = NULL; i->queued_by = __builtin_return_address(0);
  i->on_commit = on_commit; i->on_commit_ctx = ctx;
  put(e, q, i);
}
// Own-ticket visibility does not retire memory, publish fences, or release
// other holders. execFinish alone advances the contiguous frontier.
static int ticket_succeeded_locked(Exec *e, uint64_t ticket) {
  return ticket <= e->committed && ticket - e->ended < EXEC_FLIGHT &&
         e->state[ticket % EXEC_FLIGHT] == 2 && !e->failed[ticket % EXEC_FLIGHT];
}
void execWaitTicket(Exec *e, uint64_t ticket) {
  if (!e || !ticket) return;
  const uint64_t st0 = xnStallT0();
  pthread_mutex_lock(&e->lock);
  e->wait_ticket_waiters++;
  uint64_t wt = 0;
  int flushing = 0;
  while (!dead_load(e) && e->ended < ticket && !ticket_succeeded_locked(e, ticket)) {
    if (!wt) wt = xnWtBegin(XN_WT_TICKET, ticket);
    // Still open: the thread that would end the batch may wait for a lock of this one.
    const int open = ticket > e->committed;
    if (open != flushing) { if (open) e->flush_waiters++; else e->flush_waiters--; flushing = open; }
    if (open) poke(e);
    pthread_cond_wait(&e->moved, &e->lock);
  }
  if (flushing) e->flush_waiters--;
  xnWtEnd(wt, XN_WT_TICKET, ticket, NULL, false);
  xnStallEnd(XN_ST_FENCE, st0);
  e->wait_ticket_waiters--;
  pthread_mutex_unlock(&e->lock);
}
static uint64_t min_queue_arrival_locked(const Queue *q);
static uint64_t convert_sync_ex(Exec *e, const ExecConvert *jobs, uint32_t n, uint64_t rb_epoch, uint32_t rb_flags,
                                int *rb_used) {
  if (!n) {
    pthread_mutex_lock(&e->lock);
    uint64_t t = e->ended;
    pthread_mutex_unlock(&e->lock);
    return t;
  }
  note_kept_jobs(XN_CONV_OTHER, jobs, n);
  int readback = 1;
  for (uint32_t k = 0; k < n; k++) if (!jobs[k].to_title) { readback = 0; break; }
  uint64_t done = 0;
  Item *i = item(CONVERT); i->jobs = malloc(n * sizeof *jobs); if (!i->jobs) abort();
  memcpy(i->jobs, jobs, n * sizeof *jobs); i->n = n; i->done = &done; i->conv_scope = CONV_SCOPE_SYNC; i->ahead = 1;
  if (rb_used) { i->rb_req = 1; i->rb_epoch = rb_epoch; i->rb_used = rb_used; i->rb_all_conv = (rb_flags & EXEC_RB_ALIAS_VA) ? 1 : 0; }
  XnHomeWait *hw = g_xn_home_wait.on ? &g_xn_home_wait : NULL;
  const uint64_t w0 = hw ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
  if (!put(e, MAINT, i)) {
    pthread_mutex_lock(&e->lock);
    uint64_t ended = e->ended;
    pthread_mutex_unlock(&e->lock);
    return ended;
  }
  pthread_mutex_lock(&e->lock);
  if (hw) hw->ended = e->ended;
  while (!done) pthread_cond_wait(&e->moved, &e->lock);
  uint64_t t = done;
  const uint64_t w1 = hw ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
  // A fault readback is an all-queue-ordered MAINT export. Its caller
  // publishes only the pinned parts via xn_coh_touch_readback_done, which
  // rechecks each write generation. Keep uploads and failures ordered.
  if (readback) e->wait_ticket_waiters++;
  uint64_t wt = 0;
  while (t != ~0ull && e->ended < t) {
    if (readback && !submit_halted_load(e) && !dead_load(e) && ticket_succeeded_locked(e, t)) break;
    if (!wt) wt = xnWtBegin(XN_WT_TICKET, t);
    pthread_cond_wait(&e->moved, &e->lock);
  }
  xnWtEnd(wt, XN_WT_TICKET, t, NULL, false);
  if (readback) e->wait_ticket_waiters--;
  uint64_t ended = e->ended;
  pthread_mutex_unlock(&e->lock);
  if (hw) { hw->ticket = t; hw->take_ns += w1 - w0; hw->end_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - w1; }
  return t != ~0ull && t ? t : ended;
}
uint64_t execConvertSync(Exec *e, const ExecConvert *jobs, uint32_t n) { return convert_sync_ex(e, jobs, n, 0, 0, NULL); }
#define RB_INC(e, f) __atomic_add_fetch(&(e)->rb.f, 1ull, __ATOMIC_RELAXED)
#define P2_INC(e, f) __atomic_add_fetch(&(e)->p2.f, 1ull, __ATOMIC_RELAXED)
uint64_t execDrawArrival(Exec *e) { return e ? __atomic_load_n(&e->draw_arrival, __ATOMIC_RELAXED) : 0; }
uint64_t execSubmitsTaken(Exec *e) {
  if (!e) return 0;
  pthread_mutex_lock(&e->lock);
  uint64_t to = e->arrivals;
  for (uint32_t q = 0; q < MAPS; q++) {
    const Item *i = e->queue[q].head;                  // oldest first
    while (i && !(i->kind == SUBMIT && !map_only(i->stream))) i = i->next;
    if (i && i->arrival <= to) to = i->arrival - 1u;
  }
  pthread_mutex_unlock(&e->lock);
  return to;
}
uint64_t execLastShaderTicket(Exec *e) { return e ? __atomic_load_n(&e->shader_ticket, __ATOMIC_RELAXED) : 0; }
uint64_t execArrivalEpoch(Exec *e) { return e ? __atomic_load_n(&e->arrivals, __ATOMIC_SEQ_CST) : 0; }
// Ticket t's commit-time arrival bound (tk_max), or 0 when unknown: t == 0, not committed, or its slot may have been reused (committed -
// t >= EXEC_FLIGHT). Callers fall back to execArrivalEpoch on 0.
uint64_t execExecutedArrival(Exec *e) {
  if (!e) return 0;
  pthread_mutex_lock(&e->lock);
  uint64_t lo = e->arrivals + 1u;
  const uint64_t ra = __atomic_load_n(&e->running_arrival, __ATOMIC_ACQUIRE);
  if (ra && ra < lo) lo = ra;
  for (uint32_t q = 0; q <= MAINT; q++) { const uint64_t a = min_queue_arrival_locked(&e->queue[q]); if (a < lo) lo = a; }
  pthread_mutex_unlock(&e->lock);
  return lo - 1u;
}
int execQueueWaits(Exec *e, uint32_t q) {
  if (!e || q > MAINT) return 0;
  int hit = 0;
  pthread_mutex_lock(&e->lock);
  for (const Item *i = e->queue[q].head; i && !hit; i = i->next) hit = i->kind == WAIT || i->kind == WAIT_LABEL;
  pthread_mutex_unlock(&e->lock);
  return hit;
}
uint64_t execTicketArrivalHi(Exec *e, uint64_t t) {
  if (!e || !t) return 0;
  pthread_mutex_lock(&e->lock);
  const uint64_t v = (t <= e->committed && e->committed - t < EXEC_FLIGHT) ? e->tk_max[t % EXEC_FLIGHT] : 0;
  pthread_mutex_unlock(&e->lock);
  return v;
}
// ticket t's arrival lower bound (tk_lo: every item of t arrived at or after it), 0 when unknown (t == 0, not committed, slot reused, or
// never stamped). Callers treat 0 as "any arrival".
uint64_t execTicketArrivalLo(Exec *e, uint64_t t) {
  if (!e || !t) return 0;
  pthread_mutex_lock(&e->lock);
  const uint64_t v = (t <= e->committed && e->committed - t < EXEC_FLIGHT) ? e->tk_lo[t % EXEC_FLIGHT] : 0;
  pthread_mutex_unlock(&e->lock);
  return v;
}
// The stamp for rows of the global uavDirty bitset drained just before this call: a set bit was written by a committed ticket t' (its
// shaders run, or its completion OR ran), so every item that set it has arrival <= tk_max[t'] <= tk_max_run read now. Unlike the arrival
// counter now it excludes items only put (queued ahead).
uint64_t execDrainStampCommitted(Exec *e) {
  if (!e) return 0;
  pthread_mutex_lock(&e->lock);
  const uint64_t v = e->tk_max_run;
  pthread_mutex_unlock(&e->lock);
  return v;
}
static uint32_t (*g_exec_pso_heavy_probe)(void);
void execSetPsoHeavyProbe(uint32_t (*fn)(void)) { __atomic_store_n(&g_exec_pso_heavy_probe, fn, __ATOMIC_RELEASE); }
uint32_t execPsoHeavyQueued(void) {
  uint32_t (*fn)(void) = __atomic_load_n(&g_exec_pso_heavy_probe, __ATOMIC_ACQUIRE);
  return fn ? fn() : 0u;
}
uint64_t execConvertSyncScoped(Exec *e, const ExecConvert *jobs, uint32_t n, const ExecRbScope *scope, int *out_scoped) {
  if (out_scoped) *out_scoped = 0;
  if (!scope || !n) return execConvertSync(e, jobs, n);
  RB_INC(e, requests);
  if ((scope->flags & EXEC_RB_UNKNOWN) || !scope->epoch) { RB_INC(e, fallback_unknown); return execConvertSync(e, jobs, n); }
  if (scope->flags & (EXEC_RB_ALIAS | EXEC_RB_ALIAS_MEM)) {
    RB_INC(e, fallback_alias);
    if (scope->flags & EXEC_RB_ALIAS) RB_INC(e, fallback_alias_coh);
    if (scope->flags & EXEC_RB_ALIAS_MEM) RB_INC(e, fallback_alias_mem);
    return execConvertSync(e, jobs, n);
  }
  for (uint32_t k = 0; k < n; k++) {
    if (!jobs[k].to_title || jobs[k].src_kind != GPU_CONV_SRC_GUEST || !jobs[k].texture || !jobs[k].va || !jobs[k].bytes) {
      RB_INC(e, fallback_shape); return execConvertSync(e, jobs, n);
    }
  }
  int used = 0;
  uint64_t t = convert_sync_ex(e, jobs, n, scope->epoch, scope->flags, &used);
  pthread_mutex_lock(&e->lock);
  int u = used;
  pthread_mutex_unlock(&e->lock);
  if (out_scoped) *out_scoped = u;
  return t;
}
void execRbStats(Exec *e, ExecRbStats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!e) return;
  const uint64_t *src = (const uint64_t *)&e->rb; uint64_t *dst = (uint64_t *)out;
  _Static_assert(sizeof(ExecRbStats) % sizeof(uint64_t) == 0, "ExecRbStats is all uint64_t");
  for (size_t k = 0; k < sizeof *out / sizeof(uint64_t); k++) dst[k] = __atomic_load_n(&src[k], __ATOMIC_RELAXED);
}
// Ticket t's memGpuSubmit host span (exec thread, from dev.begin; wsrc_on only, else 0).
int execTakeVmSubmit(Exec *e, uint64_t t, uint64_t *s_ns, uint64_t *e_ns, int *barrier) {
  if (!e || !e->wsrc_on || e->vm_sub_ticket != t || !e->vm_sub_s_ns) return 0;
  if (s_ns) *s_ns = e->vm_sub_s_ns;
  if (e_ns) *e_ns = e->vm_sub_e_ns;
  if (barrier) *barrier = e->vm_sub_barrier;
  e->vm_sub_s_ns = 0;
  return 1;
}
// hw0 ticket submit_ns (earliest item in ticket), enc_start_ns, & open_idle_ns (CLOCK_UPTIME_RAW ns). Exec thread only.
int execTakeTicketTimesEx(Exec *e, uint64_t t, uint64_t *out_submit_ns, uint64_t *out_enc_start_ns, uint64_t *out_open_idle_ns) {
  if (!e || !t || e->open_times_ticket != t) return 0;
  if (out_submit_ns) *out_submit_ns = e->open_submit_ns;
  if (out_enc_start_ns) *out_enc_start_ns = e->open_enc_start_ns;
  if (out_open_idle_ns) *out_open_idle_ns = e->open_idle_ns;
  e->open_times_ticket = 0;
  e->open_submit_ns = 0;
  e->open_enc_start_ns = 0;
  e->open_idle_ns = 0;
  return 1;
}
int execTakeTicketTimes(Exec *e, uint64_t t, uint64_t *out_submit_ns, uint64_t *out_enc_start_ns) {
  return execTakeTicketTimesEx(e, t, out_submit_ns, out_enc_start_ns, NULL);
}
static inline void open_note_submit_ns(Exec *e, uint64_t ns) {
  if (ns && (!e->open_submit_ns || ns < e->open_submit_ns)) e->open_submit_ns = ns;
}
typedef struct { Exec *e; uint64_t prev; } ItemSubmitGuard;
static void item_submit_guard_end(ItemSubmitGuard *g) { g->e->cur_item_submit_ns = g->prev; }
void execTestUploadNeg(Exec *e, uint32_t mask) { if (e) __atomic_store_n(&e->up_neg, mask, __ATOMIC_RELAXED); }
// For CPU-only tests and telemetry; no header, the unit tests declare these themselves. W22D_NEG_TQ_JOIN_ALL_SYNC (planted bug, --neg
// only): post-map ops join even when the stream needs the all-HW join.
enum { W22D_NEG_TQ_JOIN_ALL_SYNC = 1u };
void execTestW22dNeg(Exec *e, uint32_t mask) { if (e) __atomic_store_n(&e->w22d_neg, mask, __ATOMIC_RELAXED); }
// out[k] (k < n; returns the count written, <= W22D_CNT_N): the census counters, in this fixed order.
enum {
  W22D_CNT_SMALL_UP = 0, W22D_CNT_UP_ISO, W22D_CNT_UP_SYNC, W22D_CNT_UP_DRY,
  W22D_CNT_SU_XWAIT, W22D_CNT_SU_CAPS, W22D_CNT_SU_OTHER, W22D_CNT_XWAIT_HW1, W22D_CNT_XWAIT_HW2,
  W22D_CNT_TQ_JOIN,
  W22D_CNT_HW_SWITCH, W22D_CNT_CROSS_WAIT, W22D_CNT_DRY, W22D_CNT_N
};
uint32_t execW22dCounters(Exec *e, uint64_t *out, uint32_t n) {
  if (!e || !out) return 0;
  uint64_t v[W22D_CNT_N];
#define W22D_LD(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
  v[W22D_CNT_SMALL_UP] = W22D_LD(e->hw0_flush_reason[FLUSH_SMALL_UP]);
  v[W22D_CNT_UP_ISO] = W22D_LD(e->hw0_flush_reason[FLUSH_UP_ISO]);
  v[W22D_CNT_UP_SYNC] = W22D_LD(e->hw0_flush_reason[FLUSH_UP_SYNC]);
  v[W22D_CNT_UP_DRY] = W22D_LD(e->hw0_flush_reason[FLUSH_UP_DRY]);
  v[W22D_CNT_SU_XWAIT] = W22D_LD(e->up_small_under[FLUSH_CROSS_WAIT]);
  v[W22D_CNT_SU_CAPS] = W22D_LD(e->up_small_under[FLUSH_CAPS]);
  v[W22D_CNT_SU_OTHER] = W22D_LD(e->up_small_under[FLUSH_OTHER]);
  _Static_assert(EXEC_HW_QUEUES >= 3, "up_xwait_hw[1..2]");
  v[W22D_CNT_XWAIT_HW1] = W22D_LD(e->up_xwait_hw[1]);
  v[W22D_CNT_XWAIT_HW2] = W22D_LD(e->up_xwait_hw[2]);
  v[W22D_CNT_TQ_JOIN] = W22D_LD(e->map_tq_joined);
  v[W22D_CNT_HW_SWITCH] = W22D_LD(e->hw0_flush_reason[FLUSH_HW_SWITCH]);
  v[W22D_CNT_CROSS_WAIT] = W22D_LD(e->hw0_flush_reason[FLUSH_CROSS_WAIT]);
  v[W22D_CNT_DRY] = W22D_LD(e->hw0_flush_reason[FLUSH_DRY]);
#undef W22D_LD
  const uint32_t m = n < (uint32_t)W22D_CNT_N ? n : (uint32_t)W22D_CNT_N;
  memcpy(out, v, (size_t)m * sizeof *out);
  return m;
}
void execUpStats(Exec *e, ExecUpStats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!e) return;
  const uint64_t *src = (const uint64_t *)&e->up; uint64_t *dst = (uint64_t *)out;
  _Static_assert(sizeof(ExecUpStats) % sizeof(uint64_t) == 0, "ExecUpStats is all uint64_t");
  for (size_t k = 0; k < sizeof *out / sizeof(uint64_t); k++) dst[k] = __atomic_load_n(&src[k], __ATOMIC_RELAXED);
}
void execUpBatchStats(Exec *e, ExecUpBatchStats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!e) return;
  const uint64_t *src = (const uint64_t *)&e->ub; uint64_t *dst = (uint64_t *)out;
  _Static_assert(sizeof(ExecUpBatchStats) % sizeof(uint64_t) == 0, "ExecUpBatchStats is all uint64_t");
  for (size_t k = 0; k < sizeof *out / sizeof(uint64_t); k++) dst[k] = __atomic_load_n(&src[k], __ATOMIC_RELAXED);
}
// The storage an upload of handle h writes (a view's or a lazy placed SRV's parent, else h itself: exec_metal's conv_storage_root). NULL
// when that parent is gone.
static ExecObject *up_root(ExecObject *o) {
  if (!o) return NULL;
  return (o->parent && (o->view || o->lazy)) ? execObject(o->parent) : o;
}
static void up_mark_pub(ExecObject *o, uint64_t m) {
  if (!o) return;
  uint64_t zero = 0;
  (void)atomic_compare_exchange_strong(&o->row_pub_arrival, &zero, m);
}
// Called (any thread) before a view row naming h is written. The arrival counter is read first, so every item put after this call (in
// particular every SUBMIT that can hold the row's guest descriptor, which the title writes after the row exists) has an arrival above it,
// and the mark (1 + it) is published before the row is.
void execMarkRowPublished(Exec *e, ExecHandle h) {
  if (!e || !h) return;
  ExecObject *o = execObject(h);
  if (!o) return;
  ExecObject *p = o->parent ? execObject(o->parent) : NULL;
  // Publish row_pub_arrival and promote deferred ds_early HW2 tickets under the same e->lock as flush_batch's defer_ds_hw2 decision. A
  // ds_early HW2 batch that committed before row_pub_arrival is set is already in ds_early_hw2_pending and goes into MAINT.sync.ev[2] via
  // mark_vis=0 before this call returns; a batch entering flush_batch later for this object or root sees row_pub_arrival != 0 and keeps
  // ev[2]. The global ds_early_vis_arrival does not advance, so unrelated unpublished ds_early batches keep deferring.
  pthread_mutex_lock(&e->lock);
  const uint64_t m = e->arrivals + 1ull;
  atomic_fetch_add_explicit(&e->row_pub_seq, 1ull, memory_order_seq_cst);
  up_mark_pub(o, m);
  if (p) up_mark_pub(p, m);   // a view's or lazy placed SRV's storage (conservative)
  if (__builtin_expect(e->wsrc_on, 0)) {
    // Diagnostic: the levels the row names, in the storage's level space: a view's [base, base + levels); anything else (the storage
    // itself, a lazy placed SRV, an unrepresentable range) every level.
    uint32_t lv = ~0u;
    if (o->view && o->parent && o->levels && o->base_level < 32u)
      lv = (o->levels >= 32u - o->base_level) ? ~0u << o->base_level : ((1u << o->levels) - 1u) << o->base_level;
    atomic_fetch_or(&o->row_pub_levels, ~0u);   // o's own level space: the row names all of a view / the storage
    if (p) atomic_fetch_or(&p->row_pub_levels, lv);
  }
  if (e->ds_early_hw2_pending != 0ull ||
      atomic_load_explicit(&o->last_upload_hw2_ev, memory_order_acquire) != 0ull ||
      (p && atomic_load_explicit(&p->last_upload_hw2_ev, memory_order_acquire) != 0ull)) {
    promote_ds_early_hw2_locked(e, 0);
  }
  pthread_mutex_unlock(&e->lock);
}
void execP2Stats(Exec *e, ExecP2Stats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!e) return;
  const uint64_t *src = (const uint64_t *)&e->p2; uint64_t *dst = (uint64_t *)out;
  _Static_assert(sizeof(ExecP2Stats) % sizeof(uint64_t) == 0, "ExecP2Stats is all uint64_t");
  for (size_t k = 0; k < sizeof *out / sizeof(uint64_t); k++) dst[k] = __atomic_load_n(&src[k], __ATOMIC_RELAXED);
}
void execOpenWaitLess(const Exec *e, const uint64_t want[EXEC_HW_QUEUES], uint64_t out[EXEC_HW_QUEUES], uint64_t for_readers[3]) {
  for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) {
    const uint64_t ev = e->open_wait.ev[h], less = e->open_wait.less[h];
    out[h] = !e->left_on || want[h] > ev || less > want[h] ? want[h] : less;   // more than exec asked for: the device needs it itself
  }
  for (uint32_t k = 0; k < 3; k++) for_readers[k] = __atomic_load_n(&e->for_readers[k], __ATOMIC_RELAXED);
}
void execOpenWaitSrc(Exec *e, uint16_t out[EXEC_HW_QUEUES]) {
  if (!out) return;
  if (!e || !e->wsrc_on) { memset(out, 0, sizeof(uint16_t) * EXEC_HW_QUEUES); return; }
  memcpy(out, e->open_wsrc, sizeof e->open_wsrc);
}
void execOpenAllSite(Exec *e, uint8_t *site, uint8_t *sub) {
  const int on = e && e->wsrc_on;
  if (site) *site = on ? e->open_all_site : 0;
  if (sub) *sub = on ? e->open_all_sub : 0;
}
int execTicketAllSite(Exec *e, uint64_t t, uint8_t *site, uint8_t *sub) {
  uint8_t a = 0, b = 0;
  if (e && e->wsrc_on && t) {
    pthread_mutex_lock(&e->lock);
    const uint64_t top = e->open_ticket > e->committed ? e->open_ticket : e->committed;
    if (t <= top && top - t < EXEC_FLIGHT) { a = e->tk_all_site[t % EXEC_FLIGHT]; b = e->tk_all_sub[t % EXEC_FLIGHT]; }
    pthread_mutex_unlock(&e->lock);
  }
  if (site) *site = a;
  if (sub) *sub = b;
  return a != 0;
}
static const char *up_sub_name(int sub);   // k_up_sub_name, below
// [P2_BUBBLE] totals, once. Silent at execDestroy when nothing was counted.
static void p2_report(Exec *e, const char *why) {
  ExecP2Stats r; execP2Stats(e, &r);
  if (!why && !r.map_tickets && !r.edit_sync_req && !r.label_fallback && !r.staged_joins) return;
  if (__atomic_exchange_n(&e->p2_reported, 1, __ATOMIC_ACQ_REL)) return;
  fprintf(stderr, "[P2_BUBBLE] %s: empty_ticket_opt=1 n_hw=%u map_tickets=%llu map_narrowed=%llu map_fallback_live=%llu "
          "map_fallback_mode=%llu map_jobs_split=%llu map_peer_skipped=%llu map_empty=%llu edit_sync_req=%llu "
          "edit_sync_new=%llu edit_sync_sole=%llu label_fallback=%llu label_fallback_hw=%llu staged_joins=%llu staged_joins_busy=%llu "
          "tq_fresh=1 live_tq=1 map_narrowed_tq=%llu map_narrowed_live=%llu map_live_fb=%llu narrow_join=1 "
          "map_jobs_narrow=%llu map_jobs_narrow_fb=%llu map_jobs_resplit=%llu map_jobs_hw_skipped=%llu\n",
          why ? why : "destroy", e->n_hw, (unsigned long long)r.map_tickets,
          (unsigned long long)r.map_narrowed, (unsigned long long)r.map_fallback_live, (unsigned long long)r.map_fallback_mode,
          (unsigned long long)r.map_jobs_split, (unsigned long long)r.map_peer_skipped, (unsigned long long)r.map_empty,
          (unsigned long long)r.edit_sync_req, (unsigned long long)r.edit_sync_new, (unsigned long long)r.edit_sync_sole, (unsigned long long)r.label_fallback,
          (unsigned long long)r.label_fallback_hw, (unsigned long long)r.staged_joins, (unsigned long long)r.staged_joins_busy,
          (unsigned long long)r.map_narrowed_tq, (unsigned long long)r.map_narrowed_live,
          (unsigned long long)r.map_live_fb, (unsigned long long)r.map_jobs_narrow,
          (unsigned long long)r.map_jobs_narrow_fb, (unsigned long long)r.map_jobs_resplit,
          (unsigned long long)r.map_jobs_hw_skipped);
  fprintf(stderr, "[P2_BUBBLE] %s: map_narrow_v2=3 map_jobs_narrow_vis=%llu map_jobs_vis_tk=%llu maps_live_shadow_ok=%llu "
          "maps_live_shadow_skip=%llu\n", why ? why : "destroy", (unsigned long long)r.map_jobs_narrow_vis,
          (unsigned long long)r.map_jobs_vis_tk, (unsigned long long)r.maps_live_shadow_ok,
          (unsigned long long)r.maps_live_shadow_skip);
  fprintf(stderr, "[P2_BUBBLE] %s: maps_live_narrow_on=1 maps_live_narrow=%llu maps_live_narrow_fb=%llu "
          "maps_live_narrow_skip=%llu maps_live_noprov=%llu maps_live_narrow_why=(mode=%llu shape=%llu req=%llu) "
          "maps_va_free_proven=%llu maps_va_free_unproven=%llu\n", why ? why : "destroy",
          (unsigned long long)r.maps_live_narrow, (unsigned long long)r.maps_live_narrow_fb,
          (unsigned long long)r.maps_live_narrow_skip, (unsigned long long)r.maps_live_noprov,
          (unsigned long long)r.maps_live_narrow_why[EXEC_MLN_WHY_MODE], (unsigned long long)r.maps_live_narrow_why[EXEC_MLN_WHY_SHAPE],
          (unsigned long long)r.maps_live_narrow_why[EXEC_MLN_WHY_REQ], (unsigned long long)r.maps_va_free_proven,
          (unsigned long long)r.maps_va_free_unproven);
  // Continuation line (XNATIVE_MAPS_EPOCH_HOLD, xnative_run.m's held guest pure unmaps).
  fprintf(stderr, "[P2_BUBBLE] %s: maps_epoch_narrow=%llu maps_epoch_proven=%llu maps_epoch_unproven=(patience=%llu "
          "conflict=%llu exit=%llu full=%llu) maps_epoch_hold_ms_max=%.2f\n", why ? why : "destroy",
          (unsigned long long)r.maps_epoch_narrow, (unsigned long long)r.maps_epoch_proven,
          (unsigned long long)r.maps_epoch_unproven[EXEC_MEP_WHY_PATIENCE], (unsigned long long)r.maps_epoch_unproven[EXEC_MEP_WHY_CONFLICT],
          (unsigned long long)r.maps_epoch_unproven[EXEC_MEP_WHY_EXIT], (unsigned long long)r.maps_epoch_unproven[EXEC_MEP_WHY_FULL],
          (double)r.maps_epoch_hold_ns_max / 1e6);
  {
    ExecMapsFoldStats f; execMapsFoldStats(e, &f);
    // MAPS live runs: what the exact request and the bound leave out of the all-HW drain.
    static const char *const row[XN_SH_N] = { "all/exact", "conflict/exact", "conflict/bound" };
    char buf[768];
    int len = 0;
    for (int k = 0; k < XN_SH_N && len < (int)sizeof buf; k++) {
      const ExecMapsShadowRow *w = &f.shadow[k];
      const int n = snprintf(buf + len, sizeof buf - (size_t)len, " %s=(runs=%llu hw0_tk=%llu hw0_skip=%llu hw0_narrower=%llu "
                             "hw0_free=%llu no_wait=%llu)", row[k], (unsigned long long)w->runs, (unsigned long long)w->hw0_tk,
                             (unsigned long long)w->hw0_skip, (unsigned long long)w->hw0_narrower,
                             (unsigned long long)w->hw0_free, (unsigned long long)w->no_wait);
      if (n < 0) break;
      len += n;
    }
    fprintf(stderr, "[P2_BUBBLE] %s: maps_live_hw0_shadow%s\n", why ? why : "destroy", len ? buf : "");
    fprintf(stderr, "[P2_BUBBLE] %s: maps_remap_fold=1 fold_applied=%llu fold_hw0_skipped=%llu fold_full_avoided=%llu "
            "fold_fallback=%llu\n", why ? why : "destroy", (unsigned long long)f.fold_applied,
            (unsigned long long)f.fold_hw0_skipped, (unsigned long long)f.fold_full_avoided, (unsigned long long)f.fold_fallback);
    fprintf(stderr, "[P2_BUBBLE] %s: maps_group_multi=1 map_multi_groups=%llu map_multi_reqs_merged=%llu "
            "map_multi_pages_merged=%llu map_multi_overlap_split=%llu map_multi_cap_split=%llu map_single_groups=%llu "
            "map_single_reqs=%llu map_req_pages=(1:%llu 2-4:%llu 5-16:%llu 17-64:%llu 65-256:%llu >256:%llu) "
            "map_req_unmap=%llu map_req_ex=%llu\n", why ? why : "destroy",
            (unsigned long long)f.multi_groups, (unsigned long long)f.multi_reqs, (unsigned long long)f.multi_pages,
            (unsigned long long)f.overlap_split, (unsigned long long)f.cap_split, (unsigned long long)f.single_groups,
            (unsigned long long)f.single_reqs, (unsigned long long)f.req_hist[0], (unsigned long long)f.req_hist[1],
            (unsigned long long)f.req_hist[2], (unsigned long long)f.req_hist[3], (unsigned long long)f.req_hist[4],
            (unsigned long long)f.req_hist[5], (unsigned long long)f.req_unmap, (unsigned long long)f.req_ex);
  }
  // [MAP_LIVE]: exact hw0 waits against full m->turn self-drains.
  {
    const double gap_mean = r.precise_hw0_gap_cnt ? (double)r.precise_hw0_gap_sum / (double)r.precise_hw0_gap_cnt : 0.0;
    fprintf(stderr, "[MAP_LIVE] %s: precise_hw0_on=1 precise_hw0_skip=%llu precise_hw0_wait=%llu full_turn_drain=%llu "
            "qtype=(dir=%llu cmp=%llu cpy=%llu maps=%llu) bound_gap_mean=%.2f "
            "bound_gap_hist=(0:%llu 1-2:%llu 3-8:%llu 9-32:%llu 33-128:%llu >128:%llu) "
            "fold_applied=%llu fold_hw0_skipped=%llu fold_full_avoided=%llu\n",
            why ? why : "destroy",
            (unsigned long long)r.precise_hw0_skip, (unsigned long long)r.precise_hw0_wait,
            (unsigned long long)r.full_turn_drain,
            (unsigned long long)r.precise_hw0_qtype[0], (unsigned long long)r.precise_hw0_qtype[1],
            (unsigned long long)r.precise_hw0_qtype[2], (unsigned long long)r.precise_hw0_qtype[3],
            gap_mean,
            (unsigned long long)r.precise_hw0_gap_hist[0], (unsigned long long)r.precise_hw0_gap_hist[1],
            (unsigned long long)r.precise_hw0_gap_hist[2], (unsigned long long)r.precise_hw0_gap_hist[3],
            (unsigned long long)r.precise_hw0_gap_hist[4], (unsigned long long)r.precise_hw0_gap_hist[5],
            (unsigned long long)__atomic_load_n(&e->mf.fold_applied, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&e->mf.fold_hw0_skipped, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&e->mf.fold_full_avoided, __ATOMIC_RELAXED));
    ExecMapsFoldStats f; execMapsFoldStats(e, &f);
    if (f.early_runs[0] | f.early_runs[1])
      fprintf(stderr, "[MAPS_EARLY] edits: some_hit n=%llu waited=%llu along_ranges_waited=%llu, none_hit n=%llu waited=%llu along_ranges_waited=%llu\n",
              (unsigned long long)f.early_runs[0], (unsigned long long)f.early_waited[0], (unsigned long long)f.early_along_waited[0],
              (unsigned long long)f.early_runs[1], (unsigned long long)f.early_waited[1], (unsigned long long)f.early_along_waited[1]);
  }
  if (r.map_jobs_narrow_fb) {   // why map_jobs_narrow_req refused (continuation line of [P2_BUBBLE])
    char buf[768];
    int len = 0;
    for (int k = 0; k < EXEC_P2_NARROW_WHY_N; k++) {
      if (!r.map_jobs_narrow_why[k]) continue;
      const char *nm = k == EXEC_P2_NARROW_WHY_SRC_GPU ? "src_gpu" : k == EXEC_P2_NARROW_WHY_STAGED ? "staged"
                     : k == EXEC_P2_NARROW_WHY_OTHER ? "other"
                     : up_sub_name(k);
      const int n = snprintf(buf + len, sizeof buf - (size_t)len, "%s%s:%llu", len ? " " : "", nm,
                             (unsigned long long)r.map_jobs_narrow_why[k]);
      if (n < 0 || (size_t)n >= sizeof buf - (size_t)len) break;
      len += n;
    }
    fprintf(stderr, "[P2_BUBBLE] %s: map_jobs_narrow_why=(%s)\n", why ? why : "destroy", len ? buf : "");
  }
}
// EXEC_UP2_* names ([UPLOAD_SCOPE_HW2]).
static const char *const k_up2_why_name[EXEC_UP2_N] = { "ok", "off", "title", "lazy", "small", "staged", "eval" };
// [UPLOAD_SCOPE] / [UPLOAD_BATCH] totals, once. Silent at execDestroy when no upload was seen.
static int dry_lock(Exec *e);   // the crash report comes through here, and the lock may never be free then
static void up_report(Exec *e, const char *why) {
  ExecUpStats u; execUpStats(e, &u);
  ExecUpBatchStats c; execUpBatchStats(e, &c);
  if (!why && !u.uploads && !c.calls_in) return;
  if (__atomic_exchange_n(&e->up_reported, 1, __ATOMIC_ACQ_REL)) return;
  fprintf(stderr, "[UPLOAD_SCOPE] %s: on=1 n_hw=%u uploads=%llu scoped=%llu isolated=%llu fallback_vis=%llu "
          "fallback_src_gpu=%llu fallback_alias=%llu fallback_other=%llu waits_saved=%llu waited_tickets=%llu "
          "hw2_mode=%d hw2_ok=%llu hw2_fb_open=%llu hw2_fb_other=%llu hw2_jobs=%llu hw2_mib=%.1f\n",
          why ? why : "destroy", e->n_hw, (unsigned long long)u.uploads, (unsigned long long)u.scoped,
          (unsigned long long)u.isolated, (unsigned long long)u.fallback_vis, (unsigned long long)u.fallback_src_gpu,
          (unsigned long long)u.fallback_alias, (unsigned long long)u.fallback_other, (unsigned long long)u.waits_saved,
          (unsigned long long)u.waited_tickets, e->up_hw2, (unsigned long long)u.hw2_ok, (unsigned long long)u.hw2_fb_open,
          (unsigned long long)u.hw2_fb_other, (unsigned long long)u.hw2_jobs, (double)u.hw2_bytes / 1048576.0);
#define UQ(f) (unsigned long long)u.f
  // Every fallback by sub-reason (each fallback counts once; alias_multi_va / alias_unmapped are range bits).
  fprintf(stderr, "[UPLOAD_SCOPE_DETAIL] %s: iso_tickets=%llu scoped_nosave=%llu | vis row_pub=%llu ever_written=%llu "
          "uav_rt=%llu | alias multi_va=%llu unmapped=%llu scoped=%llu wait_rw=%llu wait_wb=%llu rw_disjoint=%llu "
          "outside=%llu host=%llu pages_cap=%llu no_fn=%llu | other shape=%llu noobj=%llu "
          "demat=%llu rt_live=%llu mc2=%llu serial=%llu pending_sync=%llu first=%llu unstamped=%llu "
          "unassigned=%llu conv_pending=%llu | shadow=%d row_pub_level_disjoint=%llu | "
          "wait_rw_budget=%llu rowpub=%d row_pub_contract=%llu row_pub_contract_saved=%llu | "
          "vis_scope=%d vis_scoped=%llu | up_iso=%u iso_skip_off=%llu iso_skip_superseded=%llu iso_skip_no_waiter=%llu\n",
          why ? why : "destroy", UQ(iso_tickets), UQ(scoped_nosave), UQ(vis_row_pub), UQ(vis_ever_written), UQ(vis_uav_rt),
          UQ(alias_multi_va), UQ(alias_unmapped), UQ(alias_scoped), UQ(alias_wait_rw), UQ(alias_wait_wb), UQ(alias_rw_disjoint),
          UQ(alias_outside), UQ(alias_host), UQ(alias_pages_cap), UQ(alias_no_fn), UQ(other_shape),
          UQ(other_noobj), UQ(other_demat), UQ(other_rt_live), UQ(other_mc2),
          UQ(other_serial), UQ(other_pending_sync), UQ(other_first), UQ(other_unstamped), UQ(other_unassigned),
          UQ(other_conv_pending), e->wsrc_on, UQ(row_pub_level_disjoint),
          UQ(alias_wait_rw_budget), e->up_rowpub, UQ(vis_row_pub_contract), UQ(row_pub_contract_saved),
          e->up_vis_scope, UQ(vis_scoped),
          e->up_iso_mode, UQ(iso_skip_off), UQ(iso_skip_superseded), UQ(iso_skip_no_waiter));
  {   // why scoped uploads missed the HW2 lane (sum == hw2_fb_other) and what the size floor kept on HW0.
    char wb[192]; size_t wl = 0;
    for (int k = 1; k < EXEC_UP2_N && wl < sizeof wb; k++) {
      const int n = snprintf(wb + wl, sizeof wb - wl, "%s%s=%llu", wl ? " " : "", k_up2_why_name[k], UQ(hw2_why[k]));
      if (n < 0) break;
      wl += (size_t)n;
    }
    fprintf(stderr, "[UPLOAD_SCOPE_HW2] %s: mode=%d min_bytes=%llu split_min=%llu mat_lazy=1 why=(%s) small_mib=%.1f small_lt64k=%llu member_small=%llu\n",
            why ? why : "destroy", e->up_hw2, (unsigned long long)e->up_hw2_min, (unsigned long long)e->up_hw2_split_min,
            wb,
            (double)u.hw2_small_bytes / 1048576.0, UQ(hw2_small_lt64k), UQ(hw2_member_small));
  }
#undef UQ
  fprintf(stderr, "[UPLOAD_BATCH] %s: on=%d calls_in=%llu calls_out=%llu items_merged=%llu max_jobs=%llu cap=%u "
          "jobs=%llu split_cap=%llu split_hazard=%llu item_failures=%llu "
          "revive_cap=%u revive_coal_jobs=%llu up_hw2_min=%llu dep_invalidated=%llu\n",
          why ? why : "destroy", e->up_batch_on && e->dev.jobs_multi, (unsigned long long)c.calls_in,
          (unsigned long long)c.calls_out, (unsigned long long)c.items_merged, (unsigned long long)c.max_jobs,
          (unsigned)EXEC_UPLOAD_BATCH_CAP, (unsigned long long)c.jobs, (unsigned long long)c.split_cap,
          (unsigned long long)c.split_hazard, (unsigned long long)c.item_failures,
          e->revive_coal_cap, (unsigned long long)__atomic_load_n(&e->revive_coal_jobs, __ATOMIC_RELAXED),
          (unsigned long long)e->up_hw2_min,
          (unsigned long long)__atomic_load_n(&e->faults.dep_invalidated, __ATOMIC_RELAXED));   // work left out behind anything that failed; item_failures has no upload that went alone
  // Uploads grouped / batches kept open past a blocked thread whose texture they do not hold; its flushes. ahead: uploads that ran ahead
  // of older work. kept: that kept their place because older queued work writes what they read. batch_wakes: exec woken inside an open
  // batch for a caller that waits, _asleep: of those, exec was asleep.
  fprintf(stderr, "[UP_WAITER] %s: joined=%llu kept_open=%llu flushes=%llu ahead=%llu kept=%llu batch_wakes=%llu batch_wakes_asleep=%llu\n", why ? why : "destroy",
          (unsigned long long)__atomic_load_n(&e->up_wait_joined, __ATOMIC_RELAXED),
          (unsigned long long)__atomic_load_n(&e->up_wait_kept, __ATOMIC_RELAXED),
          (unsigned long long)__atomic_load_n(&e->up_wait_flushes, __ATOMIC_RELAXED),
          (unsigned long long)__atomic_load_n(&e->n.uploads_ahead, __ATOMIC_RELAXED),
          (unsigned long long)__atomic_load_n(&e->n.uploads_kept, __ATOMIC_RELAXED),
          (unsigned long long)__atomic_load_n(&e->n.batch_wakes, __ATOMIC_RELAXED),
          (unsigned long long)__atomic_load_n(&e->n.batch_wakes_asleep, __ATOMIC_RELAXED));
  if (e->pub_on && dry_lock(e)) {
    fprintf(stderr, "[PUB_WAIT] %s: batches committed with the texture in them=%llu, for a waiter that cannot be told apart=%llu, before other work or none=%llu\n", why ? why : "destroy",
            (unsigned long long)e->pub_flushed[0], (unsigned long long)e->pub_flushed[1], (unsigned long long)e->pub_flushed[2]);
    for (uint32_t k = 0; k < PUB_FROM; k++) {
      if (!e->pub[k].n) continue;
      Dl_info d = {0};
      const int known = e->pub[k].from && dladdr(e->pub[k].from, &d);
      fprintf(stderr, "[PUB_WAIT] %s: from=%s image+0x%llx n=%llu ms=%.1f most_ms=%.2f upload_queued=%llu tickets_ahead=%llu behind_work=%llu behind_asked=%llu behind_tickets=%llu "
              "ended_by_upload=%llu ended_by_readers=%llu stopped=%llu\n", why ? why : "destroy", known && d.dli_sname ? d.dli_sname : "?",
              known ? (unsigned long long)((uintptr_t)e->pub[k].from - (uintptr_t)d.dli_fbase) : 0ull, (unsigned long long)e->pub[k].n, (double)e->pub[k].ns / 1e6, (double)e->pub[k].most / 1e6,
              (unsigned long long)e->pub[k].queued, (unsigned long long)e->pub[k].tickets, (unsigned long long)e->pub[k].behind[0], (unsigned long long)e->pub[k].behind[1],
              (unsigned long long)e->pub[k].behind[2], (unsigned long long)e->pub[k].end[0], (unsigned long long)e->pub[k].end[1], (unsigned long long)e->pub[k].end[2]);
      static const char *const no[EXEC_NS_COUNT] = {"not asked", "no such row", "the slot had an older generation of this row", "the texture is not read-only", "the new row has ended", "the new row can be written",
        "the new row belongs to another texture", "the new row's change back has not ended", "the new row has no 2D or 3D view", "the old row has ended", "the old row is staged itself, and work was handed over since", "the old row's change back has not ended",
        "the old row can be written", "the old texture has no storage yet", "another type of texture", "another class of format", "the old row shows a stand-in", "the old row's change still waits",
        "staged already, with another old texture", "staged already, and only one of the two slots had a texture", "no memory", "unfinished work may have the new row in use"};
      static const char *const had[EXEC_OLD_COUNT] = {"a texture", "an empty view", "words that could not be read"};
      const char *const by = known && d.dli_sname ? d.dli_sname : "?";
      for (uint32_t w = 0; w < EXEC_NS_COUNT; w++)
        if (e->pub_why[k][w].n) fprintf(stderr, "[PUB_WHY] %s: from=%s n=%llu ms=%.1f most_ms=%.2f not staged: %s\n", why ? why : "destroy", by, (unsigned long long)e->pub_why[k][w].n, (double)e->pub_why[k][w].ns / 1e6, (double)e->pub_why[k][w].most / 1e6, no[w]);
      for (uint32_t w = 0; w < EXEC_OLD_COUNT; w++)
        if (e->pub_old[k][w].n) fprintf(stderr, "[PUB_WHY] %s: from=%s n=%llu ms=%.1f most_ms=%.2f the slot had %s\n", why ? why : "destroy", by, (unsigned long long)e->pub_old[k][w].n, (double)e->pub_old[k][w].ns / 1e6, (double)e->pub_old[k][w].most / 1e6, had[w]);
    }
    fprintf(stderr, "[PUB_WHY] %s: rows staged over a texture=%llu, over an empty view=%llu, over unreadable words=%llu; of all these possibly in use=%llu, certainly in a slot before=%llu; no wait after a refusal=%llu\n", why ? why : "destroy",
            (unsigned long long)e->pub_ok[EXEC_OLD_ROW], (unsigned long long)e->pub_ok[EXEC_OLD_EMPTY], (unsigned long long)e->pub_ok[EXEC_OLD_UNREAD], (unsigned long long)e->pub_used[0], (unsigned long long)e->pub_used[1], (unsigned long long)e->pub_no_wait);
    pthread_mutex_unlock(&e->lock);
  }
  if (e->pub_list && dry_lock(e)) { xnPubTexPrint(e->pub_list, why ? why : "destroy"); pthread_mutex_unlock(&e->lock); }
  if (e->hold_on) {
    uint64_t asks, textures;
    execExportHoldStats(e, &asks, &textures);
    fprintf(stderr, "[EXPORT_HOLD] %s: storage not given back because a copy to guest memory still needed it: times=%llu textures=%llu\n", why ? why : "destroy", (unsigned long long)asks, (unsigned long long)textures);
  }
  if (e->held_on) fprintf(stderr, "[EDIT_FREED] %s: uploads whose page edit went out in a group with an older one, free to run ahead since then=%llu\n", why ? why : "destroy", (unsigned long long)e->edit_freed);
  if (e->held_on) {
    uint64_t all = 0, upto = 0;
    uint32_t mid = 0;
    for (uint32_t k = 0; k < 65; k++) all += e->held_many[k];
    while (all && (upto += e->held_many[mid]) * 2u < all) mid++;
    if (all) fprintf(stderr, "[HELD_JOIN] %s: held writes when there were too many: median %u to %u, most %u%s\n", why ? why : "destroy", mid * 64u, mid * 64u + 63u, e->held_most,
            mid == 64u ? " (the median is 4096 or more)" : "");
  }
  if (e->held_on)
    fprintf(stderr, "[HELD_JOIN] %s: uploads that did not join an older one because held work: writes their bytes=%llu, converts there=%llu, edits their addresses=%llu, has too many writes=%llu, "
            "an edit may lead a write there=%llu; of these only behind waits that were met=%llu; jobs that joined=%llu\n", why ? why : "destroy", (unsigned long long)e->held_joins[0], (unsigned long long)e->held_joins[1], (unsigned long long)e->held_joins[2],
            (unsigned long long)e->held_joins[3], (unsigned long long)e->held_joins[4], (unsigned long long)e->held_met, (unsigned long long)__atomic_load_n(&e->revive_coal_jobs, __ATOMIC_RELAXED));
  fprintf(stderr, "[DS_EARLY_HW2] %s: deferred=%llu promoted_already_done=%llu promoted_waited=%llu explicit_promoted=%llu\n",
          why ? why : "destroy",
          (unsigned long long)__atomic_load_n(&e->ds_early_hw2_deferred, __ATOMIC_RELAXED),
          (unsigned long long)__atomic_load_n(&e->ds_early_hw2_promoted_done, __ATOMIC_RELAXED),
          (unsigned long long)__atomic_load_n(&e->ds_early_hw2_promoted_wait, __ATOMIC_RELAXED),
          (unsigned long long)__atomic_load_n(&e->ds_early_hw2_explicit_promoted, __ATOMIC_RELAXED));
  if (e->pub_on && dry_lock(e)) {
    const uint64_t kept = e->early_kept, waited = e->early_waited;
    pthread_mutex_unlock(&e->lock);
    fprintf(stderr, "[DS_EARLY_ROW] %s: early tickets not left out because a row shows their texture=%llu, queue 0 waited for one that still ran=%llu\n",
            why ? why : "destroy", (unsigned long long)kept, (unsigned long long)waited);
  }
}
uint64_t execBatchIdleFlushStats(Exec *e, uint64_t *out_pre, uint64_t *out_post) {
  if (!e) { if (out_pre) *out_pre = 0; if (out_post) *out_post = 0; return 0; }
  if (out_pre) *out_pre = __atomic_load_n(&e->batch_idle_pre_flushes, __ATOMIC_RELAXED);
  if (out_post) *out_post = __atomic_load_n(&e->batch_idle_post_flushes, __ATOMIC_RELAXED);
  return __atomic_load_n(&e->batch_idle_flushes, __ATOMIC_RELAXED);
}
void execPokeHw0Drop(Exec *e, uint32_t new_out) {
  if (!e) return;
  int mode = __atomic_load_n(&e->sleeping_open_hw0, __ATOMIC_SEQ_CST);
  if (mode == 0) return;
  if (new_out > 0u) return;
  pthread_mutex_lock(&e->lock);
  mode = __atomic_load_n(&e->sleeping_open_hw0, __ATOMIC_RELAXED);
  if (e->sleeping && e->open_ticket && mode) {
    __atomic_add_fetch(&e->hw0_poke_wakes, 1ull, __ATOMIC_RELAXED);
    if (xnWtOn() && !g_poke_wk.who) xnWtSignal(XN_WT_EXEC_IDLE, 0, &g_poke_wk);
    pthread_cond_signal(&e->work);
  }
  pthread_mutex_unlock(&e->lock);
}
void execPokeHw0Idle(Exec *e) {
  execPokeHw0Drop(e, 0u);
}
uint64_t execHw0PokeWakes(Exec *e) {
  return e ? __atomic_load_n(&e->hw0_poke_wakes, __ATOMIC_RELAXED) : 0ull;
}
void execBatchSplitStats(Exec *e, ExecBatchSplitStats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!e) return;
  out->hw0_flushes    = __atomic_load_n(&e->hw0_flush_total, __ATOMIC_RELAXED);
  out->hw0_dry        = __atomic_load_n(&e->hw0_flush_reason[FLUSH_DRY], __ATOMIC_RELAXED);
  out->hw0_fence      = __atomic_load_n(&e->hw0_flush_reason[FLUSH_FENCE_SIG], __ATOMIC_RELAXED);
  out->sig_coal       = __atomic_load_n(&e->coalesced_signals, __ATOMIC_RELAXED);
  out->sig_flush_wait = __atomic_load_n(&e->coalesced_signal_flushes_wait, __ATOMIC_RELAXED);
  out->sig_flush_cpu  = __atomic_load_n(&e->coalesced_signal_flushes_cpu, __ATOMIC_RELAXED);
}
void execSetFreshMapHooks(Exec *e, ExecFreshMapBeginFn begin_fn, ExecFreshMapEndFn end_fn, void *ctx) {
  if (!e) return;
  pthread_mutex_lock(&e->lock);
  e->fresh_map_begin = begin_fn;
  e->fresh_map_end = end_fn;
  e->fresh_map_ctx = ctx;
  pthread_mutex_unlock(&e->lock);
}
static void batch_idle_report(Exec *e, const char *why) {
  const uint64_t tot = __atomic_load_n(&e->batch_idle_flushes, __ATOMIC_RELAXED);
  if (!why && !tot) return;
  if (__atomic_exchange_n(&e->batch_idle_reported, 1, __ATOMIC_ACQ_REL)) return;
  fprintf(stderr, "[BATCH_IDLE_FLUSH] %s: on=1 total=%llu pre=%llu post=%llu\n",
          why ? why : "destroy",
          (unsigned long long)tot,
          (unsigned long long)__atomic_load_n(&e->batch_idle_pre_flushes, __ATOMIC_RELAXED),
          (unsigned long long)__atomic_load_n(&e->batch_idle_post_flushes, __ATOMIC_RELAXED));
}
static void batch_split_census_report(Exec *e, const char *why) {
  const uint64_t tot = __atomic_load_n(&e->hw0_flush_total, __ATOMIC_RELAXED);
  if (!why && !tot) return;
  if (__atomic_exchange_n(&e->batch_split_reported, 1, __ATOMIC_ACQ_REL)) return;
  uint64_t r[FLUSH_REASON_N];
  for (uint32_t k = 0; k < FLUSH_REASON_N; k++) r[k] = __atomic_load_n(&e->hw0_flush_reason[k], __ATOMIC_RELAXED);
  const uint64_t pw = __atomic_load_n(&e->hw0_poke_wakes, __ATOMIC_RELAXED);
  // small_up= is the sum of the four upload flush sites (scripts parse it); the split and the later counters follow (su_*: the reason a
  // FLUSH_SMALL_UP-labelled flush would carry otherwise).
  const uint64_t small_up_all = r[FLUSH_SMALL_UP] + r[FLUSH_UP_ISO] + r[FLUSH_UP_SYNC] + r[FLUSH_UP_DRY];
#define W22D_LD(x) (unsigned long long)__atomic_load_n(&(x), __ATOMIC_RELAXED)
  fprintf(stderr,
          "[BATCH_SPLIT_CENSUS] hw0_flushes=%llu dry=%llu hw_sw=%llu xwait=%llu fence=%llu small_up=%llu "
          "idle=%llu map=%llu pres=%llu caps=%llu oth=%llu poke_wakes=%llu "
          "sig_coal=%llu sig_flush_wait=%llu sig_flush_cpu=%llu "
          "up_iso=%llu up_sync=%llu up_dry=%llu up_xwait_hw1=%llu up_xwait_hw2=%llu "
          "map_tq_join=%llu "
          "su_xwait=%llu su_caps=%llu su_oth=%llu tq_join_on=1\n",
          (unsigned long long)tot,
          (unsigned long long)r[FLUSH_DRY], (unsigned long long)r[FLUSH_HW_SWITCH],
          (unsigned long long)r[FLUSH_CROSS_WAIT], (unsigned long long)r[FLUSH_FENCE_SIG],
          (unsigned long long)small_up_all, (unsigned long long)r[FLUSH_IDLE_RUNWAY],
          (unsigned long long)r[FLUSH_MAP_SYNC], (unsigned long long)r[FLUSH_PRESENT],
          (unsigned long long)r[FLUSH_CAPS], (unsigned long long)r[FLUSH_OTHER],
          (unsigned long long)pw,
          (unsigned long long)__atomic_load_n(&e->coalesced_signals, __ATOMIC_RELAXED),
          (unsigned long long)__atomic_load_n(&e->coalesced_signal_flushes_wait, __ATOMIC_RELAXED),
          (unsigned long long)__atomic_load_n(&e->coalesced_signal_flushes_cpu, __ATOMIC_RELAXED),
          (unsigned long long)r[FLUSH_UP_ISO], (unsigned long long)r[FLUSH_UP_SYNC], (unsigned long long)r[FLUSH_UP_DRY],
          W22D_LD(e->up_xwait_hw[1]), W22D_LD(e->up_xwait_hw[2]),
          W22D_LD(e->map_tq_joined),
          W22D_LD(e->up_small_under[FLUSH_CROSS_WAIT]), W22D_LD(e->up_small_under[FLUSH_CAPS]),
          W22D_LD(e->up_small_under[FLUSH_OTHER]));
#undef W22D_LD
}
// Compact [RB_SCOPED] run totals so far, for the periodic heartbeat, so a run that times out / crashes before its exit report still
// leaves them in the log.
size_t execRbHbLine(Exec *e, char *out, size_t max) {
  if (!e || !out || !max) return 0;
  ExecRbStats r; execRbStats(e, &r);
#define U(x) (unsigned long long)(x)
  const int k = snprintf(out, max, "rb(req=%llu scoped=%llu hw2=%llu waited=%llu fb_alias=%llu fb_uav=0 fb_pending=%llu "
                         "slot_ok=%llu noslot=%llu)",
                         U(r.requests), U(r.scoped), U(r.hw2), U(r.waited_tickets), U(r.fallback_alias),
                         U(r.fallback_pending), U(r.rb_slot_ok), U(r.rb_slot_noslot));
#undef U
  return k > 0 ? ((size_t)k < max ? (size_t)k : max - 1) : 0;
}
// The crash report comes through here too, and the lock may never be free then.
static int dry_lock(Exec *e) {
  for (int k = 0; pthread_mutex_trylock(&e->lock); k++) { if (k == 100) return 0; usleep(1000); }
  return 1;
}
// Exit report, once: how often a list inside a batch found the exec thread asleep with no batch open, and how long it lay
// there. Then the 3D frames with such a list, as f3d:union:main:compute:copy, each queue lists/sum/longest/held, in us
// (DryFrame); a frame that is not listed had none. tools/bench/dry_wake.py cuts out the timed part. No malloc: see dry_lock.
static void dry_wake_report(Exec *e, const char *why) {
  if (!why || __atomic_exchange_n(&e->dry_reported, 1, __ATOMIC_ACQ_REL) || !dry_lock(e)) return;
  uint64_t p[4], s[4], n[4], m[4];
  memcpy(p, e->dry_puts, sizeof p); memcpy(s, e->dry_sleeps, sizeof s); memcpy(n, e->dry_ns, sizeof n); memcpy(m, e->dry_max_ns, sizeof m);
  const uint64_t to = e->dry_frames, from = to > DRY_RING ? to - DRY_RING : 0u;
  pthread_mutex_unlock(&e->lock);
#define C(k) (unsigned long long)p[k], (unsigned long long)s[k], (double)n[k] / 1e6, (double)m[k] / 1e6
  fprintf(stderr, "[BATCH_DRY_WAKE] %s: on=0 frames=%llu listed=%llu (lists/sleeps/held_ms/max_ms) direct=%llu/%llu/%.3f/%.3f "
                  "compute=%llu/%llu/%.3f/%.3f copy=%llu/%llu/%.3f/%.3f other=%llu/%llu/%.3f/%.3f\n", why,
          (unsigned long long)to, (unsigned long long)(to - from), C(0), C(1), C(2), C(3));
#undef C
  for (uint64_t at = from; at < to; at += DRY_LINE) {
    DryFrame f[DRY_LINE];
    const uint32_t k = to - at < DRY_LINE ? (uint32_t)(to - at) : DRY_LINE;
    if (!dry_lock(e)) return;   // the reader sees that frames are missing
    for (uint32_t i = 0; i < k; i++) f[i] = e->dry_ring[(at + i) % DRY_RING];
    pthread_mutex_unlock(&e->lock);
    char line[DRY_LINE * 14u * 21u + 1u];   // one write per line: other threads log too. 14 numbers of at most 20 digits a frame
    int len = 0;
#define US(ns) (unsigned long long)(((ns) + 500u) / 1000u)
    for (uint32_t i = 0; i < k; i++) {
      len += snprintf(line + len, sizeof line - (size_t)len, " %llu:%llu", (unsigned long long)f[i].f3d, US(f[i].union_ns));
      for (uint32_t c = 0; c < 3u; c++)
        len += snprintf(line + len, sizeof line - (size_t)len, ":%llu/%llu/%llu/%llu", (unsigned long long)f[i].lists[c],
                        US(f[i].sum_ns[c]), US(f[i].max_ns[c]), US(f[i].held_ns[c]));
    }
#undef US
    fprintf(stderr, "[BATCH_DRY_WAKE_F]%s\n", line);
  }
}
void execRbReport(Exec *e, const char *why) {
  if (!e) return;
  p2_report(e, why);
  up_report(e, why);
  batch_idle_report(e, why);
  batch_split_census_report(e, why);
  dry_wake_report(e, why);
  execRtLateReport(e, why ? why : "destroy");
  ExecRbStats r; execRbStats(e, &r);
  if (!why && !r.requests) return;   // execDestroy: silent when nothing asked (the run's exit drain reports always)
  if (__atomic_exchange_n(&e->rb_reported, 1, __ATOMIC_ACQ_REL)) return;
  fprintf(stderr, "[RB_SCOPED] %s: on=1 n_hw=%u requests=%llu scoped=%llu hw2=%llu fallback_off=0 fallback_unknown=%llu "
          "fallback_alias=%llu fallback_alias_coh=%llu fallback_alias_mem=%llu fallback_uav=0 "
          "fallback_shape=%llu fallback_pending=%llu fallback_lane=%llu waited_tickets=%llu wait_saved_tickets=%llu "
          "req_empty=%llu alias_va=%llu fallback_uav_obj=0 fallback_uav_parent=0 uav_scoped=%llu "
          "uav_scoped_obj=%llu uav_scoped_parent=%llu uav_waited_tickets=%llu uav_saved_tickets=%llu uav_on=1 "
          "texw=2 rb_add_epoch=%llu rb_add_uav=%llu rb_add_conv=%llu rb_add_last_used=%llu rb_uav_skipped_notexw=%llu "
          "rb_slot_ok=%llu rb_slot_noslot=%llu rb_slot_global_extra=%llu premap_tickets=%llu premap_jobs=%llu "
          "premap_failed=%llu\n",
          why ? why : "destroy", e->n_hw, (unsigned long long)r.requests, (unsigned long long)r.scoped,
          (unsigned long long)r.hw2, (unsigned long long)r.fallback_unknown,
          (unsigned long long)r.fallback_alias, (unsigned long long)r.fallback_alias_coh,
          (unsigned long long)r.fallback_alias_mem,
          (unsigned long long)r.fallback_shape, (unsigned long long)r.fallback_pending, (unsigned long long)r.fallback_lane,
          (unsigned long long)r.waited_tickets, (unsigned long long)r.wait_saved_tickets, (unsigned long long)r.req_empty,
          (unsigned long long)r.alias_va,
          (unsigned long long)r.uav_scoped, (unsigned long long)r.uav_scoped_obj, (unsigned long long)r.uav_scoped_parent,
          (unsigned long long)r.uav_waited_tickets, (unsigned long long)r.uav_saved_tickets,
          (unsigned long long)r.rb_add_epoch, (unsigned long long)r.rb_add_uav,
          (unsigned long long)r.rb_add_conv, (unsigned long long)r.rb_add_last_used,
          (unsigned long long)r.uav_skipped_notexw,
          (unsigned long long)r.rb_slot_ok, (unsigned long long)r.rb_slot_noslot, (unsigned long long)r.rb_slot_global_extra,
          (unsigned long long)r.premap_tickets, (unsigned long long)r.premap_jobs, (unsigned long long)r.premap_failed);
}
ExecFence *execFence(Exec *e, uint64_t *cell) {
  ExecFence *f = calloc(1, sizeof *f); if (!f) return NULL;
  f->e = e; f->cell = cell; pthread_mutex_lock(&e->lock); f->next = e->fences; e->fences = f; pthread_mutex_unlock(&e->lock); return f;
}
static void set(Exec *e, ExecFence *f, uint64_t v) { // lock held, given up while notifies run: the cell first
  __atomic_store_n(f->cell, v, __ATOMIC_RELEASE);
  poke(e);
  Note *run = NULL, **end = &run;
  for (Note **at = &f->notes; *at;) {
    Note *n = *at;
    if (n->value <= v && (!n->fn_ex || !fence_span_failed_locked(f, n->value))) {
      *at = n->next; n->next = NULL; *end = n; end = &n->next;
    } else {
      at = &(*at)->next;
    }
  }
  pthread_mutex_unlock(&e->lock);
  for (Note *n; (n = run); free(n)) {
    run = n->next;
    if (n->fn_ex) n->fn_ex(n->ctx, 0);
    else if (n->fn) n->fn(n->ctx);
  }
  pthread_mutex_lock(&e->lock);
}
void execFenceSet(ExecFence *f, uint64_t value) {
  pthread_mutex_lock(&f->e->lock);
  uint64_t old_cell = __atomic_load_n(f->cell, __ATOMIC_ACQUIRE);
  f->cpu_seq++;
  if (value < old_cell || value == 0) {
    f->reset_seq++;
    f->pending = 0;
    f->committed = value;
    f->ticket = 0;
    f->nfail_spans = 0;
    memset(&f->sync, 0, sizeof f->sync);
  } else {
    // Explicit CPU advance to `value` satisfies any failed values <= value while preserving higher failed spans.
    uint32_t w = 0;
    for (uint32_t k = 0; k < f->nfail_spans; k++) {
      FailSpan sp = f->fail_spans[k];
      if (sp.reset_seq != f->reset_seq || sp.hi <= value) continue;
      if (sp.lo < value) sp.lo = value;
      f->fail_spans[w++] = sp;
    }
    f->nfail_spans = w;
    if (value >= f->committed) {
      f->ticket = 0;
      memset(&f->sync, 0, sizeof f->sync);
    }
  }
  xnWtRelease(0, f->cell, value);
  set(f->e, f, value);
  pthread_mutex_unlock(&f->e->lock);
}
int execFenceNotifyEx(ExecFence *f, uint64_t value, ExecFenceNotifyExFn fn, void *ctx) {
  if (!f || !fn) return -1;
  Exec *e = f->e; pthread_mutex_lock(&e->lock);
  if (fence_span_failed_locked(f, value)) {
    pthread_mutex_unlock(&e->lock);
    fn(ctx, 1);
    return -1;
  }
  if (__atomic_load_n(f->cell, __ATOMIC_ACQUIRE) >= value) {
    pthread_mutex_unlock(&e->lock);
    fn(ctx, 0);
    return 1;
  }
  if (dead_load(e) || quit_load(e)) {
    pthread_mutex_unlock(&e->lock);
    fn(ctx, 1);
    return -1;
  }
  Note *n = malloc(sizeof *n); if (!n) abort();
  *n = (Note){NULL, value, NULL, fn, ctx};
  Note **at = &f->notes; while (*at) at = &(*at)->next; *at = n;
  poke(e);
  pthread_mutex_unlock(&e->lock);
  return 0;
}
int execFenceFailed(const ExecFence *f, uint64_t value) {
  if (!f || !f->e) return 1;
  Exec *e = f->e;
  pthread_mutex_lock(&e->lock);
  int bad = fence_span_failed_locked(f, value);
  uint64_t cur = __atomic_load_n(f->cell, __ATOMIC_ACQUIRE);
  if (!bad) {
    bad = (cur < value) && (dead_load(e) || quit_load(e));
    if (!bad && cur < value && __atomic_load_n(&f->in_open_batch, __ATOMIC_ACQUIRE) > 0u) {
      __atomic_store_n(&((ExecFence *)f)->poll_flush, 1u, __ATOMIC_RELEASE);
      poke(e);
    }
  }
  pthread_mutex_unlock(&e->lock);
  return bad;
}
int execFenceHasFailure(const ExecFence *f) {
  if (!f || !f->e) return 1;
  Exec *e = f->e;
  pthread_mutex_lock(&e->lock);
  int bad = (dead_load(e) || quit_load(e));
  if (!bad && f->nfail_spans > 0) {
    // Any latched failure span in the current reset epoch stays observable via GetCompletedValue() == UINT64_MAX
    // (even if a later healthy GPU signal advances *cell) until cleared or reset via execFenceSet().
    for (uint32_t k = 0; k < f->nfail_spans; k++) {
      if (f->fail_spans[k].reset_seq == f->reset_seq) {
        bad = 1;
        break;
      }
    }
  }
  if (!bad && __atomic_load_n(&f->in_open_batch, __ATOMIC_ACQUIRE) > 0u) {
    __atomic_store_n(&((ExecFence *)f)->poll_flush, 1u, __ATOMIC_RELEASE);
    poke(e);
  }
  pthread_mutex_unlock(&e->lock);
  return bad;
}
void execFenceNotify(ExecFence *f, uint64_t value, void (*fn)(void *), void *ctx) {
  if (!f || !fn) return;
  Exec *e = f->e; pthread_mutex_lock(&e->lock);
  if (__atomic_load_n(f->cell, __ATOMIC_ACQUIRE) >= value) { pthread_mutex_unlock(&e->lock); fn(ctx); return; }
  if (dead_load(e) || quit_load(e)) {
    pthread_mutex_unlock(&e->lock);
    return; // device-lost/quit: a success callback must not run
  }
  Note *n = malloc(sizeof *n); if (!n) abort();
  *n = (Note){NULL, value, fn, NULL, ctx}; Note **at = &f->notes; while (*at) at = &(*at)->next; *at = n;
  poke(e);
  pthread_mutex_unlock(&e->lock);
}
static int pred_ok(uint64_t val, uint64_t mask, ExecCmp cmp, uint64_t target) {
  uint64_t m = val & mask;
  switch (cmp) {
  case EXEC_CMP_GE: return m >= target;
  case EXEC_CMP_EQ: return m == target;
  case EXEC_CMP_NE: return m != target;
  case EXEC_CMP_GT: return m >  target;
  }
  return 0;
}
static uint64_t min_queue_arrival_locked(const Queue *q) {
  const Item *i = q->head;
  if (!i) return UINT64_MAX;
  uint64_t m = i->arrival;
  if (__builtin_expect(i->ahead != 0, 0)) {
    for (i = i->next; i; i = i->next) {
      if (i->arrival < m) m = i->arrival;
      if (!i->ahead) break; // all remaining non-ahead items are in strictly ascending arrival order
    }
  }
  return m;
}
static int queued_before(Exec *e, uint64_t arrival) {
  if (e->running_arrival && e->running_arrival <= arrival) return 1;
  for (uint32_t q = 0; q <= MAINT; q++) if (min_queue_arrival_locked(&e->queue[q]) <= arrival) return 1;
  return 0;
}
static uint64_t oldest_queued_locked(const Exec *e) {   // queued_before(e, a) is: oldest <= a
  uint64_t m = e->running_arrival ? e->running_arrival : UINT64_MAX;
  for (uint32_t q = 0; q <= MAINT; q++) { const uint64_t a = min_queue_arrival_locked(&e->queue[q]); if (a < m) m = a; }
  return m;
}
static uint32_t retire_resolve_locked(Exec *e) {   // the entries looked at
  resolve_readers_locked(e);
  return e->retire.wait ? xnRetireResolve(&e->retire, oldest_queued_locked(e), retire_ticket_locked(e), e->ended) : 0u;
}
static uint64_t retire_ticket_locked(const Exec *e) {
  return e->open_ticket ? e->open_ticket : e->committed;
}
// Later title submits already wait on earlier MAINT uploads through need_maint_seq and queue[MAINT].sync. Only an older, still live
// shader can race publication. Resolve its retirement once per submission burst, using the same queued/running/open-ticket boundary as
// deferred release: this lets a loading burst coalesce instead of flushing one ticket per SRV.
int execTexUploadNeedsWait(Exec *e, ExecHandle h) {
  if (!execTexUploadPending(h)) return 0;
  pthread_mutex_lock(&e->lock);
  if (!tex_upload_pending_locked(e, h, 1, NULL)) {
    pthread_mutex_unlock(&e->lock);
    return 0;
  }
  resolve_readers_locked(e);
  int wait = e->last_bind_arrival || e->last_bind_ticket > e->ended;
  pthread_mutex_unlock(&e->lock);
  return wait;
}
int execReadersLeft(Exec *e) {
  pthread_mutex_lock(&e->lock);
  resolve_readers_locked(e);
  const int left = e->last_bind_arrival || e->last_bind_ticket > e->ended;
  pthread_mutex_unlock(&e->lock);
  return left;
}
static int resolve_deferred(Exec *e, uint32_t kind) {   // 1: one of them can be freed. kind: XN_TK_WALK_*
  const uint64_t t0 = xnJobsFrame() ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
  const uint32_t looked = retire_resolve_locked(e);
  XnBurstFrame *const f = xnBurstFrame();
  if (f) xnTicketWalk(&f->tk, kind, looked, e->retire.n);
  if (f && t0) XN_BURST_ADD(f, tk.walk_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
  return xnRetireDue(&e->retire);
}
// g (unlinked from e->retire or e->parked, e->lock held) is a retired handle drop: every item queued before it was encoded and its retire
// ticket ended. Reclaim the slot when nothing names the handle any more (checked under e->lock, after the device's look under its own
// lock), else look again some tickets later (2, 4, .. 256 tickets apart). After RECLAIM_FAST_LOOKS failed looks (~4.6k tickets) the
// handle is counted stuck (with the EXEC_RW reasons of that look) and parked: execFinish re-looks the parked ones in bounded batches
// (park_pass) until they are reclaimable, so a condition that outlives the fast schedule (a loading burst's backlog) delays the reclaim
// but never leaks the slot.
enum { RECLAIM_FAST_LOOKS = 24, PARK_BATCH = 256, PARK_EVERY = 64 };
static uint32_t reclaim_why_locked(Exec *e, ExecHandle h, ExecObject *o) {
  uint32_t why = 0;
  if (e->dev.reclaim_why) {   // only execFinish reclaims, and it runs one at a time: o stays this handle's
    pthread_mutex_unlock(&e->lock);
    why = e->dev.reclaim_why(e->dev.self, o) & ~(uint32_t)(EXEC_RW_DEV_ROW - 1u);
    pthread_mutex_lock(&e->lock);
  }
  if (atomic_load_explicit(&o->alive, memory_order_acquire)) why |= EXEC_RW_ALIVE;
  if (atomic_load_explicit(&o->pending_uploads, memory_order_acquire)) why |= EXEC_RW_PENDING_UP;
  if (atomic_load_explicit(&o->pending_exports, memory_order_acquire)) why |= EXEC_RW_PENDING_EX;
  if (atomic_load_explicit(&o->queued_uploads, memory_order_acquire)) why |= EXEC_RW_QUEUED_UP;
  if (atomic_load_explicit(&o->rt_live, memory_order_acquire)) why |= EXEC_RW_RT_LIVE;
  if (tex_upload_pending_locked(e, h, 0, NULL)) why |= EXEC_RW_UPLOAD_REF;
  return why;
}
static void park_locked(Exec *e, Gone *g) {
  g->next = NULL; *e->parked_tail = g; e->parked_tail = &g->next; e->nparked++;
}
static void reclaim_gone(Exec *e, Gone *g) {
  ExecObject *o = slot(g->handle);
  const int was_parked = g->tries >= RECLAIM_FAST_LOOKS;
  uint32_t why = o ? reclaim_why_locked(e, g->handle, o) : 0;
  if (!o || (!why && execReclaimHandle(g->handle))) {
    if (was_parked) {
      atomic_fetch_sub_explicit(&pool_parked, 1u, memory_order_relaxed);
      if (o) atomic_fetch_add_explicit(&pool_late, 1u, memory_order_relaxed);
    }
    free(g); return;
  }
  if (was_parked) { park_locked(e, g); return; }
  if (++g->tries >= RECLAIM_FAST_LOOKS) {
    atomic_fetch_add_explicit(&pool_stuck, 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&pool_parked, 1u, memory_order_relaxed);
    for (uint32_t b = 0; b < EXEC_RW_N; b++) if (why >> b & 1u) atomic_fetch_add_explicit(&pool_why[b], 1u, memory_order_relaxed);
    if (!e->parked) e->park_ticket = e->ended + PARK_EVERY;
    park_locked(e, g); return;
  }
  g->deferred = 0; g->ticket = e->ended + (1ull << (g->tries < 8 ? g->tries : 8));
  xnRetirePut(&e->retire, g, e->ended);
}
// One bounded look at the parked reclaims (the oldest PARK_BATCH; the ones still held go to the back).
static void park_pass(Exec *e) {
  e->park_ticket = e->ended + PARK_EVERY;
  uint32_t n = e->nparked < PARK_BATCH ? e->nparked : PARK_BATCH;
  while (n-- && e->parked) {
    Gone *g = e->parked;
    if (!(e->parked = g->next)) e->parked_tail = &e->parked;
    e->nparked--;
    reclaim_gone(e, g);
  }
}
static void gone(Exec *e, Gone g) {
  Gone *n = malloc(sizeof *n); if (!n) abort();
  *n = g; pthread_mutex_lock(&e->lock);
  if (n->deferred) {
    n->after_arrival = e->arrivals;
    if (!queued_before(e, n->after_arrival)) {
      n->deferred = 0;
      uint64_t rt = retire_ticket_locked(e);
      if (rt > n->ticket) n->ticket = rt;
    }
  }
  int now = !n->deferred && n->ticket <= e->ended;
  if (n->deferred) xnRetireWait(&e->retire, n); else xnRetirePut(&e->retire, n, e->ended);
  pthread_mutex_unlock(&e->lock); if (now) e->dev.post(e->dev.self);
}
void execRelease(Exec *e, ExecHandle h, uint64_t after) { if (!execObject(h)) execFault(e, "dead-handle", "release of %u", h); else gone(e, (Gone){NULL, after, 0, h, 0, 0, 0, NULL, NULL, 0, 0}); }
void execReleaseAfterQueued(Exec *e, ExecHandle h) { if (!execObject(h)) execFault(e, "dead-handle", "release of %u", h); else gone(e, (Gone){NULL, 0, 0, h, 0, 0, 1, NULL, NULL, 0, 0}); }
void execDeferAfterQueued(Exec *e, void (*fn)(void *), void *ctx) { if (!e || !fn) return; gone(e, (Gone){NULL, 0, 0, 0, 0, 0, 1, fn, ctx, 0, 0}); }
void execSetRowFreed(Exec *e, ExecRowFreedFn fn, void *ctx) {
  if (!e) return;
  pthread_mutex_lock(&e->lock);
  if (!fn) {
    if (!ctx || e->row_freed_ctx == ctx) {
      e->row_freed_fn = NULL;
      e->row_freed_ctx = NULL;
    }
    while (e->row_freed_inflight > 0) pthread_cond_wait(&e->moved, &e->lock);
    pthread_mutex_unlock(&e->lock);
    return;
  }
  if (e->row_freed_fn && e->row_freed_ctx != ctx) {
    pthread_mutex_unlock(&e->lock);
    execFault(e, "refused-stream", "execSetRowFreed already registered by another device");
    return;
  }
  e->row_freed_fn = fn;
  e->row_freed_ctx = ctx;
  pthread_mutex_unlock(&e->lock);
}
void execRowRelease(Exec *e, uint32_t row, uint64_t after) {
  pthread_mutex_lock(&e->lock); int ok = row && row < e->nrows && e->rows[row] == 1; if (ok) e->rows[row] = 2; pthread_mutex_unlock(&e->lock);
  if (!ok) {
    execFault(e, "dead-handle", "release of row %u", row);
  } else {
    uint64_t pt = e->dev.row_retiring ? e->dev.row_retiring(e->dev.self, row, 0u) : 0ull;
    if (pt > after) after = pt;
    gone(e, (Gone){NULL, after, 0, 0, row, 0, 0, NULL, NULL, 0, 0});
  }
}
void execRowReleaseAfterQueuedGen(Exec *e, uint32_t row, uint32_t generation) {
  pthread_mutex_lock(&e->lock);
  int ok = row && row < e->nrows && e->rows[row] == 1;
  ExecRowFreedFn rfn = NULL;
  void *rctx = NULL;
  if (ok) {
    e->rows[row] = 2;
  } else if (generation && e->row_freed_fn) {
    rfn = e->row_freed_fn;
    rctx = e->row_freed_ctx;
    e->row_freed_inflight++;
  }
  pthread_mutex_unlock(&e->lock);
  if (!ok) {
    if (rfn) {
      rfn(rctx, row, generation);
      pthread_mutex_lock(&e->lock);
      if (e->row_freed_inflight && --e->row_freed_inflight == 0) pthread_cond_broadcast(&e->moved);
      pthread_mutex_unlock(&e->lock);
    }
    execFault(e, "dead-handle", "release of row %u", row);
  } else {
    // Mark the row retiring under the device lock before queuing retirement: this excludes later GPU row patches and takes in any
    // already-encoded patch ticket.
    uint64_t pt = e->dev.row_retiring ? e->dev.row_retiring(e->dev.self, row, generation) : 0ull;
    gone(e, (Gone){NULL, pt, 0, 0, row, generation, 1, NULL, NULL, 0, 0});
  }
}
void execRowReleaseAfterQueued(Exec *e, uint32_t row) {
  execRowReleaseAfterQueuedGen(e, row, 0);
}
int execRowFree(Exec *e, uint32_t row) {
  pthread_mutex_lock(&e->lock);
  int ok = row && row < e->nrows && !e->rows[row];
  pthread_mutex_unlock(&e->lock);
  return ok;
}
int execRowTake(Exec *e, uint32_t row) { // 1: the row is free and now taken
  pthread_mutex_lock(&e->lock); int ok = row && row < e->nrows && !e->rows[row]; if (ok) e->rows[row] = 1; pthread_mutex_unlock(&e->lock);
  if (!ok) execFault(e, "dead-handle", "row %u is not free", row);
  return ok;
}
// What waits for tickets. One thread at a time; anyone else who comes leaves its work to the one inside.
static Due *ready(Exec *e) { for (Due **d = &e->due; *d; d = &(*d)->next) if ((*d)->ticket <= e->ended) { Due *x = *d; if (!(*d = x->next)) e->due_tail = d; return x; } return NULL; }
static void present(Exec *e, const Due *d) {
  e->dev.faults(e->dev.self);
  if (d->show == 2) {
    if (e->dev.show2) e->dev.show2(e->dev.self, d->slot);
    return;
  }
  if (!memZeroClean(e->mem)) execFault(e, "gpu-store-unmapped", "seen at the present with token %llu", (unsigned long long)d->token);
  if (d->show) e->dev.show(e->dev.self, d->slot); else if (e->c.presented) e->c.presented(e->c.ctx, d->token, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}
void execFinish(Exec *e) {
  pthread_mutex_lock(&e->lock); if (e->finishing) { e->again = 1; pthread_mutex_unlock(&e->lock); return; }
  e->finishing = 1;
  // At most gone_cap retired Gone nodes per call (quit: all); dues (fences, presents) and ticket retirement are never capped, so they run
  // between the batches instead of behind a whole eviction burst.
  const uint32_t gone_cap = __atomic_load_n(&e->quit, __ATOMIC_ACQUIRE) ? 0u : XN_PACE_FINISH_GONE_CAP;
  uint32_t gone_done = 0, looked = 0; int gone_capped = 0; uint64_t gone_left = 0;
  do {
    e->again = 0; Due *d;
    int retired_any = 0;
    for (;;) {
      if (!dead_load(e)) {
        if ((d = ready(e))) { // all of its tickets ended and reported: in the order it was asked
          if (!d->fence) { pthread_mutex_unlock(&e->lock); present(e, d); pthread_mutex_lock(&e->lock); free(d); continue; }
          ExecFence *f = d->fence;
          if (d->reset_seq != f->reset_seq) {
            poke(e);
          } else if (d->failed) {
            Note *wake = NULL, **wake_tail = &wake;
            fail_fence_locked(e, f, d->value, d->reset_seq, 0, &wake_tail);
            if (wake) {
              pthread_mutex_unlock(&e->lock);
              run_failed_notes(wake);
              pthread_mutex_lock(&e->lock);
            }
          } else {
            if (f->pending) f->pending--;
            f->by = d->queue; f->signalled = 1;
            const int moves = d->cpu_seq == f->cpu_seq || d->value > __atomic_load_n(f->cell, __ATOMIC_ACQUIRE);
            xnWtRelease(d->ticket, moves ? f->cell : NULL, d->value);
            if (moves)
              set(e, f, d->value);
            else
              poke(e);
          }
          free(d); continue;
        }
        gone_left = 0;
        if (e->retire.n) {
          // Only what is due is touched (xn_retire.h). Reclaims and rows do not consume gone_cap, so it only throttles real Metal object drops
          // and deferred callbacks.
          const uint64_t t0 = xnJobsFrame() ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
          const uint32_t length = e->retire.n;
          looked += retire_resolve_locked(e);
          uint32_t n[XN_RETIRE_KINDS];
          Gone *reclaim_head = xnRetireTake(&e->retire, XN_RETIRE_RECLAIM, UINT32_MAX, &n[0]);
          Gone *row_head = xnRetireTake(&e->retire, XN_RETIRE_ROW, UINT32_MAX, &n[1]);
          Gone *drop_head = xnRetireTake(&e->retire, XN_RETIRE_OBJECT, !gone_cap ? UINT32_MAX : gone_done < gone_cap ? gone_cap - gone_done : 0u, &n[2]);
          gone_done += n[2];
          looked += n[0] + n[1] + n[2];
          if ((gone_left = e->retire.objects)) gone_capped = 1;
          if (row_head) { Gone *g = row_head; while (g->next) g = g->next; g->next = drop_head; drop_head = row_head; }
          XnBurstFrame *const bf = xnBurstFrame();
          if (bf) xnTicketWalk(&bf->tk, XN_TK_WALK_FINISH, looked, length);
          if (bf && t0) XN_BURST_ADD(bf, tk.finish_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
          looked = 0;
          if (reclaim_head || drop_head) {
            while (reclaim_head) {
              if (dead_load(e)) { xnRetirePutAll(&e->retire, reclaim_head, e->ended); reclaim_head = NULL; break; }
              Gone *g = reclaim_head; reclaim_head = g->next; g->next = NULL;
              reclaim_gone(e, g);   // frees, re-queues (> e->ended) or parks g (no dev.flush_retired)
            }
            while (drop_head) {
              if (dead_load(e)) { xnRetirePutAll(&e->retire, drop_head, e->ended); drop_head = NULL; break; }
              Gone *g = drop_head; drop_head = g->next; g->next = NULL;
              retired_any = 1;
              if (g->defer_fn) {
                void (*fn)(void *) = g->defer_fn; void *ctx = g->defer_ctx;
                pthread_mutex_unlock(&e->lock);
                fn(ctx);
                pthread_mutex_lock(&e->lock);
                free(g); continue;
              }
              ExecObject *o = g->handle ? slot(g->handle) : NULL;
              if (g->handle && !o) {   // its storage is already reclaimed: it was dropped before
                pthread_mutex_unlock(&e->lock);
                execFault(e, "dead-handle", "released twice: %u", g->handle);
                pthread_mutex_lock(&e->lock);
                free(g); continue;
              }
              // A row change or a clearing that waited can have used it in a ticket after the release was put, even since this list was
              // made. The device answers with that ticket, or it takes no more of them for this texture (dev.leaving).
              if (o && o->alive && o->kind == EXEC_TEXTURE && e->dev.leaving && !quit_load(e)) {
                pthread_mutex_unlock(&e->lock);
                const uint64_t used = e->dev.leaving(e->dev.self, o);
                pthread_mutex_lock(&e->lock);
                if (used) { g->ticket = used; xnRetirePut(&e->retire, g, e->ended); continue; }
              }
              if (!g->handle && e->dev.row_leaving && !quit_load(e)) {
                pthread_mutex_unlock(&e->lock);
                const uint64_t used = e->dev.row_leaving(e->dev.self, g->row);
                pthread_mutex_lock(&e->lock);
                if (used) { g->ticket = used; xnRetirePut(&e->retire, g, e->ended); continue; }
              }
              int was = !o || o->alive; if (o) { o->alive = 0; atomic_fetch_add(&g_exec_deaths, 1u); } pthread_mutex_unlock(&e->lock);
              if (!was) execFault(e, "dead-handle", "released twice: %u", g->handle); else if (o) e->dev.drop(e->dev.self, o); else e->dev.row(e->dev.self, g->row);
              pthread_mutex_lock(&e->lock);
              if (o && was) {   // the storage returns once everything queued so far retired
                Gone *rg = malloc(sizeof *rg);
                if (rg) {
                  *rg = (Gone){NULL, 0, e->arrivals, g->handle, 0, 0, 1, NULL, NULL, 1, 0};
                  if (queued_before(e, rg->after_arrival)) xnRetireWait(&e->retire, rg);
                  else { rg->ticket = retire_ticket_locked(e); xnRetirePut(&e->retire, rg, e->ended); }
                }
              }
              if (!o) {
                e->rows[g->row] = 0;
                ExecRowFreedFn rfn = e->row_freed_fn;
                void *rctx = e->row_freed_ctx;
                uint32_t r_id = g->row, r_gen = g->row_gen;
                if (rfn && r_gen) {
                  e->row_freed_inflight++;
                  pthread_mutex_unlock(&e->lock);
                  rfn(rctx, r_id, r_gen);
                  pthread_mutex_lock(&e->lock);
                  if (e->row_freed_inflight && --e->row_freed_inflight == 0) pthread_cond_broadcast(&e->moved);
                }
              }
              free(g);
            }
            continue;
          }
        }
        if (e->parked && e->ended >= e->park_ticket) { park_pass(e); continue; }
      } else {
        gone_left = 0;
        discard_dead_show_dues_locked(e);
      }
      uint64_t t = e->ended + 1; if (t > e->committed || e->state[t % EXEC_FLIGHT] != 2 || (e->retire_hold && t >= e->retire_hold)) break;
      int failed = e->failed[t % EXEC_FLIGHT]; int was_dead = dead_load(e); e->state[t % EXEC_FLIGHT] = 0;
      // A recovered ticket's command buffers completed (Metal reported them, aborted): memory need not keep its pages for good and the
      // run goes on; its own waiters and ExecConfig.ended still see a failed ticket.
      const int recovered = failed == EXEC_TICKET_END_RECOVERED;
      if (recovered) failed = EXEC_ENDED_FAILED;
      pthread_mutex_unlock(&e->lock);
      if (xnrecOn()) { XnrecTicket r = {t, 0u, failed ? XNREC_TC_FAILED : 0u}; xnrecEmit(XNREC_TICKET_END, &r, sizeof r); }
      xnRpEnded(t, failed);  // this ticket's own page sets, at its completion (no-op unless XNATIVE_RAWPAGES)
      // A ticket the exit gate refused is reported to ended as EXEC_ENDED_EXIT_SKIPPED (still nonzero: every effect of a failure holds),
      // so it is not counted as a GPU-failed ticket. Decided before the callbacks.
      uint64_t gate_t = 0, vetoed = 0;
      if (!was_dead && failed) {
        gate_t = __atomic_load_n(&e->exit_gate_ticket, __ATOMIC_ACQUIRE);
        vetoed = __atomic_load_n(&e->exit_vetoed_ticket, __ATOMIC_ACQUIRE);
      }
      const int exit_skip = gate_t && (t > gate_t || t == vetoed);
      memGpuEnded(e->mem, t, recovered ? 0 : failed);
      if (!was_dead && e->c.ended) e->c.ended(e->c.ctx, t, exit_skip ? EXEC_ENDED_EXIT_SKIPPED : failed);
      if (!was_dead && failed && !recovered) {
        if (exit_skip) {
          uint64_t n_skip = __atomic_add_fetch(&e->exit_skipped, 1ull, __ATOMIC_RELAXED);
          if (n_skip <= 8u) fprintf(stderr, "[EXIT_DRAIN] ticket %llu not submitted: exit gate closed at reservation %llu (not a GPU fault)\n", (unsigned long long)t, (unsigned long long)gate_t);
        } else {
          execFault(e, "device-lost", "ticket %llu: %s", (unsigned long long)t, e->text);
        }
      }
      pthread_mutex_lock(&e->lock);
      if (!was_dead && !failed && __atomic_load_n(&e->fail_ticket, __ATOMIC_ACQUIRE) == 0ull)
        __atomic_store_n(&e->ended_ok, t, __ATOMIC_RELEASE);
      __atomic_store_n(&e->ended, t, __ATOMIC_RELEASE);
      looked += xnRetireEnded(&e->retire, t);
      execPoolTick();   // the handle pool's quarantine clock
      int pruned_conv_va = conv_vas_prune_locked(e, t);
      pthread_cond_broadcast(&e->moved); poke(e);
      if (pruned_conv_va) notify_va_progress_locked(e);
    }
    if (retired_any && e->dev.flush_retired) {
      pthread_mutex_unlock(&e->lock);
      e->dev.flush_retired(e->dev.self);
      pthread_mutex_lock(&e->lock);
    }
  } while (e->again);
  // Capped: `gone_left` is the last pass's; re-post so the next batch runs after whatever else the completion queue holds.
  int repost = 0;
  if (gone_capped && gone_left > 0u) {
    repost = 1;
    e->gone_st[0]++;
    e->gone_st[1] += gone_left;
  }
  if (gone_done > e->gone_st[2]) e->gone_st[2] = gone_done;
  e->finishing = 0; pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock);
  if (repost) e->dev.post(e->dev.self);
}
void execFinishGoneStats(Exec *e, uint64_t out[4]) {
  for (int k = 0; k < 4; k++) out[k] = 0;
  if (!e) return;
  pthread_mutex_lock(&e->lock);
  out[0] = e->gone_st[0]; out[1] = e->gone_st[1]; out[2] = e->gone_st[2]; out[3] = XN_PACE_FINISH_GONE_CAP;
  pthread_mutex_unlock(&e->lock);
}
void execTicketEnded(Exec *e, uint64_t t, int failed, const char *text, uint32_t over, uint32_t over_op) {
  if (over) {
    __atomic_add_fetch(&e->n.records_over_limit, over, __ATOMIC_RELAXED);
    if (e->c.flags & EXEC_CHECK_FATAL) execFault(e, "records-over-limit", "ticket %llu: %u, the first at op %u", (unsigned long long)t, over, over_op);
    else fprintf(stderr, "[exec] clamped %u over-limit indirect records on ticket %llu (first op %u)\n", over, (unsigned long long)t, over_op);
  }
  // A recovered ticket is failed for its own waiters only: no submit gate, no latch, no first failed ticket.
  const int recovered = failed == EXEC_TICKET_END_RECOVERED;
  const int gate = failed && !recovered;
  if (gate) pthread_mutex_lock(&e->submit_gate_mu);
  pthread_mutex_lock(&e->lock);
  if (t <= e->ended || t > e->committed || e->state[t % EXEC_FLIGHT] != 1) {
    pthread_mutex_unlock(&e->lock);
    if (gate) pthread_mutex_unlock(&e->submit_gate_mu);
    execFault(e, "ticket-order", "end of ticket %llu", (unsigned long long)t);
    return;
  }
  e->state[t % EXEC_FLIGHT] = 2;
  e->failed[t % EXEC_FLIGHT] = (uint8_t)(recovered ? EXEC_TICKET_END_RECOVERED : (failed != 0));
  if (e->wait_ticket_waiters || __atomic_load_n(&e->revive_waiters, __ATOMIC_ACQUIRE) > 0u) pthread_cond_broadcast(&e->moved);
  if (gate) {
    // Keep the earliest failing ticket's error text so a later halted/aborted ticket never overwrites it.
    uint64_t prev_fail = __atomic_load_n(&e->fail_ticket, __ATOMIC_RELAXED);
    if (!prev_fail || t < prev_fail) {
      __atomic_store_n(&e->fail_ticket, t, __ATOMIC_RELEASE);
      snprintf(e->text, sizeof e->text, "%s", text ? text : "");
    }
    // Publish failed state and submit_halted atomically under submit_gate_mu -> e->lock
    // (same acyclic order as execCommitTryBegin() -> observer callbacks -> e->lock) so execFinish()
    // cannot retire ticket t and publish device loss while an in-flight commit_checked() is still
    // inside submit_gate_mu before [hq->queue commit:].
    __atomic_store_n(&e->submit_halted, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&e->moved);
    poke(e);
  }
  pthread_mutex_unlock(&e->lock);
  if (gate) pthread_mutex_unlock(&e->submit_gate_mu);
  e->dev.post(e->dev.self);
}
// The exit gate (exec_exit_drain.h): halt submission for good, published as a failed ticket publishes it, so a commit inside
// execCommitTryBegin/End finishes first and none starts after. Each lock is waited for at most timeout_ns (a stuck or crashed holder must
// not stop the exit); the flag is published either way.
int execHaltSubmitsForExit(Exec *e, uint64_t timeout_ns) {
  if (!e) return 1;
  uint64_t deadline = xnExitNowNs() + timeout_ns;
  int gate = xnExitTrylockUntil(&e->submit_gate_mu, deadline);
  // Tickets committed after this point are refused by the exit gate, not lost by the GPU: execFinish reports them as an exit skip, not as
  // a device-lost fault. Set before submit_halted is published.
  uint64_t gate_t = __atomic_load_n(&e->committed, __ATOMIC_ACQUIRE);
  __atomic_store_n(&e->exit_gate_ticket, gate_t ? gate_t : 1ull, __ATOMIC_RELEASE);
  __atomic_store_n(&e->submit_halted, 1, __ATOMIC_RELEASE);
  int locked = xnExitTrylockUntil(&e->lock, deadline);
  if (locked) {
    pthread_cond_broadcast(&e->moved);
    poke(e);
    pthread_mutex_unlock(&e->lock);
  }
  if (gate) pthread_mutex_unlock(&e->submit_gate_mu);
  return gate && locked;
}
int execCommitTryBegin(Exec *e, uint64_t ticket) {
  if (!e) return 0;
  pthread_mutex_lock(&e->submit_gate_mu);
  if (dead_load(e) || submit_halted_load(e)) {
    // committed counts reservations. Exit may close the gate after the
    // reservation but before this enqueue. Only an explicit veto can
    // distinguish that ticket from an in-flight GPU failure at the boundary.
    if (ticket && ticket == __atomic_load_n(&e->exit_gate_ticket, __ATOMIC_ACQUIRE))
      __atomic_store_n(&e->exit_vetoed_ticket, ticket, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&e->submit_gate_mu);
    return 0;
  }
  return 1;
}
void execCommitEnd(Exec *e) {
  if (!e) return;
  pthread_mutex_unlock(&e->submit_gate_mu);
}
int execDebugLabelInfo(Exec *e, uint64_t va, uint64_t *out_ticket, uint64_t *out_value) {
  if (!e) return 0;
  pthread_mutex_lock(&e->lock);
  Label *l = *label(e, va);
  int found = (l != NULL);
  if (found) {
    if (out_ticket) *out_ticket = l->ticket;
    if (out_value) *out_value = l->value;
  }
  pthread_mutex_unlock(&e->lock);
  return found;
}
uint64_t execDebugDueCount(Exec *e) {
  return e ? __atomic_load_n(&e->due_calls, __ATOMIC_ACQUIRE) : 0ull;
}
void execShown(Exec *e, uint32_t s, uint64_t token, uint64_t ns) {
  pthread_mutex_lock(&e->lock); e->shown_busy &= ~(1u << s); poke(e); pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock);
  if (ns && e->c.presented) e->c.presented(e->c.ctx, token, ns);
}
static inline int label_overlaps(uint64_t a, uint32_t ab, uint64_t b, uint32_t bb) {
  return ab && bb && (a >= b ? a - b < (uint64_t)bb : b - a < (uint64_t)ab);
}
// exec's thread: tickets and the choice of HW queue.
// A stream may execute on a non-primary HW queue only if every op is explicitly async-safe (DISPATCH, non-SCALE/non-BLIT COPY, BARRIER,
// LABEL, UAV/buffer CLEAR, LIST, BUILD_AS, COPY_AS). Any other op (PASS, SCALE, BLIT, RESOLVE, texture CLEAR, MAP, or unknown ops) forces
// primary hw=0. Unknown ops and EXEC_ORDER_TOTAL also set *need_all_sync=1 to drain all HW queues and publish to lane_sync.
// Cross-HW ordering of ExecRt shared state (tableBuf/blasHashBuf/slotAuxBuf/missBufs) is enforced independently via `e->rt_sync` whenever
// a stream contains BUILD_AS / COPY_AS.
static int stream_has_rt(const ExecStream *s) {
  if (!s) return 0;
  for (uint32_t k = 0; k < s->nops; k++) {
    uint32_t op = s->ops[k].op;
    if (op == EXEC_OP_BUILD_AS || op == EXEC_OP_COPY_AS) return 1;
  }
  return 0;
}
int execStreamNeedsPrimaryHw(const ExecStream *s, int *need_all_sync) {
  if (need_all_sync) *need_all_sync = 0;
  if (!s) return 1;
  if (s->flags & EXEC_ORDER_TOTAL) {
    if (need_all_sync) *need_all_sync = 1;
    return 1;
  }
  if (s->flags & EXEC_TIMES) return 1;
  int primary = 0;
  for (uint32_t k = 0; k < s->nops; k++) {
    ExecOp o = s->ops[k];
    switch (o.op) {
    case EXEC_OP_DISPATCH:
    case EXEC_OP_BARRIER:
    case EXEC_OP_LABEL:
    case EXEC_OP_LIST:
    case EXEC_OP_BUILD_AS:
    case EXEC_OP_COPY_AS:
      break;
    case EXEC_OP_COPY:
      if (o.at >= s->ncopies || s->copies[o.at].kind == EXEC_COPY_SCALE || s->copies[o.at].kind == EXEC_COPY_BLIT) primary = 1;
      break;
    case EXEC_OP_CLEAR: {
      if (o.at >= s->nclears) { primary = 1; break; }
      const ExecClear *cl = &s->clears[o.at];
      if (cl->texture != 0) {
        // Non-DS, non-MSAA UAV texture clears stay on HW1 (executed via blit to_texture, no render pass), which avoids a HW1 -> HW0 ->
        // HW1 bounce; depth/stencil and RT-only clears stay on primary HW0.
        const ExecObject *co = execObject(cl->texture);
        const ExecObject *bo = (co && co->view && co->parent) ? execObject(co->parent) : co;
        const uint32_t fmt = co ? co->format : 0u;
        const int is_ds = !co || cl->plane != 0u ||
                          fmt == 250u /*Depth16Unorm*/ || fmt == 252u /*Depth32Float*/ ||
                          fmt == 253u /*Stencil8*/ || fmt == 260u /*Depth32Float_Stencil8*/ ||
                          fmt == 261u /*X32_Stencil8*/;
        const uint32_t usage = (co ? __atomic_load_n(&co->usage, __ATOMIC_ACQUIRE) : 0u) |
                               (bo ? __atomic_load_n(&bo->usage, __ATOMIC_ACQUIRE) : 0u);
        if (!co || is_ds || co->samples > 1u || !(usage & 2u /*MTLTextureUsageShaderWrite*/)) {
          primary = 1;
        }
      }
      break;
    }
    case EXEC_OP_PASS:
    case EXEC_OP_RESOLVE:
    case EXEC_OP_QUERY_ZERO:
    case EXEC_OP_MAP:
      primary = 1;
      break;
    default:
      primary = 1;
      if (need_all_sync) *need_all_sync = 1;
      break;
    }
  }
  return primary;
}
static uint32_t choose_hw(Exec *e, uint32_t q, const ExecStream *s, int has_map, int stop, int *need_all_sync) {
  int all_sync = 0;
  int primary = execStreamNeedsPrimaryHw(s, &all_sync);
  if (e->n_hw > 1 && e->dev.pending_global_sync && e->dev.pending_global_sync(e->dev.self)) {
    primary = 1;
    all_sync = 1;
  }
  if (e->n_hw > 1 && e->mem && memHasPendingPromote(e->mem)) primary = 1;
  if (need_all_sync) *need_all_sync = all_sync;
  if (e->n_hw <= 1 || q >= MAPS || e->committed == 0 || has_map || stop) return 0;
  if (__atomic_load_n(&e->max_barriers, __ATOMIC_ACQUIRE) || (e->dev.serial_only && e->dev.serial_only(e->dev.self))) return 0;
  if (primary) return 0;
  uint32_t cls = __atomic_load_n(&e->queue[q].hw_class, __ATOMIC_ACQUIRE);
  return cls < e->n_hw ? cls : 0;
}
// Queue-local CONVERT placement: keep title-queue compute exports/writebacks on their producing hw_class (e.g. HW1) whenever no MAINT
// global sync, or serial_only mode requires HW0, preventing HW0 from serializing behind HW1 work.
static uint32_t choose_convert_hw(Exec *e, uint32_t q, int *need_all_sync) {
  int all_sync = (q >= MAPS ||
                  (e->n_hw > 1 && e->dev.pending_global_sync && e->dev.pending_global_sync(e->dev.self))) ? 1 : 0;
  if (need_all_sync) *need_all_sync = all_sync;
  if (all_sync || e->n_hw <= 1 || q >= MAPS || e->committed == 0) return 0u;
  if (e->mem && memHasPendingPromote(e->mem)) return 0u;
  if (__atomic_load_n(&e->max_barriers, __ATOMIC_ACQUIRE) || (e->dev.serial_only && e->dev.serial_only(e->dev.self))) return 0u;
  uint32_t cls = __atomic_load_n(&e->queue[q].hw_class, __ATOMIC_ACQUIRE);
  return cls < e->n_hw ? cls : 0u;
}
// Why an upload was not scoped (up_scoped_req, below).
enum { UP_SUB_NONE = 0, UP_SUB_VIS_ROW_PUB, UP_SUB_VIS_EVER_WRITTEN, UP_SUB_VIS_UAV_RT,
       UP_SUB_ALIAS_OUTSIDE, UP_SUB_ALIAS_HOST, UP_SUB_ALIAS_PAGES_CAP, UP_SUB_ALIAS_NO_FN,
       UP_SUB_SHAPE, UP_SUB_NOOBJ, UP_SUB_DEMAT, UP_SUB_RT_LIVE, UP_SUB_MC2,
       UP_SUB_SERIAL, UP_SUB_PENDING_SYNC, UP_SUB_FIRST, UP_SUB_UNSTAMPED, UP_SUB_UNASSIGNED,
       UP_SUB_CONV_PENDING };
// [UPLOAD_SCOPE_DETAIL]'s name of each UP_SUB_* (all=maint_up:<name> in PASS_PROF_T).
static const char *const k_up_sub_name[] = {
  "conv", "row_pub", "ever_written", "uav_rt", "outside", "host", "pages_cap", "no_fn", "shape",
  "noobj", "demat", "rt_live", "mc2", "serial", "pending_sync", "first", "unstamped", "unassigned",
  "conv_pending" };
_Static_assert(sizeof k_up_sub_name / sizeof *k_up_sub_name == UP_SUB_CONV_PENDING + 1, "k_up_sub_name covers UP_SUB_*");
_Static_assert(UP_SUB_CONV_PENDING < EXEC_P2_NARROW_WHY_SUBS, "map_jobs_narrow_why holds every UP_SUB_*");
static const char *up_sub_name(int sub) {
  return sub >= 0 && sub < (int)(sizeof k_up_sub_name / sizeof *k_up_sub_name) ? k_up_sub_name[sub] : "?";
}
int execAllSiteFormat(uint8_t site, uint8_t sub, char *buf, size_t cap) {
  static const char *const sites[] = {"", "stream", "map", "maint_up", "staged", "present", "other"};
  static const char *const maps[] = {"-", "mode-q", "mode-other", "live-unmap", "live-remap", "jobs", "live-fb"};
  static const char *const others[] = {"-", "read", "serial"};
  if (!buf || !cap) return 0;
  buf[0] = 0;
  if (!site) return 0;
  const char *sn = site < sizeof sites / sizeof *sites ? sites[site] : "?";
  int n;
  if (site == EXEC_ALL_SITE_MAP) {
    const uint8_t r = sub & (uint8_t)~EXEC_ALL_MAP_TQ;
    n = snprintf(buf, cap, "%s:%s/%s", sn, r < sizeof maps / sizeof *maps ? maps[r] : "?", (sub & EXEC_ALL_MAP_TQ) ? "tq" : "maps");
  } else if (site == EXEC_ALL_SITE_MAINT_UP) {
    n = snprintf(buf, cap, "%s:%s", sn, sub < sizeof k_up_sub_name / sizeof *k_up_sub_name ? k_up_sub_name[sub] : "?");
  } else if (site == EXEC_ALL_SITE_OTHER) {
    n = snprintf(buf, cap, "%s:%s", sn, sub < sizeof others / sizeof *others ? others[sub] : "?");
  } else {
    n = snprintf(buf, cap, "%s", sn);
  }
  return n < 0 ? 0 : (size_t)n >= cap ? (int)cap - 1 : n;
}
// Exec thread, under e->lock: which components set each HW value of req (diagnostic only).
static void wsrc_note_locked(Exec *e, const HwSync *req, const HwSync *const *src, const uint16_t *bit, uint32_t n) {
  for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) {
    uint16_t m = 0;
    if (req->ev[h] > e->ended) for (uint32_t k = 0; k < n; k++) if (src[k]->ev[h] == req->ev[h]) m |= bit[k];
    e->req_src[h] = m;
  }
}
static HwSync compute_all_hw_req_at(Exec *e, uint8_t site, uint8_t sub) {
  pthread_mutex_lock(&e->lock);
  HwSync req = e->hw_committed;
  hwsync_merge(&req, &e->pub_sync);
  hwsync_merge(&req, &e->queue[MAINT].sync);
  hwsync_set(&req, 0, e->edit_sync_ticket);
  e->req_edit = e->req_edit_sole = 0;   // an all-HW join: the edit ticket is not what it waits for
  if (__builtin_expect(e->wsrc_on, 0)) {
    HwSync edit = {0}; hwsync_set(&edit, 0, e->edit_sync_ticket);
    const HwSync *src[] = {&e->hw_committed, &e->pub_sync, &e->queue[MAINT].sync, &edit};
    static const uint16_t bit[] = {EXEC_WS_ALL, EXEC_WS_PUB, EXEC_WS_MAINT, EXEC_WS_EDIT};
    wsrc_note_locked(e, &req, src, bit, 4);
    e->req_all_site = site; e->req_all_sub = sub;
  }
  pthread_mutex_unlock(&e->lock);
  return req;
}
static HwSync compute_submit_req_opts(Exec *e, uint32_t q, uint32_t hw, int need_all_sync, int has_rt, int skip_maint_hw0) {
  if (need_all_sync) return compute_all_hw_req_at(e, EXEC_ALL_SITE_STREAM, 0);
  pthread_mutex_lock(&e->lock);
  HwSync req = e->queue[q].sync;
  // Merge pub_sync unconditionally across all hw queues (including hw=0) so any mid-ticket global publish (e.g. map_run conversion or PFV
  // texture upgrade) is awaited by every queue; hw_emit_waits elides same-queue (src==dst) and already-awaited values at zero cost.
  hwsync_merge(&req, &e->pub_sync);
  // Merge MAINT sync across all hw queues (including hw=0) so HW0/HW1 submits order after fast-lane pure-RO revive uploads committed on
  // HW2; hw_emit_waits elides same-queue edges. map_live_req sets skip_maint_hw0=1 because it already scans e->conv_vas for every
  // overlapping convert on HW0..HW2, avoiding needless req.ev[0] inflation from unrelated MAINT uploads.
  HwSync ms = e->queue[MAINT].sync;
  if (skip_maint_hw0) ms.ev[0] = 0;
  hwsync_merge(&req, &ms);
  if (has_rt) {
    // Serialize cross-HW mutations of shared ExecRt buffers (tableBuf/blasHashBuf/slotAuxBuf/missBufs);
    // same-HW RT submits elide this edge at zero cost.
    hwsync_merge(&req, &e->rt_sync);
  }
  // edit_sync_ticket is only ever a ticket that applied page edits (open_barrier at its commit), never "the latest HW0 ticket"; the
  // device emits the wait once per new edit ticket (hw_emit_waits elides values this queue already waited on). Unconditional: a bindless
  // or GPU-generated address may reach any edited page, so no per-stream VA test can prove a HW1/HW2 ticket blind to an edit. Only
  // measured here.
  e->req_edit = e->req_edit_sole = 0;
  if (hw != 0) {
    if (e->edit_sync_ticket > e->ended) {
      e->req_edit = 1;
      e->req_edit_val = e->edit_sync_ticket;
      e->req_edit_sole = e->edit_sync_ticket > req.ev[0] ? 1 : 0;
    }
    hwsync_set(&req, 0, e->edit_sync_ticket);
  }
  if (__builtin_expect(e->wsrc_on, 0)) {
    HwSync edit = {0}, none = {0}; if (hw != 0) hwsync_set(&edit, 0, e->edit_sync_ticket);
    const HwSync *src[] = {&e->queue[q].sync, &e->pub_sync, &ms, has_rt ? &e->rt_sync : &none, &edit};
    static const uint16_t bit[] = {EXEC_WS_QUEUE, EXEC_WS_PUB, EXEC_WS_MAINT, EXEC_WS_RT, EXEC_WS_EDIT};
    wsrc_note_locked(e, &req, src, bit, 5);
    e->req_all_site = e->req_all_sub = 0;   // not an all-HW join
  }
  pthread_mutex_unlock(&e->lock);
  return req;
}
static HwSync compute_submit_req_ex(Exec *e, uint32_t q, uint32_t hw, int need_all_sync, int has_rt) {
  return compute_submit_req_opts(e, q, hw, need_all_sync, has_rt, 0);
}
static HwSync compute_submit_req(Exec *e, uint32_t q, uint32_t hw, int need_all_sync) {
  return compute_submit_req_ex(e, q, hw, need_all_sync, 0);
}
static int begin_ex_map(Exec *e, uint32_t hw, const HwSync *req, int precise_hw0,
                        int fresh_map, int has_maps, int *out_drain_mode) {
  if (out_drain_mode) *out_drain_mode = MEM_HW0_DRAIN_NONE;
  if (hw >= e->n_hw) hw = 0;
  // A pending live queue swap runs first, before the in-flight wait below (tickets on healthy queues may be blocked on the dead queue
  // until the swap signals its events) and before memGpuSubmit edits the hw0 queue.
  if (e->dev.recover_poll && !dead_load(e) && !submit_halted_load(e)) {
    void *nq = e->dev.recover_poll(e->dev.self);
    if (nq && e->dev.queue) e->dev.queue = nq;
  }
  pthread_mutex_lock(&e->lock);
  uint64_t t = e->committed + 1;
  // Cap contiguous ticket lag (committed - ended) below the 650 max_exec_lag budget while
  // keeping ample headroom above kMaxExecFramesInFlight (256) for out-of-order hw completions
  // and execFinish retirement during boot-time MAPS streaming bursts.
  enum { EXEC_MAX_INFLIGHT = 384 };
  while (!dead_load(e) && !submit_halted_load(e) && t - e->ended >= EXEC_MAX_INFLIGHT) { XN_EX_SCOPE(XN_EX_IDLE); XN_WT_SCOPE(XN_WT_EXEC_FULL, t - EXEC_MAX_INFLIGHT, NULL); pthread_cond_wait(&e->moved, &e->lock); }
  int ok = !dead_load(e) && !submit_halted_load(e); pthread_mutex_unlock(&e->lock); if (!ok) return 0;
  HwSync w = req ? *req : (HwSync){0};
  int ser_now = (__atomic_load_n(&e->max_barriers, __ATOMIC_ACQUIRE) || (e->dev.serial_only && e->dev.serial_only(e->dev.self))) ? 1 : 0;
  if (ser_now) { hw = 0; precise_hw0 = 0; fresh_map = 0; }
  if (ser_now && !e->prev_serial_only && e->n_hw > 1) {
    // serial_only transitioned 0 -> 1 mid-run (e.g. pass dump / crumbs armed): drain hw=1..n_hw-1 into hw=0 once.
    HwSync all = compute_all_hw_req_at(e, EXEC_ALL_SITE_OTHER, EXEC_ALL_OTHER_SERIAL);
    hwsync_merge(&w, &all);
    if (e->dev.sync_hw) e->dev.sync_hw(e->dev.self, 0, all.ev);
  }
  e->prev_serial_only = ser_now;
  if (dead_load(e) || submit_halted_load(e)) return 0;
  if (hw == 0u) {
    e->open_times_ticket = t;
    e->open_enc_start_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    e->open_submit_ns = e->cur_item_submit_ns;
    e->open_idle_ns = 0ull;
  } else {
    e->open_times_ticket = 0;
    e->open_enc_start_ns = 0;
    e->open_submit_ns = 0;
    e->open_idle_ns = 0ull;
  }
  int barrier = 0;
  int dmode = MEM_HW0_DRAIN_NONE;
  const uint64_t vm_s = __builtin_expect(e->wsrc_on, 0) ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
  void *submit_q = e->dev.queue;
  int used_map_q = 0;
  if (has_maps && e->fresh_map_begin) {
    void *mq = e->fresh_map_begin(e->fresh_map_ctx, fresh_map);
    if (mq) {
      submit_q = mq;
      used_map_q = 1;
    }
  } else if (hw == 0 && e->fresh_map_begin && e->mem && memHasPendingDecoupleOps(e->mem)) {
    (void)e->fresh_map_begin(e->fresh_map_ctx, 0);
  }
  uint64_t table_gen = UINT64_MAX;
  MemSubmitHw0 hw0_cfg = {
    .precise_hw0 = (!used_map_q && precise_hw0 && hw == 0) ? 1 : 0,
    .hw0_event = e->dev.hw0_event,
    .hw0_wait_ev = w.ev[0],
    .hw0_done_ev = e->dev.hw0_done ? e->dev.hw0_done(e->dev.self) : execEnded(e),
    .note_hw0_wait = e->dev.note_hw0_wait,
    .note_hw0_wait_ctx = e->dev.self,
    .out_mode = &dmode,
    .skip_decouple_ops = (hw != 0 || used_map_q) ? 1 : 0,
    .out_table_gen = &table_gen,
  };
  MemErr m = memGpuSubmitEx(e->mem, submit_q, t, &barrier, &hw0_cfg);
  // memGpuSubmitEx is the only writer of the GPU table (gpu[] / refs[]) behind dev.range_alias and dev.gpu_page_at, so a cached upload
  // scope preparation (abits / physical pages) is stale only past this point.
  __atomic_add_fetch(&e->up_prep_gen, 1ull, __ATOMIC_RELAXED);
  const int moved = table_gen == UINT64_MAX || table_gen != e->tk_table.said;
  xnTkpTable(&e->tk_table, table_gen);
  if (out_drain_mode) *out_drain_mode = dmode;
  if (__builtin_expect(e->wsrc_on, 0)) {   // execTakeVmSubmit reads it in dev.begin
    e->vm_sub_e_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); e->vm_sub_s_ns = vm_s; e->vm_sub_ticket = t;
    e->vm_sub_barrier = barrier;
  }
  if (m) { execFault(e, "ticket-order", "memory refused ticket %llu: %s", (unsigned long long)t, memText(m)); return 0; }
  if ((has_maps || barrier) && e->fresh_map_end) {
    e->fresh_map_end(e->fresh_map_ctx, t, barrier, used_map_q);
  }
  if (barrier && hw != 0) {
    execFault(e, "ticket-order", "page edit barrier on non-primary hw=%u", hw);
    return 0;
  }
  pthread_mutex_lock(&e->lock);
  e->splice_tab += moved;   // the queued uploads look at every older write again (revive_conflict_locked)
  e->open_ticket = t;
  if (__builtin_expect(e->wsrc_on, 0)) {   // t's all-HW join site (under e->lock: execTicketAllSite)
    e->tk_all_site[t % EXEC_FLIGHT] = e->req_all_site; e->tk_all_sub[t % EXEC_FLIGHT] = e->req_all_sub;
  }
  pthread_mutex_unlock(&e->lock);
  // Exec thread: the request this ticket begins with was the last one computed.
  if (hw != 0 && e->req_edit) {
    P2_INC(e, edit_sync_req);
    if (e->req_edit_val > e->edit_seen[hw]) {
      e->edit_seen[hw] = e->req_edit_val;
      P2_INC(e, edit_sync_new);
      if (e->req_edit_sole) P2_INC(e, edit_sync_sole);
    }
  }
  e->req_edit = e->req_edit_sole = 0;
  if (__builtin_expect(e->wsrc_on, 0)) {
    memcpy(e->open_wsrc, e->req_src, sizeof e->open_wsrc);
    memset(e->req_src, 0, sizeof e->req_src);
    e->open_all_site = e->req_all_site; e->open_all_sub = e->req_all_sub;
    e->req_all_site = e->req_all_sub = 0;
  }
  e->open_hw = hw;
  e->open_barrier = barrier;
  e->open_used_map_q = used_map_q;
  e->open_pub_global = 0;
  e->open_rt = 0;
  e->open_wait = w;
  e->dev.begin(e->dev.self, hw, t, barrier, w.ev); return 1;
}
static int begin_ex(Exec *e, uint32_t hw, const HwSync *req, int precise_hw0, int *out_drain_mode) {
  return begin_ex_map(e, hw, req, precise_hw0, 0, 0, out_drain_mode);
}
static int begin(Exec *e, uint32_t hw, const HwSync *req) {
  return begin_ex(e, hw, req, 0, NULL);
}
static void label_add_fail_locked(Exec *e, uint64_t va, uint64_t lval, uint32_t bytes) {
  Label **at_ = label(e, va);
  if (!*at_) { *at_ = calloc(1, sizeof **at_); if (!*at_) abort(); (*at_)->va = va; }
  Label *lbl = *at_;
  for (uint32_t k = 0; k < lbl->nfails; k++) {
    if (lbl->fails[k].value == lval && lbl->fails[k].bytes == bytes) return;
  }
  if (lbl->nfails == lbl->cap_fails) {
    uint32_t nc = lbl->cap_fails ? lbl->cap_fails * 2u : 4u;
    LabelFail *nf = realloc(lbl->fails, (size_t)nc * sizeof *nf);
    if (!nf) abort();
    lbl->fails = nf;
    lbl->cap_fails = nc;
  }
  lbl->fails[lbl->nfails++] = (LabelFail){lval, bytes};
}
static void clear_label_fails_overlapping_locked(Exec *e, Label *lbl, uint64_t va, uint32_t bytes) {
  if (!lbl || !lbl->nfails) return;
  uint32_t w = 0;
  for (uint32_t k = 0; k < lbl->nfails; k++) {
    LabelFail f = lbl->fails[k];
    if (!label_overlaps(lbl->va, f.bytes, va, bytes)) {
      lbl->fails[w++] = f;
      continue;
    }
    if (va <= lbl->va && va + bytes >= lbl->va + f.bytes) {
      continue; // fully covered by healthy write
    }
    if (f.bytes == 8u) {
      if (va <= lbl->va && va + bytes == lbl->va + 4u) {
        // Low 32 bits overwritten; preserve upper 32-bit failure at lbl->va + 4.
        label_add_fail_locked(e, lbl->va + 4u, (uint32_t)(f.value >> 32), 4u);
        continue;
      }
      if (va == lbl->va + 4u && va + bytes >= lbl->va + 8u) {
        // High 32 bits overwritten; shrink in-place to low 32 bits (dedup against kept entries).
        uint64_t lo32 = (uint32_t)f.value;
        int dup = 0;
        for (uint32_t j = 0; j < w; j++) {
          if (lbl->fails[j].bytes == 4u && lbl->fails[j].value == lo32) { dup = 1; break; }
        }
        if (!dup) lbl->fails[w++] = (LabelFail){lo32, 4u};
        continue;
      }
    }
  }
  lbl->nfails = w;
}
static uint32_t apply_label_locked(Exec *e, const ExecLabel *l, uint64_t t, const HwSync *sync) {
  uint32_t pulsed_q = 0;
  uint64_t val = l->bytes == 4 ? (uint32_t)l->value : l->value;
  Label **at_ = label(e, l->va); if (!*at_) { *at_ = calloc(1, sizeof **at_); if (!*at_) abort(); (*at_)->va = l->va; }
  (*at_)->value = val; (*at_)->bytes = l->bytes; (*at_)->clock = l->clock;
  (*at_)->ticket = t;
  // Clear/trim refused-write records on every Label entry overlapping [l->va, l->va + l->bytes).
  if (l->va >= 4u)    clear_label_fails_overlapping_locked(e, *label(e, l->va - 4u), l->va, l->bytes);
  clear_label_fails_overlapping_locked(e, *at_, l->va, l->bytes);
  if (l->bytes == 8u) clear_label_fails_overlapping_locked(e, *label(e, l->va + 4u), l->va, l->bytes);
  if (sync) hwsync_merge(&(*at_)->sync, sync);
  if (!l->clock) {
    for (uint32_t qq = 0; qq < QUEUES; qq++) {
      Item *w = e->queue[qq].head;
      if (w && w->kind == WAIT_LABEL && !w->pulsed && w->va == l->va &&
          pred_ok(w->word == 4 ? (uint32_t)val : val, w->mask, w->cmp, w->at_least)) {
        w->pulsed = 1; w->met = 1; w->failed = 0; w->pulse_ticket = t;
        hwsync_merge(&w->pulse_sync, &(*at_)->sync);
        poke(e);
        pulsed_q |= 1u << qq;
      }
    }
  }
  return pulsed_q;
}
static int commit_ex(Exec *e, uint32_t q, const ExecStream *s, uint32_t from, uint32_t to,
                     int conv_ok, ExecConvertCommitFn on_commit, void *on_commit_ctx, uint64_t *out_ticket, uint64_t conv_tag) { // q: whose order hangs on it
  int pre_halted = (dead_load(e) || submit_halted_load(e)) ? 1 : 0;
  int enc_fail = (!pre_halted && e->dev.encode_failed && e->dev.encode_failed(e->dev.self)) ? 1 : 0;
  int dev_pub = (!pre_halted && !enc_fail && e->dev.take_global_sync && e->dev.take_global_sync(e->dev.self)) ? 1 : 0;
  pthread_mutex_lock(&e->lock);
  int halted = (pre_halted || dead_load(e) || submit_halted_load(e)) ? 1 : 0;
  uint64_t t = ++e->committed;
  rb_commit_locked(e, t);
  uint32_t hw = e->open_hw;
  int open_barrier = e->open_barrier;
  int open_used_map_q = e->open_used_map_q;
  int open_pub_global = e->open_pub_global;
  int open_rt = e->open_rt;
  HwSync open_wait = e->open_wait;
  e->open_ticket = 0; e->state[t % EXEC_FLIGHT] = 1; e->n.tickets++;
  // Hold execFinish() from retiring ticket t until sync/label publication and on_commit complete.
  e->retire_hold = t;
  pthread_mutex_unlock(&e->lock);

  XnBurstFrame *const bf = xnBurstFrame();
  const uint32_t flying = bf ? hw_outstanding_count(e, hw) : 0u;
  int submitted = 0;
  if (halted) {
    if (e->dev.abort_ticket) e->dev.abort_ticket(e->dev.self, "submission halted");
    else execTicketEnded(e, t, 1, "submission halted", 0u, 0u);
  } else if (enc_fail) {
    e->dev.commit(e->dev.self);
  } else if (e->dev.commit_checked) {
    submitted = e->dev.commit_checked(e->dev.self) ? 1 : 0;
  } else {
    e->dev.commit(e->dev.self);
    submitted = 1;
  }
  if (bf && submitted) xnTicketWhy(&bf->tk, hw, XN_TK_ALONE, flying);
  if (xnrecOn()) {
    XnrecTicket r = {t, q < QUEUES ? 1u << q : 0u, (q == MAINT ? XNREC_TC_MAINT : 0u) | (submitted ? XNREC_TC_SUBMITTED : 0u)};
    xnrecEmit(XNREC_TICKET_COMMIT, &r, sizeof r);
    xnrecTicketItems(t);
  }

  if (submitted) {
    pthread_mutex_lock(&e->lock);
    if (conv_tag) conv_vas_stamp_tag_locked(e, conv_tag, t);
    hwsync_set(&e->hw_committed, hw, t);
    e->tk_hw[t % EXEC_FLIGHT] = (uint8_t)(hw + 1u);
    if (open_barrier && !open_used_map_q && t > e->edit_sync_ticket) e->edit_sync_ticket = t;
    HwSync out = open_wait; hwsync_set(&out, hw, t);
    if (q <= MAINT) {
      if (e->queue[q].ticket < t) e->queue[q].ticket = t;
      hwsync_merge(&e->queue[q].sync, &out);
    }
    if (open_pub_global || dev_pub) {
      if (e->pub_ticket < t) e->pub_ticket = t;
      hwsync_merge(&e->pub_sync, &out);
    }
    if (open_rt) {
      hwsync_merge(&e->rt_sync, &out);
    }
    for (uint32_t k = from; k < to; k++) if (s->ops[k].op == EXEC_OP_LABEL) apply_label_locked(e, &s->labels[s->ops[k].at], t, &out);
    pthread_mutex_unlock(&e->lock);
  } else if (conv_tag) {
    pthread_mutex_lock(&e->lock);
    int dropped_va = conv_vas_drop_tag_locked(e, conv_tag);
    if (dropped_va) notify_va_progress_locked(e);
    pthread_mutex_unlock(&e->lock);
  }

  if (on_commit) on_commit(on_commit_ctx, (submitted && conv_ok) ? t : 0);

  pthread_mutex_lock(&e->lock);
  e->retire_hold = 0;
  int wake_fin = (e->state[t % EXEC_FLIGHT] == 2) ||
                 (e->ended < e->committed && e->state[(e->ended + 1) % EXEC_FLIGHT] == 2);
  pthread_cond_broadcast(&e->moved);
  pthread_mutex_unlock(&e->lock);
  if (wake_fin) e->dev.post(e->dev.self);
  if (out_ticket) *out_ticket = submitted ? t : 0;
  return submitted;
}
static void commit(Exec *e, uint32_t q, const ExecStream *s, uint32_t from, uint32_t to) {
  (void)commit_ex(e, q, s, from, to, 1, NULL, NULL, NULL, 0);
}
static void hold(Exec *e);
static void cap_hold(Exec *e, ExecCaptureHoldFn fn, void *ctx, int before, uint32_t queue, uint64_t submission, uint32_t op, const ExecStream *s);
static void due_ex(Exec *e, Due d, int from_open_batch) { // a signal or present: behind its queue's work, and the conversions that came before it
  Due *n = malloc(sizeof *n); if (!n) abort();
  pthread_mutex_lock(&e->lock);
  if (from_open_batch && d.fence) {
    if (__atomic_load_n(&d.fence->in_open_batch, __ATOMIC_RELAXED) > 0u) {
      uint32_t rem = __atomic_sub_fetch(&d.fence->in_open_batch, 1u, __ATOMIC_RELEASE);
      if (rem == 0u) __atomic_store_n(&d.fence->poll_flush, 0u, __ATOMIC_RELEASE);
    }
    if (!d.failed && d.ticket < e->queue[d.queue].ticket) d.ticket = e->queue[d.queue].ticket;
  }
  int halted = submit_halted_load(e);
  if ((dead_load(e) || halted) && !d.fence && d.show == 1) {
    e->shown_busy &= ~(1u << d.slot);
    pthread_cond_broadcast(&e->moved);
    pthread_mutex_unlock(&e->lock);
    free(n);
    return;
  }
  if (d.fence && d.reset_seq != d.fence->reset_seq) { pthread_mutex_unlock(&e->lock); free(n); return; }
  if (from_open_batch && !d.failed && d.fence && d.cpu_seq != d.fence->cpu_seq &&
      d.value <= __atomic_load_n(d.fence->cell, __ATOMIC_ACQUIRE)) {
    pthread_mutex_unlock(&e->lock);
    free(n);
    return;
  }
  if (dead_load(e) || (halted && !d.fence)) { pthread_mutex_unlock(&e->lock); free(n); return; }
  if (halted && !d.failed && d.ticket < e->committed) d.ticket = e->committed;
  if (!d.failed && e->batch.open && e->batch.touched_pub && d.ticket < e->batch.ticket) d.ticket = e->batch.ticket;
  if (!d.failed && d.ticket < e->pub_ticket) d.ticket = e->pub_ticket;
  if (d.fence && !d.failed) {
    if (d.ticket < d.fence->ticket) d.ticket = d.fence->ticket;
    if (e->queue[d.queue].ticket < d.ticket) e->queue[d.queue].ticket = d.ticket;  // keep later signals in this queue behind this one
    hwsync_merge(&d.fence->sync, &e->queue[d.queue].sync);
    hwsync_merge(&d.fence->sync, &e->pub_sync);
    hwsync_merge(&e->queue[d.queue].sync, &d.fence->sync);
  }
  *n = d; n->next = NULL; *e->due_tail = n; e->due_tail = &n->next;
  if (n->fence && !n->failed) {
    // Keep f->committed monotonic across all pending GPU signals in this epoch: if healthy 10 then 5 are both pending, f->committed stays
    // 10 so a later failed 20 records (10, 20].
    if (n->fence->pending == 0) {
      if (n->cpu_seq == n->fence->cpu_seq || n->value > n->fence->committed) n->fence->committed = n->value;
    } else if (n->value > n->fence->committed) {
      n->fence->committed = n->value;
    }
    n->fence->pending++;
    if (d.ticket > n->fence->ticket) n->fence->ticket = d.ticket;
  }
  const int post_on_halt = d.fence && (d.failed || __atomic_load_n(&e->exit_gate_ticket, __ATOMIC_ACQUIRE) != 0ull);
  int now = (!halted || post_on_halt) && d.ticket <= e->ended;
  __atomic_add_fetch(&e->due_calls, 1ull, __ATOMIC_RELEASE);
  pthread_mutex_unlock(&e->lock);
  if (now) e->dev.post(e->dev.self);
}
static void due(Exec *e, Due d) { due_ex(e, d, 0); }
// May this map run's edit ticket skip the all-HW pre-edit drain? Only with more than one HW queue and none of the modes that pin exact
// edit order (xnrec, map tap, max barriers, serial only). Counted either way.
// - Fresh: every page of every map is a real page (not an unmap) at an address with no GPU mapping now (memGpuPageAt; only memGpuSubmit
//   on this thread changes it, and it applies exactly this run's edits). Such an edit changes nothing in-flight work on another queue can
//   reach (mem drains even HW0 only for a live remap or unmap, mem.m memGpuSubmit need_drain), and work after it still orders behind it:
//   HW0 by queue order and the mapping-event wait at commit, HW1/HW2 by edit_sync_ticket. On a title queue (q < MAPS) the stream's later
//   ops would join the edit ticket and inherit its narrowed wait, so map_run commits that ticket before it returns (range_fence then
//   begins the next ticket with compute_submit_req_ex and the stream's need_all_sync).
// - Live, title queue (an unmap or a remap of a mapped page): by the contract next() already relies on (a title's map-only item may
//   overtake older work queued on other queues: nothing there orders against it without a fence wait, and those merge into
//   queue[q].sync). map_live_req waits on that plus every in-flight convert / raw writer of the edited ranges (our own accessors).
// - Live, MAPS: keeps the all-HW drain, because the GPU users of our own remaps are not all tracked, except a run of an EXEC_MAPS_VA_FREE
//   stream (gfxVaFree's deferred unmaps, execMapAsyncVaFree; nothing else stamps it). That one waits on map_live_req: queue[MAPS].sync + pub_sync + MAINT.sync + every in-flight convert (conv_vas) / raw writer
//   (tk_rw: a map / AS op's span is everything) / label point (tk_lbl) overlapping the unmapped range; unstamped or not yet on a HW
//   queue: the all-HW drain.
// What else could reach the range in flight on HW1/HW2:
// - a GfxSubmit's ticket. gfx queued the unmap only after every GfxSubmit in flight when the VA was freed (seq <= the device seq then, or
//   once an ExecuteCommandLists in progress finished) was reaped: its retire ticket (n.tickets at its stream's done, so >= each of its
//   tickets) <= a contiguous ended frontier (e->ended / gfxEnded / mem low), so every ticket of it ended. This does not lean on va_spans
//   (root descriptors recorded as 1 byte, raw user-word / foreign V# descriptors that no has_indirect_va covers). A later GfxSubmit
//   reaching the freed VA is the title's use after free.
// - our own work outside GfxSubmits: converts / writebacks (conv_vas once dequeued, execVaInUse before), MAINT uploads (MAINT.sync),
//   publications (pub_sync), labels and raw writes (tk_rw / tk_lbl), title-queue maps (HW0).
// Later HW1/HW2 work orders after the edit (edit_sync_ticket); the physical pages are given back only once the edit ticket ended on the
// contiguous frontier (gfx reapVa: execEndedOk), i.e. after every earlier ticket on every HW queue.
// An unknown origin (xnative_run.m decommit / release / remap, gfx remaps): the all-HW drain, counted (maps_live_noprov).
enum { MAP_NARROW_NONE = 0, MAP_NARROW_FRESH, MAP_NARROW_LIVE };
static int maps_va_free_shape(const ExecStream *s, uint32_t from, uint32_t to) {   // unmaps only
  for (uint32_t j = from; j < to; j++) {
    if (s->ops[j].op != EXEC_OP_MAP) return 0;
    const ExecMap *m = &s->maps[s->ops[j].at];
    const uint32_t *pages = s->page_list + m->first_page;
    for (uint32_t k = 0; k < m->pages; k++) if (pages[k] != MEM_NONE) return 0;
  }
  return 1;
}
static void maps_live_narrow_fb(Exec *e, int why) {
  P2_INC(e, maps_live_narrow_fb);
  __atomic_add_fetch(&e->p2.maps_live_narrow_why[why], 1ull, __ATOMIC_RELAXED);
}
// The epoch bound of a conflict-flushed held unmap (execMapsEpochBound): 1 and *A when s is one.
static int maps_req_bound(uint32_t q, const ExecStream *s, uint64_t *A) {
  if (q != MAPS || !s || s->done != map_async_done) return 0;
  const ExecMapAsyncReq *r = (const ExecMapAsyncReq *)s->ctx;
  if (r->bounded) *A = r->bound_A;
  return r->bounded;
}
static int map_run_narrow(Exec *e, uint32_t q, const ExecStream *s, uint32_t from, uint32_t to, uint8_t *why, int *fold) {
  const int tq = q < MAPS;
  // A MAPS run of known origin (the NOPROV negative control plants "any MAPS run"). EXEC_MAPS_EPOCH (a held guest pure unmap whose epoch
  // was met) narrows exactly as EXEC_MAPS_VA_FREE.
  const uint32_t prov = s->flags & (uint32_t)(EXEC_MAPS_VA_FREE | EXEC_MAPS_EPOCH);
  const int mln = q == MAPS &&
                  (prov || (__atomic_load_n(&e->up_neg, __ATOMIC_RELAXED) & EXEC_UP_NEG_MLN_NOPROV));
  // *fold: this run is a bounded unmap whose LIVE narrowing waits on maps_fold_req (never with prov: exclusive).
  uint64_t A = 0;
  *fold = 0;
  const int bounded = !prov && maps_req_bound(q, s, &A);
  *why = tq ? (uint8_t)EXEC_ALL_MAP_TQ : 0u;
  if (q != MAPS && !tq) {
    P2_INC(e, map_fallback_mode);
    *why |= EXEC_ALL_MAP_MODE_Q;
    return MAP_NARROW_NONE;
  }
  if (e->n_hw <= 1u || e->committed == 0 || xnrecOn() ||
      __atomic_load_n(&e->map_tap.fn, __ATOMIC_ACQUIRE) != NULL || __atomic_load_n(&e->max_barriers, __ATOMIC_ACQUIRE) ||
      (e->dev.serial_only && e->dev.serial_only(e->dev.self))) {
    P2_INC(e, map_fallback_mode);
    if (mln && prov) maps_live_narrow_fb(e, EXEC_MLN_WHY_MODE);
    if (bounded) MF_ADD(e, fold_fallback, 1);
    *why |= EXEC_ALL_MAP_MODE_OTHER;
    return MAP_NARROW_NONE;
  }
  for (uint32_t j = from; j < to; j++) {
    const ExecMap *m = &s->maps[s->ops[j].at];
    const uint32_t *pages = s->page_list + m->first_page;
    for (uint32_t k = 0; k < m->pages; k++) {
      const int unmap = pages[k] == MEM_NONE;
      if (unmap || memGpuPageAt(e->mem, m->va + (uint64_t)k * MEM_PAGE) != MEM_NONE) {
        if (tq) return MAP_NARROW_LIVE;
        if (bounded && maps_va_free_shape(s, from, to)) { *fold = 1; return MAP_NARROW_LIVE; }
        if (mln) {
          if (maps_va_free_shape(s, from, to)) return MAP_NARROW_LIVE;
          maps_live_narrow_fb(e, EXEC_MLN_WHY_SHAPE);
        } else {
          P2_INC(e, maps_live_noprov);
        }
        P2_INC(e, map_fallback_live);
        *why |= unmap ? EXEC_ALL_MAP_LIVE_UNMAP : EXEC_ALL_MAP_LIVE_REMAP;
        return MAP_NARROW_NONE;
      }
    }
  }
  return MAP_NARROW_FRESH;   // every page fresh
}
// The pre-edit wait of a live title-queue map run [from, to) on q < MAPS: what any HW0 submit of q waits on (compute_submit_req:
// queue[q].sync with the title's fence waits, pub_sync, MAINT.sync) plus, exactly, every in-flight ticket holding a convert (conv_vas) or
// a raw-writer span (tk_rw; a map / AS op's "anything" span [0, UINT64_MAX) overlaps every range) that overlaps an edited range. 0 (the
// caller falls back to the all-HW drain): such a ticket is not committed yet (an unstamped convert) or not on a HW queue yet.
// One step of it (under e->lock): join in-flight ticket t's HW queue at t; *fb when t is not committed yet or not on a HW queue yet.
// Monotone (req only grows, fb is sticky), so the joined result does not depend on the order tickets are visited in, nor on how often one
// is.
static inline void map_live_add_locked(const Exec *e, uint64_t t, uint64_t ended, uint64_t committed, HwSync *req, int *fb) {
  if (t <= ended) return;
  if (t <= committed && e->state[t % EXEC_FLIGHT] == 1) {
    const uint8_t h = e->tk_hw[t % EXEC_FLIGHT];
    if (!h) *fb = 1; else if (req->ev[h - 1u] < t) req->ev[h - 1u] = t;
  } else if (t > committed) *fb = 1;
}
// The reference scan: per edited range, every conv_vas entry and every in-flight ticket's raw-writer spans / label points. O(maps x
// (conv_vas + in-flight x slots)). Used when map_live_spans_build cannot allocate and, as the oracle, by execTestMapLiveReq.
static int map_live_scan_ref_locked(const Exec *e, const ExecStream *s, uint32_t from, uint32_t to, uint32_t neg,
                                    uint64_t ended, uint64_t committed, HwSync *req) {
  int fb = 0;
  for (uint32_t j = from; j < to && !fb; j++) {
    const ExecMap *m = &s->maps[s->ops[j].at];
    const uint64_t bytes = (uint64_t)m->pages * MEM_PAGE;
    if (!(neg & EXEC_UP_NEG_P2_LIVE_CONV))
      for (uint32_t c = 0; c < e->nconv_vas && !fb; c++)
        if (va_spans_overlap(e->conv_vas[c].va, e->conv_vas[c].bytes, m->va, bytes))
          map_live_add_locked(e, e->conv_vas[c].ticket, ended, committed, req, &fb);
    if (!(neg & EXEC_UP_NEG_P2_LIVE_RW))
      for (uint64_t t = ended + 1; t <= committed && !fb; t++) {
        const uint32_t s_ = (uint32_t)(t % EXEC_FLIGHT);
        if (e->state[s_] != 1) continue;
        int lv = 0;
        for (uint32_t r = 0; r < e->tk_rw_n[s_] && !lv; r++)
          lv = va_spans_overlap(e->tk_rw_lo[s_][r], e->tk_rw_hi[s_][r] - e->tk_rw_lo[s_][r], m->va, bytes);
        for (uint32_t r = 0; r < e->tk_lbl_n[s_] && !lv; r++)   // label points
          lv = va_spans_overlap(e->tk_lbl_va[s_][r], 8u, m->va, bytes);
        if (lv) map_live_add_locked(e, t, ended, committed, req, &fb);
      }
  }
  return fb;
}
// The edited ranges [from, to) as sorted, merged [lo, hi) spans (execVaSpansOverlap's form). Each range is exactly va_spans_overlap's
// view of (m->va, pages * MEM_PAGE): an empty one (no pages, or va = UINT64_MAX whose end saturates onto it) overlaps nothing and is
// dropped; va 0 is a real range (kept, unlike execVaSpansBuild's job convention). Overlapping or abutting ranges merge (never across a
// gap), so "overlaps some edited range" == execVaSpansOverlap(spans) for every half-open [va, va + bytes).
static int map_live_span_cmp(const void *a, const void *b) {
  const ExecVaSpan *x = a, *y = b;
  if (x->lo != y->lo) return x->lo < y->lo ? -1 : 1;
  return x->hi < y->hi ? -1 : x->hi > y->hi ? 1 : 0;
}
static uint32_t map_live_spans_build(const ExecStream *s, uint32_t from, uint32_t to, ExecVaSpan *out) {
  uint32_t m = 0;
  for (uint32_t j = from; j < to; j++) {
    const ExecMap *mp = &s->maps[s->ops[j].at];
    const uint64_t bytes = (uint64_t)mp->pages * MEM_PAGE;
    if (!bytes) continue;
    const uint64_t end = (bytes > UINT64_MAX - mp->va) ? UINT64_MAX : mp->va + bytes;
    if (end <= mp->va) continue;
    out[m++] = (ExecVaSpan){mp->va, end};
  }
  if (m <= 1u) return m;
  if (m <= 16u) {
    for (uint32_t i = 1u; i < m; i++) {
      const ExecVaSpan key = out[i];
      uint32_t j = i;
      while (j > 0u && map_live_span_cmp(&out[j - 1u], &key) > 0) { out[j] = out[j - 1u]; j--; }
      out[j] = key;
    }
  } else {
    qsort(out, m, sizeof *out, map_live_span_cmp);
  }
  uint32_t w = 1u;
  for (uint32_t i = 1u; i < m; i++) {
    if (out[i].lo <= out[w - 1u].hi) { if (out[i].hi > out[w - 1u].hi) out[w - 1u].hi = out[i].hi; }
    else out[w++] = out[i];
  }
  return w;
}
// map_live_scan_ref_locked inverted: every conv_vas entry and every in-flight ticket is visited once and tested against the merged edited
// spans by binary search (O((conv_vas + in-flight x slots) x log maps)). Exact: the reference joins ticket t iff some (entry, range) pair
// overlaps, i.e. iff the entry overlaps the ranges' union; map_live_add_locked is monotone and order-free. Entries whose join is a no-op
// (ended, not in flight, or already covered by req) skip the overlap test; fb short-circuits.
static int map_live_scan_locked(const Exec *e, const ExecVaSpan *sp, uint32_t nsp, uint32_t neg,
                                uint64_t ended, uint64_t committed, HwSync *req) {
  int fb = 0;
  if (!nsp) return 0;
  if (!(neg & EXEC_UP_NEG_P2_LIVE_CONV))
    for (uint32_t c = 0; c < e->nconv_vas && !fb; c++) {
      const uint64_t t = e->conv_vas[c].ticket;
      if (t <= ended) continue;
      if (t <= committed) {
        if (e->state[t % EXEC_FLIGHT] != 1) continue;
        const uint8_t h = e->tk_hw[t % EXEC_FLIGHT];
        if (h && req->ev[h - 1u] >= t) continue;
      }
      if (execVaSpansOverlap(sp, nsp, e->conv_vas[c].va, e->conv_vas[c].bytes)) map_live_add_locked(e, t, ended, committed, req, &fb);
    }
  if (!(neg & EXEC_UP_NEG_P2_LIVE_RW))
    for (uint64_t t = ended + 1; t <= committed && !fb; t++) {
      const uint32_t s_ = (uint32_t)(t % EXEC_FLIGHT);
      if (e->state[s_] != 1) continue;
      const uint8_t h = e->tk_hw[s_];
      if (h && req->ev[h - 1u] >= t) continue;
      int lv = 0;
      for (uint32_t r = 0; r < e->tk_rw_n[s_] && !lv; r++)
        lv = execVaSpansOverlap(sp, nsp, e->tk_rw_lo[s_][r], e->tk_rw_hi[s_][r] - e->tk_rw_lo[s_][r]);
      for (uint32_t r = 0; r < e->tk_lbl_n[s_] && !lv; r++)   // label points
        lv = execVaSpansOverlap(sp, nsp, e->tk_lbl_va[s_][r], 8u);
      if (lv) map_live_add_locked(e, t, ended, committed, req, &fb);
    }
  return fb;
}
static int map_live_req(Exec *e, uint32_t q, const ExecStream *s, uint32_t from, uint32_t to, HwSync *out) {
  HwSync req = compute_submit_req_opts(e, q, 0, 0, 0, 1);
  const uint32_t neg = __atomic_load_n(&e->up_neg, __ATOMIC_RELAXED);
  // The edited spans are built outside e->lock (the stream is the exec thread's, immutable here).
  ExecVaSpan stk[64]; ExecVaSpan *sp = stk;
  const uint32_t nmaps = to > from ? to - from : 0u;
  if (nmaps > 64u) sp = malloc((size_t)nmaps * sizeof *sp);
  const uint32_t nsp = sp ? map_live_spans_build(s, from, to, sp) : 0u;
  pthread_mutex_lock(&e->lock);
  const uint64_t ended = e->ended, committed = e->committed;
  HwSync base = req;
  const int fb = sp ? map_live_scan_locked(e, sp, nsp, neg, ended, committed, &req)
                    : map_live_scan_ref_locked(e, s, from, to, neg, ended, committed, &req);   // no memory: the reference
  for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) if (req.ev[h] > e->hw_committed.ev[h]) req.ev[h] = e->hw_committed.ev[h];
  if (!fb && __builtin_expect(e->wsrc_on, 0))
    for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) if (req.ev[h] > ended && req.ev[h] != base.ev[h]) e->req_src[h] = EXEC_WS_MAP;
  pthread_mutex_unlock(&e->lock);
  if (sp != stk) free(sp);
  if (fb) return 0;
  *out = req;
  return 1;
}
static int map_jobs_narrow_req(Exec *e, const ExecConvert *jobs, uint32_t n, HwSync *out, int *why, uint32_t *vis_tk);
// Counts only. A MAPS live run (an unmap / remap of a mapped page) keeps the all-HW drain: its GPU users are not all tracked by the
// executor. gfxVaFree's deferred unmaps rest on gfx's GfxSubmit span tracking (root descriptors are recorded as 1 byte, raw pointers read
// through a buffer without a descriptor heap set no has_indirect_va), the xnative_run decommit / release / remap paths on the title's
// CPU-side contract alone; the all-HW drain makes both safe against an in-flight HW1/HW2 ticket. Counted: whether the exact wait on our
// own accessors (map_live_req) was computable, and how many in-flight HW1+ tickets it would not have joined. map_live_req's side effects
// (req_src / req_edit) are overwritten by the all-HW request map_run computes next. Also the HW0 side, for the exact request and, on a
// conflict-flushed held unmap, the bounded one (maps_bound_join_locked): what each leaves out of the HW0 self-drain mem.m does for a
// drained run (ExecMapsShadowRow).
// maps_bound_join_locked: join every in-flight ticket that may hold an item with arrival <= A (tk_lo: a lower bound on the arrivals
// encoded into the ticket; 0, unknown, always joins). Under e->lock. 0: such a ticket is not on a HW queue yet, or a ticket is open (a
// map run begins with none open): the caller keeps the all-HW drain.
static int maps_bound_join_locked(const Exec *e, uint64_t A, HwSync *req) {
  if (e->open_ticket) return 0;
  for (uint64_t t = e->ended + 1; t <= e->committed; t++) {
    const uint32_t s_ = (uint32_t)(t % EXEC_FLIGHT);
    if (e->state[s_] != 1 || e->tk_lo[s_] > A) continue;
    const uint8_t h = e->tk_hw[s_];
    if (!h) return 0;
    if (req->ev[h - 1u] < t) req->ev[h - 1u] = t;
  }
  return 1;
}
// Adds request r to shadow row `row` (under e->lock); returns the in-flight HW0 tickets r does not wait for. A HW queue
// runs in order: waiting on ev[h] waits for every ticket of h up to it. A ticket on no queue yet counts as waited for.
static uint64_t maps_shadow_row_locked(Exec *e, int row, const HwSync *r) {
  uint64_t hw0 = 0, skip = 0, waits = 0;
  for (uint64_t t = e->ended + 1; t <= e->committed; t++) {
    const uint32_t s_ = (uint32_t)(t % EXEC_FLIGHT);
    if (e->state[s_] != 1) continue;
    const uint8_t h = e->tk_hw[s_];
    if (!h || t <= r->ev[h - 1u]) waits++;
    if (h != 1u) continue;
    hw0++;
    if (t > r->ev[0]) skip++;
  }
  MF_ADD(e, shadow[row].runs, 1);
  MF_ADD(e, shadow[row].hw0_tk, hw0);
  MF_ADD(e, shadow[row].hw0_skip, skip);
  if (skip) MF_ADD(e, shadow[row].hw0_narrower, 1);
  if (skip == hw0) MF_ADD(e, shadow[row].hw0_free, 1);
  if (!waits) MF_ADD(e, shadow[row].no_wait, 1);
  return skip;
}
static void maps_live_shadow(Exec *e, uint32_t q, const ExecStream *s, uint32_t from, uint32_t to) {
  HwSync sh;
  if (!map_live_req(e, q, s, from, to, &sh)) return;
  P2_INC(e, maps_live_shadow_ok);
  uint64_t skip = 0, A = 0;
  const int bounded = maps_req_bound(q, s, &A);
  pthread_mutex_lock(&e->lock);
  for (uint64_t t = e->ended + 1; t <= e->committed; t++) {
    const uint32_t s_ = (uint32_t)(t % EXEC_FLIGHT);
    const uint8_t h = e->tk_hw[s_];
    if (e->state[s_] != 1 || h < 2u) continue;   // HW1+ only (the edit ticket is on HW0: FIFO)
    if (t > sh.ev[h - 1u]) skip++;
  }
  (void)maps_shadow_row_locked(e, XN_SH_ALL_EXACT, &sh);
  if (bounded) {   // what the bounded / exact request would do here
    HwSync bd = sh;
    if (maps_bound_join_locked(e, A, &bd)) {
      (void)maps_shadow_row_locked(e, XN_SH_BOUND_EXACT, &sh);
      (void)maps_shadow_row_locked(e, XN_SH_BOUND, &bd);
    }
  }
  pthread_mutex_unlock(&e->lock);
  if (skip) __atomic_add_fetch(&e->p2.maps_live_shadow_skip, skip, __ATOMIC_RELAXED);
}
// The pre-edit wait of a held guest pure unmap that a conflict (a later map / free of the VA or its pages) flushed before its epoch was
// met. The guest called unmap at arrival A: only items with arrival <= A may use the old mapping. The EXEC_MAPS_EPOCH path runs once
// every ticket holding such an item has ended and then waits on map_live_req; here those still in flight are waited on by the GPU
// instead:
// wait = map_live_req  |  every in-flight ticket with tk_lo <= A
// so on every HW queue it covers at least what that path had seen end, plus the same tracked accessors. A ticket left out holds only
// items that arrived after the guest's unmap: the guest using memory it unmapped, undefined on the console as well. An item <= A still
// queued (fence-held) runs after the edit, as it does behind the all-HW drain. Later HW1 / HW2 work orders after the edit
// (edit_sync_ticket), and the old pages are given back only once the edit ticket is on the contiguous ended frontier, i.e. after every
// ticket left out here too (mem.m Reach). mem.m gets precise_hw0, so its HW0 drain is a wait on ev[0], or nothing once that has ended. 0:
// not computable (map_live_req's own reasons, or maps_bound_join_locked's): the all-HW drain.
static int maps_fold_req(Exec *e, uint32_t q, const ExecStream *s, uint32_t from, uint32_t to, HwSync *out, uint64_t *hw0_skipped) {
  uint64_t A = 0;
  HwSync exact;
  if (!maps_req_bound(q, s, &A) || !map_live_req(e, q, s, from, to, &exact)) return 0;
  HwSync req = exact;
  pthread_mutex_lock(&e->lock);
  const int nobound = (__atomic_load_n(&e->mf_neg, __ATOMIC_RELAXED) & XN_NEG_FOLD_NOBOUND) != 0;   // negative control only
  const int ok = nobound || maps_bound_join_locked(e, A, &req);
  if (ok) {
    (void)maps_shadow_row_locked(e, XN_SH_ALL_EXACT, &exact);
    (void)maps_shadow_row_locked(e, XN_SH_BOUND_EXACT, &exact);
    *hw0_skipped = maps_shadow_row_locked(e, XN_SH_BOUND, &req);
    if (__builtin_expect(e->wsrc_on, 0))
      for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) if (req.ev[h] != exact.ev[h]) e->req_src[h] = EXEC_WS_MAP;
  }
  pthread_mutex_unlock(&e->lock);
  if (ok) *out = req;
  return ok;
}
// Exec's thread, in every run: a run of edits is about to go into the GPU's page table, which still has what they replace.
static void gone_edits(Exec *e, const ExecStream *s, uint32_t from, uint32_t to, uint64_t ticket) {
  if (!e->dev.gpu_page_at) return;
  const uint64_t newest = __atomic_load_n(&e->arrivals, __ATOMIC_RELAXED);
  for (uint32_t j = from; j < to; j++) {
    const ExecMap *m = &s->maps[s->ops[j].at];
    for (uint32_t k = 0; k < m->pages; k++) {
      const uint64_t p = m->va / MEM_PAGE + k;
      const int unmaps = s->page_list[m->first_page + k] == MEM_NONE;
      xnGoneEdit(&e->left_by, p, unmaps, unmaps && e->dev.gpu_page_at(e->dev.self, p * MEM_PAGE) != MEM_NONE, e->at_arrival, ticket, newest);
    }
  }
}
// A job lacks bytes: is it lost (xnGoneLost)? The first 8 put before the edit that took them are named.
static int gone_job(Exec *e, const ExecConvert *j, uint64_t arrival, uint64_t gone) {
  if (!e->dev.gpu_page_at) return 1;
  XnGonePage who;
  uint64_t at;
  e->left_why = xnGoneWhy(&e->left_by, j->va, j->bytes, MEM_PAGE, arrival, gone == j->bytes, e->dev.gpu_page_at, e->dev.self, MEM_NONE, &who, &at);
  if (e->left_why != XN_GONE_OLDER || e->left_by.told >= 8) return xnGoneLost(e->left_why);
  e->left_by.told++;
  fprintf(stderr, "[TM_GONE] f3d=%llu LOST: texture %u level %u slice %u at 0x%llx, %llu of %llu bytes: put as %llu, runs in ticket %llu; its page 0x%llx was unmapped by %u, put later, in ticket %u\n",
          (unsigned long long)xnProf3dFrame(), j->texture, j->level, j->slice, (unsigned long long)j->va, (unsigned long long)gone, (unsigned long long)j->bytes,
          (unsigned long long)arrival, (unsigned long long)(e->committed + 1), (unsigned long long)(at * MEM_PAGE), who.by, who.ticket);
  return 1;
}
int execGoneMadeByEdit(const Exec *e) { return e->left_on && e->left_why == XN_GONE_OWN; }
int execGoneOrder(Exec *e, ExecGoneStats *out) {
  memset(out, 0, sizeof *out);
  if (!e) return 0;
  _Static_assert(sizeof out->left == sizeof e->left_by.left && sizeof out->half == sizeof e->left_by.half, "ExecGoneStats has XnGone's kinds");
  for (uint32_t k = 0; k < XN_GONE_KINDS; k++) {
    out->left[k] = __atomic_load_n(&e->left_by.left[k], __ATOMIC_RELAXED);
    out->half[k] = __atomic_load_n(&e->left_by.half[k], __ATOMIC_RELAXED);
  }
  out->before_map = __atomic_load_n(&e->left_by.before_map, __ATOMIC_RELAXED);
  out->taken = __atomic_load_n(&e->left_by.taken, __ATOMIC_RELAXED);
  out->table_bytes = __atomic_load_n(&e->left_by.chunks, __ATOMIC_RELAXED) * XN_GONE_CHUNK * sizeof(XnGonePage);
  return e->left_on;
}
// Is this job left out? Asked once per job that runs: it counts the half-mapped ones. arrival: its item's; 0: an edit made it.
static int conv_leave(Exec *e, const ExecConvert *j, uint64_t arrival) {
  const int planted = xnAlarmPlant("fill");
  const uint64_t gone = planted ? j->bytes : execConvGone(j, e->dev.gpu_page_at, e->dev.self);
  if (!gone) return 0;
  const int lost = gone_job(e, j, arrival, gone) || planted;   // the ordinary ones are only counted: execGoneOrder
  if (lost)
    xnAlarmBad(XN_ALARM_WORK_LEFT_OUT, gone == j->bytes ? "texture fill lost, its memory is gone" : "texture fill lost a part, its memory is gone", 1,
               "%s: texture %u level %u slice %u at 0x%llx, %llu of %llu bytes", planted ? "planted" : e->left_why == XN_GONE_OLDER ? "put before the unmap" : "no unmap known", j->texture, j->level, j->slice, (unsigned long long)j->va,
               (unsigned long long)gone, (unsigned long long)j->bytes);
  if (gone == j->bytes) {
    if (e->left_fn) e->left_fn(e->left_ctx, j);
    return 1;
  }
  __atomic_add_fetch(&e->n.converts_half, 1u, __ATOMIC_RELAXED);
  __atomic_add_fetch(&e->n.half_bytes, gone, __ATOMIC_RELAXED);
  return 0;
}
// dev.jobs without the jobs whose pages have gone (EXEC_CONV_P5_LEAVE). Exec thread: it alone changes the page table.
static int dev_jobs(Exec *e, const ExecConvert *jobs, uint32_t n, uint64_t arrival) {
  uint32_t k = 0;
  while (k < n && !conv_leave(e, &jobs[k], arrival)) k++;
  if (k == n) return e->dev.jobs(e->dev.self, jobs, n);
  ExecConvert *keep = malloc((size_t)n * sizeof *keep);
  if (!keep) abort();
  uint32_t m = k;
  memcpy(keep, jobs, (size_t)k * sizeof *keep);
  for (k++; k < n; k++) if (!conv_leave(e, &jobs[k], arrival)) keep[m++] = jobs[k];
  __atomic_add_fetch(&e->n.converts_left, n - m, __ATOMIC_RELAXED);
  const int ok = !m || e->dev.jobs(e->dev.self, keep, m);
  free(keep);
  return ok;
}
// The same for a call of several items: item_failed[k] is still item k's. An item with no job left has not failed.
static int dev_jobs_multi(Exec *e, Item *const *items, ExecConvert *jobs, uint32_t n, uint32_t *ends, uint32_t nit, uint8_t *item_failed) {
  uint32_t k = 0, of = 0;
  for (; k < n; k++) {
    while (k >= ends[of]) of++;
    if (conv_leave(e, &jobs[k], items[of]->arrival)) break;
  }
  if (k == n) return e->dev.jobs_multi(e->dev.self, jobs, n, ends, nit, item_failed);
  uint32_t *item = malloc((size_t)nit * sizeof *item), m = 0, left = 0;
  uint8_t *failed = calloc(nit, 1);
  if (!item || !failed) abort();
  for (uint32_t i = 0, a = 0; i < nit; i++) {
    const uint32_t end = ends[i], had = m;
    for (; a < end; a++) if (a < k || (a > k && !conv_leave(e, &jobs[a], items[i]->arrival))) jobs[m++] = jobs[a];   // up to k they were asked above
    if (m > had) { item[left] = i; ends[left++] = m; }   // left <= i: ends[i] has been read
  }
  __atomic_add_fetch(&e->n.converts_left, n - m, __ATOMIC_RELAXED);
  const int ok = !m || e->dev.jobs_multi(e->dev.self, jobs, m, ends, left, failed);
  for (uint32_t i = 0; i < left; i++) item_failed[item[i]] = failed[i];
  free(item); free(failed);
  return ok;
}
// ExecConfig.premap's jobs for the page edits [from, to) in their own ticket, opened with the all-HW request (every in-flight writer of a
// twin precedes its export) and committed before the edits are staged, so the exports write the old pages (the edits' ticket follows on
// HW0). Returns 0 only when exec is dead (no ticket).
static int premap_commit(Exec *e, uint32_t q, int *open, uint64_t *out_ticket) {
  if (!*open) return 1;
  uint64_t ct = 0;
  e->open_pub_global = 1;   // the exports publish before the edits, as a run's map jobs do
  const int ok = commit_ex(e, q, NULL, 0, 0, 1, NULL, NULL, &ct, 0);
  if (out_ticket && ct > *out_ticket) *out_ticket = ct;
  *open = 0;
  return ok;
}
static int map_premap_export(Exec *e, uint32_t q, const ExecStream *s, uint32_t from, uint32_t to, uint64_t *out_ticket) {
  int open = 0, ok = 1;
  uint32_t j = from;
  for (; j < to && ok; j++) {
    const ExecMap *m = &s->maps[s->ops[j].at];
    const uint32_t *pages = s->page_list + m->first_page;
    ExecConvert jobs[256];
    for (uint32_t n = 257; n > 256 && ok;) {
      n = e->c.premap(e->c.ctx, m->va, pages, m->pages, jobs, 256);
      if (!n) break;
      const uint32_t cnt = n > 256 ? 256 : n;
      note_kept_jobs(XN_CONV_MAP, jobs, cnt);
      __atomic_add_fetch(&e->rb.premap_jobs, cnt, __ATOMIC_RELAXED);
      if (!open) {
        const HwSync req = compute_all_hw_req_at(e, EXEC_ALL_SITE_MAP, (uint8_t)EXEC_ALL_MAP_JOBS);
        if (!(open = begin(e, 0, &req))) { RB_INC(e, premap_failed); ok = 0; }
        else RB_INC(e, premap_tickets);
      }
      if (ok) {
        g_exec_jobs_src = (void *)1;
        if (!dev_jobs(e, jobs, cnt, 0)) RB_INC(e, premap_failed);
        g_exec_jobs_src = NULL;
      }
    }
  }
  if (!premap_commit(e, q, &open, out_ticket)) ok = 0;
  return ok;
}
static int map_acquire_stream_range(Exec *e, uint64_t fence_id, const ExecStream *s, uint32_t from, uint32_t to) {
  if (!e->c.map_acquire || !s || from >= to || !fence_id) return 1;
  const uint32_t n = to - from;
  ExecMap mstack[256];
  ExecMap *mv = n <= 256u ? mstack : malloc((size_t)n * sizeof *mv);
  if (!mv) abort();
  for (uint32_t j = 0; j < n; j++) mv[j] = s->maps[s->ops[from + j].at];
  const int ok = e->c.map_acquire(e->c.ctx, fence_id, mv, n);
  if (mv != mstack) free(mv);
  return ok;
}
typedef struct {
  int *open;
  uint64_t *out_ticket;
  int narrow;
  int ran_jobs;
  int jobs_ok;
  int jnarrow;
  int jobs_ticket_committed;
  HwSync jwait;
} MapJobsState;

// Shared split / narrow / resplit / dev.jobs encoding body for map_run_inner (single-map / recorder / map_tap path and multi-ExecMap
// coalesced path).
static void map_run_flush_jobs(Exec *e, uint32_t q, MapJobsState *st, ExecConvert *jobs, uint32_t cnt) {
  if (!cnt) return;
  int *open = st->open;
  uint64_t *out_ticket = st->out_ticket;
  if (*open && st->narrow) {
    st->narrow = 0;
    P2_INC(e, map_jobs_split);
    uint64_t ct = 0;
    int sub = commit_ex(e, q, NULL, 0, 0, 1, NULL, NULL, &ct, 0);
    if (out_ticket && ct > *out_ticket) *out_ticket = ct;
    *open = 0;
    if (sub) {
      HwSync jreq;
      int nwhy = EXEC_P2_NARROW_WHY_OTHER;
      uint32_t vtk = UINT32_MAX;
      if (map_jobs_narrow_req(e, jobs, cnt, &jreq, &nwhy, &vtk)) {
        st->jnarrow = 1; st->jwait = jreq;
        P2_INC(e, map_jobs_narrow);
        if (vtk != UINT32_MAX) {   // narrowed by the vis-scoped wait
          P2_INC(e, map_jobs_narrow_vis);
          __atomic_add_fetch(&e->p2.map_jobs_vis_tk, (uint64_t)vtk, __ATOMIC_RELAXED);
        }
        const HwSync all_j = compute_all_hw_req_at(e, EXEC_ALL_SITE_MAP, (uint8_t)(EXEC_ALL_MAP_JOBS | (q < MAPS ? EXEC_ALL_MAP_TQ : 0)));
        pthread_mutex_lock(&e->lock);
        for (uint32_t h = 1; h < e->n_hw; h++) if (all_j.ev[h] > jreq.ev[h] && all_j.ev[h] > e->ended) P2_INC(e, map_jobs_hw_skipped);
        pthread_mutex_unlock(&e->lock);
      } else {
        st->jnarrow = 0;
        P2_INC(e, map_jobs_narrow_fb);
        __atomic_add_fetch(&e->p2.map_jobs_narrow_why[nwhy], 1ull, __ATOMIC_RELAXED);
        jreq = compute_all_hw_req_at(e, EXEC_ALL_SITE_MAP, (uint8_t)(EXEC_ALL_MAP_JOBS | (q < MAPS ? EXEC_ALL_MAP_TQ : 0)));
      }
      *open = begin(e, 0, &jreq);
    }
    if (!*open) st->jobs_ok = 0;
  } else if (*open && st->jnarrow) {
    HwSync r2;
    const int ok2 = map_jobs_narrow_req(e, jobs, cnt, &r2, NULL, NULL);
    int covered = ok2;
    if (ok2) {
      pthread_mutex_lock(&e->lock);
      for (uint32_t h = 1; h < EXEC_HW_QUEUES && covered; h++) covered = r2.ev[h] <= st->jwait.ev[h] || r2.ev[h] <= e->ended;
      pthread_mutex_unlock(&e->lock);
    }
    if (!covered) {
      P2_INC(e, map_jobs_resplit);
      e->open_pub_global = 1;
      uint64_t ct = 0;
      const int sub = commit_ex(e, q, NULL, 0, 0, 1, NULL, NULL, &ct, 0);
      if (out_ticket && ct > *out_ticket) *out_ticket = ct;
      *open = 0;
      if (st->ran_jobs) st->jobs_ticket_committed = 1;
      if (sub) {
        if (!ok2) {
          st->jnarrow = 0;
          r2 = compute_all_hw_req_at(e, EXEC_ALL_SITE_MAP, (uint8_t)(EXEC_ALL_MAP_JOBS | (q < MAPS ? EXEC_ALL_MAP_TQ : 0)));
        } else {
          st->jwait = r2;
        }
        *open = begin(e, 0, &r2);
      }
      if (!*open) st->jobs_ok = 0;
    }
  }
  if (*open) {
    g_exec_jobs_src = (void *)1;
    if (!dev_jobs(e, jobs, cnt, 0)) st->jobs_ok = 0;
    g_exec_jobs_src = NULL;
    st->ran_jobs = 1;
  }
  convert_met(jobs, cnt);
}

static int exec_map_has_unmap(const ExecMap *m, const uint32_t *pages) {
  if (!m || !m->pages) return 0;
  if (!pages) return 1;
  for (uint32_t k = 0; k < m->pages; k++) {
    if (pages[k] == MEM_NONE) return 1;
  }
  return 0;
}

static int exec_map_overlaps_range(const ExecStream *s, uint32_t batch_from, uint32_t cur_j,
                                   uint64_t batch_va_lo, uint64_t batch_va_hi,
                                   uint64_t m_lo, uint64_t m_hi) {
  if (cur_j <= batch_from || m_hi <= batch_va_lo || m_lo >= batch_va_hi) return 0;
  for (uint32_t k = batch_from; k < cur_j; k++) {
    const ExecMap *p = &s->maps[s->ops[k].at];
    if (!p->pages) continue;
    const uint64_t p_lo = p->va;
    const uint64_t p_sz = (uint64_t)p->pages * MEM_PAGE;
    const uint64_t p_hi = (UINT64_MAX - p_lo >= p_sz) ? (p_lo + p_sz) : UINT64_MAX;
    if (m_lo < p_hi && p_lo < m_hi) return 1;
  }
  return 0;
}

// join_ok: range_fence proved that the stream's next segment (its ops up to the next MAP) would begin its own ticket on HW0 with exactly
// the FRESH edit ticket's narrowed wait (see range_fence); 0 from every other caller.
static int map_run_inner(Exec *e, uint32_t q, uint64_t number, const ExecStream *s, uint32_t from, uint32_t to, int *open, uint64_t *out_ticket, int staged, int join_ok) { // consecutive page edits batched into one ticket, their jobs first in it
  // A staged run maps only unmapped VAs (try_group_maps), so no page loses GPU-only bytes there.
  if (!staged && e->c.premap && !map_premap_export(e, q, s, from, to, out_ticket)) return 0;
  uint8_t why = 0;
  int fold_run = 0;   // a LIVE run on maps_fold_req
  const int kind = map_run_narrow(e, q, s, from, to, &why, &fold_run);
  int narrow = kind != MAP_NARROW_NONE;
  P2_INC(e, map_tickets);
  if (kind == MAP_NARROW_NONE && q == MAPS &&
      ((why & (uint8_t)~EXEC_ALL_MAP_TQ) == EXEC_ALL_MAP_LIVE_UNMAP || (why & (uint8_t)~EXEC_ALL_MAP_TQ) == EXEC_ALL_MAP_LIVE_REMAP))
    maps_live_shadow(e, q, s, from, to);   // diagnostic only (the run keeps the all-HW drain below)
  // Drain all non-primary HW queues into hw=0 before memGpuSubmit updates buffer mappings. Except: a fresh-map run (map_run_narrow)
  // begins on what any HW0 submit of its queue waits on; a live title-queue run drains only what map_live_req found (else the all-HW
  // drain, map_live_fb). The all-HW request is computed only where it is the run's wait (MAP_NARROW_NONE, or a live run whose
  // map_live_req fell back, below); on a narrowed run compute_submit_req(_opts) overwrites its side effects (req_edit / wsrc req_src /
  // req_all_*), and map_peer_skipped reads the same sources (ev[h >= 1]) under its own lock section.
  HwSync all = {0};
  if (kind == MAP_NARROW_NONE) all = compute_all_hw_req_at(e, EXEC_ALL_SITE_MAP, why);
  HwSync nreq = {0};
  const int mln_run = kind == MAP_NARROW_LIVE && q == MAPS && !fold_run;   // a MAPS live run of known origin
  uint64_t fold_skip = 0;
  if (kind == MAP_NARROW_LIVE) {
    int lv_ok;
    if (mln_run && (__atomic_load_n(&e->up_neg, __ATOMIC_RELAXED) & EXEC_UP_NEG_MLN_NOREQ)) {
      nreq = compute_submit_req(e, q, 0, 0);   // negative control only: the accessor joins dropped
      lv_ok = 1;
    } else if (fold_run) {
      lv_ok = maps_fold_req(e, q, s, from, to, &nreq, &fold_skip);
    } else {
      lv_ok = map_live_req(e, q, s, from, to, &nreq);
    }
    if (!lv_ok) {
      narrow = 0;
      if (mln_run) maps_live_narrow_fb(e, EXEC_MLN_WHY_REQ);
      else if (fold_run) MF_ADD(e, fold_fallback, 1);
      else P2_INC(e, map_live_fb);
      all = compute_all_hw_req_at(e, EXEC_ALL_SITE_MAP, (uint8_t)(why | EXEC_ALL_MAP_LIVE_FB));
    }
  }
  if (narrow) {
    if (kind == MAP_NARROW_FRESH) nreq = compute_submit_req(e, q, 0, 0);
    pthread_mutex_lock(&e->lock);
    for (uint32_t h = 1; h < e->n_hw; h++) {
      // compute_all_hw_req_at's ev[h] for h >= 1 (edit_sync_ticket only raises ev[0]).
      uint64_t a = e->hw_committed.ev[h];
      if (e->pub_sync.ev[h] > a) a = e->pub_sync.ev[h];
      if (e->queue[MAINT].sync.ev[h] > a) a = e->queue[MAINT].sync.ev[h];
      if (a > nreq.ev[h] && a > e->ended) P2_INC(e, map_peer_skipped);
    }
    pthread_mutex_unlock(&e->lock);
    all = nreq;
    if (kind == MAP_NARROW_FRESH) {
      P2_INC(e, map_narrowed);
      if (q < MAPS) P2_INC(e, map_narrowed_tq);
    } else if (mln_run) {
      P2_INC(e, maps_live_narrow);
      if (s->flags & EXEC_MAPS_EPOCH) P2_INC(e, maps_epoch_narrow);
      uint64_t skip = 0;
      pthread_mutex_lock(&e->lock);
      for (uint64_t t = e->ended + 1; t <= e->committed; t++) {
        const uint32_t s_ = (uint32_t)(t % EXEC_FLIGHT);
        const uint8_t h = e->tk_hw[s_];
        if (e->state[s_] == 1 && h >= 2u && t > all.ev[h - 1u]) skip++;   // HW1+ only (the edit ticket is on HW0)
      }
      pthread_mutex_unlock(&e->lock);
      if (skip) __atomic_add_fetch(&e->p2.maps_live_narrow_skip, skip, __ATOMIC_RELAXED);
      // The accessors map_live_req found drain into hw0 before memGpuSubmit.
      if (e->n_hw > 1 && e->dev.sync_hw) e->dev.sync_hw(e->dev.self, 0, all.ev);
    } else if (fold_run) {
      MF_ADD(e, fold_applied, 1);
      if (fold_skip) MF_ADD(e, fold_hw0_skipped, fold_skip);
      // What it waits for on HW1 / HW2 drains into hw0 before memGpuSubmit.
      if (e->n_hw > 1 && e->dev.sync_hw) e->dev.sync_hw(e->dev.self, 0, all.ev);
    } else {
      P2_INC(e, map_narrowed_live);
      // The live edit replaces what in-flight work may reach: its exact writers drain into hw0 before memGpuSubmit.
      if (e->n_hw > 1 && e->dev.sync_hw) e->dev.sync_hw(e->dev.self, 0, all.ev);
    }
  } else if (e->n_hw > 1 && e->dev.sync_hw) e->dev.sync_hw(e->dev.self, 0, all.ev);
  if (__builtin_expect(e->wsrc_on, 0))
    for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) if (e->req_src[h]) e->req_src[h] |= EXEC_WS_MAP;
  uint64_t ticket = e->committed + 1;
  if (!staged) for (uint32_t j = from; j < to; j++) {
    const ExecMap *m = &s->maps[s->ops[j].at];
    const uint32_t *pages = s->page_list + m->first_page;
    MemErr x = memGpuMap(e->mem, m->va, pages, m->pages, ticket);
    if (x) {
      if (e->dev.cancel_maps) e->dev.cancel_maps(e->dev.self, ticket);
      execFault(e, "refused-stream", "page edit at 0x%llx: %s", (unsigned long long)m->va, memText(x));
      return 0;
    }
  }
  // precise_hw0 only on narrowed live remaps (map_narrowed_live or maps_live_narrow) where map_live_req proved all.ev[0] exact, never on
  // all-queue fallbacks or MAPS runs of unknown origin.
  const int precise_hw0 = (kind == MAP_NARROW_LIVE && narrow) ? 1 : 0;
  const int fresh_map = (kind == MAP_NARROW_FRESH && narrow) ? 1 : 0;
  const uint64_t last_hw0_committed = e->hw_committed.ev[0];
  gone_edits(e, s, from, to, ticket);
  const ExecMapAsyncReq *er = q == MAPS && s->done == map_async_done ? (const ExecMapAsyncReq *)s->ctx : NULL;
  const uint8_t early = er ? er->early : 0;
  if (early) g_exec_early_edit = ticket << 2 | early;   // read in dev.begin
  int drain_mode = MEM_HW0_DRAIN_NONE;
  if (!(*open = begin_ex_map(e, 0, &all, precise_hw0, fresh_map, 1, &drain_mode))) {
    if (e->dev.cancel_maps) e->dev.cancel_maps(e->dev.self, ticket);
    return 0;
  }
  if (drain_mode == MEM_HW0_DRAIN_SKIP) {
    P2_INC(e, precise_hw0_skip);
  } else if (drain_mode == MEM_HW0_DRAIN_WAIT) {
    P2_INC(e, precise_hw0_wait);
  } else if (drain_mode == MEM_HW0_DRAIN_FULL) {
    P2_INC(e, full_turn_drain);
  }
  if (early) {   // [MAPS_EARLY]
    MF_ADD(e, early_runs[early - 1], 1);
    if (drain_mode == MEM_HW0_DRAIN_WAIT || drain_mode == MEM_HW0_DRAIN_FULL) {
      MF_ADD(e, early_waited[early - 1], 1);
      if (!from) MF_ADD(e, early_along_waited[early - 1], er->along);
    }
  }
  // mem.m queued no HW0 drain (the bound had ended; or no edit was live). Without the fold it is always FULL.
  if (fold_run && narrow && (drain_mode == MEM_HW0_DRAIN_SKIP || drain_mode == MEM_HW0_DRAIN_NONE)) MF_ADD(e, fold_full_avoided, 1);
  if (drain_mode == MEM_HW0_DRAIN_SKIP || drain_mode == MEM_HW0_DRAIN_WAIT) {
    uint32_t qt = 3u;
    if (q < MAPS) {
      uint32_t cls = __atomic_load_n(&e->queue[q].hw_class, __ATOMIC_ACQUIRE);
      qt = cls < 2u ? cls : 2u;
    }
    __atomic_add_fetch(&e->p2.precise_hw0_qtype[qt], 1ull, __ATOMIC_RELAXED);
    const uint64_t gap = last_hw0_committed >= all.ev[0] ? (last_hw0_committed - all.ev[0]) : 0ull;
    __atomic_add_fetch(&e->p2.precise_hw0_gap_sum, gap, __ATOMIC_RELAXED);
    P2_INC(e, precise_hw0_gap_cnt);
    const uint32_t hb = gap == 0ull ? 0u : gap <= 2ull ? 1u : gap <= 8ull ? 2u : gap <= 32ull ? 3u : gap <= 128ull ? 4u : 5u;
    __atomic_add_fetch(&e->p2.precise_hw0_gap_hist[hb], 1ull, __ATOMIC_RELAXED);
  }
  MapJobsState jst = {
    .open = open, .out_ticket = out_ticket, .narrow = narrow,
    .ran_jobs = 0, .jobs_ok = 1,
    .jnarrow = 0, .jobs_ticket_committed = 0, .jwait = {0},
  };
  // The chunk is a reusable heap buffer on Exec: too large for the stack.
  enum { MAP_JOBS_CHUNK = 2048u };
  if (!e->map_jobs_buf) {
    e->map_jobs_buf = malloc((size_t)MAP_JOBS_CHUNK * sizeof *e->map_jobs_buf);
    if (!e->map_jobs_buf) abort();
  }
  ExecConvert *jobs = e->map_jobs_buf;
  // When a map run has multiple non-overlapping ExecMap ops (and neither the recorder nor map_tap requires per-map job callbacks),
  // accumulate e->c.mapped() jobs across [from, to) up to MAP_JOBS_CHUNK before splitting the empty edit ticket: all conversion jobs go
  // through one map_jobs_narrow_req, which saves map_jobs_resplit's extra tickets.
  const int coal_maps = (!xnrecOn() && __atomic_load_n(&e->map_tap.fn, __ATOMIC_ACQUIRE) == NULL &&
                         e->c.mapped != NULL && (to - from) > 1u) ? 1 : 0;
  if (e->c.mapped_run && e->c.mapped && s->page_list && !xnrecOn() && __atomic_load_n(&e->map_tap.fn, __ATOMIC_ACQUIRE) == NULL) {
    ExecEdit stk[64], *ed = to - from <= 64u ? stk : malloc((size_t)(to - from) * sizeof *ed);
    if (!ed) abort();
    for (uint32_t j = from; j < to; j++) {
      const ExecMap *m = &s->maps[s->ops[j].at];
      ed[j - from] = (ExecEdit){.va = m->va, .pages = s->page_list + m->first_page, .n = m->pages};
    }
    e->c.mapped_run(e->c.ctx, ed, to - from);
    if (ed != stk) free(ed);
  }
  uint32_t buffered = 0u;
  uint32_t batch_from = from;
  uint64_t batch_va_lo = UINT64_MAX, batch_va_hi = 0ull;
  // Drain every page-edit callback across [from, to) even after a scoped conversion fault: the edits were already applied to Mem, and
  // texture coherence must hear of all of them.
  for (uint32_t j = from; j < to; j++) {
    const ExecMap *m = &s->maps[s->ops[j].at];
    const uint32_t *pages = s->page_list ? (s->page_list + m->first_page) : NULL;
    uint32_t rec_njobs = 0;
    if (coal_maps) {
      const uint64_t m_lo = m->va;
      const uint64_t m_sz = (uint64_t)m->pages * MEM_PAGE;
      const uint64_t m_hi = (UINT64_MAX - m_lo >= m_sz) ? (m_lo + m_sz) : UINT64_MAX;
      // Flush buffered jobs from earlier maps before processing a map that unmaps pages (which can invoke demat_fn) or overlaps any
      // earlier ExecMap in the current coalesced batch. This preserves map->unmap / write->write ordering.
      if (buffered == 0u) {
        batch_from = j;
        batch_va_lo = UINT64_MAX;
        batch_va_hi = 0ull;
      } else if (exec_map_has_unmap(m, pages) ||
                 (m->pages > 0u && exec_map_overlaps_range(s, batch_from, j, batch_va_lo, batch_va_hi, m_lo, m_hi))) {
        map_run_flush_jobs(e, q, &jst, jobs, buffered);
        buffered = 0u;
        batch_from = j;
        batch_va_lo = UINT64_MAX;
        batch_va_hi = 0ull;
      }
      for (;;) {
        if (buffered == MAP_JOBS_CHUNK) {
          map_run_flush_jobs(e, q, &jst, jobs, buffered);
          buffered = 0u;
          batch_from = j;
          batch_va_lo = UINT64_MAX;
          batch_va_hi = 0ull;
        }
        const uint32_t room = MAP_JOBS_CHUNK - buffered;
        const uint32_t n = e->c.mapped(e->c.ctx, m->va, pages, m->pages, jobs + buffered, room);
        const uint32_t got = n > room ? room : n;
        if (got) {
          note_kept_jobs(XN_CONV_MAP, jobs + buffered, got);
          buffered += got;
          __atomic_add_fetch(&e->n.converts, got, __ATOMIC_RELAXED);
        }
        if (n <= room) break;
      }
      if (m->pages > 0u) {
        if (m_lo < batch_va_lo) batch_va_lo = m_lo;
        if (m_hi > batch_va_hi) batch_va_hi = m_hi;
      }
      continue;
    }
    for (uint32_t n = MAP_JOBS_CHUNK + 1u; e->c.mapped && n > MAP_JOBS_CHUNK;) {
      n = e->c.mapped(e->c.ctx, m->va, pages, m->pages, jobs, MAP_JOBS_CHUNK);
      if (n) {
        uint32_t cnt = n > MAP_JOBS_CHUNK ? MAP_JOBS_CHUNK : n;
        note_kept_jobs(XN_CONV_MAP, jobs, cnt);
        if (xnrecOn()) { xnrecCopies(0, XNREC_R_MAP, 0xff, jobs, cnt); rec_njobs += cnt; }
        if (__builtin_expect(__atomic_load_n(&e->map_tap.fn, __ATOMIC_ACQUIRE) != NULL, 0)) {
          pthread_mutex_lock(&e->lock);
          ExecMapConvertTapFn tfn = __atomic_load_n(&e->map_tap.fn, __ATOMIC_RELAXED);
          void *tctx = e->map_tap.ctx;
          if (tfn) { e->map_tap.active_gen = ++e->map_tap.gen; e->map_tap.active = 1; }
          pthread_mutex_unlock(&e->lock);
          if (tfn) {
            tfn(tctx, q, number, from, to, jobs, cnt);
            pthread_mutex_lock(&e->lock);
            e->map_tap.active = 0;
            pthread_cond_broadcast(&e->moved);
            pthread_mutex_unlock(&e->lock);
          }
        }
        map_run_flush_jobs(e, q, &jst, jobs, cnt);
      }
      __atomic_add_fetch(&e->n.converts, n > MAP_JOBS_CHUNK ? MAP_JOBS_CHUNK : n, __ATOMIC_RELAXED);
    }
    if (xnrecOn()) {
      XnrecMapEdit r = {m->va, ticket, number, m->pages, m->pages ? pages[0] : 0xffffffffu, q, rec_njobs};
      xnrecEmit(XNREC_MAP_EDIT, &r, sizeof r);
      if (xnrecPaOn()) xnrecMapEditPages(m->va, ticket, number, q, pages, m->pages);
    }
  }
  if (buffered > 0u) {
    map_run_flush_jobs(e, q, &jst, jobs, buffered);
  }
  narrow = jst.narrow;
  const int ran_jobs = jst.ran_jobs;
  const int jobs_ok = jst.jobs_ok;
  const int jnarrow = jst.jnarrow;
  // Publish map_run conversion jobs to pub_sync even when barrier==0 (e.g. all edits were EDIT_NOOP).
  if (ran_jobs && *open) e->open_pub_global = 1;
  if (!ran_jobs && *open) P2_INC(e, map_empty);
  if (!jobs_ok) {
    if (*open) {
      uint64_t ct = 0;
      (void)commit_ex(e, q, NULL, 0, 0, 0, NULL, NULL, &ct, 0);
      if (out_ticket && ct > *out_ticket) *out_ticket = ct;
      *open = 0;
    }
    return 0;
  }
  // A narrowed title-queue edit ticket commits now: no later op of the stream may join it (and inherit its narrowed wait). range_fence
  // begins their ticket afresh (compute_submit_req_ex with the stream's need_all_sync). A run whose jobs split already holds an all-HW
  // ticket (narrow == 0) may be joined. A narrowed jobs ticket (jnarrow) is no all-HW ticket either: it commits now on every queue.
  if (((narrow && q < MAPS) || jnarrow) && *open && !(__atomic_load_n(&e->up_neg, __ATOMIC_RELAXED) & EXEC_UP_NEG_P2_TQ_OPEN)) {
    // A FRESH narrowed title-queue edit ticket that is still the empty edit ticket (narrow: no conversion job split it; so no jobs ran,
    // no jobs ticket committed) stays open for range_fence's next segment. Its wait, compute_submit_req(q, 0, 0) at map time, is that
    // segment's own compute_submit_req_ex(q, 0, 0, 0) (join_ok: HW0, no all-HW join, no AS op): nothing but this edit ticket (same-HW
    // FIFO) commits in between, so the joined ops inherit nothing weaker, and one HW0 ticket is saved. LIVE narrowing stays committed
    // alone.
    const int join = join_ok && kind == MAP_NARROW_FRESH && narrow && q < MAPS && !jnarrow &&
                     !jst.jobs_ticket_committed && !ran_jobs &&
                     !e->open_used_map_q && !(e->mem && memHasPendingDecoupleOps(e->mem));
    if (join) {
      __atomic_add_fetch(&e->map_tq_joined, 1ull, __ATOMIC_RELAXED);
      return 1;   // *open stays 1: range_fence encodes the next segment into it and always commits it before returning
    }
    uint64_t ct = 0;
    const int sub = commit_ex(e, q, NULL, 0, 0, 1, NULL, NULL, &ct, 0);
    if (out_ticket && ct > *out_ticket) *out_ticket = ct;
    *open = 0;
    if (!sub) return 0;
  }
  return 1;
}
static int map_run(Exec *e, uint32_t q, uint64_t number, const ExecStream *s, uint32_t from, uint32_t to, int *open, uint64_t *out_ticket, int staged, uint64_t fence_id, int *out_deferred, int join_ok) {
  XN_EX_SCOPE(XN_EX_MAPS);
  if (out_deferred) *out_deferred = 0;
  int acquired = 0;
  if (!staged && e->c.map_acquire && fence_id) {
    if (!map_acquire_stream_range(e, fence_id, s, from, to)) {
      if (out_deferred) {
        // Fence stays armed on fence_id so no new slot.busy holders pile on while the existing holder drains.
        *out_deferred = 1;
        return 0;
      }
      // Non-deferrable caller (stop/capture): release the fence so we don't leak it.
      if (e->c.map_release) e->c.map_release(e->c.ctx, fence_id);
    } else {
      acquired = 1;
    }
  }
  const int ok = map_run_inner(e, q, number, s, from, to, open, out_ticket, staged, join_ok);
  if (acquired && e->c.map_release) e->c.map_release(e->c.ctx, fence_id);
  return ok;
}
static void consume_queue_barrier(Exec *e, uint32_t q) {
  if (q >= QUEUES || !e->queue[q].need_sync_barrier) return;
  e->queue[q].need_sync_barrier = 0;
  if (e->dev.queue_barrier) e->dev.queue_barrier(e->dev.self);
}
// run_batched's pre-encode SUBMIT scan, one op at a time (read-only). Returns 1 at the first EXEC_OP_MAP (has_map; the scan stops there,
// so later ops are never counted), else 0.
typedef struct { int has_map; uint32_t clocks; } SubmitScan;
static int submit_scan_op(const ExecStream *s, uint32_t k, SubmitScan *sc) {
  if (s->ops[k].op == EXEC_OP_MAP) { sc->has_map = 1; return 1; }
  if (s->ops[k].op == EXEC_OP_LABEL && s->labels[s->ops[k].at].clock) sc->clocks++;
  return 0;
}
static int range_fence(Exec *e, uint32_t q, uint32_t hw, int need_all_sync, const ExecStream *s, uint32_t from, uint32_t to, uint32_t encoders, uint64_t number, uint64_t *out_ticket,
                      uint64_t fence_id, uint32_t *out_defer_op, uint32_t *out_defer_end);
static int range(Exec *e, uint32_t q, uint32_t hw, int need_all_sync, const ExecStream *s, uint32_t from, uint32_t to, uint32_t encoders, uint64_t number, uint64_t *out_ticket) { // ops [from, to) as tickets
  return range_fence(e, q, hw, need_all_sync, s, from, to, encoders, number, out_ticket, 0, NULL, NULL);
}
static int range_fence(Exec *e, uint32_t q, uint32_t hw, int need_all_sync, const ExecStream *s, uint32_t from, uint32_t to, uint32_t encoders, uint64_t number, uint64_t *out_ticket,
                      uint64_t fence_id, uint32_t *out_defer_op, uint32_t *out_defer_end) {
  int open = 0;
  uint64_t last_t = out_ticket ? *out_ticket : 0;
  for (uint32_t i = from; i < to;) {
    uint32_t k = i;
    int seg_has_rt = 0;
    while (k < to && s->ops[k].op != EXEC_OP_MAP) {
      if (s->ops[k].op == EXEC_OP_BUILD_AS || s->ops[k].op == EXEC_OP_COPY_AS) seg_has_rt = 1;
      k++;
    }
    if (k > i) {
      if (!open) {
        uint32_t eff_hw = (e->committed == 0) ? 0 : hw;
        HwSync req = compute_submit_req_ex(e, q, eff_hw, need_all_sync, seg_has_rt);
        if (!(open = begin(e, eff_hw, &req))) { if (out_ticket && last_t > *out_ticket) *out_ticket = last_t; return 0; }
        if (need_all_sync) e->open_pub_global = 1;
      }
      if (seg_has_rt) e->open_rt = 1;
      consume_queue_barrier(e, q);
      dev_ops(e, s, encoders, i, k, q, number);
    }
    if (open) {
      uint64_t ct = 0;
      if (!commit_ex(e, q, s, i, k, 1, NULL, NULL, &ct, 0)) {
        if (ct > last_t) last_t = ct;
        if (out_ticket && last_t > *out_ticket) *out_ticket = last_t;
        open = 0;
        return 0;
      }
      if (ct > last_t) last_t = ct;
      open = 0;
    }
    if (k < to && s->ops[k].op == EXEC_OP_MAP) {
      uint32_t m_end = k + 1;
      while (m_end < to && (m_end - k) < 256u && s->ops[m_end].op == EXEC_OP_MAP) {
        const ExecMap *cur = &s->maps[s->ops[m_end].at];
        uint64_t c0 = cur->va, c1 = c0 + (uint64_t)cur->pages * 65536ull;
        int overlap = 0;
        for (uint32_t p = k; p < m_end; p++) {
          const ExecMap *prev = &s->maps[s->ops[p].at];
          uint64_t p0 = prev->va, p1 = p0 + (uint64_t)prev->pages * 65536ull;
          if (c0 < p1 && p0 < c1) { overlap = 1; break; }
        }
        if (overlap) break;
        m_end++;
      }
      // May this run's FRESH narrowed edit ticket stay open for the next segment [m_end, nx) (the ops up to the next MAP)? Only when that
      // segment would begin its own ticket with exactly the narrowed wait: a title queue on HW0 (e->committed: eff_hw is hw), no all-HW
      // join (need_all_sync), no AS op (rt_sync), and at least one op to join. The open ticket is then encoded into and committed by the
      // next iteration (k > i), or by the failure paths, before range_fence returns.
      int join_ok = 0;
      if (q < MAPS && hw == 0u && e->committed && m_end < to &&
          (!need_all_sync || (__atomic_load_n(&e->w22d_neg, __ATOMIC_RELAXED) & W22D_NEG_TQ_JOIN_ALL_SYNC))) {
        uint32_t nx = m_end;
        int nx_rt = 0;
        for (; nx < to && s->ops[nx].op != EXEC_OP_MAP; nx++)
          if (s->ops[nx].op == EXEC_OP_BUILD_AS || s->ops[nx].op == EXEC_OP_COPY_AS) { nx_rt = 1; break; }
        join_ok = !nx_rt && nx > m_end;
      }
      int deferred = 0;
      if (!map_run(e, q, number, s, k, m_end, &open, &last_t, 0, fence_id, out_defer_op ? &deferred : NULL, join_ok)) {
        if (out_ticket && last_t > *out_ticket) *out_ticket = last_t;
        if (deferred && out_defer_op) {
          *out_defer_op = k;
          if (out_defer_end) *out_defer_end = m_end;
          return -1;
        }
        return 0;
      }
      k = m_end;
    }
    i = k;
  }
  if (open) {
    uint64_t ct = 0;
    if (!commit_ex(e, q, NULL, 0, 0, 1, NULL, NULL, &ct, 0)) {
      if (ct > last_t) last_t = ct;
      if (out_ticket && last_t > *out_ticket) *out_ticket = last_t;
      return 0;
    }
    if (ct > last_t) last_t = ct;
  }
  if (out_ticket && last_t > *out_ticket) *out_ticket = last_t;
  return 1;
}
// Every title address of a stream, before anything of it is encoded: reserved, and whole in one window where it must be.
static int shown(Exec *e, uint64_t va, uint64_t bytes) { for (uint64_t n; bytes; va += n, bytes -= n) if (!memGpuAddr(e->mem, va, n = bytes < 1ull << 30 ? bytes : 1ull << 30)) return 0; return 1; }
static int addresses(Exec *e, const ExecStream *s, uint32_t op) {
  ExecOp o = s->ops[op];
  if (o.op == EXEC_OP_PASS) {
    const ExecPass *p = &s->passes[o.at];
    for (uint32_t k = p->first_draw; k < p->first_draw + p->draws; k++) { const ExecDraw *d = &s->draws[k]; if (d->flags & EXEC_DRAW_INDEXED && !memGpuAddr(e->mem, d->index_va, d->index_bytes)) return 0; if (d->flags & EXEC_DRAW_INDIRECT && !shown(e, d->args_va, 20)) return 0; }
    return 1;
  }
  if (o.op == EXEC_OP_DISPATCH) return !(s->dispatches[o.at].flags & EXEC_DRAW_INDIRECT) || shown(e, s->dispatches[o.at].args_va, 12);
  if (o.op == EXEC_OP_LABEL) return shown(e, s->labels[o.at].va, s->labels[o.at].bytes);
  if (o.op == EXEC_OP_RESOLVE) return shown(e, s->resolves[o.at].to_va, 8ull * s->resolves[o.at].count);
  if (o.op == EXEC_OP_CLEAR) return s->clears[o.at].texture || shown(e, s->clears[o.at].to_va, s->clears[o.at].bytes);
  if (o.op == EXEC_OP_COPY) {
    const ExecCopy *c = &s->copies[o.at]; int whole = c->kind == EXEC_COPY_TO_TEXTURE || c->kind == EXEC_COPY_FROM_TEXTURE; if (c->kind == EXEC_COPY_TEXTURE || c->kind == EXEC_COPY_BLIT || c->kind == EXEC_COPY_SCALE) return 1;
    return (c->kind == EXEC_COPY_FROM_TEXTURE || c->kind == EXEC_COPY_FILL || (whole ? memGpuAddr(e->mem, c->from_va, c->bytes) != 0 : shown(e, c->from_va, c->bytes))) && (c->kind == EXEC_COPY_TO_TEXTURE || (whole ? memGpuAddr(e->mem, c->to_va, c->bytes) != 0 : shown(e, c->to_va, c->bytes)));
  }
  if (o.op == EXEC_OP_MAP) {
    const ExecMap *m = &s->maps[o.at];
    g_xn_pool_view_mapping = 1;   // a mapping, no use of what is there
    const int ok = m->pages > 0 && !(m->va % MEM_PAGE) && shown(e, m->va, (uint64_t)m->pages * MEM_PAGE);
    g_xn_pool_view_mapping = 0;
    return ok;
  }
  return 1;
}
// Every stream admitted to exec.c must already have READY, live pipeline handles (the ExecuteCommandLists cold-PSO gate waits/fails
// before enqueue). Any unready (0) or dead/invalid pipeline handle here faults, even without EXEC_CHECK_FATAL.
static int stream_pipelines_ok(const ExecStream *s, uint32_t *out_op, int *out_dead, const char **out_why) {
  if (!s || !s->ops) return 1;
  for (uint32_t k = 0; k < s->nops; k++) {
    ExecOp o = s->ops[k];
    if (o.op == EXEC_OP_PASS && s->passes && o.at < s->npasses && s->draws) {
      const ExecPass *p = &s->passes[o.at];
      if (p->first_draw <= s->ndraws && p->draws <= s->ndraws - p->first_draw) {
        for (uint32_t j = 0; j < p->draws; j++) {
          ExecHandle ph = s->draws[p->first_draw + j].pipeline;
          if (!ph) { *out_op = k; *out_dead = 0; *out_why = "no pipeline"; return 0; }
          const ExecObject *po = execObject(ph);
          if (!po || po->kind != EXEC_PIPE_GRAPHICS) { *out_op = k; *out_dead = 1; *out_why = "dead pipeline, or not one for draws"; return 0; }
        }
      }
    } else if (o.op == EXEC_OP_DISPATCH && s->dispatches && o.at < s->ndispatches) {
      ExecHandle ph = s->dispatches[o.at].pipeline;
      if (!ph) { *out_op = k; *out_dead = 0; *out_why = "no pipeline"; return 0; }
      const ExecObject *po = execObject(ph);
      if (!po || po->kind != EXEC_PIPE_COMPUTE) { *out_op = k; *out_dead = 1; *out_why = "dead pipeline, or not one for dispatches"; return 0; }
    }
  }
  return 1;
}
static int label_fail_matches_wait(uint64_t lva, uint32_t lbytes, uint64_t lval, const Item *w) {
  if (!w || w->kind != WAIT_LABEL || !label_overlaps(lva, lbytes, w->va, w->word)) return 0;
  uint64_t lv = (lbytes == 4) ? (uint32_t)lval : lval;
  if (w->va == lva && w->word <= lbytes) {
    uint64_t cmp_v = (w->word == 4) ? (uint32_t)lv : lv;
    return pred_ok(cmp_v, w->mask, w->cmp, w->at_least);
  }
  if (lbytes == 8 && w->word == 4 && w->va == lva + 4) {
    return pred_ok((uint32_t)(lv >> 32), w->mask, w->cmp, w->at_least);
  }
  if (lbytes == 4 && w->word == 8 && (lva == w->va || lva == w->va + 4)) {
    uint32_t shift = (lva == w->va) ? 0u : 32u;
    uint32_t other_shift = 32u - shift;
    uint32_t hmask = (uint32_t)(w->mask >> shift);
    if (!hmask) return 0;
    uint32_t omask = (uint32_t)(w->mask >> other_shift);
    uint32_t wm = (uint32_t)lv & hmask;
    uint64_t m_min = (uint64_t)wm << shift;
    uint64_t m_max = m_min | ((uint64_t)omask << other_shift);
    switch (w->cmp) {
    case EXEC_CMP_EQ:
      return ((w->at_least & ~w->mask) == 0ull) && (wm == ((uint32_t)(w->at_least >> shift) & hmask));
    case EXEC_CMP_GE:
      return m_max >= w->at_least;
    case EXEC_CMP_GT:
      return m_max > w->at_least;
    case EXEC_CMP_NE:
      return m_min != w->at_least || m_max != w->at_least;
    }
    return 0;
  }
  return 1;
}
static int label_is_inflight_clock_locked(const Exec *e, const Label *l, int require_8b) {
  return l && l->clock && l->ticket > e->ended && (!require_8b || l->bytes == 8u);
}
static int has_inflight_clock_writer_locked(Exec *e, const Item *w) {
  if (!w) return 0;
  if (label_is_inflight_clock_locked(e, *label(e, w->va), 0)) return 1;
  if (w->word == 8u && label_is_inflight_clock_locked(e, *label(e, w->va + 4u), 0)) return 1;
  if (w->va >= 4u && label_is_inflight_clock_locked(e, *label(e, w->va - 4u), 1)) return 1;
  return 0;
}
static void fail_label_locked(Exec *e, const ExecLabel *l) {
  if (!l || l->clock || (l->bytes != 4 && l->bytes != 8)) return;
  uint64_t lval = (l->bytes == 4) ? (uint32_t)l->value : l->value;
  label_add_fail_locked(e, l->va, lval, l->bytes);
  for (uint32_t qq = 0; qq < QUEUES; qq++) {
    for (Item *w = e->queue[qq].head; w; w = w->next) {
      if (w->kind == WAIT_LABEL && !w->met && !w->pulsed && !w->failed &&
          !has_inflight_clock_writer_locked(e, w) &&
          label_fail_matches_wait(l->va, l->bytes, lval, w)) {
        w->failed = 1;
        poke(e);
      }
    }
  }
}
static void fail_stream_labels_locked(Exec *e, const ExecStream *s) {
  if (!s || !s->ops || !s->labels) return;
  for (uint32_t k = 0; k < s->nops; k++) {
    if (s->ops[k].op != EXEC_OP_LABEL) continue;
    uint32_t at = s->ops[k].at;
    if (at >= s->nlabels) continue;
    fail_label_locked(e, &s->labels[at]);
  }
}
static void clear_queue_failed_locked(Exec *e, uint32_t q) {
  if (q <= MAINT) {
    e->queue[q].producer_failed = 0;
    e->queue[q].dep_failed = 0;
    e->queue[q].dep_signaled = 0;
  }
}
static void conv_h_dsts(Exec *e, const Item *i, int clear);
static void mark_convert_failed_locked(Exec *e, const Item *i) {
  if (!i) return;
  if (i->conv_scope == CONV_SCOPE_BACKGROUND) return;
  if (i->queue < MAPS) {
    e->queue[i->queue].producer_failed = 1;
    e->queue[i->queue].dep_failed = 1;
    e->queue[i->queue].dep_signaled = 0;
  } else if (i->queue == MAINT && i->maint_seq) {
    if (i->conv_scope != CONV_SCOPE_BACKGROUND) {
      // Attribute to every title SUBMIT whose put-order window covers maint_seq. Collapse any prior unclaimed entry (>
      // max(maint_title_put_seq, maint_batch_hi)) into the latest seq so the array stays strictly bounded by (queued_title_submits + 1)
      // even under infinite failures.
      uint64_t claimed = e->maint_batch_hi > e->maint_title_put_seq ? e->maint_batch_hi : e->maint_title_put_seq;
      if (i->maint_seq > claimed) {
        (void)maint_seq_take_range_locked(e->maint_upload_fails, &e->nmaint_upload_fails, claimed, UINT64_MAX);
      }
      maint_seq_push_locked(&e->maint_upload_fails, &e->nmaint_upload_fails, &e->cap_maint_upload_fails, i->maint_seq);
      maint_upload_fails_prune_locked(e);
    }
    if (i->conv_scope == CONV_SCOPE_MAINT_FENCE) {
      maint_seq_push_locked(&e->maint_sig_fails, &e->nmaint_sig_fails, &e->cap_maint_sig_fails, i->maint_seq);
    } else if (i->conv_scope == CONV_SCOPE_OWNED) {
      maint_seq_push_locked(&e->maint_owned_fails, &e->nmaint_owned_fails, &e->cap_maint_owned_fails, i->maint_seq);
    }
  }
}
// Read-only check inside this submit's window (so sibling submits in the same shared sync_tex_all run all see the failure), then prune
// entries unreachable by remaining submits.
static int take_maint_fail_for_submit_locked(Exec *e, const Item *i) {
  if (i->queue >= MAPS || i->need_maint_seq <= i->maint_lo) return 0;
  int failed = maint_seq_has_range_locked(e->maint_upload_fails, e->nmaint_upload_fails, i->maint_lo, i->need_maint_seq);
  maint_upload_fails_prune_locked(e);
  return failed;
}
// MAINT SIGNAL failure attribution. Returns 1 if the fence must fail. Stale (reset) signals discard their owned failures without failing
// anything and never consume unowned failures.
static int take_maint_fail_for_signal_locked(Exec *e, const Item *i, int stale) {
  if (i->owned_sig) {
    uint32_t n = i->own_hi ? maint_seq_take_range_locked(e->maint_owned_fails, &e->nmaint_owned_fails, i->own_lo - 1, i->own_hi) : 0;
    return !stale && n > 0;
  }
  if (stale) return 0;
  return maint_seq_take_oldest_le_locked(e->maint_sig_fails, &e->nmaint_sig_fails, i->need_maint_seq);
}
static int consume_dep_failed_for_submit_locked(Exec *e, uint32_t q) {
  if (q >= QUEUES || !e->queue[q].dep_failed) return 0;
  if (e->queue[q].dep_signaled) {
    // Prior failed dependency already signaled out; this new SUBMIT starts a fresh producer epoch.
    e->queue[q].dep_failed = 0;
    e->queue[q].dep_signaled = 0;
    return 0;
  }
  return 1;
}
static void mark_queue_stream_failed_ex(Exec *e, uint32_t q, ExecStream *s, uint64_t ticket) {
  pthread_mutex_lock(&e->lock);
  if (q < QUEUES) e->queue[q].producer_failed = 1;
  fail_stream_labels_locked(e, s);
  e->last_stream_failed = 1;
  pthread_mutex_unlock(&e->lock);
  call_stream_done(s, 0, ticket);
  pthread_mutex_lock(&e->lock);
  e->last_stream_failed = 0;
  pthread_mutex_unlock(&e->lock);
}
static void mark_queue_stream_failed(Exec *e, uint32_t q, ExecStream *s) {
  mark_queue_stream_failed_ex(e, q, s, 0);
}
// A staged view-row publication rewrites live descriptor rows that in-flight work on any HW queue may read through a bindless index, so
// its micro-ticket joins every HW queue (and publishes globally). Counted, with whether another HW queue had a ticket in flight (the join
// really waited). Exec thread.
static void p2_note_staged_join(Exec *e) {
  int busy = 0;
  pthread_mutex_lock(&e->lock);
  for (uint64_t t = e->ended + 1; t <= e->committed && !busy; t++) {
    uint8_t h = e->tk_hw[t % EXEC_FLIGHT];
    if (e->state[t % EXEC_FLIGHT] == 1 && h > 1u) busy = 1;
  }
  pthread_mutex_unlock(&e->lock);
  P2_INC(e, staged_joins);
  if (busy) P2_INC(e, staged_joins_busy);
  if (__builtin_expect(e->wsrc_on, 0))
    for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) if (e->req_src[h]) e->req_src[h] |= EXEC_WS_STAGED;
}
static void stream(Exec *e, Item *i) {
  ExecStream *s = i->stream; ExecRefusal bad[4]; int dead = 0;
  pthread_mutex_lock(&e->lock);
  int maint_bad = i->maint_upload_failed || take_maint_fail_for_submit_locked(e, i);
  int dep_bad = consume_dep_failed_for_submit_locked(e, i->queue) || maint_bad;
  pthread_mutex_unlock(&e->lock);
  if (dep_bad) {
    __atomic_add_fetch(&e->faults.dep_invalidated, 1ull, __ATOMIC_RELAXED);
    mark_queue_stream_failed(e, i->queue, s);
    return;
  }
  uint32_t pop = 0; int pdead = 0; const char *pwhy = NULL;
  if (!stream_pipelines_ok(s, &pop, &pdead, &pwhy)) {
    execFault(e, pdead ? "dead-handle" : "refused-stream", "queue %u submission %llu: op %u: %s", i->queue, (unsigned long long)i->number, pop, pwhy);
    mark_queue_stream_failed(e, i->queue, s);
    return;
  }
  uint32_t n = execCheckAll(s, bad, 4, 1, &dead);
  if (n) {
    // Refused streams are always reported through execFault, never dropped with only a log line.
    execFault(e, dead ? "dead-handle" : "refused-stream", "queue %u submission %llu: %u ops, the first %u: %s", i->queue, (unsigned long long)i->number, n, bad[0].op, bad[0].what);
    mark_queue_stream_failed(e, i->queue, s);
    return;
  }
  for (uint32_t k = 0; k < s->nops; k++) if (!addresses(e, s, k)) {
    execFault(e, "refused-stream", "queue %u submission %llu: op %u: an address that is not reserved", i->queue, (unsigned long long)i->number, k);
    mark_queue_stream_failed(e, i->queue, s);
    return;
  }
  int no_merge = __atomic_load_n(&e->max_barriers, __ATOMIC_ACQUIRE);
  uint32_t encoders = execPlanWithFlags(s, e->plan, e->plan_room, no_merge);
  if (encoders > e->plan_room) { free(e->plan); e->plan = malloc((e->plan_room = encoders * 2) * sizeof *e->plan); if (!e->plan) abort(); execPlanWithFlags(s, e->plan, e->plan_room, no_merge); }
  pthread_mutex_lock(&e->lock); int stop = e->stop.armed && e->stop.queue == i->queue && e->stop.submission == i->number; uint32_t at = stop ? e->stop.op : 0; pthread_mutex_unlock(&e->lock);
  int has_map = 0; for (uint32_t k = 0; k < s->nops; k++) if (s->ops[k].op == EXEC_OP_MAP) { has_map = 1; break; }
  if (e->n_hw > 1u && e->dev.has_ready_staged_views && e->dev.flush_staged_views &&
      e->dev.has_ready_staged_views(e->dev.self) && !dead_load(e) && !submit_halted_load(e)) {
    HwSync sreq = compute_all_hw_req_at(e, EXEC_ALL_SITE_STAGED, 0);
    p2_note_staged_join(e);
    if (begin(e, 0, &sreq)) {
      e->dev.flush_staged_views(e->dev.self);
      e->open_pub_global = 1;
      commit(e, MAINT, NULL, 0, 0);
    }
  }
  int need_all_sync = 0;
  uint32_t hw = choose_hw(e, i->queue, s, has_map, stop, &need_all_sync);
  uint64_t last_t = 0;
  if (stop) { if (at > s->nops) at = s->nops; if (!range(e, i->queue, 0, need_all_sync, s, 0, at, encoders, i->number, &last_t)) { mark_queue_stream_failed_ex(e, i->queue, s, last_t); return; } hold(e); }
  if (__atomic_load_n(&e->dead, __ATOMIC_ACQUIRE) || !range(e, i->queue, hw, need_all_sync, s, at, s->nops, encoders, i->number, &last_t)) { mark_queue_stream_failed_ex(e, i->queue, s, last_t); return; }
  if (i->sum != sum(s)) { execFault(e, "stream-touched", "queue %u submission %llu", i->queue, (unsigned long long)i->number); mark_queue_stream_failed_ex(e, i->queue, s, last_t); return; }
  pthread_mutex_lock(&e->lock); clear_queue_failed_locked(e, i->queue); pthread_mutex_unlock(&e->lock);
  call_stream_done(s, 1, last_t);
}
static void wait_ended(Exec *e) { pthread_mutex_lock(&e->lock); while (!dead_load(e) && (e->ended < e->committed || e->finishing)) pthread_cond_wait(&e->moved, &e->lock); pthread_mutex_unlock(&e->lock); }
static void wait_label_sync_locked(Exec *e, Queue *q, const Item *i) {
  uint64_t wt = i->pulsed ? i->pulse_ticket : 0;
  if (i->pulsed) hwsync_merge(&q->sync, &i->pulse_sync);
  Label *l = *label(e, i->va);
  if (l) {
    if (l->ticket > wt) wt = l->ticket;
    if (l->ticket > e->ended) hwsync_merge(&q->sync, &l->sync);
  }
  if (!i->pulsed && (!l || l->ticket <= e->ended)) {
    // The value was found in memory with no in-flight EXEC_OP_LABEL writer known. Fall back only on in-flight tickets that can write
    // guest memory (any guest shader tk_shd, any raw memory write tk_rw, any label write tk_lbl, any to_title export/writeback in
    // conv_vas, or page-edit barrier), not pure-upload hw2 and texture-only tickets.
    P2_INC(e, label_fallback);
    HwSync want = {0};
    int fb_all = 0;
    for (uint64_t t = e->ended + 1; t <= e->committed && !fb_all; t++) {
      const uint32_t s_ = (uint32_t)(t % EXEC_FLIGHT);
      if (e->state[s_] != 1) continue;
      const uint8_t h = e->tk_hw[s_];
      if (!h) { fb_all = 1; break; }
      if (e->tk_shd[s_] || e->tk_rw_n[s_] || e->tk_lbl_n[s_]) {
        hwsync_set(&want, h - 1u, t);
      }
    }
    for (uint32_t c = 0; c < e->nconv_vas && !fb_all; c++) {
      const ExecConvVa *cv = &e->conv_vas[c];
      if (!cv->to_title) continue;
      if (cv->ticket == UINT64_MAX) continue; // open uncommitted batch: not yet on GPU
      if (cv->ticket > e->ended && cv->ticket <= e->committed && e->state[cv->ticket % EXEC_FLIGHT] == 1) {
        const uint8_t h = e->tk_hw[cv->ticket % EXEC_FLIGHT];
        if (!h) { fb_all = 1; break; }
        hwsync_set(&want, h - 1u, cv->ticket);
      }
    }
    if (e->edit_sync_ticket > e->ended) hwsync_set(&want, 0, e->edit_sync_ticket);
    if (fb_all) want = e->hw_committed;
    for (uint32_t h = 0; h < e->n_hw; h++)
      if (want.ev[h] > e->ended) {
        if (want.ev[h] > q->sync.ev[h]) P2_INC(e, label_fallback_hw);
        hwsync_set(&q->sync, h, want.ev[h]);
      }
  }
  if (wt > q->ticket) q->ticket = wt;
  q->need_sync_barrier = 1;
}
static void wait_fence_sync_locked(Queue *q, const Item *i) {
  int cpu_sat = (__atomic_load_n(i->fence->cell, __ATOMIC_ACQUIRE) >= i->value) &&
                (i->fence->pending || i->fence->committed < i->value);
  if (!cpu_sat) {
    if (i->fence->ticket > q->ticket) q->ticket = i->fence->ticket;
    hwsync_merge(&q->sync, &i->fence->sync);
    q->need_sync_barrier = 1;
  }
}
static void rec_item_run(const Exec *e, const Item *i) {
  XnrecItemRun r = {i->arrival, e->committed};
  xnrecEmit(XNREC_ITEM_RUN, &r, sizeof r);
  xnrecTicketNoteItem(i->arrival);   // TICKET_ITEMS at this thread's next commit
}
// The ITEM_RUN tap: the exec runs this item.
static void item_run_tap(Exec *e, const Item *i) {
  if (xnrecOn()) rec_item_run(e, i);
  if (__builtin_expect(e->test_item_run != NULL, 0)) e->test_item_run(e->test_item_run_ctx, i->queue, i->arrival);
}
static void run(Exec *e, Item *i, uint64_t pending) {
  __attribute__((cleanup(item_submit_guard_end))) ItemSubmitGuard sub_guard = {e, e->cur_item_submit_ns};
  e->cur_item_submit_ns = i->submit_ns;
  e->at_arrival = i->arrival;
  item_run_tap(e, i);
  Queue *q = &e->queue[i->queue];
  switch (i->kind) {
  case SUBMIT: stream(e, i); break;
  case SIGNAL: {
    Note *wake = NULL, **wake_tail = &wake;
    int q_failed = 0, stale = 0;
    pthread_mutex_lock(&e->lock);
    if (i->queue == MAINT) {
      stale = (i->reset_seq != i->fence->reset_seq);
      if (take_maint_fail_for_signal_locked(e, i, stale)) {
        q_failed = 1;
        fail_fence_locked(e, i->fence, i->value, i->reset_seq, 0, &wake_tail);
      }
    } else if (q->producer_failed || q->dep_failed) {
      q_failed = 1;
      if (q->dep_failed) q->dep_signaled = 1;
      fail_fence_locked(e, i->fence, i->value, i->reset_seq, 0, &wake_tail);
    }
    pthread_mutex_unlock(&e->lock);
    if (stale) break;
    if (q_failed) {
      run_failed_notes(wake);
      break;
    }
    due(e, (Due){.ticket = q->ticket, .value = i->value, .cpu_seq = i->cpu_seq, .reset_seq = i->reset_seq, .fence = i->fence, .queue = i->queue});
    break;
  }
  case WAIT:
    if (!i->failed) { pthread_mutex_lock(&e->lock); wait_fence_sync_locked(q, i); pthread_mutex_unlock(&e->lock); }
    break; // what comes behind it in the queue is behind that work too, a signal included
  case WAIT_LABEL:
    if (!i->failed) {
      pthread_mutex_lock(&e->lock);
      wait_label_sync_locked(e, q, i);
      pthread_mutex_unlock(&e->lock);
    }
    break;
  case PRESENT: {
    pthread_mutex_lock(&e->lock);
    int p_bad = (i->queue < QUEUES && (e->queue[i->queue].producer_failed || e->queue[i->queue].dep_failed));
    pthread_mutex_unlock(&e->lock);
    if (p_bad) { __atomic_add_fetch(&e->faults.dep_invalidated, 1ull, __ATOMIC_RELAXED); break; }
    uint32_t s = 0; ExecObject *o = execObject(i->image);
    if (!o) {
      pthread_mutex_lock(&e->lock); if (i->queue < QUEUES) e->queue[i->queue].producer_failed = 1; pthread_mutex_unlock(&e->lock);
      execFault(e, "dead-handle", "present of %u", i->image); break;
    }
    if (e->c.layer) {
      pthread_mutex_lock(&e->lock); while (e->shown_busy >> s & 1) s++; e->shown_busy |= 1u << s; pthread_mutex_unlock(&e->lock);
      HwSync req = compute_submit_req(e, i->queue, 0, 0);
      if (!begin(e, 0, &req)) {
        pthread_mutex_lock(&e->lock); e->shown_busy &= ~(1u << s); if (i->queue < QUEUES) e->queue[i->queue].producer_failed = 1; pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock);
        break;
      }
      consume_queue_barrier(e, i->queue);
      int pok = e->dev.present(e->dev.self, i->image, i->src, i->interval, i->token, s);
      commit(e, i->queue, NULL, 0, 0);
      if (!pok) {
        pthread_mutex_lock(&e->lock); e->shown_busy &= ~(1u << s); if (i->queue < QUEUES) e->queue[i->queue].producer_failed = 1; pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock);
        break;
      }
    }
    due(e, (Due){.ticket = q->ticket, .token = i->token, .queue = i->queue, .slot = s, .show = e->c.layer != NULL}); break;
  }
  case PRESENT2: break;
  case CONVERT: {
    // Explicit conversion home: either title queue i->queue (< MAPS, FIFO with causing submission)
    // or MAINT (16, maintenance / DirectStorage / sync readback). t_jobs() emits full entry barriers itself.
    pthread_mutex_lock(&e->lock);
    int conv_dep_bad = (i->queue < MAPS && consume_dep_failed_for_submit_locked(e, i->queue)) ? 1 : 0;
    if (conv_dep_bad) {
      mark_convert_failed_locked(e, i);
      int dropped_va = conv_vas_drop_tag_locked(e, i->conv_tag);
      if (dropped_va) notify_va_progress_locked(e);
    }
    pthread_mutex_unlock(&e->lock);
    if (conv_dep_bad) {
      if (i->queue == MAINT) unqueue_uploads(i->jobs, i->n);
      __atomic_add_fetch(&e->faults.dep_invalidated, 1ull, __ATOMIC_RELAXED);
      if (i->on_commit) { i->on_commit(i->on_commit_ctx, 0); i->on_commit = NULL; }
      if (i->done) { pthread_mutex_lock(&e->lock); *i->done = ~0ull; pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock); }
      conv_h_dsts(e, i, 1);
      break;
    }
    HwSync req = compute_all_hw_req_at(e, EXEC_ALL_SITE_MAINT_UP, UP_SUB_NONE);
    int ok = begin(e, 0, &req);
    uint64_t last_t = 0ull;
    int jok = 0;
    if (ok) {
      g_exec_jobs_src = i->queued_by;
      conv_h_dsts(e, i, 0);
      jok = dev_jobs(e, i->jobs, i->n, i->arrival);
      if (jok && e->dev.encode_failed && e->dev.encode_failed(e->dev.self)) jok = 0;
      g_exec_jobs_src = NULL;
      conv_h_dsts(e, i, 1);
      if (i->queue == MAINT) {
        unqueue_uploads(i->jobs, i->n);
        if (ok && e->dev.flush_staged_views) e->dev.flush_staged_views(e->dev.self);
      }
      if (jok && (dead_load(e) || submit_halted_load(e))) jok = 0;
      if (jok) __atomic_add_fetch(&e->n.converts, i->n, __ATOMIC_RELAXED);
      if (ok) {
        uint64_t ct = 0;
        ExecConvertCommitFn oc = i->on_commit; void *octx = i->on_commit_ctx;
        i->on_commit = NULL;
        // Pass conv_tag directly when no prior split segment exists; when last_t > 0, keep VA pinned across
        // commit_ex and stamp/prune with max(sub ? ct : 0, last_t) under e->lock immediately after.
        uint64_t pass_tag = last_t ? 0 : i->conv_tag;
        int sub = commit_ex(e, i->queue, NULL, 0, 0, jok, oc, octx, &ct, pass_tag);
        if (sub && ct > last_t) last_t = ct;
        if (!sub || !jok || !pass_tag) {
          pthread_mutex_lock(&e->lock);
          if (!sub || !jok) mark_convert_failed_locked(e, i);
          if (!pass_tag) {
            conv_vas_stamp_tag_locked(e, i->conv_tag, last_t);
            if (conv_vas_prune_locked(e, e->ended)) notify_va_progress_locked(e);
          }
          pthread_mutex_unlock(&e->lock);
        }
      } else {
        pthread_mutex_lock(&e->lock);
        mark_convert_failed_locked(e, i);
        int dropped_va = 0;
        if (last_t) {
          conv_vas_stamp_tag_locked(e, i->conv_tag, last_t);
          dropped_va = conv_vas_prune_locked(e, e->ended);
        } else {
          dropped_va = conv_vas_drop_tag_locked(e, i->conv_tag);
        }
        if (dropped_va) notify_va_progress_locked(e);
        pthread_mutex_unlock(&e->lock);
      }
    } else {
      pthread_mutex_lock(&e->lock);
      mark_convert_failed_locked(e, i);
      int dropped_va = conv_vas_drop_tag_locked(e, i->conv_tag);
      if (dropped_va) notify_va_progress_locked(e);
      pthread_mutex_unlock(&e->lock);
      conv_h_dsts(e, i, 1);
      if (i->queue == MAINT) unqueue_uploads(i->jobs, i->n);
    }
    if (i->on_commit) { i->on_commit(i->on_commit_ctx, 0); i->on_commit = NULL; }
    if (i->done) {
      pthread_mutex_lock(&e->lock);
      // Always wait for last_t (even on partial scoped failure) so any valid sibling to_title writeback finishes on GPU.
      *i->done = last_t ? last_t : ~0ull;
      pthread_cond_broadcast(&e->moved);
      pthread_mutex_unlock(&e->lock);
    }
    break;
  }
  case READ: {
    ExecObject *o = execObject(i->texture);
    HwSync req = compute_all_hw_req_at(e, EXEC_ALL_SITE_OTHER, EXEC_ALL_OTHER_READ);
    int ok = o && o->kind == EXEC_TEXTURE && begin(e, 0, &req);
    if (ok) {
      ok = (i->plane && e->dev.read_plane)
             ? e->dev.read_plane(e->dev.self, i->texture, i->level, i->slice, i->plane, i->region, i->bytes)
             : e->dev.read(e->dev.self, i->texture, i->level, i->slice, i->region, i->bytes);
      commit(e, MAINT, NULL, 0, 0); wait_ended(e);
      if (ok && !__atomic_load_n(&e->dead, __ATOMIC_ACQUIRE)) e->dev.read_out(e->dev.self, i->out, i->bytes);
    }
    pthread_mutex_lock(&e->lock); *i->answer = ok && !dead_load(e) ? 1 : -1; pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock); break;
  }
  case FAIL_PRODUCER:
    pthread_mutex_lock(&e->lock);
    if (i->queue < QUEUES) e->queue[i->queue].producer_failed = 1;
    for (uint32_t k = 0; k < i->nfail_labels; k++) fail_label_locked(e, &i->fail_labels[k]);
    pthread_mutex_unlock(&e->lock);
    free(i->fail_labels);
    i->fail_labels = NULL;
    break;
  case RESET_QUEUE:
    pthread_mutex_lock(&e->lock);
    clear_queue_failed_locked(e, i->queue);
    pthread_mutex_unlock(&e->lock);
    break;
  }
  if (i->kind == CONVERT) free(i->jobs);
  free(i);
  pthread_mutex_lock(&e->lock); __atomic_store_n(&e->running_arrival, pending, __ATOMIC_RELEASE);
  const int post_now = resolve_deferred(e, XN_TK_WALK_ITEM);
  pthread_mutex_unlock(&e->lock);
  if (post_now) e->dev.post(e->dev.self);
}
// exec's thread: what is next. The earliest arrival among the heads that nothing holds.
static int held(Exec *e, Item *i) {
  if (i->kind == WAIT) {
    if (i->failed) return 0;
    if (i->reset_seq == i->fence->reset_seq && fence_span_failed_locked(i->fence, i->value)) return 0; // failed producer: unblock to propagate error
    uint64_t v = __atomic_load_n(i->fence->cell, __ATOMIC_ACQUIRE);
    if (i->fence->pending && i->fence->committed > v) v = i->fence->committed;
    if (v >= i->value) return 0;
    return 1;
  }
  if (i->kind == WAIT_LABEL) return !i->met && !i->failed;
  if (i->kind == PRESENT && e->c.layer) return e->shown_busy == (1u << EXEC_PRESENTS) - 1;
  return 0;
}
// See exec_dev.h. When unsure, not ready: a fence-held item that arrived <= A blocks the epoch (it may yet run and read the VA), as does
// one being encoded (running_arrival: lowered at dequeue, kept while its batch is open) or one already encoded into the open, uncommitted
// ticket (rb_open_lo: the least arrival dequeued since the last commit). An `ahead` item can sit behind the head, so the least arrival of
// each queue is taken (min_queue_arrival_locked).
int execMapsEpochReady(Exec *e, uint64_t A, uint64_t *E) {
  if (!e || !E) return 0;
  const int heldx = (__atomic_load_n(&e->up_neg, __ATOMIC_RELAXED) & EXEC_UP_NEG_EPOCH_HELDX) != 0;
  pthread_mutex_lock(&e->lock);
  const uint64_t ra = __atomic_load_n(&e->running_arrival, __ATOMIC_RELAXED);
  int ok = !(ra && ra <= A) && !(e->open_ticket && e->rb_open_lo <= A);
  for (uint32_t q = 0; ok && q <= MAINT; q++) {
    if (heldx && e->queue[q].head && held(e, e->queue[q].head)) continue;   // negative control only
    if (min_queue_arrival_locked(&e->queue[q]) <= A) ok = 0;
  }
  if (ok) *E = e->committed;
  pthread_mutex_unlock(&e->lock);
  return ok;
}
// The exact producer frontier of a SharedLinear CPU access (exec.h). No item, no job, no GPU work: the calling thread waits under e->lock
// on `moved` only.
// Phase 1 (queued before commit): a writer put with arrival <= E (the coherence's epoch, read after it was put) may still be queued,
// being encoded (running_arrival) or in the open uncommitted ticket (rb_open_lo). Wait until each such item is committed (flush_waiters
// makes the exec thread commit its open ticket). A queue whose head is held (an unmet fence or label wait, the gate) is
// skipped: its items run only after a signal the GPU or the CPU has not given, so a CPU access now is unordered against
// them on the console too (the PT path's readback is an `ahead` MAINT item that overtakes them the same way). Counted held_skip.
// Phase 2 (in flight): every committed, unended ticket that may hold a producer: tk_lo <= E (the epoch branch); with a
// bindless-UAV-writable texture, every guest-shader ticket that may write a texture (tk_shd and tk_texw); any convert of the texture or
// on its VA; the textures' (and parents') last encoding ticket; the last page-edit ticket. Unknown scope (EXEC_RB_UNKNOWN/ALIAS/ALIAS_MEM
// or epoch 0): every in-flight ticket and E = the arrival counter now. EXEC_PW_READERS (a CPU store into SharedLinear bytes) is unknown
// scope too: a reader of the texture can be any guest shader (bindless), a copy on any queue (last_used_ticket is one scalar max over
// queues) or an item still queued with an arrival above the writers' epoch, and no per-ticket read set exists; so everything put before
// the store is committed (Phase 1 at the arrival counter now) and every in-flight ticket is waited.
// Each such ticket is waited individually (state 2 or retired): the per-HW-queue maximum is reported (out->hw_ticket), never one scalar
// max over queues. A waited ticket that failed or was recovered sets out->failed.
// The weak functions below: for unit tests that link exec.c + gfx without exec_metal.m; no SharedLinear texture is made then.
// exec_metal.m's definitions are the strong ones.
__attribute__((weak)) uint32_t execSharedLinUsage(uint32_t metal_format) { (void)metal_format; return 0; }
__attribute__((weak)) ExecHandle execTextureShared(Exec *e, const ExecTextureDesc *x, uint64_t va, uint64_t pitch,
                                                   uint64_t bytes, uint32_t *rej) {
  (void)e; (void)x; (void)va; (void)pitch; (void)bytes;
  if (rej) *rej = EXEC_SL_REJ_DESC;
  return 0;
}
__attribute__((weak)) int execTextureIsShared(ExecHandle h) { (void)h; return 0; }
// Devices without RT placement-heap aliasing (unit-test mocks) return 0 so callers fall back to execTexture().
__attribute__((weak)) ExecHandle execTexturePlaced(Exec *e, const ExecTextureDesc *x, uint64_t va,
                                                   uint64_t guest_bytes, uint32_t d3d_flags) {
  (void)e; (void)x; (void)va; (void)guest_bytes; (void)d3d_flags;
  return 0;
}
// CPU-only unit-test mocks link exec.c without mem.m; mem.m's definitions are strong.
__attribute__((weak)) int memHasPendingPromote(const Mem *m) { (void)m; return 0; }
__attribute__((weak)) int memHasPendingDecoupleOps(const Mem *m) { (void)m; return 0; }
int execProducerWait(Exec *e, const ExecPwTarget *tg, uint32_t n, uint64_t epoch, uint32_t flags, uint32_t mode,
                     ExecProducerWait *out) {
  ExecProducerWait z; memset(&z, 0, sizeof z);
  if (!out) out = &z; else memset(out, 0, sizeof *out);
  if (!e) return -1;
  if (pthread_equal(pthread_self(), e->thread)) { out->fallback = 2; return -1; }   // never wait on its own tickets
  const int unknown = !epoch || (flags & (EXEC_RB_UNKNOWN | EXEC_RB_ALIAS | EXEC_RB_ALIAS_MEM))
                      || (mode & EXEC_PW_READERS);
  const uint64_t E = unknown ? __atomic_load_n(&e->arrivals, __ATOMIC_SEQ_CST) : epoch;
  if (unknown) out->fallback = 1;
  const uint32_t neg = __atomic_load_n(&e->up_neg, __ATOMIC_RELAXED);
  pthread_mutex_lock(&e->lock);
  e->wait_ticket_waiters++;
  // Phase 1.
  int flushing = 0;
  for (;;) {
    if (dead_load(e) || quit_load(e) || submit_halted_load(e)) { out->dead = 1; break; }
    if (neg & EXEC_UP_NEG_PW_PRECOMMIT) break;   // mutant: producers known only once committed (no Phase 1)
    int blocked = 0;
    uint32_t hs = 0;
    const uint64_t ra = __atomic_load_n(&e->running_arrival, __ATOMIC_RELAXED);
    if (ra && ra <= E) blocked = 1;
    if (e->open_ticket && e->rb_open_lo <= E) blocked = 1;
    for (uint32_t q = 0; q <= MAINT; q++) {
      Item *h = e->queue[q].head;
      if (!h || min_queue_arrival_locked(&e->queue[q]) > E) continue;
      const int skip_map = !(__atomic_load_n(&e->up_neg, __ATOMIC_RELAXED) & EXEC_UP_NEG_PW_MAP_WAIT);
      const int stuck = held(e, h) || (skip_map && h->map_busy_wait) || (e->gate && !h->ahead);
      if (stuck) { hs++; continue; }
      blocked = 1;
    }
    out->held_skip = hs;
    if (!blocked) break;
    out->precommit++;
    if (!flushing) { e->flush_waiters++; flushing = 1; }
    poke(e);
    pthread_cond_wait(&e->moved, &e->lock);
  }
  if (flushing) e->flush_waiters--;
  // Phase 2.
  uint64_t list[64]; uint32_t nl = 0; uint64_t *big = NULL; uint32_t cap = 64;
#define PW_ADD(t_) do { const uint64_t t__ = (t_); \
    if (t__ > e->ended && t__ <= e->committed) { \
      int dup__ = 0; for (uint32_t k__ = 0; k__ < nl && !dup__; k__++) dup__ = (big ? big : list)[k__] == t__; \
      if (!dup__) { \
        if (nl == cap) { uint64_t *nb = malloc(sizeof *nb * cap * 2u); if (!nb) abort(); \
          memcpy(nb, big ? big : list, sizeof *nb * nl); free(big); big = nb; cap *= 2u; } \
        (big ? big : list)[nl++] = t__; } } } while (0)
  if (!out->dead) {
    int uav = 0;
    for (uint32_t k = 0; k < n; k++) {
      ExecObject *o = execObject(tg[k].texture);
      ExecObject *p = (o && o->view && o->parent) ? execObject(o->parent) : NULL;
      if ((o && o->ever_written) || (p && p->ever_written)) uav = 1;
    }
    if (neg & EXEC_UP_NEG_PW_UAV) uav = 0;
    const int texw = !(neg & EXEC_UP_NEG_TEXW_CHECK);
    const int readers = (mode & EXEC_PW_READERS) != 0;
    const uint64_t ended = e->ended, committed = e->committed;
    for (uint64_t t = ended + 1; t <= committed; t++) {
      const uint32_t s = (uint32_t)(t % EXEC_FLIGHT);
      if (e->state[s] == 0) {
        // Retiring (its ended callbacks run now, GPU work done; `ended` moves after them): nothing to wait, but a failed
        // / recovered one in scope is reported here (it is in neither the wait list nor <= ended's gfxEnded flag yet).
        if (e->failed[s] && (unknown || e->tk_lo[s] <= E) && !(neg & EXEC_UP_NEG_PW_FAILED)) out->failed = 1;
        continue;
      }
      if (e->state[s] != 1 && e->state[s] != 2) continue;
      const int shd = e->tk_shd[s] != 0;
      int want = unknown || (e->tk_lo[s] <= E && !(neg & EXEC_UP_NEG_PW_EPOCH));
      if (want) out->n_epoch++;
      // Counts: the UAV rule ignores E (a bindless write is marked only at its ticket's end, so the epoch cannot name it); n_uav_extra
      // counts the tickets only it adds (SharedLinear direct reads never get here).
      if (!want && uav && shd && (!texw || e->tk_texw[s])) { want = 1; out->n_uav_extra++; }
      if (!want && readers && shd) want = 1;
      if (want) PW_ADD(t);
    }
    // Converts: of the texture, or on its bytes (an export of an aliasing private twin writes them; with READERS an
    // upload reads them too); with ALIAS_VA (the bytes have another guest VA) every in-flight export.
    for (uint32_t c = 0; c < e->nconv_vas; c++) {
      const ExecConvVa *cv = &e->conv_vas[c];
      int hit = (flags & EXEC_RB_ALIAS_VA) && cv->to_title;
      for (uint32_t k = 0; k < n && !hit; k++)
        hit = (cv->texture && cv->texture == tg[k].texture) ||
              ((cv->to_title || readers) && va_spans_overlap(cv->va, cv->bytes, tg[k].va, tg[k].bytes));
      if (hit && cv->ticket != UINT64_MAX) PW_ADD(cv->ticket);
    }
    for (uint32_t k = 0; k < n; k++) {
      ExecObject *o = execObject(tg[k].texture);
      ExecObject *p = (o && o->view && o->parent) ? execObject(o->parent) : NULL;
      if (o) PW_ADD(atomic_load_explicit(&o->last_used_ticket, memory_order_acquire));
      if (p) PW_ADD(atomic_load_explicit(&p->last_used_ticket, memory_order_acquire));
    }
    if (e->edit_sync_ticket) PW_ADD(e->edit_sync_ticket);
  }
#undef PW_ADD
  uint64_t *L = big ? big : list;
  out->ntickets = nl;
  for (uint32_t k = 0; k < nl; k++) {
    const uint8_t h = e->tk_hw[L[k] % EXEC_FLIGHT];
    if (h && h <= 3u) { if (out->hw_ticket[h - 1u] < L[k]) out->hw_ticket[h - 1u] = L[k]; }
    else if (out->unassigned < L[k]) out->unassigned = L[k];
  }
  if ((neg & EXEC_UP_NEG_PW_SCALAR) && nl > 1u) {   // mutant: one scalar max ticket stands for every queue
    uint64_t mx = 0; for (uint32_t k = 0; k < nl; k++) if (L[k] > mx) mx = L[k];
    L[0] = mx; nl = 1;
  }
  // Wait each one: state 2 (ended, maybe not yet retired) or retired.
  for (uint32_t k = 0; k < nl && !out->dead; k++) {
    const uint64_t t = L[k];
    while (!dead_load(e) && t > e->ended && e->state[t % EXEC_FLIGHT] != 2) {
      out->waited = 1;
      pthread_cond_wait(&e->moved, &e->lock);
    }
    if (dead_load(e) && t > e->ended && e->state[t % EXEC_FLIGHT] != 2) { out->dead = 1; break; }
    if (e->committed - t < EXEC_FLIGHT && e->failed[t % EXEC_FLIGHT] && !(neg & EXEC_UP_NEG_PW_FAILED)) out->failed = 1;
  }
  e->wait_ticket_waiters--;
  pthread_mutex_unlock(&e->lock);
  free(big);
  return out->dead ? -1 : (out->failed ? 0 : 1);
}
// Label waits at the heads: the latest committed writer while it runs, else what the title's memory holds. The word is read in
// the page the GPU's map shows, through mem's own pointer: no bracket, mark or handler, so it can wait for nobody. No page: 0.
static void word(Exec *e, uint64_t va, uint32_t bytes, uint64_t *v) {
  *v = 0;
  const uint32_t p = memGpuPageAt(e->mem, va);
  if (p == MEM_NONE) return;
  const uint8_t *b = (const uint8_t *)memPagePinRead(e->mem, p, (uint32_t)(va % MEM_PAGE), bytes);
  if (!b) return;
  const void *at = b + va % MEM_PAGE;
  *v = bytes == 8 ? __atomic_load_n((const uint64_t *)at, __ATOMIC_ACQUIRE) : __atomic_load_n((const uint32_t *)at, __ATOMIC_ACQUIRE);
  memPageUnpin(e->mem, p);
}
static void words(Exec *e, uint64_t va, uint32_t bytes, uint64_t *v) {
  if (bytes == 4 || va % 8 == 0) { word(e, va, bytes == 4 ? 4 : 8, v); return; }
  uint64_t hi;
  word(e, va, 4, v); word(e, va + 4, 4, &hi);
  *v |= hi << 32;
}
static int label_matches_any_fail_locked(const Label *l, const Item *i, int require_8b) {
  if (!l || !l->nfails) return 0;
  for (uint32_t k = 0; k < l->nfails; k++) {
    if (require_8b && l->fails[k].bytes != 8u) continue;
    if (label_fail_matches_wait(l->va, l->fails[k].bytes, l->fails[k].value, i)) return 1;
  }
  return 0;
}
static int label_entry_failed_wait_locked(Exec *e, const Item *i) {
  Label *l = *label(e, i->va);
  if (label_matches_any_fail_locked(l, i, 0)) return 1;
  if (i->word == 8) {
    Label *l2 = *label(e, i->va + 4);
    if (label_matches_any_fail_locked(l2, i, 0)) return 1;
  }
  if (i->va >= 4) {
    Label *l0 = *label(e, i->va - 4);
    if (label_matches_any_fail_locked(l0, i, 1)) return 1;
  }
  return 0;
}
static void look(Exec *e) {
  for (uint32_t q = 0; q < QUEUES; q++) {
    Item *i = e->queue[q].head; if (!i || i->kind != WAIT_LABEL || i->pulsed) continue;
    Label *l = *label(e, i->va); int runs = l && l->ticket > e->ended;
    int met = 0;
    if (runs) {
      met = !l->clock && pred_ok(i->word == 4 ? (uint32_t)l->value : l->value, i->mask, i->cmp, i->at_least);
    } else {
      pthread_mutex_unlock(&e->lock); uint64_t v; words(e, i->va, i->word, &v);
      pthread_mutex_lock(&e->lock);
      // A pulse that came while the lock was down has decided (met), and v may be older than it. Writing v's answer to met would leave the
      // head pulsed but unmet: held for good, since look() skips pulsed heads.
      if (i->pulsed) continue;
      met = pred_ok(v, i->mask, i->cmp, i->at_least); // a head stays a head: only this thread takes them
    }
    i->met = met;
    if (met) {
      i->failed = 0; // independent healthy writer always wins
    } else if (!i->failed && !has_inflight_clock_writer_locked(e, i) && label_entry_failed_wait_locked(e, i)) {
      i->failed = 1;
    }
  }
}
// The least maint_seq of a queued MAINT CONVERT (UINT64_MAX: none). put_ex assigns maint_seq (strictly increasing) under e->lock and
// tail-appends; removals, the execBoostMaintUploadForTex split (hi carries it->maint_seq and goes directly before it) and non-CONVERT
// head requeues keep the nonzero seqs non-decreasing in list order. Only a gated ahead CONVERT not linked at the tail and execGate's
// promotion can break that; both set maint_conv_unsorted. So with the flag clear the first nonzero-seq CONVERT is the minimum (identical
// to the scan).
static uint64_t min_maint_conv_seq_full_locked(const Exec *e, int *sorted) {
  uint64_t m = UINT64_MAX, prev = 0; int ok = 1;
  for (const Item *it = e->queue[MAINT].head; it; it = it->next) {
    if (it->kind != CONVERT || !it->maint_seq) continue;
    if (it->maint_seq < prev) ok = 0;
    prev = it->maint_seq;
    if (it->maint_seq < m) m = it->maint_seq;
  }
  if (sorted) *sorted = ok;
  return m;
}
static uint64_t min_maint_conv_seq_locked(Exec *e) {
  if (__builtin_expect(!e->maint_conv_unsorted, 1)) {
    e->maint_min_fast++;
    for (const Item *it = e->queue[MAINT].head; it; it = it->next, e->sp_walked++)
      if (it->kind == CONVERT && it->maint_seq) return it->maint_seq;
    return UINT64_MAX;
  }
  e->maint_min_slow++;
  int sorted = 0;
  const uint64_t m = min_maint_conv_seq_full_locked(e, &sorted);
  if (sorted) e->maint_conv_unsorted = 0;   // order restored (the out-of-order items left): back to the fast path
  return m;
}
// Under e->lock: the range of pages and the range of textures that a CONVERT's jobs touch, kept in the item: a burst of uploads asks for
// them hundreds of thousands of times a frame, and going through the jobs each time costs up to 7 ms. The jobs of a queued item change in
// two places, item_append_jobs_locked and boost_item_locked: both drop the range.
static const Item *conv_box(const Item *ci) {
  if (__builtin_expect(ci->bx_n == ci->n && !g_conv_box_check, 1)) return ci;
  Item *i = (Item *)(uintptr_t)ci;
  uint64_t lo = UINT64_MAX, hi = 0, pages[4] = {0}, tex[2] = {0}; uint32_t tlo = UINT32_MAX, thi = 0;
  for (uint32_t k = 0; k < i->n; k++) {
    const uint64_t a = i->jobs[k].va & ~(uint64_t)(MEM_PAGE - 1u);
    uint64_t b = (i->jobs[k].va + i->jobs[k].bytes + MEM_PAGE - 1u) & ~(uint64_t)(MEM_PAGE - 1u);
    if (b < a) b = UINT64_MAX;
    if (a < lo) lo = a;
    if (b > hi) hi = b;
    const uint32_t t = i->jobs[k].texture;
    if (t) { if (t < tlo) tlo = t; if (t > thi) thi = t; tex[t >> 6 & 1u] |= 1ull << (t & 63u); }
    if (b <= a || (b - a) / MEM_PAGE >= 256u) memset(pages, 0xff, sizeof pages);   // an empty range inside another one counts as met below
    else for (uint64_t p = a / MEM_PAGE; p < b / MEM_PAGE; p++) { const uint32_t x = (uint32_t)(p ^ p >> 8) & 255u; pages[x >> 6] |= 1ull << (x & 63u); }
  }
  if (__builtin_expect(g_conv_box_check, 0) && i->bx_n && (i->bx_lo != lo || i->bx_hi != hi || i->bx_tlo != tlo || i->bx_thi != thi)) {
    fprintf(stderr, "exec: abort conv_box: %u jobs, kept for %u: 0x%llx to 0x%llx, now 0x%llx to 0x%llx\n", i->n, i->bx_n, (unsigned long long)i->bx_lo, (unsigned long long)i->bx_hi, (unsigned long long)lo, (unsigned long long)hi);
    abort();
  }
  i->bx_lo = lo; i->bx_hi = hi; i->bx_tlo = tlo; i->bx_thi = thi; i->bx_n = i->n;
  memcpy(i->bx_pages, pages, sizeof pages); memcpy(i->bx_tex, tex, sizeof tex);
  return i;
}
static int map_stream_overlaps_conv(const ExecStream *s, const Item *c) {
  if (!s || !c || c->kind != CONVERT || !c->n || !c->jobs) return 0;
  const uint64_t clo = conv_box(c)->bx_lo, chi = c->bx_hi;
  for (uint32_t j = 0; j < s->nops; j++) {
    const ExecMap *m = &s->maps[s->ops[j].at];
    uint64_t mlo = m->va;
    uint64_t mhi = m->va + (uint64_t)m->pages * MEM_PAGE;
    if (mhi < mlo) mhi = UINT64_MAX;
    if (mhi <= clo || mlo >= chi) continue;
    for (uint32_t k = 0; k < c->n; k++) {
      uint64_t lo = c->jobs[k].va & ~(uint64_t)(MEM_PAGE - 1u);
      uint64_t hi = (c->jobs[k].va + c->jobs[k].bytes + MEM_PAGE - 1u) & ~(uint64_t)(MEM_PAGE - 1u);
      if (hi < lo) hi = UINT64_MAX;
      if (mlo < hi && lo < mhi) return 1;
    }
  }
  return 0;
}
static int maps_overlap(const ExecStream *a, const ExecStream *b) {
  for (uint32_t j = 0; j < a->nmaps; j++) for (uint32_t k = 0; k < b->nmaps; k++) {
    const ExecMap *x = &a->maps[j], *y = &b->maps[k];
    const uint64_t xe = x->va + (uint64_t)x->pages * MEM_PAGE, ye = y->va + (uint64_t)y->pages * MEM_PAGE;
    if (x->va < (ye < y->va ? UINT64_MAX : ye) && y->va < (xe < x->va ? UINT64_MAX : xe)) return 1;
  }
  return 0;
}
// Under e->lock: may the map-only SUBMIT i not go ahead of older work, because an older CONVERT, anywhere in its queue, uses
// pages it edits, or an older SUBMIT edits one of its addresses (the host's edits on MAPS too)? That one would run last and win.
// Only going ahead is refused: i still runs when its turn comes. next() asks at every dequeue, so a 1 is
// kept until the queue has passed that older item; one taken out of the middle keeps it a little longer, which only delays i.
static int map_leap_blocked_locked(const Exec *e, Item *i) {
  if (i->leap_at) {
    const Item *h = e->queue[i->leap_q].head;
    if (h && h->arrival <= i->leap_at) return 1;
    i->leap_at = 0;
  }
  for (uint32_t q = 0; q <= MAINT; q++)
    for (const Item *c = e->queue[q].head; c && c->arrival < i->arrival; c = c->next)
      if ((c->kind == CONVERT && map_stream_overlaps_conv(i->stream, c)) ||
          (c->kind == SUBMIT && c->stream->nmaps && maps_overlap(i->stream, c->stream))) { i->leap_at = c->arrival; i->leap_q = q; return 1; }
  return 0;
}
static int jobs_overlap(const Item *a, const Item *b, int va_box, int tex_box) {
  for (uint32_t i = 0; i < a->n; i++) {
    uint32_t ta = a->jobs[i].texture;
    uint64_t ilo = a->jobs[i].va & ~(uint64_t)(MEM_PAGE - 1u);
    uint64_t ihi = (a->jobs[i].va + a->jobs[i].bytes + MEM_PAGE - 1u) & ~(uint64_t)(MEM_PAGE - 1u);
    if (ihi < ilo) ihi = UINT64_MAX;
    for (uint32_t j = 0; j < b->n; j++) {
      if (tex_box && ta && ta == b->jobs[j].texture) return 1;
      if (!va_box) continue;
      uint64_t jlo = b->jobs[j].va & ~(uint64_t)(MEM_PAGE - 1u);
      uint64_t jhi = (b->jobs[j].va + b->jobs[j].bytes + MEM_PAGE - 1u) & ~(uint64_t)(MEM_PAGE - 1u);
      if (jhi < jlo) jhi = UINT64_MAX;
      if (ilo < jhi && jlo < ihi) return 1;
    }
  }
  return 0;
}
static int conv_overlaps_conv(const Item *a, const Item *b) {
  if (!a || !b || a->kind != CONVERT || b->kind != CONVERT || !a->n || !b->n || !a->jobs || !b->jobs) return 0;
  conv_box(a); conv_box(b);
  int va_box = a->bx_lo < b->bx_hi && b->bx_lo < a->bx_hi;
  int tex_box = a->bx_tlo <= b->bx_thi && b->bx_tlo <= a->bx_thi;
  if (!va_box && !tex_box) return 0;
  if ((uint64_t)a->n * (uint64_t)b->n > 16384ull) return 1; // conservative bound only when boxes intersect
  if (__atomic_load_n(&g_xn_choose_fast, __ATOMIC_RELAXED) & 2u) {
    if (va_box && !((a->bx_pages[0] & b->bx_pages[0]) | (a->bx_pages[1] & b->bx_pages[1]) | (a->bx_pages[2] & b->bx_pages[2]) | (a->bx_pages[3] & b->bx_pages[3]))) va_box = 0;
    if (tex_box && !((a->bx_tex[0] & b->bx_tex[0]) | (a->bx_tex[1] & b->bx_tex[1]))) tex_box = 0;
    if (__builtin_expect(g_conv_box_check, 0) && !(va_box && tex_box) && jobs_overlap(a, b, 1, 1) != jobs_overlap(a, b, va_box, tex_box)) { fprintf(stderr, "exec: abort conv_overlaps_conv: the bits miss a common page or texture\n"); abort(); }
    if (!va_box && !tex_box) return 0;
  }
  return jobs_overlap(a, b, va_box, tex_box);
}
// Writes to guest memory by the commands of a queued stream (dev_ops notes the same ones), against the bytes an upload reads.
// The coherence asks for such an upload as soon as the stream is queued, so it must not run ahead of it. By physical page,
// whatever address was used. More pages than fit count as a hit: then the upload only keeps its place. A page of its own that is not
// mapped now is no hit here; who asks looks at the queued edits of its addresses too. Shader stores are not known here; the coherence hears of those when their ticket has ended.
enum { UP_READS = 512, UP_WRITES = 4096 };
typedef struct { const ExecConvert *jobs; uint32_t njobs, n; int built, all; uint32_t writes, pages, pg[UP_READS]; } UpReads;   // writes, pages: looked at with it, [GROUP_W]
static void up_reads_add(UpReads *r, const Exec *e, uint64_t va, uint64_t bytes) {
  if (!bytes || r->all) return;
  for (uint64_t p = va / MEM_PAGE; p <= (va + bytes - 1u) / MEM_PAGE; p++) {
    const uint32_t at = e->dev.gpu_page_at(e->dev.self, p * MEM_PAGE);
    if (at == MEM_NONE) continue;
    if (r->n && r->pg[r->n - 1u] == at) continue;
    if (r->n == UP_READS && (r->n = execU32SortUnique(r->pg, r->n)) == UP_READS) { r->all = 1; return; }
    r->pg[r->n++] = at;
  }
}
static void up_reads_build(UpReads *r, const Exec *e) {
  if (r->built) return;
  r->built = 1;
  for (uint32_t k = 0; k < r->njobs; k++) up_reads_add(r, e, r->jobs[k].va, r->jobs[k].bytes);
  r->n = execU32SortUnique(r->pg, r->n);
}
static int up_reads_page(UpReads *r, const Exec *e, uint32_t x) {
  up_reads_build(r, e);
  if (r->all) return 1;
  uint32_t lo = 0, hi = r->n;
  while (lo < hi) { const uint32_t mid = (lo + hi) / 2u; if (r->pg[mid] < x) lo = mid + 1u; else hi = mid; }
  return lo < r->n && r->pg[lo] == x;
}
static int up_reads_span(UpReads *r, const Exec *e, uint64_t va, uint64_t bytes) {
  r->writes++;
  if (!va || !bytes) return 0;
  if (!e->dev.gpu_page_at || bytes - 1u > UINT64_MAX - va) return 1;
  const uint64_t p1 = (va + bytes - 1u) / MEM_PAGE;
  if (p1 - va / MEM_PAGE >= UP_WRITES) return 1;
  for (uint64_t p = va / MEM_PAGE; p <= p1; p++) {
    const uint32_t x = e->dev.gpu_page_at(e->dev.self, p * MEM_PAGE);
    if (x == MEM_NONE || up_reads_page(r, e, x)) return 1;
  }
  return 0;
}
static int stream_writes_reads(const Exec *e, const ExecStream *s, UpReads *r) {
  for (uint32_t k = 0; k < s->ncopies; k++) {
    const ExecCopy *c = &s->copies[k];
    if ((c->kind == EXEC_COPY_MEMORY || c->kind == EXEC_COPY_FILL || c->kind == EXEC_COPY_FROM_TEXTURE) && up_reads_span(r, e, c->to_va, c->bytes ? c->bytes : 1u)) return 1;
  }
  for (uint32_t k = 0; k < s->nclears; k++) if (!s->clears[k].texture && up_reads_span(r, e, s->clears[k].to_va, s->clears[k].bytes ? s->clears[k].bytes : 1u)) return 1;
  for (uint32_t k = 0; k < s->nresolves; k++) if (up_reads_span(r, e, s->resolves[k].to_va, (uint64_t)(s->resolves[k].count ? s->resolves[k].count : 1u) * 8u)) return 1;
  for (uint32_t k = 0; k < s->nlabels; k++) if (up_reads_span(r, e, s->labels[k].va, s->labels[k].bytes ? s->labels[k].bytes : 8u)) return 1;
  for (uint32_t k = 0; k < s->nbuild_as; k++) if (up_reads_span(r, e, s->build_as[k].dst_va, 65536u)) return 1;
  for (uint32_t k = 0; k < s->ncopy_as; k++) if (up_reads_span(r, e, s->copy_as[k].dst_va, 65536u)) return 1;
  return 0;
}
// Does a queued stream map a page that these jobs read to some address? Until it has run, a write queued behind it to that address is
// looked up in the old page table and looks harmless. The upload waits for the map edit, then the writes are looked at again.
static int stream_maps_reads(const Exec *e, const ExecStream *s, UpReads *r) {
  for (uint32_t k = 0; k < s->nmaps; k++) {
    const ExecMap *m = &s->maps[k];
    for (uint32_t p = 0; p < m->pages; p++) {
      const uint32_t at = m->first_page + p;
      r->pages++;
      if (at < s->npage_list && s->page_list[at] != MEM_NONE && up_reads_page(r, e, s->page_list[at])) return 1;
    }
  }
  return 0;
}
// A page edit that has not run: it gives an address a page these jobs read, or their own addresses other pages. Then the table of now
// does not say what they share.
static int edit_moves_reads(const Exec *e, const ExecStream *s, const Item *up, UpReads *r) {
  return !map_only(s) || map_stream_overlaps_conv(s, up) || stream_maps_reads(e, s, r);
}
// Under e->lock: does a stream queued behind position `after` write what these jobs read? Then they cannot join an upload there.
// Past UP_JOIN_WRITES writes to look at the answer is yes: a new item is made, and the next upload has that one to join.
enum { UP_JOIN_WRITES = 64 };
static int written_since_locked(const Exec *e, uint64_t after, const ExecConvert *jobs, uint32_t n) {
  UpReads r; r.jobs = jobs; r.njobs = n; r.n = 0; r.built = r.all = 0; r.writes = r.pages = 0;
  uint64_t seen = 0;
  for (uint32_t q = 0; q < MAPS; q++)
    for (const Item *i = e->queue[q].head; i; i = i->next) {
      if (i->arrival <= after) continue;
      if (i->kind != SUBMIT) continue;
      const ExecStream *s = i->stream;
      seen += (uint64_t)s->ncopies + s->nclears + s->nresolves + s->nlabels + s->nbuild_as + s->ncopy_as;
      if (seen > UP_JOIN_WRITES || stream_writes_reads(e, s, &r)) return 1;
    }
  if (!seen) return 0;
  Item up = {.kind = CONVERT, .jobs = (ExecConvert *)jobs, .n = n};   // conv_box writes into it
  if (e->map_taken) return 1;   // exec may be about to apply an edit: these writes were looked up in the page table from before it
  for (uint32_t q = 0; q <= MAPS; q++)   // a map edit of any age: it has not run
    for (const Item *i = e->queue[q].head; i; i = i->next) {
      if (i->kind != SUBMIT || !i->stream->nmaps) continue;
      seen += i->stream->npage_list;
      if (seen > UP_JOIN_WRITES || edit_moves_reads(e, i->stream, &up, &r)) return 1;
    }
  return 0;
}
// The other half: work queued before position `upto` runs before an upload there, but not if something holds it. What it waits for may be queued
// only behind `upto`. An item of its own would come behind that, a job that joins there runs first. So nothing joins if held work writes what
// the jobs read, or edits their addresses. Held is everything behind a wait of any kind, met or not. Past UP_HELD_WRITES writes the answer is yes.
enum { UP_HELD_WRITES = 256, HELD_TOLD = 8 };
enum { HELD_WRITE, HELD_CONVERT, HELD_MAP, HELD_MANY, HELD_EDIT, HELD_WHYS };
// XNATIVE_MEMGATE=1, for a join refused because of UP_HELD_WRITES: how many held writes there were in all, in steps of 64.
static void held_many_note(Exec *e, uint64_t upto) {
  uint64_t w = 0;
  for (uint32_t q = 0; q <= MAPS; q++) {
    int h = e->queue[q].head && (e->queue[q].head->map_busy_wait || e->queue[q].head->rt_late);
    for (const Item *i = e->queue[q].head; i && i->arrival <= upto; i = i->next) {
      if (i->kind == WAIT || i->kind == WAIT_LABEL) h = 1;
      if (!h || i->kind != SUBMIT) continue;
      const ExecStream *s = i->stream;
      w += (uint64_t)s->ncopies + s->nclears + s->nresolves + s->nlabels + s->nbuild_as + s->ncopy_as;
    }
  }
  if (w > e->held_most) e->held_most = w > UINT32_MAX ? UINT32_MAX : (uint32_t)w;
  e->held_many[w / 64u < 64u ? w / 64u : 64u]++;
}
static int held_write_locked(Exec *e, uint64_t upto, const ExecConvert *jobs, uint32_t n) {
  static const char *const name[HELD_WHYS] = {"a write", "a conversion", "a page edit of its address", "more writes than are looked at", "a page edit that may lead a write to its bytes"};
  UpReads r; r.jobs = jobs; r.njobs = n; r.n = 0; r.built = r.all = 0; r.writes = r.pages = 0;
  Item up = {.kind = CONVERT, .jobs = (ExecConvert *)jobs, .n = n};   // conv_box writes into it
  const Item *by = NULL, *what = NULL;
  uint64_t seen = 0;
  int why = -1, stands = 0;   // stands: something in front of the work is not met now, so it is held for certain
  for (uint32_t q = 0; q <= MAPS && why < 0; q++) {
    const Item *h = e->queue[q].head;
    if (h && !h->map_busy_wait && !h->rt_late) h = NULL;
    int s_q = h != NULL;
    for (const Item *i = e->queue[q].head; i && i->arrival <= upto; i = i->next) {
      if (i->kind == WAIT || i->kind == WAIT_LABEL) { h = i; if (!s_q) s_q = held(e, (Item *)i); }
      if (!h) continue;
      if (i->kind == CONVERT && conv_overlaps_conv(i, &up)) why = HELD_CONVERT;
      if (i->kind == SUBMIT) {
        const ExecStream *s = i->stream;
        const uint64_t w = (uint64_t)s->ncopies + s->nclears + s->nresolves + s->nlabels + s->nbuild_as + s->ncopy_as;
        seen += w;
        if (w) stands |= s_q;
        if (s->nmaps && (!map_only(s) || map_stream_overlaps_conv(s, &up))) why = HELD_MAP;
        else if (seen > UP_HELD_WRITES) why = HELD_MANY;
        else if (w && stream_writes_reads(e, s, &r)) why = HELD_WRITE;
      }
      if (why >= 0) { by = h; what = i; stands = s_q; break; }
    }
  }
  if (why < 0 && seen) {   // the writes were looked up in the page table of now, see written_since_locked
    uint64_t pages = 0;
    if (e->map_taken) why = HELD_EDIT;
    for (uint32_t q = 0; q <= MAPS && why < 0; q++)
      for (const Item *i = e->queue[q].head; i && why < 0; i = i->next) {
        if (i->kind != SUBMIT || !i->stream->nmaps) continue;
        pages += i->stream->npage_list;
        if (pages > UP_HELD_WRITES || edit_moves_reads(e, i->stream, &up, &r)) why = HELD_EDIT, what = i;
      }
  }
  if (why < 0) return 0;
  if (e->held_on) {   // XNATIVE_MEMGATE=1
    e->held_met += !stands;
    if (why == HELD_MANY) held_many_note(e, upto);
    if (e->held_joins[why]++ < HELD_TOLD)
      fprintf(stderr, "[HELD_JOIN] an upload does not join an older one, %s is held: 0x%llx, %llu bytes, the first of %u jobs; position %llu, the one to join is at %llu, queue %u, held by %s 0x%llx at %llu%s\n",
              name[why], (unsigned long long)jobs[0].va, (unsigned long long)jobs[0].bytes, n, what ? (unsigned long long)what->arrival : 0ull, (unsigned long long)upto,
              what ? what->queue : 0u, !by ? "nothing known" : by->kind == WAIT ? "a fence" : by->kind == WAIT_LABEL ? "a label" : "an item that cannot run",
              by && by->kind == WAIT ? (unsigned long long)by->value : by && by->kind == WAIT_LABEL ? (unsigned long long)by->va : 0ull, by ? (unsigned long long)by->arrival : 0ull, stands ? "" : ", met by now");
  }
  return 1;
}
// Under e->lock: may MAINT's revive upload m not run now, ahead of everything queued before it? Yes if an older CONVERT
// shares a page or a texture with it, an older map-only SUBMIT edits one of its pages, or an older SUBMIT writes one.
static int revive_conflict_scan_locked(const Exec *e, const Item *m) {
  UpReads r; r.jobs = m->jobs; r.njobs = m->n; r.n = 0; r.built = r.all = 0; r.writes = r.pages = 0;
  for (uint32_t q = 0; q <= MAPS; q++) {
    for (const Item *qi = e->queue[q].head; qi && qi->arrival < m->arrival; qi = qi->next) {
      if (qi->kind == SUBMIT && map_only(qi->stream) && map_stream_overlaps_conv(qi->stream, m)) return 1;
      if (qi->kind == SUBMIT && (stream_writes_reads(e, qi->stream, &r) || stream_maps_reads(e, qi->stream, &r))) return 1;
      if (qi->kind == CONVERT && conv_overlaps_conv(qi, m)) return 1;
    }
  }
  for (const Item *mi = e->queue[MAINT].head; mi != m; mi = mi->next)
    if (mi->kind == CONVERT && conv_overlaps_conv(mi, m)) return 1;
  return 0;
}
// The same answer, testing each (older item, m) pair once over m's queued life. next() and the upload coalescer ask for every revive
// upload at every dequeue; rescanning is cubic in the backlog. Nothing new is ever queued before m but by a gated reorder or a deferred
// item's return (splice_gen), and by the boost split, which puts part of `it` right before it, at its arrival (splice_unblock_locked
// restarts there).
static int revive_conflict_locked(Exec *e, Item *m) {
  if (__builtin_expect(!e->splice_memo, 0)) return revive_conflict_scan_locked(e, m);
  if (m->sc_gen != e->splice_gen) { m->sc_gen = e->splice_gen; m->sc_state = 0; m->sc_q = 0; m->sc_from = 0; m->sc_blk = NULL; }
  // The page table has changed: an older write that was clear may reach this upload's pages now. One that is blocked stays so until its blocker leaves.
  if (m->sc_tab != e->splice_tab && m->sc_state != 2u) { m->sc_tab = e->splice_tab; m->sc_state = 0; m->sc_q = 0; m->sc_from = 0; }
  if (m->sc_state == 0) {
    Item *blk = NULL;
    UpReads r; r.jobs = m->jobs; r.njobs = m->n; r.n = 0; r.built = r.all = 0; r.writes = r.pages = 0;
    uint32_t q = m->sc_q;
    for (; q <= MAINT && !blk; q++) {
      if (q != m->sc_q) { m->sc_q = q; m->sc_from = 0; }
      for (Item *qi = e->queue[q].head; qi && (q == MAINT ? qi != m : qi->arrival < m->arrival); qi = qi->next) {
        if (qi->arrival < m->sc_from) { e->sp_walked++; continue; }
        if (q != MAINT) e->sp_subs++; else e->sp_pairs++;
        if ((qi->kind == CONVERT && conv_overlaps_conv(qi, m)) ||
            (q != MAINT && qi->kind == SUBMIT && map_only(qi->stream) && map_stream_overlaps_conv(qi->stream, m))) { blk = qi; break; }
        if (q != MAINT && qi->kind == SUBMIT && (stream_writes_reads(e, qi->stream, &r) || stream_maps_reads(e, qi->stream, &r))) {
          if (!m->sc_kept) { m->sc_kept = 1; __atomic_add_fetch(&e->n.uploads_kept, 1u, __ATOMIC_RELAXED); }
          blk = qi; break;
        }
      }
    }
    e->sp_writes += r.writes; e->sp_pages += r.pages;
    if (blk) { m->sc_state = 2; m->sc_blk = blk; m->sc_from = blk->arrival; blk->sc_blocks = 1; }
    else m->sc_state = 1;
  }
  const int conflict = m->sc_state == 2u;
  if (__builtin_expect(e->up_idx_check, 0) && conflict != revive_conflict_scan_locked(e, m) && !(conflict && m->sc_tab != e->splice_tab)) {
    fprintf(stderr, "exec: abort splice-memo state=%u arrival=%llu\n", m->sc_state, (unsigned long long)m->arrival);
    abort();
  }
  return conflict;
}
// Unit tests (test_exec_burst): what the queued revive uploads' questions to the older items of the title queues cost, each asked once.
// what 0: only going from item to item. 1: the question as revive_conflict_locked asks it. 2: a table of the pages that copies, labels and page edits
// name, made once and asked per upload: a sketch, no such table exists. 3: nothing is asked, the uploads count as clear of the title queues.
// out: ns in all, ns of the first upload (2: of making the table), items looked at, uploads with a yes, writes in the title queues.
void execTestTitleAsk(Exec *e, int what, uint64_t out[5]) {
  enum { SLOTS = 1u << 15 };
  static struct { uint32_t page; uint64_t arrival; } tab[SLOTS];
  memset(out, 0, 5 * sizeof *out);
  if (what == 2) memset(tab, 0, sizeof tab);
  pthread_mutex_lock(&e->lock);
  for (uint32_t q = 0; q <= MAPS; q++)
    for (const Item *i = e->queue[q].head; i; i = i->next) if (i->kind == SUBMIT) out[4] += (uint64_t)i->stream->ncopies + i->stream->nlabels;
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  if (what == 2) {
    for (uint32_t q = 0; q <= MAPS; q++)
      for (const Item *i = e->queue[q].head; i; i = i->next) {
        if (i->kind != SUBMIT) continue;
        const ExecStream *s = i->stream;
        const uint32_t nw = s->ncopies + s->nlabels;
        for (uint32_t k = 0; k < nw + s->npage_list; k++) {
          uint32_t pg;
          if (k < nw) {
            const uint64_t va = k < s->ncopies ? s->copies[k].to_va : s->labels[k - s->ncopies].va;
            pg = e->dev.gpu_page_at(e->dev.self, va / MEM_PAGE * MEM_PAGE);
          } else pg = s->page_list[k - nw];
          uint32_t h = pg * 2654435761u >> 17;
          while (tab[h].arrival && tab[h].page != pg) h = (h + 1u) % SLOTS;
          if (!tab[h].arrival || i->arrival < tab[h].arrival) { tab[h].page = pg; tab[h].arrival = i->arrival; }
        }
      }
    out[1] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  }
  uint64_t asked = 0;
  for (Item *m = e->queue[MAINT].head; m; m = m->next) {
    if (m->kind != CONVERT || !m->revive_prio) continue;
    if (what == 3) { m->sc_gen = e->splice_gen; m->sc_state = 0; m->sc_q = MAINT; m->sc_from = 0; m->sc_blk = NULL; continue; }
    UpReads r; r.jobs = m->jobs; r.njobs = m->n; r.n = 0; r.built = r.all = 0; r.writes = r.pages = 0;
    int yes = 0;
    if (what == 2) {
      up_reads_build(&r, e);
      for (uint32_t k = 0; k < r.n && !yes; k++)
        for (uint32_t h = r.pg[k] * 2654435761u >> 17; tab[h].arrival; h = (h + 1u) % SLOTS)
          if (tab[h].page == r.pg[k]) { yes = tab[h].arrival < m->arrival; break; }
    } else
      for (uint32_t q = 0; q <= MAPS && !yes; q++)
        for (const Item *qi = e->queue[q].head; qi && qi->arrival < m->arrival && !yes; qi = qi->next) {
          out[2]++;
          if (what == 0) { yes = qi->kind == CONVERT; continue; }
          yes = (qi->kind == CONVERT && conv_overlaps_conv(qi, m)) ||
                (qi->kind == SUBMIT && ((map_only(qi->stream) && map_stream_overlaps_conv(qi->stream, m)) || stream_writes_reads(e, qi->stream, &r) || stream_maps_reads(e, qi->stream, &r)));
        }
    out[3] += (uint64_t)yes;
    if (!asked++ && what != 2) out[1] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  }
  out[0] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
  pthread_mutex_unlock(&e->lock);
}
// The first revive upload in queue[MAINT] that may run now, ahead of a waiting draw: what points at it, or NULL. peek:
// up_peek_revive_splice_locked's question, without `ahead` items.
// CHOOSE_FAST 1: a burst asks this twice for every upload, and a walk over those that are still blocked grows with the square of the
// queue. They stay blocked until what blocks them leaves, so the next walk begins behind them (sp_cur).
static int revive_may_locked(Exec *e, Item *m, int peek) {
  if (m->kind != CONVERT || !m->revive_prio) return 0;
  if (peek ? m->ahead : __builtin_expect(e->gate && !m->ahead, 0)) return 0;
  return !held(e, m) && !revive_conflict_locked(e, m);
}
static Item **revive_first_locked(Exec *e, int peek) {
  const int keep = __atomic_load_n(&g_xn_choose_fast, __ATOMIC_RELAXED) & 1u;
  Item *cur = keep && e->sp_gen == e->splice_gen ? e->sp_cur : NULL, **pp = cur ? &cur->next : &e->queue[MAINT].head;
  int firm = 1;
  for (; *pp; pp = &(*pp)->next, e->sp_walked++) {
    Item *const m = *pp;
    if (revive_may_locked(e, m, peek)) break;
    if (m->kind == CONVERT && m->revive_prio && !(m->sc_state == 2u && m->sc_gen == e->splice_gen)) firm = 0;   // not now, and nobody will tell when
    if (firm) cur = m;
  }
  e->sp_cur = keep ? cur : NULL; e->sp_gen = e->splice_gen;
  if (__builtin_expect(e->up_idx_check, 0)) {
    Item **at = &e->queue[MAINT].head;
    while (*at && !revive_may_locked(e, *at, peek)) at = &(*at)->next;
    if (*at != *pp) { fprintf(stderr, "exec: abort revive-place: arrival %llu, the walk takes %llu\n", *pp ? (unsigned long long)(*pp)->arrival : 0ull, *at ? (unsigned long long)(*at)->arrival : 0ull); abort(); }
  }
  return *pp ? pp : NULL;
}
// RT_LATE (exec_rt_late.h). Everything here runs on exec's thread; _locked: under e->lock.
uint32_t g_xn_rt_late, g_xn_rt_late_log;
uint64_t g_xn_rt_late_limit_ns = 8000000ull;
#define RL_INC(e, f) __atomic_add_fetch(&(e)->rl.f, 1ull, __ATOMIC_RELAXED)
static inline int rl_on(void) { return __atomic_load_n(&g_xn_rt_late, __ATOMIC_RELAXED) != 0u; }
static inline uint32_t hw_outstanding_count(const Exec *e, uint32_t hw);
// A large depth-only pass with draws into a 16-bit depth image: the sun shadow map (the scene's own depth has 32 bits).
static int rl_shadow(const ExecStream *s) {
  for (uint32_t k = 0; k < s->npasses; k++) {
    const ExecPass *p = &s->passes[k];
    if (!p->draws || !p->depth.texture || p->width < XN_RL_SHADOW_MIN || p->height < XN_RL_SHADOW_MIN) continue;
    int color = 0;
    for (uint32_t c = 0; c < 8u; c++) color |= p->color[c].texture != 0;
    const ExecObject *o = color ? NULL : execObject(p->depth.texture);
    if (o && o->format == 250u /*Depth16Unorm*/) return 1;
  }
  return 0;
}
// The held rest was committed (ok), or never will be: at the exit that is no fault, else it is an orphan, told, and the switch does nothing from then on.
static void rl_second_over(Exec *e, int ok) {
  __atomic_store_n(&e->rl.open, 0ull, __ATOMIC_RELAXED);
  if (ok) { RL_INC(e, seconds); return; }
  if (dead_load(e) || quit_load(e) || submit_halted_load(e)) { RL_INC(e, at_exit); return; }
  e->rl_stopped = 1;
  fprintf(stderr, "[RT_LATE_ORPHAN] the ray structure builds of a cut stream were not committed; RT_LATE stops\n");
}
// Does something in the queues of `stuck` (bits) write the label or raise the fence that w waits for?
static int rl_gives_locked(const Exec *e, uint32_t stuck, const Item *w) {
  for (uint32_t q = 0; q < QUEUES; q++) {
    if (!(stuck >> q & 1u)) continue;
    for (const Item *i = e->queue[q].head; i; i = i->next) {
      if (w->kind == WAIT && i->kind == SIGNAL && i->fence == w->fence && i->value >= w->value) return 1;
      if (w->kind != WAIT_LABEL || i->kind != SUBMIT) continue;
      for (uint32_t k = 0; k < i->stream->nlabels; k++)
        if (label_overlaps(i->stream->labels[k].va, i->stream->labels[k].bytes, w->va, w->word)) return 1;
    }
  }
  return 0;
}
// The check of the game's word: a stream n taken (or a job with rays asking) in front of the held rest, whose queue has just passed a wait that names what the
// rest writes: a label with the same value, or a fence that a signal behind the rest raises. The wait was met too early, by something else. Told and counted.
static void rl_check_locked(Exec *e, const Item *n, const char *what) {
  const Item *const l = e->rl_item;
  if (n->kind != SUBMIT || n->queue >= QUEUES || n->queue == l->queue) return;
  const uint32_t nw = e->rl_nwaits[n->queue], from = nw > 4u ? nw - 4u : 0u;
  int early = 0;
  for (uint32_t k = from; k < nw; k++) {
    const Item *w = &e->rl_waits[n->queue][k & 3u];
    if (w->kind == WAIT_LABEL) {
      for (uint32_t j = 0; j < l->stream->nlabels; j++)
        early |= label_overlaps(l->stream->labels[j].va, l->stream->labels[j].bytes, w->va, w->word) && (w->word == 4 ? (uint32_t)l->stream->labels[j].value == (uint32_t)w->value : l->stream->labels[j].value == w->value);
    } else early |= w->arrival > l->arrival && rl_gives_locked(e, 1u << l->queue, w);
  }
  if (early) RL_INC(e, early);
  if (e->rl_told >= (early ? 60u : 30u) || (!early && what[0] != 'r')) return;
  e->rl_told++;
  fprintf(stderr, "[RT_LATE_CHECK] %s%s: queue %u stream %llu (%u jobs) arrival %+lld; held: queue %u stream %llu, labels", early ? "EARLY " : "", what, n->queue,
          (unsigned long long)n->number, n->stream->ndispatches, (long long)(n->arrival - l->arrival), l->queue, (unsigned long long)l->number);
  for (uint32_t j = 0; j < l->stream->nlabels && j < 4u; j++) fprintf(stderr, " %llx=%llx", (unsigned long long)l->stream->labels[j].va, (unsigned long long)l->stream->labels[j].value);
  fprintf(stderr, "; its last waits");
  for (uint32_t k = from; k < nw; k++) {
    const Item *w = &e->rl_waits[n->queue][k & 3u];
    fprintf(stderr, " %s %llx=%llx (%+lld)", w->kind == WAIT ? "fence" : "label", (unsigned long long)(w->kind == WAIT ? (uint64_t)(uintptr_t)w->fence : w->va), (unsigned long long)w->value, (long long)(w->arrival - l->arrival));
  }
  fprintf(stderr, "\n");
}
// What ends the hold now, with `n` about to be taken (NULL: nothing can run)? XN_RL_ENDS: nothing, it goes on.
static uint32_t rl_ends_locked(Exec *e, const Item *n) {
  const Item *const l = e->rl_item;
  if (!rl_on() || e->gate) return XN_RL_OFF;
  if (l->rl_all) return XN_RL_ALL;
  if (e->flush_waiters || e->drain_waiters) return XN_RL_CPU;
  if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - e->rl_since >= g_xn_rt_late_limit_ns) return XN_RL_LIMIT;
  // Queue 0 stands at a wait for the rest, or for a queue that itself stands at such a wait.
  uint32_t stuck = 1u << l->queue;
  for (int again = 1; again;) {
    again = 0;
    for (uint32_t q = 0; q < QUEUES; q++) {
      Item *w = e->queue[q].head;
      if (stuck >> q & 1u || !w || (w->kind != WAIT && w->kind != WAIT_LABEL) || !held(e, w) || !rl_gives_locked(e, stuck, w)) continue;
      if (!e->queue[q].hw_class) return XN_RL_WAIT;
      stuck |= 1u << q; again = 1;
    }
  }
  if (!n) return !(e->batch.open && e->batch.hw == 0u) && !hw_outstanding_count(e, 0u) ? XN_RL_DRY : XN_RL_ENDS;
  switch (n->kind) {
  case PRESENT: case PRESENT2: return XN_RL_PRESENT;
  case READ: case FAIL_PRODUCER: case RESET_QUEUE: return XN_RL_READ;
  case CONVERT: {
    for (uint32_t k = 0; k < n->n; k++) if (n->jobs[k].to_title) return XN_RL_HOME;
    UpReads r; r.jobs = n->jobs; r.njobs = n->n; r.n = 0; r.built = r.all = 0; r.writes = r.pages = 0;
    return stream_writes_reads(e, l->stream, &r) ? XN_RL_BYTES : XN_RL_ENDS;
  }
  case SUBMIT: {
    const ExecStream *s = n->stream;
    if (s->nmaps || n->queue == MAPS) return XN_RL_EDIT;
    if (s->nbuild_as || s->ncopy_as) return XN_RL_BUILDS;
    for (uint32_t k = 0; k < s->ndispatches; k++) { const ExecObject *o = execObject(s->dispatches[k].pipeline); if (o && o->rt_shader) return XN_RL_RAYS; }
    return !e->queue[n->queue].hw_class && rl_shadow(s) ? XN_RL_SHADOW : XN_RL_ENDS;
  }
  default: return XN_RL_ENDS;   // a signal or a met wait of another queue: nothing behind the rest in its own queue can come here
  }
}
static int rl_end_locked(Exec *e, uint32_t why) {
  if (why == XN_RL_ENDS) return 0;
  const uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - e->rl_since;
  RL_INC(e, ends[why]);
  __atomic_add_fetch(&e->rl.sum_ns, ns, __ATOMIC_RELAXED);
  if (ns > e->rl.max_ns) __atomic_store_n(&e->rl.max_ns, ns, __ATOMIC_RELAXED);
  e->rl_item->rt_late = XN_RL_FREE; e->rl_item->rl_why = (uint8_t)why;
  e->rl_item = NULL;
  return 1;
}
void execRtLateStats(Exec *e, XnRlStats *out) {   // any thread; the counts one by one
  const uint64_t *from = (const uint64_t *)&e->rl; uint64_t *to = (uint64_t *)out;
  for (size_t k = 0; k < sizeof *out / sizeof *to; k++) to[k] = __atomic_load_n(&from[k], __ATOMIC_RELAXED);
}
void execRtLateReport(Exec *e, const char *why) {
  XnRlStats s; execRtLateStats(e, &s);
  if (!s.seen) return;
#define U(x) (unsigned long long)(s.x)
  fprintf(stderr, "[RT_LATE] %s: streams=%llu cuts=%llu seconds=%llu at_exit=%llu open=%llu orphans=%lld first_failed=%llu; ended by shadow=%llu; "
          "wait=%llu rays=%llu builds=%llu bytes=%llu home=%llu edit=%llu read=%llu cpu=%llu all=%llu; present=%llu dry=%llu limit=%llu off=%llu; "
          "whole: no_shadow=%llu no_job=%llu op=%llu tex=%llu queue=%llu batch=%llu state=%llu stopped=%llu; uploads_passed=%llu early=%llu longest=%.3f ms mean=%.3f ms\n",
          why, U(seen), U(cuts), U(seconds), U(at_exit), U(open), (long long)(s.cuts - s.seconds - s.at_exit - s.open), U(first_failed), U(ends[XN_RL_SHADOW]),
          U(ends[XN_RL_WAIT]), U(ends[XN_RL_RAYS]), U(ends[XN_RL_BUILDS]), U(ends[XN_RL_BYTES]), U(ends[XN_RL_HOME]), U(ends[XN_RL_EDIT]), U(ends[XN_RL_READ]), U(ends[XN_RL_CPU]), U(ends[XN_RL_ALL]),
          U(ends[XN_RL_PRESENT]), U(ends[XN_RL_DRY]), U(ends[XN_RL_LIMIT]), U(ends[XN_RL_OFF]),
          U(refs[XN_RL_NO_SHADOW]), U(refs[XN_RL_NO_JOB]), U(refs[XN_RL_OP]), U(refs[XN_RL_TEX]), U(refs[XN_RL_QUEUE]), U(refs[XN_RL_BATCH]), U(refs[XN_RL_STATE]), U(refs[XN_RL_STOPPED]),
          U(uploads), U(early), (double)s.max_ns / 1e6, s.cuts ? (double)s.sum_ns / 1e6 / (double)s.cuts : 0.0);
#undef U
}
static Item *next(Exec *e, int maint_reads) {
  __atomic_store_n(&e->draw_arrival, 0, __ATOMIC_RELAXED);
  uint64_t maint_min = maint_reads ? UINT64_MAX : min_maint_conv_seq_locked(e);
  Queue *best = NULL;
  for (uint32_t q = maint_reads ? MAINT : 0; q <= MAINT; q++) {
    Item *i = e->queue[q].head; if (!i || (best && best->head->arrival < i->arrival)) continue;
    if (maint_reads && i->kind != READ) continue;
    if (i->map_busy_wait || i->rt_late == XN_RL_HELD) continue;   // waiting for the slot.busy holder to drain
    if (__builtin_expect(e->gate && !i->ahead && !i->rt_late, 0)) continue;   // RT_LATE: a stream that has begun is ended behind a shut gate too
    // A non-map title SUBMIT waits for any earlier MAINT conversion (e.g. device-global sync_tex_all) without blocking
    // SIGNAL/PRESENT/MAPS or using need_lane.
    if (!maint_reads && q < MAPS && i->kind == SUBMIT && i->need_maint_seq && i->need_maint_seq >= maint_min) continue;
    if (held(e, i)) { if (!i->held && i->kind != PRESENT) i->held = 1, e->n.waits_held++; continue; }
    best = &e->queue[q];
  }
  // A title's page mapping (CopyPageMappingsBatchX on its own queue) runs as soon as its queue lets it, not behind older work of other
  // queues. A console runs each queue on its own engine, so the mapping lands long before a backlog of draws queued earlier on another
  // queue; those draws read descriptors the title wrote after the mapping and expect its pages. Run strictly by arrival they sample the
  // texture's dummy, black, for a frame or two. Order within the mapping's queue is unchanged, and nothing on other queues orders against
  // it without a wait. Never ahead of an older CONVERT whose VA footprint overlaps this map_only edit: a remap must not overtake an
  // earlier upload/export on the same VA.
  if (!maint_reads && best) {
    for (uint32_t q = 0; q < MAPS; q++) {
      Item *i = e->queue[q].head;
      if (!i || i->map_busy_wait || &e->queue[q] == best || i->kind != SUBMIT || !map_only(i->stream)) continue;
      if (__builtin_expect(e->gate && !i->ahead, 0)) continue;
      if (best->head->kind == SUBMIT && map_only(best->head->stream) && best->head->arrival < i->arrival) continue;
      if (map_leap_blocked_locked(e, i)) continue;
      best = &e->queue[q];
    }
  }
  if (__builtin_expect(e->rl_item != NULL, 0) && !maint_reads) {
    Item *const l = e->rl_item;
    const uint32_t why = rl_ends_locked(e, best ? best->head : NULL);
    if (best && (why == XN_RL_ENDS || why == XN_RL_RAYS || why == XN_RL_SHADOW)) rl_check_locked(e, best->head, why == XN_RL_RAYS ? "rays" : why == XN_RL_SHADOW ? "shadow" : "passes");
    if (rl_end_locked(e, why) && e->queue[l->queue].head == l) best = &e->queue[l->queue];
  }
  // A read-only lazy SRV revive/upload on MAINT runs ahead of older queued non-map title SUBMITs
  // (and non-conflicting MAINT items) so materialize_lazy -> upload -> patchViewRows executes
  // atomically in one GPU ticket before queued draws can sample an all-zero or dummy texture.
  // Respects older overlapping map_only edits and any older CONVERT touching the same texture or VA.
  Item *spliced = NULL;
  if (!maint_reads && best && __builtin_expect(e->maint_revive_queued > 0, 0) &&
      best->head->kind == SUBMIT && !map_only(best->head->stream)) {
    Item **const pp = revive_first_locked(e, 0);
    if (pp) {
      Item *const m = *pp;
      *pp = m->next;
      at_set(pp);
      if (!m->next) e->queue[MAINT].tail = pp;
      m->next = NULL;
      spliced = m;
      __atomic_add_fetch(&e->n.uploads_ahead, 1u, __ATOMIC_RELAXED);
    }
  }
  Item *i;
  if (spliced) {
    i = spliced;
  } else {
    if (!best) return NULL;
    i = best->head; if (!(best->head = i->next)) best->tail = &best->head;
    at_set(&best->head);
  }
  (void)item_left_locked(e, i);
  if (__builtin_expect(rl_on(), 0) && (i->kind == WAIT || i->kind == WAIT_LABEL) && i->queue < QUEUES) e->rl_waits[i->queue][e->rl_nwaits[i->queue]++ & 3u] = *i;
  if (__builtin_expect(rl_on(), 0) && i->kind == SUBMIT && i->queue < MAPS && !e->queue[i->queue].hw_class && rl_shadow(i->stream)) e->rl_shadows++;
  if (__builtin_expect(e->rl_item != NULL, 0) && i->kind == CONVERT) RL_INC(e, uploads);
  if (__builtin_expect(e->up_idx_check, 0) && i->queue == MAINT) up_lists_verify_locked(e);
  if (i->kind == SUBMIT && i->stream->nmaps) e->map_taken = 1;   // in no queue now, and not in the page table yet
  if (i->queue == MAINT && e->maint_tail_item == i) e->maint_tail_item = NULL;
  if (i->queue == MAINT && i->kind == CONVERT) {
    if (i->revive_prio && e->maint_revive_queued > 0) e->maint_revive_queued--;
    else if (!i->revive_prio && i->conv_scope == CONV_SCOPE_UPLOAD) {
      uint32_t cur = __atomic_load_n(&e->maint_norm_upload_queued, __ATOMIC_RELAXED);
      if (cur > 0) __atomic_store_n(&e->maint_norm_upload_queued, cur - 1u, __ATOMIC_RELAXED);
    }
  }
  if (i->kind != READ && i->kind != FAIL_PRODUCER && i->kind != RESET_QUEUE && e->non_read_queued > 0) e->non_read_queued--;
  if (i->kind == CONVERT) {
    i->conv_tag = ++e->conv_tag_next;
    conv_vas_add_locked(e, i->conv_tag, i->jobs, i->n, i->queue == MAINT);
  }
  // Snapshot MAINT upload failure coverage & prune under e->lock at dequeue: otherwise a concurrent execBatchEnd() in the lock gap before
  // run_batched() could prune it first.
  if (i->kind == SUBMIT && i->queue < MAPS && i->need_maint_seq > i->maint_lo) {
    i->maint_upload_failed = (uint8_t)take_maint_fail_for_submit_locked(e, i);
  }
  // Apply WAIT fence sync (or propagate producer failure) atomically under the same e->lock that
  // verified !held(e, i) so a concurrent execFenceSet() reset cannot race with run_batched().
  if (i->kind == WAIT) {
    if (i->fence && i->fence->queued_waits > 0u) { i->fence->queued_waits--; wait_left(e, i->fence, i->queue); }
    if (i->failed || (i->reset_seq == i->fence->reset_seq && fence_span_failed_locked(i->fence, i->value))) {
      i->failed = 1;
      best->dep_failed = 1;
      best->producer_failed = 1;
      best->dep_signaled = 0;
    } else {
      wait_fence_sync_locked(best, i);
    }
  } else if (i->kind == WAIT_LABEL) {
    if (i->met) {
      i->failed = 0;
    } else if (i->failed) {
      best->dep_failed = 1;
      best->producer_failed = 1;
      best->dep_signaled = 0;
    }
  }
  rb_note_locked(e, i->arrival);
  if (!e->running_arrival || i->arrival < e->running_arrival) __atomic_store_n(&e->running_arrival, i->arrival, __ATOMIC_RELEASE);
  // Only a submission with the edge above (need_maint_seq): for others earlier conversions can still be queued.
  if (i->kind == SUBMIT && i->queue < MAPS && !map_only(i->stream)) __atomic_store_n(&e->draw_arrival, i->arrival, __ATOMIC_RELAXED);
  return i;
}
// Several items in one ticket (exec's thread only; open_ticket guarded by e->lock).
static inline uint32_t hw_outstanding_count(const Exec *e, uint32_t hw) {
  if (e->dev.hw_outstanding) return e->dev.hw_outstanding(e->dev.self, hw);
  // Exec-thread fallback when mock/test device leaves hw_outstanding == NULL (exec thread is the sole writer of hw_committed).
  if (hw < EXEC_HW_QUEUES) {
    const uint64_t comm = e->hw_committed.ev[hw];
    const uint64_t done = (hw == 0u && e->dev.hw0_done) ? e->dev.hw0_done(e->dev.self) : execEnded((Exec *)e);
    return comm > done ? 1u : 0u;
  }
  return 0u;
}
static int batch_flush_reason_for(const Exec *e, const TicketBatch *b, uint32_t hw, const HwSync *req) {
  if (!b->open) return -1;
  if (b->hw != hw) return FLUSH_HW_SWITCH;
  // Flush an already-open HW0 TicketBatch whenever host->GPU promotions are pending so the next ticket's begin() calls
  // memGpuSubmitEx(skip_decouple_ops=0) and drains promote_q before the GPU reads.
  if (e->mem && memHasPendingPromote(e->mem)) return FLUSH_MAP_SYNC;
  if (req) {
    for (uint32_t h = 0; h < e->n_hw; h++)
      // Same-HW-queue (h == hw) wait is elided: a single MTL4CommandQueue preserves strict FIFO order.
      if (h != hw && req->ev[h] > b->wait_sync.ev[h]) return FLUSH_CROSS_WAIT;
  }
  return -1;
}
static uint32_t conv_jobs_cap(const Exec *e, const TicketBatch *b, int up_item);
static uint32_t conv_items_cap(const Exec *e, const TicketBatch *b, int up_item);
static int batch_needs_flush_for(const Exec *e, const TicketBatch *b, uint32_t hw, const HwSync *req) {
  return batch_flush_reason_for(e, b, hw, req) >= 0;
}
// The first peer HW queue (h != hw) whose requirement is newer than the open batch's wait (-1: none), the queue a FLUSH_CROSS_WAIT of b
// for req is about.
static int batch_xwait_hw(const Exec *e, const TicketBatch *b, uint32_t hw, const HwSync *req) {
  for (uint32_t h = 0; h < e->n_hw && h < EXEC_HW_QUEUES; h++)
    if (h != hw && req->ev[h] > b->wait_sync.ev[h]) return (int)h;
  return -1;
}
// Only run_batched can promise the backend that no further work will be
// appended. It keeps the final stream pinned through commit_checked.
int execSealBatch(Exec *e, uint64_t ticket) {
  TicketBatch *b = &e->batch;
  if (!b->open || b->ticket != ticket || b->hw || b->sealed || b->has_conv_readback ||
      xnrecOn()) return 0;
  b->sealed = 1;
  return 1;
}
// Something that asked for req joins the open batch, whose wait covers it: only HwSync.less can grow.
static void wait_joins(Exec *e, TicketBatch *b, const HwSync *req) {
  for (uint32_t h = 0; req && h < EXEC_HW_QUEUES; h++) if (req->less[h] > e->open_wait.less[h]) e->open_wait.less[h] = b->wait_sync.less[h] = req->less[h];
}
static int open_batch(Exec *e, TicketBatch *b, uint32_t hw, const HwSync *req) {
  XN_EX_SCOPE(XN_EX_BEGIN);
  if (b->open) {
    if (b->hw == 0u) open_note_submit_ns(e, e->cur_item_submit_ns);
    wait_joins(e, b, req);
    return 1;
  }
  if (!begin(e, hw, req)) return 0;
  b->open = 1; b->sealed = 0;
  b->hw = e->open_hw;
  b->wait_sync = e->open_wait;
  b->ticket = e->open_ticket;
  b->queues_mask = 0; b->touched_maint = 0; b->touched_pub = 0; b->touched_rt = 0; b->has_conv_readback = 0; b->only_revive_uploads = 0; b->only_ds_early = 0;
  b->up_maint = 0;
  b->items = 0; b->ops = 0; b->draws = 0; b->conv_jobs = 0; b->upload_bytes = 0; b->revive_wait_start_ns = 0; b->clock_labels = 0; b->time_slots = 0;
  b->open_start_ns = b->hw == 0u ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0ull;
  b->nsubs = 0; b->nconvs = 0; b->nlabels = 0; b->nsignals = 0;
  return 1;
}
static int batch_signals_need_flush_locked(const Exec *e, const TicketBatch *b, int *out_wait, int *out_cpu) {
  int w = 0, c = 0;
  for (uint32_t k = 0; k < b->nsignals; k++) {
    const ExecFence *sf = b->signals[k].fence;
    if (sf->queued_waits > 0u) w = 1;
    if (sf->notes != NULL || __atomic_load_n(&sf->poll_flush, __ATOMIC_ACQUIRE) != 0u) c = 1;
    const uint32_t sq = b->signals[k].queue;
    if (sq <= MAINT) {
      const Item *qh = e->queue[sq].head;
      if (qh && (qh->kind == WAIT || qh->kind == WAIT_LABEL)) w = 1;
    }
    if (w && c) break;
  }
  if (out_wait) *out_wait = w;
  if (out_cpu) *out_cpu = c;
  return w || c;
}
static void finish_item(Exec *e, uint64_t pending, uint32_t kind) {
  pthread_mutex_lock(&e->lock);
  __atomic_store_n(&e->running_arrival, pending, __ATOMIC_RELEASE);
  const int post_now = resolve_deferred(e, kind);
  pthread_mutex_unlock(&e->lock);
  if (post_now) e->dev.post(e->dev.self);
}
static void finish_unbatched(Exec *e, uint64_t pending) { finish_item(e, pending, XN_TK_WALK_ITEM); }
// Who needs the cut at a signal of f, or at the batch's deferred ones (exec's thread, e->lock).
static uint32_t fence_waiter_locked(const TicketBatch *b, const ExecFence *f) {
  if (f->notes || __atomic_load_n(&f->poll_flush, __ATOMIC_ACQUIRE)) return XN_TK_CPU;
  for (uint32_t h = 0; h <= EXEC_HW_QUEUES; h++) if (h != b->hw && f->waits_on[h]) return XN_TK_OTHER;
  return f->queued_waits ? XN_TK_SAME : XN_TK_ORDER;
}
static uint32_t batch_waiter_locked(const Exec *e, const TicketBatch *b) {
  uint32_t most = XN_TK_ORDER;
  for (uint32_t k = 0; k < b->nsignals; k++) {
    uint32_t w = fence_waiter_locked(b, b->signals[k].fence);
    const Item *h = b->signals[k].queue <= MAINT ? e->queue[b->signals[k].queue].head : NULL;
    if (w < XN_TK_HEAD && h && (h->kind == WAIT || h->kind == WAIT_LABEL)) w = XN_TK_HEAD;
    if (w > most) most = w;
  }
  return most;
}
// flush_batch's retire_hold release (under e->lock): 1 when execFinish should be posted (t or the next ticket ended).
static int release_retire_hold_locked(Exec *e, uint64_t t) {
  e->retire_hold = 0;
  const int wake_fin = (e->state[t % EXEC_FLIGHT] == 2) ||
                       (e->ended < e->committed && e->state[(e->ended + 1) % EXEC_FLIGHT] == 2);
  pthread_cond_broadcast(&e->moved);
  return wake_fin;
}
// A view row names a texture that i writes (e->lock, which execMarkRowPublished holds too: a row made later brings the ticket back).
static int shown_by_row(const Item *i) {
  for (uint32_t k = 0; k < i->n; k++) {
    ExecObject *o = execObject(i->jobs[k].texture), *root = up_root(o);
    if (o && atomic_load_explicit(&o->row_pub_arrival, memory_order_acquire)) return 1;
    if (root && atomic_load_explicit(&root->row_pub_arrival, memory_order_acquire)) return 1;
  }
  return 0;
}
static uint64_t flush_batch(Exec *e, TicketBatch *b, uint64_t pending, FlushReason reason) {
  XN_EX_SCOPE(XN_EX_COMMIT);
  const uint32_t why = reason == FLUSH_FENCE_SIG && b->fence_why ? b->fence_why : (uint32_t)reason;
  b->fence_why = 0;
  if (!b->open) return 0;
  if (b->hw == 0u) {
    const uint32_t r = (uint32_t)reason < FLUSH_REASON_N ? (uint32_t)reason : (uint32_t)FLUSH_OTHER;
    __atomic_add_fetch(&e->hw0_flush_total, 1ull, __ATOMIC_RELAXED);
    __atomic_add_fetch(&e->hw0_flush_reason[r], 1ull, __ATOMIC_RELAXED);
  }
  // Finalize any pending ticket encoders before the backend commit so a mandatory nil-encoder failure aborts cleanly without GPU enqueue
  // and delivers 0 to conversion callbacks.
  int pre_halted = (dead_load(e) || submit_halted_load(e)) ? 1 : 0;
  int batch_enc_fail = (!pre_halted && e->dev.encode_failed && e->dev.encode_failed(e->dev.self)) ? 1 : 0;
  int dev_pub = (!pre_halted && !batch_enc_fail && e->dev.take_global_sync && e->dev.take_global_sync(e->dev.self)) ? 1 : 0;
  pthread_mutex_lock(&e->lock);
  int halted = (pre_halted || dead_load(e) || submit_halted_load(e)) ? 1 : 0;
  uint64_t t = ++e->committed;
  rb_commit_locked(e, t);
  uint32_t hw = e->open_hw;
  int open_barrier = e->open_barrier;
  int open_used_map_q = e->open_used_map_q;
  int open_pub_global = e->open_pub_global;
  int open_rt = e->open_rt;
  HwSync open_wait = e->open_wait;
  e->open_ticket = 0;
  e->state[t % EXEC_FLIGHT] = 1;
  e->n.tickets++;
  // Hold execFinish() from retiring ticket t until sync/label publication and on_commit callbacks complete.
  e->retire_hold = t;
  pthread_mutex_unlock(&e->lock);

  XnBurstFrame *const bf = xnBurstFrame();
  const uint32_t flying = bf ? hw_outstanding_count(e, hw) : 0u;
  int submitted = 0;
  if (halted) {
    if (e->dev.abort_ticket) e->dev.abort_ticket(e->dev.self, "submission halted");
    else execTicketEnded(e, t, 1, "submission halted", 0u, 0u);
  } else if (batch_enc_fail) {
    e->dev.commit(e->dev.self);
  } else if (e->dev.commit_checked) {
    submitted = e->dev.commit_checked(e->dev.self) ? 1 : 0;
  } else {
    e->dev.commit(e->dev.self);
    submitted = 1;
  }
  if (__builtin_expect(e->rl_second == t, 0)) { e->rl_second = 0; rl_second_over(e, submitted); }
  if (bf && submitted) xnTicketWhy(&bf->tk, hw, why, flying);
  if (xnrecOn()) {
    XnrecTicket r = {t, b->queues_mask, (b->touched_maint ? XNREC_TC_MAINT : 0u) | (submitted ? XNREC_TC_SUBMITTED : 0u)};
    xnrecEmit(XNREC_TICKET_COMMIT, &r, sizeof r);
    xnrecTicketItems(t);
  }

  // A batch with no conversions has no on_commit callback to order before the retire_hold release, so the release joins the publication
  // critical section below: one e->lock round trip fewer, and nothing runs between the two.
  const int fold_retire = (b->nconvs == 0u);
  int wake_fin = 0;
  // Publish sync/labels strictly tied to actual GPU enqueue decision (never if aborted by submit_halted).
  if (submitted) {
    pthread_mutex_lock(&e->lock);
    // Stamp only conversions actually encoded in this batch, in one linear pass.
    conv_vas_stamp_batch_locked(e, b->convs, b->nconvs, t);
    hwsync_set(&e->hw_committed, hw, t);
    e->tk_hw[t % EXEC_FLIGHT] = (uint8_t)(hw + 1u);
    if (open_barrier && !open_used_map_q && t > e->edit_sync_ticket) e->edit_sync_ticket = t;
    HwSync out = open_wait; hwsync_set(&out, hw, t);
    for (uint32_t q = 0; q < QUEUES; q++) {
      if (b->queues_mask >> q & 1u) {
        if (e->queue[q].ticket < t) e->queue[q].ticket = t;
        hwsync_merge(&e->queue[q].sync, &out);
      }
    }
    int for_row = 0;   // t would have been left out if no row named its textures
    if (b->touched_maint) {
      if (e->queue[MAINT].ticket < t) e->queue[MAINT].ticket = t;
      int defer_ds_hw2 = (hw == 2u && b->only_ds_early && !b->touched_pub && !open_pub_global && !dev_pub && b->nconvs > 0);
      if (defer_ds_hw2) {
        for (uint32_t k = 0; k < b->nconvs && defer_ds_hw2; k++) {
          const Item *ci = b->convs[k].it;
          // A texture that a row names can be read by the next draw, which does not wait for a ticket that is left out. The game may
          // have been told of its bytes already: dstorage.c publishes a status without the hook while more requests are queued.
          if (ci->arrival <= e->ds_early_vis_arrival) defer_ds_hw2 = for_row = 0;
          else if (shown_by_row(ci)) { defer_ds_hw2 = 0; for_row = 1; }
        }
      }
      if (defer_ds_hw2) {
        // Keep ds_early HW2 tickets out of global MAINT.sync.ev[2] until guest-visibility promotion; stamp per-texture & root
        // last_upload_hw2_ev so explicit consumers wait on GPU-private d->hw[2]->event.
        HwSync out_no2 = out;
        out_no2.ev[2] = 0;
        hwsync_merge(&e->queue[MAINT].sync, &out_no2);
        if (t > e->ds_early_hw2_pending) {
          e->ds_early_hw2_pending = t;
          __atomic_store_n(&e->ds_early_hw2_pending_atomic, t, __ATOMIC_RELEASE);
        }
        __atomic_add_fetch(&e->ds_early_hw2_deferred, 1ull, __ATOMIC_RELAXED);
        for (uint32_t k = 0; k < b->nconvs; k++) {
          const Item *ci = b->convs[k].it;
          for (uint32_t ji = 0; ji < ci->n; ji++) {
            ExecObject *obj = execObject(ci->jobs[ji].texture);
            if (!obj) continue;
            uint64_t cur = atomic_load_explicit(&obj->last_upload_hw2_ev, memory_order_relaxed);
            while (t > cur && !atomic_compare_exchange_weak_explicit(&obj->last_upload_hw2_ev, &cur, t,
                                                                     memory_order_release, memory_order_relaxed)) {}
            if ((obj->view || obj->lazy) && obj->parent) {
              ExecObject *root = execObject(obj->parent);
              if (root) {
                uint64_t rcur = atomic_load_explicit(&root->last_upload_hw2_ev, memory_order_relaxed);
                while (t > rcur && !atomic_compare_exchange_weak_explicit(&root->last_upload_hw2_ev, &rcur, t,
                                                                          memory_order_release, memory_order_relaxed)) {}
              }
            }
          }
        }
      } else {
        hwsync_merge(&e->queue[MAINT].sync, &out);
      }
    }
    if (e->pub_on) {
      const uint64_t w = open_wait.ev[2];
      e->early_row[t % EXEC_FLIGHT] = (uint8_t)for_row;
      e->early_kept += (uint64_t)for_row;
      if (hw == 0u && b->nsubs && w > e->early_seen) {   // the same one again costs nothing
        e->early_seen = w;
        if (w > e->ended && e->state[w % EXEC_FLIGHT] == 1 && e->early_row[w % EXEC_FLIGHT]) e->early_waited++;
      }
    }
    if (b->touched_pub || open_pub_global || dev_pub) {
      if (e->pub_ticket < t) e->pub_ticket = t;
      hwsync_merge(&e->pub_sync, &out);
    }
    if (b->touched_rt || open_rt) {
      hwsync_merge(&e->rt_sync, &out);
    }
    for (uint32_t k = 0; k < b->nlabels; k++) apply_label_locked(e, &b->labels[k], t, &out);
    if (fold_retire) wake_fin = release_retire_hold_locked(e, t);
    pthread_mutex_unlock(&e->lock);
  } else {
    pthread_mutex_lock(&e->lock);
    int dropped_va = 0;
    for (uint32_t k = 0; k < b->nconvs; k++) {
      mark_convert_failed_locked(e, b->convs[k].it);
      if (b->convs[k].prev_ticket) {
        conv_vas_stamp_tag_locked(e, b->convs[k].it->conv_tag, b->convs[k].prev_ticket);
        dropped_va |= conv_vas_prune_locked(e, e->ended);
      } else {
        dropped_va |= conv_vas_drop_tag_locked(e, b->convs[k].it->conv_tag);
      }
    }
    // Aborted title SUBMITs in this batch fail anyway: prune unreachable MAINT failures.
    if (b->nsubs > 0) {
      if (!dead_load(e) && !submit_halted_load(e)) {
        for (uint32_t k = 0; k < b->nsubs; k++) {
          uint32_t sq = b->subs[k].it->queue;
          if (sq < QUEUES) e->queue[sq].producer_failed = 1;
        }
      }
      maint_upload_fails_prune_locked(e);
    }
    if (dropped_va) notify_va_progress_locked(e);
    if (fold_retire) wake_fin = release_retire_hold_locked(e, t);
    pthread_mutex_unlock(&e->lock);
  }

  // Fire convert on_commit callbacks before releasing retire_hold so wb_ticket is visible before texEnded(t) can run.
  for (uint32_t k = 0; k < b->nconvs; k++) {
    Item *ci = b->convs[k].it;
    int conv_failed = (b->convs[k].failed || !submitted) ? 1 : 0;
    if (ci->on_commit) { ci->on_commit(ci->on_commit_ctx, conv_failed ? 0 : t); ci->on_commit = NULL; }
  }

  if (!fold_retire) {
    pthread_mutex_lock(&e->lock);
    wake_fin = release_retire_hold_locked(e, t);
    pthread_mutex_unlock(&e->lock);
  }
  if (wake_fin) e->dev.post(e->dev.self);

  for (uint32_t k = 0; k < b->nconvs; k++) {
    Item *ci = b->convs[k].it;
    if (ci->done) {
      pthread_mutex_lock(&e->lock);
      // Wait for submitted ticket `t` (or prior split segment ticket) even on partial scoped failure so any valid sibling to_title writeback completes on GPU.
      uint64_t wait_t = (submitted && t > 0) ? t : b->convs[k].prev_ticket;
      *ci->done = wait_t ? wait_t : ~0ull;
      pthread_cond_broadcast(&e->moved);
      pthread_mutex_unlock(&e->lock);
    }
    free(ci->jobs);
    free(ci);
  }
  BatchSignal sigs[EXEC_BATCH_MAX_SIGNALS];
  uint32_t nsigs = b->nsignals;
  uint32_t touched_sub[QUEUES];
  if (nsigs > 0u) {
    memcpy(sigs, b->signals, nsigs * sizeof sigs[0]);
    b->nsignals = 0u;
    for (uint32_t qk = 0; qk < QUEUES; qk++) touched_sub[qk] = UINT32_MAX;
  }
  for (uint32_t k = 0; k < b->nsubs; k++) {
    BatchSub *bs = &b->subs[k];
    int s_ok = submitted;
    if (submitted && bs->it->sum != sum(bs->s)) {
      execFault(e, "stream-touched", "queue %u submission %llu", bs->it->queue, (unsigned long long)bs->it->number);
      pthread_mutex_lock(&e->lock);
      if (bs->it->queue < QUEUES) e->queue[bs->it->queue].producer_failed = 1;
      pthread_mutex_unlock(&e->lock);
      if (nsigs > 0u && bs->it->queue < QUEUES && k < touched_sub[bs->it->queue])
        touched_sub[bs->it->queue] = k;
      s_ok = 0;
    }
    call_stream_done(bs->s, s_ok, s_ok ? t : 0);
    free(bs->it);
  }
  b->open = 0; b->nsubs = 0; b->nconvs = 0; b->nlabels = 0; b->draws = 0; b->conv_jobs = 0; b->has_conv_readback = 0;
  if (nsigs > 0u) {
    const int is_dead = dead_load(e) ? 1 : 0;
    const int is_halted = submit_halted_load(e) ? 1 : 0;
    for (uint32_t k = 0; k < nsigs; k++) {
      const BatchSignal *sg = &sigs[k];
      const int sig_failed = (!submitted && !is_dead && !is_halted) ||
                             (submitted && sg->queue < QUEUES && touched_sub[sg->queue] < sg->sub_idx);
      if (sig_failed) {
        Note *wake = NULL, **wake_tail = &wake;
        pthread_mutex_lock(&e->lock);
        if (__atomic_load_n(&sg->fence->in_open_batch, __ATOMIC_RELAXED) > 0u) {
          uint32_t rem = __atomic_sub_fetch(&sg->fence->in_open_batch, 1u, __ATOMIC_RELEASE);
          if (rem == 0u) __atomic_store_n(&sg->fence->poll_flush, 0u, __ATOMIC_RELEASE);
        }
        fail_fence_locked(e, sg->fence, sg->value, sg->reset_seq, 0, &wake_tail);
        pthread_mutex_unlock(&e->lock);
        run_failed_notes(wake);
      } else {
        const int defer_fail = (!submitted && is_halted && !is_dead) ? 1 : 0;
        due_ex(e, (Due){.ticket = defer_fail ? t : 0, .value = sg->value, .cpu_seq = sg->cpu_seq,
                        .reset_seq = sg->reset_seq, .fence = sg->fence, .queue = sg->queue,
                        .failed = defer_fail}, 1);
      }
    }
  }
  finish_item(e, pending, XN_TK_WALK_TICKET);
  return submitted ? t : 0;
}
// Conservative upper bound on ordinary (non-clock) timestamp slots a single EXEC_TIMES stream
// can emit in exec_metal.m (2 slots per Metal encoder):
// - Up to 2 encoders (4 slots) per planned encoder (e.g. indirect-draw pre-clamp work + render).
// - Up to 2 encoders (4 slots) per encoder-splitting work op (CLEAR, LABEL incl. clock labels,
//   COPY, RESOLVE, BUILD_AS, COPY_AS).
// - Up to (ntargets * 2 + 2) slots per drawless EXEC_OP_PASS deferred into pendingClears.
// - +4 slots headroom for submission-boundary shut() + trailing clear flush.
static uint32_t stream_max_time_slots(const ExecStream *s, uint32_t encoders) {
  if (!(s->flags & EXEC_TIMES)) return 0u;
  uint32_t slots = encoders * 4u + 4u;
  for (uint32_t k = 0; k < s->nops; k++) {
    ExecOp o = s->ops[k];
    switch (o.op) {
    case EXEC_OP_CLEAR:
    case EXEC_OP_LABEL:
    case EXEC_OP_COPY:
    case EXEC_OP_RESOLVE:
    case EXEC_OP_QUERY_ZERO:
    case EXEC_OP_BUILD_AS:
    case EXEC_OP_COPY_AS:
      slots += 4u;
      break;
    case EXEC_OP_PASS:
      if (s->passes && o.at < s->npasses) {
        const ExecPass *p = &s->passes[o.at];
        if (p->draws == 0u) {
          uint32_t ntargets = (p->depth.texture || p->stencil.texture) ? 1u : 0u;
          for (int c = 0; c < 8; c++) if (p->color[c].texture) ntargets++;
          slots += ntargets * 2u + 2u;
        }
      }
      break;
    default:
      break;
    }
  }
  return slots;
}
// May a program run through pipeline h write a texture through a bindless UAV row? Unknown (no such live pipeline, or no compiled store
// summary) is yes. The summary is the union over the program's stages (VS/MS + PS, or CS: gfx_pso.c attachStageBindSlots) and has
// XN_STAGE_STORES_IMG for every image_store and image_atomic (gpuc reflection). Native-bind, class and pack variants run the same guest
// program.
static int pipe_may_write_tex(ExecHandle h) {
  const ExecObject *po = h ? execObject(h) : NULL;
  if (!po || (po->kind != EXEC_PIPE_COMPUTE && po->kind != EXEC_PIPE_GRAPHICS)) return 1;
  const uint32_t ss = po->stage_stores;
  return !(ss & XN_STAGE_STORES_KNOWN) || (ss & XN_STAGE_STORES_IMG) != 0u;
}
// Does [from, to) of s hold a shader op that may write a texture through a UAV row (see tk_texw)?
static int ops_may_write_tex(const ExecStream *s, uint32_t from, uint32_t to) {
  for (uint32_t k = from; k < to; k++) {
    const ExecOp o = s->ops[k];
    if (o.op == EXEC_OP_LIST) return 1;
    if (o.op == EXEC_OP_DISPATCH) {
      if (!s->dispatches || o.at >= s->ndispatches || pipe_may_write_tex(s->dispatches[o.at].pipeline)) return 1;
    } else if (o.op == EXEC_OP_PASS) {
      if (!s->passes || o.at >= s->npasses) return 1;
      const ExecPass *p = &s->passes[o.at];
      if (p->draws && (!s->draws || p->first_draw > s->ndraws || p->draws > s->ndraws - p->first_draw)) return 1;
      for (uint32_t d = p->first_draw; d < p->first_draw + p->draws; d++)
        if (pipe_may_write_tex(s->draws[d].pipeline)) return 1;
    }
  }
  return 0;
}
// dev.ops over [from, to) without the stripped labels.
static void dev_ops(Exec *e, const ExecStream *s, uint32_t encoders, uint32_t from, uint32_t to, uint32_t q, uint64_t number) {
  // The open ticket runs a guest shader (draw pass, dispatch, nested list): it may write any UAV view row.
  if (!__atomic_load_n(&e->rb_open_shd, __ATOMIC_RELAXED)) {
    for (uint32_t k = from; k < to; k++) {
      const uint32_t op = s->ops[k].op;
      if (op == EXEC_OP_PASS || op == EXEC_OP_DISPATCH || op == EXEC_OP_LIST) {
        __atomic_store_n(&e->rb_open_shd, 1, __ATOMIC_RELEASE);
        break;
      }
    }
  }
  if (!__atomic_load_n(&e->rb_open_texw, __ATOMIC_RELAXED)) {
    if (ops_may_write_tex(s, from, to)) __atomic_store_n(&e->rb_open_texw, 1, __ATOMIC_RELEASE);
  }
  // Exactly the raw writes gfx invalidates at put (gfx_queue.c), plus map ops as "anything". AS builds / copies as gfx's [dst_va, dst_va
  // + 64 KiB) when dev.rt_only (the guest sees only the header and post-build query words there; exec_rt.m masks dst_va to 256 B, so the
  // span starts at that floor), else (or with no dst_va / an index out of range / a VA past 40 bits) "anything".
  for (uint32_t k = from; k < to; k++) {
    const ExecOp o = s->ops[k];
    switch (o.op) {
    case EXEC_OP_COPY: {
      const ExecCopy *c = &s->copies[o.at];
      if ((c->kind == EXEC_COPY_MEMORY || c->kind == EXEC_COPY_FILL || c->kind == EXEC_COPY_FROM_TEXTURE) && c->to_va)
        rw_note(e, c->to_va, c->bytes ? c->bytes : 1u);
      break;
    }
    case EXEC_OP_CLEAR: { const ExecClear *c = &s->clears[o.at]; if (!c->texture && c->to_va) rw_note(e, c->to_va, c->bytes ? c->bytes : 1u); break; }
    case EXEC_OP_RESOLVE: { const ExecResolve *r = &s->resolves[o.at]; if (r->to_va) rw_note(e, r->to_va, (uint64_t)(r->count ? r->count : 1u) * 8ull); break; }
    case EXEC_OP_LABEL: { const ExecLabel *l = &s->labels[o.at]; if (l->va) lbl_note(e, l->va, l->bytes ? l->bytes : 8u); break; }
    case EXEC_OP_BUILD_AS: case EXEC_OP_COPY_AS: {
      uint64_t dst = 0;
      if (e->dev.rt_only) {
        if (o.op == EXEC_OP_BUILD_AS) { if (s->build_as && o.at < s->nbuild_as) dst = s->build_as[o.at].dst_va; }
        else if (s->copy_as && o.at < s->ncopy_as) dst = s->copy_as[o.at].dst_va;
      }
      if (dst && dst < (1ull << 40)) rw_note(e, dst & ~0xffull, 65536ull + (dst & 0xffull));
      else rw_note(e, 0, UINT64_MAX);
      break;
    }
    case EXEC_OP_MAP: rw_note(e, 0, UINT64_MAX); break;
    default: break;
    }
  }
  e->dev.ops(e->dev.self, s, e->plan, encoders, from, to, q, number);
}
// A memory check probe's ring offsets, selected before its jobs and cleared after them, or when it bails out: they live in i->jobs,
// freed next, so the device must not keep them.
static void conv_h_dsts(Exec *e, const Item *i, int clear) {
  if (i->coh_hdst && !e->dev.h_dsts(e->dev.self, clear ? NULL : i->coh_hdst, clear ? 0 : i->n) && !clear)
    execFault(e, "coh-lane", "H probe offsets (%u jobs) refused", i->n);
}
// s's page count if it may share a fresh-map ticket, else 0.
static uint32_t async_group_pages(const ExecStream *s) {
  return s && s->done == map_async_done ? ((const ExecMapAsyncReq *)s->ctx)->group_pages : 0u;
}
static int can_group_maps_locked(Exec *e) {
  return !e->gate && !e->stop.armed && !e->cap.armed && !e->map_tap.fn && !e->test_item_run &&
         !dead_load(e) && !quit_load(e) && !submit_halted_load(e);
}
// The requests gathered so far as one map-only stream. Every run is disjoint from every other, every page of it is unmapped in the GPU
// table, and no physical page appears twice (seen: an open-addressing set of the group's pages).
typedef struct {
  uint32_t nr, np;              // runs, pages
  uint64_t lo, hi;              // hull of the runs
  ExecMap maps[MAPS_GROUP_RUNS];
  ExecOp ops[MAPS_GROUP_RUNS];
  uint32_t pages[MAPS_GROUP_PAGES], seen[2u * MAPS_GROUP_PAGES];
} MapsGroup;
static int maps_group_page_new(MapsGroup *g, uint32_t page) {
  const uint32_t mask = 2u * MAPS_GROUP_PAGES - 1u;
  _Static_assert((2u * MAPS_GROUP_PAGES & (2u * MAPS_GROUP_PAGES - 1u)) == 0u, "seen is a power of two");
  uint32_t k = (page * 0x9e3779b1u) >> 16 & mask;
  for (; g->seen[k] != MEM_NONE; k = (k + 1u) & mask) if (g->seen[k] == page) return 0;   // at most half full
  g->seen[k] = page;
  return 1;
}
// Appends s's runs. 0: s stays out, and so does everything after it (the group is a prefix of the queue); g's counts are
// then unchanged. s passed addresses(), and async_group_pages(s) != 0 fixed its shape.
static int maps_group_add(Exec *e, MapsGroup *g, const ExecStream *s) {
  const uint32_t neg = __atomic_load_n(&e->mf_neg, __ATOMIC_RELAXED);   // 0 outside the negative controls
  if (g->np + s->npage_list > MAPS_GROUP_PAGES || g->nr + s->nops > MAPS_GROUP_RUNS) {
    if (g->nr) MF_ADD(e, cap_split, 1);
    return 0;
  }
  uint32_t nr = g->nr, np = g->np;
  uint64_t lo = g->lo, hi = g->hi;
  for (uint32_t i = 0; i < s->nops; i++) {
    const ExecMap *m = &s->maps[s->ops[i].at];
    const uint64_t bytes = (uint64_t)m->pages * MEM_PAGE, end = bytes > UINT64_MAX - m->va ? UINT64_MAX : m->va + bytes;
    if (m->va < hi && lo < end && !(neg & XN_NEG_GROUP_OVERLAP))
      for (uint32_t k = 0; k < nr; k++) {
        if (!va_spans_overlap(g->maps[k].va, (uint64_t)g->maps[k].pages * MEM_PAGE, m->va, bytes)) continue;
        if (k < g->nr) MF_ADD(e, overlap_split, 1);   // an earlier request's run: this one maps the VA after it
        return 0;
      }
    if (m->va < lo) lo = m->va;
    if (end > hi) hi = end;
    for (uint32_t k = 0; k < m->pages; k++) {
      const uint32_t page = s->page_list[m->first_page + k];
      if (memGpuPageAt(e->mem, m->va + (uint64_t)k * MEM_PAGE) != MEM_NONE && !(neg & XN_NEG_GROUP_LIVE)) return 0;
      if (!maps_group_page_new(g, page)) return 0;
      g->pages[np + k] = page;
    }
    g->maps[nr] = (ExecMap){.va = m->va, .first_page = np, .pages = m->pages};
    g->ops[nr] = (ExecOp){EXEC_OP_MAP, nr};
    nr++; np += m->pages;
  }
  g->nr = nr; g->np = np; g->lo = lo; g->hi = hi;
  return 1;
}
// The executor is the only consumer. Sample a consecutive MAPS prefix while holding the queue lock, then validate and stage it outside
// the lock. Until begin() none of these edits are visible in the GPU page table.
// The prefix may hold multi-page and multi-run requests (async_group_pages). Every request is still checked on its own and must be all
// fresh and disjoint from the others, so the group's ticket is the one each request would have had alone (MAP_NARROW_FRESH, the same
// wait), and which of them maps first is not observable. Requests complete in queue order after the commit.
static int try_async_pages(Exec *e, Item *first) {
  enum { LIMIT = 32 };
  Item *items[LIMIT] = {first};
  uint32_t n = 1;
  const uint32_t first_pages = async_group_pages(first->stream);
  if (!e->dev.cancel_maps || xnrecOn() || !first_pages) return 0;
  pthread_mutex_lock(&e->lock);
  Queue *q = &e->queue[MAPS];
  // During a streaming burst the producer can be a few microseconds behind.
  // Only wait with GPU backlog and no competing work. Bound the whole prefix.
  uint64_t start = 0;
  while (can_group_maps_locked(e) && !e->drain_waiters && !e->batch_depth &&
         !__atomic_load_n(&e->revive_waiters, __ATOMIC_ACQUIRE) &&
         e->committed >= e->ended + 4 && e->non_read_queued < LIMIT - 1 &&
         first->arrival + e->non_read_queued == e->arrivals) {
    uint32_t count = 0, np = first_pages, nr = first->stream->nops, gp;
    for (Item *it = q->head; it && !it->ahead && (gp = async_group_pages(it->stream)) != 0u; it = it->next) {
      count++; np += gp; nr += it->stream->nops;
    }
    if (count != e->non_read_queued) break;
    if (np >= MAPS_GROUP_PAGES || nr >= MAPS_GROUP_RUNS) break;   // full, nothing to wait for
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!start) start = now;
    if (now - start >= 400000ull) break;
    struct timespec ts = {0, (long)(400000ull - (now - start))};
    e->sleeping = 1;
    int res; { XN_EX_SCOPE(XN_EX_IDLE); g_poke_wk.who = 0; XN_WT_SCOPE(XN_WT_EXEC_IDLE, 0, &g_poke_wk); res = pthread_cond_timedwait_relative_np(&e->work, &e->lock, &ts); }
    e->sleeping = 0;
    if (res || e->non_read_queued <= count) break;
  }
  if (q->head && can_group_maps_locked(e)) {
    // No leapfrog across an earlier queued conversion, held title item or
    // gate-inserted map. Leave those decisions to next().
    uint64_t cutoff = UINT64_MAX;
    for (uint32_t j = 0; j <= MAINT; j++) {
      Item *h = e->queue[j].head;
      if (j != MAPS && h && h->arrival < cutoff) cutoff = h->arrival;
    }
    for (Item *it = q->head; it && n < LIMIT && it->arrival < cutoff; it = it->next) {
      if (it->arrival != first->arrival + n || it->ahead || it->map_busy_wait || !async_group_pages(it->stream)) break;
      items[n++] = it;
    }
  }
  pthread_mutex_unlock(&e->lock);
  if (n < 2) return 0;
  MapsGroup g;
  g.nr = g.np = 0; g.lo = UINT64_MAX; g.hi = 0;
  _Static_assert(MEM_NONE == UINT32_MAX, "an all-ones page is MEM_NONE");
  memset(g.seen, 0xff, sizeof g.seen);   // MEM_NONE: free
  uint32_t multi = 0;
  for (uint32_t j = 0; j < n; j++) {
    const ExecStream *s = items[j]->stream;
    ExecRefusal bad;
    int dead = 0, ok = 1;
    if (j) {   // items[0] was checked by the caller
      ok = items[j]->sum == sum(s) && !execCheckAll(s, &bad, 1, 1, &dead);
      for (uint32_t k = 0; ok && k < s->nops; k++) ok = addresses(e, s, k);
    }
    if (!ok || !maps_group_add(e, &g, s)) { n = j; break; }
    if (s->npage_list > 1u) multi = 1;
  }
  if (n < 2) return 0;
  int fenced = 0;
  if (e->c.map_acquire) {
    if (!e->c.map_acquire(e->c.ctx, first->arrival, g.maps, g.nr)) {
      if (e->c.map_release) e->c.map_release(e->c.ctx, first->arrival);
      return 0;
    }
    fenced = 1;
  }
  uint64_t ticket = e->committed + 1;
  for (uint32_t j = 0; j < g.nr; j++) {
    if (memGpuMap(e->mem, g.maps[j].va, &g.pages[g.maps[j].first_page], g.maps[j].pages, ticket)) {
      // Retry each request normally so a scoped refusal cannot fail its neighbours.
      e->dev.cancel_maps(e->dev.self, ticket);
      if (fenced && e->c.map_release) e->c.map_release(e->c.ctx, first->arrival);
      return 0;
    }
  }
  pthread_mutex_lock(&e->lock);
  int take = can_group_maps_locked(e) && q->head == items[1];
  if (take) {
    q->head = items[n-1]->next;
    at_set(&q->head);
    if (!q->head) q->tail = &q->head;
    e->non_read_queued -= n - 1;
    // items[1..n-1] leave the queue here, not through next(); keep dq_hi complete (per-queue FIFO, so items[n-1] has the greatest
    // arrival; rb_open_lo is already <= items[0]'s).
    if (items[n-1]->arrival > e->dq_hi) e->dq_hi = items[n-1]->arrival;
    for (uint32_t j = 1; j < n; j++) e->edit_freed += item_left_locked(e, items[j]);
  }
  pthread_mutex_unlock(&e->lock);
  if (!take) {
    e->dev.cancel_maps(e->dev.self, ticket);
    if (fenced && e->c.map_release) e->c.map_release(e->c.ctx, first->arrival);
    return 0;
  }
  if (multi) { MF_ADD(e, multi_groups, 1); MF_ADD(e, multi_reqs, n); MF_ADD(e, multi_pages, g.np); }
  else { MF_ADD(e, single_groups, 1); MF_ADD(e, single_reqs, n); }

  ExecStream group = {.version = EXEC_VERSION, .nops = g.nr, .ops = g.ops, .nmaps = g.nr, .maps = g.maps,
                      .npage_list = g.np, .page_list = g.pages};
  int open = 0;
  uint64_t last = 0;
  int ok = map_run(e, MAPS, first->number, &group, 0, g.nr, &open, &last, 1, first->arrival, NULL, 0);
  if (fenced && e->c.map_release) e->c.map_release(e->c.ctx, first->arrival);
  if (ok && open) ok = commit_ex(e, MAPS, NULL, 0, 0, 1, NULL, NULL, &last, 0);
  if (ok) {
    pthread_mutex_lock(&e->lock);
    clear_queue_failed_locked(e, MAPS);
    pthread_mutex_unlock(&e->lock);
  }
  for (uint32_t k = 0; k < n; k++) {
    if (ok) call_stream_done(items[k]->stream, 1, last);
    else mark_queue_stream_failed_ex(e, MAPS, items[k]->stream, last);
    free(items[k]);
  }
  finish_unbatched(e, 0);
  return 1;
}
// May this producer-scoped fault readback (an execConvertSyncScoped CONVERT on MAINT) run on HW2, and on what. The sound all-HW wait
// (compute_all_hw_req) is replaced by exactly:
// - every in-flight submitted ticket with tk_lo <= rb_epoch: the coherence stamped every tracked GPU write to the jobs' storages with an
//   epoch read after its writer was put, so a ticket whose items all arrived later holds no write the readback must see (one that marks
//   later moves write_gen: xn_coh_touch_readback_done refuses it);
// - every in-flight convert whose VA overlaps a job or that converts the same texture (uploads, other exports); with rb_all_conv
//   (EXEC_RB_ALIAS_VA: the jobs' physical bytes have another guest VA) every in-flight convert, since one through the other VA writes or
//   reads the same bytes without overlapping a job's VA;
// - each job texture's (and parent's) last encoding ticket (PFV upgrade copies, object swaps);
// - the last page-edit ticket (HW0), as compute_all_hw_req does,
// each clamped to hw_committed. Not pub_sync nor MAINT.sync: those order device-global publications and unrelated uploads. The readback
// ticket itself joins MAINT.sync (touched_maint) and hw_committed[2], so everything after it waits on it (WAR on the texture and guest
// bytes); it waits only on lower tickets, so no cycle. Returns 0 (fallback, counted) or 1 with *out set and the open batch flushed.
static int rb_scoped_req(Exec *e, TicketBatch *b, Item *i, HwSync *out) {
  const int shape_ok = i->queue == MAINT && i->conv_scope == CONV_SCOPE_SYNC;
  if (!shape_ok || !i->n) { RB_INC(e, fallback_shape); return 0; }
  if (e->n_hw < 3u || __atomic_load_n(&e->max_barriers, __ATOMIC_ACQUIRE) ||
      (e->dev.serial_only && e->dev.serial_only(e->dev.self)) ||
      (e->dev.pending_global_sync && e->dev.pending_global_sync(e->dev.self)) ||
      (e->dev.has_ready_staged_views && e->dev.has_ready_staged_views(e->dev.self)) ||
      (e->mem && memHasPendingPromote(e->mem))) {
    RB_INC(e, fallback_lane); return 0;
  }
  int uav_obj = 0, uav_par = 0;   // a job texture (or only its parent) is bindless-UAV-writable
  for (uint32_t k = 0; k < i->n; k++) {
    const ExecConvert *j = &i->jobs[k];
    if (!j->to_title || j->src_kind != GPU_CONV_SRC_GUEST || !j->texture || !j->va || !j->bytes) { RB_INC(e, fallback_shape); return 0; }
    ExecObject *o = execObject(j->texture);
    ExecObject *p = (o && o->view && o->parent) ? execObject(o->parent) : NULL;
    if (!o || o->kind != EXEC_TEXTURE || o->lazy || o->was_demat || !o->object || (o->view && o->parent && !p)) { RB_INC(e, fallback_shape); return 0; }
    // A bindless UAV view row may write it anywhere in flight; such writes are marked only when their ticket ends. So the readback waits
    // on every in-flight ticket that ran a guest shader (below), not on all HW.
    if (o->ever_written) uav_obj = 1;
    else if (p && p->ever_written) uav_par = 1;
  }
  const int uav = uav_obj || uav_par;
  if (b->open) flush_batch(e, b, i->arrival, b->hw != 2u ? FLUSH_HW_SWITCH : FLUSH_OTHER);
  HwSync req = {0};
  int pending = 0;
  pthread_mutex_lock(&e->lock);
  if (!e->committed) { pthread_mutex_unlock(&e->lock); RB_INC(e, fallback_lane); return 0; }   // the first ticket is a page-edit barrier
  const uint64_t ended = e->ended, committed = e->committed;
  // br[h]: the branches (EXEC_WS_RB_*) that admitted req.ev[h]; n_*: admitted in-flight tickets per branch.
  uint16_t br[EXEC_HW_QUEUES] = {0};
  uint64_t n_epoch = 0, n_uav = 0, n_conv = 0, n_last = 0, n_notexw = 0;
#define RB_ADD_B(t_, bit_, cnt_) do { uint64_t t__ = (t_); \
    if (t__ > ended && t__ <= committed && e->state[t__ % EXEC_FLIGHT] == 1) { \
      uint8_t h__ = e->tk_hw[t__ % EXEC_FLIGHT]; \
      if (!h__) pending = 1; \
      else { \
        (cnt_)++; \
        if (req.ev[h__ - 1u] < t__) { hwsync_set(&req, h__ - 1u, t__); br[h__ - 1u] = (uint16_t)(bit_); } \
        else if (req.ev[h__ - 1u] == t__) br[h__ - 1u] |= (uint16_t)(bit_); \
      } \
    } else if (t__ > committed) pending = 1; } while (0)
#define RB_ADD(t_) RB_ADD_B(t_, EXEC_WS_RB_CONV, n_conv)
  // The UAV rule keeps only shader tickets that may write a texture: a bindless UAV write to a texture needs an image store or image
  // atomic in the program that runs (EXEC_UP_NEG_TEXW_CHECK: unit-test negative control, every shader ticket).
  const int texw = !(__atomic_load_n(&e->up_neg, __ATOMIC_RELAXED) & EXEC_UP_NEG_TEXW_CHECK);
  uint64_t uav_added = 0;
  for (uint64_t t = ended + 1; t <= committed; t++) {
    if (e->state[t % EXEC_FLIGHT] != 1) continue;
    const int uav_t = uav && e->tk_shd[t % EXEC_FLIGHT] && (!texw || e->tk_texw[t % EXEC_FLIGHT]);
    // A shader ticket not (yet) on a HW queue cannot be ordered against: the request falls back (pending).
    if (!e->tk_hw[t % EXEC_FLIGHT]) { if (uav_t) pending = 1; continue; }
    if (e->tk_lo[t % EXEC_FLIGHT] <= i->rb_epoch) RB_ADD_B(t, EXEC_WS_RB_EPOCH, n_epoch);
    else if (uav_t) { RB_ADD_B(t, EXEC_WS_RB_UAV, n_uav); uav_added++; }
    else if (uav && e->tk_shd[t % EXEC_FLIGHT]) n_notexw++;
  }
  for (uint32_t c = 0; c < e->nconv_vas; c++) {
    const ExecConvVa *cv = &e->conv_vas[c];
    if (cv->tag == i->conv_tag) continue;
    int hit = i->rb_all_conv;
    for (uint32_t k = 0; k < i->n && !hit; k++)
      hit = (cv->texture && cv->texture == i->jobs[k].texture) || va_spans_overlap(cv->va, cv->bytes, i->jobs[k].va, i->jobs[k].bytes);
    if (!hit) continue;
    if (cv->ticket == UINT64_MAX) pending = 1;
    else RB_ADD(cv->ticket);
  }
  for (uint32_t k = 0; k < i->n; k++) {
    ExecObject *o = execObject(i->jobs[k].texture);
    ExecObject *p = (o && o->view && o->parent) ? execObject(o->parent) : NULL;
    if (o) RB_ADD_B(atomic_load_explicit(&o->last_used_ticket, memory_order_acquire), EXEC_WS_RB_LAST, n_last);
    if (p) RB_ADD_B(atomic_load_explicit(&p->last_used_ticket, memory_order_acquire), EXEC_WS_RB_LAST, n_last);
  }
#undef RB_ADD
#undef RB_ADD_B
  if (e->edit_sync_ticket > ended && req.ev[0] < e->edit_sync_ticket) { hwsync_set(&req, 0, e->edit_sync_ticket); br[0] = EXEC_WS_EDIT; }
  uint64_t inflight = 0, waited = 0;
  for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) if (req.ev[h] > e->hw_committed.ev[h]) req.ev[h] = e->hw_committed.ev[h];
  for (uint64_t t = ended + 1; t <= committed; t++) {
    uint8_t h = e->tk_hw[t % EXEC_FLIGHT];
    if (e->state[t % EXEC_FLIGHT] != 1 || !h) continue;
    inflight++;
    if (t <= req.ev[h - 1u]) waited++;   // one HW queue runs in order: waiting on ev[h] waits on all of h up to it
  }
  if (!pending && i->rb_used) *i->rb_used = 1;
  pthread_mutex_unlock(&e->lock);
  if (pending) { RB_INC(e, fallback_pending); return 0; }
  RB_INC(e, scoped);
  __atomic_add_fetch(&e->rb.rb_add_epoch, n_epoch, __ATOMIC_RELAXED);
  __atomic_add_fetch(&e->rb.rb_add_uav, n_uav, __ATOMIC_RELAXED);
  __atomic_add_fetch(&e->rb.rb_add_conv, n_conv, __ATOMIC_RELAXED);
  __atomic_add_fetch(&e->rb.rb_add_last_used, n_last, __ATOMIC_RELAXED);
  __atomic_add_fetch(&e->rb.uav_skipped_notexw, n_notexw, __ATOMIC_RELAXED);
  if (i->rb_all_conv) RB_INC(e, alias_va);
  if (uav) {
    RB_INC(e, uav_scoped);
    if (uav_obj) RB_INC(e, uav_scoped_obj); else RB_INC(e, uav_scoped_parent);
    __atomic_add_fetch(&e->rb.uav_waited_tickets, uav_added, __ATOMIC_RELAXED);
    __atomic_add_fetch(&e->rb.uav_saved_tickets, inflight - waited, __ATOMIC_RELAXED);
  }
  __atomic_add_fetch(&e->rb.waited_tickets, waited, __ATOMIC_RELAXED);
  __atomic_add_fetch(&e->rb.wait_saved_tickets, inflight - waited, __ATOMIC_RELAXED);
  if (!waited) RB_INC(e, req_empty);
  e->req_edit = e->req_edit_sole = 0;
  if (__builtin_expect(e->wsrc_on, 0)) {
    for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) e->req_src[h] = req.ev[h] > ended ? (uint16_t)(EXEC_WS_RB | br[h]) : 0u;
    e->req_all_site = e->req_all_sub = 0;
  }
  *out = req;
  return 1;
}
// A MAINT upload without the all-HW join. An unscoped CONVERT on MAINT begins with compute_all_hw_req (choose_convert_hw: q >= MAPS), so
// a short upload on HW0 first waits for whatever HW1 runs. An upload writes its destination texture (a private Metal texture: no guest VA
// reaches it) from guest bytes the CPU authored (tex_store settles only PartState::Cpu parts into to_title = 0 jobs). An in-flight ticket
// can conflict with it only by
// (a) using the destination storage through an explicit bind or a convert: every such encode bumps last_used_ticket of the handle
//     (texture_mat also of the view's parent) and every convert is in conv_vas: waited on, exactly;
// (b) reading it through a bindless view row: a row of the storage made before this item was put could be held by a SUBMIT put before it
//     (and so possibly in flight). A row made after it only reaches SUBMITs put after it, and those wait on this upload (need_maint_seq +
//     MAINT.sync). execMarkRowPublished stamps the first row's arrival bound: row_pub_arrival in (0, arrival] falls back (gate A, "vis");
//     so do UAV rows (ever_written) and RT/UAV usage (the storage may be GPU-written: WAW). A descriptor slot an older reader may hold is
//     gfx's case (gfx_desc.c waitForSvImage): it stages the new row (the slot keeps its old row until a ticket ordered after this upload,
//     hw0 FIFO or MAINT.sync, patches it) or waits for the upload; a slot with no live row cannot be sampled legally;
// (c) writing the source bytes: a convert writing guest bytes (to_title) over them on another HW queue falls back (gate B, "src_gpu"; on
//     HW0 it is FIFO-ordered and waited); guest SUBMITs do not: the CPU's write is ordered after any earlier GPU writer of those bytes
//     (an unfenced one is a title race);
// (d) reaching the same physical bytes through another guest VA. memGpuRangeUpAlias scans every source page:
// - no GPU mapping at its VA (MEM_RB_UNMAPPED): the upload reads it unmapped (memGpuAddr needs only F_RES) and no GPU write lands there
//   through any VA (no physical page behind it): nothing to order against;
// - mapped at this VA only (refs == 1): a raw or convert write reaches the page only through this VA, so the VA tests of (c) and gate B
//   are exact for it;
// - mapped at more VAs (MEM_RB_MULTI_VA): every in-flight raw-writer span (tk_rw) and writeback convert (conv_vas to_title) the VA tests
//   did not hit is translated to physical pages by the committed GPU mappings (dev.gpu_page_at) and compared with the upload's mapped
//   pages; a hit is handled exactly as a VA hit (raw writer: its ticket waited, "alias_wait_rw"; writeback off HW0: src_gpu). A span too
//   large to translate (the AS / map "everything" span, or past UP_XLATE_CAP pages in all) counts as a hit.
// Mappings: gpu[] changes only when a ticket with page edits commits (this thread; a map stream flushes the open batch first, so none
// commits between this scan and this upload's ticket). An in-flight writer committed before an in-flight edit ticket either ran under the
// old mapping and is drained by that edit (a non-narrow edit waits all HW before it remaps, and this HW0 upload is FIFO after it) or the
// edit only mapped VAs that were unmapped (narrow map: the old mapping wrote nowhere). So the committed mappings name every physical page
// an in-flight writer can still reach. Outside mem / host-memory entries / too many pages fall back ("alias").
// Shader UAV writes to raw pages are not ordered here for any VA: they invalidate coherence by physical page only when their ticket ends
// (gfx_rp_write_sink -> texInvalidateRawRange), so a part they write is uploaded again after them. Lazy-demat, read-through and core
// lanes fall back ("other").
// The scoped wait: (a)'s tickets, the last page-edit ticket and pub_sync (device-global publications), clamped to hw_committed. Not
// MAINT.sync (unrelated uploads; same-texture ones are in conv_vas). The ticket still joins MAINT.sync, so every later submit on any
// queue waits for it (RAW unchanged). Sets ev->why = UP_FB_NONE with *out set, or the fallback reason (and ev->sub). Precondition
// (caller): b is closed or open on HW0 (guest SUBMITs in it are fine: they and anything they write precede the upload in the same HW0
// ticket, which the upload's t_jobs entry barriers order it after). ev->saved / ev->waited count the in-flight HW1/HW2 tickets the
// effective wait skips / includes: the request merged with the open batch's own wait (an upload joining b waits on whatever b waits on).
enum { UP_FB_NONE = 0, UP_FB_VIS, UP_FB_SRC_GPU, UP_FB_ALIAS, UP_FB_OTHER };
enum { UP_PAGES_CAP = 1024u, UP_XLATE_CAP = 4096u };   // upload pages compared / writer pages translated per evaluation
typedef struct {
  int why, sub;
  uint64_t saved, waited;
  uint32_t abits;                            // memGpuRangeUpAlias bits OR'd over the jobs
  uint32_t wait_rw, wait_wb, rw_disjoint;    // the MULTI_VA physical-page check (see (d))
  int open_dep;                              // skipped a dependency on the open batch (its FIFO orders it)
  uint8_t lvl_disjoint;                      // wsrc_on only: see row_pub_level_disjoint
  uint32_t wait_rw_budget;                   // of wait_rw, the tickets hit only by an exhausted translation budget
  uint8_t row_pub_contract;                  // gate A's row_pub check passed by XNATIVE_UP_ROWPUB
  uint8_t vis_scoped;                        // gate A would refuse; the HW1+ guest-shader tickets were waited on
  uint8_t for_readers;                       // XNATIVE_MEMGATE=1: 1 + what dev.levels_seen says, if it waits longer only for shaders that may read
  uint32_t vis_tk;                           // how many (in flight off tgt, admitted by the vis scan)
} UpEval;
static int up_fb(UpEval *ev, int why, int sub) { ev->why = why; ev->sub = sub; return why; }
// One upload item's scope preparation, computed once and reused by every up_scoped_req_ex of it (2-6 per item: tgt 0 / 2 and
// re-evaluations after flushes). Exec thread only. Key: the item (pointer and conv_tag: assigned at dequeue, unique, so a freed / reused
// Item never matches), its jobs (pointer, n: a dequeued item's jobs never change; appends and boost splits touch queued items only),
// up_prep_gen (bumped after every memGpuSubmitEx, the only writer of the GPU table range_alias / gpu_page_at read) and EXEC_UP_NEG_ALIAS.
// Stages are filled lazily in order, so an evaluation that falls back early never computes a later one: spans (pure in the jobs), abits
// (range_alias over the spans), pg (the MULTI_VA physical pages, or the PAGES_CAP refusal), hset (the job textures and their storage
// roots; every evaluation's gate loop re-derives each root handle into rh[] and drops the set when one changed, so the set always matches
// the evaluation's own roots).
typedef struct UpScopePrep {
  const Item *it; uint64_t tag, gen; const ExecConvert *jobs; uint32_t n, neg_alias;
  uint8_t valid, have_spans, have_abits, have_pg, pg_fb, hset_ok;
  uint32_t nspans, abits, npg;
  ExecVaSpan *spans; uint32_t spans_cap;
  ExecHandle *rh; uint32_t rh_cap;
  uint32_t *htbl; uint32_t htbl_cap; ExecHandleSet hset;
  uint32_t pg[UP_PAGES_CAP];
} UpScopePrep;
static void up_prep_free(Exec *e) {
  if (!e->up_prep) return;
  for (int s = 0; s < 2; s++) { free(e->up_prep[s].spans); free(e->up_prep[s].rh); free(e->up_prep[s].htbl); }
  free(e->up_prep);
  e->up_prep = NULL;
}
enum { UP_PREP_NEG_GEN = 1u, UP_PREP_NEG_ROOT = 2u };   // tests only: ignore up_prep_gen / keep hset over a root change
static UpScopePrep *up_prep_get(Exec *e, const Item *i, uint32_t neg) {
  if (!e->up_prep) { e->up_prep = calloc(2, sizeof *e->up_prep); if (!e->up_prep) abort(); }
  const uint32_t na = neg & EXEC_UP_NEG_ALIAS;
  const uint64_t gen = __atomic_load_n(&e->up_prep_gen, __ATOMIC_RELAXED);
  const int cacheable = i->conv_tag != 0u && i->conv_tag != UINT64_MAX && !e->up_prep_bypass;
  UpScopePrep *p = &e->up_prep[cacheable ? 0 : 1];
  if (cacheable && p->valid && p->it == i && p->tag == i->conv_tag && p->jobs == i->jobs && p->n == i->n &&
      (p->gen == gen || __builtin_expect(e->up_prep_neg & UP_PREP_NEG_GEN, 0)) && p->neg_alias == na) {
    __atomic_add_fetch(&e->up_prep_hits, 1ull, __ATOMIC_RELAXED);
    return p;
  }
  if (cacheable) __atomic_add_fetch(&e->up_prep_misses, 1ull, __ATOMIC_RELAXED);
  p->it = i; p->tag = i->conv_tag; p->gen = gen; p->jobs = i->jobs; p->n = i->n; p->neg_alias = na;
  p->valid = 1; p->have_spans = p->have_abits = p->have_pg = p->pg_fb = p->hset_ok = 0;
  p->nspans = p->abits = p->npg = 0;
  if (p->rh_cap < i->n) {
    ExecHandle *nr = realloc(p->rh, (size_t)i->n * sizeof *nr);
    if (!nr) abort();
    p->rh = nr; p->rh_cap = i->n;
  }
  memset(p->rh, 0, (size_t)i->n * sizeof *p->rh);
  return p;
}
static int up_pg_has(const uint32_t *pg, uint32_t n, uint32_t x) {
  uint32_t lo = 0, hi = n;
  while (lo < hi) { const uint32_t m = lo + (hi - lo) / 2u; if (pg[m] < x) lo = m + 1u; else hi = m; }
  return lo < n && pg[lo] == x;
}
// Does guest [va, va + bytes) reach one of the upload's physical pages pg[0..n) (sorted) by the committed GPU mappings? *budget: pages
// still translatable; a span past it counts as a hit and spends nothing. dev.gpu_page_at is lock-free (memGpuPageAt: an atomic load), so
// this runs under e->lock. 0 = disjoint, 1 = an exact physical-page hit, 2 = a hit only because the budget ran out (nothing translated:
// an over-approximation).
enum { UP_PHYS_MISS = 0, UP_PHYS_EXACT = 1, UP_PHYS_BUDGET = 2 };
static int up_phys_hit(const Exec *e, uint64_t va, uint64_t bytes, const uint32_t *pg, uint32_t n, uint32_t *budget) {
  if (!bytes) return UP_PHYS_MISS;
  const uint64_t end = (bytes > UINT64_MAX - va) ? UINT64_MAX : va + bytes;
  const uint64_t p0 = va / MEM_PAGE, p1 = (end - 1u) / MEM_PAGE;
  // A span past the budget translates nothing, so it spends nothing; else every later ticket of the scan would be a budget hit too.
  if (p1 - p0 >= (uint64_t)*budget) return UP_PHYS_BUDGET;
  *budget -= (uint32_t)(p1 - p0 + 1u);
  for (uint64_t p = p0; p <= p1; p++) {
    const uint32_t x = e->dev.gpu_page_at(e->dev.self, p * MEM_PAGE);
    if (x != MEM_NONE && up_pg_has(pg, n, x)) return UP_PHYS_EXACT;
  }
  return UP_PHYS_MISS;
}
// (d): does ticket t write one of the upload's pages through another address? Labels first, then the ranges, up to the first exact hit.
typedef struct { int exact, bud; uint64_t lo, hi; } UpTkHit;   // bud: the budget did not reach for [lo, hi), the first such range
static int up_tk_range(const Exec *e, uint64_t va, uint64_t bytes, int known, int meets, const uint32_t *pg, uint32_t npg, uint32_t *budget) {
  if (!known) return up_phys_hit(e, va, bytes, pg, npg, budget);
  uint64_t first;
  const uint64_t n = xnTkpSpan(va, bytes, MEM_PAGE, &first);
  if (!n) return UP_PHYS_MISS;
  if (n > *budget) return UP_PHYS_BUDGET;
  *budget -= (uint32_t)n;
  return meets ? UP_PHYS_EXACT : UP_PHYS_MISS;
}
static UpTkHit up_tk_ranges(const Exec *e, uint64_t t, uint32_t nlb, uint32_t nrw, const XnTkEntry *x, const uint32_t *pg, uint32_t npg, uint32_t *budget) {
  const uint32_t s = (uint32_t)(t % EXEC_FLIGHT);
  const uint64_t in_lbl = x ? x->in_lbl : 0, in_rw = x ? x->in_rw : 0;
  uint64_t lbl = 0, rw = 0;
  if (x) xnTkpMeets(x, pg, npg, &lbl, &rw);
  UpTkHit h = {0};
  for (uint32_t r = 0; r < nlb && !h.exact; r++) {
    const uint64_t va = e->tk_lbl_va[s][r];
    const int rc = up_tk_range(e, va, 8u, (int)(in_lbl >> r & 1u), (int)(lbl >> r & 1u), pg, npg, budget);
    if (rc == UP_PHYS_EXACT) h.exact = 1;
    else if (rc == UP_PHYS_BUDGET && !h.bud) { h.bud = 1; h.lo = va; h.hi = va + 8u; }
  }
  for (uint32_t r = 0; r < nrw && !h.exact; r++) {
    const uint64_t lo = e->tk_rw_lo[s][r], hi = e->tk_rw_hi[s][r];
    const int rc = up_tk_range(e, lo, hi - lo, (int)(in_rw >> r & 1u), (int)(rw >> r & 1u), pg, npg, budget);
    if (rc == UP_PHYS_EXACT) h.exact = 1;
    else if (rc == UP_PHYS_BUDGET && !h.bud) { h.bud = 1; h.lo = lo; h.hi = hi; }
  }
  return h;
}
_Static_assert(EXEC_RW_SLOTS <= XN_TKP_RANGES && EXEC_LBL_SLOTS <= XN_TKP_RANGES, "a bit per range");
static void up_tk_build(const Exec *e, uint64_t t, XnTkEntry *x) {
  const uint32_t s = (uint32_t)(t % EXEC_FLIGHT), nlb = e->tk_lbl_n[s], nrw = e->tk_rw_n[s];
  uint64_t in[2] = {0}, first;
  uint32_t sum = 0;
  for (uint32_t r = 0; r < nlb + nrw; r++) {   // which fit
    const uint32_t k = r < nlb ? r : r - nlb;
    const uint64_t n = r < nlb ? xnTkpSpan(e->tk_lbl_va[s][k], 8u, MEM_PAGE, &first) : xnTkpSpan(e->tk_rw_lo[s][k], e->tk_rw_hi[s][k] - e->tk_rw_lo[s][k], MEM_PAGE, &first);
    if (n <= UP_XLATE_CAP - sum) { sum += (uint32_t)n; in[r >= nlb] |= 1ull << k; }
  }
  xnTkpBegin(x, sum);
  x->in_lbl = in[0]; x->in_rw = in[1];
  for (uint32_t r = 0; r < nlb + nrw; r++) {
    const uint32_t k = r < nlb ? r : r - nlb;
    if (!(in[r >= nlb] >> k & 1u)) continue;
    const uint64_t n = r < nlb ? xnTkpSpan(e->tk_lbl_va[s][k], 8u, MEM_PAGE, &first) : xnTkpSpan(e->tk_rw_lo[s][k], e->tk_rw_hi[s][k] - e->tk_rw_lo[s][k], MEM_PAGE, &first);
    for (uint64_t p = first; p < first + n; p++) {
      const uint32_t at = e->dev.gpu_page_at(e->dev.self, p * MEM_PAGE);
      if (at != MEM_NONE) xnTkpAdd(x, at, r < nlb ? 1ull << k : 0, r < nlb ? 0 : 1ull << k);
    }
  }
}
static UpTkHit up_tk_phys_locked(Exec *e, uint64_t t, uint32_t nlb, uint32_t nrw, const uint32_t *pg, uint32_t npg, uint32_t *budget) {
  if (__builtin_expect(e->tk_pages_mode == CONV_IDX_OFF, 0)) return up_tk_ranges(e, t, nlb, nrw, NULL, pg, npg, budget);
  if (!e->tk_pages) { e->tk_pages = calloc(1, sizeof *e->tk_pages); if (!e->tk_pages) abort(); }
  int build;
  XnTkEntry *x = xnTkpGet(e->tk_pages, t, e->tk_table.gen, &build);
  if (build) { up_tk_build(e, t, x); e->tk_pages->built++; }
  if (x) e->tk_pages->used++;
  uint32_t left = *budget;
  const UpTkHit h = up_tk_ranges(e, t, nlb, nrw, x, pg, npg, budget);
  if (__builtin_expect(e->tk_pages_mode == CONV_IDX_CHECK, 0)) {
    const UpTkHit want = up_tk_ranges(e, t, nlb, nrw, NULL, pg, npg, &left);
    if (h.exact != want.exact || h.bud != want.bud || h.lo != want.lo || h.hi != want.hi || left != *budget) {
      fprintf(stderr, "exec: abort tk-pages: ticket %llu exact %d/%d budget hit %d/%d left %u/%u, %u labels, %u ranges, %u pages\n",
              (unsigned long long)t, h.exact, want.exact, h.bud, want.bud, *budget, left, nlb, nrw, npg);
      abort();
    }
  }
  return h;
}
// tgt is the HW queue the upload will run on (0, or 2 with XNATIVE_UP_HW2). Every FIFO argument above ("on HW0") is made for tgt instead:
// b must be closed or open on tgt; the open ticket (and its dequeued, unstamped converts) is skipped only because it is on tgt, and
// ev->open_dep records that it was (the caller never moves such an upload to another queue with b still open); gate B lets an in-flight
// source writer through only when it runs on tgt. The open ticket's own raw writes (e->rw_*) are not in tk_rw yet: an upload leaving an
// open HW0 batch for HW2 is evaluated again after flushing it (then that ticket is an ordinary committed one, scanned and waited on
// exactly).
// up_row_pub_level_disjoint, counts only: would gate A's row_pub check pass if it compared levels? Every job whose texture (or storage)
// had a row published before the upload's arrival must write its storage directly (no view / lazy level space) at a level no published
// row names (row_pub_levels, tracked with wsrc_on only).
static int up_row_pub_level_disjoint(const Item *i) {
  for (uint32_t k = 0; k < i->n; k++) {
    ExecObject *o = execObject(i->jobs[k].texture), *r = up_root(o);
    if (!o || !r) return 0;
    for (int w = 0; w < 2; w++) {
      ExecObject *x = w ? r : o;
      const uint64_t pub = atomic_load(&x->row_pub_arrival);
      if (!pub || pub > i->arrival) continue;
      const uint32_t lvl = i->jobs[k].level;
      if (o != r || lvl >= 32u || ((atomic_load(&x->row_pub_levels) >> lvl) & 1u)) return 0;
    }
  }
  return 1;
}
// vis_scope (map_jobs_narrow_req only): gate A ("vis": a published row, ever_written, UAV / RT usage) does not refuse. What gate A
// protects is the twin's in-flight accessors that leave no last_used_ticket: a guest shader reading it through a bindless view row (WAR)
// or writing it through a UAV row (WAW). Every such access is made by a ticket that encoded a PASS, DISPATCH or LIST op (dev_ops stamps
// tk_shd at commit; guest shaders reach dev.ops only through dev_ops). Render-target writes (attachments, texture clears, blits) are
// explicit (touch_obj: last_used_ticket, gate (a)) and run on HW0 only (execStreamNeedsPrimaryHw); copies on any queue stamp
// last_used_ticket too. So the scoped wait adds every in-flight tk_shd ticket off tgt (tgt is FIFO); one not on a HW queue yet refuses
// (unassigned). Every other gate runs unchanged.
// record_stats = 0 skips only the final ev->saved / ev->waited pass; every other output and side effect (req_edit / req_src / req_all_*)
// is identical. The spans, alias bits, physical pages and handle set come from the item's UpScopePrep (up_prep_get).
// Below: which unfinished conversions must an upload wait for (gates (a) to (c) and the writebacks of gate B and (d))?
typedef struct {
  uint64_t own, ended, committed, open_t; uint32_t tgt, neg; int open, phys;   // open: the batch is; phys: compare physical pages too
  ExecHandleSet hset; const ExecVaSpan *spans; uint32_t nspans; const uint32_t *pg; uint32_t npg;
} UpConvAsk;
typedef struct { HwSync req; uint32_t budget, wait_wb; int p_unstamped, p_unassigned, p_conv, src_gpu, open_dep; } UpConvs;
static void up_convs_wait(const Exec *e, const UpConvAsk *q, UpConvs *c, uint64_t t) {   // UP_ADD below
  if (t <= q->ended) return;
  if (t == q->open_t) { c->open_dep = 1; return; }
  if (t > q->committed) { c->p_unstamped = 1; return; }
  if (e->state[t % EXEC_FLIGHT] != 1) return;
  const uint8_t h = e->tk_hw[t % EXEC_FLIGHT];
  if (!h) c->p_unassigned = 1; else hwsync_set(&c->req, h - 1u, t);
}
static void up_convs_one(const Exec *e, const UpConvAsk *q, UpConvs *c, uint64_t tag, uint64_t ticket, uint64_t va, uint64_t bytes, ExecHandle texture,
                         ExecHandle root, int to_title) {
  if (tag == q->own) return;
  // Skip already-ended or already-covered non-writeback entries before any handle/VA lookup.
  if (ticket != UINT64_MAX) {
    if (ticket <= q->ended) return;
    if (!to_title && ticket != q->open_t && ticket <= q->committed && e->state[ticket % EXEC_FLIGHT] == 1) {
      const uint8_t h = e->tk_hw[ticket % EXEC_FLIGHT];
      if (h && ticket <= c->req.ev[h - 1u]) return;
    }
  }
  int hit = 0, src_hit = 0, phys_hit = 0;
  if (texture) hit = execHandleSetHas(&q->hset, texture) || (root && root != texture && execHandleSetHas(&q->hset, root));
  if ((!hit || to_title) && execVaSpansOverlap(q->spans, q->nspans, va, bytes)) { hit = 1; src_hit = to_title; }
  // (d) a writeback through another VA of the source's physical pages: as a VA hit.
  if (q->phys && to_title && !src_hit && up_phys_hit(e, va, bytes, q->pg, q->npg, &c->budget)) hit = src_hit = phys_hit = 1;
  if (!hit) return;
  if (ticket == UINT64_MAX) {   // dequeued, not committed: only ever this (tgt) batch's own items
    if (!q->open) c->p_conv = 1; else c->open_dep = 1;
    return;
  }
  if (src_hit && !(q->neg & EXEC_UP_NEG_SRC)) {
    // Gate B: a convert writing these guest bytes still runs. On HW0 FIFO orders it; elsewhere: the full wait.
    const uint8_t h = (ticket <= q->committed && e->state[ticket % EXEC_FLIGHT] == 1) ? e->tk_hw[ticket % EXEC_FLIGHT] : 0u;
    if (h != q->tgt + 1u) { c->src_gpu = 1; return; }
  }
  if (phys_hit) c->wait_wb++;
  up_convs_wait(e, q, c, ticket);
}
static void up_convs_walk_locked(const Exec *e, const UpConvAsk *q, UpConvs *c) {   // every one: the reference
  for (uint32_t k = 0; k < e->nconv_vas && !c->src_gpu; k++) {
    const ExecConvVa *v = &e->conv_vas[k];
    up_convs_one(e, q, c, v->tag, v->ticket, v->va, v->bytes, v->texture, v->root, v->to_title);
  }
}
static int up_convs_index_locked(Exec *e, const UpConvAsk *q, UpConvs *c) {         // the same answer. 0: walk instead
  XnConvIndex *x = &e->conv_idx;
  const uint32_t n = xnCxMeets(x, q->hset.slots, q->hset.mask + 1u, q->spans, q->nspans, q->own);
  if (n == XN_CX_NONE) return 0;
  for (uint32_t k = 0; k < x->ntitle && !c->src_gpu; k++) {   // these in their order, for the budget
    const XnCxTitle *t = &x->title[k];
    up_convs_one(e, q, c, x->item[t->item].tag, x->item[t->item].ticket, t->va, t->bytes, t->texture, t->root, 1);
  }
  for (uint32_t k = 0; k < n && !c->src_gpu; k++) {
    const uint64_t t = x->item[x->hit[k]].ticket;
    if (t != UINT64_MAX) up_convs_wait(e, q, c, t); else if (!q->open) c->p_conv = 1; else c->open_dep = 1;
  }
  return 1;
}
// After src_gpu the walk stops where it was, and nobody reads the rest.
static int up_convs_same(const UpConvs *a, const UpConvs *b) {
  if (a->src_gpu || b->src_gpu) return a->src_gpu == b->src_gpu;
  return !memcmp(&a->req, &b->req, sizeof a->req) && a->budget == b->budget && a->wait_wb == b->wait_wb && a->p_unstamped == b->p_unstamped &&
         a->p_unassigned == b->p_unassigned && a->p_conv == b->p_conv && a->open_dep == b->open_dep;
}
// Returns how many entries were looked at.
static uint32_t up_convs_locked(Exec *e, const UpConvAsk *q, UpConvs *c) {
  const UpConvs from = *c;
  const uint64_t looked = e->conv_idx.looked;
  if (__builtin_expect(e->conv_idx_mode == CONV_IDX_OFF, 0) || !up_convs_index_locked(e, q, c)) {
    up_convs_walk_locked(e, q, c);
    return e->nconv_vas;
  }
  if (__builtin_expect(e->conv_idx_mode == CONV_IDX_CHECK, 0)) {
    UpConvs want = from;
    up_convs_walk_locked(e, q, &want);
    if (!up_convs_same(c, &want)) {
      fprintf(stderr, "exec: abort conv-index: wait %llu/%llu/%llu want %llu/%llu/%llu, src_gpu %d/%d open_dep %d/%d conv %d/%d unstamped %d/%d unassigned %d/%d "
              "wb %u/%u budget %u/%u, %u conversions\n",
              (unsigned long long)c->req.ev[0], (unsigned long long)c->req.ev[1], (unsigned long long)c->req.ev[2], (unsigned long long)want.req.ev[0],
              (unsigned long long)want.req.ev[1], (unsigned long long)want.req.ev[2], c->src_gpu, want.src_gpu, c->open_dep, want.open_dep, c->p_conv, want.p_conv,
              c->p_unstamped, want.p_unstamped, c->p_unassigned, want.p_unassigned, c->wait_wb, want.wait_wb, c->budget, want.budget, e->nconv_vas);
      abort();
    }
  }
  return (uint32_t)(e->conv_idx.looked - looked) + e->conv_idx.ntitle;
}
static int up_scoped_req_ex(Exec *e, const TicketBatch *b, const Item *i, uint32_t tgt, HwSync *out, UpEval *ev, int vis_scope, int record_stats) {
  memset(ev, 0, sizeof *ev);
  const uint32_t neg = __atomic_load_n(&e->up_neg, __ATOMIC_RELAXED);
  enum { UP_VIS_READ = 1u, UP_VIS_UAV = 2u, UP_VIS_RT = 4u };
  uint32_t vis_mask = 0u;   // which hazards gate A saw: bindless SRV read, bindless UAV write, HW0-only RT write
  if (i->queue != MAINT || i->conv_scope != CONV_SCOPE_UPLOAD || !i->n || !i->jobs || i->done || i->on_commit || i->rb_req)
    return up_fb(ev, UP_FB_OTHER, UP_SUB_SHAPE);
  if (i->coh_hdst) return up_fb(ev, UP_FB_OTHER, UP_SUB_MC2);
  if (e->n_hw < 2u || xnrecOn() || __atomic_load_n(&e->max_barriers, __ATOMIC_ACQUIRE) ||
      (e->dev.serial_only && e->dev.serial_only(e->dev.self))) return up_fb(ev, UP_FB_OTHER, UP_SUB_SERIAL);
  if (e->dev.pending_global_sync && e->dev.pending_global_sync(e->dev.self)) return up_fb(ev, UP_FB_OTHER, UP_SUB_PENDING_SYNC);
  if (b->open && b->hw != tgt) return up_fb(ev, UP_FB_OTHER, UP_SUB_SHAPE);   // the caller flushes first; never relied on
  UpScopePrep *const prep = up_prep_get(e, i, neg);
  for (uint32_t k = 0; k < i->n; k++) {
    const ExecConvert *j = &i->jobs[k];
    if (j->to_title || j->src_kind != GPU_CONV_SRC_GUEST || !j->texture || !j->va || !j->bytes) return up_fb(ev, UP_FB_OTHER, UP_SUB_SHAPE);
    ExecObject *o = execObject(j->texture);
    if (!o || o->kind != EXEC_TEXTURE) return up_fb(ev, UP_FB_OTHER, UP_SUB_SHAPE);
    // up_root_handle(j->texture), re-derived each evaluation (the cached handle set must name these roots).
    const ExecHandle rh_now = (o->parent && (o->view || o->lazy)) ? o->parent : j->texture;
    if (prep->rh[k] != rh_now) { prep->rh[k] = rh_now; if (!(e->up_prep_neg & UP_PREP_NEG_ROOT)) prep->hset_ok = 0; }
    ExecObject *r = up_root(o);
    if (!r || r->kind != EXEC_TEXTURE) return up_fb(ev, UP_FB_OTHER, UP_SUB_SHAPE);
    for (int w = 0; w < 2; w++) {
      ExecObject *x = w ? r : o;
      if (x->was_demat) return up_fb(ev, UP_FB_OTHER, UP_SUB_DEMAT);
      if (atomic_load_explicit(&x->rt_live, memory_order_acquire)) return up_fb(ev, UP_FB_OTHER, UP_SUB_RT_LIVE);
      if (!__atomic_load_n(&x->lazy, __ATOMIC_ACQUIRE) && !x->object) return up_fb(ev, UP_FB_OTHER, UP_SUB_NOOBJ);
      if (!(neg & EXEC_UP_NEG_VIS)) {
        const uint64_t pub = atomic_load(&x->row_pub_arrival);
        if (pub && pub <= i->arrival) {
          // XNATIVE_UP_ROWPUB: the title's CPU wrote these parts after every bindless reader it had not fenced; a fenced one has ended
          // (no early title-visible completion). Only for CPU-authored, non-revive uploads; every other gate below (ever_written, UAV/RT,
          // gates a / B) still runs.
          if (e->up_rowpub && ((i->cpu_authored && !i->revive_prio) || (neg & EXEC_UP_NEG_ROWPUB_KIND))) {
            ev->row_pub_contract = 1;
          } else {
            if (__builtin_expect(e->wsrc_on, 0)) ev->lvl_disjoint = (uint8_t)up_row_pub_level_disjoint(i);
            if (!vis_scope) return up_fb(ev, UP_FB_VIS, UP_SUB_VIS_ROW_PUB);
            vis_mask |= UP_VIS_READ;
          }
        }
        if (x->ever_written) { if (!vis_scope) return up_fb(ev, UP_FB_VIS, UP_SUB_VIS_EVER_WRITTEN); vis_mask |= UP_VIS_UAV; }
        const uint32_t xusage = __atomic_load_n(&x->usage, __ATOMIC_ACQUIRE);
        if (xusage & (2u | 4u)) {
          if (!vis_scope) return up_fb(ev, UP_FB_VIS, UP_SUB_VIS_UAV_RT);
          if (xusage & 2u) vis_mask |= UP_VIS_UAV;
          if (xusage & 4u) vis_mask |= UP_VIS_RT;
        }
      }
    }
    if (!(neg & EXEC_UP_NEG_ALIAS) && !e->dev.range_alias) return up_fb(ev, UP_FB_ALIAS, UP_SUB_ALIAS_NO_FN);
  }
  // Sorted, merged VA spans and the texture/root handle set, built outside e->lock, once per item (UpScopePrep). Only
  // overlapping/abutting spans merge (never across gaps), so the byte union is exact, and sub-page BC bursts need 10 to 100 times fewer
  // memGpuRangeUpAlias / gpu_page_at calls.
  if (!prep->have_spans) {
    if (prep->spans_cap < i->n) {
      ExecVaSpan *ns = realloc(prep->spans, (size_t)i->n * sizeof *ns);
      if (!ns) abort();
      prep->spans = ns; prep->spans_cap = i->n;
    }
    prep->nspans = execVaSpansBuild(i->jobs, i->n, prep->spans);
    prep->have_spans = 1;
  }
  const ExecVaSpan *const va_spans = prep->spans;
  const uint32_t nva_spans = prep->nspans;
  if (!(neg & EXEC_UP_NEG_ALIAS)) {
    if (!prep->have_abits) {
      uint32_t abits = 0;
      for (uint32_t sp = 0; sp < nva_spans; sp++) {
        abits |= e->dev.range_alias(e->dev.self, va_spans[sp].lo, va_spans[sp].hi - va_spans[sp].lo);
      }
      prep->abits = abits;
      prep->have_abits = 1;
    }
    ev->abits = prep->abits;
  }
  if (ev->abits & MEM_RB_OUTSIDE) return up_fb(ev, UP_FB_ALIAS, UP_SUB_ALIAS_OUTSIDE);
  if (ev->abits & MEM_RB_HOSTPG) return up_fb(ev, UP_FB_ALIAS, UP_SUB_ALIAS_HOST);
  if ((ev->abits & MEM_RB_UNBACKED) && !(ev->abits & MEM_RB_UNMAPPED)) return up_fb(ev, UP_FB_ALIAS, UP_SUB_ALIAS_OUTSIDE);
  // (d) MULTI_VA: the upload's mapped physical pages (sorted, unique) for the writer test. Walks the merged spans (skipping duplicate
  //     virtual pages across abutting spans) and deduplicates pg[] in place if npg hits UP_PAGES_CAP, so bursts sharing < 1024 unique
  //     physical pages do not fall back to UP_FB_ALIAS (pages_cap).
  const int multi = (ev->abits & MEM_RB_MULTI_VA) ? 1 : 0, phys = multi && !(neg & EXEC_UP_NEG_ALIAS_PHYS);
  const uint32_t *pg = prep->pg;
  uint32_t npg = 0, budget = UP_XLATE_CAP;
  if (multi) {
    if (!e->dev.gpu_page_at) return up_fb(ev, UP_FB_ALIAS, UP_SUB_ALIAS_NO_FN);
    if (!prep->have_pg) {
      uint32_t *wpg = prep->pg, wn = 0;
      uint64_t last_vp = UINT64_MAX;
      for (uint32_t sp = 0; sp < nva_spans && !prep->pg_fb; sp++) {
        const uint64_t p0 = va_spans[sp].lo / MEM_PAGE, p1 = (va_spans[sp].hi - 1u) / MEM_PAGE;
        for (uint64_t p = p0; p <= p1; p++) {
          if (p == last_vp) continue;
          last_vp = p;
          const uint32_t x = e->dev.gpu_page_at(e->dev.self, p * MEM_PAGE);
          if (x == MEM_NONE) continue;
          if (wn == UP_PAGES_CAP) {
            wn = execU32SortUnique(wpg, wn);
            if (wn == UP_PAGES_CAP && !up_pg_has(wpg, wn, x)) { prep->pg_fb = 1; break; }
            if (up_pg_has(wpg, wn, x)) continue;
          }
          wpg[wn++] = x;
        }
      }
      prep->npg = prep->pg_fb ? 0u : execU32SortUnique(wpg, wn);
      prep->have_pg = 1;
    }
    if (prep->pg_fb) return up_fb(ev, UP_FB_ALIAS, UP_SUB_ALIAS_PAGES_CAP);
    npg = prep->npg;
  }
  if (!prep->hset_ok) {
    const uint32_t hcap = execHandleSetCap(i->n * 2u);
    if (prep->htbl_cap < hcap) {
      uint32_t *nt = realloc(prep->htbl, (size_t)hcap * sizeof *nt);
      if (!nt) abort();
      prep->htbl = nt; prep->htbl_cap = hcap;
    }
    execHandleSetInit(&prep->hset, prep->htbl, hcap);
    for (uint32_t k = 0; k < i->n; k++) {
      const ExecHandle th = i->jobs[k].texture;
      const ExecHandle rh = prep->rh[k];   // up_root_handle(th), as this evaluation's gate loop derived it
      execHandleSetAdd(&prep->hset, th);
      if (rh != th) execHandleSetAdd(&prep->hset, rh);
    }
    prep->hset_ok = 1;
  }
  const ExecHandleSet hset = prep->hset;
  HwSync req = {0};
  int p_unstamped = 0, p_unassigned = 0, p_conv = 0, src_gpu = 0;
  burst_lock(e);
  if (!e->committed) { pthread_mutex_unlock(&e->lock); return up_fb(ev, UP_FB_OTHER, UP_SUB_FIRST); }   // the first ticket is a page-edit barrier
  const uint64_t ended = e->ended, committed = e->committed, open_t = b->open ? b->ticket : 0;
  // A ticket still open is this batch's (on tgt, FIFO before or with the upload): nothing to wait for.
#define UP_ADD(t_) do { uint64_t t__ = (t_); \
    if (t__ > ended && t__ == open_t) ev->open_dep = 1; \
    if (t__ > ended && t__ != open_t) { \
      if (t__ <= committed && e->state[t__ % EXEC_FLIGHT] == 1) { \
        uint8_t h__ = e->tk_hw[t__ % EXEC_FLIGHT]; \
        if (!h__) p_unassigned = 1; else hwsync_set(&req, h__ - 1u, t__); \
      } else if (t__ > committed) p_unstamped = 1; \
    } } while (0)
  for (uint32_t k = 0; k < i->n; k++) {
    ExecObject *o = execObject(i->jobs[k].texture);
    ExecObject *r = up_root(o);
    if (o) UP_ADD(atomic_load_explicit(&o->last_used_ticket, memory_order_acquire));
    if (r && r != o) UP_ADD(atomic_load_explicit(&r->last_used_ticket, memory_order_acquire));
  }
  {
    const UpConvAsk q = {.own = i->conv_tag, .ended = ended, .committed = committed, .open_t = open_t, .tgt = tgt, .neg = neg, .open = b->open != 0,
                         .phys = phys, .hset = hset, .spans = va_spans, .nspans = nva_spans, .pg = pg, .npg = npg};
    UpConvs c = {.req = req, .budget = budget, .p_unstamped = p_unstamped, .p_unassigned = p_unassigned, .open_dep = ev->open_dep};
    XnBurstFrame *const bf = xnBurstFrame();
    const uint64_t t0 = bf ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    const uint32_t looked = up_convs_locked(e, &q, &c);
    if (bf) {
      XN_BURST_ADD(bf, walk_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
      XN_BURST_ADD(bf, walks, 1); XN_BURST_ADD(bf, entries, looked);
    }
    req = c.req; budget = c.budget;
    p_unstamped = c.p_unstamped; p_unassigned = c.p_unassigned; p_conv = c.p_conv; src_gpu = c.src_gpu;
    ev->open_dep = c.open_dep; ev->wait_wb += c.wait_wb;
  }
  // The last page-edit ticket first (HW0; the request carries it below anyway), so gate B skips every HW0 ticket it already covers.
  if (e->edit_sync_ticket > ended) hwsync_set(&req, 0, e->edit_sync_ticket);
  // Gate B: an explicit raw GPU write over these guest bytes (its parts went Cpu at its put): wait for it. On tgt FIFO orders it;
  // elsewhere the exact ticket (an upload then waits only on the writers of its bytes). (d): with MULTI_VA, a writer the VA test misses
  // is compared by physical page. Newest first, skipping (before any translation) a ticket on tgt (FIFO: the same-queue wait is elided by
  // batch_needs_flush_for and hw_emit_waits_ex anyway) and one at or below the request's event on its queue (a newer ticket there is
  // waited on already). Label points (tk_lbl_va) are tested as [va, va + 8), before the spans in the physical test (one page each).
  // EXEC_UP_NEG_LBL (unit-test negative control): not tested.
  const int lbl_on = !(neg & EXEC_UP_NEG_LBL);
  for (uint64_t t = committed; t > ended && !src_gpu && !(neg & EXEC_UP_NEG_SRC); t--) {
    const uint32_t s_ = (uint32_t)(t % EXEC_FLIGHT);
    const uint32_t nrw = e->tk_rw_n[s_], nlb = lbl_on ? e->tk_lbl_n[s_] : 0u;
    if (e->state[s_] != 1 || (!nrw && !nlb)) continue;
    const uint8_t h = e->tk_hw[s_];
    if (h && (h == tgt + 1u || t <= req.ev[h - 1u])) continue;
    int hit = 0;
    for (uint32_t r = 0; r < nrw && !hit; r++) {
      hit = execVaSpansOverlap(va_spans, nva_spans, e->tk_rw_lo[s_][r], e->tk_rw_hi[s_][r] - e->tk_rw_lo[s_][r]);
    }
    for (uint32_t r = 0; r < nlb && !hit; r++) {
      hit = execVaSpansOverlap(va_spans, nva_spans, e->tk_lbl_va[s_][r], 8u);
    }
    if (!hit && phys) {
      // An exact hit on any span of t outranks a budget one (the wait is then needed regardless).
      const UpTkHit th = up_tk_phys_locked(e, t, nlb, nrw, pg, npg, &budget);
      const int exact = th.exact, bud = th.bud;
      const uint64_t blo = th.lo, bhi = th.hi;
      hit = exact || bud;
      if (hit) { ev->wait_rw++; if (!exact) ev->wait_rw_budget++; } else ev->rw_disjoint++;
      if (__builtin_expect(e->wsrc_on, 0) && bud && !exact) {   // the culprit span of a budget-only hit
        const uint32_t n = __atomic_fetch_add(&e->rw_budget_logs, 1u, __ATOMIC_RELAXED);
        if (n < 16u)
          fprintf(stderr, "[UP_RW_BUDGET #%u] t=%llu hw=%u tgt=%u rw_n=%u lbl_n=%u span=0x%llx..0x%llx pages=%llu rem_budget=%u\n",
                  n, (unsigned long long)t, (unsigned)h, tgt, nrw, (unsigned)e->tk_lbl_n[s_], (unsigned long long)blo,
                  (unsigned long long)bhi, (unsigned long long)((bhi - 1u) / MEM_PAGE - blo / MEM_PAGE + 1u), budget);
      }
    }
    if (!hit) continue;
    if (!h) { p_unassigned = 1; continue; }   // not on a HW queue yet: cannot be ordered against
    UP_ADD(t);
  }
  // vis_scope: every in-flight guest-shader ticket off tgt may read (bindless row) or write (UAV row) the twin. committed - ended <
  // EXEC_FLIGHT, so every slot scanned is its ticket's. A shader ticket not on a HW queue yet cannot be ordered against: refused
  // (unassigned). EXEC_UP_NEG_MAP_VIS_SHD (tests only) plants the unsound skip --neg catches.
  HwSync others = req;   // without the readers
  if (vis_mask && !src_gpu) {
    // vis_scope by hazard:
    // - UP_VIS_READ (a published row): WAR against any shader (tk_shd) on any queue;
    // - UP_VIS_UAV (ever_written or ShaderWrite): WAW against bindless UAV texture writers (tk_texw), skipping buffer-only compute
    //   shaders (tk_texw == 0) on HW1/HW0;
    // - UP_VIS_RT (RenderTarget only): WAW against render passes / RT-only clears, which run only on HW0 (execStreamNeedsPrimaryHw;
    //   explicit copies stamp last_used_ticket in gate a).
    const int texw_filter = !(vis_mask & UP_VIS_READ) ? 1 : 0;
    const int open_shd = b->open && __atomic_load_n(&e->rb_open_shd, __ATOMIC_ACQUIRE);
    const int open_texw = b->open && __atomic_load_n(&e->rb_open_texw, __ATOMIC_ACQUIRE);
    if (b->open) {
      if ((vis_mask & UP_VIS_READ) && open_shd) ev->open_dep = 1;
      else if ((vis_mask & UP_VIS_RT) && b->hw == 0u && open_shd) ev->open_dep = 1;
      else if ((vis_mask & UP_VIS_UAV) && (texw_filter ? open_texw : open_shd)) ev->open_dep = 1;
    }
    for (uint64_t t = ended + 1; t <= committed; t++) {
      const uint32_t s_ = (uint32_t)(t % EXEC_FLIGHT);
      if (e->state[s_] != 1 || !e->tk_shd[s_]) continue;
      const uint8_t h = e->tk_hw[s_];
      if (!h) { p_unassigned = 1; continue; }
      if (!(vis_mask & UP_VIS_READ)) {
        const int rt_on_h = ((vis_mask & UP_VIS_RT) && h == 1u) ? 1 : 0;
        const int uav_on_h = ((vis_mask & UP_VIS_UAV) && (!texw_filter || e->tk_texw[s_])) ? 1 : 0;
        if (!rt_on_h && !uav_on_h) continue;
      }
      if (h == tgt + 1u) continue;   // tgt runs in order (as every gate above)
      if (neg & EXEC_UP_NEG_MAP_VIS_SHD) continue;
      ev->vis_tk++;
      UP_ADD(t);
    }
    ev->vis_scoped = 1;
  }
#undef UP_ADD
  if (src_gpu) { pthread_mutex_unlock(&e->lock); return up_fb(ev, UP_FB_SRC_GPU, UP_SUB_NONE); }
  if (p_unstamped || p_unassigned || p_conv) {
    pthread_mutex_unlock(&e->lock);
    return up_fb(ev, UP_FB_OTHER, p_unassigned ? UP_SUB_UNASSIGNED : p_unstamped ? UP_SUB_UNSTAMPED : UP_SUB_CONV_PENDING);
  }
  HwSync scoped = req;
  hwsync_merge(&req, &e->pub_sync); hwsync_merge(&others, &e->pub_sync);
  for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) if (req.ev[h] > e->hw_committed.ev[h]) req.ev[h] = e->hw_committed.ev[h];
  if (record_stats) {   // statistics only (up_count / up_mark); skipped by callers that never read them
    HwSync eff = req;
    if (b->open) hwsync_merge(&eff, &b->wait_sync);
    for (uint64_t t = ended + 1; t <= committed; t++) {
      uint8_t h = e->tk_hw[t % EXEC_FLIGHT];
      if (e->state[t % EXEC_FLIGHT] != 1 || !h || h == tgt + 1u) continue;   // tgt is FIFO: never "saved"
      if (t <= eff.ev[h - 1u]) ev->waited++; else ev->saved++;
    }
  }
  e->req_edit = e->req_edit_sole = 0;
  if (__builtin_expect(e->wsrc_on, 0)) {
    for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++)
      e->req_src[h] = req.ev[h] > ended ? (uint16_t)((scoped.ev[h] == req.ev[h] ? EXEC_WS_RB : 0u) | (e->pub_sync.ev[h] == req.ev[h] ? EXEC_WS_PUB : 0u)) : 0u;
    e->req_all_site = e->req_all_sub = 0;
  }
  pthread_mutex_unlock(&e->lock);
  if (__builtin_expect(e->left_on, 0) && record_stats && vis_mask == UP_VIS_READ && e->dev.levels_seen) {
    int more = 0;
    for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) more |= req.ev[h] > others.ev[h];
    if (more) ev->for_readers = (uint8_t)(1 + e->dev.levels_seen(e->dev.self, i->jobs, i->n));
    if (ev->for_readers == 1) memcpy(req.less, others.less, sizeof req.less);
  }
  *out = req;
  ev->why = UP_FB_NONE; ev->sub = UP_SUB_NONE;
  return UP_FB_NONE;
}
static int up_scoped_req(Exec *e, const TicketBatch *b, const Item *i, uint32_t tgt, HwSync *out, UpEval *ev) {
  return up_scoped_req_ex(e, b, i, tgt, out, ev, e->up_vis_scope, 1);
}
// The wait of a split conversion-jobs ticket (HW0) of a narrowed map run. The jobs are evaluated as a MAINT upload on HW0 by
// up_scoped_req: every in-flight reader of a twin it tracks (last_used_ticket), every in-flight convert of the same twin or overlapping
// bytes (conv_vas), every in-flight raw writer of the source bytes (gate B, labels, physical aliases), the last page edit and pub_sync.
// 1: *out is that exact wait (HW0 joins by FIFO); 0: refused (a readback job, a demat / live-RT twin, an unknown alias, staged views
// ready, ...): the caller joins every HW queue. EXEC_UP_NEG_MAP_JOIN_DROP (tests): the HW1+ waits are dropped.
// *why (optional) is set on a refusal to its EXEC_P2_NARROW_WHY_* slot (map_jobs_narrow_why).
// A bindless-reachable twin (a published row, ever written, UAV / RT usage) is scoped by up_scoped_req_ex's vis_scope (every in-flight
// HW1+ guest-shader ticket) instead of refusing; *vis_tk (optional, set on success) counts those tickets, and is UINT32_MAX when gate A
// did not apply.
static int map_jobs_narrow_req(Exec *e, const ExecConvert *jobs, uint32_t n, HwSync *out, int *why, uint32_t *vis_tk) {
  if (why) *why = EXEC_P2_NARROW_WHY_OTHER;
  if (vis_tk) *vis_tk = UINT32_MAX;
  if (!n || !jobs) return 0;
  if (e->dev.has_ready_staged_views && e->dev.has_ready_staged_views(e->dev.self)) {
    if (why) *why = EXEC_P2_NARROW_WHY_STAGED;
    return 0;
  }
  Item it;
  memset(&it, 0, sizeof it);
  it.queue = MAINT; it.conv_scope = CONV_SCOPE_UPLOAD; it.conv_tag = UINT64_MAX;   // no conv_vas entry is its own
  it.jobs = (ExecConvert *)jobs; it.n = n;
  pthread_mutex_lock(&e->lock);
  it.arrival = e->arrivals;   // every row published so far counts (row_pub_arrival <= arrival: refused)
  pthread_mutex_unlock(&e->lock);
  TicketBatch nb;
  memset(&nb, 0, sizeof nb);
  UpEval ev;
  HwSync req = {0};
  if (up_scoped_req_ex(e, &nb, &it, 0u, &req, &ev, 1, 0) != UP_FB_NONE) {
    if (why)
      *why = ev.why == UP_FB_SRC_GPU ? EXEC_P2_NARROW_WHY_SRC_GPU
           : (ev.sub > UP_SUB_NONE && ev.sub < EXEC_P2_NARROW_WHY_SUBS) ? ev.sub : EXEC_P2_NARROW_WHY_OTHER;
    return 0;
  }
  if (__atomic_load_n(&e->up_neg, __ATOMIC_RELAXED) & EXEC_UP_NEG_MAP_JOIN_DROP)
    for (uint32_t h = 1; h < EXEC_HW_QUEUES; h++) req.ev[h] = 0;
  if (vis_tk && ev.vis_scoped) *vis_tk = ev.vis_tk;
  *out = req;
  return 1;
}
#define UP_INC(e, f) __atomic_add_fetch(&(e)->up.f, 1ull, __ATOMIC_RELAXED)
#define UP_ADDN(e, f, n) __atomic_add_fetch(&(e)->up.f, (uint64_t)(n), __ATOMIC_RELAXED)
// A scoped upload (up_scoped_req proved its exact wait set) runs on HW2 (XNATIVE_UP_HW2, default 1) so HW0 never carries upload converts
// and HW1 never waits on HW0 through MAINT.sync for one. Ordering:
// - the open batch: the upload leaves an open HW0 batch only when it does not depend on it (ev.open_dep == 0) and after flushing it and
//   evaluating again with tgt 2 (the flushed ticket is then waited on explicitly if needed); an open HW2 batch (earlier HW2 uploads only:
//   every other HW2 item commits at once) is joined: HW2 FIFO;
// - consumers: the HW2 ticket T joins MAINT.sync (b->touched_maint; its value ev[2] = T), which every later SUBMIT on any HW queue merges
//   (compute_submit_req_ex) and every MAINT CONVERT on HW0 joins (compute_all_hw_req: hw_committed), and a MAINT SIGNAL flushes it first
//   (signal_needs_flush): RAW for every later reader; HW1 waits on HW2:T instead of on HW0. Staged view patches made ready by it flush on
//   a later ticket that joins all HW (the SUBMIT micro-ticket or t_jobs on HW0) or, already ready, are refused here
//   (has_ready_staged_views);
// - tk_hw[T] = 3 and conv_vas stamped T at flush_batch, so later uploads, readbacks (rb_scoped_req) and converts of the same texture or
//   bytes wait on HW2:T; consecutive HW2 uploads share a ticket (caps / up_group_run as on HW0).
// up_hw2_why: the item-level preconditions (mode, three HW queues, size threshold, no ready staged patch: t_jobs would flush it into the
// HW2 ticket, which then joins every queue), and the refusal reason (EXEC_UP2_*) for [UPLOAD_SCOPE_HW2]. A lazy destination (or root)
// stays on HW0: texture_mat would materialize it inside the HW2 ticket (materialize_lazy re-points its view rows and queues device
// patches).
// member: i would join an already-open HW2 upload ticket (up_group_run, tgt 2): the size floor is a cost rule for opening a HW2 ticket
// (one more commit, the HW0 batch it splits), not an ordering rule, so a member below it joins (unless XNATIVE_UP_HW2=3, the strict
// floor); every member's own up_scoped_req(tgt 2) still proves its wait set.
// When a scoped upload head is below up_hw2_min, peek consecutive queued MAINT upload items under e->lock: if the burst's combined
// eligible bytes reach up_hw2_min, open a HW2 batch instead of putting the burst on HW0, which would switch between HW0 and HW2 tickets
// on alternating small/large items. A lone small upload (or a burst whose total stays below up_hw2_min) stays on HW0.
static int up_hw2_burst_ready_locked(const Exec *e, uint64_t head_arrival, uint64_t head_bytes, uint64_t min_bytes) {
  if (e->up_hw2 == 3) return 0;   // strict per-item floor
  // Only contiguous MAINT uploads arriving before the earliest pending non-MAINT item (title queues 0..MAPS-1 and MAPS) can coalesce with
  // this head on HW2. Skip already-held WAIT/WAIT_LABEL heads older than head_arrival (which next() already bypassed) and deferred
  // map_busy_wait heads.
  uint64_t next_non_maint = UINT64_MAX;
  for (uint32_t q = 0; q < MAINT; q++) {
    const Item *qh = e->queue[q].head;
    if (!qh || qh->map_busy_wait || qh->rt_late == XN_RL_HELD) continue;
    if (qh->arrival < head_arrival && (qh->kind == WAIT || qh->kind == WAIT_LABEL)) continue;
    if (qh->arrival < next_non_maint) next_non_maint = qh->arrival;
  }
  const int can_mat_lazy = e->dev.materialize_upload_targets != NULL ? 1 : 0;
  uint64_t sum = head_bytes;
  uint32_t seen = 0;
  for (const Item *it = e->queue[MAINT].head; it && seen < 32u; it = it->next, seen++) {
    if (it->arrival > next_non_maint) break;
    if (it->kind != CONVERT || it->conv_scope != CONV_SCOPE_UPLOAD || !it->n || !it->jobs ||
        it->done || it->on_commit || it->rb_req) break;
    uint64_t ib = 0;
    int ok = 1;
    for (uint32_t k = 0; k < it->n; k++) {
      if (it->jobs[k].to_title) { ok = 0; break; }
      ExecObject *o = execObject(it->jobs[k].texture), *r = o ? up_root(o) : NULL;
      if (!o || !r) { ok = 0; break; }
      const int is_lazy = __atomic_load_n(&o->lazy, __ATOMIC_ACQUIRE) || __atomic_load_n(&r->lazy, __ATOMIC_ACQUIRE);
      if (is_lazy) {
        if (!can_mat_lazy || o->was_demat || r->was_demat) { ok = 0; break; }
      } else if (!o->object || !r->object) {
        ok = 0; break;
      }
      ib += it->jobs[k].bytes;
    }
    if (!ok) break;
    sum += ib;
    if (sum >= min_bytes) return 1;
  }
  return 0;
}
static int up_hw2_why(Exec *e, const Item *i, int member, uint64_t min_bytes, uint64_t *bytes_out) {
  if (bytes_out) *bytes_out = 0;
  if (!e->up_hw2 || e->n_hw < 3u || !i->n || !i->jobs) return EXEC_UP2_OFF;
  // Pending host->GPU promotions must drain on HW0 (HW2 sets skip_decouple_ops=1), so uploads go to HW0 whenever
  // memHasPendingPromote(e->mem) is non-zero.
  if (e->mem && memHasPendingPromote(e->mem)) return EXEC_UP2_STAGED;
  uint64_t bytes = 0;
  for (uint32_t k = 0; k < i->n; k++) {
    if (i->jobs[k].to_title) return EXEC_UP2_TITLE;
    ExecObject *o = execObject(i->jobs[k].texture), *r = o ? up_root(o) : NULL;
    if (!o || !r || __atomic_load_n(&o->lazy, __ATOMIC_ACQUIRE) || __atomic_load_n(&r->lazy, __ATOMIC_ACQUIRE) ||
        !o->object || !r->object) return EXEC_UP2_LAZY;
    bytes += i->jobs[k].bytes;
  }
  if (bytes_out) *bytes_out = bytes;
  if (bytes < min_bytes && !(member && e->up_hw2 != 3)) {
    int burst = 0;
    if (!member && e->up_hw2 != 3) {
      pthread_mutex_lock(&e->lock);
      burst = up_hw2_burst_ready_locked(e, i->arrival, bytes, min_bytes);
      pthread_mutex_unlock(&e->lock);
    }
    if (!burst) return EXEC_UP2_SMALL;
  }
  if (e->dev.has_ready_staged_views && e->dev.has_ready_staged_views(e->dev.self)) return EXEC_UP2_STAGED;
  return EXEC_UP2_OK;
}
_Static_assert(EXEC_UP2_N <= sizeof ((ExecUpStats *)0)->hw2_why / sizeof ((ExecUpStats *)0)->hw2_why[0], "hw2_why holds EXEC_UP2_*");
static void up_hw2_count(Exec *e, const Item *i) {
  uint64_t bytes = 0;
  for (uint32_t k = 0; k < i->n; k++) bytes += i->jobs[k].bytes;
  UP_INC(e, hw2_ok); UP_ADDN(e, hw2_jobs, i->n); UP_ADDN(e, hw2_bytes, bytes);
}
#define UB_INC(e, f) __atomic_add_fetch(&(e)->ub.f, 1ull, __ATOMIC_RELAXED)
#define UB_ADDN(e, f, n) __atomic_add_fetch(&(e)->ub.f, (uint64_t)(n), __ATOMIC_RELAXED)
static void up_count(Exec *e, const UpEval *ev) {
  if (ev->lvl_disjoint) UP_INC(e, row_pub_level_disjoint);
  if (ev->abits & MEM_RB_MULTI_VA) UP_INC(e, alias_multi_va);
  if (ev->abits & MEM_RB_UNMAPPED) UP_INC(e, alias_unmapped);
  UP_ADDN(e, alias_wait_rw, ev->wait_rw);
  UP_ADDN(e, alias_wait_rw_budget, ev->wait_rw_budget);
  UP_ADDN(e, alias_wait_wb, ev->wait_wb);
  UP_ADDN(e, alias_rw_disjoint, ev->rw_disjoint);
  switch (ev->why) {
  case UP_FB_NONE:
    UP_INC(e, scoped); UP_ADDN(e, waits_saved, ev->saved); UP_ADDN(e, waited_tickets, ev->waited);
    if (ev->abits & (MEM_RB_MULTI_VA | MEM_RB_UNMAPPED)) UP_INC(e, alias_scoped);
    if (ev->row_pub_contract) {
      UP_INC(e, vis_row_pub_contract);
      UP_ADDN(e, row_pub_contract_saved, ev->saved);
    }
    if (ev->vis_scoped) UP_INC(e, vis_scoped);
    if (ev->for_readers) __atomic_add_fetch(&e->for_readers[ev->for_readers - 1], 1ull, __ATOMIC_RELAXED);
    return;
  case UP_FB_VIS: UP_INC(e, fallback_vis); break;
  case UP_FB_SRC_GPU: UP_INC(e, fallback_src_gpu); break;
  case UP_FB_ALIAS: UP_INC(e, fallback_alias); break;
  default: UP_INC(e, fallback_other); break;
  }
  switch (ev->sub) {
  case UP_SUB_VIS_ROW_PUB: UP_INC(e, vis_row_pub); break;
  case UP_SUB_VIS_EVER_WRITTEN: UP_INC(e, vis_ever_written); break;
  case UP_SUB_VIS_UAV_RT: UP_INC(e, vis_uav_rt); break;
  case UP_SUB_ALIAS_OUTSIDE: UP_INC(e, alias_outside); break;
  case UP_SUB_ALIAS_HOST: UP_INC(e, alias_host); break;
  case UP_SUB_ALIAS_PAGES_CAP: UP_INC(e, alias_pages_cap); break;
  case UP_SUB_ALIAS_NO_FN: UP_INC(e, alias_no_fn); break;
  case UP_SUB_SHAPE: UP_INC(e, other_shape); break;
  case UP_SUB_NOOBJ: UP_INC(e, other_noobj); break;
  case UP_SUB_DEMAT: UP_INC(e, other_demat); break;
  case UP_SUB_RT_LIVE: UP_INC(e, other_rt_live); break;
  case UP_SUB_MC2: UP_INC(e, other_mc2); break;
  case UP_SUB_SERIAL: UP_INC(e, other_serial); break;
  case UP_SUB_PENDING_SYNC: UP_INC(e, other_pending_sync); break;
  case UP_SUB_FIRST: UP_INC(e, other_first); break;
  case UP_SUB_UNSTAMPED: UP_INC(e, other_unstamped); break;
  case UP_SUB_UNASSIGNED: UP_INC(e, other_unassigned); break;
  case UP_SUB_CONV_PENDING: UP_INC(e, other_conv_pending); break;
  default: break;
  }
}
// wsrc_on only: [UP_ROWPUB_SAMPLE] for the first 32 uploads scoped by XNATIVE_UP_ROWPUB.
static void up_rowpub_sample(Exec *e, const UpEval *ev, const Item *i) {
  if (__builtin_expect(!e->wsrc_on, 1) || ev->why != UP_FB_NONE || !ev->row_pub_contract || !i->n || !i->jobs) return;
  if (__atomic_load_n(&e->up_rowpub_samples, __ATOMIC_RELAXED) >= 32u) return;
  const uint32_t k = __atomic_fetch_add(&e->up_rowpub_samples, 1u, __ATOMIC_RELAXED);
  if (k >= 32u) return;
  uint64_t bytes = 0; uint32_t lvls = 0;
  for (uint32_t j = 0; j < i->n; j++) {
    bytes += i->jobs[j].bytes;
    lvls |= i->jobs[j].level < 32u ? 1u << i->jobs[j].level : 0x80000000u;
  }
  const ExecObject *o = execObject(i->jobs[0].texture);
  fprintf(stderr, "[UP_ROWPUB_SAMPLE #%u] n=%u bytes=%llu saved=%llu tex=%u fmt=%u dim=%ux%u lvls=0x%x first_job_bytes=%u\n",
          k, i->n, (unsigned long long)bytes, (unsigned long long)ev->saved, (unsigned)i->jobs[0].texture,
          o ? o->format : 0u, o ? o->width : 0u, o ? o->height : 0u, lvls,
          (unsigned)(i->jobs[0].bytes > UINT32_MAX ? UINT32_MAX : i->jobs[0].bytes));
}
// After a scoped upload is in ticket b: only one that bypasses in-flight HW1/HW2 work (ev->saved > 0 for the effective wait) keeps later
// guest SUBMITs out of b (b->up_maint), so a HW1 submit waiting on MAINT.sync then waits for the upload's ticket, not for guest HW0 work
// put after it. Nothing is flushed before an upload: HW0 runs in order, so a preceding SUBMIT batch delays the upload (and MAINT.sync
// waiters) the same in or out of its ticket.
// up_iso_superseded_locked, under e->lock: a later HW0 upload already queued before every queued HW1/HW2 title SUBMIT supersedes this
// one's MAINT.sync (max-merged; HW0 runs in order): such a SUBMIT waits for that later upload's ticket, which ends after any guest HW0
// work joined to b anyway, so isolating b buys nothing (and costs a ticket). For speed only: a joined batch is always correct (its
// waiters wait for more).
static int up_iso_superseded_locked(const Exec *e, int *has_hw1_submit) {
  uint64_t a_up = UINT64_MAX, a_x = UINT64_MAX;
  for (uint32_t q = 0; q < MAPS; q++) {
    if (!__atomic_load_n(&e->queue[q].hw_class, __ATOMIC_ACQUIRE)) continue;   // HW0 title queues: FIFO behind b
    for (const Item *it = e->queue[q].head; it; it = it->next)
      if (it->kind == SUBMIT) { if (it->arrival < a_x) a_x = it->arrival; break; }
  }
  if (has_hw1_submit) *has_hw1_submit = (a_x != UINT64_MAX) ? 1 : 0;
  // Scan past HW2-sized uploads to find the earliest queued HW0-bound upload before a_x.
  for (const Item *it = e->queue[MAINT].head; it && it->arrival < a_x; it = it->next)
    if (it->kind == CONVERT && it->conv_scope == CONV_SCOPE_UPLOAD) {
      uint64_t by = 0;
      if (it->jobs) for (uint32_t k = 0; k < it->n; k++) by += it->jobs[k].bytes;
      if (by < e->up_hw2_min || !e->up_hw2) { a_up = it->arrival; break; }
    }
  return a_up != UINT64_MAX && a_up < a_x;
}
// Both call sites run with e->lock released (up_group_run after its next() unlock; run_batched's single-item path).
static void up_mark(Exec *e, TicketBatch *b, const UpEval *ev) {
  if (ev->why != UP_FB_NONE) return;
  // Only HW0 batches can accept later guest SUBMITs; HW2 upload tickets are already isolated from HW0/HW1 SUBMITs by the queue switch, so
  // never mark up_maint / iso_tickets on HW2.
  if (b->hw != 0u) return;
  if (!ev->saved) { UP_INC(e, scoped_nosave); return; }
  if (e->up_iso_mode == 0u) { UP_INC(e, iso_skip_off); return; }
  if (e->up_iso_mode >= 2u) {
    int has_hw1 = 0;
    burst_lock(e);
    const int sup = up_iso_superseded_locked(e, &has_hw1);
    pthread_mutex_unlock(&e->lock);
    if (e->up_iso_mode >= 3u && !has_hw1) { UP_INC(e, iso_skip_no_waiter); return; }
    if (sup) { UP_INC(e, iso_skip_superseded); return; }
  }
  if (!b->up_maint) UP_INC(e, iso_tickets);
  b->up_maint = 1;
}
// Back-to-back MAINT uploads in one t_jobs call (XNATIVE_UPLOAD_BATCH, dev.jobs_multi). it can join the call exactly as its own
// run_batched would have run: an upload of guest bytes into dense textures (no memory check probe; no done / on_commit).
// Exec-side fields only (callable under e->lock: no device call).
static int up_coalescable(const Item *it) {
  if (it->kind != CONVERT || it->queue != MAINT || it->conv_scope != CONV_SCOPE_UPLOAD || !it->n || !it->jobs ||
      it->n > EXEC_UPLOAD_BATCH_CAP || it->done || it->on_commit || it->rb_req || it->coh_hdst) return 0;
  for (uint32_t k = 0; k < it->n; k++) {
    const ExecConvert *j = &it->jobs[k];
    if (j->to_title || j->src_kind != GPU_CONV_SRC_GUEST || !j->texture) return 0;
    const ExecObject *o = execObject(j->texture);
    if (!o || o->kind != EXEC_TEXTURE) return 0;
    const ExecObject *base = (o->view && o->parent) ? execObject(o->parent) : o;
    const ExecObject *r = (o->parent && (o->view || o->lazy)) ? execObject(o->parent) : o;
    if (!base || !r) return 0;
  }
  return 1;
}
// Under e->lock: is h (the MAINT head) what next() returns now? Strictly the oldest ready head of every queue
// (skipping map_busy_wait, held WAIT/WAIT_LABEL heads, and SUBMITs blocked on maint_min, matching next()), and no
// map-only title SUBMIT (which may leapfrog older work) waiting: next()'s arrival pick, with no splice or leapfrog.
static int up_next_is_locked(Exec *e, const Item *h) {
  if (!h || e->queue[MAINT].head != h || e->gate || h->ahead) return 0;
  const uint64_t maint_min = min_maint_conv_seq_locked(e);
  for (uint32_t q = 0; q < MAINT; q++) {
    Item *x = e->queue[q].head;
    if (!x || x->map_busy_wait || x->rt_late == XN_RL_HELD) continue;
    if (q < MAPS && x->kind == SUBMIT && x->need_maint_seq && x->need_maint_seq >= maint_min) continue;
    if (held(e, x)) continue;
    if (x->arrival < h->arrival || x->ahead) return 0;
    if (x->kind == SUBMIT && map_only(x->stream)) return 0;
  }
  return !e->rl_item || rl_ends_locked(e, h) == XN_RL_ENDS;
}
// Under e->lock, peek the next non-conflicting `revive_prio` item that next(e, 0) will splice from MAINT when an older non-map title
// SUBMIT is waiting. Must match next()'s check.
static Item *up_peek_revive_splice_locked(Exec *e) {
  if (!e->maint_revive_queued || e->gate) return NULL;
  const uint64_t maint_min = min_maint_conv_seq_locked(e);
  const Queue *best = NULL;
  for (uint32_t q = 0; q <= MAINT; q++) {
    Item *i = e->queue[q].head;
    if (!i || (best && best->head->arrival < i->arrival)) continue;
    if (i->map_busy_wait || i->rt_late == XN_RL_HELD) continue;
    if (i->ahead) return NULL;
    if (q < MAPS && i->kind == SUBMIT && i->need_maint_seq && i->need_maint_seq >= maint_min) continue;
    if (held(e, i)) continue;
    best = &e->queue[q];
  }
  if (!best) return NULL;
  for (uint32_t q = 0; q < MAPS; q++) {
    Item *i = e->queue[q].head;
    if (!i || i->map_busy_wait || &e->queue[q] == best || i->kind != SUBMIT || !map_only(i->stream)) continue;
    if (i->ahead) return NULL;
    if (best->head->kind == SUBMIT && map_only(best->head->stream) && best->head->arrival < i->arrival) continue;
    if (!map_leap_blocked_locked(e, i)) return NULL;
  }
  if (best->head->kind != SUBMIT || map_only(best->head->stream)) return NULL;
  if (e->rl_item && rl_ends_locked(e, best->head) != XN_RL_ENDS) return NULL;
  Item **const pp = revive_first_locked(e, 1);
  return pp ? *pp : NULL;
}
// Under e->lock: would next(e, 0) return a MAINT upload now?
static int up_next_is_upload_locked(Exec *e) {
  const Item *h = e->queue[MAINT].head;
  if (h && h->kind == CONVERT && h->conv_scope == CONV_SCOPE_UPLOAD && up_next_is_locked(e, h)) return 1;
  h = up_peek_revive_splice_locked(e);
  return h && h->conv_scope == CONV_SCOPE_UPLOAD;
}
// The storage roots a coalesced call writes, and through which handle (UB_MULTI: more than one; within one item that
// is what its own call did). A job of a later item writing a root the call already writes through another handle (a
// view and its parent) must not run beside it: execConvRunEnd splits same-handle overlaps always, but different-handle
// aliases only with XNATIVE_CONV_MERGE on. Such an item ends the call (it starts the next one).
enum { UB_HCAP = 2u * EXEC_UPLOAD_BATCH_CAP, UB_MULTI = UINT32_MAX };
static uint32_t ub_root_of(uint32_t h) {
  const ExecObject *o = execObject(h);
  return (o && o->parent && (o->view || o->lazy)) ? o->parent : h;
}
static uint32_t ub_slot(const Exec *e, uint32_t root) {
  uint32_t s = (root * 2654435761u) & (UB_HCAP - 1u);
  while (e->ub_hroot[s] && e->ub_hroot[s] != root) s = (s + 1u) & (UB_HCAP - 1u);
  return s;
}
static int ub_root_hazard(const Exec *e, const Item *it) {
  for (uint32_t k = 0; k < it->n; k++) {
    const uint32_t r = ub_root_of(it->jobs[k].texture), s = ub_slot(e, r);
    if (e->ub_hroot[s] && e->ub_htex[s] != it->jobs[k].texture) return 1;
  }
  return 0;
}
static void ub_root_add(Exec *e, const Item *it) {
  for (uint32_t k = 0; k < it->n; k++) {
    const uint32_t r = ub_root_of(it->jobs[k].texture), s = ub_slot(e, r);
    if (!e->ub_hroot[s]) { e->ub_hroot[s] = r; e->ub_htex[s] = it->jobs[k].texture; e->ub_hused[e->ub_nused++] = s; }
    else if (e->ub_htex[s] != it->jobs[k].texture) e->ub_htex[s] = UB_MULTI;
  }
}
static void ub_root_reset(Exec *e) {
  for (uint32_t k = 0; k < e->ub_nused; k++) e->ub_hroot[e->ub_hused[k]] = 0;
  e->ub_nused = 0;
}
// The TicketBatch caps. A batch of uploads only (no guest SUBMIT, no readback) taking another MAINT upload may hold EXEC_UPLOAD_BATCH_CAP
// jobs and 256 items (else 512 jobs, 64 items).
static uint32_t conv_jobs_cap(const Exec *e, const TicketBatch *b, int up_item) {
  return (up_item && e->up_batch_on && !b->nsubs && !b->has_conv_readback) ? (uint32_t)EXEC_UPLOAD_BATCH_CAP : 512u;
}
static uint32_t conv_items_cap(const Exec *e, const TicketBatch *b, int up_item) {
  return (up_item && e->up_batch_on && !b->nsubs && !b->has_conv_readback) ? 256u : 64u;
}
// The call's scratch: `items` items, `jobs` jobs (never above EXEC_UPLOAD_BATCH_CAP but under a test's
// EXEC_UP_NEG_CAP, which must be caught by the max_jobs check, not by memory). The root table holds one slot per
// distinct root; it is sized for the cap and the coalescing loop stops before it would fill (ub_nused).
static void ub_reserve(Exec *e, uint32_t items, uint32_t jobs) {
  if (!e->ub_hroot) {
    e->ub_hroot = calloc(UB_HCAP, sizeof *e->ub_hroot);
    e->ub_htex = calloc(UB_HCAP, sizeof *e->ub_htex);
    e->ub_hused = malloc((size_t)UB_HCAP * sizeof *e->ub_hused);
    if (!e->ub_hroot || !e->ub_htex || !e->ub_hused) abort();
  }
  if (jobs > e->ub_cap_jobs) {
    uint32_t nc = e->ub_cap_jobs ? e->ub_cap_jobs : EXEC_UPLOAD_BATCH_CAP;
    while (nc < jobs) nc *= 2u;
    ExecConvert *nj = realloc(e->ub_jobs, (size_t)nc * sizeof *nj);
    if (!nj) abort();
    e->ub_jobs = nj; e->ub_cap_jobs = nc;
  }
  if (items > e->ub_cap_items) {
    uint32_t nc = e->ub_cap_items ? e->ub_cap_items * 2u : 64u;
    while (nc < items) nc *= 2u;
    Item **ni = realloc(e->ub_items, (size_t)nc * sizeof *ni);
    uint32_t *ne = realloc(e->ub_ends, (size_t)nc * sizeof *ne);
    if (ni) e->ub_items = ni;
    if (ne) e->ub_ends = ne;
    uint8_t *nf = realloc(e->ub_fail, nc);
    if (nf) e->ub_fail = nf;
    if (!ni || !ne || !nf) abort();
    e->ub_cap_items = nc;
  }
}
static void is_pure_revive_note(TicketBatch *b, const Item *m) {
  int pure = (m->queue == MAINT && m->revive_prio && m->conv_scope == CONV_SCOPE_UPLOAD &&
              !m->done && !m->on_commit && !b->has_conv_readback) ? 1 : 0;
  if (b->items == 0) b->only_revive_uploads = pure;
  else if (!pure) b->only_revive_uploads = 0;
}
static void is_pure_ds_early_note(TicketBatch *b, const Item *m) {
  int pure = (m->queue == MAINT && m->ds_early && m->conv_scope == CONV_SCOPE_UPLOAD &&
              !m->done && !m->on_commit && !b->has_conv_readback) ? 1 : 0;
  if (b->items == 0) b->only_ds_early = pure;
  else if (!pure) b->only_ds_early = 0;
}
// Encodes `head` (its batch already open on HW0) and every following coalescable MAINT upload that next() hands out now and that fits
// this ticket (caps, root hazard, and its own wait inside the batch's), in one dev.jobs_multi call. Members are dequeued with next()
// itself (all its bookkeeping), tapped, and fully accounted here exactly as their own CONVERT run would have (failure, converts, unqueue,
// the batch's convs); the head's accounting stays with the caller, which flushes staged views after all of them. *carry: an upload
// dequeued that needs another wait: the caller runs it next as its own item (*other: anything else next() returned, which never happens
// by up_next_is_locked). Returns the head's success; *any_fail / *any_revive: a member failed / is a revive upload.
static int up_group_run(Exec *e, TicketBatch *b, Item *head, int up_iso,
                        Item **carry, Item **other, int *any_fail, int *any_revive) {
  XN_EX_SCOPE(XN_EX_GROUP);
  const uint32_t tgt = b->hw;   // 0, or 2 (a HW2 upload call: every member must be a scoped HW2 upload)
  *carry = *other = NULL;
  ub_reserve(e, 64u, head->n);
  uint32_t nit = 1, total = head->n;
  uint64_t bytes = 0;
  e->ub_items[0] = head;
  memcpy(e->ub_jobs, head->jobs, (size_t)head->n * sizeof *head->jobs);
  e->ub_ends[0] = head->n;
  for (uint32_t k = 0; k < head->n; k++) bytes += head->jobs[k].bytes;
  ub_root_reset(e);
  ub_root_add(e, head);
  for (;;) {
    if (dead_load(e) || quit_load(e) || submit_halted_load(e)) break;
    (void)xnExPart(XN_EX_G_PICK);
    burst_lock(e);
    const uint64_t sp[5] = {e->sp_walked, e->sp_pairs, e->sp_subs, e->sp_writes, e->sp_pages};
    Item *h = e->queue[MAINT].head;
    int next_ok = h && up_next_is_locked(e, h);
    if (!next_ok && e->maint_revive_queued > 0 && !(tgt == 2u && head->ds_early)) {
      // Coalesce consecutive non-conflicting spliced revive_prio items even when an older non-map title SUBMIT is waiting (next(e, 0)
      // would splice it right after us anyway).
      Item *sp = up_peek_revive_splice_locked(e);
      if (sp) { h = sp; next_ok = 1; }
    }
    int ok = next_ok && h && up_coalescable(h) && !b->nlabels &&
             !(tgt == 2u && head->ds_early && !h->ds_early) &&
             up_waiters_allow_locked(e, b);   // not once a blocked thread's texture is in the call
    if (ok) {
      uint64_t hb = 0;
      for (uint32_t k = 0; k < h->n; k++) hb += h->jobs[k].bytes;
      const uint32_t neg = __atomic_load_n(&e->up_neg, __ATOMIC_RELAXED);
      if (e->ub_nused + h->n > UB_HCAP / 2u) {   // the root table's bound (implied by the job cap; kept under a neg test)
        ok = 0; UB_INC(e, split_cap);
      } else if (!(neg & EXEC_UP_NEG_CAP) && (total + h->n > EXEC_UPLOAD_BATCH_CAP || b->conv_jobs + total + h->n > conv_jobs_cap(e, b, 1) ||
          b->items + nit + 1u > conv_items_cap(e, b, 1) || bytes + hb > (64ull << 20))) {
        ok = 0; UB_INC(e, split_cap);
      } else if (!(neg & EXEC_UP_NEG_HAZARD) && ub_root_hazard(e, h)) {
        ok = 0; UB_INC(e, split_hazard);
      } else {
        bytes += hb;
      }
    }
    Item *got = ok ? next(e, 0) : NULL;
    if (got && e->ntex_waiters) __atomic_add_fetch(&e->up_wait_joined, 1ull, __ATOMIC_RELAXED);
    XnBurstFrame *const gf = xnJobsFrame();
    if (gf) {
      XN_BURST_ADD(gf, members, got != NULL); XN_BURST_ADD(gf, walked, e->sp_walked - sp[0]);
      XN_BURST_ADD(gf, pairs, e->sp_pairs - sp[1]); XN_BURST_ADD(gf, subs, e->sp_subs - sp[2]);
      XN_BURST_ADD(gf, writes, e->sp_writes - sp[3]); XN_BURST_ADD(gf, pages, e->sp_pages - sp[4]);
    }
    pthread_mutex_unlock(&e->lock);
    if (!got) break;
    if (got != h) { *other = got; break; }
    item_run_tap(e, h);   // a carried item resumes at convert_again (no second tap)
    // The member's own wait must already be in this ticket's (else it opens the next ticket).
    HwSync mreq;
    UpEval mev = {.why = UP_FB_OTHER, .sub = UP_SUB_SHAPE};
    uint64_t mbytes = 0;   // a member below the size floor joins the open HW2 ticket (up_hw2_why member)
    (void)xnExPart(XN_EX_G_ASK);
    if (tgt == 2u && up_iso && e->dev.materialize_upload_targets &&
        (!e->dev.pending_global_sync || !e->dev.pending_global_sync(e->dev.self))) {
      (void)xnExPart(XN_EX_G_MAKE);
      burst_materialize(e, h);
      (void)xnExPart(XN_EX_G_ASK);
    }
    if (up_iso && (tgt == 0u || up_hw2_why(e, h, 1, e->up_hw2_min, &mbytes) == EXEC_UP2_OK)) (void)up_scoped_req(e, b, h, tgt, &mreq, &mev);
    (void)xnExPart(XN_EX_G_JOIN);
    const int mwhy = mev.why;
    if (tgt != 0u && mwhy != UP_FB_NONE) { *carry = h; break; }   // not a HW2 upload: its own run decides
    int mneed_all = 0;
    if (mwhy != UP_FB_NONE) {
      uint32_t mhw = choose_convert_hw(e, MAINT, &mneed_all);
      mreq = mneed_all ? compute_all_hw_req_at(e, EXEC_ALL_SITE_MAINT_UP, (uint8_t)mev.sub) : compute_submit_req(e, MAINT, mhw, 0);
    }
    const int skip_chk = tgt == 2u && (__atomic_load_n(&e->up_neg, __ATOMIC_RELAXED) & EXEC_UP_NEG_HW2_MEMBER);   // tests only
    if (!skip_chk && batch_needs_flush_for(e, b, tgt, &mreq)) { *carry = h; break; }
    UP_INC(e, uploads);
    if (up_iso) {
      up_count(e, &mev); up_rowpub_sample(e, &mev, h); up_mark(e, b, &mev);
    }
    wait_joins(e, b, &mreq);
    if (tgt != 0u) {
      up_hw2_count(e, h);
      if (mbytes < e->up_hw2_min) UP_INC(e, hw2_member_small);
    }
    ub_reserve(e, nit + 1u, total + h->n);
    e->ub_items[nit] = h;
    if (tgt == 0u) open_note_submit_ns(e, h->submit_ns);
    memcpy(e->ub_jobs + total, h->jobs, (size_t)h->n * sizeof *h->jobs);
    total += h->n;
    e->ub_ends[nit++] = total;
    ub_root_add(e, h);
  }
  (void)xnExPart(XN_EX_GROUP);
  ub_root_reset(e);
  memset(e->ub_fail, 0, nit);
  g_exec_jobs_src = head->queued_by;
  int ok = dev_jobs_multi(e, e->ub_items, e->ub_jobs, total, e->ub_ends, nit, e->ub_fail);
  g_exec_jobs_src = NULL;
  (void)xnExPart(XN_EX_G_AFTER);
  if (!ok) memset(e->ub_fail, 1, nit);   // the encode failed: every item of the call (item_failed: refused jobs)
  UB_ADDN(e, calls_in, nit);
  UB_INC(e, calls_out);
  UB_ADDN(e, items_merged, nit - 1u);
  UB_ADDN(e, jobs, total);
  uint64_t mx = __atomic_load_n(&e->ub.max_jobs, __ATOMIC_RELAXED);
  while (total > mx && !__atomic_compare_exchange_n(&e->ub.max_jobs, &mx, total, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
  for (uint32_t k = 1; k < nit; k++) {
    Item *m = e->ub_items[k];
    const int mf = e->ub_fail[k] ? 1 : 0;
    unqueue_uploads(m->jobs, m->n);
    if (mf) {
      pthread_mutex_lock(&e->lock);
      mark_convert_failed_locked(e, m);
      pthread_mutex_unlock(&e->lock);
      *any_fail = 1;
      UB_INC(e, item_failures);
    } else {
      __atomic_add_fetch(&e->n.converts, m->n, __ATOMIC_RELAXED);
    }
    if (m->revive_prio) *any_revive = 1;
    b->touched_maint = 1;
    is_pure_revive_note(b, m);
    is_pure_ds_early_note(b, m);
    b->items++; b->conv_jobs += m->n;
    if (b->nconvs == b->cap_convs) { b->cap_convs = b->cap_convs ? b->cap_convs * 2 : 32; b->convs = realloc(b->convs, b->cap_convs * sizeof *b->convs); if (!b->convs) abort(); }
    b->convs[b->nconvs++] = (BatchConv){m, mf, 0};
  }
  if (e->ub_fail[0]) UB_INC(e, item_failures);
  return e->ub_fail[0] ? 0 : 1;
}
static void release_item_map_fence(Exec *e, Item *i) {
  if (i && i->map_fence_held) {
    i->map_fence_held = 0;
    if (e->c.map_release) e->c.map_release(e->c.ctx, i->arrival);
  }
}
static void xsub_la_clear(void) {
  g_xn_xsub_la.n = 0u;
  g_xn_xsub_la.queue = 0u;
  g_xn_xsub_la.ticket = 0ull;
}
// Fills the cross-SUBMIT `d->over` clamp lookahead for the final render pass of a SUBMIT when adjacent validated SUBMITs on the same
// queue will join this same HW0 TicketBatch.
static void xsub_la_prepare(Exec *e, const TicketBatch *b, const Item *cur, const ExecStream *cur_s,
                            uint32_t cur_encoders, int force_flush) {
  xsub_la_clear();
  if (!e || !b || !cur || !cur_s || !b->open || b->hw != 0u || b->sealed || b->up_maint || force_flush) return;
  if (xnrecOn() || __atomic_load_n(&e->max_barriers, __ATOMIC_ACQUIRE)) return;
  if (cur->queue >= MAPS || !cur_s->nops || cur_s->flags || !cur_encoders) return;
  if (e->plan[cur_encoders - 1u].kind != 0) return;

  Item *cands[XN_XSUB_LA_MAX];
  uint32_t ncands = 0u;
  pthread_mutex_lock(&e->lock);
  int ok_lock = !e->stop.armed && !__atomic_load_n(&e->cap.armed, __ATOMIC_ACQUIRE);
  if (ok_lock) {
    // Not if the SUBMIT has a non-clock label that will flush the batch for a waiting WAIT_LABEL.
    for (uint32_t k = 0u; k < cur_s->nops && ok_lock; k++) {
      if (cur_s->ops[k].op != EXEC_OP_LABEL) continue;
      const ExecLabel *l = &cur_s->labels[cur_s->ops[k].at];
      if (l->clock) continue;
      for (uint32_t qq = 0u; qq < QUEUES; qq++) {
        Item *w = e->queue[qq].head;
        if (w && w->kind == WAIT_LABEL && !w->pulsed && label_overlaps(l->va, l->bytes, w->va, w->word)) {
          ok_lock = 0;
          break;
        }
      }
    }
  }
  if (ok_lock) {
    for (Item *c = e->queue[cur->queue].head; c && ncands < XN_XSUB_LA_MAX; c = c->next) {
      if (c->kind != SUBMIT || !c->stream || !c->stream->nops || c->stream->flags) break;
      if (c->map_resumed || c->maint_upload_failed || c->map_busy_wait) break;
      if (e->rl_item && rl_shadow(c->stream)) break;   // RT_LATE: the held rest goes in front of it
      // Stop if another queue has an older ready item that could interleave before `c`.
      int earlier_other = 0;
      for (uint32_t qq = 0u; qq <= MAINT; qq++) {
        if (qq == cur->queue) continue;
        Item *oh = e->queue[qq].head;
        if (oh && oh->kind != READ && oh->rt_late != XN_RL_HELD && oh->arrival < c->arrival) { earlier_other = 1; break; }
      }
      if (earlier_other) break;
      cands[ncands++] = c;
    }
  }
  pthread_mutex_unlock(&e->lock);
  if (!ncands) return;

  uint32_t acc_items = b->items + 1u;
  uint32_t acc_ops = b->ops + cur_s->nops;
  uint32_t acc_draws = b->draws + cur_s->ndraws;
  uint64_t acc_up = b->upload_bytes + cur_s->upload_bytes;
  uint32_t acc_clocks = b->clock_labels;
  for (uint32_t k = 0u; k < cur_s->nops; k++) {
    if (cur_s->ops[k].op == EXEC_OP_LABEL && cur_s->labels[cur_s->ops[k].at].clock) acc_clocks++;
  }
  g_xn_xsub_la.queue = cur->queue;
  g_xn_xsub_la.ticket = b->ticket;

  for (uint32_t ci = 0u; ci < ncands; ci++) {
    const Item *c = cands[ci];
    const ExecStream *cs = c->stream;
    // Validate the candidate stream before any indexed access into cs->ops, cs->copies, cs->labels, cs->passes, cs->draws, or
    // pipeline/hardware checks.
    ExecRefusal bad[4]; int dead = 0;
    if (execCheckAll(cs, bad, 4, 1, &dead) != 0u) break;
    if (acc_items >= 64u || cs->nops > 2048u || acc_ops > 2048u - cs->nops ||
        (acc_draws >= 1000u && cs->ndraws >= 200u) ||
        cs->upload_bytes > (32ull << 20) || acc_up > (32ull << 20) - cs->upload_bytes) break;
    uint32_t pop = 0u; int pdead = 0; const char *pwhy = NULL;
    if (!stream_pipelines_ok(cs, &pop, &pdead, &pwhy)) break;
    int c_need_all = 0;
    if (execStreamNeedsPrimaryHw(cs, &c_need_all) != 1 || c_need_all) break;
    uint32_t c_clocks = 0u;
    int c_bad_op = 0;
    uint32_t first_pass_op = UINT32_MAX;
    for (uint32_t k = 0u; k < cs->nops; k++) {
      const uint32_t op = cs->ops[k].op;
      if (op == EXEC_OP_MAP || op == EXEC_OP_BUILD_AS || op == EXEC_OP_COPY_AS) { c_bad_op = 1; break; }
      if (op == EXEC_OP_LABEL && cs->labels[cs->ops[k].at].clock) c_clocks++;
      if (first_pass_op == UINT32_MAX) {
        if (op == EXEC_OP_PASS) first_pass_op = k;
        else if (op != EXEC_OP_LIST && op != EXEC_OP_BARRIER && op != EXEC_OP_LABEL) { c_bad_op = 1; break; }
      }
    }
    if (c_bad_op || first_pass_op == UINT32_MAX || acc_clocks + c_clocks > EXEC_CLOCKS) break;
    ExecEncoder cplan[16];
    const uint32_t cenc = execPlanWithFlags(cs, cplan, 16u, 0);
    if (cenc == 0u) break;
    const uint32_t cn = cenc < 16u ? cenc : 16u;
    uint32_t first_pass_end = 0u;
    for (uint32_t ei = 0u; ei < cn; ei++) {
      if (cplan[ei].kind == 0 && cplan[ei].first_op == first_pass_op) {
        first_pass_end = cplan[ei].first_op + cplan[ei].ops;
        break;
      }
    }
    if (!first_pass_end || first_pass_end > cs->nops) break;
    int addr_ok = 1;
    for (uint32_t k = 0u; k < first_pass_end; k++) {
      if (!addresses(e, cs, k)) { addr_ok = 0; break; }
    }
    if (!addr_ok) break;
    int has_ind = 0;
    for (uint32_t k = first_pass_op; k < first_pass_end && !has_ind; k++) {
      if (cs->ops[k].op != EXEC_OP_PASS) continue;
      const ExecPass *pp = &cs->passes[cs->ops[k].at];
      for (uint32_t dk = pp->first_draw; dk < pp->first_draw + pp->draws; dk++) {
        if (cs->draws[dk].flags & EXEC_DRAW_INDIRECT) { has_ind = 1; break; }
      }
    }
    if (!has_ind) break;
    g_xn_xsub_la.items[g_xn_xsub_la.n++] = (XnXsubLookaheadItem){
      .stream = cs,
      .submission = c->number,
      .first_pass_op = first_pass_op,
      .first_pass_end = first_pass_end,
    };
    acc_items++;
    acc_ops += cs->nops;
    acc_draws += cs->ndraws;
    acc_up += cs->upload_bytes;
    acc_clocks += c_clocks;
    // Only chain to the next queued SUBMIT if `cs` ends cleanly with this render pass.
    if (first_pass_end != cs->nops) break;
  }
}
// RT_LATE: the cut. The place of the first op of the rest, or 0: the stream goes out whole (counted by reason). The game's waits directly
// in front of the builds go with the builds: other streams run in between, and a wait at the end of the first part would be used up by
// them. Nothing but jobs and waits may stand in front (a label there would be published with the first part, which is right, but it never
// happens), and nothing else may be in the ticket: its end would be told with the first part.
static uint32_t rl_place(Exec *e, const TicketBatch *b, const ExecStream *s, int need_all_sync) {
  const uint32_t shadows = e->rl_shadows;
  uint32_t at = 0, build = 0, jobs = 0, other = 0;
  e->rl_shadows = 0;
  for (; build < s->nops && s->ops[build].op != EXEC_OP_BUILD_AS && s->ops[build].op != EXEC_OP_COPY_AS; build++) {
    const uint32_t op = s->ops[build].op;
    if (op == EXEC_OP_BARRIER) continue;
    at = build + 1u;
    if (op == EXEC_OP_DISPATCH) jobs++; else other++;
  }
  RL_INC(e, seen);
  uint32_t why = XN_RL_REFS;
  if (e->rl_stopped) why = XN_RL_STOPPED;
  else if (!shadows) why = XN_RL_NO_SHADOW;
  else if (other) why = XN_RL_OP;
  else if (!jobs) why = XN_RL_NO_JOB;
  else if (need_all_sync || b->hw != 1u) why = XN_RL_QUEUE;
  else if (xnrecOn() || (s->flags & (EXEC_ORDER_TOTAL | EXEC_TIMES)) || b->sealed || b->up_maint || e->open_barrier || e->open_used_map_q ||
           e->gate || e->rl_item) why = XN_RL_STATE;
  else if (b->nsubs || b->nconvs || b->nlabels || b->nsignals || b->items || b->ops || b->queues_mask || b->touched_maint || b->touched_pub || b->touched_rt ||
           e->open_pub_global || e->open_rt) why = XN_RL_BATCH;
  else if (ops_may_write_tex(s, at, s->nops)) why = XN_RL_TEX;   // an upload that comes in between does not wait for the rest
  if (why == XN_RL_REFS) return at;
  RL_INC(e, refs[why]);
  return 0u;
}
// [0, at) goes out in b's ticket, the rest goes back to the head of its queue, as an edit that has to wait does (range_fence below).
static void rl_hold(Exec *e, TicketBatch *b, Item *i, ExecStream *s, uint32_t encoders, uint32_t at) {
  dev_ops(e, s, encoders, 0, at, i->queue, i->number);
  b->queues_mask |= 1u << i->queue;
  if (e->dev.take_global_sync && e->dev.take_global_sync(e->dev.self)) { b->touched_pub = 1; e->open_pub_global = 1; }
  b->only_revive_uploads = 0; b->only_ds_early = 0;
  b->ops += at;
  const uint64_t t = flush_batch(e, b, i->arrival, FLUSH_OTHER);
  if (!t) {   // nothing of the stream went out
    RL_INC(e, first_failed);
    mark_queue_stream_failed(e, i->queue, s);
    free(i); finish_unbatched(e, 0); return;
  }
  i->resume_op = at; i->resume_ticket = t; i->map_resumed = 1; i->rt_late = XN_RL_HELD;
  RL_INC(e, cuts);
  __atomic_store_n(&e->rl.open, 1ull, __ATOMIC_RELAXED);
  pthread_mutex_lock(&e->lock);
  clear_queue_failed_locked(e, i->queue);
  i->rl_all = e->pub_ticket == t;   // whoever waits for all queues must wait for the builds
  e->rl_item = i; e->rl_since = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  Queue *rq = &e->queue[i->queue];
  e->splice_gen++;   // an older item is back in front
  i->next = rq->head; rq->head = i;
  at_set(&rq->head); at_set(&i->next);
  if (!i->next) rq->tail = &i->next;
  e->non_read_queued++;
  __atomic_store_n(&e->running_arrival, 0, __ATOMIC_RELEASE);
  pthread_cond_broadcast(&e->moved);
  pthread_mutex_unlock(&e->lock);
}
// The rest begins with the shadow map: behind the last ticket in front of it on queue 0, which is committed (the ticket is of another queue, so it was flushed).
static void rl_follow(const Exec *e, const Item *i, uint32_t hw, HwSync *req) {
  if (i->rl_why == XN_RL_SHADOW && hw != 0u) hwsync_set(req, 0, e->hw_committed.ev[0]);
}
static void run_batched(Exec *e, TicketBatch *b, Item *i) {
  XN_EX_SCOPE(XN_EX_RUN);
  __attribute__((cleanup(item_submit_guard_end))) ItemSubmitGuard sub_guard = {e, e->cur_item_submit_ns};
  e->cur_item_submit_ns = i->submit_ns;
  e->at_arrival = i->arrival;
  int max_bar = __atomic_load_n(&e->max_barriers, __ATOMIC_ACQUIRE);
  int force_flush = max_bar;
  if (i->kind != READ && !i->map_resumed) item_run_tap(e, i);   // READ goes on to run(), which records it
  if (__builtin_expect(__atomic_load_n(&g_xn_rt_late_log, __ATOMIC_RELAXED) != 0u, 0) && (i->kind == PRESENT || i->kind == PRESENT2)) {
    __atomic_store_n(&g_xn_rt_late_log, 0u, __ATOMIC_RELAXED);
    execRtLateReport(e, "asked");
  }
  Queue *q = &e->queue[i->queue];
  switch (i->kind) {
  case SUBMIT: {
    ExecStream *s = i->stream; ExecRefusal bad[4]; int dead = 0;
    // A fresh (not map_resumed) SUBMIT reads its execStopAt state in the same e->lock section as its producer-failure checks (one round
    // trip fewer; execStopAt is asynchronous, so an earlier read is as good), and its pre-encode op scan (submit_scan_op, up to the first
    // MAP) rides the addresses() pass (both read-only; addresses runs only after execCheckAll).
    SubmitScan sc = {0}; int scan_done = 0;
    int stop = 0; uint32_t at = 0;
    if (!i->map_resumed) {
      pthread_mutex_lock(&e->lock);
      int maint_bad = i->maint_upload_failed || take_maint_fail_for_submit_locked(e, i);
      int dep_bad = consume_dep_failed_for_submit_locked(e, i->queue) || maint_bad;
      if (!dep_bad) { stop = e->stop.armed && e->stop.queue == i->queue && e->stop.submission == i->number; at = stop ? e->stop.op : 0; }
      pthread_mutex_unlock(&e->lock);
      if (dep_bad) {
        __atomic_add_fetch(&e->faults.dep_invalidated, 1ull, __ATOMIC_RELAXED);
        mark_queue_stream_failed(e, i->queue, s);
        release_item_map_fence(e, i); free(i); if (!b->open) finish_unbatched(e, 0); return;
      }
      uint32_t pop = 0; int pdead = 0; const char *pwhy = NULL;
      if (!stream_pipelines_ok(s, &pop, &pdead, &pwhy)) {
        if (b->open) flush_batch(e, b, i->arrival, FLUSH_OTHER);
        execFault(e, pdead ? "dead-handle" : "refused-stream", "queue %u submission %llu: op %u: %s", i->queue, (unsigned long long)i->number, pop, pwhy);
        mark_queue_stream_failed(e, i->queue, s);
        release_item_map_fence(e, i); free(i); finish_unbatched(e, 0); return;
      }
      uint32_t nbad = execCheckAll(s, bad, 4, 1, &dead);
      if (nbad) {
        // Refused streams are always reported through execFault, never dropped with only a log line.
        execFault(e, dead ? "dead-handle" : "refused-stream", "queue %u submission %llu: %u ops, the first %u: %s", i->queue, (unsigned long long)i->number, nbad, bad[0].op, bad[0].what);
        mark_queue_stream_failed(e, i->queue, s);
        release_item_map_fence(e, i); free(i); if (!b->open) finish_unbatched(e, 0); return;
      }
      for (uint32_t k = 0; k < s->nops; k++) {
        if (!addresses(e, s, k)) {
          execFault(e, "refused-stream", "queue %u submission %llu: op %u: an address that is not reserved", i->queue, (unsigned long long)i->number, k);
          mark_queue_stream_failed(e, i->queue, s);
          release_item_map_fence(e, i); free(i); if (!b->open) finish_unbatched(e, 0); return;
        }
        if (!scan_done) scan_done = submit_scan_op(s, k, &sc);
      }
      scan_done = 1;
    }
    uint32_t encoders = execPlanWithFlags(s, e->plan, e->plan_room, max_bar);
    if (encoders > e->plan_room) { free(e->plan); e->plan = malloc((e->plan_room = encoders * 2) * sizeof *e->plan); if (!e->plan) abort(); execPlanWithFlags(s, e->plan, e->plan_room, max_bar); }
    if (i->map_resumed && !i->rt_late) { pthread_mutex_lock(&e->lock); stop = e->stop.armed && e->stop.queue == i->queue && e->stop.submission == i->number; at = stop ? e->stop.op : 0; pthread_mutex_unlock(&e->lock); }
    int32_t cap_op = -1;
    ExecCaptureHoldFn cap_hold_fn = NULL; void *cap_ctx = NULL;
    if (!stop && !i->rt_late && __builtin_expect(__atomic_load_n(&e->cap.armed, __ATOMIC_ACQUIRE), 0)) {
      pthread_mutex_lock(&e->lock);
      ExecCapturePickFn pk = e->cap.pick; cap_hold_fn = e->cap.on_hold; cap_ctx = e->cap.ctx;
      if (pk && cap_hold_fn) e->cap.in_cb = 1;
      pthread_mutex_unlock(&e->lock);
      if (pk && cap_hold_fn) {
        cap_op = pk(cap_ctx, i->queue, i->number, s);
        if (cap_op >= 0 && (uint32_t)cap_op >= s->nops) cap_op = -1;
        if (cap_op < 0) {
          pthread_mutex_lock(&e->lock); e->cap.in_cb = 0; pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock);
        }
      }
    }
    if (!scan_done) for (uint32_t k = 0; k < s->nops; k++) if (submit_scan_op(s, k, &sc)) break;   // map_resumed
    const int has_map = sc.has_map;
    const uint32_t s_clocks = sc.clocks;
    if (!s->nops && !stop) {
      if (i->sum != sum(s)) {
        execFault(e, "stream-touched", "queue %u submission %llu", i->queue, (unsigned long long)i->number);
        mark_queue_stream_failed(e, i->queue, s);
      } else {
        pthread_mutex_lock(&e->lock); clear_queue_failed_locked(e, i->queue); pthread_mutex_unlock(&e->lock);
        call_stream_done(s, 1, 0);
      }
      free(i); if (!b->open) finish_unbatched(e, 0); return;
    }
    if (e->n_hw > 1u && !stop && cap_op < 0 && i->queue < MAPS &&
        e->dev.has_ready_staged_views && e->dev.flush_staged_views &&
        e->dev.has_ready_staged_views(e->dev.self) && !dead_load(e) && !submit_halted_load(e)) {
      // Flush ready staged view-row patches in their own short ticket on HW0 before heavy graphics draws or HW1 async-compute submits, so
      // pub_sync never serializes HW1 behind a 15 ms HW0 render pass.
      if (b->open && (b->hw != 0u || b->draws > 0u || b->nsubs > 0u)) {
        flush_batch(e, b, i->arrival, b->hw != 0u ? FLUSH_HW_SWITCH : FLUSH_OTHER);
      }
      HwSync sreq = compute_all_hw_req_at(e, EXEC_ALL_SITE_STAGED, 0);
      int s_reason = b->open ? batch_flush_reason_for(e, b, 0, &sreq) : -1;
      if (s_reason >= 0) {
        flush_batch(e, b, i->arrival, (FlushReason)s_reason);
        sreq = compute_all_hw_req_at(e, EXEC_ALL_SITE_STAGED, 0);
      }
      if (!b->open) p2_note_staged_join(e);
      if (!dead_load(e) && !submit_halted_load(e) && open_batch(e, b, 0, &sreq)) {
        e->dev.flush_staged_views(e->dev.self);
        if (e->dev.take_global_sync && e->dev.take_global_sync(e->dev.self)) {
          b->touched_pub = 1;
          e->open_pub_global = 1;
        }
        flush_batch(e, b, i->arrival, FLUSH_OTHER);
      }
    }
    int need_all_sync = 0;
    uint32_t hw = choose_hw(e, i->queue, s, has_map, stop || cap_op >= 0, &need_all_sync);
    int timed_can_opt = __atomic_load_n(&e->timed_can_opt, __ATOMIC_ACQUIRE) != 0;
    if (has_map || stop || cap_op >= 0 || force_flush || ((s->flags & EXEC_TIMES) && !timed_can_opt) || i->queue == MAPS) {
      flush_batch(e, b, i->arrival, (has_map || i->queue == MAPS) ? FLUSH_MAP_SYNC : FLUSH_OTHER);
      if (i->queue == MAPS && !stop && cap_op < 0 && !force_flush && !i->map_fence_held && !i->map_resumed && try_async_pages(e, i)) return;
      hw = choose_hw(e, i->queue, s, has_map, stop || cap_op >= 0, &need_all_sync);
      if (cap_op >= 0) {
        uint32_t op = (uint32_t)cap_op;
        int ok_r = 1;
        uint64_t last_t = 0;
        if (op > 0) ok_r = range(e, i->queue, 0, need_all_sync, s, 0, op, encoders, i->number, &last_t);
        if (ok_r) cap_hold(e, cap_hold_fn, cap_ctx, 1, i->queue, i->number, op, s);
        if (ok_r && !__atomic_load_n(&e->dead, __ATOMIC_ACQUIRE)) {
          ok_r = range(e, i->queue, 0, need_all_sync, s, op, op + 1, encoders, i->number, &last_t);
          if (ok_r) cap_hold(e, cap_hold_fn, cap_ctx, 0, i->queue, i->number, op, s);
          if (ok_r && !__atomic_load_n(&e->dead, __ATOMIC_ACQUIRE) && op + 1 < s->nops)
            ok_r = range(e, i->queue, 0, need_all_sync, s, op + 1, s->nops, encoders, i->number, &last_t);
        }
        pthread_mutex_lock(&e->lock); e->cap.in_cb = 0; pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock);
        if (!ok_r || __atomic_load_n(&e->dead, __ATOMIC_ACQUIRE)) {
          mark_queue_stream_failed_ex(e, i->queue, s, last_t);
        } else if (i->sum != sum(s)) {
          execFault(e, "stream-touched", "queue %u submission %llu", i->queue, (unsigned long long)i->number);
          mark_queue_stream_failed_ex(e, i->queue, s, last_t);
        } else {
          pthread_mutex_lock(&e->lock); clear_queue_failed_locked(e, i->queue); pthread_mutex_unlock(&e->lock);
          call_stream_done(s, 1, last_t);
        }
        release_item_map_fence(e, i); free(i); finish_unbatched(e, 0); return;
      }
      uint64_t last_t = i->resume_ticket;
      if (stop) { if (at > s->nops) at = s->nops; if (!range(e, i->queue, 0, need_all_sync, s, 0, at, encoders, i->number, &last_t)) { mark_queue_stream_failed_ex(e, i->queue, s, last_t); release_item_map_fence(e, i); free(i); finish_unbatched(e, 0); return; } hold(e); }
      const uint32_t start_op = stop ? at : i->resume_op;
      uint32_t defer_op = 0, defer_end = 0;
      const int ran_rc = __atomic_load_n(&e->dead, __ATOMIC_ACQUIRE) ? 0 :
                         range_fence(e, i->queue, hw, need_all_sync, s, start_op, s->nops, encoders, i->number, &last_t,
                                    i->arrival, stop ? NULL : &defer_op, stop ? NULL : &defer_end);
      if (ran_rc < 0) {
        // map_acquire saw an existing slot.busy holder (fence stays armed on i->arrival). Push i back to the head of its queue and return
        // to loop() with e->busy = 0, e->open_ticket = 0 so MAINT 16 and other queues drain the existing holder without AB-BA deadlock.
        i->resume_op = defer_op;
        i->map_defer_end = defer_end;
        i->resume_ticket = last_t;
        i->map_busy_wait = 1;
        i->map_fence_held = 1;
        i->map_resumed = 1;
        pthread_mutex_lock(&e->lock);
        Queue *rq = &e->queue[i->queue];
        e->splice_gen++;   // an older item is back in front
        i->next = rq->head;
        rq->head = i;
        at_set(&rq->head); at_set(&i->next);
        if (!i->next) rq->tail = &i->next;
        if (i->kind != READ && i->kind != FAIL_PRODUCER && i->kind != RESET_QUEUE) e->non_read_queued++;
        e->map_busy_waits++;
        xnHunt(XN_HUNT_T2P);
        __atomic_store_n(&e->running_arrival, 0, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&e->moved);
        pthread_mutex_unlock(&e->lock);
        return;
      }
      i->map_fence_held = 0;   // map_run already released i->arrival if it ran; release below if dead skipped it
      const int ran_ok = ran_rc > 0;
      if (i->rt_late) rl_second_over(e, ran_ok);
      if (ran_ok) {
        if (i->sum != sum(s)) { execFault(e, "stream-touched", "queue %u submission %llu", i->queue, (unsigned long long)i->number); mark_queue_stream_failed_ex(e, i->queue, s, last_t); }
        else { pthread_mutex_lock(&e->lock); clear_queue_failed_locked(e, i->queue); pthread_mutex_unlock(&e->lock); call_stream_done(s, 1, last_t); }
      } else {
        if (e->c.map_release && i->map_resumed) e->c.map_release(e->c.ctx, i->arrival);
        mark_queue_stream_failed_ex(e, i->queue, s, last_t);
      }
      free(i); finish_unbatched(e, 0); return;
    }
    int s_has_rt = stream_has_rt(s);
    HwSync req = compute_submit_req_ex(e, i->queue, hw, need_all_sync, s_has_rt);
    if (i->rt_late) rl_follow(e, i, hw, &req);
    // Conservative timestamp slot demand for coalesced EXEC_TIMES submissions; cap open
    // TicketBatch at 512 slots so alternating clears/dispatches never exhaust the 2,048 non-clock slots.
    uint32_t s_time_slots = stream_max_time_slots(s, encoders);
    const int pre_req_reason = b->open ? batch_flush_reason_for(e, b, hw, &req) : -1;
    const int base_pre_flush = b->open && (pre_req_reason >= 0 || b->items >= 64u || b->ops + s->nops > 2048u || (b->draws >= 1000u && s->ndraws >= 200u) || b->conv_jobs > 512u || b->upload_bytes + s->upload_bytes > (32ull << 20) || b->clock_labels + s_clocks > EXEC_CLOCKS || (s_time_slots && b->time_slots + s_time_slots > 512u) || b->up_maint);
    // When hw0 is idle (hw_out == 0) flush on >= 64 ops or >= 16 draws; when hw0 has little left (hw_out == 1) flush between complete
    // SUBMITs once >= 256 ops, >= 64 draws, or >= 0.8 ms CPU encode time has accumulated so hw0 stays fed without mid-encoder splits.
    int idle_pre_flush = 0;
    if (!base_pre_flush &&
        xnBatchIdleEligible(b->open, b->hw, b->nsubs, b->up_maint, xnrecOn())) {
      const uint32_t hw0_out = hw_outstanding_count(e, 0u);
      uint64_t elapsed_ns = 0ull;
      if (hw0_out == 1u && b->open_start_ns &&
          b->ops < XN_BATCH_IDLE_RUNWAY_OPS && b->draws < XN_BATCH_IDLE_RUNWAY_DRAWS) {
        const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        elapsed_ns = now_ns >= b->open_start_ns ? (now_ns - b->open_start_ns) : 0ull;
      }
      if (xnBatchIdleShouldPreFlushRunway(b->open, b->hw, b->nsubs,
                                          b->up_maint, xnrecOn(),
                                          b->ops, b->draws, elapsed_ns, hw0_out)) {
        idle_pre_flush = 1;
        __atomic_add_fetch(&e->batch_idle_flushes, 1ull, __ATOMIC_RELAXED);
        __atomic_add_fetch(&e->batch_idle_pre_flushes, 1ull, __ATOMIC_RELAXED);
      }
    }
    if (base_pre_flush || idle_pre_flush) {
      if (b->up_maint) UP_INC(e, isolated);   // no guest SUBMIT joins a bypassing scoped upload's ticket
      const FlushReason pre_reason = idle_pre_flush ? FLUSH_IDLE_RUNWAY
                                   : pre_req_reason >= 0 ? (FlushReason)pre_req_reason
                                   : b->up_maint ? FLUSH_UP_ISO
                                   : FLUSH_CAPS;
      flush_batch(e, b, i->arrival, pre_reason);
      hw = choose_hw(e, i->queue, s, has_map, stop, &need_all_sync);
      req = compute_submit_req_ex(e, i->queue, hw, need_all_sync, s_has_rt);
      if (i->rt_late) rl_follow(e, i, hw, &req);
    }
    if (dead_load(e) || submit_halted_load(e) || !open_batch(e, b, hw, &req)) {
      if (i->rt_late) rl_second_over(e, 0);
      mark_queue_stream_failed(e, i->queue, s);
      free(i); if (!b->open) finish_unbatched(e, 0); return;
    }
    consume_queue_barrier(e, i->queue);
    const uint32_t first_op = i->rt_late ? i->resume_op : 0u;
    if (s_has_rt && !i->rt_late && __builtin_expect(rl_on(), 0)) {
      const uint32_t cut = rl_place(e, b, s, need_all_sync);
      if (cut) { rl_hold(e, b, i, s, encoders, cut); return; }
    }
    if (i->rt_late) {
      e->rl_second = b->ticket;
      if (i->rl_all) { b->touched_pub = 1; e->open_pub_global = 1; }
    }
    xsub_la_prepare(e, b, i, s, encoders, force_flush);
    dev_ops(e, s, encoders, first_op, s->nops, i->queue, i->number);
    xsub_la_clear();
    b->queues_mask |= (1u << i->queue);
    if (s_has_rt) {
      b->touched_rt = 1;
      e->open_rt = 1;
    }
    if (need_all_sync || (e->dev.take_global_sync && e->dev.take_global_sync(e->dev.self))) {
      b->touched_pub = 1;
      e->open_pub_global = 1;
    }
    b->only_revive_uploads = 0;
    b->only_ds_early = 0;
    b->items++; b->ops += s->nops; b->draws += s->ndraws; b->upload_bytes += s->upload_bytes; b->clock_labels += s_clocks; b->time_slots += s_time_slots;
    if (b->nsubs == b->cap_subs) { b->cap_subs = b->cap_subs ? b->cap_subs * 2 : 32; b->subs = realloc(b->subs, b->cap_subs * sizeof *b->subs); if (!b->subs) abort(); }
    b->subs[b->nsubs++] = (BatchSub){i, s};
    int flush_for_label = 0;
    pthread_mutex_lock(&e->lock);
    clear_queue_failed_locked(e, i->queue);
    if (e->queue[i->queue].ticket < b->ticket) e->queue[i->queue].ticket = b->ticket;
    for (uint32_t k = 0; k < s->nops; k++) if (s->ops[k].op == EXEC_OP_LABEL) {
      const ExecLabel *l = &s->labels[s->ops[k].at];
      if (b->nlabels == b->cap_labels) { b->cap_labels = b->cap_labels ? b->cap_labels * 2 : 32; b->labels = realloc(b->labels, b->cap_labels * sizeof *b->labels); if (!b->labels) abort(); }
      b->labels[b->nlabels++] = *l;
      if (!l->clock) {
        for (uint32_t qq = 0; qq < QUEUES; qq++) {
          Item *w = e->queue[qq].head;
          if (w && w->kind == WAIT_LABEL && !w->pulsed && label_overlaps(l->va, l->bytes, w->va, w->word)) { flush_for_label = 1; b->fence_why = wait_slot(e, qq) == b->hw ? XN_TK_LABEL_SAME : XN_TK_LABEL; break; }
        }
      }
    }
    const int more_queued = (e->non_read_queued > 0 || e->batch_depth > 0) ? 1 : 0;
    pthread_mutex_unlock(&e->lock);
    // After encoding a heavy SUBMIT onto an idle or nearly idle hw0 (hw_out <= 1) while more queued items (or an open execBatchBegin..End
    // block) follow, commit immediately between SUBMITs.
    int flush_for_idle = 0;
    if (!flush_for_label && !b->sealed &&
        xnBatchIdleEligible(b->open, b->hw, b->nsubs, b->up_maint, xnrecOn()) &&
        more_queued) {
      const uint32_t hw0_out = hw_outstanding_count(e, 0u);
      uint64_t elapsed_ns = 0ull;
      if (hw0_out == 1u && b->open_start_ns &&
          b->ops < XN_BATCH_IDLE_RUNWAY_OPS && b->draws < XN_BATCH_IDLE_RUNWAY_DRAWS) {
        const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        elapsed_ns = now_ns >= b->open_start_ns ? (now_ns - b->open_start_ns) : 0ull;
      }
      if (xnBatchIdleShouldPostFlushRunway(b->open, b->hw, b->nsubs,
                                           b->up_maint, xnrecOn(),
                                           more_queued, s->nops, b->ops, b->draws, elapsed_ns, hw0_out)) {
        flush_for_idle = 1;
        __atomic_add_fetch(&e->batch_idle_flushes, 1ull, __ATOMIC_RELAXED);
        __atomic_add_fetch(&e->batch_idle_post_flushes, 1ull, __ATOMIC_RELAXED);
      }
    }
    if (flush_for_label || b->sealed || flush_for_idle)
      flush_batch(e, b, 0, flush_for_idle ? FLUSH_IDLE_RUNWAY : (flush_for_label ? FLUSH_FENCE_SIG : FLUSH_OTHER));
    return;
  }
  case CONVERT: {
  convert_again:;   // an upload dequeued by up_group_run that needs its own ticket runs here next
    e->cur_item_submit_ns = i->submit_ns;
    e->at_arrival = i->arrival;
    // Explicit conversion home: title queue i->queue (< MAPS, FIFO with causing submission)
    // or MAINT (16, maintenance / DirectStorage / sync readback). t_jobs() emits full entry barriers itself.
    pthread_mutex_lock(&e->lock);
    int conv_dep_bad = (i->queue < MAPS && consume_dep_failed_for_submit_locked(e, i->queue)) ? 1 : 0;
    if (conv_dep_bad) {
      mark_convert_failed_locked(e, i);
      int dropped_va = conv_vas_drop_tag_locked(e, i->conv_tag);
      if (dropped_va) notify_va_progress_locked(e);
    }
    pthread_mutex_unlock(&e->lock);
    if (conv_dep_bad) {
      if (i->queue == MAINT) unqueue_uploads(i->jobs, i->n);
      __atomic_add_fetch(&e->faults.dep_invalidated, 1ull, __ATOMIC_RELAXED);
      if (i->on_commit) i->on_commit(i->on_commit_ctx, 0);
      if (i->done) { pthread_mutex_lock(&e->lock); *i->done = ~0ull; pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock); }
      conv_h_dsts(e, i, 1); free(i->jobs); free(i); if (!b->open) finish_unbatched(e, 0); return;
    }
    HwSync rb_sync;
    const int rb_scoped = (i->rb_req && rb_scoped_req(e, b, i, &rb_sync)) ? 1 : 0;   // flushed b
    // A MAINT upload skips the all-HW join when up_scoped_req proves it safe (else the all-HW wait, counted by reason; no flush, no
    // isolation). A scoped one joins an open HW0 batch whose wait covers it (batch_needs_flush_for below) and only keeps later SUBMITs
    // out of its ticket when it bypasses in-flight HW1/HW2 work (up_mark).
    const int up_item = (i->queue == MAINT && i->conv_scope == CONV_SCOPE_UPLOAD && !rb_scoped) ? 1 : 0;
    const int up_iso = (up_item && e->n_hw > 1u) ? 1 : 0;
    if (up_item) UP_INC(e, uploads);
    HwSync up_sync = {0};
    UpEval up_ev = {.why = UP_FB_OTHER, .sub = UP_SUB_SHAPE};
    uint32_t up_tgt = 0u;   // the HW queue a scoped upload runs on
    int up_fb_open = 0;
    int pre2_why = EXEC_UP2_OFF;   // up_hw2_why of this item (EXEC_UP2_OK: the HW2 evaluation then decided)
    uint64_t up_small_bytes = 0, pre2_bytes = 0;
    int hw2_member_open = 0;
    if (up_iso) {
      // Materialize non-demat lazy upload targets outside e->lock before up_hw2_why so brand-new streaming textures go to HW2 instead of
      // falling back with EXEC_UP2_LAZY.
      if (e->up_hw2 && e->n_hw >= 3u && e->dev.materialize_upload_targets &&
          (!e->dev.pending_global_sync || !e->dev.pending_global_sync(e->dev.self))) {
        burst_materialize(e, i);
      }
      // An upload runs on HW0 (choose_convert_hw: MAINT is all-sync on HW0), so a batch open on HW1/HW2 is flushed below in every case
      // (batch_needs_flush_for: another HW); flushing it first only lets the evaluation see it. Except an already-open HW2 batch that
      // this item may join (member=1).
      hw2_member_open = (b->open && b->hw == 2u) ? 1 : 0;
      const uint64_t hw2_floor = (b->open && b->hw == 0u &&
                                  (b->nsubs > 0 || (b->nconvs > 0 && !i->ds_early)) &&
                                  e->up_hw2_split_min > e->up_hw2_min)
          ? e->up_hw2_split_min : e->up_hw2_min;
      pre2_why = up_hw2_why(e, i, hw2_member_open, hw2_floor, &pre2_bytes);
      const int pre2 = pre2_why == EXEC_UP2_OK;
      if (pre2_why == EXEC_UP2_SMALL) up_small_bytes = pre2_bytes;
      if (b->open && b->hw != 0u && !(pre2 && b->hw == 2u)) { flush_batch(e, b, i->arrival, FLUSH_HW_SWITCH); hw2_member_open = 0; }
      up_tgt = b->open ? b->hw : 0u;
      (void)up_scoped_req(e, b, i, up_tgt, &up_sync, &up_ev);
      if (up_tgt == 2u && up_ev.why != UP_FB_NONE) {
        // Not joinable on HW2 (e.g. a HW0 writer of its bytes): close the HW2 batch, then evaluate as on HW0.
        flush_batch(e, b, i->arrival, FLUSH_HW_SWITCH);
        hw2_member_open = 0;
        up_tgt = 0u;
        (void)up_scoped_req(e, b, i, 0u, &up_sync, &up_ev);
      } else if (pre2 && up_tgt == 0u && up_ev.why == UP_FB_NONE) {
        if (__builtin_expect(__atomic_load_n(&e->up_neg, __ATOMIC_RELAXED) & EXEC_UP_NEG_HW2_OPEN, 0)) {
          up_tgt = 2u;   // unit-test negative control only (joins without leaving the batch)
        } else if (b->open && up_ev.open_dep) {
          up_fb_open = 1;   // it depends on the open HW0 batch (FIFO there): stays on HW0
        } else {
          // The open HW0 batch (if any) commits first; the HW2 evaluation then sees it as an ordinary ticket.
          if (b->open) flush_batch(e, b, i->arrival, FLUSH_HW_SWITCH);
          HwSync s2 = {0};
          UpEval ev2 = {.why = UP_FB_OTHER, .sub = UP_SUB_SHAPE};
          (void)up_scoped_req(e, b, i, 2u, &s2, &ev2);
          if (ev2.why == UP_FB_NONE) { up_tgt = 2u; up_sync = s2; up_ev = ev2; }
          else (void)up_scoped_req(e, b, i, 0u, &up_sync, &up_ev);   // b is closed now: the HW0 evaluation, exact
        }
      }
    }
    int up_why = up_ev.why;
    int conv_need_all = 0;
    uint32_t conv_hw = rb_scoped ? 2u : up_why == UP_FB_NONE ? up_tgt : choose_convert_hw(e, i->queue, &conv_need_all);
    // An all-HW convert's sub-reason: the upload's fallback, else a plain convert.
    const uint8_t all_sub = (uint8_t)(up_iso ? up_ev.sub : UP_SUB_NONE);
    HwSync req = rb_scoped ? rb_sync : up_why == UP_FB_NONE ? up_sync : conv_need_all ? compute_all_hw_req_at(e, EXEC_ALL_SITE_MAINT_UP, all_sub) : compute_submit_req(e, i->queue, conv_hw, 0);
    const int conv_req_reason = (!rb_scoped && b->open) ? batch_flush_reason_for(e, b, conv_hw, &req) : -1;
    const int conv_cap_flush = (!rb_scoped && b->open && (b->items >= conv_items_cap(e, b, up_item) || b->conv_jobs + i->n > conv_jobs_cap(e, b, up_item))) ? 1 : 0;
    if (!rb_scoped && b->open && (conv_req_reason >= 0 || conv_cap_flush || force_flush)) {
      const FlushReason c_reason = conv_req_reason == FLUSH_HW_SWITCH ? FLUSH_HW_SWITCH
                                 : conv_req_reason == FLUSH_MAP_SYNC ? FLUSH_MAP_SYNC
                                 : (up_item && conv_hw == 0u && pre2_why == EXEC_UP2_SMALL && b->hw == 0u && b->nsubs > 0u) ? FLUSH_SMALL_UP
                                 : conv_req_reason == FLUSH_CROSS_WAIT ? FLUSH_CROSS_WAIT
                                 : conv_cap_flush ? FLUSH_CAPS
                                 : FLUSH_OTHER;
      if (c_reason == FLUSH_SMALL_UP) {   // what the SMALL_UP label hides
        const FlushReason under = conv_req_reason == FLUSH_CROSS_WAIT ? FLUSH_CROSS_WAIT : conv_cap_flush ? FLUSH_CAPS : FLUSH_OTHER;
        __atomic_add_fetch(&e->up_small_under[under], 1ull, __ATOMIC_RELAXED);
        if (under == FLUSH_CROSS_WAIT) {
          const int xh = batch_xwait_hw(e, b, conv_hw, &req);
          if (xh >= 0) __atomic_add_fetch(&e->up_xwait_hw[xh], 1ull, __ATOMIC_RELAXED);
        }
      }
      flush_batch(e, b, i->arrival, c_reason);
      if (up_why == UP_FB_NONE && !(up_tgt == 2u && (__atomic_load_n(&e->up_neg, __ATOMIC_RELAXED) & EXEC_UP_NEG_HW2_OPEN))) {
        // If i only qualified for HW2 as a below-floor member of the just-flushed HW2 batch, re-check non-member eligibility (single item
        // or queued burst) before opening a new HW2 ticket.
        if (up_tgt == 2u && hw2_member_open) {
          hw2_member_open = 0;
          uint64_t re_bytes = 0;
          const int re_why = up_hw2_why(e, i, 0, e->up_hw2_min, &re_bytes);
          if (re_why != EXEC_UP2_OK) {
            pre2_why = re_why;
            if (re_why == EXEC_UP2_SMALL) up_small_bytes = re_bytes;
            up_tgt = 0u;
          }
        }
        up_why = up_scoped_req(e, b, i, up_tgt, &up_sync, &up_ev);
        if (up_why != UP_FB_NONE && up_tgt == 2u) { up_tgt = 0u; up_why = up_scoped_req(e, b, i, 0u, &up_sync, &up_ev); }
      }
      conv_need_all = 0;
      conv_hw = up_why == UP_FB_NONE ? up_tgt : choose_convert_hw(e, i->queue, &conv_need_all);
      req = up_why == UP_FB_NONE ? up_sync : conv_need_all ? compute_all_hw_req_at(e, EXEC_ALL_SITE_MAINT_UP, all_sub) : compute_submit_req(e, i->queue, conv_hw, 0);
    }
    if (up_iso) {
      up_count(e, &up_ev);
      up_rowpub_sample(e, &up_ev, i);
    }
    const int up_on_hw2 = (up_why == UP_FB_NONE && conv_hw == 2u) ? 1 : 0;
    if (up_iso && e->up_hw2 && e->n_hw >= 3u && up_why == UP_FB_NONE) {
      if (up_on_hw2) {
        up_hw2_count(e, i);
        if (hw2_member_open && pre2_bytes < e->up_hw2_min) UP_INC(e, hw2_member_small);
      } else if (up_fb_open) UP_INC(e, hw2_fb_open);
      else {
        UP_INC(e, hw2_fb_other);
        // Exactly one reason: the item precondition that failed, else the tgt-2 evaluation refused it.
        const int w2 = pre2_why != EXEC_UP2_OK ? pre2_why : EXEC_UP2_EVAL;
        UP_INC(e, hw2_why[w2]);
        if (w2 == EXEC_UP2_SMALL) {
          UP_ADDN(e, hw2_small_bytes, up_small_bytes);
          if (up_small_bytes < 65536u) UP_INC(e, hw2_small_lt64k);
        }
      }
    }
    if (dead_load(e) || submit_halted_load(e) || !open_batch(e, b, conv_hw, &req)) {
      if (i->queue == MAINT) unqueue_uploads(i->jobs, i->n);
      pthread_mutex_lock(&e->lock);
      mark_convert_failed_locked(e, i);
      int dropped_va = conv_vas_drop_tag_locked(e, i->conv_tag);
      if (dropped_va) notify_va_progress_locked(e);
      pthread_mutex_unlock(&e->lock);
      if (i->on_commit) i->on_commit(i->on_commit_ctx, 0);
      if (i->done) { pthread_mutex_lock(&e->lock); *i->done = ~0ull; pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock); }
      conv_h_dsts(e, i, 1); free(i->jobs); free(i); if (!b->open) finish_unbatched(e, 0); return;
    }
    if (rb_scoped && b->hw == 2u) RB_INC(e, hw2);
    if (up_iso) up_mark(e, b, &up_ev);
    g_exec_jobs_src = i->queued_by;
    conv_h_dsts(e, i, 0);
    int jok = 1;
    uint64_t last_submitted_t = 0ull;
    // XNATIVE_UPLOAD_BATCH: this upload and compatible queued uploads (including spliced revive_prio) in one dev.jobs_multi call.
    Item *up_carry = NULL, *up_other = NULL;
    int up_grp_fail = 0, up_grp_revive = 0;
    const int up_grp = (up_item && e->up_batch_on && e->dev.jobs_multi &&
                        !b->has_conv_readback && b->hw == (up_on_hw2 ? 2u : 0u) && !force_flush && !xnrecOn() &&
                        up_coalescable(i)) ? 1 : 0;
    if (up_grp) {
      jok = up_group_run(e, b, i, up_iso, &up_carry, &up_other, &up_grp_fail, &up_grp_revive);
    } else {
      jok = dev_jobs(e, i->jobs, i->n, i->arrival);
      for (uint32_t k = 0; k < i->n; k++) {
        if (i->jobs[k].to_title) { b->has_conv_readback = 1; break; }
      }
    }
    g_exec_jobs_src = NULL;
    conv_h_dsts(e, i, 1);
    if (i->queue == MAINT) {
      unqueue_uploads(i->jobs, i->n);
      // Not on the scoped lane (a ready staged patch makes the HW2 ticket wait on every queue), nor on a HW2 upload ticket (a later
      // all-HW ticket flushes the patches it made ready).
      if (e->dev.flush_staged_views && !rb_scoped && !up_on_hw2) e->dev.flush_staged_views(e->dev.self);
    }
    if (jok) {
      __atomic_add_fetch(&e->n.converts, i->n, __ATOMIC_RELAXED);
    } else {
      // Keep conv_vas pinned until flush_batch commits/retires or aborts this batch (dev.jobs may have partially encoded earlier jobs
      // before returning 0).
      pthread_mutex_lock(&e->lock);
      mark_convert_failed_locked(e, i);
      pthread_mutex_unlock(&e->lock);
    }
    if (e->dev.take_global_sync && e->dev.take_global_sync(e->dev.self)) {
      b->touched_pub = 1;
      e->open_pub_global = 1;
    }
    if (i->queue < MAPS) b->queues_mask |= (1u << i->queue);
    else b->touched_maint = 1;
    is_pure_revive_note(b, i);
    is_pure_ds_early_note(b, i);
    b->items++; b->conv_jobs += i->n;
    if (b->nconvs == b->cap_convs) { b->cap_convs = b->cap_convs ? b->cap_convs * 2 : 32; b->convs = realloc(b->convs, b->cap_convs * sizeof *b->convs); if (!b->convs) abort(); }
    b->convs[b->nconvs++] = (BatchConv){i, !jok, last_submitted_t};
    const int conv_post_cap = b->conv_jobs >= conv_jobs_cap(e, b, up_item) ? 1 : 0;
    if (i->done || force_flush || conv_post_cap || !jok || up_grp_fail ||
        up_waiters_flush(e, b, i->revive_prio || up_grp_revive))
      // The item up_group_run handed back is in no queue any more: it stays the running one, or "is anything older left?" is answered too early.
      flush_batch(e, b, up_carry ? up_carry->arrival : up_other ? up_other->arrival : 0, conv_post_cap ? FLUSH_CAPS : ((up_item && conv_hw == 0u && pre2_why == EXEC_UP2_SMALL) ? FLUSH_UP_SYNC : FLUSH_OTHER));
    if (up_carry) { i = up_carry; goto convert_again; }
    if (up_other) run_batched(e, b, up_other);
    return;
  }
  case SIGNAL: {
    // If an open batch holds a deferred signal on the same fence from another queue, flush first so this queue cannot overtake the
    // earlier signal (or compute a MAINT fail span before it publishes).
    if (b->open && b->nsignals > 0u) {
      for (uint32_t k = 0; k < b->nsignals; k++) {
        if (b->signals[k].fence == i->fence && b->signals[k].queue != i->queue) {
          flush_batch(e, b, i->arrival, FLUSH_FENCE_SIG);
          break;
        }
      }
    }
    Note *wake = NULL, **wake_tail = &wake;
    int q_failed = 0, stale = 0;
    pthread_mutex_lock(&e->lock);
    if (i->queue == MAINT) {
      stale = (i->reset_seq != i->fence->reset_seq);
      if (take_maint_fail_for_signal_locked(e, i, stale)) {
        q_failed = 1;
        fail_fence_locked(e, i->fence, i->value, i->reset_seq, 0, &wake_tail);
      }
    } else if (q->producer_failed || q->dep_failed) {
      if (b->open && b->nsignals > 0u) {
        pthread_mutex_unlock(&e->lock);
        flush_batch(e, b, i->arrival, FLUSH_FENCE_SIG);
        pthread_mutex_lock(&e->lock);
      }
      q_failed = 1;
      if (q->dep_failed) q->dep_signaled = 1;
      fail_fence_locked(e, i->fence, i->value, i->reset_seq, 0, &wake_tail);
    }
    pthread_mutex_unlock(&e->lock);
    if (stale) {
      free(i); if (!b->open) finish_unbatched(e, 0); return;
    }
    if (q_failed) {
      run_failed_notes(wake);
      free(i); if (!b->open) finish_unbatched(e, 0); return;
    }
    if (b->open && e->dev.take_global_sync && e->dev.take_global_sync(e->dev.self)) {
      b->touched_pub = 1;
      e->open_pub_global = 1;
    }
    int must_flush = b->open && (
      b->touched_pub ||
      (i->queue == MAINT && b->touched_maint) ||
      (i->queue < MAPS && b->nconvs > 0 && (b->queues_mask & (1u << i->queue)))
    );
    int nhw_flush = b->open && !must_flush &&
      (e->n_hw > 1 && i->queue < MAPS && (b->queues_mask & (1u << i->queue)));
    if (nhw_flush && FENCE_SIGNAL_COALESCE && !xnrecOn() &&
        b->nsignals < EXEC_BATCH_MAX_SIGNALS) {
      int has_waiter = 0;
      pthread_mutex_lock(&e->lock);
      // No coalescing if this fence already carries a peer-HW sync watermark above b->wait_sync, since due() must import that dependency
      // into e->queue[i->queue].sync before subsequent submits join b.
      for (uint32_t h = 0; h < e->n_hw; h++) {
        if (h != b->hw && i->fence->sync.ev[h] > b->wait_sync.ev[h]) {
          has_waiter = 1;
          break;
        }
      }
      if (has_waiter || i->fence->notes != NULL || i->fence->queued_waits > 0u ||
          __atomic_load_n(&i->fence->poll_flush, __ATOMIC_ACQUIRE) != 0u) {
        if (!has_waiter) b->fence_why = fence_waiter_locked(b, i->fence);
        has_waiter = 1;
      } else {
        b->signals[b->nsignals++] = (BatchSignal){
          .fence = i->fence,
          .value = i->value,
          .cpu_seq = i->cpu_seq,
          .reset_seq = i->reset_seq,
          .arrival = i->arrival,
          .queue = i->queue,
          .sub_idx = b->nsubs,
        };
        __atomic_add_fetch(&i->fence->in_open_batch, 1u, __ATOMIC_RELEASE);
      }
      pthread_mutex_unlock(&e->lock);
      if (!has_waiter) {
        __atomic_add_fetch(&e->coalesced_signals, 1ull, __ATOMIC_RELAXED);
        free(i);
        return;
      }
    }
    int signal_needs_flush = must_flush || nhw_flush;
    if (signal_needs_flush) {
      flush_batch(e, b, i->arrival, FLUSH_FENCE_SIG);
      // If a non-halted batch flush failed (e.g. encode_failed on a coalesced MAINT conversion), fail the fence immediately; if
      // submit_halted vetoed the batch, fall through to due() so ordered retirement preserves the prior in-flight tickets' completion
      // order.
      if (!dead_load(e) && !submit_halted_load(e)) {
        pthread_mutex_lock(&e->lock);
        if (i->queue == MAINT) {
          stale = (i->reset_seq != i->fence->reset_seq);
          if (take_maint_fail_for_signal_locked(e, i, stale)) {
            q_failed = 1;
            fail_fence_locked(e, i->fence, i->value, i->reset_seq, 0, &wake_tail);
          }
        } else if (q->producer_failed || q->dep_failed) {
          q_failed = 1;
          if (q->dep_failed) q->dep_signaled = 1;
          fail_fence_locked(e, i->fence, i->value, i->reset_seq, 0, &wake_tail);
        }
        pthread_mutex_unlock(&e->lock);
        if (stale) { free(i); finish_unbatched(e, 0); return; }
        if (q_failed) { run_failed_notes(wake); free(i); finish_unbatched(e, 0); return; }
      }
    }
    due(e, (Due){.ticket = q->ticket, .value = i->value, .cpu_seq = i->cpu_seq, .reset_seq = i->reset_seq, .fence = i->fence, .queue = i->queue});
    free(i); if (!b->open) finish_unbatched(e, 0); return;
  }
  case WAIT:
    // Fence dependency (or failure propagation) already applied atomically under e->lock in next().
    free(i); if (!b->open) finish_unbatched(e, 0); return;
  case WAIT_LABEL:
    if (!i->failed) {
      pthread_mutex_lock(&e->lock);
      wait_label_sync_locked(e, q, i);
      pthread_mutex_unlock(&e->lock);
    }
    free(i);
    notify_va_progress(e);
    if (!b->open) finish_unbatched(e, 0); return;
  case PRESENT: {
    pthread_mutex_lock(&e->lock);
    int p_bad = (i->queue < QUEUES && (e->queue[i->queue].producer_failed || e->queue[i->queue].dep_failed));
    pthread_mutex_unlock(&e->lock);
    if (p_bad) {
      __atomic_add_fetch(&e->faults.dep_invalidated, 1ull, __ATOMIC_RELAXED);
      free(i); if (!b->open) finish_unbatched(e, 0); return;
    }
    uint32_t s = 0; ExecObject *o = execObject(i->image);
    if (!o) {
      flush_batch(e, b, i->arrival, FLUSH_PRESENT);
      pthread_mutex_lock(&e->lock); if (i->queue < QUEUES) e->queue[i->queue].producer_failed = 1; pthread_mutex_unlock(&e->lock);
      execFault(e, "dead-handle", "present of %u", i->image);
      free(i); finish_unbatched(e, 0); return;
    }
    if (e->c.layer) {
      pthread_mutex_lock(&e->lock); while (e->shown_busy >> s & 1) s++; e->shown_busy |= 1u << s; pthread_mutex_unlock(&e->lock);
      HwSync req = compute_submit_req(e, i->queue, 0, 0);
      int p_reason = batch_flush_reason_for(e, b, 0, &req);
      if (p_reason >= 0) { flush_batch(e, b, i->arrival, (FlushReason)p_reason); req = compute_submit_req(e, i->queue, 0, 0); }
      if (open_batch(e, b, 0, &req)) {
        consume_queue_barrier(e, i->queue);
        int pok = e->dev.present(e->dev.self, i->image, i->src, i->interval, i->token, s);
        if (!pok) {
          pthread_mutex_lock(&e->lock);
          e->shown_busy &= ~(1u << s);
          if (i->queue < QUEUES) e->queue[i->queue].producer_failed = 1;
          pthread_cond_broadcast(&e->moved);
          pthread_mutex_unlock(&e->lock);
          flush_batch(e, b, 0, FLUSH_PRESENT);
          free(i); finish_unbatched(e, 0); return;
        }
        b->queues_mask |= (1u << i->queue);
        pthread_mutex_lock(&e->lock); if (e->queue[i->queue].ticket < b->ticket) e->queue[i->queue].ticket = b->ticket; pthread_mutex_unlock(&e->lock);
        flush_batch(e, b, 0, FLUSH_PRESENT);
      } else {
        pthread_mutex_lock(&e->lock);
        e->shown_busy &= ~(1u << s);
        if (i->queue < QUEUES) e->queue[i->queue].producer_failed = 1;
        pthread_cond_broadcast(&e->moved);
        pthread_mutex_unlock(&e->lock);
        free(i); finish_unbatched(e, 0); return;
      }
    } else {
      flush_batch(e, b, i->arrival, FLUSH_PRESENT);
    }
    due(e, (Due){.ticket = q->ticket, .token = i->token, .queue = i->queue, .slot = s, .show = e->c.layer != NULL});
    free(i); if (!b->open) finish_unbatched(e, 0); return;
  }
  case PRESENT2: {
    pthread_mutex_lock(&e->lock);
    int p2_bad = (i->queue < QUEUES && (e->queue[i->queue].producer_failed || e->queue[i->queue].dep_failed));
    pthread_mutex_unlock(&e->lock);
    if (p2_bad) {
      __atomic_add_fetch(&e->faults.dep_invalidated, 1ull, __ATOMIC_RELAXED);
      free(i); if (!b->open) finish_unbatched(e, 0); return;
    }
    if (!e->dev.present2 || dead_load(e) || submit_halted_load(e)) {
      free(i); if (!b->open) finish_unbatched(e, 0); return;
    }
    ExecObject *o0 = i->plane0 ? execObject(i->plane0) : NULL;
    ExecObject *o1 = i->plane1 ? execObject(i->plane1) : NULL;
    ExecHandle h0 = (o0 && o0->kind == EXEC_TEXTURE) ? i->plane0 : 0;
    ExecHandle h1 = (o1 && o1->kind == EXEC_TEXTURE) ? i->plane1 : 0;
    if (!h0 && !h1) {
      pthread_mutex_lock(&e->lock); if (i->queue < QUEUES) e->queue[i->queue].producer_failed = 1; pthread_mutex_unlock(&e->lock);
      free(i); if (!b->open) finish_unbatched(e, 0); return;
    }
    // Flush any pre-existing open TicketBatch BEFORE waiting for a presenter slot so already-encoded
    // GPU work commits immediately and never stalls behind a full presenter ring.
    if (b->open) flush_batch(e, b, i->arrival, FLUSH_PRESENT);
    if (e->dev.wait_present2 && !e->dev.wait_present2(e->dev.self, i->p2_flags)) {
      free(i); finish_unbatched(e, 0); return;
    }
    if (e->dev.present2_async) {
      HwSync areq = compute_all_hw_req_at(e, EXEC_ALL_SITE_PRESENT, 0);
      int as = e->dev.present2_async(e->dev.self, h0, h1, i->frame_no, i->p2_flags, areq.ev);
      if (as >= 0 || as == -2) {
        free(i); finish_unbatched(e, 0); return;
      }
    }
    HwSync req = compute_all_hw_req_at(e, EXEC_ALL_SITE_PRESENT, 0);
    if (!open_batch(e, b, 0, &req)) { free(i); finish_unbatched(e, 0); return; }
    consume_queue_barrier(e, i->queue);
    int s = e->dev.present2(e->dev.self, h0, h1, i->frame_no, i->p2_flags);
    if (s >= 0) {
      b->queues_mask |= (1u << i->queue);
      uint64_t pt = b->ticket;
      pthread_mutex_lock(&e->lock);
      if (e->queue[i->queue].ticket < pt) e->queue[i->queue].ticket = pt;
      pthread_mutex_unlock(&e->lock);
      flush_batch(e, b, 0, FLUSH_PRESENT);
      due(e, (Due){.ticket = pt, .token = i->frame_no, .queue = i->queue, .slot = (uint32_t)s, .show = 2});
    } else if (b->open) {
      flush_batch(e, b, 0, FLUSH_PRESENT);
    }
    free(i); if (!b->open) finish_unbatched(e, 0); return;
  }
  case READ:
    flush_batch(e, b, i->arrival, FLUSH_OTHER);
    run(e, i, 0);
    return;
  case FAIL_PRODUCER:
    pthread_mutex_lock(&e->lock);
    if (i->queue < QUEUES) e->queue[i->queue].producer_failed = 1;
    for (uint32_t k = 0; k < i->nfail_labels; k++) fail_label_locked(e, &i->fail_labels[k]);
    pthread_mutex_unlock(&e->lock);
    free(i->fail_labels);
    i->fail_labels = NULL;
    free(i); if (!b->open) finish_unbatched(e, 0); return;
  case RESET_QUEUE:
    pthread_mutex_lock(&e->lock);
    clear_queue_failed_locked(e, i->queue);
    pthread_mutex_unlock(&e->lock);
    free(i); if (!b->open) finish_unbatched(e, 0); return;
  }
}
static void hold(Exec *e) { // execStopAt: everything before has ended, tools may read, nothing else begins
  wait_ended(e); pthread_mutex_lock(&e->lock); uint64_t outer_arrival = e->running_arrival;
  e->stop.held = 1; e->stop.armed = 0; pthread_cond_broadcast(&e->moved);
  while (!e->stop.resume && !quit_load(e) && !dead_load(e)) {
    Item *i = NULL; for (Item **at = &e->queue[MAINT].head; *at; at = &(*at)->next) if ((*at)->kind == READ) { i = *at; if (!(*at = i->next)) e->queue[MAINT].tail = at; at_set(at); (void)item_left_locked(e, i); break; }
    if (i) { rb_note_locked(e, i->arrival); if (!e->running_arrival || i->arrival < e->running_arrival) __atomic_store_n(&e->running_arrival, i->arrival, __ATOMIC_RELEASE); pthread_mutex_unlock(&e->lock); run(e, i, outer_arrival); pthread_mutex_lock(&e->lock); continue; }
    e->sleeping = 1; { XN_EX_SCOPE(XN_EX_IDLE); g_poke_wk.who = 0; XN_WT_SCOPE(XN_WT_EXEC_IDLE, 0, &g_poke_wk); pthread_cond_wait(&e->work, &e->lock); } e->sleeping = 0;
  }
  __atomic_store_n(&e->running_arrival, outer_arrival, __ATOMIC_RELEASE);
  e->stop.held = e->stop.resume = 0; pthread_mutex_unlock(&e->lock);
}
typedef struct {
  Exec *e; ExecCaptureHoldFn fn; void *ctx;
  int before; uint32_t queue, op; uint64_t submission; const ExecStream *s;
} CapHoldArg;
static void *cap_hold_thread(void *raw) {
  CapHoldArg *a = raw;
  pthread_mutex_lock(&a->e->lock);
  a->e->cap.hold_tid = pthread_self(); a->e->cap.has_hold_tid = 1;
  while (!a->e->cap.held && !quit_load(a->e) && !dead_load(a->e)) pthread_cond_wait(&a->e->moved, &a->e->lock);
  int go = a->e->cap.held && !quit_load(a->e) && !dead_load(a->e);
  pthread_mutex_unlock(&a->e->lock);
  if (go) a->fn(a->ctx, a->before, a->queue, a->submission, a->op, a->s);
  pthread_mutex_lock(&a->e->lock);
  a->e->cap.has_hold_tid = 0;
  a->e->cap.resume = 1;
  poke(a->e);
  pthread_mutex_unlock(&a->e->lock);
  return NULL;
}
static void cap_hold(Exec *e, ExecCaptureHoldFn fn, void *ctx, int before, uint32_t queue, uint64_t submission, uint32_t op, const ExecStream *s) {
  CapHoldArg a = {e, fn, ctx, before, queue, op, submission, s};
  wait_ended(e);
  pthread_mutex_lock(&e->lock);
  uint64_t outer_arrival = e->running_arrival;
  e->cap.held = 1; e->cap.resume = 0;
  pthread_cond_broadcast(&e->moved);
  pthread_mutex_unlock(&e->lock);
  pthread_t th;
  if (pthread_create(&th, NULL, cap_hold_thread, &a) != 0) {
    pthread_mutex_lock(&e->lock); __atomic_store_n(&e->running_arrival, outer_arrival, __ATOMIC_RELEASE); e->cap.held = 0; e->cap.resume = 0; pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock);
    execFault(e, "capture-thread", "pthread_create failed for Stage-1 capture hold");
    return;
  }
  pthread_mutex_lock(&e->lock);
  while (!e->cap.resume && !quit_load(e) && !dead_load(e)) {
    Item *i = NULL;
    for (Item **at = &e->queue[MAINT].head; *at; at = &(*at)->next)
      if ((*at)->kind == READ) { i = *at; if (!(*at = i->next)) e->queue[MAINT].tail = at; at_set(at); (void)item_left_locked(e, i); break; }
    if (i) { rb_note_locked(e, i->arrival); if (!e->running_arrival || i->arrival < e->running_arrival) __atomic_store_n(&e->running_arrival, i->arrival, __ATOMIC_RELEASE); pthread_mutex_unlock(&e->lock); run(e, i, outer_arrival); pthread_mutex_lock(&e->lock); continue; }
    e->sleeping = 1; { XN_EX_SCOPE(XN_EX_IDLE); g_poke_wk.who = 0; XN_WT_SCOPE(XN_WT_EXEC_IDLE, 0, &g_poke_wk); pthread_cond_wait(&e->work, &e->lock); } e->sleeping = 0;
  }
  if (dead_load(e) || quit_load(e)) {
    for (Item **at = &e->queue[MAINT].head; *at;) {
      if ((*at)->kind == READ) {
        Item *r = *at;
        if (!(*at = r->next)) e->queue[MAINT].tail = at;
        at_set(at);
        (void)item_left_locked(e, r);
        if (r->answer) *r->answer = -1;
        free(r);
      } else {
        at = &(*at)->next;
      }
    }
  }
  __atomic_store_n(&e->running_arrival, outer_arrival, __ATOMIC_RELEASE);
  e->cap.held = 0; e->cap.resume = 0;
  pthread_cond_broadcast(&e->moved);
  pthread_mutex_unlock(&e->lock);
  pthread_join(th, NULL);
}
static void *loop(void *ctx) {
  Exec *e = ctx; pthread_setname_np("exec"); xnProfSetExecThread(1); xnExThread(); pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0); pthread_mutex_lock(&e->lock);
  TicketBatch *b = &e->batch;
  for (;;) {
    if (b->open && e->flush_waiters) {   // execWaitAllCommitted waits for the open ticket
      pthread_mutex_unlock(&e->lock);
      flush_batch(e, b, 0, FLUSH_OTHER);
      pthread_mutex_lock(&e->lock);
      e->busy = 0; pthread_cond_broadcast(&e->moved);
    }
    if (b->open && (b->nlabels > 0 || (b->nconvs > 0 && __atomic_load_n(&e->revive_waiters, __ATOMIC_ACQUIRE) > 0u))) {
      int need_flush_rev = (b->nconvs > 0 && __atomic_load_n(&e->revive_waiters, __ATOMIC_ACQUIRE) > 0u) ? 1 : 0;
      // Not while the next item is another upload and no blocked thread's texture is in the batch. With anything else next, or nothing,
      // the batch commits: a waiter never sits behind an idle open batch.
      if (need_flush_rev && up_waiters_allow_locked(e, b) && up_next_is_upload_locked(e)) {
        need_flush_rev = 0;
        __atomic_add_fetch(&e->up_wait_kept, 1ull, __ATOMIC_RELAXED);
      }
      int need_flush_lbl = 0;
      for (uint32_t q = 0; q < QUEUES && !need_flush_lbl; q++) {
        Item *h = e->queue[q].head;
        if (h && h->kind == WAIT_LABEL && !h->pulsed) {
          for (uint32_t k = 0; k < b->nlabels; k++)
            if (label_overlaps(b->labels[k].va, b->labels[k].bytes, h->va, h->word)) { need_flush_lbl = 1; b->fence_why = wait_slot(e, q) == b->hw ? XN_TK_LABEL_SAME : XN_TK_LABEL; break; }
        }
      }
      if (need_flush_rev || need_flush_lbl) {
        if (need_flush_rev) __atomic_add_fetch(&e->up_wait_flushes, 1ull, __ATOMIC_RELAXED), e->pub_flushed[2]++;
        pthread_mutex_unlock(&e->lock);
        flush_batch(e, b, 0, need_flush_lbl ? FLUSH_FENCE_SIG : FLUSH_OTHER);
        pthread_mutex_lock(&e->lock);
        e->busy = 0; pthread_cond_broadcast(&e->moved);
      }
    }
    if (b->open && b->nsignals > 0u) {
      int sig_w = 0, sig_c = 0;
      if (batch_signals_need_flush_locked(e, b, &sig_w, &sig_c)) {
        if (sig_w) __atomic_add_fetch(&e->coalesced_signal_flushes_wait, 1ull, __ATOMIC_RELAXED);
        else __atomic_add_fetch(&e->coalesced_signal_flushes_cpu, 1ull, __ATOMIC_RELAXED);
        if (xnBurstFrame()) b->fence_why = batch_waiter_locked(e, b);
        pthread_mutex_unlock(&e->lock);
        flush_batch(e, b, 0, FLUSH_FENCE_SIG);
        pthread_mutex_lock(&e->lock);
        e->busy = 0; pthread_cond_broadcast(&e->moved);
      }
    }
    uint64_t news = e->news; look(e); int stopped = dead_load(e) || quit_load(e) || submit_halted_load(e);
    // Look again at any queue head deferred on map_busy_wait, outside e->lock (lock order).
    if (!stopped && e->map_busy_waits > 0 && e->c.map_acquire) {
      Item *probes[QUEUES + 1];
      uint32_t nprobes = 0;
      for (uint32_t q = 0; q <= MAINT; q++) {
        Item *h = e->queue[q].head;
        if (h && h->map_busy_wait && (!e->gate || h->ahead)) {
          probes[nprobes++] = h;
        }
      }
      if (nprobes > 0) {
        pthread_mutex_unlock(&e->lock);
        uint8_t ready[QUEUES + 1];
        for (uint32_t p = 0; p < nprobes; p++) {
          Item *h = probes[p];
          ready[p] = (uint8_t)map_acquire_stream_range(e, h->arrival, h->stream, h->resume_op, h->map_defer_end);
        }
        pthread_mutex_lock(&e->lock);
        for (uint32_t p = 0; p < nprobes; p++) {
          if (ready[p] && probes[p]->map_busy_wait) {
            probes[p]->map_busy_wait = 0;
            if (e->map_busy_waits > 0) e->map_busy_waits--;
          }
        }
        stopped = dead_load(e) || quit_load(e) || submit_halted_load(e);
      }
    }
    // Check again under the same e->lock held into next(): look()/map_acquire may have dropped e->lock and a WAIT/WAIT_LABEL or waiter
    // arrived on a queue with deferred signals.
    if (!stopped && b->open && b->nsignals > 0u && batch_signals_need_flush_locked(e, b, NULL, NULL))
      continue;
    e->map_taken = 0;   // whatever was taken before has run, was put back or has failed
    Item *i = stopped ? NULL : next(e, 0);
    if (stopped && b->open) {
      pthread_mutex_unlock(&e->lock);
      flush_batch(e, b, 0, FLUSH_OTHER);
      pthread_mutex_lock(&e->lock);
      e->busy = 0; pthread_cond_broadcast(&e->moved);
    }
    if (dead_load(e) || quit_load(e)) {
      // Cancel any queued items so synchronous stream/convert/read waiters never hang on exec death.
      // Hold e->busy = 1 across cancel callbacks so execDrain()/idle() cannot return before callbacks finish.
      Item *cancel = NULL;
      for (uint32_t q = 0; q <= MAINT; q++) {
        if (e->queue[q].head) {
          Item *h = e->queue[q].head;
          e->queue[q].head = NULL; e->queue[q].tail = &e->queue[q].head;
          Item *t = h;
          for (Item *it = h; it; it = it->next) {
            if (it->kind == WAIT && it->fence && it->fence->queued_waits > 0u) { it->fence->queued_waits--; wait_left(e, it->fence, q); }
            if (q == MAINT && it->kind == CONVERT) { maint_uploads_add_locked(it->jobs, it->n, -1); }
            (void)item_left_locked(e, it);
            if (it->rt_late) { e->rl_item = NULL; rl_second_over(e, 0); }
            if (!it->next) t = it;
          }
          t->next = cancel; cancel = h;
        }
      }
      e->non_read_queued = 0;
      e->map_busy_waits = 0;
      e->maint_revive_queued = 0;
      __atomic_store_n(&e->maint_norm_upload_queued, 0u, __ATOMIC_RELAXED);
      e->maint_tail_item = NULL;
      if (cancel) {
        e->busy = 1;
        pthread_mutex_unlock(&e->lock);
        int cancelled_va = 0;
        for (Item *c = cancel, *nx; c; c = nx) {
          nx = c->next;
          if (c->map_fence_held && e->c.map_release) { e->c.map_release(e->c.ctx, c->arrival); c->map_fence_held = 0; }
          if (c->kind == SUBMIT && c->stream && c->stream->done) call_stream_done(c->stream, 0, 0);
          else if (c->kind == CONVERT) {
            count_exports(c->jobs, c->n, -1);
            if (c->queue == MAINT) {
              // Never dequeued, so no conv_vas entry carries its pending count: release it here.
              unqueue_uploads(c->jobs, c->n);
              for (uint32_t k = 0; k < c->n; k++) count_upload(c->jobs[k].texture, c->jobs[k].to_title, -1);
            }
            cancelled_va = 1;
            if (c->on_commit) c->on_commit(c->on_commit_ctx, 0);
            if (c->done) { pthread_mutex_lock(&e->lock); *c->done = ~0ull; pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock); }
            free(c->jobs);
          } else if (c->kind == WAIT_LABEL) {
            cancelled_va = 1;
          } else if (c->kind == READ && c->answer) {
            pthread_mutex_lock(&e->lock); *c->answer = -1; pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock);
          } else if (c->kind == FAIL_PRODUCER) {
            free(c->fail_labels);
          }
          free(c);
        }
        pthread_mutex_lock(&e->lock);
        if (cancelled_va) notify_va_progress_locked(e);
        e->busy = 0;
        pthread_cond_broadcast(&e->moved);
      }
    }
    if (i) {
      e->busy = 1; pthread_mutex_unlock(&e->lock);
      run_batched(e, b, i);
      burst_lock(e);
      if (!b->open) { e->busy = 0; pthread_cond_broadcast(&e->moved); }
      continue;
    }
    if (b->open) {
      if (e->batch_depth > 0 && !e->flush_waiters && !e->drain_waiters && !e->gate && !dead_load(e) && !quit_load(e) && !submit_halted_load(e) &&
          !(b->nconvs > 0u && __atomic_load_n(&e->revive_waiters, __ATOMIC_ACQUIRE) > 0u)) {   // never sleep on a waiter
        if (news != e->news) continue;
        if (b->nsignals > 0u && batch_signals_need_flush_locked(e, b, NULL, NULL)) continue;
        // Never sleep holding a substantial open hw0 SUBMIT batch while hw0 is idle or nearly so (hw0_out <= 1) during a guest multi-list
        // ExecuteCommandLists translation window.
        if (xnBatchIdleEligible(b->open, b->hw, b->nsubs, b->up_maint, xnrecOn())) {
          const uint32_t hw0_out = hw_outstanding_count(e, 0u);
          uint64_t elapsed_ns = 0ull;
          if (hw0_out == 1u && b->open_start_ns &&
              b->ops < XN_BATCH_IDLE_RUNWAY_OPS && b->draws < XN_BATCH_IDLE_RUNWAY_DRAWS) {
            const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            elapsed_ns = now_ns >= b->open_start_ns ? (now_ns - b->open_start_ns) : 0ull;
          }
          if (xnBatchIdleShouldFlushBeforeBatchSleep(b->open, b->hw, b->nsubs,
                                                     b->up_maint, xnrecOn(),
                                                     b->ops, b->draws, elapsed_ns, hw0_out)) {
            __atomic_add_fetch(&e->batch_idle_flushes, 1ull, __ATOMIC_RELAXED);
            __atomic_add_fetch(&e->batch_idle_post_flushes, 1ull, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&e->lock);
            flush_batch(e, b, 0, FLUSH_IDLE_RUNWAY);
            pthread_mutex_lock(&e->lock);
            e->busy = 0; pthread_cond_broadcast(&e->moved);
            continue;
          }
        }
        // Never sleep untimed holding an open hw0 SUBMIT batch. Publish sleeping_open_hw0 so execPokeHw0Idle() wakes us when hw0 drains
        // (1 -> 0), use a 200 us safety timeout so the 0.8 ms encode-time rule is evaluated again even without a poke, and record
        // open_idle_ns to separate open-batch sleep from CPU encode time in [EXEC_STARVE].
        const uint64_t s0 = (b->hw == 0u) ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0ull;
        e->sleeping = 1;
        if (b->hw == 0u && b->nsubs > 0u) {
          __atomic_store_n(&e->sleeping_open_hw0, 1, __ATOMIC_SEQ_CST);
          __atomic_thread_fence(__ATOMIC_SEQ_CST);
          if (xnBatchIdleEligible(b->open, b->hw, b->nsubs, b->up_maint, xnrecOn()) &&
              hw_outstanding_count(e, 0u) == 0u &&
              xnBatchIdleShouldFlushBeforeBatchSleep(b->open, b->hw, b->nsubs,
                                                     b->up_maint, xnrecOn(),
                                                     b->ops, b->draws, 0ull, 0u)) {
            e->sleeping = 0;
            __atomic_store_n(&e->sleeping_open_hw0, 0, __ATOMIC_RELEASE);
            continue;
          }
          struct timespec ts = {0, 200000};
          { XN_EX_SCOPE(XN_EX_IDLE); g_poke_wk.who = 0; XN_WT_SCOPE(XN_WT_EXEC_IDLE, 0, &g_poke_wk); pthread_cond_timedwait_relative_np(&e->work, &e->lock, &ts); }
          __atomic_store_n(&e->sleeping_open_hw0, 0, __ATOMIC_RELEASE);
        } else if (e->rl_item) {   // RT_LATE: the hold has a limit
          struct timespec ts = {0, 200000};
          { XN_EX_SCOPE(XN_EX_IDLE); g_poke_wk.who = 0; XN_WT_SCOPE(XN_WT_EXEC_IDLE, 0, &g_poke_wk); pthread_cond_timedwait_relative_np(&e->work, &e->lock, &ts); }
        } else {
          { XN_EX_SCOPE(XN_EX_IDLE); g_poke_wk.who = 0; XN_WT_SCOPE(XN_WT_EXEC_IDLE, 0, &g_poke_wk); pthread_cond_wait(&e->work, &e->lock); }
        }
        e->sleeping = 0;
        if (s0) {
          const uint64_t s1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
          if (s1 > s0) e->open_idle_ns += (s1 - s0);
        }
        continue;
      }
      // Coalesce bursty streaming-thread revive / HW2 ds_early uploads into one CB (at most 400 us linger; wakes on any put(), drain,
      // gate, or shutdown). No linger on an idle hw0 (hw0_out == 0), which would starve it; HW2 ds_early bursts may linger when hw0 is
      // busy (hw0_out >= 1).
      const uint32_t rev_items_cap = conv_items_cap(e, b, 1);
      const uint32_t rev_jobs_cap = conv_jobs_cap(e, b, 1);
      const int allow_linger = (b->only_revive_uploads || b->only_ds_early) &&
          xnBatchIdleAllowUploadLinger(b->hw, b->only_revive_uploads, b->only_ds_early,
                                       hw_outstanding_count(e, 0u));
      if (allow_linger && b->items < rev_items_cap && b->conv_jobs < rev_jobs_cap &&
          e->drain_waiters == 0 && e->flush_waiters == 0 && __atomic_load_n(&e->revive_waiters, __ATOMIC_ACQUIRE) == 0u &&
          !e->gate && !dead_load(e) && !quit_load(e) && !submit_halted_load(e) &&
          !xnrecOn()) {
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (!b->revive_wait_start_ns) b->revive_wait_start_ns = now;
        uint64_t elapsed = now - b->revive_wait_start_ns;
        const uint64_t kMaxLingerNs = 400000ull;
        if (elapsed < kMaxLingerNs) {
          if (news != e->news) continue;
          uint64_t rem = kMaxLingerNs - elapsed;
          if (rem > 200000ull) rem = 200000ull;
          struct timespec ts = {0, (long)rem};
          const uint64_t ls0 = (b->hw == 0u) ? now : 0ull;
          e->sleeping = 1;
          { XN_EX_SCOPE(XN_EX_IDLE); g_poke_wk.who = 0; XN_WT_SCOPE(XN_WT_EXEC_IDLE, 0, &g_poke_wk); pthread_cond_timedwait_relative_np(&e->work, &e->lock, &ts); }
          e->sleeping = 0;
          if (ls0) {
            const uint64_t ls1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (ls1 > ls0) e->open_idle_ns += (ls1 - ls0);
          }
          if (news != e->news || e->drain_waiters > 0 || e->flush_waiters > 0) continue;
        }
      }
      // Never sleep with an open ticket: commit immediately so GPU starts running and fence/label waiters unblock.
      const FlushReason dry_reason = (b->hw == 0u && b->nsubs == 0u && b->nconvs > 0u && !b->has_conv_readback)
                                   ? FLUSH_UP_DRY : FLUSH_DRY;
      pthread_mutex_unlock(&e->lock);
      flush_batch(e, b, 0, dry_reason);
      pthread_mutex_lock(&e->lock);
      e->busy = 0; pthread_cond_broadcast(&e->moved);
      continue;
    }
    if (quit_load(e)) break;
    if (news != e->news) continue; // something came while we looked
    int held_label = 0;
    if (!e->gate) {
      for (uint32_t q = 0; q < QUEUES; q++) if (e->queue[q].head && e->queue[q].head->kind == WAIT_LABEL && !e->queue[q].head->met && !e->queue[q].head->failed) { held_label = 1; break; }
    }
    pthread_cond_broadcast(&e->moved); e->sleeping = 1; e->asleep_dry = 1;
    if ((held_label || e->rl_item) && !dead_load(e) && !submit_halted_load(e)) { struct timespec ts = {0, 100000}; { XN_EX_SCOPE(XN_EX_IDLE); g_poke_wk.who = 0; XN_WT_SCOPE(XN_WT_EXEC_IDLE, 0, &g_poke_wk); pthread_cond_timedwait_relative_np(&e->work, &e->lock, &ts); } }
    else { XN_EX_SCOPE(XN_EX_IDLE); g_poke_wk.who = 0; XN_WT_SCOPE(XN_WT_EXEC_IDLE, 0, &g_poke_wk); pthread_cond_wait(&e->work, &e->lock); }
    e->sleeping = 0; dry_woke_locked(e);
  }
  e->worker_cpu_final_ns = mach_thread_cpu_ns(e->worker_mach);
  e->worker_mach = 0u;
  pthread_mutex_unlock(&e->lock);
  if (e->c.map_release) e->c.map_release(e->c.ctx, 0);   // release any residual VA map-fences on exit
  free(b->subs); free(b->convs); free(b->labels);
  b->subs = NULL; b->convs = NULL; b->labels = NULL;
  free(e->ub_items); free(e->ub_jobs); free(e->ub_ends); free(e->ub_fail); free(e->ub_hroot); free(e->ub_htex); free(e->ub_hused);
  e->ub_items = NULL; e->ub_jobs = NULL; e->ub_ends = NULL; e->ub_fail = NULL; e->ub_cap_items = e->ub_cap_jobs = 0;
  e->ub_hroot = e->ub_htex = e->ub_hused = NULL; e->ub_nused = 0;
  up_prep_free(e);
  xnTkpFree(e->tk_pages);
  return NULL;
}
// For tools and tests.
static int idle(Exec *e) { // nothing queued or in flight; or stopped, or dead: then nothing more will come
  int dead = dead_load(e);
  if (dead) {
    if (dead != 2 || e->finishing || e->again || e->ended != e->committed || e->busy || e->open_ticket || e->shown_busy) return 0;
    for (int q = 0; q <= MAINT; q++) if (e->queue[q].head) return 0; // wait for worker cancel loop to drain all queues
    return 1;
  }
  if (e->finishing || e->again || e->ended < e->committed || e->open_ticket) return 0;
  if (e->cap.held || e->cap.in_cb) return 0;
  if (e->stop.held) return !e->due;
  if (e->busy || e->due || e->shown_busy) return 0;
  if (e->dev.present2_inflight && e->dev.present2_inflight(e->dev.self)) return 0;
  for (int q = 0; q <= MAINT; q++) {
    Item *h = e->queue[q].head;
    if (h && (!e->gate || h->ahead || h->rt_late)) return 0;
  }
  return 1;
}
static void drain_locked(Exec *e) {
  e->drain_waiters++;
  poke(e);
  uint64_t stuck_since = 0, last_ended = e->ended, last_committed = e->committed, last_arrivals = e->arrivals;
  while (!idle(e)) {
    if (!dead_load(e) && !e->gate && !e->busy && !e->open_ticket && !e->finishing && !e->again && e->ended == e->committed && !e->due && !e->shown_busy && !e->stop.held) {
      int any_held = 0; uint32_t hq = 0; Item *hi = NULL;
      for (uint32_t q = 0; q < QUEUES; q++) if (e->queue[q].head && e->queue[q].head->kind != SUBMIT && held(e, e->queue[q].head)) { any_held = 1; hq = q; hi = e->queue[q].head; break; }
      if (any_held && last_ended == e->ended && last_committed == e->committed && last_arrivals == e->arrivals) {
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (!stuck_since) stuck_since = now;
        else if (now - stuck_since >= 2000000000ull) {
          uint32_t kind = hi->kind; uint64_t va = hi->kind == WAIT_LABEL ? hi->va : 0; uint64_t want = hi->kind == WAIT_LABEL ? hi->at_least : hi->value;
          Note *wake = NULL, **wake_tail = &wake;
          if (kind == WAIT && hi->fence) {
            fail_fence_locked(e, hi->fence, hi->value, hi->fence->reset_seq, 0, &wake_tail);
          }
          hi->failed = 1;
          poke(e);
          stuck_since = 0;
          pthread_mutex_unlock(&e->lock);
          run_failed_notes(wake);
          execFault(e, "missing-signal", "queue %u stuck waiting on %s (va=0x%llx target=%llu)", hq, kind == WAIT_LABEL ? "label" : "fence", (unsigned long long)va, (unsigned long long)want);
          pthread_mutex_lock(&e->lock);
          continue;
        }
        struct timespec ts = {0, 20000000};
        pthread_cond_timedwait_relative_np(&e->moved, &e->lock, &ts);
        continue;
      }
      stuck_since = 0; last_ended = e->ended; last_committed = e->committed; last_arrivals = e->arrivals;
    } else {
      stuck_since = 0; last_ended = e->ended; last_committed = e->committed; last_arrivals = e->arrivals;
    }
    pthread_cond_wait(&e->moved, &e->lock);
  }
  e->drain_waiters--;
}
static _Atomic uint64_t g_query_written, g_query_lost;
void execQueryNote(uint64_t written, uint64_t lost) {
  atomic_fetch_add_explicit(&g_query_written, written, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_query_lost, lost, memory_order_relaxed);
}
void execQueryResults(uint64_t *written, uint64_t *lost) { *written = atomic_load(&g_query_written); *lost = atomic_load(&g_query_lost); }
void execDrain(Exec *e) {
  pthread_mutex_lock(&e->lock);
  drain_locked(e);
  int dead = dead_load(e);
  pthread_mutex_unlock(&e->lock); if (!dead) e->dev.faults(e->dev.self);
}
void execPoke(Exec *e) {
  if (!e) return;
  pthread_mutex_lock(&e->lock);
  poke(e);
  pthread_mutex_unlock(&e->lock);
}
int execWaitIdleNoFault(Exec *e, uint64_t timeout_ns) {
  if (!e) return 1;
  uint64_t t0 = xnProfNowNs();
  pthread_mutex_lock(&e->lock);
  e->drain_waiters++;
  poke(e);
  uint64_t deadline = timeout_ns ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + timeout_ns : UINT64_MAX;
  while (!dead_load(e) && !idle(e)) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now >= deadline) { e->drain_waiters--; pthread_mutex_unlock(&e->lock); xnProfAddGpuWait(xnProfNowNs() - t0); return 0; }
    uint64_t rem = deadline - now;
    if (rem > 50000000ull) rem = 50000000ull;
    struct timespec ts = {(time_t)(rem / 1000000000ull), (long)(rem % 1000000000ull)};
    pthread_cond_timedwait_relative_np(&e->moved, &e->lock, &ts);
  }
  e->drain_waiters--;
  int ok = !dead_load(e) && idle(e);
  pthread_mutex_unlock(&e->lock);
  if (ok) e->dev.faults(e->dev.self);
  xnProfAddGpuWait(xnProfNowNs() - t0);
  return ok;
}
int execQueueDrainWaits(Exec *e, uint32_t q, uint64_t timeout_ns, int *waited) {
  if (waited) *waited = 0;
  if (!e || q >= e->title_queues) return 1;
  pthread_mutex_lock(&e->lock);
  if (!e->queue[q].head) { pthread_mutex_unlock(&e->lock); return 1; }
  if (waited) *waited = 1;
  poke(e);
  uint64_t deadline = timeout_ns ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + timeout_ns : UINT64_MAX;
  while (!dead_load(e) && e->queue[q].head) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now >= deadline) { pthread_mutex_unlock(&e->lock); return 0; }
    uint64_t rem = deadline - now;
    if (rem > 20000000ull) rem = 20000000ull;
    struct timespec ts = {(time_t)(rem / 1000000000ull), (long)(rem % 1000000000ull)};
    pthread_cond_timedwait_relative_np(&e->moved, &e->lock, &ts);
  }
  int ok = !dead_load(e) && !e->queue[q].head;
  pthread_mutex_unlock(&e->lock);
  return ok;
}
void execStopAt(Exec *e, uint32_t q, uint64_t submission, uint32_t op) { pthread_mutex_lock(&e->lock); e->stop.queue = q; e->stop.submission = submission; e->stop.op = op; e->stop.armed = 1; pthread_mutex_unlock(&e->lock); }
void execResume(Exec *e) { pthread_mutex_lock(&e->lock); e->stop.armed = 0; if (e->stop.held) { e->stop.held = 0; e->stop.resume = 1; } poke(e); pthread_mutex_unlock(&e->lock); }
void execTestOnItemRun(Exec *e, void (*fn)(void *ctx, uint32_t queue, uint64_t arrival), void *ctx, int old_order) {
  (void)old_order;
  if (!e) return;
  pthread_mutex_lock(&e->lock); e->test_item_run = fn; e->test_item_run_ctx = ctx; pthread_mutex_unlock(&e->lock);
}
// Unit tests: this executor's boosts walk the whole queue, to compare what they leave behind with what the lists do.
void execTestBoostWalk(Exec *e) { pthread_mutex_lock(&e->lock); e->up_walk_test = 1; pthread_mutex_unlock(&e->lock); }
// Unit tests: queue[MAINT] in numbers (every item's place in order, what it is, its jobs; handles count from `first`), then the counts that a
// boost changes. Returns how many there are; only the first `cap` are stored.
uint32_t execTestMaintDump(Exec *e, ExecHandle first, uint64_t *out, uint32_t cap) {
  uint32_t n = 0;
#define DUMP(v) do { if (n < cap) out[n] = (uint64_t)(v); n++; } while (0)
  pthread_mutex_lock(&e->lock);
  for (const Item *it = e->queue[MAINT].head; it; it = it->next) {
    DUMP(it->arrival); DUMP(it->maint_seq); DUMP(it->kind); DUMP(it->revive_prio | it->cpu_authored << 1 | it->ds_early << 2 | (e->maint_tail_item == it) << 3);
    if (it->kind != CONVERT) continue;
    DUMP(it->n);
    for (uint32_t k = 0; k < it->n; k++) { DUMP(it->jobs[k].texture - first); DUMP(it->jobs[k].va); }
  }
  DUMP(e->maint_revive_queued); DUMP(__atomic_load_n(&e->maint_norm_upload_queued, __ATOMIC_RELAXED)); DUMP(e->non_read_queued);
  pthread_mutex_unlock(&e->lock);
#undef DUMP
  return n;
}
// Unit-test hooks (CPU-only). Each runs on the caller's thread while the exec thread is idle (nothing queued or being encoded); e->lock
// orders it against the exec thread's earlier and later work.
// execTestMaintSeqProbe: runs `script` on a private MAINT list under e->lock (MAINT must be empty; the exec thread never sees it) through
// the production link / promotion code, and after every step compares min_maint_conv_seq_locked with the full scan. Steps: 'C' a CONVERT
// put, 'A' a gated ahead CONVERT put, 'L' an ahead CONVERT put while the gate is open (a tail append; a later 'G' promotes it), 'r' / 'a'
// a non-CONVERT (READ) put / gated ahead put, 'Z' a CONVERT with no maint_seq, 'P' next()'s head pop, 'X' a splice of the first CONVERT,
// 'B' execBoostMaintUploadForTex's split (a copy with the same maint_seq right before the first CONVERT), 'G' execGate's promotion. neg:
// maint_conv_unsorted is cleared after every step (a missing flag). out[0] mismatches, out[1] fast-path calls, out[2] slow-path calls,
// out[3] steps, out[4] the flag after the last step. Returns out[0] (UINT32_MAX: MAINT was not empty or a bad step).
uint32_t execTestMaintSeqProbe(Exec *e, const char *script, int neg, uint64_t *out, uint32_t nout) {
  uint64_t o[5] = {0};
  if (!e || !script) return UINT32_MAX;
  pthread_mutex_lock(&e->lock);
  if (e->queue[MAINT].head) { pthread_mutex_unlock(&e->lock); return UINT32_MAX; }
  Item *const saved_tail_item = e->maint_tail_item;
  const int saved_gate = e->gate;
  const uint8_t saved_flag = e->maint_conv_unsorted;
  const uint64_t f0 = e->maint_min_fast, s0 = e->maint_min_slow;
  uint64_t seq = 1000u;
  int bad = 0;
  e->maint_conv_unsorted = 0;
  for (const char *c = script; *c && !bad; c++) {
    Queue *q = &e->queue[MAINT];
    switch (*c) {
    case 'C': case 'A': case 'L': case 'Z': case 'r': case 'a': {
      Item *i = item((*c == 'r' || *c == 'a') ? READ : CONVERT);
      i->queue = MAINT;
      i->ahead = (*c == 'A' || *c == 'a' || *c == 'L') ? 1 : 0;
      if (*c == 'C' || *c == 'A' || *c == 'L') i->maint_seq = ++seq;
      e->gate = (*c == 'A' || *c == 'a') ? 1 : 0;
      (void)queue_link_locked(e, MAINT, i);
      e->gate = saved_gate;
      break;
    }
    case 'P': {
      Item *h = q->head;
      if (!h) break;
      if (!(q->head = h->next)) q->tail = &q->head;
      free(h);
      break;
    }
    case 'X': {
      for (Item **pp = &q->head; *pp; pp = &(*pp)->next) {
        if ((*pp)->kind != CONVERT) continue;
        Item *x = *pp;
        if (!(*pp = x->next)) q->tail = pp;
        free(x);
        break;
      }
      break;
    }
    case 'B': {
      for (Item **pp = &q->head; *pp; pp = &(*pp)->next) {
        Item *it = *pp;
        if (it->kind != CONVERT || !it->maint_seq) continue;
        Item *hi = item(CONVERT);
        hi->queue = MAINT; hi->ahead = it->ahead; hi->maint_seq = it->maint_seq;
        hi->next = it; *pp = hi;
        break;
      }
      break;
    }
    case 'G': queue_promote_ahead_locked(e, MAINT); break;
    default: bad = 1; break;
    }
    if (bad) break;
    if (neg) e->maint_conv_unsorted = 0;
    const uint64_t fast = min_maint_conv_seq_locked(e);
    const uint64_t ref = min_maint_conv_seq_full_locked(e, NULL);
    if (fast != ref) o[0]++;
    o[3]++;
  }
  o[1] = e->maint_min_fast - f0; o[2] = e->maint_min_slow - s0; o[4] = e->maint_conv_unsorted;
  for (Item *it = e->queue[MAINT].head; it; ) { Item *nx = it->next; free(it); it = nx; }
  e->queue[MAINT].head = NULL; e->queue[MAINT].tail = &e->queue[MAINT].head;
  e->maint_tail_item = saved_tail_item; e->gate = saved_gate; e->maint_conv_unsorted = saved_flag;
  pthread_mutex_unlock(&e->lock);
  for (uint32_t k = 0; out && k < nout && k < 5u; k++) out[k] = o[k];
  return bad ? UINT32_MAX : (uint32_t)o[0];
}
// execTestUpPrep*: up_scoped_req_ex on a MAINT upload item made of `jobs` (a dequeued item's shape: a conv_tag of its own, not in
// conv_vas), against a closed batch. Its outputs: the return, *out, every UpEval field, and the exec-thread side effects req_src /
// req_edit / req_edit_sole / req_all_site / req_all_sub.
typedef struct { int rc; HwSync out; UpEval ev; uint16_t src[EXEC_HW_QUEUES]; uint8_t edit, sole, site, sub; } UpTestRes;
static Item g_up_test_item;   // stable address across calls (the prep key includes the item pointer)
static void up_test_item(Exec *e, const ExecConvert *jobs, uint32_t n, uint64_t tag, int cpu_authored) {
  Item *it = &g_up_test_item;
  memset(it, 0, sizeof *it);
  it->kind = CONVERT; it->queue = MAINT; it->conv_scope = CONV_SCOPE_UPLOAD; it->conv_tag = tag;
  it->jobs = (ExecConvert *)jobs; it->n = n; it->cpu_authored = (uint8_t)(cpu_authored != 0);
  pthread_mutex_lock(&e->lock); it->arrival = e->arrivals; pthread_mutex_unlock(&e->lock);
}
static void up_test_eval(Exec *e, uint32_t tgt, int vis, int stats, UpTestRes *r) {
  static const TicketBatch closed;
  memset(r, 0, sizeof *r);
  memset(&r->out, 0xa5, sizeof r->out);
  r->rc = up_scoped_req_ex(e, &closed, &g_up_test_item, tgt, &r->out, &r->ev, vis, stats);
  pthread_mutex_lock(&e->lock);
  memcpy(r->src, e->req_src, sizeof r->src);
  r->edit = e->req_edit; r->sole = e->req_edit_sole; r->site = e->req_all_site; r->sub = e->req_all_sub;
  pthread_mutex_unlock(&e->lock);
}
// 1 when a and b are the same evaluation (no_stats: a is a record_stats = 0 one: its saved / waited are 0, b's ignored).
static int up_test_same(const UpTestRes *a, const UpTestRes *b, int no_stats) {
  const UpEval *x = &a->ev, *y = &b->ev;
  if (a->rc != b->rc || memcmp(&a->out, &b->out, sizeof a->out) != 0 || memcmp(a->src, b->src, sizeof a->src) != 0 ||
      a->edit != b->edit || a->sole != b->sole || a->site != b->site || a->sub != b->sub) return 0;
  if (x->why != y->why || x->sub != y->sub || x->abits != y->abits || x->wait_rw != y->wait_rw || x->wait_wb != y->wait_wb ||
      x->rw_disjoint != y->rw_disjoint || x->open_dep != y->open_dep ||
      x->lvl_disjoint != y->lvl_disjoint ||
      x->wait_rw_budget != y->wait_rw_budget || x->row_pub_contract != y->row_pub_contract ||
      x->vis_scoped != y->vis_scoped || x->vis_tk != y->vis_tk) return 0;
  if (no_stats) return x->saved == 0u && x->waited == 0u;
  return x->saved == y->saved && x->waited == y->waited;
}
// execTestUpPrepMatrix: every (tgt 0 / 2) x (vis_scope 0 / 1) evaluation of one fresh item, first each uncached (up_prep_bypass: a fresh
// prep per evaluation), then from one cached prep (forward, then reverse order; each also with record_stats = 0), compared field by
// field. out[0] evaluations compared, out[1] prep hits, out[2] prep misses, out[3] mismatches, out[4] the reference return of (tgt 0, vis
// 0), out[5] OR of 1 << each reference return, out[6] the references' saved + waited, out[7] their abits (OR). flags bit 0: cpu_authored.
// Returns out[3].
uint32_t execTestUpPrepMatrix(Exec *e, const ExecConvert *jobs, uint32_t n, uint32_t flags, uint64_t *out, uint32_t nout) {
  uint64_t o[8] = {0};
  if (!e || !jobs || !n) return UINT32_MAX;
  pthread_mutex_lock(&e->lock); const uint64_t tag = ++e->conv_tag_next; pthread_mutex_unlock(&e->lock);
  up_test_item(e, jobs, n, tag, (int)(flags & 1u));
  enum { NC = 4 };
  UpTestRes ref[NC], r;
  e->up_prep_bypass = 1;
  for (uint32_t c = 0; c < NC; c++) {
    up_test_eval(e, (c & 1u) ? 2u : 0u, (int)((c >> 1) & 1u), 1, &ref[c]);
    o[5] |= 1ull << (uint32_t)ref[c].rc;
    o[6] += ref[c].ev.saved + ref[c].ev.waited;
    o[7] |= ref[c].ev.abits;
  }
  e->up_prep_bypass = 0;
  if (e->up_prep) e->up_prep[0].valid = 0;
  const uint64_t h0 = __atomic_load_n(&e->up_prep_hits, __ATOMIC_RELAXED), m0 = __atomic_load_n(&e->up_prep_misses, __ATOMIC_RELAXED);
  for (uint32_t pass = 0; pass < 2u; pass++) {
    for (uint32_t k = 0; k < NC; k++) {
      const uint32_t c = pass ? NC - 1u - k : k;
      const uint32_t tgt = (c & 1u) ? 2u : 0u; const int vis = (int)((c >> 1) & 1u);
      up_test_eval(e, tgt, vis, 1, &r);
      o[0]++; if (!up_test_same(&r, &ref[c], 0)) o[3]++;
      up_test_eval(e, tgt, vis, 0, &r);
      o[0]++; if (!up_test_same(&r, &ref[c], 1)) o[3]++;
    }
  }
  o[1] = __atomic_load_n(&e->up_prep_hits, __ATOMIC_RELAXED) - h0;
  o[2] = __atomic_load_n(&e->up_prep_misses, __ATOMIC_RELAXED) - m0;
  o[4] = (uint64_t)ref[0].rc;
  pthread_mutex_lock(&e->lock); pthread_mutex_unlock(&e->lock);   // publish the prep state to the exec thread
  for (uint32_t k = 0; out && k < nout && k < 8u; k++) out[k] = o[k];
  return (uint32_t)o[3];
}
// execTestUpPrepEval: one evaluation (tgt 0, the exec's vis_scope) of the item of jobs with conv_tag *io_tag
// (0: a fresh one, returned; the same jobs array and tag reuse the cached prep). mode bit 0: uncached (up_prep_bypass);
// bit 1: bump up_prep_gen first (what begin_ex_map does after memGpuSubmitEx); bit 2: record_stats = 0; bit 3:
// cpu_authored; bit 4 / 5: UP_PREP_NEG_GEN / UP_PREP_NEG_ROOT for this evaluation. out[0..EXEC_HW_QUEUES) the request
// (0s on a fallback), then why, sub, abits, prep hits, prep misses, saved, waited. Returns the UP_FB_* reason.
int execTestUpPrepEval(Exec *e, const ExecConvert *jobs, uint32_t n, uint64_t *io_tag, uint32_t mode, uint64_t *out, uint32_t nout) {
  if (!e || !jobs || !n || !io_tag) return -1;
  if (!*io_tag) { pthread_mutex_lock(&e->lock); *io_tag = ++e->conv_tag_next; pthread_mutex_unlock(&e->lock); }
  up_test_item(e, jobs, n, *io_tag, (int)((mode >> 3) & 1u));
  if (mode & 2u) __atomic_add_fetch(&e->up_prep_gen, 1ull, __ATOMIC_RELAXED);
  e->up_prep_bypass = (uint8_t)(mode & 1u);
  e->up_prep_neg = (uint8_t)((mode & 16u ? UP_PREP_NEG_GEN : 0u) | (mode & 32u ? UP_PREP_NEG_ROOT : 0u));
  UpTestRes r;
  up_test_eval(e, 0u, e->up_vis_scope, (mode & 4u) ? 0 : 1, &r);
  e->up_prep_bypass = 0; e->up_prep_neg = 0;
  pthread_mutex_lock(&e->lock); pthread_mutex_unlock(&e->lock);   // publish the prep state to the exec thread
  uint64_t o[EXEC_HW_QUEUES + 7u] = {0};
  if (r.rc == UP_FB_NONE) for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) o[h] = r.out.ev[h];
  o[EXEC_HW_QUEUES + 0u] = (uint64_t)r.ev.why; o[EXEC_HW_QUEUES + 1u] = (uint64_t)r.ev.sub; o[EXEC_HW_QUEUES + 2u] = r.ev.abits;
  o[EXEC_HW_QUEUES + 3u] = __atomic_load_n(&e->up_prep_hits, __ATOMIC_RELAXED);
  o[EXEC_HW_QUEUES + 4u] = __atomic_load_n(&e->up_prep_misses, __ATOMIC_RELAXED);
  o[EXEC_HW_QUEUES + 5u] = r.ev.saved; o[EXEC_HW_QUEUES + 6u] = r.ev.waited;
  for (uint32_t k = 0; out && k < nout && k < EXEC_HW_QUEUES + 7u; k++) out[k] = o[k];
  return r.rc;
}
void execTestConvIndexMode(Exec *e, int mode) { pthread_mutex_lock(&e->lock); e->conv_idx_mode = mode; pthread_mutex_unlock(&e->lock); }
// A few addresses, of which many overlap, touch or share a 64 KiB cell, some in other cell sizes, some at the end of the address space.
static uint64_t conv_index_rng(uint64_t *s) { uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x; }
static void conv_index_range(uint64_t *s, uint32_t pages, uint64_t *va, uint64_t *bytes) {
  const uint64_t r = conv_index_rng(s), small = 1u + conv_index_rng(s) % 4096u;
  *va = 0x8000000000ull + (conv_index_rng(s) % pages) * 4096u + (r & 1u ? 0u : conv_index_rng(s) % 4096u);
  *bytes = (r >> 1) % 64u < 48u ? small * 16u : (r >> 1) % 64u < 63u ? small * 1024u : small << 17;
  if ((r >> 8) % 64u == 0u) *va = UINT64_MAX - conv_index_rng(s) % 200000u;
  if ((r >> 16) % 8u == 0u) *va &= ~0xffffull;   // ends and starts on a cell's edge
  if ((r >> 24) % 8u == 0u) *bytes = 0x10000u;
}
uint64_t execTestTkTable(Exec *e) { pthread_mutex_lock(&e->lock); const uint64_t n = e->tk_table.gen; pthread_mutex_unlock(&e->lock); return n; }
void execTestTkPagesMode(Exec *e, int mode) { pthread_mutex_lock(&e->lock); e->tk_pages_mode = mode; pthread_mutex_unlock(&e->lock); }
// Random written ranges and questions about them, answered with the kept pages and by translating anew. Returns how many answers differ.
// out: questions, of them with kept pages, exact hits, answers in which the budget ran out, entries built.
static uint32_t g_tkp_salt, g_tkp_phys;
static uint32_t tkp_page_at(void *self, uint64_t va) {
  (void)self;
  const uint64_t p = va / MEM_PAGE;
  const uint32_t x = (uint32_t)((p ^ p >> 9 ^ g_tkp_salt) * 2654435761u);
  return x % 16u == 0u ? MEM_NONE : (x >> 8) % g_tkp_phys;
}
uint32_t execTestTkPages(Exec *e, uint64_t seed, uint32_t steps, uint64_t out[5]) {
  enum { LIVE = 80 };   // more tickets than the table has entries
  uint64_t s = seed * 0x9e3779b97f4a7c15ull | 1u, newest = 1000000ull + LIVE;
  uint32_t differ = 0, pg[UP_PAGES_CAP];
  pthread_mutex_lock(&e->lock);
  uint32_t (*const real)(void *, uint64_t) = e->dev.gpu_page_at;
  XnTkPages *const kept = e->tk_pages;
  const XnTkTable table = e->tk_table;
  uint64_t version = 7;
  uint8_t was_rw[LIVE], was_lbl[LIVE];
  e->tk_pages = NULL; e->dev.gpu_page_at = tkp_page_at;
  g_tkp_salt = (uint32_t)conv_index_rng(&s); g_tkp_phys = 256u << seed % 9u;
  for (uint32_t k = 0; k < LIVE; k++) { const uint32_t at = (uint32_t)((newest - k) % EXEC_FLIGHT); was_rw[k] = e->tk_rw_n[at]; was_lbl[k] = e->tk_lbl_n[at]; }
  const uint64_t base = newest;
  for (uint32_t k = 0; k < LIVE; k++) { const uint32_t at = (uint32_t)((newest - k) % EXEC_FLIGHT); e->tk_rw_n[at] = e->tk_lbl_n[at] = 0; }
  for (uint32_t step = 0; step < steps; step++) {
    const uint64_t r = conv_index_rng(&s);
    if (r % 64u < 8u) {   // a ticket begins; at one in eight the page table changes, and sometimes it does not say its version
      const int change = r % 64u == 0u, silent = change && (r >> 40) % 4u == 0u;
      if (change) { g_tkp_salt = (uint32_t)conv_index_rng(&s); version += !silent; }
      xnTkpTable(&e->tk_table, silent ? UINT64_MAX : version);
    }
    if (r % 8u == 1u) {   // a new ticket in the place of an old one: the same slot, LIVE tickets on
      const uint32_t k = (uint32_t)(conv_index_rng(&s) % LIVE), at = (uint32_t)((base - k) % EXEC_FLIGHT);
      if (e->tk_pages) for (uint32_t x = 0; x < XN_TKP_TICKETS; x++) if (e->tk_pages->e[x].ticket == base - k) e->tk_pages->e[x].ticket = 0;
      e->tk_lbl_n[at] = (uint8_t)(conv_index_rng(&s) % 5u ? conv_index_rng(&s) % 4u : conv_index_rng(&s) % (EXEC_LBL_SLOTS + 1u));
      e->tk_rw_n[at] = (uint8_t)(conv_index_rng(&s) % 3u ? conv_index_rng(&s) % 8u : conv_index_rng(&s) % (EXEC_RW_SLOTS + 1u));
      for (uint32_t x = 0; x < e->tk_lbl_n[at]; x++) e->tk_lbl_va[at][x] = 0x8000000000ull + conv_index_rng(&s) % (4096ull * MEM_PAGE) - (conv_index_rng(&s) % 8u ? 0u : 4u);
      for (uint32_t x = 0; x < e->tk_rw_n[at]; x++) {
        const uint64_t q = conv_index_rng(&s), lo = q % 64u ? 0x8000000000ull + conv_index_rng(&s) % (4096ull * MEM_PAGE) : UINT64_MAX - conv_index_rng(&s) % (8ull * MEM_PAGE);
        const uint64_t n = (q >> 8) % 16u == 0u ? 0u : (q >> 8) % 16u < 12u ? 1u + conv_index_rng(&s) % (4ull * MEM_PAGE) : 1u + conv_index_rng(&s) % (3000ull * MEM_PAGE);
        e->tk_rw_lo[at][x] = lo; e->tk_rw_hi[at][x] = (q >> 16) % 128u ? (n > UINT64_MAX - lo ? UINT64_MAX : lo + n) : UINT64_MAX;
      }
    }
    const uint64_t t = base - conv_index_rng(&s) % LIVE;
    uint32_t npg = 0, want = 1u + (uint32_t)(conv_index_rng(&s) % (r >> 20 & 7u ? 6u : 200u));
    for (uint32_t k = 0; k < want; k++) pg[npg++] = (uint32_t)(conv_index_rng(&s) % g_tkp_phys);
    npg = execU32SortUnique(pg, npg);
    const uint32_t budget = (r >> 24) % 3u ? UP_XLATE_CAP : (uint32_t)(conv_index_rng(&s) % (UP_XLATE_CAP + 1u));
    const uint32_t at = (uint32_t)(t % EXEC_FLIGHT), nlb = (r >> 32) % 16u ? e->tk_lbl_n[at] : 0u;   // 0: labels are not asked for
    uint32_t left = budget, ref_left = budget;
    const uint64_t used = e->tk_pages ? e->tk_pages->used : 0;
    e->tk_pages_mode = CONV_IDX_ON;
    const UpTkHit h = up_tk_phys_locked(e, t, nlb, e->tk_rw_n[at], pg, npg, &left);
    const UpTkHit ref = up_tk_ranges(e, t, nlb, e->tk_rw_n[at], NULL, pg, npg, &ref_left);
    differ += h.exact != ref.exact || h.bud != ref.bud || h.lo != ref.lo || h.hi != ref.hi || left != ref_left;
    out[0]++; out[1] += e->tk_pages->used != used; out[2] += (uint64_t)ref.exact; out[3] += (uint64_t)ref.bud;
  }
  out[4] += e->tk_pages ? e->tk_pages->built : 0;
  xnTkpFree(e->tk_pages);
  e->tk_pages = kept; e->tk_table = table; e->dev.gpu_page_at = real;
  for (uint32_t k = 0; k < LIVE; k++) { const uint32_t at = (uint32_t)((base - k) % EXEC_FLIGHT); e->tk_rw_n[at] = was_rw[k]; e->tk_lbl_n[at] = was_lbl[k]; }
  pthread_mutex_unlock(&e->lock);
  return differ;
}
uint32_t execTestConvIndex(Exec *e, uint64_t seed, uint32_t steps, const ExecHandle *tex, uint32_t ntex, uint64_t out[5]) {
  enum { TAGS = 64, TICKETS = 48, ASKED = 24 };
  uint64_t s = seed * 0x9e3779b97f4a7c15ull | 1u, open[TAGS], base = 1000000ull;   // base: tickets far above the real ones
  uint32_t nopen = 0, differ = 0;
  const uint32_t pages = 1024u << seed % 14u;   // from crowded to nearly empty
  uint8_t state[TICKETS], hw[TICKETS];
  pthread_mutex_lock(&e->lock);
  uint64_t tag = e->conv_tag_next, ended = base, committed = base;
  const uint64_t packed = e->conv_idx.packed;
  if (e->nconv_vas) { pthread_mutex_unlock(&e->lock); return UINT32_MAX; }
  for (uint32_t k = 0; k < TICKETS; k++) { state[k] = e->state[(base + k) % EXEC_FLIGHT]; hw[k] = e->tk_hw[(base + k) % EXEC_FLIGHT]; }
  for (uint32_t step = 0; step < steps; step++) {
    const uint32_t what = (uint32_t)(conv_index_rng(&s) % 16u);
    if (what < 7u && e->nconv_vas < 6000u) {          // an item leaves the queue
      ExecConvert j[40];
      const uint32_t n = 1u + (uint32_t)(conv_index_rng(&s) % (what < 5u ? 8u : 40u));
      const int back = conv_index_rng(&s) % 8u == 0u, row = conv_index_rng(&s) % 2u;   // row: one texture, one range behind the other
      const ExecHandle one = tex[conv_index_rng(&s) % ntex];
      uint64_t va, bytes; conv_index_range(&s, pages, &va, &bytes);
      memset(j, 0, sizeof j);
      for (uint32_t k = 0; k < n; k++) {
        j[k].texture = row ? one : conv_index_rng(&s) % 32u ? tex[conv_index_rng(&s) % ntex] : 0u;
        j[k].va = va; j[k].bytes = bytes; j[k].to_title = back;
        if (row && va < UINT64_MAX - (1ull << 32)) va += bytes; else conv_index_range(&s, pages, &va, &bytes);
      }
      const int again = nopen && conv_index_rng(&s) % 16u == 0u;   // more jobs for a tag that has some
      const uint64_t t = again ? open[conv_index_rng(&s) % nopen] : ++tag;
      conv_vas_add_locked(e, t, j, n, 0);
      if (!again) { if (nopen == TAGS) { conv_vas_drop_tag_locked(e, open[0]); open[0] = open[--nopen]; } open[nopen++] = t; }
    } else if (what < 9u && nopen && committed - ended < TICKETS - 1u) {   // a ticket is committed
      const uint64_t t = ++committed;
      e->state[t % EXEC_FLIGHT] = 1; e->tk_hw[t % EXEC_FLIGHT] = (uint8_t)(conv_index_rng(&s) % 32u ? 1u + conv_index_rng(&s) % EXEC_HW_QUEUES : 0u);
      const uint32_t n = 1u + (uint32_t)(conv_index_rng(&s) % nopen);
      Item it[TAGS]; BatchConv bc[TAGS];
      for (uint32_t k = 0; k < n; k++) { it[k].conv_tag = open[k]; bc[k] = (BatchConv){.it = &it[k]}; }
      conv_vas_stamp_batch_locked(e, bc, n, t);
      if (conv_index_rng(&s) % 8u) { memmove(open, open + n, (nopen - n) * sizeof *open); nopen -= n; }   // else they get jobs later, for another ticket
    } else if (what == 9u && ended < committed) {
      ended += 1u + conv_index_rng(&s) % (committed - ended);
      if (conv_index_rng(&s) % 4u) conv_vas_prune_locked(e, ended);
      if (conv_index_rng(&s) % 16u == 0u) { ended = committed; conv_vas_prune_locked(e, ended); }
    } else if (what == 10u && nopen && conv_index_rng(&s) % 4u == 0u) {
      const uint32_t k = (uint32_t)(conv_index_rng(&s) % nopen);
      conv_vas_drop_tag_locked(e, open[k]); open[k] = open[--nopen];
    }
    ExecConvert a[ASKED]; ExecVaSpan sp[ASKED]; uint32_t slots[256], pg[64], npg = 0;   // the question
    const uint32_t n = 1u + (uint32_t)(conv_index_rng(&s) % (conv_index_rng(&s) % 4u ? 2u : ASKED));
    memset(a, 0, sizeof a);
    UpConvAsk q = {.own = nopen && conv_index_rng(&s) % 4u == 0u ? open[conv_index_rng(&s) % nopen] : UINT64_MAX, .ended = ended, .committed = committed,
                   .tgt = conv_index_rng(&s) % 2u ? 2u : 0u, .open = conv_index_rng(&s) % 2u, .phys = conv_index_rng(&s) % 2u,
                   .neg = conv_index_rng(&s) % 8u ? 0u : EXEC_UP_NEG_SRC};
    if (q.open && committed > ended && conv_index_rng(&s) % 2u) q.open_t = committed;
    execHandleSetInit(&q.hset, slots, 256u);
    for (uint32_t k = 0; k < n; k++) {
      a[k].texture = tex[conv_index_rng(&s) % ntex]; conv_index_range(&s, pages, &a[k].va, &a[k].bytes);
      execHandleSetAdd(&q.hset, a[k].texture);
      if (conv_index_rng(&s) % 4u) execHandleSetAdd(&q.hset, up_root_handle(a[k].texture));
      if (npg < 64u) pg[npg++] = e->dev.gpu_page_at(e->dev.self, conv_index_rng(&s) % 2u ? a[k].va : conv_index_rng(&s));
    }
    q.spans = sp; q.nspans = execVaSpansBuild(a, n, sp); q.pg = pg; q.npg = execU32SortUnique(pg, npg);
    UpConvs is = {.budget = (uint32_t)(conv_index_rng(&s) % 300u)}, want;
    if (committed > ended && conv_index_rng(&s) % 2u) { const uint32_t q_ = conv_index_rng(&s) % EXEC_HW_QUEUES; hwsync_set(&is.req, q_, ended + conv_index_rng(&s) % (committed - ended + 1u)); }
    want = is;
    up_convs_walk_locked(e, &q, &want);
    out[0]++;
    if (!up_convs_index_locked(e, &q, &is)) continue;
    out[1]++;
    const int same = up_convs_same(&is, &want);
    if (!same && !differ++) fprintf(stderr, "conv-index: seed %llu step %u differs, %u conversions\n", (unsigned long long)seed, step, e->nconv_vas);
    out[2] += want.p_conv || want.open_dep || want.req.ev[0] > ended || want.req.ev[1] > ended || want.req.ev[2] > ended;
    out[3] += want.src_gpu != 0;
  }
  out[4] += e->conv_idx.packed - packed;
  conv_vas_prune_locked(e, UINT64_MAX);
  for (uint32_t k = 0; k < TICKETS; k++) { e->state[(base + k) % EXEC_FLIGHT] = state[k]; e->tk_hw[(base + k) % EXEC_FLIGHT] = hw[k]; }
  pthread_mutex_unlock(&e->lock);
  return differ;
}
// execTestMapLiveScan: map_live_req's in-flight scan, the inverted one (map_live_spans_build + map_live_scan_locked) against the
// reference (map_live_scan_ref_locked), on a synthetic in-flight window installed under e->lock (the touched ticket slots and conv_vas
// are restored before it is released; ended / committed are parameters of the scans, the exec's own are never touched; the window must
// not overlap a real in-flight ticket's slot). tk: ntk records of EXEC_TEST_LIVE_TK u64s: {t, hw (0 = not on a HW queue yet, else 1 +
// queue), state (1 in flight), nrw (<= 4), rw_lo[4], rw_hi[4], nlbl (<= 2), lbl[2]}. conv: nconv triples {va, bytes, ticket}. maps: nmaps
// pairs {va, pages}. neg: EXEC_UP_NEG_P2_LIVE_CONV / _RW (as map_live_req). flags bit 0 (a negative control): the spans are merged across
// gaps (a "union" that bridges them). out[0] / out[1]: the reference's / the inverted fallback; out[2..5) / out[5..8): their requests;
// out[8]: merged span count. Returns 1 when they differ (fallback, or the request when neither fell back).
enum { EXEC_TEST_LIVE_TK = 15u };
uint32_t execTestMapLiveScan(Exec *e, uint64_t ended, uint64_t committed, const uint64_t *tk, uint32_t ntk,
                             const uint64_t *conv, uint32_t nconv, const uint64_t *maps, uint32_t nmaps,
                             uint32_t neg, uint32_t flags, uint64_t *out) {
  if (!e || nmaps > 256u || ntk > 64u || committed < ended || committed - ended >= EXEC_FLIGHT) return UINT32_MAX;
  ExecOp ops[256]; ExecMap mp[256];
  for (uint32_t j = 0; j < nmaps; j++) {
    ops[j] = (ExecOp){EXEC_OP_MAP, j};
    mp[j] = (ExecMap){.va = maps[2u * j], .first_page = 0, .pages = (uint32_t)maps[2u * j + 1u]};
  }
  ExecStream s; memset(&s, 0, sizeof s);
  s.ops = ops; s.maps = mp; s.nops = nmaps; s.nmaps = nmaps;
  ExecVaSpan sp[256];
  uint32_t nsp = map_live_spans_build(&s, 0, nmaps, sp);
  if ((flags & 1u) && nsp > 1u) { sp[0].hi = sp[nsp - 1u].hi; nsp = 1u; }   // negative control: bridge every gap
  ExecConvVa *cv = nconv ? calloc(nconv, sizeof *cv) : NULL;
  if (nconv && !cv) return UINT32_MAX;
  for (uint32_t c = 0; c < nconv; c++) cv[c] = (ExecConvVa){.va = conv[3u * c], .bytes = conv[3u * c + 1u], .ticket = conv[3u * c + 2u], .tag = c + 1u};
  struct TkSave { uint32_t s; uint8_t state, hw, rw_n, lbl_n; uint64_t rw_lo[4], rw_hi[4], lbl[4]; } sv[64];
  HwSync ref = {0}, inv = {0};
  pthread_mutex_lock(&e->lock);
  ExecConvVa *const cv0 = e->conv_vas; const uint32_t ncv0 = e->nconv_vas;
  for (uint32_t k = 0; k < ntk; k++) {
    const uint64_t *r = tk + (size_t)k * EXEC_TEST_LIVE_TK;
    const uint32_t s_ = (uint32_t)(r[0] % EXEC_FLIGHT);
    sv[k].s = s_; sv[k].state = e->state[s_]; sv[k].hw = e->tk_hw[s_]; sv[k].rw_n = e->tk_rw_n[s_]; sv[k].lbl_n = e->tk_lbl_n[s_];
    for (uint32_t x = 0; x < 4u; x++) { sv[k].rw_lo[x] = e->tk_rw_lo[s_][x]; sv[k].rw_hi[x] = e->tk_rw_hi[s_][x]; sv[k].lbl[x] = e->tk_lbl_va[s_][x]; }
    e->state[s_] = (uint8_t)r[2]; e->tk_hw[s_] = (uint8_t)r[1];
    e->tk_rw_n[s_] = (uint8_t)(r[3] < 4u ? r[3] : 4u);
    for (uint32_t x = 0; x < 4u; x++) { e->tk_rw_lo[s_][x] = r[4u + x]; e->tk_rw_hi[s_][x] = r[8u + x]; e->tk_lbl_va[s_][x] = x < 2u ? r[13u + x] : 0u; }
    e->tk_lbl_n[s_] = (uint8_t)(r[12] < 2u ? r[12] : 2u);
  }
  e->conv_vas = cv; e->nconv_vas = nconv;
  const int fb_ref = map_live_scan_ref_locked(e, &s, 0, nmaps, neg, ended, committed, &ref);
  const int fb_inv = map_live_scan_locked(e, sp, nsp, neg, ended, committed, &inv);
  e->conv_vas = cv0; e->nconv_vas = ncv0;
  for (uint32_t k = ntk; k-- > 0u; ) {   // reverse: a slot recorded twice gets its first (original) value back
    const uint32_t s_ = sv[k].s;
    e->state[s_] = sv[k].state; e->tk_hw[s_] = sv[k].hw; e->tk_rw_n[s_] = sv[k].rw_n; e->tk_lbl_n[s_] = sv[k].lbl_n;
    for (uint32_t x = 0; x < 4u; x++) { e->tk_rw_lo[s_][x] = sv[k].rw_lo[x]; e->tk_rw_hi[s_][x] = sv[k].rw_hi[x]; e->tk_lbl_va[s_][x] = sv[k].lbl[x]; }
  }
  pthread_mutex_unlock(&e->lock);
  free(cv);
  if (out) {
    out[0] = (uint64_t)fb_ref; out[1] = (uint64_t)fb_inv;
    for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) { out[2u + h] = ref.ev[h]; out[5u + h] = inv.ev[h]; }
    out[8] = nsp;
  }
  if (fb_ref != fb_inv) return 1u;
  return (!fb_ref && memcmp(&ref, &inv, sizeof ref) != 0) ? 1u : 0u;
}
void execGate(Exec *e, int shut) {
  if (!e) return;
  pthread_mutex_lock(&e->lock);
  int want = shut ? 1 : 0;
  e->gate = want;
  if (want) {
    // Promote any already-queued ahead items to the front of their queues (preserving relative order)
    // so synchronous map/convert/read calls queued right before execGate(e, 1) never stall behind gated items.
    for (uint32_t q = 0; q <= MAINT; q++) queue_promote_ahead_locked(e, q);
  }
  poke(e);
  pthread_cond_broadcast(&e->moved);
  pthread_mutex_unlock(&e->lock);
}
static int cmp_queued_arrival(const void *a, const void *b) {
  const ExecQueued *x = a, *y = b;
  return x->arrival < y->arrival ? -1 : (x->arrival > y->arrival ? 1 : 0);
}
void execQueued(Exec *e, void (*fn)(void *ctx, const ExecQueued *), void *ctx) {
  if (!e || !fn) return;
  pthread_mutex_lock(&e->lock);
  size_t n = 0;
  for (uint32_t q = 0; q <= MAINT; q++)
    for (const Item *i = e->queue[q].head; i; i = i->next)
      if (i->kind != READ && i->kind != FAIL_PRODUCER && i->kind != RESET_QUEUE) n++;
  if (!n) { pthread_mutex_unlock(&e->lock); return; }
  ExecQueued sbuf[64];
  ExecQueued *arr = (n <= 64u) ? sbuf : malloc(n * sizeof *arr);
  if (!arr) abort();
  size_t k = 0;
  for (uint32_t q = 0; q <= MAINT; q++) {
    for (const Item *i = e->queue[q].head; i; i = i->next) {
      if (i->kind == READ || i->kind == FAIL_PRODUCER || i->kind == RESET_QUEUE) continue;
      ExecQueued x = {0};
      x.kind = (ExecQueuedKind)i->kind;
      x.queue = i->queue;
      x.arrival = i->arrival;
      x.number = i->number;
      x.released = i->queue >= MAPS;
      switch (i->kind) {
      case SUBMIT: x.stream = i->stream; break;
      case SIGNAL:
      case WAIT:
        x.fence = i->fence;
        x.value = i->value;
        x.cell = (i->fence && i->fence->cell) ? __atomic_load_n(i->fence->cell, __ATOMIC_ACQUIRE) : 0ull;
        break;
      case WAIT_LABEL:
        x.va = i->va;
        x.value = i->at_least;
        x.mask = i->mask;
        x.word = i->word;
        x.cmp = i->cmp;
        break;
      case PRESENT:
        x.image = i->image;
        memcpy(x.src, i->src, sizeof x.src);
        x.interval_us = i->interval;
        x.token = i->token;
        break;
      case PRESENT2:
        x.plane0 = i->plane0;
        x.plane1 = i->plane1;
        x.frame_no = i->frame_no;
        x.p2_flags = i->p2_flags;
        break;
      case CONVERT:
        x.jobs = i->jobs;
        x.njobs = i->n;
        break;
      default: break;
      }
      arr[k++] = x;
    }
  }
  if (k > 1u) qsort(arr, k, sizeof *arr, cmp_queued_arrival);
  for (size_t j = 0; j < k; j++) fn(ctx, &arr[j]);
  pthread_mutex_unlock(&e->lock);
  if (arr != sbuf) free(arr);
}
void execCaptureSet(Exec *e, ExecCapturePickFn pick, ExecCaptureHoldFn on_hold, void *ctx) {
  if (!e) return;
  pthread_mutex_lock(&e->lock);
  e->cap.pick = pick; e->cap.on_hold = on_hold; e->cap.ctx = ctx;
  __atomic_store_n(&e->cap.armed, (pick && on_hold) ? 1 : 0, __ATOMIC_RELEASE);
  // If disarming from outside the capture callback (e.g. xcapExtractStop), wait until any in-flight
  // pick/hold callback finishes so callers can safely free ctx without UAF.
  if (!pick && !on_hold && !pthread_equal(pthread_self(), e->thread)) {
    while (e->cap.in_cb && !(e->cap.has_hold_tid && pthread_equal(pthread_self(), e->cap.hold_tid)) && !quit_load(e) && !dead_load(e))
      pthread_cond_wait(&e->moved, &e->lock);
  }
  pthread_mutex_unlock(&e->lock);
}
uint32_t execCaptureKey32(ExecHandle pipe) {
  ExecObject *o = execObject(pipe);
  return o ? o->key32 : 0u;
}
void execCaptureLimits(Exec *e, uint32_t *view_rows, uint32_t *sampler_rows) {
  if (view_rows) *view_rows = e ? e->c.view_rows : 0u;
  if (sampler_rows) *sampler_rows = e ? e->c.sampler_rows : 0u;
}
int execCaptureTex(ExecHandle h, ExecTexSnapshot *out) {
  ExecObject *o = execObject(h);
  if (!o || o->kind != EXEC_TEXTURE || !out) return 0;
  *out = (ExecTexSnapshot){
    .handle = h, .format = o->format, .type = o->type,
    .width = o->width, .height = o->height, .depth = o->depth,
    .levels = o->levels, .slices = o->slices, .samples = o->samples,
    .usage = __atomic_load_n(&o->usage, __ATOMIC_ACQUIRE),
    .view = o->view, .parent = o->parent, .base_level = o->base_level, .base_slice = o->base_slice,
    .lazy = __atomic_load_n(&o->lazy, __ATOMIC_ACQUIRE),
  };
  return 1;
}
uint32_t execCaptureFormatBytes(uint32_t format, uint32_t plane, uint32_t *block) {
  return execFormatBytes(format, plane, block);
}
int execReadTexturePlane(Exec *e, ExecHandle h, uint32_t level, uint32_t slice_, uint32_t plane, const uint32_t region[6], void *out, size_t bytes) {
  int answer = 0; Item *i = item(READ); i->texture = h; i->level = level; i->slice = slice_; i->plane = plane; memcpy(i->region, region, sizeof i->region); i->out = out; i->bytes = bytes; i->answer = &answer; i->ahead = 1;
  if (!put(e, MAINT, i)) return 0;
  pthread_mutex_lock(&e->lock); while (!answer) pthread_cond_wait(&e->moved, &e->lock); pthread_mutex_unlock(&e->lock); return answer == 1;
}
int execReadTexture(Exec *e, ExecHandle h, uint32_t level, uint32_t slice_, const uint32_t region[6], void *out, size_t bytes) {
  return execReadTexturePlane(e, h, level, slice_, 0u, region, out, bytes);
}
ExecCounts execCount(Exec *e) {
  pthread_mutex_lock(&e->lock);
  ExecCounts n = e->n;
  n.converts = __atomic_load_n(&e->n.converts, __ATOMIC_RELAXED);
  n.converts_left = __atomic_load_n(&e->n.converts_left, __ATOMIC_RELAXED);
  n.converts_half = __atomic_load_n(&e->n.converts_half, __ATOMIC_RELAXED);
  n.half_bytes = __atomic_load_n(&e->n.half_bytes, __ATOMIC_RELAXED);
  n.records_over_limit = __atomic_load_n(&e->n.records_over_limit, __ATOMIC_RELAXED);
  n.uploads_ahead = __atomic_load_n(&e->n.uploads_ahead, __ATOMIC_RELAXED);
  n.uploads_kept = __atomic_load_n(&e->n.uploads_kept, __ATOMIC_RELAXED);
  n.batch_wakes = __atomic_load_n(&e->n.batch_wakes, __ATOMIC_RELAXED);
  n.batch_wakes_asleep = __atomic_load_n(&e->n.batch_wakes_asleep, __ATOMIC_RELAXED);
  pthread_mutex_unlock(&e->lock);
  return n;
}
uint32_t execDrainUavDirty(Exec *e, uint32_t *rows, uint32_t max) {
  if (!e || !e->dev.drain_uav_dirty || !rows || !max) return 0;
  return e->dev.drain_uav_dirty(e->dev.self, rows, max);
}
// Ticket t's own UAV-dirty slot (dev.drain_uav_dirty_ticket). *noslot = 1 when t has none (NOSLOT at its begin, reclaimed, or no device
// hook): its rows are in the global bitset. max == 0: release the slot (its bits go to the global bitset) for a gfxEnded that does not
// act on rows.
uint32_t execDrainUavDirtyTicket(Exec *e, uint64_t t, uint32_t *rows, uint32_t max, int *noslot) {
  if (noslot) *noslot = 1;
  if (!e || !e->dev.drain_uav_dirty_ticket) return 0;
  return e->dev.drain_uav_dirty_ticket(e->dev.self, t, rows, max, noslot);
}
void execRbSlotNote(Exec *e, int noslot, int global_extra) {
  if (!e) return;
  if (noslot) RB_INC(e, rb_slot_noslot); else RB_INC(e, rb_slot_ok);
  if (global_extra) RB_INC(e, rb_slot_global_extra);
}
// Wait for every committed (or open) ticket to end; exec-thread callers return 0.
uint64_t execWaitAllCommitted(Exec *e) {
  if (!e || pthread_equal(pthread_self(), e->thread)) return 0;   // the exec thread never waits on its own tickets
  pthread_mutex_lock(&e->lock);
  const uint64_t target = e->open_ticket > e->committed ? e->open_ticket : e->committed;
  if (target && e->ended < target) {
    e->flush_waiters++;
    e->wait_ticket_waiters++;
    poke(e);
    while (!dead_load(e) && e->ended < target) {
      pthread_cond_wait(&e->moved, &e->lock);
      if (e->committed < target) poke(e);   // still open: make sure the exec thread sees flush_waiters
    }
    e->wait_ticket_waiters--;
    e->flush_waiters--;
  }
  const uint64_t r = dead_load(e) ? 0 : target;
  pthread_mutex_unlock(&e->lock);
  return r;
}
size_t execDescribe(Exec *e, char *out, size_t max) {
  static const char *const kinds[] = {"submit", "signal", "wait", "wait-label", "present", "present2", "convert", "read", "fail-producer", "reset-queue"}; size_t n = 0;
#define SAY(...) do { int k = snprintf(n < max ? out + n : NULL, n < max ? max - n : 0, __VA_ARGS__); if (k > 0) n += (size_t)k; } while (0)
  pthread_mutex_lock(&e->lock);
  SAY("exec: tickets %llu committed, %llu ended (hw_queues=%u finishing=%d again=%d next_state=%u)%s%s%s\n",
      (unsigned long long)e->committed, (unsigned long long)e->ended, e->n_hw, e->finishing, e->again,
      e->committed > e->ended ? (unsigned)e->state[(e->ended + 1) % EXEC_FLIGHT] : 0u,
      e->busy ? ", encoding" : "", e->stop.held ? ", stopped" : "", dead_load(e) ? ", dead" : "");
  if (e->dev.diag && e->committed > e->ended) {
    uint64_t lim = e->ended + 4;
    if (lim > e->committed) lim = e->committed;
    for (uint64_t tk = e->ended + 1; tk <= lim; tk++) {
      char td[512] = {0};
      e->dev.diag(e->dev.self, tk, td, sizeof td);
      if (td[0]) SAY("  inflight t=%llu (state=%u): %s\n", (unsigned long long)tk, (unsigned)e->state[tk % EXEC_FLIGHT], td);
    }
  }
  for (uint32_t q = 0; q <= MAINT; q++) {
    Item *i = e->queue[q].head; if (!i) continue;
    uint32_t count = 0; for (Item *k = i; k; k = k->next) count++;
    SAY("%s %u: %u queued, head %s", q == MAINT ? "maint" : (q == MAPS ? "maps" : "queue"), q, count, kinds[i->kind]);
    if (i->kind == WAIT) SAY(" fence %p for %llu (cell %llu, committed %llu)", (void *)i->fence, (unsigned long long)i->value, (unsigned long long)__atomic_load_n(i->fence->cell, __ATOMIC_ACQUIRE), (unsigned long long)i->fence->committed);
    if (i->kind == WAIT_LABEL) {
      Label *l = *label(e, i->va);
      SAY(" 0x%llx for %llu (committed %llu)", (unsigned long long)i->va, (unsigned long long)i->at_least, l ? (unsigned long long)l->value : 0ull);
      // The writer's ticket against the ended one (the wait reads memory once it ended), and the wait's own state.
      if (l) SAY(" by ticket %llu%s%s", (unsigned long long)l->ticket, l->ticket > e->ended ? " (running)" : " (ended: the wait reads memory)", l->clock ? ", clock" : "");
      SAY("; wait %s%s%s", i->pulsed ? "pulsed" : "unpulsed", i->met ? ", met" : "", i->failed ? ", failed" : "");
    }
    SAY("%s%s", held(e, i) ? ", HELD" : "", i->map_busy_wait ? ", MAP_BUSY" : "");
    SAY("\n");
  }
  // Fences with pending host notes or an uncommitted value first, each note with the value it wants, so a capped caller buffer never
  // loses them behind idle fences. A note with wants > cell == committed is a signal that was never committed. Then the remaining (idle)
  // fences.
  for (int pass = 0; pass < 2; pass++) {
    for (ExecFence *f = e->fences; f; f = f->next) {
      const uint64_t cell = __atomic_load_n(f->cell, __ATOMIC_ACQUIRE);
      const int pend = f->notes != NULL || cell < f->committed;
      if (pend != (pass == 0)) continue;
      SAY("fence %p: value %llu, committed %llu", (void *)f, (unsigned long long)cell, (unsigned long long)f->committed);
      if (f->signalled) SAY(", last signalled by queue %u", f->by);
      if (pend) {
        uint32_t nn = 0;
        for (Note *no = f->notes; no; no = no->next) nn++;
        SAY(", PENDING (ticket %llu, unstored signals %u, notes %u)", (unsigned long long)f->ticket, f->pending, nn);
        uint32_t ni = 0;  // (not `k`: SAY declares its own)
        for (Note *no = f->notes; no && ni < 32u; no = no->next, ni++)
          SAY("%s wants=%llu ex=%d", ni ? "," : ";", (unsigned long long)no->value, no->fn_ex ? 1 : 0);
        if (nn > ni) SAY(" (+%u more)", nn - ni);
      }
      SAY("\n");
    }
  }
  for (Due *d = e->due; d; d = d->next) SAY("behind ticket %llu: %s\n", (unsigned long long)d->ticket, d->fence ? "a signal" : "a present");
  pthread_mutex_unlock(&e->lock); return n;
}
int execIsDead(Exec *e) {
  if (!e) return 1;
  return __atomic_load_n(&e->dead, __ATOMIC_ACQUIRE) || __atomic_load_n(&e->quit, __ATOMIC_ACQUIRE);
}
void execInvalidateRt(Exec *e, uint64_t va, uint64_t bytes) {
  if (!e || !bytes || !e->dev.inv_rt) return;
  e->dev.inv_rt(e->dev.self, va, bytes);
}
void execFreedRt(Exec *e, uint64_t va, uint64_t bytes) { if (e && e->dev.freed_rt) e->dev.freed_rt(e->dev.self, va, bytes); }
// No e->lock: the device takes its own.
void execTexturePhysBytes(Exec *e, const ExecHandle *h, uint32_t n, uint64_t *bytes) {
  if (bytes && n) memset(bytes, 0, (size_t)n * sizeof *bytes);
  if (!e || !h || !n || !bytes || !e->dev.tex_phys_bytes) return;
  e->dev.tex_phys_bytes(e->dev.self, h, n, bytes);
}
// Creation and shutdown.
XnObserverHub *execObserverHub(Exec *e) {
  return e ? e->obs_hub : NULL;
}
Exec *execMake(const ExecDev *dev, Mem *mem, const ExecConfig *c, ExecErr *why) {
  *why = EXEC_E_DESC; if (!dev || !mem || !c || !c->queues || c->queues > QUEUES || c->view_rows > 1u << 20 || c->sampler_rows > 4096) return NULL;
  *why = EXEC_E_FULL; Exec *e = calloc(1, sizeof *e); if (!e) return NULL;
  e->c = *c; e->dev = *dev; e->mem = mem; e->nrows = c->view_rows; e->rows = calloc(e->nrows + 1, 1); e->due_tail = &e->due; e->parked_tail = &e->parked; e->plan = malloc((e->plan_room = 1024) * sizeof *e->plan);
  e->title_queues = c->queues < MAPS ? c->queues : MAPS;
  e->obs_hub = xnObserverHubCreate();
  if (!e->rows || !e->plan || !e->obs_hub) { xnObserverHubDestroy(e->obs_hub); free(e->rows); free(e->plan); free(e); return NULL; }
  e->n_hw = (dev->hw_queues >= 1u && dev->hw_queues <= EXEC_HW_QUEUES) ? dev->hw_queues : 1u;
  { const char *ub = getenv("XNATIVE_UPLOAD_BATCH"); e->up_batch_on = ub && *ub ? (atoi(ub) != 0) : 1; }
  { const char *rc = getenv("XNATIVE_REVIVE_COAL_CAP"); unsigned long v = rc && *rc ? strtoul(rc, NULL, 0) : (unsigned long)EXEC_UPLOAD_BATCH_CAP;
    e->revive_coal_cap = v > 4096ul ? 4096u : (uint32_t)v; }
  // XNATIVE_UP_HW2: 1 on, 2 the same as 1 (no SYNC upload is ever scoped: a CONV_SCOPE_SYNC item carries `done`, a CPU waiter), 3 with
  // the strict size floor for HW2 group members too (up_hw2_why).
  { const char *uh = getenv("XNATIVE_UP_HW2"); int m = uh && *uh ? atoi(uh) : 1; e->up_hw2 = m < 0 ? 0 : m > 3 ? 3 : m;
    const char *um = getenv("XNATIVE_UP_HW2_MIN_BYTES"); e->up_hw2_min = um && *um ? strtoull(um, NULL, 0) : 65536ull;
    const char *sm = getenv("XNATIVE_UP_HW2_SPLIT_MIN_BYTES");
    e->up_hw2_split_min = sm && *sm ? strtoull(sm, NULL, 0) : (e->up_hw2_min ? 524288ull : 0ull); }
  { const char *ui = getenv("XNATIVE_UP_ISO"); int m = ui && *ui ? atoi(ui) : 3; e->up_iso_mode = (uint32_t)(m < 0 ? 0 : m > 3 ? 3 : m); }
  { const char *vs = getenv("XNATIVE_UP_VIS_SCOPE"); e->up_vis_scope = vs && *vs ? (atoi(vs) != 0) : 1; }
  { const char *rp = getenv("XNATIVE_UP_ROWPUB"); e->up_rowpub = atoi(xnProdOr(rp, XN_PROD_UP_ROWPUB)) != 0; }   // default 1
  {
    const char *pp = getenv("XNATIVE_PASS_PROF"); e->wsrc_on = (pp && *pp && strtoll(pp, NULL, 0) > 0) ? 1 : 0;
    const char *mg = getenv("XNATIVE_MEMGATE"); e->pub_on = e->hold_on = e->held_on = e->left_on = mg && mg[0] >= '1' && mg[0] <= '3';   // [PUB_WAIT], [EXPORT_HOLD], [HELD_JOIN], [TM_GONE]
    if (e->pub_on) e->pub_list = calloc(1, sizeof *e->pub_list);
    if (mg && mg[0] == '2') e->conv_idx_mode = e->tk_pages_mode = CONV_IDX_CHECK;
    __atomic_store_n(&g_burst_on, e->pub_on, __ATOMIC_RELAXED);   // [BURST_F]
    const int timers = mg && mg[0] == '3';
    __atomic_store_n(&g_jobs_on, timers, __ATOMIC_RELAXED);          // [JOBS_F]
    xnExFrames(timers);                                           // [EX_F]
    const char *sm = getenv("XNATIVE_SPLICE_MEMO"); e->splice_memo = sm && *sm ? atoi(sm) : 1;   // 2 to 4: --neg only
    const char *cf = getenv("XNATIVE_CHOOSE_FAST"); if (cf && *cf) { g_xn_choose_fast = (uint32_t)atoi(cf) & 3u; fprintf(stderr, "[SWITCHES] CHOOSE_FAST %u\n", g_xn_choose_fast); }
    const char *rl = getenv("XNATIVE_RT_LATE"); if (rl && *rl) { g_xn_rt_late = atoi(rl) != 0; fprintf(stderr, "[SWITCHES] RT_LATE %u\n", g_xn_rt_late); }
    const char *uc = getenv("XNATIVE_UP_IDX_CHECK"); e->up_idx_check = uc && *uc ? (atoi(uc) != 0) : 0;
    e->up_walk_check = e->up_idx_check || (mg && mg[0] == '2');
    g_conv_box_check = e->up_idx_check;
  }
  e->rb_open_lo = UINT64_MAX;
  for (int q = 0; q <= MAINT; q++) e->queue[q].tail = &e->queue[q].head;
  if (pthread_mutex_init(&e->lock, NULL) != 0) { xnObserverHubDestroy(e->obs_hub); free(e->rows); free(e->plan); free(e); return NULL; }
  atomic_store(&g_xn_lock_exec, (const void *)&e->lock);
  if (pthread_mutex_init(&e->submit_gate_mu, NULL) != 0) { pthread_mutex_destroy(&e->lock); xnObserverHubDestroy(e->obs_hub); free(e->rows); free(e->plan); free(e); return NULL; }
  if (pthread_mutex_init(&e->pp_obs_mu, NULL) != 0) { pthread_mutex_destroy(&e->submit_gate_mu); pthread_mutex_destroy(&e->lock); xnObserverHubDestroy(e->obs_hub); free(e->rows); free(e->plan); free(e); return NULL; }
  if (pthread_mutex_init(&e->env_pp_mu, NULL) != 0) { pthread_mutex_destroy(&e->pp_obs_mu); pthread_mutex_destroy(&e->submit_gate_mu); pthread_mutex_destroy(&e->lock); xnObserverHubDestroy(e->obs_hub); free(e->rows); free(e->plan); free(e); return NULL; }
  if (pthread_cond_init(&e->work, NULL) != 0) { pthread_mutex_destroy(&e->env_pp_mu); pthread_mutex_destroy(&e->pp_obs_mu); pthread_mutex_destroy(&e->submit_gate_mu); pthread_mutex_destroy(&e->lock); xnObserverHubDestroy(e->obs_hub); free(e->rows); free(e->plan); free(e); return NULL; }
  if (pthread_cond_init(&e->moved, NULL) != 0) { pthread_cond_destroy(&e->work); pthread_mutex_destroy(&e->env_pp_mu); pthread_mutex_destroy(&e->pp_obs_mu); pthread_mutex_destroy(&e->submit_gate_mu); pthread_mutex_destroy(&e->lock); xnObserverHubDestroy(e->obs_hub); free(e->rows); free(e->plan); free(e); return NULL; }
  pthread_mutex_lock(&e->lock);
  if (pthread_create(&e->thread, NULL, loop, e)) {
    pthread_mutex_unlock(&e->lock);
    pthread_cond_destroy(&e->moved); pthread_cond_destroy(&e->work); pthread_mutex_destroy(&e->env_pp_mu); pthread_mutex_destroy(&e->pp_obs_mu); pthread_mutex_destroy(&e->lock);
    xnObserverHubDestroy(e->obs_hub); free(e->rows); free(e->plan); free(e); return NULL;
  }
  e->worker_mach = (uint32_t)pthread_mach_thread_np(e->thread);
  pthread_mutex_unlock(&e->lock);
  *why = EXEC_OK; return e;
}
static void drain_gone_for_destroy(Exec *e) {
  pthread_mutex_lock(&e->lock);
  while (e->parked) {   // parked reclaims are dropped at teardown (the slots stay, like every live one)
    Gone *g = e->parked;
    e->parked = g->next;
    atomic_fetch_sub_explicit(&pool_parked, 1u, memory_order_relaxed);
    free(g);
  }
  e->parked_tail = &e->parked; e->nparked = 0;
  for (Gone *g, *all = NULL; all || (all = xnRetireEverything(&e->retire)); ) {   // a drop or a callback may put more
    g = all;
    all = g->next;
    void (*fn)(void *) = g->defer_fn;
    void *ctx = g->defer_ctx;
    ExecHandle gh = g->reclaim ? 0 : g->handle;   // no storage reclaim at teardown
    uint32_t grow = g->reclaim ? 0 : g->row;
    free(g);
    if (fn) {
      pthread_mutex_unlock(&e->lock);
      fn(ctx);
      pthread_mutex_lock(&e->lock);
    } else if (gh) {
      ExecObject *o = slot(gh);
      int was = o && o->alive;
      if (o) { o->alive = 0; atomic_fetch_add(&g_exec_deaths, 1u); }
      if (was && e->dev.drop) {
        pthread_mutex_unlock(&e->lock);
        e->dev.drop(e->dev.self, o);
        pthread_mutex_lock(&e->lock);
      }
    } else if (grow && e->dev.row) {
      pthread_mutex_unlock(&e->lock);
      e->dev.row(e->dev.self, grow);
      pthread_mutex_lock(&e->lock);
    }
  }
  pthread_mutex_unlock(&e->lock);
}
void execDestroy(Exec *e) {
  if (!e) return;
  execRbReport(e, NULL);
  // Shutdown step 1, does not block: close new Add / TicketBegin while letting any already-admitted open batch finish without deadlocking
  // the worker thread.
  if (e->obs_hub) xnObserverHubClose(e->obs_hub);
  if (e->dev.wake_shutdown) e->dev.wake_shutdown(e->dev.self);
  execDrain(e); pthread_mutex_lock(&e->lock); __atomic_store_n(&e->quit, 1, __ATOMIC_RELEASE); pthread_cond_broadcast(&e->work); pthread_cond_broadcast(&e->moved); pthread_mutex_unlock(&e->lock); pthread_join(e->thread, NULL);
  // Quiesce async completion/finish queues (e.g. Metal finishQ) before walking e->retire so no concurrent execFinish() can
  // traverse/unlink Gone nodes or double-run defer_fn.
  if (e->dev.quiesce) e->dev.quiesce(e->dev.self);
  pthread_mutex_lock(&e->lock);
  while (e->finishing) pthread_cond_wait(&e->moved, &e->lock);
  pthread_mutex_unlock(&e->lock);
  // Run remaining deferred callbacks, rows, and handle drops before tearing down the device: retained Metal allocations and contexts must
  // leave XnLedger.
  drain_gone_for_destroy(e);
  // Drop all still-alive handles owned by this Exec before device teardown so every texture/view/pipeline is released and removed from
  // XnLedger without touching another Exec.
  uint32_t nh = execHandles();
  for (uint32_t h = 1; h <= nh; h++) {
    ExecObject *o = slot(h);
    if (o && o->alive && o->owner == e) {
      o->alive = 0; atomic_fetch_add(&g_exec_deaths, 1u);
      if (e->dev.drop) e->dev.drop(e->dev.self, o);
    }
  }
  // Drain any deferred retirements enqueued by dev.drop (e.g. cancelled pending upgrades) before dev.destroy.
  drain_gone_for_destroy(e);
  e->dev.destroy(e->dev.self);
  // Shutdown steps 2 and 3: after worker join + Metal ends/finishQ quiescence, block until all callbacks, tickets, and concurrent Remove
  // callers drain, then flush/free any exec-owned ENC PASS_PROF observers and destroy the hub.
  if (e->obs_hub) {
    xnObserverHubDrain(e->obs_hub);
  }
  if (e->pp_obs) {
    xnPassProfObsDestroy(e->pp_obs, 0);
    e->pp_obs = NULL;
    e->pp_obs_id = 0u;
  }
  if (e->env_pp_obs) {
    xnPassProfObsDestroy(e->env_pp_obs, 1);
    e->env_pp_obs = NULL;
    e->env_pp_obs_id = 0u;
  }
  if (e->obs_hub) {
    xnObserverHubDestroy(e->obs_hub);
    e->obs_hub = NULL;
  }
  pthread_mutex_destroy(&e->env_pp_mu);
  pthread_mutex_destroy(&e->pp_obs_mu);
  pthread_cond_destroy(&e->moved);
  pthread_cond_destroy(&e->work);
  pthread_mutex_destroy(&e->submit_gate_mu);
  pthread_mutex_destroy(&e->lock);
  for (Due *d; (d = e->due); free(d)) e->due = d->next;
  e->due_tail = &e->due;
  for (ExecFence *f; (f = e->fences); free(f)) {
    e->fences = f->next;
    free(f->fail_spans);
    for (Note *n; (n = f->notes); free(n)) {
      f->notes = n->next;
      if (n->fn_ex) n->fn_ex(n->ctx, 1);
    }
  }
  for (int i = 0; i < LABELS; i++) for (Label *l; (l = e->labels[i]); free(l)) { e->labels[i] = l->next; free(l->fails); }
  free(e->maint_sig_fails); free(e->maint_owned_fails); free(e->maint_upload_fails);
  free(e->conv_vas); xnCxFree(&e->conv_idx); free(e->up_nodes); free(e->rows); free(e->plan); free(e->map_jobs_buf); xnGoneFree(&e->left_by); free(e->pub_list); free(e);
}
uint64_t execTestEditFreed(Exec *e) { pthread_mutex_lock(&e->lock); const uint64_t n = e->edit_freed; pthread_mutex_unlock(&e->lock); return n; }
