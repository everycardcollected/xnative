use std::mem::{offset_of, size_of};
use std::sync::atomic::Ordering;

use crate::core::coherence::{
    CohConvertJob, CohLayout, CohTexAll, CohTexLevel, CohTexPlane, Coherence, PartState,
};
use crate::core::effects::Effect;
use crate::core::ids::{RowId, TexId};
use crate::core::ra::{RaError, ResourceAuthority};
use crate::core::rows::LOCKFREE_ROW_CAP;
use crate::core::surface::{PlacedKey, ViewDesc, MEM_PAGE};
use crate::coh_ffi::{
    xn_coh_add_ex, xn_coh_changes_free, xn_coh_current_begin, xn_coh_current_finish,
    xn_coh_emit_jobs_batch, xn_coh_gone_free, xn_coh_has_sync_work, xn_coh_is_page_covered,
    xn_coh_jobs_free, xn_coh_marks_free, xn_coh_old_items_free, xn_coh_reap_dead,
    xn_coh_remove, xn_coh_sync_begin, xn_coh_sync_one_mips,
    xn_coh_take_ready_gone, xn_coh_unpin_stor, XnCohChange, XnCohChangeList, XnCohConvertJob,
    XnCohGone, XnCohGoneList, XnCohJobList, XnCohLayout, XnCohMark, XnCohMarkList, XnCohOldItem,
    XnCohOldItemList, XnCohRange,
};
use crate::ffi::{
    xn_ra_assert_invariants, xn_ra_bind_view_row, xn_ra_create,
    xn_ra_create_texture, xn_ra_destroy, xn_ra_drop_row, xn_ra_exec_row_freed, xn_ra_out_free,
        xn_ra_release_texture, xn_ra_row_is_live,
    xn_ra_set_user_data, xn_ra_uav_owner_tag, XnRaEffect, XnRaOut, XnRaPlacedKey,     XnRaViewDesc, XN_RA_FX_CLEAR_ROW, XN_RA_FX_PUBLISH_ROW, XN_RA_OK,
};

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 {
        let mut x = self.0;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        self.0 = x;
        x
    }
    fn range(&mut self, n: usize) -> usize {
        (self.next() as usize) % n
    }
}

fn key_at(va: u64, fmt: u32) -> PlacedKey {
    PlacedKey {
        va,
        dim: 3,
        samples: 1,
        has_stencil: false,
        width: 256,
        height: 256,
        depth: 1,
        mips: 1,
        format: fmt,
        layout: 0,
        flags: 0,
    }
}

fn c_key_at(va: u64, fmt: u32) -> XnRaPlacedKey {
    XnRaPlacedKey {
        va,
        bytes: MEM_PAGE,
        width: 256,
        height: 256,
        format: fmt,
        layout: 0,
        flags: 0,
        depth: 1,
        mips: 1,
        dim: 3,
        samples: 1,
        has_stencil: 0,
        _pad: [0; 5],
    }
}

fn c_vd() -> XnRaViewDesc {
    XnRaViewDesc {
        format: 87,
        view_type: 2,
        base_level: 0,
        levels: 1,
        base_slice: 0,
        slices: 1,
        is_stencil: 0,
        _pad: [0; 3],
    }
}

#[test]
fn test_row_lifecycle_and_exec_row_freed_gates_reuse() {
    let mut ra = ResourceAuthority::new(2); // only 1 usable row (index 1)
    let t = ra.create_texture(key_at(0x1_0000_0000, 87), MEM_PAGE, false).tex_id;
    let vd0 = ViewDesc { format: 87, view_type: 2, base_level: 0, levels: 1, base_slice: 0, slices: 1, is_stencil: false };
    let vd1 = ViewDesc { base_level: 1, ..vd0 };
    let b1 = ra.bind_view_row(t, vd0, false, 1, 2).unwrap();
    assert_eq!(b1.row_id, RowId(1));
    assert_eq!(b1.row_gen, 1);
    assert_eq!(b1.effects, vec![Effect::PublishRow { row: RowId(1), generation: 1 }]);
    assert_eq!(ra.rows.lf_live_gen[1].load(Ordering::Acquire), 1);

    // An existing view is found even in a full table, without a PublishRow effect.
    let b1_dup = ra.bind_view_row(t, vd0, false, 1, 2).unwrap();
    assert_eq!(b1_dup.row_id, RowId(1));
    assert_eq!(b1_dup.row_gen, 1);
    assert!(b1_dup.effects.is_empty());

    // A new view finds no row until exec says that one is free.
    assert_eq!(ra.bind_view_row(t, vd1, false, 1, 2).unwrap_err(), RaError::RowTableExhausted);

    // Copy, then one drop: the row stays live.
    ra.copy_row(b1.row_id, b1.row_gen).unwrap();
    let d1 = ra.drop_row(b1.row_id, b1.row_gen);
    assert!(d1.effects.is_empty());
    assert_eq!(ra.row_is_live(b1.row_id, b1.row_gen), Some(false));

    // The last drop makes it Releasing, forgets the view and emits ClearRow; the row still can't be used again.
    let d2 = ra.drop_row(b1.row_id, b1.row_gen);
    assert_eq!(d2.effects, vec![Effect::ClearRow { row: RowId(1), generation: 1 }]);
    assert_eq!(ra.row_is_live(b1.row_id, b1.row_gen), None);
    assert_eq!(ra.rows.lf_live_gen[1].load(Ordering::Acquire), 0);
    assert_eq!(ra.bind_view_row(t, vd0, false, 1, 2).unwrap_err(), RaError::RowTableExhausted);

    // exec_row_freed with a wrong generation is ignored.
    ra.exec_row_freed(b1.row_id, 99);
    assert_eq!(ra.bind_view_row(t, vd0, false, 1, 2).unwrap_err(), RaError::RowTableExhausted);

    // The right one frees the row; its next use has a new generation.
    ra.exec_row_freed(b1.row_id, 1);
    let b2 = ra.bind_view_row(t, vd0, true, 1, 2).unwrap();
    assert_eq!(b2.row_id, RowId(1));
    assert_eq!(b2.row_gen, 2);
    assert_eq!(b2.effects, vec![Effect::PublishRow { row: RowId(1), generation: 2 }]);
    assert_eq!(ra.row_is_live(b2.row_id, 2), Some(true));
    ra.assert_invariants();
}

#[test]
fn test_transactional_row_exhaustion_leaves_zero_partial_mutations() {
    let mut ra = ResourceAuthority::new(2);
    let t = ra.create_texture(key_at(0x1_0000_0000, 87), MEM_PAGE, false).tex_id;
    let vd0 = ViewDesc { format: 87, view_type: 2, base_level: 0, levels: 1, base_slice: 0, slices: 1, is_stencil: false };
    let vd1 = ViewDesc { base_level: 1, ..vd0 };
    let b1 = ra.bind_view_row(t, vd0, false, 0, 0).unwrap();
    assert_eq!(ra.surface(t).unwrap().rows.len(), 1);

    let err = ra.bind_view_row(t, vd1, false, 0, 0).unwrap_err();
    assert_eq!(err, RaError::RowTableExhausted);
    assert_eq!(ra.surface(t).unwrap().rows.len(), 1);
    assert_eq!(ra.stats().live_rows, 1);
    ra.drop_row(b1.row_id, b1.row_gen);
    ra.exec_row_freed(b1.row_id, b1.row_gen);
    ra.assert_invariants();
}

#[test]
fn test_placed_pin_prevents_concurrent_evict_uaf() {
    let mut ra = ResourceAuthority::new(16);
    let k = key_at(0x2_0000_0000, 87);
    let t = ra.create_texture(k, MEM_PAGE, false).tex_id;
    assert_eq!(ra.placed_register(k, t, MEM_PAGE, 0xDEAD_BEEF).unwrap(), None);
    // Registered with placed_pins == 1: evict_range must not hand back user_ptr yet.
    let ev = ra.placed_evict_range(0x2_0000_0000, MEM_PAGE);
    assert!(ev.is_empty());
    // The lookup misses: it has left placed_map.
    assert!(ra.placed_lookup_pin(k).is_none());
    // The last unpin returns the deferred user_ptr for its COM Release.
    assert_eq!(ra.placed_unpin(t), Some(0xDEAD_BEEF));
    assert_eq!(ra.placed_unpin(t), None);
    ra.assert_invariants();
}

#[test]
fn test_placed_drain_all_respects_pins() {
    let mut ra = ResourceAuthority::new(16);
    let k1 = key_at(0x2_0000_0000, 87);
    let k2 = key_at(0x2_0001_0000, 87);
    let t1 = ra.create_texture(k1, MEM_PAGE, false).tex_id;
    let t2 = ra.create_texture(k2, MEM_PAGE, false).tex_id;
    ra.placed_register(k1, t1, MEM_PAGE, 0x1111).unwrap();
    ra.placed_register(k2, t2, MEM_PAGE, 0x2222).unwrap();
    // Unpin t1 only; keep t2 pinned.
    assert_eq!(ra.placed_unpin(t1), None);
    let drained = ra.placed_drain_all();
    assert_eq!(drained, vec![0x1111]);
    assert_eq!(ra.placed_unpin(t2), Some(0x2222));
    ra.assert_invariants();
}

#[test]
fn test_placed_register_preserves_surface_key_has_stencil() {
    let mut ra = ResourceAuthority::new(16);
    let mut sk = key_at(0x3_0000_0000, 44);
    sk.has_stencil = true;
    let t = ra.create_texture(sk, MEM_PAGE, true).tex_id;
    let pk = key_at(0x3_0000_0000, 44); // key with has_stencil=false
    ra.placed_register(pk, t, MEM_PAGE, 0xCAFE).unwrap();
    assert!(ra.surface(t).unwrap().key.has_stencil);
    assert_eq!(ra.placed_unpin(t), None);
    ra.assert_invariants();
}

