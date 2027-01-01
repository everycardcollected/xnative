// Console texture layouts, swizzle math, and the state machine that keeps guest memory and its Metal twin equal. No Metal; gives out GpuConvertJob
// structs (gpu_abi.h) that exec runs.
#ifndef XNATIVE_TEX_H
#define XNATIVE_TEX_H

#include <stddef.h>
#include <stdint.h>
#include "gpu_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Mem Mem;
typedef struct Tex Tex;
typedef uint32_t TexId;
typedef GpuConvertJob TexJob;
// True only when the conversion equation proves the two write sets disjoint.
int texSeparateVolumeSlices(const TexJob *a, const TexJob *b);

typedef enum { TEX_OK, TEX_REFUSED, TEX_E_DESC, TEX_E_FULL } TexErr;

typedef struct {
  uint32_t metal;
  uint32_t metal_uint;
  uint32_t metal_stencil;
  uint8_t bytes, block_w, block_h, channels;
  uint8_t depth, stencil, planes, compressed;
} TexFormat;

// DXGI 115 uses two-byte ABGR4 transfers. Swizzled views only fix reads,
// so an attachment needs RGBA8 storage. Never widen the guest layout.
static inline uint32_t texMetalBacking(uint32_t metal, int render_target) {
  return render_target && metal == 42u ? 70u : metal;
}

TexErr texFormat(uint32_t title_format, TexFormat *out, char why[96]);
TexErr texClearBits(uint32_t title_format, const uint32_t value[4], uint32_t words[4], char why[96]);
TexErr texClearWords(uint32_t title_format, const uint32_t value[4], uint32_t words[4], char why[96]);

typedef struct {
  uint32_t format;
  uint32_t dimension;
  uint32_t width, height, depth, levels, slices, samples;
  uint32_t mode;
  uint32_t flags;
} TexDesc;

enum { TEX_MAX_SUB = 16 * 1024 };
#define TEX_MODE_NONE 0xffffffffu

typedef struct {
  uint64_t offset, bytes, span_offset, span_bytes;
  uint32_t width, height, depth, row_pitch, in_tail;
} TexSub;

typedef struct {
  uint64_t bytes, align;
  uint32_t nsub;
  uint32_t plane_count;
  uint64_t plane_offset[2];
  uint32_t block_bytes, tail_level;
  uint32_t mode;
} TexLayout;

TexErr texLayout(const TexDesc *, TexLayout *out, char why[96]);
TexErr texSub(const TexDesc *, const TexLayout *, uint32_t plane, uint32_t sub, TexSub *out);
uint64_t texTexel(const TexDesc *, const TexLayout *, uint32_t plane, uint32_t sub, uint32_t x, uint32_t y, uint32_t z);
TexErr texTile(const TexDesc *, const TexLayout *, uint32_t plane, uint32_t sub, const void *linear, size_t row_bytes, void *title_bytes);
TexErr texUntile(const TexDesc *, const TexLayout *, uint32_t plane, uint32_t sub, const void *title_bytes, void *linear, size_t row_bytes);

