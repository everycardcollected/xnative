// C boundary of the Coherence engine inside `XnRa`.
// - No C callback runs with a lock held.
// - Lists that don't fit the caller's buffer are handed over as `Box<[T]>`.

use std::ptr;
use std::slice;
use std::sync::atomic::Ordering;

use crate::core::coh_diag::CohTwinPhys;
use crate::core::coherence::{
    CohBreakdown, CohChange, CohConvertJob, CohCounts, CohLayout, CohMark, CohOldItem,
    CohProbeInfo, CohRawCommitItem, CohTexAll, HPart, CohTwinInfo, CohTouchItem,
    CurrentBeginResult, DematKind, PartState, SettleWhen, StorId, TouchBeginResult, COVERED_PAGES,
};
use crate::core::tex_jobs::{CohArea, CohWrote};
use crate::ffi::XnRa;

pub type XnCohTexAll = CohTexAll;
pub type XnCohConvertJob = CohConvertJob;
pub type XnCohRawCommitItem = CohRawCommitItem;

pub const XN_COH_TOUCH_BY_HAND: i32 = 0;
pub const XN_COH_TOUCH_META_FAULT: i32 = 1;
pub const XN_COH_TOUCH_WAIT_TURN: i32 = 2;
pub const XN_COH_TOUCH_DONE: i32 = 3;
pub const XN_COH_TOUCH_READBACK: i32 = 5;
/// Wait for producers and, when `out_ticket` is 1, readers before retrying.
pub const XN_COH_TOUCH_SHARED_WAIT: i32 = 7;

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohLayout {
    pub va: u64,
    pub bytes: u64,
    pub plane_at: [u64; 2],
    pub plane_bytes: [u64; 2],
    pub meta_at: [u64; 2],
    pub meta_bytes: [u64; 2],
    pub mode: u32,
    pub dim: u32,
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub levels: u32,
    pub slices: u32,
    pub format: u32,
    pub planes: u8,
    pub nmeta: u8,
    pub family: u8,
    pub plane0_e: u8,
    pub plane0_block: u8,
    pub _pad: [u8; 3],
}

