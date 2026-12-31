//! texmem tests: one file set, no dependencies. They run on the core (src/core_rs/texmem/core.rs, through adapter.rs), or
//! with --reference on the plain reference model, which must pass everything.
//! rustc +1.100.0 --edition 2024 -O -C debug-assertions=yes tests/texmem/main.rs -o texmem_test
//! texmem_test scripts and random scripts, then the planted faults (always on the reference)
//! texmem_test --seeds N N random scripts of each set (default 2000)
//! texmem_test --part scripts|ro|rw|faults [--from S] one part only (random seeds from S on), to run parts side by side
//! texmem_test --seed S [rw] one random script: its errors, and the shrunk script if it fails
//! texmem_test --replay FILE [--seed S] [--one-in N] [--picks N] [--fault NAME] a recorded game
//! texmem_test --fault NAME --seed S the same with a planted fault
mod adapter;
mod contract;
#[path = "../../src/core_rs/texmem/core.rs"] mod core;
mod events;
mod fuzz;
mod reference;
mod replay;
mod scripts;
use contract::*;
use reference::{Fault, Reference, FAULTS};
use scripts::{Set, ALL};

/// The system under test.
fn system() -> Box<dyn MemSystem> {
    if std::env::args().any(|a| a == "--reference") { Box::new(Reference::new(Fault::Sound)) } else { Box::new(adapter::Adapter::new()) }
}
const LEN: usize = 120;
/// Random read-only scripts that once failed, each for another reason. They run with every part that runs random scripts.
const KEPT: &[u64] = &[18, 63, 322, 1052, 1089, 1090, 1421, 8845, 10656, 20014, 19, 1608, 6954];   // 19: two queued edits unmap one address. 1608, 6954: named between two edits
/// The same with textures the GPU writes: a memcpied descriptor brings a copy back, so only a scan finds it.
/// 71: a store, then a read in the same ticket. 146: in a later one. 343: with a page edit in the queue.
/// 42949, 45698, 49428: mips that go out of use one after the other.
const KEPT_RW: &[u64] = &[3427, 71, 146, 343, 42949, 45698, 49428, 17732];