// Can this guest surface be the bytes of a buffer-backed linear Metal 2D texture (newTextureWithDescriptor:offset:bytesPerRow:)? Pure layout rules,
// no memory placement (memCheckLinearBinding). Accepts only: native 2D (dimension 1 is refused even when it looks like Wx1), 1 level, 1 slice, depth
// 1, 1 sample, resolved tile mode 0 (linear: eq 255), one plane and no metadata, an ordinary colour format (no block compression, depth, stencil or a
// format whose renderable backing differs: texMetalBacking), row_pitch >= width * bytes, row_pitch % min_align == 0 and va % min_align == 0
// (min_align: the device's minimumLinearTextureAlignmentForPixelFormat, a power of two). On a computed layout *out_pitch = row pitch and *out_bytes =
// row_pitch * height (the footprint Metal may touch: offset + bytesPerRow * height must stay inside the buffer; == the guest layout's bytes for mode
// 0). Returns 1 eligible (*reason_out TEX_LIN_OK), else 0 and TEX_LIN_REJ_* (checked in the enum's order).
enum {
  TEX_LIN_OK = 0, TEX_LIN_REJ_DESC = 1, TEX_LIN_REJ_DIM = 2, TEX_LIN_REJ_MIPS = 3, TEX_LIN_REJ_SLICES = 4,
  TEX_LIN_REJ_SAMPLES = 5, TEX_LIN_REJ_MODE = 6, TEX_LIN_REJ_FORMAT = 7, TEX_LIN_REJ_LAYOUT = 8, TEX_LIN_REJ_PITCH = 9,
  TEX_LIN_REJ_ALIGN = 10, TEX_LIN_REJ_PITCH_ALIGN = 11, TEX_LIN_REJ_VA_ALIGN = 12, TEX_LIN_REJ_COUNT = 13
};
const char *texLinReasonName(uint32_t reason);
// 1 when title_format is an ordinary colour format a linear texture may have (*metal_out: its Metal pixel format).
int texLinFormatOk(uint32_t title_format, uint32_t *metal_out);
int texLinearElig(const TexDesc *d, const TexLayout *l, uint64_t va, uint32_t min_align, uint64_t *out_pitch,
                  uint64_t *out_bytes, uint32_t *reason_out);
// Counters for XNATIVE_RB_DIAG=1 (off: one predicted branch per readback). Every fault readback records EVERY storage it covers: layout verdict,
// memCheckLinearBinding verdict and placement, own-bytes vs neighbour access. texLinEligReport prints [LIN_ELIG_SUM] (calls and ms by category) and
// one [LIN_ELIG_VA] line per distinct surface, once. Alignments: texLinEligSetAlign(metal, align) from the device (unset: 256 assumed and counted as
// align_assumed).
int texLinEligOn(void);
void texLinEligSetAlign(uint32_t metal_format, uint32_t align);
uint32_t texLinEligAlign(uint32_t metal_format);   // 0: unknown
void texLinEligReport(const char *why);
// The placement probe the telemetry asks (xnative_run: memCheckLinearBinding): returns MEM_LIN_* and the placement.
// Unset: every storage is reported mem=unprobed.
typedef uint32_t (*TexLinProbeFn)(void *ctx, uint64_t va, uint64_t length, uint32_t *extent, uint32_t *first_page,
                                  uint32_t *page_count, uint64_t *offset);
void texLinEligSetProbe(TexLinProbeFn fn, void *ctx);

const char *texKernelSource(void);
enum { TEX_KERNELS = 5 };

Tex *texCreate(Mem *);
void *texRa(Tex *);
// The convert jobs of twin `id` over the guest range [lo_va, hi_va) clipped to the twin (to_title: twin -> guest).
// Returns the job count; writes the first min(count, max) to out. Changes no coherence state.
uint32_t texJobsRange(Tex *, TexId, uint64_t lo_va, uint64_t hi_va, int to_title, GpuConvertJob *out, uint32_t max);
struct XnCohArea;   // xn_ra.h: levels and slices
struct XnCohUndrawn;
struct XnCohWrote;   // xn_ra.h: a texture and an area of it
// texJobsRange of what the area covers.
uint32_t texJobsRangeArea(Tex *, TexId, const struct XnCohArea *, uint64_t lo_va, uint64_t hi_va, int to_title, GpuConvertJob *out, uint32_t max);
enum {
  TEX_HS_REUSED = 1,    // the TexId names another handle now
  TEX_HS_FREED = 2,     // the TexId names nothing (freed by a texRemove)
  TEX_HS_SCANNED = 4,   // found by its handle alone
  TEX_HS_REMOVED = 8,   // the storage is removed (the guest destroyed it), not yet told gone
  TEX_HS_GONE = 16,     // no storage has the handle (told gone: TWIN_GONE, the handle's release)
};
void texDestroy(Tex *);
TexErr texAdd(Tex *, const TexDesc *, uint64_t va, uint32_t exec_handle, uint32_t exec_stencil, int gpu_writable, TexId *out);
TexErr texAddOrJoin(Tex *, const TexDesc *, uint64_t va, uint32_t *io_handle, uint32_t *io_stencil, int gpu_writable, TexId *out);
TexErr texJoin(Tex *, const TexDesc *, uint64_t va, int gpu_writable, TexId *out, uint32_t *out_handle, uint32_t *out_stencil);
// SharedLinear, flags TEX_ADD_SHARED_LINEAR: *io_handle is a SharedLinear exec texture (its bytes ARE guest [va, va + bytes)); a FRESH storage
// becomes SharedLinear (zero-copy: no upload / export jobs, CPU faults wait only its producers). Joining an existing storage keeps that storage's
// representation (and handle): check texIsSharedLinear on the result.
enum { TEX_ADD_SHARED_LINEAR = 1u };
TexErr texAddOrJoinEx(Tex *, const TexDesc *, uint64_t va, uint32_t *io_handle, uint32_t *io_stencil, int gpu_writable,
                      uint32_t flags, TexId *out);
