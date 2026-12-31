#!/usr/bin/env python3
"""One GPU run at a time, and no builds while it runs.

  xn_lock.py bench [--timeout S] -- <command...>   a timed GPU run: nothing else on the GPU, and no builds
  xn_lock.py gpu   [--timeout S] -- <command...>   an untimed GPU run (cache, pictures, GPU tests): builds may go on
  xn_lock.py build [--timeout S] -- <command...>   shared: make, rustc, clang, heavy CPU tests
  xn_lock.py status

Kernel file locks in <main checkout>/runs/lock, shared by all worktrees. They vanish when the holder exits, so there is
never a stale lock to delete. Finished jobs are listed in jobs.tsv (builds) and gpu.tsv (what held the GPU). A waiting timed run blocks new builds, so builds cannot starve it. GPU runs take turns in
order of arrival; runs/lock/order.txt changes that: one piece of a command or folder per line, earlier lines go first,
everything else after them. Builds do the same, BUILDS at a time (BESIDE_GAME while a game runs), with runs/lock/build-order.txt; a build started by a
command that already holds the lock does not wait. A GPU command inherits the lock: if this wrapper dies while the game still drains, the lock stays held until the game is gone.
A flight of ours (xnative_launcher, its output in .../log.txt) lets the builds that run go on until its first scene label, if all of them can be paused; XN_LOCK_STRICT=1 doesn't.
Exit code: the command's own, or 75 if the lock was not free within --timeout.
"""
import argparse, ctypes, fcntl, json, os, re, signal, subprocess, sys, threading, time
from pathlib import Path


LONG_GPU_S = float(os.environ.get("XN_LOCK_LONG_S", 60))
BUILDS, BESIDE_GAME = 9, 3      # most use one to two cores, on 18, and under 1 GB; a running game itself keeps 7 to 9 cores busy
PAUSE_S = 15
MEM_GB = 6                       # a build or test that needs more than this has run away; the game alone takes up to 39 of 48
GAME_GB = 44                     # a game needs up to 40 GB downtown; past this it is asked to stop, never forced
WAIT_S = float(os.environ.get("XN_LOCK_WAIT_S", 30))      # how long such a game gets to follow its stop file before SIGTERM
GAME_NEEDS_GB = 23               # what the Mac's memory in use grows by from before a flight to its middle (22 Dec: 36 to 81% of 48 GB)
FULL_PCT, JOB_GB = 91, 0.5       # xn_bench.py stops a flight at 92%; what a job is taken to need when it has not run before
ALLOW_GB = 14                    # the most a job of the queue may declare for itself (--memory): a replay of a whole drawing pass holds the game's memory and textures, 10 GB (30 Dec)
OUTSIDE_GB = 8                   # the same for one program that works in this repository without this queue; the game and Claude don't count
LIBC = ctypes.CDLL(None)
_me = Path(__file__).resolve()
REPO = os.environ.get("XN_LOCK_REPO") or (str(_me).split("/.worktrees/")[0] if "/.worktrees/" in str(_me) else str(_me.parent.parent.parent))


def lock_dir():
    if os.environ.get("XN_LOCK_DIR"):
        d = Path(os.environ["XN_LOCK_DIR"])
    else:
        common = subprocess.run(["git", "-C", str(Path(__file__).resolve().parent), "rev-parse", "--path-format=absolute",
                                 "--git-common-dir"], check=True, capture_output=True, text=True).stdout.strip()
        d = Path(common).parent / "runs" / "lock"
    d.mkdir(parents=True, exist_ok=True)
    return d


def alive(path):
    """A waiting run keeps its file locked, so a file that can be locked belongs to a dead one."""
    try:
        with open(path) as f:
            fcntl.flock(f, fcntl.LOCK_SH | fcntl.LOCK_NB)
        return False
    except BlockingIOError:
        return True
    except FileNotFoundError:
        return False


