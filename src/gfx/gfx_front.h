// gfx_front.h: private FRONT-owned helpers shared between src/gfx/gfx_{queue,device,cmdlist}.c,
// src/app/xnative_{d3d12_bridge.inc,run.m,window.m}, and tests/unit/test_gfx_console.c.
#ifndef GFX_FRONT_H
#define GFX_FRONT_H

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "gfx.h"
#include "gfx_d3d12.h"

// Only the guest BVH builder hooks can attest to direct input formats.
void gfxListPostBuildAS(void *list, uint64_t desc, uint32_t count, uint64_t post);
HRESULT gfxListBuilderAS(void *list, uint32_t count, uint64_t descs_guest_va, uint32_t stride, uint32_t builder, int postbuild);

// Revive the viewed levels while the resource still has its pin.
void gfxResourceReviveMips(void *resource, uint32_t mip_mask);
void gfxResourceReviveSrv(void *resource, const D3D12_SHADER_RESOURCE_VIEW_DESC *srv_desc);
void gfxXsResourceReviveSrv(const void *xs_res, const D3D12_SHADER_RESOURCE_VIEW_DESC *srv_desc);

// Render targets, copies and clears record their own writes. Only UAV use
// needs a conservative write mark at an enhanced texture transition.
static inline int gfxBarrierToUav(const D3D12_TEXTURE_BARRIER *b) {
  if (b->AccessAfter & D3D12_BARRIER_ACCESS_NO_ACCESS) return 0;
  return (b->AccessAfter & D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) ||
         b->LayoutAfter == D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS ||
         b->LayoutAfter == D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS ||
         b->LayoutAfter == D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS;
}

// ---- CopyPageMappingsBatchX flags & decoding ----

// Console page mapping flags (CopyPageMappingsBatchX, stack arg 5).
enum {
  GFX_PAGE_MAP_FLAG_NONE       = 0u,
  GFX_PAGE_MAP_FLAG_NO_HAZARD  = 1u,
  GFX_PAGE_MAP_FLAG_2MB_PAGES  = 2u,
  GFX_PAGE_MAP_FLAG_KNOWN_MASK = 3u,
};

// Guest wire layouts for CopyPageMappingsBatchX (console D3D12.X ABI).
typedef struct {
  uint32_t kind;
  uint32_t start;
  uint32_t count;
} GfxPageMapRange;

typedef struct {
  uint64_t destination;
  uint32_t count;
  uint32_t _pad;
  uint64_t ranges_va;
} GfxPageMapBatch;

_Static_assert(sizeof(GfxPageMapRange) == 12, "GfxPageMapRange ABI size mismatch");
_Static_assert(sizeof(GfxPageMapBatch) == 24, "GfxPageMapBatch ABI size mismatch");

// Always-on atomic counters for CopyPageMappingsBatchX (F13 / T2).
typedef struct {
  _Atomic uint64_t calls;
  _Atomic uint64_t flag_none;
  _Atomic uint64_t no_hazard;
  _Atomic uint64_t refused_2mb;
  _Atomic uint64_t unknown_flags;
  _Atomic uint64_t skip_ranges;
} GfxPageMapCounters;

typedef struct {
  void *ctx;
  int (*read_guest)(void *ctx, uint64_t va, void *dst, size_t len);
  uint32_t (*page_at)(void *ctx, uint64_t pool_va);
  int (*submit_scatter)(void *ctx, const uint64_t *vas, const uint32_t *pgs, uint32_t n);
  void (*log_msg)(void *ctx, const char *msg);
} GfxPageMapOps;

// Decode and execute CopyPageMappingsBatchX:
//  - Reads & counts flags before any guest mapping occurs.
//  - Refuses 2 MiB page mapping flag (2) by name with logged E_NOTIMPL.
//  - Counts NO_HAZARD (1) and unknown flag bits (~3u).
HRESULT gfxCopyPageMappingsBatch(uint32_t count, uint64_t batches_va,
                                 uint64_t pool_va, uint32_t pool_pages,
                                 uint32_t flags, uint64_t page_size,
                                 uint32_t page_none,
                                 GfxPageMapCounters *counters,
                                 const GfxPageMapOps *ops,
                                 uint32_t *out_mapped_pages,
                                 uint64_t *out_first_va,
                                 uint32_t *out_first_pg);

// ---- Frame pacing arguments ----

// Guest wire layouts for PresentX parameters (console D3D12.X ABI).
typedef struct {
  float    immediate_threshold_percent;
  uint32_t view_count;
  uint32_t extended_desc_count;
  uint32_t _pad0;
  uint64_t extended_descs_va;
  uint32_t flags;
  uint32_t _pad1;
} GfxPresentParamsWire;

typedef struct {
  uint64_t token;
  uint32_t resource_count;
  uint32_t _pad0;
  uint64_t pp_resources_va;
  uint64_t p_src_view_rects_va;
  uint64_t p_dest_placement_va;
  uint32_t color_space;
  uint32_t scale_filter;
  uint32_t extended_desc_count;
  uint32_t _pad1;
  uint64_t extended_descs_va;
  uint32_t flags;
  uint32_t _pad2;
} GfxPresentPlaneWire;

_Static_assert(sizeof(GfxPresentParamsWire) == 32, "GfxPresentParamsWire ABI size mismatch");
_Static_assert(offsetof(GfxPresentParamsWire, flags) == 0x18, "GfxPresentParamsWire flags offset mismatch");
_Static_assert(sizeof(GfxPresentPlaneWire) == 72, "GfxPresentPlaneWire ABI size mismatch");
_Static_assert(offsetof(GfxPresentPlaneWire, flags) == 0x40, "GfxPresentPlaneWire flags offset mismatch");

enum {
  GFX_PACING_CALL_SET_FRAME_INTERVAL   = 1u,
  GFX_PACING_CALL_SCHEDULE_FRAME_EVENT = 2u,
  GFX_PACING_CALL_WAIT_FRAME_EVENT     = 3u,
  GFX_PACING_CALL_PRESENT_X            = 4u,
};

enum {
  GFX_FRAME_INTERVAL_FLAG_60FPS_PLUS   = 0x1u,
  GFX_FRAME_INTERVAL_KNOWN_MASK        = 0x1u,

  GFX_FRAME_EVENT_ORIGIN               = 0u,
  GFX_FRAME_EVENT_DISPLAY_VBLANK       = 1u,
  GFX_FRAME_EVENT_DISPLAY_FLIP         = 2u,
  GFX_FRAME_EVENT_MAX_KNOWN            = 2u,

  GFX_SCHED_EVENT_FLAG_DISABLE_SIGNAL  = 0x1u,
  GFX_SCHED_EVENT_KNOWN_MASK           = 0x1u,

  GFX_WAIT_EVENT_FLAG_WAIT_ALL         = 0x1u,
  GFX_WAIT_EVENT_FLAG_PROC_ON_TIMEOUT  = 0x2u,
  GFX_WAIT_EVENT_KNOWN_MASK            = 0x3u,

  GFX_PRESENT_FLAG_IMMEDIATE           = 0x1u,
  GFX_PRESENT_FLAG_DO_NOT_WAIT         = 0x2u,
  GFX_PRESENT_FLAG_PERSIST             = 0x4u,
  GFX_PRESENT_FLAG_DISABLE_VRR         = 0x8u,
  GFX_PRESENT_KNOWN_MASK               = 0xFu,
  GFX_PRESENT_PLANE_KNOWN_MASK         = 0x0u,

  GFX_PACING_MAX_TUPLES                = 128u,
  GFX_PACING_TEXT_LOG_CAP              = 100u,
};

