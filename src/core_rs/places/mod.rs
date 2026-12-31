//! Places for small read-only textures in shared Metal heaps: core.rs has the rules, ffi.rs the C boundary (src/exec/xn_places.h).
#[forbid(unsafe_code)]
pub mod core;
pub mod ffi;