impl From<&XnCohLayout> for CohLayout {
    fn from(c: &XnCohLayout) -> Self {
        CohLayout {
            va: c.va,
            bytes: c.bytes,
            mode: c.mode,
            planes: c.planes,
            nmeta: c.nmeta,
            family: c.family,
            plane0_e: c.plane0_e,
            plane0_block: c.plane0_block,
            plane_at: c.plane_at,
            plane_bytes: c.plane_bytes,
            meta_at: c.meta_at,
            meta_bytes: c.meta_bytes,
            dim: c.dim,
            width: c.width,
            height: c.height,
            depth: c.depth,
            levels: c.levels,
            slices: c.slices,
            format: c.format,
        }
    }
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohMark {
    pub page: u32,
    pub part: u8,
    pub right: u8,
    pub _pad: [u8; 2],
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohChange {
    pub stor_id: u32,
    pub slot_idx: u32,
    pub page: u32,
    pub handle: u32,
    pub stencil: u32,
    pub parts: u8,
    pub merges: u8,
    pub _pad: [u8; 2],
    pub span_lo: [u64; 4],
    pub span_hi: [u64; 4],
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohRange {
    pub stor_id: u32,
    pub _pad: u32,
    pub lo: u64,
    pub hi: u64,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohGone {
    pub handle: u32,
    pub stencil: u32,
    pub after_ticket: u64,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohTouchItem {
    pub stor_id: u32,
    pub slot_idx: u32,
    pub page: u32,
    pub has_merge: u8,
    pub part_plus_one: u8,
    pub _pad: [u8; 2],
    pub stor_va: u64,
    pub lo: u64,
    pub hi: u64,
    pub write_gen: u64,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohOldItem {
    pub stor_id: u32,
    pub slot_idx: u32,
    pub page: u32,
    pub part: u8,
    pub has_merge: u8,
    pub _pad: [u8; 2],
    pub lo: u64,
    pub hi: u64,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohDematSweepCand {
    pub stor_id: u32,
    pub handle: u32,
    pub flags: u8,
    pub _pad: [u8; 3],
}

pub const XN_COH_DEMAT_ROWLESS: u8 = 1;
pub const XN_COH_DEMAT_ALLOW_WRITTEN: u8 = 2;
pub const XN_COH_DEMAT_REQUIRE_IDLE: u8 = 4;

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohCounts {
    pub textures: u64,
    pub parts_both: u64,
    pub parts_cpu: u64,
    pub parts_gpu: u64,
    pub store_faults: u64,
    pub load_faults: u64,
    pub jobs_to_twin: u64,
    pub jobs_to_title: u64,
    pub bytes_to_twin: u64,
    pub bytes_to_title: u64,
    pub shared_host_pages: u64,
    pub overlaps_other: u64,
    pub unverified: u64,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohBreakdown {
    pub live_textures: u64,
    pub removed_textures: u64,
    pub writable_textures: u64,
    pub est_gpu_bytes: u64,
    pub removed_gpu_bytes: u64,
    pub ro_bytes: u64,
    pub wr_bytes: u64,
    pub unmapped_slot_bytes: u64,
    pub zero_conv_ro_textures: u64,
    pub zero_conv_ro_bytes: u64,
    pub full_unmap_ro_textures: u64,
    pub full_unmap_ro_bytes: u64,
    pub overlap_va_slot_bytes: u64,
    pub overlap_phys_slot_bytes: u64,
    pub part_unmap_ro_textures: u64,
    pub part_unmap_ro_bytes: u64,
    pub part_unmap_ro_unmap_bytes: u64,
    pub exact_ov_va_ro_bytes: u64,
    pub exact_ov_phys_ro_bytes: u64,
    pub exact_ov_phys_wr_bytes: u64,
    pub same_va_ro_older_bytes: u64,
    pub stale_wr_bytes: u64,
    pub part_stale_wr_bytes: u64,
    pub stale_ro_bytes: u64,
    pub gpu_lost_textures: u64,
    pub gpu_lost_bytes: u64,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohProbeInfo {
    pub found: i32,
    pub _pad: u32,
    pub stor_va: u64,
    pub bytes: u64,
    pub handle: u32,
    pub writable: u32,
    pub mode: u32,
    pub width: u32,
    pub height: u32,
    pub format: u32,
    pub nslots: u32,
    pub n_cpu: u32,
    pub n_gpu: u32,
    pub n_both: u32,
    pub n_stale: u32,
    pub _pad2: u32,
}

/// `HPart` for C (XnCohHPart in include/xn_ra.h).
#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohHPart {
    pub stor_va: u64,
    pub lo: u64,
    pub hi: u64,
    pub seq: u64,
    pub page: u32,
    pub slot: u32,
    pub part: u8,
    pub fmt: u8,
    pub _pad: [u8; 6],
}

macro_rules! def_list {
    ($list_ty:ident, $item_ty:ty, $free_fn:ident) => {
        #[repr(C)]
        pub struct $list_ty {
            pub items: *mut $item_ty,
            pub count: u32,
            pub heap_owned: u8,
            pub _pad: [u8; 3],
        }

        impl $list_ty {
            /// `vec` in the caller's buffer, or on the heap if it does not fit.
            unsafe fn of(vec: Vec<$item_ty>, buf: *mut $item_ty, cap: u32) -> Self {
                let (items, count, heap_owned) = unsafe { write_vec(vec, buf, cap) };
                Self { items, count, heap_owned, _pad: [0; 3] }
            }
        }

        unsafe fn $free_fn(ptr: *mut $item_ty, count: u32, heap_owned: u8) {
            if heap_owned != 0 && !ptr.is_null() && count > 0 {
                let slice_ptr = ptr::slice_from_raw_parts_mut(ptr, count as usize);
                unsafe {
                    drop(Box::from_raw(slice_ptr));
                }
            }
        }
    };
}

def_list!(XnCohMarkList, XnCohMark, free_marks_inner);
def_list!(XnCohChangeList, XnCohChange, free_changes_inner);
def_list!(XnCohRangeList, XnCohRange, free_ranges_inner);
def_list!(XnCohGoneList, XnCohGone, free_gone_inner);
def_list!(XnCohTouchItemList, XnCohTouchItem, free_touch_items_inner);
def_list!(XnCohOldItemList, XnCohOldItem, free_old_items_inner);
def_list!(XnCohU32List, u32, free_u32s_inner);
def_list!(XnCohDematSweepCandList, XnCohDematSweepCand, free_demat_sweep_cands_inner);
def_list!(XnCohJobList, XnCohConvertJob, free_jobs_inner);

unsafe fn write_vec<T: Copy>(
    vec: Vec<T>,
    stack_buf: *mut T,
    stack_cap: u32,
) -> (*mut T, u32, u8) {
    let n = vec.len();
    if n == 0 {
        return (stack_buf, 0, 0);
    }
    if !stack_buf.is_null() && n <= stack_cap as usize {
        unsafe {
            ptr::copy_nonoverlapping(vec.as_ptr(), stack_buf, n);
        }
        (stack_buf, n as u32, 0)
    } else {
        let boxed: Box<[T]> = vec.into_boxed_slice();
        let len = boxed.len() as u32;
        let raw = Box::into_raw(boxed) as *mut T;
        (raw, len, 1)
    }
}

fn marks_to_c(v: Vec<CohMark>) -> Vec<XnCohMark> {
    v.into_iter()
        .map(|m| XnCohMark {
            page: m.page,
            part: m.part,
            right: m.right,
            _pad: [0; 2],
        })
        .collect()
}

fn changes_to_c(v: Vec<CohChange>) -> Vec<XnCohChange> {
    v.into_iter()
        .map(|c| XnCohChange {
            stor_id: c.stor_id.0,
            slot_idx: c.slot_idx,
            page: c.page,
            handle: c.handle,
            stencil: c.stencil,
            parts: c.parts,
            merges: c.merges,
            _pad: [0; 2],
            span_lo: c.span_lo,
            span_hi: c.span_hi,
        })
        .collect()
}

fn c_to_changes(slice_c: &[XnCohChange]) -> Vec<CohChange> {
    slice_c
        .iter()
        .map(|c| CohChange {
            stor_id: StorId(c.stor_id),
            slot_idx: c.slot_idx,
            page: c.page,
            handle: c.handle,
            stencil: c.stencil,
            parts: c.parts,
            merges: c.merges,
            span_lo: c.span_lo,
            span_hi: c.span_hi,
        })
        .collect()
}

fn when_from_u8(w: u8) -> SettleWhen {
    match w {
        0 => SettleWhen::Sync,
        _ => SettleWhen::Map,
    }
}

fn part_state_from_u8(s: u8) -> PartState {
    match s {
        1 => PartState::Both,
        2 => PartState::Cpu,
        3 => PartState::Gpu,
        4 => PartState::Stale,
        5 => PartState::Meta,
        _ => PartState::None,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_marks_free(list: *mut XnCohMarkList) {
    if list.is_null() {
        return;
    }
    unsafe {
        let l = &mut *list;
        free_marks_inner(l.items, l.count, l.heap_owned);
        l.items = ptr::null_mut();
        l.count = 0;
        l.heap_owned = 0;
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_changes_free(list: *mut XnCohChangeList) {
    if list.is_null() {
        return;
    }
    unsafe {
        let l = &mut *list;
        free_changes_inner(l.items, l.count, l.heap_owned);
        l.items = ptr::null_mut();
        l.count = 0;
        l.heap_owned = 0;
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_ranges_free(list: *mut XnCohRangeList) {
    if list.is_null() {
        return;
    }
    unsafe {
        let l = &mut *list;
        free_ranges_inner(l.items, l.count, l.heap_owned);
        l.items = ptr::null_mut();
        l.count = 0;
        l.heap_owned = 0;
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_gone_free(list: *mut XnCohGoneList) {
    if list.is_null() {
        return;
    }
    unsafe {
        let l = &mut *list;
        free_gone_inner(l.items, l.count, l.heap_owned);
        l.items = ptr::null_mut();
        l.count = 0;
        l.heap_owned = 0;
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_touch_items_free(list: *mut XnCohTouchItemList) {
    if list.is_null() {
        return;
    }
    unsafe {
        let l = &mut *list;
        free_touch_items_inner(l.items, l.count, l.heap_owned);
        l.items = ptr::null_mut();
        l.count = 0;
        l.heap_owned = 0;
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_old_items_free(list: *mut XnCohOldItemList) {
    if list.is_null() {
        return;
    }
    unsafe {
        let l = &mut *list;
        free_old_items_inner(l.items, l.count, l.heap_owned);
        l.items = ptr::null_mut();
        l.count = 0;
        l.heap_owned = 0;
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_u32_list_free(list: *mut XnCohU32List) {
    if list.is_null() {
        return;
    }
    unsafe {
        let l = &mut *list;
        free_u32s_inner(l.items, l.count, l.heap_owned);
        l.items = ptr::null_mut();
        l.count = 0;
        l.heap_owned = 0;
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_demat_sweep_cands_free(list: *mut XnCohDematSweepCandList) {
    if list.is_null() {
        return;
    }
    unsafe {
        let l = &mut *list;
        free_demat_sweep_cands_inner(l.items, l.count, l.heap_owned);
        l.items = ptr::null_mut();
        l.count = 0;
        l.heap_owned = 0;
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_jobs_free(list: *mut XnCohJobList) {
    if list.is_null() {
        return;
    }
    unsafe {
        let l = &mut *list;
        free_jobs_inner(l.items, l.count, l.heap_owned);
        l.items = ptr::null_mut();
        l.count = 0;
        l.heap_owned = 0;
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_set_explicit_write(ra: *mut XnRa, _enable: u8) {
    if ra.is_null() {
        return;
    }
    // Write tracking is always on, but device setup still takes this lock under the texture lock.
    drop(unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner()));
}

/// The `n` values at `at`; none if `at` is null.
unsafe fn slice_of<'a, T>(at: *const T, n: u32) -> &'a [T] {
    if at.is_null() || n == 0 { &[] } else { unsafe { slice::from_raw_parts(at, n as usize) } }
}

/// The texture's convert jobs for guest [lo_va, hi_va), clipped, of `areas` only (none: the whole texture).
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_tex_jobs_range(
    ra: *mut XnRa,
    tex_id: u32,
    areas: *const CohArea,
    nareas: u32,
    lo_va: u64,
    hi_va: u64,
    to_title: u8,
    buf: *mut XnCohConvertJob,
    cap: u32,
    out: *mut XnCohJobList,
) {
    if ra.is_null() || out.is_null() {
        return;
    }
    let jobs = {
        let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.jobs_range_area(tex_id, unsafe { slice_of(areas, nareas) }, lo_va, hi_va, to_title != 0)
    };
    unsafe {
        *out = XnCohJobList::of(jobs, buf, cap);
    }
}

/// 1 if `todo`, `merged` or `dead` is not empty. Takes no lock.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_has_sync_work(ra: *const XnRa) -> i32 {
    if ra.is_null() {
        return 0;
    }
    i32::from(unsafe { &*ra }.sync_dirty.load(Ordering::SeqCst) != 0)
}

/// 1 if a live texture slot lies on physical `page`, and always for pages >= COVERED_PAGES. Takes no lock.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_is_page_covered(ra: *const XnRa, page: u32) -> i32 {
    if ra.is_null() {
        return 0;
    }
    let idx = page as usize;
    if idx >= COVERED_PAGES {
        return 1;
    }
    let word = unsafe { &*ra }.covered_bits[idx >> 6].load(Ordering::Acquire);
    i32::from((word & (1u64 << (idx & 63))) != 0)
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_has_va_slots(ra: *const XnRa, va: u64, npages: u32) -> i32 {
    if ra.is_null() {
        return 0;
    }
    let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    i32::from(g.has_va_slots(va, npages))
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_emit_jobs_batch(
    ra: *mut XnRa,
    ranges: *const XnCohRange,
    n_ranges: u32,
    to_title: u8,
    buf: *mut XnCohConvertJob,
    cap: u32,
    out: *mut XnCohJobList,
) {
    if ra.is_null() || out.is_null() {
        return;
    }
    if ranges.is_null() || n_ranges == 0 {
        unsafe {
            *out = XnCohJobList { items: buf, count: 0, heap_owned: 0, _pad: [0; 3] };
        }
        return;
    }
    let slice_c = unsafe { slice::from_raw_parts(ranges, n_ranges as usize) };
    let rvec: Vec<(StorId, u64, u64)> = slice_c
        .iter()
        .map(|r| (StorId(r.stor_id), r.lo, r.hi))
        .collect();
    let jobs = {
        let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.emit_jobs_batch(&rvec, to_title != 0)
    };
    unsafe {
        *out = XnCohJobList::of(jobs, buf, cap);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_diff_merge_jobs(
    ra: *mut XnRa,
    stor_id: u32,
    slot_idx: u32,
    part: u8,
    page_part_bytes: *const u8,
    drop_merge_after: u8,
    buf: *mut XnCohConvertJob,
    cap: u32,
    out: *mut XnCohJobList,
) {
    if ra.is_null() || page_part_bytes.is_null() || out.is_null() || part >= 4 {
        if !out.is_null() {
            unsafe {
                *out = XnCohJobList { items: buf, count: 0, heap_owned: 0, _pad: [0; 3] };
            }
        }
        return;
    }
    let bytes: &[u8; 16384] = unsafe { &*(page_part_bytes as *const [u8; 16384]) };
    let jobs = {
        let r = unsafe { &*ra };
        let mut g = r.coh.lock().unwrap_or_else(|e| e.into_inner());
        // A CPU merge is uploaded with gaps closed only if the storage is tracked and has no live UAV row and no
        // releasing row. Render target, clear, copy and static writes are marked before they run, so their parts are
        // already `Gpu`. Only dynamic UAV writes are marked late, when their ticket ends, and each needs a UAV row that
        // stays until then. Without one, no unmarked GPU write can be in flight, and the gap bytes equal guest memory.
        // Lock order: coh, then gfx.
        let no_unmarked_writer = match g.merge_coalesce_tags(StorId(stor_id), slot_idx, part as usize) {
            Some(tids) => {
                let gfx = r.gfx.lock().unwrap_or_else(|e| e.into_inner());
                let tracked = gfx.is_tracked_rowless_for_tags(tids) || gfx.has_live_rows_pins_or_releasing_for_tags(tids);
                tracked && !gfx.has_live_uav_or_releasing_for_tags(tids)
            }
            None => false,
        };
        g.diff_merge_jobs_ex(
            StorId(stor_id),
            slot_idx,
            part as usize,
            bytes,
            drop_merge_after != 0,
            no_unmarked_writer,
        )
    };
    unsafe {
        *out = XnCohJobList::of(jobs, buf, cap);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_touch_readback_jobs(
    ra: *mut XnRa,
    part: u8,
    part_bytes: *const u8,
    items: *const XnCohTouchItem,
    count: u32,
    edit: u8,
    buf: *mut XnCohConvertJob,
    cap: u32,
    out: *mut XnCohJobList,
) {
    if ra.is_null() || out.is_null() || part >= 4 {
        if !out.is_null() {
            unsafe {
                *out = XnCohJobList { items: buf, count: 0, heap_owned: 0, _pad: [0; 3] };
            }
        }
        return;
    }
    let slice_c = unsafe { slice_of(items, count) };
    let pb: Option<&[u8; 16384]> = if part_bytes.is_null() {
        None
    } else {
        Some(unsafe { &*(part_bytes as *const [u8; 16384]) })
    };
    let tuples: Vec<(StorId, u32, usize, u64, u64, bool)> = slice_c
        .iter()
        .map(|it| (StorId(it.stor_id), it.slot_idx, it.part_or(part), it.lo, it.hi, it.has_merge != 0))
        .collect();
    let jobs = {
        let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.touch_readback_jobs(pb, &tuples, edit != 0)
    };
    unsafe {
        *out = XnCohJobList::of(jobs, buf, cap);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_sync_begin(
    ra: *mut XnRa,
    ch_buf: *mut XnCohChange,
    ch_cap: u32,
    out_ch: *mut XnCohChangeList,
    mk_buf: *mut XnCohMark,
    mk_cap: u32,
    out_mk: *mut XnCohMarkList,
) -> u32 {
    if ra.is_null() || out_ch.is_null() || out_mk.is_null() {
        return 0;
    }
    let mut changes = Vec::new();
    let mut marks = Vec::new();
    let stamp = {
        let r = unsafe { &*ra };
        let mut g = r.lock_coh();
        // Retired storages are filtered for rows at every sync; a plain `sync_begin` would revive them.
        if g.has_todo() || g.has_cpu_taken() {
            // Lock order: coh, then gfx.
            let gfx = r.gfx.lock().unwrap_or_else(|e| e.into_inner());
            g.sync_begin_with_filter(
                |tids| gfx.is_tracked_rowless_for_tags(tids),
                &mut changes,
                &mut marks,
            )
        } else {
            g.sync_begin(&mut changes, &mut marks)
        }
    };
    unsafe {
        *out_ch = XnCohChangeList::of(changes_to_c(changes), ch_buf, ch_cap);
        *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap);
    }
    stamp
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_sync_one_mips(
    ra: *mut XnRa,
    tex_id: u32,
    mip_mask: u32,
    ch_buf: *mut XnCohChange,
    ch_cap: u32,
    out_ch: *mut XnCohChangeList,
    mk_buf: *mut XnCohMark,
    mk_cap: u32,
    out_mk: *mut XnCohMarkList,
) -> u32 {
    if ra.is_null() || out_ch.is_null() || out_mk.is_null() || tex_id == 0 {
        return 0;
    }
    let mut changes = Vec::new();
    let mut marks = Vec::new();
    let stamp = {
        let mut g = unsafe { &*ra }.lock_coh();
        g.sync_one_mips(tex_id, mip_mask, &mut changes, &mut marks)
    };
    unsafe {
        *out_ch = XnCohChangeList::of(changes_to_c(changes), ch_buf, ch_cap);
        *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap);
    }
    stamp
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_confirm_marks(
    ra: *mut XnRa,
    changes_in: *mut XnCohChange,
    n_changes: u32,
    from_idx: u32,
    when: u8,
    stamp: u32,
    new_ch_buf: *mut XnCohChange,
    new_ch_cap: u32,
    out_new_ch: *mut XnCohChangeList,
    mk_buf: *mut XnCohMark,
    mk_cap: u32,
    out_mk: *mut XnCohMarkList,
) {
    if ra.is_null() || out_new_ch.is_null() || out_mk.is_null() {
        return;
    }
    let from = (from_idx as usize).min(n_changes as usize);
    let tail_slice = if changes_in.is_null() || from >= n_changes as usize {
        &[][..]
    } else {
        unsafe { slice::from_raw_parts(changes_in.add(from), (n_changes as usize) - from) }
    };
    let mut tail = c_to_changes(tail_slice);
    let orig_tail_len = tail.len();
    let mut marks = Vec::new();
    {
        let mut g = unsafe { &*ra }.lock_coh();
        g.confirm_marks(
            &mut tail,
            0,
            when_from_u8(when),
            stamp,
            &mut marks,
        );
    }
    // Write the new `merges` bits back into the caller's `changes_in[from..]`, only the ones that changed.
    if !changes_in.is_null() {
        for i in 0..orig_tail_len {
            unsafe {
                (*changes_in.add(from + i)).merges = tail[i].merges;
            }
        }
    }
    let appended = changes_to_c(tail.split_off(orig_tail_len));
    unsafe {
        *out_new_ch = XnCohChangeList::of(appended, new_ch_buf, new_ch_cap);
        *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_handed_done(ra: *mut XnRa) {
    if ra.is_null() {
        return;
    }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.handed_done();
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_ended_check(ra: *mut XnRa, ticket: u64) -> i32 {
    if ra.is_null() {
        return -1;
    }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    if g.ended_check(ticket).is_ok() { 0 } else { -1 }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_take_ready_gone(
    ra: *mut XnRa,
    buf: *mut XnCohGone,
    cap: u32,
    out: *mut XnCohGoneList,
) {
    if ra.is_null() || out.is_null() {
        return;
    }
    let v = {
        let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.take_ready_gone()
    };
    let cvec: Vec<XnCohGone> = v
        .into_iter()
        .map(|x| XnCohGone {
            handle: x.handle,
            stencil: x.stencil,
            after_ticket: x.after_ticket,
        })
        .collect();
    unsafe {
        *out = XnCohGoneList::of(cvec, buf, cap);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_reap_dead(ra: *mut XnRa) {
    if ra.is_null() {
        return;
    }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    let _ = g.reap_dead();
}

impl XnCohTouchItem {
    /// The item's own part, or `part` if it names none.
    fn part_or(&self, part: u8) -> usize {
        if (1..=4).contains(&self.part_plus_one) { (self.part_plus_one - 1) as usize } else { part as usize }
    }
}

fn touch_item_to_c(it: CohTouchItem) -> XnCohTouchItem {
    XnCohTouchItem {
        stor_id: it.stor_id.0,
        slot_idx: it.slot_idx,
        page: it.page,
        has_merge: u8::from(it.has_merge),
        part_plus_one: it.part.saturating_add(1),
        _pad: [0; 2],
        stor_va: it.stor_va,
        lo: it.lo,
        hi: it.hi,
        write_gen: it.write_gen,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_touch_begin_ex(
    ra: *mut XnRa,
    page: u32,
    part: u8,
    is_write: u8,
    first_iter: u8,
    by_hand_skip: u8,
    fva: u64,
    fbytes: u32,
    allow_by_hand: u8,
    coalesce: u8,
    page_bytes: *const u8,
    out_ticket: *mut u64,
    out_has_dead: *mut u8,
    out_grant_mask: *mut u8,
    item_buf: *mut XnCohTouchItem,
    item_cap: u32,
    out_items: *mut XnCohTouchItemList,
    outside_data: u8,
) -> i32 {
    if ra.is_null() || part >= 4 || out_items.is_null() {
        return XN_COH_TOUCH_DONE;
    }
    let full_page: Option<&[u8; 65536]> = if page_bytes.is_null() {
        None
    } else {
        Some(unsafe { &*(page_bytes as *const [u8; 65536]) })
    };
    let (res, owes) = {
        let r = unsafe { &*ra };
        let mut g = r.lock_coh();
        g.set_outside_data(outside_data != 0);
        let got = g.touch_begin_page_ex(
            page,
            part as usize,
            is_write != 0,
            first_iter != 0,
            by_hand_skip != 0,
            fva,
            fbytes,
            allow_by_hand != 0,
            coalesce != 0,
            None,
            full_page,
        );
        g.set_outside_data(false);
        (got, g.owes())
    };
    unsafe {
        *out_items = XnCohTouchItemList {
            items: item_buf,
            count: 0,
            heap_owned: 0,
            _pad: [0; 3],
        };
        if !out_ticket.is_null() {
            *out_ticket = 0;
        }
        if !out_has_dead.is_null() {
            *out_has_dead = 0;
        }
        if !out_grant_mask.is_null() {
            *out_grant_mask = 1u8 << part;
        }
    }
    let map_items = |v: Vec<CohTouchItem>| -> Vec<XnCohTouchItem> { v.into_iter().map(touch_item_to_c).collect() };
    match res {
        TouchBeginResult::ByHand => {
            // Here the flag says that some texture is owed stores.
            if !out_has_dead.is_null() { unsafe { *out_has_dead = u8::from(owes) }; }
            XN_COH_TOUCH_BY_HAND
        }
        TouchBeginResult::MetadataFault => XN_COH_TOUCH_META_FAULT,
        TouchBeginResult::WaitTurn => XN_COH_TOUCH_WAIT_TURN,
        TouchBeginResult::Done { has_dead, grant_mask } => {
            if !out_has_dead.is_null() {
                unsafe { *out_has_dead = u8::from(has_dead) };
            }
            if !out_grant_mask.is_null() {
                unsafe { *out_grant_mask = grant_mask };
            }
            XN_COH_TOUCH_DONE
        }
        TouchBeginResult::Readback { items } => {
            unsafe {
                *out_items = XnCohTouchItemList::of(map_items(items), item_buf, item_cap);
            }
            XN_COH_TOUCH_READBACK
        }
        TouchBeginResult::SharedWait { items, readers } => {
            if !out_ticket.is_null() {
                unsafe { *out_ticket = u64::from(readers) };
            }
            unsafe {
                *out_items = XnCohTouchItemList::of(map_items(items), item_buf, item_cap);
            }
            XN_COH_TOUCH_SHARED_WAIT
        }
    }
}

/// Call right before the host waits for the items of an `XN_COH_TOUCH_SHARED_WAIT`, after it swapped the flipped storages
/// (`xn_coh_sl_take_detached`): marks the old shared readers of each swapped storage as being waited for.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_sl_wait_begin(ra: *mut XnRa, part: u8, items: *const XnCohTouchItem, count: u32) {
    if ra.is_null() || part >= 4 || items.is_null() || count == 0 { return; }
    let slice_c = unsafe { slice::from_raw_parts(items, count as usize) };
    let v: Vec<(StorId, u32, usize)> = slice_c
        .iter()
        .map(|it| (StorId(it.stor_id), it.slot_idx, it.part_or(part)))
        .collect();
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.sl_wait_begin(&v);
}

/// After the host waited for the producers of an `XN_COH_TOUCH_SHARED_WAIT`. readers: as returned in *out_ticket; ok: 0 =
/// a producer failed (published all the same, counted in SL_FAILED). Returns the parts published.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_touch_shared_done(
    ra: *mut XnRa,
    part: u8,
    items: *const XnCohTouchItem,
    count: u32,
    readers: u8,
    ok: u8,
) -> u32 {
    if ra.is_null() || part >= 4 {
        return 0;
    }
    let slice_c = unsafe { slice_of(items, count) };
    let quads: Vec<(StorId, u32, usize, u64)> = slice_c
        .iter()
        .map(|it| (StorId(it.stor_id), it.slot_idx, it.part_or(part), it.write_gen))
        .collect();
    let mut g = unsafe { &*ra }.lock_coh();
    g.touch_shared_done(&quads, readers != 0, ok != 0)
}

/// 1 if texture `tex_id` is a SharedLinear storage.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_is_shared_linear(ra: *const XnRa, tex_id: u32) -> i32 {
    if ra.is_null() || tex_id == 0 { return 0; }
    let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    i32::from(g.is_shared_linear(tex_id))
}

/// 1 if storage `stor_id` is SharedLinear: wait for it, never a job.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_stor_is_shared_linear(ra: *const XnRa, stor_id: u32) -> i32 {
    if ra.is_null() || stor_id == 0 { return 0; }
    let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    i32::from(g.stor_is_shared_linear(StorId(stor_id)))
}

/// Guest address of storage `stor_id` (0: none).
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_stor_va(ra: *const XnRa, stor_id: u32) -> u64 {
    if ra.is_null() || stor_id == 0 { return 0; }
    let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.stor_va(StorId(stor_id))
}

/// Exec handle of storage `stor_id` (0: none).
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_stor_handle(ra: *const XnRa, stor_id: u32) -> u32 {
    if ra.is_null() || stor_id == 0 { return 0; }
    let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.stor_handles(StorId(stor_id)).map(|(h, _)| h).unwrap_or(0)
}

/// Returns 1 for a completed SharedLinear write and 0 when the caller must mark it as usual.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_gpu_wrote_done_sl(
    ra: *mut XnRa,
    tex_id: u32,
    epoch: u64,
    failed: u8,
    mk_buf: *mut XnCohMark,
    mk_cap: u32,
    out_mk: *mut XnCohMarkList,
) -> i32 {
    if !out_mk.is_null() {
        unsafe { *out_mk = XnCohMarkList { items: ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] }; }
    }
    if ra.is_null() || tex_id == 0 { return 0; }
    let mut marks = Vec::new();
    let r = {
        let mut g = unsafe { &*ra }.lock_coh();
        g.gpu_wrote_done_sl_ex(tex_id, epoch, failed != 0, &mut marks)
    };
    if !out_mk.is_null() {
        unsafe { *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap); }
    } else {
        debug_assert!(marks.is_empty(), "gpu_wrote_done_sl settle marks dropped");
    }
    i32::from(r)
}

/// The marks that take `MEM_R` from the `Gpu` parts of storages flipped to PrivateTwin while direct reads were on
/// (`Coherence::sl_take_revokes`). The host applies them under the texture lock BEFORE it swaps a flipped storage's
/// texture, because from the swap on the shared bytes are not the GPU's copy. Returns how many storages.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_sl_take_revokes(
    ra: *mut XnRa,
    mk_buf: *mut XnCohMark,
    mk_cap: u32,
    out_mk: *mut XnCohMarkList,
) -> u32 {
    if !out_mk.is_null() {
        unsafe { *out_mk = XnCohMarkList { items: ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] }; }
    }
    if ra.is_null() || out_mk.is_null() { return 0; }
    let mut marks = Vec::new();
    let n = {
        let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.sl_take_revokes(&mut marks)
    };
    unsafe { *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap); }
    n
}

/// When a SharedLinear storage stops being shared. 0: a SharedLinear storage flips on its first own-bytes CPU write. N: it stays
/// until its Nth change from GPU use to CPU write. Returns the threshold in effect.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_set_sl_keep_on_write(ra: *mut XnRa, n: u32) -> u32 {
    if ra.is_null() { return 0; }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.set_sl_keep_on_write(n);
    g.sl_keep_on_write()
}

/// The STALE_* / STORE_WAIT_* counters (coherence.rs); returns how many were written.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_stale_stats(ra: *const XnRa, out: *mut u64, cap: u32) -> u32 {
    if ra.is_null() || out.is_null() { return 0; }
    let st = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner()).stale_stats();
    let n = (cap as usize).min(st.len());
    for (k, &v) in st.iter().take(n).enumerate() { unsafe { *out.add(k) = v; } }
    n as u32
}

/// `Coherence::store_who` for the bytes [lo, hi) of `page`; `out` has room for 9.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_store_who(ra: *const XnRa, page: u32, part: u8, lo: u64, hi: u64, out: *mut u64) {
    if ra.is_null() || out.is_null() || part >= 4 { return; }
    let w = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner()).store_who(page, part as usize, lo, hi);
    for (k, &v) in w.iter().enumerate() { unsafe { *out.add(k) = v; } }
}

/// Up to `cap` flipped storages that wait for the host's private texture (storage ids and exec handles). Returns how
/// many.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_sl_take_detached(ra: *mut XnRa, out_sid: *mut u32, out_handle: *mut u32, cap: u32) -> u32 {
    if ra.is_null() || out_sid.is_null() || out_handle.is_null() || cap == 0 { return 0; }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    let mut v = g.sl_take_detached();
    if v.len() > cap as usize {
        // Keep the rest for the next call: a dropped one would stay pending without a swap.
        for &(sid, _) in &v[cap as usize..] { g.sl_detached.push(sid); }
        v.truncate(cap as usize);
    }
    for (k, &(sid, h)) in v.iter().enumerate() {
        unsafe { *out_sid.add(k) = sid.0; *out_handle.add(k) = h; }
    }
    v.len() as u32
}

/// The host swapped (1) the texture of storage `stor_id` for a private one, or could not (0).
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_sl_detach_done(ra: *mut XnRa, stor_id: u32, swapped: u8) {
    if ra.is_null() || stor_id == 0 { return; }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.sl_detach_done(StorId(stor_id), swapped != 0);
}

/// The same for all storages of exec handle `handle`.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_sl_detach_done_handle(ra: *mut XnRa, handle: u32, swapped: u8) -> u32 {
    if ra.is_null() { return 0; }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.sl_detach_done_handle(handle, swapped != 0)
}

/// Flips every SharedLinear storage of exec handle `handle` to PrivateTwin. Returns how many.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_sl_flip_handle(ra: *mut XnRa, handle: u32) -> u32 {
    if ra.is_null() { return 0; }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.sl_flip_handle(handle)
}

/// A ticket (items that arrived at or after `lo`; 0 = unknown) failed or was recovered (`Coherence::sl_note_failed`).
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_sl_note_failed(ra: *mut XnRa, lo: u64) -> u32 {
    if ra.is_null() { return 0; }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.sl_note_failed(lo)
}

/// The SL_* counters (coherence.rs); returns how many were written.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_sl_stats(ra: *const XnRa, out: *mut u64, cap: u32) -> u32 {
    if ra.is_null() || out.is_null() { return 0; }
    let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    let st = g.sl_stats();
    let n = (cap as usize).min(st.len());
    for (k, &v) in st.iter().take(n).enumerate() { unsafe { *out.add(k) = v; } }
    n as u32
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_touch_readback_done(
    ra: *mut XnRa,
    part: u8,
    ticket: u64,
    items: *const XnCohTouchItem,
    count: u32,
) {
    if ra.is_null() || part >= 4 {
        return;
    }
    let slice_c = unsafe { slice_of(items, count) };
    let quads: Vec<(StorId, u32, usize, u64)> = slice_c
        .iter()
        .map(|it| (StorId(it.stor_id), it.slot_idx, it.part_or(part), it.write_gen))
        .collect();
    let mut g = unsafe { &*ra }.lock_coh();
    g.touch_readback_done_parts(ticket, &quads);
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_current_begin(
    ra: *mut XnRa,
    stor_id: u32,
    undefined: u8,
    mk_buf: *mut XnCohMark,
    mk_cap: u32,
    out_mk: *mut XnCohMarkList,
    old_buf: *mut XnCohOldItem,
    old_cap: u32,
    out_olds: *mut XnCohOldItemList,
) -> i32 {
    xn_coh_visit_begin(ra, stor_id, undefined, mk_buf, mk_cap, out_mk, old_buf, old_cap, out_olds, ptr::null(), 0)
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_visit_begin(
    ra: *mut XnRa, stor_id: u32, undefined: u8,
    mk_buf: *mut XnCohMark, mk_cap: u32, out_mk: *mut XnCohMarkList,
    old_buf: *mut XnCohOldItem, old_cap: u32, out_olds: *mut XnCohOldItemList,
    check: *const CohRawCommitItem, n: u32,
) -> i32 {
    if ra.is_null() || out_mk.is_null() || out_olds.is_null() {
        return 0;
    }
    let res = {
        let mut g = unsafe { &*ra }.lock_coh();
        if n != 0 { g.visit_begin(StorId(stor_id), false, unsafe { slice_of(check, n) }) }
        else { g.current_begin(StorId(stor_id), undefined != 0) }
    };
    match res {
        CurrentBeginResult::WaitTurn => {
            unsafe {
                *out_mk = XnCohMarkList { items: mk_buf, count: 0, heap_owned: 0, _pad: [0; 3] };
                *out_olds = XnCohOldItemList { items: old_buf, count: 0, heap_owned: 0, _pad: [0; 3] };
            }
            0
        }
        CurrentBeginResult::Ready { marks, olds } => {
            let c_olds: Vec<XnCohOldItem> = olds
                .into_iter()
                .map(|o: CohOldItem| XnCohOldItem {
                    stor_id: o.stor_id.0,
                    slot_idx: o.slot_idx,
                    page: o.page,
                    part: o.part,
                    has_merge: u8::from(o.has_merge),
                    _pad: [0; 2],
                    lo: o.lo,
                    hi: o.hi,
                })
                .collect();
            unsafe {
                *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap);
                *out_olds = XnCohOldItemList::of(c_olds, old_buf, old_cap);
            }
            1
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_current_finish(
    ra: *mut XnRa,
    stor_id: u32,
    start_state: u8,
    olds: *const XnCohOldItem,
    n_olds: u32,
    mk_buf: *mut XnCohMark,
    mk_cap: u32,
    out_mk: *mut XnCohMarkList,
    out_has_dead: *mut u8,
) {
    if ra.is_null() || out_mk.is_null() {
        return;
    }
    let slice_c = unsafe { slice_of(olds, n_olds) };
    let tuples: Vec<(StorId, u32, u8)> = slice_c
        .iter()
        .map(|o| (StorId(o.stor_id), o.slot_idx, o.part))
        .collect();
    let (marks, has_dead) = {
        let mut g = unsafe { &*ra }.lock_coh();
        g
            .current_finish(StorId(stor_id), part_state_from_u8(start_state), &tuples)
    };
    unsafe {
        *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap);
        if !out_has_dead.is_null() {
            *out_has_dead = u8::from(has_dead);
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_unpin_stor(ra: *mut XnRa, stor_id: u32) {
    if ra.is_null() {
        return;
    }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.unpin_stor(StorId(stor_id));
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_join(
    ra: *mut XnRa,
    layout: *const XnCohLayout,
    writable: u8,
    out_tex_id: *mut u32,
    out_stor_id: *mut u32,
    out_handle: *mut u32,
    out_stencil: *mut u32,
    out_stale: *mut u8,
) -> u32 {
    if ra.is_null() || layout.is_null() {
        return 2;
    }
    let lay = CohLayout::from(unsafe { &*layout });
    let res = {
        let mut g = unsafe { &*ra }.lock_coh();
        g.join(&lay, writable != 0)
    };
    match res {
        Ok((tid, sid, h, st, stale)) => {
            unsafe {
                if !out_tex_id.is_null() { *out_tex_id = tid; }
                if !out_stor_id.is_null() { *out_stor_id = sid.0; }
                if !out_handle.is_null() { *out_handle = h; }
                if !out_stencil.is_null() { *out_stencil = st; }
                if !out_stale.is_null() { *out_stale = u8::from(stale); }
            }
            0
        }
        Err(code) => code,
    }
}

/// shared_linear = 1 makes a new storage SharedLinear. *out_fresh = 0: an existing one was joined and keeps
/// its representation.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn xn_coh_add_ex(
    ra: *mut XnRa,
    layout: *const XnCohLayout,
    tex_all: *const XnCohTexAll,
    exec_handle: u32,
    exec_stencil: u32,
    writable: u8,
    slot_pages: *const u32,
    nslots: u32,
    shared_linear: u8,
    out_tex_id: *mut u32,
    out_stor_id: *mut u32,
    out_fresh: *mut u8,
) -> u32 {
    if ra.is_null() || layout.is_null() || (nslots > 0 && slot_pages.is_null()) {
        return 2;
    }
    let lay = CohLayout::from(unsafe { &*layout });
    let all_opt = if tex_all.is_null() {
        None
    } else {
        Some(Box::new(unsafe { *tex_all }))
    };
    let pages = if nslots == 0 {
        &[][..]
    } else {
        unsafe { slice::from_raw_parts(slot_pages, nslots as usize) }
    };
    let res = {
        let mut g = unsafe { &*ra }.lock_coh();
        g.add_ex(lay, all_opt, exec_handle, exec_stencil, writable != 0, pages, shared_linear != 0)
    };
    match res {
        Ok((tid, sid, fresh)) => {
            unsafe {
                if !out_tex_id.is_null() { *out_tex_id = tid; }
                if !out_stor_id.is_null() { *out_stor_id = sid.0; }
                if !out_fresh.is_null() { *out_fresh = u8::from(fresh); }
            }
            0
        }
        Err(code) => code,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_revive_prepare(ra: *mut XnRa, tex_id: u32) -> u32 {
    if ra.is_null() || tex_id == 0 {
        return 0;
    }
    let mut g = unsafe { &*ra }.lock_coh();
    g.revive_prepare(tex_id).map(|s| s.0).unwrap_or(0)
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_activate_prepare(
    ra: *mut XnRa,
    tex_id: u32,
    out_writable: *mut u8,
) -> u32 {
    if ra.is_null() || tex_id == 0 {
        return 0;
    }
    let mut g = unsafe { &*ra }.lock_coh();
    if let Some((sid, wr)) = g.activate_prepare(tex_id) {
        if !out_writable.is_null() {
            unsafe { *out_writable = u8::from(wr) };
        }
        sid.0
    } else {
        0
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_remove(
    ra: *mut XnRa,
    tex_id: u32,
    after_ticket: u64,
    mk_buf: *mut XnCohMark,
    mk_cap: u32,
    out_mk: *mut XnCohMarkList,
    out_gone: *mut XnCohGone,
    out_has_dead: *mut u8,
) {
    if ra.is_null() || out_mk.is_null() {
        return;
    }
    let (marks, imm_gone, has_dead) = {
        let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.remove(tex_id, after_ticket)
    };
    unsafe {
        *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap);
        if !out_gone.is_null() {
            *out_gone = imm_gone
                .map(|x| XnCohGone {
                    handle: x.handle,
                    stencil: x.stencil,
                    after_ticket: x.after_ticket,
                })
                .unwrap_or_default();
        }
        if !out_has_dead.is_null() {
            *out_has_dead = u8::from(has_dead);
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_retire(
    ra: *mut XnRa,
    va: u64,
    bytes: u64,
    mk_buf: *mut XnCohMark,
    mk_cap: u32,
    out_mk: *mut XnCohMarkList,
    out_has_dead: *mut u8,
) {
    if ra.is_null() || out_mk.is_null() {
        return;
    }
    let (marks, has_dead) = {
        let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.retire(va, bytes)
    };
    unsafe {
        *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap);
        if !out_has_dead.is_null() {
            *out_has_dead = u8::from(has_dead);
        }
    }
}

/// A raw write over a page. The exec arrival epoch is read after the writer was put.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_invalidate_raw_page_ep(
    ra: *mut XnRa,
    page: u32,
    lo_off: u32,
    hi_off: u32,
    epoch: u64,
) -> u32 {
    if ra.is_null() {
        return 0;
    }
    let mut g = unsafe { &*ra }.lock_coh();
    g.invalidate_raw_write_page_ep(page, lo_off as u64, hi_off as u64, epoch)
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_raw_tidy(ra: *mut XnRa, now: u64, passed: u64) -> u32 {
    if ra.is_null() { return 0; }
    unsafe { &*ra }.lock_coh().raw_tidy(now, passed)
}

/// A write by address, reported in run order (see `Coherence::raw_wrote_page`).
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_raw_wrote_page(
    ra: *mut XnRa, page: u32, lo_off: u32, hi_off: u32, epoch: u64, at: u64, later: *const CohWrote, nlater: u32,
) -> u32 {
    if ra.is_null() { return 0; }
    let ids = unsafe { slice_of(later, nlater) };
    let mut g = unsafe { &*ra }.lock_coh();
    g.raw_wrote_page(page, lo_off as u64, hi_off as u64, epoch, at, ids)
}

/// What a readback that waits only for the producers may assume (see `Coherence::readback_scope`).
#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohRbScope {
    pub epoch: u64,
    pub flags: u32,
    pub wg_changed: u32,
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_readback_scope(
    ra: *const XnRa,
    items: *const XnCohTouchItem,
    count: u32,
    out: *mut XnCohRbScope,
) {
    if out.is_null() {
        return;
    }
    if ra.is_null() || items.is_null() || count == 0 {
        unsafe { *out = XnCohRbScope { epoch: 0, flags: crate::core::coherence::RB_SCOPE_UNKNOWN, wg_changed: 0 } };
        return;
    }
    let slice_c = unsafe { slice::from_raw_parts(items, count as usize) };
    let tuples: Vec<(StorId, u64)> = slice_c.iter().map(|it| (StorId(it.stor_id), it.write_gen)).collect();
    let (epoch, flags, wg_changed) = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.readback_scope(&tuples)
    };
    unsafe { *out = XnCohRbScope { epoch, flags, wg_changed } };
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_gpu_newer_in_page(ra: *const XnRa, page: u32, lo_off: u32, hi_off: u32) -> u32 {
    if ra.is_null() { return 0; }
    unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner()).gpu_newer_in_page(page, lo_off as u64, hi_off as u64)
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_export_gpu_raw_page(
    ra: *const XnRa,
    page: u32,
    lo_off: u32,
    hi_off: u32,
    out_jobs: *mut XnCohConvertJob,
    max_jobs: u32,
) -> u32 {
    if ra.is_null() {
        return 0;
    }
    let mut jobs = Vec::new();
    {
        let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.undrawn_raw_read(page, lo_off as u64, hi_off as u64);
        g.export_gpu_raw_page_peek(page, lo_off as u64, hi_off as u64, &mut jobs);
    }
    let n = jobs.len();
    if !out_jobs.is_null() && max_jobs > 0 {
        let take = n.min(max_jobs as usize);
        for (i, j) in jobs.into_iter().take(take).enumerate() {
            unsafe { *out_jobs.add(i) = j };
        }
    }
    n as u32
}

/// `Coherence::raw_upload_page`. Returns the full count; writes up to `max_jobs`.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_raw_upload_page(
    ra: *const XnRa, page: u32, lo_off: u32, hi_off: u32, how: i32, drawn: *const CohWrote, ndrawn: u32,
    out_jobs: *mut XnCohConvertJob, max_jobs: u32,
) -> u32 {
    if ra.is_null() { return 0; }
    let mut jobs = Vec::new();
    let drawn = unsafe { slice_of(drawn, ndrawn) };
    unsafe { &*ra }.lock_coh().raw_upload_page(page, lo_off as u64, hi_off as u64, how & 1 != 0, how & 2 != 0, drawn, &mut jobs);
    let take = if out_jobs.is_null() { 0 } else { jobs.len().min(max_jobs as usize) };
    for (i, j) in jobs.iter().take(take).enumerate() { unsafe { *out_jobs.add(i) = *j }; }
    jobs.len() as u32
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_view_begin(
    ra: *mut XnRa, va: u64, end: u64, pages: *const u32, n: u32, join_only: u8,
    out: *mut CohRawCommitItem, count: *mut u32, list: *mut XnCohJobList,
) -> u32 {
    let (mut items, mut jobs) = (Vec::new(), Vec::new());
    let pages = unsafe { slice_of(pages, n) };
    let why = unsafe { &*ra }.lock_coh().view_begin(va, end, pages, join_only != 0, &mut items, &mut jobs);
    if why == 0 {
        // At most one surface per part.
        unsafe {
            ptr::copy_nonoverlapping(items.as_ptr(), out, items.len());
            *count = items.len() as u32;
            *list = XnCohJobList::of(jobs, ptr::null_mut(), 0);
        }
    }
    why
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_view_end(
    ra: *mut XnRa, items: *const CohRawCommitItem, n: u32, ticket: u64, out: *mut XnCohMarkList,
) {
    let mut marks = Vec::new();
    let items = unsafe { slice_of(items, n) };
    unsafe { &*ra }.lock_coh().view_end(items, ticket, &mut marks);
    unsafe { *out = XnCohMarkList::of(marks_to_c(marks), ptr::null_mut(), 0); }
}

/// Lists the `PartState::Gpu` parts of PrivateTwins on `page` that overlap `[lo_off, hi_off)`, with each storage's
/// `write_gen`, when a raw export is queued. Returns the full count; writes up to `max_items`.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_snapshot_gpu_raw_page(
    ra: *const XnRa,
    page: u32,
    lo_off: u32,
    hi_off: u32,
    out_items: *mut XnCohRawCommitItem,
    max_items: u32,
) -> u32 {
    if ra.is_null() {
        return 0;
    }
    let mut items = Vec::new();
    {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.snapshot_gpu_raw_page(page, lo_off as u64, hi_off as u64, &mut items);
    }
    let n = items.len();
    if !out_items.is_null() && max_items > 0 {
        let take = n.min(max_items as usize);
        for (i, it) in items.into_iter().take(take).enumerate() {
            unsafe { *out_items.add(i) = it };
        }
    }
    n as u32
}

/// Commits listed items `Gpu -> Both` when the GPU ticket has ended, with `MEM_R` marks. Items whose `write_gen` or state
/// changed are skipped.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_commit_gpu_raw_items(
    ra: *mut XnRa,
    items: *const XnCohRawCommitItem,
    nitems: u32,
    mk_buf: *mut XnCohMark,
    mk_cap: u32,
    out_mk: *mut XnCohMarkList,
) -> u32 {
    if ra.is_null() || out_mk.is_null() {
        return 0;
    }
    if items.is_null() || nitems == 0 {
        unsafe { *out_mk = XnCohMarkList { items: ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] }; }
        return 0;
    }
    let slice = unsafe { slice::from_raw_parts(items, nitems as usize) };
    let mut marks = Vec::new();
    let n = {
        let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.commit_gpu_raw_items(slice, &mut marks)
    };
    unsafe {
        *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap);
    }
    n
}

/// Commits the exported `Gpu` parts on `page` that overlap `[lo_off, hi_off)` to `Both`; returns `MEM_R` marks for
/// `memMark`.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_commit_gpu_raw_page(
    ra: *mut XnRa,
    page: u32,
    lo_off: u32,
    hi_off: u32,
    mk_buf: *mut XnCohMark,
    mk_cap: u32,
    out_mk: *mut XnCohMarkList,
) -> u32 {
    if ra.is_null() || out_mk.is_null() {
        return 0;
    }
    let mut marks = Vec::new();
    let n = {
        let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.commit_gpu_raw_page(page, lo_off as u64, hi_off as u64, &mut marks)
    };
    unsafe {
        *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap);
    }
    n
}

/// Counts submitted raw-read export jobs (`jobs_to_title`, `bytes_to_title`).
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_record_raw_export_jobs(ra: *mut XnRa, count: u64, bytes: u64) {
    if ra.is_null() || count == 0 {
        return;
    }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.record_jobs(true, count, bytes);
}

/// A GPU write of `tex_id` (tag 1: at submit; tag 3: a dirty row at the ticket's end) with the exec arrival epoch read
/// after the writing item was put (0: unknown). Marks go to `out_mk`, for memMark under the texture lock. `areas`: levels
/// and slices written (none: the whole texture). `out_scope` (may be null): the storage's producer scope right after the
/// mark, read under the same lock (`xn_coh_readback_scope`).
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn xn_coh_gpu_wrote_ep(
    ra: *mut XnRa,
    tex_id: u32,
    areas: *const CohArea,
    nareas: u32,
    tag: u8,
    epoch: u64,
    mk_buf: *mut XnCohMark,
    mk_cap: u32,
    out_mk: *mut XnCohMarkList,
    out_scope: *mut XnCohRbScope,
) {
    if !out_scope.is_null() {
        unsafe { *out_scope = XnCohRbScope { epoch: 0, flags: crate::core::coherence::RB_SCOPE_UNKNOWN, wg_changed: 0 } };
    }
    if ra.is_null() || out_mk.is_null() {
        return;
    }
    let (marks, sc_ep, sc_flags) = {
        let mut g = unsafe { &*ra }.lock_coh();
        g.gpu_wrote_areas_ep_scope(tex_id, unsafe { slice_of(areas, nareas) }, tag, epoch)
    };
    unsafe {
        *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap);
        if !out_scope.is_null() {
            *out_scope = XnCohRbScope { epoch: sc_ep, flags: sc_flags, wg_changed: 0 };
        }
    }
}

/// `Coherence::gpu_wrote_ended`: 0 = the report was late, nothing has changed.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn xn_coh_gpu_wrote_ended(
    ra: *mut XnRa, tex_id: u32, areas: *const CohArea, nareas: u32, tag: u8, epoch: u64, ticket: u64,
    mk_buf: *mut XnCohMark, mk_cap: u32, out_mk: *mut XnCohMarkList,
) -> u8 {
    if ra.is_null() || out_mk.is_null() { return 1; }
    let (marks, news) = unsafe { &*ra }.lock_coh().gpu_wrote_ended(tex_id, unsafe { slice_of(areas, nareas) }, tag, epoch, ticket);
    unsafe { *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap) };
    u8::from(news)
}

/// `Coherence::home_by` for the parts that an activation had written back.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_home_by(ra: *mut XnRa, ticket: u64, olds: *const XnCohOldItem, n: u32) {
    if ra.is_null() || olds.is_null() || n == 0 { return; }
    let olds = unsafe { slice::from_raw_parts(olds, n as usize) };
    unsafe { &*ra }.lock_coh().home_by(ticket, olds.iter().map(|o| (StorId(o.stor_id), o.slot_idx, o.part as usize)));
}

/// `Coherence::undrawn_frame`.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_undrawn_frame(ra: *mut XnRa, frame: u64, out: *mut crate::core::coherence::Undrawn) {
    if ra.is_null() || out.is_null() { return; }
    let u = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner()).undrawn_frame(frame);
    unsafe { *out = u; }
}

/// For include/xn_hunt.h: how often `kind` was seen; `last` gets the address of the last time.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_hunt(kind: u32, last: *mut u64) -> u64 {
    let Some(h) = crate::core::coherence::HUNT.get(kind as usize) else { return 0 };
    if !last.is_null() { unsafe { *last = h[1].load(std::sync::atomic::Ordering::Relaxed); } }
    h[0].load(std::sync::atomic::Ordering::Relaxed)
}

/// The PT_* counters (coherence.rs); returns how many were written.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_pt_stats(ra: *const XnRa, out: *mut u64, cap: u32) -> u32 {
    if ra.is_null() || out.is_null() { return 0; }
    let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    let st = g.pt_stats();
    let n = (cap as usize).min(st.len());
    for (k, &v) in st.iter().take(n).enumerate() { unsafe { *out.add(k) = v; } }
    n as u32
}

/// Before the guest page at `va` is remapped to `page_raw` (XN_COH_PAGE_NONE: unmapped): the export items of every
/// PrivateTwin part on it whose newest bytes are only on the GPU. The host encodes them with `xn_coh_touch_readback_jobs`
/// to the OLD page in a ticket committed before the page edit, then remaps. The parts stay `Gpu` until the remap retires
/// them.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_remap_export_items(
    ra: *mut XnRa,
    va: u64,
    page_raw: u32,
    item_buf: *mut XnCohTouchItem,
    item_cap: u32,
    out_items: *mut XnCohTouchItemList,
) -> u32 {
    if ra.is_null() || out_items.is_null() {
        return 0;
    }
    let items = {
        let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.remap_export_items(va, page_raw)
    };
    let v: Vec<XnCohTouchItem> = items.into_iter().map(touch_item_to_c).collect();
    let n = v.len() as u32;
    unsafe { *out_items = XnCohTouchItemList::of(v, item_buf, item_cap); }
    n
}

/// What matters for readback of storage `stor_id` (XNATIVE_RB_DIAG, XnCohStorDiag in xn_ra.h). 1, or 0 if unknown.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_stor_diag(ra: *const XnRa, stor_id: u32, out: *mut crate::core::coh_diag::StorDiag) -> i32 {
    if ra.is_null() || out.is_null() || stor_id == 0 {
        return 0;
    }
    let d = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.stor_diag(StorId(stor_id))
    };
    match d {
        Some(d) => { unsafe { *out = d }; 1 }
        None => 0,
    }
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnCohMapRange {
    pub va: u64,
    pub pages: u32,
    pub _pad: u32,
}

/// Arms VA fence `fence_id` over `ranges[0..count]`. 1: no overlapping slot is busy; 0: one is, and the fence stays
/// armed.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_map_fence_acquire(
    ra: *mut XnRa,
    fence_id: u64,
    ranges: *const XnCohMapRange,
    count: u32,
) -> i32 {
    if ra.is_null() || ranges.is_null() || count == 0 || fence_id == 0 {
        return 1;
    }
    let sl = unsafe { slice::from_raw_parts(ranges, count as usize) };
    let mut tmp: Vec<(u64, u32)> = Vec::with_capacity(sl.len());
    for r in sl {
        tmp.push((r.va, r.pages));
    }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    i32::from(g.map_fence_acquire(fence_id, &tmp))
}

/// Clears VA fence `fence_id` (0 = all). 1 if an entry was removed.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_map_fence_release(ra: *mut XnRa, fence_id: u64) -> i32 {
    if ra.is_null() {
        return 0;
    }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    i32::from(g.map_fence_release(fence_id))
}

/// 1 if any VA fence is armed. Takes no lock.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_map_fence_active(ra: *const XnRa) -> i32 {
    if ra.is_null() {
        return 0;
    }
    i32::from(unsafe { &*ra }.map_fence_active.load(Ordering::SeqCst) != 0)
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_mapped_va_is_busy(ra: *const XnRa, va: u64) -> i32 {
    if ra.is_null() {
        return 0;
    }
    let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    i32::from(g.mapped_va_is_busy(va))
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_mapped_apply_page(
    ra: *mut XnRa,
    va: u64,
    page_raw: u32,
    has_demat: u8,
    ch_buf: *mut XnCohChange,
    ch_cap: u32,
    out_ch: *mut XnCohChangeList,
    mk_buf: *mut XnCohMark,
    mk_cap: u32,
    out_mk: *mut XnCohMarkList,
    dm_buf: *mut u32,
    dm_cap: u32,
    out_dm: *mut XnCohU32List,
) {
    if ra.is_null() || out_ch.is_null() || out_mk.is_null() || out_dm.is_null() {
        return;
    }
    let mut changes = Vec::new();
    let mut marks = Vec::new();
    let mut dm = Vec::new();
    {
        let r = unsafe { &*ra };
        // Lock order: coh, then gfx. gfx is locked once, and only when a read-only or gpu_lost storage is checked.
        let mut g = r.lock_coh();
        let mut gfx_guard: Option<std::sync::MutexGuard<'_, crate::core::ra::ResourceAuthority>> = None;
        g.mapped_apply_page_with_skip(
            va,
            page_raw,
            has_demat != 0,
            |tids| {
                let gfx = gfx_guard.get_or_insert_with(|| r.gfx.lock().unwrap_or_else(|e| e.into_inner()));
                gfx.is_tracked_rowless_for_tags(tids)
            },
            &mut changes,
            &mut marks,
            &mut dm,
        );
    }
    let dm_u32: Vec<u32> = dm.into_iter().map(|s| s.0).collect();
    unsafe {
        *out_ch = XnCohChangeList::of(changes_to_c(changes), ch_buf, ch_cap);
        *out_mk = XnCohMarkList::of(marks_to_c(marks), mk_buf, mk_cap);
        *out_dm = XnCohU32List::of(dm_u32, dm_buf, dm_cap);
    }
}

fn demat_flags_for_kind(
    gfx: &crate::core::ra::ResourceAuthority,
    tids: &[u32],
    kind: DematKind,
    allow_with_rows: bool,
) -> Option<u8> {
    // Without live or releasing rows no GPU patch is needed. RTV/DSV `target_pins` don't matter: resource, handle and
    // view survive, and every RTV, DSV, clear and copy path makes the texture again (`texture_mat`).
    if !gfx.has_live_rows_or_releasing_for_tags(tids) {
        return match kind {
            DematKind::UnmappedRo => Some(XN_COH_DEMAT_ROWLESS | XN_COH_DEMAT_REQUIRE_IDLE),
            DematKind::UnmappedWr | DematKind::SupersededStale => {
                Some(XN_COH_DEMAT_ROWLESS | XN_COH_DEMAT_ALLOW_WRITTEN | XN_COH_DEMAT_REQUIRE_IDLE)
            }
        };
    }
    if !allow_with_rows {
        return None;
    }
    // With live SRV rows, a GPU-ordered patch of the rows (`patch_view_rows`) is needed, and only unmapped storages may go:
    // - Not with live UAV rows (a UAV dispatch doesn't make the texture again) or releasing rows.
    // - `UnmappedRo` and `UnmappedWr`: unmapped memory reads as zero, and a later remap makes the texture again through the
    //   same `(row, gen)`.
    // - Not a mapped `SupersededStale` storage: descriptor reads never make it again, so it would show black.
    if gfx.has_live_uav_or_releasing_for_tags(tids) {
        return None;
    }
    match kind {
        DematKind::UnmappedRo => Some(XN_COH_DEMAT_REQUIRE_IDLE),
        DematKind::UnmappedWr => Some(XN_COH_DEMAT_ALLOW_WRITTEN | XN_COH_DEMAT_REQUIRE_IDLE),
        DematKind::SupersededStale => None,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_demat_check_cand_ex(ra: *mut XnRa, stor_id: u32, out_flags: *mut u8) -> u32 {
    if !out_flags.is_null() {
        unsafe { *out_flags = XN_COH_DEMAT_ROWLESS };
    }
    if ra.is_null() {
        return 0;
    }
    // Lock order: coh, then gfx.
    let r = unsafe { &*ra };
    let mut coh = r.coh.lock().unwrap_or_else(|e| e.into_inner());
    let Some((handle, kind)) = coh.demat_check_cand_kind(StorId(stor_id)) else {
        return 0;
    };
    let Some(tids) = coh.stor_tex_ids(StorId(stor_id)) else {
        return 0;
    };
    let gfx = r.gfx.lock().unwrap_or_else(|e| e.into_inner());
    let Some(flags) = demat_flags_for_kind(&gfx, tids, kind, false) else {
        return 0;
    };
    if !out_flags.is_null() {
        unsafe { *out_flags = flags };
    }
    handle
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_demat_sweep_cands(
    ra: *mut XnRa,
    grace_sweeps: u32,
    buf: *mut XnCohDematSweepCand,
    cap: u32,
    out: *mut XnCohDematSweepCandList,
) {
    if ra.is_null() || out.is_null() {
        return;
    }
    // Lock order: coh, then gfx.
    let cvec: Vec<XnCohDematSweepCand> = {
        let r = unsafe { &*ra };
        let mut coh = r.coh.lock().unwrap_or_else(|e| e.into_inner());
        let gfx = r.gfx.lock().unwrap_or_else(|e| e.into_inner());
        coh.demat_sweep_cands(grace_sweeps as u64)
            .into_iter()
            .filter_map(|(sid, handle, kind)| {
                let tids = coh.stor_tex_ids(sid)?;
                let flags = demat_flags_for_kind(&gfx, tids, kind, true)?;
                Some(XnCohDematSweepCand {
                    stor_id: sid.0,
                    handle,
                    flags,
                    _pad: [0; 3],
                })
            })
            .collect()
    };
    unsafe {
        *out = XnCohDematSweepCandList::of(cvec, buf, cap);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_mark_dematerialized(ra: *mut XnRa, stor_id: u32) {
    if ra.is_null() {
        return;
    }
    let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.mark_dematerialized(StorId(stor_id));
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_tex_at(ra: *const XnRa, va: u64) -> u32 {
    if ra.is_null() {
        return 0;
    }
    let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.tex_at(va)
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_counts(ra: *const XnRa, out: *mut XnCohCounts) {
    if ra.is_null() || out.is_null() {
        return;
    }
    let c: CohCounts = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.counts()
    };
    unsafe {
        *out = XnCohCounts {
            textures: c.textures,
            parts_both: c.parts_both,
            parts_cpu: c.parts_cpu,
            parts_gpu: c.parts_gpu,
            store_faults: c.store_faults,
            load_faults: c.load_faults,
            jobs_to_twin: c.jobs_to_twin,
            jobs_to_title: c.jobs_to_title,
            bytes_to_twin: c.bytes_to_twin,
            bytes_to_title: c.bytes_to_title,
            shared_host_pages: c.shared_host_pages,
            overlaps_other: c.overlaps_other,
            unverified: c.unverified,
        };
    }
}

/// Classifies the next live storages from `*cursor` into `out` ([MEM_TWIN_PHYS]). Returns how many were written; 0 = the
/// walk is complete, or an argument is null or zero.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_twin_phys_chunk(
    ra: *const XnRa,
    cursor: *mut u32,
    out: *mut CohTwinPhys,
    cap: u32,
) -> u32 {
    if ra.is_null() || cursor.is_null() || out.is_null() || cap == 0 {
        return 0;
    }
    let mut cur = unsafe { *cursor };
    // Lock order: coh, then gfx. At most TWIN_PHYS_CHUNK_MAX storages per hold.
    let v = {
        let r = unsafe { &*ra };
        let coh = r.coh.lock().unwrap_or_else(|e| e.into_inner());
        let gfx = r.gfx.lock().unwrap_or_else(|e| e.into_inner());
        coh.twin_phys_chunk(&gfx, &mut cur, cap as usize)
    };
    unsafe {
        *cursor = cur;
        ptr::copy_nonoverlapping(v.as_ptr(), out, v.len());
    }
    v.len() as u32
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_mem_stats(ra: *const XnRa, out: *mut XnCohBreakdown) {
    if ra.is_null() || out.is_null() {
        return;
    }
    let b: CohBreakdown = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.mem_stats()
    };
    unsafe {
        *out = XnCohBreakdown {
            live_textures: b.live_textures,
            removed_textures: b.removed_textures,
            writable_textures: b.writable_textures,
            est_gpu_bytes: b.est_gpu_bytes,
            removed_gpu_bytes: b.removed_gpu_bytes,
            ro_bytes: b.ro_bytes,
            wr_bytes: b.wr_bytes,
            unmapped_slot_bytes: b.unmapped_slot_bytes,
            zero_conv_ro_textures: b.zero_conv_ro_textures,
            zero_conv_ro_bytes: b.zero_conv_ro_bytes,
            full_unmap_ro_textures: b.full_unmap_ro_textures,
            full_unmap_ro_bytes: b.full_unmap_ro_bytes,
            overlap_va_slot_bytes: b.overlap_va_slot_bytes,
            overlap_phys_slot_bytes: b.overlap_phys_slot_bytes,
            part_unmap_ro_textures: b.part_unmap_ro_textures,
            part_unmap_ro_bytes: b.part_unmap_ro_bytes,
            part_unmap_ro_unmap_bytes: b.part_unmap_ro_unmap_bytes,
            exact_ov_va_ro_bytes: b.exact_ov_va_ro_bytes,
            exact_ov_phys_ro_bytes: b.exact_ov_phys_ro_bytes,
            exact_ov_phys_wr_bytes: b.exact_ov_phys_wr_bytes,
            same_va_ro_older_bytes: b.same_va_ro_older_bytes,
            stale_wr_bytes: b.stale_wr_bytes,
            part_stale_wr_bytes: b.part_stale_wr_bytes,
            stale_ro_bytes: b.stale_ro_bytes,
            gpu_lost_textures: b.gpu_lost_textures,
            gpu_lost_bytes: b.gpu_lost_bytes,
        };
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_probe_va(ra: *const XnRa, va: u64, out: *mut XnCohProbeInfo) -> i32 {
    if ra.is_null() || out.is_null() {
        return 0;
    }
    let p: CohProbeInfo = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.probe_va(va)
    };
    unsafe {
        *out = XnCohProbeInfo {
            found: i32::from(p.found),
            _pad: 0,
            stor_va: p.stor_va,
            bytes: p.bytes,
            handle: p.handle,
            writable: p.writable,
            mode: p.mode,
            width: p.width,
            height: p.height,
            format: p.format,
            nslots: p.nslots,
            n_cpu: p.n_cpu,
            n_gpu: p.n_gpu,
            n_both: p.n_both,
            n_stale: p.n_stale,
            _pad2: 0,
        };
    }
    i32::from(p.found)
}

/// The parts of the storage with exec `handle` that should equal guest memory, from the `first`th on. Writes at most
/// `cap` to `buf`, returns how many there are. `*found` = 0: no live storage has the handle. Read-only.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_h_parts(ra: *const XnRa, handle: u32, first: u32, buf: *mut XnCohHPart, cap: u32, found: *mut i32) -> u32 {
    if ra.is_null() {
        return 0;
    }
    let mut v: Vec<HPart> = Vec::new();
    let ok = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.h_parts(handle, &mut v)
    };
    if !found.is_null() {
        unsafe { *found = i32::from(ok) };
    }
    let rest = v.len().saturating_sub(first as usize);
    if !buf.is_null() {
        for (k, h) in v.iter().skip(first as usize).take(cap as usize).enumerate() {
            unsafe {
                *buf.add(k) = XnCohHPart { stor_va: h.stor_va, lo: h.lo, hi: h.hi, seq: h.seq, page: h.page, slot: h.slot, part: h.part, fmt: h.fmt, _pad: [0; 6] };
            }
        }
    }
    rest as u32
}

/// Exec handles of live storages with a part in `Both`, ascending, above `after`, at most `cap`. Returns how many.
/// Read-only.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_h_handles(ra: *const XnRa, after: u32, buf: *mut u32, cap: u32) -> u32 {
    if ra.is_null() || buf.is_null() {
        return 0;
    }
    let v = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.h_handles(after, cap as usize)
    };
    for (k, h) in v.iter().enumerate() {
        unsafe { *buf.add(k) = *h };
    }
    v.len() as u32
}

/// The texture -> guest jobs of the storage with `handle` for guest [lo_va, hi_va), at most `cap` into `buf`. Returns how
/// many there are (0 also when it is gone). Read-only.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_h_jobs(ra: *const XnRa, handle: u32, lo_va: u64, hi_va: u64, buf: *mut XnCohConvertJob, cap: u32) -> u32 {
    if ra.is_null() {
        return 0;
    }
    let v = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.h_jobs(handle, lo_va, hi_va).unwrap_or_default()
    };
    if !buf.is_null() {
        for (k, j) in v.iter().take(cap as usize).enumerate() {
            unsafe { *buf.add(k) = *j };
        }
    }
    v.len() as u32
}

/// One line about the storage with `handle` and those that share physical `page`, NUL-terminated, at most `cap` bytes.
/// Returns the length without the NUL. Read-only.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_h_describe(ra: *const XnRa, handle: u32, page: u32, buf: *mut u8, cap: u32) -> u32 {
    if ra.is_null() || buf.is_null() || cap == 0 {
        return 0;
    }
    let s = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.h_describe(handle, page)
    };
    let n = s.len().min(cap as usize - 1);
    unsafe {
        std::ptr::copy_nonoverlapping(s.as_ptr(), buf, n);
        *buf.add(n) = 0;
    }
    n as u32
}

/// The change counter of slot `slot` of the storage with `handle` (0: gone). Read-only.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_h_seq(ra: *const XnRa, handle: u32, slot: u32) -> u64 {
    if ra.is_null() {
        return 0;
    }
    let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.h_seq(handle, slot)
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_all_live_tex_ids(
    ra: *const XnRa,
    buf: *mut u32,
    cap: u32,
    out: *mut XnCohU32List,
) {
    if ra.is_null() || out.is_null() {
        return;
    }
    let v = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.all_live_tex_ids()
    };
    unsafe {
        *out = XnCohU32List::of(v, buf, cap);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_dead_ranges(
    ra: *const XnRa,
    buf: *mut XnCohRange,
    cap: u32,
    out: *mut XnCohRangeList,
) {
    if ra.is_null() || out.is_null() {
        return;
    }
    let v = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.dead_ranges()
    };
    let cvec: Vec<XnCohRange> = v
        .into_iter()
        .map(|(va, bytes)| XnCohRange {
            stor_id: 0,
            _pad: 0,
            lo: va,
            hi: bytes,
        })
        .collect();
    unsafe {
        *out = XnCohRangeList::of(cvec, buf, cap);
    }
}

/// Fills up to `cap` entries of `out` with the live storages (`out` may be NULL when `cap == 0`) and returns the total;
/// the caller retries with a larger buffer. Read-only.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_twin_infos(ra: *const XnRa, out: *mut CohTwinInfo, cap: u32) -> u32 {
    if ra.is_null() {
        return 0;
    }
    let v = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.twin_infos()
    };
    let n = v.len().min(cap as usize);
    if n > 0 && !out.is_null() {
        unsafe {
            ptr::copy_nonoverlapping(v.as_ptr(), out, n);
        }
    }
    v.len() as u32
}

/// TexId `tid`'s live storage at `out`. 1, or 0: there is none, `out` untouched.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_twin_info(ra: *const XnRa, tid: u32, out: *mut CohTwinInfo) -> i32 {
    if ra.is_null() || out.is_null() {
        return 0;
    }
    let v = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.twin_info(tid)
    };
    match v {
        Some(t) => {
            unsafe { *out = t };
            1
        }
        None => 0,
    }
}

/// The storage with exec handle `handle` at `out`; `tid` only speeds up the lookup. Finds removed storages until they are
/// told gone. `*flags`: HS_* (coh_diag.rs). 1, or 0: there is none.
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_twin_info_h(ra: *const XnRa, tid: u32, handle: u32, out: *mut CohTwinInfo, flags: *mut u32) -> i32 {
    if ra.is_null() || out.is_null() {
        return 0;
    }
    let (v, fl) = {
        let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.twin_info_h(tid, handle)
    };
    if !flags.is_null() {
        unsafe { *flags = fl };
    }
    match v {
        Some(t) => {
            unsafe { *out = t };
            1
        }
        None => 0,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_assert_invariants(ra: *const XnRa) {
    if ra.is_null() {
        return;
    }
    let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    g.assert_invariants();
}

/// Counters of widening: `out[0..6]` = merges across `Both`, whole-level promotions, jobs from widened batches, range
/// bytes of those before and after, merges refused by the gap limit; `out[6..9]` = layouts added again soon after removal
/// (count, bytes, read-only count). Returns how many were written (<= cap).
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_conv_stats(ra: *const XnRa, out: *mut u64, cap: u32) -> u32 {
    if ra.is_null() || out.is_null() {
        return 0;
    }
    let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    let w = g.conv_widen_stats();
    let r = g.conv_readd_stats();
    let v: Vec<u64> = w.iter().chain(r.iter()).copied().collect();
    let n = v.len().min(cap as usize);
    unsafe { ptr::copy_nonoverlapping(v.as_ptr(), out, n) };
    n as u32
}

/// Upload jobs after `Coherence::widen_upload_ranges(flags)` (XN_COH_WIDEN_BOTH | XN_COH_WIDEN_LEVEL; 0 = as
/// `xn_coh_emit_jobs_batch(.., 0, ..)`).
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_emit_jobs_batch_widen(
    ra: *mut XnRa, ranges: *const XnCohRange, n_ranges: u32, flags: u32, buf: *mut XnCohConvertJob, cap: u32,
    out: *mut XnCohJobList,
) {
    if ra.is_null() || out.is_null() {
        return;
    }
    if ranges.is_null() || n_ranges == 0 {
        unsafe { *out = XnCohJobList { items: buf, count: 0, heap_owned: 0, _pad: [0; 3] } };
        return;
    }
    let slice_c = unsafe { slice::from_raw_parts(ranges, n_ranges as usize) };
    let rvec: Vec<(StorId, u64, u64)> = slice_c.iter().map(|r| (StorId(r.stor_id), r.lo, r.hi)).collect();
    let jobs = {
        let mut g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
        g.emit_jobs_batch_widen(&rvec, flags)
    };
    unsafe { *out = XnCohJobList::of(jobs, buf, cap) };
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_stor_has_mapped_cpu(ra: *const XnRa, tex_id: u32) -> u8 {
    if ra.is_null() || tex_id == 0 {
        return 0;
    }
    let g = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner());
    u8::from(g.stor_has_mapped_cpu(tex_id))
}

/// `out[0..BCX_NSTATS]` = the BCX_* counters of tex_jobs.rs. Returns how many were written (<= cap).
#[unsafe(no_mangle)]
pub extern "C" fn xn_coh_bc_exact_stats(ra: *const XnRa, out: *mut u64, cap: u32) -> u32 {
    if ra.is_null() || out.is_null() {
        return 0;
    }
    let v = unsafe { &*ra }.coh.lock().unwrap_or_else(|e| e.into_inner()).bc_exact_stats();
    let n = v.len().min(cap as usize);
    unsafe { ptr::copy_nonoverlapping(v.as_ptr(), out, n) };
    n as u32
}

/// The jobs for bytes `[lo, hi)` of a storage laid out as `*all` (TexAll of tex_layout.c) at `va`, without any state. For
/// uploads, `exact` != 0 takes the exact BC pieces and adds the BCX_* counters to `stats` (`nstats`; may be NULL); bit 1
/// of `exact` (XN_TEX_EMIT_NO_MROW) turns multi-row pieces off. For the CPU tests.
#[unsafe(no_mangle)]
pub extern "C" fn xn_tex_emit_jobs(
    all: *const XnCohTexAll, va: u64, handle: u32, stencil: u32, lo: u64, hi: u64, to_title: u8, exact: u8,
    buf: *mut XnCohConvertJob, cap: u32, out: *mut XnCohJobList, stats: *mut u64, nstats: u32,
) {
    if all.is_null() || out.is_null() {
        return;
    }
    let all = unsafe { &*all };
    let mut jobs = Vec::new();
    let mut bcx = [0u64; crate::core::tex_jobs::BCX_NSTATS];
    let use_x = exact & 1 != 0 && to_title == 0;
    all.emit_jobs_ex(va, handle, stencil, lo, hi, to_title != 0, use_x.then_some(&mut bcx), exact & 2 == 0, &mut jobs);
    if !stats.is_null() {
        for (i, v) in bcx.iter().enumerate().take(nstats as usize) {
            unsafe { *stats.add(i) += *v };
        }
    }
    unsafe { *out = XnCohJobList::of(jobs, buf, cap) };
}
