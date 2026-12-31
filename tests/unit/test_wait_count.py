#!/usr/bin/env python3
# test_wait_count.py BUILD COMPILE: plants a fault in a copy of exec.c, one at a time; test_wait_count must see each.
import subprocess, sys
build, compile_ = sys.argv[1], sys.argv[2]
FAULTS = [
    ("a level that a shader sees counts as hidden", "if (ev->for_readers == 1) memcpy", "if (ev->for_readers) memcpy"),
    ("an upload that joins says nothing", "    wait_joins(e, b, &mreq);\n", ""),
    ("a texture in use asks for nothing", "else hwsync_set(&req, h__ - 1u, t__); \\", "else if (req.ev[h__ - 1u] < t__) req.ev[h__ - 1u] = t__; \\"),
]
text = open("src/exec/exec.c").read()
for n, (name, old, new) in enumerate(FAULTS, 1):
    if text.count(old) != 1:
        sys.exit(f"fault {n} ({name}): its place is in exec.c {text.count(old)} times")
    src, exe = f"{build}/wait_count_{n}.c", f"{build}/test_wait_count_{n}"
    open(src, "w").write(text.replace(old, new))
    subprocess.run(f"{compile_} {src} -o {exe}", shell=True, check=True)
    r = subprocess.run([exe], capture_output=True, text=True)
    said = r.stderr.strip().splitlines()
    if r.returncode != 1 or not any(x.startswith("test_wait_count:") for x in said):
        sys.exit(f"fault {n} ({name}) not found: rc {r.returncode} {said[-1:]}")
    print(f"fault {n} ({name}): {' / '.join(said[-2:])}")