def waiting(d, queue="waiting", order="order.txt"):
    """The waiting runs of a queue, next one first."""
    order = d / order
    first = [l.strip() for l in order.read_text().splitlines() if l.strip()] if order.exists() else []
    live = [(p, p.read_text(errors="replace")) for p in (d / queue).iterdir() if not p.name.startswith(".") and alive(p)]
    return sorted(live, key=lambda x: (next((i for i, w in enumerate(first) if w in x[1]), len(first)), x[0].name))


def enlist(d, cmd, queue="waiting"):
    """This run's place in the queue: a locked file, complete before others can see it."""
    (d / queue).mkdir(exist_ok=True)
    name = f"{time.time_ns()}-{os.getpid()}"
    f = open(d / queue / f".{name}", "w")
    fcntl.flock(f, fcntl.LOCK_EX)
    f.write(f"{os.getcwd()} {' '.join(cmd)}"); f.flush()
    os.rename(d / queue / f".{name}", d / queue / name)
    return f, d / queue / name


def take(fd, mode, deadline, my_turn=lambda: True):
    while True:
        try:
            if not my_turn():
                raise BlockingIOError
            fcntl.flock(fd, mode | fcntl.LOCK_NB)
            return True
        except BlockingIOError:
            if deadline is not None and time.monotonic() >= deadline:
                return False
            time.sleep(0.25)


def child_env():
    """Temporary files stay inside the repository: nothing we run may write anywhere else."""
    here = Path(__file__).resolve()
    root = Path(str(here).split("/.worktrees/")[0]) if "/.worktrees/" in str(here) else here.parent.parent.parent
    old = os.environ.get("TMPDIR", "")
    tmp = old if old.startswith(f"{root}/") else str(root / "runs" / "tmp")
    os.makedirs(tmp, exist_ok=True)
    return dict(os.environ, XN_LOCK_HELD="1", TMPDIR=tmp, TMPPREFIX=f"{tmp}/zsh")      # zsh writes here-documents to TMPPREFIX


def grab(fd, mode):
    try:
        fcntl.flock(fd, mode | fcntl.LOCK_NB)
        return True
    except BlockingIOError:
        return False


def game_runs(d, gpu_fd):
    """Is the holder of the GPU a game (not a short test)?"""
    if grab(gpu_fd, fcntl.LOCK_SH):
        fcntl.flock(gpu_fd, fcntl.LOCK_UN)
        return False
    try:
        return "xnative_launcher" in (d / "gpu-owner.json").read_text()
    except FileNotFoundError:
        return False


def used_gb():
    """Memory of the whole Mac that can't be dropped, and all it has: wired, compressed and programs' own (as in xn_bench.py)."""
    run = lambda *c: subprocess.run(c, capture_output=True, text=True).stdout
    vm = dict(re.findall(r'^"?([^":]+)"?:\s+(\d+)', run("vm_stat"), re.M)); n = lambda k: int(vm.get(k, 0))
    held = n("Pages wired down") + n("Pages occupied by compressor") + max(0, n("Anonymous pages") - n("Pages purgeable"))
    return held * 16384 / 1e9, int(run("sysctl", "-n", "hw.memsize")) / 1e9


def one_line(cmd): return " ".join(cmd)[:300].replace("\n", " ").replace("\t", " ")


def last_peak(d, cmd):
    """The most memory, in GB, that the same command needed last time (jobs.tsv)."""
    try: seen = [l.split("\t") for l in (d / "jobs.tsv").read_text(errors="replace").splitlines()]
    except FileNotFoundError: seen = []
    return next((max(JOB_GB, float(j[2])) for j in reversed(seen) if len(j) == 6 and j[5] == one_line(cmd)), JOB_GB)


def too_full(need):
    """Beside a game: would a job of `need` GB bring the flight to its memory limit? Counts what the game still has to load."""
    now, all_ = used_gb()
    if os.environ.get("XN_LOCK_USED_GB"): now, all_ = map(float, os.environ["XN_LOCK_USED_GB"].split("/"))      # for the test
    return now + max(0, GAME_NEEDS_GB - sum(map(footprint, games())) / 1e9) + need > all_ * FULL_PCT / 100


