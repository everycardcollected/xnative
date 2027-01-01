#!/usr/bin/env python3
"""Run a hard scene in the game, check that the run counts, and report frame times.

  xn_bench.py run <tag> [--scene spin] [--bin LAUNCHER] [--cache DIR] [--pack DIR] [--env K=V ...] [--untimed [--alone]] [--cold] [--hidden] [--thumbs] [--passes [--waits]] [-- flags]
  xn_bench.py report <tag> [...]      numbers and validity of finished runs
  xn_bench.py compare <A tags,> <B tags,>   B against A, with the run-to-run spread

A scene is a command file for the game, scenes/<name>.txt (include/xn_control.h): "# save NAME" names its save in data/saves,
and the frames between "label timed" and "label done" are measured. Output: <main checkout>/runs/bench/<tag>/.
--passes times every GPU pass in alternate blocks of 32 frames, for xn_passes.py; such a run is no benchmark. --waits also logs every wait over 0.2 ms of the
game's threads: 40 lines a frame, 100 to 480 MB a run.
The game runs in a visible window. Without one it skips drawing the final picture to the screen and macOS may slow it down
(xnative_run.m asks for full speed only with a window), so a --hidden run never counts as a timing.
A timed run holds the machine lock (xn_lock.py bench); --untimed (cache warming, pictures) holds only the GPU.
"""
import argparse, ctypes, json, os, re, statistics as st, subprocess, sys, threading, time
from pathlib import Path
import xn_gpustate

HERE = Path(__file__).resolve().parent
ROOT = Path(subprocess.run(["git", "-C", str(HERE), "rev-parse", "--path-format=absolute", "--git-common-dir"],
                           check=True, capture_output=True, text=True).stdout.strip()).parent
RUNS = ROOT / "runs/bench"
D3 = 50                              # a 3D frame has at least this many draws (xn_prof.c)
BOOT_S, STALL_S = 420, 120           # give up when no 3D frame comes, or when frames stop
HANG_S = 15                          # no frame for this long in play: note where every thread waits
# --cold, for filling the shader cache: a frame may wait minutes for new shaders. The game's own stall check (+0x23cf683) then ends
# its thread, but the game plays on, so only a very long stop counts.
COLD_S = 900
QUIET_CORES, BUSY_CORES, QUIET_WAIT_S = 2, 4, 240     # start a timed run below the first; other programs' mean while timing (2.3 to 3.7 on a quiet Mac: the window server, the kernel, Metal's compiler)
BACK_CORES = 6      # so much work at background priority (helpers started with taskpolicy -b) is left out of both counts: it runs behind everything else, and a timed run was refused because of it on 1 January 2027
LIBC = ctypes.CDLL(None)
LIBC.mach_host_self.restype = ctypes.c_uint32; HOST = LIBC.mach_host_self()
MEMSIZE = os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES")
MAC_MAX_PCT, MEM_EVERY_S = 92, 0.25      # of the whole Mac's memory; at 95% everything on the machine crawls
RSS_MAX_GB, MAX_S = 39, 1500       # stop before the Mac runs out of memory (48 GB); nothing we run needs 25 minutes


def out(*cmd):
    return subprocess.run(cmd, capture_output=True, text=True).stdout


def busy_cores_total():
    """CPU seconds all processors together have spent working since the Mac started."""
    ticks, n = (ctypes.c_uint32 * 4)(), ctypes.c_uint32(4)       # user, system, idle, nice; HOST_CPU_LOAD_INFO is 3
    LIBC.host_statistics(LIBC.mach_host_self(), 3, ticks, ctypes.byref(n))
    return (ticks[0] + ticks[1] + ticks[3]) / 100


def cpu_seconds(pid):
    """CPU seconds one process has used, None when it is gone."""
    t = out("ps", "-o", "time=", "-p", str(pid)).strip()
    return sum(float(x) * 60 ** i for i, x in enumerate(reversed(t.split(":")))) if re.fullmatch(r"[\d:.]+", t) else None


