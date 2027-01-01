// gfx.h: title-facing D3D12 COM frontend on top of mem, tex, shader and exec.
#ifndef XNATIVE_GFX_H
#define XNATIVE_GFX_H
#include "exec.h"
#include "gfx_d3d12.h"
#include "gpu_abi.h"
#include "mem.h"
#include "shader.h"
#include "tex.h"

// ---- root-argument binding map: where each dword of a stage's user words comes from ----
enum { GFX_SRC_ZERO, GFX_SRC_CONST, GFX_SRC_VA_LO, GFX_SRC_VA_HI, GFX_SRC_TABLE,
       GFX_SRC_VIEW_LO, GFX_SRC_SAMPLER_LO, GFX_SRC_VB_LO, GFX_SRC_VB_HI };
enum { GFX_MAX_USER = 128, GFX_MAX_PARAMS = 64, GFX_MAX_CONSTS = 64, GFX_MAX_ELEMENTS = 32 };
typedef struct { uint8_t src, param; uint16_t index; } GfxBindWord;
typedef struct { uint32_t n; GfxBindWord w[GFX_MAX_USER]; } GfxBindMap;

typedef struct {
  // Per-stage binding map for a guest container. Return 1 and fill `map`, or 0 to use the default
  // root-signature-order map. This is the adapter point for gpuc's FSSM root-parameter records.
  int (*reflect)(void *ctx, const void *guest, size_t bytes, const ShaderReflect *, GfxBindMap *map);
  // Turns shaderCompile output into the library bytes ExecPipelineDesc wants. NULL passes ir_bytes through.
  // On success *out is malloc'd and owned by gfx.
  int (*link)(void *ctx, const ShaderOutput *, void **out, size_t *bytes, char why[96]);
  // Fatal contract violation. NULL => print and abort(). If it returns, the offending call fails.
  void (*fault)(void *ctx, const char *name, const char *detail);
  void (*log)(void *ctx, const char *line);             // NULL => stderr
  void (*set_event)(void *ctx, HANDLE event);           // SetEventOnCompletion; NULL => non-null HANDLE is E_NOTIMPL
  void *ctx;
  uint32_t queues, view_rows, sampler_rows;             // must equal ExecConfig's
  uint64_t timestamp_hz;                                // 0 => GetTimestampFrequency is E_NOTIMPL
  int lazy_pso;                                         // 1 => validate FSSM & state eagerly, defer Metal PSO compile to first draw/dispatch
  int async_pso;                                        // allow omission of proven raster-only cold draws
  int (*packed_shader)(Exec *, uint64_t guest_hash);     // 0 for every shader without a shader pack
} GfxConfig;

