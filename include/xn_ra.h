// C ABI of the Rust part (src/core_rs/) that owns placed textures, the residency of their Metal twins, descriptor rows, and CPU/GPU page coherence.
// No callback is called under its lock.
#ifndef XNATIVE_XN_RA_H
#define XNATIVE_XN_RA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XnRa XnRa;

enum {
  XN_RA_OK                  =  0,
  XN_RA_ERR_NULL            = -1,
  XN_RA_ERR_INVALID_TEX     = -2,
  XN_RA_ERR_INVALID_VIEW    = -3,
  XN_RA_ERR_INVALID_ROW     = -4,
  XN_RA_ERR_RETIRING        = -5,
  XN_RA_ERR_ROW_FULL        = -6,
  XN_RA_ERR_NON_MONOTONIC   = -7,
  XN_RA_ERR_INVALID_PART    = -8,
  XN_RA_ERR_NOT_RESIDENT    = -9,
  XN_RA_ERR_METADATA_ACCESS = -10,
};

enum {
  XN_RA_FAULT_PROCEED       = 0,
  XN_RA_FAULT_WAIT_TICKET   = 1,
  XN_RA_FAULT_WAIT_READBACK = 2,
};

enum {
  XN_RA_PAGE_NONE = 0xFFFFFFFFu,
};

enum {
  XN_RA_MEM_RIGHT_NONE = 0,
  XN_RA_MEM_RIGHT_R    = 1,
  XN_RA_MEM_RIGHT_RW   = 3,
};

enum {
  XN_RA_FX_MATERIALIZE_TEX   = 1,
  XN_RA_FX_CREATE_MTL_VIEW   = 2,
  XN_RA_FX_COMMIT_RESIDENCY  = 3,
  XN_RA_FX_PUBLISH_ROW       = 4,
  XN_RA_FX_CLEAR_ROW         = 5,
  XN_RA_FX_TRY_DEMATERIALIZE = 6,
  XN_RA_FX_RETIRE_MTL_TEX    = 7,
  XN_RA_FX_RETIRE_MTL_VIEW   = 8,
  XN_RA_FX_CONVERT_TO_TWIN   = 9,
  XN_RA_FX_CONVERT_TO_TITLE  = 10,
  XN_RA_FX_MEM_MARK          = 11,
  XN_RA_FX_WAIT_TICKET       = 12,
  XN_RA_FX_WAIT_READBACK     = 13,
};

typedef struct XnRaPlacedKey {
  uint64_t va;
  uint64_t bytes;
  uint32_t width;
  uint32_t height;
  uint32_t format;
  uint32_t layout;
  uint32_t flags;
  uint16_t depth;
  uint16_t mips;
  uint8_t  dim;
  uint8_t  samples;
  uint8_t  has_stencil;
  uint8_t  _pad[5];
} XnRaPlacedKey;

typedef struct XnRaViewDesc {
  uint32_t format;
  uint32_t view_type;
  uint16_t base_level;
  uint16_t levels;
  uint16_t base_slice;
  uint16_t slices;
  uint8_t  is_stencil;
  uint8_t  _pad[3];
} XnRaViewDesc;

typedef struct XnRaEffect {
  uint32_t kind;
  uint32_t u32_a;
  uint64_t op_seq;
  uint64_t u64_a;
  uint64_t u64_b;
  uint64_t u64_c;
  uint32_t u32_b;
  uint32_t u32_c;
  uint32_t u32_d;
  uint32_t u32_e;
  uint32_t u32_f;
  uint16_t u16_a;
  uint16_t u16_b;
  uint16_t u16_c;
  uint16_t u16_d;
  uint8_t  u8_a;
  uint8_t  u8_b;
  uint8_t  _pad[2];
} XnRaEffect;

typedef struct XnRaOut {
  uint64_t          tex_id;
  uint64_t          view_id;
  uint64_t          wait_ticket;
  uint64_t          sync_seq;
  const XnRaEffect *effects;
  void             *overflow;
  uint32_t          row_id;
  uint32_t          row_gen;
  uint32_t          fault_outcome;
  uint32_t          count;
  uint32_t          n_effects;
  uint32_t          overflow_len;
} XnRaOut;

typedef struct XnRaStats {
  uint32_t live_surfaces;
  uint32_t resident_surfaces;
  uint32_t absent_surfaces;
  uint32_t pending_surfaces;
  uint32_t retiring_surfaces;
  uint32_t placed_entries;
  uint32_t live_rows;
  uint32_t _pad;
  uint64_t committed_ticket;
  uint64_t ended_ticket;
} XnRaStats;

typedef struct XnRaPtrList {
  const uint64_t *ptrs;
  void           *overflow;
  uint32_t        count;
  uint32_t        overflow_len;
  uint32_t        extra_a;
  uint32_t        extra_b;
} XnRaPtrList;

#ifndef __cplusplus
_Static_assert(sizeof(XnRaPlacedKey) == 48, "XnRaPlacedKey ABI mismatch");
_Static_assert(sizeof(XnRaViewDesc) == 20, "XnRaViewDesc ABI mismatch");
_Static_assert(sizeof(XnRaEffect) == 72, "XnRaEffect ABI mismatch");
_Static_assert(sizeof(XnRaOut) == 72, "XnRaOut ABI mismatch");
_Static_assert(sizeof(XnRaStats) == 48, "XnRaStats ABI mismatch");
_Static_assert(sizeof(XnRaPtrList) == 32, "XnRaPtrList ABI mismatch");
_Static_assert(offsetof(XnRaOut, n_effects) == 64, "XnRaOut.n_effects offset mismatch");
_Static_assert(offsetof(XnRaEffect, op_seq) == 8, "XnRaEffect.op_seq offset mismatch");
_Static_assert(offsetof(XnRaEffect, u64_a) == 16, "XnRaEffect.u64_a offset mismatch");
_Static_assert(offsetof(XnRaEffect, u8_a) == 68, "XnRaEffect.u8_a offset mismatch");
#endif

XnRa    *xn_ra_create(uint32_t view_rows);
void     xn_ra_destroy(XnRa *ra);
void     xn_ra_out_free(XnRaOut *out);
void     xn_ra_set_row_capacity(XnRa *ra, uint32_t view_rows);
void     xn_ra_reset_gfx_domain(XnRa *ra, uint32_t new_view_rows);

int32_t xn_ra_create_texture(XnRa *ra, const XnRaPlacedKey *key, uint8_t writable, uint8_t lazy,
                             uint8_t undefined_contents,
                             XnRaEffect *fx_buf, uint32_t fx_cap, XnRaOut *out);

