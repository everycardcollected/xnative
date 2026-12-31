// Read-only observers of what the executor encodes. Pure C11, no Metal types, no getenv. All callbacks get immutable views and MUST NOT alter pass
// boundaries, barriers, queue routing, load/store actions, or shader/descriptor selection. Diagnostics that change the encoded work (pass_dump,
// capture, GPU crumbs, PASS_PROF_VM, `--pass-prof barrier|pipe`) are not observers. Hub capacity, admission and emit functions live in
// src/exec/xn_observer_hub.h.
//
// ABI rules: every struct begins with `uint32_t struct_size`. Producers zero-fill all bytes up to `struct_size`; consumers read only fields within
// it. Enum/flag fields have fixed-width integers and grow only at the end; consumers must ignore unknown pass kinds and flags, the hub rejects
// unknown capability/flag bits. `pass_times` is indexed only through `xnObsPassTimeAt()` using `pass_time_stride`.
//
// Threads and lifetime:
// - `execObserverHub(e)` returns a borrowed pointer valid only while `e` is alive; external callers must be excluded before `execDestroy(e)`.
// - xnObserverHubActive() is a hint. Each ticket records its observers and their capabilities when it begins.
// - Every admitted `ticket_begin` gets EXACTLY ONE `ticket_completed` (on GPU completion, or on abort with `XN_OBS_DONE_FAILED |
// XN_OBS_DONE_ABORTED`). `pass_begin` may lack a matching `pass_end` only on aborted tickets.
// - All callbacks run outside the hub, executor (`e->lock`), pool, and profiler locks.
// - `ticket_begin`, `pass_begin`, `pass_end` and `ticket_end` run serialized on the encode thread for a given ticket and MUST NOT call blocking
// `Exec` functions (`execDrain`, `execWaitIdle*`).
// - `ticket_completed` runs on Metal completion threads (concurrently and out of order across tickets), or on the encode/abort thread when
// `XN_OBS_DONE_ABORTED` is set, and MUST NOT block or re-enter `Exec`.
// - `xnObserverHubRemove()` / `execDestroy()` block, so call them only from threads the executor does not depend on: never under `e->lock`, never
// from an `on_commit` hook, never from an observer callback (`Remove` checks this per thread and returns `-EDEADLK` before changing anything).
// - `xnObserverHubRemove()` excludes future tickets and waits until all callbacks and all admitted tickets, up to their `ticket_completed`, are
// through.
#ifndef XNATIVE_XN_OBSERVER_H
#define XNATIVE_XN_OBSERVER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  XN_OBSERVER_ABI_VERSION = 1u,
};

// Forward declarations, so that no other header is needed.
struct Exec;
typedef struct XnPlan XnPlan;
typedef struct XnObserverHub XnObserverHub;

// Opaque 56-bit generation-tagged observer registration ID (0 = invalid).
typedef uint64_t XnObserverId;

// Capability bits (XnObserver.caps; unknown bits rejected with -EINVAL).
enum {
  // Read-only metadata (default). Never alters what is encoded.
  XN_OBS_CAP_PASSIVE    = 0u,
  // Counter-heap timestamps at existing pass boundaries only, from slots reserved without blocking: with none left a timestamp is dropped, and no
  // encoder is split for it.
  XN_OBS_CAP_TIMESTAMPS = 1u << 0,
  XN_OBS_CAP_KNOWN_MASK = XN_OBS_CAP_TIMESTAMPS,
};

// Pass kinds (XnObsPassBegin.kind / XnObsPassEnd.kind; consumers MUST ignore unknown kinds).
enum {
  XN_OBS_PASS_KIND_RENDER  = 0u,
  XN_OBS_PASS_KIND_CLEAR   = 1u,
  XN_OBS_PASS_KIND_COMPUTE = 2u,
  XN_OBS_PASS_KIND_JOBS    = 3u,
  XN_OBS_PASS_KIND_BLIT    = 4u,
  XN_OBS_PASS_KIND_CLAMP   = 5u,
  XN_OBS_PASS_KIND_RT      = 6u,
  XN_OBS_PASS_KIND_MFX     = 7u,
  XN_OBS_PASS_KIND_PRESENT = 8u,
  XN_OBS_PASS_KIND_OTHER   = 9u,
};

