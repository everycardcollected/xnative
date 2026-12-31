// The guest pages each ticket's shaders read or write by raw address.
// With XNATIVE_RAWPAGES=1 the gpuc variant (src/gpuc/compile/rawpages.c) marks, for every raw guest-memory access a translated shader makes, the
// guest page(s) touched in the slot of the ticket it runs in: an R set and a W set. The executor gives each ticket a slot from a ring of XN_RP_SLOTS
// lazily allocated GPU buffers at t_begin (never blocking: no free slot = NOSLOT, the ticket's sets are unknown) and drains it at that ticket's own
// completion (gfxEnded), so a ticket's marks cannot be drained by another ticket.
// Slot layout, 32-bit words, 4 KiB pages: XN_RP_HDR_WORDS header words (word 0: XN_RP_F_* set by shaders), then the R set, then the W set, then the
// UAV rows [rows[XN_RP_ROW_WORDS], sum[XN_RP_ROW_SUM]]. A set is [count, coarse, table[XN_RP_CAP], list[XN_RP_LIST], cl0[XN_RP_COARSE],
// csum[XN_RP_CSUM]]: an open-addressing hash of touched aperture pages (key = page + 1, home index (key * 0x9E3779B1) >> 14, four probes), the table
// indices inserted (one per winning CAS) for the drain, and a 64 KiB bitset with a summary for pages the hash could not take (four probes occupied,
// or the list full): a superset, never a loss. Aperture page p is guest VA XN_RP_BASE + p * 4 KiB; the aperture is [0x80_0000_0000, 0xFF_0000_0000),
// the only VAs a raw GPU access reaches as guest memory.
// Drain: the listed keys plus the coarse pages, sorted into runs; exactly the listed table words and the summary-named coarse words cleared (a full
// list: the whole table cleared).
#ifndef XN_RAWPAGES_H
#define XN_RAWPAGES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XN_RP_BASE 0x8000000000ull
enum {
  XN_RP_PAGE_SHIFT = 12,
  XN_RP_PAGES = 133169152u,         // 508 GiB / 4 KiB
  XN_RP_CAP = 262144u,              // hash table entries per set (power of 2)
  XN_RP_LIST = 131072u,             // pages listed per set per ticket (more go to the coarse bitset)
  XN_RP_PROBES = 4u,
  XN_RP_COARSE = 260096u,           // 64 KiB-page bitset words: 508 GiB / 64 KiB / 32
  XN_RP_CSUM = 254u,                // its summary: one bit per 32 coarse words (16 MiB of VA)
  XN_RP_MSK = 2u + 262144u + 131072u + 260096u + 254u,  // msk[XN_RP_CAP / 2] (two 16-bit masks per word)
  XN_RP_SET_WORDS = 2u + 262144u + 131072u + 260096u + 254u + 131072u,
  XN_RP_HDR_WORDS = 16u,
  // The ticket's UAV rows, after the W set. A row bitmap (bit r = view row r written through a UAV view by this ticket's shaders) and its summary
  // (bit g = row word g is nonzero), so a drain reads and clears exactly the touched words.
  XN_RP_ROWS = 262144u,             // view rows a UAV mark takes (the global bitset's bound, images.metal g_mark_uav)
  XN_RP_ROW_WORDS = 8192u,          // 262144 / 32
  XN_RP_ROW_SUM = 8u,               // 8192 / 32 / 32
  XN_RP_ROW_AT = 16u + 2u * (2u + 262144u + 131072u + 260096u + 254u + 131072u),
  // Which ops of the ticket wrote each row. An open-addressing table after the row summary: XN_RP_OPT entries of two words [key = row + 1, opmask]
  // (home (key * 0x9E3779B1) >> 20, four probes, fixed), then one overflow word (marks that found no entry). Bit k of a row's opmask: the op with
  // ordinal k of the ticket (k >= 31: bit 31) wrote it. A row with no entry has opmask all-ones (ticket level).
  XN_RP_OPT = 4096u,
  XN_RP_OPT_AT = 16u + 2u * (2u + 262144u + 131072u + 260096u + 254u + 131072u) + 8192u + 8u,
  XN_RP_SLOT_WORDS = 16u + 2u * (2u + 262144u + 131072u + 260096u + 254u + 131072u) + 8192u + 8u + 2u * 4096u + 1u,
  XN_RP_ORDS = 32u,                 // ordinals told apart per ticket (31 and up share bit 31)
  XN_RP_BLOCK_SHIFT = 8u,           // a table entry's mask has one bit per 256 B block of its 4 KiB page
  XN_RP_MAX_MASKS = 262144u,        // W masks reported per ticket; past it a page is reported whole (precision only)
  XN_RP_SLOTS = 128u,               // ring size (lazily allocated; ~5 MiB each, 638 MiB worst case)
  XN_RP_OVF = 2u,                   // the ring's last 2 slots are shared overflow slots (made at init)
  XN_RP_OVF_USERS = 4096u,          // tickets in flight on overflow slots (more: NOSLOT, counted ovf_busy)
  XN_RP_MAX_RUNS = 262144u,         // runs recorded per ticket; more = TRUNC
  XN_RP_SCRATCH = 1u << 20,         // pages a drain can sort per set; more = TRUNC
};
#define XN_RP_SLOT_BYTES ((size_t)XN_RP_SLOT_WORDS * 4u)
_Static_assert((XN_RP_CAP & (XN_RP_CAP - 1u)) == 0 && XN_RP_CAP == 1u << 18, "rawpages table (home index = 18 top bits)");
_Static_assert(XN_RP_COARSE * 32u * 16u == XN_RP_PAGES && XN_RP_CSUM * 32u * 32u == XN_RP_COARSE, "rawpages coarse");
_Static_assert(XN_RP_ROW_AT == XN_RP_HDR_WORDS + 2u * XN_RP_SET_WORDS && XN_RP_ROW_WORDS * 32u == XN_RP_ROWS &&
               XN_RP_ROW_SUM * 32u * 32u == XN_RP_ROW_WORDS && XN_RP_SLOT_WORDS >= XN_RP_ROW_AT + XN_RP_ROW_WORDS + XN_RP_ROW_SUM,
               "rawpages UAV rows");
