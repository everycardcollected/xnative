// xn_tm.h: the texture memory owner (src/core_rs/texmem). It decides which Metal copies of guest textures are out of
// date, what to convert and which storage goes back. It calls nothing but the XnTmHost functions, and never the guest.
//
// The rules and the data model: src/core_rs/texmem/core.rs. In short: a 16 KiB part of a physical page has a version; a
// copy's part is up to date when it was made from the page now mapped there, at its version now; only copies that a
// descriptor names are converted into; a copy that two complete heap scans did not find gives its storage back.
//
// Locks. `turn` (held over plan + protect, and over release) then `state` (short, never held over a host call).
//   xnTmTouch, xnTmCovers, xnTmWrote*, xnTmName, xnTmHold, xnTmLetGo, xnTmScan*, xnTmStatsGet, xnTmHandles, xnTmClaimVer take only
//   `state`: safe in the fault handler. Host.protect, Host.release and, for mips, Host.drop run with `turn` held: they must
//   not wait for a thread that may be in xnTmSync*, xnTmMapped or xnTmCollect. Host.convert and Host.export_ run with no lock
//   held, but xnTmSync*, xnTmSettle and xnTmClaims wait for the conversions other threads have planned: their caller must
//   hold no lock that convert or export_ takes, and convert and export_ must not call them.
#ifndef XN_TM_H
#define XN_TM_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct XnTm XnTm;
#define XN_TM_NO_PAGE 0xffffffffu
#define XN_TM_PAGES (1u << 22)   // pages are numbered below this; a higher number ends the program with a message

// Who changed guest bytes. CPU: the part may be written without a fault from now on. RAW: a GPU write by address.
// SURFACE: a GPU write into a surface the old code owns (its bytes must be exported before a texture is made from them).
// AGAIN: a GPU write reported before; it makes copies out of date, and changes nothing about who has the newest bytes.
enum { XN_TM_W_CPU = 1, XN_TM_W_RAW = 2, XN_TM_W_SURFACE = 3, XN_TM_W_AGAIN = 4 };
// Why a conversion runs (Host.convert's `why`).
enum { XN_TM_SUBMIT = 1, XN_TM_EARLY = 2, XN_TM_MAPPED = 3, XN_TM_ONE = 4 };

typedef struct { uint32_t page, parts; } XnTmArm;                       // parts: bit p = the page's p-th 16 KiB
typedef struct { uint64_t va, bytes; } XnTmSpan;
typedef struct { uint32_t id, handle; uint64_t va, lo, hi; uint32_t mips, _pad; } XnTmRange;  // guest [va + lo, va + hi) of the texture at va; only these mips (bit k = mip k)
typedef struct { uint64_t at, bytes; uint32_t mip, slice; } XnTmMip;     // bytes [at, at + bytes) of the texture hold mip

typedef struct XnTmHost {
  void *ctx;
  // The physical page behind guest address va in the GPU's page table now (XN_TM_NO_PAGE = unmapped); pages count from 0 and
  // the owner keeps 56 bytes for each up to the highest it has seen. Called with `state` held: it must call nothing here, and
  // nobody who calls this interface, or who is stopped in a fault, may hold a lock it takes. An edit must be visible to it
  // before xnTmMapped reports that edit.
  uint32_t (*page_at)(void *ctx, uint64_t va);
  // Write-protect these parts. Returns once every write begun before is done. A write to one of them from now on calls
  // xnTmTouch before it lands.
  void (*protect)(void *ctx, const XnTmArm *arm, uint32_t n);
  // Bring the newest bytes of these guest ranges (whole 16 KiB parts) back from the old code's surfaces, ordered before every
  // conversion queued after this returns. Two threads may ask for the same range; a range no surface has is not an error.
  // Must not be NULL.
  void (*export_)(void *ctx, const XnTmSpan *span, uint32_t n);
  // Queue guest -> copy conversions, ordered before any work queued later and after all GPU writes queued before. With why =
  // XN_TM_MAPPED it runs in xnTmMapped, and they belong right behind that page edit, before the work already queued behind it.
  // The first conversion of a handle without storage makes the storage. `user` is the argument of the xnTm call this runs in.
  void (*convert)(void *ctx, const XnTmRange *range, uint32_t n, uint32_t why, void *user);
  // The storage of `handle` goes back once all work queued so far has ended; from now on the handle has none, and its next
  // conversion makes new storage, on whatever thread that runs. 0 = refused, nothing changed: the host must refuse while a
  // conversion into the handle is still queued, because that one would make the storage again. If `id` has been removed on
  // another thread meanwhile, the handle may mean another texture by now; that one has no storage yet, and what is returned
  // does not matter.
  int (*release)(void *ctx, uint32_t id, uint32_t handle);
  // These converted parts are not needed any more, because they lost their page (from xnTmMapped, no lock held) or because
  // nothing names the mips in them (from xnTmCollect, `turn` held, as for release). Their tiles may go back once all work
  // queued so far has ended. When that point is reached, on the thread that calls xnTmMapped, a tile goes back only if
  // xnTmGivenBack still says so for each part in it: a page edit that ran before may have made the part again, in place. A
  // conversion queued later makes the tile again. A range may include parts that never had a tile, or that share one with
  // parts still in use: that tile stays. May be NULL.
  // xn_tm_game.c gives back only the tiles of mips that nothing names. Those of parts that lost their page stay until the whole
  // texture goes: a job with one page gone and one still there would make them again, and the executor does not say so.
  // An empty range (lo == hi): mips are not needed any more whose pages went before, so there are no bytes to give back.
  void (*drop)(void *ctx, const XnTmRange *range, uint32_t n);
} XnTmHost;