def take_build(d, cmd, gate, main_fd, gpu_fd, deadline):
    """A build's turn: first in its queue, one of the slots free, no timed run holding or waiting for the machine, and room in memory
    beside a game. One that is too big for that steps aside (its place starts with a dot) until the game ends or there is room; others pass."""
    ticket, place = enlist(d, cmd, "waiting-builds")
    aside, need, look = place.with_name("." + place.name), last_peak(d, cmd), 0
    slots = [os.open(d / f"build-slot-{i}", os.O_RDWR | os.O_CREAT, 0o644) for i in range(BUILDS)]
    try:
        while True:
            if pressure() >= 2:                   # the Mac is short of memory: nothing new until it isn't
                if deadline is not None and time.monotonic() >= deadline: return False
                time.sleep(1); continue
            if aside.exists() or (waiting(d, "waiting-builds", "build-order.txt") or [(place, "")])[0][0] == place:
                if time.monotonic() >= look:
                    look = time.monotonic() + 2
                    if game_runs(d, gpu_fd) and too_full(need):
                        if place.exists():
                            os.rename(place, aside)
                            print(f"xn_lock: waits for memory: a game runs and this job may need {need:.1f} GB", file=sys.stderr, flush=True)
                    elif aside.exists(): os.rename(aside, place)
                if aside.exists():
                    if deadline is not None and time.monotonic() >= deadline: return False
                    time.sleep(0.25); continue
                slot = next((s for s in slots[:BESIDE_GAME if game_runs(d, gpu_fd) else BUILDS] if grab(s, fcntl.LOCK_EX)), None)     # held until this process ends
                if slot is not None:
                    if grab(gate, fcntl.LOCK_EX):
                        if grab(main_fd, fcntl.LOCK_SH):
                            os.ftruncate(slot, 0); os.pwrite(slot, str(os.getpid()).encode(), 0)      # for all_can_pause
                            return True
                        fcntl.flock(gate, fcntl.LOCK_UN)
                    fcntl.flock(slot, fcntl.LOCK_UN)
            if deadline is not None and time.monotonic() >= deadline:
                return False
            time.sleep(0.25)
    finally:
        place.unlink(missing_ok=True); aside.unlink(missing_ok=True)
        ticket.close()


def footprint(pid):
    """What a process has in memory, compressed and swapped parts included, in bytes (proc_pid_rusage, ri_phys_footprint)."""
    buf = (ctypes.c_uint64 * 64)()
    return buf[9] if LIBC.proc_pid_rusage(pid, 2, buf) == 0 else 0


def pressure():
    """What macOS says about memory: 1 normal, 2 warning, 4 critical. Newer jobs wait from 2 on."""
    if os.environ.get("XN_LOCK_PRESSURE"): return int(os.environ["XN_LOCK_PRESSURE"])      # for the test
    v, n = ctypes.c_int(1), ctypes.c_size_t(4)
    LIBC.sysctlbyname(b"kern.memorystatus_vm_pressure_level", ctypes.byref(v), ctypes.byref(n), None, ctypes.c_size_t(0))
    return v.value


def in_repo(pid):
    """Whether a process works in this repository: its current folder, so it counts however it was started."""
    buf = ctypes.create_string_buffer(2352)       # struct proc_vnodepathinfo; the path starts after 152 bytes
    return LIBC.proc_pidinfo(pid, 9, ctypes.c_uint64(0), buf, 2352) > 0 and (buf.raw[152:152 + 1024].split(b"\0")[0].decode(errors="replace") + "/").startswith(REPO + "/")