// Distinct (call, argument tuple) key for F12a measurement.
// Field mapping by call_kind:
//   SET_FRAME_INTERVAL:   a0=interval_us, a1=period,      a2=flags,         a3=has_output,     a4=0,           a5=0,             a6=0
//   SCHEDULE_FRAME_EVENT: a0=event_type,  a1=offset_us,   a2=flags,         a3=has_ancillary,  a4=ancil_count, a5=0,             a6=0
//   WAIT_FRAME_EVENT:     a0=event_type,  a1=timeout_ms,  a2=flags,         a3=has_ancillary,  a4=has_tok_ptr, a5=ancil_count,   a6=0
//   PRESENT_X:            a0=flags,       a1=plane_count, a2=src_rect_mask, a3=plane_flags_or, a4=color_space, a5=scale_filter,  a6=has_params
typedef struct {
  uint32_t call_kind;
  uint32_t a0;
  uint32_t a1;
  uint32_t a2;
  uint32_t a3;
  uint32_t a4;
  uint32_t a5;
  uint32_t a6;
} GfxPacingKey;

typedef struct {
  _Atomic uint32_t state;  // 0=empty, 2=ready
  GfxPacingKey key;
  _Atomic uint64_t count;
} GfxPacingSlot;

typedef struct {
  _Atomic uint32_t insert_lock;
  _Atomic uint32_t sample_src_rect_seen;
  _Atomic uint64_t total_calls;
  _Atomic uint64_t unknown_flags;
  _Atomic uint64_t unknown_event_types;
  _Atomic uint64_t overflow_calls;
  _Atomic uint64_t present_immediate;
  _Atomic uint64_t present_do_not_wait;
  _Atomic uint64_t present_src_rect_calls;
  _Atomic uint64_t text_logged;
  int32_t sample_src_rect[4];
  GfxPacingSlot slots[GFX_PACING_MAX_TUPLES];
} GfxPacingTable;

// Record one pacing call tuple. Returns 1 only for the first GFX_PACING_TEXT_LOG_CAP calls
// (text log cap); after 100 calls returns 0 so callers write only to the structured counters output.
int gfxPacingRecord(GfxPacingTable *t, const GfxPacingKey *key,
                    uint32_t unknown_flag_bits, uint32_t unknown_event);
int gfxPacingRecordSetInterval(GfxPacingTable *t, uint32_t interval_us, uint32_t period,
                               uint32_t flags, uint32_t has_output);
int gfxPacingRecordScheduleEvent(GfxPacingTable *t, uint32_t event_type, uint32_t offset_us,
                                 uint32_t has_ancillary, uint32_t ancil_count, uint32_t flags);
int gfxPacingRecordWaitEvent(GfxPacingTable *t, uint32_t event_type, uint32_t timeout_ms,
                             uint32_t has_ancillary, uint32_t ancil_count, uint32_t flags,
                             uint32_t has_token_ptr);
int gfxPacingRecordPresentX(GfxPacingTable *t, uint32_t flags, uint32_t plane_count,
                            uint32_t src_rect_mask, const int32_t *first_src_rect4,
                            uint32_t plane_flags_or, uint32_t color_space_p0,
                            uint32_t scale_filter_p0, uint32_t has_params);

// ---- Ignored-console-state counters & split-barrier pair tracker ----

enum {
  GFX_RESETX_FLAG_MINIMAL_STATE       = 0x1u,
  GFX_RESETX_FLAG_DONT_SYNC_ON_CLEAR  = 0x2u,
  GFX_RESETX_FLAG_DONT_SYNC_ON_COPY   = 0x4u,
  GFX_RESETX_FLAG_HIGH_PREC_GUARDBAND = 0x8u,
  GFX_RESETX_KNOWN_MASK               = 0xFu,

  GFX_SPLIT_TRACKER_SLOTS             = 256u,
};

typedef struct {
  // ResetX flags
  _Atomic uint64_t resetx_calls;
  _Atomic uint64_t resetx_nonzero_flags;
  _Atomic uint64_t resetx_flag_minimal;
  _Atomic uint64_t resetx_flag_dont_sync_clear;
  _Atomic uint64_t resetx_flag_dont_sync_copy;
  _Atomic uint64_t resetx_flag_guardband;
  _Atomic uint64_t resetx_unknown_flags;
  _Atomic uint32_t resetx_flags_or;

  // DriverHintX (list slot 101) & SetDriverHintX (dev slot 49)
  _Atomic uint64_t driver_hint_list_calls;
  _Atomic uint64_t driver_hint_dev_calls;
  _Atomic uint64_t driver_hint_last_feature;
  _Atomic uint64_t driver_hint_last_value;

  // OMSetSampleMaskX (list slot 142) values other than all-ones (~0ull)
  _Atomic uint64_t om_sample_mask_calls;
  _Atomic uint64_t om_sample_mask_non_all_ones;
  _Atomic uint64_t om_sample_mask_low32_all_ones;
  _Atomic uint64_t om_sample_mask_last_non_all;
  _Atomic uint64_t mask_key[64], mask_calls[64], mask_overflow;
  _Atomic uint64_t query_types[3][16]; // Query type, bucket 15 includes unknown values.
  _Atomic uint64_t query_calls[5]; // Begin, End, Resolve, Predication, ForceZOrderX

  // RSSetShadingRate / RSSetShadingRateImage / RSSetShadingRateX
  _Atomic uint64_t rs_shading_rate_calls;
  _Atomic uint64_t rs_shading_rate_non_1x1;
  _Atomic uint32_t rs_shading_rate_or;
  _Atomic uint64_t rs_shading_rate_image_calls;
  _Atomic uint64_t rs_shading_rate_image_non_null;
  _Atomic uint64_t rs_shading_rate_x_calls;

  // ClearRenderTargetView with NumRects == 0xFFFFFFFF
  _Atomic uint64_t clear_rtv_numrects_all_ones;

  // Copy-queue flags (CreateCommandQueue{,X}) & copy-command flags (Copy*X)
  _Atomic uint64_t copy_queue_creates;
  _Atomic uint64_t copy_queue_nonzero_flags;
  _Atomic uint32_t copy_queue_flags_or;
  _Atomic uint64_t any_queue_nonzero_flags;
  _Atomic uint32_t any_queue_flags_or;
  _Atomic uint64_t copy_cmd_nonzero_flags;
  _Atomic uint32_t copy_cmd_flags_or;

  // Split barriers (legacy ResourceBarrier Flags 1/2 + enhanced Barrier SYNC_SPLIT)
  _Atomic uint64_t split_legacy_begin;
  _Atomic uint64_t split_legacy_end;
  _Atomic uint64_t split_legacy_same_list_pairs;
  _Atomic uint64_t split_legacy_cross_list_begins;
  _Atomic uint64_t split_legacy_cross_list_ends;
  _Atomic uint64_t split_enhanced_begin;
  _Atomic uint64_t split_enhanced_end;
  _Atomic uint64_t split_enhanced_same_list_pairs;
  _Atomic uint64_t split_enhanced_cross_list_begins;
  _Atomic uint64_t split_enhanced_cross_list_ends;
  _Atomic uint32_t split_tracker_active;
  _Atomic uint64_t split_tracker_overflow;
} GfxConsoleStateCounters;

typedef struct {
  uint64_t list_key;
  uint32_t legacy_pending;
  uint32_t enhanced_pending;
} GfxSplitListSlot;

typedef struct {
  _Atomic uint32_t lock;
  _Atomic uint32_t active_entries;
  _Atomic uint64_t overflow_events;
  GfxSplitListSlot slots[GFX_SPLIT_TRACKER_SLOTS];
} GfxSplitBarrierTracker;

void gfxConsoleNoteResetX(GfxConsoleStateCounters *c, uint32_t flags);
void gfxConsoleNoteDriverHint(GfxConsoleStateCounters *c, int is_dev, uint64_t feature, uint64_t value);
static inline uint32_t gfxQuadCoverage(uint64_t mask) {
  return (mask & 1u) | ((mask >> 15) & 2u) | ((mask >> 30) & 4u) | ((mask >> 45) & 8u);
}
void gfxSetSampleMaskX(void *list, uint64_t mask);
void gfxConsoleNoteSampleMaskX(GfxConsoleStateCounters *c, uint64_t quad_sample_mask);
void gfxConsoleNoteShadingRate(GfxConsoleStateCounters *c, uint32_t base_rate,
                               uint32_t combiner0, uint32_t combiner1);
