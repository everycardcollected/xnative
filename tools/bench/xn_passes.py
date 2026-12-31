#!/usr/bin/env python3
"""Where the GPU time of the slowest frames went, from one run made with "xn_bench.py run <tag> --passes".

  xn_passes.py <tag>                 slowest 5% of the frames against the median ones
  xn_passes.py <tag> <tag2>          the same passes in two runs, slowest frames
  xn_passes.py <tag> winmac/<tag2>   against a WinMac run (runs/winmac/<tag2>): means only, see winmac() below
  --top N                            rows per table (default 30)

A frame is the time between two presents, the wall_ms of frames.tsv. Every moment of it is given to the passes the GPU was
running then (split evenly when several overlap) or to one kind of idle, so the "ms" columns add up to the frame time.
"own" is a pass's full length, overlaps counted twice. The trace format is in src/exec/xn_pass_trace.h.
"""
import argparse, bisect, csv, re, statistics as st, sys
from collections import defaultdict
import xn_bench as bench

NOTHING, WAITING, UNTIMED = "idle: nothing submitted", "idle: submitted, not started", "in a command buffer, outside timed passes"
IDLE = (NOTHING, WAITING, UNTIMED)
FMT = {10: "R8", 20: "R16", 25: "R16F", 30: "RG8", 53: "R32U", 55: "R32F", 60: "RG16", 65: "RG16F", 70: "RGBA8", 71: "RGBA8s", 80: "BGRA8",
       81: "BGRA8s", 90: "RGB10A2", 92: "RG11B10F", 105: "RG32F", 110: "RGBA16", 115: "RGBA16F", 125: "RGBA32F", 250: "D16", 252: "D32F", 260: "D32S8"}
CPU = "gpu_wait_ms readback_ms mapsync_ms pso_ms pso_gate_ms tex_conv_ms present_ms settle_ms blk_ms render_cpu_ms guest_cpu_ms".split()


def identity(p):
    """The same in every build of the title: sizes, formats and the guest shader, never an address or an index."""
    kind, w, h, fmts, pipes, geom, ps, cs, key = p[3], p[6], p[7], p[8], p[15], p[17], p[18], p[19], p[21]
    if kind == "compute":
        return f"compute {cs if int(cs, 16) else 'internal:' + key}"
    if kind in ("render", "clear"):
        color, depth = fmts.split("/")
        names = [FMT.get(int(f), "f" + f) for f in color.split(",") if f] + ([FMT.get(int(depth), "f" + depth)] if depth != "0" else [])
        one = f" {geom}+{ps}" if pipes == "1" and int(geom, 16) else ""      # many pipelines: no single shader names the pass
        return f"{kind} {w}x{h} {'/'.join(names) or 'no target'}{one}"
    return kind


def clock_offset(tickets, passes):
    """GPU counter to host clock, for tickets in time order: a buffer starts no later than its first pass and ends no
    earlier than its last, so each gives a lower and an upper bound. Fitted per 200 tickets, so drift does not add up."""
    off, err, todo = {}, 0.0, [t for t in tickets if passes.get(t["id"])]
    for i in range(0, len(todo), 200):
        part = todo[i:i + 200]
        low = bench.pct([t["start"] - min(p["t0"] for p in passes[t["id"]]) for t in part], 95)
        high = bench.pct([t["end"] - max(p["t1"] for p in passes[t["id"]]) for t in part], 5)
        off.update((t["id"], (low + high) / 2) for t in part)
        err = max(err, abs(high - low) / 2)
    return off, err


def sweep(a, b, runs, open_):
    """Shares of [a, b]: `runs` are (start, end, name) of passes, `open_` (commit, start, end) of command buffers."""
    edges = [(b, 0, None, 0)]
    def add(s, e, what, name=None):
        s, e = max(s, a), min(e, b)
        if e > s: edges.extend([(s, what, name, 1), (e, what, name, -1)])
    for s, e, n in runs: add(s, e, 1, n)
    for c, s, e in open_: add(c, s, 2); add(s, e, 3)
    got, gaps, live, state, at = defaultdict(float), [], defaultdict(int), [0, 0, 0, 0], a
    for t, what, name, step in sorted(edges, key=lambda x: x[0]):
        if t > at:
            for n, k in live.items(): got[n] += (t - at) * k / state[1]
            if not live: got[UNTIMED if state[3] else WAITING if state[2] else NOTHING] += t - at
            if not live and not state[3] and not state[2]: gaps.append((at, t))
            at = t
        state[what] += step
        if what == 1:
            live[name] += step
            if not live[name]: del live[name]
    return got, gaps