int texIsSharedLinear(Tex *, TexId);
// The layout half of a SharedLinear decision: texLinearElig with the device alignment texLinEligSetAlign recorded for
// the format (unknown: TEX_LIN_REJ_ALIGN). *metal_out, *pitch, *bytes as texLinearElig.
int texLinearPlan(const TexDesc *, uint64_t va, uint32_t *metal_out, uint64_t *pitch, uint64_t *bytes, uint32_t *reason);
// The host side of SharedLinear faults. wait: block until the producers (and with TEX_SL_WAIT_READERS the in-flight
// readers) of the storages' exec handles are done: targets (handle + guest range), the coherence's scope (epoch,
// XN_COH_RB_* flags; TEX_SL_WAIT_ALL: every in-flight ticket). Returns 1 ok, 0 a waited producer failed / was
// recovered, -1 device dead. detach: swap a flipped storage's exec texture to a private one (1 done).
enum { TEX_SL_WAIT_READERS = 1u, TEX_SL_WAIT_ALL = 0x80000000u };
typedef struct { uint32_t handle, pad; uint64_t va, bytes; } TexSlTarget;
typedef struct {
  uint32_t ntickets, held_skip, precommit;
  uint32_t n_epoch, n_uav_extra;   // in-flight tickets by the rule that wanted them (exec.h)
  uint8_t waited, failed, dead, fallback;
} TexSlWaitOut;
typedef int (*TexSlWaitFn)(void *ctx, const TexSlTarget *targets, uint32_t n, uint64_t epoch, uint32_t flags, uint32_t mode,
                           TexSlWaitOut *out);
typedef int (*TexSlDetachFn)(void *ctx, uint32_t exec_handle);
void texSetSharedLinear(Tex *, TexSlWaitFn wait, TexSlDetachFn detach, void *ctx);
int texSharedLinearReady(Tex *);   // 1 once texSetSharedLinear installed a wait (gfx makes no SharedLinear twin before)
// A usage upgrade outside the SharedLinear envelope (exec's hooks): flip every storage of the handle to PrivateTwin
// (returns how many) before the exec swaps it; then done (swapped 1/0).
uint32_t texSlFlipHandle(Tex *, uint32_t exec_handle);
void texSlDoneHandle(Tex *, uint32_t exec_handle, int swapped);
// gfxEnded's exact own-slot UAV write of a SharedLinear tex (its ticket ended: failed != 0 = failed / recovered):
// 1 = handled (no job: the bytes are in guest memory; a failure is recorded as such), 0 = not SharedLinear. Fault-gated
// mode (direct reads off): its Gpu parts settle back to Both when no newer write is pending (marks applied here).
int texGpuWroteDoneSl(Tex *, TexId, uint64_t epoch, int failed);
// Ticket with arrival lower bound `lo` (0 = unknown) ended failed: unpublished SharedLinear writes it may hold are flagged uncertain. Returns how
// many storages.
uint32_t texSlNoteFailed(Tex *, uint64_t lo);
enum { TEX_SL_READS_NOWAIT = 0, TEX_SL_READS_WAIT, TEX_SL_READ_WAIT_NS, TEX_SL_WRITES_NOWAIT, TEX_SL_WRITES_WAIT,
       TEX_SL_WRITE_WAIT_NS, TEX_SL_WAIT_TICKETS, TEX_SL_HELD_SKIP, TEX_SL_PRECOMMIT, TEX_SL_FAILED, TEX_SL_DEAD,
       TEX_SL_SCOPE_ALL, TEX_SL_OLDS_WAIT, TEX_SL_DETACH_OK, TEX_SL_DETACH_FAIL,
       TEX_SL_ADD_SL, TEX_SL_ADD_JOINED,
       // waited tickets by producer-wait rule (epoch / UAV rule only / readers rule only)
       TEX_SL_WAIT_EPOCH, TEX_SL_WAIT_UAV_EXTRA, TEX_SL_NSTATS };