int32_t xn_ra_bind_view_row(XnRa *ra, uint64_t tex_id, const XnRaViewDesc *view_desc,
                            uint8_t is_uav, uint32_t word1, uint32_t word3,
                            XnRaEffect *fx_buf, uint32_t fx_cap, XnRaOut *out);

// own != 0: another row of the view that `row` shows, always a new one (XN_RA_FX_PUBLISH_ROW), for one slot alone. 0: the view's shared
// row, bound again if it is gone. XN_RA_ERR_ROW_FULL: an eighth of the table is such rows, or only its last 64th is free. Read-only rows.
int32_t xn_ra_sibling_row(XnRa *ra, uint32_t row, uint32_t expected_gen, uint8_t own,
                          XnRaEffect *fx_buf, uint32_t fx_cap, XnRaOut *out);
uint32_t xn_ra_own_row_count(const XnRa *ra);          // those still being released included

int32_t xn_ra_pin_target(XnRa *ra, uint64_t tex_id);
int32_t xn_ra_unpin_target(XnRa *ra, uint64_t tex_id);

int32_t  xn_ra_drop_row(XnRa *ra, uint32_t row, uint32_t expected_gen,
                        XnRaEffect *fx_buf, uint32_t fx_cap, XnRaOut *out);
int32_t  xn_ra_exec_row_freed(XnRa *ra, uint32_t row, uint32_t generation);

int32_t xn_ra_release_texture(XnRa *ra, uint64_t tex_id,
                              XnRaEffect *fx_buf, uint32_t fx_cap, XnRaOut *out);

uint32_t xn_ra_uav_owner_tag(const XnRa *ra, uint32_t row);
// What a shader store through the row can write. 1: *out says it; 0: not known.
struct XnCohArea;
int32_t  xn_ra_uav_area(const XnRa *ra, uint32_t row, struct XnCohArea *out);
int32_t  xn_ra_row_is_live(const XnRa *ra, uint32_t row, uint32_t expected_gen, uint8_t *out_is_uav);
void     xn_ra_desc_census_begin(const XnRa *ra);
void     xn_ra_desc_census_end(const XnRa *ra);
void     xn_ra_touch_row(const XnRa *ra, uint32_t row, uint32_t expected_gen);
void     xn_ra_note_frame(const XnRa *ra, uint64_t frame);   // once a frame: what a touch is stamped with
uint64_t xn_ra_note_exact_census(XnRa *ra, uint64_t frame);
uint32_t xn_ra_live_row_count(const XnRa *ra);
int32_t  xn_ra_reclaim_stale_rows(XnRa *ra, uint64_t now_frame,
                                  uint32_t min_stale_frames, uint32_t min_missed_censuses,
                                  uint32_t max_drop, uint32_t allow_general,
                                  XnRaEffect *fx_buf, uint32_t fx_cap, XnRaOut *out,
                                  uint32_t *out_superseded, uint32_t *out_general);
// Drops slots' own rows (xn_ra_sibling_row) that no descriptor has named for so many exact censuses and frames.
int32_t  xn_ra_reclaim_own_rows(XnRa *ra, uint64_t now_frame, uint32_t min_stale_frames, uint32_t min_missed_censuses, uint32_t max_drop,
                                XnRaEffect *fx_buf, uint32_t fx_cap, XnRaOut *out, uint32_t *out_dropped);
int32_t  xn_ra_set_user_data(XnRa *ra, uint64_t tex_id, uint32_t user_tag, uint64_t user_ptr);

int32_t  xn_ra_placed_lookup_pin(XnRa *ra, const XnRaPlacedKey *key,
                                 uint64_t *out_tex_id, uint64_t *out_user_ptr);
int32_t  xn_ra_placed_register(XnRa *ra, const XnRaPlacedKey *key, uint64_t tex_id, uint64_t user_ptr,
                               uint64_t *out_winner_tex_id, uint64_t *out_winner_ptr);
uint64_t xn_ra_placed_unpin(XnRa *ra, uint64_t tex_id);
// The tag (xn_ra_set_user_data) of a surface whose texture the texture memory owner has: this bit | its id
// (xn_tm.h). xn_ra_placed_end ends them.
#define XN_RA_TAG_TEXMEM 0x80000000u
// The placed textures with this tag leave the cache, unless one of them is pinned or bound, still retires rows, or a command
// list that was open when this was first asked is not submitted yet. *consumer: 0 at the first call, then as it was left.
// Writes at most `cap` pointers, whose references the caller now has; returns how many. More than `cap` textures: 0, nothing changed.
uint32_t xn_ra_placed_end(XnRa *ra, uint32_t tag, uint64_t *consumer, uint64_t *out_ptrs, uint32_t cap);
void     xn_ra_ptr_list_free(XnRaPtrList *list);
int32_t  xn_ra_placed_evict_range(XnRa *ra, uint64_t va, uint64_t bytes,
                                  uint64_t *stack_buf, uint32_t stack_cap, XnRaPtrList *out);
// As evict_range, but only textures in no list that is still open or unsubmitted, whose pages are all unmapped.
int32_t  xn_ra_placed_evict_unmapped_range(XnRa *ra, uint64_t va, uint64_t bytes,
                                           uint64_t *stack_buf, uint32_t stack_cap, XnRaPtrList *out);
int32_t  xn_ra_placed_drain_all(XnRa *ra, uint64_t *stack_buf, uint32_t stack_cap, XnRaPtrList *out);

int32_t  xn_ra_stats(const XnRa *ra, XnRaStats *out);
int32_t  xn_ra_assert_invariants(const XnRa *ra);

// Texture twin coherence (inside the same XnRa and its lock).

enum {
  XN_COH_TOUCH_BY_HAND    = 0,
  XN_COH_TOUCH_META_FAULT = 1,
  XN_COH_TOUCH_WAIT_TURN  = 2,
  XN_COH_TOUCH_DONE       = 3,
  // 4 (WAIT_EAGER) and 6 (INLINE_DISARM) are no longer used.
  XN_COH_TOUCH_READBACK   = 5,
  XN_COH_TOUCH_SHARED_WAIT = 7,     // SharedLinear: wait for the items' producers (*out_ticket=1: + readers), shared_done, retry
};

enum {
  XN_COH_WHEN_SYNC = 0,
  XN_COH_WHEN_END  = 1,
  XN_COH_WHEN_MAP  = 2,
};

typedef struct XnCohLayout {
  uint64_t va;
  uint64_t bytes;
  uint64_t plane_at[2];
  uint64_t plane_bytes[2];
  uint64_t meta_at[2];
  uint64_t meta_bytes[2];
  uint32_t mode;
  uint32_t dim;
  uint32_t width;
  uint32_t height;
  uint32_t depth;
  uint32_t levels;
  uint32_t slices;
  uint32_t format;
  uint8_t  planes;
  uint8_t  nmeta;
  uint8_t  family;
  uint8_t  plane0_e;
  uint8_t  plane0_block;
  uint8_t  _pad[3];
} XnCohLayout;