def allowed(d, pid):
    """GB that the queue job this process belongs to declared (xn_queue.py --memory), at most ALLOW_GB; 0 without one. The queue starts each job
    in a session of its own, led by a shell whose command names the job's folder."""
    try:
        cmd = subprocess.run(["ps", "-ww", "-o", "command=", "-p", str(os.getsid(pid))], capture_output=True, text=True, errors="replace").stdout
        folder = Path(re.search(r' job (/\S+) ', cmd)[1])
        if folder.parent.resolve() != Path(os.environ.get("XN_QUEUE_DIR") or d.parent / "queue").resolve(): return 0
        job = json.loads((folder / "job.json").read_text())
        return min(ALLOW_GB, float(job.get("memory") or 0)) if job["kind"] != "build" else 0
    except (OSError, ValueError, TypeError, KeyError): return 0


def guard(d):
    """Runs in every xn_lock process, one at a time does the work: ends a program that runs away with the Mac's memory, also one that was
    started outside this queue or stands still in it. Ours only (its folder is in the repository), never Claude. One that may use the GPU
    is only asked: a game over GAME_GB by its stop file, or SIGTERM where it has none; a GPU test over the usual limit by SIGTERM."""
    told, out = {}, float(os.environ.get("XN_LOCK_OUTSIDE_GB", OUTSIDE_GB)) * 1e9
    f = open(d / "guard", "w")
    while not grab(f, fcntl.LOCK_EX): time.sleep(2)
    while True:
        time.sleep(0.5)
        try:
            pids = (ctypes.c_int * 8192)(); n = LIBC.proc_listallpids(pids, ctypes.sizeof(pids))
            limit = min(out, 1e9) if pressure() >= 4 else out
            big = sorted(((footprint(p), p) for p in pids[:max(n, 0)] if p > 1 and footprint(p) > limit), reverse=True)
            calm = limit == out          # under pressure nothing a job declared counts
            for size, p in big:
                if p == os.getpid() or not in_repo(p) or calm and size <= allowed(d, p) * 1e9: continue
                name = subprocess.run(["ps", "-o", "comm=", "-p", str(p)], capture_output=True, text=True).stdout.strip()
                if not name or "claude" in name.lower(): continue
                file, soft = name.replace("\\", "/").rsplit("/", 1)[-1].lower(), gpu_user(name)
                game = soft and (file.startswith("xnative") or file.endswith(".exe") or "wine" in file)
                if game and size < float(os.environ.get("XN_LOCK_GAME_GB", GAME_GB)) * 1e9 or soft and not game and (p, name) in told: continue
                if game and (p, name) in told and (p in told or time.monotonic() - told[p, name] < WAIT_S): continue      # it drains; after that SIGTERM, once
                new = (p, name) not in told
                first = told.setdefault((p, name), time.monotonic()); hard = not soft and time.monotonic() - first > 5
                stop = [w[len("XNATIVE_STOP_FILE="):] for w in subprocess.run(["ps", "-Eww", "-o", "command=", "-p", str(p)], capture_output=True, text=True, errors="replace").stdout.split()
                        if w.startswith("XNATIVE_STOP_FILE=")] if game else []
                if stop and new: Path(stop[-1]).touch()
                else:
                    if game: told[p] = 1
                    os.kill(p, signal.SIGKILL if hard else signal.SIGTERM); os.kill(p, signal.SIGCONT)      # one that stands still must run to end
                if new:
                    with open(d / "guard.log", "a") as log: log.write(f"{time.strftime('%F %T')}\tended pid {p}, {size / 1e9:.1f} GB, limit {limit / 1e9:.0f} GB\t{name}\n")
                break                             # the largest first, then look again
        except OSError: pass