_Static_assert(XN_RP_OPT_AT == XN_RP_ROW_AT + XN_RP_ROW_WORDS + XN_RP_ROW_SUM && XN_RP_SLOT_WORDS == XN_RP_OPT_AT + 2u * XN_RP_OPT + 1u &&
               XN_RP_OPT == 1u << 12, "rawpages op masks (home index = 12 top bits)");

enum { XN_RP_F_UNMEASURED = 1u };   // header word 0: a BVH/HW-RT raw read ran (not marked)

// A run of pages in guest 4 KiB page numbers (VA >> 12); pages carries XN_RP_RUN_W for the W set.
typedef struct { uint32_t page, pages; } XnRpRun;
#define XN_RP_RUN_W 0x80000000u

typedef struct {
  uint32_t nruns, nruns_r, npages_r, npages_w, flags, trunc;
  uint32_t overflow;                // bit 0: the R set's list was full, bit 1: the W set's (whole table cleared)
  uint32_t coarse;                  // 64 KiB pages marked by the fallback (both sets)
  uint64_t cleared_words;           // table + coarse words zeroed (== keys listed + coarse words set)
  uint32_t nmasks, masks_dropped;   // W partial pages listed; past the caller's cap (reported whole)
} XnRpDrain;

// Slot operations on the CPU, for the tests and the executor's drain. The CPU twin of the shader's g_rp_set (same protocol, C11 atomics): mark
// aperture page `page` in set 0 (R) or 1 (W). `fault` (tests, --neg only): 1 plain store instead of CAS, 2 a winner skips the append (and returns as
// done).
void xnRpMark(uint32_t *slot, int set, uint32_t page);  // the whole page (all 16 blocks)
void xnRpMarkFault(uint32_t *slot, int set, uint32_t page, int fault);
// The MSL g_rp_set with its block bits (bit k: bytes [k * 256, k * 256 + 256) of the page).
void xnRpMarkBits(uint32_t *slot, int set, uint32_t page, uint32_t bits);
// A W page written only in some blocks (mask != 0xffff), page = VA >> 12. A W page with no such entry is whole.
typedef struct { uint32_t page, mask; } XnRpMask;
// Guest VA -> aperture page, or UINT32_MAX when the VA is not in the aperture (reads in bands 0..3 are the caller's).
uint32_t xnRpPageOfVa(uint64_t va);
// Extract the sorted, merged runs of both sets (R first, then W) into runs[0..cap), clear exactly the listed table
// words, the counts and the header, and return the counts. Runs past cap, or an overflowed set, set trunc = 1.
void xnRpDrainSlot(uint32_t *slot, XnRpRun *runs, uint32_t cap, XnRpDrain *out);
// The same runs, read while other tickets may still mark the slot: every table word is scanned, nothing is cleared (cleared_words 0). A superset of
// the pages of any ticket whose marks are complete.
void xnRpSnapshotSlot(uint32_t *slot, XnRpRun *runs, uint32_t cap, XnRpDrain *out);
// The same, also listing the W set's partial pages into masks[0..mcap) sorted by page (out->nmasks). A page of the coarse fallback is never listed
// (whole). Past mcap the rest are whole (out->masks_dropped).
void xnRpDrainSlotM(uint32_t *slot, XnRpRun *runs, uint32_t cap, XnRpMask *masks, uint32_t mcap, XnRpDrain *out);
void xnRpSnapshotSlotM(uint32_t *slot, XnRpRun *runs, uint32_t cap, XnRpMask *masks, uint32_t mcap, XnRpDrain *out);

