// Object model shared by the gfx_*.c files.
#ifndef GFX_INTERNAL_H
#define GFX_INTERNAL_H
#include <pthread.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "gfx_raw_export.h"
#include "gfx_uav_levels.h"
#include "gfx.h"
#include "xn_ra.h"
#include "xn_tm_game.h"
#include "gfx_prio_lock.h"   // GFX_PRIO_* (gfxPsoCompileScope)

typedef enum { K_DEVICE = 1, K_QUEUE, K_ALLOC, K_LIST, K_FENCE, K_RESOURCE, K_HEAP, K_DHEAP, K_ROOTSIG, K_PSO, K_CMDSIG, K_QHEAP } GfxKind;
#define GFX_MAGIC 0x58474658u
enum { GFX_INLINE_CANARY = 16, GFX_POISON = 0xD5, GFX_MAX_VB = 32 };

typedef struct GfxDevice GfxDevice;
typedef struct GfxPriv { struct GfxPriv *next; GUID id; UINT n; uint8_t data[]; } GfxPriv;
// refs: COM references. life: 1 while refs > 0, plus one per internal holder; destroy runs when it hits 0.
typedef struct GfxObj {
  const void *vt;
  uint32_t magic, kind;
  _Atomic uint32_t refs, life;
  GfxDevice *dev;
  GfxPriv *priv;
  WCHAR *name;
  void (*destroy)(struct GfxObj *);
  struct GfxObj *prev, *next;
} GfxObj;

typedef struct GfxResource GfxResource;
typedef struct GfxDHeap GfxDHeap;
typedef struct GfxConsumer {
  struct GfxConsumer *prev, *next;
  uint64_t seq;
  uint8_t active;
} GfxConsumer;
typedef struct { uint32_t words[4]; uint8_t live, reserved; } GfxSamp;
typedef struct {
  GfxResource *res;
  uint32_t res_serial, row_gen;
  ExecHandle ro_tex, view;   // view: what execViewRow was given
  uint32_t format;
  uint32_t level, slice, slices;
  uint8_t stencil;
  uint8_t own;               // the row is one slot's own (gfxOwnRows)
  uint64_t shown;            // execArrivalEpoch + 1 when the row first went into a shader-visible slot; 0: it is in none (ro_tex only)
} GfxRowMeta;
// gfx_desc.c, "a view that goes in a little later": the slot shows old for now, and w is to go in. keeps: the resource whose row old names. since,
// named: ns, when the game wrote it and when its row was last said to be in use. stale: how often it was put off because its texture was written again.
typedef struct { uint32_t old[8], w[8]; GfxObj *keeps; uint64_t since, named; uint32_t stale, told; } GfxLate;
enum { GFX_LATE_MAX = 256 };
typedef struct { uint32_t shared, shared_gen, gen, taken; } GfxOwnOf;   // the shared row of own row number so-and-so, generation gen; taken: gen, once it was taken back

typedef struct { uint64_t va, bytes; } GfxVaSpan;
typedef struct GfxBlob GfxBlob;
typedef struct GfxSubmit {
  struct GfxSubmit *next;
  GfxDevice *dev;
  ExecStream s;
  struct GfxAlloc *alloc;     // internal reference, null for label-only streams
  const GfxVaSpan *va_spans;  // borrowed from immutable GfxBlob (alive while alloc is pinned)
  uint32_t nva_spans;
  uint8_t has_indirect_va;    // 1 if list binds shader-visible view heap or TLAS pointer array
  ExecPass *p_passes;          // per-submit ranges after live draw omissions
  ExecDraw *p_draws;          // per-submission patched draws (immutable blob stays untouched)
  ExecDispatch *p_disp;       // per-submission patched dispatches (immutable blob stays untouched)
  _Atomic int done;
  _Atomic uint64_t retire_ticket;
  uint64_t seq;
  void *own;                  // label-only payload
} GfxSubmit;

typedef struct GfxCell {
  struct GfxCell *next, *all; uint64_t v; ExecFence *fence; uint64_t hi; _Atomic int notifies;
  // [GUEST_FENCE_POLL] (XNATIVE_GAP_DIAG only): the first GetCompletedValue that saw v < hi, its value, and
  // how many polls followed before v moved.
  _Atomic uint64_t poll_ns, poll_v, poll_n;
} GfxCell;

