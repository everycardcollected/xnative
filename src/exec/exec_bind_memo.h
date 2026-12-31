// exec_bind_memo.h: memoization of msc_bind_stage, per stage (pure C; exec thread except where noted). exec_metal.m records a fresh bind,
// applies hits (pure or patched, with replay of the side effects) and can verify them. Tested by tests/unit/test_bind_memo.c.
// An entry is valid only within the ticket that stored it (serial tag), and only while every epoch it observed is unchanged: per-row
// seqlock versions (rowVer, taken before the row was read), sampler / usage / pack-guard / pipeline-drop epochs, the mem window and GPU
// page-table generations, the global MSC ring lap, and the native-bind dirty tracker (gen, with an exact range recheck when it moved).
#ifndef XNATIVE_EXEC_BIND_MEMO_H
#define XNATIVE_EXEC_BIND_MEMO_H

#include "exec_native_bind.h"
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  MSC_MEMO_SETS = 256u,        // with 4 ways, entries survive about 512 interleaved stores
  MSC_MEMO_WAYS = 4u,
  MSC_MEMO_STAGES = 3u,        // 0 geometry (VS/MS), 1 pixel, 2 compute
  MSC_MEMO_MAX_KW = 24u,       // referenced root user words per (pipeline, stage)
  MSC_MEMO_MAX_REFS = 384u,    // guest descriptor ranges per stage (128 slots + 256 heap-direct entries)
  MSC_MEMO_MAX_DEPS = 256u,    // view-row dependencies per bind
  MSC_MEMO_MAX_LIVE = 128u,    // object handles that must stay alive per bind
  MSC_MEMO_MAX_LOG = 4096u,    // replay-log bytes per bind
  MSC_MEMO_MAX_VSB = 4u,       // DX_BIND_VS_BASES heap entries per stage
  MSC_MEMO_MAX_KIN = 96u,      // values a kin hit looks up again
  MSC_MEMO_KIN_SETS = 2048u,   // the last entry of a family (stable key part) in this ticket
  MSC_MEMO_MAX_VCB = 32u,      // re-resolvable CB readers per (pipeline, stage)
  MSC_MEMO_GHOST = 4096u,      // census: evicted-key ghosts
  MSC_MEMO_FAM_SETS = 1024u,   // census: key families (stable key part) per stage and ticket parity
  MSC_MEMO_ARENA_BYTES = 4u << 20,
};

// The kinds of resource reading a root word (MscBindPlan.kw_cls, OR of these).
enum { MSC_KWC_CB = 1u, MSC_KWC_BUF = 2u, MSC_KWC_VIEW = 4u, MSC_KWC_SAMP = 8u };
// Census: family-miss classes (the OR of the differing words' kw_cls).
enum { MSC_MEMO_FAM_CB = 0, MSC_MEMO_FAM_BUF, MSC_MEMO_FAM_VIEW, MSC_MEMO_FAM_SAMP, MSC_MEMO_FAM_MIXED, MSC_MEMO_FAM_N };

// The IR descriptor-table entry msc_bind_stage writes (rheap / sheap).
typedef struct { uint64_t gpuVA, textureViewID, metadata; } MscDescEntry;

// Lookup outcomes (0 = valid entry). Pipeline drops and dead bound objects count as key / row misses.
enum {
  MSC_MEMO_OK = 0,
  MSC_MEMO_MISS_KEY,
  MSC_MEMO_MISS_ROW,
  MSC_MEMO_MISS_SAMP,
  MSC_MEMO_MISS_NB,
  MSC_MEMO_MISS_WIN,
  MSC_MEMO_MISS_TBL,
  MSC_MEMO_MISS_RING,
  MSC_MEMO_MISS_USE,
  MSC_MEMO_MISS_GUARD,
  MSC_MEMO_MISS_STRICT,
  MSC_MEMO_MISS_VOL,           // a valid entry whose CB re-resolve aborted (dirty / unreadable / too small)
  MSC_MEMO_MISS_N
};

// Bypass reasons (neither stored nor replayed).
enum {
  MSC_MEMO_BYP_FACTS = 0,
  MSC_MEMO_BYP_DIAG,
  MSC_MEMO_BYP_RTA,
  MSC_MEMO_BYP_1D,
  MSC_MEMO_BYP_SINK,
  MSC_MEMO_BYP_CAP,
  MSC_MEMO_BYP_FAIL,
  MSC_MEMO_BYP_N
};

// Key flags.
enum {
  MSC_MEMO_KF_BDC = 1u,       // a BAR_DEFER access collector is attached (compute)
  MSC_MEMO_KF_ARGS = 2u,      // stage_args != 0
  MSC_MEMO_KF_CE = 4u,        // ce != NULL
  MSC_MEMO_KF_CE_RES = 8u,    // ce && ce->reserved != 0
  MSC_MEMO_KF_PACK = 16u,     // pack_shape requested (pack guard evaluated against key.pack)
  MSC_MEMO_KF_CBN = 32u,      // the plan's CB-only words are zeroed in kw (never equal to an un-normalized key)
};

// Epoch-applicability flags of an entry.
enum {
  MSC_MEMO_EF_RING = 1u,      // bound global-ring slices
  MSC_MEMO_EF_USE = 2u,       // ran an atomic / atom64 usage parity check
  MSC_MEMO_EF_GUARD = 4u,     // evaluated a pack guard
  MSC_MEMO_EF_SAMP = 8u,      // read sampler rows
};

typedef struct {
  const void *o;              // ExecObject* (pool storage; pipeline drops bump pipe_ep)
  const void *abi;            // the stage's DxilAbi*
  const void *slots;          // the stage's ExecBindSlot*
  const void *pack;           // o->pack_stage[0] when KF_PACK, else NULL
  uint64_t view_heap, sampler_heap;
  uint32_t key32;
  uint16_t nuser;             // resolver nuser (bounds-checks every slot user_word)
  uint16_t nu;                // user-CB copy length (<= 104)
  uint8_t stage, hw, flags, nkw;
  uint32_t kw[MSC_MEMO_MAX_KW];
} MscMemoKey;

static inline uint32_t mscMemoKeyBytes(const MscMemoKey *k) {
  return (uint32_t)offsetof(MscMemoKey, kw) + (uint32_t)k->nkw * 4u;
}

// 16 bytes per step (64x64 -> 128-bit multiply, folded), the last step overlapping: exactly the bytes [0, KeyBytes). A key is at least
// offsetof(kw) = 60 bytes.
static inline uint64_t mscMemoMix(uint64_t a, uint64_t b) {
  const unsigned __int128 m = (unsigned __int128)a * b;
  return (uint64_t)m ^ (uint64_t)(m >> 64);
}
static inline uint32_t mscMemoKeyHash(const MscMemoKey *k) {
  const uint8_t *p = (const uint8_t *)k;
  const uint32_t n = mscMemoKeyBytes(k);
  uint64_t h = 0xcbf29ce484222325ull ^ n, v[2];
  for (uint32_t i = 0u; i + 16u < n; i += 16u) {
    memcpy(v, p + i, 16u);
    h = mscMemoMix(v[0] ^ h, v[1] ^ 0xe7037ed1a0b428dbull);
  }
  memcpy(v, p + n - 16u, 16u);
  h = mscMemoMix(v[0] ^ h, v[1] ^ 0x8ebc6af09c88c6e3ull);
  h *= 0x9e3779b97f4a7c15ull;
  return (uint32_t)(h >> 32);
}

static inline int mscMemoKeyEq(const MscMemoKey *a, const MscMemoKey *b) {
  if (a->nkw != b->nkw) return 0;
  const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
  const uint32_t n = mscMemoKeyBytes(a);
  uint64_t d = 0u, x, y;
  for (uint32_t i = 0u; i + 8u < n; i += 8u) {   // inline (a variable-length memcmp is a libc call); overlapping tail
    memcpy(&x, pa + i, 8u);
    memcpy(&y, pb + i, 8u);
    d |= x ^ y;
  }
  memcpy(&x, pa + n - 8u, 8u);
  memcpy(&y, pb + n - 8u, 8u);
  return (d | (x ^ y)) == 0u;
}