fn run(sys: Box<dyn MemSystem>, f: scripts::Script) -> Vec<String> {
    let mut w = World::new(sys);
    f(&mut w);
    w.finish()
}
/// Shrink a failing random script for one kind of error (default: its first) and print it.
fn explain(seed: u64, rw: bool, make: &dyn Fn() -> Box<dyn MemSystem>, kind: Option<&str>) {
    let evs = fuzz::script(seed, LEN, rw);
    let errs = events::play(make(), &evs);
    let Some(first) = errs.first() else { println!("seed {seed}: ok"); return };
    let kind = kind.unwrap_or(fuzz::kind(first)).to_string();
    let of = |e: &[events::Ev]| events::play(make(), e).into_iter().find(|x| fuzz::kind(x) == kind);
    let small = fuzz::shrink(&evs, &|e| of(e).is_some());
    println!("seed {seed}{}: {} events, shrunk from {}:", if rw { " rw" } else { "" }, small.len(), evs.len());
    for e in &small { println!("    {e}"); }
    println!("  -> {}", of(&small).unwrap());
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let arg = |name: &str| args.iter().position(|a| a == name).and_then(|i| args.get(i + 1));
    let num = |name: &str| arg(name).and_then(|s| s.parse::<u64>().ok());
    let fault = arg("--fault").map(|n| *FAULTS.iter().find(|f| format!("{f:?}") == *n).expect("no such fault"));
    let make = || fault.map_or_else(system, |f| Box::new(Reference::new(f)) as Box<dyn MemSystem>);
    if let Some(path) = arg("--replay") {
        let (seed, one_in, picks) = (num("--seed").unwrap_or(1), num("--one-in").unwrap_or(16), num("--picks").unwrap_or(8));
        let file = std::fs::read(path).expect("cannot read the recording");
        let (evs, n) = replay::convert(&file, seed, one_in, picks as usize).unwrap_or_else(|e| { println!("REFUSED: {e}"); std::process::exit(2) });
        println!("seed {seed}, one texture in {one_in}, {picks} samples per submit: {} events\n{n:#?}", evs.len());
        let mut w = World::new(make());
        let skipped = evs.iter().filter(|e| !events::step(&mut w, e)).count();
        let errs = w.finish();
        println!("{skipped} events skipped");
        let mut kinds: std::collections::BTreeMap<&str, (usize, &str)> = Default::default();
        for e in &errs { kinds.entry(fuzz::kind(e)).or_insert((0, e)).0 += 1; }
        for (k, (n, e)) in &kinds { println!("FAIL {k}: {n} times, first: {e}"); }
        if errs.is_empty() { println!("ok"); }
        // How far over: (held, reachable) of the worst frame and of the last one that was over.
        let nums = |e: &String| -> Option<(u64, u64)> {
            let n: Vec<u64> = e.split_once("holds ")?.1.split(|c: char| !c.is_ascii_digit()).filter_map(|x| x.parse().ok()).collect();
            Some((n[0], n[1]))
        };
        let over: Vec<(u64, u64)> = errs.iter().filter_map(nums).collect();
        if let (Some(w), Some(l)) = (over.iter().max_by_key(|o| o.0 - o.1), over.last()) {
            println!("memory (held, reachable): worst {w:?}, last over {l:?}");
        }
        std::process::exit(i32::from(!errs.is_empty()));
    }
    if let Some(s) = num("--seed") {
        return explain(s, args.iter().any(|a| a == "rw"), &make, None);
    }
    let seeds = num("--seeds").unwrap_or(2000);
    let from = num("--from").unwrap_or(0);
    let part = arg("--part").map(String::as_str);
    assert!(matches!(part, None | Some("scripts" | "ro" | "rw" | "faults")), "no such part");
    let on = |p: &str| part.is_none_or(|x| x == p);
    let mut bad = 0;

    if on("scripts") {
    match replay::self_test() { Ok(()) => println!("ok   replay reads a small recording"), Err(e) => { bad += 1; println!("FAIL replay: {e}"); } }
    println!("== scripts");
    for (name, set, f) in ALL {
        let t = std::time::Instant::now();
        let e = run(system(), *f);
        bad += usize::from(!e.is_empty());
        println!("{} {set:?} {name} ({:.0?}){}", if e.is_empty() { "ok  " } else { "FAIL" }, t.elapsed(),
                 e.first().map_or(String::new(), |x| format!("\n       {x}")));
    }
    }
    if on("ro") || on("rw") { println!("== random"); }
    for rw in [false, true] {
        if !on(if rw { "rw" } else { "ro" }) { continue; }
        let t = std::time::Instant::now();
        let failed: Vec<u64> = (from..from + seeds).chain((if rw { KEPT_RW } else { KEPT }).iter().copied().filter(|s| !(from..from + seeds).contains(s))).filter(|&s| !events::play(system(), &fuzz::script(s, LEN, rw)).is_empty()).collect();
        println!("{} {} seeds {}: {} failed ({:.1?})", if failed.is_empty() { "ok  " } else { "FAIL" }, seeds, if rw { "rw" } else { "ro" },
                 failed.len(), t.elapsed());
        // How many seeds see each kind of error at all: one kind must not hide another.
        let mut kinds: std::collections::BTreeMap<String, (usize, u64)> = Default::default();
        for &s in &failed {
            let of: std::collections::BTreeSet<String> = events::play(system(), &fuzz::script(s, LEN, rw)).iter().map(|e| fuzz::kind(e).to_string()).collect();
            for k in of { kinds.entry(k).or_insert((0, s)).0 += 1; }
        }
        for (k, (n, s)) in &kinds { println!("  {k}: {n} seeds, first {s}"); }
        for (k, (_, s)) in &kinds { explain(*s, rw, &system, Some(k)); }
        bad += usize::from(!failed.is_empty());
    }

    if on("faults") {
    println!("== planted faults: ro scripts that catch each, and random ro seeds (of 300)");
    let mut caught = vec![0usize; ALL.len()];
    // Four threads, each taking the next fault; the results are printed in the order of FAULTS.
    let next = std::sync::atomic::AtomicUsize::new(0);
    let found = std::sync::Mutex::new(vec![(Vec::new(), 0usize); FAULTS.len()]);
    std::thread::scope(|sc| for _ in 0..4 { sc.spawn(|| loop {
        let k = next.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        let Some(&fault) = FAULTS.get(k) else { break };
        let make = move || -> Box<dyn MemSystem> { Box::new(Reference::new(fault)) };
        let by: Vec<usize> = (0..ALL.len()).filter(|&i| !run(make(), ALL[i].2).is_empty()).collect();
        let hits = (0..300).filter(|&s| !events::play(make(), &fuzz::script(s, LEN, false)).is_empty()).count();
        found.lock().unwrap()[k] = (by, hits);
    }); });
    for (fault, (by, hits)) in FAULTS.iter().zip(found.into_inner().unwrap()) {
        for &i in &by { caught[i] += 1; }
        let ro: Vec<&str> = by.iter().filter(|&&i| ALL[i].1 == Set::Ro).map(|&i| ALL[i].0).collect();
        println!("{} {fault:?}: {} scripts ({}), {hits} random", if ro.is_empty() { "FAIL" } else { "ok  " }, ro.len(), ro.join(", "));
        bad += usize::from(ro.is_empty());
    }
    for (i, n) in caught.iter().enumerate() {
        if *n == 0 { bad += 1; println!("FAIL {} catches no planted fault", ALL[i].0); }
    }
    }
    println!("{}", if bad == 0 { "ALL OK" } else { "FAILED" });
    std::process::exit(i32::from(bad != 0));
}
