//! One short script for each way a texture memory can go wrong.
//! Set::Ro: textures the GPU only reads (raw writes by address included). Set::Rw: textures it writes.
use crate::contract::*;

const VA: u64 = 0x6_0000_0000;
const MIB: u64 = 1 << 20;

/// `pages` pages: mip 0 is all but the last page, mip 1 the last one.
fn tex(va: u64, format: u32, pages: u64) -> View {
    View { va, format, mips: vec![(0, (pages - 1) * PAGE), ((pages - 1) * PAGE, PAGE)], first: 0, count: 2 }
}
fn mips(v: &View, first: u32, count: u32) -> View { View { first, count, ..v.clone() } }
fn sample(slot: Slot, mip: u32) -> GpuOp { GpuOp::Sample { slot, mip } }

/// Black and green textures: the title maps new pages under a texture whose descriptor never left the heap, and draws. No descriptor call tells the
/// system.
fn remap_under_a_standing_descriptor(w: &mut World) {
    w.map_run(VA, 1, 3);
    w.cpu_write(VA, 3 * PAGE, 10);
    w.write_desc(0, &tex(VA, 2, 3));
    w.run(&[sample(0, 0), sample(0, 1)]);
    w.unmap(VA, 3);
    w.frames(700);                       // longer than any grace period
    w.map_run(VA, 11, 3);
    w.cpu_write(VA, 3 * PAGE, 20);
    w.run(&[sample(0, 0), sample(0, 1)]);
}

/// B is placed over A, the CPU rewrites the bytes, a draw still uses A's old descriptor, before and after B is gone.
fn rewrite_under_an_older_descriptor(w: &mut World) {
    w.map_run(VA, 1, 3);
    w.cpu_write(VA, 3 * PAGE, 10);
    w.write_desc(0, &tex(VA, 2, 3));
    w.sample(0, 0);
    w.write_desc(1, &tex(VA, 3, 3));
    w.sample(1, 0);
    w.cpu_write(VA, 3 * PAGE, 20);
    w.run(&[sample(1, 0), sample(0, 0)]);
    w.cpu_write(VA, 3 * PAGE, 30);
    w.clear_desc(1);
    w.frames(5);
    w.sample(0, 0);
}

/// A page leaves an address, is written elsewhere, and returns.
fn page_written_while_away(w: &mut World) {
    let away = VA + 64 * PAGE;
    w.map_run(VA, 1, 2);
    w.cpu_write(VA, 2 * PAGE, 10);
    w.write_desc(0, &tex(VA, 2, 2));
    w.sample(0, 0);
    w.unmap(VA, 1);
    w.map_run(away, 1, 1);
    w.cpu_write(away, PAGE, 20);
    w.unmap(away, 1);
    w.map_run(VA, 1, 1);
    w.sample(0, 0);
}

/// One page mapped at two addresses, written through the one the texture does not use.
fn write_through_an_alias(w: &mut World) {
    let other = VA + 64 * PAGE;
    w.map_run(VA, 1, 2);
    w.map_run(other, 1, 1);
    w.cpu_write(VA, 2 * PAGE, 10);
    w.write_desc(0, &tex(VA, 2, 2));
    w.sample(0, 0);
    w.cpu_write(other + 4 * CELL, CELL, 20);
    w.sample(0, 0);
}

/// Map settle: the system converts when pages are mapped, the title writes them afterwards.
fn write_after_map_and_first_use(w: &mut World) {
    w.write_desc(0, &tex(VA, 2, 3));
    w.map_run(VA, 1, 3);
    w.sample(0, 0);                      // whatever the pages held
    w.cpu_write(VA, 3 * PAGE, 10);
    w.sample(0, 0);
    w.cpu_write(VA + PAGE, CELL, 20);
    w.sample(0, 0);
}

/// Freed under the GPU (sparse_demat.rs I-B, quiet wait): the last descriptor goes while a ticket still reads the texture.
fn drop_between_submit_and_end(w: &mut World) {
    w.map_run(VA, 1, 3);
    w.cpu_write(VA, 3 * PAGE, 10);
    w.write_desc(0, &tex(VA, 2, 3));
    let t = w.submit(&[sample(0, 0), sample(0, 1)]);
    w.clear_desc(0);
    w.frames(3);
    w.gpu_start(t);
    w.frames(40);
    w.gpu_end(t);
}

