"""Plants faults in execStorageRelease (src/exec/exec_metal.m), one at a time; `test_exec_places_gpu` must fail with each.
  release_mutants.py build DIR 'cc and flags' 'libraries'    builds DIR/fault<n>/test_exec_places_gpu (no GPU)
  release_mutants.py run DIR                                 runs them (GPU: only with the lock that the test asks for)
Rows are only left standing while the test holds the texture they show, so every fault reads memory that is there and listed."""
import os, shlex, subprocess, sys
CLEAR = "for (uint32_t i = 0; i < npatches; i++) cpu_demat_row_locked(d, &patches[i]);"
only = lambda n: [(CLEAR, 1, CLEAR.replace("cpu_demat", f"if (patches[i].row % 4u != {n}u) cpu_demat"))]
FAULTS = [   # (what, [(text, how often it is there, replacement)], what the test must say)
    ("the texture's own row is not cleared", only(1), "released: row 1 "),
    ("a row of a view is not cleared", only(2), "released: row 2 "),
    ("nobody waits for the last ticket that used it", [("atomic_load_explicit(&o->last_used_ticket, memory_order_acquire) > execEnded(e) ||", 2, "0 ||")], "!early_t"),
    ("nobody waits for the async present", [("!p2_work_ended(d, atomic_load_explicit(&o->p2_read_ev, memory_order_acquire))", 2, "0")], "!early_p"),
    ("the row whose place outlives its texture is not counted", [("d->rowMeta[r].alone = 1u;\n          atomic_fetch_add_explicit(&d->placesRowsAlone, 1u, memory_order_relaxed);", 1, "")], "rows_alone == 1"),
    ("an export is encoded whatever the texture has", [("static BOOL job_there(const ExecConvert *j, uint32_t i) {", 1, "static BOOL job_there(const ExecConvert *j, uint32_t i) { if (j) return YES;")], "[levels] level given back, way 0"),
    ("a level nobody filled is taken for filled", [("if (!j[i].to_title || !b->by_level || b->filled", 1, "if (1 || !j[i].to_title || !b->by_level || b->filled")], "[levels] never filled"),
]
d = sys.argv[2]
bad = 0
for i, (what, edits, says) in enumerate(FAULTS):
    out = f"{d}/fault{i}"
    exe = f"{out}/test_exec_places_gpu"
    if sys.argv[1] == "build":
        s = open("src/exec/exec_metal.m").read()
        a = s.index("static int demat_impl(Exec *e, ExecHandle h, uint32_t flags) {")
        for old, n, new in edits:
            assert s.count(old, a if n == 2 else 0) == n, (what, s.count(old, a))
            s = s[:a] + s[a:].replace(old, new) if n == 2 else s.replace(old, new)
        os.makedirs(out, exist_ok=True)
        m = "src/exec/fault_planted.m"   # beside the original, for its includes
        try:
            open(m, "w").write(s)
            cc = shlex.split(sys.argv[3])
            subprocess.run(cc + ["-w", "-Isrc/mem", "-Isrc/gpuc", "-c", m, "-o", f"{out}/x.o"], check=True)
        finally: os.remove(m)
        subprocess.run(["cp", "build/libxnative_core.a", f"{out}/core.a"], check=True)
        subprocess.run(["cp", f"{out}/x.o", f"{out}/exec_metal.o"], check=True)
        subprocess.run(["ar", "r", f"{out}/core.a", f"{out}/exec_metal.o"], check=True, stderr=subprocess.DEVNULL)
        subprocess.run(cc + ["-Isrc/exec", "-Isrc/tex", "-Isrc/mem", "tests/unit/test_exec_places_gpu.m", f"{out}/core.a"] + shlex.split(sys.argv[4]) + ["-lpthread", "-o", exe], check=True)
        for f in ("x.o", "exec_metal.o", "core.a"): os.remove(f"{out}/{f}")
        print("built", what, flush=True)
    else:
        r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
        lines = [l for l in r.stderr.splitlines() if l.startswith("FAIL")]
        ok = r.returncode == 1 and any(says in l for l in lines)
        bad += not ok
        print(("found  " if ok else "MISSED ") + what + f" ({r.returncode}) " + (lines[0] if lines else ""), flush=True)
sys.exit(bad != 0)
