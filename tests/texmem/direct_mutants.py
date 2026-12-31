#!/usr/bin/env python3
"""Breaks one rule at a time in a copy of direct.rs or of the shader's text, and requires that its CPU test fails.
Run from the checkout after `make texmem_direct`. Usage: direct_mutants.py WORK_DIR"""
import os, pathlib, subprocess, sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
BUILT = ROOT / "build/texmem"
RUSTC = "rustc +1.100.0 --edition 2024 -O -C debug-assertions=yes -A warnings".split()
# Without this a report starts atos on the running test, which is what a debugger does.
QUIET = dict(os.environ, ASAN_OPTIONS="symbolize=0", UBSAN_OPTIONS="symbolize=0")
CXX = ("clang++ -arch arm64 -mmacosx-version-min=26.4 -std=c++20 -O2 -fsanitize=address,undefined -w "
       "-Iinclude -Isrc/tex").split()
RUST = [
    ("uneven levels get no more room", "nx * ny + more", "nx * ny + 0 * more"),
    ("every level gets more room", "let more = if !uneven { 0 }", "let more = if false { 0 }"),
    ("no room for the levels left out", "if s.mips == 1 { 1 } else { s.width.max(s.height).ilog2() + 1 }", "s.mips"),
    ("levels on 256 bytes", "<< (tw + th + e)), 128);", "<< (tw + th + e)), 256);"),
    ("slices never on 16 KiB", "s.slices > 1 && page_slices", "false && page_slices"),
    ("slices always on 16 KiB", "s.slices > 1 && page_slices", "s.slices > 1"),
    ("y first", "(ix >> i & 1) << (2 * i) | (iy >> i & 1) << (2 * i + 1)", "(iy >> i & 1) << (2 * i) | (ix >> i & 1) << (2 * i + 1)"),
    ("small levels in full tiles", "let (tw, th) = if full", "let (tw, th) = if true"),
    ("left-over bits below", "<< (2 * n);", "<< n;"),
    ("Metal's size is not looked at", "if m.size != metal_size || found", "if found.is_some() || found"),
    ("the end of the heap is not looked at", "end > heap_bytes || ", ""),
    ("the level's size is not looked at", "if x + w > l.w || y + h > l.h { return Err(Refuse::Job); }", ""),
    ("jobs to the guest are taken", "if job.to_title != 0 { return Err(Refuse::ToGuest); }", ""),
    ("other sources are taken", "if job.src_kind != 0 { return Err(Refuse::Source); }", ""),
]
SHADER = [
    ("start of the place not looked at", "d < it.lo || ", ""),
    ("end of the place not looked at", "d >= it.hi || it.hi - d < (1u << e)", "false"),
    ("bytes behind the job are read", "if (at >= it.j.bytes) return;", ""),
    ("the corner of the job is left out here", "(it.j.p[6] & 65535u) + gx, (it.j.p[6] >> 16) + gy, e)", "gx, gy, e)"),
    ("place in the tail left out", "+ (it.j.p[2] & 65535u), y =", ", y ="),
    ("quad: the others from the first's place", "dx ? q.ax[3] : 0u", "0u"),
    ("quad: the others to the first's place", "gx + dx, gy + dy", "gx, gy"),
    ("one turn of the search", "turn < 16u", "turn < 1u"),
    ("blocks outside of the job", "if (gx >= w || gy >= h) return;", ""),
    ("rows of tiles without the pitch", "(y >> th) * it.pitch", "(y >> th)"),
    ("8 bytes written as 4", "*(device uint2 *)to = *(device uint2 *)from", "*(device uint *)to = *(device uint *)from"),
]

def main(work):
    work.mkdir(parents=True, exist_ok=True)
    missed = 0
    def change(text, old, new, what):
        if text.count(old) != 1: raise SystemExit(f"{what}: the text is there {text.count(old)} times")
        return text.replace(old, new)
    def judge(what, args):
        r = subprocess.run([str(a) for a in args], capture_output=True, text=True, cwd=ROOT, env=QUIET)
        ok = r.returncode != 0
        print(f"{'found ' if ok else 'MISSED'} {what}", flush=True)
        return not ok
    core, test = (ROOT / "src/core_rs/texmem/direct.rs").read_text(), (ROOT / "tests/texmem/direct.rs").read_text()
    for what, old, new in RUST:
        (work / "core.rs").write_text(change(core, old, new, what))
        (work / "main.rs").write_text(change(test, "../../src/core_rs/texmem/direct.rs", "core.rs", what))
        subprocess.run([*RUSTC, str(work / "main.rs"), "-o", str(work / "rust")], check=True, cwd=ROOT)
        missed += judge(what, [work / "rust", "tools/memory_runs/directfill/run1.txt"])
    shader = (BUILT / "tm_direct.inc").read_text()
    objects = [str(BUILT / f"direct_{o}.o") for o in ("xn_tm_direct", "xn_tm_tex", "tex_layout", "tex_format")] + [str(BUILT / "libjobs_direct.a")]
    for what, old, new in SHADER:
        (work / "tm_direct.inc").write_text(change(shader, old, new, what))
        subprocess.run([*CXX, f"-I{work}", "tests/texmem/test_direct.cpp", *objects, "-lpthread", "-o", str(work / "shader")], check=True, cwd=ROOT)
        missed += judge(what, [work / "shader", "first"])
    print(f"{len(RUST) + len(SHADER)} planted, {missed} missed")
    return missed != 0

sys.exit(main(pathlib.Path(sys.argv[1]).resolve()))
