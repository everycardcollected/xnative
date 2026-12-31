// Conversions written by one compute pass straight into the heap memory of a texture, without the copy command. The layout and which jobs can go that
// way: src/core_rs/texmem/direct.rs. Only normal 2D textures placed in a shared heap.
// What the caller has to see to:
// - the texture's place is held (its lease) from making the items until the ticket is handed over;
// - a buffer over the whole heap lives as long as the heap, and the heap is on the residency list;
// - behind the dispatch, before anything that reads the texture: a barrier from the dispatch stage to EVERY stage that can read it, vertex, fragment,
// object, mesh, tile, dispatch and copies, with Device and ResourceAlias visibility;
// - two jobs in one dispatch do not write the same block, as for the copies.
#ifndef XN_TM_DIRECT_H
#define XN_TM_DIRECT_H
#include <stddef.h>
#include <stdint.h>
#include "gpu_abi.h"
#ifdef __cplusplus
extern "C" {
#define XN_TMD_ASSERT static_assert
#else
#define XN_TMD_ASSERT _Static_assert
#endif

typedef enum {
  XN_TMD_OK, XN_TMD_KIND, XN_TMD_BLOCK, XN_TMD_LOSSLESS, XN_TMD_SIZE, XN_TMD_UNEVEN, XN_TMD_METAL_SIZE, XN_TMD_TO_GUEST, XN_TMD_SOURCE,
  XN_TMD_VOLUME, XN_TMD_PLANE, XN_TMD_JOB, XN_TMD_PLACE,   // from here on not from direct.rs:
  XN_TMD_NO_PLACE,     // the texture is not in a shared heap
  XN_TMD_TILED,        // it has tiles
  XN_TMD_CHECKING,     // the look at the layout has not ended yet
  XN_TMD_OFF,          // it found a difference
  XN_TMD_REASONS
} XnTmRefuse;

typedef struct { uint32_t block_bytes, block_px, width, height, mips, slices, flat, lossless; uint64_t slice_size; } XnTmDirectShape;   // Shape in direct.rs
typedef struct { uint64_t at; uint32_t w, h, tw, th, pitch, pad; } XnTmDirectLevel;
typedef struct { XnTmDirectLevel level[15]; uint64_t stride, size; uint32_t mips, slices, e, block_px; } XnTmDirectMap;
typedef struct {       // DirectItem in the shader
  GpuConvertJob job;
  uint64_t title, heap;                // GPU addresses, set by the caller: the byte at job.va; the start of the heap's buffer
  uint32_t at, lo, hi, pitch, tile, tg_end, tg_w, quad;
} XnTmDirectItem;
XN_TMD_ASSERT(sizeof(XnTmDirectItem) == 112, "XnTmDirectItem");
XN_TMD_ASSERT(sizeof(XnTmDirectMap) == 15 * 32 + 32, "XnTmDirectMap");

uint32_t xnTmDirectMap(const XnTmDirectShape *, uint64_t metal_size, XnTmDirectMap *out);   // XnTmRefuse
uint64_t xnTmDirectAt(const XnTmDirectMap *, uint32_t mip, uint32_t slice, uint32_t x, uint32_t y);
uint32_t xnTmDirectItem(const XnTmDirectMap *, const GpuConvertJob *, uint64_t place, uint64_t heap_bytes, uint32_t groups_before, XnTmDirectItem *out);

// The shader "tm_direct", to be compiled behind texKernelSource(). buffer(0): uint4 {items, groups in a row of the dispatch, groups, 0};
// buffer(1): the items. At most XN_TMD_ITEMS items in a dispatch; threadgroups of 8x8.
enum { XN_TMD_ITEMS = 65535 };
// The barrier behind the dispatch (XN_TMD_READERS, XN_TMD_VISIBLE). tests/unit/test_direct_stage_gpu.m shows that less is not enough.
#define XN_TMD_READERS (MTLStageVertex | MTLStageFragment | MTLStageObject | MTLStageMesh | MTLStageTile | MTLStageDispatch | MTLStageBlit)
#define XN_TMD_VISIBLE (MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias)
const char *xnTmDirectSource(void);

// Compares the layout with this Mac's: a few small textures of every block size, filled by copies and read through a buffer over their
// heap. Its own queue, list and memory; waits at most 2 s. fault != 0: a planted fault, it must say no. Any thread. 1 = as expected.
// Sets the state below, unless there is a fault, and writes one line about it to stderr.
int xnTmDirectCheck(void *mtl_device, int fault);

// Counting. State: what xnTmDirectCheck found.
enum { XN_TMD_STATE_CHECKING, XN_TMD_STATE_ON, XN_TMD_STATE_OFF };
int  xnTmDirectState(void);
extern int g_xn_tm_direct_on;         // set before the shared heaps start: 1 direct writing, 0 not, -1 (at first) as XNATIVE_TM_DIRECT says. xnative_run sets it
extern uint32_t g_xn_tm_direct_ask;   // 1; 0: conversions planned from now on are copied. For a control script; does nothing without direct writing
void xnTmDirectSetState(int state, double ms);
void xnTmDirectCount(uint32_t why, uint32_t jobs, uint64_t bytes);     // XN_TMD_OK: written directly; else copied, and why
// Which shapes are refused: `shape` names one, xnTmDirectShapeCount counts a job of it. "[TM_DIRECT_NO] ...": the 16 with the most jobs; 0 = none.
uint64_t xnTmDirectShapeId(uint32_t why, uint32_t format, uint32_t usage, uint32_t w, uint32_t h, uint32_t mips, uint32_t slices);
void xnTmDirectShapeCount(uint64_t shape);
size_t xnTmDirectShapeLine(char *out, size_t cap);
size_t xnTmDirectLine(char *out, size_t cap);                          // "[TM_DIRECT] ..." without a newline
#ifdef __cplusplus
}
#endif
#endif
