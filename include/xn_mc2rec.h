// Event recorder: a versioned binary trace of what the runtime does with guest memory and textures, for replay in tests (tests/texmem).
// Off by default and free when off: every tap is `if (xnrecOn()) ...`, one relaxed load of a global that is written once at start-up. When on,
// producers (game, GPU-completion, executor and fault-handling threads) push fixed-layout records into one bounded lock-free MPSC ring (CAS on the
// head, per-slot sequence words) and never block or wait; one writer thread drains the ring to the file. A record that does not fit is dropped and
// counted, and the writer puts an XNREC_DROP record in the stream: any DROP makes the trace INCOMPLETE (fail closed).
// File: XnrecFileHeader, then records, each an XnrecHdr followed by `len` payload bytes. All integers little endian. Payload layouts are the structs
// below (no padding; sizes are static-asserted). Readers accept versions 1 to 4; records of an older version are unchanged in a newer one.
// Version 2 adds WRITESET, TICKET_ITEMS, OBSERVE/WATCH (armed only with XNATIVE_MC2_OBSERVE), the accessing path in FAULT (`src`, padding in v1) and
// the access of a DirectStorage bracket in DS_WRITE (`access`, 0 in v1).
// Version 3 adds HEAPCHUNK (the buffer-descriptor page runs of one 64 KiB chunk of a shader-visible view heap, emitted when the chunk's bytes change)
// and DESCRANGES (per SUBMIT item: the heaps its draws and dispatches bind, by content hash, and every other raw reach: root descriptors as
// UNBOUNDED, vertex, index, indirect and spill ranges).
// Version 4 changes no layout: RAWPAGES is 36, because v3 traces use 34 for two different records (DESCHEAP in LOG mode, and RAWPAGES). A v4 34 is
// DESCHEAP only, and needs XNREC_HF_DESC_LOG. For a v3 trace a reader decides once for the whole trace: with XNREC_HF_DESC_LOG, 34 is DESCHEAP; without
// it, and when the first 34 is a RAWPAGES CONFIG record (32 bytes, ticket 0, n 0, flags CONFIG | LAST), 34 is RAWPAGES. Both or neither: refuse the trace.
#ifndef XN_MC2REC_H
#define XN_MC2REC_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { XNREC_VERSION = 4 };
#define XNREC_MAGIC "XNMC2TR"

typedef enum {
  XNREC_FRAME = 1,          // XnrecFrame: a guest present (bridge PresentX)
  XNREC_ITEM = 2,           // XnrecItem: an executor queue item, at put (arrival assigned)
  XNREC_SUBMIT_OPS = 3,     // XnrecOpsHdr + XnrecOperand[]: explicit operands of a SUBMIT stream (keyed by tok)
  XNREC_TICKET_COMMIT = 4,  // XnrecTicket: a command buffer committed
  XNREC_ITEM_RUN = 5,       // XnrecItemRun: the executor starts encoding an item (exec thread)
  XNREC_TICKET_END = 6,     // XnrecTicket: a command buffer retired (completion)
  XNREC_TWIN_CREATE = 7,    // XnrecTwin: texAdd (a new twin storage) or the start-up snapshot
  XNREC_TWIN_JOIN = 8,      // XnrecJoin: texJoin onto an existing twin storage
  XNREC_TWIN_REMOVE = 9,    // XnrecU64x2: texRemove(tid)
  XNREC_TWIN_GONE = 10,     // XnrecGone: the runtime hands a twin's handles back (storage released)
  XNREC_MAP_EDIT = 11,      // XnrecMapEdit: a GPU page-map edit applied by the executor
  XNREC_FAULT = 12,         // XnrecFault: a guest CPU coherence fault (tex touch), with timing and outcome
  XNREC_COPY = 13,          // XnrecCopyHdr + XnrecCopyJob[]: the runtime's conversions (copies)
  XNREC_SWEEP = 14,         // XnrecSweep: an eviction sweep (placed-SRV sweep, dematerialize sweep)
  XNREC_DS_REQ = 15,        // XnrecDsReq: DirectStorage EnqueueRequest
  XNREC_DS_SUBMIT = 16,     // XnrecU64x2: DirectStorage Submit (a = queue id)
  XNREC_DS_SIGNAL_ENQ = 17, // XnrecU64x2: DirectStorage EnqueueSignal (a = fence id, b = value)
  XNREC_DS_WRITE = 18,      // XnrecDsWrite: a DirectStorage host write into guest memory (begin..end)
  XNREC_DS_FENCE = 19,      // XnrecU64x2: DirectStorage completion fence signal (a = fence id, b = value)
  XNREC_STATUS = 20,        // XnrecStatus: writer-injected, about every 100 ms
  XNREC_DROP = 21,          // XnrecStatus: writer-injected when records were dropped (trace INCOMPLETE)
  XNREC_ALIAS = 22,         // XnrecAlias: current() alias switch (readback of the old owner)
  XNREC_FOOTER = 23,        // XnrecStatus: writer-injected at a clean stop
  XNREC_TEST = 24,          // XnrecTest: unit tests only
  // v2
  XNREC_WRITESET = 25,      // XnrecWsHdr + XnrecWsRow[]: UAV-dirty rows drained at a ticket end (gfxEnded), one or
                            // more records per ticket end (n may be 0: the drain found nothing)
  XNREC_TICKET_ITEMS = 26,  // XnrecTiHdr + uint64_t arrivals[]: items run on the committing thread since its last commit
  XNREC_OBSERVE = 27,       // XnrecObs: the first access to watched pages (XNATIVE_MC2_OBSERVE)
  XNREC_WATCH = 28,         // XnrecWatch: pages armed for OBSERVE (the range of a write-back to the guest)
  XNREC_HOST_WRITE = 29,    // XnrecMemEv: a host write into guest memory was granted (a = XNREC_SRC_*)
  XNREC_CPU_MAP = 30,       // XnrecMemEv: a CPU map edit stood (a = first backing page or ~0, b = XNREC_MAP_*)
  // v3
  XNREC_HEAPCHUNK = 31,     // XnrecHcHdr + XnrecRun[]: a view-heap chunk's content changed (or is seen first)
  XNREC_DESCRANGES = 32,    // XnrecDrHdr + XnrecDrEnt[]: a SUBMIT item's raw reach (keyed by tok, before its ITEM)
  XNREC_SHADERCODE = 33,    // XnrecScHdr + bytes: a shader container's bytes, once per digest (DESCRANGES names digests)
  XNREC_DESCHEAP = 34,      // XnrecU64x2: LOG mode: a shader-visible view heap registered (a = va, b = descriptors)
  XNREC_DESCWRITE = 35,     // XnrecDwHdr + bytes: LOG mode: bytes the descriptor API wrote into a registered heap
  XNREC_RAWMASK = 37,       // XnrecRmHdr + XnrecRmEnt[]: a ticket's partial W pages (256 B block masks), before its RAWPAGES
  XNREC_WSOP = 39,          // XnrecWsHdr + XnrecWsOpRow[]: the per-ticket WRITESET with each row's op mask (mc2)
  XNREC_WSOPMAP = 40,       // XnrecWsOpMap: the item (queue, number) an op ordinal of a ticket encodes
  // With xnrecPaOn, in every core mode:
  XNREC_MAP_EDIT_PAGES = 41, // XnrecMepHdr + uint32_t pages[n]: a GPU page-map edit's pages, next to its MAP_EDIT
  XNREC_OBSERVE_PA = 42,     // XnrecObsPa: a gate OBSERVE with the mem page the access hit (one per access)
  // A cold pipeline build can stop frames for 10 s or more, and is no coherence hang:
  XNREC_PSO_WAIT = 43,       // XnrecU64x2: a D3D queue thread's wait on unready pipelines (gfxPsoWaitAllDeferred), by
                             // tid: a = XNREC_PSOW_BEGIN (b = pipelines in the batch), READY or TIMEOUT (b = wait ns)
  // Game recording for the memory rewrite's replay tests (XNREC_START_GAME, XNATIVE_MC2_GAME=1; header flag XNREC_HF_GAME).
  // MAP_EDIT_PAGES is on with it.
  XNREC_RES = 44,            // XnrecRes + XnrecResMip[]: the title created a texture resource
  XNREC_VIEW = 45,           // XnrecView: a view row got new contents; image descriptors carry (row, gen) in words 4 and 5
  XNREC_SCAN = 46,           // XnrecScanHdr + XnrecScanEnt[]: rows a descriptor scan found newly named, or no longer named
  XNREC_FRAME3D = 47,        // XnrecU64x2: a = present number, b = 3D frame number (f3d) that present carried
  // 38 stays unused: older traces have records of a removed writer under it (u64 k, u64 id, u32 flags, u32 n, u64 words[n]).
} XnrecType;