// `iid` may be any of IUnknown, ID3D12Object, ID3D12Device..Device2.
HRESULT gfxCreateDevice(Mem *, Tex *, Exec *, const GfxConfig *, REFIID iid, void **out);
// Wire ExecConfig.ended here (after memGpuEnded, if exec does not already call it). Safe from any thread.
void gfxEnded(void *device, uint64_t ticket, int failed);
// [twins refused SharedLinear by layout, usage, join, memory placement, Metal]; 0 when off.
void gfxSharedLinRej(void *device, uint64_t out[5]);
// ExecuteCommandLists' deferred resource retirement offloaded to the background
// worker: [backlogs offloaded, resources offloaded, backlogs drained inline, max backlog]; quiesce = wait the worker.
void gfxDeferResStats(uint64_t out[4]);
void gfxDeferResQuiesce(void);
int gfxSharedLinOn(void *device);
// [DISCARD] calls / honoured / pass_ended totals, printed once (later calls are no-ops).
void gfxDiscardReport(const char *why);
// submit-time raw-read exports (lists, jobs, collector growths past 64 jobs, batches past 128 written twins:
// both silent drops before) and the [RAW_EXPORT] line, printed once.
void gfxRawExportStats(uint64_t out[4]);
void gfxRawExportReport(const char *why);
// XNATIVE_TEXMEM=...-ownrow: a slot whose new texture's row is in use gets a row of its own, instead of a wait for the upload on the CPU
// (gfx_desc.c). Before the first descriptor is written. Report: [OWN_ROW].
typedef struct { uint64_t made, over_empty, refused, none_left, kept, resolved, dropped, again, most, live, reclaimed, back_by_copy, back_in_slot, raced; } GfxOwnRowStats;
void gfxOwnRows(void *device, int on);
void gfxOwnRowStats(void *device, GfxOwnRowStats *out);
// After an exact census: drops those that no descriptor names, down to `keep` rows, at most GFX_OWN_ROWS_AT_ONCE, about in the order in which
// they were made. How many. The game may still have a slot's bytes in memory of its own and write them back later: a copy through D3D12
// finds the texture all the same, and gfxDeviceTouchLiveDescRows puts it right in a slot that the game wrote itself.
enum { GFX_OWN_ROWS_AT_ONCE = 256, GFX_OWN_ROWS_KEPT = 16384 };   // KEPT: half of what there can be with 262,144 view rows
uint32_t gfxOwnRowReclaim(void *device, uint64_t now_frame, uint32_t keep);
void gfxOwnRowReport(void *device, const char *why);
// When a view already shows the texture, the new levels can arrive in a later submission without blocking the game.
typedef struct { uint64_t taken, placed, over, gone, copied, not_taken, waits; uint32_t open; } GfxLateStats;
extern uint32_t g_xn_late_view;
void gfxLateStats(void *device, GfxLateStats *out);
HRESULT gfxSerializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC *, void **blob, size_t *bytes); // free() the blob

// Console-style label hooks & console extensions (exported as C functions).
HRESULT gfxQueueWaitLabel(void *queue, uint64_t va, uint32_t bytes, uint64_t mask, ExecCmp, uint64_t value);
HRESULT gfxQueueWriteLabel(void *queue, uint64_t va, uint32_t bytes, uint64_t value);
HRESULT gfxQueueMapPages(void *queue, const ExecMap *maps, uint32_t nmaps, const uint32_t *pages, uint32_t npages, void (*done)(void *), void *done_ctx);
uint32_t gfxQueueIndex(void *queue);
HRESULT gfxListWriteLabel(void *list, uint64_t va, uint32_t bytes, uint64_t value);
HRESULT gfxListWriteClock(void *list, uint64_t va); // 64-bit GPU timestamp at execution time
HRESULT gfxListWaitValue(void *list, uint64_t va, uint32_t bytes, uint32_t func, uint64_t mask, uint64_t value);
void gfxListDispatchX(void *list, uint32_t x, uint32_t y, uint32_t z, uint32_t flags);
HRESULT gfxListBlitUpscale(void *list, void *src_res, uint32_t sw, uint32_t sh, void *dst_res, uint32_t dw, uint32_t dh);
typedef struct {
  void *color, *output, *depth, *motion, *reactive;
  uint32_t in[2], out[2], flags; // flags: 1 reset, 2 auto exposure, 4 depth reversed
  float jitter[2], motion_scale[2], pre_exposure;
  float camera[3]; // FFX clip planes (possibly reversed), vertical FOV in radians
  // FFX ffxDispatchDescUpscale frameTimeDelta (+0x190, milliseconds); 0 = not supplied. gfxListScale packs
  // its float bits into the unused high 32 bits of ExecCopy.to_va (EXEC_COPY_SCALE; low 32 bits = reactive handle).
  float frame_time_delta_ms;
} GfxScale;
HRESULT gfxListScale(void *list, const GfxScale *);
HRESULT gfxListBuildASGuest(void *list, uint64_t desc_guest_va);
HRESULT gfxListCopyAS(void *list, uint64_t dst_va, uint64_t src_va, uint32_t mode);
uint64_t *gfxFenceCpuAddress(void *fence);
HRESULT gfxCreatePlacedResourceAtVa(void *device, uint64_t gpu_va, const D3D12_RESOURCE_DESC *desc,
                                    UINT state, const D3D12_CLEAR_VALUE *cv, REFIID iid, void **out);