// Watching this side's two busy locks (xn_lockmeter.h; src/core_rs/texmem/lock.rs). The struct and the switches must outlive the process's last call.
typedef struct {
  const uint32_t *spin, *meter;
  void (*wait)(uint32_t id, uint32_t who, uint32_t holder, uint64_t ns, int slept);
  void (*hold)(uint32_t id, uint32_t who, uint64_t ns);
} XnTmLockHooks;
void xnTmLockHooks(const XnTmLockHooks *);
XnTm *xnTmCreate(const XnTmHost *);
void  xnTmDestroy(XnTm *);

// textures
// The texture with this key at va, made if there is none: `*made` says which. key: everything that tells two textures at
// one address apart (format, size, mips, slices, tiling). When it existed, `handle` is not taken and *old_handle is its
// handle.
// Returns its id; ids start at 1, grow by 1 and are never used again.
uint32_t xnTmAdd(XnTm *, uint64_t va, uint64_t bytes, const uint64_t key[4], const XnTmMip *mips, uint32_t nmips,
                 uint32_t handle, int *made, uint32_t *old_handle);
// The id of the texture with this key at va; 0 = none.
uint32_t xnTmFind(XnTm *, uint64_t va, const uint64_t key[4], uint32_t *handle);
// The storage of this texture can only go back as a whole (it is not sparse): Host.drop is not called for its mips.
void xnTmKeepWhole(XnTm *, uint32_t id);
// 1 while the part at byte `lo` of the texture has nothing (see Host.drop); 0 for a texture that was removed.
int  xnTmGivenBack(XnTm *, uint32_t id, uint64_t lo);
// The host's texture starts at its first needed mip; right after xnTmAdd. Then a range names the mips to convert, which are only
// those in use: a 16 KiB part may hold bytes of others.
void xnTmByLevel(XnTm *, uint32_t id);
// The first mip that the texture has to have: named, held, converted, or used by work that may not have ended; `named` != 0: only
// what is named or held now. UINT32_MAX = none. Takes `state` only. Whoever gives up what is before it asks again afterwards,
// because a mip may be named in between.
uint32_t xnTmFirstMip(XnTm *, uint32_t id, int named);
// xnTmByLevel textures: a bit for each mip in use that will soon get more than it has. A part of it has a page, or an announced edit
// brings one, and no conversion of it has been queued. Parts without a page don't count. Takes `state` only.
uint32_t xnTmDue(XnTm *, uint32_t id);
// The texture is gone; no queued work uses it any more, as D3D12 asks of a game that releases a resource. Returns its handle
// (0 = no such id), which the caller gives up. Other threads may have planned
// conversions into it that the host has not got yet: before the handle can mean another texture, call xnTmSettle, then wait
// for all work queued by then (that also covers xnTmMapped, which runs inside that work).
uint32_t xnTmRemove(XnTm *, uint32_t id);

