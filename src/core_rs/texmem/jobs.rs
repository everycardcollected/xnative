//! texmem jobs: the conversion jobs of one byte range. The emission is tex_jobs.rs; it fills a Vec, so each thread keeps
//! one and no call allocates once that has grown.
use crate::coh_ffi::{XnCohConvertJob, XnCohTexAll};
use crate::core::tex_jobs::BCX_NSTATS;
use std::cell::RefCell;

thread_local! { static JOBS: RefCell<Vec<XnCohConvertJob>> = const { RefCell::new(Vec::new()) }; }

/// Bytes `[lo, hi)` of the texture at `va`, guest -> copy with the options of the old upload path (exact BC pieces and
/// multi-row pieces on), or copy -> guest (`to_title`), which has no such pieces: the jobs of `Coherence::h_jobs`. Returns
/// how many jobs there are and writes the first `cap`.
///
/// # Safety
/// `all` points to a layout made by texAll, `out` to room for `cap` jobs.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_tm_tex_jobs(
    all: *const XnCohTexAll, va: u64, handle: u32, stencil: u32, lo: u64, hi: u64, to_title: u32,
    out: *mut XnCohConvertJob, cap: u32,
) -> u32 {
    JOBS.with_borrow_mut(|jobs| {
        jobs.clear();
        let mut stats = [0u64; BCX_NSTATS]; // asking for the counters is what turns the exact pieces on
        unsafe { &*all }.emit_jobs_ex(va, handle, stencil, lo, hi, to_title != 0, Some(&mut stats), true, jobs);
        let n = jobs.len().min(cap as usize);
        if n > 0 { unsafe { std::ptr::copy_nonoverlapping(jobs.as_ptr(), out, n) }; }
        jobs.len() as u32
    })
}
