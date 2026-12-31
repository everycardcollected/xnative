#!/usr/bin/env python3
"""Takes one protecting rule at a time out of a copy of the places core, or breaks it in the test's host, and requires that
the model, or the comparison with the old search, fails in one of the named ways. Run from the checkout. Usage: mutants.py WORK_DIR"""
import os, pathlib, re, shutil, subprocess, sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
CORE, MODEL = "src/core_rs/places/core.rs", "tests/places/model.rs"
SEARCH, SORTING = "tests/places/search.rs", "tests/places/core_sorting.rs"
RUSTC = "rustc +1.100.0 --edition 2024 -O -C debug-assertions=yes -A warnings".split()
FREE = "if !passed(&x.get().free_after, ended) { self.waiting.push(lease); continue; }"
# (what, one of these must be found, [(text, replacement)])
MUTANTS = [
    ("P1: a place is used again without waiting for the GPU", ["reuse-work"], [(FREE, "")]),
    ("P1: only the line that is asked first counts", ["reuse-work"], [("(0..LINES).all(|l| ticket[l] <= ended[l])", "ticket[0] <= ended[0]")]),
    ("P1: the async present does not count", ["reuse-work"], [("(0..LINES).all(|l| ticket[l] <= ended[l])", "(0..LINES - 1).all(|l| ticket[l] <= ended[l])")]),
    ("P1: the place gets the position of the first holder that lets go", ["reuse-work"],
     [("h.by[who as usize] -= 1;\n        if h.free() { h.free_after = *handed;",
       "h.by[who as usize] -= 1;\n        if h.free_after == [0; LINES] { h.free_after = *handed; }\n        if h.free() {")]),
    ("P1: views do not count", ["reuse-view"], [("impl Held { fn free(&self) -> bool { self.by.iter().all(|&n| n == 0) } }",
     "impl Held { fn free(&self) -> bool { self.by.iter().enumerate().all(|(i, &n)| n == 0 || i == 1 || i == 2) } }"),
     ("assert!(!h.free(), \"a lease nobody held any more\");", "")]),
    ("P1: prepared commands do not count", ["reuse-prepared", "reuse-work"], [("impl Held { fn free(&self) -> bool { self.by.iter().all(|&n| n == 0) } }",
     "impl Held { fn free(&self) -> bool { self.by.iter().enumerate().all(|(i, &n)| n == 0 || i == 3) } }"),
     ("assert!(!h.free(), \"a lease nobody held any more\");", "")]),
    ("P2: rows do not count", ["reuse-row"], [("impl Held { fn free(&self) -> bool { self.by.iter().all(|&n| n == 0) } }",
     "impl Held { fn free(&self) -> bool { self.by.iter().enumerate().all(|(i, &n)| n == 0 || i == 5) } }"),
     ("assert!(!h.free(), \"a lease nobody held any more\");", "")]),
    ("P2: a row lets go before its patch is handed over", ["reuse-row"],
     [("self.drop_one(old.lease, Holder::Row, handed);", "let mut h = *handed; h[line] = h[line].min(ticket.max(1) - 1); self.drop_one(old.lease, Holder::Row, &h);")]),
    ("P3: no ticket waits for a patch of another line", ["bytes", "stand-in"], [("w[l] = self.patched[l]; }", "}")]),
    ("P3: only the first line is waited for", ["bytes", "stand-in"], [("if l != line && self.patched[l]", "if l == 0 && l != line && self.patched[l]")]),
    ("P4: rows are cleared while a patch is under way", ["reuse-row", "stand-in", "bytes"],
     [("r.ticket > self.ended[r.line]", "false")]),
    ("a heap goes back while something lies in it", ["freed", "panic"], [("rposition(|h| h.as_ref().is_some_and(|h| h.used == 0))", "rposition(|h| h.is_some())")]),
    ("places held by rows alone are counted as held by views", ["count"], [("else if only(Holder::Row)", "else if only(Holder::Kept)")]),
    ("holes are not joined", ["count", "full", "panic"], [("self.hole_remove(at + bytes).unwrap_or(0)", "0")]),
    ("an empty heap is never given back", ["left"], [("count() <= 1 { return None; }", "count() <= 1000 { return None; }")]),
]
# Against the search that sorts and walks: every place, hole and heap equal, and the kept orders right.
SEARCHES = [
    ("a hole is not joined", ["hole"], [("self.hole_remove(at + bytes).unwrap_or(0)", "0")]),
    ("a joined hole stays in the order by length", ["order"], [("self.by_len.remove(&(len, at));", "")]),
    ("a heap keeps its old turn after a give", ["order"],
     [("self.new_turn(was);", "")]),
    ("a hole that gets longer keeps its old length in the order", ["order"], [("self.by_len.remove(&(*n, a));", "")]),
    ("a heap that got its new turn counts as touched", ["order"], [("expect(\"a heap\").touched = false;", "expect(\"a heap\");")]),
    ("a heap that was given back is still listed", ["order"], [("self.turns.remove(&self.turn(i as u32));", "")]),
    ("a heap that starts to leave keeps its turn", ["order"],
     [("self.change(i, |h| h.leaving = Some(now));", "self.heaps[i as usize].as_mut().unwrap().leaving = Some(now);")]),
    ("of two holes of one length the last is taken", ["place", "hole"],
     [("(at + bytes <= hole + len).then_some((hole, len, at))\n        })",
       "(at + bytes <= hole + len).then_some((hole, len, at))\n        }).map(|x| self.by_len.range((x.1, 0)..=(x.1, u64::MAX)).rev().find_map(|&(len, hole)| { let at = hole.div_ceil(align) * align; (at + bytes <= hole + len).then_some((hole, len, at)) }).unwrap())")]),
    ("of two heaps with the same room the last is taken", ["place", "hole"],
     [("has_room(false).chain(has_room(true)).find_map(",
       "{ let mut v: Vec<Turn> = has_room(false).chain(has_room(true)).copied().collect(); v.sort_by_key(|t| (t.0, t.1, std::cmp::Reverse(t.2))); v }.iter().find_map(")]),
    ("the emptiest heap comes first", ["place", "hole"], [("has_room(false).chain(has_room(true))", "has_room(false).rev().chain(has_room(true))")]),
    ("a leaving heap is asked first", ["place", "hole"], [("has_room(false).chain(has_room(true))", "has_room(true).chain(has_room(false))")]),
]
HOST = [
    ("open: the ticket that is being written does not count as handed over (the core refuses it)", "open", ["panic"]),
    ("order: tickets do not wait for patches of other lines", "order", ["bytes", "stand-in"]),
    ("one-scan: storage is taken after one scan that missed the texture", "one-scan", ["bytes", "stand-in"]),
    ("first-scan: only the work up to the first of the two scans is waited for", "first-scan", ["bytes", "stand-in"]),
    ("work: storage is taken without waiting for the GPU", "work", ["bytes", "stand-in"]),
    ("prepared: prepared commands hold nothing", "prepared", ["reuse-prepared", "reuse-work"]),
]

