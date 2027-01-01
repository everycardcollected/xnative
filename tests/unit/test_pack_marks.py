"""The mark in word 0 of our image descriptors (XN_DESC_IMAGE_W0): what we write, what our shader texts and the converter look for, and what the pack looks for.
A shader with another number reads every texture as 0 and says nothing. Each check is also run on a planted fault. Needs the pack in data/ and metal-objdump for the last part."""
import json, re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]; sys.path.insert(0, str(ROOT / "tools/shaders"))
import pack_marks as P

MARK = P.our_mark()
# Every file that writes or compares the mark. One that no longer names it is a fault too: then this test looks at the wrong place.
WRITES = "src/gfx/gfx_desc.c"
LOOKS = ("src/gpuc/v2/emit2.c", "src/gpuc/compile/images.metal", "src/gpuc/backend/dxil_emit.c", "src/exec/exec_metal.m", "src/exec/exec_native_bind.h",
         "src/exec/exec_native_bind.c", "src/exec/exec_msc_typeview.h", "src/exec/xn_mc2rec.c")
NUMBER = re.compile(r"\b0x(5423[0-9a-fA-F]{4})u?\b|\b(XN_DESC_IMAGE_W0)\b")


def numbers(text): return [MARK if m[2] else int(m[1], 16) for m in NUMBER.finditer(re.sub(r"//[^\n]*", "", text))]


def disagree(texts):
    bad = [f"{f}: 0x{n:08x}" for f, t in texts.items() for n in numbers(t) if n != MARK] + [f"{f}: no mark in it" for f, t in texts.items() if not numbers(t)]
    if not re.search(r"void gfxImageWords\([^)]*\) \{\s*w\[0\] = XN_DESC_IMAGE_W0;", texts[WRITES]): bad.append(f"{WRITES}: gfxImageWords does not write XN_DESC_IMAGE_W0")
    return bad


texts = {f: (ROOT / f).read_text(errors="replace") for f in (WRITES, *LOOKS)}
assert not disagree(texts), disagree(texts)
for f in LOOKS:                                                          # planted: one digit wrong in one place, and the check gone
    t = texts[f]; m = next(x for x in NUMBER.finditer(t) if "//" not in t[t.rfind("\n", 0, x.start()) + 1:x.start()])
    assert disagree(texts | {f: t[:m.start()] + "0x54234E51u" + t[m.end():]}), f"{f}: a wrong mark was not noticed"
    assert disagree(texts | {f: NUMBER.sub("1u", t)}), f"{f}: a missing mark was not noticed"
assert disagree(texts | {WRITES: texts[WRITES].replace("w[0] = XN_DESC_IMAGE_W0;", "w[0] = 0x54231001u;")})
# No other file of ours may have a different one; the list of the pack's faults and its reasons are the exception.
for f in [*(ROOT / "src").rglob("*"), *(ROOT / "include").rglob("*")]:
    if f.suffix in (".c", ".h", ".m", ".mm", ".inc", ".metal", ".rs", ".cpp") and f.name not in ("xn_pack_marks.h", "shader_pack.m"):
        other = [hex(n) for n in numbers(f.read_text(errors="replace")) if n != MARK]; assert not other, f"{f}: {other}"

# The reader of the pack: how a row looks at a descriptor, as plain numbers and as parts of vectors. Planted: wrong marks, also one that is nothing like ours.
def code(mark, words=(4, 6), extra=""):
    return "define void @f() {\n  %1 = load i32, i32 addrspace(1)* %0, align 4\n" + "".join(
        f"  %a{w} = getelementptr inbounds i32, i32 addrspace(1)* %0, i64 {w}\n  %b{w} = load i32, i32 addrspace(1)* %a{w}, align 4\n" for w in words) + f"  %c = icmp eq i32 %1, {mark}\n{extra}}}\n"
def vectors(mark): return ("define void @f() {\n  %p = bitcast i32 addrspace(1)* %0 to <4 x i32> addrspace(1)*\n  %a = load <4 x i32>, <4 x i32> addrspace(1)* %p, align 16\n"
                           "  %q = getelementptr inbounds <4 x i32>, <4 x i32> addrspace(1)* %p, i64 1\n  %b = load <4 x i32>, <4 x i32> addrspace(1)* %q, align 16\n"
                           f"  %w = extractelement <4 x i32> %a, i64 0\n  %c = xor i32 %w, {mark}\n}}\n")
