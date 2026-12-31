#!/usr/bin/env python3
"""learn_text_facts.py BUILD OUT.tsv [HASH8 ..] [--from REC,REC] [--join]: lines for src/gfx/text_facts.tsv, learned from the recorded steps in runs/raytape: what held in EVERY recorded run of a compute shader that
plays as our own Metal text with a slot table. BUILD needs build/tool_text_facts. The program compares a line with what is bound before each dispatch, so a wrong line costs time, never a value.
A line states only what the text can use: least sizes of constant buffers (never more than the code reads), kinds of pictures, pictures and samplers that are there, buffers that are arrays of rows,
and typed buffers of plain dwords. --join: for the joined form of the shaders (SHADER_FORM_JOIN), whose plan numbers its slots anew; the recordings hold the table of the plain form, so each slot is looked up by its place in the game's tables. A recording made before the program kept the slot table counts too: the table is made from the game's own ones, as the program would (--check: compares that with the recorded tables). Beside OUT.tsv comes OUT.tsv.txt: runs, recordings and what was not stated, and why."""
import os, re, struct, subprocess, sys, tempfile
from pathlib import Path
R = Path(subprocess.check_output(["git", "-C", str(Path(__file__).resolve().parent), "rev-parse", "--path-format=absolute", "--git-common-dir"], text=True).strip()).parent; arg = [a for a in sys.argv[1:] if not a.startswith("--")]; build, out, want = arg[0], arg[1], arg[2:]
only = [a.split("=", 1)[1].split(",") for a in sys.argv if a.startswith("--from=")]
NULL, LINEAR = 2, 16   # NATIVE_SLOT_F_* (src/gpuc/v2/access2.h)
CB, VIEW, SAMP, BUF = 1, 2, 3, 4


class Tape:
    def __init__(s, d):
        s.d, s.f = d, os.open(d / "pool.bin", os.O_RDONLY); s.runs, s.c, s.m = [], [], {}
        for l in open(d / "index.txt"):
            w = l.split()
            if not w: continue
            if w[0] == "C" and int(w[3]) >= 0: s.c.append((int(w[1], 16), int(w[2]), int(w[3])))
            elif w[0] == "M" and int(w[2]) >= 0: s.m[int(w[1], 16)] = int(w[2])   # a page of 64 KB of the game's memory
            elif w[0] == "D": s.runs.append((w[2], int(w[4], 16), *((int(w[w.index("slots") + 1], 16), int(w[w.index("slots") + 2])) if "slots" in w else (0, 0))))

    def rd(s, a, n):   # the bytes at address a, None if the recording doesn't hold all of them
        for b, k, o in s.c:
            if b <= a and a + n <= b + k: return os.pread(s.f, n, o + a - b)
        p = a & ~0xffff
        if p in s.m and a + n <= p + 0x10000: return os.pread(s.f, n, s.m[p] + a - p)


def plain(w, half=False):   # v2PlainDwords(w, half) of access2.h
    if not any(w): return 4
    f, sel, st = w[3] >> 12 & 127, w[3] & 0xfff, w[1] >> 16 & 0x3fff; n = 1 if 20 <= f <= 22 else 2 if 62 <= f <= 64 else 3 if 72 <= f <= 74 else 4 if 75 <= f <= 77 else 0
    if half: n = 4 if f == 71 else 0
    same = 0
    while same < 4 and sel >> 3 * same & 7 == 4 + same: same += 1
    if w[1] >> 31 or w[3] & 0x800000 or (w[3] >> 28 & 3) > 1 or w[0] & 3 or st & 3 or not st or not one_window(w): return 0
    return 0 if st < (8 if half else 4 * n) else min(n, same)


def one_window(w):
    va, st = w[0] | (w[1] & 0xffff) << 32, w[1] >> 16 & 0x3fff; m = va & 0xffffffffff; sz = st * w[2] if st else w[2]
    return va >> 40 & 255 != 0xc5 and 512 <= m >> 30 < 1020 and sz and (m + sz + 63) >> 30 == m >> 30