typedef struct XnCohMark {
  uint32_t page;
  uint8_t  part;
  uint8_t  right;
  uint8_t  _pad[2];
} XnCohMark;

typedef struct XnCohChange {
  uint32_t stor_id;
  uint32_t slot_idx;
  uint32_t page;
  uint32_t handle;
  uint32_t stencil;
  uint8_t  parts;
  uint8_t  merges;
  uint8_t  _pad[2];
  uint64_t span_lo[4];
  uint64_t span_hi[4];
} XnCohChange;

typedef struct XnCohRange {
  uint32_t stor_id;
  uint32_t _pad;
  uint64_t lo;
  uint64_t hi;
} XnCohRange;

typedef struct XnCohGone {
  uint32_t handle;
  uint32_t stencil;
  uint64_t after_ticket;
} XnCohGone;

typedef struct XnCohTexLevel {
  uint64_t base, bytes;
  uint32_t pitch, tx, ty, w, h, d, row, in_tail;
  uint64_t tail_bytes;
} XnCohTexLevel;

typedef struct XnCohTexPlane {
  uint64_t at, slab, bytes;
  uint32_t eq, e, log2, bw, bh, bd, block, tail, levels, slabs;
  XnCohTexLevel level[15];
} XnCohTexPlane;

typedef struct XnCohTexAll {
  XnCohTexPlane plane[2];
  uint32_t planes, mode, d3, nmeta;
  uint64_t bytes, align, meta_at[2], meta_bytes[2];
} XnCohTexAll;

typedef struct XnCohConvertJob {
  uint32_t kernel;
  uint32_t texture;
  uint16_t level;
  uint16_t slice;
  uint16_t to_title;
  uint16_t src_kind;  // gpu_abi.h GpuConvertJob.src_kind (0 here)
  uint64_t va;
  uint64_t bytes;
  uint32_t param[8];
} XnCohConvertJob;

typedef struct XnCohTouchItem {
  uint32_t stor_id;
  uint32_t slot_idx;
  uint32_t page;
  uint8_t  has_merge;
  uint8_t  part_plus_one; // 0 = the caller's part argument; 1..4 = (part_plus_one - 1)
  uint8_t  _pad[2];
  uint64_t stor_va;
  uint64_t lo;
  uint64_t hi;
  uint64_t write_gen;
} XnCohTouchItem;

typedef struct XnCohOldItem {
  uint32_t stor_id;
  uint32_t slot_idx;
  uint32_t page;
  uint8_t  part;
  uint8_t  has_merge;
  uint8_t  _pad[2];
  uint64_t lo;
  uint64_t hi;
} XnCohOldItem;


enum {
  XN_COH_DEMAT_ROWLESS        = 1,
  XN_COH_DEMAT_ALLOW_WRITTEN  = 2,
  XN_COH_DEMAT_REQUIRE_IDLE   = 4,
  XN_COH_DEMAT_ALLOW_UAV_ROWS = 8,
};

typedef struct XnCohDematSweepCand {
  uint32_t stor_id;
  uint32_t handle;
  uint8_t  flags;
  uint8_t  _pad[3];
} XnCohDematSweepCand;

typedef struct XnCohCounts {
  uint64_t textures, parts_both, parts_cpu, parts_gpu, store_faults, load_faults, jobs_to_twin,
           jobs_to_title, bytes_to_twin, bytes_to_title, shared_host_pages, overlaps_other, unverified;
} XnCohCounts;

typedef struct XnCohBreakdown {
  uint64_t live_textures, removed_textures, writable_textures, est_gpu_bytes, removed_gpu_bytes;
  uint64_t ro_bytes, wr_bytes;
  uint64_t unmapped_slot_bytes;
  uint64_t zero_conv_ro_textures, zero_conv_ro_bytes;
  uint64_t full_unmap_ro_textures, full_unmap_ro_bytes;
  uint64_t overlap_va_slot_bytes, overlap_phys_slot_bytes;
  uint64_t part_unmap_ro_textures, part_unmap_ro_bytes, part_unmap_ro_unmap_bytes;
  uint64_t exact_ov_va_ro_bytes, exact_ov_phys_ro_bytes, exact_ov_phys_wr_bytes;
  uint64_t same_va_ro_older_bytes;
  uint64_t stale_wr_bytes, part_stale_wr_bytes, stale_ro_bytes;
  uint64_t gpu_lost_textures, gpu_lost_bytes;
} XnCohBreakdown;

// [MEM_TWIN_PHYS]: one live storage and its physical bytes (xn_coh_twin_phys_chunk). layout_bytes is the guest layout size, NOT Metal bytes: ask exec
// for those by `handle`.
typedef struct XnCohTwinPhys {
  uint32_t handle, stor_id;
  uint64_t layout_bytes;
  uint8_t  cls;      // XN_COH_TWIN_CLS_*
  uint8_t  reach;    // XN_COH_TWIN_REACH_*
  uint8_t  _pad[6];
} XnCohTwinPhys;
#ifndef __cplusplus
_Static_assert(sizeof(XnCohTwinPhys) == 24, "XnCohTwinPhys ABI mismatch");
_Static_assert(offsetof(XnCohTwinPhys, cls) == 16, "XnCohTwinPhys.cls offset mismatch");
#endif
enum { XN_COH_TWIN_PHYS_CHUNK_MAX = 4096 };   // most storages one call classifies
enum {   // first match wins; every class after WR is read-only
  XN_COH_TWIN_CLS_GPU_LOST = 0,
  XN_COH_TWIN_CLS_WR = 1,
  XN_COH_TWIN_CLS_FUNMAP = 2,       // no slot mapped
  XN_COH_TWIN_CLS_ZCONV = 3,        // no Both / Gpu part
  XN_COH_TWIN_CLS_SAMEVA_OLD = 4,   // a newer (announced_seq) storage, incompatible layout, has the same base VA
  XN_COH_TWIN_CLS_OV_PHYS = 5,      // shares exact physical bytes with another live storage
  XN_COH_TWIN_CLS_ACTIVE = 6,
  XN_COH_TWIN_CLS_COUNT = 7
};
enum {
  XN_COH_TWIN_REACH_L = 0,          // live, or not provably dead (untracked, pinned, releasing row)
  XN_COH_TWIN_REACH_D = 1,          // has rows, every one missed >= 2 exact descriptor-heap censuses
  XN_COH_TWIN_REACH_R = 2,          // tracked and rowless
  XN_COH_TWIN_REACH_COUNT = 3
};