/// The mapping edit sits in the queue between two reads: each read sees its own side of it.
fn mapping_edit_between_two_reads(w: &mut World) {
    let other = VA + 64 * PAGE;
    w.map_run(VA, 1, 2);
    w.map_run(other, 5, 2);
    w.cpu_write(VA, 2 * PAGE, 10);
    w.cpu_write(other, 2 * PAGE, 20);
    w.write_desc(0, &tex(VA, 2, 2));
    w.run(&[sample(0, 0), GpuOp::Map { va: VA, pages: vec![Some(5), Some(6)] }, sample(0, 0), sample(0, 1)]);
    w.sample(0, 1);
}

/// Upload lane: a compute pass or a copy writes texture memory by address, then a draw reads the texture, in one ticket
/// and across two.
fn raw_gpu_write_then_sample(w: &mut World) {
    w.map_run(VA, 1, 3);
    w.cpu_write(VA, 3 * PAGE, 10);
    w.write_desc(0, &tex(VA, 2, 3));
    w.sample(0, 0);
    w.run(&[GpuOp::WriteRaw { va: VA + PAGE, bytes: PAGE, val: 20 }, sample(0, 0)]);
    let a = w.submit(&[GpuOp::WriteRaw { va: VA, bytes: 8 * CELL, val: 30 }]);
    let b = w.submit(&[sample(0, 0)]);   // submitted before the write has run
    for t in [a, b] { w.gpu_start(t); w.gpu_end(t); }
}

/// Descriptor words reach the heap without a call, long after the texture was dropped.
fn descriptor_words_by_memcpy(w: &mut World) {
    let v = tex(VA, 2, 3);
    w.map_run(VA, 1, 3);
    w.cpu_write(VA, 3 * PAGE, 10);
    w.write_desc(0, &v);
    w.memcpy_desc(1, 0);                 // from a slot: usable at once
    w.sample(1, 0);
    w.clear_desc(0);
    w.clear_desc(1);
    w.frames(300);
    w.memcpy_words(2, &v);               // from outside the heap: usable after the next scan
    w.advance();
    w.sample(2, 0);
}

/// Texture streaming: the large mip comes and goes while the small ones stay. A mip that was streamed out must not count as in use, or its memory,
/// which serves others now, is converted for it.
fn large_mip_streams_in_and_out(w: &mut World) {
    let v = tex(VA, 2, 5);
    w.map(VA, &[None, None, None, None, Some(1)]);
    w.cpu_write(VA + 4 * PAGE, PAGE, 1);
    w.write_desc(0, &mips(&v, 1, 1));
    for i in 0..4u32 {
        w.map_run(VA, 10 + 4 * i, 4);
        w.cpu_write(VA, 4 * PAGE, 10 + i);
        w.write_desc(0, &v);
        w.run(&[sample(0, 0), sample(0, 1)]);
        w.frames(5);
        w.write_desc(0, &mips(&v, 1, 1));
        w.frames(5);
        let from = w.frame;
        w.cpu_write(VA, 4 * PAGE, 99);   // the memory serves something else now
        w.sample(0, 1);
        w.frames(2);
        if w.converted_since(from) > 0 { w.fail("work: converts a mip that was streamed out".into()); }
        w.unmap(VA, 4);
    }
}

/// Single mips release their storage, so a mip that comes back finds none: all of it is needed again, also what did not change,
/// and nothing of the mip that stayed.
fn mip_returns_after_release(w: &mut World) {
    let v = tex(VA, 2, 5);
    w.map_run(VA, 1, 5);
    w.cpu_write(VA, 5 * PAGE, 10);
    w.write_desc(0, &v);
    w.run(&[sample(0, 0), sample(0, 1)]);
    w.write_desc(0, &mips(&v, 1, 1));
    w.frames(6);
    w.cpu_write(VA + PAGE, CELL, 20);
    let from = w.frame;
    w.write_desc(0, &v);
    w.run(&[sample(0, 0), sample(0, 1)]);
    w.advance();
    if w.converted_since(from) > 4 * PAGE { w.fail("work: converts a mip that never went away".into()); }
}

