#!/usr/bin/env python3
"""learn_stated.py BUILD HASH8 .. [--from=REC,REC] [--into=FORM_FACTS.tsv]: a row for src/gpuc/compile/stated.h and a line for src/gfx/form_facts.tsv, for one ray shader each, from the recorded steps in runs/raytape:
what the descriptions of its buffers were in EVERY recorded dispatch. The places come from the translator itself (XNATIVE_STATED_LIST=1: each buffer instruction with the place its description comes from).
The program compares the line with what is bound before each dispatch, so a wrong line costs time, never a value. A place that a recording doesn't hold is judged by the others and named; one that isn't recorded
anywhere, or differs between dispatches, is left out. --into: puts the line into that file; a line the shader has there already (for a copy from a folder) keeps all it says and gets the rest, since both forms ask one line."""
import collections, glob, os, re, struct, subprocess, sys, tempfile
from pathlib import Path
R = Path(subprocess.check_output(["git", "-C", str(Path(__file__).resolve().parent), "rev-parse", "--path-format=absolute", "--git-common-dir"], text=True).strip()).parent; arg = [a for a in sys.argv[1:] if not a.startswith("--")]; build, want = arg[0], arg[1:]
only = next((a[7:].split(",") for a in sys.argv if a.startswith("--from=")), None); into = next((a[7:] for a in sys.argv if a.startswith("--into=")), None)


class Tape:
    def __init__(s, d):
        s.name, s.f, s.runs, s.c, s.m = d.name, os.open(d / "pool.bin", os.O_RDONLY), [], [], {}
        for l in open(d / "index.txt"):
            w = l.split()
            if not w: continue
            if w[0] == "C" and int(w[3]) >= 0: s.c.append((int(w[1], 16), int(w[2]), int(w[3])))
            elif w[0] == "M" and int(w[2]) >= 0: s.m[int(w[1], 16)] = int(w[2])
            elif w[0] == "D": s.runs.append((w[2], int(w[4], 16)))

    def rd(s, a, n):
        for b, k, o in s.c:
            if b <= a and a + n <= b + k: return os.pread(s.f, n, o + a - b)
        p = a & ~0xffff
        if p in s.m and a + n <= p + 0x10000: return os.pread(s.f, n, s.m[p] + a - p)


def access(guest):   # the buffer instructions of the shader: place -> Counter of (name, offset, how)
    code = Path(glob.glob(str(R / f"runs/ideas/shader/blobs/{guest}*.c.bin"))[0]); b = code.read_bytes()
    with tempfile.TemporaryDirectory() as x:
        open(x + "/r", "wb").write(struct.pack("4I", 0x31514C58, 0, 240, len(b)) + struct.pack("I", 0x06401809) + bytes(236) + b)
        e = {k: v for k, v in os.environ.items() if not k.startswith("XNATIVE_")}
        p = subprocess.run([build + "/xnative_run", "--compile-stage", x + "/r", x + "/s"], capture_output=True, text=True, stdin=subprocess.DEVNULL, env={**e, "XNATIVE_CONSOLE_MODE": "seriesx", "XNATIVE_HW_RT": "only", "XNATIVE_STATED_LIST": "1"})
    out, lost, words, h = collections.defaultdict(collections.Counter), collections.Counter(), 0, 0
    for m in re.finditer(r"^\[STATED\] ([0-9a-f]{16}) (\d+) (\S+) (?:t(\d+)\+(\d+)|-) at (\d+) idxen (\d) offen (\d) soff (\d) glc (\d) dlc (\d)", p.stderr, re.M):
        h, words = int(m[1], 16), int(m[2]); how = (m[3].split("_", 1)[1], int(m[6]), "".join(n for n, v in zip("iosgd", m.groups()[6:11]) if v == "1"))
        if m[4] is None: lost[how] += 1
        else: out[int(m[4]), int(m[5])][how] += 1
    return code.name[:16], out, lost, words, h, p.stderr[-200:]


def rows(d):   # why xnFormHolds would not call it plain, or ""
    st, base = d[1] >> 16 & 0x3fff, d[0] | (d[1] & 0xffff) << 32; end = base + st * d[2]; two = st & -st
    return ("rows mixed, lane added or range rule 2, 3" if d[1] >> 30 or d[3] & 0x20800000 else "no rows" if not st else "not aligned" if base & min(two, 4) - 1 else
            "band" if not 512 <= base >> 30 < 1020 or end > base and base >> 30 != end - 1 >> 30 else "")


def merge(old, new):   # one line that says what both say; a stop where they contradict each other
    parts = [w.partition(":")[::2] for w in old.split()[1:]]; out = {k: v.split(",") if v else [] for k, v in parts}
    for k, _, v in (w.partition(":") for w in new.split()[1:]):
        have = out.setdefault(k, [])
        for x in v.split(","):
            same = [y for y in have if y.split("=")[0] == x.split("=")[0]]
            if same and same != [x]: raise SystemExit(f"{old[:16]} {k}: the line says {same[0]}, the recordings {x}")
            if not same: have.insert(0 if x.startswith("fmt") else len([y for y in have if y.startswith("fmt") or set(y) <= set("xyzw")]) if x.startswith("stride") or set(x) <= set("xyzw") else len([y for y in have if y not in ("write", "apart", "read")]), x)
    return " ".join([old.split()[0]] + [k + (":" + ",".join(v) if v else "") for k, v in out.items()])


