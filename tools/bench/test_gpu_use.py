#!/usr/bin/env python3
import sys
from pathlib import Path
sys.dont_write_bytecode = True; sys.path.insert(0, str(Path(__file__).resolve().parent))
import gpu_use as G
row = lambda q, g, b, e, cmd: [q, g, b, e, G.kind(cmd), "0", cmd]
R = [row(100, 100, 120, 220, "/x/xnative-v2/build/xnative_launcher --run"),        # 20 s for builds, 100 s of game
     row(150, 230, 230, 260, "build/test_tm_foreign 0 12"),                        # queued during the game: 10 s hand-over
     row(300, 300, 300, 400, "/x/after-gpu-empty.sh env refs/run-winmac-spin.sh a"),   # 40 s in which nothing was queued
     row(390, 400, 400, 410, "/x/xnative_run --precompile list")]
use, n = G.add_up(R, 100, 430)
want = {"start wait": 20, "our game": 100, "idle, queued": 10, "GPU tests and other": 30, "idle, empty": 40, "WinMac flights": 100,
        "shader preparation": 10, "idle, not known if queued": 20}
assert use == want, use
assert sum(use.values()) == 330 and n["our game"] == 1
use, _ = G.add_up(R, 200, 240)                     # cut at both ends
assert use == {"our game": 20, "idle, queued": 10, "GPU tests and other": 10}, use
assert G.add_up([R[0], [221, *R[1][1:]]], 100, 260)[0] != G.add_up(R[:2], 100, 260)[0], "a later queueing time has to change the split"
print("PASS")