void gfxConsoleNoteShadingRateImage(GfxConsoleStateCounters *c, uint64_t image_va);
void gfxConsoleNoteClearRtvNumRects(GfxConsoleStateCounters *c, uint32_t raw_num_rects);
void gfxConsoleNoteQueueFlags(GfxConsoleStateCounters *c, uint32_t queue_type, uint32_t flags);
void gfxConsoleNoteCopyCmdFlags(GfxConsoleStateCounters *c, uint32_t flags);
void gfxSplitBarrierBegin(GfxSplitBarrierTracker *tr, GfxConsoleStateCounters *c,
                          uint64_t list_key, int is_enhanced);
void gfxSplitBarrierEnd(GfxSplitBarrierTracker *tr, GfxConsoleStateCounters *c,
                        uint64_t list_key, int is_enhanced);
void gfxSplitBarrierCloseList(GfxSplitBarrierTracker *tr, GfxConsoleStateCounters *c,
                              uint64_t list_key);

// ---- PIX marker slot counts & text pass label decoder ----

enum {
  GFX_PIX_META_UNICODE  = 0u,
  GFX_PIX_META_ANSI     = 1u,
  GFX_PIX_META_PIX3BLOB = 2u,
  GFX_PIX_LABEL_MAX     = 64u,
  GFX_PIX_SAMPLE_LABELS = 32u,
};

typedef struct {
  // CommandQueue slots 11..15: SetMarker(11), BeginEvent(12), EndEvent(13), InsertGpuMarker(14), InsertTimingMarker(15)
  _Atomic uint64_t queue_slots[5];
  // CommandList slots 56..60: SetMarker(56), BeginEvent(57), EndEvent(58), InsertGpuMarker(59), InsertTimingMarker(60)
  _Atomic uint64_t list_slots[5];
  // Metadata formats on SetMarker / BeginEvent: [0]=Unicode, [1]=ANSI/UTF8, [2]=PIX3Blob, [3]=other
  _Atomic uint64_t meta_counts[4];
  _Atomic uint64_t decoded_labels;
  _Atomic uint32_t sample_lock;
  _Atomic uint32_t sample_count;
  char sample_labels[GFX_PIX_SAMPLE_LABELS][GFX_PIX_LABEL_MAX];
} GfxPixCounters;

// Decode UTF-8/ANSI (meta=1) or UTF-16LE (meta=0) pass label safely.
// Returns 0 for binary blobs (meta=2) or non-text payloads (no V2 binary decoder unless list 59/60 > 0).
size_t gfxPixDecodeLabel(uint32_t metadata, const void *data, uint32_t size,
                         char *out, size_t out_cap);
void gfxPixRecordCall(GfxPixCounters *c, int is_queue, uint32_t slot,
                      uint32_t metadata, const void *data, uint32_t size,
                      char *out_label, size_t out_cap);

// ---- Real thread CPU clocks (Mach THREAD_BASIC_INFO) ----

uint64_t gfxFrontCurrentThreadCpuNs(void);
uint64_t gfxFrontMachThreadCpuNs(uint32_t mach_thread_port);
uint64_t gfxFrontCpuDeltaNs(uint64_t prev_ns, uint64_t cur_ns);

// ---- Always-on CPU counters summary, structured JSON output & frames.tsv ----

// Offline library and stage cache counters come from metal.c and gfx_pso.c.
void shaderMetallibCounters(uint64_t out[4]); // [mem_hits, disk_hits, compiles, failed]
void gfxStageCacheCounters(uint64_t out[2]);  // [hits, misses]
uint64_t gfxStageCacheSpecMisses(void);        // of misses, speculative (idle boot-CS prewarm) ones
// Shutdown stops new idle work and lets existing compiles finish.
void gfxPsoIdleCsHalt(void);
void gfxPsoIdleCsLog(const char *tag);
// Report time spent waiting for the shader converter by priority class.
void gfxPsoConvLog(const char *tag);
// recording-time background pools' non-urgent cap (g_bg_normal_max, gfx_cmdlist.c).
typedef struct {
  uint32_t normal_max;      // effective cap (16 = legacy: uncapped, no QoS demotion, no promote override)
  int legacy;
  uint32_t normal_active;   // counted non-urgent jobs in flight now
  uint64_t capped;          // general-worker pops deferred because the cap was full (once per pop attempt)
  uint64_t boosts;          // USER_INTERACTIVE overrides applied to a promoted in-flight compile
} GfxBgPsoNormalCapStats;
void gfxBgPsoNormalCapStats(GfxBgPsoNormalCapStats *out);
// Tests only: force the cap (1..15; >= 16 legacy; 0 = back to the default of 2).
void gfxBgPsoNormalMaxForTest(uint32_t max);

typedef struct {
  uint64_t frames_submitted;
  uint64_t frames_displayed;
  uint64_t frames_replaced;
  uint64_t exec_faults;
  uint64_t exec_failed_tickets;
  uint64_t exec_descriptor_faults;
  uint64_t draws_dropped;
  uint64_t live_budget_skipped, live_budget_stipple_skipped, live_budget_fallback_skipped, live_budget_wait_ns;
  uint64_t dispatches_dropped;
  uint64_t host_only_commits;
  uint64_t copy_desc_oversize;
  uint64_t metal_peak_bytes;
  uint64_t host_rss_peak_bytes;
  uint64_t cold_pso_compiles;            // demand paths only (idle prewarm's in idle_prewarm_compiles)
  uint64_t stage_cache_misses;           // likewise (idle prewarm's in idle_prewarm_stage_misses)
  uint64_t idle_prewarm_compiles, idle_prewarm_stage_misses, exec_exit_skipped_tickets;
  uint64_t metallib_compiles;
  uint64_t guest_page_faults;
  uint64_t max_exec_lag;
  uint64_t longest_commit_gap_ms;
  uint64_t present_dropped;
  uint64_t pacer_tokens_minted;
  uint64_t pacer_unimpl_total;
  uint64_t pacer_do_not_wait_drops;
  uint64_t pacer_handoff_wedge_recoveries;
  uint64_t pacer_present_wedge_recoveries;
  uint64_t pacer_ring_evictions;
  uint64_t pacer_flip_null_token_calls;
  uint32_t pacer_max_in_flight;
  uint32_t pacer_unimpl_mask;
  uint32_t tripwire_gen_mis;
  uint32_t tripwire_dummy;
  uint32_t tripwire_foreign;
  uint32_t tripwire_uav_drop;
  // Shader stages of this run that contain the check. 0: nothing could have raised the counter, so it is written as
  // "not measured" and never as 0. Stages from the MSC route and the shader pack never contain them.
  uint64_t tripwire_stages, fault_trap_stages;
  uint64_t async_pso_skipped;
  uint64_t draws_not_drawn;   // draws_dropped plus the three kinds left out while a pipeline was missing
  int drops_measured;         // the graphics device answered; without it the drop and skip fields say "not measured"
} GfxAlwaysOnSummary;
// Count stages compiled with GPU tripwires and fault traps, in that order.
void gfxCheckedStages(uint64_t out[2]);

