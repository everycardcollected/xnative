// The one Rust staticlib of a binary: a native executable that links two gets duplicate std symbols.

#[forbid(unsafe_code)]
#[path = "."]
pub mod core {
    pub mod coh_diag;
    pub mod coh_snap;
    pub mod coherence;
    pub mod demat;
    pub mod effects;
    pub mod ids;
    pub mod ra;
    pub mod rows;
    pub mod surface;
    pub mod tex_jobs;
}

pub mod coh_ffi;
pub mod ffi;
pub mod places;
pub mod texmem;

#[path = "../app/bcpack/lib.rs"]
pub mod bcpack;