/// The title rewrites a descriptor twice in a frame (streaming in steps): nothing was released, so only what changed is converted.
fn mip_returns_in_the_same_frame(w: &mut World) {
    let v = tex(VA, 2, 5);
    w.map_run(VA, 1, 5);
    w.cpu_write(VA, 5 * PAGE, 10);
    w.write_desc(0, &v);
    w.run(&[sample(0, 0), sample(0, 1)]);
    w.advance();
    let from = w.frame;
    w.write_desc(0, &mips(&v, 1, 1));
    w.cpu_write(VA + PAGE, CELL, 20);
    w.write_desc(0, &v);
    w.run(&[sample(0, 0), sample(0, 1)]);
    w.advance();
    if w.converted_since(from) > PART { w.fail("work: converts parts that did not change".into()); }
}

/// The end of the large mip and all of the small ones are in one 16 KiB part: it must stay when the large mip goes.
fn mips_share_a_part(w: &mut World) {
    let v = View { va: VA, format: 2, mips: vec![(0, 0x11000), (0x11000, 0x1000), (0x12000, 0x800)], first: 0, count: 3 };
    w.map_run(VA, 1, 2);
    w.cpu_write(VA, 2 * PAGE, 10);
    w.write_desc(0, &v);
    w.run(&[sample(0, 0), sample(0, 1), sample(0, 2)]);
    w.write_desc(0, &mips(&v, 1, 2));
    w.frames(6);
    let from = w.frame;
    w.run(&[sample(0, 1), sample(0, 2)]);
    w.advance();
    if w.converted_since(from) > 0 { w.fail("work: converts mips that never went away".into()); }
    w.cpu_write(VA + PAGE + 0x1000, CELL, 20);   // in mip 1
    w.run(&[sample(0, 1), sample(0, 2)]);
    w.write_desc(0, &v);
    w.run(&[sample(0, 0), sample(0, 1), sample(0, 2)]);
}

/// The large mip goes while work in the queue still samples it, behind a GPU write and a page edit that have not run yet.
fn dropped_mip_is_still_read_by_the_queue(w: &mut World) {
    let v = tex(VA, 2, 5);
    w.map_run(VA, 1, 5);
    w.cpu_write(VA, 5 * PAGE, 10);
    w.map_run(VA + MIB, 11, 1);
    w.cpu_write(VA + MIB, PAGE, 50);
    w.write_desc(0, &v);
    w.sample(0, 0);
    let a = w.submit(&[GpuOp::WriteRaw { va: VA + PAGE, bytes: PAGE, val: 20 }]);
    let b = w.submit(&[sample(0, 0)]);
    let c = w.submit(&[GpuOp::Map { va: VA, pages: vec![Some(11)] }, sample(0, 0)]);
    w.write_desc(0, &mips(&v, 1, 1));
    w.frames(6);
    for t in [a, b, c] { w.gpu_start(t); w.gpu_end(t); w.advance(); }
    w.frames(4);
}

/// CPU thrash and lost neighbours (0x8eb16c1a00): several small textures share a page and are written in turn.
fn small_textures_share_a_page(w: &mut World) {
    const B: u64 = 0x1000;
    w.map_run(VA, 1, 1);
    for i in 0..16u32 {
        let v = View { va: VA + u64::from(i) * B, format: 1 + i % 3, mips: vec![(0, B)], first: 0, count: 1 };
        w.cpu_write(v.va, B, 100 + i);
        w.write_desc(i, &v);
    }
    let all: Vec<GpuOp> = (0..16).map(|i| sample(i, 0)).collect();
    w.run(&all);
    for i in 0..32u32 {
        w.cpu_write(VA + u64::from(i % 16) * B + CELL, CELL, 200 + i);
        w.run(&all);
        w.advance();
    }
}

