// capture.h: frame capture driver. Captures a complete gated frame (queue types, guest memory pages with aliasing and mid-frame
// EXEC_OP_MAP backing pages, initial texture subresources, views, pipelines, view/sampler rows, every queued item in arrival order,
// conversions, waits/signals, presents, and post-frame anchor checkpoints) into the XNFCAP v2 format (src/replay/fcap.h).
#ifndef XNATIVE_EXEC_CAPTURE_H
#define XNATIVE_EXEC_CAPTURE_H

#include <stddef.h>
#include <stdint.h>
#include "exec.h"
#include "../replay/fcap.h"
#include "../tex/tex_twins.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  EXEC_CAP_Q_SUBMIT   = 0,
  EXEC_CAP_Q_SIGNAL   = 1,
  EXEC_CAP_Q_WAIT     = 2,
  EXEC_CAP_Q_WAIT_LABEL = 3,
  EXEC_CAP_Q_PRESENT  = 4,
  EXEC_CAP_Q_PRESENT2 = 5,
  EXEC_CAP_Q_CONVERT  = 6,
} ExecCaptureQueuedKind;

typedef struct {
  ExecCaptureQueuedKind kind;
  uint32_t queue;
  uint64_t arrival;
  uint64_t number;
  const ExecStream *stream;
  const ExecConvert *jobs;
  uint32_t njobs;
  const ExecFence *fence;
  uint64_t value;
  uint64_t cell;
  uint64_t va;
  uint64_t mask;
  uint32_t word;
  ExecCmp cmp;
  ExecHandle image;
  int32_t src[4];
  uint32_t interval_us;
  uint64_t token;
  ExecHandle plane0;
  ExecHandle plane1;
  uint64_t frame_no;
  uint32_t p2_flags;
} ExecCaptureQueued;

typedef void (*ExecCaptureQueuedFn)(void *cb_ctx, const ExecCaptureQueued *q);

// Callbacks supplying executor and guest-memory state. Free of Metal, so that the capture logic runs in CPU tests.
typedef struct {
  void *ctx;
  void (*get_limits)(void *ctx, uint32_t *queues, uint32_t *view_rows, uint32_t *sampler_rows);
  uint32_t (*max_handles)(void *ctx);
  ExecQueueType (*queue_type)(void *ctx, uint32_t queue);
  // walk_queued is called once per capture and holds e->lock: the callback only makes lock-free deep copies and never calls a locking
  // exec* function.
  void (*walk_queued)(void *ctx, ExecCaptureQueuedFn fn, void *cb_ctx);
  uint32_t (*get_rows)(void *ctx, ExecRowSnapshot *out, uint32_t max);
  uint32_t (*get_samplers)(void *ctx, ExecSamplerSnapshot *out, uint32_t max);
  int (*get_tex)(void *ctx, ExecHandle h, ExecTexSnapshot *out);
  uint32_t (*format_bytes)(void *ctx, uint32_t format, uint32_t plane, uint32_t *block);
  int (*get_pipe)(void *ctx, ExecHandle h, ExecPipelineSnapshot *out);
  void (*free_pipe)(void *ctx, ExecPipelineSnapshot *snap);
  int (*read_tex_plane)(void *ctx, ExecHandle h, uint32_t level, uint32_t slice,
                        uint32_t plane, const uint32_t region[6], void *out, size_t bytes);
  uint32_t (*gpu_page_at)(void *ctx, uint64_t va);
  const void *(*page_bytes)(void *ctx, uint32_t phys_id);
  void (*quiesce)(void *ctx, int on); // optional
  // Optional: query map-induced conversion jobs produced by ExecConfig.mapped for a mid-frame
  // EXEC_OP_MAP range. If provided, capture.c splits the SUBMIT after the map run and emits
  // the returned GpuConvertJobs as an explicit FCAP_ITEM_CONVERT in execution order.
  uint32_t (*mapped_jobs)(void *ctx, uint64_t va, const uint32_t *pages, uint32_t n,
                          GpuConvertJob *out, uint32_t max);
  // Optional: cumulative executor conversion-job counter (e.g. execCount(e).converts).
  // Verified in execCaptureFinish() so uncaptured live map_run (.mapped) conversions fail closed.
  uint64_t (*get_converts)(void *ctx);
  // Optional: supply RDNA2 bytecode blob & shader name for a pipeline stage (0=geom,1=pixel,2=comp).
  // Return 1 if present (caller does not free *out_data); 0 if unavailable.
  int (*rdna_blob)(void *ctx, ExecHandle pipe, uint32_t stage,
                   const void **out_data, size_t *out_bytes, char out_name[96]);
  // Optional VA scan bounds inside [MEM_LO, MEM_HI]; 0 defaults to full [MEM_LO, MEM_HI].
  uint64_t va_lo;
  uint64_t va_hi;
} ExecCaptureProvider;

