// Finds the texture copies nothing can reach and has the texture memory owner (xn_tm.h) give their storage back.
//
// One worker thread repeats: scan every descriptor heap, then xnTmCollect until nothing is left. A scan starts at a present,
//   * at least XN_TM_FREE_EVERY presents after the one before, and
//   * only when all work that was queued at the end of the last complete scan has been executed.
// The second condition is what lets a scan be followed by its collect at once: the owner frees what two scans in a row
// missed, once the work queued up to the second of them has been executed, and that is the scan before this one or older. While the executor is
// behind, scanning would free nothing, so the worker asks again at the next present. It never waits for the executor or the
// GPU, and nothing but reachability decides what is freed.
//
// A scan is incomplete when a heap's memory could not be read, or there was no memory for the list of heaps. The owner then
// changes nothing, the scan does not count as one of the two, and the next one starts XN_TM_FREE_EVERY presents later. A
// scan cut short by xnTmFreeStop is incomplete too. xnTmFreeStatsGet counts every cause.
#ifndef XN_TM_FREE_H
#define XN_TM_FREE_H
#include <stdint.h>
#include "xn_tm.h"

// Presents between the starts of two scans. This sets how often the heaps are read (about 1 ms for 1.3 million descriptors),
// not what is freed.
enum { XN_TM_FREE_EVERY = 8 };
// Copies per xnTmCollect. Submits wait while one runs.
enum { XN_TM_FREE_BATCH = 16 };

typedef struct { uint64_t va, bytes; } XnTmFreeHeap;
typedef struct { uint32_t row, gen, w3; uint64_t va; } XnTmFreeDesc;   // words 4 (without its flags), 5 and 3 (the mips) of an image descriptor, and where it lies

// The worker holds no lock when it calls these, except as noted.
typedef struct XnTmFreeHost {
  void *ctx;
  // The lock that is held over xnTmName and the writing of its descriptor. Held only over `heaps` and xnTmScanBegin.
  void (*lock)(void *ctx);
  void (*unlock)(void *ctx);
  // With that lock held: all CBV/SRV/UAV heaps, shader visible or not. Writes at most cap; returns how many there are.
  uint32_t (*heaps)(void *ctx, XnTmFreeHeap *out, uint32_t cap);
  // The bytes [va, va + bytes), all in one 64 KiB page, readable until unpin(*token). NULL: they have to be read with `read`.
  const void *(*pin)(void *ctx, uint64_t va, uint32_t bytes, uint32_t *token);
  void (*unpin)(void *ctx, uint32_t token);
  int (*read)(void *ctx, uint64_t va, void *dst, uint32_t bytes);   // 0 = could not
  // The owner's texture and mips behind each descriptor. id 0: not one of the owner's, or the row means something else by now.
  void (*resolve)(void *ctx, const XnTmFreeDesc *d, uint32_t n, uint32_t *id, uint32_t *mips);
  // The position after the last work queued so far, on the counter that the owner is told everywhere.
  uint64_t (*queued)(void *ctx);
  // 1 when all work up to `at` has been executed (encoded, page edits applied); the game's host also wants the GPU to be done
  // with it, so that storage can go back at once. Must answer without waiting. The worker asks for one `at` until it is 1.
  int (*executed)(void *ctx, uint64_t at);
  // After every complete scan and its collects, on the worker. May be NULL.
  void (*after)(void *ctx);
  // NULL = off. A descriptor at va that `resolve` never gets: words that say image, but not in the form gfx writes. It was the same
  // when read twice, so not one that is being written. A scan begins with w = NULL.
  void (*odd)(void *ctx, uint64_t va, const uint32_t w[8]);
} XnTmFreeHost;

// For a test of the tests: storage goes back without asking whether the GPU is done.
extern _Atomic int g_xn_tm_free_early_for_test;
typedef struct XnTmFreeStats {
  uint64_t scans, incomplete;       // finished scans: complete, incomplete
  uint64_t no_memory, unread;       // causes: no room for the heap list; 64 KiB pieces of heaps that could not be read
  uint64_t behind;                  // presents at which a scan was due but the executor was not far enough
  uint64_t heaps, slots, found;     // the last scan: heaps, descriptors read, image descriptors of the owner
  uint64_t looked;                  // copies xnTmCollect looked at
  uint64_t scan_ns, scan_ns_max, end_ns_max;   // all scans together, the longest, the longest xnTmScanEnd (faults wait for it)
  uint64_t collect_ns, collect_ns_max, batch_ns_max;   // the same for collecting; batch: one xnTmCollect (submits wait for it)
} XnTmFreeStats;

typedef struct XnTmFree XnTmFree;
XnTmFree *xnTmFreeStart(XnTm *, const XnTmFreeHost *);   // NULL: no thread
void xnTmFreePresent(XnTmFree *);                         // once per present, any thread; does not wait for a scan. NULL is allowed
// Ends the worker after the xnTmCollect it is in. Call it before the owner, the executor or guest memory goes away, holding
// no lock that a host function takes. An exit through _exit need not call it.
// Tells the worker to end and returns at once: for an exit that must not wait. xnTmFreeStop still has to follow before anything it uses is freed.
void xnTmFreeQuit(XnTmFree *);
void xnTmFreeStop(XnTmFree *);
void xnTmFreeStatsGet(XnTmFree *, XnTmFreeStats *);
void xnTmFreeReport(XnTmFree *, const char *why);         // one [TM_FREE] line

// The game's host: gfxLock, the device's heaps, guest memory and the executor's arrival counter. `resolve`, `after` and
// `odd` are the parts that depend on how the owner's textures are kept; they get rctx.
struct GfxDevice;
XnTmFree *xnTmFreeStartGame(struct GfxDevice *, XnTm *,
                            void (*resolve)(void *rctx, const XnTmFreeDesc *d, uint32_t n, uint32_t *id, uint32_t *mips),
                            void (*after)(void *rctx), void (*odd)(void *rctx, uint64_t va, const uint32_t w[8]), void *rctx);
#endif