/// Half-mapped textures: the title draws while only some pages of a mip are there. What is mapped must be right.
fn texture_with_missing_pages(w: &mut World) {
    let v = View { va: VA, format: 2, mips: vec![(0, 4 * PAGE)], first: 0, count: 1 };
    w.map(VA, &[Some(1), None, Some(3), None]);
    w.cpu_write(VA, PAGE, 10);
    w.cpu_write(VA + 2 * PAGE, PAGE, 11);
    w.write_desc(0, &v);
    w.sample(0, 0);
    w.map(VA + PAGE, &[Some(2)]);
    w.cpu_write(VA + PAGE, PAGE, 12);
    w.sample(0, 0);
    w.unmap(VA, 1);
    w.sample(0, 0);
}

/// Another format at the same address, both views standing.
fn two_formats_of_the_same_memory(w: &mut World) {
    w.map_run(VA, 1, 2);
    w.cpu_write(VA, 2 * PAGE, 10);
    w.write_desc(0, &tex(VA, 2, 2));
    w.sample(0, 0);
    w.write_desc(1, &tex(VA, 3, 2));
    w.run(&[sample(1, 0), sample(0, 0)]);
}

/// An address gets new content for another texture. Only the texture in use may be converted. The work limit of `World` checks it.
fn new_content_is_converted_once(w: &mut World) {
    for i in 0..16u32 {
        w.map_run(VA, 1 + i * 8, 8);
        w.cpu_write(VA, 8 * PAGE, i + 1);
        w.write_desc(0, &tex(VA, 1 + i, 8));
        w.sample(0, 0);
        w.advance();
    }
}

/// Reloads and cull thrash: nothing changes, so nothing may be converted, freed or lost, however long it takes.
fn a_still_scene_costs_nothing(w: &mut World) {
    for i in 0..32u32 {
        let va = VA + u64::from(i) * 4 * PAGE;
        w.map_run(va, 1 + i * 4, 4);
        w.cpu_write(va, 4 * PAGE, 10 + i);
        w.write_desc(i, &tex(va, 2, 4));
    }
    w.sample(0, 0);
    w.frames(2);
    let from = w.frame;
    for f in 0..1500u32 {
        if f % 50 == 0 { w.sample(f / 50 % 32, 0); }
        w.advance();
    }
    if w.converted_since(from) > 0 { w.fail("work: converts although nothing changed".into()); }
    w.run(&(0..32).map(|i| sample(i, 0)).collect::<Vec<_>>());
}

/// A flight over a city: every frame 9 MiB of new textures take over the addresses and heap slots of the oldest ones. Copies that no descriptor names
/// must not pile up.
fn streaming_drive_stays_bounded(w: &mut World) {
    const TEX: u64 = 4;                  // pages
    const PER_FRAME: u64 = 36;
    const LIVE: u64 = PER_FRAME * 8;     // 72 MiB in use
    w.slack = 4 * MIB;
    for f in 0..40u64 {
        for k in f * PER_FRAME..(f + 1) * PER_FRAME {
            let s = k % LIVE;
            let va = VA + s * TEX * PAGE;
            w.clear_desc(s as Slot);
            if k >= LIVE { w.unmap(va, TEX as u32); }
            w.map_run(va, (k % (LIVE + 64) * TEX) as Page, TEX as u32);
            w.cpu_write(va, TEX * PAGE, k as u32 + 1);
            w.write_desc(s as Slot, &tex(va, 1 + (k / LIVE % 8) as u32, TEX));
        }
        w.sample((f * PER_FRAME % LIVE) as Slot, 0);
        w.advance();
    }
}

/// The player goes back and forth between two places, so what is dropped comes back. Freeing must go on.
fn back_and_forth_stays_bounded(w: &mut World) {
    const N: u32 = 24;
    let view = |place: u32, i: u32| tex(VA + u64::from(place * N + i) * 4 * PAGE, 2, 4);
    for p in 0..2 {
        for i in 0..N {
            let v = view(p, i);
            w.map_run(v.va, (p * N + i) * 4, 4);
            w.cpu_write(v.va, 4 * PAGE, 1000 * p + i);
        }
    }
    for turn in 0..12u32 {
        for i in 0..N { w.write_desc(i, &view(turn % 2, i)); }
        for _ in 0..8 { w.sample(turn % N, 0); w.advance(); }
    }
}

