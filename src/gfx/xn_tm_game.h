// The texture memory owner (include/xn_tm.h) in the running game, for read-only textures.
//
// xnative_run makes one XnTmGame right after the executor and gfx reaches it through GfxDevice.tm (NULL only in tests that do
// without it). The writable textures stay in the old engine (tex.h): a GPU
// write to one of them is reported here as XN_TM_W_SURFACE. Its bytes come home where the old path would bring them home (`home`),
// and the same way: the thread waits. Nothing of a surface is ever written back later by a queue.
//
// Queue positions are execArrivalEpoch values everywhere.
#ifndef XN_TM_GAME_H
#define XN_TM_GAME_H
#include "exec.h"
#include "mem.h"
#include "tex.h"
#include "xn_tm.h"

typedef struct XnTmGame XnTmGame;
struct GfxDevice;
struct XnTmFreeStats;

// Why the large textures of xnTmGameShare hold their levels: named now; used by work that may not have ended, or waiting for the
// scans; start of a small texture (xnLevelsStart); not needed, and not given back yet; textures nothing names; Metal's own.
enum { XN_TM_HELD_NAMED, XN_TM_HELD_WAITING, XN_TM_HELD_FLOOR, XN_TM_HELD_LATE, XN_TM_HELD_UNNAMED, XN_TM_HELD_PADDING, XN_TM_HELD_KINDS };
enum { XN_TM_LEFT_KINDS = 4 };   // see left_shows

// What a command list uses without a descriptor: a texture's id and one level of it, or all (level UINT32_MAX, or from 14 on).
// Ids stay below 2^25 (xn_tm_game.c, CHUNKS).
#define XN_TM_NAME_UNSEEN 0x80000000u
// Who was the first to need level 0 of a large texture: a descriptor shaders can read, one they cannot, a command for that level,
// a command for all levels.
enum { XN_TM_FIRST_SEEN, XN_TM_FIRST_UNSEEN, XN_TM_FIRST_LEVEL, XN_TM_FIRST_ALL, XN_TM_FIRSTS };
#define XN_TM_USE(id, level) ((id) | ((level) < 14u ? (level) + 1u : 0u) << 25)
#define XN_TM_COPY_OVER 0xffffffffu
#define XN_TM_USE_ID(use) ((use) & 0x1ffffffu)
static inline uint32_t xnTmUseMips(uint32_t use) { return use >> 25 ? 1u << ((use >> 25) - 1u) : 0xffffu; }