typedef struct {
  char magic[8];            // "XNMC2TR\0"
  uint32_t version, header_bytes;
  uint64_t t0_ns;           // CLOCK_UPTIME_RAW ns at start
  uint64_t ring_slots;
  uint32_t slot_bytes, pid;
  uint32_t flags;           // v2: XNREC_HF_* (0 in v1)
  uint8_t reserved[20];
} XnrecFileHeader;
enum { XNREC_HF_WRITESET = 1, XNREC_HF_TICKET_ITEMS = 2, XNREC_HF_OBSERVE = 4, XNREC_HF_MEMEV = 8, // MEMEV: HOST_WRITE/CPU_MAP taps on
       XNREC_HF_DESCRANGES = 16, XNREC_HF_DESC_SCAN = 32, // v3: DESCRANGES on; DESC_SCAN: every chunk re-read at every submit
       XNREC_HF_DESC_LOG = 64,                            // v3 LOG: heaps as DESCHEAP + DESCWRITE records, no HEAPCHUNK
       XNREC_HF_MEP_LAST = 128,                           // v4: MAP_EDIT_PAGES n's top bit marks an edit's last record
       XNREC_HF_GAME = 512,                               // RES, VIEW, SCAN, FRAME3D and MAP_EDIT_PAGES records on
       XNREC_HF_PSO_WAIT = 256 };                         // v4: PSO_WAIT records on (a frame gap's pipeline waits are known)
enum { XNREC_PSOW_BEGIN = 0, XNREC_PSOW_READY = 1, XNREC_PSOW_TIMEOUT = 2 };
_Static_assert(sizeof(XnrecFileHeader) == 64, "XnrecFileHeader");

typedef struct {
  uint16_t type, len;       // len: payload bytes after this header
  uint32_t tid;             // mach thread port of the producer (0: writer-injected)
  uint64_t t_ns;            // CLOCK_UPTIME_RAW ns
} XnrecHdr;
_Static_assert(sizeof(XnrecHdr) == 16, "XnrecHdr");

typedef struct { uint64_t fno; } XnrecFrame;
typedef struct {
  uint64_t va, bytes, serial;       // serial: the resource's own number, never reused
  uint32_t format, width, height, depth, levels, slices, samples, flags, mode, nmip; // format DXGI; flags D3D12_RESOURCE_FLAG_*; mode: tile mode
  uint64_t slice_stride;            // bytes from a mip of plane 0 to the same mip of the next slice (0: one slice)
} XnrecRes;
typedef struct { uint64_t off, bytes; } XnrecResMip;  // plane 0, slice 0, by level: texSub's span from va + off (mips in one tail share it)
_Static_assert(sizeof(XnrecRes) == 72 && sizeof(XnrecResMip) == 16, "XnrecRes");
enum { XNREC_RES_MIPS = 16 };
typedef struct {
  uint64_t serial, va;
  uint32_t row, gen, format;        // format DXGI
  uint16_t level, levels, slice, slices;
  uint32_t flags;                   // XNREC_VF_*
} XnrecView;
_Static_assert(sizeof(XnrecView) == 40, "XnrecView");
enum { XNREC_VF_UAV = 1, XNREC_VF_STENCIL = 2 };
// SCAN: one scan of every CBV_SRV_UAV heap, CPU-only heaps included, as changes since the scan before it; split over
// records, XNREC_SCF_LAST on the last (n may be 0). EXACT off: a heap could not be read, "gone" rows may still be named.
typedef struct { uint64_t scan; uint32_t n, flags; } XnrecScanHdr;
typedef struct { uint32_t row, gen; } XnrecScanEnt;     // row | XNREC_SCE_GONE: no longer named
_Static_assert(sizeof(XnrecScanHdr) == 16 && sizeof(XnrecScanEnt) == 8, "XnrecScan");
enum { XNREC_SCF_LAST = 1, XNREC_SCF_EXACT = 2, XNREC_SCAN_MAX = 52 };
#define XNREC_SCE_GONE 0x80000000u
typedef struct { uint64_t a, b; } XnrecU64x2;

