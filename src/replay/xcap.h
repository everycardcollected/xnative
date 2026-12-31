// xcap.h: capture fixtures: one compute dispatch or one render pass, with everything it reads (guest pages, textures and their views,
// view/sampler rows, user words, pipelines) and the reference bytes it produced. Plain C, no Metal.
// On disk a fixture is a directory:
// manifest.txt   versioned text records `type key=value ...`, ending in `end sha256=<hash of all bytes before>`
// blobs/<sha256> content-addressed bytes (pages, texture subresources, metallibs, user words, MSL source)
// No raw pointers, host resource IDs or Metal objects are stored. Handles are the capture's own logical ids. An incomplete or damaged
// fixture is refused with a named status and the first offending record.
#ifndef XNATIVE_XCAP_H
#define XNATIVE_XCAP_H

#include <stddef.h>
#include <stdint.h>
#include "exec.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { XCAP_VERSION = 1, XCAP_PAGE = 65536 };

typedef enum {
  XCAP_OK = 0,
  XCAP_E_IO,               // filesystem error
  XCAP_E_NO_MANIFEST,      // manifest.txt absent
  XCAP_E_VERSION,          // first record is not `xcap version=1`
  XCAP_E_SYNTAX,           // malformed record (line named)
  XCAP_E_MANIFEST_HASH,    // manifest bytes differ from its own `end` hash, or `end` missing
  XCAP_E_BLOB_MISSING,     // a referenced blob file does not exist (record named)
  XCAP_E_BLOB_HASH,        // blob bytes do not hash to their name
  XCAP_E_BLOB_SIZE,        // blob length differs from what its record declares
  XCAP_E_INCOMPLETE,       // a required record is absent or refers to something absent
  XCAP_E_OUTPUT_MISMATCH,  // replayed bytes differ from the reference beyond the recorded comparison rule
  XCAP_E_REFUSED,          // a request this code does not support (e.g. a tolerance for an integer format)
  XCAP_E_NOMEM,
  XCAP_E_COUNT
} XcapStatus;

typedef struct { XcapStatus status; char what[320]; } XcapErr;
const char *xcapStatusName(XcapStatus);

typedef struct { uint8_t b[32]; } XcapHash;   // SHA-256; all zero = absent
int xcapHashIsZero(const XcapHash *);
const char *xcapHashHex(const XcapHash *, char out[65]);
void xcapHashBytes(const void *p, size_t n, XcapHash *out);

enum { XCAP_KIND_COMPUTE = 1, XCAP_KIND_RASTER = 2 };
enum { XCAP_STAGE_COMPUTE = 0, XCAP_STAGE_GEOMETRY = 1, XCAP_STAGE_PIXEL = 2, XCAP_STAGES = 3 };
enum { XCAP_PIPE_COMPUTE = 1, XCAP_PIPE_RENDER = 2 };   // render covers vertex and mesh (mesh != 0)
enum { XCAP_CMP_EXACT = 0, XCAP_CMP_TOL = 1, XCAP_CMP_NONE = 2 };

// One pipeline as execPipeline was given it (ExecPipelineDesc), libraries as blobs.
typedef struct {
  uint32_t id, kind;
  XcapHash lib[XCAP_STAGES]; uint64_t lib_bytes[XCAP_STAGES];   // metallib that ran
  XcapHash msl[XCAP_STAGES]; uint64_t msl_bytes[XCAP_STAGES];   // optional: the MSL text it came from
  uint32_t msl_fm[XCAP_STAGES];                                 // optional: metalCompile flag byte (0 = unknown)
  uint8_t key[32];
  uint32_t simd, group[3], guest_group[3], mesh;
  uint32_t targets, format[8], depth_format, samples;
  uint8_t blend[8][8], depth[8], stencil_front[4], stencil_back[4];
  uint32_t write_mask[8], strip_cut;
} XcapPipe;