// guest memory changes
// mem's touch hook for a part this owner had protected. Returns the parts (bit mask) to grant the write to.
uint32_t xnTmTouch(XnTm *, uint32_t page, uint32_t part);
// 1 if a texture lies on this 16 KiB part of the page, with storage or without, now or once the queued page edits are applied.
int      xnTmCovers(XnTm *, uint32_t page, uint32_t part);
// Report a GPU write when its work has been queued, before the next xnTmSync: a texture is converted again only by a sync that
// comes after the report. A write reported later is seen only by the submits after that, such as shader stores, whose
// address is known only when their work has ended.
// `at`: the queue position after the write; 0 when the bytes are there already (a page the CPU has just cleared, for example).
void     xnTmWrote(XnTm *, uint32_t page, uint32_t parts, uint32_t by, uint64_t at);
// The same for guest bytes [va, va + bytes), at the pages mapped there now and those that queued page edits will put there.
void     xnTmWroteSpan(XnTm *, uint64_t va, uint64_t bytes, uint32_t by, uint64_t at);
// A page edit is about to be queued: n granules from va will be backed by `pages` (XN_TM_NO_PAGE = unmapped). Work queued
// behind it finds textures as that edit and the GPU writes behind it leave them. xnTmMapped must follow when it is applied.
// Edits of one address reach xnTmMapped in the order they were announced. Work on another queue may overtake the edit, and
// the edit may overtake work: until xnTmMapped, textures are kept right for the page before and the page after it.
// That holds for an edit that unmaps, too: work queued behind it that runs first finds the bytes of the page that is still
// there (XnTmStats.before_unmap counts what is converted for this). A conversion that the edit overtakes has no page left to
// read. The host may leave it out and need not say so: xnTmMapped has made those parts out of date. Where an unmap is queued,
// no XnTmRange goes across a 64 KiB page border.
// An edit may also overtake stores that were queued before it was announced. Work queued after this call finds
// them on the new page; work queued before it may not.
void     xnTmEditQueued(XnTm *, uint64_t va, const uint32_t *pages, uint32_t n);
// The same for an edit that runs behind ALL work queued before it and ahead of ALL work queued later, on every queue. It saves
// conversions from the page of before. No submit may then come between this call and the queueing of the edit, nor between
// an xnTmSync and the queueing of its work.
void     xnTmEditQueuedInOrder(XnTm *, uint64_t va, const uint32_t *pages, uint32_t n);
// The page edit at va has taken effect at this place in the GPU order. Converts the textures under it that work queued
// behind the edit may sample (Host.convert, why XN_TM_MAPPED, on this thread, with `user`). executed: the queue position
// of the last work item that is completely executed (see xnTmScanEnd).
void     xnTmMapped(XnTm *, uint64_t va, const uint32_t *pages, uint32_t n, uint64_t executed, void *user);
// The same for several page edits in the order they were announced, when ALL of them have taken effect and nothing runs between
// them. The conversions are those for the state behind the last edit: a page that is replaced again within the run is not converted.
typedef struct { uint64_t va; const uint32_t *pages; uint32_t n, _pad; } XnTmEdit;
void     xnTmMappedRun(XnTm *, const XnTmEdit *, uint32_t n, uint64_t executed, void *user);

// who can reach a texture
// A descriptor of the texture is about to be written or copied. mips: bit k = mip k is reachable through it (mips from 15 on
// count as one). Returns 1 when the copy may be out of date: xnTmSyncOne converts it before the next submit would.
int  xnTmName(XnTm *, uint32_t id, uint32_t mips);
// The same for a command that uses the texture without a descriptor, around its submit: hold, xnTmSync*, queue the command,
// let go. The storage stays from the hold until that command has been executed.
int  xnTmHold(XnTm *, uint32_t id, uint32_t mips);
void xnTmLetGo(XnTm *, uint32_t id, uint32_t mips);
// One scan of every descriptor heap: begin, one saw per descriptor found, end. Descriptors written after begin must be
// reported by xnTmName. A begin must not come between xnTmName and the writing of its descriptor (hold one lock over both,
// and over begin): the scan could miss the descriptor and would not count the name. complete = 0: the scan missed some heap;
// it then changes nothing. queued: the queue position (any counter that grows with each queued work item) after the last work
// queued so far.
void xnTmScanBegin(XnTm *);
void xnTmScanSaw(XnTm *, const uint32_t *id, const uint32_t *mips, uint32_t n);
void xnTmScanEnd(XnTm *, int complete, uint64_t queued);

