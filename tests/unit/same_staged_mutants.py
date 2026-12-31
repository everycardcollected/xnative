#!/usr/bin/env python3
"""Plants faults in xn_same_staged.h, and in the time a row that goes along is staged for; test_own_row must find each in the case made for it.

  same_staged_mutants.py <work folder> <compile and link command, with {inc} and {out}>
"""
import hashlib, subprocess, sys
from pathlib import Path

SRC = Path(__file__).resolve().parents[2] / "src/exec/xn_same_staged.h"
def gone(why): return next(l for l in SRC.read_text().splitlines(True) if f"return XN_SAME_{why};" in l)
M = [  # name, text, what it becomes, flags, the cases that have to fail
    ("any_texture", gone("TEXTURE"), "", "", ["same-not", "same-rule"]),
    ("made_anew", gone("CHANGED"), "  (void)changed;\n", "", ["same-rule"]),
    ("any_channels", gone("VIEW"), "  (void)levels;\n", "", ["same-channels", "same-rule"]),
    ("coarser", gone("LEVELS"), "", "", ["same-coarser", "same-rule"]),
    ("whole", gone("WHOLE"), "", "", ["same-whole", "same-rule"]),
    ("any_time", gone("TIME"), "  (void)o_at; (void)n_at;\n", "", ["same-rule"]),
    ("staged_now", None, None, "-DPLANT_NOW", ["same-texture"]),
    ("never", "  return XN_SAME_GO;\n", "  return XN_SAME_LEVELS;\n", "", ["same-texture", "same-rule"]),
]
work, cmd = Path(sys.argv[1]), sys.argv[2]
work.mkdir(parents=True, exist_ok=True)
text, bad, sums = SRC.read_text(), 0, set()
for name, old, new, flags, cases in [("no_fault", None, None, "", [])] + M:
    if old is not None and text.count(old) != 1:
        print(f"{name}: its text is there {text.count(old)} times"); bad += 1; continue
    (work / "xn_same_staged.h").write_text(text if old is None else text.replace(old, new))
    out = work / "fault"                               # one name for all, so that equal programs have equal checksums
    out.unlink(missing_ok=True)
    c = subprocess.run(cmd.replace("{inc}", f"{flags} -I{work}").replace("{out}", str(out)), shell=True, capture_output=True, text=True)
    if c.returncode:
        print(f"{name}: does not compile\n{c.stderr[-1500:]}"); bad += 1; continue
    s = hashlib.sha256(out.read_bytes()).hexdigest()
    if s in sums:
        print(f"{name}: the same program as another"); bad += 1; continue
    sums.add(s)
    runs = [subprocess.run([str(out), *c], capture_output=True, text=True, timeout=300) for c in ([[c] for c in cases] or [[]])]   # its cases, each a process of its own anyway
    said, codes = "".join(r.stdout for r in runs).splitlines(), {r.returncode for r in runs}
    wrong = sorted({l.split(",")[0] for l in said if l.endswith(": WRONG")})
    ok = codes == {0} if not cases else codes == {1} and set(cases) <= set(wrong)
    told = [l for l in said if l.startswith("FAIL " + (cases[0] if cases else ""))][:2]
    print(f"{name}: {'right' if ok and not cases else 'found' if ok else 'NOT AS WANTED'}, exit {codes}, wrong: {' '.join(wrong) or 'none'}" + "".join("\n    " + l for l in told), flush=True)
    bad += not ok
print(f"same_staged_mutants: {len(M)} faults, {bad} not as wanted")
sys.exit(bad != 0)
