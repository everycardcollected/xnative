#!/usr/bin/env python3
"""levels_mutants.py <folder>: each planted fault in the counts of [TM_LEVELS] must make tests/texmem/levels.rs fail."""
import pathlib, subprocess, sys
src, out = pathlib.Path("src/core_rs/texmem"), pathlib.Path(sys.argv[1])
FAULTS = [
    ("name does not tell", "core.rs", "if let Some(l) = &mut self.levels && was != r.in_use() { l.touch(slot); }", ""),
    ("the scan does not tell", "core.rs", "if let Some(l) = &mut self.levels && was != r.in_use() { l.touch(slot as u32); }", ""),
    ("a page edit does not tell", "core.rs", "if let Some(l) = &mut self.levels { l.touch(slot); }\n                r.edits", "r.edits"),
    ("a removed texture stays", "core.rs", "if let Some(l) = &mut self.levels { l.forget(slot); }", ""),
    ("the old state is not taken off", "levels.rs", "self.sums.add(&old.sums, -1);", ""),
    ("all pages needed", "levels.rs", "if yes { any |= bit; }", "if yes && !no { any |= bit; }"),
    ("slices not told apart", "levels.rs", "if s.slice != at {", "if false {"),
    ("came counted as kept", "levels.rs", "t.sum(old.paged & new.paged)", "t.sum(new.paged)"),
    ("above counts equal ones", "levels.rs", "paged.trailing_zeros() > want.trailing_zeros()", "paged.trailing_zeros() >= want.trailing_zeros()"),
    ("a queued edit is not due", "core.rs", "Some([.., (p, _, true)]) => *p != NO_PAGE,", "Some([.., (_, _, true)]) => false,"),
    ("a part without a page is due", "core.rs", "None | Some([]) => page != NO_PAGE,", "None | Some([]) => true,"),
    ("planned counts as queued", "core.rs", "if r.busy > r.holds { return r.want; }", ""),
    ("a mip whose storage went counts as filled", "core.rs", "            for m in &mut r.put { *m &= !(ready & !later); }\n", ""),
    ("a texture whose storage went counts as filled", "core.rs", "        r.put.fill(0);\n        self.stats.holding -= 1;", "        self.stats.holding -= 1;"),
    ("what was filled stays due", "core.rs", "            if let Some(m) = r.put.get_mut(i) { *m |= r.shape.part_mips[i] & mips; }\n            Self::range", "            Self::range"),
    ("due though nothing names it", "core.rs", "if !r.by_level || !r.live() { return 0; }", ""),
    ("left out counts as planned", "core.rs", "let Some(m) = r.put.get_mut(i) { *m = 0; }", "let Some(_) = r.put.get_mut(i) { }"),
    ("left out only with the counters", "core.rs", "if !count && !r.by_level { return; }", "if !count { return; }"),
    ("left out after an older one ran", "core.rs", "if none && (page == NO_PAGE", "if (page == NO_PAGE"),
    ("left out though planned from the new page", "core.rs", "if none && (page == NO_PAGE || r.made[i].page != page) &&", "if none &&"),
    ("left out only without a page", "core.rs", "(page == NO_PAGE || r.made[i].page != page)", "page == NO_PAGE"),
]
missed = 0
for i, (what, file, old, new) in enumerate(FAULTS):
    d = out / str(i)
    (d / "src/core_rs/texmem").mkdir(parents=True, exist_ok=True); (d / "tests/texmem").mkdir(parents=True, exist_ok=True)
    for f in ("core.rs", "lock.rs", "shared.rs", "levels.rs"):
        s = (src / f).read_text()
        if f == file:
            if s.count(old) != 1: sys.exit(f"not as wanted: '{what}' is in {f} {s.count(old)} times")
            s = s.replace(old, new)
        (d / "src/core_rs/texmem" / f).write_text(s)
    (d / "tests/texmem/levels.rs").write_text(pathlib.Path("tests/texmem/levels.rs").read_text())
    subprocess.run(["rustc", "+1.100.0", "--edition", "2024", "-O", "-A", "warnings", "--test", str(d / "tests/texmem/levels.rs"), "-o", str(d / "t")], check=True)
    r = subprocess.run([str(d / "t"), "--skip", "time_of_a_frame"], capture_output=True, text=True, timeout=120)
    ok = r.returncode == 101
    missed += not ok
    print(("caught      " if ok else "NOT caught  ") + what)
sys.exit(missed != 0)