// Executor item kinds (exec.c's enum, EXEC_CAP_Q_* for the first 7).
enum { XNREC_K_SUBMIT, XNREC_K_SIGNAL, XNREC_K_WAIT, XNREC_K_WAIT_LABEL, XNREC_K_PRESENT, XNREC_K_PRESENT2,
       XNREC_K_CONVERT, XNREC_K_READ, XNREC_K_FAIL_PRODUCER, XNREC_K_RESET_QUEUE };
// Per kind: SUBMIT a=number b=nops c=map_only; SIGNAL/WAIT a=fence id b=value; WAIT_LABEL a=va b=mask c=value d=bytes e=cmp; PRESENT a=image b=token;
// PRESENT2 a=plane0 b=plane1 c=frame_no; CONVERT a=njobs d=scope b=0.
typedef struct {
  uint64_t arrival, a, b, c, tok;
  uint32_t queue, kind, d, e;
} XnrecItem;
_Static_assert(sizeof(XnrecItem) == 56, "XnrecItem");

typedef struct { uint64_t arrival; uint64_t committed; } XnrecItemRun; // committed: e->committed when it starts

typedef struct { uint64_t ticket; uint32_t queues_mask, flags; } XnrecTicket; // COMMIT flags: 1 maint 2 submitted; END flags: 1 failed
enum { XNREC_TC_MAINT = 1, XNREC_TC_SUBMITTED = 2, XNREC_TC_FAILED = 1 };

// SUBMIT operands. A stream is split over records of at most XNREC_OPS_MAX operands, all with the item's tok.
enum {
  XNREC_O_TARGET = 1,     // a=handle; flags R (load) / W (not read-only); x=level, y=slice; z: 0 color, 1 depth, 2 stencil
  XNREC_O_PASS = 2,       // a=first draw, b=draws (bindless shader access: read ALL, write ALL through UAVs)
  XNREC_O_DISPATCH = 3,   // a=bind index; b=indirect args va (bindless: read ALL, write ALL)
  XNREC_O_COPY_TEX = 4,   // a=handle; flags R (source) or W (destination); x=level, y=slice, z=copy kind
  XNREC_O_COPY_RAW = 5,   // a=va, b=bytes; flags R (source) or W (destination); z=copy kind
  XNREC_O_CLEAR_TEX = 6,  // a=handle; W; x=level, y=slice
  XNREC_O_CLEAR_RAW = 7,  // a=va, b=bytes; W
  XNREC_O_LABEL = 8,      // a=va, b=value; x=bytes, y=clock
  XNREC_O_MAP = 9,        // a=va, b=pages; x=first page id (low 16 bits), y=high 16 bits
  XNREC_O_RESOLVE = 10,   // a=to_va, b=count; W
  XNREC_O_BUILD_AS = 11,  // a=dst_va, b=src_va; W
  XNREC_O_COPY_AS = 12,   // a=dst_va, b=src_va; W
  XNREC_O_UPLOAD = 13,    // a=upload bytes (inline stream data)
  XNREC_O_BARRIER = 14,   // a=after, b=before stages
};
enum { XNREC_F_R = 1, XNREC_F_W = 2 };
typedef struct {
  uint64_t a, b;
  uint32_t op;            // op index in the stream
  uint8_t cls, flags;
  uint16_t x, y, z;
  uint32_t pad;
} XnrecOperand;
_Static_assert(sizeof(XnrecOperand) == 32, "XnrecOperand");
typedef struct { uint64_t tok; uint32_t first, n; } XnrecOpsHdr; // first: index of the first operand here
_Static_assert(sizeof(XnrecOpsHdr) == 16, "XnrecOpsHdr");
enum { XNREC_OPS_MAX = 13 };
// A record is at most 8 ring slots of 56 payload bytes: 16 header + 432 payload.
enum { XNREC_MAX_PAYLOAD = 432 };

// The runtime's copies. reason: XNREC_R_*; variant: the exec entry point / conversion scope.
enum {
  XNREC_R_OTHER = 0, XNREC_R_UPLOAD = 1, XNREC_R_EAGER_WB = 2, XNREC_R_BLIND_SWEEP = 3, XNREC_R_UAV_DIRTY = 4,
  XNREC_R_ENDED = 5, XNREC_R_FAULT_RB = 6, XNREC_R_ALIAS = 7, XNREC_R_MAP = 8, XNREC_R_SYNC_ONE = 9,
  XNREC_R_DS_SYNC = 10, XNREC_R_EAGER_OTHER = 11,
};
typedef struct { uint64_t tok; uint32_t first, n; uint8_t reason, scope, pad[6]; } XnrecCopyHdr;
_Static_assert(sizeof(XnrecCopyHdr) == 24, "XnrecCopyHdr");
typedef struct {
  uint64_t va, bytes;
  uint32_t handle;
  uint8_t to_title, kernel;
  uint16_t level, slice, pad;
  uint32_t pad2;
} XnrecCopyJob;
_Static_assert(sizeof(XnrecCopyJob) == 32, "XnrecCopyJob");
enum { XNREC_COPY_MAX = 12 };

typedef struct {
  uint64_t va, bytes;
  uint64_t plane_bytes[2], meta_bytes;
  uint32_t tid, handle, stencil, mode;
  uint32_t dim, width, height, depth;
  uint32_t levels, slices, format, sparse_tail;
  uint8_t planes, nmeta, family, e;
  uint8_t block, writable, snapshot, fresh;
} XnrecTwin;
_Static_assert(sizeof(XnrecTwin) == 96, "XnrecTwin");

typedef struct { uint64_t va; uint32_t tid, handle, stencil; uint8_t writable, stale, rc, pad; } XnrecJoin;
_Static_assert(sizeof(XnrecJoin) == 24, "XnrecJoin");
typedef struct { uint64_t after_ticket; uint32_t handle, stencil; } XnrecGone;
typedef struct { uint64_t va, ticket, number; uint32_t pages, first_page, queue, njobs; } XnrecMapEdit;
_Static_assert(sizeof(XnrecMapEdit) == 40, "XnrecMapEdit");

// A coherence fault (tex touch). outcome bits: XNREC_FO_*; times in ns.
enum {
  XNREC_FO_UNCOVERED = 1, XNREC_FO_DONE = 2, XNREC_FO_BY_HAND = 4, XNREC_FO_WAIT_EAGER = 8,
  XNREC_FO_READBACK = 16, XNREC_FO_WAIT_TURN = 32,
};
// src (v2): the path that asked, XNREC_SRC_* (0 in v1). access: MEM_R 1, MEM_W 2, MEM_X 4.
enum { XNREC_SRC_UNKNOWN = 0, XNREC_SRC_CPU = 1, XNREC_SRC_HOST = 2, XNREC_SRC_PIN = 3, XNREC_SRC_PAGE = 4 };
typedef struct {
  uint64_t fva, total_ns, eager_ns, rb_ns, rb_bytes;
  uint32_t page, part, access, fbytes;
  uint32_t outcome, rounds, n_eager, n_rb_jobs;
  uint32_t ret, src;
} XnrecFault;
_Static_assert(sizeof(XnrecFault) == 80, "XnrecFault");