#[test]
fn test_uav_owner_tag_survives_releasing_until_exec_row_freed() {
    unsafe {
        let ra = xn_ra_create(16);
        let k = c_key_at(0x5_0000_0000, 87);
        let vd = XnRaViewDesc { base_level: 3, levels: 1, base_slice: 2, slices: 5, ..c_vd() };
        let mut fx = [XnRaEffect::default(); 8];
        let mut out = XnRaOut::default();
        assert_eq!(xn_ra_create_texture(ra, &k, 1, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        let tid = out.tex_id;
        xn_ra_out_free(&mut out);

        assert_eq!(xn_ra_set_user_data(ra, tid, 4242, 0), XN_RA_OK);
        assert_eq!(xn_ra_bind_view_row(ra, tid, &vd, 1, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        let row = out.row_id;
        let row_gen = out.row_gen;
        xn_ra_out_free(&mut out);

        assert_eq!(xn_ra_uav_owner_tag(ra, row), 4242);
        let mut is_uav = 0u8;
        assert_eq!(xn_ra_row_is_live(ra, row, row_gen, &mut is_uav), 1);
        assert_eq!(is_uav, 1);

        // Release the texture while the row is live: the row goes Releasing, its tag must stay.
        assert_eq!(xn_ra_release_texture(ra, tid, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        assert_eq!(out.n_effects, 1);
        assert_eq!((*out.effects).kind, XN_RA_FX_CLEAR_ROW);
        xn_ra_out_free(&mut out);

        assert_eq!(xn_ra_row_is_live(ra, row, row_gen, &mut is_uav), 0);
        assert_eq!(xn_ra_uav_owner_tag(ra, row), 4242);
        // ... and what a shader still running can write through it: the view's level and slices.
        let mut area = crate::core::tex_jobs::CohArea::default();
        assert_eq!(crate::ffi::xn_ra_uav_area(ra, row, &mut area), 1);
        assert_eq!(area, crate::core::tex_jobs::CohArea { levels: 1 << 3, slice: 2, slices: 5 });
        // Once exec says that the row is free, the tag clears and the surface goes.
        assert_eq!(xn_ra_exec_row_freed(ra, row, row_gen), XN_RA_OK);
        assert_eq!(xn_ra_uav_owner_tag(ra, row), 0);
        assert_eq!(xn_ra_assert_invariants(ra), XN_RA_OK);
        xn_ra_destroy(ra);
    }
}

#[test]
fn test_ffi_overflow() {
    unsafe {
        let ra = xn_ra_create(32);
        let k = c_key_at(0x6_0000_0000, 87);
        let vd = c_vd();
        let mut fx = [XnRaEffect::default(); 2]; // small, so that the effects spill into a Box
        let mut out = XnRaOut::default();
        assert_eq!(xn_ra_create_texture(ra, &k, 0, 0, 0, fx.as_mut_ptr(), 2, &mut out), XN_RA_OK);
        let tid = out.tex_id;
        xn_ra_out_free(&mut out);

        let mut rows = Vec::new();
        let mut gens = Vec::new();
        for i in 0u16..6 {
            let mut vdi = vd;
            vdi.base_level = i;
            assert_eq!(xn_ra_bind_view_row(ra, tid, &vdi, 0, 0, 0, fx.as_mut_ptr(), 2, &mut out), XN_RA_OK);
            assert_eq!(out.n_effects, 1);
            assert_eq!((*out.effects).kind, XN_RA_FX_PUBLISH_ROW);
            rows.push(out.row_id);
            gens.push(out.row_gen);
            xn_ra_out_free(&mut out);
        }

        // Release with 6 bound rows and room for 2 effects.
        assert_eq!(xn_ra_release_texture(ra, tid, fx.as_mut_ptr(), 2, &mut out), XN_RA_OK);
        assert_eq!(out.n_effects, 6);
        assert!(!out.overflow.is_null());
        xn_ra_out_free(&mut out);

        for i in 0..6 {
            assert_eq!(xn_ra_exec_row_freed(ra, rows[i], gens[i]), XN_RA_OK);
        }
        assert_eq!(xn_ra_assert_invariants(ra), XN_RA_OK);
        xn_ra_destroy(ra);
    }
}

/// One storage of one 64 KiB slot on page `page` with exec handle `handle`. Returns (tex_id, stor_id).
unsafe fn h_one_slot(ra: *mut crate::ffi::XnRa, handle: u32, page: u32) -> (u32, u32) {
    let lay = XnCohLayout {
        va: 0x1_0000_0000 + page as u64 * MEM_PAGE,
        bytes: MEM_PAGE,
        plane_at: [0, 0],
        plane_bytes: [MEM_PAGE, 0],
        meta_at: [0, 0],
        meta_bytes: [0, 0],
        mode: 0,
        dim: 2,
        width: 256,
        height: 64,
        depth: 1,
        levels: 1,
        slices: 1,
        format: 87,
        planes: 1,
        nmeta: 0,
        family: 1,
        plane0_e: 2,
        plane0_block: 1,
        _pad: [0; 3],
    };
    let mut tex_all = CohTexAll::default();
    tex_all.planes = 1;
    tex_all.bytes = MEM_PAGE;
    tex_all.plane[0] = CohTexPlane { at: 0, slab: MEM_PAGE, bytes: MEM_PAGE, eq: 1, e: 2, log2: 12, bw: 5, bh: 5, bd: 0, block: 1, tail: 1, levels: 1, slabs: 1, level: [CohTexLevel::default(); 15] };
    tex_all.plane[0].level[0] = CohTexLevel { base: 0, bytes: MEM_PAGE, pitch: 8, tx: 0, ty: 0, w: 256, h: 64, d: 1, row: 1024, in_tail: 0, tail_bytes: 0 };
    let pages = [page];
    let (mut tex_id, mut stor_id, mut fresh) = (0u32, 0u32, 0u8);
    assert_eq!(xn_coh_add_ex(ra, &lay, &tex_all, handle, 0, 0, pages.as_ptr(), 1, 0, &mut tex_id, &mut stor_id, &mut fresh), 0);
    (tex_id, stor_id)
}

/// The query lists exactly the parts in Both without a job, with their spans, and the slot's counter moves when a part's
/// state or job changes.
#[test]
fn test_h_parts_lists_the_claimed_parts() {
    unsafe {
        let ra = xn_ra_create(16);
        let (tid555, _) = h_one_slot(ra, 555, 77);
        let mut buf = [crate::coh_ffi::XnCohHPart::default(); 8];
        let mut found = 0i32;
        assert_eq!(crate::coh_ffi::xn_coh_h_parts(ra, 999, 0, buf.as_mut_ptr(), 8, &mut found), 0);
        assert_eq!(found, 0);
        {
            let mut g = (*ra).coh.lock().unwrap();
            let active_stamp = g.handed_seq().wrapping_add(1);
            g.h_set(555, 0, 0, PartState::Both, 0);
            g.h_set(555, 0, 1, PartState::Both, active_stamp.wrapping_add(5)); // an old, finished stamp: listed
            g.h_set(555, 0, 2, PartState::Both, active_stamp); // the stamp of the sync in progress: not listed
            g.h_set(555, 0, 3, PartState::Gpu, 0);
        }
        let n = crate::coh_ffi::xn_coh_h_parts(ra, 555, 0, buf.as_mut_ptr(), 8, &mut found);
        assert_eq!((n, found), (2, 1));
        assert_eq!((buf[0].part, buf[0].lo, buf[0].hi, buf[0].page, buf[0].stor_va), (0, 0, 16384, 77, 0x1_0000_0000 + 77 * MEM_PAGE));
        assert_eq!((buf[1].part, buf[1].lo, buf[1].hi), (1, 16384, 32768));
        // `first` skips; the count is from `first` on.
        assert_eq!(crate::coh_ffi::xn_coh_h_parts(ra, 555, 1, buf.as_mut_ptr(), 8, &mut found), 1);
        assert_eq!(buf[0].part, 1);
        let s0 = crate::coh_ffi::xn_coh_h_seq(ra, 555, 0);
        assert_eq!(s0, buf[0].seq);
        (*ra).coh.lock().unwrap().h_set(555, 0, 3, PartState::Both, 0);
        let s1 = crate::coh_ffi::xn_coh_h_seq(ra, 555, 0);
        assert!(s1 > s0, "the counter moved ({s0} -> {s1})");
        assert_eq!(crate::coh_ffi::xn_coh_h_parts(ra, 555, 0, buf.as_mut_ptr(), 8, &mut found), 3);
        assert_eq!(crate::coh_ffi::xn_coh_h_seq(ra, 999, 0), 0);
        // Handles: only storages with a Both part, ascending, above `after`.
        let _ = h_one_slot(ra, 554, 79);
        let mut hb = [0u32; 4];
        assert_eq!(crate::coh_ffi::xn_coh_h_handles(ra, 0, hb.as_mut_ptr(), 4), 1);
        assert_eq!(hb[0], 555);
        (*ra).coh.lock().unwrap().h_set(554, 0, 0, PartState::Both, 0);
        assert_eq!(crate::coh_ffi::xn_coh_h_handles(ra, 0, hb.as_mut_ptr(), 4), 2);
        assert_eq!(&hb[..2], &[554, 555]);
        assert_eq!(crate::coh_ffi::xn_coh_h_handles(ra, 554, hb.as_mut_ptr(), 4), 1);
        // The jobs are the texture -> guest jobs of jobs_range_area, and asking for them counts nothing.
        let va = 0x1_0000_0000u64 + 77 * MEM_PAGE;
        let c0 = (*ra).coh.lock().unwrap().counts();
        let mut hj = [crate::coh_ffi::XnCohConvertJob::default(); 16];
        let nh = crate::coh_ffi::xn_coh_h_jobs(ra, 555, va, va + 32768, hj.as_mut_ptr(), 16);
        assert!(nh > 0 && nh <= 16);
        assert_eq!((*ra).coh.lock().unwrap().counts(), c0);
        let want = (*ra).coh.lock().unwrap().jobs_range_area(tid555, &[], va, va + 32768, true);
        assert_eq!(&hj[..nh as usize], &want[..]);
        assert_eq!(crate::coh_ffi::xn_coh_h_jobs(ra, 999, va, va + 32768, hj.as_mut_ptr(), 16), 0);
        let c1 = (*ra).coh.lock().unwrap().counts();   // jobs_range_area above counts its jobs; describe counts nothing
        let mut db = [0u8; 256];
        let nd = crate::coh_ffi::xn_coh_h_describe(ra, 555, 77, db.as_mut_ptr(), 256) as usize;
        let d = std::str::from_utf8(&db[..nd]).unwrap();
        assert!(d.starts_with("fmt=") && d.contains("same_page=0"), "{d}");
        assert_eq!((*ra).coh.lock().unwrap().counts(), c1);
        xn_ra_destroy(ra);
    }
}

/// No decision depends on the counter: the same operations (add, current, sync_one_mips, jobs, handed, sync, remove, reap)
/// give the same changes, jobs, marks and counts whether or not every slot's counter is scrambled before each step.
#[test]
fn test_h_seq_changes_no_decision() {
    unsafe fn run(scramble: bool) -> Vec<String> {
        let mut log = vec![];
        unsafe {
            let ra = xn_ra_create(16);
            let mix = |ra: *mut crate::ffi::XnRa, k: u64| {
                if scramble {
                    (*ra).coh.lock().unwrap().h_scramble(k);
                }
            };
            let (tex_id, stor_id) = h_one_slot(ra, 555, 77);
            let (_t2, _s2) = h_one_slot(ra, 556, 78);
            mix(ra, 1);
            let mut mbuf = [XnCohMark::default(); 8];
            let mut mlist = XnCohMarkList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            let mut obuf = [XnCohOldItem::default(); 8];
            let mut olist = XnCohOldItemList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            log.push(format!("cb {}", xn_coh_current_begin(ra, stor_id, 0, mbuf.as_mut_ptr(), 8, &mut mlist, obuf.as_mut_ptr(), 8, &mut olist)));
            log.push(format!("marks {:?}", std::slice::from_raw_parts(mlist.items, mlist.count as usize)));
            xn_coh_marks_free(&mut mlist);
            mix(ra, 2);
            let mut has_dead = 0u8;
            xn_coh_current_finish(ra, stor_id, 2, olist.items, olist.count, mbuf.as_mut_ptr(), 8, &mut mlist, &mut has_dead);
            log.push(format!("cf marks {:?} dead {has_dead}", std::slice::from_raw_parts(mlist.items, mlist.count as usize)));
            xn_coh_old_items_free(&mut olist);
            xn_coh_marks_free(&mut mlist);
            xn_coh_unpin_stor(ra, stor_id);
            mix(ra, 3);
            let mut cbuf = [XnCohChange::default(); 8];
            let mut clist = XnCohChangeList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            let stamp = xn_coh_sync_one_mips(ra, tex_id, u32::MAX, cbuf.as_mut_ptr(), 8, &mut clist, mbuf.as_mut_ptr(), 8, &mut mlist);
            log.push(format!("sync_one {stamp} {:?} {:?}", std::slice::from_raw_parts(clist.items, clist.count as usize), std::slice::from_raw_parts(mlist.items, mlist.count as usize)));
            xn_coh_changes_free(&mut clist);
            xn_coh_marks_free(&mut mlist);
            mix(ra, 4);
            let rng = XnCohRange { stor_id, _pad: 0, lo: 0, hi: MEM_PAGE };
            let mut jbuf = [XnCohConvertJob::default(); 8];
            let mut jlist = XnCohJobList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            xn_coh_emit_jobs_batch(ra, &rng, 1, 0, jbuf.as_mut_ptr(), 8, &mut jlist);
            let jobs: Vec<String> = std::slice::from_raw_parts(jlist.items, jlist.count as usize).iter().map(|j| format!("{} {} {} {:?}", j.texture, j.va, j.bytes, j.param)).collect();
            log.push(format!("jobs {jobs:?}"));
            xn_coh_jobs_free(&mut jlist);
            mix(ra, 5);
            crate::coh_ffi::xn_coh_handed_done(ra);
            mix(ra, 6);
            xn_coh_sync_begin(ra, cbuf.as_mut_ptr(), 8, &mut clist, mbuf.as_mut_ptr(), 8, &mut mlist);
            log.push(format!("sync {:?} {:?} work {}", std::slice::from_raw_parts(clist.items, clist.count as usize), std::slice::from_raw_parts(mlist.items, mlist.count as usize), xn_coh_has_sync_work(ra)));
            xn_coh_changes_free(&mut clist);
            xn_coh_marks_free(&mut mlist);
            let mut hb = [crate::coh_ffi::XnCohHPart::default(); 8];
            let mut found = 0i32;
            let n = crate::coh_ffi::xn_coh_h_parts(ra, 555, 0, hb.as_mut_ptr(), 8, &mut found);
            log.push(format!("claims {n} {:?}", hb[..n as usize].iter().map(|h| (h.part, h.lo, h.hi)).collect::<Vec<_>>()));
            mix(ra, 7);
            let mut gone = XnCohGone::default();
            xn_coh_remove(ra, tex_id, 0, mbuf.as_mut_ptr(), 8, &mut mlist, &mut gone, &mut has_dead);
            log.push(format!("remove {:?} {:?} {has_dead}", std::slice::from_raw_parts(mlist.items, mlist.count as usize), gone));
            xn_coh_marks_free(&mut mlist);
            mix(ra, 8);
            let mut gbuf = [XnCohGone::default(); 8];
            let mut glist = XnCohGoneList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            xn_coh_take_ready_gone(ra, gbuf.as_mut_ptr(), 8, &mut glist);
            log.push(format!("gone {:?}", std::slice::from_raw_parts(glist.items, glist.count as usize)));
            xn_coh_gone_free(&mut glist);
            xn_coh_reap_dead(ra);
            let c = (*ra).coh.lock().unwrap().counts();
            log.push(format!("counts {} {} {} {} {}", c.parts_both, c.parts_cpu, c.parts_gpu, c.jobs_to_twin, c.bytes_to_twin));
            (*ra).coh.lock().unwrap().assert_invariants();
            xn_ra_destroy(ra);
        }
        log
    }
    let (a, b) = unsafe { (run(false), run(true)) };
    assert_eq!(a, b);
    assert!(a.len() >= 10, "{a:?}");
}

#[test]
fn test_coherence_sync_one_and_covered_bits_and_inline_spans() {
    unsafe {
        let ra = xn_ra_create(16);
        assert_eq!(xn_coh_is_page_covered(ra, 77), 0);

        let lay = XnCohLayout {
            va: 0x1_0000_0000,
            bytes: MEM_PAGE,
            plane_at: [0, 0],
            plane_bytes: [MEM_PAGE, 0],
            meta_at: [0, 0],
            meta_bytes: [0, 0],
            mode: 0,
            dim: 2,
            width: 256,
            height: 64,
            depth: 1,
            levels: 1,
            slices: 1,
            format: 87,
            planes: 1,
            nmeta: 0,
            family: 1,
            plane0_e: 2,
            plane0_block: 1,
            _pad: [0; 3],
        };
        let mut tex_all = CohTexAll::default();
        tex_all.planes = 1;
        tex_all.bytes = MEM_PAGE;
        tex_all.plane[0] = CohTexPlane {
            at: 0,
            slab: MEM_PAGE,
            bytes: MEM_PAGE,
            eq: 1,
            e: 2,
            log2: 12,
            bw: 5,
            bh: 5,
            bd: 0,
            block: 1,
            tail: 1,
            levels: 1,
            slabs: 1,
            level: [CohTexLevel::default(); 15],
        };
        tex_all.plane[0].level[0] = CohTexLevel {
            base: 0,
            bytes: MEM_PAGE,
            pitch: 8,
            tx: 0,
            ty: 0,
            w: 256,
            h: 64,
            d: 1,
            row: 1024,
            in_tail: 0,
            tail_bytes: 0,
        };
        assert_eq!(xn_coh_has_sync_work(ra), 0);
        let pages = [77u32];
        let mut tex_id = 0u32;
        let mut stor_id = 0u32;
        let mut fresh = 0u8;
        assert_eq!(
            xn_coh_add_ex(
                ra,
                &lay,
                &tex_all,
                555,
                0,
                0,
                pages.as_ptr(),
                1, 0,
                &mut tex_id,
                &mut stor_id,
                &mut fresh
            ),
            0
        );
        assert_eq!(fresh, 1);
        // Page 77 is covered now.
        assert_eq!(xn_coh_is_page_covered(ra, 77), 1);
        assert_eq!(xn_coh_is_page_covered(ra, 78), 0);

        // Finish current(): the parts go Stale -> Cpu and into todo, so sync_dirty is 1.
        let mut mbuf = [XnCohMark::default(); 8];
        let mut mlist = XnCohMarkList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
        let mut obuf = [XnCohOldItem::default(); 8];
        let mut olist = XnCohOldItemList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
        assert_eq!(xn_coh_current_begin(ra, stor_id, 0, mbuf.as_mut_ptr(), 8, &mut mlist, obuf.as_mut_ptr(), 8, &mut olist), 1);
        xn_coh_marks_free(&mut mlist);
        let mut has_dead = 0u8;
        xn_coh_current_finish(ra, stor_id, 2 /* Cpu */, olist.items, olist.count, mbuf.as_mut_ptr(), 8, &mut mlist, &mut has_dead);
        xn_coh_old_items_free(&mut olist);
        xn_coh_marks_free(&mut mlist);
        xn_coh_unpin_stor(ra, stor_id);
        assert_eq!(xn_coh_has_sync_work(ra), 1);

        // sync_one_mips settles only tex_id and returns its handle and spans.
        let mut cbuf = [XnCohChange::default(); 8];
        let mut clist = XnCohChangeList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
        let _stamp = xn_coh_sync_one_mips(ra, tex_id, u32::MAX, cbuf.as_mut_ptr(), 8, &mut clist, mbuf.as_mut_ptr(), 8, &mut mlist);
        assert_eq!(clist.count, 1);
        let ch = *clist.items;
        assert_eq!(ch.handle, 555);
        assert_eq!(ch.parts, 0x0f);
        assert_eq!(ch.span_lo[0], 0);
        assert_eq!(ch.span_hi[0], 16384);
        assert_eq!(ch.span_hi[3], 65536);
        // The jobs from the layout.
        let rng = XnCohRange { stor_id, _pad: 0, lo: 0, hi: MEM_PAGE };
        let mut jbuf = [XnCohConvertJob::default(); 8];
        let mut jlist = XnCohJobList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
        xn_coh_emit_jobs_batch(ra, &rng, 1, 0, jbuf.as_mut_ptr(), 8, &mut jlist);
        assert_eq!(jlist.count, 1);
        let job = *jlist.items;
        assert_eq!(job.texture, 555);
        assert_eq!(job.va, 0x1_0000_0000);
        assert_eq!(job.bytes, MEM_PAGE);
        assert_eq!(job.param[5] & 1, 1); // whole
        xn_coh_jobs_free(&mut jlist);
        xn_coh_changes_free(&mut clist);
        xn_coh_marks_free(&mut mlist);

        // The next sync_begin has nothing more to change, drains todo and clears sync_dirty.
        xn_coh_sync_begin(ra, cbuf.as_mut_ptr(), 8, &mut clist, mbuf.as_mut_ptr(), 8, &mut mlist);
        assert_eq!(clist.count, 0);
        assert_eq!(xn_coh_has_sync_work(ra), 0);
        xn_coh_changes_free(&mut clist);
        xn_coh_marks_free(&mut mlist);

        // Remove pushes to dead (sync_dirty 1); reap_dead clears the covered bit and sync_dirty.
        let mut gone = XnCohGone::default();
        xn_coh_remove(ra, tex_id, 0, mbuf.as_mut_ptr(), 8, &mut mlist, &mut gone, &mut has_dead);
        xn_coh_marks_free(&mut mlist);
        assert_eq!(xn_coh_has_sync_work(ra), 1);
        let mut gbuf = [XnCohGone::default(); 8];
        let mut glist = XnCohGoneList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
        xn_coh_take_ready_gone(ra, gbuf.as_mut_ptr(), 8, &mut glist);
        xn_coh_gone_free(&mut glist);
        xn_coh_reap_dead(ra);
        assert_eq!(xn_coh_is_page_covered(ra, 77), 0);
        assert_eq!(xn_coh_has_sync_work(ra), 0);

        let coh = (*ra).coh.lock().unwrap();
        coh.assert_invariants();
        drop(coh);
        xn_ra_destroy(ra);
    }
}

#[test]
fn fuzz_gfx_ra_500_seeds() {
    let vas: [u64; 6] = [
        0x1_0000_0000,
        0x1_0001_0000,
        0x1_0002_0000,
        0x1_0003_0000,
        0x1_0004_0000,
        0x1_0005_0000,
    ];
    for seed in 1u64..=500 {
        let mut rng = Rng(seed.wrapping_mul(0x9E37_79B9_7F4A_7C15) ^ 0xA5A5_5A5A);
        let mut ra = ResourceAuthority::new(32);
        let mut live_tex: Vec<TexId> = Vec::new();
        let mut pinned_placed: Vec<TexId> = Vec::new();
        let mut live_rows: Vec<(RowId, u32)> = Vec::new();
        let mut pending_freed: Vec<(RowId, u32)> = Vec::new();

        for _step in 0..250 {
            let op = rng.range(12);
            match op {
                0 => {
                    let va = vas[rng.range(vas.len())];
                    let fmt = [87u32, 28, 98][rng.range(3)];
                    let wr = rng.range(2) == 1;
                    let tid = ra.create_texture(key_at(va, fmt), MEM_PAGE, wr).tex_id;
                    let _ = ra.set_user_data(tid, (rng.next() as u32 % 50) + 1, 0);
                    live_tex.push(tid);
                }
                1 => {
                    if !live_tex.is_empty() {
                        let tid = live_tex[rng.range(live_tex.len())];
                        let k = key_at(vas[rng.range(vas.len())], [87, 28, 98][rng.range(3)]);
                        if let Ok(win) = ra.placed_register(k, tid, MEM_PAGE, tid.0 | 0x8000_0000) {
                            match win {
                                None => pinned_placed.push(tid),
                                Some((wid, _)) => pinned_placed.push(wid),
                            }
                        }
                    }
                }
                2 => {
                    let k = key_at(vas[rng.range(vas.len())], [87, 28, 98][rng.range(3)]);
                    if let Some((tid, _)) = ra.placed_lookup_pin(k) {
                        pinned_placed.push(tid);
                    }
                }
                3 => {
                    if !pinned_placed.is_empty() {
                        let idx = rng.range(pinned_placed.len());
                        let tid = pinned_placed.swap_remove(idx);
                        let _ = ra.placed_unpin(tid);
                    }
                }
                4 => {
                    if !live_tex.is_empty() {
                        let tid = live_tex[rng.range(live_tex.len())];
                        let is_uav = rng.range(2) == 1;
                        let vd = ViewDesc {
                            format: [28, 87, 70][rng.range(3)],
                            view_type: 2,
                            base_level: rng.range(4) as u16,
                            levels: 1,
                            base_slice: 0,
                            slices: 1,
                            is_stencil: false,
                        };
                        let w3 = rng.range(3) as u32;
                        if let Ok(out) = ra.bind_view_row(tid, vd, is_uav, 0, w3) {
                            if !out.effects.is_empty() {
                                live_rows.push((out.row_id, out.row_gen));
                            }
                        }
                    }
                }
                5 => {
                    if !live_rows.is_empty() {
                        let (r, g) = live_rows[rng.range(live_rows.len())];
                        if ra.copy_row(r, g).is_ok() {
                            live_rows.push((r, g));
                        }
                    }
                }
                6 => {
                    if !live_rows.is_empty() {
                        let idx = rng.range(live_rows.len());
                        let (r, g) = live_rows.swap_remove(idx);
                        let out = ra.drop_row(r, g);
                        for fx in out.effects {
                            if let Effect::ClearRow { row, generation } = fx {
                                pending_freed.push((row, generation));
                            }
                        }
                    }
                }
                7 => {
                    if !pending_freed.is_empty() {
                        let idx = rng.range(pending_freed.len());
                        let (r, g) = pending_freed.swap_remove(idx);
                        ra.exec_row_freed(r, g);
                    }
                }
                8 => {
                    if !live_tex.is_empty() {
                        let idx = rng.range(live_tex.len());
                        let tid = live_tex.swap_remove(idx);
                        if let Ok(out) = ra.release_texture(tid) {
                            for fx in out.effects {
                                if let Effect::ClearRow { row, generation } = fx {
                                    pending_freed.push((row, generation));
                                }
                            }
                        }
                    }
                }
                9 => {
                    let va = vas[rng.range(vas.len())];
                    let _ = ra.placed_evict_range(va, MEM_PAGE * 2);
                }
                10 => {
                    let mut consumer = 0;
                    let _ = ra.placed_end((rng.next() as u32 % 50) + 1, &mut consumer, 8);
                }
                _ => {
                    if !live_tex.is_empty() {
                        let tid = live_tex[rng.range(live_tex.len())];
                        if rng.range(2) == 0 {
                            let _ = ra.pin_target(tid);
                        } else {
                            let _ = ra.unpin_target(tid);
                        }
                    }
                }
            }
            // The atomic side table matches the row table.
            for row_i in 1..ra.rows.capacity().min(LOCKFREE_ROW_CAP) {
                let lf_g = ra.rows.lf_live_gen[row_i].load(Ordering::Acquire);
                let lf_tag = ra.rows.lf_uav_tag[row_i].load(Ordering::Acquire);
                assert_eq!(lf_tag, ra.uav_owner_tag(RowId(row_i as u32)));
                if lf_g != 0 {
                    assert!(ra.row_is_live(RowId(row_i as u32), lf_g).is_some());
                }
            }
            ra.assert_invariants();
        }
        // Drain what is left of pins and releasing rows.
        let _ = ra.placed_drain_all();
        for tid in pinned_placed {
            let _ = ra.placed_unpin(tid);
        }
        for (r, g) in pending_freed {
            ra.exec_row_freed(r, g);
        }
        ra.assert_invariants();
    }
}

#[test]
fn test_coherence_unit_invariants() {
    let mut c = Coherence::new();
    let lay = CohLayout {
        va: 0x2_0000_0000,
        bytes: MEM_PAGE,
        mode: 0,
        planes: 1,
        nmeta: 0,
        family: 1,
        plane0_e: 2,
        plane0_block: 1,
        plane_at: [0, 0],
        plane_bytes: [MEM_PAGE, 0],
        meta_at: [0, 0],
        meta_bytes: [0, 0],
        dim: 2,
        width: 256,
        height: 64,
        depth: 1,
        levels: 1,
        slices: 1,
        format: 87,
    };
    let (tid, sid, fresh) = c.add(lay, None, 100, 0, false, &[12]).unwrap();
    assert!(fresh);
    let _ = c.current_begin(sid, false);
    let _ = c.current_finish(sid, PartState::Cpu, &[]);
    let mut ch = Vec::new();
    let mut mk = Vec::new();
    assert_eq!(c.sync_one_mips(tid, u32::MAX, &mut ch, &mut mk), 0);
    assert_eq!(ch.len(), 1);
    assert_eq!(ch[0].handle, 100);
    c.assert_invariants();
}

#[test]
fn test_coh_tex_all_abi_and_emit_jobs_dual_plane_and_tail() {
    assert_eq!(size_of::<CohTexLevel>(), 56);
    assert_eq!(size_of::<CohTexPlane>(), 904);
    assert_eq!(size_of::<CohTexAll>(), 1872);
    assert_eq!(offset_of!(CohTexAll, planes), 1808);
    assert_eq!(offset_of!(CohTexAll, bytes), 1824);
    assert_eq!(size_of::<CohConvertJob>(), 64);
    assert_eq!(offset_of!(CohConvertJob, param), 32);
    assert_eq!((offset_of!(CohConvertJob, to_title), offset_of!(CohConvertJob, src_kind)), (12, 14));

    // Dual-plane depth + stencil texture with tiled level 0 + tail level 1.
    let mut all = CohTexAll::default();
    all.planes = 2;
    all.d3 = 0;
    all.bytes = 131072;
    all.plane[0] = CohTexPlane {
        at: 0,
        slab: 65536,
        bytes: 65536,
        eq: 3,
        e: 2,
        log2: 12,
        bw: 5,
        bh: 5,
        bd: 0,
        block: 1,
        tail: 1,
        levels: 2,
        slabs: 1,
        level: [CohTexLevel::default(); 15],
    };
    all.plane[0].level[0] = CohTexLevel {
        base: 0,
        bytes: 32768,
        pitch: 4,
        tx: 0,
        ty: 0,
        w: 128,
        h: 64,
        d: 1,
        row: 512,
        in_tail: 0,
        tail_bytes: 0,
    };
    all.plane[0].level[1] = CohTexLevel {
        base: 32768,
        bytes: 32768,
        pitch: 1,
        tx: 4,
        ty: 8,
        w: 32,
        h: 32,
        d: 1,
        row: 128,
        in_tail: 1,
        tail_bytes: 32768,
    };
    all.plane[1] = CohTexPlane {
        at: 65536,
        slab: 65536,
        bytes: 65536,
        eq: 2,
        e: 0,
        log2: 12,
        bw: 6,
        bh: 6,
        bd: 0,
        block: 1,
        tail: 1,
        levels: 1,
        slabs: 1,
        level: [CohTexLevel::default(); 15],
    };
    all.plane[1].level[0] = CohTexLevel {
        base: 0,
        bytes: 65536,
        pitch: 2,
        tx: 0,
        ty: 0,
        w: 128,
        h: 64,
        d: 1,
        row: 128,
        in_tail: 0,
        tail_bytes: 0,
    };

    // Partial update inside plane 0 level 0 (1 block: [4096, 8192))
    let mut jobs = Vec::new();
    all.emit_jobs(0x2_0000_0000, 10, 20, 4096, 8192, false, &mut jobs);
    assert_eq!(jobs.len(), 1);
    assert_eq!(jobs[0].texture, 10); // depth handle
    assert_eq!(jobs[0].level, 0);
    assert_eq!(jobs[0].va, 0x2_0000_0000 + 4096);
    assert_eq!(jobs[0].bytes, 4096);
    // base = from - l = -4096i64
    let base_u64 = (jobs[0].param[3] as u64) | ((jobs[0].param[4] as u64) << 32);
    assert_eq!(base_u64 as i64, -4096);
    assert_eq!(jobs[0].param[5] & 1, 1); // whole block
    assert_eq!((jobs[0].param[5] >> 1) & 3, 1); // plane 0
    assert_eq!(jobs[0].param[6], 32 | (0 << 16)); // x0=32, y0=0
    assert_eq!(jobs[0].param[7], 32 | (32 << 16)); // w=32, h=32

    // Full update across both planes -> depth level 0, depth tail level 1, stencil level 0
    jobs.clear();
    all.emit_jobs(0x2_0000_0000, 10, 20, 0, 131072, true, &mut jobs);
    assert_eq!(jobs.len(), 3);
    assert_eq!(jobs[0].texture, 10);
    assert_eq!(jobs[0].to_title, 1);
    assert_eq!(jobs[1].texture, 10);
    assert_eq!(jobs[1].level, 1);
    assert_eq!(jobs[1].param[2], 4 | (8 << 16)); // tx=4, ty=8
    assert_eq!(jobs[2].texture, 20); // stencil handle
    assert_eq!((jobs[2].param[5] >> 1) & 3, 2); // plane 1
}

#[test]
fn test_coherence_sync_one_fast_skip_invariants() {
    let mut coh = Coherence::new();
    coh.set_explicit_write(true);

    let make_layout = |va: u64, bytes: u64| CohLayout {
        va,
        bytes,
        mode: 0,
        planes: 1,
        nmeta: 0,
        family: 0,
        plane0_e: 2,
        plane0_block: 1,
        plane_at: [0, 0],
        plane_bytes: [bytes, 0],
        meta_at: [0, 0],
        meta_bytes: [0, 0],
        dim: 2,
        width: 128,
        height: 128,
        depth: 1,
        levels: 1,
        slices: 1,
        format: 28,
    };

    let make_all = |bytes: u64| {
        let mut all = CohTexAll::default();
        all.planes = 1;
        all.bytes = bytes;
        all.plane[0] = CohTexPlane {
            at: 0,
            slab: bytes,
            bytes,
            eq: 255,
            e: 2,
            log2: 8,
            bw: 6,
            bh: 0,
            bd: 0,
            block: 1,
            tail: 1,
            levels: 1,
            slabs: 1,
            level: [CohTexLevel::default(); 15],
        };
        all.plane[0].level[0] = CohTexLevel {
            base: 0,
            bytes,
            pitch: 2,
            tx: 0,
            ty: 0,
            w: 128,
            h: (bytes / 512) as u32,
            d: 1,
            row: 512,
            in_tail: 0,
            tail_bytes: 0,
        };
        Box::new(all)
    };

    // 1. Add 64 mapped RO textures + 2 unmapped RO textures + 1 unmapped writable texture.
    let mut mapped_ids = Vec::new();
    for i in 0u32..64 {
        let va = 0x1_0000_0000u64 + (i as u64) * MEM_PAGE;
        let (tid, sid, _) = coh
            .add(make_layout(va, MEM_PAGE), Some(make_all(MEM_PAGE)), 100 + i, 0, false, &[10 + i])
            .unwrap();
        let _ = coh.current_begin(sid, false);
        let _ = coh.current_finish(sid, PartState::Cpu, &[]);
        coh.unpin_stor(sid);
        mapped_ids.push((tid, sid));
    }
    let mut unmapped_ro = Vec::new();
    for i in 0u32..2 {
        let va = 0x2_0000_0000u64 + (i as u64) * MEM_PAGE;
        let (tid, sid, _) = coh
            .add(
                make_layout(va, MEM_PAGE),
                Some(make_all(MEM_PAGE)),
                500 + i,
                0,
                false,
                &[crate::core::coherence::MEM_NONE],
            )
            .unwrap();
        // Finish with Stale (unmapped), so queued is 0 and active is false.
        let _ = coh.current_begin(sid, false);
        let _ = coh.current_finish(sid, PartState::Stale, &[]);
        coh.unpin_stor(sid);
        unmapped_ro.push((tid, sid));
    }
    let (wr_tid, wr_sid, _) = coh
        .add(
            make_layout(0x3_0000_0000, MEM_PAGE),
            Some(make_all(MEM_PAGE)),
            600,
            0,
            true,
            &[crate::core::coherence::MEM_NONE],
        )
        .unwrap();
    let _ = coh.current_begin(wr_sid, true);
    let _ = coh.current_finish(wr_sid, PartState::Stale, &[]);
    coh.unpin_stor(wr_sid);
    coh.assert_invariants();

    // sync_one_mips skips unmapped textures, read-only and writable.
    let mut ch = Vec::new();
    let mut mk = Vec::new();
    coh.sync_one_mips(unmapped_ro[0].0, u32::MAX, &mut ch, &mut mk);
    assert!(ch.is_empty() && mk.is_empty());

    // sync_one_mips settles a dirty read-only texture; a second call has nothing to do.
    coh.sync_one_mips(mapped_ids[0].0, u32::MAX, &mut ch, &mut mk);
    assert_eq!(ch.len(), 1);
    ch.clear();
    mk.clear();
    coh.sync_one_mips(mapped_ids[0].0, u32::MAX, &mut ch, &mut mk);
    assert!(ch.is_empty() && mk.is_empty());

    // revive_prepare does nothing unless the texture is gpu_lost or has stale parts.
    assert_eq!(coh.revive_prepare(mapped_ids[0].0), None);
    coh.mark_dematerialized(mapped_ids[0].1);
    coh.assert_invariants();
    let rev = coh.revive_prepare(mapped_ids[0].0);
    assert_eq!(rev, Some(mapped_ids[0].1));
    coh.unpin_stor(mapped_ids[0].1);
    coh.assert_invariants();

    // A GPU write marks each part after readback and leaves parts already on the GPU alone.
    let (rt_tid, rt_sid, _) = coh
        .add(make_layout(0x4_0000_0000, MEM_PAGE), Some(make_all(MEM_PAGE)), 700, 0, true, &[200])
        .unwrap();
    let _ = coh.current_begin(rt_sid, true);
    let _ = coh.current_finish(rt_sid, PartState::Gpu, &[]);
    coh.unpin_stor(rt_sid);
    assert!(coh.gpu_wrote_ep(rt_tid, 1, 0).is_empty(), "already all Gpu: 0 marks");
    for p in 0..4usize {
        let res = coh.touch_begin_page_ex(200, p, false, true, false, 0, 0, false, true, false, None, None);
        let items = match res {
            crate::core::coherence::TouchBeginResult::Readback { items } => items,
            other => panic!("expected Readback, got {:?}", other),
        };
        let pairs: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.write_gen)).collect();
        coh.touch_readback_done(p, 1, &pairs);
    }
    let m2 = coh.gpu_wrote_ep(rt_tid, 1, 0);
    assert_eq!(m2.len(), 4);
    assert!(m2.iter().all(|m| m.right == 0));
    coh.assert_invariants();
    let _ = wr_tid;
}

#[test]
fn test_coherence_diff_merge_word_skip_exact() {
    for shift in 0u8..=4u8 {
        let step = 1usize << shift;
        let mut coh = Coherence::new();
        let va = 0x1_0000_0000u64 + 256; // starts inside part 0, not on 64 KiB
        let bytes = 8192u64;
        let layout = CohLayout {
            va,
            bytes,
            mode: 0,
            planes: 1,
            nmeta: 0,
            family: 0,
            plane0_e: shift,
            plane0_block: 1,
            plane_at: [0, 0],
            plane_bytes: [bytes, 0],
            meta_at: [0, 0],
            meta_bytes: [0, 0],
            dim: 2,
            width: 64,
            height: 32,
            depth: 1,
            levels: 1,
            slices: 1,
            format: 28,
        };
        let (_tid, sid, _) = coh.add(layout, None, 1, 0, true, &[1]).unwrap();
        let _ = coh.current_begin(sid, false);
        let _ = coh.current_finish(sid, PartState::Both, &[]);
        coh.unpin_stor(sid);

        let snap = [0x5Au8; 16384];
        let _ = coh.touch_begin_page_ex(1, 0, true, true, false, va, 4, false, false, false, Some(&snap), None);
        let mut ch = Vec::new();
        let mut mk = Vec::new();
        coh.sync_begin(&mut ch, &mut mk);

        let mut modified = snap;
        // Scattered edits: unaligned start, 64-byte chunks, tail.
        for &off in &[256usize, 256 + 7 * step, 256 + 1000 * step.min(4), 256 + 4096, 256 + 8192 - step] {
            if off + step <= 256 + 8192 {
                modified[off] ^= 0xFF;
            }
        }
        // The expected ranges, computed the plain way.
        let mut expected = Vec::new();
        let mut i = 256usize;
        let end = 256 + 8192;
        while i + step <= end {
            if modified[i..i + step] != snap[i..i + step] {
                let s0 = i;
                i += step;
                while i + step <= end && modified[i..i + step] != snap[i..i + step] {
                    i += step;
                }
                expected.push(((s0 - 256) as u64, (i - 256) as u64));
            } else {
                i += step;
            }
        }
        let got = coh.diff_merge(sid, 0, 0, &modified, true);
        assert_eq!(got, expected, "diff_merge mismatch for step={}", step);
        coh.assert_invariants();
    }
}

#[test]
fn test_ra_placed_evict_range_btree_and_drain() {
    let mut ra = ResourceAuthority::new(64);
    // 128 textures over a wide range, with a 4 MiB one that starts before the evicted window.
    let big_va = 0x1_0000_0000u64;
    let big_sz = 4 * 1024 * 1024u64;
    let big_k = key_at(big_va, 87);
    let big_t = ra.create_texture(big_k, big_sz, false).tex_id;
    ra.placed_register(big_k, big_t, big_sz, 0xB16).unwrap();
    ra.placed_unpin(big_t);

    for i in 1u64..128 {
        let va = 0x1_0000_0000u64 + i * 0x10_0000; // 1 MiB spacing
        let k = key_at(va, 87);
        let t = ra.create_texture(k, MEM_PAGE, false).tex_id;
        ra.placed_register(k, t, MEM_PAGE, 0x1000 + i).unwrap();
        ra.placed_unpin(t);
    }
    ra.assert_invariants();

    // Evicts both the large texture, whose tail overlaps, and entry i=3.
    let ev = ra.placed_evict_range(big_va + 3 * 0x10_0000, MEM_PAGE);
    assert_eq!(ev.len(), 2);
    assert!(ev.contains(&0xB16));
    assert!(ev.contains(&(0x1000 + 3)));
    // Entry i=4 doesn't overlap and stays.
    let hit = ra.placed_lookup_pin(key_at(big_va + 4 * 0x10_0000, 87));
    assert!(hit.is_some());
    ra.placed_unpin(hit.unwrap().0);
    ra.assert_invariants();

    assert_eq!(ra.placed_drain_all().len(), 126);
    ra.assert_invariants();
}

#[test]
fn test_demat_unmapped_ro_and_wr_plus_remap_rematerialize() {
    use crate::core::coherence::{CohLayout, CohTexAll, Coherence, DematKind, PartState, MEM_NONE};

    let make_layout = |va: u64, bytes: u64| CohLayout {
        va,
        bytes,
        mode: 0,
        planes: 1,
        nmeta: 0,
        family: 0,
        plane0_e: 2,
        plane0_block: 1,
        plane_at: [0, 0],
        plane_bytes: [bytes, 0],
        meta_at: [0, 0],
        meta_bytes: [0, 0],
        dim: 2,
        width: 128,
        height: 128,
        depth: 1,
        levels: 1,
        slices: 1,
        format: 87,
    };
    let make_all = |bytes: u64| {
        let mut a = Box::new(CohTexAll::default());
        a.planes = 1;
        a.bytes = bytes;
        a.plane[0].slab = bytes;
        a.plane[0].bytes = bytes;
        a.plane[0].e = 2;
        a.plane[0].levels = 1;
        a.plane[0].slabs = 1;
        a.plane[0].level[0].bytes = bytes;
        a.plane[0].level[0].w = 128;
        a.plane[0].level[0].h = 128;
        a.plane[0].level[0].d = 1;
        a
    };

    let mut coh = Coherence::new();
    coh.set_explicit_write(true);

    // 1. A read-only texture at VA1 on page 10, synced to Both.
    let va_ro = 0x1_0000_0000u64;
    let (_, sid_ro, _) = coh
        .add(make_layout(va_ro, MEM_PAGE), Some(make_all(MEM_PAGE)), 101, 0, false, &[10])
        .unwrap();
    let _ = coh.current_begin(sid_ro, false);
    let _ = coh.current_finish(sid_ro, PartState::Cpu, &[]);
    coh.unpin_stor(sid_ro);
    let mut ch = Vec::new();
    let mut mk = Vec::new();
    coh.sync_begin(&mut ch, &mut mk);
    coh.handed_done();
    assert_eq!(coh.stor(sid_ro).unwrap().n_both, 4);

    // 2. A writable texture at VA2 on page 20, state Gpu.
    let va_wr = 0x2_0000_0000u64;
    let (_, sid_wr, _) = coh
        .add(make_layout(va_wr, MEM_PAGE), Some(make_all(MEM_PAGE)), 202, 0, true, &[20])
        .unwrap();
    let _ = coh.current_begin(sid_wr, true);
    let _ = coh.current_finish(sid_wr, PartState::Gpu, &[]);
    coh.unpin_stor(sid_wr);
    assert_eq!(coh.stor(sid_wr).unwrap().n_gpu, 4);
    coh.assert_invariants();

    // Neither can be dematerialized while mapped and not superseded.
    assert!(coh.demat_sweep_cands(0).is_empty());

    // 3. Unmap both: both are queued for dematerialization.
    let mut dm = Vec::new();
    ch.clear();
    mk.clear();
    coh.mapped_apply_page_with_skip(va_ro, MEM_NONE, true, |_| false, &mut ch, &mut mk, &mut dm);
    coh.mapped_apply_page_with_skip(va_wr, MEM_NONE, true, |_| false, &mut ch, &mut mk, &mut dm);
    coh.assert_invariants();
    assert_eq!(dm.len(), 2);
    assert_eq!(coh.demat_check_cand_kind(sid_ro), Some((101, DematKind::UnmappedRo)));
    assert_eq!(coh.demat_check_cand_kind(sid_wr), Some((202, DematKind::UnmappedWr)));

    // mem_stats leaves out dematerialized bytes.
    coh.mark_dematerialized(sid_ro);
    coh.mark_dematerialized(sid_wr);
    coh.assert_invariants();
    let ms = coh.mem_stats();
    assert_eq!(ms.live_textures, 2);
    assert_eq!(ms.est_gpu_bytes, 0);
    assert_eq!(ms.unmapped_slot_bytes, 0);

    // 4. Remap VA1 to page 30: settle_slot clears gpu_lost and gives uploads.
    ch.clear();
    mk.clear();
    dm.clear();
    coh.mapped_apply_page_with_skip(va_ro, 30, true, |_| false, &mut ch, &mut mk, &mut dm);
    coh.assert_invariants();
    assert!(!ch.is_empty(), "remapping dematerialized RO twin must emit upload changes");
    assert!(!coh.stor(sid_ro).unwrap().gpu_lost);
    assert_eq!(coh.stor(sid_ro).unwrap().n_both, 4);
}

#[test]
fn test_demat_superseded_stale_alias_grace_and_no_gpu_drop() {
    use crate::core::coherence::{CohLayout, CohTexAll, Coherence, DematKind, PartState};

    let make_layout = |va: u64, bytes: u64, fmt: u32| CohLayout {
        va,
        bytes,
        mode: 0,
        planes: 1,
        nmeta: 0,
        family: 0,
        plane0_e: 2,
        plane0_block: 1,
        plane_at: [0, 0],
        plane_bytes: [bytes, 0],
        meta_at: [0, 0],
        meta_bytes: [0, 0],
        dim: 2,
        width: 128,
        height: 128,
        depth: 1,
        levels: 1,
        slices: 1,
        format: fmt,
    };

    let mut coh = Coherence::new();
    coh.set_explicit_write(true);

    // T1 (writable target) owns physical page 500 in PartState::Gpu.
    let (tid1, sid1, _) = coh
        .add(make_layout(0x1_0000_0000, MEM_PAGE, 87), Some(Box::new(CohTexAll::default())), 301, 0, true, &[500])
        .unwrap();
    let _ = coh.current_begin(sid1, true);
    let _ = coh.current_finish(sid1, PartState::Gpu, &[]);
    coh.unpin_stor(sid1);

    // Never while the GPU has newer data.
    assert!(coh.demat_sweep_cands(0).is_empty());
    assert_eq!(coh.demat_check_cand_kind(sid1), None);

    // T2 (a newer writable alias) takes page 500: T1 is all Stale.
    let (_tid2, sid2, _) = coh
        .add(make_layout(0x2_0000_0000, MEM_PAGE, 28), Some(Box::new(CohTexAll::default())), 302, 0, true, &[500])
        .unwrap();
    let _ = coh.current_begin(sid2, true);
    let _ = coh.current_finish(sid2, PartState::Gpu, &[]);
    coh.unpin_stor(sid2);
    coh.assert_invariants();
    assert_eq!(coh.stor(sid1).unwrap().n_gpu, 0);
    assert_eq!(coh.stor(sid1).unwrap().n_stale, 4);
    assert_eq!(coh.mem_stats().overlap_phys_slot_bytes, 2 * MEM_PAGE);

    // Grace of 2 sweeps: the first sees it, the second is within the grace, the third gives T1, never T2.
    assert!(coh.demat_sweep_cands(2).is_empty());
    assert!(coh.demat_sweep_cands(2).is_empty());
    let cands = coh.demat_sweep_cands(2);
    assert_eq!(cands, vec![(sid1, 301, DematKind::SupersededStale)]);

    // T1 dematerialized: overlap_phys_slot_bytes is 0.
    coh.mark_dematerialized(sid1);
    coh.assert_invariants();
    assert_eq!(coh.mem_stats().overlap_phys_slot_bytes, 0);
    assert_eq!(coh.mem_stats().est_gpu_bytes, MEM_PAGE);

    // activate_prepare must not clear gpu_lost before the texture exists again.
    let (act_sid, act_wr) = coh.activate_prepare(tid1).unwrap();
    assert_eq!(act_sid, sid1);
    assert!(act_wr);
    assert!(coh.stor(sid1).unwrap().gpu_lost);
    coh.unpin_stor(sid1);
    coh.assert_invariants();

    // revive_prepare clears gpu_lost and returns sid1, so the caller runs current() and the upload.
    let rev = coh.revive_prepare(tid1);
    assert_eq!(rev, Some(sid1));
    assert!(!coh.stor(sid1).unwrap().gpu_lost);
    coh.unpin_stor(sid1);
    coh.assert_invariants();
}

#[test]
fn test_demat_mapped_both_never_evicted_partial_remap_and_ra_row_gating() {
    use crate::core::coherence::{CohLayout, CohTexAll, Coherence, PartState, MEM_NONE};

    let make_layout = |va: u64, bytes: u64, fmt: u32| CohLayout {
        va,
        bytes,
        mode: 0,
        planes: 1,
        nmeta: 0,
        family: 0,
        plane0_e: 2,
        plane0_block: 1,
        plane_at: [0, 0],
        plane_bytes: [bytes, 0],
        meta_at: [0, 0],
        meta_bytes: [0, 0],
        dim: 2,
        width: 128,
        height: 128,
        depth: 1,
        levels: 1,
        slices: 1,
        format: fmt,
    };

    let mut coh = Coherence::new();
    let mut ra = ResourceAuthority::new(64);

    // Two overlapping mapped read-only textures on physical page 600, both PartState::Both.
    let (tid_a, sid_a, _) = coh
        .add(make_layout(0x1_0000_0000, MEM_PAGE, 87), Some(Box::new(CohTexAll::default())), 401, 0, false, &[600])
        .unwrap();
    let _ = coh.current_begin(sid_a, false);
    let _ = coh.current_finish(sid_a, PartState::Cpu, &[]);
    coh.unpin_stor(sid_a);

    let (tid_b, sid_b, _) = coh
        .add(make_layout(0x2_0000_0000, MEM_PAGE, 28), Some(Box::new(CohTexAll::default())), 402, 0, false, &[600])
        .unwrap();
    let _ = coh.current_begin(sid_b, false);
    let _ = coh.current_finish(sid_b, PartState::Cpu, &[]);
    coh.unpin_stor(sid_b);

    let mut ch = Vec::new();
    let mut mk = Vec::new();
    coh.sync_begin(&mut ch, &mut mk);
    coh.handed_done();
    coh.assert_invariants();

    // Mapped Both twins are never dematerialized.
    for _ in 0..8 {
        assert!(coh.demat_sweep_cands(0).is_empty());
    }

    // A dematerialized texture of 2 pages: gpu_lost must stay set until no part is Stale.
    let va_2p = 0x3_0000_0000u64;
    let (tid_2p, sid_2p, _) = coh
        .add(
            make_layout(va_2p, 2 * MEM_PAGE, 87),
            Some(Box::new(CohTexAll::default())),
            403,
            0,
            false,
            &[700, 701],
        )
        .unwrap();
    let _ = coh.current_begin(sid_2p, false);
    let _ = coh.current_finish(sid_2p, PartState::Cpu, &[]);
    coh.unpin_stor(sid_2p);
    ch.clear();
    mk.clear();
    coh.sync_begin(&mut ch, &mut mk);
    coh.handed_done();
    coh.mark_dematerialized(sid_2p);
    assert!(coh.stor(sid_2p).unwrap().gpu_lost);
    assert_eq!(coh.stor(sid_2p).unwrap().n_stale, 8);
    // Remap only page 0: page 1 is still Stale, so gpu_lost stays.
    let mut dm = Vec::new();
    ch.clear();
    mk.clear();
    coh.mapped_apply_page_with_skip(va_2p, MEM_NONE, false, |_| false, &mut ch, &mut mk, &mut dm);
    coh.mapped_apply_page_with_skip(va_2p, 702, false, |_| false, &mut ch, &mut mk, &mut dm);
    assert!(coh.stor(sid_2p).unwrap().gpu_lost, "partial remap with Stale parts must retain gpu_lost");
    assert_eq!(coh.stor(sid_2p).unwrap().n_stale, 4);
    // Remap page 1: no Stale part left, gpu_lost clears.
    coh.mapped_apply_page_with_skip(va_2p + MEM_PAGE, 703, false, |_| false, &mut ch, &mut mk, &mut dm);
    assert!(!coh.stor(sid_2p).unwrap().gpu_lost, "full remap clearing all Stale parts must clear gpu_lost");
    assert_eq!(coh.stor(sid_2p).unwrap().n_stale, 0);
    coh.assert_invariants();
    let _ = tid_2p;

    // Live SRV and UAV rows, releasing rows and target pins each block dematerialization where they must.
    let s_a = ra.create_texture(key_at(0x1_0000_0000, 87), MEM_PAGE, false).tex_id;
    let s_b = ra.create_texture(key_at(0x2_0000_0000, 28), MEM_PAGE, true).tex_id;
    ra.set_user_data(s_a, tid_a, 0).unwrap();
    ra.set_user_data(s_b, tid_b, 0).unwrap();

    assert!(!ra.has_live_rows_pins_or_releasing_for_tags(&[tid_a]));

    // A live SRV row blocks; after its drop the Releasing row blocks until exec_row_freed.
    let vd_def = ViewDesc::default();
    let srv_out = ra.bind_view_row(s_a, vd_def, false, 0, 0).unwrap();
    assert!(ra.has_live_rows_pins_or_releasing_for_tags(&[tid_a]));
    let _ = ra.drop_row(srv_out.row_id, srv_out.row_gen);
    assert!(ra.has_live_rows_pins_or_releasing_for_tags(&[tid_a]));
    ra.exec_row_freed(srv_out.row_id, srv_out.row_gen);
    assert!(!ra.has_live_rows_pins_or_releasing_for_tags(&[tid_a]));

    let uav_out = ra.bind_view_row(s_b, vd_def, true, 0, 0).unwrap();
    assert!(ra.has_live_rows_pins_or_releasing_for_tags(&[tid_b]));
    let _ = ra.drop_row(uav_out.row_id, uav_out.row_gen);
    assert!(ra.has_live_rows_pins_or_releasing_for_tags(&[tid_b]));
    ra.exec_row_freed(uav_out.row_id, uav_out.row_gen);
    assert!(!ra.has_live_rows_pins_or_releasing_for_tags(&[tid_b]));

    // So does a target pin.
    ra.pin_target(s_b).unwrap();
    assert!(ra.has_live_rows_pins_or_releasing_for_tags(&[tid_b]));
    ra.unpin_target(s_b).unwrap();
    assert!(!ra.has_live_rows_pins_or_releasing_for_tags(&[tid_b]));
    ra.assert_invariants();
}

#[test]
fn test_coherence_batched_64k_fault_grants_soundness() {
    use crate::core::coherence::{CohLayout, Coherence, PartState, TouchBeginResult, MEM_PAGE};
    let make_layout = |va: u64, bytes: u64| CohLayout {
        va,
        bytes,
        mode: 0,
        planes: 1,
        nmeta: 0,
        family: 0,
        plane0_e: 2,
        plane0_block: 1,
        plane_at: [0, 0],
        plane_bytes: [bytes, 0],
        meta_at: [0, 0],
        meta_bytes: [0, 0],
        dim: 2,
        width: 128,
        height: (bytes / 512) as u32,
        depth: 1,
        levels: 1,
        slices: 1,
        format: 28,
    };

    // A byte store makes every view of the touched host page dirty but leaves neighbouring pages protected, even with
    // two aliases of the page.
    let mut shared = Coherence::new();
    shared.set_explicit_write(true);
    let mut views = Vec::new();
    for i in 0..2 {
        let va = 0x6_0000_0000 + i * MEM_PAGE;
        let mut layout = make_layout(va, MEM_PAGE);
        layout.plane0_block = 4;
        layout.plane0_e = 4;
        layout.format = 98;
        layout.width = 256;
        layout.height = 256;
        let (_, sid, _) = shared.add(layout, None, 1001 + i as u32, 0, false, &[400]).unwrap();
        let _ = shared.current_begin(sid, false);
        let _ = shared.current_finish(sid, PartState::Both, &[]);
        shared.unpin_stor(sid);
        views.push(sid);
    }
    let result = shared.touch_begin_page_ex(400, 1, true, true, true, 0x6_0000_4000, 1, true, false, false, None, None);
    assert!(matches!(result, TouchBeginResult::Done { grant_mask: 0b0010, .. }));
    for sid in views {
        let st = shared.stor(sid).unwrap();
        assert_eq!((st.n_cpu, st.n_both + st.n_stale), (1, 3));
    }
    shared.assert_invariants();

    // 1) A 64 KiB read-only texture in Both: a write fault on part 0 grants all 4 parts and makes them Cpu, so the next
    // sync uploads them.
    let mut coh = Coherence::new();
    coh.set_explicit_write(true);
    let va0 = 0x6_0000_0000u64;
    let (_, sid0, _) = coh.add(make_layout(va0, MEM_PAGE), None, 1001, 0, false, &[400]).unwrap();
    let _ = coh.current_begin(sid0, false);
    let _ = coh.current_finish(sid0, PartState::Both, &[]);
    coh.unpin_stor(sid0);

    let page_bytes = [0x3Cu8; 65536];
    match coh.touch_begin_page_ex(400, 0, true, true, false, va0, 4, false, false, false, None, Some(&page_bytes)) {
        TouchBeginResult::Done { grant_mask, .. } => {
            assert_eq!(grant_mask, 0b1111, "all 4 safe sibling parts must batch-grant in one fault");
        }
        other => panic!("expected Done, got {:?}", other),
    }
    assert_eq!(coh.stor(sid0).unwrap().n_cpu, 4);
    assert_eq!(coh.stor(sid0).unwrap().n_both, 0);
    coh.assert_invariants();

    // 2) A writable one: the same with page_bytes, which also gives a snapshot of each part.
    let va1 = 0x6_0001_0000u64;
    let (_, sid1, _) = coh.add(make_layout(va1, MEM_PAGE), None, 1002, 0, true, &[401]).unwrap();
    let _ = coh.current_begin(sid1, false);
    let _ = coh.current_finish(sid1, PartState::Both, &[]);
    coh.unpin_stor(sid1);

    match coh.touch_begin_page_ex(401, 0, true, true, false, va1, 4, false, false, false, None, Some(&page_bytes)) {
        TouchBeginResult::Done { grant_mask, .. } => {
            assert_eq!(grant_mask, 0b1111);
        }
        other => panic!("expected Done, got {:?}", other),
    }
    assert_eq!(coh.stor(sid1).unwrap().n_cpu, 4);
    coh.assert_invariants();

    // 3) A page with texture A in part 0 (Both), B in part 2 (Both), C in part 3 (Gpu), part 1 empty. A write fault on
    // part 0 may grant parts 0 and 1, not B's or C's; a read fault may grant 0, 1 and 2, not C's.
    let va2 = 0x6_0002_0000u64;
    let (_, sid_a, _) = coh.add(make_layout(va2, 16384), None, 1003, 0, false, &[402]).unwrap();
    let _ = coh.current_begin(sid_a, false);
    let _ = coh.current_finish(sid_a, PartState::Both, &[]);
    coh.unpin_stor(sid_a);

    let (_, sid_b, _) = coh.add(make_layout(va2 + 2 * 16384, 16384), None, 1004, 0, false, &[402]).unwrap();
    let _ = coh.current_begin(sid_b, false);
    let _ = coh.current_finish(sid_b, PartState::Both, &[]);
    coh.unpin_stor(sid_b);

    let (_, sid_c, _) = coh.add(make_layout(va2 + 3 * 16384, 16384), None, 1005, 0, true, &[402]).unwrap();
    let _ = coh.current_begin(sid_c, true);
    let _ = coh.current_finish(sid_c, PartState::Gpu, &[]);
    coh.unpin_stor(sid_c);

    // Read fault on part 0.
    match coh.touch_begin_page_ex(402, 0, false, true, false, va2, 4, false, false, false, None, Some(&page_bytes)) {
        TouchBeginResult::Done { grant_mask, .. } => {
            assert_eq!(grant_mask, 0b0111, "READ must not grant live Gpu part 3");
        }
        other => panic!("expected Done, got {:?}", other),
    }
    // Write fault on part 0.
    match coh.touch_begin_page_ex(402, 0, true, true, false, va2, 4, false, false, false, None, Some(&page_bytes)) {
        TouchBeginResult::Done { grant_mask, .. } => {
            assert_eq!(grant_mask, 0b0011, "WRITE must not grant unrelated Both Tex B (part 2) or live Gpu Tex C (part 3)");
        }
        other => panic!("expected Done, got {:?}", other),
    }
    assert_eq!(coh.stor(sid_a).unwrap().n_cpu, 1);
    assert_eq!(coh.stor(sid_b).unwrap().n_both, 1, "unrelated Texture B must remain Both");
    assert_eq!(coh.stor(sid_c).unwrap().n_gpu, 1, "live Gpu Texture C must remain Gpu");
    coh.assert_invariants();
}

#[test]
fn test_row_safe_demat_unmapped_ro_wr_superseded_stale_and_concurrent_row_free() {
    use crate::coh_ffi::{
        xn_coh_add_ex, xn_coh_changes_free, xn_coh_current_begin, xn_coh_current_finish,
        xn_coh_demat_check_cand_ex, xn_coh_demat_sweep_cands,
        xn_coh_demat_sweep_cands_free, xn_coh_handed_done, xn_coh_mapped_apply_page,
        xn_coh_mark_dematerialized, xn_coh_marks_free, xn_coh_old_items_free,
        xn_coh_revive_prepare, xn_coh_set_explicit_write, xn_coh_sync_begin,
        xn_coh_u32_list_free, xn_coh_unpin_stor, XnCohChange, XnCohChangeList,
        XnCohDematSweepCand, XnCohDematSweepCandList, XnCohLayout, XnCohMark, XnCohMarkList,
        XnCohOldItem, XnCohOldItemList, XnCohU32List, XN_COH_DEMAT_ALLOW_UAV_ROWS,
        XN_COH_DEMAT_ALLOW_WRITTEN, XN_COH_DEMAT_REQUIRE_IDLE, XN_COH_DEMAT_ROWLESS,
    };
    use crate::core::coherence::MEM_NONE;
    use crate::ffi::{xn_ra_pin_target, xn_ra_unpin_target};

    let make_c_layout = |va: u64, bytes: u64, fmt: u32| XnCohLayout {
        va,
        bytes,
        plane_at: [0, 0],
        plane_bytes: [bytes, 0],
        meta_at: [0, 0],
        meta_bytes: [0, 0],
        mode: 0,
        dim: 2,
        width: 128,
        height: (bytes / 512) as u32,
        depth: 1,
        levels: 1,
        slices: 1,
        format: fmt,
        planes: 1,
        nmeta: 0,
        family: 0,
        plane0_e: 2,
        plane0_block: 1,
        _pad: [0; 3],
    };

    unsafe {
        let ra = xn_ra_create(64);
        xn_coh_set_explicit_write(ra, 1);
        let vd = c_vd();
        let mut fx = [XnRaEffect::default(); 8];
        let mut out = XnRaOut::default();

        // Adds a twin and its surface, then current() and sync().
        let add_twin = |va: u64, bytes: u64, fmt: u32, handle: u32, wr: bool, pages: &[u32]| -> (u32, u32, u64) {
            let lay = make_c_layout(va, bytes, fmt);
            let mut tid = 0u32;
            let mut sid = 0u32;
            let mut fresh = 0u8;
            let rc = xn_coh_add_ex(
                ra,
                &lay,
                std::ptr::null(),
                handle,
                0,
                u8::from(wr),
                pages.as_ptr(),
                pages.len() as u32, 0,
                &mut tid,
                &mut sid,
                &mut fresh,
            );
            assert_eq!(rc, 0);
            let mut mk_buf = [XnCohMark::default(); 16];
            let mut mk_list = XnCohMarkList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            let mut old_buf = [XnCohOldItem::default(); 16];
            let mut old_list = XnCohOldItemList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            let _ = xn_coh_current_begin(
                ra,
                sid,
                u8::from(wr),
                mk_buf.as_mut_ptr(),
                16,
                &mut mk_list,
                old_buf.as_mut_ptr(),
                16,
                &mut old_list,
            );
            xn_coh_marks_free(&mut mk_list);
            xn_coh_old_items_free(&mut old_list);
            let mut has_dead = 0u8;
            xn_coh_current_finish(
                ra,
                sid,
                if wr { PartState::Gpu as u8 } else { PartState::Cpu as u8 },
                std::ptr::null(),
                0,
                mk_buf.as_mut_ptr(),
                16,
                &mut mk_list,
                &mut has_dead,
            );
            xn_coh_marks_free(&mut mk_list);
            xn_coh_unpin_stor(ra, sid);

            if !wr {
                let mut ch_buf = [XnCohChange::default(); 16];
                let mut ch_list = XnCohChangeList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
                let _ = xn_coh_sync_begin(
                    ra,
                    ch_buf.as_mut_ptr(),
                    16,
                    &mut ch_list,
                    mk_buf.as_mut_ptr(),
                    16,
                    &mut mk_list,
                );
                xn_coh_changes_free(&mut ch_list);
                xn_coh_marks_free(&mut mk_list);
                xn_coh_handed_done(ra);
            }

            let mut k = c_key_at(va, fmt);
            k.bytes = bytes;
            let mut fx_l = [XnRaEffect::default(); 8];
            let mut out_l = XnRaOut::default();
            assert_eq!(xn_ra_create_texture(ra, &k, u8::from(wr), 0, 0, fx_l.as_mut_ptr(), 8, &mut out_l), XN_RA_OK);
            let ra_tid = out_l.tex_id;
            xn_ra_out_free(&mut out_l);
            assert_eq!(xn_ra_set_user_data(ra, ra_tid, tid, 0), XN_RA_OK);
            (tid, sid, ra_tid)
        };

        // 1. Mapped, live, read-only: never dematerialized.
        let (_tid_live, _sid_live, ra_live) = add_twin(0x1_0000_0000, MEM_PAGE, 87, 500, false, &[10]);
        assert_eq!(xn_ra_bind_view_row(ra, ra_live, &vd, 0, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        xn_ra_out_free(&mut out);

        // 2. UnmappedRo with a live SRV row.
        let va_uro = 0x2_0000_0000u64;
        let (_tid_uro, sid_uro, ra_uro) = add_twin(va_uro, MEM_PAGE, 87, 501, false, &[20]);
        assert_eq!(xn_ra_bind_view_row(ra, ra_uro, &vd, 0, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        let uro_row = out.row_id;
        let uro_gen = out.row_gen;
        xn_ra_out_free(&mut out);

        // 3. UnmappedWr with a live SRV row and a live UAV row, which blocks until it is dropped.
        let va_uwr = 0x3_0000_0000u64;
        let (_tid_uwr, sid_uwr, ra_uwr) = add_twin(va_uwr, MEM_PAGE, 28, 502, true, &[30]);
        assert_eq!(xn_ra_bind_view_row(ra, ra_uwr, &vd, 0, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        let uwr_row = out.row_id;
        let uwr_gen = out.row_gen;
        xn_ra_out_free(&mut out);
        assert_eq!(xn_ra_bind_view_row(ra, ra_uwr, &vd, 1, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        let uwr_uav_row = out.row_id;
        let uwr_uav_gen = out.row_gen;
        xn_ra_out_free(&mut out);

        // 4. Read-only with a live SRV row, 2 pages: slot 0 unmapped, slot 1 superseded by a writable twin.
        let va_sro = 0x4_0000_0000u64;
        let (tid_sro, sid_sro, ra_sro) = add_twin(va_sro, 2 * MEM_PAGE, 87, 503, false, &[40, 41]);
        assert_eq!(xn_ra_bind_view_row(ra, ra_sro, &vd, 0, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        let sro_row = out.row_id;
        let sro_gen = out.row_gen;
        xn_ra_out_free(&mut out);

        // 5. SupersededStale writable twin with a live SRV row and an RTV target_pin.
        let va_swr = 0x5_0000_0000u64;
        let (_tid_swr, sid_swr, ra_swr) = add_twin(va_swr, MEM_PAGE, 28, 504, true, &[50]);
        assert_eq!(xn_ra_bind_view_row(ra, ra_swr, &vd, 0, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        let swr_row = out.row_id;
        let swr_gen = out.row_gen;
        xn_ra_out_free(&mut out);
        assert_eq!(xn_ra_pin_target(ra, ra_swr), XN_RA_OK);
        // A UAV row on it for a while: it blocks too.
        assert_eq!(xn_ra_bind_view_row(ra, ra_swr, &vd, 1, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        let swr_uav_row = out.row_id;
        let swr_uav_gen = out.row_gen;
        xn_ra_out_free(&mut out);

        // Unmap va_uro (page 20), va_uwr (page 30), and slot 0 of va_sro (page 40).
        let unmap_va = |va: u64| {
            let mut ch_b = [XnCohChange::default(); 8];
            let mut ch_l = XnCohChangeList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            let mut mk_b = [XnCohMark::default(); 8];
            let mut mk_l = XnCohMarkList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            let mut dm_b = [0u32; 8];
            let mut dm_l = XnCohU32List { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            xn_coh_mapped_apply_page(
                ra, va, MEM_NONE, 1,
                ch_b.as_mut_ptr(), 8, &mut ch_l,
                mk_b.as_mut_ptr(), 8, &mut mk_l,
                dm_b.as_mut_ptr(), 8, &mut dm_l,
            );
            xn_coh_changes_free(&mut ch_l);
            xn_coh_marks_free(&mut mk_l);
            xn_coh_u32_list_free(&mut dm_l);
        };
        unmap_va(va_uro);
        unmap_va(va_uwr);
        unmap_va(va_sro); // slot 0 unmapped (Cpu), slot 1 still mapped (Both)

        // Supersede page 41 (slot 1 of va_sro) and page 50 (va_swr) with newer writable twins.
        let _ = add_twin(0x6_0000_0000, MEM_PAGE, 28, 601, true, &[41]);
        let _ = add_twin(0x7_0000_0000, MEM_PAGE, 28, 602, true, &[50]);

        // Right after an unmap (`xn_coh_demat_check_cand_ex`) only twins without rows go.
        let mut fl = 0u8;
        assert_eq!(xn_coh_demat_check_cand_ex(ra, sid_uro, &mut fl), 0);
        assert_eq!(xn_coh_demat_check_cand_ex(ra, sid_uwr, &mut fl), 0);

        // Drop the UAV row; the SRV row stays.
        assert_eq!(xn_ra_drop_row(ra, uwr_uav_row, uwr_uav_gen, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        xn_ra_out_free(&mut out);
        assert_eq!(xn_ra_exec_row_freed(ra, uwr_uav_row, uwr_uav_gen), XN_RA_OK);

        // Sweep 1 (grace 2): nothing yet (unmapped ones have a grace of 1).
        let mut sbuf = [XnCohDematSweepCand::default(); 16];
        let mut slist = XnCohDematSweepCandList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
        xn_coh_demat_sweep_cands(ra, 2, sbuf.as_mut_ptr(), 16, &mut slist);
        assert_eq!(slist.count, 0);
        xn_coh_demat_sweep_cands_free(&mut slist);

        // Sweep 2: UnmappedRo and UnmappedWr, both with an SRV row, so without the ROWLESS flag.
        xn_coh_demat_sweep_cands(ra, 2, sbuf.as_mut_ptr(), 16, &mut slist);
        let items2: Vec<(u32, u32, u8)> = (0..slist.count as usize)
            .map(|i| {
                let it = *slist.items.add(i);
                (it.stor_id, it.handle, it.flags)
            })
            .collect();
        xn_coh_demat_sweep_cands_free(&mut slist);
        assert!(
            items2.contains(&(sid_uro, 501, XN_COH_DEMAT_REQUIRE_IDLE)),
            "UnmappedRo with live SRV row must emit row-safe flags, got {:?}",
            items2
        );
        assert!(
            items2.contains(&(
                sid_uwr,
                502,
                XN_COH_DEMAT_ALLOW_WRITTEN | XN_COH_DEMAT_REQUIRE_IDLE
            )),
            "UnmappedWr with SRV-only row must emit row-safe flags, got {:?}",
            items2
        );
        // SupersededStale read-only is within its grace, the live twin is never listed, SupersededStale writable is
        // blocked by its SRV row.
        assert_eq!(items2.len(), 2);

        // A dropped row is Releasing and blocks until exec_row_freed.
        assert_eq!(xn_ra_drop_row(ra, uro_row, uro_gen, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        xn_ra_out_free(&mut out);
        assert_eq!(xn_coh_demat_check_cand_ex(ra, sid_uro, &mut fl), 0);
        assert_eq!(xn_ra_exec_row_freed(ra, uro_row, uro_gen), XN_RA_OK);
        // Without rows: the ROWLESS flag.
        assert_eq!(xn_coh_demat_check_cand_ex(ra, sid_uro, &mut fl), 501);
        assert_eq!(fl, XN_COH_DEMAT_ROWLESS | XN_COH_DEMAT_REQUIRE_IDLE);
        xn_coh_mark_dematerialized(ra, sid_uro);
        xn_coh_mark_dematerialized(ra, sid_uwr);

        // Sweep 3: mapped SupersededStale twins (503, 504) stay while they have live SRV rows, because descriptor reads
        // would not make them again. Without rows both can go.
        xn_coh_demat_sweep_cands(ra, 2, sbuf.as_mut_ptr(), 16, &mut slist);
        assert_eq!(slist.count, 0, "mapped SupersededStale with live SRV rows must NOT demat");
        xn_coh_demat_sweep_cands_free(&mut slist);

        // Dropping its SRV row (and exec_row_freed) lets 503 go.
        assert_eq!(xn_ra_drop_row(ra, sro_row, sro_gen, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        xn_ra_out_free(&mut out);
        assert_eq!(xn_coh_demat_check_cand_ex(ra, sid_sro, &mut fl), 0);
        assert_eq!(xn_ra_exec_row_freed(ra, sro_row, sro_gen), XN_RA_OK);
        assert_eq!(xn_coh_demat_check_cand_ex(ra, sid_sro, &mut fl), 503);
        assert_eq!(fl, XN_COH_DEMAT_ROWLESS | XN_COH_DEMAT_ALLOW_WRITTEN | XN_COH_DEMAT_REQUIRE_IDLE);
        xn_coh_mark_dematerialized(ra, sid_sro);

        // Reviving it clears gpu_lost and returns sid_sro; current() and sync() make it Both again.
        assert_eq!(xn_coh_revive_prepare(ra, tid_sro), sid_sro);
        {
            let mut mk_b = [XnCohMark::default(); 16];
            let mut mk_l = XnCohMarkList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            let mut old_b = [XnCohOldItem::default(); 16];
            let mut old_l = XnCohOldItemList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            let _ = xn_coh_current_begin(ra, sid_sro, 0, mk_b.as_mut_ptr(), 16, &mut mk_l, old_b.as_mut_ptr(), 16, &mut old_l);
            xn_coh_marks_free(&mut mk_l);
            xn_coh_old_items_free(&mut old_l);
            let mut has_dead = 0u8;
            xn_coh_current_finish(ra, sid_sro, PartState::Cpu as u8, std::ptr::null(), 0, mk_b.as_mut_ptr(), 16, &mut mk_l, &mut has_dead);
            xn_coh_marks_free(&mut mk_l);
            xn_coh_unpin_stor(ra, sid_sro);
            let mut ch_b = [XnCohChange::default(); 16];
            let mut ch_l = XnCohChangeList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            let _ = xn_coh_sync_begin(ra, ch_b.as_mut_ptr(), 16, &mut ch_l, mk_b.as_mut_ptr(), 16, &mut mk_l);
            xn_coh_changes_free(&mut ch_l);
            xn_coh_marks_free(&mut mk_l);
            xn_coh_handed_done(ra);
        }

        // Drop swr's UAV row: its SRV row still blocks it. Without that it goes, even with the RTV target_pin.
        assert_eq!(xn_ra_drop_row(ra, swr_uav_row, swr_uav_gen, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        xn_ra_out_free(&mut out);
        assert_eq!(xn_coh_demat_check_cand_ex(ra, sid_swr, &mut fl), 0);
        assert_eq!(xn_ra_exec_row_freed(ra, swr_uav_row, swr_uav_gen), XN_RA_OK);
        assert_eq!(xn_coh_demat_check_cand_ex(ra, sid_swr, &mut fl), 0);
        assert_eq!(xn_ra_drop_row(ra, swr_row, swr_gen, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        xn_ra_out_free(&mut out);
        assert_eq!(xn_coh_demat_check_cand_ex(ra, sid_swr, &mut fl), 0);
        assert_eq!(xn_ra_exec_row_freed(ra, swr_row, swr_gen), XN_RA_OK);
        assert_eq!(xn_coh_demat_check_cand_ex(ra, sid_swr, &mut fl), 504);
        assert_eq!(fl, XN_COH_DEMAT_ROWLESS | XN_COH_DEMAT_ALLOW_WRITTEN | XN_COH_DEMAT_REQUIRE_IDLE);
        assert_eq!(xn_ra_unpin_target(ra, ra_swr), XN_RA_OK);
        xn_coh_mark_dematerialized(ra, sid_swr);

        // The live twin is never listed, however many sweeps.
        for _ in 0..4 {
            xn_coh_demat_sweep_cands(ra, 0, sbuf.as_mut_ptr(), 16, &mut slist);
            assert_eq!(slist.count, 0, "mapped live twin must NEVER be dematerialized");
            xn_coh_demat_sweep_cands_free(&mut slist);
        }

        let _ = (uwr_row, uwr_gen, sro_row, sro_gen, XN_COH_DEMAT_ALLOW_UAV_ROWS);
        assert_eq!(xn_ra_assert_invariants(ra), XN_RA_OK);
        xn_ra_destroy(ra);
    }
}

#[test]
fn aliased_rt_gpu_wrote_stale_and_zombie_remap() {
    use crate::coh_ffi::{
        xn_coh_add_ex, xn_coh_changes_free, xn_coh_current_begin, xn_coh_current_finish,
        xn_coh_demat_sweep_cands, xn_coh_demat_sweep_cands_free, xn_coh_gpu_wrote_ep,
        xn_coh_handed_done, xn_coh_mapped_apply_page, xn_coh_mark_dematerialized,
        xn_coh_marks_free, xn_coh_mem_stats, xn_coh_old_items_free, xn_coh_revive_prepare,
        xn_coh_set_explicit_write, xn_coh_sync_begin, xn_coh_sync_one_mips, xn_coh_u32_list_free,
        xn_coh_unpin_stor, XnCohBreakdown, XnCohChange, XnCohChangeList, XnCohDematSweepCand,
        XnCohDematSweepCandList, XnCohLayout, XnCohMark, XnCohMarkList, XnCohOldItem,
        XnCohOldItemList, XnCohU32List, XN_COH_DEMAT_ALLOW_WRITTEN, XN_COH_DEMAT_REQUIRE_IDLE,
        XN_COH_DEMAT_ROWLESS,
    };
    use crate::core::coherence::MEM_NONE;
    use crate::ffi::xn_ra_pin_target;

    let make_c_layout = |va: u64, bytes: u64, fmt: u32, fam: u8| XnCohLayout {
        va,
        bytes,
        plane_at: [0, 0],
        plane_bytes: [bytes, 0],
        meta_at: [0, 0],
        meta_bytes: [0, 0],
        mode: 0,
        dim: 2,
        width: 128,
        height: (bytes / 512).max(1) as u32,
        depth: 1,
        levels: 1,
        slices: 1,
        format: fmt,
        planes: 1,
        nmeta: 0,
        family: fam,
        plane0_e: 2,
        plane0_block: 1,
        _pad: [0; 3],
    };

    unsafe {
        let ra = xn_ra_create(64);
        xn_coh_set_explicit_write(ra, 1);
        let vd = c_vd();
        let mut fx = [XnRaEffect::default(); 8];
        let mut out = XnRaOut::default();

        let add_twin = |va: u64, bytes: u64, fmt: u32, fam: u8, handle: u32, wr: bool, start_gpu: bool, pages: &[u32]| -> (u32, u32, u64) {
            let lay = make_c_layout(va, bytes, fmt, fam);
            let mut tid = 0u32;
            let mut sid = 0u32;
            let mut fresh = 0u8;
            assert_eq!(
                xn_coh_add_ex(
                    ra, &lay, std::ptr::null(), handle, 0, u8::from(wr),
                    pages.as_ptr(), pages.len() as u32, 0, &mut tid, &mut sid, &mut fresh,
                ),
                0
            );
            let mut mk_buf = [XnCohMark::default(); 16];
            let mut mk_list = XnCohMarkList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            let mut old_buf = [XnCohOldItem::default(); 16];
            let mut old_list = XnCohOldItemList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
            let _ = xn_coh_current_begin(ra, sid, u8::from(start_gpu), mk_buf.as_mut_ptr(), 16, &mut mk_list, old_buf.as_mut_ptr(), 16, &mut old_list);
            xn_coh_marks_free(&mut mk_list);
            xn_coh_old_items_free(&mut old_list);
            let mut has_dead = 0u8;
            xn_coh_current_finish(
                ra, sid, if start_gpu { PartState::Gpu as u8 } else { PartState::Cpu as u8 },
                std::ptr::null(), 0, mk_buf.as_mut_ptr(), 16, &mut mk_list, &mut has_dead,
            );
            xn_coh_marks_free(&mut mk_list);
            xn_coh_unpin_stor(ra, sid);
            if !start_gpu {
                let mut ch_buf = [XnCohChange::default(); 16];
                let mut ch_list = XnCohChangeList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
                let _ = xn_coh_sync_begin(ra, ch_buf.as_mut_ptr(), 16, &mut ch_list, mk_buf.as_mut_ptr(), 16, &mut mk_list);
                xn_coh_changes_free(&mut ch_list);
                xn_coh_marks_free(&mut mk_list);
                xn_coh_handed_done(ra);
            }
            let mut k = c_key_at(va, fmt);
            k.bytes = bytes;
            let mut fx_l = [XnRaEffect::default(); 8];
            let mut out_l = XnRaOut::default();
            assert_eq!(xn_ra_create_texture(ra, &k, u8::from(wr), 0, 0, fx_l.as_mut_ptr(), 8, &mut out_l), XN_RA_OK);
            let ra_tid = out_l.tex_id;
            xn_ra_out_free(&mut out_l);
            assert_eq!(xn_ra_set_user_data(ra, ra_tid, tid, 0), XN_RA_OK);
            (tid, sid, ra_tid)
        };

        // 1. Two aliased writable targets on physical pages [100, 101], both with RTV pins and live SRV rows.
        let (tid_rta, sid_rta, ra_rta) = add_twin(0x10_0000_0000, 2 * MEM_PAGE, 28, 1, 801, true, false, &[100, 101]);
        let (tid_rtb, sid_rtb, ra_rtb) = add_twin(0x11_0000_0000, 2 * MEM_PAGE, 87, 2, 802, true, false, &[100, 101]);
        assert_eq!(xn_ra_pin_target(ra, ra_rta), XN_RA_OK);
        assert_eq!(xn_ra_pin_target(ra, ra_rtb), XN_RA_OK);
        assert_eq!(xn_ra_bind_view_row(ra, ra_rta, &vd, 0, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        xn_ra_out_free(&mut out);
        assert_eq!(xn_ra_bind_view_row(ra, ra_rtb, &vd, 0, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        let (rtb_row, rtb_gen) = (out.row_id, out.row_gen);
        xn_ra_out_free(&mut out);

        // RT_A is Stale since RT_B was added, RT_B is Both. A GPU write to RT_A without texActivate must make RT_A Gpu
        // and RT_B Stale.
        let mut mk_b = [XnCohMark::default(); 32];
        let mut mk_l = XnCohMarkList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
        xn_coh_gpu_wrote_ep(ra, tid_rta, std::ptr::null(), 0, 1, 0, mk_b.as_mut_ptr(), 32, &mut mk_l, std::ptr::null_mut());
        xn_coh_marks_free(&mut mk_l);

        let mut b = XnCohBreakdown::default();
        xn_coh_mem_stats(ra, &mut b);
        assert_eq!(b.stale_wr_bytes, 2 * MEM_PAGE, "RT_B must be SupersededStale WR after RT_A gpu_wrote");
        assert_eq!(b.exact_ov_phys_wr_bytes, 4 * MEM_PAGE);

        // RT_B stays while it has a live SRV row. Without rows, even with its RTV pin, it goes after grace 4.
        let mut sbuf = [XnCohDematSweepCand::default(); 16];
        let mut slist = XnCohDematSweepCandList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
        for _ in 0..4 {
            xn_coh_demat_sweep_cands(ra, 4, sbuf.as_mut_ptr(), 16, &mut slist);
            assert_eq!(slist.count, 0);
            xn_coh_demat_sweep_cands_free(&mut slist);
        }
        xn_coh_demat_sweep_cands(ra, 4, sbuf.as_mut_ptr(), 16, &mut slist);
        assert_eq!(slist.count, 0, "mapped SupersededStale WR with live SRV row must not demat");
        xn_coh_demat_sweep_cands_free(&mut slist);
        assert_eq!(xn_ra_drop_row(ra, rtb_row, rtb_gen, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        xn_ra_out_free(&mut out);
        assert_eq!(xn_ra_exec_row_freed(ra, rtb_row, rtb_gen), XN_RA_OK);
        xn_coh_demat_sweep_cands(ra, 4, sbuf.as_mut_ptr(), 16, &mut slist);
        assert_eq!(slist.count, 1);
        assert_eq!((*slist.items).stor_id, sid_rtb);
        assert_eq!((*slist.items).handle, 802);
        assert_eq!(
            (*slist.items).flags,
            XN_COH_DEMAT_ROWLESS | XN_COH_DEMAT_ALLOW_WRITTEN | XN_COH_DEMAT_REQUIRE_IDLE
        );
        xn_coh_demat_sweep_cands_free(&mut slist);
        xn_coh_mark_dematerialized(ra, sid_rtb);

        xn_coh_mem_stats(ra, &mut b);
        assert_eq!(b.gpu_lost_textures, 1);
        assert_eq!(b.gpu_lost_bytes, 2 * MEM_PAGE);

        // A GPU write to the dematerialized RT_B must clear its gpu_lost, make it Gpu, and RT_A Stale.
        xn_coh_gpu_wrote_ep(ra, tid_rtb, std::ptr::null(), 0, 1, 0, mk_b.as_mut_ptr(), 32, &mut mk_l, std::ptr::null_mut());
        xn_coh_marks_free(&mut mk_l);
        xn_coh_mem_stats(ra, &mut b);
        assert_eq!(b.gpu_lost_textures, 0, "gpu_wrote must clear gpu_lost on rematerialized RT_B");
        assert_eq!(b.stale_wr_bytes, 2 * MEM_PAGE, "RT_A must now be SupersededStale WR");
        let _ = sid_rta;

        // 2. A remap of a gpu_lost twin without rows gives no changes, and it can still be revived.
        let va_z = 0x20_0000_0000u64;
        let (tid_z, sid_z, _ra_z) = add_twin(va_z, MEM_PAGE, 87, 3, 803, false, false, &[200]);
        let mut ch_b = [XnCohChange::default(); 8];
        let mut ch_l = XnCohChangeList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
        let mut dm_b = [0u32; 8];
        let mut dm_l = XnCohU32List { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
        // Unmap and mark it dematerialized.
        xn_coh_mapped_apply_page(ra, va_z, MEM_NONE, 1, ch_b.as_mut_ptr(), 8, &mut ch_l, mk_b.as_mut_ptr(), 32, &mut mk_l, dm_b.as_mut_ptr(), 8, &mut dm_l);
        assert_eq!(dm_l.count, 1);
        xn_coh_changes_free(&mut ch_l);
        xn_coh_marks_free(&mut mk_l);
        xn_coh_u32_list_free(&mut dm_l);
        xn_coh_mark_dematerialized(ra, sid_z);
        // Map page 201 at va_z: no upload, gpu_lost stays.
        xn_coh_mapped_apply_page(ra, va_z, 201, 1, ch_b.as_mut_ptr(), 8, &mut ch_l, mk_b.as_mut_ptr(), 32, &mut mk_l, dm_b.as_mut_ptr(), 8, &mut dm_l);
        assert_eq!(ch_l.count, 0, "tracked-rowless gpu_lost zombie must NOT rematerialize on VA page remap!");
        xn_coh_changes_free(&mut ch_l);
        xn_coh_marks_free(&mut mk_l);
        xn_coh_u32_list_free(&mut dm_l);
        xn_coh_mem_stats(ra, &mut b);
        assert_eq!(b.gpu_lost_textures, 1);
        // revive, current and sync_one_mips then upload page 201.
        assert_eq!(xn_coh_revive_prepare(ra, tid_z), sid_z);
        let mut old_b = [XnCohOldItem::default(); 8];
        let mut old_l = XnCohOldItemList { items: std::ptr::null_mut(), count: 0, heap_owned: 0, _pad: [0; 3] };
        let _ = xn_coh_current_begin(ra, sid_z, 0, mk_b.as_mut_ptr(), 32, &mut mk_l, old_b.as_mut_ptr(), 8, &mut old_l);
        xn_coh_marks_free(&mut mk_l);
        xn_coh_old_items_free(&mut old_l);
        let mut has_dead = 0u8;
        xn_coh_current_finish(ra, sid_z, PartState::Cpu as u8, std::ptr::null(), 0, mk_b.as_mut_ptr(), 32, &mut mk_l, &mut has_dead);
        xn_coh_marks_free(&mut mk_l);
        xn_coh_unpin_stor(ra, sid_z);
        let _ = xn_coh_sync_one_mips(ra, tid_z, u32::MAX, ch_b.as_mut_ptr(), 8, &mut ch_l, mk_b.as_mut_ptr(), 32, &mut mk_l);
        assert_eq!(ch_l.count, 1, "revive + sync_one on previously-skipped zombie must upload mapped page 201");
        xn_coh_changes_free(&mut ch_l);
        xn_coh_marks_free(&mut mk_l);

        // 3. Two 4 KiB read-only textures without common bytes in one 64 KiB page count no overlap, and a partly
        // unmapped 2-page texture reports its exact bytes.
        let _ = add_twin(0x30_0000_0000, 4096, 28, 4, 804, false, false, &[300]);
        let _ = add_twin(0x30_0000_1000, 4096, 28, 5, 805, false, false, &[300]);
        let _ = add_twin(0x31_0000_0000, 2 * MEM_PAGE, 28, 6, 806, false, false, &[MEM_NONE, 301]);
        // Two read-only textures at the same address, of different families and so separate storages.
        let _ = add_twin(0x32_0000_0000, MEM_PAGE, 28, 7, 807, false, false, &[302]);
        let _ = add_twin(0x32_0000_0000, MEM_PAGE, 87, 8, 808, false, false, &[302]);

        xn_coh_mem_stats(ra, &mut b);
        assert_eq!(b.part_unmap_ro_textures, 1);
        assert_eq!(b.part_unmap_ro_bytes, 2 * MEM_PAGE);
        assert_eq!(b.part_unmap_ro_unmap_bytes, MEM_PAGE);
        // Only this pair overlaps (2 * MEM_PAGE), not the 4 KiB neighbours.
        assert_eq!(b.exact_ov_va_ro_bytes, 2 * MEM_PAGE);
        assert_eq!(b.exact_ov_phys_ro_bytes, 2 * MEM_PAGE);
        assert_eq!(b.same_va_ro_older_bytes, MEM_PAGE);

        // 4. unmap_grace is 2 sweeps when grace_sweeps >= 4.
        let va_ug = 0x33_0000_0000u64;
        let (_tid_ug, sid_ug, ra_ug) = add_twin(va_ug, MEM_PAGE, 87, 9, 809, false, false, &[303]);
        assert_eq!(xn_ra_bind_view_row(ra, ra_ug, &vd, 0, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
        xn_ra_out_free(&mut out);
        xn_coh_mapped_apply_page(ra, va_ug, MEM_NONE, 1, ch_b.as_mut_ptr(), 8, &mut ch_l, mk_b.as_mut_ptr(), 32, &mut mk_l, dm_b.as_mut_ptr(), 8, &mut dm_l);
        xn_coh_changes_free(&mut ch_l);
        xn_coh_marks_free(&mut mk_l);
        xn_coh_u32_list_free(&mut dm_l);
        // Sweeps 1 and 2: not yet.
        for _ in 0..2 {
            xn_coh_demat_sweep_cands(ra, 4, sbuf.as_mut_ptr(), 16, &mut slist);
            let has_ug = (0..slist.count as usize).any(|i| (*slist.items.add(i)).stor_id == sid_ug);
            assert!(!has_ug, "unmap_grace must be 2 sweeps when grace_sweeps >= 4");
            xn_coh_demat_sweep_cands_free(&mut slist);
        }
        // Sweep 3: listed.
        xn_coh_demat_sweep_cands(ra, 4, sbuf.as_mut_ptr(), 16, &mut slist);
        let has_ug = (0..slist.count as usize).any(|i| (*slist.items.add(i)).stor_id == sid_ug);
        assert!(has_ug, "sid_ug must emit after 2 sweeps when grace_sweeps >= 4");
        xn_coh_demat_sweep_cands_free(&mut slist);

        assert_eq!(xn_ra_assert_invariants(ra), XN_RA_OK);
        xn_ra_destroy(ra);
    }
}

#[test]
fn test_d2_row_content_interning_and_publish_effect() {
    let mut ra = ResourceAuthority::new(16);
    let t1 = ra.create_texture(key_at(0x41_0000_0000, 28), MEM_PAGE, true).tex_id;
    let t2 = ra.create_texture(key_at(0x42_0000_0000, 28), MEM_PAGE, false).tex_id;
    let base = ViewDesc {
        format: (70u32 << 16) | 28u32,
        view_type: 2,
        base_level: 0,
        levels: 2,
        base_slice: 0,
        slices: 1,
        is_stencil: false,
    };

    // 1. A new SRV takes a row and gives PublishRow.
    let r_srv = ra.bind_view_row(t1, base, false, 0x100, 0x200).unwrap();
    assert_eq!(r_srv.effects, vec![Effect::PublishRow { row: r_srv.row_id, generation: r_srv.row_gen }]);
    assert_eq!(ra.surface(t1).unwrap().rows.len(), 1);

    // 2. The same view again: same (row, gen), no effect, not entered twice in surface.rows.
    let r_dup = ra.bind_view_row(t1, base, false, 0x100, 0x200).unwrap();
    assert_eq!(r_dup.row_id, r_srv.row_id);
    assert_eq!(r_dup.row_gen, r_srv.row_gen);
    assert!(r_dup.effects.is_empty());
    assert_eq!(ra.surface(t1).unwrap().rows.len(), 1);

    // 3. Each part of the key gives its own row: format, view_type, mip, slice, stencil, is_uav, word1, word3, texture.
    let mut distinct = vec![r_srv.row_id];
    let variants: Vec<(TexId, ViewDesc, bool, u32, u32)> = vec![
        (t1, ViewDesc { format: (80u32 << 16) | 87u32, ..base }, false, 0x100, 0x200),
        (t1, ViewDesc { view_type: 3, ..base }, false, 0x100, 0x200),
        (t1, ViewDesc { base_level: 1, levels: 1, ..base }, false, 0x100, 0x200),
        (t1, ViewDesc { base_slice: 1, ..base }, false, 0x100, 0x200),
        (t1, ViewDesc { is_stencil: true, ..base }, false, 0x100, 0x200),
        (t1, base, true, 0x100, 0x200), // UAV vs SRV
        (t1, base, false, 0x101, 0x200), // word1
        (t1, base, false, 0x100, 0x201), // word3 (swizzle)
        (t2, base, false, 0x100, 0x200), // different texture
    ];
    for (tid, vd, is_uav, w1, w3) in variants {
        let out = ra.bind_view_row(tid, vd, is_uav, w1, w3).unwrap();
        assert_eq!(out.effects, vec![Effect::PublishRow { row: out.row_id, generation: out.row_gen }]);
        assert!(!distinct.contains(&out.row_id), "distinct key collided with existing row {:?}", out.row_id);
        distinct.push(out.row_id);
    }
    assert_eq!(ra.surface(t1).unwrap().rows.len(), 9);
    assert_eq!(ra.surface(t2).unwrap().rows.len(), 1);
    ra.assert_invariants();

    // 4. Release of t1 retires its 9 rows and forgets its views, and leaves t2 alone.
    let rel = ra.release_texture(t1).unwrap();
    assert_eq!(rel.effects.len(), 9);
    assert_eq!(ra.stats().live_rows, 1);
    let r_t2_again = ra.bind_view_row(t2, base, false, 0x100, 0x200).unwrap();
    assert!(r_t2_again.effects.is_empty());
    assert_eq!(r_t2_again.row_id, distinct[9]);
    for fx in rel.effects {
        if let Effect::ClearRow { row, generation } = fx {
            ra.exec_row_freed(row, generation);
        }
    }
    ra.assert_invariants();
}

/// `remove` frees a TexId at once and a later add uses it again, while the removed storage lives on until it is told
/// gone. By handle, the old one still finds the removed storage, never the TexId's new owner; once told gone it finds
/// nothing.
#[test]
fn test_stor_of_handle_survives_texid_reuse() {
    use crate::core::coherence::{CohLayout, CohTexAll, CohTexLevel, CohTexPlane, Coherence, HS_FREED, HS_REMOVED, HS_REUSED, HS_SCANNED, MEM_PAGE};
    let make_layout = |va: u64, bytes: u64| CohLayout {
        va,
        bytes,
        mode: 0,
        planes: 1,
        nmeta: 0,
        family: 0,
        plane0_e: 2,
        plane0_block: 1,
        plane_at: [0, 0],
        plane_bytes: [bytes, 0],
        meta_at: [0, 0],
        meta_bytes: [0, 0],
        dim: 2,
        width: 128,
        height: (bytes / 512) as u32,
        depth: 1,
        levels: 1,
        slices: 1,
        format: 28,
    };
    let make_all = |bytes: u64| {
        let mut all = CohTexAll::default();
        all.planes = 1;
        all.bytes = bytes;
        all.align = 256;
        let mut pl = CohTexPlane::default();
        pl.slab = bytes;
        pl.bytes = bytes;
        pl.e = 2;
        pl.log2 = 2;
        pl.block = 1;
        pl.tail = 1;
        pl.levels = 1;
        pl.slabs = 1;
        pl.level[0] = CohTexLevel { base: 0, bytes, pitch: 128, w: 128, h: (bytes / 512) as u32, d: 1, ..CohTexLevel::default() };
        all.plane[0] = pl;
        Box::new(all)
    };
    let mut coh = Coherence::new();
    let (va1, va2) = (0x6_0000_0000u64, 0x7_0000_0000u64);
    let (tid1, sid1, _) = coh.add(make_layout(va1, MEM_PAGE), Some(make_all(MEM_PAGE)), 41138, 0, false, &[300]).unwrap();
    coh.unpin_stor(sid1);
    assert_eq!(coh.stor_of_handle(tid1, 41138), (Some(sid1), 0));
    assert_eq!(coh.stor_of_handle(tid1, 7).0, None, "a handle no storage has");

    // The guest destroys it: the TexId is freed, the storage is dead but not told gone.
    let _ = coh.remove(tid1, 0);
    assert_eq!(coh.stor_of_handle(tid1, 41138), (Some(sid1), HS_FREED | HS_SCANNED | HS_REMOVED));

    // A new texture reuses the TexId (another handle, another VA).
    let (tid2, sid2, _) = coh.add(make_layout(va2, MEM_PAGE), Some(make_all(MEM_PAGE)), 50000, 0, false, &[301]).unwrap();
    coh.unpin_stor(sid2);
    assert_eq!(tid2, tid1, "the freed TexId is reused");
    assert_ne!(sid2, sid1);
    assert_eq!(coh.stor_of_handle(tid1, 41138), (Some(sid1), HS_REUSED | HS_SCANNED | HS_REMOVED), "old handle: the dead storage");
    assert_eq!(coh.stor_of_handle(tid1, 50000), (Some(sid2), 0), "new handle: the new storage");
    let (info, _) = coh.twin_info_h(tid1, 41138);
    assert_eq!(info.map(|i| (i.va, i.handle)), Some((va1, 41138)));
    assert_eq!(coh.twin_info(tid1).map(|i| i.handle), Some(50000), "the TexId alone names the new texture");

    // Told gone: the old handle finds nothing.
    let gone = coh.take_ready_gone();
    assert!(gone.iter().any(|g| g.handle == 41138), "{gone:?}");
    assert_eq!(coh.stor_of_handle(tid1, 41138).0, None);
}

#[test]
fn test_remove_handle_swap_invalidates_both_to_cpu() {
    use crate::core::coherence::{CohLayout, Coherence, PartState, MEM_PAGE};
    let mut coh = Coherence::new();
    let va = 0x8_0000_0000u64;
    let lay = CohLayout {
        va, bytes: MEM_PAGE, mode: 0, planes: 1, nmeta: 0, family: 1, plane0_e: 2, plane0_block: 1,
        plane_at: [0, 0], plane_bytes: [MEM_PAGE, 0], meta_at: [0, 0], meta_bytes: [0, 0],
        dim: 2, width: 128, height: 128, depth: 1, levels: 1, slices: 1, format: 28,
    };
    let (tid1, sid1, fresh1) = coh.add(lay, None, 1001, 0, false, &[400]).unwrap();
    assert!(fresh1);
    let _ = coh.current_begin(sid1, false);
    let _ = coh.current_finish(sid1, PartState::Cpu, &[]);
    coh.unpin_stor(sid1);
    let (mut ch, mut mk) = (Vec::new(), Vec::new());
    let _ = coh.sync_begin(&mut ch, &mut mk);
    assert_eq!(coh.twin_info(tid1).unwrap().n_both, 4);

    // A second texture on the same storage, with its own empty handle 1002.
    let (tid2, sid2, fresh2) = coh.add(lay, None, 1002, 0, false, &[400]).unwrap();
    assert!(!fresh2);
    assert_eq!(sid2, sid1);
    coh.unpin_stor(sid2);

    // Removing tid1 makes 1002 the storage's handle: Both must become Cpu and be queued, since 1002 has no content.
    let (_, imm_gone, _) = coh.remove(tid1, 7);
    assert_eq!(imm_gone.map(|g| g.handle), Some(1001));
    let info = coh.twin_info(tid2).unwrap();
    assert_eq!(info.handle, 1002);
    assert_eq!(info.n_both, 0);
    assert_eq!(info.n_cpu, 4);
    assert_eq!(coh.sync_dirty.load(std::sync::atomic::Ordering::SeqCst), 1);
    ch.clear();
    mk.clear();
    let _ = coh.sync_begin(&mut ch, &mut mk);
    assert_eq!(ch.len(), 1);
    assert_eq!(ch[0].handle, 1002);
    assert_eq!(ch[0].parts, 0xF);
    coh.assert_invariants();
}

#[test]
fn cold_readback_coalesce() {
    use crate::core::coherence::{Coherence, PartState, TouchBeginResult, MEM_PAGE};
    use crate::core::tex_jobs::{CohLayout, CohTexAll, CohTexLevel, CohTexPlane};

    let make_layout = |va: u64, bytes: u64| CohLayout {
        va, bytes, mode: 255, planes: 1, nmeta: 0, family: 1, plane0_e: 2, plane0_block: 1,
        plane_at: [0, 0], plane_bytes: [bytes, 0], meta_at: [0, 0], meta_bytes: [0, 0],
        dim: 2, width: 256, height: (bytes / 1024) as u32, depth: 1, levels: 1, slices: 1, format: 87,
    };
    let make_all = |bytes: u64| {
        let mut p0 = CohTexPlane::default();
        p0.bytes = bytes; p0.slab = bytes; p0.e = 2; p0.block = 1; p0.levels = 1; p0.slabs = 1;
        p0.level[0] = CohTexLevel {
            base: 0, bytes, pitch: 256, tx: 0, ty: 0, w: 256, h: (bytes / 1024) as u32, d: 1, row: 1024,
            in_tail: 0, tail_bytes: 0,
        };
        CohTexAll { plane: [p0, CohTexPlane::default()], planes: 1, mode: 255, d3: 0, nmeta: 0, bytes, align: 256, meta_at: [0, 0], meta_bytes: [0, 0] }
    };

    let mut coh = Coherence::new();
    coh.set_explicit_write(true);
    let va = 0x6_0000_0000u64;
    let bytes = 2 * MEM_PAGE; // 128 KiB = 2 slots = 8 parts
    let (_tid, sid, _) = coh.add(make_layout(va, bytes), Some(Box::new(make_all(bytes))), 950, 0, true, &[400, 401]).unwrap();
    let _ = coh.current_begin(sid, true);
    let _ = coh.current_finish(sid, PartState::Gpu, &[]);
    coh.unpin_stor(sid);

    // 1) A CPU read with coalesce=true exports all 8 parts of both pages in one job.
    let res = coh.touch_begin_page_ex(400, 0, false, true, false, va, 4, false, true, true, None, None);
    let items = match res {
        TouchBeginResult::Readback { items } => items,
        other => panic!("expected Readback, got {:?}", other),
    };
    assert_eq!(items.len(), 8, "cold read must coalesce all 8 parts across 2 slots");
    let job_tuples: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.lo, it.hi, it.has_merge)).collect();
    let jobs = coh.touch_readback_jobs(None, &job_tuples, false);
    assert_eq!(jobs.len(), 1, "contiguous 128 KiB spans must coalesce into 1 download job");
    assert_eq!(jobs[0].bytes, bytes);
    let done_quads: Vec<_> = items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect();
    coh.touch_readback_done_parts(5, &done_quads);
    coh.assert_invariants();

    // Then touching page 0 and page 1 again is Done at once with grant_mask=0xF.
    match coh.touch_begin_page_ex(400, 0, false, false, false, va, 4, false, true, true, None, None) {
        TouchBeginResult::Done { grant_mask, .. } => assert_eq!(grant_mask, 0xF),
        other => panic!("expected Done grant_mask=0xF on page 0, got {:?}", other),
    }
    match coh.touch_begin_page_ex(401, 0, false, true, false, va + MEM_PAGE, 4, false, true, true, None, None) {
        TouchBeginResult::Done { grant_mask, .. } => assert_eq!(grant_mask, 0xF),
        other => panic!("expected Done grant_mask=0xF on page 1, got {:?}", other),
    }

    // 3) A CPU write fault never takes extra parts along.
    let va2 = 0x6_1000_0000u64;
    let (_tid2, sid2, _) = coh.add(make_layout(va2, bytes), Some(Box::new(make_all(bytes))), 951, 0, true, &[402, 403]).unwrap();
    let _ = coh.current_begin(sid2, true);
    let _ = coh.current_finish(sid2, PartState::Gpu, &[]);
    coh.unpin_stor(sid2);
    let witems = match coh.touch_begin_page_ex(402, 0, true, true, false, va2, 4, false, true, true, None, None) {
        TouchBeginResult::Readback { items } => items,
        other => panic!("expected Readback on write fault, got {:?}", other),
    };
    assert_eq!(witems.len(), 1, "write fault must stay single-part");
    let wquads: Vec<_> = witems.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect();
    coh.touch_readback_done_parts(30, &wquads);
    coh.assert_invariants();
}

// The epoch that a readback waits for, and every condition that makes exec wait for everything instead.
#[test]
fn readback_scope_epoch_and_fallbacks() {
    use crate::coh_ffi::{xn_coh_readback_scope, XnCohRbScope, XnCohTouchItem};
    use crate::core::coherence::{
        Coherence, PartState, StorId, TouchBeginResult, MEM_PAGE, RB_SCOPE_ALIAS, RB_SCOPE_ALIAS_VA, RB_SCOPE_UNKNOWN,
    };
    use crate::core::tex_jobs::{CohLayout, CohTexAll, CohTexLevel, CohTexPlane};

    let make_layout = |va: u64, bytes: u64| CohLayout {
        va, bytes, mode: 255, planes: 1, nmeta: 0, family: 1, plane0_e: 2, plane0_block: 1,
        plane_at: [0, 0], plane_bytes: [bytes, 0], meta_at: [0, 0], meta_bytes: [0, 0],
        dim: 2, width: 256, height: (bytes / 1024) as u32, depth: 1, levels: 1, slices: 1, format: 87,
    };
    let make_all = |bytes: u64| {
        let mut p0 = CohTexPlane::default();
        p0.bytes = bytes; p0.slab = bytes; p0.e = 2; p0.block = 1; p0.levels = 1; p0.slabs = 1;
        p0.level[0] = CohTexLevel {
            base: 0, bytes, pitch: 256, tx: 0, ty: 0, w: 256, h: (bytes / 1024) as u32, d: 1, row: 1024,
            in_tail: 0, tail_bytes: 0,
        };
        CohTexAll { plane: [p0, CohTexPlane::default()], planes: 1, mode: 255, d3: 0, nmeta: 0, bytes, align: 256, meta_at: [0, 0], meta_bytes: [0, 0] }
    };
    // Cold read of page 400 part 0: (items as (stor, write_gen), items as quads for readback_done).
    let read_items = |coh: &mut Coherence, va: u64| -> Vec<(StorId, u32, usize, u64)> {
        match coh.touch_begin_page_ex(400, 0, false, true, false, va, 4, false, true, true, None, None) {
            TouchBeginResult::Readback { items } => items.iter().map(|it| (it.stor_id, it.slot_idx, it.part as usize, it.write_gen)).collect(),
            other => panic!("expected Readback, got {:?}", other),
        }
    };
    let pairs = |q: &[(StorId, u32, usize, u64)]| -> Vec<(StorId, u64)> { q.iter().map(|&(s, _, _, w)| (s, w)).collect() };

    let mut coh = Coherence::new();
    let va = 0x6_2000_0000u64;
    let bytes = MEM_PAGE;
    let (tid, sid, _) = coh.add(make_layout(va, bytes), Some(Box::new(make_all(bytes))), 960, 0, true, &[400]).unwrap();
    let _ = coh.current_begin(sid, true);
    let _ = coh.current_finish(sid, PartState::Gpu, &[]);
    coh.unpin_stor(sid);

    // 1) A writable add starts `Gpu` without an epoch -> UNKNOWN.
    let st = coh.stor(sid).unwrap();
    assert!(st.rb_poison && st.rb_epoch == 0 && st.n_gpu > 0);
    let q = read_items(&mut coh, va);
    let (e0, f0, w0) = coh.readback_scope(&pairs(&q));
    assert_eq!((e0, f0 & RB_SCOPE_UNKNOWN, w0), (0, RB_SCOPE_UNKNOWN, 0));
    coh.touch_readback_done_parts(1, &q);
    // Every part read back: no longer poisoned.
    assert_eq!(coh.stor(sid).unwrap().n_gpu, 0);
    assert!(!coh.stor(sid).unwrap().rb_poison);
    coh.assert_invariants();

    // 2) Stamped writes: the epoch is the max over marks (never lowered), flags clean.
    let _ = coh.gpu_wrote_ep(tid, 1, 100);
    assert!(coh.stor(sid).unwrap().n_gpu > 0, "Both -> Gpu on a GPU write");
    let _ = coh.gpu_wrote_ep(tid, 1, 90);
    assert_eq!(coh.stor(sid).unwrap().rb_epoch, 100, "an older epoch never lowers the stamp");
    let _ = coh.gpu_wrote_ep(tid, 1, 150);
    let q = read_items(&mut coh, va);
    assert_eq!(coh.readback_scope(&pairs(&q)), (150, 0, 0));

    // 2b) The scope right after a mark: a tag-3 stamp of 120 doesn't lower the epoch of 150; it is the largest of all
    // marks.
    let (_, sc_e, sc_f) = coh.gpu_wrote_areas_ep_scope(tid, &[], 3, 120);
    assert_eq!((sc_e, sc_f), (150, 0));
    let (_, sc_e, sc_f) = coh.gpu_wrote_areas_ep_scope(tid, &[], 3, 155);
    assert_eq!((sc_e, sc_f), (155, 0));
    assert_eq!(coh.gpu_wrote_areas_ep_scope(0xFFFF_FFF0, &[], 3, 1).2, RB_SCOPE_UNKNOWN, "unknown texture");
    assert_eq!(coh.readback_scope(&pairs(&q)).0, 155, "the touch items' scope agrees");

    // 3) A write marked after touch_begin moves the write generation, so readback_done keeps `Gpu`.
    let _ = coh.gpu_wrote_ep(tid, 1, 160);
    let (e3, f3, w3) = coh.readback_scope(&pairs(&q));
    assert_eq!((e3, f3), (160, 0));
    assert_eq!(w3 as usize, q.len());
    coh.touch_readback_done_parts(2, &q);
    assert!(coh.stor(sid).unwrap().n_gpu > 0, "write_gen recheck keeps the part Gpu");
    coh.assert_invariants();

    // 4) A write without a stamp poisons while any part is Gpu -> UNKNOWN.
    let (_, _, sc_f) = coh.gpu_wrote_areas_ep_scope(tid, &[], 3, 0);
    assert_eq!(sc_f & RB_SCOPE_UNKNOWN, RB_SCOPE_UNKNOWN);
    let q = read_items(&mut coh, va);
    assert_eq!(coh.readback_scope(&pairs(&q)).1 & RB_SCOPE_UNKNOWN, RB_SCOPE_UNKNOWN);
    coh.touch_readback_done_parts(3, &q);
    assert!(!coh.stor(sid).unwrap().rb_poison, "cleared once no part is Gpu");

    // 5) A raw write over the storage's bytes raises its epoch, whatever the part's state; one beside them doesn't.
    let _ = coh.gpu_wrote_ep(tid, 1, 200);
    let _ = coh.invalidate_raw_write_page_ep(400, 0, 64, 300);
    assert_eq!(coh.stor(sid).unwrap().rb_epoch, 300);
    let _ = coh.invalidate_raw_write_page_ep(401, 0, 64, 400);
    assert_eq!(coh.stor(sid).unwrap().rb_epoch, 300, "another page leaves the stamp");
    let _ = coh.invalidate_raw_write_page_ep(400, 0, 64, 0);
    assert!(coh.stor(sid).unwrap().rb_poison, "an unstamped raw write poisons");
    let q = read_items(&mut coh, va);
    coh.touch_readback_done_parts(4, &q);
    assert!(!coh.stor(sid).unwrap().rb_poison);

    // 6) Another storage at another address on the same physical page, sharing every byte -> ALIAS_VA, its epoch folded
    // in; GPU-dirty without an epoch -> ALIAS too.
    let va2 = 0x6_3000_0000u64;
    let (tid2, sid2, _) = coh.add(make_layout(va2, bytes), Some(Box::new(make_all(bytes))), 961, 0, true, &[400]).unwrap();
    let _ = coh.current_begin(sid2, true);
    let _ = coh.current_finish(sid2, PartState::Gpu, &[]);
    coh.unpin_stor(sid2);
    let _ = coh.gpu_wrote_ep(tid, 1, 600);
    let _ = coh.gpu_wrote_ep(tid2, 1, 610);
    assert!(coh.stor(sid).unwrap().shared_page_slots > 0 && coh.stor(sid2).unwrap().shared_page_slots > 0);
    let (e7, f7, _) = coh.readback_scope(&[(sid, coh.stor(sid).unwrap().write_gen)]);
    assert_eq!((e7, f7 & (RB_SCOPE_ALIAS | RB_SCOPE_ALIAS_VA)), (610, RB_SCOPE_ALIAS_VA));
    let _ = coh.gpu_wrote_ep(tid2, 1, 0);   // unstamped: poisons sid2 while a part is Gpu
    let f7b = coh.readback_scope(&[(sid, coh.stor(sid).unwrap().write_gen)]).1;
    assert_eq!(f7b & (RB_SCOPE_ALIAS | RB_SCOPE_ALIAS_VA), RB_SCOPE_ALIAS | RB_SCOPE_ALIAS_VA);

    // 7) Missing / removed storages and empty item lists -> UNKNOWN.
    assert_eq!(coh.readback_scope(&[(StorId(9999), 0)]).1 & RB_SCOPE_UNKNOWN, RB_SCOPE_UNKNOWN);
    assert_eq!(coh.readback_scope(&[]).1, RB_SCOPE_UNKNOWN);
    let _ = coh.remove(tid2, 0);
    if coh.stor(sid2).is_some() {
        assert_eq!(coh.readback_scope(&[(sid2, coh.stor(sid2).unwrap().write_gen)]).1 & RB_SCOPE_UNKNOWN, RB_SCOPE_UNKNOWN);
    }
    coh.assert_invariants();

    // 8) FFI: a null RA or no items is UNKNOWN (never a scoped wait).
    let mut out = XnCohRbScope::default();
    let it = XnCohTouchItem { stor_id: sid.0, ..Default::default() };
    xn_coh_readback_scope(std::ptr::null(), &it, 1, &mut out);
    assert_eq!(out.flags, RB_SCOPE_UNKNOWN);
    xn_coh_readback_scope(std::ptr::null(), std::ptr::null(), 0, &mut out);
    assert_eq!(out.flags, RB_SCOPE_UNKNOWN);
}

// Storages that share a physical page matter to a readback only if their bytes overlap. Same guest address: the
// neighbour's epoch is folded in (ALIAS only if it is GPU-dirty without one). Another address: ALIAS_VA.
#[test]
fn readback_scope_co_page_narrowing() {
    use crate::core::coherence::{
        Coherence, PartState, StorId, MEM_PAGE, RB_SCOPE_ALIAS, RB_SCOPE_ALIAS_VA, RB_SCOPE_UNKNOWN,
    };
    use crate::core::tex_jobs::{CohLayout, CohTexAll, CohTexLevel, CohTexPlane};

    let make_layout = |va: u64, bytes: u64| CohLayout {
        va, bytes, mode: 255, planes: 1, nmeta: 0, family: 1, plane0_e: 2, plane0_block: 1,
        plane_at: [0, 0], plane_bytes: [bytes, 0], meta_at: [0, 0], meta_bytes: [0, 0],
        dim: 2, width: 256, height: (bytes / 1024) as u32, depth: 1, levels: 1, slices: 1, format: 87,
    };
    let make_all = |bytes: u64| {
        let mut p0 = CohTexPlane::default();
        p0.bytes = bytes; p0.slab = bytes; p0.e = 2; p0.block = 1; p0.levels = 1; p0.slabs = 1;
        p0.level[0] = CohTexLevel {
            base: 0, bytes, pitch: 256, tx: 0, ty: 0, w: 256, h: (bytes / 1024) as u32, d: 1, row: 1024,
            in_tail: 0, tail_bytes: 0,
        };
        CohTexAll { plane: [p0, CohTexPlane::default()], planes: 1, mode: 255, d3: 0, nmeta: 0, bytes, align: 256, meta_at: [0, 0], meta_bytes: [0, 0] }
    };
    // A GPU-resident writable storage (poisoned by its add until something stamps it and no part is Gpu).
    let add = |coh: &mut Coherence, va: u64, bytes: u64, handle: u32, page: u32| -> (u32, StorId) {
        let (tid, sid, _) = coh.add(make_layout(va, bytes), Some(Box::new(make_all(bytes))), handle, 0, true, &[page]).unwrap();
        let _ = coh.current_begin(sid, true);
        let _ = coh.current_finish(sid, PartState::Gpu, &[]);
        coh.unpin_stor(sid);
        (tid, sid)
    };
    let scope = |coh: &Coherence, sid: StorId| coh.readback_scope(&[(sid, coh.stor(sid).unwrap().write_gen)]);
    const Q: u64 = 16384;

    // 1) Four 16 KiB storages in one 64 KiB page at one guest address: shared_page_slots > 0 for all, but no bytes in
    // common.
    let mut coh = Coherence::new();
    let base = 0x8e_b140_0000u64;
    let ring: Vec<(u32, StorId)> = (0..4u64).map(|k| add(&mut coh, base + k * Q, Q, 900 + k as u32, 500)).collect();
    for (k, &(_, sid)) in ring.iter().enumerate() { assert!(coh.stor(sid).unwrap().shared_page_slots > 0, "ring entry {k}"); }
    // Entry 0 is stamped; its neighbours are GPU-dirty and never stamped, but disjoint.
    let _ = coh.gpu_wrote_ep(ring[0].0, 1, 100);
    let (_, sid0) = ring[0];
    assert!(coh.stor(sid0).unwrap().rb_epoch == 100);
    assert!(coh.stor(ring[1].1).unwrap().rb_poison && coh.stor(ring[1].1).unwrap().n_gpu > 0);
    let (e1, f1, _) = scope(&coh, sid0);
    assert_eq!(f1 & (RB_SCOPE_ALIAS | RB_SCOPE_ALIAS_VA), 0, "disjoint co-page neighbours never alias");
    assert_eq!(e1, 100, "disjoint neighbours' epochs are not folded in");
    // Its own poison is UNKNOWN, not an alias.
    assert_eq!(f1 & RB_SCOPE_UNKNOWN, RB_SCOPE_UNKNOWN, "entry 0's own add poisoned it");
    // All stamped: each scope is its own epoch, without flags but its own poison.
    for (k, &(tid, _)) in ring.iter().enumerate() { let _ = coh.gpu_wrote_ep(tid, 1, 200 + k as u64); }
    for (k, &(_, sid)) in ring.iter().enumerate() {
        let (e, f, _) = scope(&coh, sid);
        assert_eq!((e, f & (RB_SCOPE_ALIAS | RB_SCOPE_ALIAS_VA)), (200 + k as u64, 0), "ring entry {k}");
    }
    // A raw write over entry 2's bytes stamps entry 2 only.
    let _ = coh.invalidate_raw_write_page_ep(500, 2 * Q, 2 * Q + 64, 700);
    assert_eq!(coh.stor(ring[2].1).unwrap().rb_epoch, 700);
    assert_eq!(coh.stor(ring[1].1).unwrap().rb_epoch, 201);
    assert_eq!(coh.stor(ring[3].1).unwrap().rb_epoch, 203);
    coh.assert_invariants();

    // 2) Same guest address, overlapping bytes: the neighbour's epoch is folded in, no ALIAS_VA. GPU-dirty without an
    // epoch: ALIAS.
    let mut coh = Coherence::new();
    let va = 0x8e_c000_0000u64;
    let (ta, sa) = add(&mut coh, va, MEM_PAGE, 910, 600);
    let (tb, sb) = add(&mut coh, va + Q, Q, 911, 600);          // inside A's bytes
    let _ = coh.gpu_wrote_ep(ta, 1, 300);
    let _ = coh.gpu_wrote_ep(tb, 1, 360);
    assert!(!coh.stor(sb).unwrap().rb_poison && coh.stor(sb).unwrap().n_gpu > 0);
    let (e2, f2, _) = scope(&coh, sa);
    assert_eq!((e2, f2 & (RB_SCOPE_ALIAS | RB_SCOPE_ALIAS_VA)), (360, 0), "a stamped same-VA overlap: later epoch, no fallback");
    assert!(coh.stor(sa).unwrap().rb_poison, "A's writable add started Gpu with no epoch");
    let (e2b, f2b, _) = scope(&coh, sb);
    assert_eq!((e2b, f2b & (RB_SCOPE_ALIAS | RB_SCOPE_ALIAS_VA)), (360, RB_SCOPE_ALIAS), "B overlaps the poisoned, GPU-dirty A");
    let _ = coh.gpu_wrote_ep(tb, 1, 0);                      // unstamped write: B poisoned while GPU-dirty
    assert!(coh.stor(sb).unwrap().rb_poison && coh.stor(sb).unwrap().n_gpu > 0);
    let (_, f2c, _) = scope(&coh, sa);
    assert_eq!(f2c & (RB_SCOPE_ALIAS | RB_SCOPE_ALIAS_VA), RB_SCOPE_ALIAS, "an unstamped GPU-dirty overlap falls back");
    coh.assert_invariants();

    // 3) Another guest page on the same physical page, overlapping: ALIAS_VA. Stamped: no ALIAS.
    let mut coh = Coherence::new();
    let (tx, sx) = add(&mut coh, 0x8f_0000_0000, MEM_PAGE, 920, 700);
    let (ty, sy) = add(&mut coh, 0x9f_0000_0000 + 2 * Q, Q, 921, 700); // page offset 2Q..3Q of physical page 700
    let _ = coh.gpu_wrote_ep(tx, 1, 400);
    let (_, f3, _) = scope(&coh, sx);
    assert_eq!(f3 & RB_SCOPE_ALIAS_VA, RB_SCOPE_ALIAS_VA);
    let _ = ty;
    let (_, f3y, _) = scope(&coh, sy);
    assert_eq!(f3y & RB_SCOPE_ALIAS_VA, RB_SCOPE_ALIAS_VA, "symmetric");
    // A third address on that page, bytes 0..Q: overlaps X but not Y. Y stays as it was, X gains nothing new.
    let (_tz, sz) = add(&mut coh, 0xaf_0000_0000, Q, 922, 700);
    let (_, fz, _) = scope(&coh, sz);
    assert_eq!(fz & RB_SCOPE_ALIAS_VA, RB_SCOPE_ALIAS_VA, "Z overlaps X through another VA");
    let ovl_y = coh.readback_scope(&[(sy, coh.stor(sy).unwrap().write_gen)]).1;
    assert_eq!(ovl_y & RB_SCOPE_ALIAS_VA, RB_SCOPE_ALIAS_VA, "Y still overlaps X");
    coh.assert_invariants();

    // 4) No bytes in common at another address on the same physical page: nothing.
    let mut coh = Coherence::new();
    let (tp, sp) = add(&mut coh, 0x8f_1000_0000, Q, 930, 800);
    let (_tq, _sq) = add(&mut coh, 0x9f_1000_0000 + 3 * Q, Q, 931, 800);
    let _ = coh.gpu_wrote_ep(tp, 1, 500);
    assert!(coh.stor(sp).unwrap().shared_page_slots > 0);
    let (e4, f4, _) = scope(&coh, sp);
    assert_eq!((e4, f4 & (RB_SCOPE_ALIAS | RB_SCOPE_ALIAS_VA)), (500, 0));
    coh.assert_invariants();
}

/// A CPU struct shares a 16 KiB part with a small texture whose bytes only the GPU has. Stores beside the texture stay by
/// hand for ever: a grant would expose the texture's old bytes to CPU reads, a readback would stall for bytes nobody
/// read. A store into the texture's bytes needs the readback.
#[test]
fn gpu_co_page_byhand_burst_stays_sound() {
    use crate::core::coherence::{CohLayout, Coherence, PartState, TouchBeginResult};
    let base = 0x8e_b787_0000u64;   // the 64 KiB page; the stores land in part 3 (0x...f000)
    let tex_va = base + 0xf800;      // 256-byte texture in the same part, behind the struct
    let layout = CohLayout {
        va: tex_va, bytes: 256, mode: 0, planes: 1, nmeta: 0, family: 0, plane0_e: 4, plane0_block: 1,
        plane_at: [0, 0], plane_bytes: [256, 0], meta_at: [0, 0], meta_bytes: [0, 0],
        dim: 2, width: 8, height: 8, depth: 1, levels: 1, slices: 1, format: 28,
    };
    let mut coh = Coherence::new();
    coh.set_explicit_write(true);
    let (_, sid, _) = coh.add(layout, None, 4001, 0, true, &[700]).unwrap();
    let _ = coh.current_begin(sid, true);
    let _ = coh.current_finish(sid, PartState::Gpu, &[]);
    coh.unpin_stor(sid);
    let part = 3usize;
    let before = coh.stor(sid).unwrap().clone();
    let states = |c: &Coherence| -> Vec<(PartState, u8)> { (0..4).map(|p| c.test_slot_part(sid, 0, p).unwrap()).collect() };
    let states0 = states(&coh);
    assert_eq!(states0[part].0, PartState::Gpu, "fixture: the texture's part is GPU-only");

    // 800 stores at the offsets and widths seen in the game, each a fresh fault.
    let offs: [(u64, u32); 12] = [(0x00, 8), (0x20, 8), (0x5c, 8), (0x6c, 8), (0x74, 4), (0x7c, 8),
                                  (0x84, 4), (0x88, 4), (0x8c, 8), (0x9c, 8), (0xac, 8), (0xdc, 8)];
    for i in 0..800usize {
        let (o, w) = offs[i % offs.len()];
        let r = coh.touch_begin_page_ex(700, part, true, true, true, base + 0xf000 + o, w, true, true, false, None, None);
        assert!(matches!(r, TouchBeginResult::ByHand), "store {i} at +{o:#x}: {r:?}");
    }
    let st = coh.stor(sid).unwrap();
    assert_eq!(states(&coh), states0, "no part changed state; a Gpu holder never counts toward the Both grant cap");
    assert_eq!((st.n_gpu, st.n_cpu, st.n_both), (before.n_gpu, before.n_cpu, before.n_both));
    coh.assert_invariants();

    // A store over the texture's bytes needs a readback, never a silent grant.
    let r = coh.touch_begin_page_ex(700, part, true, true, true, tex_va + 16, 8, true, true, false, None, None);
    assert!(!matches!(r, TouchBeginResult::ByHand | TouchBeginResult::Done { .. }), "overlapping store: {r:?}");
}

#[test]
fn sync_one_mips_selective_and_subsequent_full_view() {
    use crate::core::tex_jobs::{CohTexAll, CohTexLevel, CohTexPlane};
    let mut coh = Coherence::new();
    let va = 0x8_9000_0000u64;
    // 3-page texture: mip 0 = pages 0..1 (128 KiB), mip 1 = page 2 (64 KiB).
    let mut ta = CohTexAll {
        plane: [CohTexPlane {
            at: 0, slab: 3 * MEM_PAGE, bytes: 3 * MEM_PAGE,
            eq: 255, e: 4, log2: 16, bw: 0, bh: 0, bd: 0, block: 1, tail: 2, levels: 2, slabs: 1,
            level: [CohTexLevel { base: 0, bytes: 0, pitch: 0, tx: 0, ty: 0, w: 0, h: 0, d: 1, row: 0, in_tail: 0, tail_bytes: 0 }; 15],
        }; 2],
        planes: 1, mode: 0, d3: 0, nmeta: 0, bytes: 3 * MEM_PAGE, align: MEM_PAGE,
        meta_at: [0; 2], meta_bytes: [0; 2],
    };
    ta.plane[0].level[0] = CohTexLevel { base: 0, bytes: 2 * MEM_PAGE, pitch: 16, tx: 0, ty: 0, w: 256, h: 128, d: 1, row: 0, in_tail: 0, tail_bytes: 0 };
    ta.plane[0].level[1] = CohTexLevel { base: 2 * MEM_PAGE, bytes: MEM_PAGE, pitch: 8, tx: 0, ty: 0, w: 128, h: 128, d: 1, row: 0, in_tail: 0, tail_bytes: 0 };
    let lay = CohLayout {
        va, bytes: 3 * MEM_PAGE, plane_at: [0, 0], plane_bytes: [3 * MEM_PAGE, 0],
        meta_at: [0, 0], meta_bytes: [0, 0], mode: 0, dim: 2, width: 256, height: 128,
        depth: 1, levels: 2, slices: 1, format: 87, planes: 1, nmeta: 0, family: 0,
        plane0_e: 4, plane0_block: 1,
    };
    let (tid, sid, _) = coh.add(lay, Some(Box::new(ta)), 7100, 0, false, &[600, 601, 602]).unwrap();
    // All 3 slots become Cpu.
    let mut mk = Vec::new();
    match coh.current_begin(sid, false) {
        crate::core::coherence::CurrentBeginResult::Ready { .. } => {
            let (m, _) = coh.current_finish(sid, PartState::Cpu, &[]);
            mk.extend(m);
        }
        other => panic!("expected Ready, got {other:?}"),
    }
    coh.unpin_stor(sid);
    assert!(coh.stor_has_mapped_cpu(tid));

    // 1. A view of mip 1 only: settles slot 2, slots 0 and 1 stay Cpu.
    let mut ch = Vec::new();
    mk.clear();
    let _ = coh.sync_one_mips(tid, 1u32 << 1, &mut ch, &mut mk);
    assert_eq!(ch.len(), 1, "only mip 1 slot converted");
    assert_eq!(ch[0].slot_idx, 2, "slot 2 belongs to mip 1");
    assert!(coh.stor_has_mapped_cpu(tid), "unviewed mip 0 slots remain Cpu");

    // 2. The same view again: nothing to settle.
    ch.clear(); mk.clear();
    let _ = coh.sync_one_mips(tid, 1u32 << 1, &mut ch, &mut mk);
    assert!(ch.is_empty(), "mip 1 already Both; mip 0 still untouched");

    // 3. A view of all mips settles slots 0 and 1.
    ch.clear(); mk.clear();
    let _ = coh.sync_one_mips(tid, 0b11u32, &mut ch, &mut mk);
    let mut idxs: Vec<u32> = ch.iter().map(|c| c.slot_idx).collect();
    idxs.sort_unstable();
    assert_eq!(idxs, vec![0, 1], "full-mip view converts remaining mip 0 slots");
    assert!(!coh.stor_has_mapped_cpu(tid), "all slots now Both");
    coh.assert_invariants();
}

#[test]
fn unmap_eviction_sparse_partial_safety_and_defer() {
    use crate::coh_ffi::{xn_coh_add_ex, xn_coh_unpin_stor, XnCohLayout};
    use crate::core::coherence::MEM_NONE;
    use crate::ffi::{
        xn_ra_bind_view_row, xn_ra_create, xn_ra_create_texture, xn_ra_destroy, xn_ra_out_free,
        xn_ra_placed_evict_unmapped_range, xn_ra_placed_lookup_pin, xn_ra_placed_register,
        xn_ra_placed_unpin, xn_ra_ptr_list_free,
        xn_ra_set_consumer_watermarks, xn_ra_set_user_data,
        XnRaEffect, XnRaOut, XnRaPtrList, XN_RA_OK,
    };

    unsafe {
        let ra = xn_ra_create(128);
        assert!(!ra.is_null());

        let mk_lay = |va: u64, npages: u64| XnCohLayout {
            va,
            bytes: npages * MEM_PAGE,
            plane_at: [0, 0],
            plane_bytes: [npages * MEM_PAGE, 0],
            meta_at: [0, 0],
            meta_bytes: [0, 0],
            mode: 5,
            dim: 3,
            width: 256,
            height: 256,
            depth: 1,
            levels: 4,
            slices: 1,
            format: 98,
            planes: 1,
            nmeta: 0,
            family: 0,
            plane0_e: 4,
            plane0_block: 4,
            _pad: [0; 3],
        };

        let reg_placed = |va: u64, npages: u64, tag: u32, ptr: u64, writable: u8, with_row: bool| -> (u64, u32, u32) {
            let mut k = c_key_at(va, 98);
            k.bytes = npages * MEM_PAGE;
            k.mips = 4;
            let mut fx = [XnRaEffect::default(); 8];
            let mut out = XnRaOut::default();
            assert_eq!(xn_ra_create_texture(ra, &k, writable, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
            let tid = out.tex_id;
            xn_ra_out_free(&mut out);
            assert_eq!(xn_ra_set_user_data(ra, tid, tag, ptr), XN_RA_OK);
            let (mut wid, mut wptr) = (0u64, 0u64);
            assert_eq!(xn_ra_placed_register(ra, &k, tid, ptr, &mut wid, &mut wptr), 1);
            let mut row_id = 0u32;
            let mut row_gen = 0u32;
            if with_row {
                let vd = c_vd();
                assert_eq!(xn_ra_bind_view_row(ra, tid, &vd, 0, 0, 0, fx.as_mut_ptr(), 8, &mut out), XN_RA_OK);
                row_id = out.row_id;
                row_gen = out.row_gen;
                xn_ra_out_free(&mut out);
            }
            assert_eq!(xn_ra_placed_unpin(ra, tid), 0);
            (tid, row_id, row_gen)
        };

        let evict_unmapped = |va: u64, bytes: u64| -> Vec<u64> {
            let mut buf = [0u64; 16];
            let mut list = XnRaPtrList::default();
            assert_eq!(xn_ra_placed_evict_unmapped_range(ra, va, bytes, buf.as_mut_ptr(), 16, &mut list), XN_RA_OK);
            let v = if list.count > 0 {
                std::slice::from_raw_parts(list.ptrs, list.count as usize).to_vec()
            } else {
                Vec::new()
            };
            xn_ra_ptr_list_free(&mut list);
            v
        };

        // 1. A sparse BC texture of 4 pages (mip 0 = pages 0..3, the rest = page 3): the unmap of mip 0 must not evict
        // it, that of page 3 then does.
        let va_sparse = 0xA_1000_0000u64;
        let pg_sparse = [2000u32, 2001, 2002, 2003];
        let (mut ctid_sp, mut csid_sp, mut fr) = (0u32, 0u32, 0u8);
        assert_eq!(xn_coh_add_ex(ra, &mk_lay(va_sparse, 4), std::ptr::null(), 9101, 0, 0, pg_sparse.as_ptr(), 4, 0, &mut ctid_sp, &mut csid_sp, &mut fr), 0);
        xn_coh_unpin_stor(ra, csid_sp);
        let _ = reg_placed(va_sparse, 4, ctid_sp, 0x5001, 0, false);

        // Unmap mip 0: page 3 is still mapped.
        assert!(evict_unmapped(va_sparse, 3 * MEM_PAGE).is_empty(), "partial mip-0 unmap MUST NOT evict sparse texture");
        // The same once Coherence knows of the unmap.
        {
            let mut coh = (*ra).coh.lock().unwrap();
            let (mut ch, mut mk, mut dm) = (Vec::new(), Vec::new(), Vec::new());
            for i in 0..3u64 {
                coh.mapped_apply_page_with_skip(va_sparse + i * MEM_PAGE, MEM_NONE, false, |_| false, &mut ch, &mut mk, &mut dm);
            }
        }
        assert!(evict_unmapped(va_sparse, 3 * MEM_PAGE).is_empty(), "sparse texture with still-mapped tail MUST survive");
        // It is still in placed_map.
        {
            let mut k = c_key_at(va_sparse, 98);
            k.mips = 4;
            let (mut hid, mut hptr) = (0u64, 0u64);
            assert_eq!(xn_ra_placed_lookup_pin(ra, &k, &mut hid, &mut hptr), 1);
            assert_eq!(hptr, 0x5001);
            assert_eq!(xn_ra_placed_unpin(ra, hid), 0);
        }
        // Unmap page 3: all 4 pages are gone, so it is evicted.
        assert_eq!(evict_unmapped(va_sparse + 3 * MEM_PAGE, MEM_PAGE), vec![0x5001], "full unmap (0 mapped pages) MUST evict cleanly");

        // 2. A dense 2-page texture unmapped at once, before Coherence knows of it.
        let va_dense = 0xA_2000_0000u64;
        let pg_dense = [2010u32, 2011];
        let (mut ctid_d, mut csid_d, mut fr2) = (0u32, 0u32, 0u8);
        assert_eq!(xn_coh_add_ex(ra, &mk_lay(va_dense, 2), std::ptr::null(), 9102, 0, 0, pg_dense.as_ptr(), 2, 0, &mut ctid_d, &mut csid_d, &mut fr2), 0);
        xn_coh_unpin_stor(ra, csid_d);
        let _ = reg_placed(va_dense, 2, ctid_d, 0x5002, 0, false);
        assert_eq!(evict_unmapped(va_dense, 2 * MEM_PAGE), vec![0x5002], "fully contained dense unmap evicts immediately");

        // 3. Writable, GPU-dirty and pinned textures are never evicted.
        let va_wr = 0xA_3000_0000u64;
        let pg_wr = [2020u32];
        let (mut ctid_w, mut csid_w, mut fr3) = (0u32, 0u32, 0u8);
        assert_eq!(xn_coh_add_ex(ra, &mk_lay(va_wr, 1), std::ptr::null(), 9103, 0, 1, pg_wr.as_ptr(), 1, 0, &mut ctid_w, &mut csid_w, &mut fr3), 0);
        xn_coh_unpin_stor(ra, csid_w);
        let _ = reg_placed(va_wr, 1, ctid_w, 0x5003, 1, false);
        assert!(evict_unmapped(va_wr, MEM_PAGE).is_empty(), "writable texture must not be evicted on unmap");

        let va_pin = 0xA_4000_0000u64;
        let pg_pin = [2030u32];
        let (mut ctid_p, mut csid_p, mut fr4) = (0u32, 0u32, 0u8);
        assert_eq!(xn_coh_add_ex(ra, &mk_lay(va_pin, 1), std::ptr::null(), 9104, 0, 0, pg_pin.as_ptr(), 1, 0, &mut ctid_p, &mut csid_p, &mut fr4), 0);
        // The storage stays pinned (`pins == 1`).
        let _ = reg_placed(va_pin, 1, ctid_p, 0x5004, 0, false);
        assert!(evict_unmapped(va_pin, MEM_PAGE).is_empty(), "coh-pinned texture must not be evicted on unmap");
        xn_coh_unpin_stor(ra, csid_p);
        assert_eq!(evict_unmapped(va_pin, MEM_PAGE), vec![0x5004], "unpinned texture evicts cleanly");

        // 4. An active consumer defers the eviction of a texture with rows until it has moved on.
        let va_c1 = 0xA_5000_0000u64;
        let pg_c1 = [2040u32];
        let (mut ctid_c1, mut csid_c1, mut fr5) = (0u32, 0u32, 0u8);
        assert_eq!(xn_coh_add_ex(ra, &mk_lay(va_c1, 1), std::ptr::null(), 9105, 0, 0, pg_c1.as_ptr(), 1, 0, &mut ctid_c1, &mut csid_c1, &mut fr5), 0);
        xn_coh_unpin_stor(ra, csid_c1);
        let _ = reg_placed(va_c1, 1, ctid_c1, 0x5005, 0, true);

        xn_ra_set_consumer_watermarks(ra, 10, 10);
        assert!(evict_unmapped(va_c1, MEM_PAGE).is_empty(), "C1 active consumer MUST defer rowed unmap eviction");
        // Coherence learns of the unmap: mapped_slots is 0.
        {
            let mut coh = (*ra).coh.lock().unwrap();
            let (mut ch, mut mk, mut dm) = (Vec::new(), Vec::new(), Vec::new());
            coh.mapped_apply_page_with_skip(va_c1, MEM_NONE, false, |_| false, &mut ch, &mut mk, &mut dm);
        }
        assert!(evict_unmapped(va_c1, MEM_PAGE).is_empty(), "C1 consumer 10 is still active");
        xn_ra_set_consumer_watermarks(ra, 11, 11);
        assert_eq!(evict_unmapped(va_c1, MEM_PAGE), vec![0x5005], "evicts once consumer 10 has passed");
        xn_ra_destroy(ra);
    }
}

#[test]
fn reclaim_stale_view_rows_pass1_superseded_and_rebind() {
    let mut ra = ResourceAuthority::new(32);
    let t = ra.create_texture(key_at(0x7_0000_0000, 98), MEM_PAGE * 4, false).tex_id;
    let mk_vd = |lvl: u16| ViewDesc {
        format: 98,
        view_type: 2,
        base_level: lvl,
        levels: 1,
        base_slice: 0,
        slices: 1,
        is_stencil: false,
    };

    // 5 mip views on one surface at frame 10.
    let _ = ra.note_exact_census(10);
    let mut rows = Vec::new();
    for lvl in 0u16..5 {
        let ao = ra.bind_view_row(t, mk_vd(lvl), false, lvl as u32, 0).unwrap();
        rows.push((ao.row_id, ao.row_gen));
    }
    assert_eq!(ra.stats().live_rows, 5);
    assert_eq!(ra.surface(t).unwrap().rows.len(), 5);

    // 3 exact censuses that see only mip 0, as when streaming overwrites the descriptor slot.
    for step in 1u64..=3 {
        ra.touch_row_census(rows[0].0, rows[0].1);
        let seq = ra.note_exact_census(10 + step * 25);
        assert_eq!(seq, 1 + step);
    }
    // Frame 85: age 75 >= 60, and mips 1..4 have missed 3 censuses.
    let (reclaim_out, st) = ra.reclaim_stale_view_rows(85, 60, 3, 2048, false);
    assert_eq!(st.superseded_dropped, 4, "Pass 1 must reclaim all 4 superseded mip rows (1..4)");
    assert_eq!(st.general_dropped, 0);
    assert_eq!(st.live_rows_before, 5);
    assert_eq!(st.live_rows_after, 1);
    assert_eq!(reclaim_out.effects.len(), 4);
    assert_eq!(ra.stats().live_rows, 1);
    // Mip 0 and the surface stay.
    assert_eq!(ra.row_is_live(rows[0].0, rows[0].1), Some(false));
    assert!(ra.surface(t).is_some_and(|s| !s.released && s.rows == vec![rows[0].0] && s.releasing_rows == 4));

    // Exec frees the 4 rows.
    for fx in reclaim_out.effects {
        match fx {
            Effect::ClearRow { row, generation } => {
                assert_ne!(row, rows[0].0, "mip 0 MUST NOT be cleared");
                ra.exec_row_freed(row, generation);
            }
            other => panic!("unexpected effect: {:?}", other),
        }
    }
    assert!(ra.surface(t).is_some_and(|s| !s.released && s.releasing_rows == 0 && s.rows == vec![rows[0].0]));

    // Mip 2 bound again gets a row with a new generation.
    let rebind = ra.bind_view_row(t, mk_vd(2), false, 2, 0).unwrap();
    assert_eq!(rebind.effects.len(), 1);
    assert!(matches!(rebind.effects[0], Effect::PublishRow { row, generation } if row == rebind.row_id && generation == rebind.row_gen));
    assert!(rebind.row_id != rows[0].0);
    assert_eq!(ra.stats().live_rows, 2);
    assert_eq!(ra.surface(t).unwrap().rows.len(), 2);
    ra.assert_invariants();
}

#[test]
fn reclaim_stale_view_rows_pass2_safety_uav_recent_and_negative_control() {
    let mut ra = ResourceAuthority::new(32);
    let mk_vd = |lvl: u16| ViewDesc {
        format: 87,
        view_type: 2,
        base_level: lvl,
        levels: 1,
        base_slice: 0,
        slices: 1,
        is_stencil: false,
    };

    // 4 surfaces with one row each: t_old (SRV from frame 0), t_mid (SRV from frame 50), t_recent (SRV touched at frame
    // 400), t_uav (UAV, never dropped).
    let t_old = ra.create_texture(key_at(0x7_1000_0000, 87), MEM_PAGE, false).tex_id;
    let _r_old_neg = ra.bind_view_row(t_old, mk_vd(0), false, 0, 0).unwrap();

    // Without exact censuses nothing is dropped, even with allow_general=true.
    let (neg_out, neg_st) = ra.reclaim_stale_view_rows(500, 60, 3, 64, true);
    assert!(neg_out.effects.is_empty());
    assert_eq!(neg_st.superseded_dropped, 0);
    assert_eq!(neg_st.general_dropped, 0);
    assert_eq!(ra.stats().live_rows, 1);

    // A new authority, to test the number of censuses alone.
    let mut ra = ResourceAuthority::new(32);
    let t_old = ra.create_texture(key_at(0x7_1000_0000, 87), MEM_PAGE, false).tex_id;
    let r_old = ra.bind_view_row(t_old, mk_vd(0), false, 0, 0).unwrap();
    let t_uav = ra.create_texture(key_at(0x7_1001_0000, 87), MEM_PAGE, true).tex_id;
    let r_uav = ra.bind_view_row(t_uav, mk_vd(0), true, 0, 0).unwrap();
    let t_recent = ra.create_texture(key_at(0x7_1002_0000, 87), MEM_PAGE, false).tex_id;
    let r_recent = ra.bind_view_row(t_recent, mk_vd(0), false, 0, 0).unwrap();

    // Frame 50 for t_mid, so t_old is older.
    let _ = ra.note_exact_census(50);
    let t_mid = ra.create_texture(key_at(0x7_1003_0000, 87), MEM_PAGE, false).tex_id;
    let r_mid = ra.bind_view_row(t_mid, mk_vd(0), false, 0, 0).unwrap();

    // Only 2 exact censuses (min_missed = 3): nothing is dropped.
    let _ = ra.note_exact_census(300);
    assert_eq!(ra.exact_census_seq(), 2);
    let (_, st_neg2) = ra.reclaim_stale_view_rows(300, 60, 3, 64, true);
    assert_eq!(st_neg2.superseded_dropped, 0);
    assert_eq!(st_neg2.general_dropped, 0);

    // 7 exact censuses: t_old, t_uav and t_recent missed 7, t_mid (made at the first) 6.
    for c in 3u64..=7 {
        let _ = ra.note_exact_census(300 + c * 20);
    }
    // Frame 440: t_recent, touched at frame 400, is too young.
    ra.touch_row_real(r_recent.row_id, r_recent.row_gen, 400);

    // allow_general = false: no surface with a single row loses it.
    let (out_p1, st_p1) = ra.reclaim_stale_view_rows(440, 60, 3, 64, false);
    assert!(out_p1.effects.is_empty());
    assert_eq!(st_p1.superseded_dropped, 0);
    assert_eq!(st_p1.general_dropped, 0);
    assert_eq!(ra.stats().live_rows, 4);

    // allow_general = true, max_drop = 1: t_old goes first.
    let (out_p2a, st_p2a) = ra.reclaim_stale_view_rows(440, 60, 3, 1, true);
    assert_eq!(st_p2a.superseded_dropped, 0);
    assert_eq!(st_p2a.general_dropped, 1);
    assert_eq!(out_p2a.effects, vec![Effect::ClearRow { row: r_old.row_id, generation: r_old.row_gen }]);

    // max_drop = 64: t_mid goes, never the UAV row or the recent one.
    let (out_p2b, st_p2b) = ra.reclaim_stale_view_rows(440, 60, 3, 64, true);
    assert_eq!(st_p2b.superseded_dropped, 0);
    assert_eq!(st_p2b.general_dropped, 1);
    assert_eq!(out_p2b.effects, vec![Effect::ClearRow { row: r_mid.row_id, generation: r_mid.row_gen }]);
    assert_eq!(ra.row_is_live(r_uav.row_id, r_uav.row_gen), Some(true), "UAV row MUST NEVER be reclaimed");
    assert_eq!(ra.row_is_live(r_recent.row_id, r_recent.row_gen), Some(false), "recently touched row MUST NOT be reclaimed");
    assert_eq!(ra.stats().live_rows, 2);

    // Full table: with the limits for that case (16 frames, 2 censuses) rows are found.
    let mut ra_emg = ResourceAuthority::new(4); // 3 usable rows: 1, 2, 3
    let te = ra_emg.create_texture(key_at(0x7_2000_0000, 87), MEM_PAGE, false).tex_id;
    let re0 = ra_emg.bind_view_row(te, mk_vd(0), false, 0, 0).unwrap();
    let re1 = ra_emg.bind_view_row(te, mk_vd(1), false, 1, 0).unwrap();
    let re2 = ra_emg.bind_view_row(te, mk_vd(2), false, 2, 0).unwrap();
    assert_eq!(ra_emg.bind_view_row(te, mk_vd(3), false, 3, 0).unwrap_err(), RaError::RowTableExhausted);
    // 2 exact censuses, age 20 frames: under the normal limits (6, 180), over those (2, 16).
    let _ = ra_emg.note_exact_census(10);
    let _ = ra_emg.note_exact_census(20);
    let (out_emg, st_emg) = ra_emg.reclaim_stale_view_rows(0, 16, 2, 2, true);
    assert_eq!(st_emg.general_dropped, 2, "full table emergency Pass 2 uses caller emergency thresholds (16, 2)");
    assert_eq!(out_emg.effects.len(), 2);
    for fx in out_emg.effects {
        if let Effect::ClearRow { row, generation } = fx {
            ra_emg.exec_row_freed(row, generation);
        }
    }
    // Now mip 3 finds a row.
    let re3 = ra_emg.bind_view_row(te, mk_vd(3), false, 3, 0).unwrap();
    assert_eq!(ra_emg.row_is_live(re3.row_id, re3.row_gen), Some(false));
    let _ = (r_old, re0, re1, re2);
    ra.assert_invariants();
    ra_emg.assert_invariants();
}

#[test]
fn active_census_excludes_reclaim_and_real_touch_stamps_census_watermark() {
    let mut ra = ResourceAuthority::new(8);
    let mk_vd = |lvl: u16| ViewDesc {
        format: 98,
        view_type: 2,
        base_level: lvl,
        levels: 1,
        base_slice: 0,
        slices: 1,
        is_stencil: false,
    };

    let t = ra.create_texture(key_at(0x7_3000_0000, 98), MEM_PAGE, false).tex_id;
    let r0 = ra.bind_view_row(t, mk_vd(0), false, 0, 0).unwrap();
    let r1 = ra.bind_view_row(t, mk_vd(1), false, 1, 0).unwrap();
    let r2 = ra.bind_view_row(t, mk_vd(2), false, 2, 0).unwrap();

    // 8 exact censuses that see only r0.
    for step in 1u64..=8 {
        ra.desc_census_begin();
        ra.touch_row_census(r0.row_id, r0.row_gen);
        ra.desc_census_end();
        assert_eq!(ra.note_exact_census(step * 50), step);
    }

    // A real touch of r1, even at an old frame, moves its census mark to 8.
    ra.touch_row_real(r1.row_id, r1.row_gen, 10);

    // While a census is active nothing is reclaimed.
    ra.desc_census_begin();
    let (out_blocked, st_blocked) = ra.reclaim_stale_view_rows(500, 0, 1, 64, true);
    assert!(out_blocked.effects.is_empty());
    assert_eq!(st_blocked.superseded_dropped, 0);
    assert_eq!(st_blocked.general_dropped, 0);
    ra.desc_census_end();

    // Afterwards only r2 goes: r0 was seen by census 8, r1 was touched.
    let (out_ok, st_ok) = ra.reclaim_stale_view_rows(500, 0, 4, 64, false);
    assert_eq!(st_ok.superseded_dropped, 1);
    assert_eq!(st_ok.general_dropped, 0);
    assert_eq!(
        out_ok.effects,
        vec![Effect::ClearRow { row: r2.row_id, generation: r2.row_gen }]
    );
    ra.exec_row_freed(r2.row_id, r2.row_gen);
    assert_eq!(ra.row_is_live(r0.row_id, r0.row_gen), Some(false));
    assert_eq!(ra.row_is_live(r1.row_id, r1.row_gen), Some(false));
    ra.assert_invariants();
}

/// A slot's own row goes once no descriptor has named it for long enough, and only then; the shared row stays.
#[test]
fn own_rows_are_reclaimed_when_no_descriptor_names_them() {
    let mut ra = ResourceAuthority::new(64);
    let t = ra.create_texture(key_at(0x7_0000_0000, 98), MEM_PAGE * 4, false).tex_id;
    let vd = ViewDesc { format: 98, view_type: 2, base_level: 0, levels: 1, base_slice: 0, slices: 1, is_stencil: false };
    let shared = ra.bind_view_row(t, vd, false, 0, 0).unwrap();
    let kept = ra.sibling_row(shared.row_id, shared.row_gen, true).unwrap();
    let gone = ra.sibling_row(shared.row_id, shared.row_gen, true).unwrap();
    assert_eq!(ra.own_row_count(), 2);
    let _ = ra.note_exact_census(10);
    assert_eq!(ra.reclaim_own_rows(500, 60, 3, 64).1, 0, "too few censuses");
    for k in 1u64..=3 {
        ra.touch_row_census(kept.row_id, kept.row_gen);
        let _ = ra.note_exact_census(500 + k * 30);
    }
    ra.touch_row_real(gone.row_id, gone.row_gen, 580);
    assert_eq!(ra.reclaim_own_rows(590, 60, 3, 64).1, 0, "touched 10 frames ago");
    for k in 1u64..=3 {
        ra.touch_row_census(kept.row_id, kept.row_gen);
        let _ = ra.note_exact_census(590 + k * 30);
    }
    ra.desc_census_begin();
    assert_eq!(ra.reclaim_own_rows(700, 60, 3, 64).1, 0, "a census is running");
    ra.desc_census_end();
    assert_eq!(ra.reclaim_own_rows(700, 60, 3, 0).1, 0, "none allowed");
    let (out, n) = ra.reclaim_own_rows(700, 60, 3, 64);
    assert_eq!(n, 1);
    assert_eq!(out.effects.len(), 1);
    assert!(matches!(out.effects[0], Effect::ClearRow { row, generation } if row == gone.row_id && generation == gone.row_gen));
    assert_eq!(ra.row_is_live(kept.row_id, kept.row_gen), Some(false));
    assert_eq!(ra.row_is_live(shared.row_id, shared.row_gen), Some(false));
    assert_eq!(ra.own_row_count(), 2, "counted until the GPU is done with it");
    ra.exec_row_freed(gone.row_id, gone.row_gen);
    assert_eq!(ra.own_row_count(), 1);
    ra.assert_invariants();
}
