"""Plants faults in how a texture moves out of a heap that is to become empty (level_fit in src/exec/exec_metal.m, xn_places.m) and in which
levels its rows keep (level_run), one at a time; test_way4_gpu must fail with each.
  move_mutants.py build DIR 'cc and flags' 'libraries'    builds DIR/move<n>/test_way4_gpu (no GPU)
  move_mutants.py run DIR                                 runs them (GPU: only with the lock that the test asks for)
ONLY=text: just the faults whose name contains it."""
import os, shlex, subprocess, sys
METAL, PLACES = "src/exec/exec_metal.m", "src/exec/xn_places.m"
RETIRE = "execDeferAfterQueued(d->e, retire_demat_cb, ctx);\n      }\n    }\n  }\n  flush_staged_view_patches(d, settle);\n}\nstatic void flush_pending_tex_upgrades("
FAULTS = [   # (what, [(file, text, replacement)], what the test must say)
    ("the copy is missing", [(METAL, "} else [enc copyFromTexture:oldTex toTexture:newTex];", "} else (void)enc;")], "moved"),
    ("the old place is given out again while work reads it", [(METAL, RETIRE, RETIRE.replace("execDeferAfterQueued(d->e, retire_demat_cb, ctx)", "retire_demat_cb(ctx)")),
        (PLACES, "p->_host.ended(p->_host.ctx, at);", "for (int i = 0; i < XN_PLACES_LINES; i++) at[i] = UINT64_MAX;")], "before the work with it had ended"),
    ("a finer level with a gap behind it takes the rows away from the levels they show", [(METAL, " || (!o->sh_last && b < o->sh_from && level_ok(o, o->sh_from))", "")], "a job for a finer level: row"),
]
d, bad = sys.argv[2], 0
for i, (what, edits, says) in enumerate(FAULTS):
    if os.environ.get("ONLY", "") not in what: continue
    out = f"{d}/move{i}"
    if sys.argv[1] == "build":
        os.makedirs(out, exist_ok=True)
        cc = shlex.split(sys.argv[3])
        subprocess.run(["cp", "build/libxnative_core.a", f"{out}/core.a"], check=True)
        for f in dict.fromkeys(e[0] for e in edits):
            s = open(f).read()
            for g, old, new in edits:
                if g != f: continue
                assert s.count(old) == 1, (what, s.count(old))
                s = s.replace(old, new)
            o = f"{out}/{os.path.basename(f)[:-2]}.o"
            m = "src/exec/fault_move.m"   # beside the original, for its includes
            try:
                open(m, "w").write(s)
                subprocess.run(cc + ["-w", "-Isrc/mem", "-Isrc/gpuc", "-c", m, "-o", o], check=True)
            finally: os.remove(m)
            subprocess.run(["ar", "r", f"{out}/core.a", o], check=True, stderr=subprocess.DEVNULL)
            os.remove(o)
        subprocess.run(cc + ["-Isrc/exec", "-Isrc/tex", "-Isrc/mem", "tests/unit/test_way4_gpu.m", f"{out}/core.a"] + shlex.split(sys.argv[4]) + ["-lpthread", "-o", f"{out}/test_way4_gpu"], check=True)
        subprocess.run(["cp", "build/way4_check.metallib", out], check=True)
        os.remove(f"{out}/core.a")
        print("built", what, flush=True)
    else:
        r = subprocess.run([f"{out}/test_way4_gpu"], capture_output=True, text=True, timeout=60)
        lines = [l for l in r.stderr.splitlines() if l.startswith(("FAIL", "STOP"))]
        ok = r.returncode != 0 and any(says in l for l in lines)
        bad += not ok
        print(("found  " if ok else "MISSED ") + what + f" ({r.returncode}, {len(lines)} lines) " + (lines[0][:160] if lines else ""), flush=True)
sys.exit(bad != 0)
