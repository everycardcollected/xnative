#!/usr/bin/env python3
"""GPU time of the distant car lights with several texts of their vertex shader, in turns (car_light_time.inc).
  car_light_time.py <test_conservative_gpu> <folder with the game's shaders> <empty folder to work in> [rounds] [arm,arm,...]
The first run writes our own text into the folder; each arm changes it and the test takes the changed text from there (GPUC_LOOK).
Start it through the queue as a GPU test. Every arm runs in a process of its own, the order turns around in every second round."""
import os, re, statistics, subprocess, sys

RUN = re.compile(r"Raw r0 = g_run\((.*?), n_\.x, i, .*?\);\n")
def runs(t):      # the three corners from one run; the numbers are those of car_light_time.inc: 0.8 wide, the projection's 1.5
    m = RUN.search(t)
    return t[:m.start()] + f"Raw r0 = g_run({m[1]}, 0u, i, add_, i_), r1 = r0, r2 = r0;\n" \
        "#define CT_AT(R, N) R.pos.x -= (N) >= 2u ? 0.675f : 0.0f; R.pos.y += (N) & 1u ? 1.2f : 0.0f;\nCT_AT(r0, n_.x) CT_AT(r1, n_.y) CT_AT(r2, n_.z)\n" + t[m.end():]
def no_clip(t):   # no clip distances at all
    t, a = re.subn(r"float clip \[\[clip_distance\]\] \[\d\];\n", "", t); t, b = re.subn(r"o\.clip\[0\] = zc_.*?\n(o\.clip.*?\n)?", "", t)
    assert a == 1 and b == 1
    return t
def clip_one(t):  # they are written, but nothing is ever cut
    t, a = re.subn(r"= zc_\.[xy];", "= 1.0f;", t); t, b = re.subn(r"= box_\.[xyzw];", "= 1.0f;", t)
    assert a == 2 and b == 4
    return t
def body(t, new):
    a = t.index("r = at == 0u ? r0 : at == 1u ? r1 : r2;\nfloat4 box_"); end = t.index("Out o;\n", a)
    return t[:a] + new + t[end:]
def raw(t): return body(t, "r = at == 0u ? r0 : at == 1u ? r1 : r2;\nconst float2 zc_ = 1.0f; const float4 box_ = 1.0f;\n")
def own(t):       # each corner runs the program for itself alone
    m = RUN.search(t); end = t.index("Out o;\n", m.end())
    return no_clip(t[:m.start()] + f"r = g_run({m[1]}, n_[at], i, add_ + n_[at], i_);\n" + t[end:])
def nothing(t):   # planted: draws nothing, must cost next to nothing and leave the picture empty
    return no_clip(body(t, "r = r0; r.pos = float4(0.0f, 0.0f, 0.0f, 1.0f);\n"))
def two_runs(t):  # corners 1 and 2 lie across from each other, 0 and 3 have an x and a y of theirs
    m = RUN.search(t)
    return t[:m.start()] + f"Raw ra_ = g_run({m[1]}, 1u, i, add_ + 1u, i_), rb_ = g_run({m[1]}, 2u, i, add_ + 2u, i_), r0 = ra_, r1 = ra_, r2 = ra_;\n" \
        "#define CT_AT(R, N) R.pos.x = (N) >= 2u ? rb_.pos.x : ra_.pos.x; R.pos.y = (N) & 1u ? ra_.pos.y : rb_.pos.y;\nCT_AT(r0, n_.x) CT_AT(r1, n_.y) CT_AT(r2, n_.z)\n" + t[m.end():]
SQUARE = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "car_light_square.metal")).read()
def square(t): return no_clip(body(t, SQUARE))

# name: (flag, vertex shader through the converter, change)
ARMS = {
    "off": (0, 1, None), "off-text": (0, 0, None), "today": (1, 1, None), "no-clip": (1, 1, no_clip), "clip-one": (1, 1, clip_one),
    "one-run": (1, 1, runs), "one-run-no-clip": (1, 1, lambda t: no_clip(runs(t))), "no-maths": (1, 1, lambda t: clip_one(raw(t))),
    "raw": (1, 1, lambda t: no_clip(raw(t))), "own": (1, 1, own), "nothing": (1, 1, nothing),
    "new": (1, 1, square), "new-two": (1, 1, lambda t: square(two_runs(t))), "new-one": (1, 1, lambda t: square(runs(t))),
}

def main():
    test, blobs, work = map(os.path.abspath, sys.argv[1:4])
    rounds = int(sys.argv[4]) if len(sys.argv) > 4 else 4
    arms = sys.argv[5].split(",") if len(sys.argv) > 5 else list(ARMS)
    def run(name, lights, behind):
        flag, msc, change = ARMS[name]
        folder = os.path.join(work, name); os.makedirs(folder, exist_ok=True)
        env = dict(os.environ, GPUC_LOOK=folder, XNATIVE_GPUC2="1", XNATIVE_MSC_VS=str(msc), XNATIVE_MSC_PS="1", XNATIVE_MSC_CS="1", XNATIVE_MSC_MESH="1")
        r = subprocess.run([test, blobs, "time", str(lights), str(flag), str(behind)], env=env, capture_output=True, text=True, timeout=130)
        m = re.search(r"median ([\d.]+) lowest ([\d.]+).*?; (\d+) pixels lit, sum ([\d.]+), picture (\w+), (\d+) faults", r.stdout)
        swapped = "HOT-SWAP" in r.stderr
        if r.returncode or not m or swapped != bool(change):
            print(f"{name}: NOT VALID, exit code {r.returncode}, changed text used: {swapped}\n{r.stdout[-1500:]}\n{r.stderr[-3000:]}"); return None
        return float(m[1]), float(m[2]), int(m[3]), float(m[4]), m[5]
    if not run("today", 2000, 0): return 1
    # The dump holds the code's number in its name; stage 1 is the vertex shader.
    names = [f for f in os.listdir(os.path.join(work, "today")) if f.endswith("_s1.metal")]
    texts = {f: open(os.path.join(work, "today", f)).read() for f in names}
    car = [f for f in names if "conservative" in texts[f] or "box_" in texts[f]]
    if len(car) != 1: print("the car lights' text was not found:", names); return 1
    for name in arms:
        if ARMS[name][2]:
            os.makedirs(os.path.join(work, name), exist_ok=True)
            open(os.path.join(work, name, car[0].replace("_s1.metal", ".override.metal")), "w").write(ARMS[name][2](texts[car[0]]))
    bad = 0
    for lights, behind in ((2000, 0), (20000, 0), (20000, 90)):
        got = {a: [] for a in arms}
        for r in range(rounds):
            for a in (arms if r % 2 == 0 else arms[::-1]):
                v = run(a, lights, behind)
                if v: got[a].append(v)
                else: bad += 1
        print(f"\n{lights} lights, {behind}% behind the camera; us a draw: median of the rounds' medians (lowest to highest), lowest of all; pixels lit, sum of the picture, picture")
        for a in arms:
            if got[a]:
                m = [v[0] for v in got[a]]
                print(f"  {a:16s} {statistics.median(m):8.2f} ({min(m):.2f} to {max(m):.2f})  {min(v[1] for v in got[a]):8.2f}   {got[a][0][2]:7d} {got[a][0][3]:12.3f}  {' '.join(sorted({v[4] for v in got[a]}))}", flush=True)
    return bad != 0
if __name__ == "__main__": sys.exit(main())