typedef struct XnCohProbeInfo {
  int32_t  found;
  uint32_t _pad;
  uint64_t stor_va, bytes;
  uint32_t handle, writable, mode, width, height, format;
  uint32_t nslots, n_cpu, n_gpu, n_both, n_stale, _pad2;
} XnCohProbeInfo;

typedef struct XnCohMarkList      { XnCohMark      *items; uint32_t count; uint8_t heap_owned; uint8_t _pad[3]; } XnCohMarkList;
typedef struct XnCohChangeList    { XnCohChange    *items; uint32_t count; uint8_t heap_owned; uint8_t _pad[3]; } XnCohChangeList;
typedef struct XnCohRangeList     { XnCohRange     *items; uint32_t count; uint8_t heap_owned; uint8_t _pad[3]; } XnCohRangeList;
typedef struct XnCohGoneList      { XnCohGone      *items; uint32_t count; uint8_t heap_owned; uint8_t _pad[3]; } XnCohGoneList;
typedef struct XnCohTouchItemList { XnCohTouchItem *items; uint32_t count; uint8_t heap_owned; uint8_t _pad[3]; } XnCohTouchItemList;
typedef struct XnCohOldItemList   { XnCohOldItem   *items; uint32_t count; uint8_t heap_owned; uint8_t _pad[3]; } XnCohOldItemList;
typedef struct XnCohU32List       { uint32_t       *items; uint32_t count; uint8_t heap_owned; uint8_t _pad[3]; } XnCohU32List;
typedef struct XnCohDematSweepCandList { XnCohDematSweepCand *items; uint32_t count; uint8_t heap_owned; uint8_t _pad[3]; } XnCohDematSweepCandList;
typedef struct XnCohJobList            { XnCohConvertJob     *items; uint32_t count; uint8_t heap_owned; uint8_t _pad[3]; } XnCohJobList;

void xn_coh_marks_free(XnCohMarkList *list);
void xn_coh_changes_free(XnCohChangeList *list);
void xn_coh_ranges_free(XnCohRangeList *list);
void xn_coh_gone_free(XnCohGoneList *list);
void xn_coh_touch_items_free(XnCohTouchItemList *list);
void xn_coh_old_items_free(XnCohOldItemList *list);
void xn_coh_u32_list_free(XnCohU32List *list);
void xn_coh_demat_sweep_cands_free(XnCohDematSweepCandList *list);
void xn_coh_jobs_free(XnCohJobList *list);

void     xn_coh_set_explicit_write(XnRa *ra, uint8_t enable);
// The convert jobs of one twin over the guest range [lo_va, hi_va), clipped to the twin.
// What a GPU write covers: the levels in `levels` (a bit each) of slices [slice, slice + slices). levels 0: all levels, slices 0: all.
typedef struct XnCohArea { uint32_t levels, slice, slices; } XnCohArea;
typedef struct XnCohWrote { uint32_t tex; XnCohArea area; } XnCohWrote;
void     xn_coh_tex_jobs_range(XnRa *ra, uint32_t tex_id, const XnCohArea *areas, uint32_t nareas /* 0: the whole texture */, uint64_t lo_va, uint64_t hi_va, uint8_t to_title,
                               XnCohConvertJob *buf, uint32_t cap, XnCohJobList *out);
int32_t  xn_coh_has_sync_work(const XnRa *ra);
int32_t  xn_coh_is_page_covered(const XnRa *ra, uint32_t page);
int32_t  xn_coh_has_va_slots(const XnRa *ra, uint64_t va, uint32_t npages);
void     xn_coh_emit_jobs_batch(XnRa *ra, const XnCohRange *ranges, uint32_t n_ranges, uint8_t to_title,
                                XnCohConvertJob *buf, uint32_t cap, XnCohJobList *out);
void     xn_coh_diff_merge_jobs(XnRa *ra, uint32_t stor_id, uint32_t slot_idx, uint8_t part,
                                const uint8_t *page_part_bytes, uint8_t drop_merge_after,
                                XnCohConvertJob *buf, uint32_t cap, XnCohJobList *out);
void     xn_coh_touch_readback_jobs(XnRa *ra, uint8_t part, const uint8_t *part_bytes,
                                    const XnCohTouchItem *items, uint32_t count, uint8_t edit,
                                    XnCohConvertJob *buf, uint32_t cap, XnCohJobList *out);

uint32_t xn_coh_sync_begin(XnRa *ra, XnCohChange *ch_buf, uint32_t ch_cap, XnCohChangeList *out_ch,
                           XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk);
uint32_t xn_coh_sync_one_mips(XnRa *ra, uint32_t tex_id, uint32_t mip_mask,
                              XnCohChange *ch_buf, uint32_t ch_cap, XnCohChangeList *out_ch,
                              XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk);
void     xn_coh_confirm_marks(XnRa *ra, XnCohChange *changes_in, uint32_t n_changes, uint32_t from_idx,
                              uint8_t when, uint32_t stamp,
                              XnCohChange *new_ch_buf, uint32_t new_ch_cap, XnCohChangeList *out_new_ch,
                              XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk);
void     xn_coh_handed_done(XnRa *ra);
int32_t  xn_coh_ended_check(XnRa *ra, uint64_t ticket, uint8_t has_rest);

void     xn_coh_take_ready_gone(XnRa *ra, XnCohGone *buf, uint32_t cap, XnCohGoneList *out);
void     xn_coh_reap_dead(XnRa *ra);

int32_t  xn_coh_touch_begin_ex(XnRa *ra, uint32_t page, uint8_t part, uint8_t is_write, uint8_t first_iter,
                               uint8_t by_hand_skip, uint64_t fva, uint32_t fbytes, uint8_t allow_by_hand,
                               uint8_t has_wait_ticket, uint8_t coalesce, const uint8_t *page_bytes,
                               uint64_t *out_ticket, uint8_t *out_has_dead, uint8_t *out_grant_mask,
                               XnCohTouchItem *item_buf, uint32_t item_cap, XnCohTouchItemList *out_items,
                               uint8_t outside_data);   // 1: another owner has a texture on this part (tex.h: texSetOutside)
void     xn_coh_touch_readback_done(XnRa *ra, uint8_t part, uint64_t ticket, const XnCohTouchItem *items, uint32_t count);

int32_t  xn_coh_current_begin(XnRa *ra, uint32_t stor_id, uint8_t undefined,
                              XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk,
                              XnCohOldItem *old_buf, uint32_t old_cap, XnCohOldItemList *out_olds);
void     xn_coh_current_finish(XnRa *ra, uint32_t stor_id, uint8_t start_state,
                               const XnCohOldItem *olds, uint32_t n_olds,
                               XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk,
                               uint8_t *out_has_dead);
