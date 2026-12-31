#![allow(unsafe_op_in_unsafe_fn)]
// C boundary of ResourceAuthority (Gfx domain) and of the Coherence host.
// - `gfx` and `coh` are separate mutexes. Lock order: `coh` before `gfx`, never the other way round.
// - `xn_ra_row_is_live`, `xn_ra_uav_owner_tag` and `xn_coh_is_page_covered` read atomics and take no lock.
// - No C callback runs with a lock held.
// - Effects that don't fit the caller's buffer spill to a Box<[T]>; none is dropped.
// - Compiled with -C panic=abort, so a panic never unwinds across extern "C".

use std::ffi::c_void;
use std::ptr;
use std::sync::atomic::{AtomicU32, AtomicU64, AtomicU8, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};

use crate::core::coherence::Coherence;
use crate::core::effects::Effect;
use crate::core::ids::{RowId, TexId};
use crate::core::ra::{ApplyOutput, RaError, RaStats, ResourceAuthority};
use crate::core::rows::LOCKFREE_ROW_CAP;
use crate::core::surface::{PlacedKey, ViewDesc};

pub struct XnRa {
    pub(crate) gfx: Mutex<ResourceAuthority>,
    pub(crate) coh: Mutex<Coherence>,
    pub(crate) covered_bits: Arc<[AtomicU64]>,
    pub(crate) sync_dirty: Arc<AtomicU8>,
    pub(crate) map_fence_active: Arc<AtomicU32>,
    pub(crate) lf_live_count: Arc<AtomicU32>,
    pub(crate) lf_live_gen: Arc<[AtomicU32]>,
    pub(crate) lf_live_uav: Arc<[AtomicU8]>,
    pub(crate) lf_uav_tag: Arc<[AtomicU32]>,
    pub(crate) lf_uav_area: Arc<[AtomicU64]>,
    pub(crate) lf_exact_census_seq: Arc<AtomicU64>,
    pub(crate) lf_current_frame: Arc<AtomicU64>,
    pub(crate) lf_row_census_seq: Arc<[AtomicU64]>,
    pub(crate) lf_row_real_frame: Arc<[AtomicU64]>,
    pub(crate) active_desc_censuses: Arc<AtomicU32>,
}

// Nesting depth of descriptor-heap censuses on this thread (`gfxDeviceTouchLiveDescRows`). It tells the scan's touches
// from real descriptor binds and copies (`CopyDescriptors*`), which other threads may do at the same time.
thread_local! {
    static IN_DESC_CENSUS: std::cell::Cell<u32> = const { std::cell::Cell::new(0) };
}

impl XnRa {
    #[inline]
    pub(crate) fn lock_coh(&self) -> MutexGuard<'_, Coherence> { self.coh.lock().unwrap_or_else(|e| e.into_inner()) }
    #[inline]
    pub(crate) fn lock_gfx(&self) -> MutexGuard<'_, ResourceAuthority> { self.gfx.lock().unwrap_or_else(|e| e.into_inner()) }
}

pub const XN_RA_OK: i32 = 0;
pub const XN_RA_ERR_NULL: i32 = -1;
pub const XN_RA_ERR_INVALID_TEX: i32 = -2;
pub const XN_RA_ERR_INVALID_ROW: i32 = -4;
pub const XN_RA_ERR_RETIRING: i32 = -5;
pub const XN_RA_ERR_ROW_FULL: i32 = -6;

pub const XN_RA_FX_PUBLISH_ROW: u32 = 4;
pub const XN_RA_FX_CLEAR_ROW: u32 = 5;

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct XnRaPlacedKey {
    pub va: u64,
    pub bytes: u64,
    pub width: u32,
    pub height: u32,
    pub format: u32,
    pub layout: u32,
    pub flags: u32,
    pub depth: u16,
    pub mips: u16,
    pub dim: u8,
    pub samples: u8,
    pub has_stencil: u8,
    pub _pad: [u8; 5],
}

impl From<XnRaPlacedKey> for PlacedKey {
    #[inline]
    fn from(k: XnRaPlacedKey) -> Self {
        PlacedKey {
            va: k.va,
            dim: k.dim,
            samples: k.samples,
            has_stencil: k.has_stencil != 0,
            width: k.width,
            height: k.height,
            depth: k.depth,
            mips: k.mips,
            format: k.format,
            layout: k.layout,
            flags: k.flags,
        }
    }
}

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct XnRaViewDesc {
    pub format: u32,
    pub view_type: u32,
    pub base_level: u16,
    pub levels: u16,
    pub base_slice: u16,
    pub slices: u16,
    pub is_stencil: u8,
    pub _pad: [u8; 3],
}

impl From<XnRaViewDesc> for ViewDesc {
    #[inline]
    fn from(v: XnRaViewDesc) -> Self {
        ViewDesc {
            format: v.format,
            view_type: v.view_type,
            base_level: v.base_level,
            levels: v.levels,
            base_slice: v.base_slice,
            slices: v.slices,
            is_stencil: v.is_stencil != 0,
        }
    }
}