HRESULT gfxCreateDescHeapAtVa(void *device, const D3D12_DESCRIPTOR_HEAP_DESC *desc,
                              uint64_t external_va, REFIID iid, void **out);
ExecHandle gfxResourceTex(void *resource, uint32_t *out_w, uint32_t *out_h, uint32_t *out_dxgi_fmt);
void gfxResourceRevive(void *resource);
void gfxPlacedBufferView(void *device, int is_uav, uint64_t gpu_va, uint64_t width_bytes,
                         const uint32_t view_words[10], D3D12_CPU_DESCRIPTOR_HANDLE at);
// A view of a texture that exists for the game and that we do not have: the slot reads as an empty view, and is told
// apart from one the game wanted empty. view: the guest's SRV or UAV desc.
void gfxFailedView(void *device, int is_uav, const void *view, D3D12_CPU_DESCRIPTOR_HANDLE at, const char *why);
void gfxCopyMemory(void *list, uint64_t dst_va, uint64_t src_va, uint64_t bytes);
uint32_t gfxBarrierSyncToStages(uint32_t sync);
void gfxListBarrierCall(void *list);   // a barrier call of the game begins (EXEC_BARRIER_SAME_CALL)
void gfxListReadersChange(void *list, void *res, uint32_t before_stages, uint32_t after_stages);   // read -> read (EXEC_BARRIER_CHAIN_ONLY)
void gfxListStageBarrier(void *list, uint32_t after_stages, uint32_t before_stages);
void gfxBarrierInclude(ExecBarrier *scope, void *resource, int war);
// as gfxBarrierInclude, with the record's EXEC_BARRIER_{RAR,AFTER_WRITES,COPY_ONLY} classes (cls); TEX_ONLY is
// derived from the resource. gfxBarrierInclude is this with cls = EXEC_BARRIER_AFTER_WRITES (unclassified).
void gfxBarrierIncludeCls(ExecBarrier *scope, void *resource, int war, uint32_t cls);
// stack collector for exact per-resource page ranges (capped at EXEC_BAR_MAX_RANGES; overflow falls back to hull/global).
typedef struct {
  ExecBarRange r[EXEC_BAR_MAX_RANGES];
  uint32_t n;
  uint8_t overflow;
} GfxBarrierRanges;
void gfxBarrierIncludeRanges(ExecBarrier *scope, GfxBarrierRanges *ranges, void *resource, int war, uint32_t cls);
void gfxListScopedBarrier(void *list, uint32_t after, uint32_t before, ExecBarrier scope);
void gfxListScopedBarrierRanges(void *list, uint32_t after, uint32_t before, ExecBarrier scope, const GfxBarrierRanges *ranges);
// Writes that counted for a whole texture of several levels or slices, because nobody said which: 0 barriers, 1 shader rows, 2 scalers.
uint64_t gfxWholeMarks(uint32_t why);
// Only with XNATIVE_MEMGATE=1. How often the game does what the marks at a list's end and of unnamed levels are for, and how often it says
// that a texture of the new memory has memory whose old contents do not count. STORE_AFTER_OVER: recorded lists in which a shader stores while a surface
// whose memory has gone to such a texture is still in the state for it. It may store there, which is lost, or into something else.
enum { GFX_N_LAST_LISTS, GFX_N_LAST_MARKS, GFX_N_STORE_MARKS, GFX_N_STORE_WIDER, GFX_N_UNDEFINED, GFX_N_UNDEFINED_TM, GFX_N_UNDEFINED_TM_KEEPS, GFX_N_ALIAS, GFX_N_ALIAS_TM, GFX_N_STORE_AFTER_OVER, GFX_NOTES };
int gfxNotesOn(void);
uint64_t gfxNoted(uint32_t what);
void gfxNoteUndefined(void *res, int discard);   // a barrier from layout UNDEFINED
// Shaders will write the resource. The range as in D3D12_BARRIER_SUBRESOURCE_RANGE: levels 0 = `first` is a subresource, or all.
void gfxListMarkWritten(void *list, void *resource, uint32_t first, uint32_t levels, uint32_t slice, uint32_t slices);
void gfxListSnapMark(void *list, uint32_t texture);   // exec.h: EXEC_LIST_SNAP
// The same subresources go to a state in which shaders do not store; unknown: to one that lets them store without another barrier.
void gfxListTakesMemory(void *list, void *res);   // a barrier from layout UNDEFINED does an aliasing barrier's work
void gfxListMarkNotUav(void *list, void *res, uint32_t first, uint32_t levels, uint32_t slice, uint32_t slices, int unknown);
void gfxListMarkRead(void *list);   // Check that the list is open for a read barrier.

