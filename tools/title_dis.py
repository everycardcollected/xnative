#!/usr/bin/env python3
"""Read the title executable: disassemble a function, list who refers to an address, show bytes.

  title_dis.py fn RVA        the .pdata function that holds RVA (chained parts included), one instruction a line
  title_dis.py at RVA [N]    N instructions from RVA (leaf functions have no .pdata row)
  title_dis.py xref RVA...   calls, jumps and RIP-relative operands that reach each RVA
  title_dis.py bytes RVA N   N bytes, as a C string for a signature
  title_dis.py str TEXT      where TEXT is in the image

Needs capstone, and numpy for xref. Reads data/game/game_scarlett_master.exe and writes nothing.
"""
import os
import struct
import sys

EXE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "data", "game", "game_scarlett_master.exe")


class Image:
    def __init__(self, path=EXE):
        with open(path, "rb") as f:
            d = self.d = f.read()
        pe = struct.unpack_from("<I", d, 0x3C)[0]
        n, opt = struct.unpack_from("<H", d, pe + 6)[0], struct.unpack_from("<H", d, pe + 20)[0]
        self.secs = []
        for i in range(n):
            o = pe + 24 + opt + i * 40
            va, rs, ro = struct.unpack_from("<III", d, o + 12)
            self.secs.append((va, ro, rs, struct.unpack_from("<I", d, o + 36)[0]))
        rva, size = struct.unpack_from("<II", d, pe + 24 + 112 + 3 * 8)
        o = self.off(rva)
        self.pdata = [struct.unpack_from("<III", d, o + i) for i in range(0, size, 12)]

    def off(self, rva):
        for va, ro, rs, _ in self.secs:
            if va <= rva < va + rs:
                return ro + rva - va
        raise ValueError("+0x%x is not in the file" % rva)

    def rva(self, off):
        for va, ro, rs, _ in self.secs:
            if ro <= off < ro + rs:
                return va + off - ro
        return None

    def read(self, rva, n):
        o = self.off(rva)
        return self.d[o:o + n]

    def fn(self, rva):
        import bisect
        i = bisect.bisect_right(self.pdata, (rva, 0xFFFFFFFF, 0xFFFFFFFF)) - 1
        return self.pdata[i] if i >= 0 and self.pdata[i][0] <= rva < self.pdata[i][1] else None

    def root(self, row):
        while True:
            u = self.read(row[2] & ~1, 4)
            if not (u[0] >> 3) & 4:
                return row
            row = struct.unpack("<III", self.read((row[2] & ~1) + 4 + ((u[2] + 1) & ~1) * 2, 12))

    def parts(self, rva):
        row = self.fn(rva)
        if not row:
            return []
        r = self.root(row)
        i = self.pdata.index(r)
        out = [r]
        for x in self.pdata[i + 1:i + 40]:
            if self.root(x) == r:
                out.append(x)
        if row not in out:
            out.append(row)
        return out


def show(im, lo, hi=None, count=None):
    import capstone
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    n = 0
    for i in md.disasm(im.read(lo, (hi - lo) if hi else count * 15), lo):
        text = i.op_str
        if "rip" in text:
            import re
            m = re.search(r"\[rip ([+-]) (0x[0-9a-f]+|\d+)\]", text)
            if m:
                t = i.address + i.size + (1 if m[1] == "+" else -1) * int(m[2], 0)
                text = text.replace(m[0], "[+0x%x]" % t)
        print("%8x  %-24s %s %s" % (i.address, i.bytes.hex(), i.mnemonic, text))
        n += 1
        if count and n >= count:
            break


def xref(im, targets):
    import numpy as np
    for va, ro, rs, fl in im.secs:
        if not fl & 0x20000000:
            continue
        b = np.frombuffer(im.d, dtype=np.uint8, count=rs, offset=ro)
        for a in range(4):
            v = np.frombuffer(im.d, dtype="<i4", count=(rs - a) // 4, offset=ro + a).astype(np.int64)
            end = va + a + 4 * np.arange(len(v), dtype=np.int64) + 4 + v
            for t in targets:
                for tail in (0, 1, 2, 4):
                    for k in np.nonzero(end + tail == t)[0]:
                        p = int(k) * 4 + a
                        at = va + p
                        op = b[max(0, p - 4):p].tobytes().hex()
                        f = im.fn(at)
                        kind = "call" if op.endswith("e8") else "jmp" if op.endswith("e9") else "mem"
                        if kind != "mem" and tail:
                            continue
                        yield t, at, kind, op, im.root(f)[0] if f else 0


def main(a):
    if len(a) < 2:
        sys.exit(__doc__)
    im = Image()
    if a[0] == "str":
        o = -1
        while (o := im.d.find(a[1].encode(), o + 1)) >= 0:
            print("+0x%x" % im.rva(o), im.d[max(0, o - 8):o + 60])
        return
    v = [int(x, 0 if x.startswith("0x") else 16) for x in a[1:]]
    if a[0] == "fn":
        for lo, hi, _ in im.parts(v[0]) or sys.exit("no .pdata row: use at"):
            print("; +0x%x .. +0x%x" % (lo, hi))
            show(im, lo, hi)
    elif a[0] == "at":
        show(im, v[0], count=int(a[2]) if len(a) > 2 else 40)
    elif a[0] == "xref":
        for t, at, kind, op, f in xref(im, v):
            print("+0x%x <- +0x%x %s (..%s) in +0x%x" % (t, at, kind, op, f))
    elif a[0] == "bytes":
        print("".join("\\x%02x" % c for c in im.read(v[0], int(a[2], 0))))


if __name__ == "__main__":
    main(sys.argv[1:])