/// The CPU moves an address to another page under queued work that writes the first page and reads the address. That work may
/// see either page, the first one with its own write. The next work must see the new page, and what is written to the first
/// one from then on is no reason to convert anything at the address.
fn remap_under_queued_work(w: &mut World) {
    let away = VA + 64 * PAGE;
    w.map_run(VA, 1, 2);
    w.map_run(away, 1, 1);
    w.map_run(away + 8 * PAGE, 11, 2);
    w.cpu_write(VA, 2 * PAGE, 10);
    w.cpu_write(away + 8 * PAGE, 2 * PAGE, 20);
    w.write_desc(0, &tex(VA, 2, 2));
    w.run(&[sample(0, 0), sample(0, 1)]);
    let t = w.submit(&[GpuOp::WriteRaw { va: away, bytes: PAGE, val: 30 }, sample(0, 0)]);
    w.map_run(VA, 11, 2);
    w.gpu_start(t);
    w.gpu_end(t);
    w.run(&[sample(0, 0), sample(0, 1)]);
    w.frames(2);
    w.run(&[sample(0, 0), sample(0, 1)]);
    // More often than the limit has room left over from the write under way.
    for i in 0..8 {
        w.cpu_write(away, PAGE, 40 + i);
        w.run(&[sample(0, 0), sample(0, 1)]);
        w.frames(1);
    }
}

/// rw. The GPU writes a texture, the address moves to another page and back. The first page keeps
/// what the GPU wrote.
fn remap_away_and_back_keeps_gpu_writes(w: &mut World) {
    w.map_run(VA, 1, 3);
    w.cpu_write(VA, 3 * PAGE, 10);
    w.write_desc(0, &tex(VA, 2, 3));
    w.run(&[GpuOp::Store { slot: 0, mip: 0, val: 30 }]);
    w.map_run(VA, 11, 3);
    w.cpu_write(VA, 3 * PAGE, 20);
    w.sample(0, 0);
    w.map_run(VA, 1, 3);
    w.sample(0, 0);
    w.cpu_read(VA, PAGE);
}

/// rw. A render target's memory is read through another texture, by address and by the CPU.
fn target_read_every_other_way(w: &mut World) {
    let rt = tex(VA, 2, 2);
    w.map_run(VA, 1, 2);
    w.write_desc(0, &tex(VA, 3, 2));
    w.sample(0, 0);
    w.run(&[GpuOp::Target { view: rt, mip: 0, val: 40 }, sample(0, 0), GpuOp::ReadRaw { va: VA, bytes: PAGE }]);
    w.cpu_read(VA, PAGE);
    w.cpu_write(VA, CELL, 50);           // a small CPU store after the GPU's: both must survive
    w.sample(0, 0);
    w.cpu_read(VA, PAGE);
}

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub enum Set { Ro, Rw }
pub type Script = fn(&mut World);
macro_rules! list { ($($set:ident $name:ident,)*) => { &[$((stringify!($name), Set::$set, $name as Script)),*] } }
pub const ALL: &[(&str, Set, Script)] = list![
    Ro remap_under_a_standing_descriptor,
    Ro rewrite_under_an_older_descriptor,
    Ro page_written_while_away,
    Ro write_through_an_alias,
    Ro write_after_map_and_first_use,
    Ro drop_between_submit_and_end,
    Ro mapping_edit_between_two_reads,
    Ro remap_under_queued_work,
    Ro raw_gpu_write_then_sample,
    Ro descriptor_words_by_memcpy,
    Ro large_mip_streams_in_and_out,
    Ro mip_returns_after_release,
    Ro mip_returns_in_the_same_frame,
    Ro mips_share_a_part,
    Ro dropped_mip_is_still_read_by_the_queue,
    Ro small_textures_share_a_page,
    Ro texture_with_missing_pages,
    Ro two_formats_of_the_same_memory,
    Ro new_content_is_converted_once,
    Ro a_still_scene_costs_nothing,
    Ro streaming_drive_stays_bounded,
    Ro back_and_forth_stays_bounded,
    Rw remap_away_and_back_keeps_gpu_writes,
    Rw target_read_every_other_way,
];
