// shader_pack.h: immutable, per-device stage replacements. Only usage counters are mutable.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include "cache.h"
#include "exec.h"
#include "../gpuc/backend/dxil_abi.h"

// Optional audited native-bind access table for route=msl CS rows. packNbMode: 0 = absent (fail-closed INEX_FB), 1 = "exact", 2 =
// "static_writes".
enum { XN_PACK_NB_MAX_SLOTS = 64 };
// Pack-only ExecBindSlot.flags bit (bit 16, unused in BIND_F_* bits 0..15) for audited `"tbuf"` D3D12 typed-buffer slots proven to use
// index-only addressing (`0 idxen`, oob == 1 && stride != 0).
#define XN_PACK_BIND_F_IDXEN_ONLY (1u << 16)

// Why a pack version was not used, in the order the engine checks. Each is logged once per shader and reason
// ("[SHADER_PACK] refused ..."); the summary puts every row into one state, named after its furthest reason.
typedef enum {
  XN_PW_NONE = 0,
  XN_PW_STAGE,        // the row is for another stage
  XN_PW_NO_ABI,       // the row needs the shader converter's interface, ours was translated to Metal text
  XN_PW_HAS_ABI,      // the other way round
  XN_PW_FORMATS,      // interface hash differs, and ours still leaves image or typed buffer formats open: format facts missing or not applied yet
  XN_PW_ABI,          // interface hash differs with every format fixed
  XN_PW_STOCK,        // our translation is not the one the row was made against
  XN_PW_GROUP,        // our group size is not the one the row was made against
  XN_PW_BUILD,        // Metal did not build the pipeline
  XN_PW_THREADS,      // Metal allows this pipeline fewer threads a group than the row needs
  XN_PW_SIMD,         // SIMD width
  XN_PW_PARTNER,      // the other stage of the same pipeline failed
  XN_PW_RUN_VERTICES, // from here on per dispatch: hit vertices needed, no ray scene
  XN_PW_RUN_INDIRECT, XN_PW_RUN_GROUP, XN_PW_RUN_GRID, XN_PW_RUN_SPLIT, XN_PW_RUN_SHAPE,
  XN_PW_N
} XNPackWhy;

@interface XNPackedStage : NSObject {
@public
  NSString *stage, *entry, *guest, *stockSHA, *abiSHA, *librarySHA;
  NSData *library, *masked;   // masked: the same version with the 2x2 fade mask tested first (tools/shaders/pack_mask.py), nil: none
  BOOL msl, indirect, anyIndirect, rtVertices, rbSlotMark, globalRoProven;
  uint32_t group[3], replaceGroup[3], grid[3];
  // Optional CS heap contract. Each slot is a byte count or a 2D texture shape.
  struct { uint32_t bytes, format, width, height, levels; } slots[DXIL_MAX_RES_HEAP];
  uint32_t count, textures;
  // Optional audited nb_access slot table (route=msl CS only).
  uint8_t packNbMode;
  uint32_t nPackSlots;
  ExecBindSlot packSlots[XN_PACK_NB_MAX_SLOTS];
  _Atomic uint64_t uses, ours;            // draws or dispatches encoded with the pack's version / with ours
  _Atomic uint32_t fits, refused[XN_PW_N]; // pipelines
}
- (BOOL)matchesTexture:(id<MTLTexture>)texture slot:(uint32_t)i resource:(uint64_t)resource;
- (BOOL)matchesDispatch:(BOOL)isIndirect group:(MTLSize)g grid:(MTLSize)n
              waveSplit:(uint32_t)split resourcesMatch:(BOOL)shape;
@end

@interface XNShaderPack : NSObject {
@public
  // Opt in only when a compute replacement needs object-space hit vertices.
  BOOL rtVertices;
  _Atomic uint64_t fallbacks;
  uint32_t wrongMarks;       // rows that look for a wrong descriptor mark and were loaded all the same
  NSString *wrongFirst;      // the first of them, in words
}
+ (instancetype)load:(const char *)dir device:(id<MTLDevice>)device;
- (BOOL)containsGuest:(uint64_t)hash;
- (XNPackedStage *)row:(uint64_t)hash stage:(NSString *)stage;   // nil: no row for this shader
// On success replace the borrowed CacheStage before hashing or looking up a PSO.
- (XNPackedStage *)apply:(CacheStage *)target guest:(uint64_t)hash stage:(NSString *)stage
                     abi:(const DxilAbi *)abi bytes:(size_t)bytes group:(const uint32_t *)group;
// A draw with a 2x2 fade mask: `plain` is our translation of the same shader without the mask. Where that one is what the row was made against, the row's
// masked version runs. The caller has checked that both translations bind the same things in the same places. nil: ours runs, nothing is counted.
- (XNPackedStage *)applyMasked:(CacheStage *)target plain:(CacheStage)plain guest:(uint64_t)hash;
- (BOOL)hasMasked:(uint64_t)hash;
// The copies in `folder` that are named in its pack_copies.tsv (guest shader, first 16 hex digits of the SHA-256 of the pack file the copy replaces): one log line,
// how many of them still have that file in this pack, and which not. Such a copy never runs again, and nothing else says so.
- (void)sayCopies:(NSString *)folder;
- (void)summary;
@end
// Is this file (sha256 of a .metallib, hex) one of the rows that look for a wrong descriptor mark? NULL: no (xn_pack_marks.h).
typedef struct { uint64_t guest; uint32_t mark; const char *sha256; } XnPackMark;
const XnPackMark *xnPackWrongMark(const char *sha256);
// The light probe rays (a403e76e) with their searches rewritten (tools/shaders/probe_rays). Only this very file takes the place of our
// text; the pack's original loses walls.
#define XN_PROBE_RAYS_SHA "e0721596db633f0a8118271a19357b228074eec0066200285b7a2ce6f2a00f10"
BOOL xnPackProbeRaysFit(XNShaderPack *pack);
// Counts a refusal; the first per row and reason is logged. a, b: numbers for the line.
void xnPackRefused(XNPackedStage *p, XNPackWhy why, uint64_t a, uint64_t b);
// A pipeline with pack stages a (compute or geometry) and b (pixel) was not taken. built: Metal made it. limit, width: what it allows.
void xnPackPipelineRefused(XNPackedStage *a, XNPackedStage *b, BOOL built, uint64_t threads, uint64_t limit, uint64_t width, uint32_t want);
// The row matched the pipeline but not this dispatch.
void xnPackDispatchRefused(XNPackedStage *p, BOOL no_scene, BOOL indirect, MTLSize g, MTLSize n, uint32_t split);