typedef struct { uint64_t fno, ns; uint32_t kind, count; } XnrecSweep; // kind 1 placed, 2 dematerialize
typedef struct { uint64_t queue, dst_va, size, options; } XnrecDsReq;
// phys: 1 physical-page bracket (va = pfn<<32|offset). ok: 1 begin, 2 end. access (v2; 0 in v1): MEM_R 1 / MEM_W 2 of
// the bracket (physical-page brackets are writes).
// Only the begin describes the access. The end has access 0, and for a physical page offset 0 and bytes 0 too: a reader
// takes them from the begin before it on the same thread (XnrecHdr.tid; a thread has one bracket at a time). A begin
// without an end was refused by mem: nothing was written. pfn is the title's page number, not mem's: mem's page is
// (pfn >> 4) - 1 (ds_phys_page_begin, src/app/xnative_run.m).
typedef struct { uint64_t va, bytes, access; uint32_t phys, ok; } XnrecDsWrite;
_Static_assert(sizeof(XnrecDsWrite) == 32, "XnrecDsWrite");
typedef struct { uint64_t ns, back_bytes; uint32_t sid, njobs; } XnrecAlias;
// produced/dropped: records; bytes: record bytes written; emit cost sampled on 1 in 64 emits; ops: SUBMIT operand
// walks (every call timed); ring_hwm: the most slots in use seen by the writer.
typedef struct {
  uint64_t produced, dropped, bytes, emit_sampled, emit_ns_sampled, ops_calls, ops_ns, ring_hwm;
} XnrecStatus;
_Static_assert(sizeof(XnrecStatus) == 64, "XnrecStatus");
typedef struct { uint64_t seq, a; uint32_t thread, pad; } XnrecTest;

// v2. WRITESET: rows drained from the executor's global UAV-dirty bitset when ticket `ticket` ended, each with the twin (TexId, as XnrecTwin.tid)
// owning the row then (0: no UAV owner). The bitset is global, so a row can belong to a ticket still in flight; the record says what was drained, not
// who wrote it.
// With XNATIVE_COH=mc2 the form is PER TICKET: the rows are those the ticket's own shaders marked in its RAWPAGES slot (no other ticket shares the
// bits), drained at its completion right after its RAWPAGES set. The top bits of `n` carry XNREC_WS_* flags: XNREC_WS_TICKET on every record of the
// form, the others the same on every record of the set, and XNREC_WS_LAST on its last record (n == 0 with LAST: measured empty). NOSLOT: the ticket
// ran without a slot, its rows are unknown (readers take every twin its UAV views can reach, whole); MERGED: a shared overflow slot (a superset);
// FAILED: the ticket failed. A record without XNREC_WS_TICKET in its n is the global form; the two never mix in one trace.
typedef struct { uint64_t ticket; uint32_t first, n; } XnrecWsHdr;
typedef struct { uint32_t row, tid; } XnrecWsRow;
_Static_assert(sizeof(XnrecWsHdr) == 16 && sizeof(XnrecWsRow) == 8, "XnrecWs");
enum { XNREC_WS_MAX = 52 };
#define XNREC_WS_LAST 0x80000000u
#define XNREC_WS_NOSLOT 0x40000000u
#define XNREC_WS_MERGED 0x20000000u
#define XNREC_WS_FAILED 0x10000000u
#define XNREC_WS_TICKET 0x08000000u
// WSOP: the per-ticket form (same header, flags and LAST rule; XNREC_WS_TICKET on every record) with an op mask per row: bit k = the ticket's op with
// ordinal k wrote the row (k >= 31: bit 31); all-ones = ticket level (no entry in the slot's table, an overflow slot, or a rebind). flags
// XNREC_WSR_REBIND: the row's UAV owner changed after the earliest op in its mask was encoded (the tid is the owner at completion; the mask was
// forced to all-ones). A trace has WSOP sets or per-ticket WRITESET sets, never both. WSOPMAP: ordinal `ord` of `ticket` is the SUBMIT item (queue,
// number) (XnrecItem SUBMIT a = number); one per ordinal, emitted when the op is encoded (before the ticket's commit).
typedef struct { uint32_t row, tid, mask, flags; } XnrecWsOpRow;
typedef struct { uint64_t ticket, number; uint32_t queue, ord; } XnrecWsOpMap;
_Static_assert(sizeof(XnrecWsOpRow) == 16 && sizeof(XnrecWsOpMap) == 24, "XnrecWsOp");
enum { XNREC_WSOP_MAX = 26, XNREC_WSR_REBIND = 1 };
#define XNREC_WS_FLAGS 0xff000000u  // n & ~XNREC_WS_FLAGS = rows in this record
// TICKET_ITEMS: the arrivals of the items whose run started on the committing thread since that thread's previous
// commit, in run order. flags: 1 = the list overflowed (some arrivals lost; the ticket's list is incomplete).
typedef struct { uint64_t ticket; uint32_t first, n; } XnrecTiHdr;
_Static_assert(sizeof(XnrecTiHdr) == 16, "XnrecTiHdr");
enum { XNREC_TI_MAX = 52, XNREC_TI_FLAG_OVERFLOW = 1u << 31 }; // n carries the overflow flag in its top bit
// OBSERVE: the first access since arming to watched 16 KiB host-page parts in [va, va + bytes). parts: watched parts cleared by this access. src:
// XNREC_SRC_*. access: MEM_R 1, MEM_W 2, MEM_X 4. flags (0: the watch form above): XNREC_OBS_GATE, the live gate (pt_mem): an access blocked on an
// excluded unit (va: the faulting guest VA, or a physical offset for XNREC_SRC_PAGE; parts: the 16 KiB parts of its 64 KiB page it meets); the core
// rounds its VA pages to units. XNREC_OBS_RESCAN: the gate's observe ring overflowed since the last record: every excluded unit counts as observed
// (va, bytes, parts and access 0; src: the first dropped access's source).
enum { XNREC_OBS_GATE = 1, XNREC_OBS_RESCAN = 2 };
typedef struct { uint64_t va; uint32_t bytes, parts; uint8_t access, src, flags, pad[5]; } XnrecObs;
_Static_assert(sizeof(XnrecObs) == 24, "XnrecObs");
// HOST_WRITE / CPU_MAP (mem's trace taps, include/mem.h memSetTrace). HOST_WRITE src XNREC_SRC_PAGE: va is a physical offset (page * 64 KiB +
// offset). CPU_MAP b: 1 map, 2 scatter (one page), 3 commit, 4 decommit, 5 release; or'ed with XNREC_MAP_PRE (reported before the kernel call) or
// XNREC_MAP_FAILED (that edit did not stand). include/mem.h MEM_MAP_PRE / MEM_MAP_FAILED.
enum { XNREC_MAP_PRE = 0x10, XNREC_MAP_FAILED = 0x20 };
typedef struct { uint64_t va, bytes; uint32_t a, b; } XnrecMemEv;
// A GPU page-map edit's pages (memGpuMap at `ticket`; one mem page per 64 KiB tile from va, MEM_NONE ~0 for an unmap), split over records of <=
// XNREC_MEP_MAX pages (va advances by 64 KiB per page), right after the edit's MAP_EDIT. OBSERVE_PA: XnrecObs (flags XNREC_OBS_GATE) and the mem page
// the access hit (for src PAGE, va is already page * 64 KiB + offset); the core forms PA = page * 16 + (va % 64 KiB) / 4 KiB.
typedef struct { uint64_t va, ticket, number; uint32_t queue, n; } XnrecMepHdr;
_Static_assert(sizeof(XnrecMepHdr) == 32, "XnrecMepHdr");
enum { XNREC_MEP_MAX = (XNREC_MAX_PAYLOAD - 32) / 4 };
// With XNREC_HF_MEP_LAST in the header, n's top bit is set on an edit's last record (its page count is n & ~XNREC_MEP_LAST); without the flag (older
// traces) a record of fewer than XNREC_MEP_MAX pages is the last one, and one of exactly XNREC_MEP_MAX is not known to be.
#define XNREC_MEP_LAST 0x80000000u
typedef struct { XnrecObs o; uint32_t page, pad; } XnrecObsPa;
_Static_assert(sizeof(XnrecObsPa) == 32, "XnrecObsPa");
_Static_assert(sizeof(XnrecMemEv) == 24, "XnrecMemEv");
// WATCH: [va, va + bytes) armed; parts: parts newly armed (already-armed parts are not counted).
typedef struct { uint64_t va, bytes; uint32_t parts, reason; } XnrecWatch;
_Static_assert(sizeof(XnrecWatch) == 24, "XnrecWatch");

