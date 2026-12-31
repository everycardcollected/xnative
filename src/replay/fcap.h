// fcap.h: versioned frame-capture format. Pure C11, no Metal.
// Capture directory:
// fcap.bin     versioned header + ABI constants + record-type table + LE-packed records + FCAP_REC_END
// pages.bin    concatenated non-zero 64 KiB guest pages (referenced by offset in FCAP_REC_PAGE_RUN)
// textures.bin concatenated initial texture subresources (referenced by offset in FCAP_REC_TEX_SUB)
// blobs.bin    concatenated pipeline stage blobs (metallib / RDNA2 bytecode)
// SHA256SUMS   sha256sum-compatible digests of the four files
// No raw C structs or host pointers on disk. Unknown format versions, ABI mismatches (including format-1 info.bin captures with
// XN_RAW_SAMPLER_ROWS=256), unknown record types, truncated streams and checksum mismatches are refused with a named status.
#ifndef XNATIVE_FCAP_H
#define XNATIVE_FCAP_H

#include <stddef.h>
#include <stdint.h>
#include "exec.h"
#include "gpu_abi.h"
#include "mem.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
  FCAP_FORMAT_VERSION = 2u,
  FCAP_REC_VERSION_1  = 1u,
  FCAP_MAX_REC_TYPES  = 32u,
  FCAP_MAX_QUEUES     = 16u,
  FCAP_QUEUE_MAPS     = 15u, // must match src/exec/exec.c MAPS = QUEUES - 1 (map lane)
  FCAP_QUEUE_LANE     = 16u, // must match src/exec/exec.c LANE = QUEUES (conversion lane)
  FCAP_MAX_PAYLOAD    = 256u * 1024u * 1024u, // 256 MiB single-record sanity cap
};

// Header capture_flags bits (unknown bits are refused).
enum {
  FCAP_FLAG_HAS_ANCHORS    = 1u << 0,
  FCAP_FLAG_HAS_RDNA_BLOBS = 1u << 1,
  FCAP_FLAG_HAS_TWINS      = 1u << 2, // FCAP_REC_TWIN placement records present (absent in older captures)
  FCAP_FLAG_KNOWN_MASK     = FCAP_FLAG_HAS_ANCHORS | FCAP_FLAG_HAS_RDNA_BLOBS | FCAP_FLAG_HAS_TWINS,
};

// Texture record flags.
enum {
  FCAP_TEX_FLAG_LAZY       = 1u << 0,
  FCAP_TEX_FLAG_KNOWN_MASK = FCAP_TEX_FLAG_LAZY,
};

// PRESENT_PLANES flags (matches EXEC_PRESENT2_DO_NOT_WAIT; unknown bits are refused).
enum {
  FCAP_PRESENT2_DO_NOT_WAIT = 1u << 0,
  FCAP_PRESENT2_HDR10       = 1u << 1,
  FCAP_PRESENT2_KNOWN_MASK  = FCAP_PRESENT2_DO_NOT_WAIT | FCAP_PRESENT2_HDR10,
};

typedef enum {
  FCAP_OK = 0,
  FCAP_E_IO,
  FCAP_E_OLD_FORMAT,          // format-1 capture (info.bin / version 1)
  FCAP_E_MAGIC,               // Missing or invalid XNFCAP magic
  FCAP_E_VERSION,             // Unsupported format version
  FCAP_E_ABI_MISMATCH,        // ABI constant or struct-size mismatch against this build
  FCAP_E_UNSUPPORTED,         // Unknown header/record flag bit or feature
  FCAP_E_UNSUPPORTED_RECORD,  // Unknown record type or record version
  FCAP_E_SYNTAX,              // Malformed payload, trailing bytes, duplicate table entry
  FCAP_E_TRUNCATED,           // Unexpected EOF or missing FCAP_REC_END
  FCAP_E_CHECKSUM,            // SHA-256 mismatch on fcap.bin, aux file, or blob
  FCAP_E_NOMEM,
  FCAP_E_BAD_ARG,
  FCAP_E_COUNT
} FcapStatus;

typedef struct {
  FcapStatus status;
  char what[320];
} FcapErr;

const char *fcapStatusName(FcapStatus s);

