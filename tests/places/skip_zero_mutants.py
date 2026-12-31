"""Plants faults in XN_TEXMEM_SKIP_ZERO (src/exec/xn_fill_whole.h and t_jobs_live in src/exec/exec_metal.m), one at a time; test_skip_zero_gpu
must fail with each, and only with the switch on. The first two are no faults: the engine as it is, also with a job that is refused behind the decision.
  skip_zero_mutants.py build DIR 'cc and flags' 'libraries'    builds DIR/sz<n>/test_skip_zero_gpu (no GPU)
  skip_zero_mutants.py run DIR [n ...]                         runs them (GPU: only with the lock)
The programs' checksums must all differ."""
import hashlib, os, shlex, subprocess, sys
METAL, FILL = "src/exec/exec_metal.m", "src/exec/xn_fill_whole.h"
HOOK = [(METAL, "static int t_jobs_live(ExecMetal *d, const ExecConvert *j, uint32_t n) { @autoreleasepool {\n",
         "uint32_t g_fill_refuse_at;\nstatic int t_jobs_live(ExecMetal *d, const ExecConvert *j, uint32_t n) { @autoreleasepool {\n"),
        (METAL, "      touch_obj(d, o[q]);\n      if (x->to_title) d->f->tj.wb_jobs++;",
         "      if (g_fill_refuse_at && !--g_fill_refuse_at) { execFault(d->e, \"refused-stream\", \"planted\"); goto tj_fail; }\n      touch_obj(d, o[q]);\n      if (x->to_title) d->f->tj.wb_jobs++;")]
START = "static int t_jobs_live(ExecMetal *d, const ExecConvert *j, uint32_t n) { @autoreleasepool {\n"
CASES = [   # (what, [(file, text, replacement)], compiled with the hook, what the test must say; None: it must pass)
    ("no fault: a job is refused behind the decision", HOOK, True, None),
    ("a level that is only partly filled counts as filled", [(FILL, "if (blocks) return XN_FILL_BLOCKS;", "(void)blocks;")], False, "show old memory"),
    ("a level without a job counts as filled", [(FILL, "if (!jobs) return XN_FILL_NO_JOB;", "if (!jobs) return XN_FILL_ONE;")], False, "a level is missing"),
    ("a missing slice", [(FILL, "if (!here) return XN_FILL_SLICES;", "if (!here) continue;")], False, "a slice is missing"),
    ("a job that keeps what is there counts", [(FILL, "if (keeps) return XN_FILL_KEEPS;", "(void)keeps;")], False, "cuts through tiles"),
    ("a job counts that is refused inside the call", [(METAL, START, START + "  const ExecConvert *const all_j = j; const uint32_t all_n = n;\n"),
        (METAL, "if (__builtin_expect(skipping, 0)) { fill_judge(&fill, j, n);", "if (__builtin_expect(skipping, 0)) { fill_judge(&fill, all_j, all_n);"),
        (FILL, "if (q->level != level || q->slice != slice || ", "if (q->level != level || (q->slice != slice && q->slice != 60000) || "),
        (FILL, "here += r[i].level == level && r[i].slice == s;", "here += r[i].level == level && (r[i].slice == s || r[i].slice == 60000);")], False, "refused inside the call"),
    ("refused behind the decision, and nothing is zeroed", HOOK + [(FILL, "if (c->tex[i].owed) (void)c->zero(c, &c->tex[i], c->tex[i].owed);", "")], True, "refused behind the decision"),
]
d, bad, sums = sys.argv[2], 0, set()
def digest(p): return hashlib.sha256(open(p, "rb").read()).hexdigest()
if sys.argv[1] == "build": sums.add(digest(f"{d}/test_skip_zero_gpu"))
only = [int(x) for x in sys.argv[3:]] if sys.argv[1] == "run" else []
for i, (what, edits, hook, says) in enumerate(CASES):
    if only and i not in only: continue
    out = f"{d}/sz{i}"
    exe = f"{out}/test_skip_zero_gpu"
    if sys.argv[1] == "build":
        os.makedirs(out, exist_ok=True)
        if os.path.exists(exe): os.remove(exe)
        cc = shlex.split(sys.argv[3])
        text = {METAL: open(METAL).read(), FILL: open(FILL).read()}
        for f, old, new in edits:
            assert text[f].count(old) == 1, (what, old, text[f].count(old))
            text[f] = text[f].replace(old, new)
        m, o = "src/exec/fault_skip_zero.m", f"{out}/exec_metal.o"   # beside the original, for its includes; the header's guard keeps the original out
        subprocess.run(["cp", f"{d}/libxnative_core.a", f"{out}/core.a"], check=True)
        try:
            open(m, "w").write(text[FILL] + "\n" + text[METAL])
            subprocess.run(cc + ["-w", "-Isrc/mem", "-Isrc/gpuc", "-c", m, "-o", o], check=True)
        finally: os.remove(m)
        subprocess.run(["ar", "r", f"{out}/core.a", o], check=True, stderr=subprocess.DEVNULL)
        subprocess.run(cc + (["-DFILL_REFUSE"] if hook else []) + ["-Isrc/exec", "-Isrc/tex", "-Isrc/mem", "tests/unit/test_skip_zero_gpu.m", f"{out}/core.a"] + shlex.split(sys.argv[4]) + ["-lpthread", "-o", exe], check=True)
        subprocess.run(["cp", f"{d}/no_storage_0.metallib", out], check=True)
        os.remove(o); os.remove(f"{out}/core.a")
        assert digest(exe) not in sums, (what, "is the same program as another one")
        sums.add(digest(exe))
        print("built", what, digest(exe)[:12], flush=True)
    else:
        r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
        lines = [l for l in r.stderr.splitlines() if l.startswith("FAIL")]
        ok = r.returncode == 0 if says is None else r.returncode == 1 and any(says in l for l in lines) and not any("skipzero off" in l for l in lines)
        bad += not ok
        print(("as wanted  " if ok else "WRONG      ") + f"{what} ({r.returncode}, {len(lines)} lines) " + (next((l for l in lines if says and says in l), (lines or r.stderr.splitlines()[-1:] or [""])[0])[:260]), flush=True)
sys.exit(bad != 0)
