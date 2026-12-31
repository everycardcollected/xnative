#!/usr/bin/env python3
"""Plants one fault at a time in a copy of exec.c; test_batch_dry_wake.c must fail for each: batch_dry_wake_faults.py <build dir> <C files>. CC: the compiler with its flags."""
import os, pathlib, shlex, subprocess, sys

FAULTS = [
    ("the sleep is not marked", "e->sleeping = 1; e->asleep_dry = 1;", "e->sleeping = 1;"),
    ("the mark outlives the sleep", "  e->asleep_dry = 0;\n", ""),
    ("the held time is lost", "e->dry_ns[c] += ns;", ""),
    ("main and compute are added up", "if (c < 2u && ns > both) both = ns;", "if (c < 2u) both += ns;"),
    ("the copy queue counts as main or compute", "if (c < 2u && ns > both) both = ns;", "if (ns > both) both = ns;"),
    ("all frames in one", "if (!e->dry_frames || f->f3d != f3d)", "if (!e->dry_frames)"),
    ("every sleep is a frame", "if (!e->dry_frames || f->f3d != f3d)", "if (1)"),
    ("the waits of the lists are not added up", "e->dry_cur_puts[c] * now - e->dry_cur_put_ns[c]", "ns"),
    ("the longest wait is a sum", "if (ns > f->max_ns[c]) f->max_ns[c] = ns;", "f->max_ns[c] += ns;"),
    ("the last sleep's lists count again", " e->dry_cur_puts[c] = 0;", ""),
    ("two columns are swapped", "US(f[i].max_ns[c]), US(f[i].held_ns[c])", "US(f[i].held_ns[c]), US(f[i].max_ns[c])"),
    ("every other line is left out", "at += DRY_LINE", "at += 2u * DRY_LINE"),
]
out = pathlib.Path(sys.argv[1]).resolve()
text = pathlib.Path("src/exec/exec.c").read_text()
bad, exe, missed = out / "batch_dry_wake_fault.c", out / "batch_dry_wake_fault", 0
for name, old, new in FAULTS:
    if text.count(old) != 1:
        sys.exit(f"fault '{name}' does not apply")
    bad.write_text(text.replace(old, new))
    subprocess.run([*shlex.split(os.environ["CC"]), "-I.", f'-DEXEC_C="{bad}"', "tests/unit/test_batch_dry_wake.c", *sys.argv[2:], "-lpthread", "-o", str(exe)], check=True)
    try:
        caught = subprocess.run([str(exe)], capture_output=True, timeout=120).returncode != 0
    except subprocess.TimeoutExpired:
        caught = True
    print(("caught  " if caught else "MISSED  ") + name)
    missed += not caught
sys.exit(1 if missed else print(f"PASS all {len(FAULTS)} planted faults caught"))