def run(exe, *args):
    out = subprocess.run([str(exe), *args], capture_output=True, text=True).stdout
    return dict(re.findall(r"^FAIL (\S+) (\d+) times", out, re.M))

def build(work, test=MODEL):
    subprocess.run(RUSTC + [str(work / test), "-o", str(work / "model")], check=True, env={k: v for k, v in os.environ.items() if k != "MAKEFLAGS"})
    return work / "model"

def main():
    work = pathlib.Path(sys.argv[1]).resolve()
    for f in (CORE, MODEL, SEARCH, SORTING):
        (work / f).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(ROOT / f, work / f)
    good, bad = (ROOT / CORE).read_text(), 0
    exe = build(work, SEARCH)
    clean = run(exe, "--seeds", "2000")
    if clean: sys.exit(f"the search itself fails: {clean}")
    exe = build(work)
    clean = run(exe)
    if clean: sys.exit(f"the core itself fails: {clean}")
    def judge(what, want, got):
        nonlocal bad
        ok = any(k in got for k in want)
        bad += not ok
        print(f"{'detected' if ok else 'MISSED  '} {what}: {got}")
    for what, fault, want in HOST: judge(what, want, run(exe, "--fault", fault))
    for test, args, (what, want, edits) in [(MODEL, [], m) for m in MUTANTS] + [(SEARCH, ["--seeds", "2000"], m) for m in SEARCHES]:
        text = good
        for a, b in edits:
            if text.count(a) != 1: sys.exit(f"{what}: {text.count(a)} places for {a!r}")
            text = text.replace(a, b)
        (work / CORE).write_text(text)
        judge(what, want, run(build(work, test), *args))
    print(f"{len(HOST) + len(MUTANTS) + len(SEARCHES) - bad} of {len(HOST) + len(MUTANTS) + len(SEARCHES)} detected")
    sys.exit(bad != 0)
main()
