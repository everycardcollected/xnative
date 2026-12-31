#!/usr/bin/env python3
"""Puts the game's compiled shaders that tests need (game_shaders.tsv) in their places beside the lists here.

  game_shaders.py [FOLDER]     FOLDER: a shader cache of xnative that was filled by playing your own copy of the game.
                               Default: caches/xnative of this repository, or of the main checkout from a worktree.

The shaders come out of worklist.xnw and worklist.declared.xnw (format: src/gfx/xn_worklist.h) and are found by size and SHA-256.
Files that are there already and right are left alone. Exit 1 if one was not found: play until the game has used it. Git ignores the files.
"""
import hashlib, mmap, struct, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "tools/play"))
from build_shaders import following, size
HEADER, LENGTHS = 496, 480


def shaders(path):
    """(length, function that reads it) of every shader in one list."""
    if not path.stat().st_size: return
    with path.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        at = 0
        while size(m, at := following(m, at)) and at + size(m, at) <= len(m):
            lengths = struct.unpack_from("<3I", m, at + LENGTHS)
            at += HEADER
            for n in lengths:
                if n: yield n, lambda at=at, n=n: m[at:at + n]
                at += n


def main():
    root = Path(str(HERE).split("/.worktrees/")[0]) if "/.worktrees/" in str(HERE) else HERE.parents[1]
    cache = Path(sys.argv[1]) if len(sys.argv) > 1 else root / "caches/xnative"
    rows = [l.split("\t") for l in (HERE / "game_shaders.tsv").read_text().splitlines() if l and l[0] != "#"]
    want = {(int(size), sha): HERE / name for name, size, sha in rows}
    for (size, sha), to in list(want.items()):
        if to.is_file() and hashlib.sha256(to.read_bytes()).hexdigest() == sha: del want[size, sha]
    here = len(rows) - len(want)
    for name in ("worklist.xnw", "worklist.declared.xnw"):
        if not want or not (cache / name).is_file(): continue
        sizes = {size for size, _ in want}
        for n, read in shaders(cache / name):
            if n not in sizes: continue
            data = read()
            to = want.pop((n, hashlib.sha256(data).hexdigest()), None)
            if to:
                to.parent.mkdir(parents=True, exist_ok=True)
                to.write_bytes(data)
                if not want: break
    print(f"{len(rows)} shaders: {here} were there, {len(rows) - here - len(want)} taken from {cache}, {len(want)} not found")
    for to in want.values(): print("  not found:", to.relative_to(HERE))
    return 1 if want else 0


if __name__ == "__main__":
    sys.exit(main())