struct GfxDevice {
  GfxObj o;
  Mem *mem; Tex *tex; Exec *exec;
  const XnTmOps *tm;   // the owner of the read-only textures (xn_tm_game.h); NULL only in tests without it
  GfxConfig cfg;
  GfxUavLevels uav_levels;    // in the order of submission
  pthread_mutex_t queue_mu;   // serializes ExecuteCommandLists outside gfxLock (lock order: queue_mu -> {lock, tex.big})
  os_unfair_lock lock;        // non-recursive, owned by the acquiring thread
  pthread_mutex_t last_lock;  // leaf mutex for d->last (say / gfxLastRefusal)
  pthread_mutex_t pso_wait_mu;// leaf mutex + condvar for ExecuteCommandLists cold-PSO gate (never nested under any lock)
  pthread_cond_t  pso_wait_cv;
  _Atomic uint32_t pso_waiters; // threads currently parked inside gfxPsoWaitAll
  _Atomic int      pso_quiesced; // set by gfxDeviceQuiescePsoWorkers / devDestroy to stop new bg PSO work
  _Atomic uint32_t pso_wait_timeout_ms; // bounded wait limit; always > 0 (defaults to GFX_PSO_WAIT_DEFAULT_MS)
  _Atomic uint64_t pso_wait_count;
  _Atomic uint64_t pso_wait_timeouts;
  _Atomic uint64_t pso_wait_total_ns;
  _Atomic uint64_t pso_wait_max_ns;
  _Atomic uint64_t pso_wait_timed_out_ops;
  pthread_mutex_t pso_log_mu; // pure leaf mutex for the PSO compile latency ring (never nested under any other lock)
  _Atomic int pso_log_override; // 1 = force [PSO_X11*] stderr emission for deterministic tests (zero getenv)
  struct GfxPsoX11Rec *x11_ring;
  uint64_t x11_total_records;
  uint32_t x11_ring_cap;
  uint32_t x11_ring_head;
  GfxObj **defer_drops;       // deferred gfxLifeDrop list drained on gfxUnlock
  uint32_t ndefer_drops, cap_defer_drops;
  uint32_t exec_submitting;   // >0 while execute() is between gfxUnlock and submit (defers row & resource retire)
  uint64_t consumer_seq;      // monotonic consumer epoch for unsubmitted lists / in-flight submits
  uint64_t submitting_seq;    // consumer seq pinned for current ExecuteCommandLists batch (0 if none)
  GfxConsumer *consumers_head;// active unsubmitted open lists + non-empty closed blobs (under gfxLock)
  struct { uint32_t row, gen; } *defer_rows;
  uint32_t ndefer_rows, cap_defer_rows;
  GfxResource **defer_res;    // deferred resDestroy list drained after ExecuteCommandLists submits
  uint32_t ndefer_res, cap_defer_res;
  GfxObj *objs;
  uint32_t nobjs;
  GfxDHeap *dheaps;
  _Atomic uint64_t heap_generation; // unique across device lifetimes
  GfxResource *uav_res;
  XnRa *ra;                   // Rust Resource Authority (shared with Tex via texRa(tex)): rows, UAV ownership, targets, placed cache, coherence
  uint8_t owns_ra;            // 1 only when mock texRa(tex)==NULL and GfxDevice allocated its own XnRa
  GfxResource **row_res;      // diagnostic & uav_res bookkeeping (authoritative state lives in ra)
  uint8_t *row_uav;
  GfxRowMeta *row_meta;       // per-row image view metadata for ClearUnorderedAccessView* by row
  GfxSamp *samps;
  GfxCell *cells_free;
  GfxSubmit *inflight, **inflight_tail;
  struct GfxVaDead *va_dead;
  struct GfxVaDead *defer_va_reclaim; // unlinked ready va_dead drained unlocked in gfxUnlock
  _Atomic uint32_t va_deferred_count; // count of va_dead waiting on referencing GfxSubmit / exec_submitting / execVaInUse
  pthread_mutex_t va_join_mu;         // serializes idempotent stopVaFlusher() across quiesce & devDestroy
  pthread_mutex_t va_wake_mu;         // pure leaf mutex for off-thread deferred VA unmap flusher (never nests any lock)
  pthread_cond_t  va_wake_cv;
  pthread_t       va_flusher_thr;
  uint64_t        va_wake_gen;
  int             va_flusher_started;
  int             va_flusher_stop;
  pthread_mutex_t raw_commit_mu;      // pure leaf mutex for deferred raw-export Gpu->Both commits
  struct GfxPendingRawCommit *raw_commits;
  uint64_t seq, done_seq, reaped_ticket;
  _Atomic uint64_t ended_ticket;
  _Atomic uint64_t rp_uav_handled_ticket;
  _Atomic uint64_t rp_uav_noslot_ticket;
  uint32_t queue_used, serial;
  int inline_guard, sync_pso, live_pso_budget;
  // 0 (default): a draw whose pipeline is still being built waits for it at submission, like every strict draw, so no
  // object is missing from a frame. 1 (XNATIVE_SKIP_UNREADY_DRAWS=1): the live class is left out instead.
  int skip_unready_draws;
  uint32_t query_slots;           // handed out so far (gfxLock); never reused
  _Atomic uint64_t query_draws, query_ended, query_empty, query_resolves, query_bad;
  _Atomic uint64_t query_asked, query_done;   // results the game asked for; results whose resolve was recorded
  _Atomic uint32_t query_logged;
  _Atomic uint32_t draw_skip_logged;
  // Protected by pso_wait_mu. One reservation across all submission queues.
  uint64_t live_frame, live_spent_ns;
  unsigned live_cold, live_waiting;
  _Atomic uint64_t live_budget_skipped, live_budget_stipple_skipped, live_budget_fallback_skipped, live_budget_wait_ns;
  // live_budget_ms: -1 = no wait; N only in tests
  // (N >= 0: cap N ms, min(N, 14) once the frame has > 4 cold variants; 0: never wait). live_class_vodka:
  // 1 only in tests (live class = depth-tested, DSV, >= 1 RT, no image store). live_wait_cnt / _ready /
  // _max_ns: live waits run (cap > 0) / that ended with every variant ready / the longest; live_wait_skipped: batches
  // whose wait was skipped (cap 0; the compiles stay queued at live priority). live_depthonly_skipped /
  // live_nodepth_skipped: live draws omitted with no RT (depth-only) / no depth test (what live_class_vodka drops).
  int live_budget_ms, live_class_vodka;
  // kept_draws (2; only tests set 0 = leave them out, 1 = without shadow maps): a draw into colour without a depth test is never left out while its
  // pipeline is still being built; submission waits. Such passes paint pictures that are kept (ground tiles, atlases): one
  // draw left out while a save loads stays visible until the ground is loaded again.
  // So does a single full-picture triangle that tests depth and does not write it (31 of 32 such pairs drew in one frame only).
  // 2: draws into 16-bit depth without colour (shadow maps) wait as well. The game stores what stands still around a lamp in a
  // map drawn once, when the lamp comes into range, and copies it under each frame's map; both use the same pipelines, so the
  // pipeline can't tell which of the two it draws into. Scene depth (other formats) may still be left out.
  // kept_wait_*: strict waits with at least one such pipeline in them; their whole length counts, so this is an upper limit.
  int kept_draws;
  _Atomic uint64_t kept_wait_n, kept_wait_ns, kept_wait_max_ns;
  _Atomic uint64_t live_wait_cnt, live_wait_ready, live_wait_max_ns, live_wait_skipped;
  _Atomic uint64_t live_depthonly_skipped, live_nodepth_skipped;
  // Strict (non-live) PSO waits. strict_why[GFX_STRICT_*]: unready variants collected per reason;
  // strict_wait_n: waits run (waitForUnreadyUnlocked); _ge16/_ge100/_ge1000: of them, >= 16 / 100 / 1000 ms;
  // _max_ns: the longest; strict_wait_logged: [PSO_STRICT_WAIT] lines printed (bounded).
  _Atomic uint64_t strict_why[5], strict_wait_n, strict_wait_ge16, strict_wait_ge100, strict_wait_ge1000;
  _Atomic uint64_t strict_wait_max_ns, strict_wait_logged;
  // Unready statically strict graphics variants a strict wait found (strict_cold_first_use; of them
  // still queued on the idle prewarm: strict_cold_idle_q); waits that found one of their variants being compiled by a
  // low-QoS utility job (strict_joined_lowqos). nb_sync_fb_*: synchronous native-bind legacy fallback builds on the
  // encode thread (count, longest, [NB_SYNC_FALLBACK] lines printed).
  _Atomic uint64_t strict_cold_first_use, strict_cold_idle_q, strict_joined_lowqos;
  _Atomic uint64_t nb_sync_fb_n, nb_sync_fb_max_ns, nb_sync_fb_logged;
  int own_rows;               // gfxOwnRows
  GfxOwnOf *own_of; int own_taken;   // per row; whether one was ever taken back
  uint64_t late_va[GFX_LATE_MAX];    // the slots
  GfxLate late[GFX_LATE_MAX];
  _Atomic uint32_t late_n, late_moves;   // changed under gfxLock. late_moves: the views that went in later, counted after the slot was written
  // SharedLinear (gfx_resource.c makeTwin): shared_linear = the host
  // installed the tex fault hooks (texSharedLinearReady), read at device create. sl_rej_*: twins that stayed private
  // (layout / usage / a join or not-fresh storage / memory placement / Metal or other exec refusal).
  int shared_linear;
  _Atomic uint64_t sl_rej_tex, sl_rej_usage, sl_rej_join, sl_rej_mem, sl_rej_mtl;
  struct GfxChunk *sealed_chunks;
  GpuConvertJob *sync_jobs;
  GfxRefusal last;
  _Atomic uint64_t async_pso_inflight, async_pso_completed, async_pso_queued;
  // The idle boot-CS prewarm (g_pw_idle_cs_q + its overflow) counts here, NOT in async_pso_inflight:
  // that one feeds the HUD "Compiling N shaders" pill and must mean demand / live / hint builds only. A demand for a
  // parked boot CS never moves the idle item: it takes its own job (gfxBgPsoPromote / utilityEnqueue live), counted
  // in async_pso_inflight, and the idle item later finds the pipeline compiled.
  _Atomic uint64_t idle_prewarm_inflight, idle_prewarm_completed, idle_prewarm_underflow;
  _Atomic uint64_t async_pso_skipped, async_stipple_skipped, async_depth_write_skipped;
  _Atomic uint64_t drop_late_draw, drop_failed_draw, drop_fmt_draw, drop_as_draw, drop_rect_idx_draw;
  _Atomic uint64_t drop_late_disp, drop_failed_disp;
};