// [the TEX_SL_* counters, then the coherence's XN_COH_SL_* counters]
enum { TEX_SL_COH_NSTATS = 20 };   // == XN_COH_SL_NSTATS (xn_ra.h; asserted in tex_store.c)
// The host sets 8 (0 = flip on the first own-bytes CPU write, N >= 2 = threshold N): a CPU-written GPU-visible SharedLinear storage waits for its
// readers and stays SharedLinear until the Nth separate time that a CPU write follows a GPU use. Returns the threshold.
uint32_t texSetSlKeepOnWrite(Tex *, uint32_t n);
void texSharedLinStats(Tex *, uint64_t out_tex[TEX_SL_NSTATS], uint64_t out_coh[TEX_SL_COH_NSTATS]);
void texRevive(Tex *, TexId);
void texRemove(Tex *, TexId, uint64_t after_ticket);
void texRetire(Tex *, uint64_t va, uint64_t bytes);
// Invalidate overlapping Both/Stale placed twins after a raw GPU write into guest memory [va, va + bytes).
void texInvalidateRawRange(Tex *, uint64_t va, uint64_t bytes);
// A command wrote guest memory by address, exactly `bytes` from `va` on, or with `pitch` only the first `width` of every `pitch`
// bytes. As texInvalidateRawRange, and a surface that claims a part there loses the claim for these bytes: they go into its texture
// before anything of the part is written back, and with the next sync. Reported behind the marks of the draws of the same
// submit. at: the arrival bound of its list. later: what the same list drew behind it, by levels and slices; that, and what a later
// list drew, is newer and keeps its claim. held: its queue is behind a wait, so it is told again once the executor has passed it.
// loose: the span is wider than what was written, so claims stay; textures that are equal to memory take it again all the same.
typedef struct { uint64_t va, bytes, pitch, width, at; const struct XnCohWrote *later; uint32_t nlater, loose; } TexRawWrite;
void texRawWrote(Tex *, const TexRawWrite *, int held);
// Memory -> texture of [va, va + bytes) for every surface there, to be queued directly behind the command that writes the bytes by
// address, on its queue: a draw behind it claims the whole 16 KiB part, and has to have them. The sync does not wait for the
// command, so it can take the bytes of before. The full count, the first min(count, max).
enum { TEX_RAW_HELD = 1, TEX_RAW_LOOSE = 2 };   // the command waits for a fence; the range is wider than what is written, so claims stay
// drawn: what the lists of the same submit draw. Nobody has reported it yet, so these surfaces can still count as out of date.
uint32_t texRawUploads(Tex *, uint64_t va, uint64_t bytes, int how, const struct XnCohWrote *drawn, uint32_t ndrawn, GpuConvertJob *out, uint32_t max);
// Collect twin->guest export jobs for any live PartState::Gpu twin overlapping guest memory [va, va + bytes). Returns the job count, never capped at
// max; writes the first min(count, max) to out.
uint32_t texExportGpuRawRange(Tex *, uint64_t va, uint64_t bytes, GpuConvertJob *out, uint32_t max);
// Does a surface, also one that was removed, have bytes of [va, va + bytes) newer than guest memory? Asks only.
int texSurfaceNewer(Tex *, uint64_t va, uint64_t bytes);
enum { TEX_HOME_OK, TEX_HOME_BUSY, TEX_HOME_SHARED, TEX_HOME_MERGE, TEX_HOME_MAP, TEX_HOME_OTHER,
       TEX_HOME_JOINED, TEX_HOME_CHECKED, TEX_HOME_REASONS };
