#!/usr/bin/env python3
"""Which places of its descriptor tables each ray shader loads, from the listing of its console code. Writes include/xn_rt_scene_slots.h.

  ray_scene_slots.py DIR   DIR holds HASH.dis for each shader of include/xn_rt_shaders.h (one line per instruction: offset, name, operands, [words];
                           first line with "user N"). Listings of game code are not in this repository.
  ray_scene_slots.py --test

A table is what a root word (user register) points to. Followed through s_mov. A load through a register whose origin is not known makes the list
"not whole", and so does a missing listing: a scene in such a shader's table is then "not known if it is loaded", never a fault."""
import re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SIZE = {"s_load_dword": 1, "s_load_dwordx2": 2, "s_load_dwordx4": 4, "s_load_dwordx8": 8, "s_load_dwordx16": 16}


def regs(a, n=1): m = re.match(r"s(\d+)$", a); return [int(m[1]) + k for k in range(n)] if m else []


def loads(text):
    """(16 byte loads as {root word: set of byte offsets}, root words loaded by an index, loads through an unknown register). None: not a listing."""
    lines = text.split("\n"); m = re.search(r"\buser (\d+)", lines[0])
    if not m or len(lines) < 3: return None
    kind = {i: ("root", i) for i in range(int(m[1]))}; use, index, odd = {}, set(), 0
    for l in lines[1:]:
        m = re.match(r"([0-9a-f]{5}) (\S+)\s+(.*)", l)
        if not m: continue
        op, a = m[2], re.sub(r"\[.*", "", m[3]).split()
        if op in SIZE:
            word = int(re.search(r"\[(\w+) (\w+)\]", l)[2], 16); b = regs(a[1]); k = kind.get(b[0]) if b else None
            if k and k[0] == "root":
                if word >> 25 != 0x7d: index.add(k[1])               # an offset register
                elif SIZE[op] == 4: use.setdefault(k[1], set()).add(word & 0x1fffff)
            elif not k or k[0] != "memory": odd += 1
            for r in regs(a[0], SIZE[op]): kind[r] = ("memory",)
        elif op.startswith("s_buffer_load"):
            for r in regs(a[0], int((re.search(r"x(\d+)$", op) or [0, 1])[1])): kind[r] = ("memory",)
        elif op.startswith(("v_readlane", "v_readfirstlane")):
            for r in regs(a[0]): kind[r] = ("memory",)
        elif op.startswith("s_") and a and not op.startswith(("s_cmp", "s_cbranch", "s_bitcmp", "s_waitcnt", "s_branch")):
            wide = 2 if op.endswith("64") else 1; to = regs(a[0], wide)
            src = [kind.get(r) for x in a[1:] for r in regs(x, wide if "lsh" not in op or x == a[1] else 1)]
            if op == "s_mov_b32" and len(a) == 2 and to: kind[to[0]] = src[0] if src else None
            elif op == "s_mov_b64" and len(src) == 2: kind.update(zip(to, src))
            else: kind.update({r: ("memory",) if ("memory",) in src else ("math",) if any(s and s[0] != "memory" for s in src) else None for r in to})
    return use, index, odd


def header(where):
    rows, whole = [], 0
    for h, name in re.findall(r'\{0x([0-9a-f]{16})ull, XN_RTS_\w+, "(\w+)"', (ROOT / "include/xn_rt_shaders.h").read_text()):
        f = where / f"{h}.dis"; r = loads(f.read_text()) if f.exists() else None; mask = {4: 0, 5: 0}
        ok = bool(r) and not r[2] and any(r[0].values()) and set(r[0]) <= {4, 5}
        for w, at in (r[0] if r else {}).items():
            for o in at:
                if w in mask and o < 1024 and not o % 32: mask[w] |= 1 << o // 32
        whole += ok; rows.append(f"  {{0x{h}ull, {int(ok)}, {{0x{mask[4]:08x}u, 0x{mask[5]:08x}u}}, 0x{sum(1 << w for w in (r[1] if r else [])):x}u}},   // {name}")
    return f"""// Made by tools/rt/ray_scene_slots.py from the console code of the ray shaders. Do not edit.
// load[0], load[1]: the tables of root words 4 and 5; bit i = the shader loads 16 bytes at byte 32 * i, somewhere in its code. Whether it gets there is another question.
// index: root words whose table it reads at a computed place. whole 0: not everything could be followed.
#ifndef XN_RT_SCENE_SLOTS_H
#define XN_RT_SCENE_SLOTS_H
#include <stdint.h>
// {whole} of {len(rows)} whole. Same order as kXnRtShaders.
static const struct {{ uint64_t hash; uint32_t whole, load[2], index; }} kXnRtSceneSlots[] = {{
""" + "\n".join(rows) + "\n};\n#endif\n"


def test():
    t = "; user 7 x\n00000 s_mov_b32 s84 s5\n00004 s_mov_b32 s5 #0\n00008 s_load_dwordx4 s8 s84 s125 [f4080000 fa0000a0]\n0000c s_load_dwordx8 s16 s84 s125 [f40c0000 fa000060]\n"
    use, index, odd = loads(t); assert use == {5: {0xa0}} and not index and not odd                      # through the copy; 32 bytes are a texture
    assert loads(t + "00010 s_load_dwordx4 s8 s6 s24 [f4080000 30000000]\n")[1] == {6}
    assert loads(t + "00010 s_load_dwordx4 s8 s5 s125 [f4080000 fa000020]\n")[2] == 1                       # s5 was overwritten: not root word 5
    assert loads(t + "00010 s_load_dwordx4 s20 s8 s125 [f4080000 fa000020]\n")[0] == {5: {0xa0}}          # through a loaded address: not the table
    assert loads("nothing") is None
    print("test passed")


if __name__ == "__main__":
    if sys.argv[1:] == ["--test"]: test()
    else: (ROOT / "include/xn_rt_scene_slots.h").write_text(header(Path(sys.argv[1])))