def near(items, starts, longest, a, b):
    """Items (start first, sorted) that overlap [a, b]; none is longer than `longest`."""
    return [i for i in items[bisect.bisect_left(starts, a - longest):bisect.bisect_right(starts, b)] if i[1] > a]


def cpu_waits(log):
    """The [GUEST_...] and [P2_WAIT_EV] lines of XNATIVE_GAP_DIAG: (blocked, woken, who)."""
    out = []
    for m in re.finditer(r"\[(GUEST_WAIT|GUEST_FENCE_BLOCK|GUEST_PACER_WAIT|P2_WAIT_EV)([^\]]*)\](.*?)blk_s=([\d.]+) end_s=([\d.]+)(.*)", log):
        who = " ".join(re.findall(r"(?:tid|kind)=\S+", m[2]) + re.findall(r"(?:set_by|where)=\S+", m[6]))
        out.append((float(m[4]), float(m[5]), f"{m[1]} {who}".strip()))
    return sorted(out)


class Run:
    def __init__(self, tag):
        self.tag, R = tag, bench.RUNS / tag
        _, rows, _ = bench.load(tag)
        rows = {int(r["f"]): r for r in rows}
        presents, tickets, passes, spans = {}, [], defaultdict(list), []
        for line in (R / "passes.tsv").read_text().split("\n")[:-1]:         # the last piece has no newline: cut short
            c = line.split("\t")
            if c[0] == "F": presents[int(c[1])] = float(c[4])
            elif c[0] == "T": tickets.append(dict(id=int(c[1]), commit=float(c[4]), start=float(c[5]), end=float(c[6]), n=int(c[7]), lost=int(c[8])))
            elif c[0] == "P": passes[int(c[1])].append(dict(name=identity(c), t0=float(c[4]), t1=float(c[5]), calls=int(c[9])))
            elif c[0] == "S": spans.append((float(c[3]), float(c[4]), c[1], int(c[2])))
        tickets.sort(key=lambda t: t["start"])
        if not tickets: sys.exit(f"{tag}: no timed command buffer in passes.tsv")
        off, self.clock_err = clock_offset(tickets, passes)
        self.lost, self.all = sum(t["lost"] for t in tickets), sum(t["n"] for t in tickets)
        timed = {t["id"] for t in tickets}
        runs = sorted([(p["t0"] + off[i], p["t1"] + off[i], p["name"], p["calls"]) for i, ps in passes.items() if i in off for p in ps] +
                      [(s, e, f"other queue: {w}", 0) for s, e, w, _ in spans if w != "ticket"])
        open_ = sorted((min(t["commit"], t["start"]), t["end"], t["start"]) for t in tickets)
        blind = sorted((s, e) for s, e, w, i in spans if w == "ticket" and i not in timed)
        waits = cpu_waits((R / "log.txt").read_text(errors="replace"))
        index = {k: (v, [x[0] for x in v], max((x[1] - x[0] for x in v), default=0)) for k, v in
                 dict(runs=runs, open_=open_, blind=blind, tickets=[(t["start"], t["end"]) for t in tickets], waits=waits).items()}
        self.frames, self.plain, self.order = [], [], []
        for f in sorted(rows):
            if f - 1 not in presents or f not in presents: continue
            a, b = presents[f - 1], presents[f]
            see = lambda k: near(*index[k], a, b)
            if not see("tickets"):
                self.plain.append(rows[f]); self.order.append((0, rows[f])); continue
            if see("blind"): continue                                        # part of this frame's GPU work was not timed
            mine = see("runs")
            own, calls, count = defaultdict(float), defaultdict(int), defaultdict(int)
            for s, e, n, k in mine:
                own[n] += min(e, b) - max(s, a)
                if a <= s < b: calls[n] += k; count[n] += 1
            self.frames.append(dict(row=rows[f], at=(a, b), own=own, calls=calls, count=count)); self.order.append((1, rows[f]))
        if not self.frames: sys.exit(f"{tag}: no measured frame is timed from end to end; was the window right?")
        by = sorted(self.frames, key=lambda x: x["row"]["wall_ms"])
        n = max(1, round(len(by) * 0.05))
        mid = max(0, len(by) // 2 - n // 2)
        self.slow, self.median = by[-n:], by[mid:mid + n]
        for f in self.slow + self.median:
            see = lambda k: near(*index[k], *f["at"])
            f["share"], gaps = sweep(*f["at"], [x[:3] for x in see("runs")], [(c, s, e) for c, e, s in see("open_")])
            f["gaps"], f["wait"] = len(gaps), defaultdict(float)
            for s, e, who in see("waits"):
                for x, y in gaps: f["wait"][who] += max(0.0, min(e, y) - max(s, x))

    def mean(self, frames, table, name):
        return sum(f[table].get(name, 0) for f in frames) / len(frames) * (1000 if table in ("share", "own", "wait") else 1)

    def cost(self):
        """What timing did to the frames: each timed block against the untimed blocks on both sides of it."""
        blocks = []
        for on, r in self.order:
            if not blocks or blocks[-1][0] != on: blocks.append((on, []))
            blocks[-1][1].append(r)
        out = {}
        for k in ("wall_ms", "ugpu_ms", "enc", "bar"):
            d = [st.median(r[k] for r in b[1]) - (st.median(r[k] for r in a[1]) + st.median(r[k] for r in c[1])) / 2
                 for a, b, c in zip(blocks, blocks[1:], blocks[2:]) if b[0] and min(len(a[1]), len(b[1]), len(c[1])) >= 5]
            if len(d) >= 3: out[k] = (st.fmean(d), st.stdev(d) / len(d) ** 0.5)
        return out

    def head(self):
        w = lambda fs: st.fmean(f["row"]["wall_ms"] for f in fs)
        print(f"{self.tag}: {len(self.frames)} frames timed; the slowest {len(self.slow)} take {w(self.slow):.1f} ms, the median ones {w(self.median):.1f} ms")
        print(f"  passes without a time: {self.lost} of {self.all}; clocks matched to {self.clock_err * 1000:.3f} ms")
        cost = self.cost()
        print("  what timing costs a frame (timed blocks - untimed neighbours): " +
              (", ".join(f"{k} {m:+.2f} +/- {2 * e:.2f}" for k, (m, e) in cost.items()) if cost else "NOT KNOWN, too few untimed blocks"))


def show(r, top):
    r.head()
    names = {n for f in r.slow + r.median for n in f["share"]}
    slow, med = ({n: r.mean(fs, "share", n) for n in names} for fs in (r.slow, r.median))
    passes = sorted(names - set(IDLE), key=lambda n: -slow[n])
    print(f"\n{'slow ms':>8} {'median':>8} {'more':>7} {'own ms':>7} {'passes':>6} {'calls':>7}  pass")
    line = lambda n, s, m, tail: print(f"{s:8.2f} {m:8.2f} {s - m:+7.2f} {tail}  {n}")
    for n in passes[:top]:
        line(n, slow[n], med[n], f"{r.mean(r.slow, 'own', n):7.2f} {r.mean(r.slow, 'count', n):6.1f} {r.mean(r.slow, 'calls', n):7.0f}")
    blank = " " * 22
    if rest := passes[top:]: line(f"{len(rest)} more passes", sum(slow[n] for n in rest), sum(med[n] for n in rest), blank)
    line("ALL PASSES", sum(slow[n] for n in passes), sum(med[n] for n in passes), blank)
    for n in IDLE: line(n, slow.get(n, 0), med.get(n, 0), blank)
    line("FRAME", sum(slow.values()), sum(med.values()), blank)
    g = lambda fs: st.fmean(f["gaps"] for f in fs)
    print(f"\n  gaps with nothing submitted: {g(r.slow):.1f} a slow frame, {g(r.median):.1f} a median one")
    who = {n for f in r.slow + r.median for n in f["wait"]}
    print("\nCPU threads blocked while nothing was submitted (ms a frame; threads overlap, and idle workers are listed too)")
    for n in sorted(who, key=lambda n: -r.mean(r.slow, "wait", n))[:15]:
        print(f"{r.mean(r.slow, 'wait', n):8.2f} {r.mean(r.median, 'wait', n):8.2f} {r.mean(r.slow, 'wait', n) - r.mean(r.median, 'wait', n):+7.2f}  {n}")
    if not who: print("  none seen (needs xn_bench.py run --passes --waits)")
    print("\nCPU counters of frames.tsv (ms a frame, all threads)")
    for k in CPU:
        s, m = (st.fmean(f["row"].get(k, 0) for f in fs) for fs in (r.slow, r.median))
        if s or m: print(f"{s:8.2f} {m:8.2f} {s - m:+7.2f}  {k}")


def lineup(a, b, na, nb, top):
    names = sorted(set(a) | set(b), key=lambda n: -abs(b.get(n, 0) - a.get(n, 0)))
    print(f"\n{na[:10]:>10} {nb[:10]:>10} {'B - A':>8}  pass")
    cell = lambda d, n: f"{d[n]:10.2f}" if n in d else f"{'-':>10}"
    for n in names[:top]: print(f"{cell(a, n)} {cell(b, n)} {b.get(n, 0) - a.get(n, 0):+8.2f}  {n}")
    print(f"{sum(a.values()):10.2f} {sum(b.values()):10.2f} {sum(b.values()) - sum(a.values()):+8.2f}  TOTAL")


def gfx_hash(data):
    """gfxHash of src/gfx/gfx_device.c: our name for a guest shader."""
    h, m, whole = 0xCBF29CE484222325, (1 << 64) - 1, len(data) & ~7
    for i in range(0, whole, 8):
        h = (h ^ int.from_bytes(data[i:i + 8], "little")) * 0x100000001B3 & m
        h ^= h >> 29
    for x in data[whole:]: h = (h ^ x) * 0x100000001B3 & m
    return f"{h:016x}"


def winmac(tag, root=None):
    """GPU ms a frame by pass, from the five-second reports of WINMAC_METAL_GPU_TIMES=1. They hold sums only: no single
    frame, no gaps, render passes by size alone. Its shader names are BLAKE3; the containers it leaves on disk with
    WINMAC_SPILL_SHADERS=1 give ours. A name we cannot give stays "winmac:<hash>" and lines up with nothing."""
    root = root or bench.ROOT
    R = root / "runs/winmac" / tag
    lo, hi = map(int, re.search(r"window_unix_ms=(\d+)\.\.(\d+)", (R / "run.txt").read_text()).groups())
    with open(R / "frames.csv", newline="") as f:
        ms = [float(r["interval_ms"]) for r in csv.DictReader(f) if None not in r.values() and lo < int(r["unix_ms"]) <= hi]
    reports, shader = [], {"0xacce10": "rt"}             # their number for building ray tracing structures
    for line in re.sub(r"\x1b\[[0-9;]*m", "", (R / "winmac.log").read_text(errors="replace")).split("\n"):
        if m := re.search(r"compute pipeline made handle=(0x\w+) shaders=\[compute (\w+)", line): shader[m[1]] = m[2]
        elif "gpu times (5 s" in line: reports.append(defaultdict(float))
        elif reports and "render passes by size" in line:
            for size, t in re.findall(r"(\d+x\d+) \d+ passes \d+ draws (\d+) ms", line): reports[-1][f"render {size}"] += float(t)
        elif reports and (m := re.search(r"by pipeline (0x\w+): ([\d.]+) ms", line)):
            reports[-1]["compute " + shader.get(m[1], m[1])] += float(m[2])
    # The run stops about two seconds after the window: drop the last report, take the ones that lie inside the window.
    use = reports[:-1][-max(1, (hi - lo) // 5000 - 1):]
    if not use or not ms: sys.exit(f"winmac/{tag}: no GPU time reports or no frames; was WINMAC_METAL_GPU_TIMES=1 set?")
    frames, out, named = len(use) * 5000 / st.fmean(ms), defaultdict(float), 0
    for rep in use:
        for n, t in rep.items(): out[n] += t / frames
    done, boxes = {}, next((root / "refs/winmac-cache").glob("**/shader-containers"), root / "none")
    for n, t in out.items():
        kind, name = n.split(" ", 1)
        files = list((boxes / name[:2]).glob(name + "*.bin")) if kind == "compute" else []
        named += bool(files)
        done[n if kind == "render" else "rt" if name == "rt" else f"compute {gfx_hash(files[0].read_bytes())}" if files else f"compute winmac:{name}"] = t
    print(f"winmac/{tag}: {len(use)} reports of 5 s, {st.fmean(ms):.1f} ms a frame; {named} of {sum(n[0] == 'c' for n in out)} compute shaders have our name")
    return done


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("a"); p.add_argument("b", nargs="?"); p.add_argument("--top", type=int, default=30)
    o = p.parse_args()
    a = Run(o.a)
    if not o.b: return show(a, o.top)
    a.head()
    if o.b.startswith("winmac/"):
        theirs, ours = winmac(o.b[7:]), defaultdict(float)
        for n in {n for f in a.frames for n in f["own"]}:      # they count a clear as a render pass
            ours[" ".join(n.replace("clear ", "render ").split(" ")[:2]) if n.startswith(("render ", "clear ")) else n] += a.mean(a.frames, "own", n)
        print("\nmean of all frames, full length of each pass (overlaps counted twice); render passes by size")
        return lineup(ours, theirs, "xnative", "winmac", o.top)
    b = Run(o.b); b.head()
    for what, x, y in (("slowest frames", a.slow, b.slow), ("median frames", a.median, b.median)):
        print(f"\n{what}")
        lineup(*({n: r.mean(fs, "share", n) for n in {n for f in fs for n in f["share"]}} for r, fs in ((a, x), (b, y))), o.a, o.b, o.top)


if __name__ == "__main__":
    main()