// One guest descriptor range a bind reads: desc_va(key.kw[kwi], first_byte), nbytes long.
typedef struct {
  uint8_t kwi;
  uint8_t nbytes;
  uint8_t cls;                           // MSC_KWC_* of what it names (the caller sets it; 0: unknown)
  uint8_t same;                          // a kin hit compares its bytes with the entry's (mscMemoPlanKin)
  uint32_t first_byte;
} MscMemoRef;

// Per (pipeline, stage) immutable plan, built once and published with a CAS on ExecObject.bind_plan[stage]. owner / abi / slots name what
// it was built from (the caller sets them before publishing): a plan whose tags differ from the bind's is treated as absent (never used,
// never freed by a non-owner).
// One re-resolvable CB reader of a CB-only root word (MscBindPlan.vcb, in reader order).
typedef struct {
  uint16_t res;                          // res_heap index; 0xffff: a CB slot with no reader (read + checked only)
  uint16_t slot;                         // native-bind slot, or 0xfffe: a heap-direct entry
  uint8_t kwi, pad[3];
  uint32_t first_byte, min_bytes;
} MscMemoVcb;

// What a kin hit does with the descriptor of ref[ref] (mscMemoPlanKin). A ref that no op names must hold the same bytes as it did for the
// entry (MscBindPlan.same).
enum { MSC_KIN_CB = 1, MSC_KIN_SLOT, MSC_KIN_RAW, MSC_KIN_TYPED };
typedef struct {
  uint16_t ref, res;                     // plan ref; res_heap index (0xffff: none; MSC_KIN_SLOT: the native-bind slot)
  uint8_t kind, direct;                  // MSC_KIN_*; 1: a heap-direct entry
  uint8_t dim, atomic_u32;               // MSC_KIN_TYPED: of the res entry
  uint32_t min_bytes;
} MscMemoKinOp;

typedef struct MscBindPlan {
  const void *owner, *abi, *slots;
  uint32_t nkw, nref;
  uint32_t bypass;                       // 1: more than MSC_MEMO_MAX_KW referenced words / refs: never memoize
  uint32_t ep_static;                    // MSC_MEMO_EF_* every bind of this stage depends on (the caller sets it)
  uint16_t kw_uw[MSC_MEMO_MAX_KW];       // referenced user words, ascending
  // Set by mscMemoPlanVol and the caller:
  uint8_t kw_cls[MSC_MEMO_MAX_KW];       // which kinds of resource read each word (OR of MSC_KWC_*)
  uint8_t static_byp;                    // MSC_MEMO_BYP_1D: some UAV entry is 1D / 1DArray (never memoized); 0xff: none
  uint8_t buf_sizes;                     // DXIL_ABI_F_BUF_SIZES: uw[512 + res] mirrors each CB entry's bytes
  uint8_t quick;                         // the caller: 1 + why exec_quick_bind.inc leaves this stage to msc_bind_stage (1: it doesn't)
  uint8_t pack_bytes;                    // the caller: the pack row's resource contract names a buffer size (its verdict may hang on a CB)
  uint16_t nvcb;
  uint32_t cbn_mask;                     // CB-only word indices (bit j: kw j); 0: nothing to normalize
  MscMemoVcb vcb[MSC_MEMO_MAX_VCB];
  uint8_t kin_ok;                        // mscMemoPlanKin listed every ref
  uint16_t nkin;
  uint16_t nsame;                        // refs that must hold the same bytes (MscMemoRef.same)
  MscMemoKinOp kin[MSC_MEMO_MAX_KIN];
  MscMemoRef ref[];
} MscBindPlan;

// Builds a plan from n descriptor reads (user word, first byte, bytes). Returns NULL only on OOM.
static inline MscBindPlan *mscMemoPlanBuild(const uint16_t *uw, const uint32_t *first_byte, const uint8_t *nbytes,
                                            uint32_t n) {
  uint16_t kw[MSC_MEMO_MAX_KW];
  uint32_t nkw = 0u, bypass = n > MSC_MEMO_MAX_REFS ? 1u : 0u;
  for (uint32_t i = 0; i < n && !bypass; i++) {
    uint32_t j = 0u;
    while (j < nkw && kw[j] < uw[i]) j++;
    if (j < nkw && kw[j] == uw[i]) continue;
    if (nkw == MSC_MEMO_MAX_KW) { bypass = 1u; break; }
    memmove(&kw[j + 1u], &kw[j], (size_t)(nkw - j) * sizeof kw[0]);
    kw[j] = uw[i];
    nkw++;
  }
  const uint32_t nref = bypass ? 0u : n;
  MscBindPlan *p = (MscBindPlan *)calloc(1, sizeof *p + (size_t)nref * sizeof(MscMemoRef));
  if (!p) return NULL;
  p->bypass = bypass;
  p->static_byp = 0xffu;
  if (bypass) return p;
  p->nkw = nkw;
  memcpy(p->kw_uw, kw, (size_t)nkw * sizeof kw[0]);
  for (uint32_t i = 0; i < n; i++) {
    uint32_t j = 0u;
    while (kw[j] != uw[i]) j++;
    p->ref[i] = (MscMemoRef){ (uint8_t)j, nbytes[i], 0u, 0u, first_byte[i] };
  }
  p->nref = nref;
  return p;
}

// One reader of a root word, as msc_memo_plan lists them (every res / sampler entry reading native-bind slot k, a reader-less slot k,
// every heap-direct entry). cb = 1 only for a reader a CB re-resolve reproduces exactly: a CB / CB_RAW res entry through a BIND_OP_CB
// slot or heap-direct, or a reader-less BIND_OP_CB slot.
typedef struct {
  uint16_t uw;                           // the root user word
  uint8_t cls;                           // MSC_KWC_*
  uint8_t cb;
  uint16_t res;                          // res_heap index (0xffff: none)
  uint16_t slot;                         // native-bind slot, or 0xfffe: heap-direct
  uint32_t first_byte, min_bytes;
} MscMemoUse;

// Fills kw_cls, cbn_mask and vcb from the plan's readers: word j is CB-only when it has readers and every one is cb.
// More than MSC_MEMO_MAX_VCB re-resolvable readers, or a reader of a word the plan does not reference: no CB-only words.
static inline void mscMemoPlanVol(MscBindPlan *p, const MscMemoUse *u, uint32_t n) {
  memset(p->kw_cls, 0, sizeof p->kw_cls);
  p->cbn_mask = 0u;
  p->nvcb = 0u;
  if (p->bypass) return;
  uint32_t has = 0u, notcb = 0u;
  int bad = 0;
  uint8_t kwi[MSC_MEMO_MAX_REFS * 2u];
  const uint32_t nu = n < MSC_MEMO_MAX_REFS * 2u ? n : MSC_MEMO_MAX_REFS * 2u;
  if (nu != n) bad = 1;
  for (uint32_t i = 0; i < nu; i++) {
    uint32_t j = 0u;
    while (j < p->nkw && p->kw_uw[j] != u[i].uw) j++;
    if (j == p->nkw) {
      bad = 1;
      kwi[i] = 0xffu;
      continue;
    }
    kwi[i] = (uint8_t)j;
    p->kw_cls[j] |= u[i].cls;
    has |= 1u << j;
    if (!u[i].cb) notcb |= 1u << j;
  }
  uint32_t mask = bad ? 0u : (has & ~notcb);
  uint32_t nv = 0u;
  for (uint32_t i = 0; mask && i < nu; i++) {
    if (!u[i].cb || !((mask >> kwi[i]) & 1u)) continue;
    if (nv == MSC_MEMO_MAX_VCB) {
      mask = 0u;
      nv = 0u;
      break;
    }
    p->vcb[nv++] = (MscMemoVcb){ u[i].res, u[i].slot, kwi[i], { 0u, 0u, 0u }, u[i].first_byte, u[i].min_bytes };
  }
  p->cbn_mask = mask;
  p->nvcb = (uint16_t)(mask ? nv : 0u);
}

