// The resource authority: who owns placed surfaces, Metal copies, descriptor rows and page coherence. The core is safe
// Rust; ffi.rs is the C boundary.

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
    #[cfg(test)]
    mod coh_land_tests;
    #[cfg(test)]
    mod bc_exact_tests;
}

pub mod coh_ffi;
pub mod ffi;
pub mod places;
pub mod texmem;

#[cfg(test)]
mod own_row_tests;
#[cfg(test)]
mod tests;
