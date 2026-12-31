//! Does replay.rs read what the recorder writes? Reads what tests/texmem/test_rec.c left in DIR.
//! layout.txt every number replay.rs uses, as the C compiler has it,
//! game.rec a recording made by the real recorder: the events must be the ones test_rec.c caused,
//! disk.txt the pages, offsets and sizes mem was really asked to write.
//! Then the events are played on the reference model and on the core. Usage: make texmem_replay, or replay_rec DIR
#![allow(dead_code)]
mod adapter;
mod contract;
#[path = "../../src/core_rs/texmem/core.rs"] mod core;
mod events;
mod fuzz;
mod reference;
mod replay;
use contract::{CELL, MemSystem};
use events::Ev;
use std::collections::HashMap;

fn layout(text: &str) -> Result<(), String> {
    let c: HashMap<&str, u64> = text.lines().filter_map(|l| l.rsplit_once(' ')).map(|(n, v)| (n, v.parse().unwrap())).collect();
    let wrong: Vec<String> = replay::LAYOUT.iter().filter(|(n, v)| c.get(n) != Some(v))
        .map(|(n, v)| format!("{n} is {:?} in C, {v} in replay.rs", c.get(n))).collect();
    if wrong.is_empty() { Ok(()) } else { Err(wrong.join("; ")) }
}
fn recording(file: &[u8], disk: &str) -> Result<(), String> {
    let (evs, n) = replay::convert(file, 1, 1, 0)?;
    let got: Vec<String> = evs.iter().map(|e| e.to_string()).collect();
    let show = || format!("read as {got:#?}\n{n:?}");
    // Every disk write to a page of the texture, in order, at the page, offset and size mem was given.
    let disk: Vec<(u64, u64)> = disk.lines().map(|l| l.split(' ').map(|x| x.parse::<u64>().unwrap()).collect::<Vec<_>>())
        .filter(|w| w[0] != 99).map(|w| {
            let (lo, hi) = (w[1] / CELL * CELL, (w[1] + w[2]).div_ceil(CELL) * CELL);
            (replay::window(w[0] as u32) + lo, hi - lo)
        }).collect();
    let played: Vec<(u64, u64)> = evs.iter().filter_map(|e| if let Ev::Write { va, bytes, .. } = e { Some((*va, *bytes)) } else { None }).collect();
    if disk.len() != 3 { return Err(format!("test_rec made {} disk writes", disk.len())); }
    if played.get(1..) != Some(&disk[..]) { return Err(format!("disk writes {disk:x?}, played after the CPU's {played:x?}\n{}", show())); }
    let want = ["desc 0 600000000 f28 0+10000,10000+4000 mips 0..2", "advance",
        "submit map 600000000 pages 40 41; rawwrite 600000200+100 = 1; rawwrite 600001000+200 = 2; rawwrite 600002000+100 = 3; rawwrite 600010000+4000 = 4",
        "end", "map 1000000000290000 pages 41", "write 1000000000290000+4000 = 5", "write 1000000000290100+300 = 6",
        "map 1000000000280000 pages 40", "write 1000000000288000+1000 = 7", "map 10000000002a0000 pages 42", "write 10000000002a0000+10000 = 8",
        "submit map 600000000 pages 42", "end", "advance"];
    if got != want { return Err(show()); }
    if (n.disk_va, n.disk_page, n.disk_refused) != (1, 3, 2) { return Err(show()); }
    for (name, sys) in [("reference", Box::new(reference::Reference::new(reference::Fault::Sound)) as Box<dyn MemSystem>), ("core", Box::new(adapter::Adapter::new()))] {
        let mut w = contract::World::new(sys);
        if let Some(e) = evs.iter().find(|e| !events::step(&mut w, e)) { return Err(format!("{name} skips: {e}")); }
        if let Some(e) = w.finish().first() { return Err(format!("{name}: {e}")); }
    }
    Ok(())
}

fn main() {
    let dir = std::env::args().nth(1).expect("replay_rec DIR");
    let read = |n: &str| std::fs::read_to_string(format!("{dir}/{n}")).unwrap_or_else(|e| panic!("{n}: {e}"));
    let file = std::fs::read(format!("{dir}/game.rec")).expect("game.rec");
    let mut bad = 0;
    let mut say = |name: &str, r: Result<(), String>| match r { Ok(()) => println!("ok   {name}"), Err(e) => { bad += 1; println!("FAIL {name}: {e}") } };
    say(&format!("layout: {} numbers", replay::LAYOUT.len()), layout(&read("layout.txt")));
    say("self-test", replay::self_test());
    say("recording", recording(&file, &read("disk.txt")));
    std::process::exit(i32::from(bad != 0));
}
