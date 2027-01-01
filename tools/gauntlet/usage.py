#!/usr/bin/env python3
"""usage.py OUT.jsonl LOG [GAME]: beside a run of the gauntlet, what macOS itself counts, in the same way for every game: once a second the GPU time and processor cores of the game, of its
helpers (under Wine: its server and services; else its launcher), of the window server and of everything else, and the memory of game and helpers as Activity Monitor counts it ("Memory": what macOS can't just
throw away, with the GPU's part); every ten seconds swap, the power source and, on a laptop, the power the whole Mac drew (the charger chip's own sum); the thermal pressure; and when each "label X" of the route appeared in LOG ("up": the same in the clock of the shown pictures). GAME: regular expression for the program's name in ps;
of several such programs only the one whose arguments or environment name LOG's folder counts.
Ends when OUT.jsonl.stop is there, and then writes info.json beside OUT: machine, build, flags, settings (details.py). No names of other programs are written down. A sample costs about 60 ms of one core."""
import ctypes as C, ctypes.util, json, re, struct, subprocess, sys, time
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


def helpers(rows, game, mine, known={}):
    """Programs that belong to the game beside its own process: the same Wine folder, its child or its parent. Only by these names, so that no shell or measuring tool counts."""
    fold = {d[2].get("WINEPREFIX") for d in mine.values()} - {None}; up = {pp for p, pp, *_ in rows if p in mine}; H = set()
    for p, pp, _, n in rows:
        if p in mine or not re.match(game + "|wine|xnative|winmac", n): continue
        if fold and (p, n) not in known: d = details.program(int(p)); known[p, n] = d and d[2].get("WINEPREFIX")
        if pp in mine or p in up or known.get((p, n)) in fold: H.add(p)
    return H


LIB = C.CDLL(ctypes.util.find_library("c"))


def memory(pid):
    """Bytes of memory of a process of this user, "phys_footprint"; 0 when it is gone."""
    b = C.create_string_buffer(1024); return 0 if LIB.proc_pid_rusage(int(pid), 2, b) else struct.unpack_from("<Q", b.raw, 16 + 7 * 8)[0]


def swap():
    b, n = C.create_string_buffer(64), C.c_size_t(64); return None if LIB.sysctlbyname(b"vm.swapusage", b, C.byref(n), None, C.c_size_t(0)) else struct.unpack_from("<3Q", b.raw)[2]


def energy(text):
    """(sum of the whole Mac's power in mW, how many readings are in it), from the battery's own counters; they move once a minute."""
    v = [re.search(rf'"{k}"=(\d+)', text) for k in ("AccumulatedSystemLoad", "SystemLoadAccumulatorCount")]; return [int(m[1]) for m in v] if all(v) else None


def look(game, folder):
    g, c, held = defaultdict(int), defaultdict(float), 0
    rows = [l.split(None, 3) for l in run("ps", "-Aceo", "pid=,ppid=,cputime=,comm=").splitlines()]; mine = ours(rows, game, folder); beside = helpers(rows, game, mine)     # by number: the GPU's list calls a game under Wine "wine"
    who = lambda n, p: "game" if p in mine else "helpers" if p in beside else "screen" if n == "WindowServer" else "others"
    for l in run("ioreg", "-r", "-c", "AGXDeviceUserClient", "-d", "1", "-l").splitlines():
        if l.startswith("+-o"): held = 0
        elif '"AppUsage"' in l: held = sum(map(int, re.findall(r'"accumulatedGPUTime"=(\d+)', l)))
        elif m := re.search(r'"IOUserClientCreator" = "pid (\d+), ([^"]*)"', l): g[who(m[2], m[1]), m[1]] += held; held = 0
    for p, _, t, n in rows:
        s = 0.0; d, _, t = t.rpartition("-")
        for x in t.split(":"): s = s * 60 + float(x)
        c[who(n, p), p] = s + int(d or 0) * 86400
    return time.time(), g, c, mine, {"game": sum(map(memory, mine)), "helpers": sum(map(memory, beside))}


def main():
    if sys.argv[1] == "--find":   # usage.py --find LOG: the process of the game that belongs to this run, by the folder of its log
        for p in ours([l.split(None, 3) for l in run("ps", "-Aceo", "pid=,ppid=,cputime=,comm=").splitlines()], r"xnative_run|winmac", str(Path(sys.argv[2]).resolve().parent)): print(p)
        return
    out, log = Path(sys.argv[1]), Path(sys.argv[2]); game = sys.argv[3] if len(sys.argv) > 3 else r"xnative_run|winmac"
    stop, at, rest = Path(str(out) + ".stop"), 0, b""; seen, began = None, time.time(); folder = str(log.resolve().parent); was = look(game, folder); level = lambda: int((run("notifyutil", "-g", "com.apple.system.thermalpressurelevel").split() or ["0"])[-1])
    slow, rare = 0, {}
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
            row["heat"] = level()
            if now[3]: row["mem_gb"] = {k: round(v / 2**30, 3) for k, v in now[4].items()}
            if now[0] - slow >= 10:   # slow things; the rows between repeat only the power source
                slow = now[0]; rare = {"mains": "AC Power" in run("pmset", "-g", "batt")}; row["swap_mb"] = round((swap() or 0) / 2**20, 1)
                if e := energy(run("ioreg", "-rn", "AppleSmartBattery")): row["mac_mw"] = e
            row |= rare; f.write(json.dumps(row) + "\n"); f.flush(); was = now
    stop.unlink(missing_ok=True); details.write(out.parent, seen, log, began)


if __name__ == "__main__": main()
