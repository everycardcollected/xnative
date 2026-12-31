#!/usr/bin/env python3
"""usage.py OUT.jsonl LOG [GAME]: beside a run of the gauntlet, what macOS itself counts, in the same way for every game: once a second the GPU time and processor cores of the game, of the
window server and of everything else, the thermal pressure and the power source; and when each "label X" of the route appeared in LOG ("up": the same in the clock of the shown pictures). GAME: regular expression for the program's name in ps;
of several such programs only the one whose arguments or environment name LOG's folder counts.
Ends when OUT.jsonl.stop is there, and then writes info.json beside OUT: machine, build, flags, settings (details.py). No names of other programs are written down. A sample costs about 40 ms of one core."""
import json, re, subprocess, sys, time
from collections import defaultdict
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import details


def run(*c): return subprocess.run(c, capture_output=True, text=True, errors="replace").stdout


def ours(rows, game, folder, known={}):
    """The processes of the game that belongs to this run: another game may run beside it. Known by the run's folder in its arguments or environment. Under Wine every program is called "wine"; its first argument is its name."""
    for p, _, _, n in rows:
        if p in known or not re.match(game + "|wine", n) or not (d := details.program(int(p))): continue
        name = re.split(r"[\\/]", d[1][0])[-1] if n.startswith("wine") and d[1] else n
        if re.match(game, name) and re.search(re.escape(folder) + r"(?![\w.-])", "\0".join(d[1] + list(d[2].values())).replace("\\", "/")): known[p] = d
    return {p: known[p] for p, *_ in rows if p in known}


def look(game, folder):
    g, c, held = defaultdict(int), defaultdict(float), 0
    rows = [l.split(None, 3) for l in run("ps", "-Aceo", "pid=,ppid=,cputime=,comm=").splitlines()]; mine = ours(rows, game, folder)     # by number: the GPU's list calls a game under Wine "wine"
    who = lambda n, p: "game" if p in mine else "screen" if n == "WindowServer" else "others"
    for l in run("ioreg", "-r", "-c", "AGXDeviceUserClient", "-d", "1", "-l").splitlines():
        if l.startswith("+-o"): held = 0
        elif '"AppUsage"' in l: held = sum(map(int, re.findall(r'"accumulatedGPUTime"=(\d+)', l)))
        elif m := re.search(r'"IOUserClientCreator" = "pid (\d+), ([^"]*)"', l): g[who(m[2], m[1]), m[1]] += held; held = 0
    for p, _, t, n in rows:
        s = 0.0; d, _, t = t.rpartition("-")
        for x in t.split(":"): s = s * 60 + float(x)
        c[who(n, p), p] = s + int(d or 0) * 86400
    return time.time(), g, c, mine


def main():
    if sys.argv[1] == "--find":   # usage.py --find LOG: the process of the game that belongs to this run, by the folder of its log
        for p in ours([l.split(None, 3) for l in run("ps", "-Aceo", "pid=,ppid=,cputime=,comm=").splitlines()], r"xnative_run|winmac", str(Path(sys.argv[2]).resolve().parent)): print(p)
        return
    out, log = Path(sys.argv[1]), Path(sys.argv[2]); game = sys.argv[3] if len(sys.argv) > 3 else r"xnative_run|winmac"
    stop, at, rest = Path(str(out) + ".stop"), 0, b""; seen, began = None, time.time(); folder = str(log.resolve().parent); was = look(game, folder); level = lambda: int((run("notifyutil", "-g", "com.apple.system.thermalpressurelevel").split() or ["0"])[-1])
    with out.open("a") as f:
        while not stop.exists():
            time.sleep(.1)
            if log.exists():
                with log.open("rb") as h: h.seek(at); new = h.read()
                at += len(new); *lines, rest = (rest + new).split(b"\n")
                for l in lines:
                    if m := re.search(rb"\blabel ([\w.-]+)", l): t, up = time.time(), time.clock_gettime(time.CLOCK_UPTIME_RAW); f.write(json.dumps({"t": round(t, 3), "label": m[1].decode(), "up": round(up - (t - int(u[1]) / 1000 if (u := re.search(rb"unix_ms=(\d{13})", l)) else 0), 3)}) + "\n")
            if time.time() - was[0] < 1: f.flush(); continue
            now = look(game, folder); dt = now[0] - was[0]; row = {"t": round(now[0], 2), "s": round(dt, 2), "gpu_ms": defaultdict(float), "cores": defaultdict(float)}
            for name, i, unit in (("gpu_ms", 1, 1e6), ("cores", 2, 1)):
                for k, v in now[i].items(): row[name][k[0]] += max(0, v - was[i].get(k, v)) / unit / dt
                row[name] = {k: round(v, 2) for k, v in row[name].items()}
            if now[3]: seen = now[3][max(now[3], key=lambda p: now[2].get(("game", p), 0))]
            row["heat"] = level(); row["mains"] = "AC Power" in run("pmset", "-g", "batt"); f.write(json.dumps(row) + "\n"); f.flush(); was = now
    stop.unlink(missing_ok=True); details.write(out.parent, seen, log, began)


if __name__ == "__main__": main()
