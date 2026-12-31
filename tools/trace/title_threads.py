#!/usr/bin/env python3
"""The title's threads: start function and name, from the executable alone.

  title_threads.py            every call that starts a thread, with the evidence
  title_threads.py --table    the table that wake_report.py uses: start function, name

The title starts all threads with +0x1ad0fd0(function, argument, stack, priority, cores, hash of the name, flags) or with
+0x1ad0ef0, which passes them on. We check names from the image and GUESSED against the hash passed by the caller.
"Subrender:00" is made at run time from the format at +0x6779762.
"""
import os, re, struct, sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import title_dis

START = (0x1ad0ef0, 0x1ad0fd0)
HASH = 0x28                                        # its place in the caller's frame, for both
LOWER, M = 0x65b23b0, 0xffffffff
GUESSED = ("Render", "RageNet Update", "RageAudioMixThread", "ResourcePlacementThread", "RageGpuSubmit")


def hasher(img):
    low = img.read(LOWER, 256)

    def h(s):
        v = 0
        for c in s:
            v = (v + low[c]) & M
            v = (v + (v << 10)) & M
            v ^= v >> 6
        v = (v * 9) & M
        v ^= v >> 11
        return (v + (v << 15)) & M
    return h


def strings(img):
    for _, ro, rs, flags in img.secs:
        if not flags & 0x20000000:                 # not code
            for m in re.finditer(rb"[\x20-\x7e]{3,64}(?=\0)", img.d[ro:ro + rs]):
                yield m[0]


def calls(img):
    for va, ro, rs, flags in img.secs:
        if flags & 0x20000000:
            for m in re.finditer(rb"\xe8", img.d[ro:ro + rs]):
                at = va + m.start()
                if m.start() + 5 <= rs:
                    to = at + 5 + struct.unpack_from("<i", img.d, ro + m.start() + 1)[0]
                    if to in START:
                        yield at


REG = {}
for a in ("ax", "bx", "cx", "dx", "si", "di", "bp", "sp"):
    REG["r" + a] = REG["e" + a] = REG[a] = a
for a in range(8, 16):
    REG["r%d" % a] = REG["r%dd" % a] = REG["r%dw" % a] = REG["r%db" % a] = "r%d" % a
for a in "abcd":
    REG[a + "l"] = REG[a + "h"] = a + "x"


def constants(img, at):
    """Registers and stack slots known at the call, from straight-line reading of its function."""
    import capstone
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    row = img.fn(at)
    if not row:
        return None, {}
    reg, slot = {}, {}
    for i in md.disasm(img.read(row[0], at - row[0]), row[0]):
        ops = [o.strip() for o in i.op_str.split(",", 1)]
        dst, src = ops[0], ops[1] if len(ops) > 1 else ""
        m = re.fullmatch(r"(?:dword|qword) ptr \[rsp(?: \+ (0x[0-9a-f]+|\d+))?\]", dst)
        val = None
        if i.mnemonic == "mov":
            val = reg.get(REG.get(src)) if src in REG else int(src, 0) & M if re.fullmatch(r"-?(0x[0-9a-f]+|\d+)", src) else None
        elif i.mnemonic == "lea" and (r := re.fullmatch(r"\[rip ([+-]) (0x[0-9a-f]+|\d+)\]", src)):
            val = i.address + i.size + int(r[1] + r[2], 0)
        elif i.mnemonic == "xor" and dst == src:
            val = 0
        if m:
            if i.mnemonic == "mov":
                slot[int(m[1] or "0", 0)] = val
        elif i.mnemonic == "call":
            for k in ("ax", "cx", "dx", "r8", "r9", "r10", "r11"):
                reg.pop(k, None)
        elif dst in REG and i.mnemonic not in ("cmp", "test", "push"):
            reg[REG[dst]] = val
    return reg.get("cx"), slot


def threads(img):
    h = hasher(img)
    by = {}
    for s in strings(img):
        by.setdefault(h(s), set()).add(s.decode())
    for s in GUESSED:
        by.setdefault(h(s.encode()), set()).add(s)
    out = []
    for at in sorted(calls(img)):
        if 0x1ad0ef0 <= at < 0x1ad0fd0:
            continue                               # the one passes on to the other
        fn, slot = constants(img, at)
        want = slot.get(HASH)
        out.append((at, fn if fn and img.fn(fn) else None, want, sorted(by.get(want, ())) if want else []))
    return out


def table(img):
    names = {}
    for _, fn, _, n in threads(img):
        if fn:
            names.setdefault(fn, set()).update(n)
    names.setdefault(0x43c4140, set()).add("Subrender")     # +0x43c38c9 formats its name, +0x43c38d5 starts it
    return {fn: sorted(n) for fn, n in sorted(names.items()) if n}


def main():
    img = title_dis.Image()
    if sys.argv[1:] == ["--table"]:
        for fn, n in table(img).items():
            print(f"    0x{fn:x}: {' or '.join(n)!r},")
        return 0
    for at, fn, want, n in threads(img):
        print(f"+0x{at:x}  starts {'+0x%x' % fn if fn else 'unknown':<11} hash {'%08x' % want if want else 'unknown':<8}  {' or '.join(map(repr, n)) or '-'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
