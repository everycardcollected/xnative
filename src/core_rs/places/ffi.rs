//! The C boundary of places: src/exec/xn_places_core.h, one function each. The caller holds one lock over every call.
//! The rows are not used here: the executor clears a texture's rows itself before its storage goes, and a row that shows
//! another texture holds a reference to the Metal object, which holds the place.
#![allow(clippy::missing_safety_doc)]
use super::core::{At, Holder, Move, Place, Places, Stats, LINES, STAND_IN};
use std::ffi::c_int;

#[repr(C)] #[derive(Default)]
pub struct CPlace { heap: u32, pad: u32, at: u64, bytes: u64 }
#[repr(C)] #[derive(Default)]
pub struct CStats { heaps: u64, heap_bytes: u64, free_bytes: u64, empty_bytes: u64, places: u64, place_bytes: u64, waiting: u64, waiting_bytes: u64,
                    made: u64, made_late: u64, returned: u64, returned_bytes: u64, most_heap_bytes: u64, leaving: u64, stuck: u64, emptied: u64, fill: [u64; 4], sizes: [u64; 4], holes: u64 }
#[repr(C)]
pub struct CMove { lease: u64, bytes: u64, tag: u32, pad: u32 }

unsafe fn at(p: *const u64) -> At { let mut a = [0; LINES]; a.copy_from_slice(unsafe { std::slice::from_raw_parts(p, LINES) }); a }

#[unsafe(no_mangle)] pub extern "C" fn xnPlacesCoreNew(heap_bytes: u64) -> *mut Places { Box::into_raw(Box::new(Places::new(heap_bytes))) }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnPlacesCoreFree(p: *mut Places) { if !p.is_null() { drop(unsafe { Box::from_raw(p) }); } }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnPlacesCoreHeapWanted(p: *mut Places) -> c_int { unsafe { &mut *p }.heap_wanted() as c_int }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnPlacesCoreHeapFailed(p: *mut Places) { unsafe { &mut *p }.heap_failed(); }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnPlacesCoreHeapAdd(p: *mut Places, late: c_int) -> u32 { unsafe { &mut *p }.heap_add(late != 0) }
/// The heap's number, or UINT32_MAX: none.
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnPlacesCoreHeapReturn(p: *mut Places) -> u32 { unsafe { &mut *p }.heap_return().unwrap_or(u32::MAX) }
/// A lease, held for the Metal texture; 0: no heap has room.
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnPlacesCoreTake(p: *mut Places, bytes: u64, align: u64, tag: u32, out: *mut CPlace) -> u64 {
    let p = unsafe { &mut *p };
    let Some(l) = p.take(bytes, align, 0, tag) else { return STAND_IN };
    let Place { heap, at, bytes } = p.place(l).unwrap_or(Place { heap: u32::MAX, at: 0, bytes: 0 });
    unsafe { *out = CPlace { heap, pad: 0, at, bytes } };
    l
}
/// At most `max` textures to be made anew elsewhere, see core.rs. Returns how many.
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnPlacesCoreMovable(p: *mut Places, now: u64, max: u32, bytes: u64, out: *mut CMove) -> u32 {
    let v = unsafe { &mut *p }.movable(now, max as usize, bytes);
    for (i, &Move { lease, bytes, tag }) in v.iter().enumerate() { unsafe { out.add(i).write(CMove { lease, bytes, tag, pad: 0 }); } }
    v.len() as u32
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnPlacesCoreLetGo(p: *mut Places, lease: u64, handed: *const u64) {
    unsafe { &mut *p }.let_go(lease, Holder::Texture, &unsafe { at(handed) });
}
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnPlacesCoreAdvance(p: *mut Places, ended: *const u64) { unsafe { &mut *p }.advance(&unsafe { at(ended) }); }
#[unsafe(no_mangle)] pub unsafe extern "C" fn xnPlacesCoreStats(p: *const Places, out: *mut CStats) {
    let Stats { heaps, heap_bytes, free_bytes, empty_bytes, places, place_bytes, waiting, waiting_bytes, made, made_late, returned, returned_bytes, most_heap_bytes, leaving, stuck, emptied, fill, sizes, holes, .. } = unsafe { &*p }.stats();
    unsafe { *out = CStats { heaps, heap_bytes, free_bytes, empty_bytes, places, place_bytes, waiting, waiting_bytes, made, made_late, returned, returned_bytes, most_heap_bytes, leaving, stuck, emptied, fill, sizes, holes } };
}