// v3. HEAPCHUNK: chunk `chunk` of the shader-visible CBV_SRV_UAV heap at heap_va (XNREC_DESC_CHUNK descriptors of 32 bytes from heap_va + chunk * 64
// KiB; the last chunk may be short) holds new bytes since its last record, or is seen first. hash: XNREC hash of the chunk's bytes. The runs are the
// 4 KiB guest pages its buffer descriptors reach, split over consecutive records (first: runs in earlier records of this chunk scan). Each run has an
// access bit (XNREC_RUN_W in `pages`): set for UAV views (w[4] == XNREC_BUFUAV_W4, read and write), clear for SRV/CBV views (read only). Runs are
// ordered read-only first, then UAV, each class sorted by page and merged.
// Counts (each over the chunk's slots): nbuf buffer V#s with a range (base inside guest memory, records != 0); noob1 of those with OOB_SELECT 1 (only
// the index is checked: the offset can leave the range); noob2 with OOB_SELECT 2 (no check at all: UNBOUNDED); nbad buffer-typed words whose base is
// outside guest memory (no range); nimg image descriptors (Metal textures, no raw reach); nother non-zero words that are neither; nuav UAV views
// among nbuf, nuav_oob2 of them with OOB_SELECT 2. Only slots written through the runtime's descriptor API since the heap was registered at creation
// (xnrecDescHeap) are decoded; other non-zero slots are counted in nraw (an ext_va heap's other bytes are title memory, not descriptors, and would
// decode as views of all guest memory).
// flags: XNREC_HC_UNHOOKED: found changed by the frame check with no descriptor write seen (a title or GPU write the hooks miss; submits before it
// may have bound bytes this trace did not see); XNREC_HC_UNREADABLE: could not be read.
typedef struct {
  uint64_t heap_va, hash;
  uint32_t chunk, first, n;
  uint16_t flags, nraw;     // nraw: non-zero slots never written through the descriptor API (not decoded)
  uint16_t nbuf, noob1, noob2, nbad, nimg, nother;
  uint16_t nuav, nuav_oob2;
} XnrecHcHdr;
typedef struct { uint32_t page, pages; } XnrecRun;   // 4 KiB guest pages [page, page + (pages & ~XNREC_RUN_W))
#define XNREC_RUN_W 0x80000000u                       // the run's views are UAVs (raw writes too)
#define XNREC_BUFUAV_W4 0x55415642u                   // gfx_internal.h XN_DESC_BUFUAV_W4: w[4] of a buffer UAV
_Static_assert(sizeof(XnrecHcHdr) == 48 && sizeof(XnrecRun) == 8, "XnrecHc");
enum { XNREC_DESC_CHUNK = 2048, XNREC_HC_MAX = 48, XNREC_HC_UNHOOKED = 1, XNREC_HC_UNREADABLE = 2 };
// DESCRANGES: the raw reach of the SUBMIT item recorded with token `tok` (its SUBMIT_OPS and ITEM share the token),
// split over consecutive records (first: entries before). nops: draws + dispatches in the stream (bindless ops).
// flags: XNREC_DR_NO_ROOTS: the stream's root arguments were not seen (recording started after its list closed):
// readers must treat its raw reach as UNBOUNDED. Entry kinds:
//   XNREC_DE_HEAP   a = heap va, aux = descriptors, b = XNREC combined hash of its chunks' hashes (the heap's state
//                   as the HEAPCHUNK records before this one describe it; 0: unreadable, treat as UNBOUNDED)
//   XNREC_DE_ROOT   a = root CBV/SRV/UAV va, aux = D3D12 root parameter type (2 CBV, 3 SRV, 4 UAV), b = 0: no size,
//                   UNBOUNDED (the shader gets only the address in user SGPRs)
//   XNREC_DE_RANGE  a = va, b = bytes, aux = XNREC_DR_* (what it is)
//   XNREC_DE_SHADER a = shader digest (XNREC_SHADERCODE; 0: the pipeline's shaders were not seen), aux = PSO slot
//                   (0 vertex/mesh, 1 pixel, 2 compute; 0xff unknown), b = 0. One per shader the item's draws and
//                   dispatches run.
typedef struct { uint64_t tok; uint32_t first, n, nops, flags; } XnrecDrHdr;
typedef struct { uint64_t a, b; uint32_t kind, aux; } XnrecDrEnt;
_Static_assert(sizeof(XnrecDrHdr) == 24 && sizeof(XnrecDrEnt) == 24, "XnrecDr");
enum { XNREC_DR_MAX = 17, XNREC_DR_NO_ROOTS = 1 };
enum { XNREC_DE_HEAP = 1, XNREC_DE_ROOT = 2, XNREC_DE_RANGE = 3, XNREC_DE_SHADER = 4 };
// SHADERCODE: the container bytes of the shader with `digest` (DXBC: the little-endian u64 of header bytes 4..11, the
// first half of the container's checksum; any other container: the XNREC hash of its bytes), split over consecutive
// records (first: byte offset of this record's bytes; n: bytes here). Emitted once per digest per recording, before
// any DESCRANGES that names it. slot: as XNREC_DE_SHADER aux.
typedef struct { uint64_t digest; uint32_t bytes, first, n, slot; } XnrecScHdr;
_Static_assert(sizeof(XnrecScHdr) == 24, "XnrecScHdr");
enum { XNREC_SC_MAX = XNREC_MAX_PAYLOAD - 24 };
enum { XNREC_DR_VB = 1, XNREC_DR_IB = 2, XNREC_DR_ARGS = 3, XNREC_DR_COUNT = 4, XNREC_DR_SPILL = 5, XNREC_DR_SAMPLER_HEAP = 6 };
// The hashes (the parser recomputes the combination): a chunk's bytes as little-endian u64 words w,
// h = XNREC_H0; h = (h ^ w) * XNREC_HM; h ^= h >> 29; and a heap's: h = heap_va ^ (descriptors * XNREC_HM), then the
// same step over its chunks' hashes in order. A combined hash of 0 is reported as 1 (0 means unreadable).
#define XNREC_H0 0x6a09e667f3bcc908ull
#define XNREC_HM 0x9e3779b97f4a7c15ull
static inline uint64_t xnrecHashStep(uint64_t h, uint64_t w) { h = (h ^ w) * XNREC_HM; return h ^ (h >> 29); }

