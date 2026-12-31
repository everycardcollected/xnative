// Executor side of read-through. Active only with XNATIVE_READTHROUGH=1 (every call returns 0 otherwise). Thread-safe (one lock).
#ifndef XN_RT_EXEC_H
#define XN_RT_EXEC_H
#include <stdint.h>
#include <stdio.h>
typedef struct Exec Exec;
// One deferred twin: its executor texture handle (the storage, not a view) and its guest placement under the sync translation the core gave (keyed by
// VA; a map edit that makes a new VA reach the same PA must add that VA as its own entry with execRtSet before the edit lands).
typedef struct {
  uint32_t handle, id;                  // id: the core's twin id (ClearReadThrough names it)
  uint64_t va, bytes, plane_at, plane_bytes;
  uint32_t format, mode, dim, width, height, depth, levels, slices;
} XnRtTwinSrc;
// SetReadThrough: entries for src[0..n) (an id replaces its older entry); with replace_all, every other entry goes. Ineligible twins are skipped (not
// deferrable: the core must export them at once). Returns entries made; *why_skip counts the skipped. The bits of the new entries are set before it
// returns.
uint32_t execRtSet(Exec *e, const XnRtTwinSrc *src, uint32_t n, int replace_all, uint32_t max_entries, uint32_t *skipped);
// ClearReadThrough: drop the entries of ids[0..n); their pages' bits are clear when it returns, except pages another entry holds. The core lifts a
// page (Unexclude) only after this returned; execRtPagesSet is the guard.
int execRtClear(Exec *e, const uint32_t *ids, uint32_t n);
uint32_t execRtPagesSet(Exec *e, uint64_t va, uint64_t end);
// SetReadThrough with the live core: (1) execRtSet; (2) the items' poison jobs (xnRtPoisonRanges over the twin's texJobsRange(.., to_title = 1), then
// xnRtPoisonJobs: kernel XN_RT_CONV_POISON) as a MAINT convert; (3) answer ReadThroughSet at that convert's TICKET_END (at once when there is no
// job). Slices and views retire by tickets (xn_rt.h); a set or clear that finds no free slice is refused ("ring full", counted): the caller seals,
// nothing waits on the GPU.
// Flushed state: mark the entries of ids[0..n) flushed (release stores) before answering their Flush. Returns marked.
uint32_t execRtFlushed(Exec *e, const uint32_t *ids, uint32_t n);
// Counters and new mismatch samples, one block of lines prefixed "[RT]" / "[RT-SAMPLE]".
void execRtReport(Exec *e, FILE *out, const char *why);
#endif