void     xn_coh_unpin_stor(XnRa *ra, uint32_t stor_id);

uint32_t xn_coh_join(XnRa *ra, const XnCohLayout *layout, uint8_t writable,
                     uint32_t *out_tex_id, uint32_t *out_stor_id, uint32_t *out_handle,
                     uint32_t *out_stencil, uint8_t *out_stale);
// shared_linear=1 makes a FRESH storage SharedLinear (zero-copy: no import/export jobs).
uint32_t xn_coh_add_ex(XnRa *ra, const XnCohLayout *layout, const XnCohTexAll *tex_all,
                       uint32_t exec_handle, uint32_t exec_stencil,
                       uint8_t writable, const uint32_t *slot_pages, uint32_t nslots, uint8_t shared_linear,
                       uint32_t *out_tex_id, uint32_t *out_stor_id, uint8_t *out_fresh);
// SharedLinear (coh_ffi.rs): right before waiting for a SHARED_WAIT's items, after swapping the flipped storages: arm the retirement of their old
// shared readers (flipped items whose exec swap is done now).
void xn_coh_sl_wait_begin(XnRa *ra, uint8_t part, const XnCohTouchItem *items, uint32_t count);
uint32_t xn_coh_touch_shared_done(XnRa *ra, uint8_t part, const XnCohTouchItem *items, uint32_t count,
                                  uint8_t readers, uint8_t ok);
int32_t  xn_coh_is_shared_linear(const XnRa *ra, uint32_t tex_id);
int32_t  xn_coh_stor_is_shared_linear(const XnRa *ra, uint32_t stor_id);
uint32_t xn_coh_stor_handle(const XnRa *ra, uint32_t stor_id);
uint64_t xn_coh_stor_va(const XnRa *ra, uint32_t stor_id);
// 1 = an exact completed writer mark of a SharedLinear tex handled (no job); 0 = not SharedLinear. In fault-gated mode (XNATIVE_SL_DIRECT_READ=0)
// `out_mk` = the marks settling its Gpu parts back to Both (memMark them under the tex lock); out_mk may be NULL only when direct reads are on.
int32_t  xn_coh_gpu_wrote_done_sl(XnRa *ra, uint32_t tex_id, uint64_t epoch, uint8_t failed,
                                  XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk);
// Marks revoking MEM_R from the Gpu parts of SharedLinear storages flipped to PrivateTwin while direct reads were on. Apply under the tex lock BEFORE
// swapping any flipped storage's exec texture. Returns how many storages.
uint32_t xn_coh_sl_take_revokes(XnRa *ra, XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk);
// XNATIVE_SL_KEEP_ON_WRITE: 0 = a CPU store into a GPU-visible SharedLinear storage's own bytes flips it to PrivateTwin at once; N = it waits for the
// in-flight readers and stays SharedLinear until the Nth separate time that a CPU write follows a GPU use. Returns the threshold in effect.
uint32_t xn_coh_set_sl_keep_on_write(XnRa *ra, uint32_t n);
// STALE_STORE (coherence.rs: owe): a store by hand into an outdated texture that shares bytes with a newer one does not wait for
// the GPU; the next sync uploads the stored bytes. Counters in order: stores that did not wait, ranges uploaded, parts uploaded whole; then
// stores that waited: not by hand, metadata, twin's bytes, up-to-date alias, outdated alias, SharedLinear's own bytes, other.
enum { XN_COH_STALE_NSTATS = 10, XN_COH_STORE_WHO = 9 };
uint32_t xn_coh_stale_stats(const XnRa *ra, uint64_t *out, uint32_t cap);
void     xn_coh_store_who(const XnRa *ra, uint32_t page, uint8_t part, uint64_t lo, uint64_t hi, uint64_t out[XN_COH_STORE_WHO]);
uint32_t xn_coh_sl_take_detached(XnRa *ra, uint32_t *out_sid, uint32_t *out_handle, uint32_t cap);
void     xn_coh_sl_detach_done(XnRa *ra, uint32_t stor_id, uint8_t swapped);
uint32_t xn_coh_sl_flip_handle(XnRa *ra, uint32_t handle);
uint32_t xn_coh_sl_detach_done_handle(XnRa *ra, uint32_t handle, uint8_t swapped);
enum {
  XN_COH_SL_STORS = 0, XN_COH_SL_UPLOADS_SKIPPED = 1, XN_COH_SL_EXPORTS_SKIPPED = 2, XN_COH_SL_WAIT_READ = 3,
  XN_COH_SL_WAIT_WRITE = 4, XN_COH_SL_WG_RETRY = 5, XN_COH_SL_DONE_MARKS = 6, XN_COH_SL_PENDING_MARKS = 7,
  XN_COH_SL_RAW_KEEP = 8, XN_COH_SL_TO_PRIVATE = 9, XN_COH_SL_OLDS_SKIPPED = 10, XN_COH_SL_FAILED = 11,
  // CPU-written SL -> PrivateTwin flips; by-hand reads that left a Gpu PrivateTwin neighbour unexported; by-hand stores beside SL bytes (no grant, no
  // wait, no flip).
  XN_COH_SL_CPU_WRITE_TO_PRIVATE = 12, XN_COH_SL_NBR_PT_READ_SKIPPED = 13, XN_COH_SL_NBR_WRITE_BYHAND = 14,
  // Fault-gated completed-writer settles (Gpu -> Both); Gpu marks left readable (direct reads); MEM_R revokes of flipped SL storages' Gpu parts.
  XN_COH_SL_DONE_SETTLED = 15, XN_COH_SL_DIRECT_MARKS = 16, XN_COH_SL_FLIP_REVOKES = 17,
  // Own-bytes CPU stores that waited for the readers and kept the storage SharedLinear (XNATIVE_SL_KEEP_ON_WRITE).
  XN_COH_SL_CPU_WRITE_KEPT = 18,
  // By-hand CPU stores that transitioned overlapping holders and left disjoint Gpu PrivateTwin neighbours protected and unexported.
  XN_COH_SL_NBR_PT_WRITE_SKIPPED = 19,
  XN_COH_SL_NSTATS = 20,
};
// PrivateTwin exports (xn_coh_pt_stats): pre_pt_cpu_mark = a GPU write mark on a Cpu PrivateTwin part (merged: its CPU diff kept as a pending merge,
// the part goes Gpu and the next sync uploads the diff; nosnap: no snapshot, stays Cpu); pre_pt_remap = a remap of a page holding Gpu PrivateTwin
// parts (exported to the old page / lost on a removed storage); synced = pending merges uploaded by a sync.
enum { XN_COH_PT_CPU_MARK_MERGED = 0, XN_COH_PT_CPU_MARK_NOSNAP = 1, XN_COH_PT_REMAP_EXPORTS = 2,
       XN_COH_PT_REMAP_LOST = 3, XN_COH_PT_CPU_MARK_SYNCED = 4, XN_COH_PT_NSTATS = 5 };