// One reader of plan ref `ref`, as msc_memo_plan lists them: kind MSC_KIN_* where a kin hit can look the value up again, 0
// where it cannot (a texture, a sampler, a buffer the shader writes, a slot read as something it is not).
typedef struct {
  uint16_t ref, res;
  uint8_t kind, direct, dim, atomic_u32;
  uint32_t min_bytes;
} MscMemoKinUse;
// A ref goes into the op list only when all its readers can; every other one is compared byte by byte.
static inline void mscMemoPlanKin(MscBindPlan *p, const MscMemoKinUse *u, uint32_t n) {
  p->kin_ok = 0u;
  p->nkin = p->nsame = 0u;
  if (p->bypass) return;
  for (uint32_t i = 0; i < p->nref; i++) p->ref[i].same = 2u;        // no reader seen
  for (uint32_t i = 0; i < n; i++) {
    if (u[i].ref >= p->nref) return;
    MscMemoRef *r = &p->ref[u[i].ref];
    if (!u[i].kind || r->nbytes != 16u) r->same = 1u;
    else if (r->same == 2u) r->same = 0u;
  }
  uint32_t k = 0u;
  for (uint32_t i = 0; i < n; i++) {
    if (p->ref[u[i].ref].same) continue;
    if (k == MSC_MEMO_MAX_KIN) return;
    p->kin[k++] = (MscMemoKinOp){ u[i].ref, u[i].res, u[i].kind, u[i].direct, u[i].dim, u[i].atomic_u32, u[i].min_bytes };
  }
  for (uint32_t i = 0; i < p->nref; i++) {
    if (p->ref[i].same) p->ref[i].same = 1u;
    p->nsame = (uint16_t)(p->nsame + p->ref[i].same);
  }
  p->nkin = (uint16_t)k;
  p->kin_ok = 1u;
}

// The key's words from the bind's actual root words act[0..k->nkw) (k->flags already set). With normalization (vol on, CB-only words) the
// CB-only words are zeroed and KF_CBN is set, so every draw of one pipeline + material shares one key. Returns 1 when normalized.
// vol 1: not for a bind with a BAR_DEFER collector or a pack shape, so for no title dispatch.
// vol 2: for those too: a hit gives the collector the CBs it re-resolved (MSC_OP_BDC), and the pack's verdict does not depend on a CB
// unless its contract names a buffer size.
// vol 3: as 1, and an unknown key looks for its kin (mscMemoKinFind).
static inline int mscMemoKeyWords(MscMemoKey *k, const MscBindPlan *p, const uint32_t *act, int vol) {
  const int cbn = vol && p->cbn_mask &&
                  (vol == 2 ? !(k->pack && p->pack_bytes) : !(k->flags & (MSC_MEMO_KF_BDC | MSC_MEMO_KF_PACK)));
  for (uint32_t j = 0; j < k->nkw; j++) k->kw[j] = (cbn && ((p->cbn_mask >> j) & 1u)) ? 0u : act[j];
  if (cbn) k->flags |= MSC_MEMO_KF_CBN;
  return cbn;
}

// The normalized words whose actual value differs from the entry's (0 for an un-normalized key).
static inline uint32_t mscMemoVolDiff(const MscBindPlan *p, const MscMemoKey *k, const uint32_t *act,
                                      const uint32_t *kw_act) {
  if (!(k->flags & MSC_MEMO_KF_CBN)) return 0u;
  uint32_t diff = 0u;
  for (uint32_t j = 0; j < k->nkw; j++)
    if (((p->cbn_mask >> j) & 1u) && act[j] != kw_act[j]) diff |= 1u << j;
  return diff;
}

