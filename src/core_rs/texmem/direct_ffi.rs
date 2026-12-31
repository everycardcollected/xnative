//! The C boundary of direct.rs: include/xn_tm_direct.h. 0 = done, else why not (XnTmRefuse).
#![allow(clippy::missing_safety_doc)]
use super::direct::{Item, Job, Map, Shape, map};

#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmDirectMap(s: *const Shape, metal_size: u64, out: *mut Map) -> u32 {
    match map(unsafe { &*s }, metal_size) { Ok(m) => { unsafe { out.write(m) }; 0 } Err(e) => e as u32 }
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmDirectAt(m: *const Map, mip: u32, slice: u32, x: u32, y: u32) -> u64 {
    unsafe { &*m }.at(mip, slice, x, y)
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnTmDirectItem(m: *const Map, job: *const Job, place: u64, heap_bytes: u64, groups: u32, out: *mut Item) -> u32 {
    match unsafe { &*m }.item(unsafe { &*job }, place, heap_bytes, groups) { Ok(i) => { unsafe { out.write(i) }; 0 } Err(e) => e as u32 }
}
