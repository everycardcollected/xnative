#!/usr/bin/env python3
"""Plants faults in copies of replay.rs, the recorder's header and the runtime's DirectStorage taps, one at a time, and
requires that the named checks of replay_rec.rs fail. Run from the checkout. Usage: replay_mutants.py WORK_DIR"""
import pathlib, shutil, subprocess, sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
REPLAY, HEADER, RUN = "tests/texmem/replay.rs", "include/xn_mc2rec.h", "tests/texmem/ds_taps.inc"
OPEN, CLOSE = "self.open.insert(tid,", "self.open.remove(&tid)"
# (what, the checks that must fail, file, [(text, replacement)])
MUTANTS = [
    ("access taken from the end record", ["self-test", "recording"], REPLAY, [("if !b.write {", "if u64_at(p, at::DS_ACCESS) & 2 == 0 {")]),
    ("size and offset taken from the end record", ["self-test", "recording"], REPLAY,
     [("self.page_write(page, b.va & 0xffff_ffff, b.bytes);", "self.page_write(page, va & 0xffff_ffff, bytes);")]),
    ("the title's page number taken as mem's", ["self-test", "recording"], REPLAY,
     [("if pfn % 16 == 0 { ((pfn >> 4) as u32).checked_sub(1) } else { None }", "Some(pfn as u32)")]),
    ("page number off by one", ["self-test", "recording"], REPLAY, [(".checked_sub(1)", ".checked_sub(0)")]),
    ("reads taken as writes", ["self-test", "recording"], REPLAY, [("& u64::from(val::MEM_W) != 0;", "!= 0;")]),
    ("threads mixed up", ["self-test"], REPLAY, [(OPEN, "self.open.insert(0,"), (CLOSE, "self.open.remove(&0)")]),
    ("a write to a page mapped later is lost", ["self-test", "recording"], REPLAY,
     [("if !self.backing.contains(&page) {", "if !self.map.values().any(|p| *p == page) {")]),
    ("small writes are lost", ["self-test", "recording"], REPLAY,
     [("let (lo, hi) = (va / CELL * CELL, va.saturating_add(bytes).div_ceil(CELL) * CELL);",
       "let (lo, hi) = (va.div_ceil(CELL) * CELL, (va + bytes) / CELL * CELL); if lo >= hi { return out; }")]),
    ("a refused join names the texture", ["recording"], REPLAY, [("if p[at::JOIN_RC] == 0 {", "if true {")]),
    ("class code of a resolve", ["layout", "self-test", "recording"], REPLAY, [('RESOLVE = 10, "', 'RESOLVE = 15, "')]),
    ("offset of a twin's handle", ["layout", "recording"], REPLAY, [("TWIN_HANDLE = 44", "TWIN_HANDLE = 48")]),
    ("a field moves in the recorder", ["layout", "recording"], HEADER,
     [("uint32_t page, part, access, fbytes;", "uint32_t part, page, access, fbytes;")]),
    ("the recorder writes mem's page number", ["recording"], RUN,
     [("rec_ds_write(pfn << 32 | offset, bytes, 1, 1, MEM_W);", "rec_ds_write((uint64_t)pg << 32 | offset, bytes, 1, 1, MEM_W);")]),
    ("the recorder leaves out the ends", ["recording"], RUN, [("if (xnrecOn()) rec_ds_write(va, bytes, 0, 2, 0);", "")]),
]
CLANG = "clang -arch arm64 -mmacosx-version-min=26.4 -std=c11 -O1 -Wall -Wextra -Werror -Iinclude -I.".split()

def checks(work):
    """The names of the checks that fail."""
    subprocess.run(CLANG + ["tests/texmem/test_rec.c", "src/exec/xn_mc2rec.c", "-lpthread", "-o", "test_rec"], cwd=work, check=True)
    subprocess.run("rustc +1.100.0 --edition 2024 -A warnings -O tests/texmem/replay_rec.rs -o replay_rec".split(), cwd=work, check=True)
    subprocess.run(["./test_rec", "."], cwd=work, check=True, timeout=60)
    out = subprocess.run(["./replay_rec", "."], cwd=work, capture_output=True, text=True, timeout=60).stdout
    ran = [l[5:].split(":")[0] for l in out.splitlines() if l.startswith(("ok   ", "FAIL "))]
    assert ran == ["layout", "self-test", "recording"], out
    return [l[5:].split(":")[0] for l in out.splitlines() if l.startswith("FAIL ")]

def main():
    work = pathlib.Path(sys.argv[1]).resolve()
    for d in ("src/core_rs/texmem", "tests/texmem", "include"):
        shutil.copytree(ROOT / d, work / d, dirs_exist_ok=True)
    for f in ("src/exec/xn_mc2rec.c",):
        (work / f).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(ROOT / f, work / f)
    assert checks(work) == [], "fails without a fault"
    missed = 0
    for what, want, file, edits in MUTANTS:
        text = changed = (work / file).read_text()
        for a, b in edits:
            assert text.count(a) == 1, f"{what}: the text to change is there {text.count(a)} times: {a}"
            changed = changed.replace(a, b)
        (work / file).write_text(changed)
        got = checks(work)
        ok = set(want) <= set(got)
        missed += not ok
        print(("caught " if ok else "MISSED ") + f"{what}: fails {', '.join(got) or 'nothing'}" + ("" if ok else f"; wanted {', '.join(want)}"), flush=True)
        (work / file).write_text(text)
    sys.exit(missed != 0)

main()