/// `Effect` as C sees it (72 bytes).
#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnRaEffect {
    pub kind: u32,
    pub u32_a: u32,
    pub op_seq: u64,
    pub u64_a: u64,
    pub u64_b: u64,
    pub u64_c: u64,
    pub u32_b: u32,
    pub u32_c: u32,
    pub u32_d: u32,
    pub u32_e: u32,
    pub u32_f: u32,
    pub u16_a: u16,
    pub u16_b: u16,
    pub u16_c: u16,
    pub u16_d: u16,
    pub u8_a: u8,
    pub u8_b: u8,
    pub _pad: [u8; 2],
}

impl From<Effect> for XnRaEffect {
    fn from(e: Effect) -> Self {
        let mut x = XnRaEffect::default();
        match e {
            Effect::PublishRow { row, generation } => {
                x.kind = XN_RA_FX_PUBLISH_ROW;
                x.u32_a = row.0;
                x.u32_b = generation;
            }
            Effect::ClearRow { row, generation } => {
                x.kind = XN_RA_FX_CLEAR_ROW;
                x.u32_a = row.0;
                x.u32_b = generation;
            }
        }
        x
    }
}

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct XnRaOut {
    pub tex_id: u64,
    pub view_id: u64,
    pub wait_ticket: u64,
    pub sync_seq: u64,
    pub effects: *const XnRaEffect,
    pub overflow: *mut c_void,
    pub row_id: u32,
    pub row_gen: u32,
    pub fault_outcome: u32,
    pub count: u32,
    pub n_effects: u32,
    pub overflow_len: u32,
}

impl Default for XnRaOut {
    fn default() -> Self {
        XnRaOut {
            tex_id: 0,
            view_id: 0,
            wait_ticket: 0,
            sync_seq: 0,
            effects: ptr::null(),
            overflow: ptr::null_mut(),
            row_id: 0,
            row_gen: 0,
            fault_outcome: 0,
            count: 0,
            n_effects: 0,
            overflow_len: 0,
        }
    }
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct XnRaStats {
    pub live_surfaces: u32,
    pub resident_surfaces: u32,
    pub absent_surfaces: u32,
    pub pending_surfaces: u32,
    pub retiring_surfaces: u32,
    pub placed_entries: u32,
    pub live_rows: u32,
    pub _pad: u32,
    pub committed_ticket: u64,
    pub ended_ticket: u64,
}

impl From<RaStats> for XnRaStats {
    fn from(s: RaStats) -> Self {
        XnRaStats {
            live_surfaces: s.live_surfaces,
            resident_surfaces: 0,
            absent_surfaces: 0,
            pending_surfaces: 0,
            retiring_surfaces: s.retiring_surfaces,
            placed_entries: s.placed_entries,
            live_rows: s.live_rows,
            _pad: 0,
            committed_ticket: 0,
            ended_ticket: 0,
        }
    }
}

#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct XnRaPtrList {
    pub ptrs: *const u64,
    pub overflow: *mut c_void,
    pub count: u32,
    pub overflow_len: u32,
    pub extra_a: u32,
    pub extra_b: u32,
}

impl Default for XnRaPtrList {
    fn default() -> Self {
        XnRaPtrList {
            ptrs: ptr::null(),
            overflow: ptr::null_mut(),
            count: 0,
            overflow_len: 0,
            extra_a: 0,
            extra_b: 0,
        }
    }
}

#[inline]
fn err_code(e: RaError) -> i32 {
    match e {
        RaError::InvalidTexId(_) => XN_RA_ERR_INVALID_TEX,
        RaError::InvalidRow(_) => XN_RA_ERR_INVALID_ROW,
        RaError::RetiringSurface(_) => XN_RA_ERR_RETIRING,
        RaError::RowTableExhausted => XN_RA_ERR_ROW_FULL,
    }
}

unsafe fn write_out(
    out_ptr: *mut XnRaOut,
    fx_buf: *mut XnRaEffect,
    fx_cap: u32,
    res: ApplyOutput,
) {
    if out_ptr.is_null() {
        return;
    }
    let mut o = XnRaOut {
        tex_id: res.tex_id.0,
        view_id: 0,
        wait_ticket: 0,
        sync_seq: 0,
        effects: ptr::null(),
        overflow: ptr::null_mut(),
        row_id: res.row_id.0,
        row_gen: res.row_gen,
        fault_outcome: 0,
        count: 0,
        n_effects: res.effects.len() as u32,
        overflow_len: 0,
    };
    let n = res.effects.len();
    if n > 0 {
        if !fx_buf.is_null() && n <= fx_cap as usize {
            for (i, fx) in res.effects.into_iter().enumerate() {
                ptr::write(fx_buf.add(i), XnRaEffect::from(fx));
            }
            o.effects = fx_buf;
        } else {
            let boxed: Box<[XnRaEffect]> = res
                .effects
                .into_iter()
                .map(XnRaEffect::from)
                .collect::<Vec<_>>()
                .into_boxed_slice();
            let len = boxed.len() as u32;
            let raw = Box::into_raw(boxed) as *mut XnRaEffect;
            o.effects = raw;
            o.overflow = raw as *mut c_void;
            o.overflow_len = len;
        }
    }
    ptr::write(out_ptr, o);
}