typedef struct {
  GfxObj o;
  D3D12_COMMAND_QUEUE_DESC desc;
  uint32_t index;
  pthread_mutex_t submit_mu;
  pthread_mutex_t order_mu;   // pure leaf mutex for per-queue FIFO order tickets (never nests any other lock)
  pthread_cond_t  order_cv;
  uint64_t order_next;
  uint64_t order_serving;
} GfxQueue;
typedef struct { GfxObj o; GfxCell *cell; } GfxFence;
typedef struct { GfxObj o; D3D12_HEAP_DESC desc; uint64_t va, bytes; } GfxHeap;
typedef struct GfxView { struct GfxView *next; ExecHandle h; uint32_t stencil, format, type, level, levels, slice, slices; } GfxView;
struct GfxResource {
  GfxObj o;
  D3D12_RESOURCE_DESC desc;
  D3D12_HEAP_PROPERTIES props; UINT heap_flags;
  GfxHeap *heap;              // placed only
  uint64_t va, bytes;
  uint8_t external_va;        // CreatePlacedResourceX: caller owns guest VA, never gfxVaFree
  TexDesc td; TexLayout layout; TexFormat tf;
  ExecHandle tex, stencil;
  TexId id; int has_id;
  uint32_t tm_id;             // its texture in the texture memory owner; 0 = none (then the old engine has it, if anyone)
  uint8_t on_guest;           // it was made on guest memory itself (texIsSharedLinear); it can have got its own since
  uint64_t ra_tex_id;         // Rust Resource Authority surface handle (0 for buffers)
  GfxView *views;
  uint32_t uav_rows, serial;
  GfxResource *uav_prev, *uav_next;
  uint8_t in_uav_list;
  uint8_t atom_diag_done;     // one-shot [GFX_ATOM_DIAG] line printed (XNATIVE_MSC_STATS)
};

enum { SLOT_EMPTY, SLOT_BUF, SLOT_IMAGE, SLOT_RTV, SLOT_DSV, SLOT_NULL };
enum { XN_DESC_BUFUAV_W4 = 0x55415642u }; // 'UAVB': internal self-validating tag in unused w[4..7] of 32 B buffer UAVs

static inline uint32_t gfxBufUavChecksum(const uint32_t w[7]) {
  uint32_t c = ~(w[0] ^ w[1] ^ w[2] ^ w[3] ^ w[4] ^ w[5] ^ w[6]);
  return c == XN_DESC_IMAGE_W7 ? (c ^ 1u) : c;
}
static inline void gfxStampBufUavWords(uint32_t w[8], uint32_t dxgi_fmt, int raw, int structured, uint32_t res_serial) {
  w[4] = XN_DESC_BUFUAV_W4;
  w[5] = (dxgi_fmt & 0xffffu) | (raw ? (1u << 16) : 0u) | (structured ? (1u << 17) : 0u);
  w[6] = res_serial;
  w[7] = gfxBufUavChecksum(w);
}

typedef struct {
  uint8_t kind, uav, raw, flags;
  uint32_t row, gen;
  GfxResource *res;
  uint32_t res_serial;
  uint32_t format, level, slice, slices, stride;
  ExecHandle h, hs;           // RTV/DSV targets
  uint32_t tlevel, tslice;    // level/slice relative to h
  uint64_t va, bytes;
  uint32_t w[8];
} GfxSlot;
// slots is allocated ONLY for CPU-only RTV/DSV heaps (NULL for CBV_SRV_UAV and SAMPLER).
struct GfxDHeap { GfxObj o; D3D12_DESCRIPTOR_HEAP_DESC desc; uint64_t va, bytes; uint32_t stride; int external_va; GfxSlot *slots; GfxDHeap *dh_prev, *dh_next; };

typedef struct { uint8_t type; uint16_t consts; } GfxParam;
typedef struct { GfxObj o; uint32_t nparams, nstatic, flags; GfxParam p[GFX_MAX_PARAMS]; uint8_t key[32]; } GfxRootSig;