typedef struct { uint8_t b[32]; } FcapHash;
int fcapHashIsZero(const FcapHash *h);
int fcapHashEqual(const FcapHash *a, const FcapHash *b);
const char *fcapHashHex(const FcapHash *h, char out[65]);
int fcapHashParseHex(const char *hex, size_t len, FcapHash *out);
void fcapHashBytes(const void *data, size_t len, FcapHash *out);

// Stable operation identifier: never relies on line position.
typedef struct {
  uint32_t queue;
  uint64_t submission;
  uint32_t list_ord;
  uint32_t op_ord;
} FcapOpId;

// Format canonically as "q<queue>:s<submission>:l<list_ord>:o<op_ord>".
int fcapOpIdFormat(const FcapOpId *id, char *out, size_t cap);
// Parse canonical op_id string; returns 1 on success, 0 on syntax error.
int fcapOpIdParse(const char *s, FcapOpId *out);
int fcapOpIdEqual(const FcapOpId *a, const FcapOpId *b);

typedef enum {
  FCAP_REC_QUEUE_TYPE  = 1,
  FCAP_REC_PAGE_RUN    = 2,
  FCAP_REC_TEXTURE     = 3,
  FCAP_REC_TEX_SUB     = 4,
  FCAP_REC_TEX_VIEW    = 5,
  FCAP_REC_PIPELINE    = 6,
  FCAP_REC_VIEW_ROW    = 7,
  FCAP_REC_SAMPLER_ROW = 8,
  FCAP_REC_ITEM        = 9,
  FCAP_REC_ANCHOR      = 10,
  FCAP_REC_UNCHECKED   = 11,
  FCAP_REC_END         = 12,
  FCAP_REC_TWIN        = 13, // twin placement; older captures have none
  FCAP_REC_MAX_KNOWN   = 13
} FcapRecType;

typedef struct {
  uint16_t rec_type;
  uint16_t rec_flags;
  uint32_t rec_version;
} FcapRecDecl;

typedef struct {
  uint32_t format_version;
  uint32_t header_flags;
  uint32_t abi_gpu_version;
  uint32_t abi_exec_version;
  uint32_t abi_raw_sampler_rows;
  uint32_t abi_raw_sampler_min_cap;
  uint32_t abi_mem_page_bytes;
  uint32_t abi_sizeof_gpu_env;
  uint32_t abi_sizeof_gpu_view_row;
  uint32_t abi_sizeof_gpu_sampler_row;
  uint32_t abi_sizeof_gpu_convert_job;
  uint32_t abi_sizeof_exec_stream;
  uint32_t queues;
  uint32_t view_rows;
  uint32_t sampler_rows;
  uint64_t frame_number;
  uint32_t capture_flags;
  char build_fingerprint[64];
  char machine_fingerprint[96];
  uint32_t rec_table_count;
  FcapRecDecl rec_table[FCAP_MAX_REC_TYPES];
} FcapHeader;

// Fills the header with this build's ABI constants and the full record-type table.
void fcapHeaderInitDefault(FcapHeader *hdr, uint32_t queues, uint32_t view_rows,
                           uint32_t sampler_rows, uint64_t frame_number,
                           const char *build_fp, const char *machine_fp);

// Checks the header against this build's ABI constants and known record types.
FcapStatus fcapHeaderValidate(const FcapHeader *hdr, FcapErr *err);

typedef struct {
  uint32_t queue;
  uint32_t queue_type; // ExecQueueType
} FcapQueueTypeRec;

typedef struct {
  uint32_t phys_id;
  uint32_t is_zero;     // 1 = all-zero page (not stored in pages.bin), 0 = stored at data_offset
  uint64_t data_offset; // byte offset in pages.bin (length is always MEM_PAGE)
} FcapPageEntry;

typedef struct {
  uint64_t va_base;
  uint32_t count;
  FcapPageEntry *entries;
} FcapPageRunRec;

typedef struct {
  uint32_t handle;
  uint32_t format, type, width, height, depth, levels, slices, samples, usage, flags;
} FcapTextureRec;