extern _Atomic int g_xnrec_on;
static inline int xnrecOn(void) { return __builtin_expect(atomic_load_explicit(&g_xnrec_on, memory_order_relaxed), 0); }
// v2: the observer watch is armed (recording started with XNREC_START_OBSERVE).
extern _Atomic int g_xnrec_observe;
static inline int xnrecObserveOn(void) { return xnrecOn() && __builtin_expect(atomic_load_explicit(&g_xnrec_observe, memory_order_relaxed), 0); }
// The physical-space records (MAP_EDIT_PAGES, OBSERVE_PA) are on. Every core mode has them, since the core decodes them; an unknown record type stops
// the core.
extern _Atomic int g_xnrec_pa;
static inline int xnrecPaOn(void) { return xnrecOn() && __builtin_expect(atomic_load_explicit(&g_xnrec_pa, memory_order_relaxed), 0); }

extern _Atomic int g_xnrec_game;
static inline int xnrecGameOn(void) { return xnrecOn() && __builtin_expect(atomic_load_explicit(&g_xnrec_game, memory_order_relaxed), 0); }
// One descriptor scan: Begin, Row for each named (row, gen), in any order and as often as found, then End. One scan at
// a time (a second one that overlaps is not recorded). Rows at or above `rows` are ignored.
int xnrecScanBegin(uint32_t rows);          // 1: this scan is recorded
void xnrecScanRow(uint32_t row, uint32_t gen);
void xnrecScanEnd(int exact);

// The reason the current thread's next conversions are made for (read by the executor's convert tap).
extern _Thread_local uint8_t g_xnrec_reason;
#define XNREC_REASON_BEGIN(r) uint8_t xnrec_prev_reason_ = g_xnrec_reason; if (xnrecOn()) g_xnrec_reason = (uint8_t)(r)
#define XNREC_REASON_END() do { if (xnrecOn()) g_xnrec_reason = xnrec_prev_reason_; } while (0)

enum { XNREC_START_PAUSED = 1, XNREC_START_OBSERVE = 2, XNREC_START_MEMEV = 4, // PAUSED (tests): the writer does not drain until
       XNREC_START_DESC = 8, XNREC_START_DESC_SCAN = 16,
       XNREC_START_DESC_MANUAL = 32,    // tests: no periodic whole-heap check (xnrecDescCheck only when called)
       XNREC_START_DESC_LOG = 64,       // v3 header flags HF_DESCRANGES / HF_DESC_SCAN / HF_DESC_LOG (xnrecDescEnable turns it on)
       XNREC_START_GAME = 256,          // XNREC_HF_GAME: the four game records and MAP_EDIT_PAGES
       XNREC_START_LOSSLESS = 128 };    // a producer finding the ring full waits for the drain thread
                                        // instead of dropping. Only once recording turns off does a waiting producer drop (counted).
                                        // xnrecTestResume(). OBSERVE: header flag XNREC_HF_OBSERVE
                                        // Start recording to `path` (truncated). ring_log2: ring slots = 1 << ring_log2 (0: default 20 = 1 Mi slots
                                        // of 64 bytes). Returns 0 on success, -1 on failure (recording stays off). Idempotent while on.
int xnrecStart(const char *path, uint32_t ring_log2, uint32_t flags);
// Drain, write the footer, close. Safe to call more than once; registered with atexit by xnrecStart.
void xnrecStop(void);
void xnrecTestResume(void);
uint64_t xnrecNowNs(void);
// Push one record. Returns 1 when queued, 0 when dropped (ring full, too large, or off). Never blocks, except with
// XNREC_START_LOSSLESS, where a full ring makes it wait for the drain thread.
int xnrecEmit(uint16_t type, const void *payload, uint32_t len);
// As xnrecEmit, but a lossless producer waits for ring space at most max_wait_ns in all; past it the record is dropped (counted:
// xnrecCounts().dropped, a DROP record follows) and xnrecLosslessTimeouts counts it. For producers that hold a lock while they emit (mem's map
// records under mem's lock), so a stalled drain cannot hold that lock for ever; the caller seals the run on 0 (a lost map record).
int xnrecEmitWithin(uint16_t type, const void *payload, uint32_t len, uint64_t max_wait_ns);
uint64_t xnrecToken(void);
enum { XNREC_SLOT_DATA = 56 };   // bytes of a record in one ring slot
// Records xnrecEmitWithin dropped at their bound, and the waits xnrecEmitWithin took (mem's
// records: waits under mem's lock).
uint64_t xnrecLosslessTimeouts(void);
uint64_t xnrecLosslessWaitsBounded(void);
typedef XnrecStatus XnrecCounts;
XnrecCounts xnrecCounts(void);

