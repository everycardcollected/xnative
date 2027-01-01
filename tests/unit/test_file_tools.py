#!/usr/bin/env python3
"""test_file_tools.py: tests/fixtures/game_shaders.py and tools/redstone/extract.py on made-up files that are torn or end early."""
import os, struct, subprocess, sys, tempfile
from pathlib import Path
REPO = Path(__file__).resolve().parents[2]
sys.dont_write_bytecode = True
sys.path.insert(0, str(REPO / 'tests/fixtures'))
import game_shaders

def record(shader):
    h = bytearray(496); h[:4] = b'XNW1'; struct.pack_into('<I', h, 4, 2); struct.pack_into('<3I', h, 480, 0, 0, len(shader))
    return bytes(h) + shader

with tempfile.TemporaryDirectory(dir=REPO / "tests") as t:
    t = Path(t); one, two, three = record(b'a' * 700), record(b'b' * 300), record(b'c' * 90)
    for what, data, want in (('whole', one + two + three, 'abc'), ('torn in a shader', one + two[:600] + three + one, 'aca'), ('torn in a header', one + two[:200] + three, 'ac'),
                             ('torn at the end', one + two[:600], 'a'), ('empty', b'', '')):
        (t / 'list').write_bytes(data)
        got = [read() for _, read in game_shaders.shaders(t / 'list')]
        assert got == [{'a': b'a' * 700, 'b': b'b' * 300, 'c': b'c' * 90}[x] for x in want], (what, [g[:1] for g in got])
    words = lambda *w: struct.pack(f'<{len(w)}I', *w)
    program = words(0x07230203, 0x10000, 0, 1, 0, 1 << 16 | 56)
    dxil = b'DXBC' + bytes(20) + words(40, 1) + bytes(8)
    for what, data, want in (('ends with the file', program, [program]), ('DXIL that ends with the file', dxil, [dxil]), ('DXIL cut off', dxil[:-1], []), ('more behind it', program + words(1 << 16 | 1), [program]), ('cut inside an instruction', program + words(9 << 16 | 54), []),
                             ('only the first word', program[:4], []), ('nothing', b'', [])):
        (t / 'in').write_bytes(data); out = t / what
        r = subprocess.run([sys.executable, REPO / 'tools/redstone/extract.py', t / 'in', out], capture_output=True, text=True)
        assert r.returncode == 0, (what, r.stderr)
        assert [f.read_bytes() for f in out.iterdir()] == want, what
print('test_file_tools: all right')