// What gfx calls. "Under gfxLock" marks the calls that must be made with it held; the others must be made without it.
enum { XN_TM_Q_ENDED = 17 };   // as the queue of surface_wrote: the ticket that wrote it has ended (EXEC_MAINT_QUEUE + 1)
typedef struct XnTmOps {
  XnTmGame *g;
  // A reference to the texture `d` at va, made if there is none. 0 = not one for this owner; the old path takes it.
  int (*take)(XnTmGame *, const TexDesc *d, uint64_t va, const ExecTextureDesc *t, uint32_t stencil_metal, uint32_t *id,
              ExecHandle *tex, ExecHandle *stencil);
  void (*give)(XnTmGame *, uint32_t id);
  // Under gfxLock: view row (row, gen) shows the texture `id`.
  void (*row)(XnTmGame *, uint32_t row, uint32_t gen, uint32_t id);
  // Under gfxLock, directly before the n descriptors at w (8 words each) are written to a heap, whoever can see that heap.
  // n: with XN_TM_NAME_UNSEEN when no shader can read that heap. Returns 1 when a texture among them may be out of date.
  int (*name)(XnTmGame *, const uint32_t *w, uint32_t n);
  // Converts the textures of these descriptors ahead of the next submit.
  void (*sync_words)(XnTmGame *, const uint32_t *w, uint32_t n);
  // The device is made: from here on its heaps are scanned (xn_tm_free.h) and storage nothing can reach goes back.
  void (*device)(XnTmGame *, struct GfxDevice *);
  // A submit: hold what its commands use without a descriptor, sync, queue, report the writes, let go.
  // ids: XN_TM_USE.
  void (*hold)(XnTmGame *, const uint32_t *ids, uint32_t n);
  void (*let_go)(XnTmGame *, const uint32_t *ids, uint32_t n);
  void (*sync)(XnTmGame *);
  // Queue `q` (EXEC_MAINT_QUEUE: none in particular) has a GPU write to guest [va, va + bytes) queued; `at`: the position after it.
  void (*wrote)(XnTmGame *, uint32_t q, uint64_t va, uint64_t bytes, uint32_t by, uint64_t at);
  // The ops [from, to) of s are queued on q. What their copy commands wrote into the textures `ids`, and nothing else of them,
  // goes back to guest memory, which stays the truth. It has to be queued directly behind the copies: the next op may write that
  // memory, or tell somebody who then does. copied_next says where to cut [from, to) for that. `to`: nothing follows that could.
  uint32_t (*copied_next)(XnTmGame *, const uint32_t *ids, uint32_t n, const ExecStream *s, uint32_t from, uint32_t to);
  // Under gfxLock, pair these around each submit of a list with copy destinations. On refusal pass an empty piece.
  void (*copied_begin)(XnTmGame *);
  void (*copied_into)(XnTmGame *, uint32_t q, const uint32_t *ids, uint32_t n, const ExecStream *s, uint32_t from, uint32_t to);
  // The copy commands of all of s reported as writes, once their write-backs are queued. `at`: the position behind them.
  void (*copied)(XnTmGame *, uint32_t q, const uint32_t *ids, uint32_t n, const ExecStream *s, uint64_t at);
  // The old engine's texture `id` lies at guest [va, va + bytes); the GPU writes it with work queued on q. bytes = 0: it has
  // ended, and a report that comes later marks nothing. What its pages have newer than guest memory stays noted.
  void (*surface)(XnTmGame *, TexId id, uint64_t va, uint64_t bytes);
  void (*surface_wrote)(XnTmGame *, uint32_t q, TexId id, uint64_t at);
  // Bring the newer bytes home before conversion. Only a view may leave the export in the queue.
  // `take` and `hold` do it themselves. The caller's resource keeps the texture.
  // mips: the levels that are about to be seen, for HOME_LEVELS; XN_TM_COPY_OVER: all, for a copy into it over a surface.
  void (*home)(XnTmGame *, uint32_t id, uint32_t mips);
  // 1 = the old engine's texture `surface` and texture `id` lie on common guest bytes. Any thread, no lock.
  int (*over)(XnTmGame *, TexId surface, uint32_t id);
  // A writable texture `d` is made at va, in the old engine. Counted only (same_surface).
  void (*made)(XnTmGame *, const TexDesc *d, uint64_t va);
  void (*barrier)(XnTmGame *, uint32_t id);   // `home`, for an aliasing barrier that names the texture
  // XNATIVE_MEMGATE=1, may be NULL. A report that a surface's work has ended was no news: its bytes had come home. Counted only.
  void (*no_news)(XnTmGame *, TexId id);
} XnTmOps;
extern _Atomic uint64_t g_xn_tm_joined[2];   // gfx_resource.c: read-only textures that joined a surface of the same desc in the old store, and their bytes
// gfx_resource.c: aliasing barriers that name one of our textures; planes of a present that are one.
enum { XN_TM_BARRIERS, XN_TM_PLANES, XN_TM_EVENTS };
extern _Atomic uint64_t g_xn_tm_events[XN_TM_EVENTS];
extern const XnTmOps *g_xn_tm_ops;   // gfx_device.c; NULL = off. Set before the first device is made.

XnTmGame *xnTmGameCreate(Mem *, Tex *, Exec *, uint32_t view_rows);
// Before the first texture: they lie in shared heaps and give their storage back, and the large ones have only the levels
// from the first needed one on (execTextureLazyByLevel). Returns 2, or what is left after a failure: 1 = the large ones have all
// their levels, 0 = no heaps either.
int xnTmGameShare(XnTmGame *);
void      xnTmGamePresent(XnTmGame *);   // once per present, any thread
void      xnTmGameQuit(XnTmGame *);      // prints [TM_FREE] and tells the scans to end; does not wait for them
void      xnTmGameStop(XnTmGame *);      // ... and waits until they have ended, which never takes the GPU; before the device's resources, the executor or guest memory go away
int       xnTmGameScans(XnTmGame *, struct XnTmFreeStats *);   // 0 = there is no scan worker (any more)
void      xnTmGameDestroy(XnTmGame *);   // after the executor has drained and nothing calls in any more
XnTm     *xnTmGameOwner(XnTmGame *);