def games():
    """Games that are up, ours or WinMac's, however they were started. A new one never starts beside them.
    A run that only makes shaders (--precompile, --compile-stage, --stage-keys, which may be the last word) is none: on 26 Dec a paused one held up a flight that was waiting for it; every flight has --no-auto-precompile, so the whole word counts."""
    names = os.environ.get("XN_LOCK_GAMES", "xnative_run winmac.exe game_scarlett_master.exe").split()
    out = []
    for l in subprocess.run(["ps", "-axo", "pid=,args="], capture_output=True, text=True, errors="replace").stdout.splitlines():
        pid, args = l.split(None, 1) if len(l.split(None, 1)) == 2 else (l, "")
        first = (args.split(" --")[0].split(" /")[0] if not args[:2].upper() == "Z:" else args.split(" --")[0]).replace("\\", "/")
        first = first.strip()
        if " " in first and not first.lower().endswith(".exe") and not os.path.exists(first): continue     # "make build/xnative_run", "ld -o .../xnative_run": the name of what they build, not a game (30 Dec: a frozen make held the queue)
        if any(first.endswith("/" + n) or first == n for n in names) and not re.search(r" --(precompile|compile-stage|stage-keys)( |$)", args): out.append(int(pid))
    return out


def family(pid):
    """The process and everything it started."""
    kids = {}
    for l in subprocess.run(["ps", "-axo", "pid=,ppid="], capture_output=True, text=True).stdout.splitlines():
        c, parent = map(int, l.split())
        kids.setdefault(parent, []).append(c)
    todo, out = [pid], []
    while todo:
        out.append(todo.pop())
        todo += kids.get(out[-1], [])
    return out


def log_job(cmd, began, peak, rc):
    """One line per build or test, so that a slow or broken run can be traced to what ran beside it."""
    try:
        with open(lock_dir() / "jobs.tsv", "a") as f:
            f.write("\t".join([time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(began)), time.strftime("%H:%M:%S"), f"{peak / 1e9:.2f}", str(rc), os.getcwd(), one_line(cmd)]) + "\n")
    except OSError:
        pass


def log_gpu(kind, cmd, queued, got, began, rc):
    """One line per command that held the GPU: when it joined the queue, got the GPU, started and ended (tools/bench/gpu_use.py adds
    them up). Between "got" and "started" a timed run waits for builds. One whose wrapper is killed leaves no line."""
    try:
        with open(lock_dir() / "gpu.tsv", "a") as f:
            f.write("\t".join([*(time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(t)) for t in (queued, got, began, time.time())), kind, str(rc),
                               os.getcwd(), " ".join(cmd)[:600].replace("\n", " ").replace("\t", " ")]) + "\n")
    except OSError:
        pass


def gpu_user(name):
    """A program that may be using the GPU, so it is never stopped half way or ended by force: our game and launcher, WinMac's game
    (Wine) and the GPU tests. Only the file name counts: ps gives the full path, and everything in this repository has "xnative" in that."""
    n = name.strip().replace("\\", "/").rsplit("/", 1)[-1].lower()
    if n.startswith("applegpu-"): return False      # Apple's shader compiler and disassembler: they run on the processor, and with one running no build could be paused
    return n.startswith("xnative") or n.endswith(".exe") or "wine" in n or "gpu" in n or n.startswith(("drawtape", "raytape", "tilerace"))


def family_uses_gpu(pids):
    """Whether one of these processes may be using the GPU. Our game counts, except as a precompile of stages only: that translates shaders and never opens the GPU.
    On 25 Dec such a job of an hour could not be paused, and a timed flight waited 52 minutes for it, with the whole queue behind it."""
    if not pids: return False
    rows = subprocess.run(["ps", "-o", "pid=,comm=", "-p", ",".join(map(str, pids))], capture_output=True, text=True).stdout.splitlines()
    for p, n in (r.strip().split(None, 1) for r in rows if len(r.split(None, 1)) == 2):
        if not gpu_user(n): continue
        words = subprocess.run(["ps", "-Eww", "-o", "command=", "-p", p], capture_output=True, text=True, errors="replace").stdout.split()
        if not ("--precompile" in words and "XNATIVE_PRECOMPILE_STAGES_ONLY=1" in words): return True
    return False