typedef struct {
  uint64_t f;
  uint64_t d;
  double wall_ms;
  double ugpu_ms;
  double span_ms;
  double gpu_sum_ms;
  uint64_t gpu_cnt;
  double gpu_wait_ms;
  uint64_t gpu_wait_cnt;
  double readback_ms;
  uint64_t readback_cnt;
  double mapsync_ms;
  uint64_t mapsync_cnt;
  double pso_ms;
  uint64_t pso_cnt;
  double tex_conv_ms;
  uint64_t tex_conv_cnt;
  uint64_t tex_conv_jobs;   // Total conversion jobs from both systems.
  double present_ms;
  double render_cpu_ms;
  double guest_cpu_ms;
  double settle_ms;
  uint64_t settle_cnt;
  double blk_ms;
  uint64_t blk_cnt;
  uint64_t drain_cnt;
  uint64_t drain_edits;
  uint64_t enc;
  uint64_t bar;
  uint64_t disp;
  uint64_t flt;
  double mtl_gb;
  double rss_gb;
  double ring_pool_mb;
  double ring_flt_mb;
  int has_displayed;
  uint64_t displayed;
  double cadence_ms;
  uint64_t drops;
  uint32_t tw_gen;
  uint32_t tw_dummy;
  uint32_t tw_foreign;
  uint32_t tw_uav;
  uint64_t exec_fault;
  // Compile time on the executor is part of pso_ms. Keep these columns after exec_fault.
  double pso_exec_ms;
  double pso_gate_ms;
  uint64_t nb_sync_n;
  uint64_t conv_jobs[6], conv_bytes[6];   // by XnConvSrc (xn_prof.h)
  // Draws left out since the row before because their pipeline was not built yet (gfxFrontFrameSkips): all of those left
  // out at submit, the stippled ones among them, and separately those left out while encoding (legacy form not built).
  uint64_t skip_draws, skip_stipple, skip_legacy;
} GfxFrameTsvRow;

// The run totals the rows so far add up to.
typedef struct { uint64_t draws, stipple, legacy; } GfxSkipsSeen;
// Puts the growth of the run totals since the last row into row. Rows always add up to the highest totals handed in: a
// present without a row leaves its skips to the next row, and a row written out of order adds nothing twice.
void gfxFrontFrameSkips(GfxSkipsSeen *seen, const GfxDropCounts *total, GfxFrameTsvRow *row);

int gfxFrontWriteCountersJson(FILE *fp,
                              const GfxPacingTable *pacing,
                              const GfxConsoleStateCounters *console_state,
                              const GfxPageMapCounters *page_map,
                              const GfxPixCounters *pix,
                              const GfxAlwaysOnSummary *summary);
int gfxFrontWriteCountersFile(const char *path,
                              const GfxPacingTable *pacing,
                              const GfxConsoleStateCounters *console_state,
                              const GfxPageMapCounters *page_map,
                              const GfxPixCounters *pix,
                              const GfxAlwaysOnSummary *summary);
int gfxFrontWriteFramesTsvHeader(FILE *fp);
int gfxFrontWriteFramesTsvRow(FILE *fp, const GfxFrameTsvRow *row);

// ---- GPU 160x90 thumbnail wire format (XNTB v1, little-endian) & 64-frame flash ring ----

enum {
  GFX_THUMB_WIDTH                 = 160u,
  GFX_THUMB_HEIGHT                = 90u,
  GFX_THUMB_PIXELS_BYTES          = 160u * 90u * 3u, // 43200B interleaved [Y, Cb, Cr]
  GFX_THUMB_FILE_HDR_SIZE         = 32u,
  GFX_THUMB_REC_HDR_SIZE          = 64u,
  GFX_THUMB_REC_BYTES             = 64u + 43200u,    // 43264B per presented frame
  GFX_THUMB_VERSION               = 1u,
  GFX_THUMB_COLORSPACE_BT601_FULL = 1u,              // Y = 0.299R + 0.587G + 0.114B
  GFX_THUMB_FLAG_HDR              = 1u << 0,
  GFX_THUMB_FLAG_HAS_UI           = 1u << 1,
  GFX_THUMB_FLAG_DETECTOR_HIT     = 1u << 2,
  GFX_THUMB_FLAG_NOT_FINITE       = 1u << 3,   // a brightness figure of this record was not a number; it is stored as 0
  GFX_THUMB_FLAG_ALL_KNOWN        = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3),
  GFX_TILE_COLS                   = 16u,
  GFX_TILE_ROWS                   = 9u,
  GFX_TILE_COUNT                  = 144u,
  GFX_FLASH_RING_CAP              = 64u,
  GFX_FLASH_EVENT_THUMBS_MAX      = 16u,
  GFX_FLASH_ROW_HIST_MAX          = 256u,
  GFX_THUMB_GAMEPLAY_MIN_DRAWS    = 50u,
};

enum {
  GFX_DETECT_NONE     = 0u,
  GFX_DETECT_BLACK    = 1u << 0,
  GFX_DETECT_FLASH    = 1u << 1,
  GFX_DETECT_NAN_INF  = 1u << 2,
  GFX_DETECT_NEON     = 1u << 3,
  GFX_DETECT_TRIPWIRE = 1u << 4,
  GFX_DETECT_ALL_KNOWN = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4),
};

// All multi-byte fields in XNTB v1 are explicitly little-endian; reserved[3] is always zero-filled.
typedef struct {
  char     magic[4];       // "XNTB"
  uint32_t version;        // 1 (LE)
  uint32_t width;          // 160 (LE)
  uint32_t height;         // 90 (LE)
  uint32_t record_bytes;   // 43264 (LE)
  uint32_t colorspace;     // 1 = BT.601 full-range YCbCr8 (LE)
  uint64_t flags;          // 0 (LE)
} GfxThumbFileHeader;

typedef struct {
  uint64_t frame_id;           // PresentX frame number (LE)
  uint64_t displayed_frame_id; // presenter displayed count (0 if headless) (LE)
  uint64_t ticket;             // exec committed ticket (LE)
  uint32_t src_w;              // source presented texture width (LE)
  uint32_t src_h;              // source presented texture height (LE)
  uint32_t nan_inf_count;      // full-res NaN/Inf texel count from GPU compute (LE)
  float    saturated_frac;     // full-res neon/saturated fraction from GPU compute (LE IEEE-754)
  float    mean_luma;          // active ROI mean luma [0..255] (LE IEEE-754)
  float    laplacian_var;      // center-crop Laplacian variance (LE IEEE-754)
  uint32_t flags;              // GFX_THUMB_FLAG_* (LE)
  uint32_t reserved[3];        // ALWAYS zero-filled (LE)
} GfxThumbFrameHeader;

_Static_assert(sizeof(GfxThumbFileHeader) == GFX_THUMB_FILE_HDR_SIZE, "GfxThumbFileHeader ABI mismatch");
_Static_assert(sizeof(GfxThumbFrameHeader) == GFX_THUMB_REC_HDR_SIZE, "GfxThumbFrameHeader ABI mismatch");

typedef struct {
  uint32_t counts[4];
  uint32_t delta[4];
  uint32_t first_op[4];
  uint32_t first_row[4];
  uint32_t first_aux0[4];
  uint32_t first_aux1[4];
  char     row_history[GFX_FLASH_ROW_HIST_MAX];
} GfxFlashTripwireInfo;

typedef struct {
  uint64_t frame_id;
  uint64_t displayed_frame_id;
  uint64_t ticket;
  uint64_t draws;
  uint32_t flags;
  uint32_t has_tw; // 1 when tw is valid for frame_id; 0 on ring-miss (preserves baseline)
  GfxFlashTripwireInfo tw;
  GfxAlwaysOnSummary summary;
} GfxThumbFrameMeta;

static inline const GfxFlashTripwireInfo *gfxThumbFrameMetaTw(const GfxThumbFrameMeta *m) {
  return (m && m->has_tw) ? &m->tw : NULL;
}

typedef struct {
  GfxThumbFrameHeader  hdr;
  uint8_t              ycbcr[GFX_THUMB_PIXELS_BYTES];
  float                tile_luma[GFX_TILE_COUNT];
  float                tile_dark_frac[GFX_TILE_COUNT];
  uint8_t              tile_bad[GFX_TILE_COUNT];   // 1: brightness, 2: dark share was not a number; stored as 0 for the detectors, reported by name
  GfxFlashTripwireInfo tw;
  uint64_t             draws;
  int                  gameplay_seen;
} GfxFlashEntry;

typedef struct {
  uint32_t hit_mask;         // GFX_DETECT_* bitmask (0 = clean)
  uint64_t hit_frame_id;     // frame where hit occurred
  uint32_t hit_ring_pos;     // index in ring->entries[]
  uint32_t flash_tiles;      // tiles below 25% of agreeing 4-neighbor median
  uint32_t changed_tiles;    // tiles changed vs neighbor median (cut guard < 72)
  uint32_t worst_tile;       // tile index [0..143] of worst drop
  float    worst_tile_luma;
  float    worst_tile_med;
} GfxDetectResult;