class Others:
    """How many cores everything but one process keeps busy, since the last call. Counts programs that came and went too."""
    def __init__(self, pid=None):
        self.pid, self.last = pid, None
        self.cores()

    def cores(self):
        now = (time.time(), busy_cores_total(), cpu_seconds(self.pid) if self.pid else 0)
        was, self.last = self.last, now
        if was and None in (now[2], was[2]): return None          # the game has just ended
        return max(0, (now[1] - was[1]) - (now[2] - was[2])) / max(0.1, now[0] - was[0]) if was else 0


def background(text=None):
    """Cores that programs at background priority (4 and below) use now, at most BACK_CORES."""
    rows = [l.split() for l in (out("ps", "-Aceo", "pri=,pcpu=") if text is None else text).splitlines()]
    return min(BACK_CORES, sum(float(r[1]) for r in rows if len(r) == 2 and int(r[0]) <= 4) / 100)


def busiest():
    rows = [l.split(None, 2) for l in out("ps", "-Aceo", "pcpu=,pid=,comm=", "-r").splitlines()[:8]]
    return ", ".join(f"{r[2]} ({r[1]}) {float(r[0]) / 100:.1f}" for r in rows if len(r) == 3 and float(r[0]) >= 20)


def quiet(cmd):
    """Runs inside the lock: waits until the rest of the Mac is quiet, then becomes the command."""
    others, end = Others(), time.time() + QUIET_WAIT_S
    while True:
        time.sleep(5)
        back = background(); now = max(0, others.cores() - back)
        if now <= QUIET_CORES: break
        if time.time() > end:
            sys.exit(f"[QUIET] not started: other programs still use {now:.1f} cores: {busiest()}")
        print(f"[QUIET] waiting, other programs use {now:.1f} cores, background work {back:.1f}: {busiest()}", flush=True)
    print(f"[QUIET] other programs use {now:.1f} cores, background work {back:.1f}", flush=True)
    os.execv(cmd[0], cmd)


def largest(n=3):
    """The processes with the most memory, compressed and swapped parts included: [GB, pid, name]."""
    all_ = []
    for l in out("ps", "-axo", "pid=,comm=").splitlines():
        pid, name = l.split(None, 1)
        buf = (ctypes.c_uint64 * 64)()
        if LIBC.proc_pid_rusage(int(pid), 2, buf) == 0: all_.append([round(buf[9] / 1e9, 1), int(pid), name.rsplit("/", 1)[-1]])   # ri_phys_footprint
    return sorted(all_, reverse=True)[:n]


def machine():
    """What else could slow a run: power, heat, load, swap."""
    swap = re.search(r"used = ([\d.]+)M", out("sysctl", "-n", "vm.swapusage"))
    speed = re.search(r"CPU_Speed_Limit\s*=\s*(\d+)", out("pmset", "-g", "therm"))
    vm = out("vm_stat")
    def pages(what):
        m = re.search(rf"Pages {what}:\s+(\d+)", vm)
        return round(int(m[1]) * 16384 / 1e9, 2) if m else -1
    outs, packed = re.search(r"Swapouts:\s+(\d+)", vm), re.search(r"occupied by compressor:\s+(\d+)", vm)
    return {"t": time.time(), "ac": "AC Power" in out("pmset", "-g", "batt"), "speed": int(speed[1]) if speed else 100,
            "load": os.getloadavg()[0], "swap_mb": float(swap[1]) if swap else 0, "swapouts": int(outs[1]) if outs else 0,
            "swapins": int(re.search(r"Swapins:\s+(\d+)", vm)[1]) if "Swapins:" in vm else 0,
            "compressed_gb": round(int(packed[1]) * 16384 / 1e9, 2) if packed else 0,
            "free_gb": pages("free"), "wired_gb": pages("wired down"), "inactive_gb": pages("inactive"),
            "heat": xn_gpustate.heat(), "gpu_states": xn_gpustate.states()}   # the GPU's clock steps since the last sample