// Ticket flags (XnObsTicketBegin.flags / XnObsTicketEnd.flags).
enum {
  XN_OBS_TICKET_TIMED         = 1u << 0, // backend EXEC_TIMES timing active on this ticket
  XN_OBS_TICKET_MAX_BARRIERS  = 1u << 1, // --max-barriers plan option active
  XN_OBS_TICKET_SERIAL_ONLY   = 1u << 2, // serial-only execution mode active
  XN_OBS_TICKET_HAS_PLAN      = 1u << 3, // `plan` pointer is non-NULL
  XN_OBS_TICKET_HAS_PLAN_HASH = 1u << 4, // `plan_hash` & `plan_hash_version` are valid (ticket_end)
  XN_OBS_TICKET_TS_OVERFLOW   = 1u << 5, // >=1 pass timestamp dropped on reserved-slot exhaustion
  XN_OBS_TICKET_ENCODE_OOM    = 1u << 6, // >=1 pass metadata record dropped at encode time due to OOM/cap
};

// Pass flags (XnObsPassBegin.flags / XnObsPassEnd.flags).
enum {
  XN_OBS_PASS_HAS_SOURCE        = 1u << 0, // queue / submission / first_op identify opening guest source
  XN_OBS_PASS_BACKEND_GENERATED = 1u << 1, // internal maintenance/blit/clear/present (no guest owner)
  XN_OBS_PASS_MESH              = 1u << 2, // mesh shader pass
  XN_OBS_PASS_HAS_DSV           = 1u << 3, // depth/stencil attachment bound
  XN_OBS_PASS_HAS_RT            = 1u << 4, // hardware ray-tracing work present
  XN_OBS_PASS_MIXED_KINDS       = 1u << 5, // pass_end: multiple op kinds in pass (see kind_mask)
  XN_OBS_PASS_PIPES_SATURATED   = 1u << 6, // pass_end: distinct pipelines exceeded backend tracking cap
  XN_OBS_PASS_BAR_PRE           = 1u << 7, // pass_end: encoder-level hardware barrier preceded pass work
  XN_OBS_PASS_TS_DROPPED        = 1u << 8, // pass_end: timestamp sample dropped due to pool exhaustion
  XN_OBS_PASS_MULTI_SUBMISSION  = 1u << 9, // pass_end: pass merged ops from >1 guest submission; do NOT decode [first_op, first_op+op_count) as contiguous in one stream
  XN_OBS_PASS_HAS_PLAN          = 1u << 10, // `plan` pointer is non-NULL
};

// Completion and timestamp flags (XnObsPassTime.flags and XnObsTicketDone.flags).
enum {
  XN_OBS_TIME_VALID       = 1u << 0, // start_s / end_s / gpu_ns are valid
  XN_OBS_TIME_DROPPED     = 1u << 1, // timestamp sample was dropped on pool exhaustion
  XN_OBS_TIME_DOMAIN_HOST = 1u << 2, // if set: start_s/end_s anchored to host CFTimeInterval; if clear (default): device GPU counter seconds (counter_ticks / gpu_hz)
};
enum {
  XN_OBS_DONE_FAILED         = 1u << 0, // ticket failed on GPU or aborted (error_text may be non-NULL)
  XN_OBS_DONE_GPU_SPAN_VALID = 1u << 1, // gpu_start_s / gpu_end_s are valid (MTL4CommitFeedback host seconds)
  XN_OBS_DONE_HAS_FAULT      = 1u << 2, // fault_count > 0 (GPU status word s[0]; may coexist with !FAILED)
  XN_OBS_DONE_TS_OVERFLOW    = 1u << 3, // >=1 pass timestamp dropped on reserved-slot exhaustion
  XN_OBS_DONE_ENCODE_OOM     = 1u << 4, // >=1 pass metadata record dropped at encode time due to OOM/cap
  XN_OBS_DONE_ABORTED        = 1u << 5, // ticket aborted before GPU completion (always paired with FAILED; may run on encode/abort thread)
  XN_OBS_DONE_COMPLETE_OOM   = 1u << 6, // pass_times array omitted at completion time due to OOM
};

// Views passed to the callbacks. All pointers are valid ONLY during the callback.

// Delivered to `ticket_begin` before any passes are encoded in this ticket.
// Note: a ticket may pack multiple guest (queue, submission) pairs (TicketBatch);
// opening source attribution lives on `XnObsPassBegin` / `XnObsPassEnd`.
// `frame_3d` is a cumulative monotonic 3D frame counter (0 before first 3D frame; never resets to 0).
typedef struct {
  uint32_t struct_size;
  uint32_t flags;             // XN_OBS_TICKET_*
  uint64_t ticket;            // monotonic executor ticket ID
  uint64_t frame_3d;          // cumulative monotonic 3D frame counter
  uint32_t hw_queue;          // physical Metal hardware queue index
  uint32_t active_caps;       // snapshotted union of admitted observer caps for this ticket
  const XnPlan *plan;         // callback-scoped plan (NULL if !(flags & XN_OBS_TICKET_HAS_PLAN))
  uint64_t reserved[2];
} XnObsTicketBegin;