typedef struct {
  GfxFlashEntry *entries;    // heap array of GFX_FLASH_RING_CAP entries
  uint64_t       total_pushed;
  uint32_t       count;      // min(total_pushed, GFX_FLASH_RING_CAP)
  uint32_t       head;       // next write slot in [0, GFX_FLASH_RING_CAP)
  int            gameplay_seen;
  uint32_t       events_dumped;
  uint32_t       prev_tw_counts[4];
  uint64_t       flash_checks_run;
} GfxFlashRing;

int gfxThumbWriteFileHeader(FILE *fp);
int gfxDxgiFormatIsHdr(uint32_t dxgi_fmt);
int gfxThumbReadFileHeader(FILE *fp, GfxThumbFileHeader *out);
int gfxThumbWriteRecord(FILE *fp, const GfxThumbFrameHeader *hdr,
                        const uint8_t ycbcr[GFX_THUMB_PIXELS_BYTES]);
int gfxThumbReadRecord(FILE *fp, GfxThumbFrameHeader *out_hdr,
                       uint8_t out_ycbcr[GFX_THUMB_PIXELS_BYTES]);

void gfxThumbComputeStats(const uint8_t ycbcr[GFX_THUMB_PIXELS_BYTES],
                          const uint32_t *gpu_tile_dark,
                          const uint32_t *gpu_tile_pixels,
                          float *out_mean_luma,
                          float *out_laplacian_var,
                          float out_tile_luma[GFX_TILE_COUNT],
                          float out_tile_dark_frac[GFX_TILE_COUNT]);

int  gfxFlashRingInit(GfxFlashRing *ring);
void gfxFlashRingDestroy(GfxFlashRing *ring);
const char *gfxDetectReasonName(uint32_t hit_mask);
int gfxFlashRingPush(GfxFlashRing *ring,
                     const GfxThumbFrameHeader *hdr,
                     const uint8_t ycbcr[GFX_THUMB_PIXELS_BYTES],
                     const float tile_luma[GFX_TILE_COUNT],
                     const float tile_dark_frac[GFX_TILE_COUNT],
                     const GfxFlashTripwireInfo *tw,
                     uint64_t draws,
                     GfxDetectResult *out_immediate,
                     GfxDetectResult *out_flash);
int gfxFlashDumpEvent(const GfxFlashRing *ring,
                      const char *events_dir,
                      const GfxDetectResult *det,
                      const GfxAlwaysOnSummary *summary,
                      char *out_json_path, size_t json_cap,
                      char *out_thumbs_path, size_t thumbs_cap);

// ---- Frame pacer with two frames in flight ----

enum {
  GFX_PACER_MAX_IN_FLIGHT                = 2u,          // N = 2 fixed (never derived from SetFrameIntervalX period)
  GFX_PACER_RING_CAP                     = 64u,         // power-of-2 active/recent frame tracking slots
  GFX_PACER_COMPLETED_CAP                = 256u,        // power-of-2 completed token ring for exact DISPLAY_FLIP match
  GFX_PACER_HANDOFF_TIMEOUT_MS           = 2000u,       // bounded windowed handoff deadline after gpu_done
  GFX_PACER_PRESENT_BACKSTOP_MS          = 10000u,      // bounded BeginPresent backstop against silent exec stall
  GFX_PACER_HR_S_OK                      = 0u,
  GFX_PACER_HR_S_FALSE                   = 1u,
  GFX_PACER_HR_RETRY                     = 2u,          // internal: TryBeginPresent lost capacity race; re-wait unlocked
  GFX_PACER_HR_E_INVALIDARG              = 0x80070057u,
  GFX_PACER_HR_DXGI_ERROR_DEVICE_REMOVED = 0x887A0005u,
  GFX_PACER_HR_DXGI_ERROR_WAS_STILL_DRAWING = 0x887A000Au,
  GFX_PACER_TIMEOUT_INFINITE             = 0xFFFFFFFFu,
};

enum {
  GFX_PACER_UNIMPL_INTERVAL_60FPS_PLUS   = 1u << 0,
  GFX_PACER_UNIMPL_INTERVAL_OUTPUT       = 1u << 1,
  GFX_PACER_UNIMPL_INTERVAL_INVALID      = 1u << 2,
  GFX_PACER_UNIMPL_SCHED_VBLANK          = 1u << 3,
  GFX_PACER_UNIMPL_SCHED_OFFSET          = 1u << 4,
  GFX_PACER_UNIMPL_SCHED_ANCILLARY       = 1u << 5,
  GFX_PACER_UNIMPL_SCHED_DISABLE_SIGNAL  = 1u << 6,
  GFX_PACER_UNIMPL_SCHED_INVALID         = 1u << 7,
  GFX_PACER_UNIMPL_WAIT_VBLANK           = 1u << 8,
  GFX_PACER_UNIMPL_WAIT_ANCILLARY        = 1u << 9,
  GFX_PACER_UNIMPL_WAIT_ALL              = 1u << 10,
  GFX_PACER_UNIMPL_WAIT_PROC_NON_ORIGIN  = 1u << 11,
  GFX_PACER_UNIMPL_WAIT_INVALID          = 1u << 12,
  GFX_PACER_UNIMPL_WAIT_FLIP_UNPRESENTED = 1u << 13,
  GFX_PACER_UNIMPL_PRESENT_IMMEDIATE     = 1u << 14,
  GFX_PACER_UNIMPL_PRESENT_PERSIST       = 1u << 15,
  GFX_PACER_UNIMPL_PRESENT_DISABLE_VRR   = 1u << 16,
  GFX_PACER_UNIMPL_PRESENT_UNKNOWN_FLAGS = 1u << 17,
  GFX_PACER_UNIMPL_PRESENT_EXTRA_PLANES  = 1u << 18,
  GFX_PACER_UNIMPL_PRESENT_ZERO_PLANES   = 1u << 19,
  GFX_PACER_UNIMPL_PRESENT_PLANE_MODE    = 1u << 20,
  GFX_PACER_UNIMPL_WAIT_FLIP_NULL_IDLE   = 1u << 21,
  GFX_PACER_UNIMPL_PRESENT_COLOR_SCALE   = 1u << 22,
};

typedef struct {
  uint64_t pace_seq;        // monotonic 1..∞ GPU completion fence sequence
  uint64_t token;           // Console frame pipeline token carried by this frame (0 if null)
  uint64_t frame_no;        // PresentX frame_no (exact windowed presenter handoff key)
  uint64_t accepted_ns;     // CLOCK_UPTIME_RAW timestamp at slot acceptance
  uint64_t gpu_done_ns;     // CLOCK_UPTIME_RAW timestamp when gpu_done became 1
  uint8_t  active;          // 1 while accepted and consuming in_flight capacity
  uint8_t  fence_in_flight; // 1 while per-slot ExecFence signal is still pending (prevents premature fence reuse)
  uint8_t  gpu_done;        // 1 once GPU completion reached pace_seq
  uint8_t  presented_done;  // 1 once presenter handoff done (or !need_handoff)
  uint8_t  need_handoff;    // 1 iff windowed + presented planes
} GfxPacerSlot;