// ExecConfig.edit_queued and the owner's half of ExecConfig.mapped (same protocol: a return above max = call again).
// The executor's thread only. MappedDone once per edit, when the executor will not call again for it.
void     xnTmGameEditQueued(XnTmGame *, uint64_t va, const uint32_t *pages, uint32_t n);
uint32_t xnTmGameMapped(XnTmGame *, uint64_t va, const uint32_t *pages, uint32_t n, GpuConvertJob *jobs, uint32_t max);
void     xnTmGameMappedDone(XnTmGame *);
// ExecConfig.mapped_run: all edits of the run at once. xnTmGameMapped and MappedDone follow for each of them; the first gets all jobs.
void     xnTmGameMappedRun(XnTmGame *, const XnTmEdit *, uint32_t n);

// DirectStorage: a batch has landed (its textures go early); a fence is about to be signaled. With `owned` the
// conversions are the signal's own (execSignalMaintOwned) and widen [*lo, *hi].
void xnTmGameEarly(XnTmGame *);
extern uint32_t g_xn_home_levels;   // a surface's bytes come home only for the levels that a view or a command uses (home, xn_tm_game.c). On by default
extern uint32_t g_xn_home_async;    // 1 queues view exports, 2 also compares the bytes
void xnTmGameLoaded(XnTmGame *, uint64_t va, uint64_t bytes);
void xnTmGameLoadedPage(XnTmGame *, uint32_t page, uint32_t offset, uint32_t bytes);
void xnTmGameFence(XnTmGame *, int owned, uint64_t *lo, uint64_t *hi);

// Descriptor row + generation -> texture id, 0 = none of ours. Any thread, no lock.
uint32_t xnTmGameRow(XnTmGame *, uint32_t row, uint32_t gen);
// XNATIVE_MEMGATE=1: image descriptors that name none of our textures because their words do not fit. A shader refuses
// them by the same test (g_view) and reads zeros. FOREIGN: not written by gfx: words for the console's own hardware, or leftovers of
// other data. DAMAGED: ours, with wrong check words. LOST: the view row was given to another view although the texture lives. These
// three are the alarm, and the first ten of each are named. STALE: the texture has ended, or the row has changed hands more than
// once since; the game may leave such descriptors in its heaps.
enum { XN_TM_WORDS_FOREIGN, XN_TM_WORDS_DAMAGED, XN_TM_WORDS_LOST, XN_TM_WORDS_STALE, XN_TM_WORDS };
int      xnTmGameWords(XnTmGame *, const char *tag, char *out, uint32_t cap);   // the [TM_WORDS] line; 0 = off. No locks
// XNATIVE_MEMGATE=2: the [TM_LATE] line (xn_tm_late.h); 0 = off.
int      xnTmGameLate(XnTmGame *, uint64_t f3d, char *out, uint32_t cap);
// For XnTmCheck.
uint32_t xnTmGameBackJobs(void *g, uint32_t handle, uint64_t lo_va, uint64_t hi_va, GpuConvertJob *out, uint32_t max);
uint8_t  xnTmGameFormat(void *g, uint32_t handle);