// work
// Before a submit (why = XN_TM_SUBMIT): every named texture is up to date in the work queued after this returns, except where
// a surface of the old code has newer bytes than guest memory and the descriptor is not new (XnTmStats.behind counts these).
// With another `why` it stops after max_bytes.
void xnTmSync(XnTm *, uint32_t why, uint64_t max_bytes, void *user);
void xnTmSyncOne(XnTm *, uint32_t id, void *user);
// Returns once every conversion planned by then on a thread in xnTmSync* is queued.
void xnTmSettle(XnTm *);
// Give back the storage of up to `max` copies nothing names, or of mips nothing names in up to `max` copies. executed: all work up to this queue position has been
// executed (encoded, page edits applied); it need not have ended on the GPU. Returns how many copies were looked at; 0 =
// none is left. Submits wait while it runs, so call it with a small `max` until it returns 0.
uint32_t xnTmCollect(XnTm *, uint32_t max, uint64_t executed);
// 1 while nothing names the texture and it has no storage. For Host.release, to see that nothing named it since.
int xnTmUnused(XnTm *, uint32_t id);

// reading the state
typedef struct {
  uint64_t records, holding, converted, refilled, wasted, releases, bad_use, late, scans, behind;
  uint64_t crowd;                    // the most textures any 64 KiB page has had at once
  uint64_t live_bytes, dead_bytes;   // guest bytes of the copies with storage that something / nothing names
  uint64_t trimmed;                  // guest bytes of mips given back while the rest of the copy stayed
  uint64_t forgotten;                // guest bytes of removed textures that `refilled` would miss if they came back
  uint64_t before_unmap;             // of `converted`: from a page that an announced unmap takes away, for work that may overtake it
  // How often a named texture stayed `behind` for more than one frame, and the frames of it. [1]: a surface of the same description was
  // made at its address (xnTmSameSurface), [0]: any other. Named is not sampled: whether a shader read it nobody here knows.
  uint64_t left_long[2], left_frames[2];
  // xnTmLeftOut, in 16 KiB parts: of textures that something named and that wanted them; that the owner still took for converted
  // (must be 0); converted since. Of the others: still without a page; with one, wanted, and not in line for a conversion (must be 0).
  uint64_t left_out_named, left_out_wrong, left_out_made, left_out_gone, left_out_owed;
  // Of those textures: named with such a part until it was planned again or nothing named it. [by_level][1: nothing was ever converted
  // there in this storage]: textures for which a 3D frame ended meanwhile, and the 3D frames; the longest; filled within the same 3D
  // frame; open now (in the counts too). Named is the upper bound of drawn.
  uint64_t left_row[2][2], left_row_frames[2][2], left_row_max, left_row_same, left_row_open;
} XnTmStats;
void xnTmStatsGet(XnTm *, XnTmStats *);
void xnTmStatsCheap(int on);   // 1: xnTmStatsGet walks no records, live_bytes and dead_bytes stay 0 (they are only printed). Any thread