typedef struct {
  uint32_t max_in_flight_limit;    // always GFX_PACER_MAX_IN_FLIGHT (2)
  uint32_t current_in_flight;
  uint32_t max_in_flight_observed;
  uint32_t has_window;
  uint64_t tokens_minted;
  uint64_t origin_ok;
  uint64_t origin_timeout_poll;
  uint64_t origin_premature_tokens;
  uint64_t origin_waits;
  uint64_t flip_ok;
  uint64_t flip_timeout;
  uint64_t flip_waits;
  uint64_t flip_null_token_calls;
  uint64_t presents_accepted;
  uint64_t presents_waited;
  uint64_t presents_do_not_wait;
  uint64_t do_not_wait_drops;
  uint64_t frames_completed;
  uint64_t presents_failed;
  uint64_t handoff_wedge_recoveries;
  uint64_t present_wedge_recoveries;
  uint64_t ring_evictions;
  uint64_t unimpl_total;
  uint32_t unimpl_mask;            // bitmask of GFX_PACER_UNIMPL_* categories seen
} GfxFramePacerStats;

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t  cv;
  _Atomic int     initialized;
  int             shutting_down;
  int             has_window;
  int             decouple_handoff;
  uint32_t        handoff_timeout_ms;
  uint32_t        present_backstop_ms;
  uint32_t        interval_us;
  uint32_t        period;
  uint8_t         scheduled_origin;
  uint8_t         scheduled_flip;
  uint64_t        next_token;
  uint64_t        pending_token;
  uint8_t         pending_premature;
  uint64_t        next_seq;
  uint64_t        last_gpu_done_seq;
  uint64_t        contiguous_completed_token;
  uint64_t        completed_tokens[GFX_PACER_COMPLETED_CAP];
  uint32_t        completed_head;
  uint32_t        completed_count;
  uint64_t        contiguous_completed_seq;
  uint64_t        completed_seqs[GFX_PACER_COMPLETED_CAP];
  uint32_t        completed_seq_head;
  uint32_t        completed_seq_count;
  uint64_t        failed_seqs[GFX_PACER_COMPLETED_CAP];
  uint64_t        failed_tokens[GFX_PACER_COMPLETED_CAP];
  uint32_t        failed_head;
  uint32_t        failed_count;
  uint32_t        in_flight;
  uint32_t        max_in_flight_observed;
  GfxPacerSlot    slots[GFX_PACER_RING_CAP];
  uint64_t        tokens_minted;
  uint64_t        origin_ok;
  uint64_t        origin_timeout_poll;
  uint64_t        origin_premature_tokens;
  uint64_t        origin_waits;
  uint64_t        flip_ok;
  uint64_t        flip_timeout;
  uint64_t        flip_waits;
  uint64_t        flip_null_token_calls;
  uint64_t        presents_accepted;
  uint64_t        presents_waited;
  _Atomic uint64_t presents_do_not_wait;
  _Atomic uint64_t do_not_wait_drops;
  uint64_t        frames_completed;
  uint64_t        presents_failed;
  uint64_t        handoff_wedge_recoveries;
  uint64_t        present_wedge_recoveries;
  uint64_t        ring_evictions;
  uint64_t        unimpl_total;
  uint32_t        unimpl_mask;
  uint32_t        unimpl_logged_mask;
  uint32_t        diag_logged_mask;
  uint8_t         ema_origin_paced;   // SHOW_EVEN has held this frame in WaitFrameEventX(ORIGIN) already
} GfxFramePacer;

int      gfxFramePacerInit(GfxFramePacer *p, int has_window);
void     gfxFramePacerSetHasWindow(GfxFramePacer *p, int has_window);
void     gfxFramePacerSetDecoupleHandoff(GfxFramePacer *p, int enable);
void     gfxFramePacerSetTimeouts(GfxFramePacer *p, uint32_t handoff_timeout_ms, uint32_t present_backstop_ms);
void     gfxFramePacerDestroy(GfxFramePacer *p);
void     gfxFramePacerShutdown(GfxFramePacer *p);
void     gfxFramePacerNoteUnimpl(GfxFramePacer *p, uint32_t bit, const char *detail,
                                 char *unimpl_buf, size_t unimpl_cap);
void     gfxFramePacerNoteDoNotWaitDrop(GfxFramePacer *p);
uint32_t gfxFramePacerSetInterval(GfxFramePacer *p, uint32_t interval_us, uint32_t period,
                                  uint32_t flags, int has_output,
                                  char *unimpl_buf, size_t unimpl_cap);
uint32_t gfxFramePacerScheduleEvent(GfxFramePacer *p, uint32_t event_type, uint32_t offset_us,
                                    int has_ancillary, uint32_t ancillary_count, uint32_t flags,
                                    char *unimpl_buf, size_t unimpl_cap);
uint32_t gfxFramePacerWaitEvent(GfxFramePacer *p, uint32_t event_type, uint32_t timeout_ms,
                                int has_ancillary, uint32_t ancillary_count, uint32_t flags,
                                int has_token_ptr, uint64_t *in_out_token, int *out_token_written,
                                char *unimpl_buf, size_t unimpl_cap);
uint32_t gfxFramePacerWaitPresentCapacity(GfxFramePacer *p, uint32_t present_flags,
                                          char *unimpl_buf, size_t unimpl_cap);
uint32_t gfxFramePacerTryBeginPresent(GfxFramePacer *p, uint64_t token, uint64_t frame_no,
                                      uint32_t present_flags, int need_handoff,
                                      uint64_t *out_pace_seq, uint32_t *out_slot_idx,
                                      char *unimpl_buf, size_t unimpl_cap);
void     gfxFramePacerCancelPresent(GfxFramePacer *p, uint64_t pace_seq);
void     gfxFramePacerFailPresent(GfxFramePacer *p, uint64_t pace_seq);
void     gfxFramePacerMarkGpuDone(GfxFramePacer *p, uint64_t completed_seq);
void     gfxFramePacerMarkPresented(GfxFramePacer *p, uint64_t frame_no);
void     gfxFramePacerGetStats(GfxFramePacer *p, GfxFramePacerStats *out);

// ---- Real O(1) executor queue/ticket lag & commit-gap tracker ----
// Uses exact non-READ queued item count from execQueuedCount() rather than cross-queue
// (arrivals - running_arrival) sequence drift from held future-frame WAIT_LABELs.
static inline uint64_t gfxFrontExecTicketLag(uint64_t committed_ticket, uint64_t ended_ticket) {
  return (committed_ticket >= ended_ticket) ? (committed_ticket - ended_ticket) : 0ull;
}

static inline uint64_t gfxFrontExecLag(uint64_t queued_count,
                                       uint64_t committed_ticket, uint64_t ended_ticket) {
  uint64_t t_lag = gfxFrontExecTicketLag(committed_ticket, ended_ticket);
  return queued_count > t_lag ? queued_count : t_lag;
}

// Count queued work toward commit-gap only when the executor is actively running an item
// (running_arrival > 0); when running_arrival == 0, any remaining queued items are legitimately
// held (e.g. future-frame WAIT_LABELs) and the executor is not stalled mid-commit.
static inline uint64_t gfxFrontExecActiveQueued(uint64_t queued_count, uint64_t running_arrival) {
  return (running_arrival > 0ull) ? queued_count : 0ull;
}

typedef struct {
  uint64_t last_commit;
  uint64_t gap_start_ns;
  int      active;
} GfxCommitGapTracker;

// Sample commit progress at now_ns (e.g. 500ms heartbeat sub-loop).
// Measures elapsed ms without a commit advance ONLY while work is actively queued (q_lag > 0),
// starting the timer on the first queued sample so preceding idle time is never counted.
static inline uint64_t gfxFrontCommitGapSampleMs(GfxCommitGapTracker *tr,
                                                 uint64_t committed_ticket,
                                                 uint64_t q_lag,
                                                 uint64_t now_ns) {
  if (!tr) return 0ull;
  if (q_lag == 0ull) {
    tr->last_commit = committed_ticket;
    tr->gap_start_ns = 0ull;
    tr->active = 0;
    return 0ull;
  }
  if (!tr->active || committed_ticket != tr->last_commit) {
    tr->last_commit = committed_ticket;
    tr->gap_start_ns = now_ns;
    tr->active = 1;
    return 0ull;
  }
  return (now_ns > tr->gap_start_ns) ? ((now_ns - tr->gap_start_ns) / 1000000ull) : 0ull;
}