// Copies that nothing names and that still have storage.
enum { XN_TM_DEAD_STENCIL, XN_TM_DEAD_UNCOMPRESSED, XN_TM_DEAD_SMALL /* compressed, under 128 KiB */, XN_TM_DEAD_OTHER, XN_TM_DEAD_KINDS };
typedef struct {
  uint64_t taken, shared, refused;               // textures made, joined to one that was there, left to the old path
  uint64_t jobs, job_bytes, early, conservative; // conversions queued; early ones; ones that wait for earlier readers
  uint64_t exports;                              // parts (16 KiB) that were converted although a surface has them newer: only named
  uint64_t homes, homed, home_refused;           // waits for a surface's bytes; parts brought home (or found home); ranges that could not be read
  uint64_t home_queued, home_joined, compared, differing, skipped;
  uint64_t claims_kept;                          // of the refused: pages where a surface stays the newest, so that its old pixels may be written over newer bytes
  // Parts that were drawn and have been home since: nothing is brought home, or the surface would write them again. And
  // parts with a write by address that may still be queued (rather too many): brought home all the same; of the skipped ones.
  uint64_t home_skipped, behind_write, skipped_behind_write;
  uint64_t home_unseen, home_spared, home_made, home_long;   // home_long: waits of 5 ms or more. HOME_LEVELS: parts left to a surface because no shown level lies there, and calls that waited for nothing because of it; new textures that waited for nothing
  uint64_t same_surface;             // writable textures made where a named one of the same description is; the old store may share one between them
  // XNATIVE_MEMGATE=1: named textures not yet converted from the bytes that came home when a report of ended work on the surface came. It was
  // no news | the surface claims again. Taken as news, both would keep the texture's old picture.
  uint64_t late_no_news, late_claims;
  uint64_t newer_asked, newer_yes;   // one surface write in 256: the old store was asked right behind it whether the surface has newer bytes
  uint64_t barrier_waits, barrier_ns, barrier_max_ns;   // of those waits, the ones for an aliasing barrier
  uint64_t home_ns, home_max_ns;                 // the time of those waits
  uint64_t copied, writebacks, splits;           // copy commands into a texture; conversions queued for them; lists cut for that
  uint64_t copied_up;                            // conversions of copied bytes into the old engine's surfaces there
  uint64_t sync_waits, copy_waits, copy_hits;    // syncs that waited, waited across a write-back, converted one of those textures
  uint64_t sync_wait_ns, sync_wait_max, begin_waits, begin_wait_ns, begin_wait_max;   // syncs behind copies, and copies behind a sync
  uint64_t pairs, pair_ns, pair_max;             // copies with their write-back: how long the lock was held
  uint64_t held_writes, reported_again;
  // A shader's writes to a surface are reported only when their ticket has ended. Parts (16 KiB) of such reports where a write by
  // address was queued later: late, surely later; late_maybe, later or in the same ticket or one of the two before (too many are
  // counted, for nobody knows the order there). Then the older writer counts as the newest. Counted only, nothing acts on it.
  uint64_t late, late_maybe;
  uint64_t no_page, no_page_parts;               // XNATIVE_MEMGATE=1: textures with parts that had no page at their first conversion; those parts
  uint64_t given_back, kept;                     // releases of storage: done; refused, to be offered again
  uint64_t freed_bytes;                          // Metal bytes behind the copies when their storage was given back
  uint64_t by_level_why[XN_TM_HELD_KINDS], by_level_left;   // by_level_left: jobs left out, for levels nothing needs
  // XNATIVE_MEMGATE=1: conversions left out because their page was gone, by what the rows showed of the level just then: [by_level] of
  // named textures: the stand-in, other levels, what it had, a level never filled (by_level: zeros; else what the storage held before,
  // until such storage is cleared). left_unnamed: of the others.
  uint64_t left_shows[2][XN_TM_LEFT_KINDS], left_unnamed;
  // Left out, and made by a page edit when it ran: the part had been converted or planned before; nothing was ever converted there; the texture has ended.
  uint64_t left_edit[3];
  uint64_t finest[XN_TM_FIRSTS], finest_seen_later;   // textures, see XN_TM_FIRST_SEEN; of XN_TM_FIRST_UNSEEN, later in a heap shaders read
  uint64_t by_level_count, by_level_bytes;       // the large textures of xnTmGameShare that have storage, and its bytes, at the last scan
  uint64_t real_live, real_dead, real_f3d;       // Metal bytes behind all copies that something / nothing names, as
                                                 // the scan at this 3D frame found them
  uint64_t dead_count[XN_TM_DEAD_KINDS], dead_bytes[XN_TM_DEAD_KINDS];   // real_dead by the reason why it is still there
  uint64_t tiny_count, tiny_bytes;               // of XN_TM_DEAD_SMALL, those under one 16 KiB tile
  uint64_t ended, waiting, ended_use;            // records ended; now without storage but not ended; see below
  uint64_t sync_ns, sync_max_ns;                 // time submits spent in sync
} XnTmGameStats;
// The end of a record. A texture in the cache of placed textures has no owner in the game, so nobody says when it is gone. Its
// record (texture object, view rows, cache entry) ends when it has no storage and no descriptor in any heap names one of its
// view rows, which is what two complete scans say, and no open command list may use it. If the game needs the texture again,
// it makes a descriptor for it, and that makes a new record. ended_use counts descriptors that a scan found in a heap after the
// record they name had ended: they were kept outside the heaps. Must stay 0.
void xnTmGameStatsGet(XnTmGame *, XnTmGameStats *);
void xnTmGameLeftsOpen(XnTmGame *);   // at the exit: a line for each texture that is still behind a surface; XNATIVE_MEMGATE=1
extern uint32_t g_xn_tm_count_every;   // xn_tm_game.c: storage counted after every n-th scan; 1 always, 0 never
#endif