// Typed helpers (callers check xnrecOn() first).
void xnrecU64x2(uint16_t type, uint64_t a, uint64_t b);
// Copies (the runtime's conversion jobs; GpuConvertJob layout).
void xnrecCopies(uint64_t tok, uint8_t reason, uint8_t scope, const void *gpu_convert_jobs, uint32_t n);
// SUBMIT operands of an ExecStream (opaque here so this header does not need exec.h).
void xnrecStreamOps(uint64_t tok, const void *exec_stream);
// Twins: from a tex XnCohLayout-like set of fields.
void xnrecTwin(const XnrecTwin *t);
// v2. WRITESET for one ticket end: rows[i] owned by tids[i]; n == 0 records an empty drain. `first` numbers the
// rows of this ticket already recorded (the drain runs in batches).
void xnrecWriteset(uint64_t ticket, uint32_t first, const uint32_t *rows, const uint32_t *tids, uint32_t n);
// One ticket's per-ticket set (flags XNREC_WS_NOSLOT/MERGED/FAILED; LAST is added on the last record).
void xnrecWritesetTicket(uint64_t ticket, uint32_t flags, const uint32_t *rows, const uint32_t *tids, uint32_t n);
// The same set with op masks (WSOP); rflags may be NULL (0).
void xnrecWsopTicket(uint64_t ticket, uint32_t flags, const uint32_t *rows, const uint32_t *tids, const uint32_t *masks,
                     const uint32_t *rflags, uint32_t n);
void xnrecWsopMap(uint64_t ticket, uint32_t ord, uint32_t queue, uint64_t number);
// TICKET_ITEMS: note an item run on this thread; at commit, record and reset this thread's list.
void xnrecTicketNoteItem(uint64_t arrival);
void xnrecTicketItems(uint64_t ticket);
// OBSERVE / WATCH records (the mem layer's watch callback and arming).
void xnrecObserve(uint64_t va, uint32_t bytes, uint32_t parts, uint32_t access, uint32_t src);
// The live gate's OBSERVE forms (flags XNREC_OBS_GATE or XNREC_OBS_RESCAN; see XnrecObs).
void xnrecObserveGate(uint64_t va, uint32_t bytes, uint32_t parts, uint32_t access, uint32_t src);
void xnrecObserveRescan(uint32_t src);
// A GPU map edit's MAP_EDIT_PAGES records (callers check xnrecPaOn()).
void xnrecMapEditPages(uint64_t va, uint64_t ticket, uint64_t number, uint32_t queue, const uint32_t *pages, uint32_t n);
void xnrecWatch(uint64_t va, uint64_t bytes, uint32_t parts, uint32_t reason);

// v3. Off unless xnrecDescEnable() ran after xnrecStart (XNATIVE_MC2_DESCRANGE). Guest reads (the runtime's memHostRead): returns 1 when all `bytes`
// were copied.
typedef int (*XnrecReadFn)(void *ctx, uint64_t va, void *dst, uint64_t bytes);
enum { XNREC_DESC_HOOK = 1, XNREC_DESC_SCAN = 2, XNREC_DESC_LOG = 3, XNREC_UNHOOKED_SCAN = 16 };
// mode LOG, the cheapest (HOOK costs about 2.3 ms per submit on the render thread): no guest memory is read and nothing is hashed or decoded in the
// runtime. Heaps are registered at creation (DESCHEAP), every API descriptor write into one is logged with its bytes (DESCWRITE, in the ring after
// the write completes, so before any submit that follows it), and a submit's DESCRANGES HEAP entry names the heap with b = 0: the reader rebuilds
// each heap's API-written descriptors from the log and decodes them. A write the API did not make is not seen.
typedef struct { uint64_t va; uint32_t n, pad; } XnrecDwHdr;
_Static_assert(sizeof(XnrecDwHdr) == 16, "XnrecDwHdr");
enum { XNREC_DW_MAX = XNREC_MAX_PAYLOAD - 16 };
// mode HOOK: a heap chunk is re-read at a submit only after a descriptor write into it (xnrecDescWrite), and every heap is checked whole about every
// 100 ms by the recorder's writer thread; a change found there is UNHOOKED (recorded and counted). No lock is held while guest memory is read (the
// reads are the runtime's reader callback). After XNREC_UNHOOKED_SCAN of them a heap turns to SCAN.
// mode SCAN: every chunk of every bound heap is re-read at every submit, about 1.5 ms per submit on the render thread.
void xnrecDescEnable(uint32_t mode, XnrecReadFn rd, void *ctx);
extern _Atomic int g_xnrec_desc;
static inline int xnrecDescOn(void) { return xnrecOn() && __builtin_expect(atomic_load_explicit(&g_xnrec_desc, memory_order_relaxed), 0); }
// The raw reach of a SUBMIT item's stream (exec put, before the item's ITEM record): HEAPCHUNK records for changed
// chunks of every bound view heap, then DESCRANGES.
void xnrecDescRanges(uint64_t tok, const void *exec_stream);
// A host write into guest memory [va, va + bytes) (descriptor writes and copies): marks heap chunks to re-read and
// the slots as written through the API.
void xnrecDescWrite(uint64_t va, uint64_t bytes);
// The same, with the bytes written (gfxGuestWrite): LOG mode logs them (DESCWRITE); other modes mark as above.
void xnrecDescWriteBytes(uint64_t va, const void *src, uint64_t bytes);
// A shader-visible CBV_SRV_UAV heap was created (gfx_desc): register it, so its API-written slots are known.
void xnrecDescHeap(uint64_t va, uint32_t nviews);
// Root arguments seen while a command list records (keyed by the list), moved to its stream when it closes, dropped
// when the stream is freed: kind XNREC_DE_ROOT or XNREC_DE_RANGE as in XnrecDrEnt.
void xnrecListNote(const void *list, uint32_t kind, uint32_t aux, uint64_t a, uint64_t b);
void xnrecListReset(const void *list);
void xnrecListClose(const void *list, const void *exec_stream);
void xnrecStreamGone(const void *exec_stream);
// A pipeline's shader in PSO slot `slot` (gfx_pso stage setup): records its bytes once per digest (SHADERCODE) and
// remembers the pipeline's digests; xnrecListPso notes them on the list (DESCRANGES SHADER entries).
void xnrecPsoShader(const void *pso, uint32_t slot, const void *code, size_t bytes);
void xnrecListPso(const void *list, const void *pso);
uint64_t xnrecShaderDigest(const void *code, size_t bytes);
// The whole-heap check (HOOK mode); the writer thread runs it about every 100 ms. Returns chunks found changed.
uint32_t xnrecDescCheck(void);

