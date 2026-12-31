//! The C boundary of texmem: include/xn_tm.h, one function each. Nothing here decides anything.
#![allow(clippy::missing_safety_doc)]
use super::core::{Arm, Export, Free, Range, Shape, Writer};
use super::shared::{Host, STEPS, Shared};
use std::ffi::{c_int, c_void};

#[repr(C)] pub struct CArm { page: u32, parts: u32 }
#[repr(C)] pub struct CSpan { va: u64, bytes: u64 }
#[repr(C)] pub struct CRange { id: u32, handle: u32, va: u64, lo: u64, hi: u64, mips: u32, pad: u32 }
#[repr(C)] pub struct CMip { at: u64, bytes: u64, mip: u32, slice: u32 }
#[repr(C)] pub struct CClaim { va: u64, lo: u64, hi: u64, page: u32, part: u32, index: u32, pad: u32, ver: u64 }
#[repr(C)] #[derive(Default)]
pub struct CStats {
    records: u64, holding: u64, converted: u64, refilled: u64, wasted: u64, releases: u64, bad_use: u64, late: u64, scans: u64, behind: u64, crowd: u64,
    live_bytes: u64, dead_bytes: u64, trimmed: u64, forgotten: u64, before_unmap: u64, left_long: [u64; 2], left_frames: [u64; 2],
    left_out_named: u64, left_out_wrong: u64, left_out_made: u64, left_out_gone: u64, left_out_owed: u64,
    left_row: [[u64; 2]; 2], left_row_frames: [[u64; 2]; 2], left_row_max: u64, left_row_same: u64, left_row_open: u64,
}
#[repr(C)] #[derive(Copy, Clone)]
pub struct CHost {
    ctx: *mut c_void,
    page_at: extern "C" fn(*mut c_void, u64) -> u32,
    protect: extern "C" fn(*mut c_void, *const CArm, u32),
    export: extern "C" fn(*mut c_void, *const CSpan, u32),
    convert: extern "C" fn(*mut c_void, *const CRange, u32, u32, *mut c_void),
    release: extern "C" fn(*mut c_void, u32, u32) -> c_int,
    drop: Option<extern "C" fn(*mut c_void, *const CRange, u32)>,
}
// SAFETY: the C side promises (xn_tm.h) that its functions may be called from any thread with this ctx.
unsafe impl Send for CHost {}
unsafe impl Sync for CHost {}

impl CHost {
    fn ranges(r: &[Range]) -> Vec<CRange> {
        r.iter().map(|x| CRange { id: x.id, handle: x.handle, va: x.va, lo: x.lo, hi: x.hi, mips: x.mips.into(), pad: 0 }).collect()
    }
}
impl Host for CHost {
    fn page_at(&self, va: u64) -> u32 { (self.page_at)(self.ctx, va) }
    fn protect(&self, arm: &[Arm]) {
        let v: Vec<CArm> = arm.iter().map(|a| CArm { page: a.page, parts: u32::from(a.parts) }).collect();
        (self.protect)(self.ctx, v.as_ptr(), v.len() as u32);
    }
    fn export(&self, spans: &[Export]) {
        let v: Vec<CSpan> = spans.iter().map(|s| CSpan { va: s.va, bytes: s.bytes }).collect();
        (self.export)(self.ctx, v.as_ptr(), v.len() as u32);
    }
    fn convert(&self, ranges: &[Range], why: u32, user: usize) {
        let v = Self::ranges(ranges);
        (self.convert)(self.ctx, v.as_ptr(), v.len() as u32, why, user as *mut c_void);
    }
    fn release(&self, f: Free) -> bool { (self.release)(self.ctx, f.id, f.handle) != 0 }
    fn drop_parts(&self, ranges: &[Range]) {
        if let Some(f) = self.drop { let v = Self::ranges(ranges); f(self.ctx, v.as_ptr(), v.len() as u32); }
    }
}

type Key = [u64; 4];
pub struct XnTm(Shared<Key, CHost>);

/// SAFETY: C passes `n` readable elements at `p`, or n = 0.
unsafe fn slice<'a, T>(p: *const T, n: u32) -> &'a [T] {
    if n == 0 { &[] } else { unsafe { std::slice::from_raw_parts(p, n as usize) } }
}
/// Mips above 15 count as mip 15, as in `Shape::new`.
fn mask16(m: u32) -> u16 { m as u16 | if m >> 16 != 0 { 1 << 15 } else { 0 } }
fn writer(by: u32) -> Writer { match by { 1 => Writer::Cpu, 3 => Writer::Surface, 4 => Writer::Again, _ => Writer::Raw } }
macro_rules! tm { ($p:expr) => { unsafe { &(*$p).0 } } }