// The CPU twin of the shader's g_rp_row (same protocol): mark view row `row` in the slot's row bitmap (the row word, then its summary bit). Rows >=
// XN_RP_ROWS are ignored, as the shader ignores them.
void xnRpMarkRow(uint32_t *slot, uint32_t row);
// The slot's UAV rows, ascending, into rows[0..cap) (cap >= XN_RP_ROWS takes every row); returns the count (rows past
// cap are not listed: *trunc = 1). destructive 1 (the ticket's own slot, or the overflow slot's last user): the summary
// names the words read, and exactly those words and the summary words are cleared (*cleared counts them). 0 (an overflow
// snapshot while other tickets mark): every row word is read, nothing is cleared. trunc/cleared may be NULL.
uint32_t xnRpRows(uint32_t *slot, uint32_t *rows, uint32_t cap, int destructive, uint32_t *trunc, uint64_t *cleared);
// The ticket's UAV rows at its completion, delivered by xnRpEnded right after its RAWPAGES set, on the completion thread, before the executor's ended
// callback (gfxEnded). flags: XNREC_WS_* (NOSLOT: rows unknown, n 0; MERGED: an overflow slot, a superset; FAILED). The XNATIVE_COH=mc2 device
// installs it (WRITESET{ticket} records); NULL removes it. Without a sink the rows are still drained, so a reused slot is clean. masks[i] is
// rows[i]'s opmask (all-ones: ticket level: no entry, an overflow slot, or NOSLOT). ops[k] (k < nops <= XN_RP_ORDS): the epoch (xnRpSetEpochFn) when
// the ticket's op with ordinal k was encoded (ordinal 31: the first op at 31 or above); nops 0: no op was noted.
typedef void (*XnRpRowSink)(void *ctx, uint64_t ticket, uint32_t flags, const uint32_t *rows, const uint32_t *masks, uint32_t n,
                            const uint32_t *ops, uint32_t nops);