typedef struct { uint64_t compared, differing, skipped; } TexHomeCheck;
typedef void (*TexHomeQueue)(void *, const GpuConvertJob *, uint32_t, void (*)(void *, uint64_t), void *);
typedef int (*TexHomeVisit)(void *, uint64_t, uint64_t);
typedef void (*TexHomeNote)(void *, uint64_t, uint64_t, int failed);
// A null queue can only join a pending export. A visitor asks to check its bytes too.
uint32_t texHomeView(Tex *, uint64_t va, uint64_t bytes, void *ctx, TexHomeQueue, TexHomeNote, TexHomeVisit, TexHomeCheck *);
// Snapshot the exported PrivateTwin Gpu parts (with write_gen) over [va, va + bytes) at enqueue time, and commit those parts Gpu -> Both (applying
// MEM_R marks) ONLY when the GPU ticket has completed.
struct XnCohRawCommitItem;
uint32_t texSnapshotGpuRawRange(Tex *, uint64_t va, uint64_t bytes, struct XnCohRawCommitItem *out, uint32_t max);
void     texCommitGpuRawItems(Tex *, const struct XnCohRawCommitItem *items, uint32_t nitems);
void     texCommitGpuRawRange(Tex *, uint64_t va, uint64_t bytes);
void     texRecordGpuRawExportJobs(Tex *, uint64_t count, uint64_t bytes);
int      texHasMappedCpu(Tex *, TexId);
void texSetGone(Tex *, void (*gone)(void *ctx, uint32_t exec_handle, uint32_t exec_stencil, uint64_t after_ticket), void *ctx);

// TEX_CONV_REVIVE calls/jobs/bytes by caller.
typedef enum {
  TEX_REVIVE_OTHER    = 0,
  TEX_REVIVE_BRIDGE   = 1, // placed-cache hit revive (xnative_d3d12_bridge.inc -> gfxResourceReviveMips)
  TEX_REVIVE_SRV      = 2, // CreateShaderResourceView (gfxSRV)
  TEX_REVIVE_COPYDESC = 3, // CopyDescriptors SV publish (prepareSvWordsLocked)
  TEX_REVIVE_QUEUE    = 4, // ExecuteCommandLists CopyTextureRegion/CopyResource RO settle
  TEX_REVIVE_NCAUSE   = 5
} TexReviveCause;

uint32_t texSync(Tex *, GpuConvertJob *jobs, uint32_t max);
uint32_t texSyncOneMipsCause(Tex *, TexId, uint32_t mip_mask, TexReviveCause cause,
                             void (*emit)(void *ctx, const GpuConvertJob *jobs, uint32_t n), void *ctx);
void texHanded(Tex *);
uint32_t texEnded(Tex *, uint64_t ticket, GpuConvertJob *jobs, uint32_t max);
typedef uint64_t (*TexRun)(void *ctx, const GpuConvertJob *jobs, uint32_t n);
void texSetRun(Tex *, TexRun, void *ctx);
// Readbacks for a fault that wait only for their producers. The epoch source: the exec arrival counter (execArrivalEpoch). Read AFTER the writing
// item was put, it stamps every GPU-write mark (texGpuWrote*, texInvalidateRawRange). NULL (or 0): marks are unstamped and those storages' readbacks
// always take the all-HW path.
typedef uint64_t (*TexEpochFn)(void *ctx);
void texSetRbEpoch(Tex *, TexEpochFn, void *ctx);
void texSetExecuted(Tex *, TexEpochFn, void *ctx);   // execExecutedArrival: everything up to it has run (texRawWrote, held)
// A pure fault readback with the coherence's producer scope (epoch, XN_COH_RB_* flags). *out_scoped = 1 when the
// exec took the scoped lane. NULL: every fault readback goes through TexRun (the all-HW drain).
typedef uint64_t (*TexRunScoped)(void *ctx, const GpuConvertJob *jobs, uint32_t n, uint64_t epoch, uint32_t flags,
                                 int *out_scoped);