def vm_now():
    """[memory in use in percent, pages swapped out, pages swapped in] since the Mac started. In use: what can't be dropped, so wired,
    compressed and programs' own. A system call, not vm_stat: four times a second must not disturb a timed run."""
    v, n = (ctypes.c_uint32 * 128)(), ctypes.c_uint32(38)                        # struct vm_statistics64, 38 words
    if LIBC.host_statistics64(HOST, 4, v, ctypes.byref(n)): return [0.0, 0, 0]
    big = lambda w: v[w] | v[w + 1] << 32                                        # words: 3 wired, 22 purgeable, 28 swapins, 30 swapouts, 32 compressor, 35 anonymous
    return [(v[3] + v[32] + max(0, v[35] - v[22])) * 16384 * 100 / MEMSIZE, big(30), big(28)]


class Memory(threading.Thread):
    """Watches the whole Mac's memory during a flight and asks the game to stop, by its stop file, at MAC_MAX_PCT. A thread of its own:
    the loop in run() looks every 2 s or slower, and the memory can rise by 5% in half a second."""
    def __init__(self, stop, read=vm_now):
        super().__init__(daemon=True); self.stop, self.read, self.why, self.over = stop, read, None, threading.Event()
        self.first = self.last = read(); self.peak = self.first[0]
    def run(self):
        while not self.over.wait(MEM_EVERY_S):
            self.last = self.read(); self.peak = max(self.peak, self.last[0])
            if self.last[0] >= MAC_MAX_PCT and not self.why:
                self.why = f"the Mac's memory was {self.last[0]:.0f}% full (the limit is {MAC_MAX_PCT}%)"
                self.stop.touch()
    def result(self):
        self.over.set()
        mb = lambda i: round((self.last[i] - self.first[i]) * 16384 / 1e6)
        return {"peak_pct": round(self.peak, 1), "swapped_out_mb": mb(1), "swapped_in_mb": mb(2)}


