#!/usr/bin/env python3
"""Assemble tools/title/patches.s into src/app/xn_title_patch_code.inc. --check: fail when the .inc is out of date."""
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
from title_dis import Image  # noqa: E402

SRC, OUT = os.path.join(HERE, "patches.s"), os.path.join(HERE, "..", "..", "src", "app", "xn_title_patch_code.inc")


def sections():
    with tempfile.TemporaryDirectory(dir=os.path.join(HERE, "..", "..", "build")) as t:
        obj = os.path.join(t, "p.o")
        subprocess.run(["xcrun", "clang", "-target", "x86_64-linux-gnu", "-x", "assembler-with-cpp", "-c", SRC, "-o", obj],
                       check=True)
        d = open(obj, "rb").read()
    shoff, = struct.unpack_from("<Q", d, 40)
    n, strndx = struct.unpack_from("<HH", d, 60)
    h = [struct.unpack_from("<IIQQQQIIQQ", d, shoff + i * 64) for i in range(n)]
    name = lambda o: d[h[strndx][4] + o:d.index(b"\0", h[strndx][4] + o)].decode()
    out = []
    for s in h:
        nm = name(s[0])
        if nm.startswith(".rela.at"):
            sys.exit("relocation left in " + nm)
        if nm.startswith(".at."):
            _, _, patch, rva = nm.split(".")
            out.append((patch, int(rva, 16), d[s[4]:s[4] + s[5]]))
    return out


def lit(b):
    return '"' + "".join("\\x%02x" % c for c in b) + '"'


def main():
    im = Image()
    text = ["// Made by tools/title/gen.py from tools/title/patches.s. Do not edit."]
    done = []
    for p, _, _ in (rows := sections()):
        if p in done:
            continue
        done.append(p)
        text.append("static const XnTpEdit kEdit_%s[] = {" % p)
        for q, rva, new in rows:
            if q == p:
                try:
                    was = im.read(rva, len(new))
                except ValueError:
                    was = bytes(len(new))
                was = was.ljust(len(new), b"\0")
                text.append("    {0x%x, %d, %s,\n     %s}," % (rva, len(new), lit(was), lit(new)))
        text.append("};")
    text = "\n".join(text) + "\n"
    if "--check" in sys.argv:
        if open(OUT).read() != text:
            sys.exit("src/app/xn_title_patch_code.inc is out of date: run tools/title/gen.py")
        return
    with open(OUT, "w") as f:
        f.write(text)


main()
