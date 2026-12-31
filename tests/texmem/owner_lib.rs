//! The owner with its C interface and nothing else, as a library for the C tests.
#[path = "../../src/core_rs/texmem/core.rs"] pub mod core;
#[path = "../../src/core_rs/texmem/lock.rs"] #[allow(dead_code)] mod lock;
#[path = "../../src/core_rs/texmem/shared.rs"] pub mod shared;
#[path = "../../src/core_rs/texmem/ffi.rs"] pub mod ffi;
