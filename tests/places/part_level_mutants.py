"""Plants faults in what the rows of a partly loaded texture show (level_run, rows_build_locked, the zero fill and msc_typeview_id in
src/exec/exec_metal.m) and in the lock of its drop (t_drop_body), one at a time; test_part_level_gpu must fail with each.
  part_level_mutants.py build DIR 'cc and flags' 'libraries'    builds DIR/pl<n>/test_part_level_gpu (no GPU)
  part_level_mutants.py run DIR                                 runs them (GPU: only with the lock)
ONLY=text: just the faults whose name contains it. The programs' checksums must all differ, also from the one without a fault."""
import hashlib, os, shlex, subprocess, sys
METAL = "src/exec/exec_metal.m"
FAULTS = [   # (what, text, replacement, what the test must say)
    ("nothing at all, as before", "next = execDrawArrival(o->owner) != 0;", "next = NO;", "half there, half due"),
    ("a last resort counts as shown for good", "o->sh_last = last;", "o->sh_last = NO;", "then level 2"),
    ("its gaps are forgotten once it shows", "cover_free(o, (last ? 0u : level_bits(a, b))", "cover_free(o, level_bits(a, b)", "then level 2"),
    ("one with a conversion queued is taken", "if (!(o->filled >> a & 1) || (!level_shown(o, a) && level_queued(o, a))) continue;", "if (!(o->filled >> a & 1)) continue;", "half there, a conversion queued"),
    ("it goes again when a conversion is queued", "(!level_shown(o, a) && level_queued(o, a))", "level_queued(o, a)", "the rest is queued"),
    ("new storage is not zeroed", "  if (only) levels_zero(d, need_stage(d, MTLStageBlit), (__bridge id<MTLTexture>)o->object,", "  if (0) levels_zero(d, need_stage(d, MTLStageBlit), (__bridge id<MTLTexture>)o->object,", "wrong (8000f81f)"),
    ("the wish for new rows is dropped without a draw", "&& (last || a >= b || (!level_shown(o, m) && (level_due(o, m) || level_queued(o, m)))))", "&& !level_ok(o, m))", "level 1 announced"),
    ("a part in front of a hole is taken, as before", "    if (b < n && coarser_ok(o, b + 1u, n)) { a = b; continue; }\n", "", "a hole, then level 3"),
    ("as an array it shows all levels", "\n  const RowMeta *rm = use_swz && d->rowMeta && d->rowMeta[row].lv_to ? &d->rowMeta[row] : NULL;", "\n  const RowMeta *rm = NULL;", "as an array"),
]
d, bad, sums = sys.argv[2], 0, set()
def digest(p): return hashlib.sha256(open(p, "rb").read()).hexdigest()
if sys.argv[1] == "build": sums.add(digest(f"{d}/test_part_level_gpu"))
for i, (what, old, new, says) in enumerate(FAULTS):
    if os.environ.get("ONLY", "") not in what: continue
    out = f"{d}/pl{i}"
    exe = f"{out}/test_part_level_gpu"
    if sys.argv[1] == "build":
        os.makedirs(out, exist_ok=True)
        if os.path.exists(exe): os.remove(exe)
        cc = shlex.split(sys.argv[3])
        s = open(METAL).read()
        assert s.count(old) == 1, (what, s.count(old))
        m, o = "src/exec/fault_part_level.m", f"{out}/exec_metal.o"   # beside the original, for its includes
        subprocess.run(["cp", f"{d}/libxnative_core.a", f"{out}/core.a"], check=True)
        try:
            open(m, "w").write(s.replace(old, new))
            subprocess.run(cc + ["-w", "-Isrc/mem", "-Isrc/gpuc", "-c", m, "-o", o], check=True)
        finally: os.remove(m)
        subprocess.run(["ar", "r", f"{out}/core.a", o], check=True, stderr=subprocess.DEVNULL)
        subprocess.run(cc + ["-Isrc/exec", "-Isrc/tex", "-Isrc/mem", "tests/unit/test_part_level_gpu.m", f"{out}/core.a"] + shlex.split(sys.argv[4]) + ["-lpthread", "-o", exe], check=True)
        subprocess.run(["cp", f"{d}/no_storage_0.metallib", out], check=True)
        os.remove(o); os.remove(f"{out}/core.a")
        assert digest(exe) not in sums, (what, "is the same program as another one")
        sums.add(digest(exe))
        print("built", what, flush=True)
    else:
        r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
        lines = [l for l in r.stderr.splitlines() if l.startswith("FAIL")]
        ok = r.returncode == 1 and any(says in l for l in lines)
        bad += not ok
        print(("found  " if ok else "MISSED ") + f"{what} ({r.returncode}, {len(lines)} lines) " + (next((l for l in lines if says in l), (lines or [""])[0])[:200]), flush=True)
sys.exit(bad != 0)
