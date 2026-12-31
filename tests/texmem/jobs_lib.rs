//! src/core_rs with xn_coh_h_jobs, and texmem's jobs.rs, as a library for tests/texmem/test_tm_tex.c.
#![allow(dead_code)]
#[path = "../../src/core_rs"]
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
#[path = "../../src/core_rs/coh_ffi.rs"]
pub mod coh_ffi;
#[path = "../../src/core_rs/ffi.rs"]
pub mod ffi;
#[path = "../../src/core_rs/texmem/jobs.rs"]
pub mod jobs;
#[path = "../../src/core_rs/texmem/direct.rs"]
pub mod direct;
#[path = "../../src/core_rs/texmem/direct_ffi.rs"]
pub mod direct_ffi;