unsafe fn write_ptr_list(
    out_ptr: *mut XnRaPtrList,
    stack_buf: *mut u64,
    stack_cap: u32,
    ptrs: Vec<u64>,
) {
    if out_ptr.is_null() {
        return;
    }
    let n = ptrs.len();
    let mut o = XnRaPtrList {
        ptrs: ptr::null(),
        overflow: ptr::null_mut(),
        count: n as u32,
        overflow_len: 0,
        extra_a: 0,
        extra_b: 0,
    };
    if n > 0 {
        if !stack_buf.is_null() && n <= stack_cap as usize {
            ptr::copy_nonoverlapping(ptrs.as_ptr(), stack_buf, n);
            o.ptrs = stack_buf;
        } else {
            let boxed: Box<[u64]> = ptrs.into_boxed_slice();
            let len = boxed.len() as u32;
            let raw = Box::into_raw(boxed) as *mut u64;
            o.ptrs = raw;
            o.overflow = raw as *mut c_void;
            o.overflow_len = len;
        }
    }
    ptr::write(out_ptr, o);
}

#[unsafe(no_mangle)]
pub extern "C" fn xn_ra_create(view_rows: u32) -> *mut XnRa {
    let ra = ResourceAuthority::new(view_rows as usize);
    let coh = Coherence::new();
    let covered_bits = Arc::clone(&coh.covered_bits);
    let sync_dirty = Arc::clone(&coh.sync_dirty);
    let map_fence_active = Arc::clone(&coh.map_fence_active);
    let lf_live_count = Arc::clone(&ra.rows.lf_live_count);
    let lf_live_gen = Arc::clone(&ra.rows.lf_live_gen);
    let lf_live_uav = Arc::clone(&ra.rows.lf_live_uav);
    let lf_uav_tag = Arc::clone(&ra.rows.lf_uav_tag);
    let lf_uav_area = Arc::clone(&ra.rows.lf_uav_area);
    let lf_exact_census_seq = Arc::clone(&ra.rows.lf_exact_census_seq);
    let lf_current_frame = Arc::clone(&ra.rows.lf_current_frame);
    let lf_row_census_seq = Arc::clone(&ra.rows.lf_row_census_seq);
    let lf_row_real_frame = Arc::clone(&ra.rows.lf_row_real_frame);
    let active_desc_censuses = Arc::clone(&ra.rows.active_desc_censuses);
    let boxed = Box::new(XnRa {
        gfx: Mutex::new(ra),
        coh: Mutex::new(coh),
        covered_bits,
        sync_dirty,
        map_fence_active,
        lf_live_count,
        lf_live_gen,
        lf_live_uav,
        lf_uav_tag,
        lf_uav_area,
        lf_exact_census_seq,
        lf_current_frame,
        lf_row_census_seq,
        lf_row_real_frame,
        active_desc_censuses,
    });
    Box::into_raw(boxed)
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_destroy(ra: *mut XnRa) {
    if !ra.is_null() {
        drop(Box::from_raw(ra));
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_set_row_capacity(ra: *mut XnRa, view_rows: u32) {
    if ra.is_null() {
        return;
    }
    let mut g = (*ra).gfx.lock().unwrap();
    g.set_row_capacity(view_rows as usize);
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_reset_gfx_domain(ra: *mut XnRa, new_view_rows: u32) {
    if ra.is_null() {
        return;
    }
    let mut g = (*ra).gfx.lock().unwrap();
    g.reset_gfx_domain(new_view_rows as usize);
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_out_free(out: *mut XnRaOut) {
    if out.is_null() {
        return;
    }
    let o = &mut *out;
    if !o.overflow.is_null() && o.overflow_len > 0 {
        let raw_slice = ptr::slice_from_raw_parts_mut(
            o.overflow as *mut XnRaEffect,
            o.overflow_len as usize,
        );
        drop(Box::from_raw(raw_slice));
    }
    o.effects = ptr::null();
    o.overflow = ptr::null_mut();
    o.n_effects = 0;
    o.overflow_len = 0;
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_ptr_list_free(list: *mut XnRaPtrList) {
    if list.is_null() {
        return;
    }
    let l = &mut *list;
    if !l.overflow.is_null() && l.overflow_len > 0 {
        let raw_slice =
            ptr::slice_from_raw_parts_mut(l.overflow as *mut u64, l.overflow_len as usize);
        drop(Box::from_raw(raw_slice));
    }
    l.ptrs = ptr::null();
    l.overflow = ptr::null_mut();
    l.count = 0;
    l.overflow_len = 0;
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_create_texture(
    ra: *mut XnRa,
    key: *const XnRaPlacedKey,
    writable: u8,
    _lazy: u8,
    _undefined_contents: u8,
    fx_buf: *mut XnRaEffect,
    fx_cap: u32,
    out: *mut XnRaOut,
) -> i32 {
    if ra.is_null() || key.is_null() {
        return XN_RA_ERR_NULL;
    }
    let k = *key;
    let res = {
        let mut g = (*ra).lock_gfx();
        g.create_texture(PlacedKey::from(k), k.bytes, writable != 0)
    };
    write_out(out, fx_buf, fx_cap, res);
    XN_RA_OK
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_bind_view_row(
    ra: *mut XnRa,
    tex_id: u64,
    view_desc: *const XnRaViewDesc,
    is_uav: u8,
    word1: u32,
    word3: u32,
    fx_buf: *mut XnRaEffect,
    fx_cap: u32,
    out: *mut XnRaOut,
) -> i32 {
    if ra.is_null() || out.is_null() {
        return XN_RA_ERR_NULL;
    }
    let vd = if view_desc.is_null() {
        ViewDesc::default()
    } else {
        ViewDesc::from(*view_desc)
    };
    let res = {
        let mut g = (*ra).lock_gfx();
        g.bind_view_row(TexId(tex_id), vd, is_uav != 0, word1, word3)
    };
    match res {
        Ok(ao) => {
            write_out(out, fx_buf, fx_cap, ao);
            XN_RA_OK
        }
        Err(e) => err_code(e),
    }
}

/// `ResourceAuthority::sibling_row`: `own` != 0 a new row of the view that `row` shows, else its shared row.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_sibling_row(
    ra: *mut XnRa,
    row: u32,
    expected_gen: u32,
    own: u8,
    fx_buf: *mut XnRaEffect,
    fx_cap: u32,
    out: *mut XnRaOut,
) -> i32 {
    if ra.is_null() || out.is_null() {
        return XN_RA_ERR_NULL;
    }
    let res = {
        let mut g = (*ra).lock_gfx();
        g.sibling_row(RowId(row), expected_gen, own != 0)
    };
    match res {
        Ok(ao) => {
            write_out(out, fx_buf, fx_cap, ao);
            XN_RA_OK
        }
        Err(e) => err_code(e),
    }
}

/// Rows made with `own`, those still being released included.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_own_row_count(ra: *const XnRa) -> u32 {
    if ra.is_null() {
        return 0;
    }
    (*ra).lock_gfx().own_row_count()
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_pin_target(ra: *mut XnRa, tex_id: u64) -> i32 {
    if ra.is_null() {
        return XN_RA_ERR_NULL;
    }
    let mut g = (*ra).lock_gfx();
    match g.pin_target(TexId(tex_id)) {
        Ok(()) => XN_RA_OK,
        Err(e) => err_code(e),
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_unpin_target(ra: *mut XnRa, tex_id: u64) -> i32 {
    if ra.is_null() {
        return XN_RA_ERR_NULL;
    }
    let mut g = (*ra).lock_gfx();
    match g.unpin_target(TexId(tex_id)) {
        Ok(()) => XN_RA_OK,
        Err(e) => err_code(e),
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_drop_row(
    ra: *mut XnRa,
    row: u32,
    expected_gen: u32,
    fx_buf: *mut XnRaEffect,
    fx_cap: u32,
    out: *mut XnRaOut,
) -> i32 {
    if ra.is_null() {
        return XN_RA_ERR_NULL;
    }
    let res = {
        let mut g = (*ra).lock_gfx();
        g.drop_row(RowId(row), expected_gen)
    };
    write_out(out, fx_buf, fx_cap, res);
    XN_RA_OK
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_exec_row_freed(
    ra: *mut XnRa,
    row: u32,
    generation: u32,
) -> i32 {
    if ra.is_null() {
        return XN_RA_ERR_NULL;
    }
    let mut g = (*ra).lock_gfx();
    g.exec_row_freed(RowId(row), generation);
    XN_RA_OK
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_release_texture(
    ra: *mut XnRa,
    tex_id: u64,
    fx_buf: *mut XnRaEffect,
    fx_cap: u32,
    out: *mut XnRaOut,
) -> i32 {
    if ra.is_null() {
        return XN_RA_ERR_NULL;
    }
    let res = {
        let mut g = (*ra).lock_gfx();
        g.release_texture(TexId(tex_id))
    };
    match res {
        Ok(ao) => {
            write_out(out, fx_buf, fx_cap, ao);
            XN_RA_OK
        }
        Err(e) => err_code(e),
    }
}

/// UAV owner tag, without a lock, for rows < LOCKFREE_ROW_CAP.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_uav_owner_tag(ra: *const XnRa, row: u32) -> u32 {
    if ra.is_null() || row == 0 {
        return 0;
    }
    let r = &*ra;
    let idx = row as usize;
    if idx < LOCKFREE_ROW_CAP {
        return r.lf_uav_tag[idx].load(Ordering::Acquire);
    }
    let g = r.gfx.lock().unwrap();
    g.uav_owner_tag(RowId(row))
}

/// What a shader store through row `row` can write. 1: `*out` says it; 0: not known (the whole texture). A row keeps its view until
/// the last ticket that uses it has ended, so this holds for a row that such a ticket reports.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_uav_area(ra: *const XnRa, row: u32, out: *mut crate::core::tex_jobs::CohArea) -> i32 {
    if ra.is_null() || out.is_null() || row == 0 || row as usize >= LOCKFREE_ROW_CAP { return 0; }
    let v = (&*ra).lf_uav_area[row as usize].load(Ordering::Acquire);
    if v == 0 { return 0; }
    *out = crate::core::tex_jobs::CohArea { levels: 1 << ((v & 0xff) - 1), slice: (v >> 8 & 0xffff) as u32, slices: (v >> 32) as u32 };
    1
}

/// Whether a row is live, without a lock, for rows < LOCKFREE_ROW_CAP.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_row_is_live(
    ra: *const XnRa,
    row: u32,
    expected_gen: u32,
    out_is_uav: *mut u8,
) -> i32 {
    if ra.is_null() || row == 0 || expected_gen == 0 {
        return 0;
    }
    let r = &*ra;
    let idx = row as usize;
    if idx < LOCKFREE_ROW_CAP {
        let g = r.lf_live_gen[idx].load(Ordering::Acquire);
        if g == expected_gen {
            if !out_is_uav.is_null() {
                *out_is_uav = r.lf_live_uav[idx].load(Ordering::Relaxed);
            }
            return 1;
        }
        return 0;
    }
    let g = r.gfx.lock().unwrap();
    match g.row_is_live(RowId(row), expected_gen) {
        Some(is_uav) => {
            if !out_is_uav.is_null() {
                *out_is_uav = u8::from(is_uav);
            }
            1
        }
        None => 0,
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_set_user_data(
    ra: *mut XnRa,
    tex_id: u64,
    user_tag: u32,
    user_ptr: u64,
) -> i32 {
    if ra.is_null() {
        return XN_RA_ERR_NULL;
    }
    let mut g = (*ra).gfx.lock().unwrap();
    match g.set_user_data(TexId(tex_id), user_tag, user_ptr) {
        Ok(()) => XN_RA_OK,
        Err(e) => err_code(e),
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_placed_lookup_pin(
    ra: *mut XnRa,
    key: *const XnRaPlacedKey,
    out_tex_id: *mut u64,
    out_user_ptr: *mut u64,
) -> i32 {
    if ra.is_null() || key.is_null() {
        return 0;
    }
    let mut g = (*ra).lock_gfx();
    if let Some((tid, ptr_val)) = g.placed_lookup_pin(PlacedKey::from(*key)) {
        if !out_tex_id.is_null() {
            *out_tex_id = tid.0;
        }
        if !out_user_ptr.is_null() {
            *out_user_ptr = ptr_val;
        }
        1
    } else {
        0
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_placed_register(
    ra: *mut XnRa,
    key: *const XnRaPlacedKey,
    tex_id: u64,
    user_ptr: u64,
    out_winner_tex_id: *mut u64,
    out_winner_ptr: *mut u64,
) -> i32 {
    if ra.is_null() || key.is_null() {
        return XN_RA_ERR_NULL;
    }
    let k = *key;
    let mut g = (*ra).lock_gfx();
    match g.placed_register(PlacedKey::from(k), TexId(tex_id), k.bytes, user_ptr) {
        Ok(None) => 1,
        Ok(Some((wid, wptr))) => {
            if !out_winner_tex_id.is_null() {
                *out_winner_tex_id = wid.0;
            }
            if !out_winner_ptr.is_null() {
                *out_winner_ptr = wptr;
            }
            0
        }
        Err(e) => err_code(e),
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_placed_unpin(ra: *mut XnRa, tex_id: u64) -> u64 {
    if ra.is_null() {
        return 0;
    }
    let mut g = (*ra).lock_gfx();
    g.placed_unpin(TexId(tex_id)).unwrap_or(0)
}

/// See include/xn_ra.h.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_placed_end(ra: *mut XnRa, tag: u32, consumer: *mut u64, out_ptrs: *mut u64, cap: u32) -> u32 {
    if ra.is_null() || consumer.is_null() || out_ptrs.is_null() {
        return 0;
    }
    let ptrs = (*ra).gfx.lock().unwrap().placed_end(tag, &mut *consumer, cap as usize);
    ptr::copy_nonoverlapping(ptrs.as_ptr(), out_ptrs, ptrs.len());
    ptrs.len() as u32
}

/// Publishes the watermarks of command lists being recorded and submitted. Takes `ra.gfx` only; the caller may hold
/// `gfxLock(d)`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_set_consumer_watermarks(
    ra: *mut XnRa,
    consumer_seq: u64,
    min_active_seq: u64,
) {
    if ra.is_null() {
        return;
    }
    let mut g = (*ra).lock_gfx();
    g.set_consumer_watermarks(consumer_seq, min_active_seq);
}

/// A descriptor-heap census begins on this thread (`gfxDeviceTouchLiveDescRows`). Touches made during it count as seen by
/// the census, not as real uses. No view rows are reclaimed while a census runs.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_desc_census_begin(ra: *const XnRa) {
    IN_DESC_CENSUS.with(|c| c.set(c.get().saturating_add(1)));
    if !ra.is_null() {
        (*ra).active_desc_censuses.fetch_add(1, Ordering::SeqCst);
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_desc_census_end(ra: *const XnRa) {
    if !ra.is_null() {
        let _ = (*ra)
            .active_desc_censuses
            .try_update(Ordering::SeqCst, Ordering::SeqCst, |v| {
                Some(v.saturating_sub(1))
            });
    }
    IN_DESC_CENSUS.with(|c| c.set(c.get().saturating_sub(1)));
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_touch_row(ra: *const XnRa, row: u32, expected_gen: u32) {
    if ra.is_null() || row == 0 || expected_gen == 0 {
        return;
    }
    let idx = row as usize;
    let r = &*ra;
    if idx < r.lf_live_gen.len() && r.lf_live_gen[idx].load(Ordering::Acquire) == expected_gen {
        if IN_DESC_CENSUS.with(|c| c.get() > 0) {
            let target_seq = r.lf_exact_census_seq.load(Ordering::Acquire).saturating_add(1);
            r.lf_row_census_seq[idx].fetch_max(target_seq, Ordering::Release);
        } else {
            let cur_frame = r.lf_current_frame.load(Ordering::Acquire);
            let cur_census = r.lf_exact_census_seq.load(Ordering::Acquire);
            r.lf_row_real_frame[idx].fetch_max(cur_frame, Ordering::Release);
            r.lf_row_census_seq[idx].fetch_max(cur_census, Ordering::Release);
        }
    }
}

/// The frame that is on now: what is touched from here on is stamped with it. Once a frame, or a row looks older than it is.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_note_frame(ra: *const XnRa, frame: u64) {
    if !ra.is_null() {
        (*ra).lf_current_frame.fetch_max(frame, Ordering::Release);
    }
}

/// An exact descriptor-heap census ended at `frame`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_note_exact_census(ra: *mut XnRa, frame: u64) -> u64 {
    if ra.is_null() {
        return 0;
    }
    let mut g = (*ra).lock_gfx();
    g.note_exact_census(frame)
}

/// Number of bound view rows, without a lock.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_live_row_count(ra: *const XnRa) -> u32 {
    if ra.is_null() {
        return 0;
    }
    (&*ra).lf_live_count.load(Ordering::Acquire)
}

/// Drops stale SRV view rows via `drop_row`; their resources and textures stay.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_reclaim_stale_rows(
    ra: *mut XnRa,
    now_frame: u64,
    min_stale_frames: u32,
    min_missed_censuses: u32,
    max_drop: u32,
    allow_general: u32,
    fx_buf: *mut XnRaEffect,
    fx_cap: u32,
    out: *mut XnRaOut,
    out_superseded: *mut u32,
    out_general: *mut u32,
) -> i32 {
    if ra.is_null() {
        return XN_RA_ERR_NULL;
    }
    let (ao, st) = {
        let mut g = (*ra).lock_gfx();
        g.reclaim_stale_view_rows(
            now_frame,
            min_stale_frames as u64,
            min_missed_censuses as u64,
            max_drop as usize,
            allow_general != 0,
        )
    };
    if !out_superseded.is_null() {
        *out_superseded = st.superseded_dropped;
    }
    if !out_general.is_null() {
        *out_general = st.general_dropped;
    }
    write_out(out, fx_buf, fx_cap, ao);
    XN_RA_OK
}

/// `ResourceAuthority::reclaim_own_rows`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_reclaim_own_rows(
    ra: *mut XnRa,
    now_frame: u64,
    min_stale_frames: u32,
    min_missed_censuses: u32,
    max_drop: u32,
    fx_buf: *mut XnRaEffect,
    fx_cap: u32,
    out: *mut XnRaOut,
    out_dropped: *mut u32,
) -> i32 {
    if ra.is_null() || out_dropped.is_null() {
        return XN_RA_ERR_NULL;
    }
    let (ao, n) = {
        let mut g = (*ra).lock_gfx();
        g.reclaim_own_rows(now_frame, min_stale_frames as u64, min_missed_censuses as u64, max_drop as usize)
    };
    *out_dropped = n;
    write_out(out, fx_buf, fx_cap, ao);
    XN_RA_OK
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_placed_evict_range(
    ra: *mut XnRa,
    va: u64,
    bytes: u64,
    stack_buf: *mut u64,
    stack_cap: u32,
    out: *mut XnRaPtrList,
) -> i32 {
    if ra.is_null() {
        return XN_RA_ERR_NULL;
    }
    let ptrs = {
        let mut g = (*ra).gfx.lock().unwrap();
        g.placed_evict_range(va, bytes)
    };
    write_ptr_list(out, stack_buf, stack_cap, ptrs);
    XN_RA_OK
}

/// Evicts placed textures after `XMemMapPhysicalPages` or `XMemMapPhysicalPagesScatter` unmapped `[va, va + bytes)`.
/// First looks for an overlap under `gfx` alone, then locks `coh` before `gfx`. Only fully unmapped, unpinned, read-only
/// placements go: a partly unmapped sparse BC texture or one with an active consumer stays.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_placed_evict_unmapped_range(
    ra: *mut XnRa,
    va: u64,
    bytes: u64,
    stack_buf: *mut u64,
    stack_cap: u32,
    out: *mut XnRaPtrList,
) -> i32 {
    if ra.is_null() {
        return XN_RA_ERR_NULL;
    }
    if bytes == 0 {
        write_ptr_list(out, stack_buf, stack_cap, Vec::new());
        return XN_RA_OK;
    }
    let has_overlap = {
        let g = (*ra).lock_gfx();
        g.has_placed_overlap(va, bytes)
    };
    if !has_overlap {
        write_ptr_list(out, stack_buf, stack_cap, Vec::new());
        return XN_RA_OK;
    }
    let hi = va.saturating_add(bytes);
    let ptrs = {
        let coh = (*ra).lock_coh();
        let mut g = (*ra).lock_gfx();
        g.placed_evict_unmapped_range(va, bytes, |user_tag, fully_contained| {
            crate::core::ra::coh_can_evict_on_unmap(&coh, user_tag, va, hi, fully_contained)
        })
    };
    write_ptr_list(out, stack_buf, stack_cap, ptrs);
    XN_RA_OK
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_placed_drain_all(
    ra: *mut XnRa,
    stack_buf: *mut u64,
    stack_cap: u32,
    out: *mut XnRaPtrList,
) -> i32 {
    if ra.is_null() {
        return XN_RA_ERR_NULL;
    }
    let ptrs = {
        let mut g = (*ra).gfx.lock().unwrap();
        g.placed_drain_all()
    };
    write_ptr_list(out, stack_buf, stack_cap, ptrs);
    XN_RA_OK
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_stats(ra: *const XnRa, out: *mut XnRaStats) -> i32 {
    if ra.is_null() || out.is_null() {
        return XN_RA_ERR_NULL;
    }
    let g = (*ra).gfx.lock().unwrap();
    ptr::write(out, XnRaStats::from(g.stats()));
    XN_RA_OK
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_ra_assert_invariants(ra: *const XnRa) -> i32 {
    if ra.is_null() {
        return XN_RA_ERR_NULL;
    }
    let g = (*ra).gfx.lock().unwrap();
    g.assert_invariants();
    XN_RA_OK
}

#[cfg(test)]
mod w13f_ffi_tests {
    use super::*;
    use crate::core::surface::MEM_PAGE;

    fn mk_ckey(va: u64, fmt: u32, npages: u64) -> XnRaPlacedKey {
        XnRaPlacedKey {
            va,
            bytes: npages * MEM_PAGE,
            dim: 3,
            samples: 1,
            has_stencil: 0,
            _pad: [0; 5],
            width: 256,
            height: 256,
            depth: 1,
            mips: 1,
            format: fmt,
            layout: 0,
            flags: 0,
        }
    }

    #[test]
    fn ffi_census_touch_live_row_count_and_reclaim_stale_rows() {
        unsafe {
            let ra = xn_ra_create(64);
            assert_eq!(xn_ra_live_row_count(ra), 0);

            let mut fx = [XnRaEffect::default(); 8];
            let mut out = XnRaOut::default();
            let k = mk_ckey(0x98_0000_0000, 98, 1);
            assert_eq!(xn_ra_create_texture(ra, &k, 0, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
            let tid = out.tex_id;
            xn_ra_out_free(&mut out);

            // 4 mip SRV rows and 1 UAV row.
            let mut rows = Vec::new();
            for lvl in 0u16..5 {
                let vd = XnRaViewDesc {
                    format: 98,
                    view_type: 2,
                    base_level: lvl,
                    levels: 1,
                    base_slice: 0,
                    slices: 1,
                    is_stencil: 0,
                    _pad: [0; 3],
                };
                let is_uav = u8::from(lvl == 4);
                assert_eq!(
                    xn_ra_bind_view_row(ra, tid, &vd, is_uav, lvl as u32, 0, fx.as_mut_ptr(), 8, &mut out),
                    XN_RA_OK
                );
                rows.push((out.row_id, out.row_gen));
                xn_ra_out_free(&mut out);
            }
            assert_eq!(xn_ra_live_row_count(ra), 5);

            // 3 exact censuses that see only mip 0.
            for step in 1u64..=3 {
                xn_ra_desc_census_begin(ra);
                xn_ra_touch_row(ra, rows[0].0, rows[0].1);
                xn_ra_desc_census_end(ra);
                assert_eq!(xn_ra_note_exact_census(ra, step * 30), step);
            }
            // A real touch of mip 1 at frame 90 protects it with min_stale_frames=60.
            xn_ra_touch_row(ra, rows[1].0, rows[1].1);

            let (mut sup, mut gen_cnt) = (0u32, 0u32);
            assert_eq!(
                xn_ra_reclaim_stale_rows(ra, 90, 60, 3, 64, 0, fx.as_mut_ptr(), 8, &mut out, &mut sup, &mut gen_cnt),
                XN_RA_OK
            );
            // Only mips 2 and 3 go. Mip 0 (seen), mip 1 (touched) and mip 4 (UAV) stay.
            assert_eq!(sup, 2);
            assert_eq!(gen_cnt, 0);
            assert_eq!(out.n_effects, 2);
            assert_eq!(xn_ra_live_row_count(ra), 3);
            let cleared = std::slice::from_raw_parts(out.effects, out.n_effects as usize);
            let mut cleared_rows: Vec<(u32, u32)> = cleared
                .iter()
                .map(|e| {
                    assert_eq!(e.kind, XN_RA_FX_CLEAR_ROW);
                    (e.u32_a, e.u32_b)
                })
                .collect();
            xn_ra_out_free(&mut out);
            for &(r, g) in &cleared_rows {
                assert_eq!(xn_ra_exec_row_freed(ra, r, g), XN_RA_OK);
            }
            cleared_rows.sort_unstable();
            let mut expect = vec![rows[2], rows[3]];
            expect.sort_unstable();
            assert_eq!(cleared_rows, expect);

            assert_eq!(xn_ra_row_is_live(ra, rows[0].0, rows[0].1, ptr::null_mut()), 1);
            assert_eq!(xn_ra_row_is_live(ra, rows[1].0, rows[1].1, ptr::null_mut()), 1);
            assert_eq!(xn_ra_row_is_live(ra, rows[4].0, rows[4].1, ptr::null_mut()), 1);
            assert_eq!(xn_ra_assert_invariants(ra), XN_RA_OK);
            xn_ra_destroy(ra);
        }
    }

    #[test]
    fn ffi_active_census_exclusion_and_real_touch_census_watermark() {
        unsafe {
            let ra = xn_ra_create(64);
            let mut fx = [XnRaEffect::default(); 8];
            let mut out = XnRaOut::default();
            let k = mk_ckey(0x99_0000_0000, 98, 1);
            assert_eq!(xn_ra_create_texture(ra, &k, 0, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
            let tid = out.tex_id;
            xn_ra_out_free(&mut out);

            let mut rows = Vec::new();
            for lvl in 0u16..3 {
                let vd = XnRaViewDesc {
                    format: 98,
                    view_type: 2,
                    base_level: lvl,
                    levels: 1,
                    base_slice: 0,
                    slices: 1,
                    is_stencil: 0,
                    _pad: [0; 3],
                };
                assert_eq!(
                    xn_ra_bind_view_row(ra, tid, &vd, 0, lvl as u32, 0, fx.as_mut_ptr(), 8, &mut out),
                    XN_RA_OK
                );
                rows.push((out.row_id, out.row_gen));
                xn_ra_out_free(&mut out);
            }

            // 4 exact censuses that see only row 0.
            for step in 1u64..=4 {
                xn_ra_desc_census_begin(ra);
                xn_ra_touch_row(ra, rows[0].0, rows[0].1);
                xn_ra_desc_census_end(ra);
                assert_eq!(xn_ra_note_exact_census(ra, step * 50), step);
            }

            // A touch outside a census protects row 1 even with min_stale_frames=0.
            xn_ra_touch_row(ra, rows[1].0, rows[1].1);
            let ra_ref = &*ra;
            assert_eq!(
                ra_ref.lf_row_census_seq[rows[1].0 as usize].load(Ordering::Acquire),
                4,
                "real non-census xn_ra_touch_row must stamp lf_row_census_seq to exact_census_seq"
            );

            // While a census is active, nothing is reclaimed.
            xn_ra_desc_census_begin(ra);
            assert_eq!(ra_ref.active_desc_censuses.load(Ordering::SeqCst), 1);
            let (mut sup, mut gen_cnt) = (99u32, 99u32);
            assert_eq!(
                xn_ra_reclaim_stale_rows(ra, 500, 0, 1, 64, 1, fx.as_mut_ptr(), 8, &mut out, &mut sup, &mut gen_cnt),
                XN_RA_OK
            );
            assert_eq!(sup, 0, "active census must block Pass 1 reclamation");
            assert_eq!(gen_cnt, 0, "active census must block Pass 2/emergency reclamation");
            assert_eq!(out.n_effects, 0);
            xn_ra_out_free(&mut out);

            // Nested begin/end protects until the outermost end.
            xn_ra_desc_census_begin(ra);
            xn_ra_desc_census_end(ra);
            assert_eq!(ra_ref.active_desc_censuses.load(Ordering::SeqCst), 1);
            assert_eq!(
                xn_ra_reclaim_stale_rows(ra, 500, 0, 1, 64, 1, fx.as_mut_ptr(), 8, &mut out, &mut sup, &mut gen_cnt),
                XN_RA_OK
            );
            assert_eq!(sup + gen_cnt, 0);
            xn_ra_out_free(&mut out);

            // Afterwards only row 2 goes.
            xn_ra_desc_census_end(ra);
            assert_eq!(ra_ref.active_desc_censuses.load(Ordering::SeqCst), 0);
            assert_eq!(
                xn_ra_reclaim_stale_rows(ra, 500, 0, 3, 64, 0, fx.as_mut_ptr(), 8, &mut out, &mut sup, &mut gen_cnt),
                XN_RA_OK
            );
            assert_eq!(sup, 1, "only stale untouched row 2 should be reclaimed");
            assert_eq!(gen_cnt, 0);
            assert_eq!(out.n_effects, 1);
            let cleared = *out.effects;
            assert_eq!(cleared.kind, XN_RA_FX_CLEAR_ROW);
            assert_eq!((cleared.u32_a, cleared.u32_b), rows[2]);
            xn_ra_out_free(&mut out);
            assert_eq!(xn_ra_exec_row_freed(ra, rows[2].0, rows[2].1), XN_RA_OK);
            assert_eq!(xn_ra_row_is_live(ra, rows[0].0, rows[0].1, ptr::null_mut()), 1);
            assert_eq!(xn_ra_row_is_live(ra, rows[1].0, rows[1].1, ptr::null_mut()), 1);
            assert_eq!(xn_ra_assert_invariants(ra), XN_RA_OK);
            xn_ra_destroy(ra);
        }
    }
}