// ---- Live capture checks ----
// Allow staging publication ONLY when every unchecked record is documented MSAA
// unsupported initial coverage (unchecked == unchecked_msaa); fail closed on ANY
// non-MSAA unchecked record (unchecked > unchecked_msaa) or corrupted counts
// (unchecked < unchecked_msaa).
static inline int gfxFrontCaptureUncheckedAllowed(uint32_t unchecked, uint32_t unchecked_msaa) {
  return unchecked == unchecked_msaa;
}

// ---- Limit on pending page maps ----
// Limit pending MAPS requests to avoid quadratic scans of rt->cpm_pending during startup.
// Count title queue requests separately so their waits cannot block the MAPS queue.
// Skip the limit while capture holds the gate because PresentX must run to release it.
#define GFX_FRONT_ASYNC_MAP_MAX_PENDING 128u

static inline int gfxFrontAsyncMapShouldWait(uint32_t async_pending, uint32_t limit,
                                             int stopping, int exec_dead,
                                             int capture_paused) {
  if (stopping || exec_dead || capture_paused || limit == 0u) return 0;
  return async_pending >= limit ? 1 : 0;
}

static inline uint32_t gfxFrontAsyncMapDec(uint32_t async_pending) {
  return async_pending > 0u ? (async_pending - 1u) : 0u;
}

// ---- Per-queue FIFO order tickets, unlocked pre-wait, & teardown worker quiesce ----
enum {
  GFX_PSO_PREWAIT_INLINE_CAP = 64u,
  GFX_PSO_DEFERRED_LOG_CAP   = 64u,
  GFX_PSO_LOG_TAG_USE        = 1u,
  GFX_PSO_LOG_TAG_WAIT       = 2u,
  GFX_PSO_LOG_TAG_TIMEOUT    = 3u,
  GFX_PSO_LOG_TAG_SUBMIT_FAIL = 4u,
};
typedef struct {
  void *pso;
  uint32_t is_rect;
  uint8_t timed_out;
} GfxPsoPreWaitItem;
typedef struct {
  uint8_t tag;      // GFX_PSO_LOG_TAG_*
  uint8_t pso_kind; // 0=GFX, 1=MS, 2=CS
  uint8_t is_rect;
  uint8_t _pad0;
  uint32_t handle;
  uint32_t aux;     // timeout_ms (TIMEOUT) or fail_list (SUBMIT_FAIL)
  uint32_t aux2;    // nwait (TIMEOUT) or fail_cnt (SUBMIT_FAIL)
  uint64_t seq;     // X11 seq (USE/WAIT)
  uint64_t ns0;     // now_ns (USE), wait_ns (WAIT/TIMEOUT)
  uint64_t ns1;     // created_ns (USE), total_wait_ns (WAIT)
  const void *pso;
} GfxPsoDeferredLog;
typedef struct {
  int has_timeout;
  GfxPsoDeferredLog timeout_entry; // dedicated slot: NEVER crowded out by X11 USE/WAIT entries
  GfxPsoDeferredLog entries[GFX_PSO_DEFERRED_LOG_CAP];
  GfxPsoDeferredLog *extra;        // overflow growth ONLY if >64 X11 entries; freed in FlushLogs
  uint32_t count;
  uint32_t extra_count;
  uint32_t extra_cap;
  uint32_t dropped;
  uint32_t strict_len;
  char strict_wait[1600];           // finished [PSO_STRICT_WAIT] lines
} GfxPsoLogBuf;
typedef struct {
  int timed_out;
  int compile_failed;
  int error_code;     // non-zero errno on pre-wait allocation/setup failure (distinct from ready/timeout)
  int need_refusal_fault;
  uint32_t timeout_ms;
  uint32_t refused_ops;
  uint64_t wait_ns;
  uint64_t dropped_draws;
  uint64_t dropped_disps;
  const void *timed_out_pso;
  int timed_out_compute;
  int timed_out_mesh;
  uint32_t timed_out_is_rect;
  const void *fail_pso;
  uint32_t fail_cnt;
  uint32_t fail_kind;
  int fail_mesh;
  uint32_t fail_rect;
  uint32_t fail_list;
  GfxPsoPreWaitItem items_inline[GFX_PSO_PREWAIT_INLINE_CAP]; // zero-malloc inline timeout snapshot (<=64 items)
  GfxPsoPreWaitItem *items_heap;   // non-NULL ONLY when nitems > GFX_PSO_PREWAIT_INLINE_CAP
  uint32_t nitems;
  GfxPsoLogBuf logs;               // deferred stderr log lines emitted strictly after order_turn release
} GfxPsoPreWait;

// Per-queue FIFO order tickets: reserve BEFORE unlocked PSO pre-wait and wait for turn STRICTLY
// OUTSIDE present_submit_mu and cap_v2_rwlock (DAG: order_turn -> present_submit_mu -> cap_v2_rwlock
// -> q->submit_mu -> d->queue_mu -> {gfxLock, tex.big}). PresentX holds present_submit_mu ONLY for
// its short non-blocking submission section and releases BOTH present_submit_mu and order_turn
// before any blocking pace-fence / capture-gate wait, keeping sibling queues & Signal deadlock-free.
uint64_t gfxQueueOrderReserve(void *inner_queue);
void     gfxQueueOrderWait(void *inner_queue, uint64_t turn);
int      gfxQueueOrderTryAcquire(void *inner_queue, uint64_t *out_turn);
void     gfxQueueOrderRelease(void *inner_queue, uint64_t turn);
uint64_t gfxQueueOrderReserveXs(void *xs_queue);
void     gfxQueueOrderWaitXs(void *xs_queue, uint64_t turn);
int      gfxQueueOrderTryAcquireXs(void *xs_queue, uint64_t *out_turn);
void     gfxQueueOrderReleaseXs(void *xs_queue, uint64_t turn);

// Unwrap XS command lists into caller-owned bounded storage (zero malloc) and clear pending waits on refusal.
void gfxQueueUnwrapListsXs(uint32_t n, void *const *xs_lists, void **out_inner);
void gfxQueueClearPendingWaitsXs(uint32_t n, void *const *xs_lists);

// Wait for unready PSOs on inner/XS command lists strictly OUTSIDE cap_v2_rwlock & q->submit_mu.
// Performs ZERO synchronous stderr I/O while order_turn is held; caller invokes gfxQueuePreWaitFlushLogs
// strictly AFTER releasing order_turn (and cap_v2_rwlock).
// Returns:
//   1  all referenced PSOs reached terminal state before deadline (proceed with ExecuteCommandLists)
//   0  K26 timeout (enter cap_v2_rwlock and invoke gfxQueueRefusePreWaitTimeout)
//  <0  negative errno error (never fall through into waiting under cap_v2_rwlock; refuse batch)
int  gfxQueuePreWaitPsos(void *inner_queue, uint32_t n, void *const *inner_lists, GfxPsoPreWait *out_pw);
void gfxQueueRefusePreWaitTimeout(void *inner_queue, uint32_t n, void *const *inner_lists, GfxPsoPreWait *pw);
void gfxQueuePreWaitFlushLogs(void *inner_queue, GfxPsoPreWait *pw);
// Release all held PSO refs, items_heap, and deferred log buffers on a GfxPsoPreWait snapshot
// without committing a refusal or emitting logs/callbacks (used when teardown closes admission).
void gfxQueuePreWaitDiscard(GfxPsoPreWait *pw);

// Mark device PSO pools quiesced, drain/join all background PSO workers, stop the deferred-VA flusher
// and synchronously flush deferred VA unmaps targeting `dev` BEFORE execDestroy/texDestroy/memDestroy
// tear down backend objects.
void gfxDeviceQuiescePsoWorkers(void *dev);

// Queue the DirectStorage fence signal after all preceding MAINT conversions.
// gfxFenceSignalMaint: legacy unowned signal (consumes the oldest unowned MAINT conversion failure).
// gfxFenceSignalMaintOwned: fails iff one of its own execConvertMaintOwned seqs [own_lo, own_hi] failed
// (own_lo == 0: owns no conversion).
// gfxFenceCanSignalMaint: returns 1 iff `fence` (raw GfxFence or GfxXsFence wrapper) targets a live Exec MAINT queue.
int gfxFenceCanSignalMaint(void *fence);
HRESULT gfxFenceSignalMaint(void *fence, uint64_t value);
HRESULT gfxFenceSignalMaintOwned(void *fence, uint64_t value, uint64_t own_lo, uint64_t own_hi);

