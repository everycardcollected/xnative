#!/usr/bin/env python3
"""Plants faults in the way page edits are told in runs, one at a time, and looks whether the tests find each by one of the named cases.

  tm_map_run_mutants.py <work folder> <compiler command for the owner's test, {lib} {out}> <for the executor's, {srcs} {out}> <its sources> [build | run]

build: only compiles the programs; run: only runs those that are there; neither: both.
"""
import shutil, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SHARED, CORE, EXEC, TEX = "src/core_rs/texmem/shared.rs", "src/core_rs/texmem/core.rs", "src/exec/exec.c", "src/tex/tex_store.c"
TELL = "if (e->c.mapped_run) e->c.mapped_run(e->c.ctx, &(ExecEdit){.va = s->maps[s->ops[from].at].va, .pages = s->page_list + s->maps[s->ops[from].at].first_page, .n = 1}, 1);"
M = [  # name, file, text, what it becomes, the cases that may find it ("abort": the program stops itself)
    ("texture_not_seen", SHARED, "position(|&(va, pages)| c.any_at(va, pages.len()))", "position(|&(va, pages)| false && c.any_at(va, pages.len()))", ("twice", "last")),
    ("first_page_only", CORE, "(0..n as u64).any(|i| self.by_va", "(0..n.min(1) as u64).any(|i| self.by_va", ("seed",)),
    ("announcement_stays", SHARED, "in &edits[..first] { c.map(va, pages, executed); }", "in &edits[..first] { let _ = (va, pages); }", ("bare",)),
    ("first_left_out", SHARED, "for &(va, pages) in rest {", "for &(va, pages) in &rest[1..] {", ("bare", "twice")),
    ("last_left_out", SHARED, "for &(va, pages) in rest {", "for &(va, pages) in &rest[..rest.len() - 1] {", ("twice",)),
    ("backwards", SHARED, "for &(va, pages) in rest {", "for &(va, pages) in rest.iter().rev() {", ("twice",)),
    ("not_converted", SHARED, "hit.dedup();", "hit.clear();", ("twice",)),
    ("ended_not_expected", CORE, "for x in ranges { if let Some(r) = self.rec_mut(x.id) { r.busy -= 1; } }", "for x in ranges { self.rec_mut(x.id).unwrap().busy -= 1; }", ("abort",)),
    ("one_untold", EXEC, "e->c.mapped_run(e->c.ctx, ed, to - from);", "e->c.mapped_run(e->c.ctx, ed, to - from - 1);", ("middle", "twice")),
    ("told_though_refused", EXEC, "    if (x) {\n      if (e->dev.cancel_maps)", "    if (x) {\n      " + TELL + "\n      if (e->dev.cancel_maps)", ("refused",)),
    ("told_before_made", EXEC, "  uint64_t ticket = e->committed + 1;\n  if (!staged) for", "  uint64_t ticket = e->committed + 1;\n  " + TELL + "\n  if (!staged) for", ("middle", "twice")),
    ("jobs_between_edits", EXEC, "    MemErr x = memGpuMap(e->mem, m->va, pages, m->pages, ticket);", "    MemErr x = memGpuMap(e->mem, m->va, pages, m->pages, ticket + (j + 1 == to && to - from > 1));", ("middle", "twice")),
    ("failed_job_ends_run", EXEC, "    if (coal_maps) {\n      const uint64_t m_lo", "    if (!jst.jobs_ok) break;\n    if (coal_maps) {\n      const uint64_t m_lo", ("job_fails",)),
    ("writable_not_asked", TEX, "!left && !xn_coh_has_va_slots(t->ra, e[i].va, e[i].n)", "left >= 0", ("middle",)),
    ("order_not_looked_at", TEX, "(r->va != va || r->n != n)", "(0)", ("other_edit",)),
]

def main():
    work, own, ex, srcs = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3], sys.argv[4].split()
    do = sys.argv[5] if len(sys.argv) > 5 else ""
    work.mkdir(parents=True, exist_ok=True)
    bad = 0
    for name, file, old, new, cases in M:
        text = (ROOT / file).read_text()
        if text.count(old) != 1:
            print(f"{name}: its text is there {text.count(old)} times"); bad += 1; continue
        out = work / name
        if do != "run": out.unlink(missing_ok=True)
        if do == "run" and not out.exists():
            print(f"{name}: not built"); bad += 1; continue
        cmd = "true"
        if do == "run": pass
        elif file.endswith(".rs"):
            tree = work / (name + "_src")
            shutil.rmtree(tree, ignore_errors=True)
            shutil.copytree(ROOT / "src/core_rs/texmem", tree / "src/core_rs/texmem")
            (tree / "tests/texmem").mkdir(parents=True)
            shutil.copy(ROOT / "tests/texmem/owner_lib.rs", tree / "tests/texmem")
            (tree / file).write_text(text.replace(old, new))
            lib = work / f"lib{name}.a"
            cmd = f"rustc +1.100.0 --edition 2024 -A warnings -O -C debug-assertions=yes -C panic=abort --crate-type staticlib {tree}/tests/texmem/owner_lib.rs -o {lib} && " + own.replace("{lib}", str(lib))
        else:
            src = ROOT / file
            mut = work / f"{name}_{src.name}"
            mut.write_text(text.replace(old, new))
            cmd = ex.replace("{srcs}", " ".join(str(mut) if s == file else s for s in srcs) + f" -I{src.parent}")
        c = subprocess.run(cmd.replace("{out}", str(out)), shell=True, cwd=ROOT, capture_output=True, text=True)
        if c.returncode:
            print(f"{name}: does not compile\n{c.stderr[-1500:]}"); bad += 1; continue
        if do == "build": continue
        try:
            r = subprocess.run([str(out)], capture_output=True, text=True, timeout=60)
            first = next((l for l in r.stdout.splitlines() if l.startswith("FAIL")), "")
            found = r.returncode == 1 and any(f"FAIL {c}" in r.stdout for c in cases) or r.returncode < 0 and "abort" in cases
            said = first or f"exit {r.returncode} {r.stderr[-200:]}"
        except subprocess.TimeoutExpired:
            found, said = False, "hangs"
        print(f"{name}: {'found' if found else 'NOT FOUND'}: {said[:170]}")
        bad += not found
    print(f"tm_map_run_mutants: {bad} not as wanted")
    return bad != 0

sys.exit(main())