// Where the time of xnTmSync goes, summed over all threads once xnTmTimesOn was called. [0]: XN_TM_SUBMIT, [1]: every other sync and
// xnTmMapped. The steps: waiting for the other planners, and for the core's lock; planning; protect; export and convert; waiting for
// planners that came first to hand over their conversions. max_ns: the longest one since the last xnTmTimesGet.
enum { XN_TM_T_TURN, XN_TM_T_STATE, XN_TM_T_PLAN, XN_TM_T_PROTECT, XN_TM_T_CONVERT, XN_TM_T_EARLIER, XN_TM_T_STEPS };
typedef struct XnTmTimes { uint64_t n[2], ns[2][XN_TM_T_STEPS], max_ns[2][XN_TM_T_STEPS]; } XnTmTimes;
void xnTmTimesOn(XnTm *);
void xnTmTimesGet(XnTm *, XnTmTimes *);
// A conversion of guest bytes [va, va + bytes) into `handle` was left out (EXEC_CONV_P5_LEAVE): xnTmDue no longer takes it for planned. Takes the owner's lock once.
// Returns 0: no such texture, or not by level and xnTmLevelsOn was not called;
// else 1 | 2 (named, and wants them) | 4 (passes for converted, which it must not) | 8 (nothing was ever converted there), and tex = its address, bytes and id. Any thread.
uint32_t xnTmLeftOut(XnTm *, uint32_t handle, uint64_t va, uint64_t bytes, uint64_t tex[3]);
// For left_long and left_row. A frame has ended; f3d: the number of the 3D frame now.
void xnTmFrame(XnTm *, uint64_t f3d);
// Stretches of left_row that ended since the last call, the first 256 of a run. how: 0 planned again, 1 nothing names it, 2 removed (then va = 0).
typedef struct { uint32_t id, handle; uint64_t va, bytes, frames; uint32_t never, how; } XnTmRowEnded;
uint32_t xnTmRowsEnded(XnTm *, XnTmRowEnded *, uint32_t max);
// The same of left_long, from frame `from` (calls of xnTmFrame, the first is 1). A texture whose stretch a scan ends is never in xnTmLeftLonger.
typedef struct { uint32_t id, how; uint64_t va, bytes, from, frames; } XnTmLeftEnded;
uint32_t xnTmLeftsEnded(XnTm *, XnTmLeftEnded *, uint32_t max);   // what is over `max` comes with the next call
uint32_t xnTmLeftsOpen(XnTm *, XnTmLeftEnded *, uint32_t max);    // those that have not ended, the longest first; `how` means nothing
// Named textures whose copies lack what guest bytes [va, va + bytes) got since they were converted; returns how many there are, the first
// `max` in id. For counting, walks the pages.
uint32_t xnTmLacking(XnTm *, uint64_t va, uint64_t bytes, uint32_t *id, uint32_t max);
// A surface of the same description is made at the address of texture `id`. Returns 1 when something names the texture.
int xnTmSameSurface(XnTm *, uint32_t id);
// Textures that are behind for more than one frame now and were not told of yet, up to `max`; same: as [1] above.
uint32_t xnTmLeftLonger(XnTm *, uint32_t *id, uint32_t *same, uint32_t max);
// Counts for the [TM_LEVELS] line (src/exec/xn_tm_check.h), of the textures given to xnTmLevelsWatch: what they would take as
// normal textures that hold only the levels in use. Off until xnTmLevelsOn. Bytes are Metal's, without padding.
typedef struct {
  // now: named textures and all their levels; the named levels; those of them with a page
  uint64_t textures, whole, named, paged;
  uint64_t empty_textures, empty;      // of `textures` and `named`: no named level has a page
  uint64_t above;                      // textures whose finest named level has no page, but a coarser one has
  uint64_t partly;                     // levels with a page behind some of their bytes, not all
  uint64_t mixed, mixed_bytes;         // arrays whose slices start at different levels; of `paged`: slices without the level
  // since the last call: textures whose first level with a page is now a finer or a coarser one, the levels they keep (in
  // pieces of up to 16 KiB), what came; textures that got their first level, or lost their last
  uint64_t finer, coarser, kept_bytes, kept_pieces, came_bytes, begun, begun_bytes, ended;
  uint64_t looked;                     // textures looked at
} XnTmLevels;
void xnTmLevelsOn(XnTm *);
// mips: as for xnTmAdd. bytes, pieces: for each mip, all slices.
void xnTmLevelsWatch(XnTm *, uint32_t id, const XnTmMip *mips, uint32_t nmips, const uint64_t bytes[16], const uint32_t pieces[16]);
// Once per frame, from one thread. It holds `state` for 64 textures at a time.
void xnTmLevelsFrame(XnTm *, XnTmLevels *);
// One up to date part of a copy: guest [va + lo, va + hi), made from `page`. `ver`: a stamp of the page's version and of
// the page edits there.
typedef struct { uint64_t va, lo, hi; uint32_t page, part, index, _pad; uint64_t ver; } XnTmClaim;
// All textures: the handle, and 1 when something names it. Returns how many there are; writes the first `cap`.
uint32_t xnTmAll(XnTm *, uint32_t *handle, uint8_t *named, uint32_t cap);
// Handles of copies that have storage, ascending, above `after`; returns how many (at most cap).
uint32_t xnTmHandles(XnTm *, uint32_t after, uint32_t *out, uint32_t cap);
// The up to date parts of `handle` from the first-th on; returns how many there are from there on (at most cap written).
// They are up to date in work queued after this returns: it waits, like xnTmSync, for conversions other threads planned.
uint32_t xnTmClaims(XnTm *, uint32_t handle, uint32_t first, XnTmClaim *out, uint32_t cap);
// `ver` of the claim with this `index` now; 0 = that part is not up to date any more. Equal to the claim's own: nothing
// changed since, and no other page was there in between.
uint64_t xnTmClaimVer(XnTm *, uint32_t handle, uint32_t index);

#ifdef __cplusplus
}
#endif
#endif
