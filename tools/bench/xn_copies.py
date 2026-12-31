#!/usr/bin/env python3
"""Are changed copies of compiled shaders safe to run?   xn_copies.py FOLDER [--originals DIR]      exit 0: all of them.

A copy (<first 16 digits of the SHA-256 of the original library>[.<lanes>].metallib) is refused when some lanes of a group may skip a group barrier in it that they can't skip in its original:
that hangs the GPU. The rule is the script RULE. Refused too: no original found (nothing to compare with), a library that can't be read.
Not covered: loops that never end, reads outside of buffers, wrong pictures. Answers are kept in runs/ask/checked.json by content, so a copy is looked at once. No GPU.
"""
import concurrent.futures as cf, hashlib, json, os, re, subprocess, sys, tempfile
from pathlib import Path
sys.dont_write_bytecode = True; sys.path.insert(0, str(Path(__file__).resolve().parent))
import xn_bench as B
RULE = B.ROOT / "runs/research/one-shader/hang/divergent.py"; LIBS = B.ROOT / "runs/research/one-shader/libs"; KEPT = Path(os.environ.get("XN_ASK_DIR") or B.ROOT / "runs/ask") / "checked.json"
ENV = {**os.environ, "DEVELOPER_DIR": "/Applications/Xcode-27.1.0.app/Contents/Developer"}


def skipped(path):
    """Barriers that only some lanes of a group may reach, as the rule counts them; None: it can't say."""
    with tempfile.TemporaryDirectory() as d:
        t = subprocess.run(["nice", "-n", "15", "xcrun", "metal-objdump", "--disassemble", str(path)], capture_output=True, text=True, errors="replace", env=ENV).stdout
        if "\ndefine" not in t: return None
        if "@air.wg.barrier" not in t: return 0
        f = Path(d) / "x.ll"; f.write_text(t)
        r = subprocess.run([sys.executable, "-B", str(RULE), str(f)], capture_output=True, text=True).stdout; m = re.search(r"reached only by some lanes (\d+)", r)
        return None if not m or "roles not found" in r else int(m[1])


def originals(folder):
    out = {}
    for p in Path(folder).iterdir():
        if p.name.endswith(".metallib"): out.setdefault(p.name[:16], p)
    return out


def check(folder, libs=LIBS, count=skipped, kept=KEPT, jobs=2):
    """[(file name, why it must not run)]"""
    try: K = json.loads(kept.read_text())
    except (OSError, ValueError): K = {}
    tag = hashlib.sha256(RULE.read_bytes()).hexdigest()[:8] if RULE.exists() else "none"; O = originals(libs) if Path(libs).exists() else {}
    sha = lambda p: hashlib.sha256(p.read_bytes()).hexdigest(); bad = []; files = sorted(p for p in Path(folder).iterdir() if p.name.endswith(".metallib"))
    def one(p):
        o = O.get(p.name[:16])
        if not o: return p.name, None, "no original found to compare it with"
        so = sha(o)
        if so[:16] != p.name[:16]: return p.name, None, "the file found as its original is another library"
        k = f"{tag}:{sha(p)[:24]}:{so[:16]}"
        if k not in K:
            a, b = count(o), count(p); K[k] = "can't be read" if a is None or b is None else f"{b} group barriers that some lanes may skip, its original has {a}" if b > a else ""
        return p.name, k, K[k]
    with cf.ThreadPoolExecutor(jobs) as ex: bad = [(n, w) for n, _, w in ex.map(one, files) if w]
    kept.parent.mkdir(parents=True, exist_ok=True); t = kept.with_name(f".checked.{os.getpid()}"); t.write_text(json.dumps(K)); os.replace(t, kept)
    return bad, len(files)


if __name__ == "__main__":
    if len(sys.argv) not in (2, 4): sys.exit(__doc__)
    bad, n = check(sys.argv[1], *([Path(sys.argv[3])] if len(sys.argv) == 4 else []))
    for f, w in bad: print("MUST NOT RUN", f, w)
    print(f"{n} copies, {len(bad)} refused"); sys.exit(1 if bad or not n else 0)