// Twin placement record (FCAP_REC_TWIN, record version 1): one per live twin storage of the coherence registry at frame start. MSAA twins
// are not in that registry and get no record.
enum {
  FCAP_TWIN_FLAG_WRITABLE   = 1u << 0, // GPU-writable twin (render target / depth / UAV)
  FCAP_TWIN_FLAG_LAZY       = 1u << 1, // Metal allocation deferred (exec lazy texture) at the snapshot
  FCAP_TWIN_FLAG_SPARSE     = 1u << 2, // placement-sparse BC twin (sparse_first_tail valid)
  FCAP_TWIN_FLAG_OPAQUE     = 1u << 3, // twin-only class: MSAA, 24-bit depth, or compression metadata
  FCAP_TWIN_FLAG_GPU_LOST   = 1u << 4, // registry marked the twin's GPU contents lost
  FCAP_TWIN_FLAG_IN_FRAME   = 1u << 5, // handle referenced by the frame (FCAP_REC_TEXTURE + subs present)
  FCAP_TWIN_FLAG_KNOWN_MASK = 0x3fu,
};

typedef struct {
  uint32_t handle;            // capture (exec) texture handle
  uint32_t stencil_handle;    // separate stencil twin handle, 0 = none
  uint64_t va, bytes;         // guest placement [va, va + bytes)
  uint32_t format;            // console (title DXGI) format
  uint32_t mode;              // console swizzle / tile mode (resolved; 0 = linear)
  uint32_t dim;               // D3D12_RESOURCE_DIMENSION (2 = 2D, 3 = 3D)
  uint32_t width, height, depth, levels, slices, samples;
  uint32_t planes, nmeta, family, plane0_e, plane0_block;
  uint64_t plane_at[2], plane_bytes[2]; // per-plane offset from va and size
  uint64_t meta_at[2], meta_bytes[2];   // metadata ranges (offsets from va)
  uint32_t flags;             // FCAP_TWIN_FLAG_*
  uint32_t usage;             // Metal usage bits of the twin
  uint32_t sparse_first_tail; // UINT32_MAX = not sparse
  uint32_t ntex;              // guest resources joined onto this twin
  uint32_t nslots;            // 64 KiB guest pages spanned
  uint32_t parts_cpu, parts_gpu, parts_both, parts_stale, parts_meta; // 16 KiB part states at the snapshot
} FcapTwinRec;

typedef struct {
  uint32_t handle, level, slice, plane;
  uint32_t width, height, depth;
  uint64_t row_bytes, data_offset, data_bytes;
  FcapHash sha256;
} FcapTexSubRec;

typedef struct {
  uint32_t handle, parent, format, type, level, levels, slice, slices;
} FcapTexViewRec;

typedef struct {
  uint64_t lib_offset, lib_bytes;
  FcapHash lib_sha256;
  uint64_t rdna_offset, rdna_bytes;
  FcapHash rdna_sha256;
  char name[96];
} FcapStageBlob;

typedef struct {
  uint32_t handle, key32;
  uint8_t key[32];
  uint32_t simd, group[3], guest_group[3], mesh;
  uint32_t targets, format[8], depth_format, samples;
  uint8_t blend[8][8], depth[8], stencil_front[4], stencil_back[4];
  uint32_t write_mask[8], strip_cut;
  FcapStageBlob stage[3]; // 0=geometry(vs/ms), 1=pixel, 2=compute
} FcapPipelineRec;

typedef struct {
  uint32_t row, generation, read_handle, write_handle, word1, word3;
} FcapViewRowRec;

typedef struct {
  uint32_t row;
  uint32_t w[4];
} FcapSamplerRowRec;

typedef enum {
  FCAP_ITEM_SUBMIT         = 1,
  FCAP_ITEM_CONVERT        = 2,
  FCAP_ITEM_SIGNAL         = 3,
  FCAP_ITEM_WAIT           = 4,
  FCAP_ITEM_WAIT_LABEL     = 5,
  FCAP_ITEM_PRESENT        = 6,
  FCAP_ITEM_PRESENT_PLANES = 7,
  FCAP_ITEM_MAP            = 8,
} FcapItemKind;

// Owned stream arrays for FCAP_ITEM_SUBMIT (freed via fcapItemFree).
typedef struct {
  uint32_t flags;
  uint32_t nops, npasses, ndraws, ndispatches, ncopies, nclears, nrects, nbarriers;
  uint32_t nlabels, nresolves, nmaps, npage_list, nrasters, nbinds;
  uint32_t nbuild_as, ncopy_as, nrt_geoms;
  uint64_t upload_bytes;
  ExecOp *ops;
  ExecPass *passes;
  ExecDraw *draws;
  ExecDispatch *dispatches;
  ExecCopy *copies;
  ExecClear *clears;
  ExecRect *rects;
  ExecBarrier *barriers;
  ExecLabel *labels;
  ExecResolve *resolves;
  ExecMap *maps;
  uint32_t *page_list;
  ExecRaster *rasters;
  ExecBind *binds;
  uint8_t *upload;
  ExecBuildAS *build_as;
  ExecCopyAS *copy_as;
  ExecRtGeom *rt_geoms;
} FcapStreamData;

