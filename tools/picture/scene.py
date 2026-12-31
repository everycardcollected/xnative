#!/usr/bin/env python3
"""scene.py OUT.txt [BASE.txt]: the scene of the picture check: each road of the version's own check game once (a jump and a drive with traffic), while the flash watch looks at every picture.
WAIT_CHECK runs beside it: on one road with its planted fault (4: the last draw of a step is missing, and shown), which both watches must notice or the check says nothing, and on all of them for real (3)."""
import re, subprocess, sys
from pathlib import Path
ROOT = Path(subprocess.check_output(["git", "-C", str(Path(__file__).resolve().parent), "rev-parse", "--path-format=absolute", "--git-common-dir"], text=True).strip()).parent; base = Path(sys.argv[2]) if len(sys.argv) > 2 else ROOT / "runs/winmac-gap/roads68.txt"
L = [l for l in base.read_text().splitlines() if not l.startswith("#") or l.startswith("# save ")]; at = L.index("label timed"); head = L[:at + 1]; road = {}; k = at + 1
while k < len(L):                                      # stretches: from a "scene clock" to its drive's end
    if L[k].startswith("scene clock"):
        e = next((i for i in range(k, len(L)) if re.match(r"label .*\.drive-end$", L[i])), None)
        if e is None: break
        name = next(l for l in L[k:e] if l.startswith("label ")).split()[1].split(".")[0]
        if name != "warm": road.setdefault(name, [l for l in L[k:e] if not re.match(r"label |set DUMP_NEXT", l)])
        k = e
    k += 1
if len(road) < 3: sys.exit(f"{base}: only {len(road)} roads found")
names = list(road); O = ["# made by tools/picture/scene.py from " + base.name] + head + ["set FLASH_WATCH 6", "set DARK_WATCH 80"]
for i, (n, w) in enumerate([(names[1], 4)] + [(n, 3) for n in names]):
    j = len(road[n]); r = road[n]; d = max(x for x in range(j) if r[x].startswith("scene clock")) if sum(l.startswith("scene clock") for l in r) > 1 else j // 2
    O += [f"set WAIT_CHECK {w}", f"label {n}.{i}.w{w}.jump", *r[:d], f"label {n}.{i}.w{w}.jump-end", f"label {n}.{i}.w{w}.drive", *r[d:], f"label {n}.{i}.w{w}.drive-end", "scene native 3e86ec0", "wait 30"]
O += ["set WAIT_CHECK 0", "wait 5", "label done", "quit"]
Path(sys.argv[1]).write_text("\n".join(O) + "\n"); print(len(names), "roads:", " ".join(names))