// ---- unified PC + Scarlett PSO subobject stream walker ----
typedef enum {
  GFX_PSO_SUB_UNKNOWN = 0,
  GFX_PSO_SUB_ROOT_SIGNATURE,
  GFX_PSO_SUB_VS, GFX_PSO_SUB_PS, GFX_PSO_SUB_DS, GFX_PSO_SUB_HS,
  GFX_PSO_SUB_GS, GFX_PSO_SUB_CS, GFX_PSO_SUB_AS, GFX_PSO_SUB_MS,
  GFX_PSO_SUB_STREAM_OUTPUT, GFX_PSO_SUB_BLEND, GFX_PSO_SUB_SAMPLE_MASK,
  GFX_PSO_SUB_RASTERIZER, GFX_PSO_SUB_DEPTH_STENCIL, GFX_PSO_SUB_INPUT_LAYOUT,
  GFX_PSO_SUB_IB_STRIP_CUT_VALUE, GFX_PSO_SUB_PRIMITIVE_TOPOLOGY,
  GFX_PSO_SUB_RENDER_TARGET_FORMATS, GFX_PSO_SUB_DEPTH_STENCIL_FORMAT,
  GFX_PSO_SUB_SAMPLE_DESC, GFX_PSO_SUB_NODE_MASK, GFX_PSO_SUB_CACHED_PSO,
  GFX_PSO_SUB_FLAGS, GFX_PSO_SUB_DEPTH_STENCIL1,
  GFX_PSO_SUB_IGNORE, GFX_PSO_SUB_DEPTH_STENCIL2, GFX_PSO_SUB_RASTERIZER1, GFX_PSO_SUB_RASTERIZER2
} GfxPsoSubKind;
typedef struct {
  uint32_t raw_type;
  GfxPsoSubKind kind;
  size_t body_off;
  size_t body_size;
  size_t next_off;
} GfxPsoSub;
// Returns 1 on valid subobject, 0 at end (at == len), -1 on unknown/truncated subobject.
int gfxPsoStreamNext(const uint8_t *buf, size_t len, size_t at, int is_console, GfxPsoSub *out);
HRESULT gfxCreatePsoStreamEx(void *device, const D3D12_PIPELINE_STATE_STREAM_DESC *desc,
                             int is_console, REFIID iid, void **out);

// ---- inline-cursor guard ----
int gfxFaultIsInline(void *device, uint64_t addr); // for mem's fault handler: is addr in sealed allocator memory?

// ---- descriptor encoding (single definition point; verified against images.metal & exec_metal.m) ----
// Image: w0=W0 tag, w1=RDNA2 T# word1, w2=RDNA2 T# word2, w3=RDNA2 T# word3, w4=row, w5=generation, w6=~row, w7=W7 tag.
// Sampler: w0=rk, w1=~rk, w2=0, w3=W3 tag, with rk = TAG<<24 | row.
void gfxImageWords(uint32_t w[8], uint32_t row, uint32_t gen, uint32_t word1, uint32_t word2, uint32_t word3);
void gfxSamplerWords(uint32_t w[4], uint32_t row);
// S_OK when the words name a live row of the right generation (or are a native buffer V#); faults "stale-view" otherwise.
HRESULT gfxCheckViewWords(void *device, const uint32_t w[8]);