FMT = {1: (5,), 2: (11,), 4: (20, 21, 22), 8: (62,)}; SAY = {1: "fmt=5,x", 2: "fmt=11,x", 4: "fmt=20|21|22,x", 8: "fmt=62,xy"}
tapes = [Tape(d) for d in sorted((R / "runs/raytape").iterdir()) if (d / "index.txt").exists() and (d / "pool.bin").exists() and (not only or d.name in only)]
for g in want:
    guest, places, lost, words, h, err = access(g)
    if not words: print(f"# {g}: no list ({err})"); continue
    runs = [(t, env) for t in tapes for x, env in t.runs if x == guest]; seen = collections.defaultdict(collections.Counter); gone = collections.defaultdict(set); base = {}; n = 0
    for t, env in runs:
        e = t.rd(env, 96); u = e and t.rd(struct.unpack_from("<Q", e)[0], 64)
        if not u: print(f"#   {t.name}: user words not recorded"); continue
        u, hi = struct.unpack("<16I", u), struct.unpack_from("<I", e, 48)[0]; n += 1
        for pl in places:
            d = t.rd((u[pl[0]] + pl[1]) & 0xffffffff | hi << 32, 16)
            if d is None: gone[pl].add(t.name)
            else: d = struct.unpack("<4I", d); seen[pl][d[1] >> 16 & 0x3fff, d[3] >> 12 & 127, d[3] & 0xfff, rows(d)] += 1; base[pl, t.name] = (d[0] | (d[1] & 0xffff) << 32, (d[1] >> 16 & 0x3fff) * d[2])
    row, line, note = [], [], []
    for pl in sorted(places, key=lambda p: -sum(places[p].values())):
        a = places[pl]; what = ", ".join(f"{k[0]}+{k[1]}/{k[2]} x{v}" for k, v in a.most_common(6)); s = seen[pl]; why = ""
        writes = any("store" in k[0] or "atomic" in k[0] for k in a); typed = {k[0] for k in a if "format" in k[0]}
        if not s: why = "not in any recording"
        elif len({(k[0],) + ((k[1], k[2] & (63 if any(x.endswith("xy") for x in typed) else 7)) if typed else ()) for k in s}) > 1: why = f"differs between dispatches {dict(s)}"
        elif any(k[3] for k in s): why = next(k[3] for k in s if k[3])
        st, fm, ch, _ = next(iter(s)) if s else (0, 0, 0, ""); size = next((b for b, f in FMT.items() if fm in f), 0)
        if not why and typed: why = f"format {fm} stride {st} channels {ch:03x}" if not size or st != size or ch & (63 if size == 8 else 7) != (0o54 if size == 8 else 4) else "read as words and as a format" if len(typed) != len({k[0] for k in a}) else ""
        if not why and not typed and st & 3: why = f"stride {st}"
        if not why and all("i" not in k[2] or "o" in k[2] or "s" in k[2] or not k[2] or not typed and "atomic" not in k[0] and "load_dword" not in k[0] for k in a): why = "no access the short text has"
        note.append(f"#   t{pl[0]}+{pl[1]}: {what} | {'NO: ' + why if why else 'yes'}{', stride %d' % st if s else ''}{', not recorded in ' + str(len(gone[pl])) if gone[pl] else ''}")
        if not why:
            row.append((pl[0], size if typed else 0, pl[1], 0 if typed else st)); line.append(f"t{pl[0]}+{pl[1]}:" + (SAY[size] + "," if typed else "") + f"stride={st},plain" + (",write" if writes else ""))
    print(f"# {guest}: {n} of {len(runs)} dispatches in {', '.join(sorted({t.name for t, _ in runs}))}; {sum(sum(a.values()) for a in places.values())} buffer instructions with a known place, {sum(lost.values())} without: {dict(lost.most_common(4))}")
    print("\n".join(note)); print(f"  {{0x{guest}ull, 0x{h:x}ull, {words}u, {len(row)}u, {{" + ", ".join("{%d, %d, %d, %d}" % (a, b, c, d) for a, b, c, d in row) + "}},"); new = guest + " " + " ".join(line); print(new)
    if into and line:
        all_ = open(into).read().split("\n"); at = [i for i, l in enumerate(all_) if l.startswith(guest + " ")]
        if at: all_[at[0]] = merge(all_[at[0]], new)
        else: all_[-1:] = [f"# {guest[:8]}: stated formats and rows, learned from {n} recorded dispatches (tools/shaders/learn_stated.py).", new, ""]
        open(into, "w").write("\n".join(all_))