// Delivered to `pass_begin` when an encoder/pass opens (opening identity fields only).
typedef struct {
  uint32_t struct_size;
  uint32_t flags;             // XN_OBS_PASS_*
  uint64_t ticket;
  uint64_t submission;        // opening guest submission (0 if !(flags & XN_OBS_PASS_HAS_SOURCE))
  uint32_t queue;             // opening logical queue (UINT32_MAX if !(flags & XN_OBS_PASS_HAS_SOURCE))
  uint32_t pass_index;        // 0-based monotonic pass/encoder index within ticket
  uint32_t kind;              // opening XN_OBS_PASS_KIND_* (consumers MUST ignore unknown values)
  uint32_t first_op;          // opening stream op index (UINT32_MAX if !(flags & XN_OBS_PASS_HAS_SOURCE))
  uint32_t width;             // render/scale target width (0 if none)
  uint32_t height;            // render/scale target height (0 if none)
  uint32_t rt_count;          // bound color attachment count (0..8)
  uint32_t ds_fmt;            // MTLPixelFormat of depth attachment (or stencil if depth absent; 0 if none)
  uint32_t rt_fmt[4];         // MTLPixelFormat of first 4 bound color slots in ascending order across holes (0 if unused)
  const XnPlan *plan;         // callback-scoped plan (NULL if !(flags & XN_OBS_PASS_HAS_PLAN))
  uint64_t reserved[2];
} XnObsPassBegin;

// Delivered to `pass_end` once an encoder/pass closes (all finalized counts & metadata).
typedef struct {
  uint32_t struct_size;
  uint32_t flags;             // XN_OBS_PASS_*
  uint64_t ticket;
  uint64_t submission;        // opening guest submission (0 if !(flags & XN_OBS_PASS_HAS_SOURCE))
  uint32_t queue;             // opening logical queue (UINT32_MAX if !(flags & XN_OBS_PASS_HAS_SOURCE))
  uint32_t pass_index;        // matches XnObsPassBegin.pass_index
  uint32_t kind;              // finalized primary XN_OBS_PASS_KIND_* after pass promotion
  uint32_t kind_mask;         // bitmask of (1u << k) for op kinds k < 32 observed in pass
  uint32_t first_op;          // opening stream op index (UINT32_MAX if !HAS_SOURCE; non-contiguous if MULTI_SUBMISSION)
  uint32_t op_count;          // total ops covered by this pass
  uint32_t pipeline;          // primary/last ExecHandle pipeline (0 if none)
  uint32_t pipe_key32;        // primary 32-bit shader key hash (0 if none)
  uint32_t alt_pipe_key32;    // alternate/runner-up distinct shader key hash in pass (0 if <=1 distinct pipeline)
  uint32_t distinct_pipes;    // distinct non-zero pipelines tracked up to backend cap (see PIPES_SATURATED)
  uint32_t draws_or_disps;    // total draws/dispatches/ops (maps to PASS_PROF_TOP calls/disps)
  uint32_t indirect_count;    // indirect draw/dispatch count
  uint32_t barriers;          // hardware barriers emitted inside pass
  uint32_t width;
  uint32_t height;
  uint32_t rt_count;
  uint32_t rt_fmt[4];         // MTLPixelFormat of first 4 bound color slots in ascending order (0 if unused)
  uint32_t ds_fmt;            // MTLPixelFormat of depth attachment (or stencil if depth absent; 0 if none)
  uint32_t pipe_max_tg;       // pipeline maxTotalThreadsPerThreadgroup (0 if unavailable)
  uint32_t pipe_tg_mem_bytes; // pipeline static threadgroup memory bytes (0 if unavailable)
  uint32_t _pad0;
  uint64_t tg_total;          // total threadgroups dispatched (compute/mesh)
  uint32_t max_grid[3];       // max dispatch grid (x, y, z)
  uint32_t _pad1;
  uint64_t start_ts_index;    // counter-heap start index (UINT64_MAX if untimed/dropped)
  uint64_t end_ts_index;      // counter-heap end index (UINT64_MAX if untimed/dropped)
  const XnPlan *plan;         // callback-scoped plan (NULL if !(flags & XN_OBS_PASS_HAS_PLAN))
  uint64_t reserved[2];
} XnObsPassEnd;

