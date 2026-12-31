//! The texture memory owner (see core.rs for the rules, shared.rs for the locking). Safe Rust; the C boundary is ffi.rs.
#[forbid(unsafe_code)]
pub mod core;
#[forbid(unsafe_code)]
pub mod shared;
pub mod lock;
pub mod ffi;
pub mod jobs;
#[forbid(unsafe_code)]
pub mod direct;
pub mod direct_ffi;