def pause(child, d, main_fd):
    """A timed run waits: stops this job's processes, gives up its share of the machine until the run is over, then goes on."""
    if child.poll() is not None: return      # it has just ended: nothing to stop
    # XN_LOCK_NO_GPU=1: whoever queued the job says that nothing in it uses the GPU (a precompile with XNATIVE_PRECOMPILE_STAGES_ONLY=1)
    if not os.environ.get("XN_LOCK_NO_GPU") and family_uses_gpu(family(child.pid)): return      # asked again every half second, so a job is stopped after its GPU part
    stopped = set()
    for _ in range(5):                        # again until no new process turns up
        new = [p for p in family(child.pid) if p not in stopped]
        if not new: break
        for p in new:
            try: os.kill(p, signal.SIGSTOP)
            except OSError: pass
        stopped |= set(new)
    began = time.time()
    fcntl.flock(main_fd, fcntl.LOCK_UN)
    try:
        while alive(d / "pause"): time.sleep(0.25)
        while not grab(main_fd, fcntl.LOCK_SH): time.sleep(0.25)
    finally:
        for p in stopped:
            try: os.kill(p, signal.SIGCONT)
            except OSError: pass
    print(f"xn_lock: this job stood still for {time.time() - began:.0f} s, for a timed run", file=sys.stderr, flush=True)


LOAD_S = float(os.environ.get("XN_LOCK_LOAD_S", 150))    # a flight that shows no scene label for so long is taken to measure already


def flight_log(cmd):
    """The log of a flight of ours, which is where this process writes too (xn_bench.py), or None: then builds stand still from the start."""
    if os.environ.get("XN_LOCK_HELD") or os.environ.get("XN_LOCK_STRICT") or not any(c.rsplit("/", 1)[-1] == "xnative_launcher" for c in cmd): return None
    try: p = os.fsdecode(fcntl.fcntl(1, fcntl.F_GETPATH, b"\0" * 1024).rstrip(b"\0"))
    except (OSError, ValueError): return None
    return p if p.endswith("/log.txt") and os.path.isfile(p) else None


def all_can_pause(d):
    """Whether every build that runs now can be made to stand still: none has a program that may use the GPU (see pause). Each wrote its number into its slot."""
    for i in range(BUILDS):
        fd = os.open(d / f"build-slot-{i}", os.O_RDWR | os.O_CREAT, 0o644)
        try:
            if grab(fd, fcntl.LOCK_EX): continue                  # nobody's
            t = os.pread(fd, 20, 0).decode(errors="replace").strip()
        finally: os.close(fd)
        if not t.isdigit(): return False                          # started by an older version of this program
        kids = [p for p in family(int(t)) if p != int(t)]
        if "XN_LOCK_NO_GPU=1" in subprocess.run(["ps", "-Eww", "-o", "command=", "-p", t], capture_output=True, text=True, errors="replace").stdout.split(): continue
        if family_uses_gpu(kids): return False
    return True


def quiet_from_label(d, log, start, gate, main_fd, keep):
    """While a flight loads its game, the builds that run go on (new ones don't start). At its first scene label they stand still, before anything is timed.
    If one doesn't within 5 s, the log says so: that flight's times are not good."""
    pos, end = start, time.monotonic() + LOAD_S
    while time.monotonic() < end:
        with open(log, "rb") as f: f.seek(pos); b = f.read()
        if any(b"[CONTROL]" in l and b" label " in l for l in b.split(b"\n")): break
        pos += b.rfind(b"\n") + 1; time.sleep(0.1)
    if not grab(main_fd, fcntl.LOCK_EX):
        began = time.monotonic(); still = open(d / "pause", "w"); keep.append(still); fcntl.flock(still, fcntl.LOCK_EX); told = False
        while not grab(main_fd, fcntl.LOCK_EX):
            if time.monotonic() - began > 5 and not told: told = True; print("[xn_lock] NOT ALONE: a build runs on into this flight", flush=True)
            time.sleep(0.1)
        print(f"[xn_lock] builds stand still {time.monotonic() - began:.1f} s after the first scene label", flush=True)
    os.close(gate)