typedef struct {
  uint32_t id;
  uint64_t view_heap, sampler_heap; uint32_t nviews, nsamplers;
  XcapHash user[XCAP_STAGES]; uint32_t user_words[XCAP_STAGES];  // user words per stage (blob of words*4 bytes)
} XcapBind;

typedef struct { uint32_t pipe, bind; ExecDispatch d; } XcapDispatch;   // d.pipeline/d.bind unused
typedef struct { uint32_t pipe, bind; ExecDraw d; } XcapDraw;           // d.raster indexes rasters[]

// backing: 0 = unshared (unique physical page); >0 = logical physical-page id shared across aliased VAs.
typedef struct { uint64_t va; uint32_t backing; XcapHash pre, post; } XcapPage; // one 64 KiB guest page
enum { XCAP_TEX_LAZY = 1 };   // XcapTex.flags: unmaterialised lazy texture at capture time (rows show exec's dummy)
typedef struct { uint32_t handle, format, type, width, height, depth, levels, slices, samples, usage, flags; } XcapTex;
typedef struct { uint32_t handle, parent, format, type, level, levels, slice, slices; } XcapView;
typedef struct {
  uint32_t handle, level, slice, plane, width, height, depth;   // plane: 0 whole, 1 depth, 2 stencil (as ExecCopy.plane)
  uint64_t bytes, row_bytes;
  XcapHash pre, post;                 // post zero: not an output
  uint32_t cmp, tol;                  // XCAP_CMP_*, tolerance in LSB (unorm) or ULP (float), per component
} XcapSub;
typedef struct { uint32_t row, generation, read, write, word1, word3; } XcapRow;
typedef struct { uint32_t row, w[4]; } XcapSampler;
// A sampled pixel, for checking pixel shaders:
// XCAP_PIXEL_UNCHANGED (1<<0): no surviving fragment mutated this pixel (draw/prim/front/bary unset)
// XCAP_PIXEL_HAS_GEOM  (1<<1): draw, prim, front, and bary[2] are captured geometry inputs
// XCAP_PIXEL_RAW_SAMPLE(1<<2): live attachment diff sample; attachment pre/post bytes live in subresource blobs, and draw/prim/front/bary
// are left 0.
enum {
  XCAP_PIXEL_UNCHANGED  = 1u << 0,
  XCAP_PIXEL_HAS_GEOM   = 1u << 1,
  XCAP_PIXEL_RAW_SAMPLE = 1u << 2,
};
typedef struct { uint32_t x, y, sample, draw, prim, front, flags; float bary[2]; } XcapPixel;

typedef struct {
  uint32_t version, kind, synthetic;
  char source[240];
  uint32_t view_rows, sampler_rows;
  uint64_t queue, submission, frame; uint32_t op;
  ExecPass pass;                       // raster: textures are capture handles; first_draw 0, draws = ndraws
#define XCAP_ARRAY(T, name) T *name; uint32_t n##name, cap_##name
  XCAP_ARRAY(XcapPipe, pipes);
  XCAP_ARRAY(XcapBind, binds);
  XCAP_ARRAY(XcapDispatch, dispatches);  // compute: exactly one
  XCAP_ARRAY(XcapDraw, draws);
  XCAP_ARRAY(ExecRaster, rasters);
  XCAP_ARRAY(XcapPage, pages);
  XCAP_ARRAY(XcapTex, texs);
  XCAP_ARRAY(XcapView, views);
  XCAP_ARRAY(XcapSub, subs);
  XCAP_ARRAY(XcapRow, rows);
  XCAP_ARRAY(XcapSampler, samplers);
  XCAP_ARRAY(XcapPixel, pixels);
#undef XCAP_ARRAY
  char dir[512];
} XcapFixture;

