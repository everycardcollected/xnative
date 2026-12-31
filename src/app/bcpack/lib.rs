// C interface of bcpack.rs, the unpacker of rANS-packed BC1..BC7 blocks. bcpack.rs comes from VIctory; NOTICE has the credits.
#![allow(clippy::missing_safety_doc)]

mod bcpack;

use std::slice;
use std::sync::OnceLock;

fn tables() -> Option<&'static bcpack::Tables> {
    static TABLES: OnceLock<Result<bcpack::Tables, bcpack::Error>> = OnceLock::new();
    TABLES.get_or_init(bcpack::Tables::builtin).as_ref().ok()
}

/// Decode a BCPack stream (`fmt` = 1..=7 for BC1..BC7) into `dst[..dst_len]`.
/// Returns 0 on success, -1 on bad args / missing tables, -2 on decode error.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xn_bcpack_decode(
    fmt: u8,
    src: *const u8,
    src_len: usize,
    dst: *mut u8,
    dst_len: usize,
) -> i32 {
    if src.is_null() || dst.is_null() || src_len == 0 || dst_len == 0 {
        return -1;
    }
    let Some(t) = tables() else {
        return -1;
    };
    let in_slice = unsafe { slice::from_raw_parts(src, src_len) };
    let out_slice = unsafe { slice::from_raw_parts_mut(dst, dst_len) };
    match bcpack::decode(fmt, in_slice, out_slice, t) {
        Ok(()) => 0,
        Err(_) => -2,
    }
}