/// `h` and its switches must stay valid as long as the process.
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmLockHooks(h: *mut super::lock::Hooks) { super::lock::hook(h); }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmCreate(host: *const CHost) -> *mut XnTm {
    Box::into_raw(Box::new(XnTm(Shared::new(unsafe { *host }))))
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmDestroy(t: *mut XnTm) { if !t.is_null() { drop(unsafe { Box::from_raw(t) }); } }

#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmAdd(
    t: *mut XnTm, va: u64, bytes: u64, key: *const Key, mips: *const CMip, nmips: u32, handle: u32,
    made: *mut c_int, old_handle: *mut u32,
) -> u32 {
    let mips = unsafe { slice(mips, nmips) };
    let shape = Shape::new(va, bytes, mips.iter().map(|m| (m.at, m.bytes, m.mip)));
    let (id, h, new) = tm!(t).add(shape, unsafe { *key }, handle);
    unsafe {
        if !made.is_null() { *made = c_int::from(new); }
        if !old_handle.is_null() { *old_handle = h; }
    }
    id
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmFind(t: *mut XnTm, va: u64, key: *const Key, handle: *mut u32) -> u32 {
    let found = tm!(t).core().find(va, unsafe { &*key });
    if let (Some((_, h)), false) = (found, handle.is_null()) { unsafe { *handle = h; } }
    found.map_or(0, |f| f.0)
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmKeepWhole(t: *mut XnTm, id: u32) { tm!(t).core().keep_whole(id); }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmGivenBack(t: *mut XnTm, id: u32, lo: u64) -> c_int { tm!(t).core().given_back(id, lo) as c_int }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmRemove(t: *mut XnTm, id: u32) -> u32 { tm!(t).core().remove(id).unwrap_or(0) }

#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmTouch(t: *mut XnTm, page: u32, part: u32) -> u32 { tm!(t).touch(page, part) }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmCovers(t: *mut XnTm, page: u32, part: u32) -> c_int { (part < 4 && tm!(t).core().covers(page, part as usize)) as c_int }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmWrote(t: *mut XnTm, page: u32, parts: u32, by: u32, at: u64) {
    tm!(t).core().wrote(page, parts as u8 & 15, writer(by), at);
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmWroteSpan(t: *mut XnTm, va: u64, bytes: u64, by: u32, at: u64) {
    tm!(t).wrote_span(va, bytes, writer(by), at);
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmEditQueuedInOrder(t: *mut XnTm, va: u64, pages: *const u32, n: u32) {
    tm!(t).core().edit_queued_in_order(va, unsafe { slice(pages, n) });
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmEditQueued(t: *mut XnTm, va: u64, pages: *const u32, n: u32) {
    tm!(t).core().edit_queued(va, unsafe { slice(pages, n) });
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmMapped(
    t: *mut XnTm, va: u64, pages: *const u32, n: u32, executed: u64, user: *mut c_void,
) {
    tm!(t).mapped(va, unsafe { slice(pages, n) }, executed, 3, user as usize);
}

#[repr(C)] pub struct CEdit { va: u64, pages: *const u32, n: u32, pad: u32 }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmMappedRun(t: *mut XnTm, edits: *const CEdit, n: u32, executed: u64, user: *mut c_void) {
    let list: Vec<(u64, &[u32])> = unsafe { slice(edits, n) }.iter().map(|e| (e.va, unsafe { slice(e.pages, e.n) })).collect();
    tm!(t).mapped_run(&list, executed, 3, user as usize);
}

#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmName(t: *mut XnTm, id: u32, mips: u32) -> c_int {
    c_int::from(tm!(t).core().name(id, mask16(mips)))
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmHold(t: *mut XnTm, id: u32, mips: u32) -> c_int {
    c_int::from(tm!(t).core().hold(id, mask16(mips)))
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmLetGo(t: *mut XnTm, id: u32, mips: u32) { tm!(t).core().let_go(id, mask16(mips)); }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmFirstMip(t: *mut XnTm, id: u32, named: c_int) -> u32 { tm!(t).core().first_mip(id, named != 0) }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmDue(t: *mut XnTm, id: u32) -> u32 { tm!(t).core().due(id).into() }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmByLevel(t: *mut XnTm, id: u32) { tm!(t).core().by_level(id); }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmSettle(t: *mut XnTm) { tm!(t).settle(); }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmScanBegin(t: *mut XnTm) { tm!(t).core().scan_begin(); }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmScanSaw(t: *mut XnTm, id: *const u32, mips: *const u32, n: u32) {
    let (id, mips) = unsafe { (slice(id, n), slice(mips, n)) };
    // Short holds: a fault handler may be waiting.
    for (i, m) in id.chunks(1024).zip(mips.chunks(1024)) {
        let mut c = tm!(t).core();
        for (&i, &m) in i.iter().zip(m) { c.scan_saw(i, mask16(m)); }
    }
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmScanEnd(t: *mut XnTm, complete: c_int, queued: u64) {
    tm!(t).core().scan_end(complete != 0, queued);
}

#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmSync(t: *mut XnTm, why: u32, max_bytes: u64, user: *mut c_void) {
    tm!(t).sync(None, why, max_bytes, user as usize);
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmFrame(t: *mut XnTm, f3d: u64) { let mut c = tm!(t).core(); c.frame(); c.frame3d(f3d); }
#[repr(C)] pub struct CRowEnded { id: u32, handle: u32, va: u64, bytes: u64, frames: u64, never: u32, how: u32 }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmRowsEnded(t: *mut XnTm, out: *mut CRowEnded, max: u32) -> u32 {
    let mut c = tm!(t).core();
    let l = c.rows_ended();
    for (i, x) in l.iter().take(max as usize).enumerate() {
        let (va, bytes) = c.place(x.id).unwrap_or((0, 0));
        unsafe { *out.add(i) = CRowEnded { id: x.id, handle: x.handle, va, bytes, frames: x.frames, never: u32::from(x.never), how: x.how as u32 }; }
    }
    l.len().min(max as usize) as u32
}
#[repr(C)] pub struct CLeftEnded { id: u32, how: u32, va: u64, bytes: u64, from: u64, frames: u64 }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmLeftsEnded(t: *mut XnTm, out: *mut CLeftEnded, max: u32) -> u32 {
    let l = tm!(t).core().lefts_ended(max as usize);
    unsafe { lefts_out(&l, out, max) }
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmLeftsOpen(t: *mut XnTm, out: *mut CLeftEnded, max: u32) -> u32 {
    let l = tm!(t).core().lefts_open();
    unsafe { lefts_out(&l, out, max) }
}
unsafe fn lefts_out(l: &[super::core::LeftEnded], out: *mut CLeftEnded, max: u32) -> u32 {
    let n = l.len().min(max as usize);
    for (i, x) in l[..n].iter().enumerate() {
        unsafe { *out.add(i) = CLeftEnded { id: x.id, how: x.how as u32, va: x.va, bytes: x.bytes, from: x.from, frames: x.frames }; }
    }
    n as u32
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmLeftOut(t: *mut XnTm, handle: u32, va: u64, bytes: u64, tex: *mut u64) -> u32 {
    let mut c = tm!(t).core();
    let Some((id, named, wrong, never)) = c.left_out(handle, va, bytes) else { return 0 };
    if let Some((va, bytes)) = c.place(id) { unsafe { *tex = va; *tex.add(1) = bytes; *tex.add(2) = u64::from(id); } }
    1 | u32::from(named) << 1 | u32::from(wrong) << 2 | u32::from(never) << 3
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmSameSurface(t: *mut XnTm, id: u32) -> c_int { c_int::from(tm!(t).core().same_surface(id)) }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmLeftLonger(t: *mut XnTm, id: *mut u32, same: *mut u32, max: u32) -> u32 {
    let l = tm!(t).core().left_longer(max as usize);
    for (i, x) in l.iter().enumerate() { unsafe { *id.add(i) = x.0; *same.add(i) = u32::from(x.1); } }
    l.len() as u32
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmLacking(t: *mut XnTm, va: u64, bytes: u64, id: *mut u32, max: u32) -> u32 {
    let l = tm!(t).lacking(va, bytes);
    for (i, x) in l.iter().take(max as usize).enumerate() { unsafe { *id.add(i) = *x; } }
    l.len() as u32
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmSyncOne(t: *mut XnTm, id: u32, user: *mut c_void) {
    tm!(t).sync(Some(id), 4, u64::MAX, user as usize);
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmUnused(t: *mut XnTm, id: u32) -> c_int { c_int::from(tm!(t).core().unused(id)) }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmCollect(t: *mut XnTm, max: u32, executed: u64) -> u32 {
    tm!(t).collect(max as usize, executed)
}

static STATS_CHEAP: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);
/// 1: xnTmStatsGet leaves live_bytes and dead_bytes at 0 and walks no records. Any thread.
#[unsafe(no_mangle)] pub extern "C" fn xnTmStatsCheap(on: c_int) { STATS_CHEAP.store(on != 0, std::sync::atomic::Ordering::Relaxed); }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmStatsGet(t: *mut XnTm, out: *mut CStats) {
    let c = tm!(t).core();
    let s = c.stats();
    let mut o = CStats { records: s.records, holding: s.holding, converted: s.converted, refilled: s.refilled, wasted: s.wasted,
        releases: s.releases, bad_use: s.bad_use, late: s.late, scans: s.scans, behind: s.behind, crowd: s.crowd, trimmed: s.trimmed, forgotten: s.forgotten, before_unmap: s.before_unmap, left_long: s.left_long, left_frames: s.left_frames,
        left_out_named: s.left_out_named, left_out_wrong: s.left_out_wrong, left_out_made: s.left_out_made, left_out_gone: s.left_out_gone, left_out_owed: s.left_out_owed,
        left_row: s.left_row, left_row_frames: s.left_row_frames, left_row_max: s.left_row_max, left_row_same: s.left_row_same, left_row_open: s.left_row_open, ..Default::default() };
    // The walk over every record holds the lock about 0.6 ms.
    if !STATS_CHEAP.load(std::sync::atomic::Ordering::Relaxed) {
        for (_, _, holds, live, bytes) in c.each().filter(|r| r.2) {
            debug_assert!(holds);
            if live { o.live_bytes += bytes } else { o.dead_bytes += bytes }
        }
    }
    unsafe { *out = o; }
}
#[repr(C)] pub struct CTimes { n: [u64; 2], ns: [[u64; STEPS]; 2], max_ns: [[u64; STEPS]; 2] }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmTimesOn(t: *mut XnTm) { tm!(t).times.turn_on(); }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmTimesGet(t: *mut XnTm, out: *mut CTimes) {
    let (n, ns, max_ns) = tm!(t).times.take();
    unsafe { *out = CTimes { n, ns, max_ns }; }
}
#[repr(C)] #[derive(Default)]
pub struct CLevels {
    textures: u64, whole: u64, named: u64, paged: u64, empty_textures: u64, empty: u64, above: u64, partly: u64, mixed: u64, mixed_bytes: u64,
    finer: u64, coarser: u64, kept_bytes: u64, kept_pieces: u64, came_bytes: u64, begun: u64, begun_bytes: u64, ended: u64, looked: u64,
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmLevelsOn(t: *mut XnTm) { tm!(t).core().count_levels(); }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmLevelsWatch(
    t: *mut XnTm, id: u32, mips: *const CMip, nmips: u32, bytes: *const [u64; 16], pieces: *const [u32; 16],
) {
    let mips = unsafe { slice(mips, nmips) };
    tm!(t).core().watch_levels(id, mips.iter().map(|m| (m.at, m.bytes, m.mip, m.slice)), unsafe { *bytes }, unsafe { *pieces });
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmLevelsFrame(t: *mut XnTm, out: *mut CLevels) {
    let (s, f) = tm!(t).levels();
    let u = |x: i64| x as u64;
    unsafe { *out = CLevels {
        textures: u(s.textures), whole: u(s.whole), named: u(s.named), paged: u(s.paged), empty_textures: u(s.empty_textures), empty: u(s.empty),
        above: u(s.above), partly: u(s.partly), mixed: u(s.mixed), mixed_bytes: u(s.mixed_bytes),
        finer: f.finer, coarser: f.coarser, kept_bytes: f.kept_bytes, kept_pieces: f.kept_pieces, came_bytes: f.came_bytes,
        begun: f.begun, begun_bytes: f.begun_bytes, ended: f.ended, looked: f.looked,
    }; }
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmAll(t: *mut XnTm, handle: *mut u32, named: *mut u8, cap: u32) -> u32 {
    let mut n = 0;
    for r in tm!(t).core().each() {
        if n < cap as usize { unsafe { *handle.add(n) = r.1; *named.add(n) = u8::from(r.3); } }
        n += 1;
    }
    n as u32
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmHandles(t: *mut XnTm, after: u32, out: *mut u32, cap: u32) -> u32 {
    let mut v: Vec<u32> = tm!(t).core().each().filter(|r| r.2 && r.1 > after).map(|r| r.1).collect();
    v.sort_unstable();
    v.truncate(cap as usize);
    for (i, h) in v.iter().enumerate() { unsafe { *out.add(i) = *h; } }
    v.len() as u32
}

#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmClaims(t: *mut XnTm, handle: u32, first: u32, out: *mut CClaim, cap: u32) -> u32 {
    let c = tm!(t).core();
    let Some(id) = c.by_handle(handle) else { return 0 };
    let mut n = 0u32;
    c.claims(id, |x| {
        if n >= first && n - first < cap {
            let v = CClaim { va: x.va, lo: x.lo, hi: x.hi, page: x.page, part: x.part, index: x.index, pad: 0, ver: x.ver };
            unsafe { out.add((n - first) as usize).write(v); }
        }
        n += 1;
    });
    drop(c);
    tm!(t).settle();
    n.saturating_sub(first)
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmClaimVer(t: *mut XnTm, handle: u32, index: u32) -> u64 {
    let c = tm!(t).core();
    c.by_handle(handle).and_then(|id| c.claim_ver(id, index)).unwrap_or(0)
}