def wait_watching(child, cmd, d, main_fd):
    """Waits for a build or test, and ends it (SIGTERM) when it runs away with the Mac's memory. 2026-12-22: one took 78 GB,
    the Mac stood still for two minutes and a game run was lost."""
    limit, told = float(os.environ.get("XN_LOCK_MEM_GB", MEM_GB)) * 1e9, False
    began, peak = time.time(), 0
    while True:
        try:
            rc = child.wait(0.5)
            log_job(cmd, began, peak, rc)
            return rc
        except subprocess.TimeoutExpired:
            pass
        if alive(d / "pause") and not os.environ.get("XN_LOCK_NO_PAUSE"): pause(child, d, main_fd)
        sizes = {p: footprint(p) for p in family(child.pid)}
        peak = max(peak, sum(sizes.values()))
        if sum(sizes.values()) > limit:
            if not told:
                print(f"xn_lock: ENDED: this job used {sum(sizes.values()) / 1e9:.1f} GB of memory, the limit is {limit / 1e9:g} GB (XN_LOCK_MEM_GB): {' '.join(cmd)[:200]}", file=sys.stderr, flush=True)
            told = told or time.monotonic()
            # A job that ignores SIGTERM for 5 s is ended by force, but never a program that may be using the GPU. The shell before what it
            # started, and all at once: otherwise the shell goes on with its next command.
            names = {p: subprocess.run(["ps", "-o", "comm=", "-p", str(p)], capture_output=True, text=True).stdout.strip() for p in sizes}
            for p in sizes:
                hard = time.monotonic() - told > 5 and names[p] and not gpu_user(names[p])
                try: os.kill(p, signal.SIGKILL if hard else signal.SIGTERM)
                except OSError: pass


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("kind", choices=["bench", "gpu", "build", "status"])
    p.add_argument("--timeout", type=float)
    argv = sys.argv[1:]
    cut = argv.index("--") if "--" in argv else len(argv)
    a, cmd = p.parse_args(argv[:cut]), argv[cut + 1:]
    d = lock_dir()
    gate = os.open(d / "gate", os.O_RDWR | os.O_CREAT, 0o644)
    main_fd = os.open(d / "machine", os.O_RDWR | os.O_CREAT, 0o644)
    gpu_fd = os.open(d / "gpu", os.O_RDWR | os.O_CREAT, 0o644)
    owner = d / "gpu-owner.json"

    if a.kind == "status":
        def busy(fd, mode):
            try:
                fcntl.flock(fd, mode | fcntl.LOCK_NB)
                fcntl.flock(fd, fcntl.LOCK_UN)
                return False
            except BlockingIOError:
                return True
        print("gpu:", (owner.read_text().strip() if owner.exists() else "busy") if busy(gpu_fd, fcntl.LOCK_EX) else "free")
        print("builds:", "blocked by a timed run" if busy(main_fd, fcntl.LOCK_SH)
              else "running" if busy(main_fd, fcntl.LOCK_EX) else "none")
        (d / "waiting").mkdir(exist_ok=True)
        for p, text in waiting(d):
            print("waiting:", text[:160])
        (d / "waiting-builds").mkdir(exist_ok=True)
        if alive(d / "hold"): print("hold: the GPU is kept for one job (xn_hold.py); builds go on")
        for p, text in waiting(d, "waiting-builds", "build-order.txt"):
            print("waiting build:", text[:160])
        for p in sorted((d / "waiting-builds").glob(".*")):
            if alive(p): print("waiting for memory:", p.read_text(errors="replace")[:160])
        return 0

    if not cmd:
        p.error("no command given")
    threading.Thread(target=guard, args=(d,), daemon=True).start()
    deadline = None if a.timeout is None else time.monotonic() + a.timeout
    gpu = a.kind in ("bench", "gpu")
    def note(**more):
        owner.write_text(json.dumps({"kind": a.kind, "pid": os.getpid(), "since": time.strftime("%H:%M:%S"),
                                     "cwd": os.getcwd(), "cmd": cmd[:4], **more}))
    # The GPU first, then the gate: a run queued behind a long GPU job must not hold off builds meanwhile.
    ok, queued = True, time.time()
    if gpu:
        ticket, place = enlist(d, cmd)
        ok = take(gpu_fd, fcntl.LOCK_EX, deadline, lambda: (waiting(d) or [(place, "")])[0][0] == place)
        place.unlink(missing_ok=True)
        ticket.close()
    got = time.time()
    if ok and a.kind == "bench": note(waiting="for builds to end")
    log, keep = flight_log(cmd) if ok and a.kind == "bench" else None, []
    if ok and a.kind == "bench":
        ok = take(gate, fcntl.LOCK_EX, deadline)
        # Builds may go on until the first scene label, if all can stand still then and the Mac has memory for them beside the game (3 GB to spare).
        if ok and log and grab(main_fd, fcntl.LOCK_EX): log = None
        if ok and log and not (all_can_pause(d) and not too_full(3)): log = None
    if ok and a.kind == "bench" and not log:
        # The GPU must not wait minutes for the last build: after PAUSE_S the builds still running stand still until this run is over.
        soon = time.monotonic() + float(os.environ.get("XN_LOCK_PAUSE_S", PAUSE_S))
        if ok and not take(main_fd, fcntl.LOCK_EX, soon if deadline is None else min(soon, deadline)):
            still = open(d / "pause", "w"); fcntl.flock(still, fcntl.LOCK_EX)      # held until this process ends
            ok = take(main_fd, fcntl.LOCK_EX, deadline)
    if a.kind == "build" and not os.environ.get("XN_LOCK_HELD"):
        ok = take_build(d, cmd, gate, main_fd, gpu_fd, deadline)
    held = 0
    while ok and gpu and not os.environ.get("XN_LOCK_HELD") and (up := games()):       # one game at a time, also when one was started without this queue
        if held in (0, 10) or held % 60 == 0:        # who it is: in the status at once, in the job's output after ten seconds and then every minute
            what = subprocess.run(["ps", "-ww", "-o", "pid=,stat=,args=", "-p", str(up[0])], capture_output=True, text=True, errors="replace").stdout.strip()[:200]
            note(waiting=f"for another game to end: {what}")
            if held: print(f"xn_lock: has the GPU and has waited {held} s for another game to end: {what}", file=sys.stderr, flush=True)
        held += 1
        if deadline is not None and time.monotonic() >= deadline: ok = False
        time.sleep(1)
    if not log: os.close(gate)
    if not ok:
        print("xn_lock: still busy after the timeout", file=sys.stderr)
        return 75
    if gpu: note()
    began = time.time()
    if log: threading.Thread(target=quiet_from_label, args=(d, log, os.path.getsize(log), gate, main_fd, keep), daemon=True).start()
    child = subprocess.Popen(cmd, pass_fds=(gpu_fd, main_fd) if gpu else (), env=child_env())
    for s in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(s, lambda n, _f: child.send_signal(signal.SIGTERM if n == signal.SIGHUP else n))
    if a.kind == "gpu" and "xnative_launcher" not in " ".join(cmd):      # a stuck shader can hold the GPU for minutes
        try:
            child.wait(LONG_GPU_S)
        except subprocess.TimeoutExpired:
            print(f"xn_lock: WARNING: this GPU job has run for over {LONG_GPU_S} s: {' '.join(cmd)[:200]}", file=sys.stderr, flush=True)
            note(warning=f"over {LONG_GPU_S} s")
    rc = child.wait() if gpu or os.environ.get("XN_LOCK_HELD") else wait_watching(child, cmd, d, main_fd)
    if gpu: log_gpu(a.kind, cmd, queued, got, began, rc)
    return rc if rc >= 0 else 128 - rc


if __name__ == "__main__":
    sys.exit(main())