void xcapInit(XcapFixture *);
void xcapFree(XcapFixture *);
// Append one zeroed element; NULL on allocation failure.
XcapPipe *xcapAddPipe(XcapFixture *);
XcapBind *xcapAddBind(XcapFixture *);
XcapDispatch *xcapAddDispatch(XcapFixture *);
XcapDraw *xcapAddDraw(XcapFixture *);
ExecRaster *xcapAddRaster(XcapFixture *);
XcapPage *xcapAddPage(XcapFixture *);
XcapTex *xcapAddTex(XcapFixture *);
XcapView *xcapAddView(XcapFixture *);
XcapSub *xcapAddSub(XcapFixture *);
XcapRow *xcapAddRow(XcapFixture *);
XcapSampler *xcapAddSampler(XcapFixture *);
XcapPixel *xcapAddPixel(XcapFixture *);

const XcapTex *xcapFindTex(const XcapFixture *, uint32_t handle);
const XcapView *xcapFindView(const XcapFixture *, uint32_t handle);

// Blob store under <dir>/blobs. Put is idempotent. Get verifies length (expect_bytes != 0) and hash.
XcapStatus xcapBlobPut(const char *dir, const void *p, size_t n, XcapHash *out, XcapErr *err);
XcapStatus xcapBlobGet(const char *dir, const XcapHash *h, uint64_t expect_bytes, void **p, size_t *n, XcapErr *err);

// Write manifest.txt for a fixture whose blobs are already in <dir>/blobs. Refuses an incomplete fixture.
XcapStatus xcapWrite(const char *dir, const XcapFixture *, XcapErr *err);
// Read and validate the manifest (hash, syntax, structure). Does not read blobs.
XcapStatus xcapRead(const char *dir, XcapFixture *, XcapErr *err);
// Structure only: required records present, references resolve. Called by both xcapWrite and xcapRead.
XcapStatus xcapValidate(const XcapFixture *, XcapErr *err);
// Every referenced blob exists, has its declared length and hashes to its name.
XcapStatus xcapVerifyBlobs(const XcapFixture *, XcapErr *err);

// Texel-format facts used by the comparator (raw MTLPixelFormat values). 0 bytes: unknown format.
typedef struct { uint32_t bytes, comps, kind, bits[4]; } XcapFormat;   // kind: XCAP_FMT_*
enum { XCAP_FMT_UNKNOWN, XCAP_FMT_UINT, XCAP_FMT_SINT, XCAP_FMT_UNORM, XCAP_FMT_SNORM, XCAP_FMT_FLOAT, XCAP_FMT_UFLOAT_PACKED };
XcapFormat xcapFormat(uint32_t mtl_format);

typedef struct { uint64_t bad, first_bad; uint32_t max_dist; } XcapDiff;
// cmp EXACT: byte equality. TOL: per-component distance <= tol for the format (unorm/snorm: LSB, float: ULP);
// refuses integer formats and formats it does not know. NONE: always equal.
XcapStatus xcapCompare(uint32_t cmp, uint32_t mtl_format, uint32_t tol, const void *expect, const void *got, size_t n,
                       XcapDiff *diff, XcapErr *err);

// Compute block-row upload geometry for a subresource (block=4 for BC formats, 1 otherwise).
// Returns 0 if format/plane/dimensions are invalid or bytes != row_bytes * block_rows * depth.
int xcapSubUploadGeom(uint32_t block, uint32_t elem_bytes, uint32_t width, uint32_t height, uint32_t depth,
                      uint64_t row_bytes, uint64_t total_bytes, uint64_t *out_row, uint32_t *out_block_rows);

// Compare replayed outputs with the fixture's reference: every page (post, or pre when unchanged) and every
// subresource whose post is set. get() returns the replayed bytes (borrowed until the next call) or 0 if
// the replay could not produce them.
typedef int (*XcapGetFn)(void *ctx, int is_sub, uint32_t index, const void **bytes, size_t *n);
XcapStatus xcapCheckOutputs(const XcapFixture *, XcapGetFn get, void *ctx, uint32_t *compared, XcapErr *err);

#ifdef __cplusplus
}
#endif
#endif