typedef struct { uint32_t format, slot, offset; } GfxElement;
typedef struct {
  pthread_mutex_t mu;
  const void *blob[3];   // interned (gfx_blob.h), read-only; give back with gfxBlobRelease, never free()
  size_t blob_len[3];
  ExecPipelineDesc desc;
  uint32_t um, sm;
  uint32_t has_vfetch_map;
  uint8_t vfetch_slot[32], vfetch_instanced[32];
  uint32_t vfetch_step[32];
  _Atomic unsigned utility_pending; // one bit per queued or compiling variant
  _Atomic unsigned stipple_failed;  // terminal async failures, indexed like stippled[]
  int protect_depth, prewarm_stipple, prewarm_legacy;
  _Atomic int first_play;   // handed to the background for the first moment of play (XNATIVE_FIRST_PLAY)
  int prewarm, hinted, format_variant; // hinted survives duplicate declarations, prewarm owns the job
  int failed;
  uint64_t work_key; // declared work key (worklist hash; 0: not computed), set once at creation
  struct GfxPso *formats, *next_format; // base owns creation refs, protected by device lock
  _Atomic uint8_t sib_queued;   // handed to the idle queue as a sibling of a first-used PSO
  void *deferred_class[2];      // PsoClassDefer* deferred while d->pso_waiters > 0 (under g_cls_defer_mu)
} GfxPsoLazy;
// DB_SHADER_CONTROL: bit 12 asks for the depth test first; bits 9 and 10 stand in exactly the 1,003 recorded pixel shaders that write memory.
static inline int gfxEarlyWriter(uint32_t db_control) { return (db_control >> 12 & 1u) && (db_control >> 9 & 3u); }
struct GfxPso;
void gfxDrawLeftOut(const struct GfxPso *p, const char *kind, uint64_t n);   // alarm draw_left_out, named by the guest shaders
typedef struct GfxPso {
  GfxObj o;
  GfxRootSig *rs;
  ExecHandle h;
  ExecHandle h_rect;
  _Atomic ExecHandle stippled[2];
  _Atomic ExecHandle mask_first[2][2];   // [rect][0 depth, 1 colour]: a masked draw in two steps (gfx_pso.c buildMaskFirst); 0 = none
  _Atomic int lazy_pending;
  _Atomic int bg_queued;
  _Atomic int bg_rect_queued;
  _Atomic int bg_urgent;
  _Atomic int bg_rect_urgent;
  _Atomic int bg_compiling;
  _Atomic int bg_rect_compiling;
  _Atomic uint32_t pw_compiling;   // utility (live / prewarm / idle, low-QoS) jobs compiling it now
  _Atomic int rect_done;
  GfxPsoLazy *lazy;
  _Atomic int kept;                // it would have been left out without GfxDevice.kept_draws
  int compute, mesh, spill_compute, rect, wide, dropped, async_eligible, live_raster, live_raster_uav;
  uint8_t early_writer;   // the pixel shader writes memory and asks for the depth test first (gfxEarlyWriter)
  uint8_t live_gave_up; // bit a variant: a picture has waited g_xn_unready_wait for it in vain, no other one waits; under pso_wait_mu
  uint64_t live_seen[4]; // per-variant frame of last cold encounter, under pso_wait_mu
  _Atomic uint64_t stipple_ready_ns[2];
  _Atomic uint8_t stores_image;
  _Atomic int fail_drop_logged;
  GfxBindMap map[3];          // geometry, pixel, compute
  GfxBindMap spill_map;       // full spilled-root map for compute shaders with rsrc2_sgprs < user_words
  uint8_t  bind_plan_digest[3][32];
  uint32_t bind_plan_flags[3];
  uint16_t bind_nslots[3];
  uint16_t bind_n_static_cb[3], bind_n_static_view[3], bind_n_static_samp[3], bind_n_static_buf[3];
  uint16_t bind_n_dynamic[3], bind_n_escaped[3];
  uint32_t samp_first[3], samp_n[3];
  uint32_t topo, nrt, rtv[8], dsv, samples;
  uint32_t depth_enable, depth_write, stencil_enable, stencil_write, depth_bounds_enable;
  D3D12_RASTERIZER_DESC rast; float bias;
  GfxElement el[GFX_MAX_ELEMENTS]; uint32_t nel;
  // Compile-latency telemetry: variant-scoped [0=base, 1=RECT] created -> first_use -> compile -> gate wait.
  uint64_t created_ns;
  _Atomic uint64_t ready_ns[2];     // CLOCK_UPTIME_RAW timestamp published under pso_wait_mu when variant reaches terminal state
  _Atomic uint64_t first_use_ns[2];
  _Atomic uint64_t gate_wait_ns[2];
  _Atomic uint64_t x11_slot_seq[2]; // 1-based sequence index in d->x11_ring (0 = not recorded yet)
  _Atomic uint32_t x11_handle[2];   // ExecHandle recorded with x11_slot_seq[v] (persists after 256-slot ring eviction)
  // The last exec pipeline outcome (ExecPipeOutcome) of each base variant [0=base, 1=RECT] (0 = not built here),
  // for [PSO_STRICT_WAIT]; missed_noted: bit 0/1 = base/RECT variant already harvested by gfxPsoNoteMissed.
  _Atomic uint8_t pipe_outcome[2];
  _Atomic uint8_t missed_noted;
  // Where the time of a wait for this pipeline goes, for [PSO_STRICT_WAIT] (base variant only): when its build began, its shaders' and its pipeline's part;
  // ahead: what the idle queue did with it (GFX_AHEAD_*).
  _Atomic uint64_t build_at_ns;
  _Atomic uint32_t build_stage_us, build_pipe_us;
  _Atomic uint8_t ahead;
  // Sibling index links (under the index's mutex): [0] by VS/MS blob, [1] by PS blob (both interned, so
  // the blob pointer is the content identity). sib_pprev[k] == NULL: not indexed on k.
  struct GfxPso *sib_next[2], **sib_pprev[2];
  // Intrusive deferred .st.classes links (under g_cls_defer_mu); unlinked & freed in psoDestroy.
  struct GfxPso *cls_defer_next, **cls_defer_pprev;
  ExecHandle live_orig[2], live_old[2];   // gfx_pso_live.inc: [0] h, [1] h_rect: the original while a replacement runs, the last replacement
} GfxPso;
enum { GFX_PSO_WAIT_DEFAULT_MS = 30000u, GFX_PSO_X11_RING_CAP = 256u };
typedef enum {
  GFX_PSO_STAGE_NONE = 0,
  GFX_PSO_STAGE_HIT  = 1,
  GFX_PSO_STAGE_MISS = 2,
  GFX_PSO_STAGE_FAIL = 3,
} GfxPsoStageOutcome;
typedef enum {
  GFX_PSO_PIPE_UNKNOWN     = 0,
  GFX_PSO_PIPE_MEM_HIT     = 1,
  GFX_PSO_PIPE_WAIT_HIT    = 2,
  GFX_PSO_PIPE_ARCHIVE_HIT = 3,
  GFX_PSO_PIPE_COMPILED    = 4,
  GFX_PSO_PIPE_FAIL        = 5,
} GfxPsoPipeOutcome;
typedef struct GfxPsoX11Rec {
  uint64_t seq;               // 1-based monotonic record id
  uint64_t created_ns;
  uint64_t first_use_ns;      // 0 until first ExecuteCommandLists use of this variant
  uint64_t compile_start_ns;
  uint64_t compile_end_ns;
  uint64_t stage_ns;
  uint64_t pipe_ns;
  uint64_t wait_ns;           // cumulative ExecuteCommandLists gate wait on this PSO variant
  uint64_t stage_metallib_bytes; // total stage metallib/AIR bytes from shaderCompile/stage cache across stages
  uint64_t air_bytes;         // total linked metallib bytes passed to execPipeline across stages
  uint32_t kind;              // 0=VS+PS, 1=MS+PS, 2=CS
  uint32_t is_rect;
  uint32_t stage_outcome;     // GfxPsoStageOutcome
  uint32_t pipe_outcome;      // GfxPsoPipeOutcome
  uint32_t handle;            // ExecHandle (0 on failure)
  uint32_t failed;
  char sc_hex[17];
} GfxPsoX11Rec;
typedef struct {
  uint64_t waits;             // ExecuteCommandLists calls that blocked waiting for >=1 unready PSO
  uint64_t timeouts;          // ExecuteCommandLists waits that hit the timeout
  uint64_t total_wait_ns;     // cumulative nanoseconds spent inside gfxPsoWaitAll
  uint64_t max_wait_ns;       // max single ExecuteCommandLists wait duration in ns
  uint64_t timed_out_ops;     // draw/dispatch ops whose PSO was unready at timeout deadline
  uint64_t x11_records;       // total compile latency records captured on this device
} GfxPsoWaitStats;
typedef struct {
  int timed_out;
  uint32_t first_unready;
  uint64_t wait_ns;
  uint32_t timeout_ms;
  const void *timed_out_pso;
  int timed_out_compute;
  int timed_out_mesh;
  uint32_t timed_out_is_rect;
} GfxPsoWaitResult;
typedef struct { GfxPso *pso; uint32_t is_rect; uint8_t timed_out; } GfxPsoWaitItem;
typedef struct { GfxPso *pso; uint32_t is_rect; } GfxUsedPso;
struct GfxPsoLogBuf;
// The acquire pairs with handle publication. A completed failure is ready
// for the submission gate to report, never a reason to keep skipping draws.
static inline int gfxPsoReady(const GfxPso *p, uint32_t is_rect) {
  if (is_rect && !p->rect) return atomic_load_explicit(&p->rect_done, memory_order_acquire) != 0;
  return atomic_load_explicit(&p->lazy_pending, memory_order_acquire) == 0;
}
HRESULT gfxPsoEnsure(GfxDevice *d, GfxPso *p, const char *W);
enum { VARIANT_RECT = 1, VARIANT_STIPPLE = 2, VARIANT_LEGACY = 4 };
int gfxQueueLiveVariant(GfxDevice *, GfxPso *, unsigned variant);
// Same, at the front of the live queue (moves an already queued item there); a strict wait's variant.
int gfxQueueLiveVariantFront(GfxDevice *, GfxPso *, unsigned variant);
enum { GFX_PW_IDLE_CS_BIT = 1u << 17 };   // GfxPsoLazy.utility_pending: on the idle prewarm queue (PW_IDLE_CS)
void gfxLiveEncounter(GfxDevice *, GfxPso *, unsigned variant);
static inline int gfxVariantReady(const GfxPso *p, unsigned variant) {
  if (!(variant & VARIANT_STIPPLE)) return gfxPsoReady(p, variant & VARIANT_RECT);
  return atomic_load_explicit(&p->stipple_ready_ns[variant & VARIANT_RECT], memory_order_acquire) != 0;
}
static inline ExecHandle gfxVariantHandle(const GfxPso *p, unsigned variant) {
  unsigned rect = variant & VARIANT_RECT;
  if (variant & VARIANT_STIPPLE) return atomic_load_explicit(&p->stippled[rect], memory_order_acquire);
  return rect && !p->rect ? p->h_rect : p->h;
}
ExecHandle gfxPsoStipple(GfxDevice *, GfxPso *, int rect);
extern uint32_t g_xn_mask_first;   // gfx_cmdlist.c
ExecHandle gfxPsoHandle(GfxDevice *d, GfxPso *p, int want_rect, const char *W);
void gfxPsoNotifyReady(GfxDevice *d);
void gfxPsoMarkQuiesced(GfxDevice *d, GfxPso *p, int is_rect);
int gfxPsoItemReadyByDeadline(const GfxPso *p, uint32_t is_rect, uint64_t deadline_ns);
int gfxPsoWaitAll(GfxDevice *d, GfxPsoWaitItem *items, uint32_t count,
                  uint64_t start_ns, uint32_t timeout_ms, GfxPsoWaitResult *out);
int gfxPsoWaitAllDeferred(GfxDevice *d, GfxPsoWaitItem *items, uint32_t count,
                          uint64_t start_ns, uint32_t timeout_ms, GfxPsoWaitResult *out,
                          void *log_buf);