// ---- Automatic shader-cache precompile (freshness check, stamp, progress, cancel) ----
// <cache_dir>/precompile_stamp.json (version 1) records the compiler identity a precompile ran under. A launch whose
// current identity (gpuc / msc build ids, STAGE_CACHE_VER, auto fingerprint) differs from the stamp precompiles the
// worklist before booting. Worklist growth alone never invalidates the stamp (gameplay appends to worklist.xnw).
// the stamp also records the shader pack it was precompiled with ("pack_sha256" = SHA-256 of <pack>/pack.json,
// "none" without one) and "stock_covered" (the stock pipelines of the worklist were precompiled too: any pack-less
// precompile, or a pack precompile layered on a stamp of the same compiler identity that already covered stock). A
// stamp without these fields is a pack-less one. The pack never enters auto_fingerprint.
//   current pack none:  fresh iff identity matches and stock_covered.
//   current pack P:     fresh iff identity matches and pack_sha256 == sha(P); else XN_PC_STALE_PACK (incremental:
//                       stock stages / pipelines are archive hits, only pipelines holding a packed stage compile).
typedef enum { XN_PC_FRESH = 0, XN_PC_STALE_COMPILER = 1, XN_PC_NO_STAMP = 2, XN_PC_NO_WORKLIST = 3,
               XN_PC_STALE_PACK = 4, XN_PC_STALE_WORKLIST = 5 } XnPrecompileNeed;
typedef struct {
  XnPrecompileNeed need;
  char worklist_path[1024];
  char stamp_path[1024];
  char cur_gpuc_id[65];
  char cur_msc_id[65];
  char cur_fp[65];
  char prev_gpuc_id[65];
  char prev_msc_id[65];
  char prev_fp[65];
  uint32_t cur_stage_ver;
  uint32_t prev_stage_ver;
  uint64_t worklist_bytes;
  char shader_pack_dir[1024];   // "" = no pack (copied from gfxPrecompileCheckEx; precompile loads the same pack)
  char cur_pack_sha[65];        // "none" without a pack; "" when <pack>/pack.json is unreadable (XN_PC_STALE_PACK)
  char prev_pack_sha[65];       // stamp value ("none" when the stamp has no pack field)
  int prev_stock_covered;
  char reason[96];              // human-readable cause of a non-FRESH result
} XnPrecompileCheck;
// Worklist priority: override_worklist (non-empty), <cache_dir>/worklist.xnw, <cache_dir>/worklist_prewarm.xnw,
// <cache_dir>/worklist_combined.xnw; a candidate must be a non-empty regular file. Returns 0 (out->need set), or -1 on
// bad args. A stamp otherwise FRESH whose worklist_path names a lower-priority built-in worklist than the one picked
// is XN_PC_STALE_WORKLIST; growth of the stamped worklist never invalidates.
int gfxPrecompileCheck(const char *cache_dir, const char *override_worklist, XnPrecompileCheck *out);
// as gfxPrecompileCheck for a launch with --shader-pack shader_pack_dir (NULL / "" = none).
int gfxPrecompileCheckEx(const char *cache_dir, const char *override_worklist, const char *shader_pack_dir,
                         XnPrecompileCheck *out);
// 64-hex SHA-256 of <shader_pack_dir>/pack.json (which pins every .metallib, stock and ABI digest), or "none"
// for NULL / "". Pure file I/O (no Metal). Returns 1 on success, 0 (out_hex = "") when pack.json is unreadable.
int gfxShaderPackFingerprint(const char *shader_pack_dir, char out_hex[65]);
// 64-hex SHA-256 over gpuc/msc build ids, STAGE_CACHE_VER, toolchain version, resolved base flags and the
// XNATIVE_GPUC2 / XNATIVE_MSC_* env (the same base flags gfxWorklistPrecompile compiles with).
void gfxCurrentAutoPrecompileFp(char out_hex[65]);
uint32_t gfxStageCacheVersion(void);
// Atomically (mkostemp + rename) writes <cache_dir>/precompile_stamp.json for the CURRENT build. Returns 1 on success.
int gfxPrecompileWriteStamp(const char *cache_dir, const char *worklist_path, uint64_t worklist_bytes,
                            uint32_t expected, uint32_t compiled, uint32_t refused, uint32_t failed);
// as gfxPrecompileWriteStamp for a precompile that loaded shader_pack_dir (NULL / "" = none). Writes
// pack_sha256 / pack_dir / stock_covered (see XN_PC_STALE_PACK). Returns 0 when the pack's pack.json is unreadable.
int gfxPrecompileWriteStampEx(const char *cache_dir, const char *worklist_path, uint64_t worklist_bytes,
                              uint32_t expected, uint32_t compiled, uint32_t refused, uint32_t failed,
                              const char *shader_pack_dir);
// Parses a stamp file. Returns 1 iff it is complete valid JSON with version 1 and all four identity fields.
int gfxPrecompileReadStamp(const char *stamp_path, char gpuc_id[65], char msc_id[65], char fp[65], uint32_t *stage_ver);
// also returns pack_sha256 ("none" when absent) and stock_covered (absent: 1 iff pack_sha256 is "none").
int gfxPrecompileReadStampEx(const char *stamp_path, char gpuc_id[65], char msc_id[65], char fp[65], uint32_t *stage_ver,
                             char pack_sha[65], int *stock_covered);

typedef enum {
  XN_PC_PHASE_READING = 0, XN_PC_PHASE_COMPILING = 1, XN_PC_PHASE_FINISHING = 2,
  XN_PC_PHASE_DONE = 3, XN_PC_PHASE_CANCELLED = 4, XN_PC_PHASE_FAILED = 5
} XnPrecompilePhase;
typedef struct {
  XnPrecompilePhase phase;
  uint32_t done, total, ok, refused, failed, jobs;
  double elapsed_sec;
} XnPrecompileProgress;
typedef void (*XnPrecompileProgressFn)(const XnPrecompileProgress *p, void *ud);
// gfxWorklistPrecompile with a serialized, monotonic progress callback and a cancel flag polled while reading and
// before every item. Returns 0 success, 130 cancelled (no manifest, no stamp), 1 error, 2 bad args. The stamp is
// written whenever the archive sealed and the manifest was written; the final callback phase is DONE in that case
// even when individual items were refused/failed (rc stays 1 for those, as before), FAILED otherwise.
// shader_pack_dir (NULL / "" = none) is loaded into the precompile Exec exactly as gameplay's --shader-pack, and
// every item carries the runtime's guest hashes + MSC ABIs, so the packed replacement pipelines gameplay asks for are
// the ones archived. The stamp records the pack.
int gfxWorklistPrecompileEx(void *mtl_device, const char *worklist_path, const char *cache_dir, uint32_t jobs,
                            XnPrecompileProgressFn progress_cb, void *progress_ud, _Atomic int *cancel_flag,
                            const char *shader_pack_dir);

// Single shaders of another build in a running game (gfx_pso_live.inc). device: the game's; gen 0 puts the originals back.
int gfxShaderLive(void *device, uint32_t gen);
uint32_t gfxShaderLiveBusy(void);
void gfxShaderLiveStop(void);
int gfxCompileStageFile(const char *req, const char *out);
// The dispatches of --second-form (src/app/second_form_try.c). close comes after execDestroy.
typedef struct { void *(*open)(Exec *, Mem *, uint64_t guest); int (*look)(void *, ExecHandle own, ExecHandle both, int ready, char out[400]); void (*unmap)(void *); void (*close)(void *); } GfxSecondTry;
extern const GfxSecondTry g_second_try;
int gfxSecondFormFile(void *mtl_device, const char *path, const GfxSecondTry *);
int gfxStageKeysFromStdin(void);
#endif
