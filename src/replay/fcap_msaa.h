// fcap_msaa.h: can an MSAA texture's contents from before the captured frame be seen? Shared by src/exec/capture.c and
// tools/replay/replay.m. Pure C11, no Metal.
#ifndef XNATIVE_FCAP_MSAA_H
#define XNATIVE_FCAP_MSAA_H

#include <stdint.h>
#include "fcap.h"

#ifdef __cplusplus
extern "C" {
#endif

// Conservative, per root: whether a non-lazy base MSAA texture (samples > 1) can never observe RAM contents from before the captured
// frame:
// - needs_init=0 iff the texture is untouched by any executed op/view_row, or every accessed slice/aspect is either standalone
//   EXEC_CLEAR/EXEC_DISCARD (never subsequently loaded) or fully cleared and stored to RAM (full-dimension EXEC_OP_PASS EXEC_CLEAR with
//   discard_after==0, or full-slice hardware EXEC_OP_CLEAR matching exec_metal.m) on the same queue before any subsequent
//   load/read/copy/present.
// - needs_init=1 on any view_row reference (including generation==0 or via views), cross-queue touch, EXEC_LOAD/read_only before stored
//   clear, discard_after!=0 followed by a later load, EXEC_DISCARD followed by load, partial pass dimensions followed by load, one-plane
//   D32S8 EXEC_OP_CLEAR when the other plane is not already cleared, partial-rect/unsupported EXEC_OP_CLEAR, combined D24S8 (255),
//   multi-mip/3D/>64-slice textures, CONVERT, same-pass clear+load conflict, or invalid/OOB handles.
typedef struct {
  uint32_t parent;     // 0 if base texture; base handle if view
  uint32_t format;
  uint32_t type;
  uint32_t width;
  uint32_t height;
  uint32_t depth;
  uint32_t levels;
  uint32_t slices;
  uint32_t samples;
  uint32_t usage;
  uint32_t base_level; // 0 if base texture; view base level if view
  uint32_t base_slice; // 0 if base texture; view base slice if view
  uint8_t  is_view;
} FcapMsaaTexInfo;

typedef int (*FcapMsaaLookupFn)(void *ctx, uint32_t handle, FcapMsaaTexInfo *out);

typedef struct {
  uint8_t  needs_init;        // 1 if pre-frame initial contents could possibly be read/preserved
  uint8_t  seen;              // 1 if touched by any executed op or view_row
  uint32_t owner_queue;       // UINT32_MAX until first executed op; cross-queue touch => needs_init=1
  uint64_t cleared_slices[2]; // [0]=color/depth, [1]=stencil (for format == 260u D32S8)
} FcapMsaaSlot;

typedef struct {
  FcapMsaaSlot *slots;
  uint32_t max_handle;
  FcapMsaaLookupFn lookup;
  void *lookup_ctx;
} FcapMsaaTracker;

int  fcapMsaaTrackerInit(FcapMsaaTracker *t, uint32_t max_handle,
                         FcapMsaaLookupFn lookup, void *ctx);
void fcapMsaaTrackerFree(FcapMsaaTracker *t);
void fcapMsaaNoteViewRow(FcapMsaaTracker *t, uint32_t read_handle, uint32_t write_handle);
void fcapMsaaNoteConvert(FcapMsaaTracker *t, uint32_t texture_handle);
void fcapMsaaNotePresent(FcapMsaaTracker *t, uint32_t queue, uint32_t texture_handle);
void fcapMsaaNoteStream(FcapMsaaTracker *t, uint32_t queue, const ExecStream *s);
int  fcapMsaaNeedsInit(const FcapMsaaTracker *t, uint32_t root_handle);

// Validate that a capture-level FCAP_REC_UNCHECKED record claiming "msaa_initial_contents_unsupported" matches what the capture writes
// (op_id=q0:s0:l0:o0, resource_kind="tex", sub_id="init", resource_id="tex:<pos_u32>") and references a real non-lazy MSAA base texture
// (samples > 1) present in texs[] not shadowed by a non-MSAA view in views[]. Returns 1 iff valid; 0 otherwise.
int fcapValidateCaptureUncheckedMsaa(const FcapUncheckedRec *u,
                                     const FcapTextureRec *texs, uint32_t ntexs,
                                     const FcapTexViewRec *views, uint32_t nviews);

// Can the textures be restored safely between repeats (multi-repeat --perf) of a decoded v2 capture? 1 iff the handle/view tables are
// well-formed (no cyclic/nested/dangling view chains, view precedence as in replay.m, generation==0 view rows treated as live) and every
// non-lazy MSAA texture and every capture-level unchecked "tex" record is a valid documented MSAA target proven not to observe contents
// from before the frame. On 0, writes the reason into why[320] (when non-NULL).
int fcapCheckPerfRepeatMsaa(const FcapTextureRec *texs, uint32_t ntexs,
                            const FcapTexViewRec *views, uint32_t nviews,
                            const FcapViewRowRec *vrows, uint32_t nvrows,
                            const FcapItemRec *items, uint32_t nitems,
                            const FcapUncheckedRec *unchecked, uint32_t nunchecked,
                            char why[320]);

#ifdef __cplusplus
}
#endif
#endif