typedef struct {
  FcapItemKind kind;
  FcapOpId id; // queue, submission, list_ord, op_ord (base 0 for SUBMIT)
  union {
    FcapStreamData submit;
    struct { uint32_t njobs; GpuConvertJob *jobs; } convert;
    struct { uint64_t fence_id, value, initial_cell; } fence;
    struct { uint64_t va, mask, value; uint32_t bytes, cmp; } wait_label;
    struct { uint32_t image_handle; int32_t src[4]; uint32_t interval_us; uint64_t token; } present;
    struct { uint32_t plane0, plane1; uint64_t frame_no; uint32_t p2_flags; } present_planes;
    struct { uint32_t nmaps, npage_list; ExecMap *maps; uint32_t *page_list; } map_op;
  } u;
} FcapItemRec;

void fcapItemFree(FcapItemRec *it);
// Build a borrowed ExecStream view over FcapStreamData for execSubmit.
ExecStream fcapStreamView(const FcapStreamData *sd);

typedef enum {
  FCAP_ANCHOR_PRESENT    = 1,
  FCAP_ANCHOR_ATTACHMENT = 2,
  FCAP_ANCHOR_BUFFER     = 3,
} FcapAnchorKind;

typedef struct {
  FcapAnchorKind kind;
  FcapOpId op_id;
  int32_t slot;        // 0..7 color, 8 depth, -1 present/buffer
  uint32_t resource_id;
  uint32_t width, height, format;
  uint64_t bytes;
  FcapHash sha256;
  char name[64];
} FcapAnchorRec;

typedef struct {
  FcapOpId op_id;
  char resource_kind[24];
  char resource_id[64];
  char sub_id[64];
  char reason[128];
} FcapUncheckedRec;

typedef struct {
  uint64_t total_records;
  uint64_t total_payload_bytes;
  FcapHash stream_sha256;
  uint64_t pages_bytes;
  FcapHash pages_sha256;
  uint64_t textures_bytes;
  FcapHash textures_sha256;
  uint64_t blobs_bytes;
  FcapHash blobs_sha256;
} FcapEndRec;

typedef struct FcapWriter FcapWriter;

FcapWriter *fcapWriterOpen(const char *dir, const FcapHeader *hdr, FcapErr *err);
// Append binary payloads to aux files; returns byte offset and updates aux SHA-256.
FcapStatus fcapWriterAppendPage(FcapWriter *w, const void *page_bytes, uint64_t *out_offset, FcapErr *err);
FcapStatus fcapWriterAppendTexSub(FcapWriter *w, const void *bytes, size_t len,
                                  uint64_t *out_offset, FcapHash *out_sha256, FcapErr *err);
FcapStatus fcapWriterAppendBlob(FcapWriter *w, const void *bytes, size_t len,
                                uint64_t *out_offset, FcapHash *out_sha256, FcapErr *err);

FcapStatus fcapWriteQueueType(FcapWriter *w, const FcapQueueTypeRec *r, FcapErr *err);
FcapStatus fcapWritePageRun(FcapWriter *w, const FcapPageRunRec *r, FcapErr *err);
FcapStatus fcapWriteTexture(FcapWriter *w, const FcapTextureRec *r, FcapErr *err);
FcapStatus fcapWriteTexSub(FcapWriter *w, const FcapTexSubRec *r, FcapErr *err);
FcapStatus fcapWriteTexView(FcapWriter *w, const FcapTexViewRec *r, FcapErr *err);
FcapStatus fcapWritePipeline(FcapWriter *w, const FcapPipelineRec *r, FcapErr *err);
FcapStatus fcapWriteViewRow(FcapWriter *w, const FcapViewRowRec *r, FcapErr *err);
FcapStatus fcapWriteSamplerRow(FcapWriter *w, const FcapSamplerRowRec *r, FcapErr *err);
FcapStatus fcapWriteItem(FcapWriter *w, const FcapItemRec *r, FcapErr *err);
FcapStatus fcapWriteAnchor(FcapWriter *w, const FcapAnchorRec *r, FcapErr *err);
FcapStatus fcapWriteUnchecked(FcapWriter *w, const FcapUncheckedRec *r, FcapErr *err);
FcapStatus fcapWriteTwin(FcapWriter *w, const FcapTwinRec *r, FcapErr *err);