signed = lambda x: x - (1 << 32) if x >> 31 else x
for make in (code, vectors):
    for m in (MARK, 0x54234e51, 0x54231001, 0x12345678, 0xdeadbeef): assert set(P.marks(make(signed(m)))) == {m}, (make.__name__, hex(m), P.marks(make(signed(m))))
def at(o, mark): return code(mark, words=(o, o + 4, o + 6)).replace("load i32, i32 addrspace(1)* %0,", "load i32, i32 addrspace(1)* %9,").replace("icmp eq i32 %1,", f"icmp eq i32 %b{o},")
assert set(P.marks(at(8, 0x12345678))) == {0x12345678} and not P.marks(at(5, 0x3f800000))                           # word 5 of a constant buffer against 1.0, as in 1b9d3883e028976c
assert not P.marks(code(0x12345678, words=(1, 2))) and not P.marks(code(7)) and not P.marks(code(-1))               # not a descriptor; not a mark
assert set(P.marks(code(7, extra=f"  %d = icmp eq i32 %z, {0x5423da01}\n"))) == {0x5423da01}                        # the word came another way: the number alone gives it away
assert not P.marks(code(7, extra=f"  %d = load i32, i32* %z, !tbaa !{0x5423da01}\n"))

# The list in shader_pack.m against the pack itself: the wrong rows and some good ones. All rows: pack_marks.py PACK.
pack = next((d for d in (ROOT / "data/shader-packs/r87_2_less", ROOT.parents[1] / "data/shader-packs/r87_2_less") if (d / "pack.json").exists()), None)
if not pack: sys.exit("FAIL pack_marks: no pack in data/, so xn_pack_marks.h was not compared with it")
listed = {h: int(m, 16) for h, m in re.findall(r"\{0x([0-9a-f]{16})ull, 0x([0-9a-f]{8})u, \"", (ROOT / "src/exec/xn_pack_marks.h").read_text())}
assert listed == {"2f6b569e2d5bc92e": 0x54234e51, "a0ca56593b37d593": 0x54231001, "ef9010674592c1ec": 0x5423da01}, listed
good = {"1b9d3883e028976c", "07bfa21c94c5b161", "13a40217035538de", "18b7ed940bec3c92", "d8427641850213fb", "62ee0ae926992910"}
sha, rows = P.read(pack, good | set(listed)); assert len(rows) == 9
assert {h: ms[0] for h, _, _, ms in P.wrong(rows, MARK)} == listed and all(MARK in m for h, _, _, m in rows if h in good), rows
# The header must be made from exactly this pack.json. Planted: another pack.json, another file of a listed row, another mark of ours.
def fits(head, sha): return f'kPackMarksPack[] = "{sha}"' in head and f"XN_PACK_MARKS_FOR 0x{MARK:08x}u" in head and all(s in head for h, _, s, _ in rows if h in listed)
have = (ROOT / "src/exec/xn_pack_marks.h").read_text(); assert fits(have, sha), "xn_pack_marks.h was made from another pack: run tools/shaders/pack_marks.py PACK --header src/exec/xn_pack_marks.h"
assert not fits(have, "0" * 64) and not fits(have.replace(next(s for h, _, s, _ in rows if h in listed), "1" * 64), sha) and not fits(have.replace(f"{MARK:08x}", "54230002"), sha)
# A corrected copy looks for our mark, differs from the original in nothing but that number, and is not on the list.
import tempfile
with tempfile.TemporaryDirectory(dir=ROOT / "tests") as t:
    for h in listed:
        out = Path(t) / f"{h}.metallib"
        try: sha = P.fix(pack / f"{h}.metallib", out, MARK)
        except RuntimeError as e: assert h != "a0ca56593b37d593", e; print(f"{h}: no corrected copy: {e}"); continue
        old, new = (P.disassemble(f).splitlines()[3:] for f in (pack / f"{h}.metallib", out)); assert sha not in have and len(old) == len(new)
        diff = [(a, b) for a, b in zip(old, new) if a != b]; assert diff and all(a.replace(str(listed[h]), str(MARK)) == b for a, b in diff), diff[:3]
        try: P.fix(out, Path(t) / "again", MARK); assert 0, "a good file was changed"
        except RuntimeError: pass
print(f"PASS pack_marks: {len(LOOKS)} files look for what gfx_desc.c writes; {len(rows)} rows of the pack read, {len(listed)} wrong ones known")
