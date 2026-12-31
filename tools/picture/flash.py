#!/usr/bin/env python3
"""flash.py TAG|FOLDER [LEAST]: judges the saved pictures of a game with the rule of the flash watch (src/exec/exec_flash_watch.h): content on the screen for one to three pictures that belongs to neither side.
TAG: runs/bench/TAG/dumps/f3d_*_p0.jpg; FOLDER: films (film_<3D picture>_<present>.bin, with depth); FILE: small.bin of a game with XNATIVE_FLASH_KEEP, with depth and motion, as the game judged it. Writes OUT/hits.tsv and, for the strongest 24 with LEAST cells or more (12), a sheet: before, fault, after.
Needs no GPU."""
import ctypes, os, re, subprocess, sys
from multiprocessing import Pool
from pathlib import Path
import numpy as np
from PIL import Image, ImageDraw
HERE = Path(__file__).resolve().parent; REPO = HERE.parents[1]; ROOT = Path(subprocess.check_output(["git", "-C", str(HERE), "rev-parse", "--path-format=absolute", "--git-common-dir"], text=True).strip()).parent
W, H, CX, CY, CHUNK = 320, 180, 79, 44, 240


def lib():
    so = REPO / "build/flash_lib.dylib"; src = [HERE / "flash_lib.c", REPO / "src/exec/exec_flash_watch.h"]
    if not so.exists() or so.stat().st_mtime < max(s.stat().st_mtime for s in src):
        so.parent.mkdir(exist_ok=True); t = so.with_suffix(f".{os.getpid()}")
        subprocess.run(["clang", "-O3", "-arch", "arm64", "-shared", "-Wall", "-Wextra", "-Werror", f"-I{REPO/'src/exec'}", str(src[0]), "-o", str(t)], check=True); os.replace(t, so)
    return ctypes.CDLL(str(so))