// Writes FCAP_REC_END, atomically renames aux/fcap.bin/SHA256SUMS, and always frees w
// (cleaning up temporary files if closing fails).
FcapStatus fcapWriterClose(FcapWriter *w, FcapEndRec *out_end, FcapErr *err);
// Aborts and cleans up temporary files on failure.
void fcapWriterAbort(FcapWriter *w);

typedef struct FcapReader FcapReader;

// Opens <dir>, refuses format-1 captures, validates header + ABI + record table.
FcapReader *fcapReaderOpen(const char *dir, FcapErr *err);
const FcapHeader *fcapReaderHeader(const FcapReader *r);
// FCAP_REC_TWIN records are skipped (still hashed) unless the reader asks for them. Older captures contain none.
void fcapReaderWantTwins(FcapReader *r, int want);

// Read next raw framed record. When rec_type == FCAP_REC_END, validates stream SHA-256 and trailing EOF.
// Caller frees *out_payload (may be NULL if *out_len == 0).
// Returns FCAP_OK; *out_eof=1 after FCAP_REC_END was consumed.
FcapStatus fcapReaderNextRaw(FcapReader *r, uint32_t *out_type, uint8_t **out_payload,
                             size_t *out_len, int *out_eof, FcapErr *err);

// Decode typed payloads (the payload length must be exact: trailing bytes fail with FCAP_E_SYNTAX).
FcapStatus fcapDecodeQueueType(const uint8_t *p, size_t n, FcapQueueTypeRec *out, FcapErr *err);
FcapStatus fcapDecodePageRun(const uint8_t *p, size_t n, FcapPageRunRec *out, FcapErr *err);
FcapStatus fcapDecodeTexture(const uint8_t *p, size_t n, FcapTextureRec *out, FcapErr *err);
FcapStatus fcapDecodeTexSub(const uint8_t *p, size_t n, FcapTexSubRec *out, FcapErr *err);
FcapStatus fcapDecodeTexView(const uint8_t *p, size_t n, FcapTexViewRec *out, FcapErr *err);
FcapStatus fcapDecodePipeline(const uint8_t *p, size_t n, FcapPipelineRec *out, FcapErr *err);
FcapStatus fcapDecodeViewRow(const uint8_t *p, size_t n, FcapViewRowRec *out, FcapErr *err);
FcapStatus fcapDecodeSamplerRow(const uint8_t *p, size_t n, FcapSamplerRowRec *out, FcapErr *err);
FcapStatus fcapDecodeItem(const uint8_t *p, size_t n, FcapItemRec *out, FcapErr *err);
FcapStatus fcapDecodeAnchor(const uint8_t *p, size_t n, FcapAnchorRec *out, FcapErr *err);
FcapStatus fcapDecodeUnchecked(const uint8_t *p, size_t n, FcapUncheckedRec *out, FcapErr *err);
FcapStatus fcapDecodeEnd(const uint8_t *p, size_t n, FcapEndRec *out, FcapErr *err);
FcapStatus fcapDecodeTwin(const uint8_t *p, size_t n, FcapTwinRec *out, FcapErr *err);

// Read verified slice from pages.bin / textures.bin / blobs.bin (verifies sha256 when non-NULL).
FcapStatus fcapReaderReadAux(const FcapReader *r, const char *filename, uint64_t offset,
                             size_t len, const FcapHash *expect_sha256, void *out_buf, FcapErr *err);

// Full integrity check of <dir>: parses every record, validates stream SHA-256, verifies aux file
// sizes, SHA-256s, per-slice texture SHA-256s, per-blob pipeline SHA-256s, and required SHA256SUMS.
FcapStatus fcapVerifyDir(const char *dir, FcapHeader *out_hdr, FcapEndRec *out_end, FcapErr *err);

void fcapReaderClose(FcapReader *r);

#ifdef __cplusplus
}
#endif
#endif