// Delivered to `ticket_end` after the final encoder/deferred clear closes and BEFORE commit.
typedef struct {
  uint32_t struct_size;
  uint32_t flags;             // XN_OBS_TICKET_*
  uint64_t ticket;
  uint64_t frame_3d;
  uint32_t hw_queue;
  uint32_t nops;              // total ops encoded in this ticket
  uint32_t npasses;           // total passes/encoders closed in this ticket
  uint32_t plan_hash_version; // digest schema version (0 if !(flags & XN_OBS_TICKET_HAS_PLAN_HASH))
  uint64_t plan_hash;         // deterministic 64-bit plan digest (valid iff HAS_PLAN_HASH; 0 is a valid hash)
  uint32_t dropped_ts_passes; // passes whose timestamps were dropped on reserved-slot exhaustion
  uint32_t dropped_passes;    // pass metadata records dropped at encode time due to OOM/cap
  const XnPlan *plan;         // callback-scoped plan (NULL if !(flags & XN_OBS_TICKET_HAS_PLAN))
  uint64_t reserved[2];
} XnObsTicketEnd;

// Resolved per-pass GPU interval; index only via xnObsPassTimeAt(). Clock domain:
// - !(flags & XN_OBS_TIME_DOMAIN_HOST) (default): `start_s` and `end_s` are in the device's GPU counter timeline (`counter_ticks /
// device_timestamp_hz`), shared across all passes and queues of the same Metal device. Do NOT mix them with the host seconds of `MTL4CommitFeedback`.
// - (flags & XN_OBS_TIME_DOMAIN_HOST): `start_s` and `end_s` are host `CFTimeInterval` seconds.
// - `gpu_ns` is `(end_ticks - start_ticks) * 1e9 / gpu_hz` (`UINT64_MAX` if !VALID).
typedef struct {
  uint32_t struct_size;
  uint32_t pass_index;        // matches XnObsPassEnd.pass_index
  uint32_t flags;             // XN_OBS_TIME_*
  uint32_t _pad0;
  double   start_s;           // pass start seconds in documented domain (0.0 if !(flags & XN_OBS_TIME_VALID))
  double   end_s;             // pass end seconds (>= start_s when VALID)
  uint64_t gpu_ns;            // pass GPU duration in ns (UINT64_MAX if !(flags & XN_OBS_TIME_VALID))
} XnObsPassTime;

#define XN_OBS_PASS_TIME_V1_SIZE (offsetof(XnObsPassTime, gpu_ns) + sizeof(uint64_t))

// Delivered to `ticket_completed` on GPU completion (or encode/abort thread when XN_OBS_DONE_ABORTED).
// All pointers (`error_text`, `pass_times`) are valid ONLY for the duration of the callback!
typedef struct {
  uint32_t struct_size;
  uint32_t flags;             // XN_OBS_DONE_*
  uint64_t ticket;
  uint64_t frame_3d;
  uint32_t hw_queue;
  uint32_t npasses;           // total passes encoded before commit (or before abort)
  uint32_t fault_count;       // GPU status word s[0]: clamped over-limit indirect record count (0 if none; may coexist with !FAILED)
  uint32_t fault_op;          // GPU status word s[1]: min stream-local op index across ticket (UINT32_MAX if none; not chronological across batches)
  uint32_t dropped_ts_passes; // passes whose timestamps were dropped on reserved-slot exhaustion
  uint32_t dropped_passes;    // pass metadata records dropped at encode time due to OOM/cap
  uint32_t pass_time_stride;  // byte stride between `pass_times` elements (0 if npass_times == 0; else >= XN_OBS_PASS_TIME_V1_SIZE and 8-byte aligned)
  uint32_t npass_times;       // number of elements in `pass_times` (0 on empty, abort, or COMPLETE_OOM)
  double   gpu_start_s;       // ticket MTL4CommitFeedback GPUStartTime in host CFTimeInterval seconds (0.0 if !GPU_SPAN_VALID)
  double   gpu_end_s;         // ticket MTL4CommitFeedback GPUEndTime in host CFTimeInterval seconds (0.0 if !GPU_SPAN_VALID)
  double   wall_ms;           // CLOCK_UPTIME_RAW ms from commit-prep submit_ns (after endCommandBuffer) to completion handler (0.0 on abort)
  const char *error_text;     // NULL if !(flags & XN_OBS_DONE_FAILED) or no text; callback-scoped lifetime
  const void *pass_times;     // NULL if npass_times == 0; 8-byte aligned; index ONLY via xnObsPassTimeAt()
  uint64_t reserved[2];
} XnObsTicketDone;