// ---- introspection ----
struct XnRa;
struct XnRa *gfxDeviceRa(void *device);
uint32_t gfxDeviceTouchLiveDescRows(void *device, uint32_t *out_slots_scanned, int *out_exact);
uint64_t gfxResourceRaId(void *resource);
uint32_t gfxLiveObjects(void *device);       // COM objects other than the device
typedef struct { HRESULT hr; char where[64], why[160]; } GfxRefusal;
GfxRefusal gfxLastRefusal(void *device);
typedef struct {
  uint64_t late_draw, failed_draw, fmt_draw, as_draw, rect_indexed_draw, late_disp, failed_disp;
  uint64_t live_budget_skipped, live_budget_stipple_skipped, live_budget_fallback_skipped, live_budget_wait_ns;
  uint64_t async_pso_skipped, async_stipple_skipped, async_depth_write_skipped;
  // see GfxDevice (gfx_internal.h). strict_why: dispatch, display_rt, stores_image, query, not_live.
  int live_budget_ms, live_class_vodka;
  uint64_t live_wait_cnt, live_wait_ready, live_wait_max_ns, live_wait_skipped, live_depthonly_skipped, live_nodepth_skipped;
  uint64_t strict_why[5], strict_wait_n, strict_wait_ge16, strict_wait_ge100, strict_wait_ge1000, strict_wait_max_ns;
  uint64_t kept_wait_n, kept_wait_ns, kept_wait_max_ns;
  uint64_t sib_queued, sib_warmed, sib_hit, auto_hints_added;   // process-wide
  // see GfxDevice. strict_pw_*: process-wide strict-first idle prewarm (handed / warmed).
  uint64_t strict_cold_first_use, strict_cold_idle_q, strict_joined_lowqos, nb_sync_fb_n, nb_sync_fb_max_ns;
  uint64_t strict_pw_queued, strict_pw_warmed;
  int strict_pw_on;
} GfxDropCounts;
GfxDropCounts gfxDropCounts(void *device);
void gfxQueryReport(void *dev, const char *why);   // [QUERIES] totals
// Inflight includes queued and running jobs. Queued and completed are
// lifetime totals. Canceled work leaves inflight without completing.
// The shader count shown on screen excludes idle precompiles.
typedef struct {
  uint64_t async_pso_inflight, async_pso_completed, async_pso_queued;
  uint64_t idle_prewarm_inflight;
} GfxPsoStats;
GfxPsoStats gfxPsoStats(void *device);
void gfxProbeListSrvs(void *list, const char *tag);
void gfxProbeRow(void *device, uint32_t row, char *out, size_t max);
void gfxWorklistSetOutput(const char *path);
// One 16-digit worklist hash per line. Install before creating devices. NULL clears.
int gfxWorklistSetPrewarm(const char *path);
// Append new work keys from cold compiles requested during play, up to 8192 lines in the hint file.
// Return the number added, or zero if disabled or the write failed.
uint32_t gfxPsoAutoHintFlush(void);
// Memory pressure pauses the idle queue at a warning, its strict items only at the critical level. Live draws never pause.
void gfxPsoIdleSetMemPressure(int pressure_level);
int gfxVaRecentlyFreed(uint64_t addr, uint64_t *out_va, uint64_t *out_bytes, uint64_t *out_ticket);
int gfxWorklistPrecompile(void *mtl_device, const char *worklist_path, const char *cache_dir, uint32_t jobs);
// Metal 4 HW RT acceleration structure hooks (console command list wrappers)
HRESULT gfxXsBuildAS(const void *xs_list, uint64_t desc_guest_va);
void gfxXsPostBuildAS(const void *xs_list, uint64_t desc, uint32_t count, uint64_t post);
HRESULT gfxXsRehydrateASBatched(const void *xs_list, uint32_t count, uint64_t descs_guest_va);
HRESULT gfxXsBuildASBatched2X(const void *xs_list, uint32_t count, uint64_t descs_guest_va, uint32_t stride);
HRESULT gfxXsBuildASBatched2XWithPost(const void *xs_list, uint32_t count, uint64_t descs_guest_va);
HRESULT gfxXsCopyAS(const void *xs_list, uint64_t dst_va, uint64_t src_va, uint32_t mode);
// How many different (format, type, size, mips) textures have been made so far.
void gfxTexClasses(uint32_t *read_only, uint32_t *writable);
#endif