def load(p):
    "small picture and depth (None without)"
    if p.suffix == ".jpg":
        i = Image.open(p); i.draft("RGB", (480, 270)); return np.asarray(i.convert("RGB").resize((W, H), Image.BOX)), None
    a = np.fromfile(p, np.uint8); n = 1120 * 624 * 3; w, h = a[n:n + 8].view(np.uint32); z = a[n + 8:].view(np.uint16).reshape(h, w).astype(np.float32)
    y = ((np.arange(CY) * 4 + 4) * h // H); x = ((np.arange(CX) * 4 + 4) * w // W)
    return np.asarray(Image.fromarray(a[:n].reshape(624, 1120, 3)).resize((W, H), Image.BOX)), z[np.ix_(y, x)]


def judge(rgb, f, z, novel=192 * 16, same=192 * 9):
    n = len(f); out = np.zeros((n, 3), np.uint32); m = np.zeros((n, CY, CX), np.uint8); rgb = np.ascontiguousarray(rgb, np.uint8); f = np.asarray(f, np.uint64)
    P = lambda a: a.ctypes.data_as(ctypes.c_void_p)
    if z is not None: z = np.ascontiguousarray(z, np.float32)
    lib().flash_run(P(rgb), P(f), P(z) if z is not None else None, n, novel, same, P(out), P(m)); return out, m


def part(job):
    files, lead = job; L = [load(p) for _, p in files]; z = None if L[0][1] is None else np.stack([b for _, b in L])
    o, m = judge(np.stack([a for a, _ in L]), [f for f, _ in files], z)
    return [(int(c), int(l), int(f), *box(m[i])) for i, (c, l, f) in enumerate(o) if i >= lead and c]


def part_small(job):
    p, a, n, lead, novel, same = job; size = lib().flash_size(); d = np.fromfile(p, np.uint8, n * size, offset=a * size); o = np.zeros((n, 3), np.uint32); m = np.zeros((n, CY, CX), np.uint8); P = lambda x: x.ctypes.data_as(ctypes.c_void_p)
    lib().flash_small(P(d), n, novel, same, P(o), P(m)); return [(int(c), int(l), int(f), *box(m[i])) for i, (c, l, f) in enumerate(o) if i >= lead and c]


class Small(dict):
    "pictures of a small.bin by their number"
    def __init__(s, p): s.p = p; s.size = lib().flash_size(); n = os.path.getsize(p) // s.size; a = np.memmap(p, np.uint8, "r", shape=(n, s.size)); super().__init__((int(f), i) for i, f in enumerate(a[:, :8].copy().view(np.uint64)[:, 0])); s.a = a
    def image(s, f): return Image.fromarray(np.moveaxis(s.a[s[f]][16:16 + 3 * W * H].reshape(3, H, W), 0, 2).copy())


def box(m): y, x = np.nonzero(m); return int(x.min() * 4), int(y.min() * 4), int(x.max() * 4 + 8), int(y.max() * 4 + 8)      # in 320x180


def files_of(what):
    d = Path(what) if "/" in what else ROOT / "runs/bench" / what / "dumps"; F = {}
    for p in sorted(d.iterdir()):
        k = re.fullmatch(r"f3d_(\d+)_p0\.jpg|film_(\d+)_\d+\.bin", p.name)
        if k: F[int(k[1] or k[2])] = p
    return sorted(F.items())


def run(what, procs=2, novel=192 * 16, same=192 * 9):
    if str(what).endswith(".bin"):
        F = Small(what); n = len(F.a); J = [(what, max(0, i - 4), min(n, i + CHUNK) - max(0, i - 4), min(i, 4), novel, same) for i in range(0, n, CHUNK)]
        with Pool(procs) as q: return F, strongest([h for r in q.imap(part_small, J) for h in r])
    F = files_of(what); lib(); J = [(F[max(0, i - 4):i + CHUNK], min(i, 4)) for i in range(0, len(F), CHUNK)]
    with Pool(procs) as q: return F, strongest([h for r in q.imap(part, J) for h in r])


def strongest(hits):
    best = {}                                                            # one fault may end several runs: keep its strongest
    for h in sorted(hits, reverse=True):
        if not any(abs(h[2] - f) <= 3 for f in best): best[h[2]] = h
    return sorted(best.values(), reverse=True)


def sheet(F, hits, to):
    F = F if isinstance(F, Small) else dict(F); o = Image.new("RGB", (3 * 484, 292 * len(hits)))
    for r, (c, l, f, x0, y0, x1, y1) in enumerate(hits):
        for i, k in enumerate((f - 1, f, f + l)):
            if k not in F: continue
            s = F.image(k) if isinstance(F, Small) else Image.open(F[k]).convert("RGB") if F[k].suffix == ".jpg" else Image.fromarray(np.fromfile(F[k], np.uint8)[:1120 * 624 * 3].reshape(624, 1120, 3))
            w = max(80, x1 - x0 + 24); h = w * 9 / 16
            if h < y1 - y0 + 12: h = y1 - y0 + 12; w = h * 16 / 9
            w, h = min(w, W), min(h, H); x = min(max((x0 + x1 - w) / 2, 0), W - w); y = min(max((y0 + y1 - h) / 2, 0), H - h); q = s.width / W, s.height / H
            o.paste(s.crop((int(x * q[0]), int(y * q[1]), int((x + w) * q[0]), int((y + h) * q[1]))).resize((480, 270)), (i * 484, r * 292 + 20))
        ImageDraw.Draw(o).text((4, r * 292 + 4), f"row {r}: 3D picture {f}, {l} long, {c} cells, x {x0*6} to {x1*6}, y {y0*6} to {y1*6}", fill="yellow")
    o.save(to)


if __name__ == "__main__":
    what, least = sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 12; F, hits = run(what)
    out = Path(os.environ.get("OUT") or ROOT / "runs/research/picture-check" / Path(what).name); out.mkdir(parents=True, exist_ok=True)
    (out / "hits.tsv").write_text("cells\tlength\tf3d\tx0\ty0\tx1\ty1\n" + "".join("\t".join(map(str, h)) + "\n" for h in hits))
    big = [h for h in hits if h[0] >= least]; print(f"{what}: {len(F)} pictures, {len(big)} hits with {least} cells or more;", " ".join(f"{sum(h[0] >= n for h in hits)}>={n}" for n in (4, 8, 12, 20, 40, 80, 200)))
    if big: sheet(F, big[:24], out / "sheet.png"); print(out / "sheet.png")
