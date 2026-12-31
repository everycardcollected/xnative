"""Plants faults in msc_typeview_id (src/exec/exec_metal.m), one at a time; test_type_view_gpu must fail with each.
  type_view_mutants.py build DIR 'cc and flags' 'libraries'    builds DIR/tv<n>/test_type_view_gpu (no GPU)
  type_view_mutants.py run DIR                                 runs them (GPU: only with the lock)
The programs' checksums must all differ, also from the one without a fault."""
import hashlib, os, shlex, subprocess, sys
METAL = "src/exec/exec_metal.m"
FAULTS = [   # (what, text, replacement, what the test must say)
    ("all levels, as before the fix", "const RowMeta *rm = use_swz && d->rowMeta && d->rowMeta[row].lv_to ? &d->rowMeta[row] : NULL;", "const RowMeta *rm = NULL;", "3 to 10 filled"),
    ("range changed, old view kept", "if (xnTvKept(&tr->key[k], &key)) {", "if (1) {", "2 to 10 filled"),
    ("the storage's first level forgotten", "xnTvLevels(&key, rm ? po->held : 0u,", "xnTvLevels(&key, 0u,", "3 to 10 filled"),
    ("the view's slice forgotten", "(rm && vo->view ? vo->base_slice : 0u) + plan.slice_base", "plan.slice_base", ": slice 0, the row 1"),
    ("written and read views share a place", "const uint8_t tag = (uint8_t)(want_ty | (wr ? XN_TV_WR : 0u));", "const uint8_t tag = (uint8_t)want_ty;", "the view for reading was replaced"),
    ("a view of the storage's first layer", "want_ty levels:lv slices:sl];", "want_ty levels:lv slices:sl]; if (wr && base.parentTexture) tv = [base.parentTexture newTextureViewWithPixelFormat:base.pixelFormat textureType:(MTLTextureType)want_ty levels:lv slices:NSMakeRange(0, 1)];", "are not what the shader wrote"),
]
d, bad, sums = sys.argv[2], 0, set()
def digest(p): return hashlib.sha256(open(p, "rb").read()).hexdigest()
if sys.argv[1] == "build": sums.add(digest(f"{d}/test_type_view_gpu"))
for i, (what, old, new, says) in enumerate(FAULTS):
    out = f"{d}/tv{i}"
    exe = f"{out}/test_type_view_gpu"
    if sys.argv[1] == "build":
        os.makedirs(out, exist_ok=True)
        if os.path.exists(exe): os.remove(exe)
        cc = shlex.split(sys.argv[3])
        s = open(METAL).read()
        assert s.count(old) == 1, (what, s.count(old))
        m, o = "src/exec/fault_type_view.m", f"{out}/exec_metal.o"   # beside the original, for its includes
        subprocess.run(["cp", f"{d}/libxnative_core.a", f"{out}/core.a"], check=True)
        try:
            open(m, "w").write(s.replace(old, new))
            subprocess.run(cc + ["-w", "-Isrc/mem", "-Isrc/gpuc", "-c", m, "-o", o], check=True)
        finally: os.remove(m)
        subprocess.run(["ar", "r", f"{out}/core.a", o], check=True, stderr=subprocess.DEVNULL)
        subprocess.run(cc + ["-Isrc/exec", "-Isrc/tex", "-Isrc/mem", "tests/unit/test_type_view_gpu.m", f"{out}/core.a"] + shlex.split(sys.argv[4]) + ["-lpthread", "-o", exe], check=True)
        os.remove(o); os.remove(f"{out}/core.a")
        assert digest(exe) not in sums, (what, "is the same program as another one")
        sums.add(digest(exe))
        print("built", what, flush=True)
    else:
        r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
        lines = [l for l in r.stderr.splitlines() if l.startswith("FAIL")]
        ok = r.returncode == 1 and any(says in l for l in lines)
        bad += not ok
        print(("found  " if ok else "MISSED ") + f"{what} ({r.returncode}, {len(lines)} lines) " + (lines[0][:160] if lines else ""), flush=True)
sys.exit(bad != 0)
