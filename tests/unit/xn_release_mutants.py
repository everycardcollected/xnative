#!/usr/bin/env python3
"""Plants faults in src/mem/xn_release.h and looks whether test_xn_release finds each.

  xn_release_mutants.py <work folder> <compiler command...>
"""
import hashlib, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
M = [  # name, text, what it becomes
    ("none", "", ""),
    ("objects_not_counted", "r->s.waiting += n;", ""),
    ("bytes_never_taken_off", "r->s.waiting_bytes -= b->bytes;", ""),
    ("age_of_the_newest", "xnReleaseNow() - r->head->at", "xnReleaseNow() - r->last->at"),
    ("most_is_the_last", "if (r->s.waiting_bytes > r->s.most_bytes) r->s.most_bytes = r->s.waiting_bytes;", "r->s.most_bytes = bytes;"),
    ("let_go_twice", "r->let_go(b->what);", "r->let_go(b->what); if (b->n == 2) r->let_go(b->what);"),
    ("does_not_wait", "dispatch_sync_f(r->q, NULL, xnReleaseNothing);", "(void)r; (void)xnReleaseNothing;"),
]

def main():
    work, cc = Path(sys.argv[1]), sys.argv[2:]
    work.mkdir(parents=True, exist_ok=True)
    text, bad, sums = (ROOT / "src/mem/xn_release.h").read_text(), 0, set()
    for name, old, new in M:
        if old and text.count(old) != 1:
            print(f"{name}: the text to change is there {text.count(old)} times"); bad += 1; continue
        d = work / name
        d.mkdir(exist_ok=True)
        (d / "xn_release.h").write_text(text.replace(old, new) if old else text)
        subprocess.run([*cc, f"-I{d}", f"-I{ROOT / 'src/mem'}", str(ROOT / "tests/unit/test_xn_release.c"), "-o", str(d / "test")], check=True)
        sums.add(hashlib.sha1((d / "test").read_bytes()).hexdigest())
        try: r = subprocess.run([str(d / "test")], capture_output=True, text=True, timeout=60); rc, said = r.returncode, r.stdout.strip()
        except subprocess.TimeoutExpired: rc, said = 124, "hangs"
        right = (rc == 0) == (name == "none")
        bad += not right
        print(f"{name}: {'right' if right else 'WRONG'}, exit {rc}, {said}")
    if len(sums) != len(M): print("two of the programs are the same, or one is missing"); bad += 1
    print(f"xn_release_mutants: {len(M) - 1} faults planted, {bad} wrong")
    return bad != 0

sys.exit(main())