void texSetRunScoped(Tex *, TexRunScoped, void *ctx);
void texSetWaitTicket(Tex *, void (*wait_ticket)(void *ctx, uint64_t ticket), void *ctx);
// Another owner has textures this store does not know (xn_tm_game.h). A CPU access to a part of which the store knows only
// metadata (HTILE, CMASK) is an error, unless `covers` says that a texture of the other owner lies there: then that is the
// data. Called in a fault, with no lock of mem or of the store held; it may take only locks that are never held over a
// call into either. NULL takes it out: only when no access can come any more.
void texSetOutside(Tex *, int (*covers)(void *ctx, uint32_t page, uint32_t part), void *ctx);
void texSetDematerialize(Tex *, int (*demat)(void *ctx, uint32_t exec_handle, int flags), void *ctx);
// A pressure sweep supplies its own callback, leaving the immediate unmap path disabled.
uint32_t texReclaimRowless(Tex *, uint32_t grace_sweeps, int (*demat_fn)(void *, uint32_t, int), void *ctx);
// Mark the affected levels and slices without writing back. A zero stamp uses the current epoch.
void texGpuWroteArea(Tex *, TexId, const struct XnCohArea *, uint8_t tag, uint64_t stamp_epoch);
// texGpuWroteArea, reported by `ticket`, which has ended. 0 = no news: a later ticket has brought all of it to guest memory since.
int texGpuWroteEnded(Tex *, TexId, const struct XnCohArea *, uint8_t tag, uint64_t stamp_epoch, uint64_t ticket);
// xn_coh_undrawn_frame.
void texUndrawnFrame(Tex *, uint64_t frame, struct XnCohUndrawn *out);
// Before guest pages [va, va + n * 64 KiB) are remapped to pages[] (MEM_NONE: unmapped; NULL: all unmapped), the twin -> guest export jobs (after a
// pending CPU merge's upload jobs) of every PrivateTwin part on them whose newest bytes are only on the GPU. The caller encodes them in a ticket
// committed BEFORE the page edit (waiting every HW queue), so the OLD pages get the bytes; a remap back to them reads them. Returns the job count (>
// max: call again with the same arguments for the rest).
uint32_t texRemapExport(Tex *, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *out, uint32_t max);
// XN_COH_WIDEN_* flags for upload batches (0: none are widened).
void texSetConvCoalesce(Tex *, uint32_t widen_flags);
// Upload (guest -> twin) jobs by source, for the [CONV hb] line.
typedef enum { TEX_CONV_SYNC = 0, TEX_CONV_DS_FENCE = 1, TEX_CONV_MAP = 2, TEX_CONV_REVIVE = 3, TEX_CONV_NSRC = 4 } TexConvSrc;
// Why guest -> twin upload jobs happened. FIRST_USE + READD_AFTER_EVICT + VIEW_EXPAND + CPU_DIRTY + MAP_UPDATE partition all upload jobs/bytes;
// WIDEN_EXTRA reports the extra Both re-upload portion (widen_jobs / widen_bytes - widen_exact_bytes).
typedef enum {
  TEX_CONV_REASON_FIRST_USE         = 0,
  TEX_CONV_REASON_READD_AFTER_EVICT = 1,
  TEX_CONV_REASON_VIEW_EXPAND       = 2,
  TEX_CONV_REASON_CPU_DIRTY         = 3,
  TEX_CONV_REASON_MAP_UPDATE        = 4,
  TEX_CONV_REASON_WIDEN_EXTRA       = 5,
  TEX_CONV_REASON_N                 = 6
} TexConvReason;
typedef struct {
  uint64_t jobs[TEX_CONV_NSRC], bytes[TEX_CONV_NSRC];
  // TEX_CONV_REVIVE calls/jobs/bytes by caller (sum(revive_jobs) == jobs[TEX_CONV_REVIVE]).
  uint64_t revive_calls[TEX_REVIVE_NCAUSE], revive_jobs[TEX_REVIVE_NCAUSE], revive_bytes[TEX_REVIVE_NCAUSE];
  // Upload jobs/bytes by conversion reason.
  uint64_t reason_jobs[TEX_CONV_REASON_N], reason_bytes[TEX_CONV_REASON_N];
  uint64_t widen_merges, widen_levels, widen_jobs;
  // Range bytes of widened batches before / after widening (after - before = re-uploaded Both bytes), merges refused by the WIDEN_BOTH gap cap, fresh
  // storages re-adding a recently removed exact layout (count, bytes, RO).
  uint64_t widen_exact_bytes, widen_bytes, widen_gap_refused, readd, readd_bytes, readd_ro;
  // xn_ra.h XN_COH_PT_* (GPU marks on Cpu PrivateTwin parts merged / without snapshot, remap exports / lost, pending merges synced).
  uint64_t pt[5];
  // [BC_EXACT]: xn_ra.h XN_BCX_* counters (exact 16 / 32 KiB pieces, block widening, preserves saved, partial jobs still emitted with their guest and
  // rect bytes, mode 27 partials, pieces, refusals; [BC_EXACT_MISS] miss reasons, block-widen outcomes, mode_other histogram, partial sources; mode
  // 31 pieces, partials by layout block size, block-widen snaps).
  uint64_t bcx[136];
} TexConvStats;
void texConvNote(Tex *, TexConvSrc src, const GpuConvertJob *jobs, uint32_t n);
void texConvStats(Tex *, TexConvStats *out);
void texSetExplicitWrite(Tex *, int enable);
// A fence over address ranges, against a deadlock between exec map_run -> texMapped -> wait_turn and current()/touch() -> slot.busy -> MAINT /
// execProducerWait.
typedef struct { uint64_t va; uint32_t pages; uint32_t pad; } TexMapRange;
int texMapAcquire(Tex *, uint64_t fence_id, const TexMapRange *ranges, uint32_t nranges);
void texMapRelease(Tex *, uint64_t fence_id);
void texSetMapWake(Tex *, void (*wake)(void *ctx), void *ctx);
// A run of page edits that have all been made; texMapped follows for each, in this order. Asks once which of them touch no texture, and texMapped
// returns at once for those. A texture added later sees the new pages by itself. The thread that calls texMapped only.
typedef struct { uint64_t va; const uint32_t *pages; uint32_t n, _pad; } TexEdit;
void texMappedRun(Tex *, const TexEdit *, uint32_t n);
uint32_t texMapped(Tex *, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max);
void texActivate(Tex *, TexId);
TexId texAt(Tex *, uint64_t va);