uint32_t xn_coh_pt_stats(const XnRa *ra, uint64_t *out, uint32_t cap);
uint64_t xn_coh_hunt(uint32_t kind, uint64_t *last);   // [HUNT] (xn_hunt.h) counters of the coherence by kind, 0 or 1; how often, and where the last time
// Before the page at `va` is remapped to `page_raw` (XN_COH_PAGE_NONE: unmapped), the export items of every PrivateTwin Gpu part on it (item.page =
// the OLD page). Encode them (xn_coh_touch_readback_jobs) in a ticket committed before the page edit, then apply the remap. Returns the item count.
uint32_t xn_coh_remap_export_items(XnRa *ra, uint64_t va, uint32_t page_raw,
                                   XnCohTouchItem *item_buf, uint32_t item_cap, XnCohTouchItemList *out_items);
uint32_t xn_coh_sl_note_failed(XnRa *ra, uint64_t lo);   // failed ticket -> SL storages flagged
uint32_t xn_coh_sl_stats(const XnRa *ra, uint64_t *out, uint32_t cap);
uint32_t xn_coh_revive_prepare(XnRa *ra, uint32_t tex_id);
uint32_t xn_coh_activate_prepare(XnRa *ra, uint32_t tex_id, uint8_t *out_writable);
void     xn_coh_remove(XnRa *ra, uint32_t tex_id, uint64_t after_ticket,
                       XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk,
                       XnCohGone *out_gone, uint8_t *out_has_dead);
void     xn_coh_retire(XnRa *ra, uint64_t va, uint64_t bytes,
                       XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk,
                       uint8_t *out_has_dead);
// A raw write over [lo_off, hi_off) of a page, stamping every overlapping storage's scoped-readback epoch (the exec arrival counter read AFTER the
// raw writer was put; 0 = unknown, poisons the storage's scoped readback).
uint32_t xn_coh_invalidate_raw_page_ep(XnRa *ra, uint32_t page, uint32_t lo_off, uint32_t hi_off, uint64_t epoch);
uint32_t xn_coh_raw_tidy(XnRa *ra, uint64_t now, uint64_t passed);
uint32_t xn_coh_raw_wrote_page(XnRa *ra, uint32_t page, uint32_t lo_off, uint32_t hi_off, uint64_t epoch, uint64_t at, const XnCohWrote *later, uint32_t nlater);
// What a producer-scoped readback of touch items may assume (Coherence::readback_scope). XN_COH_RB_ALIAS: a byte-overlapping co-page storage is
// GPU-dirty with no epoch (all-HW fallback). XN_COH_RB_ALIAS_VA: a byte-overlapping co-page storage is reached through another guest VA page (wait on
// every in-flight convert). Co-page storages with disjoint bytes set neither.
enum { XN_COH_RB_UNKNOWN = 1u, XN_COH_RB_ALIAS = 2u, XN_COH_RB_ALIAS_VA = 8u };
typedef struct XnCohRbScope {
  uint64_t epoch;      // every tracked GPU write to the items' storages is in an exec item with arrival <= epoch
  uint32_t flags;      // XN_COH_RB_*
  uint32_t wg_changed; // items whose storage write generation moved since touch_begin
} XnCohRbScope;
void xn_coh_readback_scope(const XnRa *ra, const XnCohTouchItem *items, uint32_t count, XnCohRbScope *out);
typedef struct XnCohRawCommitItem {
  uint32_t stor_id;
  uint32_t slot_idx;
  uint32_t page;
  uint8_t  part;
  uint8_t  _pad[3];
  uint64_t write_gen;
} XnCohRawCommitItem;
_Static_assert(sizeof(XnCohRawCommitItem) == 24, "XnCohRawCommitItem layout must match CohRawCommitItem");
uint32_t xn_coh_gpu_newer_in_page(const XnRa *ra, uint32_t page, uint32_t lo_off, uint32_t hi_off);   // its stor_id, 0 for none
// Write-backs of texture bytes that nobody drew (coherence.rs UNDRAWN_*), by kind: 0 to 2 no longer happen (seen at a CPU store,
// at a GPU command that reads by address, at one in the batch that draws), 3 do (the texture was only created or activated). The call
// turns counting on; `frame` is what later ones are named with.
enum { XN_COH_UNDRAWN_KINDS = 4, XN_COH_UNDRAWN_NAMED = 16 };
typedef struct XnCohUndrawn {
  uint64_t n[XN_COH_UNDRAWN_KINDS], bytes[XN_COH_UNDRAWN_KINDS];
  struct { uint64_t va, bytes, frame; uint32_t kind, handle, levels, format, width, height; } named[XN_COH_UNDRAWN_NAMED];
  uint32_t nnamed, _pad;
  uint64_t frame;
} XnCohUndrawn;
void     xn_coh_undrawn_frame(XnRa *ra, uint64_t frame, XnCohUndrawn *out);
// The uploads of these bytes into the textures there that can be drawn, for behind a command that writes them by address (see
// texRawUploads). The full count; at most `max_jobs` are written.
uint32_t xn_coh_raw_upload_page(const XnRa *ra, uint32_t page, uint32_t lo_off, uint32_t hi_off, int how, const XnCohWrote *drawn, uint32_t ndrawn, XnCohConvertJob *out_jobs, uint32_t max_jobs);
uint32_t xn_coh_export_gpu_raw_page(const XnRa *ra, uint32_t page, uint32_t lo_off, uint32_t hi_off,
                                    XnCohConvertJob *out_jobs, uint32_t max_jobs);
uint32_t xn_coh_snapshot_gpu_raw_page(const XnRa *ra, uint32_t page, uint32_t lo_off, uint32_t hi_off,
                                      XnCohRawCommitItem *out_items, uint32_t max_items);
uint32_t xn_coh_commit_gpu_raw_items(XnRa *ra, const XnCohRawCommitItem *items, uint32_t nitems,
                                     XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk);
uint32_t xn_coh_commit_gpu_raw_page(XnRa *ra, uint32_t page, uint32_t lo_off, uint32_t hi_off,
                                    XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk);