void gfxPsoNoteFirstUse(GfxDevice *d, GfxPso *p, uint32_t is_rect, uint64_t now_ns);
void gfxPsoNoteFirstUseDeferred(GfxDevice *d, GfxPso *p, uint32_t is_rect, uint64_t now_ns, void *log_buf);
// Strict-wait reasons (GfxDevice.strict_why) and their classifier (a PSO whose variant a submission must
// wait for at ExecuteCommandLists): dispatch, single display-format RT, image/UAV store, not in the live class, and
// live-class draws made strict per draw (query draw, or 3D frame 0).
enum { GFX_AHEAD_NONE, GFX_AHEAD_QUEUED, GFX_AHEAD_COPY, GFX_AHEAD_COPY_LEFT, GFX_AHEAD_BOOT, GFX_AHEAD_CAPPED };
enum { GFX_STRICT_DISPATCH, GFX_STRICT_DISPLAY_RT, GFX_STRICT_STORES_IMAGE, GFX_STRICT_QUERY, GFX_STRICT_NOT_LIVE };
uint32_t gfxPsoStrictReason(const GfxPso *p);
const char *gfxPsoStrictReasonName(uint32_t why);
// PresentX uses two separate RGBA8/BGRA8/RGB10A2 planes (scene and UI) without a depth test.
// Protect display formats ONLY when NOT depth-tested (!dsv || !depth_enable): a 3D scene pass
// rendering into an RGBA8/RGB10A2 target with an active depth buffer (dsv != 0 && depth_enable != 0)
// is 3D world geometry, not 2D UI/HUD/swapchain present.
static inline int gfxPsoIsProtectedDisplayRt(const GfxPso *p) {
  if (!p || p->nrt != 1) return 0;
  if (p->dsv && p->depth_enable) return 0;
  unsigned f = p->rtv[0];
  return (f >= 23 && f <= 25) || (f >= 27 && f <= 29) || (f >= 87 && f <= 93);
}
// Graphics PSOs indexed by VS/MS and PS blob at declaration.
// gfxPsoSiblings: up to `max` declared, never-used, uncompiled graphics PSOs sharing p's VS/MS or PS with p's exact
// RT/DSV formats and sample count, each pinned (gfxLifeAdd: the caller drops it). Marks none (test / handoff use).
uint32_t gfxPsoSiblings(GfxPso *p, GfxPso **out, uint32_t max);
// Return 1 if the idle queue accepted the sibling pipeline.
int gfxBgPsoSiblingPrewarm(GfxDevice *d, GfxPso *p);
extern _Atomic uint64_t g_gfx_sib_queued, g_gfx_sib_warmed, g_gfx_sib_hit, g_gfx_auto_hints_added;
void gfxPsoFlushLogBuf(GfxDevice *d, void *log_buf);
// A PSO variant a live-budget / depth-only skip or a >= 16 ms strict wait hit: record it once in the drawn-with
// worklist (worklist.xnw, so the next precompile covers it) and the automatic hint harvest. Returns its work key (0:
// already noted, or neither sink active). is_rect: VARIANT_RECT bit (stipple variants are covered by their base item:
// the precompiler always builds an item's stipple companion).
uint64_t gfxPsoNoteMissed(GfxPso *p, uint32_t is_rect);
// One [DRAW_SKIP] line for a draw left out of a frame (at most 4096 per process).
void gfxMissedNote(const GfxPso *p, int general);   // XNATIVE_MISSED_LIST: next time this one is made ahead (gfx_pso.c)
void gfxDrawSkipLog(GfxDevice *d, GfxPso *p, unsigned variant, const char *why, const ExecDraw *x);
// The work key of a PSO variant (worklist / [PSO_HINT] hash), 0 without lazy state.
uint64_t gfxPsoWorkKey(GfxPso *p, uint32_t is_rect);
void gfxDeviceSetPsoWaitTimeoutMs(GfxDevice *d, uint32_t timeout_ms);
void gfxDeviceSetPsoLogForTest(GfxDevice *d, int enable);
uint32_t gfxDevicePsoWaitTimeoutMs(const GfxDevice *d);
GfxPsoWaitStats gfxPsoWaitStats(const GfxDevice *d);
uint32_t gfxPsoLatencyCopy(GfxDevice *d, GfxPsoX11Rec *out, uint32_t max_count);
typedef struct { GfxObj o; uint32_t stride, type; } GfxCmdSig;
// Occlusion slots [base, base + count) of the executor's one table. slots == 0: a heap type nothing counts into.
// inside[i]: how many queries, numbered right after i, were open inside query i when it last ended.
typedef struct { GfxObj o; uint32_t type, count, base, slots; _Atomic uint16_t *inside; } GfxQueryHeap;
HRESULT gfxCreateQueryHeap(void *, const void *, REFIID, void **);
enum { GFX_QUERY_SLOTS = 16384 };   // EXEC_QUERIES

typedef struct GfxChunk { struct GfxChunk *next, *snext; uint64_t va, bytes, used; uint64_t sealed; } GfxChunk;
typedef struct { uint8_t *p; uint32_t n; uint64_t hash; } GfxBlock;      // payload; canaries sit on both sides
typedef struct { GfxChunk *chunk; uint64_t at, bytes, hash; } GfxRange;
enum { GFX_PENDING_DISPATCH = 1, GFX_PENDING_LIVE = 2, GFX_PENDING_STIPPLE = 4 };
typedef struct { uint32_t kind, idx, is_rect; GfxPso *pso; } GfxPendOp;
static inline unsigned gfxPendVariant(const GfxPendOp *op) {
  if (op->kind & GFX_PENDING_STIPPLE) return VARIANT_STIPPLE | (op->is_rect || op->pso->rect);
  return op->is_rect && !op->pso->rect;
}
typedef struct { uint32_t op, bytes; uint64_t va, mask, value; ExecCmp cmp; } GfxListWait;
typedef struct { uint32_t op, id; GfxWrote surface; uint32_t barrier; uint8_t uav, stored; } GfxTmOver;   // see tmOver; surface.tex: UINT32_MAX = it is marked already; barrier: 1 = for an aliasing barrier; uav: a barrier for shader stores said it, stored: such a shader ran before
typedef struct { GfxWrote what; uint32_t op; uint8_t uav; uint64_t lo, hi; } GfxDrawn;   // op: the last that wrote it, or a storing one while a barrier has it in that state (uav 1; 2: in it, but the memory is somebody else's). lo, hi: its memory
struct GfxBlob {
  struct GfxBlob *next;
  ExecStream s;
  void *region; size_t bytes, cap; uint64_t hash;
  int is_mmap;
  GfxRange *ranges; uint32_t nranges;
  GfxWrote *written; uint32_t nwritten;    // a texture has several where one area cannot say it
  TexId *activate; uint32_t nactivate;
  TexId *sync_tex; uint32_t nsync_tex;
  uint32_t *tm_use; uint32_t ntm_use;      // XN_TM_USE: used by a command without a descriptor
  uint32_t *tm_into; uint32_t ntm_into;    // tm_id: a copy wrote into it
  uint32_t *tm_act; uint32_t ntm_act;      // tm_id: named by an aliasing barrier
  GfxTmOver *tm_over; uint32_t ntm_over;   // copies into them, or such barriers, over a surface drawn before in this list
  GfxDrawn *drawn; uint32_t ndrawn;        // every area of `written` by itself, with the last op that wrote it
  uint32_t *raw_ops, nraw_ops;             // the ops that gfxRawWriteOf knows
  GfxUavMove *uav_moves; uint32_t nuav_moves;   // levels that go into the UNORDERED_ACCESS state, or leave it
  uint8_t *written_uav; uint32_t stored;            // by written[]: a barrier for shader stores said it; stored: the last op whose shader stores + 1, 0 = none
  uint8_t *written_over;                   // by written[]: the last write to it came before such a copy; NULL = none did
  GfxPendOp *pend_ops; uint32_t npend_ops;
  GfxUsedPso *used_psos; uint32_t nused_psos;
  GfxListWait *waits; uint32_t nwaits;
  GfxVaSpan *va_spans; uint32_t nva_spans;
  uint8_t has_indirect_va;
  int shader_work, uav_image_work;
  GfxConsumer blob_cons;      // active while closed & not yet submitted
};
int gfxRawWriteOf(const ExecStream *s, uint32_t op, TexRawWrite *w);   // what it writes by address; 0: nothing, or not known to the byte
enum { GFX_BLOB_POOL_MAX = 8, GFX_BLOB_POOL_BYTES = 4u << 20 };
typedef struct { void *ptr; size_t cap; } GfxBlobPoolEntry;
typedef struct GfxAlloc {
  GfxObj o;
  uint32_t type;
  struct GfxList *open;
  GfxChunk *chunks;
  GfxBlob *blobs;
  GfxBlobPoolEntry pool[GFX_BLOB_POOL_MAX];
  uint32_t pool_n;
  size_t pool_bytes;
  uint64_t epoch;
  uint32_t inflight;
} GfxAlloc;