def row_bytes(w):   # nbDecodeSlot, V2_ROW_KEY
    st = w[1] >> 16 & 0x3fff; sz = st * w[2] if st else w[2]; lin = not w[1] >> 31 and not w[3] & 0x800000 and w[2]
    return st if (w[3] >> 28 & 3) <= 1 and lin and not w[0] & 3 and not st & 3 and one_window(w) and sz <= 0x7fffff00 else 0


def view_class(word1):   # v2VclsHost, src/exec/exec_native_bind.c
    f = word1 >> 20 & 0x1ff; b = 0x5041010008140820 >> f - 1 & 3 if 0 <= f - 1 < 63 else 0x92 >> min(f - 69, 7) & 3 if 0 <= f - 69 < 8 else 0
    return b >> 1 | (b & 1) << 1


def made(t, e, u, slots):
    """the slot table as the program would have made it (nbDecodeSlot), from the game's own tables: for a recording that lacks it. None for a slot whose description isn't recorded"""
    q = struct.unpack("<12Q", e); hi = q[6] & 0xffffffff; out = []
    for i, c, uw, fb in slots:
        d = u and t.rd((u[uw] + fb) & 0xffffffff | hi << 32, 32 if c == VIEW else 16); s = None
        if d:
            w = struct.unpack(f"<{len(d) // 4}I", d)
            if c == CB: n = (w[1] >> 16 & 0x3fff or 1) * w[2] >> 2; s = (0, 0, min(n, 0x40000004), 0, 1 | (4 if n else NULL), 0)
            elif c == BUF: s = (0, 0, 0, 0, 1 | (12 if any(w) else NULL) | LINEAR * bool(row_bytes(w) or not w[1] >> 16 and w[2] and w[3] >> 28 & 3 == 3 and not w[3] & 0x800000), 0)
            else:
                ours = w[0] == 0x54230001 and w[6] == ~w[4] & 0xffffffff if c == VIEW else w[1] == ~w[0] & 0xffffffff and w[0] >> 24 == 0x5e and not w[2]; row = (w[4] if c == VIEW else w[0]) & 0xffffff
                r = t.rd(q[2 if c == VIEW else 3] + 32 * row, 32); s = (0, 0, 0, 0, 1 | NULL, 0)
                if ours and row and r is None: s = None
                elif ours and row and c == VIEW:
                    a, b, w1, w3, lv, gen = struct.unpack("<QQ4I", r)
                    if gen == w[5]: s = (a, b, w1, w3, 1 | (NULL if not a and not b else 0) | view_class(w1) << 12, row)
                elif ours and row: a, b, *g = struct.unpack("<QQ4I", r); s = (a, b, 0, 0, 1 | (NULL if not a and not b else 0), row)
        out.append(s)
    return out


tapes = [Tape(d) for d in sorted((R / "runs/raytape").iterdir()) if (d / "index.txt").exists() and (d / "pool.bin").exists() and not (d.parent / (d.name + "-full") / "pool.bin").exists() and (not only or d.name in only[0])]
WHY, JOIN, CHECK = '--why' in sys.argv, '--join' in sys.argv, '--check' in sys.argv; runs = {}
for t in tapes:
    for g, env, at, n in t.runs:
        if not want or g[:8] in want: runs.setdefault(g, []).append((t, env, at, n))
runs = {g: r for g, r in runs.items() if any(x[3] for x in r)}   # it plays with a slot table somewhere; the recordings without one count too
lines, notes = [], []
for g in sorted(runs):
    blob = R / f"runs/ideas/shader/blobs/{g}.c.bin"
    if not blob.exists(): notes.append(f"{g}: no code in the blobs"); continue
    tool = lambda **e: (lambda x: subprocess.run([build + "/tool_text_facts", str(blob), x.name], capture_output=True, text=True, env={**os.environ, **e}).stdout)(tempfile.TemporaryDirectory())
    p = tool(TEXT_JOIN="1") if JOIN else tool()
    m = re.search(r"^plan ([0-9a-f]+), (\d+) slots", p, re.M)
    if not m: notes.append(f"{g}: no text ({p.strip()[:80]})"); continue
    slots = [tuple(map(int, s)) for s in re.findall(r"^slot (\d+) class (\d+) user (\d+) byte (\d+)", p, re.M)]; ask = {(a, b, c): d for a, b, c, d in (tuple(map(int, s)) for s in re.findall(r"^ask (\d+) (\d+) (\d+) (\d+)", p, re.M))}; need = {a: d for (a, b, c), d in ask.items() if a < 256}
    count, where = int(m[2]), list(range(int(m[2])))
    if JOIN:
        was = {(b, c, d): a for a, b, c, d in (tuple(map(int, s)) for s in re.findall(r"^slot (\d+) class (\d+) user (\d+) byte (\d+)", tool(), re.M))}; count = len(was)
        if any(k[1:] not in was for k in slots): notes.append(f"{g}: a slot the plain form doesn't have"); continue
        where = [was[k[1:]] for k in slots]
    raw = [(b, c) for a, b, c in ask if a == 0xfffe]
    full = 2 ** 256 - 1; mask = dict(null=full, nonnull=full, flt=full, uint=full, sint=full, linear=full); size = {}; seen = 0; bad = []; recs = set(); gone = set()
    def least(k, v): size[k] = min(size.get(k, 1 << 40), v)
    for t, env, at, n in runs[g]:
        b = n and t.rd(at, 32 * n); e = t.rd(env, 96); u = e and t.rd(struct.unpack_from("<Q", e)[0], 64); u = u and struct.unpack("<16I", u)
        if n and n != count or e is None or u is None: bad.append(f"{t.d.name}: {'other number of slots' if n and n != count else 'user words not in the recording'}"); continue
        mine = made(t, e, u, slots); s = [struct.unpack_from("<QQ4I", b, 32 * i) for i in where] if b else mine
        if CHECK and b:   # the reconstruction against what the game had
            for (i, c, uw, fb), x, y in zip(slots, s, mine):
                see = lambda z: (z[4] & NULL, z[2] if c == CB else 0, z[4] >> 12 & 3 if c == VIEW and not z[4] & NULL else 0, (bool(z[0]), bool(z[1])) if c in (VIEW, SAMP) else 0, z[4] & LINEAR if c == BUF else 0)
                if y and see(x) != see(y): print(f"CHECK {g[:8]} {t.d.name} slot {i} class {c}: the game {see(x)}, made here {see(y)}")
            print(f"CHECK {g[:8]} {t.d.name}: {sum(y is not None for y in mine)} of {len(mine)} slots compared")
        if b and not any(q[4] & 1 for q in s): bad.append(f"{t.d.name}: empty table"); continue
        lack = [k[0] for k, q in zip(slots, s) if q is None]
        if 2 * len(lack) > len(slots): bad.append(f"{t.d.name}: most descriptions not in the recording"); continue
        h = struct.unpack_from("<I", e, 48)[0]; seen += 1; recs.add(t.d.name); o = dict.fromkeys(mask, 0); gone |= {f"slot {i} in {t.d.name}" for i in lack}
        for i in lack:   # not known here: the other runs decide
            for k in mask: o[k] |= 1 << i
        def desc(word, byte): return u and (lambda d: d and struct.unpack("<4I", d))(t.rd((u[word] + byte) & 0xffffffff | h << 32, 16))
        for i, c, uw, fb in slots:
            if s[i] is None: continue
            read, write, length, stride, fl, gen = s[i]; bit = 1 << i
            if c == CB: o["null" if not length else "nonnull"] |= bit; least((i, 0xffff, 0), min(length * 4, 0x3fffff00))
            elif c == VIEW:
                if fl & NULL: o["null"] |= bit
                if read: o["nonnull"] |= bit
                if not fl & NULL: o[("flt", "uint", "sint", "none")[fl >> 12 & 3]] |= bit
            elif c == SAMP: o["null"] |= bit * (not read and not write); o["nonnull"] |= bit * bool(read and write)
            elif c == BUF:
                o["null" if fl & NULL else "nonnull"] |= bit; o["linear"] |= bit * bool(fl & LINEAR); d = desc(uw, fb); least((0x4000 | i, 0xffff, 0), row_bytes(d)) if d else gone.add(f"slot {i} in {t.d.name}")
        if WHY: [print(g[:8], t.d.name, 'user', uw, 'byte', fb, d and ' '.join('%08x' % v for v in d), 'plain', d and plain(d), 'row', d and row_bytes(d)) for uw, fb in [(b, c) for b, c in raw] + [(uw, fb) for i, c, uw, fb in slots if c == BUF] for d in [desc(uw, fb & ~3)]]
        for uw, fb in raw: d = desc(uw, fb & ~3); least((0xfffe, uw, fb), plain(d, fb & 1)) if d else gone.add(f"user {uw} byte {fb & ~3} in {t.d.name}")
        for k in mask: mask[k] &= o[k]
    known = {i for i, *_ in slots} - {i for i, *_ in slots if sum(x.startswith(f'slot {i} in ') for x in gone) >= seen}   # seen in one run at least
    for k in mask: mask[k] &= sum(1 << i for i in known)
    if not seen: notes.append(f"{g}: no usable run ({'; '.join(sorted(set(bad)))})"); continue
    cb = sum(1 << i for i, c, *_ in slots if c == CB); mask["nonnull"] &= ~cb; mask["null"] = 0   # sizes say it for constant buffers; an empty place is no fact worth having
    short = [f"slot {i}: {size[i, 0xffff, 0]} bytes, the code reads {n}" for i, n in need.items() if size[i, 0xffff, 0] < n]
    for i, n in need.items(): size[i, 0xffff, 0] = min(size[i, 0xffff, 0], n)
    for i, c, *_ in slots:
        if c == CB and i not in need: size.pop((i, 0xffff, 0), None)
    for k, v in ask.items():
        if k[0] & 0x4000 and k[0] < 0x8000 and k in size: size[k] = min(size[k], v)
    size = {k: v for k, v in size.items() if v and (k[0] < 256 or k in ask)}
    col = [f"{mask[k] >> 64 * w & 2 ** 64 - 1:x}" for k in ("null", "nonnull", "flt", "uint", "sint", "linear") for w in range(4)]
    lines.append(f"# {g}: {seen} runs in {', '.join(sorted(recs))}\n" + "\t".join([m[1], m[2], *col, ",".join(f"{a:x}:{b}:{c}={v}" for (a, b, c), v in sorted(size.items())) or "-"]))
    n = lambda k, c0: f"{bin(mask[k]).count('1')} of {sum(c == c0 for _, c, *_ in slots)}"
    notes.append(f"{g}: {seen} runs, {len(recs)} recordings; constants stated {len([1 for i in need if need[i] <= size.get((i, 0xffff, 0), 0)])} of {sum(c == CB for _, c, *_ in slots)}, float pictures {n('flt', VIEW)}, rows "
                 f"{sum(k[0] & 0x4000 and k[0] < 0x8000 for k in size)} of {sum(c == BUF for _, c, *_ in slots)}, plain typed {sum(k[0] == 0xfffe for k in size)} of {len(raw)}" + ("; short: " + ", ".join(short) if short else "") + (f"; {len(gone)} descriptions not recorded, judged by the other runs: " + ", ".join(sorted(gone)[:3]) + " .." if gone else "") + ("; left out: " + "; ".join(sorted(set(bad))) if bad else ""))
Path(out).write_text("\n".join(lines) + "\n"); Path(out + ".txt").write_text("\n".join(notes) + "\n"); print("\n".join(notes))