void     xn_coh_record_raw_export_jobs(XnRa *ra, uint64_t count, uint64_t bytes);
// A GPU write of tex_id (tag 1: at submit; 3: at ticket end) with the exec arrival epoch read AFTER the writing item was put (0 = unknown): `out_mk`
// = the protection marks (memMark them under the tex lock); *out_scope (may be NULL) = the storage's producer scope after the mark. No write-back
// jobs. Only what `areas` covers is marked (nareas 0: the whole texture).
void     xn_coh_gpu_wrote_ep(XnRa *ra, uint32_t tex_id, const XnCohArea *areas, uint32_t nareas, uint8_t tag, uint64_t epoch,
                             XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk, XnCohRbScope *out_scope);
// The same, reported by a ticket that has ended. Parts that a later ticket has brought home since keep their state; 0 = all of them.
uint8_t  xn_coh_gpu_wrote_ended(XnRa *ra, uint32_t tex_id, const XnCohArea *areas, uint32_t nareas, uint8_t tag, uint64_t epoch, uint64_t ticket,
                                XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk);
void     xn_coh_home_by(XnRa *ra, uint64_t ticket, const XnCohOldItem *olds, uint32_t n);   // `ticket` wrote these parts back

// XNATIVE_RB_DIAG: one storage's readback-relevant state (coh_diag.rs StorDiag, same layout). Returns 1, or 0 for an unknown / freed stor_id.
typedef struct XnCohStorDiag {
  uint64_t va, bytes, write_gen, rb_epoch;
  uint32_t format, dim, width, height, depth, levels, slices, mode, handle, n_cpu, n_stale, n_gpu, n_both, mapped_slots,
           nslots, shared_page_slots;
  uint8_t  removed, rb_poison, rep /* 0 PrivateTwin, 1 SharedLinear */, sl_was, _pad[4];
} XnCohStorDiag;
_Static_assert(sizeof(XnCohStorDiag) == 104, "XnCohStorDiag layout must match coh_diag.rs StorDiag");
int32_t  xn_coh_stor_diag(const XnRa *ra, uint32_t stor_id, XnCohStorDiag *out);
// out[0..6]: Both merges, level promotions, widened-batch jobs, widened batches' range bytes before / after widening, gap-cap refusals; out[6..9]:
// re-adds of recently removed layouts (count, bytes, read-only count).
enum { XN_COH_CONV_NSTATS = 9 };
uint32_t xn_coh_conv_stats(const XnRa *ra, uint64_t *out, uint32_t cap);
// Upload jobs of `ranges` after widening read-only storages' ranges across mapped Both parts (XN_COH_WIDEN_BOTH) and to whole levels covered >= 50%
// (XN_COH_WIDEN_LEVEL). flags 0 = emit_jobs_batch.
enum { XN_COH_WIDEN_BOTH = 1, XN_COH_WIDEN_LEVEL = 2 };
void     xn_coh_emit_jobs_batch_widen(XnRa *ra, const XnCohRange *ranges, uint32_t n_ranges, uint32_t flags,
                                      XnCohConvertJob *buf, uint32_t cap, XnCohJobList *out);
// Grow remaining partial non-tail ranges of read-only storages to exact BC pieces (16 KiB; mode 31: 64 / 128 KiB), whole layout blocks of one row or
// the whole block rows of a range spanning rows when the added bytes are mapped Both (<= 64 KiB added per range).
enum { XN_COH_WIDEN_BLOCK = 4 };
// Exact BC import pieces (tex_jobs.rs bc_exact_pieces; 64 KiB families: 16 / 32 KiB pieces, mode 31's 512 KiB blocks: 64 / 128 / 256 KiB pieces). An
// exact piece has whole = 1 and XN_CONV_P5_LBLOCK in param[5]: its sparse residency is the uncropped job's (exec_upload.h execUploadSparseRect).
enum { XN_CONV_P5_LBLOCK = 32 };
// A partial job spanning block rows (not whole rows) is emitted as exact pieces (tex_jobs.rs bc_mrow_pieces): the partial first row's tail, the whole
// middle rows (one full-width piece) and the partial last row's head, all whole | XN_CONV_P5_LBLOCK; the partial-row pieces also carry
// XN_CONV_P5_LROW, whose sparse rect execUploadSparseRect widens to the full block row (exec_upload.h EXEC_CONV_P5_LROW, also in the exec merge key).
// param[5] bits: 1 whole, 2 | 4 plane, 8 volume, 16 BC block, 32 LBLOCK, 64 LROW.
enum { XN_CONV_P5_LROW = 64 };
// xn_tex_emit_jobs `exact` bit: turns the multi-row pieces (XN_CONV_P5_LROW) off.
enum { XN_TEX_EMIT_NO_MROW = 2 };
// xn_coh_bc_exact_stats indices (the [BC_EXACT] line): exact 16 KiB / 32 KiB pieces, block-widened ranges and their
// added bytes, partial jobs replaced (preserves saved) and their rect bytes, scratch bytes saved, partial jobs still
// emitted with their guest and rect bytes, mode 27 partial jobs, exact pieces emitted, eligible-family refusals.
enum {
  XN_BCX_EXACT_16K = 0, XN_BCX_EXACT_32K, XN_BCX_BLOCK_WIDENED, XN_BCX_BLOCK_WIDEN_BYTES, XN_BCX_PRESERVE_SAVED_JOBS,
  XN_BCX_PRESERVE_SAVED_BYTES, XN_BCX_SCRATCH_SAVED_BYTES, XN_BCX_PARTIAL_STILL, XN_BCX_PARTIAL_GUEST_BYTES,
  XN_BCX_PARTIAL_RECT_BYTES, XN_BCX_MODE27_PARTIAL, XN_BCX_EXACT_PIECES, XN_BCX_REFUSED,
  // [BC_EXACT_MISS] (tex_jobs.rs BCX_MISS..): partial jobs by primary reason XN_BCM_* (count, rect bytes); the CONV_WIDEN_BLOCK per-range outcomes;
  // mode_other jobs by swizzle mode (count, rect bytes); partial jobs by source.
  XN_BCX_MISS = 13, XN_BCX_MISS_RECT = 23,
  XN_BCX_BW_RANGES = 33, XN_BCX_BW_NOT_OK, XN_BCX_BW_TAIL, XN_BCX_BW_ALREADY_WHOLE, XN_BCX_BW_NO_SHAPE, XN_BCX_BW_NOT_BOTH,
  XN_BCX_BW_OVER_BUDGET, XN_BCX_BW_OVERLAP,
  XN_BCX_MODE_CNT = 41, XN_BCX_MODE_RECT = 73, XN_BCX_MODE_BUCKETS = 32,
  XN_BCX_PARTIAL_VIA_BLOCK_WIDEN = 105, XN_BCX_PARTIAL_VIA_MERGE = 106,
  // Exact 64 / 128 / 256 KiB pieces (mode 31); partial jobs by layout block size class (256 B, 4 KiB, 64 KiB, 512 KiB, other: count, rect bytes, of
  // them spanning block rows); CONV_WIDEN_BLOCK widened ranges by snap taken.
  XN_BCX_EXACT_64K = 107, XN_BCX_EXACT_128K, XN_BCX_EXACT_256K,
  XN_BCX_L_CNT = 110, XN_BCX_L_RECT = 115, XN_BCX_L_MROW = 120, XN_BCX_L_CLASSES = 5,
  XN_BCX_BW_VIA_EXACT = 125, XN_BCX_BW_VIA_BLOCK, XN_BCX_BW_VIA_ROWS,
  // Multi-row partial jobs replaced by exact pieces, the pieces, their rect bytes (preserve saved), refusals.
  XN_BCX_MROW_JOBS = 128, XN_BCX_MROW_PIECES, XN_BCX_MROW_SAVED_BYTES, XN_BCX_MROW_REFUSED,
  // Small-mip multi-row splits skipped (<= 8 KiB/saved job); CONV_WIDEN_LEVEL promotions refused (> 256 KiB extra).
  XN_BCX_MROW_SMALL_SKIP = 132, XN_BCX_LEVEL_CAP_REFUSED = 133,
  XN_BCX_NSTATS = 136   // tex_jobs.rs BCX_NSTATS (both pinned to 136)
};
// tex_jobs.rs bc_miss_reason (mutually exclusive, in check order).
enum {
  XN_BCM_TAIL = 0, XN_BCM_NON_BC, XN_BCM_D3, XN_BCM_LINEAR, XN_BCM_LOG2_NE16, XN_BCM_MODE_OTHER, XN_BCM_TX_TY,
  XN_BCM_UNALIGNED, XN_BCM_MULTI_ROW, XN_BCM_OTHER, XN_BCM_N
};
uint8_t  xn_coh_stor_has_mapped_cpu(const XnRa *ra, uint32_t tex_id);
uint32_t xn_coh_bc_exact_stats(const XnRa *ra, uint64_t *out, uint32_t cap);
// Pure (tests): the jobs of stor-relative bytes [lo, hi) of a storage laid out as `all` (tex_layout.c TexAll ABI) at va;
// exact != 0 (uploads): the exact pieces, adding the XN_BCX_* counters to stats[0..nstats) (may be NULL).
void     xn_tex_emit_jobs(const XnCohTexAll *all, uint64_t va, uint32_t handle, uint32_t stencil, uint64_t lo, uint64_t hi,
                          uint8_t to_title, uint8_t exact, XnCohConvertJob *buf, uint32_t cap, XnCohJobList *out,
                          uint64_t *stats, uint32_t nstats);