typedef struct {
  const char *dir;
  uint64_t frame_number;
  const char *build_fingerprint;
  const char *machine_fingerprint;
  uint32_t max_attachment_anchors; // 0 => present anchor only when record_anchors != 0
  int record_anchors;              // 1 => set FCAP_FLAG_HAS_ANCHORS and plan live anchors
  int quiesce_memory;              // 1 => bracket page snapshot with provider.quiesce(1/0)
  uint64_t va_lo;                  // optional VA scan lower bound (0 => provider/MEM_LO)
  uint64_t va_hi;                  // optional VA scan upper bound (0 => provider/MEM_HI)
  // Optional twin registry snapshot. When set, Phase 1 writes one FCAP_REC_TWIN per live twin and sets FCAP_FLAG_HAS_TWINS. twins()
  // returns a malloc'd array the capture frees.
  void *twins_ctx;
  uint32_t (*twins)(void *ctx, XnCohTwinInfo **out);
} ExecCaptureConfig;

typedef struct {
  uint64_t mapped_pages;
  uint64_t unique_pages;
  uint64_t zero_pages;
  uint64_t map_only_pages;
  uint32_t textures;
  uint32_t tex_subs;
  uint32_t tex_views;
  uint32_t pipelines;
  uint32_t view_rows;
  uint32_t sampler_rows;
  uint32_t items;
  uint32_t anchors;
  uint32_t unchecked;
  uint32_t unchecked_msaa; // MSAA textures whose initial contents could not be captured
  uint32_t twins;          // FCAP_REC_TWIN records written
  uint64_t pages_bytes;
  uint64_t textures_bytes;
  uint64_t blobs_bytes;
} ExecCaptureStats;

typedef struct ExecCaptureSession ExecCaptureSession;

// Phase 1 (called while exec gate is shut and prior GPU work is idle): Writes header, queue types, initial pages (mapped + mid-frame
// EXEC_OP_MAP backing pages), initial texture subresources, views, pipelines, and view/sampler rows. Direct execCaptureBegin() also
// writes every queued item and plans post-frame anchors now; execCaptureLiveBegin() retains the immutable Phase-1 queue snapshot +
// texture metadata and defers item splicing, anchor planning, and FCAP_REC_ITEM emission to execCaptureFinish() so live map_run (.mapped)
// conversions can be tapped and spliced in order.
ExecCaptureSession *execCaptureBegin(const ExecCaptureProvider *prov,
                                     const ExecCaptureConfig *cfg,
                                     FcapErr *err);

// Live wrapper over execCaptureBegin(): binds to (Exec*, Mem*) via exec_dev.h, exec.h and mem.h. The caller must call execGate(e, 1)
// before frame start, execCaptureLiveBegin() at frame end while gated, then execGate(e, 0) + wait/drain + execCaptureFinish(), which
// disarms the tap, splices tapped map_run conversions, plans anchors, writes items and anchors, and seals the capture atomically.
ExecCaptureSession *execCaptureLiveBegin(Exec *e, Mem *m,
                                         const ExecCaptureConfig *cfg,
                                         FcapErr *err);

// Optional: record an anchor (e.g. a buffer or custom checkpoint) before Finish.
FcapStatus execCaptureAddAnchor(ExecCaptureSession *sess, const FcapAnchorRec *anc, FcapErr *err);

// Phase 2 (called after opening the exec gate and draining the live frame on GPU):
// If read_planned_anchors != 0, reads back the presented image and planned final-writer
// attachments, hashes them with SHA-256, and writes FCAP_REC_ANCHOR records.
// Then writes FCAP_REC_END + SHA256SUMS atomically and frees sess (always frees sess, even on error).
FcapStatus execCaptureFinish(ExecCaptureSession *sess, int read_planned_anchors,
                             ExecCaptureStats *out_stats, FcapEndRec *out_end, FcapErr *err);

// Aborts an open capture session, removes temporary files, and frees sess.
void execCaptureAbort(ExecCaptureSession *sess);

#ifdef __cplusplus
}
#endif
#endif