// RAWPAGES: the raw guest pages one ticket's translated shaders accessed (XNATIVE_RAWPAGES=1; include/xn_rawpages.h), drained at that ticket's
// completion (gfxEnded). One set per TICKET_END, split over consecutive records: `first` numbers the runs in earlier records of this ticket, n the
// runs here; the ticket's last record has XNREC_RP_LAST. Runs are 16 KiB guest pages [page, page + (pages & ~XNREC_RP_RUN_W)) with page = VA >> 14, R
// runs first then W runs (XNREC_RP_RUN_W), each sorted and merged. npages_r/npages_w: the ticket's page totals (also over truncated runs). flags:
// NOSLOT the ticket ran without a slot (its sets are unknown: readers take R = W = ALL for it); TRUNC more than XN_RP_MAX_RUNS runs (the rest are not
// listed: R = W = ALL); UNMEASURED a BVH/HW-RT raw read ran (R = ALL); FAILED the ticket failed. CONFIG (ticket 0, n 0, once, before the first
// ticket's set): first = the first ticket drained, npages_r = page shift (14), npages_w = ring slots; every later TICKET_END must have a complete
// set.
typedef struct { uint64_t ticket; uint32_t first, n, flags, npages_r, npages_w, pad; } XnrecRpHdr;
typedef struct { uint32_t page, pages; } XnrecRpRun;
_Static_assert(sizeof(XnrecRpHdr) == 32 && sizeof(XnrecRpRun) == 8, "XnrecRp");
enum { XNREC_RAWPAGES = 36, XNREC_RP_MAX = (XNREC_MAX_PAYLOAD - 32) / 8 };  // 34 in v3 traces
enum { XNREC_RP_LAST = 1, XNREC_RP_NOSLOT = 2, XNREC_RP_TRUNC = 4, XNREC_RP_UNMEASURED = 8, XNREC_RP_FAILED = 16,
       XNREC_RP_CONFIG = 32, XNREC_RP_WONLY = 64,
       XNREC_RP_COARSE = 128,
       XNREC_RP_MERGED = 256 };
// MERGED: the ticket ran on a shared overflow slot; its sets are a superset (other tickets' pages too). COARSE: some pages of this ticket were
// marked at 64 KiB (hash full or probes used up). WONLY (on CONFIG): XNATIVE_RAWPAGES=w, R sets not marked (R = ALL).
#define XNREC_RP_RUN_W 0x80000000u
// RAWMASK (readers that skip type 37 keep the RAWPAGES pages whole: still a superset): the W pages of the ticket's RAWPAGES set that were written
// only in some 256 B blocks: page = VA >> 12, mask bit k = bytes [k * 256, k * 256 + 256). A W page with no entry is whole. Sorted by page, split
// over records of <= 50 entries (first, n), XNREC_RP_LAST on the last; written right BEFORE the ticket's RAWPAGES records (after its TICKET_END),
// only when n > 0, so a reader has them when the set completes.
typedef struct { uint64_t ticket; uint32_t first, n, flags, pad; } XnrecRmHdr;
typedef struct { uint32_t page, mask; } XnrecRmEnt;
_Static_assert(sizeof(XnrecRmHdr) == 24 && sizeof(XnrecRmEnt) == 8, "XnrecRm");
enum { XNREC_RM_MAX = 50 };
// One ticket's RAWPAGES records (callers check xnrecOn()); n == 0 records one LAST record with no runs.
void xnrecRawpages(uint64_t ticket, uint32_t flags, uint32_t npages_r, uint32_t npages_w, const XnrecRpRun *runs, uint32_t n);

// Every record type id must be distinct: a duplicate is a duplicate case label, a compile error. Add every new XNREC_* record type here.
static inline int xnrecTypeKnown(uint16_t t) {
  switch (t) {
  case XNREC_FRAME:
  case XNREC_ITEM:
  case XNREC_SUBMIT_OPS:
  case XNREC_TICKET_COMMIT:
  case XNREC_ITEM_RUN:
  case XNREC_TICKET_END:
  case XNREC_TWIN_CREATE:
  case XNREC_TWIN_JOIN:
  case XNREC_TWIN_REMOVE:
  case XNREC_TWIN_GONE:
  case XNREC_MAP_EDIT:
  case XNREC_FAULT:
  case XNREC_COPY:
  case XNREC_SWEEP:
  case XNREC_DS_REQ:
  case XNREC_DS_SUBMIT:
  case XNREC_DS_SIGNAL_ENQ:
  case XNREC_DS_WRITE:
  case XNREC_DS_FENCE:
  case XNREC_STATUS:
  case XNREC_DROP:
  case XNREC_ALIAS:
  case XNREC_FOOTER:
  case XNREC_TEST:
  case XNREC_WRITESET:
  case XNREC_TICKET_ITEMS:
  case XNREC_OBSERVE:
  case XNREC_WATCH:
  case XNREC_HOST_WRITE:
  case XNREC_CPU_MAP:
  case XNREC_HEAPCHUNK:
  case XNREC_DESCRANGES:
  case XNREC_SHADERCODE:
  case XNREC_DESCHEAP:
  case XNREC_DESCWRITE:
  case XNREC_RAWPAGES:
  case XNREC_RAWMASK:
  case XNREC_WSOP:
  case XNREC_WSOPMAP:
  case XNREC_MAP_EDIT_PAGES:
  case XNREC_OBSERVE_PA:
  case XNREC_PSO_WAIT:
  case XNREC_RES:
  case XNREC_VIEW:
  case XNREC_SCAN:
  case XNREC_FRAME3D:
    return 1;
  default:
    return 0;
  }
}

#ifdef __cplusplus
}
#endif
#endif