// Type-safe strided accessor for `XnObsTicketDone.pass_times`. Returns NULL if out-of-range or malformed.
static inline const XnObsPassTime *xnObsPassTimeAt(const XnObsTicketDone *d, uint32_t index) {
  if (!d || d->struct_size < offsetof(XnObsTicketDone, pass_times) + sizeof(d->pass_times)) return NULL;
  if (!d->pass_times || index >= d->npass_times) return NULL;
  if (d->pass_time_stride < XN_OBS_PASS_TIME_V1_SIZE || (d->pass_time_stride & 7u) != 0u) return NULL;
  if (((uintptr_t)d->pass_times & 7u) != 0u) return NULL;
  const XnObsPassTime *pt = (const XnObsPassTime *)((const uint8_t *)d->pass_times + (size_t)index * (size_t)d->pass_time_stride);
  if (pt->struct_size < XN_OBS_PASS_TIME_V1_SIZE || pt->struct_size > d->pass_time_stride) return NULL;
  return pt;
}

// An observer. Callers MUST set `struct_size = sizeof(XnObserver)` and `abi_version = XN_OBSERVER_ABI_VERSION`. Any callback pointer may be NULL. The
// hub copies the struct and the name in `xnObserverHubAdd()`.
typedef struct {
  uint32_t struct_size;
  uint32_t abi_version;
  uint32_t caps;              // bitmask of XN_OBS_CAP_* (unknown bits rejected with -EINVAL)
  uint32_t flags;             // reserved (must be 0 in ABI v1; non-zero rejected with -EINVAL)
  const char *name;           // required non-empty unique diagnostic name (copied by hub)
  void *ctx;
  void (*ticket_begin)(void *ctx, const XnObsTicketBegin *b);
  void (*pass_begin)(void *ctx, const XnObsPassBegin *p);
  void (*pass_end)(void *ctx, const XnObsPassEnd *p);
  void (*ticket_end)(void *ctx, const XnObsTicketEnd *e);
  void (*ticket_completed)(void *ctx, const XnObsTicketDone *d);
} XnObserver;

// Minimum valid `XnObserver.struct_size` for ABI v1 (all fields through `ticket_completed`).
#define XN_OBSERVER_V1_SIZE (offsetof(XnObserver, ticket_completed) + sizeof(void (*)(void *, const XnObsTicketDone *)))

// Borrowed hub accessor. Valid only while `e` is live; the caller must exclude external access before `execDestroy(e)`.
XnObserverHub *execObserverHub(struct Exec *e);

// `Active` is non-zero whenever >=1 observer is registered (even when all are XN_OBS_CAP_PASSIVE == 0).
// Authoritative admission always re-checks under the hub lock at ticket begin.
uint32_t xnObserverHubActive(const XnObserverHub *hub);

// Register an observer. Copies `min(obs->struct_size, sizeof(XnObserver))` bytes (zero-filling
// any newer tail for older shorter callers) and takes an owned copy of `obs->name`.
// Validation rules:
//   - `obs->struct_size >= XN_OBSERVER_V1_SIZE`, `obs->abi_version == XN_OBSERVER_ABI_VERSION`,
//     `obs->flags == 0`, `(obs->caps & ~XN_OBS_CAP_KNOWN_MASK) == 0`, `obs->name != NULL && *obs->name`.
//   - If `obs->struct_size > sizeof(XnObserver)`, all trailing bytes `[sizeof(XnObserver)..struct_size)`
//     MUST be zero (else `-EINVAL`).
// Returns non-zero XnObserverId on success, or 0 on error (writing negative errno to *out_err if non-NULL:
//   -EINVAL, -EEXIST, -ENOSPC, -ENOMEM, -ESHUTDOWN).
// MUST NOT be called under e->lock.
XnObserverId xnObserverHubAdd(XnObserverHub *hub, const XnObserver *obs, int *out_err);

// Unregister an observer and synchronously drain all in-flight callbacks AND outstanding admitted
// tickets (including async completion window). Concurrent external removers of the same retiring
// generation join the drain. Returns:
//   0          on clean removal and drain,
//  -EINVAL     if hub == NULL or id == 0,
//  -EDEADLK    if called synchronously from ANY observer callback (checked BEFORE any mutation!),
//  -ENOENT     if id is unknown or stale generation,
//  -ESHUTDOWN  if hub is shut down and slot is already gone.
// MUST NOT be called under e->lock or from an executor-blocking hook (e.g. `on_commit`).
int xnObserverHubRemove(XnObserverHub *hub, XnObserverId id);

#ifdef __cplusplus
}
#endif

#endif