// A fence over address ranges, against a deadlock between exec map_run -> texMapped -> wait_turn and current()/touch() -> slot.busy -> MAINT /
// execProducerWait.
typedef struct XnCohMapRange {
  uint64_t va;
  uint32_t pages;
  uint32_t _pad;
} XnCohMapRange;
int32_t  xn_coh_map_fence_acquire(XnRa *ra, uint64_t fence_id, const XnCohMapRange *ranges, uint32_t count);
int32_t  xn_coh_map_fence_release(XnRa *ra, uint64_t fence_id);
int32_t  xn_coh_map_fence_active(const XnRa *ra);

int32_t  xn_coh_mapped_va_is_busy(const XnRa *ra, uint64_t va);
void     xn_coh_mapped_apply_page(XnRa *ra, uint64_t va, uint32_t page_raw, uint8_t has_demat,
                                  XnCohChange *ch_buf, uint32_t ch_cap, XnCohChangeList *out_ch,
                                  XnCohMark *mk_buf, uint32_t mk_cap, XnCohMarkList *out_mk,
                                  uint32_t *dm_buf, uint32_t dm_cap, XnCohU32List *out_dm);
uint32_t xn_coh_demat_check_cand_ex(XnRa *ra, uint32_t stor_id, uint8_t *out_flags);
void     xn_coh_demat_sweep_cands(XnRa *ra, uint32_t grace_sweeps, XnCohDematSweepCand *buf, uint32_t cap, XnCohDematSweepCandList *out);
void     xn_coh_mark_dematerialized(XnRa *ra, uint32_t stor_id);
uint32_t xn_coh_tex_at(const XnRa *ra, uint64_t va);
void     xn_coh_counts(const XnRa *ra, XnCohCounts *out);
void     xn_coh_mem_stats(const XnRa *ra, XnCohBreakdown *out);
// [MEM_TWIN_PHYS]: classify the next live (not removed) storages from *cursor (start at 0) into out, at most min(cap, XN_COH_TWIN_PHYS_CHUNK_MAX);
// advances *cursor and returns the count, 0 = done. Holds coh -> gfx for this call only, so call exec between chunks with no coherence lock held; a
// storage added or recycled between two calls may be missed or seen twice.
uint32_t xn_coh_twin_phys_chunk(const XnRa *ra, uint32_t *cursor, XnCohTwinPhys *out, uint32_t cap);
int32_t  xn_coh_probe_va(const XnRa *ra, uint64_t va, XnCohProbeInfo *out);
void     xn_coh_all_live_tex_ids(const XnRa *ra, uint32_t *buf, uint32_t cap, XnCohU32List *out);
void     xn_coh_dead_ranges(const XnRa *ra, XnCohRange *buf, uint32_t cap, XnCohRangeList *out);
void     xn_coh_assert_invariants(const XnRa *ra);
// For include/xn_h.h (read-only): parts claimed to equal guest bytes (state Both, no sync job, not busy, not being marked) of the storage with exec
// `handle`; lo/hi are byte offsets in the storage (guest VA = stor_va + lo); seq is the slot's change counter (xn_coh_h_seq re-reads it: a moved
// value means the claim changed). Returns the count from `first` on.
typedef struct XnCohHPart { uint64_t stor_va, lo, hi, seq; uint32_t page, slot; uint8_t part, fmt, _pad[6]; } XnCohHPart;
uint32_t xn_coh_h_parts(const XnRa *ra, uint32_t handle, uint32_t first, XnCohHPart *buf, uint32_t cap, int32_t *found);
uint64_t xn_coh_h_seq(const XnRa *ra, uint32_t handle, uint32_t slot);
uint32_t xn_coh_h_handles(const XnRa *ra, uint32_t after, uint32_t *buf, uint32_t cap);
uint32_t xn_coh_h_describe(const XnRa *ra, uint32_t handle, uint32_t page, uint8_t *buf, uint32_t cap);
uint32_t xn_coh_h_jobs(const XnRa *ra, uint32_t handle, uint64_t lo_va, uint64_t hi_va, XnCohConvertJob *buf, uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif
