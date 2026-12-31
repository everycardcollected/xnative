"""Which rows of the shader pack look for a wrong mark in our image descriptors?

  pack_marks.py PACK [--rows H,H,...] [--header FILE]     PACK: folder with pack.json and <guest hash>.metallib. All rows take minutes
  pack_marks.py ONE.metallib --fix OUT.metallib           a copy that looks for our mark; prints its sha256

Word 0 of every image descriptor we write is XN_DESC_IMAGE_W0 (include/gpu_abi.h). A shader that reads descriptors by itself compares it, and takes
the texture as missing (every read is 0) when it finds something else. Three rows of the pack look for another number: with 2f6b569e2d5bc92e every
material that a ray hit was black.

Two ways to see it, both on the disassembly: a number 0x5423.... anywhere, and any number that a word 0 is compared with when words 4 and 6 of the same
descriptor are read too (word 6 is ~word 4 in ours). A descriptor begins at a multiple of 4 words: 1b9d3883e028976c compares word 5 of a constant buffer
with 1.0, that is no mark. --header writes the list that shader_pack.m uses, src/exec/xn_pack_marks.h.
"""
import argparse, collections, hashlib, json, re, subprocess, sys
from pathlib import Path

ABI = Path(__file__).resolve().parents[2] / "include/gpu_abi.h"
def our_mark(): return int(re.search(r"XN_DESC_IMAGE_W0 = (0x[0-9A-Fa-f]+)u", ABI.read_text())[1], 16)


GEP = re.compile(r"^\s*(%\S+) = getelementptr inbounds (i32|<4 x i32>), .*?\* (%[\w.]+), i64 (-?\d+|%\S+)")
LOAD = re.compile(r"^\s*(%\S+) = load (i32|<4 x i32>), .*?\* (%[\w.]+)")
CAST = re.compile(r"^\s*(%\S+) = bitcast .*?\* (%[\w.]+) to")
PART = re.compile(r"^\s*(%\S+) = extractelement <4 x i32> (%[\w.]+), i\d+ (\d+)")
COMPARE = re.compile(r"^\s*%\S+ = (?:icmp (?:eq|ne)|xor) i32 (%[\w.]+), (-?\d+)")


def marks(ll):
    """Disassembly -> Counter of numbers that word 0 of an image descriptor is compared with."""
    got = collections.Counter()
    for body in re.split(r"^define ", ll, flags=re.M)[1:]:
        at, words, seen, compared = {}, {}, collections.defaultdict(set), []
        def place(p): return at.get(p, (p, 0))
        for l in body.splitlines():
            if m := GEP.match(l):
                b, o = place(m[3]); at[m[1]] = (b, o + (4 if m[2][0] == "<" else 1) * int(m[4])) if m[4][0] != "%" else (m[1], 0)
            elif m := CAST.match(l): at[m[1]] = place(m[2])
            elif m := LOAD.match(l):
                b, o = place(m[3]); words[m[1]] = (b, o); seen[b] |= set(range(o, o + (1 if m[2] == "i32" else 4)))
            elif (m := PART.match(l)) and m[2] in words: b, o = words[m[2]]; words[m[1]] = (b, o + int(m[3]))
            elif (m := COMPARE.match(l)) and m[1] in words: compared.append((words[m[1]], int(m[2]) & 0xffffffff))
        shape = collections.Counter(c for (b, o), c in compared if 0xffff < c < 0xffffffff and o % 4 == 0 and {o + 4, o + 6} <= seen[b])
        text = "\n".join(l.split(", !")[0] for l in body.splitlines() if l[:1] != "!")
        loose = collections.Counter(int(x) & 0xffffffff for x in re.findall(r"(?<![\w.%-])-?\d{9,10}\b", text))
        for c in shape.keys() | {c for c in loose if c >> 16 == 0x5423}: got[c] += max(shape[c], loose[c])
    return got


def disassemble(path):
    p = subprocess.run(["xcrun", "metal-objdump", "--disassemble", str(path)], capture_output=True, text=True, errors="replace")
    if p.returncode or "define " not in p.stdout: raise RuntimeError(f"{path}: {p.stderr[-200:] or 'no code in the disassembly'}")
    return p.stdout


def read(pack, only=None):
    """The sha256 of pack.json and [(hash, stage, sha256 of the file, marks)] of every row; the file must be the one that pack.json names."""
    raw = (pack / "pack.json").read_bytes(); out = []
    for r in json.loads(raw):
        if only and r["guest_hash"] not in only: continue
        f = pack / f"{r['guest_hash']}.metallib"; sha = hashlib.sha256(f.read_bytes()).hexdigest()
        if sha != r["sha256"]: raise RuntimeError(f"{f} is not the file that pack.json names")
        out.append((r["guest_hash"], r["stage"], sha, marks(disassemble(f))))
    return hashlib.sha256(raw).hexdigest(), out


def wrong(rows, mark): return [(h, s, sha, sorted(c for c in m if c != mark)) for h, s, sha, m in rows if any(c != mark for c in m)]


def header(pack_sha, rows, mark):
    return "\n".join([
        "// Written by tools/shaders/pack_marks.py --header. Do not edit.",
        "// Rows of the shader pack that look for another number in word 0 of an image descriptor than XN_DESC_IMAGE_W0: they read every texture as 0.",
        "// Known by the sha256 of the .metallib, so a corrected file is not on the list. Included once, by shader_pack.m.", "#pragma once",
        f"#define XN_PACK_MARKS_FOR 0x{mark:08x}u   // the mark they were compared with",
        f'static const char kPackMarksPack[] = "{pack_sha}";   // the pack.json that was read, all {len(rows)} rows',
        "static const XnPackMark kPackMarks[] = {", *(f'  {{0x{h}ull, 0x{ms[0]:08x}u, "{sha}"}},   // {s}' for h, s, sha, ms in wrong(rows, mark)), "};", ""])


def fix(path, out, mark):
    """A copy of one .metallib that looks for our mark. Changes the constant in the bitcode and the function's hash in the header, nothing else."""
    d = bytearray(path.read_bytes()); found = [m for m in marks(disassemble(path)) if m != mark]
    if len(found) != 1: raise RuntimeError(f"{path}: {len(found)} wrong marks, 1 expected")
    def bits(v):                                                     # an integer constant as LLVM writes it: twice its value in groups of 7 bits, low first
        v <<= 1; o = ""
        while True:
            c = v & 127; v >>= 7; o += format(c, "07b")[::-1] + ("1" if v else "0")
            if not v: return o
    s = "".join(format(b, "08b")[::-1] for b in d); a, b = bits(found[0]), bits(mark)
    if len(a) != len(b) or not s.count(a) or d.count(b"HASH\x20\0") != 1: raise RuntimeError(f"{path}: the constant is there {s.count(a)} times")
    h = d.index(b"HASH\x20\0") + 6; old = bytes(d[h:h + 32]); at = d.find(b"BC\xc0\xde"); wrap = d.find(b"\xde\xc0\x17\x0b")
    if 0 <= wrap < at: at = wrap
    end = next((e for e in range(len(d), max(at, len(d) - 64), -1) if hashlib.sha256(d[at:e]).digest() == old), None)
    if end is None: raise RuntimeError(f"{path}: which bytes the hash covers is not known")
    s = s.replace(a, b); d = bytearray(int(s[k:k + 8][::-1], 2) for k in range(0, len(s), 8))
    d[h:h + 32] = hashlib.sha256(d[at:end]).digest(); out.write_bytes(d)
    # The same bits could stand for something else: the two disassemblies may differ in that number only.
    was, now = (disassemble(f).splitlines()[3:] for f in (path, out)); signed = lambda x: str(x - (1 << 32) if x >> 31 else x)
    if set(marks("\n".join(now))) != {mark} or [x.replace(signed(found[0]), signed(mark)) for x in was] != now: out.unlink(); raise RuntimeError(f"{path}: more than the mark would change")
    return hashlib.sha256(d).hexdigest()


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("pack", type=Path); a.add_argument("--rows"); a.add_argument("--header", type=Path); a.add_argument("--fix", type=Path, metavar="OUT"); a = a.parse_args()
    if a.fix: print(fix(a.pack, a.fix, our_mark())); return
    if a.rows and a.header: sys.exit("--header needs every row")
    mark = our_mark(); sha, rows = read(a.pack, a.rows and set(a.rows.split(","))); bad = wrong(rows, mark)
    print(f"{len(rows)} rows read, {sum(mark in r[3] for r in rows)} look for our mark 0x{mark:08x}, {len(bad)} for another number")
    for h, s, f, ms in bad: print(f"  {s} {h}: " + ", ".join(f"0x{c:08x}" for c in ms))
    if a.header: a.header.write_text(header(sha, rows, mark))


if __name__ == "__main__": main()
