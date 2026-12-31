#!/usr/bin/env python3
"""plant.py small.bin [N]: how many short faults does the flash watch notice? Plants N of each kind and size into real pictures of a game (small.bin, XNATIVE_FLASH_KEEP) for one to three pictures and judges them with the same rule.
Kinds: black; another place's picture (a wrong texture); one loud colour; darker by half; a lost tile (what lies 40 pixels beside it). Sizes in pixels of 1920x1080. No GPU."""
import sys
from multiprocessing import Pool
import numpy as np
import flash
W, H, CX, CY = 320, 180, 79, 44; LEAST = int(__import__("os").environ.get("LEAST", 12))


def one(job):
    path, seed, kind, size, L, novel, same = job; r = np.random.default_rng(seed); S = flash.lib().flash_size(); a = np.memmap(path, np.uint8, "r"); a = a[:len(a) // S * S].reshape(-1, S); f = a[:, :8].copy().view(np.uint64)[:, 0].astype(np.int64)
    while True:
        i = int(r.integers(0, len(a) - 5))
        if f[i + 4] - f[i] == 4: break
    d = a[i:i + 5].copy(); c = d[:, 16:16 + 3 * W * H].reshape(5, 3, H, W); other = a[int(r.integers(0, len(a)))][16:16 + 3 * W * H].reshape(3, H, W)
    s = max(1, size // 6); x, y = int(r.integers(4, W - s - 44)), int(r.integers(60, H - s - 4)); u, v = int(r.integers(0, W - s)), int(r.integers(60, H - s))
    for k in range(4 - L, 4):
        q = c[k, :, y:y + s, x:x + s]
        q[:] = 0 if kind == "black" else other[:, v:v + s, u:u + s] if kind == "wrong texture" else np.array([230, 20, 220])[:, None, None] if kind == "loud colour" else q // 2 if kind == "half as bright" else c[k, :, y:y + s, x + 40:x + 40 + s].copy()
    o = np.zeros((5, 3), np.uint32); m = np.zeros((5, CY, CX), np.uint8); P = lambda z: z.ctypes.data_as(flash.ctypes.c_void_p)
    flash.lib().flash_small(P(d), 5, novel, same, P(o), P(m)); return int(o[4, 0])


def table(path, n=150, novel=192 * 16, same=192 * 9, least=LEAST, pool=None):
    kinds = ["black", "wrong texture", "loud colour", "half as bright", "lost tile"]; sizes = [60, 120, 240, 480]; T = {}
    J = [(path, 7919 * i + 31 * z + k, kind, z, 1 + i % 3, novel, same) for k, kind in enumerate(kinds) for z in sizes for i in range(n)]
    R = pool.map(one, J, 50)
    for j, c in zip(J, R): T.setdefault((j[2], j[3]), []).append(c >= least)
    return {k: sum(v) / len(v) for k, v in T.items()}


if __name__ == "__main__":
    flash.lib(); n = int(sys.argv[2]) if len(sys.argv) > 2 else 150
    with Pool(2) as p: T = table(sys.argv[1], n, pool=p)
    print("noticed, of", n, "planted each".ljust(6), *(f"{z:>5} px" for z in (60, 120, 240, 480)))
    for k in dict.fromkeys(a for a, _ in T): print(f"{k:24}", *(f"{T[k, z]:8.0%}" for z in (60, 120, 240, 480)))
