// The checker compares a converted texture with a guest snapshot taken at the same GPU point without writing guest memory.
#ifndef XN_H_H
#define XN_H_H
#include <stdint.h>
#include "gpu_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

// The src_kind of an H probe's jobs: exec.h's GPU_CONV_SRC_H (asserted equal where both are seen).
enum { XN_H_SRC_KIND = 4 };
enum { XN_H_QUEUE_MAINT = 0xffffffffu };
enum { XN_H_CLS_USE = 4, XN_H_CLS_UPLOAD = 5, XN_H_CLS_WB = 6 };

// One claimed part (the layout of xn_ra.h XnCohHPart): guest VA [stor_va + lo, stor_va + hi); seq: its change counter.
typedef struct { uint64_t stor_va, lo, hi, seq; uint32_t page, slot; uint8_t part, fmt, _pad[6]; } XnHPart;

// Who makes the claims.
typedef struct XnHClaims {
  void *ctx;
  // Live twins' exec handles with a claimed part, ascending, above `after` (the round robin); returns how many.
  uint32_t (*handles)(void *ctx, uint32_t after, uint32_t *out, uint32_t cap);
  // The claimed parts of `handle` from the `first`-th on (at most `cap` to `out`); returns how many from `first` on.
  uint32_t (*claims)(void *ctx, uint32_t handle, uint32_t first, XnHPart *out, uint32_t cap, int32_t *found);
  // The current change counter of `slot` of `handle` (0: gone).
  uint64_t (*seq_now)(void *ctx, uint32_t handle, uint32_t slot);
  // The owner's twin -> guest jobs for guest [lo_va, hi_va) of `handle` (the jobs a write-back would run).
  uint32_t (*jobs)(void *ctx, uint32_t handle, uint64_t lo_va, uint64_t hi_va, GpuConvertJob *out, uint32_t max);
  // Optional (NULL: none): a one-line description of `handle` and the others sharing physical page `page`, for the
  // violation details.
  void (*describe)(void *ctx, uint32_t handle, uint32_t page, char *buf, uint32_t cap);
  // Optional: count recent DirectStorage MEM_W writes overlapping [va, va + bytes).
  uint32_t (*ds_hits)(void *ctx, uint64_t va, uint64_t bytes);
  // Optional: inspect mem page lacks/aliases/owner bytes at (page, part, va).
  void (*inspect_mem)(void *ctx, uint32_t page, uint8_t part, uint64_t va, char *buf, uint32_t cap);
} XnHClaims;

// Where a probe job's images go in the H ring: the guest snapshot (before) and the converted twin (after), each the
// job's bytes long.
typedef struct { uint64_t before_off, after_off; uint8_t *left_out; } XnHDst;   // left_out: see ExecHDst

// The executor (the real exec, or a test fake).
typedef struct XnHExec {
  void *ctx;
  // Make the ring once (host-visible memory the probes write); returns its host address (NULL: refused).
  void *(*ring)(void *ctx, uint64_t bytes);
  // Queue a probe on `queue` (XN_H_QUEUE_MAINT for MAINT, or title queue index); `committed(cctx, ticket)` gets its ticket (0: refused).
  void (*probe)(void *ctx, uint32_t queue, const GpuConvertJob *jobs, const XnHDst *dst, uint32_t n, void (*committed)(void *, uint64_t), void *cctx);
  // Return when `ticket` has ended (its GPU work is complete and visible to the CPU).
  void (*wait)(void *ctx, uint64_t ticket);
  // Optional: inspect exec texture state (lazy/sparse/rows) WITHOUT materializing it.
  void (*inspect)(void *ctx, uint32_t handle, char *buf, uint32_t cap);
} XnHExec;

typedef struct {
  uint32_t twins;        // twins probed per frame
  uint64_t budget;       // bytes probed per frame
  uint64_t ring;         // ring size in bytes
  int      quiet;        // no per-frame lines (tests)
} XnHConfig;

// h1..h0: suspects (a part's first mismatch, by class). conf_*: suspects whose re-probe still mismatched with the same
// change counter (judged). cleared_seq / cleared_agree: suspects whose re-probe saw the engine change the slot / agree.
typedef struct {
  uint64_t frames, probes, parts, bytes, h1, h2, h3, h0, raced, unchecked, skip_budget, skip_ring, refused, seeded_hits, agree;
  uint64_t conf_h1, conf_h2, conf_h3, conf_h0, cleared_seq, cleared_agree;
  uint64_t inlane_probes, inlane_viol, bg_viol, nan_canon;
} XnHTotals;

typedef struct XnH XnH;

XnH *xnHCreate(const XnHConfig *, const XnHClaims *, const XnHExec *);
void xnHDestroy(XnH *);                         // drains the pending probes, prints the totals
void xnHReport(XnH *, const char *why);         // prints the totals so far (no drain): the _exit paths
// Candidates: twins whose parts a completed copy just settled (class a).
void xnHNoteSettled(XnH *, uint32_t handle);
void xnHNoteSettledRange(XnH *, uint32_t handle, uint64_t lo_va, uint64_t hi_va);
// In-lane probe on `queue` (XN_H_QUEUE_MAINT or title queue index) at explicit GPU use or immediately after copy.
void xnHProbeInLane(XnH *, uint32_t queue, uint32_t handle, uint32_t cls, uint64_t lo_hint, uint64_t hi_hint);
// A guest-observed fence: present (per frame: report line, then probes).
void xnHFrame(XnH *, uint64_t fno);
void xnHDrain(XnH *);                           // wait until every queued probe is compared (tests, exit)
void xnHTotalsGet(XnH *, XnHTotals *);

// The process's instance (NULL when off).
XnH *xnHGlobal(void);
void xnHSetGlobal(XnH *);

// Tests use wb:N or up:N to drop every Nth job and track violations on the same handle and byte range.
enum { XN_H_SEED_WB = 0, XN_H_SEED_UP = 1 };
void xnHSeedConfigure(const char *spec);
int  xnHSeedDrop(int kind, uint32_t handle, uint64_t va, uint64_t bytes);
void xnHSeedNoteKept(int kind, uint32_t handle, uint64_t va, uint64_t bytes);
// The dropped jobs so far; of them, those a compared (not raced) part on the exact same handle overlapped (sampled),
// and those with a violation over them (caught).
void xnHSeedStatsEx(uint32_t *dropped, uint32_t *sampled, uint32_t *sampled_nz, uint32_t *caught, uint32_t *confirmed);

#ifdef __cplusplus
}
#endif
#endif