// The stable part of a key (everything before kw): its family.
static inline uint32_t mscMemoKeyStableHash(const MscMemoKey *k) {
  uint64_t h = 0x84222325cbf29ce4ull;
  const uint8_t *p = (const uint8_t *)k;
  const uint32_t n = (uint32_t)offsetof(MscMemoKey, kw);
  uint32_t i = 0u;
  for (; i + 8u <= n; i += 8u) {
    uint64_t v;
    memcpy(&v, p + i, 8u);
    h = (h ^ v) * 0x100000001b3ull;
    h ^= h >> 29;
  }
  for (; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
  h ^= h >> 32;
  h *= 0x9e3779b97f4a7c15ull;
  return (uint32_t)(h >> 32);
}

typedef struct {
  uint64_t win_gen, tbl_gen, nb_gen, ring_lap, samp_ep, use_ep, guard_gen, pipe_ep;
  uint32_t view_rows, samp_rows;         // mscViewRows / mscSampRows (global-heap layout words)
} MscMemoEpochs;

typedef struct {
  uint32_t row, ver;
} MscMemoDep;

// Dynamic (never keyed) inputs of the bound bytes: compared for a pure hit, re-applied for a patch hit.
typedef struct {
  uint64_t stage_args, window, reserved;
  uint32_t gb[3], disp[3], uw116;
  uint32_t pad;
} MscMemoDyn;

// What a stored bind bound. CPU pointers name ticket-lifetime upload memory or global-ring slices (ring_lap).
typedef struct {
  uint8_t *rheap_cpu, *sheap_cpu, *top_cpu;
  uint64_t rheap_gpu, sheap_gpu, top_gpu;   // the three bound addresses (setAddress 0/1/2)
  uint32_t piece_bytes;                     // non-global: rheap|sheap|top is one contiguous piece at rheap_cpu
  uint32_t nr_alloc, ns_alloc;              // global: ring slice lengths (entries)
  uint32_t static_res_base, static_samp_base;
  uint32_t *uw_cpu;                         // user CB (NULL: none)
  uint64_t uw_gpu;
  uint32_t ubytes;
  uint32_t nres, nsamp, user_cb_idx, mesh_grid, n_uav, nslots;
  uint16_t vsb[MSC_MEMO_MAX_VSB];
  uint8_t n_vsb, use_global, has_ucb, has_guard, pack_shape, needs_1d;
  uint8_t mesh_dyn;                         // user CB carries the mesh dispatch + stage args (geometry, mesh, env)
  uint8_t glob_res;                         // global top table carries the env tail (compute, env->reserved)
  MscMemoDyn dyn;
} MscMemoOut;

typedef struct {
  uint64_t serial;                          // ticket tag (0 or != table serial: empty)
  uint64_t stamp;                           // store order (replacement reads MscMemoSet.use, not this)
  MscMemoKey key;
  uint32_t kw_act[MSC_MEMO_MAX_KW];         // the stored bind's actual root words (== key.kw unless KF_CBN)
  const MscBindPlan *plan;
  MscMemoEpochs ep;
  uint32_t ep_flags;
  uint32_t ndeps, nlive, log_len;
  const MscMemoDep *deps;
  const uint32_t *live;
  const uint8_t *log;
  const uint32_t *same_w;                   // kin: 8 words for each ref with .same, in ref order (NULL: not a kin entry)
  MscMemoOut out;
} MscMemoEnt;

// Census: the last stored key of a family (stable key part) in one ticket.
typedef struct {
  uint32_t hs, serial_lo;
  const MscMemoEnt *e;
} MscMemoFam;

// The census tables, allocated only under XNATIVE_BIND_MEMO_DIAG=1 (MscMemoTab.diag; NULL: no census).
typedef struct {
  uint64_t ghost[MSC_MEMO_GHOST];                               // (serial << 32) | hash of an evicted key
  MscMemoFam fam[2][MSC_MEMO_STAGES][MSC_MEMO_FAM_SETS];        // [serial & 1]: this ticket's and the previous one's
} MscMemoDiag;

// One set's probe line. A lookup compares tags here and touches an entry (about 600 bytes) only on a tag match, so a miss reads one line
// instead of one per way. tag: (serial << 32) | key hash; use: LRU order.
typedef struct {
  uint64_t tag[MSC_MEMO_WAYS], use[MSC_MEMO_WAYS];
} MscMemoSet;

typedef struct {
  MscMemoEnt ent[MSC_MEMO_STAGES][MSC_MEMO_SETS][MSC_MEMO_WAYS];
  MscMemoSet set[MSC_MEMO_STAGES][MSC_MEMO_SETS];
  MscMemoEnt *kin[MSC_MEMO_KIN_SETS];
  uint64_t serial, stamp;
  uint8_t *arena;
  uint32_t arena_cap, arena_off;
  MscMemoDiag *diag;
} MscMemoTab;

// XNATIVE_BIND_MEMO_DIAG (default 0): the miss-cause census (evict / xticket / fam split of miss_key), read once.
static inline _Atomic int *mscMemoDiagSlot(void) {
  static _Atomic int v = -1;
  return &v;
}
static inline int mscMemoDiagOn(void) {
  int v = atomic_load_explicit(mscMemoDiagSlot(), memory_order_relaxed);
  if (v < 0) {
    const char *s = getenv("XNATIVE_BIND_MEMO_DIAG");
    v = s && atoi(s) > 0;
    atomic_store_explicit(mscMemoDiagSlot(), v, memory_order_relaxed);
  }
  return v;
}

static inline MscMemoTab *mscMemoTabNew(uint32_t arena_bytes) {
  MscMemoTab *t = (MscMemoTab *)calloc(1, sizeof *t);
  if (!t) return NULL;
  t->arena = (uint8_t *)malloc(arena_bytes);
  if (!t->arena) { free(t); return NULL; }
  t->arena_cap = arena_bytes;
  t->serial = 1u;
  if (mscMemoDiagOn()) t->diag = (MscMemoDiag *)calloc(1, sizeof *t->diag);   // OOM: every key miss counts as cold
  return t;
}

static inline void mscMemoTabFree(MscMemoTab *t) {
  if (!t) return;
  free(t->diag);
  free(t->arena);
  free(t);
}

// A new ticket: every entry expires implicitly (serial tag), the arena restarts.
static inline void mscMemoBeginTicket(MscMemoTab *t) {
  if (!t) return;
  if ((uint32_t)++t->serial == 0u) t->serial++;   // a tag's ticket half is never 0: that is a never-used way
  t->arena_off = 0u;
}

static inline void *mscMemoArenaAlloc(MscMemoTab *t, uint32_t bytes) {
  const uint32_t off = (t->arena_off + 7u) & ~7u;
  if (off > t->arena_cap || bytes > t->arena_cap - off) return NULL;
  t->arena_off = off + bytes;
  return t->arena + off;
}

static inline uint64_t mscMemoTag(const MscMemoTab *t, uint32_t h) { return (t->serial << 32) | h; }

static inline MscMemoEnt *mscMemoFind(MscMemoTab *t, const MscMemoKey *k, uint32_t h) {
  const uint32_t st = k->stage % MSC_MEMO_STAGES, si = h & (MSC_MEMO_SETS - 1u);
  MscMemoSet *set = &t->set[st][si];
  const uint64_t tag = mscMemoTag(t, h);
  for (uint32_t w = 0; w < MSC_MEMO_WAYS; w++) {
    if (set->tag[w] != tag) continue;
    MscMemoEnt *e = &t->ent[st][si][w];
    if (e->serial == t->serial && mscMemoKeyEq(&e->key, k)) {
      set->use[w] = ++t->stamp;
      return e;
    }
  }
  return NULL;
}

// A draw whose key is unknown, although a draw with the same pipeline, stage and heaps was bound in this ticket (its kin): the game gives
// every draw its own table of descriptors. The caller compares what it names.
static inline int mscMemoKinSame(const MscMemoKey *a, const MscMemoKey *b) {
  return a->nkw == b->nkw && memcmp(a, b, offsetof(MscMemoKey, kw)) == 0;
}
static inline MscMemoEnt *mscMemoKinFind(MscMemoTab *t, const MscMemoKey *k) {
  MscMemoEnt *e = t->kin[mscMemoKeyStableHash(k) & (MSC_MEMO_KIN_SETS - 1u)];
  return e && e->serial == t->serial && e->same_w && mscMemoKinSame(&e->key, k) ? e : NULL;
}
static inline void mscMemoKinNote(MscMemoTab *t, MscMemoEnt *e) {
  if (e->same_w) t->kin[mscMemoKeyStableHash(&e->key) & (MSC_MEMO_KIN_SETS - 1u)] = e;
}
static inline void mscMemoTouch(MscMemoTab *t, const MscMemoEnt *e) {
  const size_t i = (size_t)(e - &t->ent[0][0][0]);
  t->set[i / (MSC_MEMO_SETS * MSC_MEMO_WAYS)][i / MSC_MEMO_WAYS % MSC_MEMO_SETS].use[i % MSC_MEMO_WAYS] = ++t->stamp;
}
// The root words that differ from the entry's, all kinds.
static inline uint32_t mscMemoKinDiff(const MscMemoEnt *e, const uint32_t *act) {
  uint32_t diff = 0u;
  for (uint32_t j = 0; j < e->key.nkw; j++) diff |= (uint32_t)(act[j] != e->kw_act[j]) << j;
  return diff;
}

// The way a store goes to: the same key's way, else an expired / empty way, else LRU (*evict = 1). The way is tagged
// for (this ticket, h) here: the caller fills the entry (serial and key included) before the next lookup.
static inline MscMemoEnt *mscMemoVictim(MscMemoTab *t, const MscMemoKey *k, uint32_t h, int *evict) {
  const uint32_t st = k->stage % MSC_MEMO_STAGES, si = h & (MSC_MEMO_SETS - 1u);
  MscMemoSet *set = &t->set[st][si];
  MscMemoEnt *ent = t->ent[st][si];
  const uint64_t tag = mscMemoTag(t, h);
  uint32_t v = MSC_MEMO_WAYS;
  *evict = 0;
  for (uint32_t w = 0; w < MSC_MEMO_WAYS && v == MSC_MEMO_WAYS; w++)
    if (set->tag[w] == tag && ent[w].serial == t->serial && mscMemoKeyEq(&ent[w].key, k)) v = w;
  for (uint32_t w = 0; w < MSC_MEMO_WAYS && v == MSC_MEMO_WAYS; w++)
    if ((uint32_t)(set->tag[w] >> 32) != (uint32_t)t->serial) v = w;
  if (v == MSC_MEMO_WAYS) {
    v = 0u;
    for (uint32_t w = 1; w < MSC_MEMO_WAYS; w++)
      if (set->use[w] < set->use[v]) v = w;
    *evict = 1;
  }
  set->tag[v] = tag;
  set->use[v] = ++t->stamp;
  return &ent[v];
}

// Miss census: counters only, never affects a bind. Without MscMemoTab.diag every function here returns before it hashes or reads
// anything, and a classified miss is MSC_MEMO_CEN_COLD (the report then prints census=off).
enum { MSC_MEMO_CEN_COLD = 0, MSC_MEMO_CEN_EVICT, MSC_MEMO_CEN_XTICKET, MSC_MEMO_CEN_FAM };
typedef struct {
  uint32_t kind;                            // MSC_MEMO_CEN_*
  uint32_t diff;                            // FAM: the differing word indices
  uint32_t cls;                             // FAM: OR of their kw_cls
  uint32_t fam;                             // FAM: MSC_MEMO_FAM_*
  const MscMemoEnt *old;                    // FAM: the family's entry
} MscMemoCensus;

// A store evicted a live entry whose key hashed to h.
static inline void mscMemoGhostSet(MscMemoTab *t, uint32_t h) {
  t->diag->ghost[h & (MSC_MEMO_GHOST - 1u)] = (t->serial << 32) | h;
}
// A macro so that h (the caller hashes the evicted key in the argument) is evaluated only with the census on.
#define mscMemoGhostNote(t, h) do { if (__builtin_expect((t)->diag != NULL, 0)) mscMemoGhostSet((t), (h)); } while (0)
// A store of e (this ticket): the latest member of its family.
static inline void mscMemoFamNote(MscMemoTab *t, const MscMemoEnt *e) {
  if (__builtin_expect(!t->diag, 1)) return;
  const uint32_t hs = mscMemoKeyStableHash(&e->key);
  t->diag->fam[t->serial & 1u][e->key.stage % MSC_MEMO_STAGES][hs & (MSC_MEMO_FAM_SETS - 1u)] =
      (MscMemoFam){ hs, (uint32_t)t->serial, e };
}
static inline uint32_t mscMemoFamClass(uint32_t cls) {
  switch (cls) {
    case MSC_KWC_CB: return MSC_MEMO_FAM_CB;
    case MSC_KWC_BUF: return MSC_MEMO_FAM_BUF;
    case MSC_KWC_VIEW: return MSC_MEMO_FAM_VIEW;
    case MSC_KWC_SAMP: return MSC_MEMO_FAM_SAMP;
    default: return MSC_MEMO_FAM_MIXED;
  }
}
// Classifies a key miss (no entry with this key in this ticket), before its store: a ghost of an eviction (evict), else
// a same-family entry stored this ticket whose words differ (fam, by the kinds reading the differing words), else a
// family seen last ticket (xticket: per-ticket expiry), else cold.
static inline void mscMemoCensusClassify(const MscMemoTab *t, const MscMemoKey *k, uint32_t h, const MscBindPlan *p,
                                         MscMemoCensus *c) {
  memset(c, 0, sizeof *c);
  if (__builtin_expect(!t->diag, 1)) return;
  if (t->diag->ghost[h & (MSC_MEMO_GHOST - 1u)] == ((t->serial << 32) | h)) {
    c->kind = MSC_MEMO_CEN_EVICT;
    return;
  }
  const uint32_t hs = mscMemoKeyStableHash(k);
  const uint32_t st = k->stage % MSC_MEMO_STAGES, fi = hs & (MSC_MEMO_FAM_SETS - 1u);
  const MscMemoFam *cur = &t->diag->fam[t->serial & 1u][st][fi];
  if (cur->hs == hs && cur->serial_lo == (uint32_t)t->serial && cur->e && cur->e->serial == t->serial &&
      cur->e->key.nkw == k->nkw && memcmp(&cur->e->key, k, offsetof(MscMemoKey, kw)) == 0) {
    uint32_t diff = 0u, cls = 0u;
    for (uint32_t j = 0; j < k->nkw; j++) {
      if (cur->e->key.kw[j] == k->kw[j]) continue;
      diff |= 1u << j;
      cls |= p ? p->kw_cls[j] : 0u;
    }
    if (diff) {
      c->kind = MSC_MEMO_CEN_FAM;
      c->diff = diff;
      c->cls = cls;
      c->fam = mscMemoFamClass(cls);
      c->old = cur->e;
      return;
    }
  }
  const MscMemoFam *prev = &t->diag->fam[(t->serial - 1u) & 1u][st][fi];
  c->kind = (prev->hs == hs && prev->serial_lo == (uint32_t)(t->serial - 1u)) ? MSC_MEMO_CEN_XTICKET : MSC_MEMO_CEN_COLD;
}
// fam_excl: a family miss of a bind excluded from normalization (collector / pack shape) that normalization would have
// turned into a hit (every differing word is CB-only).
static inline int mscMemoCensusExcl(const MscMemoCensus *c, const MscMemoKey *k, const MscBindPlan *p) {
  return c->kind == MSC_MEMO_CEN_FAM && p && p->cbn_mask && (k->flags & (MSC_MEMO_KF_BDC | MSC_MEMO_KF_PACK)) &&
         (c->diff & ~p->cbn_mask) == 0u;
}

static inline uint32_t mscMemoCheckEpochs(const MscMemoEnt *e, const MscMemoEpochs *c) {
  if (e->ep.pipe_ep != c->pipe_ep) return MSC_MEMO_MISS_KEY;
  if (e->ep.win_gen != c->win_gen) return MSC_MEMO_MISS_WIN;
  if (e->ep.tbl_gen != c->tbl_gen) return MSC_MEMO_MISS_TBL;
  if (e->ep.view_rows != c->view_rows || e->ep.samp_rows != c->samp_rows) return MSC_MEMO_MISS_ROW;
  if ((e->ep_flags & MSC_MEMO_EF_SAMP) && e->ep.samp_ep != c->samp_ep) return MSC_MEMO_MISS_SAMP;
  if ((e->ep_flags & MSC_MEMO_EF_RING) && e->ep.ring_lap != c->ring_lap) return MSC_MEMO_MISS_RING;
  if ((e->ep_flags & MSC_MEMO_EF_USE) && e->ep.use_ep != c->use_ep) return MSC_MEMO_MISS_USE;
  if ((e->ep_flags & MSC_MEMO_EF_GUARD) && e->ep.guard_gen != c->guard_gen) return MSC_MEMO_MISS_GUARD;
  return MSC_MEMO_OK;
}

// Every recorded row version is still current (recorded versions are never busy: busy snapshots abort the store).
static inline uint32_t mscMemoCheckRows(const MscMemoDep *deps, uint32_t n, const _Atomic uint32_t *rv, uint32_t nrows) {
  for (uint32_t i = 0; i < n; i++) {
    if (!rv || deps[i].row >= nrows || execNbRowVerRead(&rv[deps[i].row]) != deps[i].ver) return MSC_MEMO_MISS_ROW;
  }
  return MSC_MEMO_OK;
}

// Store-time seqlock recheck: snapshots taken before the reads are all quiescent and unchanged. 1 = stable.
static inline int mscMemoDepsStable(const MscMemoDep *deps, uint32_t n, const _Atomic uint32_t *rv, uint32_t nrows) {
  atomic_thread_fence(memory_order_acquire);
  for (uint32_t i = 0; i < n; i++) {
    if (!rv || deps[i].row >= nrows || execNbRowVerBusy(deps[i].ver)) return 0;
    if (atomic_load_explicit((_Atomic uint32_t *)&rv[deps[i].row], memory_order_relaxed) != deps[i].ver) return 0;
  }
  return 1;
}

// The entry's guest descriptor ranges are clear of every unretired tracked GPU write (same test as the resolver / execNbReadGuestDesc).
// Only needed when the tracker's gen moved since the store: `ended` only grows. kw: the actual root words (MscMemoEnt.kw_act: a
// normalized key's zeroed words name no descriptor). skip_mask: words whose descriptors the caller re-reads with their own dirty check (a
// CB re-resolve).
static inline int mscMemoNbClean(const MscBindPlan *p, const uint32_t *kw, uint64_t view_heap, uint64_t sampler_heap,
                                 uint32_t skip_mask, const ExecNbDirtyTracker *dt, uint64_t ended) {
  if (!dt) return 1;
  for (uint32_t i = 0; i < p->nref; i++) {
    const MscMemoRef *r = &p->ref[i];
    if ((skip_mask >> r->kwi) & 1u) continue;
    const uint64_t va = execNbDescVa(view_heap, sampler_heap, kw[r->kwi], r->first_byte);
    if (va >= 0x1000ull && execNbRangeDirty(dt, ended, va, r->nbytes)) return 0;
  }
  return 1;
}

// The dirty-tracker part of validity. cur_gen: the tracker's gen now. diff: the entry's re-resolved words (their
// ranges are skipped here: the re-resolve re-reads them through the dirty check). The entry's nb_gen advances only when
// diff == 0, i.e. when EVERY one of its ranges was checked clean: a later lookup with no diff then reuses all of them.
static inline uint32_t mscMemoCheckNb(MscMemoEnt *e, uint64_t cur_gen, uint32_t diff, const ExecNbDirtyTracker *dt,
                                      uint64_t ended) {
  if (cur_gen == e->ep.nb_gen) return MSC_MEMO_OK;
  if (dt && dt->overflow_ticket > ended) return MSC_MEMO_MISS_NB;
  if (!mscMemoNbClean(e->plan, e->kw_act, e->key.view_heap, e->key.sampler_heap, diff, dt, ended))
    return MSC_MEMO_MISS_NB;
  if (!diff) e->ep.nb_gen = cur_gen;   // clean against every write noted so far (ended only grows)
  return MSC_MEMO_OK;
}

// CB re-resolve: no side effects; the caller commits the outputs.
typedef struct {
  uint16_t res;
  uint32_t bytes;                           // uw[512 + res] (DXIL_ABI_F_BUF_SIZES)
  MscDescEntry ent;                         // rheap[res]
  uint32_t w[4];                            // the V# it came from
  uint8_t has_mode, is_slot;                // kin: uw[256 + res] = mode; is_slot: only uw[128 + res] = mode (a stride)
  uint32_t mode;
} MscMemoVolOut;

// Re-resolves every CB reader of the words in diff from the actual root words act exactly like a fresh bind's CB case
// (the shared execNbCbDecode): rd(ud, va, w) reads a 16-byte V# with the dirty-range check (0: dirty / unreadable).
// Returns 0 (nothing committed) where a fresh bind would fail (or differ): an unreadable / dirty descriptor, a CB below
// its min_bytes, a null CB with no zero page. out[0..*n) holds one result per res reader (reader-less slots: read only).
static inline int mscMemoVolResolve(const MscBindPlan *p, const uint32_t *act, uint32_t diff, uint64_t vh, uint64_t sh,
                                    const uint64_t *win, int (*rd)(void *ud, uint64_t va, uint32_t w[4]), void *ud,
                                    MscMemoVolOut *out, uint32_t *n) {
  *n = 0u;
  if (!win) return 0;
  for (uint32_t v = 0; v < p->nvcb; v++) {
    const MscMemoVcb *c = &p->vcb[v];
    if (!((diff >> c->kwi) & 1u)) continue;
    uint32_t w[4] = { 0u, 0u, 0u, 0u };
    if (!rd(ud, execNbDescVa(vh, sh, act[c->kwi], c->first_byte), w)) return 0;
    if (c->res == 0xffffu) continue;
    uint64_t host;
    uint32_t lim_dw;
    execNbCbDecode(w, vh, sh, win, &host, &lim_dw);
    uint64_t bytes = (uint64_t)lim_dw * 4ull;
    if (bytes > 0x3fffff00ull) bytes = 0x3fffff00ull;
    if (c->min_bytes && (!host || bytes < c->min_bytes)) return 0;   // a fresh bind fails (reason 4)
    MscMemoVolOut *o = &out[(*n)++];
    o->has_mode = o->is_slot = 0u;
    o->res = c->res;
    memcpy(o->w, w, sizeof o->w);
    if (!bytes || !host) {
      if (!win[0]) return 0;                                         // a fresh bind fails (no zero page)
      o->ent = (MscDescEntry){ win[0], 0ull, 0x3fffff00ull };
      o->bytes = 0u;
    } else {
      o->ent = (MscDescEntry){ host, 0ull, bytes };
      o->bytes = (uint32_t)bytes;
    }
  }
  return 1;
}

// Global MSC static ring allocation (shared by the fresh path and patch hits): a wrap bumps *lap.
static inline uint32_t mscMemoRingTake(uint32_t *cur, uint32_t n, uint32_t cap, uint64_t *lap) {
  if (*cur + n > cap) {
    *cur = 0u;
    ++*lap;
  }
  const uint32_t base = *cur;
  *cur += n;
  return base;
}

// View ids by row, for the binder on the exec thread: the id of a view that msc_bind_stage would look up under d->lock. kind: the wanted
// texture type (0 to 7), or XN_ROW_ID_1D for the row's 2D mirror. Good as long as the row's version, the object behind it, the id bound
// there and the usage epoch are what they were before the look-up that is being kept.
enum { XN_ROW_IDS = 4096u, XN_ROW_ID_1D = 8u };
typedef struct {
  uint64_t bound, id, use_ep;
  uint32_t row, ver, h;                     // id 0: empty
  uint8_t kind, dummy;
} XnRowId;
static inline XnRowId *xnRowIdAt(XnRowId *t, uint32_t row, uint32_t kind) {
  return &t[((row * 16u + kind) * 2654435761u) >> 20];
}
static inline const XnRowId *xnRowIdFind(XnRowId *t, uint32_t row, uint32_t kind, uint32_t ver, uint32_t h, uint64_t bound, uint64_t use_ep) {
  const XnRowId *e = xnRowIdAt(t, row, kind);
  return e->id && e->row == row && e->kind == kind && e->ver == ver && e->h == h && e->bound == bound && e->use_ep == use_ep ? e : NULL;
}
static inline void xnRowIdKeep(XnRowId *t, uint32_t row, uint32_t kind, uint32_t ver, uint32_t h, uint64_t bound, uint64_t use_ep, uint64_t id, int dummy) {
  if (!id || execNbRowVerBusy(ver)) return;   // a writer was in the row
  *xnRowIdAt(t, row, kind) = (XnRowId){ bound, id, use_ep, row, ver, h, (uint8_t)kind, (uint8_t)(dummy != 0) };
}

// Replay log: a byte stream in program order; every gate is re-evaluated at replay.
enum {
  MSC_OP_END = 0,
  MSC_OP_ROW,      // nb_on_view_row(row)
  MSC_OP_BDV,      // bd_coll_vbuf(w | NULL, bound, uav && bd_wmem, src)
  MSC_OP_BDT,      // bd_coll_tex(row, uav, want_ty)
  MSC_OP_SLW,      // UAV row texture (write handle): shared_lin / lin -> sl_note_* (gates live)
  MSC_OP_SLV,      // msc_note_render_uav_vbuf_sl(w | NULL, bound) (self-gated)
  MSC_OP_STAT,     // diagnostic counter delta
  MSC_OP_UAVROWS,  // append static UAV rows to the ticket
  MSC_OP_BDC,      // the CB of res entry u32: bd_coll_vbuf(w | NULL, bound, read); bound 0: a null CB, nothing to collect
};
enum { MSC_ST_ATOM64_BINDS = 0, MSC_ST_ATOM_PAR0, MSC_ST_ATOM_PAR1, MSC_ST_TV_HITS, MSC_ST_TV_DUMMY, MSC_ST_FV_HITS, MSC_ST_N };

typedef struct {
  uint8_t *base, *p, *end;
  int ovf;
} MscMemoLog;

typedef struct {
  uint8_t op, a, b, has_w;
  uint32_t u32;
  uint64_t u64;
  uint32_t w[4];
  const uint8_t *rows;   // UAVROWS: u32 rows (unaligned)
} MscMemoOp;

static inline void mscMemoLogInit(MscMemoLog *l, uint8_t *buf, uint32_t cap) {
  l->base = l->p = buf;
  l->end = buf ? buf + cap : buf;
  l->ovf = buf == NULL;
}
static inline uint32_t mscMemoLogLen(const MscMemoLog *l) { return (uint32_t)(l->p - l->base); }
static inline int mscMemoLogRoom(MscMemoLog *l, uint32_t n) {
  if (l->ovf || (size_t)(l->end - l->p) < n) { l->ovf = 1; return 0; }
  return 1;
}
static inline void mscMemoLogU8(MscMemoLog *l, uint8_t v) { *l->p++ = v; }
static inline void mscMemoLogU32(MscMemoLog *l, uint32_t v) { memcpy(l->p, &v, 4u); l->p += 4; }
static inline void mscMemoLogU64(MscMemoLog *l, uint64_t v) { memcpy(l->p, &v, 8u); l->p += 8; }

static inline void mscMemoLogRow(MscMemoLog *l, uint32_t row) {
  if (!mscMemoLogRoom(l, 5u)) return;
  mscMemoLogU8(l, MSC_OP_ROW); mscMemoLogU32(l, row);
}
static inline void mscMemoLogBdv(MscMemoLog *l, const uint32_t *w, uint64_t bound, int uav, int src) {
  if (!mscMemoLogRoom(l, 10u + (w ? 16u : 0u))) return;
  mscMemoLogU8(l, MSC_OP_BDV);
  mscMemoLogU8(l, (uint8_t)((w ? 1u : 0u) | (uav ? 2u : 0u) | (((uint32_t)src & 3u) << 2)));
  mscMemoLogU64(l, bound);
  if (w) for (int i = 0; i < 4; i++) mscMemoLogU32(l, w[i]);
}
static inline void mscMemoLogBdc(MscMemoLog *l, uint32_t res, const uint32_t *w, uint64_t bound) {
  if (!mscMemoLogRoom(l, 14u + (w ? 16u : 0u))) return;
  mscMemoLogU8(l, MSC_OP_BDC); mscMemoLogU8(l, w ? 1u : 0u); mscMemoLogU32(l, res); mscMemoLogU64(l, bound);
  if (w) for (int i = 0; i < 4; i++) mscMemoLogU32(l, w[i]);
}
static inline void mscMemoLogBdt(MscMemoLog *l, uint32_t row, int uav, uint32_t want_ty) {
  if (!mscMemoLogRoom(l, 7u)) return;
  mscMemoLogU8(l, MSC_OP_BDT); mscMemoLogU8(l, uav ? 1u : 0u); mscMemoLogU8(l, (uint8_t)want_ty); mscMemoLogU32(l, row);
}
static inline void mscMemoLogSlw(MscMemoLog *l, uint32_t handle) {
  if (!mscMemoLogRoom(l, 5u)) return;
  mscMemoLogU8(l, MSC_OP_SLW); mscMemoLogU32(l, handle);
}
static inline void mscMemoLogSlv(MscMemoLog *l, const uint32_t *w, uint64_t bound) {
  if (!mscMemoLogRoom(l, 10u + (w ? 16u : 0u))) return;
  mscMemoLogU8(l, MSC_OP_SLV); mscMemoLogU8(l, w ? 1u : 0u); mscMemoLogU64(l, bound);
  if (w) for (int i = 0; i < 4; i++) mscMemoLogU32(l, w[i]);
}
static inline void mscMemoLogStat(MscMemoLog *l, uint32_t id, uint32_t delta) {
  if (!delta) return;
  if (!mscMemoLogRoom(l, 6u)) return;
  mscMemoLogU8(l, MSC_OP_STAT); mscMemoLogU8(l, (uint8_t)id); mscMemoLogU32(l, delta);
}
static inline void mscMemoLogUavRows(MscMemoLog *l, const uint32_t *rows, uint32_t n) {
  if (!n) return;
  if (n > (MSC_MEMO_MAX_LOG / 4u) || !mscMemoLogRoom(l, 5u + 4u * n)) { l->ovf = 1; return; }
  mscMemoLogU8(l, MSC_OP_UAVROWS); mscMemoLogU32(l, n);
  memcpy(l->p, rows, (size_t)n * 4u);
  l->p += (size_t)n * 4u;
}

// Decodes the op at *pp (advancing it). Returns 0 at the end or on a malformed stream.
static inline int mscMemoLogNext(const uint8_t **pp, const uint8_t *end, MscMemoOp *op) {
  const uint8_t *p = *pp;
  if (p >= end) return 0;
  memset(op, 0, sizeof *op);
  op->op = *p++;
#define MSC_MEMO_NEED(n) do { if ((size_t)(end - p) < (size_t)(n)) return 0; } while (0)
  switch (op->op) {
    case MSC_OP_ROW: case MSC_OP_SLW:
      MSC_MEMO_NEED(4); memcpy(&op->u32, p, 4); p += 4; break;
    case MSC_OP_BDV: {
      MSC_MEMO_NEED(9);
      const uint8_t f = *p++;
      op->has_w = f & 1u; op->a = (f >> 1) & 1u; op->b = (f >> 2) & 3u;
      memcpy(&op->u64, p, 8); p += 8;
      if (op->has_w) { MSC_MEMO_NEED(16); memcpy(op->w, p, 16); p += 16; }
      break;
    }
    case MSC_OP_BDC:
      MSC_MEMO_NEED(13); op->has_w = *p++; memcpy(&op->u32, p, 4); p += 4; memcpy(&op->u64, p, 8); p += 8;
      if (op->has_w) { MSC_MEMO_NEED(16); memcpy(op->w, p, 16); p += 16; }
      break;
    case MSC_OP_BDT:
      MSC_MEMO_NEED(6); op->a = *p++; op->b = *p++; memcpy(&op->u32, p, 4); p += 4; break;
    case MSC_OP_SLV:
      MSC_MEMO_NEED(9); op->has_w = *p++; memcpy(&op->u64, p, 8); p += 8;
      if (op->has_w) { MSC_MEMO_NEED(16); memcpy(op->w, p, 16); p += 16; }
      break;
    case MSC_OP_STAT:
      MSC_MEMO_NEED(5); op->a = *p++; memcpy(&op->u32, p, 4); p += 4; break;
    case MSC_OP_UAVROWS:
      MSC_MEMO_NEED(4); memcpy(&op->u32, p, 4); p += 4;
      MSC_MEMO_NEED((size_t)op->u32 * 4u); op->rows = p; p += (size_t)op->u32 * 4u; break;
    default:
      return 0;
  }
#undef MSC_MEMO_NEED
  *pp = p;
  return 1;
}

// A hit with re-resolved CBs: the op of one of them names what was resolved now.
static inline void mscMemoOpVol(MscMemoOp *op, const MscMemoVolOut *vo, uint32_t n) {
  if (op->op != MSC_OP_BDC) return;
  for (uint32_t v = 0; v < n; v++) {
    if (vo[v].res != op->u32) continue;
    op->u64 = vo[v].bytes;
    if (op->has_w) memcpy(op->w, vo[v].w, sizeof op->w);
  }
}
// VERIFY: is the log a, with the re-resolved CBs, the same work as the log b? Without any it must be the same bytes.
static inline int mscMemoLogSame(const uint8_t *a, uint32_t an, const uint8_t *b, uint32_t bn, const MscMemoVolOut *vo, uint32_t n) {
  if (!n) return an == bn && (!an || memcmp(a, b, an) == 0);
  const uint8_t *ae = a + an, *be = b + bn;
  MscMemoOp x, y;
  for (;;) {
    const int gx = a && mscMemoLogNext(&a, ae, &x), gy = b && mscMemoLogNext(&b, be, &y);
    if (gx != gy) return 0;
    if (!gx) return a == ae && b == be;
    mscMemoOpVol(&x, vo, n);
    if (x.op != y.op || x.a != y.a || x.b != y.b || x.has_w != y.has_w || x.u32 != y.u32 || x.u64 != y.u64 ||
        memcmp(x.w, y.w, sizeof x.w) != 0 || (x.rows && memcmp(x.rows, y.rows, (size_t)x.u32 * 4u) != 0)) return 0;
  }
}

// Statistics. Written by the exec thread only, read by a reporting thread. An add is a relaxed load and a relaxed store: race-free for
// the reader, but concurrent writers would lose increments.
typedef struct {
  _Atomic uint64_t lookups, hit_pure, hit_patch, miss[MSC_MEMO_MISS_N], byp[MSC_MEMO_BYP_N];
  _Atomic uint64_t stores, store_abort, evict, saved_slots;
  _Atomic uint64_t miss_ns, miss_n, hit_ns, hit_n, vcmp, vbad;
  _Atomic uint64_t byp_ns, byp_n;                       // sampled (1 in 1024) bypass binds
  _Atomic uint64_t ns3d;                                // every sampled bind's ns x 1024, once 3D frames run
  _Atomic uint64_t miss_cold, miss_evict, miss_xticket, fam[MSC_MEMO_FAM_N], fam_excl;   // miss_key split
  _Atomic uint64_t hit_kin, kin_none, kin_other, kin_abort;   // vol 3: reused / no kin / names something else / not resolvable
  _Atomic uint64_t hit_vol, vol_slots, vol_abort;       // CB re-resolve hits (subset of hit_patch) / slots / aborts
  _Atomic uint64_t lock_calls;                          // d->lock paths of fresh binds (type / fmt view, 1D mirrors)
} MscMemoStats;

static inline void mscMemoStatAdd(_Atomic uint64_t *f, uint64_t n) {
  atomic_store_explicit(f, atomic_load_explicit(f, memory_order_relaxed) + n, memory_order_relaxed);
}
static inline uint64_t mscMemoStatGet(const _Atomic uint64_t *f) {
  return atomic_load_explicit((_Atomic uint64_t *)f, memory_order_relaxed);
}

static inline int mscMemoParseMode(const char *s) {
  if (!s || !*s) return 1;
  const int v = atoi(s);
  return v == 0 ? 0 : v == 2 ? 2 : 1;
}
// The one-line [BIND_MEMO] report. Percentages are of lookups (every bind reaching the hook). vol: the engine passes 3. cpu_f: the 3D
// frames whose exec CPU time is measured (bind_ms_pf = ns3d / cpu_f).
static inline int mscMemoFormat(const MscMemoStats *s, int mode, int verify, int vol, uint64_t cpu_f, char *buf,
                                size_t cap) {
  const uint64_t lk = mscMemoStatGet(&s->lookups);
  const double den = lk ? (double)lk : 1.0;
  const uint64_t hp = mscMemoStatGet(&s->hit_pure), hq = mscMemoStatGet(&s->hit_patch);
  uint64_t mep = 0u, byp = 0u, fam = 0u;
  for (int i = MSC_MEMO_MISS_ROW; i < MSC_MEMO_MISS_N; i++) mep += mscMemoStatGet(&s->miss[i]);
  for (int i = 0; i < MSC_MEMO_BYP_N; i++) byp += mscMemoStatGet(&s->byp[i]);
  for (int i = 0; i < MSC_MEMO_FAM_N; i++) fam += mscMemoStatGet(&s->fam[i]);
  const uint64_t mn = mscMemoStatGet(&s->miss_n), hn = mscMemoStatGet(&s->hit_n), bn = mscMemoStatGet(&s->byp_n);
  char census[352];
  if (mscMemoDiagOn())
    snprintf(census, sizeof census, "cold=%llu evict=%llu xticket=%llu fam=%llu[cb=%llu buf=%llu view=%llu samp=%llu "
             "mixed=%llu excl=%llu]", (unsigned long long)mscMemoStatGet(&s->miss_cold),
             (unsigned long long)mscMemoStatGet(&s->miss_evict), (unsigned long long)mscMemoStatGet(&s->miss_xticket),
             (unsigned long long)fam, (unsigned long long)mscMemoStatGet(&s->fam[MSC_MEMO_FAM_CB]),
             (unsigned long long)mscMemoStatGet(&s->fam[MSC_MEMO_FAM_BUF]),
             (unsigned long long)mscMemoStatGet(&s->fam[MSC_MEMO_FAM_VIEW]),
             (unsigned long long)mscMemoStatGet(&s->fam[MSC_MEMO_FAM_SAMP]),
             (unsigned long long)mscMemoStatGet(&s->fam[MSC_MEMO_FAM_MIXED]),
             (unsigned long long)mscMemoStatGet(&s->fam_excl));
  else
    snprintf(census, sizeof census, "census=off");   // the split was not classified (every miss would read as cold)
  const double bind_ms_pf = cpu_f ? (double)mscMemoStatGet(&s->ns3d) * 1e-6 / (double)cpu_f : 0.0;
#define P(x) (100.0 * (double)(x) / den)
#define G(f) (unsigned long long)mscMemoStatGet(&s->f)
#define M(i) (unsigned long long)mscMemoStatGet(&s->miss[i])
#define B(i) (unsigned long long)mscMemoStatGet(&s->byp[i])
  char vbad[24] = "not-measured";   // nothing compared: no verdict, which is not the same as no fault
  if (G(vcmp)) snprintf(vbad, sizeof vbad, "%llu", G(vbad));
  return snprintf(buf, cap,
      "[BIND_MEMO] mode=%d verify=%d vol=%d lookups=%llu hit=%.1f%% pure=%.1f%% patch=%.1f%% hit_vol=%llu "
      "vol_slots=%llu vol_abort=%llu kin=%llu(none=%llu other=%llu abort=%llu) miss_key=%.1f%%(%s) "
      "miss_ep=%.1f%%(row=%llu samp=%llu nb=%llu win=%llu tbl=%llu ring=%llu use=%llu guard=%llu strict=%llu vol=%llu) "
      "byp=%.1f%%(facts=%llu diag=%llu rta=%llu 1d=%llu sink=%llu cap=%llu fail=%llu) stores=%llu store_abort=%llu "
      "evict=%llu saved_slots=%llu lock_calls=%llu ns/bind(miss=%llu hit=%llu byp=%llu) bind_ms_pf=%.3f vcmp=%llu "
      "vbad=%s",
      mode, verify, vol, (unsigned long long)lk, P(hp + hq), P(hp), P(hq), G(hit_vol), G(vol_slots), G(vol_abort),
      G(hit_kin), G(kin_none), G(kin_other), G(kin_abort),
      P(mscMemoStatGet(&s->miss[MSC_MEMO_MISS_KEY])), census,
      P(mep), M(MSC_MEMO_MISS_ROW), M(MSC_MEMO_MISS_SAMP), M(MSC_MEMO_MISS_NB), M(MSC_MEMO_MISS_WIN),
      M(MSC_MEMO_MISS_TBL), M(MSC_MEMO_MISS_RING), M(MSC_MEMO_MISS_USE), M(MSC_MEMO_MISS_GUARD),
      M(MSC_MEMO_MISS_STRICT), M(MSC_MEMO_MISS_VOL), P(byp), B(MSC_MEMO_BYP_FACTS), B(MSC_MEMO_BYP_DIAG),
      B(MSC_MEMO_BYP_RTA), B(MSC_MEMO_BYP_1D), B(MSC_MEMO_BYP_SINK), B(MSC_MEMO_BYP_CAP), B(MSC_MEMO_BYP_FAIL),
      G(stores), G(store_abort), G(evict), G(saved_slots), G(lock_calls),
      (unsigned long long)(mn ? mscMemoStatGet(&s->miss_ns) / mn : 0u),
      (unsigned long long)(hn ? mscMemoStatGet(&s->hit_ns) / hn : 0u),
      (unsigned long long)(bn ? mscMemoStatGet(&s->byp_ns) / bn : 0u), bind_ms_pf, G(vcmp), vbad);
#undef P
#undef G
#undef M
#undef B
}

#ifdef __cplusplus
}
#endif
#endif
