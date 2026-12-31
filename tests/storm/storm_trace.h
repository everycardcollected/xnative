// The storm trace format, version 1: one JSON object per line. Only calls are in it (resources and heaps, placed views, descriptor copies, page
// mappings, submissions with op counts and root ranges, fences, label writes and waits, presents, pacing waits), no GPU data and no guest memory.
// Line 1 is a `header` object with magic="XNSTORM" and version=1. A reader refuses an unknown version, ABI, record type or key, a double key, a bad
// integer, an embedded NUL, a truncated file and missing fields.
#ifndef XNATIVE_STORM_TRACE_H
#define XNATIVE_STORM_TRACE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STORM_TRACE_MAGIC       "XNSTORM"
#define STORM_TRACE_VERSION     1u
#define STORM_TRACE_ABI_VERSION 1u
#define STORM_TRACE_MAX_QUEUES  16u
#define STORM_TRACE_MAX_LINE    4096u

typedef enum {
  STORM_TRACE_OK = 0,
  STORM_TRACE_E_IO,
  STORM_TRACE_E_SYNTAX,
  STORM_TRACE_E_MAGIC,
  STORM_TRACE_E_VERSION,
  STORM_TRACE_E_ABI,
  STORM_TRACE_E_NO_HEADER,
  STORM_TRACE_E_DUP_HEADER,
  STORM_TRACE_E_UNKNOWN_OP,
  STORM_TRACE_E_UNKNOWN_FIELD,
  STORM_TRACE_E_DUP_FIELD,
  STORM_TRACE_E_RANGE,
  STORM_TRACE_E_EMPTY,
  STORM_TRACE_E_NOMEM,
} StormTraceStatus;

typedef enum {
  STORM_OP_VA_RESERVE = 1,    // reserve guest VA slot (pages, commit=0|1)
  STORM_OP_VA_FREE,           // release guest VA slot
  STORM_OP_HEAP_CREATE,       // D3D12 heap create (id, heap_type, pages)
  STORM_OP_HEAP_RELEASE,      // D3D12 heap release (id)
  STORM_OP_DHEAP_CREATE,      // descriptor heap create (id, dh_type, num_descs, shader_visible)
  STORM_OP_DHEAP_RELEASE,     // descriptor heap release (id)
  STORM_OP_RES_CREATE,        // committed buffer/tex or placed tex at VA (id, kind, va_slot, va_off, width, height, dxgi_fmt, flags, mips)
  STORM_OP_RES_RELEASE,       // release COM resource (id)
  STORM_OP_RES_REVIVE,        // revive placed resource (id)
  STORM_OP_VIEW_CREATE,       // create SRV/UAV/RTV view in descriptor heap (heap_id, slot, res_id, view_kind, dxgi_fmt)
  STORM_OP_DESC_COPY,         // CopyDescriptorsSimple (dst_heap, dst_slot, src_heap, src_slot, count)
  STORM_OP_MAP_PAGES,         // CopyPageMappingsBatchX / gfxQueueMapPages (queue, va_slot, first_page, num_pages, phys_base, unmap, flags)
  STORM_OP_SUBMIT,            // ExecuteCommandLists (queue, list_ops, root_heap_id, root_slot_base, root_slot_count, target_res_id, label_va_slot, label_off, label_val, fault_inject)
  STORM_OP_FENCE_CREATE,      // CreateFence (id, initial)
  STORM_OP_FENCE_RELEASE,     // Release fence (id)
  STORM_OP_FENCE_SIGNAL_GPU,  // Queue::Signal (queue, id, value)
  STORM_OP_FENCE_SIGNAL_CPU,  // Fence::Signal (id, value)
  STORM_OP_FENCE_WAIT_GPU,    // Queue::Wait (queue, id, value)
  STORM_OP_LABEL_WRITE_GPU,   // gfxQueueWriteLabel (queue, va_slot, off, bytes, value)
  STORM_OP_LABEL_WAIT_GPU,    // gfxQueueWaitLabel (queue, va_slot, off, bytes, cmp, value)
  STORM_OP_BATCH_BEGIN,       // execBatchBegin (hold dispatch until batch_end)
  STORM_OP_BATCH_END,         // execBatchEnd
  STORM_OP_PRESENT,           // PresentX (queue, res_id, token, flags)
  STORM_OP_FRAME_PACE_WAIT,   // WaitFrameEventX (event_type, timeout_ms, max_in_flight)
  STORM_OP_DRAIN,             // wait for all queues to become idle
} StormOpKind;

// Resource creation kinds for STORM_OP_RES_CREATE
enum {
  STORM_RES_COMMITTED_BUF = 0,
  STORM_RES_COMMITTED_TEX = 1,
  STORM_RES_PLACED_TEX    = 2,
};

// View creation kinds for STORM_OP_VIEW_CREATE
enum {
  STORM_VIEW_SRV = 0,
  STORM_VIEW_UAV = 1,
  STORM_VIEW_RTV = 2,
};

// Label wait compare ops (matches ExecCmp in include/exec.h)
enum {
  STORM_CMP_GE = 0,
  STORM_CMP_EQ = 1,
  STORM_CMP_NE = 2,
  STORM_CMP_GT = 3,
};

typedef struct {
  uint32_t version;
  uint32_t abi_version;
  uint32_t queues;
  uint32_t view_rows;
  uint32_t sampler_rows;
  char name[64];
} StormTraceHeader;

typedef struct {
  StormOpKind kind;
  uint32_t line_no;
  // Common object/queue identifiers and parameters (strictly API-level metadata, zero payload bytes)
  uint32_t id;
  uint32_t id2;
  uint32_t queue;
  uint32_t sub_kind;      // res kind / dh_type / view_kind / heap_type / event_type
  uint32_t flags;         // resource flags / map flags / present flags / shader_visible / unmap / commit / fault_inject
  uint32_t va_slot;
  uint32_t va_off;        // byte offset within VA slot (or first_page for map_pages)
  uint32_t width;         // width / pages / num_descs / list_ops / count / bytes
  uint32_t height;        // height / slot / dst_slot / phys_base / max_in_flight
  uint32_t dxgi_fmt;      // DXGI format / src_slot / root_slot_base / cmp
  uint32_t mips;          // mip count / root_slot_count / target_res_id
  uint32_t aux_slot;      // optional label VA slot on submit
  uint32_t aux_off;       // optional label byte offset on submit
  uint64_t value;         // fence value / label value / present token / timeout_ms
} StormOp;

typedef struct {
  StormTraceHeader hdr;
  StormOp *ops;
  size_t nops;
  size_t cap;
} StormTrace;

const char *stormTraceStatusName(StormTraceStatus st);
const char *stormOpKindName(StormOpKind kind);

void stormTraceInit(StormTrace *tr, const StormTraceHeader *hdr);
void stormTraceFree(StormTrace *tr);
StormTraceStatus stormTracePush(StormTrace *tr, const StormOp *op);

// Streaming JSONL writer (suitable for live `--trace` hooks in src/gfx/ as well as tests).
StormTraceStatus stormTraceWriteHeader(FILE *fp, const StormTraceHeader *hdr);
StormTraceStatus stormTraceWriteOp(FILE *fp, const StormOp *op);
StormTraceStatus stormTraceSaveFile(const char *path, const StormTrace *tr, char err[256]);

// Strict fail-closed JSONL reader.
StormTraceStatus stormTraceLoadBuf(const char *buf, size_t len, StormTrace *out, char err[256]);
StormTraceStatus stormTraceLoadFile(const char *path, StormTrace *out, char err[256]);

#ifdef __cplusplus
}
#endif
#endif