#define GFX_VEC(T) struct { T *v; uint32_t n, cap; }
#define GFX_PUSH(vec, ...) do { \
  if ((vec).n == (vec).cap) { uint32_t c_ = (vec).cap ? (vec).cap * 2 : 16; \
    void *p_ = realloc((vec).v, c_ * sizeof *(vec).v); if (!p_) abort(); (vec).v = p_; (vec).cap = c_; } \
  (vec).v[(vec).n++] = (__VA_ARGS__); } while (0)

uint32_t gfxElementBytes(uint32_t dxgi);                 // of a typed buffer view; 0: not a buffer format
// gfx_device.c
void gfxObjInit(GfxObj *, GfxDevice *, GfxKind, const void *vt, void (*destroy)(GfxObj *));
HRESULT gfxObjOut(GfxObj *, REFIID, void **out);          // hand the creation reference to the title
void gfxLifeAdd(GfxObj *);
void gfxLifeDrop(GfxObj *);
void gfxLifeDropLater(GfxDevice *d, GfxObj *o);   // under gfxLock: dropped when it is let go
void gfxLateViewsLocked(GfxDevice *d);             // gfx_desc.c: before a submission is put
void gfxLateOverLocked(GfxDevice *d, uint64_t va, uint64_t bytes);   // these slots are written now, or end
void *gfxAs(const void *p, GfxKind);                       // null unless p is a live object of that kind
HRESULT gfxQI(void *, REFIID, void **);
ULONG gfxAddRef(void *);
ULONG gfxRelease(void *);
HRESULT gfxGetPriv(void *, REFIID, UINT *, void *);
HRESULT gfxSetPriv(void *, REFIID, UINT, const void *);
HRESULT gfxSetPrivIface(void *, REFIID, const void *);
HRESULT gfxSetName(void *, const WCHAR *);
HRESULT gfxGetDevice(void *, REFIID, void **);
#define GFX_VT_CHILD gfxQI, gfxAddRef, gfxRelease, gfxGetPriv, gfxSetPriv, gfxSetPrivIface, gfxSetName, gfxGetDevice
HRESULT gfxRefuse(GfxDevice *, HRESULT, const char *where, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
void gfxFault(GfxDevice *, const char *name, const char *where, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
void gfxFaultRecordOnly(GfxDevice *, const char *where, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void gfxFaultCallbackOnly(GfxDevice *, const char *name, const char *where, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
void gfxReap(GfxDevice *);                                 // call with the lock held
void gfxConsumerRegisterLocked(GfxDevice *, GfxConsumer *, uint64_t seq);
void gfxConsumerUnregisterLocked(GfxDevice *, GfxConsumer *);
void gfxConsumerSyncLocked(GfxDevice *);
void gfxResourceFinishDeferred(GfxResource *);
extern void xn_ra_set_consumer_watermarks(XnRa *ra, uint64_t consumer_seq, uint64_t min_active_seq);
HRESULT gfxVaAlloc(GfxDevice *, uint64_t bytes, uint64_t align, uint32_t rights, uint64_t *va);
HRESULT gfxVaAllocInBand(GfxDevice *, uint64_t bytes, uint64_t align, uint32_t rights, uint64_t lo, uint64_t hi, uint64_t *va);
void gfxVaFree(GfxDevice *, uint64_t va, uint64_t bytes);
void gfxVaFlushDeferredLocked(GfxDevice *);                // call with the lock held
void gfxVaWakeFlusher(GfxDevice *);                        // non-blocking, leaf-mutex-only wakeup (safe from any thread)
int gfxGuestWrite(GfxDevice *, uint64_t va, const void *src, size_t n);
int gfxGuestRead(GfxDevice *, uint64_t va, void *dst, size_t n);
uint64_t gfxHash(const void *, size_t);
void gfxLock(GfxDevice *);
void gfxUnlock(GfxDevice *);

// gfx_desc.c
HRESULT gfxCreateDescHeap(GfxDevice *, const D3D12_DESCRIPTOR_HEAP_DESC *, REFIID, void **);
GfxDHeap *gfxHeapAt(GfxDevice *, uint64_t ptr, uint32_t *index);
GfxSlot *gfxSlotAt(GfxDevice *, uint64_t ptr, GfxDHeap **heap, uint32_t *index);
uint32_t gfxStride(uint32_t heap_type);
void gfxCBV(void *, const D3D12_CONSTANT_BUFFER_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
void gfxSRV(void *, void *, const D3D12_SHADER_RESOURCE_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
void gfxUAV(void *, void *, void *, const D3D12_UNORDERED_ACCESS_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
void gfxRTV(void *, void *, const D3D12_RENDER_TARGET_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
void gfxDSV(void *, void *, const D3D12_DEPTH_STENCIL_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
void gfxSampler(void *, const D3D12_SAMPLER_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
void gfxCopyDescs(void *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, const UINT *, UINT);
void gfxCopyDescsSimple(void *, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, UINT);
void gfxRowsForgetLocked(GfxDevice *, GfxResource *);      // lock held
int gfxBufferWords(uint32_t w[4], uint64_t va, uint32_t stride, uint32_t records, uint32_t dxgi, int raw, uint32_t swizzle);
int gfxDecodeBufUavDesc(const uint32_t w[8], uint64_t res_va, uint64_t res_bytes,
                        uint32_t *dxgi_fmt, uint32_t *raw, uint32_t *stride,
                        uint32_t *res_serial, uint64_t *va, uint64_t *bytes);
HRESULT gfxSampInternRun(GfxDevice *, const uint32_t (*words)[4], uint32_t n, uint32_t *first, const char *where);

// gfx_resource.c
HRESULT gfxCommitted(void *, const D3D12_HEAP_PROPERTIES *, UINT, const D3D12_RESOURCE_DESC *, UINT, const D3D12_CLEAR_VALUE *, REFIID, void **);
HRESULT gfxHeapCreate(void *, const D3D12_HEAP_DESC *, REFIID, void **);
HRESULT gfxPlaced(void *, void *, UINT64, const D3D12_RESOURCE_DESC *, UINT, const D3D12_CLEAR_VALUE *, REFIID, void **);
D3D12_RESOURCE_ALLOCATION_INFO *gfxAllocInfo(void *, D3D12_RESOURCE_ALLOCATION_INFO *, UINT, UINT, const D3D12_RESOURCE_DESC *);
void gfxFootprints(void *, const D3D12_RESOURCE_DESC *, UINT, UINT, UINT64, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *, UINT *, UINT64 *, UINT64 *);
ExecHandle gfxViewOfLocked(GfxResource *, int stencil, uint32_t metal, uint32_t level, uint32_t levels, uint32_t slice, uint32_t slices);
ExecHandle gfxViewOfTypedLocked(GfxResource *, int stencil, uint32_t metal, uint32_t mtl_type, uint32_t level, uint32_t levels, uint32_t slice, uint32_t slices);
uint32_t gfxSubCount(const GfxResource *);
static inline uint32_t gfxMip(uint32_t v, uint32_t l) { return l < 32 && (v >> l) ? v >> l : 1; }
static inline uint32_t gfxLayers(const GfxResource *r) { return r->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : r->desc.DepthOrArraySize; }
// Compute viewed mip bitmask from an SRV desc before syncing/reviving so unviewed
// higher-res mips stay PartState::Cpu. Returns UINT32_MAX for buffers, unknown dims, or full-chain views.
static inline uint32_t gfxSrvMipMaskPre(const GfxResource *r, const D3D12_SHADER_RESOURCE_VIEW_DESC *p) {
  if (!r || r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return UINT32_MAX;
  uint32_t level = 0u, levels = r->desc.MipLevels;
  if (p) {
    switch (p->ViewDimension) {
      case 2: level = p->Texture1D.MostDetailedMip; levels = p->Texture1D.MipLevels; break;
      case 3: level = p->Texture1DArray.MostDetailedMip; levels = p->Texture1DArray.MipLevels; break;
      case 4: level = p->Texture2D.MostDetailedMip; levels = p->Texture2D.MipLevels; break;
      case 5: level = p->Texture2DArray.MostDetailedMip; levels = p->Texture2DArray.MipLevels; break;
      case 6: case 7: level = 0u; levels = 1u; break;
      case 8: level = p->Texture3D.MostDetailedMip; levels = p->Texture3D.MipLevels; break;
      case 9: level = p->TextureCube.MostDetailedMip; levels = p->TextureCube.MipLevels; break;
      case 10: level = p->TextureCubeArray.MostDetailedMip; levels = p->TextureCubeArray.MipLevels; break;
      default: return UINT32_MAX;
    }
  }
  if (level < r->desc.MipLevels && levels == 0xffffffffu) levels = r->desc.MipLevels - level;
  if (levels == 0u || level >= 32u || levels >= 32u || (uint64_t)level + levels > 32u) return UINT32_MAX;
  if (level == 0u && levels >= r->desc.MipLevels) return UINT32_MAX;
  return ((1u << levels) - 1u) << level;
}

// gfx_pso.c
#define GFX_WORKLIST_MAGIC    0x31574E58u // 'XNW1'
#define GFX_WORKLIST_MAX_BLOB (16u << 20)

typedef struct {
  const void *geometry_lib, *pixel_lib, *compute_lib; size_t geometry_bytes, pixel_bytes, compute_bytes;
  uint8_t key[32];
  uint32_t simd, group[3], mesh;
  uint32_t targets; uint32_t format[8], depth_format, samples;
  uint8_t blend[8][8], depth[8], stencil_front[4], stencil_back[4]; uint32_t write_mask[8];
  uint32_t strip_cut;
} ExecPipelineDescV1;

typedef struct {
  uint32_t magic;       // 'XNW1'
  uint32_t kind;        // 0=VS+PS, 1=MS+PS, 2=CS
  uint32_t um, sm;
  uint32_t want_rect;   // 1 a rectangle list, 2 conservative rasterisation (GfxPso.wide)
  uint32_t has_vfetch_map;
  uint8_t  vfetch_slot[32], vfetch_instanced[32];
  uint32_t vfetch_step[32];
  ExecPipelineDescV1 desc;
  uint32_t blob_len[3];
} XnWorkItemHdr;

HRESULT gfxCreateRootSig(void *, UINT, const void *, SIZE_T, REFIID, void **);
HRESULT gfxCreateGfxPso(void *, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *, REFIID, void **);
HRESULT gfxCreateCsPso(void *, const D3D12_COMPUTE_PIPELINE_STATE_DESC *, REFIID, void **);
HRESULT gfxCreatePsoStream(void *, const D3D12_PIPELINE_STATE_STREAM_DESC *, REFIID, void **);
HRESULT gfxCreateCmdSig(void *, const D3D12_COMMAND_SIGNATURE_DESC *, void *, REFIID, void **);
GfxPso *gfxPsoForTargets(GfxPso *base, const uint32_t formats[8]);
HRESULT gfxPsoTryPrewarm(GfxDevice *d, GfxPso *p);
// The rectangle-list form of a pipeline made together with it (gfx_pso.c "Rectangle forms made ahead").
// gfxPsoRectLikely: 1 if p was announced for triangles, has no rectangle form yet, and its vertex shader is one the
// game draws as a rectangle list (learnt from the built list at the start and from this session's rectangle draws).
// gfxPsoTryPrewarmRect: builds that form on a background thread; never blocks a draw (trylock) and leaves nothing
// behind when it fails. 1 built, 0 nothing to do or busy, -1 the build failed (the first real draw tries again).
// gfxBgPsoRectAlso: hands the pipeline to the idle queue for that build; 1 = handed over.
int gfxPsoRectLikely(const GfxPso *p);
int gfxPsoTryPrewarmRect(GfxDevice *d, GfxPso *p);
int gfxBgPsoRectAlso(GfxDevice *d, GfxPso *p);
typedef struct { uint32_t known_vs; uint64_t queued, built, failed; } GfxRectAlsoStats;
extern _Atomic uint64_t g_gfx_rect_also_queued;   // gfxBgPsoRectAlso hand-overs (gfx_cmdlist.c counts, gfx_pso.c owns)
void gfxPsoRectAlsoStats(GfxRectAlsoStats *out);
void gfxPsoRectLog(const char *tag);
void gfxPsoRectVsNoteForTest(uint64_t vs_hash);   // tests: as if a rectangle draw of this vertex shader had been seen
void gfxPsoRectVsResetForTest(void);              // tests: forget every vertex shader (a fresh process)
// [PSO_ANN 1S] (gfx_pso.c): one log line per second in which the game announced pipelines. Tick: once a picture, prints
// a second that is over (one atomic load when there is none). Flush: prints what is open (exit).
void gfxPsoAnnTick(void);
void gfxPsoAnnFlush(void);
// This thread's class for the shader-converter lock (gfx_prio_lock.h GFX_PRIO_*; default urgent) and the PSO
// it is building (NULL: none; must stay pinned until the scope is reset). Workers set it per job and reset it after.
void gfxPsoCompileScope(int prio, const GfxPso *p);
void gfxPsoSpareScope(int on);   // this thread builds versions without native binding: outside the converter lock it takes no place from the others
// The converter lock compileStage takes (exposed for tests): acquire returns the granted effective GFX_PRIO_*.
int gfxPsoConvAcquire(void);
void gfxPsoConvRelease(void);
uint32_t gfxPsoConvWaiters(void);
void gfxPsoConvSetFifoForTest(int fifo);
void gfxPsoConvStatsForTest(GfxPrioLockStats *out);
// The stretch outside the converter lock (gfx_pso.c convOutsideBegin): the limit on translations in it at once (0 = the
// lock is kept), and out[0] times the lock was given up, out[1] most in the stretch at once since the limit was last
// set, out[2] library calls that began while another translation was in its stretch.
void gfxPsoConvOutsideMaxForTest(int max);
void gfxPsoConvOutsideStatsForTest(uint64_t out[3]);
uint32_t gfxStageRouteFlags(ShaderStage stage, uint64_t guest_hash);
uint32_t gfxStageRouteFlagsOpts(ShaderStage stage, uint64_t guest_hash, const ShaderCompileOpts *opt);
// Shader-pack lookup inputs shared by lazy PSO creation and the worklist precompiler (gfx_pso.c).
void gfxPsoSetGuestHashes(ExecPipelineDesc *e, const void *const blob[3], const size_t len[3]);
void gfxPsoSetMscAbis(ExecPipelineDesc *e, int is_compute, const void *const abi[3], const uint32_t abi_bytes[3]);
void gfxStageCacheKeyHex(char out_hex[65], ShaderStage want, const ShaderCompileOpts *opt,
                         const char *toolchain_ver, const void *code, size_t len);

// gfx_queue.c
HRESULT gfxCreateQueue(void *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
// GPU write marks (gfx_queue.c; marks only). Ended: tag-3 rows of ENDED ticket `ended_ticket` (its own
// dirty slot: stamped execTicketArrivalHi; 0 = unknown, stamped now). Stamped: an explicit producer bound (tag 1: the
// arrival read after its SUBMIT put; global-bitset rows: execDrainStampCommitted; 0 = now).
void gfxMarkGpuWroteEnded(GfxDevice *d, const GfxWrote *w, uint8_t tag, uint64_t ended_ticket);
void gfxMarkGpuWroteStamped(GfxDevice *d, const GfxWrote *w, uint8_t tag, uint64_t stamp);
// Writes into a texture of several levels or slices that count for all of them, because nobody says which one is written.
enum { GFX_WHOLE_BARRIER, GFX_WHOLE_ROW, GFX_WHOLE_SCALE, GFX_WHOLE_KINDS };
extern _Atomic uint64_t gfx_whole_marks[GFX_WHOLE_KINDS];
extern _Atomic uint64_t gfx_notes[GFX_NOTES];
static inline void gfxNote(uint32_t what) { if (gfxNotesOn()) atomic_fetch_add_explicit(&gfx_notes[what], 1, memory_order_relaxed); }
// Drain deferred raw-export Gpu->Both commits on GPU ticket completion / device teardown.
void gfxDrainRawCommits(GfxDevice *d, uint64_t ticket, int failed);
void gfxFreeRawCommits(GfxDevice *d);

// gfx_fence.c
HRESULT gfxCreateFence(void *, UINT64, UINT, REFIID, void **);
void gfxFenceMark(GfxFence *, uint64_t value);
uint64_t gfxFenceValue(const GfxCell *);
HRESULT gfxMultiFence(void *, void *const *, const UINT64 *, UINT, UINT, HANDLE);

// gfx_cmdlist.c
HRESULT gfxCreateAlloc(void *, UINT, REFIID, void **);
HRESULT gfxCreateList(void *, UINT, UINT, void *, void *, REFIID, void **);
GfxBlob *gfxListBlob(void *list, uint32_t queue_type, const char *where, GfxAlloc **); // validated, or null after faulting
GfxBlob *gfxListBlobPeek(void *list, uint32_t queue_type); // non-faulting peek under gfxLock(d) for pre-submit PSO gate
HRESULT gfxListCopyAS(void *list, uint64_t dst_va, uint64_t src_va, uint32_t mode);
void gfxBgPsoPrewarm(GfxDevice *d, GfxPso *p);
int gfxBgPsoAhead(GfxDevice *d, GfxPso *p);   // the same queue without the hint's marks; 1 = handed over
void gfxBgPsoDeferComputePrewarm(GfxDevice *d, GfxPso *p);
// g_pw_gfx_mode: a graphics PSO declared before (boot = 1) or at/after 3D frame 90 that nothing
// else prewarms goes to the silent idle queue when the mode wants it (gfxBgPsoGfxPrewarmWanted).
int gfxBgPsoGfxPrewarmWanted(int boot);
// strict = statically strict PSO (gfxPsoStrictReason != GFX_STRICT_QUERY): with
// g_pw_strict_on (1) it is handed also at boot, at the head of the idle queue, under
// PW_STRICT_MAX_DEFAULT (8192), and an idle worker pops it while demand compiles run.
void gfxBgPsoDeferGfxPrewarm(GfxDevice *d, GfxPso *p, int boot, int strict);
void gfxBgPsoGfxPrewarmConfigForTest(int mode, uint32_t max);   // test hook (max 0: keep)
void gfxBgPsoStrictPrewarmConfigForTest(int on, uint32_t max);  // test hook (max 0: keep)
void gfxPwPauseForTest(int pause);                              // test hook: utility workers stop popping
// Test hook: a utility queue from its head (which 0: live, 1: speculative, 2: idle); returns the count.
uint32_t gfxPwQueueSnapshotForTest(int which, GfxPso **pso, unsigned *variant, uint32_t max);
extern _Atomic uint64_t g_gfx_strict_pw_queued, g_gfx_strict_pw_warmed;   // strict idle items handed / warmed
void gfxBgPsoIdleTick(void);
// Idle boot-CS prewarm totals (queued: handed to the idle path; overflowed: parked past the queue's capacity;
// refilled: moved from overflow into the queue; deduped: skipped, same work key already handed over; dropped: lost to
// the overflow bound or OOM, logged; warmed: compiled by an idle worker) and live depth (queue + overflow).
// gfx_*: graphics PSOs on the same queue (gfx_mode 0/1/2): handed over
// (queued; boot: of those, declared before 3D frame 90), refused by the unique-key cap, skipped by a worker because
// the guest had released every reference, and compiled by an idle worker (warmed). The totals above include them.
typedef struct {
  uint64_t queued, overflowed, refilled, deduped, dropped, warmed;
  uint64_t gfx_queued, gfx_boot, gfx_capped, gfx_released, gfx_warmed;
  uint32_t depth, gfx_mode;
  uint64_t mem_pauses;   // times memory pressure paused idle work
  uint32_t mem_paused;   // warning or critical pressure
  uint32_t mem_strict_paused;   // critical pressure
  // Strict-first prewarm: switch, cap, handed (queued), compiled by an idle worker (warmed), refused by the cap
  // (capped), still queued or parked (depth).
  uint32_t strict_on, strict_max, strict_depth;
  uint64_t strict_queued, strict_warmed, strict_capped;
} GfxIdleCsStats;
void gfxBgPsoIdleCsStats(GfxIdleCsStats *out);
// Test hook: the idle queue's capacity (0: keep; capped at the ring size).
// It also lifts a gfxPsoIdleCsHalt (exit-only in the app) and wakes the workers.
void gfxBgPsoIdleCsConfigForTest(uint32_t cap);
int  gfxBgPsoPromote(GfxDevice *d, GfxPso *p, int is_rect, int to_front, uint64_t deadline_ns);
// Mark a still-needed variant urgent (bg_urgent / bg_rect_urgent, the converter-lock boost of gfx_pso.c
// convBoost) without queuing a job: a strict wait's PSO that a utility / prewarm worker is already compiling.
// Also boosts any in-flight utility worker compiling `p` to QOS_CLASS_USER_INTERACTIVE via QoS override.
void gfxBgPsoMarkUrgent(GfxPso *p, int is_rect);
void gfxBgPsoBoostUtility(const GfxPso *p);
// Faults that only tests switch on (test_pso_gate, test_pso_conv_prio).
// LDS: rasterOnly rejects LDS atomics; PROMOTE: gfxBgPsoPromote returns before marking a
// compiling PSO urgent; CLASS: loadClassPipelines runs inside buildVariant (lz->mu held, before publication);
// STRICT_PAUSE: warn pressure pauses strict-first idle items. 0 in production.
enum { GFX_R8668B_LEGACY_LDS = 1u, GFX_R8668B_LEGACY_PROMOTE = 2u, GFX_R8668B_LEGACY_CLASS = 4u,
       GFX_R8668B_LEGACY_STRICT_PAUSE = 8u };
extern _Atomic uint32_t g_gfx_r8668b_legacy;
void gfxR8668bLegacyForTest(uint32_t mask);
// Test hook, called once per successful base build at the class-pipeline point (pending: a .classes load
// would run). Production: NULL. Lets a test prove the waiters were released and lz->mu is free at that point.
typedef void (*GfxPsoClassHookFn)(GfxDevice *d, GfxPso *p, int is_rect, int pending);
void gfxPsoClassHookForTest(GfxPsoClassHookFn fn);
uint64_t gfxPsoClassDeferredForTest(void);
uint64_t gfxPsoClassDrainedForTest(void);
void gfxPsoDrainDeferredClasses(GfxDevice *d);
void gfxBgPsoClassWake(GfxDevice *d);   // a utility worker with nothing else to do calls it (gfx_cmdlist.c)
void gfxPsoJobQueued(GfxDevice *d);
void gfxPsoJobFinished(GfxDevice *d, int completed);
// The idle boot-CS prewarm's job count (silent in the HUD). Every gfxPsoIdleJobQueued is matched by exactly
// one gfxPsoIdleJobFinished (worker completion or gfxBgPsoStop drop).
void gfxPsoIdleJobQueued(GfxDevice *d);
void gfxPsoIdleJobFinished(GfxDevice *d, int completed);
void gfxBgPsoStop(GfxDevice *d);
static inline int gfxSharedLinearOn(const GfxDevice *d) { return d->shared_linear; }
#endif