def sample_threads(pid, to):
    """Where every thread of a game that no longer draws is waiting. Only reads; the game goes on."""
    subprocess.run(["/usr/bin/sample", str(pid), "2", "-mayDie", "-file", str(to)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=60)


def wrong_ids(a):
    """Names both shader ids when the program looks for shaders under another id than the cache was filled with (then it would compile
    hundreds of them in the game slot, and the game stops itself). "" when they match or the cache does not say."""
    cache = Path(a.cache)
    prog = Path(a.bin).with_name("xnative_run").read_bytes()
    if a.pack and "XNATIVE_FIXED_SHADERS=0" not in a.env:
        ends = ("-own", "-number", "-fixed") if b"shader_pack=none stages_only=" in prog else ("-fixed",)
        if not cache.name.endswith(ends):
            for end in ends:
                candidate = cache.with_name(cache.name + end)
                if candidate.exists(): cache = candidate; break
    try: stamp = json.loads((cache / "precompile_stamp.json").read_text())
    except (OSError, ValueError):
        print(f"shader ids not checked: no precompile_stamp.json in {cache}", flush=True); return ""
    want = [stamp.get("gpuc_build_id", ""), stamp.get("msc_build_id", "")]
    if all(w and w.encode() in prog for w in want): return ""
    has = [x.decode() for x in re.findall(rb"(?<![0-9a-f])[0-9a-f]{64}(?=\0)", Path(a.bin).read_bytes())]
    return (f"the program's shader ids are not the cache's\n  program {a.bin}: {' '.join(has) or 'none found'}\n  cache   {cache}: {' '.join(want)}\n"
            "  Not changed on purpose? Delete build/gpuc_build_id.h and build again (runs/BRIEF.md, Shader ids). Changed on purpose: --other-shader-ids")


def fit(a):
    """Older programs need a pack that reads the same object numbers as the game writes."""
    prog = Path(a.bin).with_name("xnative_run").read_bytes()
    if b"shader_pack=none stages_only=" in prog:
        a.pack = a.pack or "none"
        return ""
    new = b"pack_number.json" in prog
    packs = ROOT / "data/shader-packs"
    if not a.pack: a.pack = str(packs / (("r87_9_number" if (packs / "r87_9_number").is_dir() else "r87_8_number") if new else "r87_7_lanes"))   # 9: with the corrected light probe rays
    number = (Path(a.pack) / "pack_number.json").exists()
    if a.pack != "none" and not new and (number or Path(a.pack).name.endswith("_number")) and b"[RT_PLACES_ON]" not in prog:
        return f"{a.bin} has no RT_PLACES: with {Path(a.pack).name} its ray shaders would look up the wrong objects. Leave --pack out, or use r87_7_lanes"
    if number and not new: return f"{a.bin} does not know pack_number.json, the list of {Path(a.pack).name}"
    if number and "XNATIVE_FIXED_SHADERS=0" not in a.env and Path(a.cache).resolve() in (ROOT / "caches/xnative-fixed", ROOT / "caches/xnative"): a.cache = str(ROOT / "caches/xnative-number")
    return ""


def run(a, extra):
    R = RUNS / a.tag
    if not a.question.strip(): sys.exit("refused: say which question this run answers (--question \"...\"); if a log can answer it, don't start the game")
    # An experiment that draws with buffers that were never filled; it may freeze the whole Mac.
    if "XNATIVE_NO_GPU" in os.environ or any(kv.split("=")[0] == "XNATIVE_NO_GPU" for kv in a.env):
        sys.exit("refused: XNATIVE_NO_GPU is set")
    for switch, why in {"XNATIVE_PASS_PROF_MODE=split": "split pass timing hung the GPU (ideas-split-1)",
                        "XNATIVE_MTL4_FWD_PROGRESS=2": "may hang the GPU: some shaders wait for another thread",
                        "XNATIVE_MTL4_CONTENTION_RELIEF=1": "may hang the GPU: some shaders wait for another thread"}.items():
        if switch in a.env: sys.exit(f"refused: {switch} {why}")
    if (R / "log.txt").exists():
        sys.exit(f"{R} already has a run; pick another tag")
    if why := fit(a): sys.exit("refused: " + why)
    if not (a.cold or a.other_shader_ids) and (why := wrong_ids(a)): sys.exit("refused: " + why)
    R.mkdir(parents=True, exist_ok=True)
    script = (HERE / "scenes" / f"{a.scene}.txt").read_text()
    (R / "control.txt").write_text(script)
    save = ROOT / "data/saves" / re.search(r"^# save (\S+)", script, re.M)[1]
    keys = ",".join(f"{f}:A:60" for f in range(3000, 300000, 1500))   # past the start screens; the script owns the pad after
    # The copies of shader archives on the internal drive: 8 GB, the program's own limit before version 77, holds a fifth of them. The rest stays in memory
    # once opened, and a game with the old limit deletes the copies of the others.
    env = {"XNATIVE_CONTROL": str(R / "control.txt"), "XNATIVE_STOP_FILE": str(R / "stop"), "XNATIVE_ARCHIVE_MMAP_MIRROR_MB": "40960", **dict(kv.split("=", 1) for kv in a.env)}
    if a.passes:
        env = {"XNATIVE_PASS_TRACE": str(R / "passes.tsv"), **({"XNATIVE_GAP_DIAG": "200"} if a.waits else {}), **env}
    # The launcher decides the flags (the same code path as play) and prints them into the log; it becomes xnative_run.
    cmd = [a.bin, "--run", "--profile", "bench", "--set", f"cache_dir={a.cache}", "--set", f"shader_pack={a.pack}",
           "--set", f"save_dir={save}", "--set", f"console={a.console}", *(x for v in a.set for x in ("--set", v)), *(x for k, v in env.items() for x in ("--env", f"{k}={v}")),
           "--", "--temp", str(R / "t_drive"), "--frames-tsv", str(R / "frames.tsv"), "--counters-file", str(R / "counters.json"), "--keys", keys]
    cmd += ["--headless" if a.hidden else "--window"]
    if a.thumbs:
        cmd += ["--thumbs", str(R / "thumbs.bin")]
    cmd += extra
    src = Path(a.bin).resolve().parent.parent
    meta = {"tag": a.tag, "question": a.question, "scene": a.scene, "timed": not (a.untimed or a.hidden or a.cold), "hidden": a.hidden, "passes": a.passes, "cmd": cmd, "commit": out("git", "-C", str(src), "rev-parse", "--short", "HEAD").strip(),
            "dirty": bool(out("git", "-C", str(src), "status", "--porcelain", "-uno").strip()), "bin_mtime": os.path.getmtime(Path(a.bin).with_name("xnative_run")), "samples": []}
    full = {k: v for k, v in os.environ.items() if not k.startswith("XNATIVE_")}
    lock = [sys.executable, str(ROOT / "runs/bin/xn_lock.py"), "gpu" if (a.untimed or a.cold) and not a.alone else "bench", "--"]
    if not (a.untimed or a.cold):
        lock += [sys.executable, str(HERE / "xn_bench.py"), "quiet", "--"]
    with open(R / "log.txt", "wb") as log:
        p = subprocess.Popen(lock + cmd, env=full, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT)
        subprocess.Popen(["caffeinate", "-dis", "-w", str(p.pid)])     # neither the display nor the Mac sleeps until it ends
    tsv, began, size, moved, why, mem = R / "frames.tsv", None, 0, time.time(), None, None
    n3d, tail, pos, RSS, rss, game, sampled = 0, "", 0, None, 0, [], None
    while p.poll() is None:
        time.sleep(2)
        if not tsv.exists():
            continue                      # still waiting for the lock, or starting
        if not began:
            began = time.time(); mem = Memory(R / "stop"); mem.start()
            game = out("pgrep", "-P", str(p.pid)).split()          # the launcher and the game are one process
            others = Others(int(game[0]) if game else None)
        t0 = time.time()
        with open(tsv) as f:
            f.seek(pos); chunk = tail + f.read(); pos = f.tell()
        tail_bytes(R / "log.txt", 1)
        if time.time() - t0 > 2:           # the drive did not answer, or the whole Mac stood still; the game stands still with it
            meta.setdefault("blocked_reads", []).append([round(t0, 1), round(time.time() - t0, 1)])
            print(f"{a.tag}: reading the game's files took {time.time() - t0:.1f} s: the drive or the Mac stood still, not the game alone", flush=True)
        lines = chunk.split("\n"); tail = lines.pop()
        new = sum(1 for l in lines if (c := l.split("\t", 2))[0].isdigit() and int(c[1]) >= D3)
        if lines:
            moved = time.time()
            cells = lines[-1].split("\t")
            if RSS is None and "rss_gb" in lines[0]: RSS = lines[0].split("\t").index("rss_gb")
            if RSS is not None and len(cells) > RSS and cells[RSS][:1].isdigit(): rss = float(cells[RSS])
        n3d += new
        if not meta["samples"] or time.time() - meta["samples"][-1]["t"] >= 6:
            used, back = others.cores(), background()
            meta["samples"].append(machine() | {"f3d": n3d, "others": None if used is None else max(0, used - back), "background": back, "largest": largest()})
        quiet_s = time.time() - moved
        if game and n3d and not a.cold and sampled != moved and quiet_s > HANG_S:   # once per standstill, before any watchdog acts
            sampled = moved
            try: sample_threads(game[0], R / f"threads-{n3d}.txt")
            except (OSError, subprocess.SubprocessError) as e: print("no thread sample:", e, flush=True)
        if not a.cold and b"GUEST_THREAD_DIED" in tail_bytes(R / "log.txt"):
            why = "a game thread crashed"
        elif script_stopped(R / "log.txt"):
            why = "the script stopped at a line the game refused"      # there is nothing left to do
        elif not n3d and time.time() - began > (COLD_S if a.cold else BOOT_S):
            why = "no gameplay in time"
        elif time.time() - moved > (COLD_S if a.cold else STALL_S):
            why = "frames stopped"
        elif rss > RSS_MAX_GB:
            why = f"the game used {rss:.0f} GB, close to all of the Mac's memory"
        elif mem.why:
            why = mem.why
        elif time.time() - began > MAX_S:
            why = "ran too long"
        if why:
            (R / "stop").touch()          # the clean exit; never kill it, a killed GPU process leaks memory
            break
    meta["rc"] = p.wait()
    if mem: meta["memory"] = mem.result()
    meta["stopped"], meta["wall_s"] = why or (mem and mem.why), round(time.time() - (began or time.time()), 1)
    (R / "meta.json").write_text(json.dumps(meta, indent=1))
    return report([a.tag])


def tail_bytes(path, n=65536):
    with open(path, "rb") as f:
        f.seek(max(0, os.path.getsize(path) - n)); return f.read()


def script_stopped(path):
    """The control script met a bad line, or its scene failed (xnative_control.inc): it will never reach its "quit"."""
    return bool(re.search(rb"\[CONTROL\] [^\n]*(BAD LINE|the scene failed), the script stops", tail_bytes(path, 1 << 20)))


def pct(v, p):
    v = sorted(v); return v[min(len(v) - 1, int(p / 100 * len(v)))]


def compiled_while_timing(log):
    """Growth of the [CACHE hb] compiled total from the last line before "label timed" to the first after "label done"."""
    count = lambda text: [int(x) for x in re.findall(r"\[CACHE hb\].*? compiled=(\d+)", text)]
    before, _, rest = log.partition(" label timed")
    during, _, after = rest.partition(" label done")
    start = count(before)[-1:] or count(during)[:1]
    end = count(after)[:1] or count(during)[-1:]
    return end[0] - start[0] if start and end else 0


def load(tag):
    R = RUNS / tag
    meta = json.loads((R / "meta.json").read_text())
    lines = (R / "frames.tsv").read_text().split("\n")
    head = lines[0].split("\t")
    every = [dict(zip(head, map(lambda x: float(x or 0), l.split("\t")))) for l in lines[1:] if l.count("\t") == len(head) - 1]
    log = (R / "log.txt").read_text(errors="replace")
    at = {m[2]: int(m[1]) for m in re.finditer(r"\[CONTROL\] f3d=(\d+) line=\d+ label (\S+)", log)}
    first, last = at.get("timed", 1 << 60), at.get("done", 1 << 60)
    world = [r for r in every if r["d"] >= D3]
    rows = world[first:last]
    meta["over_1s_untimed"] = sum(r["wall_ms"] > 1000 for r in world[:first] + world[last:])
    used = [x["others"] for x in meta["samples"] if x["f3d"] > first and x.get("others") is not None]
    meta["other_cores"] = st.fmean(used) if used else None
    bad = []
    if meta["stopped"]: bad.append(meta["stopped"])
    if meta["rc"]: bad.append(f"exit code {meta['rc']}")
    if "done" not in at: bad.append("the script did not finish")
    if "GUEST_THREAD_DIED" in log: bad.append("a game thread crashed")
    if "[FSR4] mode=" not in log or re.search(r"\[FSR4\].*(using MetalFX|unavailable)", log):
        bad.append("not upscaled with FSR 4 (build with XNATIVE_BUILD_FSR4=1)")
    if "[EXIT_DRAIN]" not in log: bad.append("no clean GPU drain")
    if meta.get("passes"): bad.append("pass times were on")
    if len(rows) < 300: bad.append(f"only {len(rows)} timed frames")
    if meta["timed"]:
        s = [x for x in meta["samples"] if x["f3d"] >= first]
        if not s: bad.append("no machine samples while timing")
        else:
            if not all(x["ac"] for x in s): bad.append("on battery")
            if meta["other_cores"] is None: bad.append("other programs' CPU use was not measured")
            elif meta["other_cores"] > BUSY_CORES: bad.append(f"other programs used {meta['other_cores']:.1f} cores")
            if min(x["speed"] for x in s) < 100: bad.append("the CPU was throttled")
            if any(s[-1].get(k, 0) - s[0].get(k, 0) > 3200 for k in ("swapouts", "swapins")): bad.append("the Mac was swapping")   # 50 MB of 16 KB pages
        # Any shader compiled while timing spoils it.
        cold = compiled_while_timing(log)   # frames.tsv's pso_cnt also counts pipelines loaded from the cache
        if cold: bad.append(f"shaders still compiling ({cold:.0f} while timing)")
        if left_out(rows): bad.append(f"{left_out(rows):.0f} draws left out" if left_out(rows) > 0 else "this build does not count draws left out")
        if rows and rows[-1]["exec_fault"] > rows[0]["exec_fault"]: bad.append("GPU faults")     # a running total
    else:
        bad.append("untimed")
    return meta, rows, bad


def numbers(rows):
    w, g = [r["wall_ms"] for r in rows], [r["ugpu_ms"] for r in rows]
    m = lambda k: st.fmean(r[k] for r in rows)
    return {"frames": len(rows), "fps": 1000 / st.fmean(w), "wall_p50": pct(w, 50), "wall_p95": pct(w, 95), "wall_p99": pct(w, 99),
            "wall_max": max(w), "over_1s": sum(x > 1000 for x in w),
            "within_34": 100 * sum(x <= 34 for x in w) / len(w), "gpu_mean": st.fmean(g), "gpu_p95": pct(g, 95),
            "draws": m("d"), "conv_jobs": m("tex_conv_jobs"), "pso": sum(r["pso_cnt"] for r in rows), "drops": rows[-1]["drops"] - rows[0]["drops"],
            "left_out": left_out(rows), "mtl_gb": max(r["mtl_gb"] for r in rows)}


def left_out(rows):
    """Draws not shown because their pipeline was not ready: such frames look cheaper than they are. -1: not counted by that build."""
    return sum(r["skip_draws"] + r["skip_legacy"] for r in rows) if rows and "skip_draws" in rows[0] else -1


def split(rows):
    """Where a typical and a slow frame's time goes: the middle tenth and the slowest twentieth by wall time."""
    by = sorted(rows, key=lambda r: r["wall_ms"]); n = len(by)
    side = {"typical": by[int(n * .45):int(n * .55)], "slow": by[-max(1, n // 20):]}
    col = {"wall": lambda r: r["wall_ms"], "gpu": lambda r: r["ugpu_ms"], "gpu_idle": lambda r: max(0, r["wall_ms"] - r["ugpu_ms"]),
           "present_thread_cpu": lambda r: r["render_cpu_ms"], "game_cpu": lambda r: r["guest_cpu_ms"], "gpu_wait": lambda r: r["gpu_wait_ms"],
           "tex_conv_cpu": lambda r: r["tex_conv_ms"], "shader_wait": lambda r: r["pso_ms"], "cmd_bufs": lambda r: r["gpu_cnt"],
           "encoders": lambda r: r["enc"], "barriers": lambda r: r["bar"], "draws": lambda r: r["d"]}
    return {k: {c: st.fmean(map(f, v)) for c, f in col.items()} for k, v in side.items()}


def alarms(log):
    """The run's own list of faults that nothing else reports ([ALARM] lines at its end). A warning, never a reason to refuse a run."""
    at = log.rfind("[ALARMS] ")
    if at < 0: return ["alarms: not in this build, or the run ended before they were printed"]
    got = re.findall(r"^\[ALARMS?\]( .*)$", log[at:], re.M)
    return ([f"WARNING, alarms:{got[0]}"] if not got[0].startswith(" 0 fired") else [f"alarms:{got[0]}"]) + ["  " + x for x in got[1:]]


ON_PURPOSE = re.compile(r"untimed$|pass times were on$|faults were planted on purpose|only \d+ timed frames$")
def asked_for(bad):
    """Not valid for timing, but only because the run was asked for that way: it has not failed. Few timed frames excuse nothing by themselves."""
    return any(x in bad for x in ("untimed", "pass times were on")) and all(ON_PURPOSE.match(x) for x in bad)


def report(tags):
    """Exit code 0: the runs are valid, or not timed on purpose. Whether one counts for times stands in the first line and in result.json."""
    ok = True
    for t in tags:
        meta, rows, bad = load(t)
        ok &= not bad or asked_for(bad)
        n = numbers(rows) | {"over_1s_untimed": meta["over_1s_untimed"], "other_cores": -1 if meta["other_cores"] is None else meta["other_cores"],
                               "compressed_gb": max((x.get("compressed_gb", -1) for x in meta["samples"]), default=-1)} if rows else {}
        print(f"{t}: {'VALID' if not bad else 'NOT VALID: ' + '; '.join(bad)}  [{meta['commit']}{'+' if meta['dirty'] else ''}]")
        print("   " + "  ".join(f"{k}={v:.1f}" for k, v in n.items()))
        if m := meta.get("memory"):
            swapped = m["swapped_out_mb"] + m["swapped_in_mb"]
            print(f"   memory: at most {m['peak_pct']}% of the Mac; swapped out {m['swapped_out_mb']} MB, in {m['swapped_in_mb']} MB during the flight"
                  + (" (SWAPPING: frame times may be off)" if swapped > 50 else ""))
        parts = split(rows) if rows else {}
        for k, v in parts.items():
            print(f"   {k:8}" + "  ".join(f"{c}={x:.1f}" for c, x in v.items()))
        print("\n".join("   " + x for x in alarms((RUNS / t / "log.txt").read_text(errors="replace"))))
        (RUNS / t / "result.json").write_text(json.dumps({"valid": not bad, "why": bad, **n, **parts}, indent=1))
    return 0 if ok else 1


def compare(a, b):
    sides = []
    for tags in (a, b):
        vals = []
        for t in tags.split(","):
            _, rows, bad = load(t)
            if bad: sys.exit(f"{t} does not count: {'; '.join(bad)}")
            vals.append(numbers(rows))
        sides.append(vals)
    for k in ("wall_p50", "wall_p95", "wall_p99", "gpu_mean", "gpu_p95", "fps", "draws", "conv_jobs", "mtl_gb"):
        x, y = ([v[k] for v in s] for s in sides)
        spread = max(max(x) - min(x), max(y) - min(y))
        d = st.fmean(y) - st.fmean(x)
        note = "one run a side: no spread" if min(len(x), len(y)) < 2 else "within noise" if abs(d) <= spread else "CLEAR"
        print(f"{k:10} {st.fmean(x):9.2f} -> {st.fmean(y):9.2f}  {d:+8.2f}  spread {spread:6.2f}  {note}")
    return 0


def main():
    argv = sys.argv[1:]
    cut = argv.index("--") if "--" in argv else len(argv)
    if argv[:2] == ["quiet", "--"]:
        return quiet(argv[2:])
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    s = p.add_subparsers(dest="what", required=True)
    r = s.add_parser("run"); r.add_argument("tag"); r.add_argument("--question", default="", help="which question this run answers; required"); r.add_argument("--scene", default="spin")
    r.add_argument("--bin", default=str(HERE.parent.parent / "build/xnative_launcher")); r.add_argument("--cache", default=str(ROOT / "caches/xnative"))
    r.add_argument("--pack", default="", help="shader pack folder; left out: the one that fits the program (fit)"); r.add_argument("--env", action="append", default=[]); r.add_argument("--set", action="append", default=[], metavar="NAME=VALUE", help="a launcher setting, such as display_res=1440p or upscaler=off"); r.add_argument("--console", choices=["seriesx", "seriess"], default="seriesx")
    r.add_argument("--waits", action="store_true"); r.add_argument("--untimed", action="store_true"); r.add_argument("--cold", action="store_true"); r.add_argument("--other-shader-ids", action="store_true", help="fly although the program names its shaders differently from the cache"); r.add_argument("--hidden", action="store_true"); r.add_argument("--alone", action="store_true", help="keep builds out of an untimed run too"); r.add_argument("--thumbs", action="store_true"); r.add_argument("--passes", action="store_true")
    q = s.add_parser("report"); q.add_argument("tags", nargs="+")
    c = s.add_parser("compare"); c.add_argument("a"); c.add_argument("b")
    a = p.parse_args(argv[:cut])
    return run(a, argv[cut + 1:]) if a.what == "run" else report(a.tags) if a.what == "report" else compare(a.a, a.b)


if __name__ == "__main__":
    sys.exit(main())