typedef struct {
  uint64_t textures, parts_both, parts_cpu, parts_gpu, store_faults, load_faults, jobs_to_twin,
           jobs_to_title, bytes_to_twin, bytes_to_title, shared_host_pages, overlaps_other, unverified;
} TexCounts;
TexCounts texCount(Tex *);

typedef struct {
  uint64_t live_textures, removed_textures, writable_textures, est_gpu_bytes, removed_gpu_bytes;
  uint64_t ro_bytes, wr_bytes;
  uint64_t unmapped_slot_bytes;
  uint64_t zero_conv_ro_textures, zero_conv_ro_bytes;
  uint64_t full_unmap_ro_textures, full_unmap_ro_bytes;
  uint64_t overlap_va_slot_bytes, overlap_phys_slot_bytes;
  uint64_t part_unmap_ro_textures, part_unmap_ro_bytes, part_unmap_ro_unmap_bytes;
  uint64_t exact_ov_va_ro_bytes, exact_ov_phys_ro_bytes, exact_ov_phys_wr_bytes;
  uint64_t same_va_ro_older_bytes;
  uint64_t stale_wr_bytes, part_stale_wr_bytes, stale_ro_bytes;
  uint64_t gpu_lost_textures, gpu_lost_bytes;
} TexBreakdown;
void texMemStats(Tex *, TexBreakdown *out);

typedef struct {
  int found;
  uint64_t stor_va, bytes;
  uint32_t handle, writable, mode, width, height, format;
  uint32_t nslots, n_cpu, n_gpu, n_both, n_stale;
} TexProbeInfo;
int texProbeVa(Tex *, uint64_t va, TexProbeInfo *out);

#ifdef __cplusplus
}
#endif
#endif