void xnRpSetRowSink(XnRpRowSink fn, void *ctx);
// Raw shader write runs (XN_RP_RUN_W entries in runs[0..nruns)) delivered at ticket completion before gfxEnded.
typedef void (*XnRpWriteSink)(void *ctx, uint64_t ticket, const XnRpRun *runs, uint32_t nruns);
void xnRpSetWriteSink(XnRpWriteSink fn, void *ctx);
// The CPU twin of the shader's op mark: row `row` (as xnRpMarkRow) and bit min(ord1 - 1, 31) of its opmask (ord1 0: the row only, no entry: it reads
// all-ones).
void xnRpMarkRowOp(uint32_t *slot, uint32_t row, uint32_t ord1);
// The opmask of each of rows[0..n) into masks (all-ones without an entry). destructive: the entries found and the
// overflow word are cleared (*cleared counts the words). Returns the overflow word.
uint32_t xnRpRowMasks(uint32_t *slot, const uint32_t *rows, uint32_t *masks, uint32_t n, int destructive, uint64_t *cleared);
// The executor encodes the ticket's next op (ordinal = ops noted before; exec thread, between xnRpAcquire and the ticket's end). Returns ord1 =
// ordinal + 1 for the shader env (0 without a ring or a row sink). The ring keeps the epoch per ordinal for the sink. The epoch is fn(ctx) (the
// descriptor rows' owner-change counter; 0 without a fn).
uint32_t xnRpNoteOp(uint64_t ticket);
// The sink's rule for one row (rows[i], masks[i]) given its last owner change `seq` and the ticket's op epochs: an owner change after the earliest op
// in the mask was encoded makes the row ticket level (all-ones) and returns 1 (rebound mid-ticket). nops 0: no check, 0.
int xnRpRebind(uint32_t *mask, uint32_t seq, const uint32_t *ops, uint32_t nops);
typedef uint32_t (*XnRpEpochFn)(void *ctx);
void xnRpSetEpochFn(XnRpEpochFn fn, void *ctx);

// The ring. alloc: make slot `index` (XN_RP_SLOT_BYTES, zeroed, GPU-visible); returns 0 on failure.
typedef struct { uint32_t *cpu; uint64_t gpu; } XnRpMem;
typedef int (*XnRpAllocFn)(void *ctx, uint32_t index, XnRpMem *out);
void xnRpRingInit(uint32_t nslots, XnRpAllocFn alloc, void *ctx);
int xnRpRingOn(void);
// t_begin: a free slot's GPU address for `ticket`; with every regular slot owned, the current overflow slot's (shared:
// MERGED); 0 (NOSLOT) only if no overflow slot is available (allocation failed, or both draining). Never blocks.
uint64_t xnRpAcquire(uint64_t ticket);
// gfxEnded: drain `ticket`'s slot (RAWPAGES records when the recorder is on) and free it. An overflow user gets a
// snapshot of the shared slot, or its drain when it is the last user in flight (flag MERGED either way).
void xnRpEnded(uint64_t ticket, int failed);
typedef struct {
  uint64_t tickets, noslot, trunc, unmeasured, coarse, allocated, alloc_failed, runs, pages_r, pages_w, cleared_words, drain_ns;
  uint64_t merged, ovf_drains, ovf_snapshots, ovf_busy;
  uint64_t masks, masks_dropped;
  uint64_t rows, row_words;         // UAV rows drained, row + summary words cleared
  uint64_t row_ops, row_ticket_level, opt_overflow, ops_noted;   // rows with an op mask, rows at ticket level, table overflows, ops noted
} XnRpCounters;
XnRpCounters xnRpCounters(void);
void xnRpRingReset(void);  // tests: forget the ring and the row sink (slots are not freed)
// tests (--neg) only: 1 drain the overflow slot at every completion, 2 only its last user gets the set, 3 keep the mask of a page that also went to
// the coarse fallback, 4 a row drain clears nothing, 5 the sink gets the rows of the previous ticket drained, 6 an op-mask drain clears no entry (a
// reset of the ring clears it)
void xnRpTestFault(int f);
// XNATIVE_RAWPAGES (strong in src/app/xn_config.c; weak 0 here and in gpuc for binaries without it).
int xnRawpagesFlag(void);

#ifdef __cplusplus
}
#endif
#endif
