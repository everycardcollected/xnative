#!/usr/bin/env python3
"""Flights, GPU tests and builds as jobs: the next one starts by itself as soon as it may.

  xn_queue.py add  <name> --kind alone|gpu|build [--prio N] [--minutes M] [--after JOB]... [--by THREAD] -- <command...>
  xn_queue.py wait <name>              returns when it is done and prints how it went: run this in the background, its end wakes you
  xn_queue.py idle [minutes]           returns when nothing has used the GPU for that long (3), with the reason: run it in the background
  xn_queue.py list                     what runs, what waits and why, the last ten that ended
  xn_queue.py prio <name> <N>          higher goes first (0 is usual, add takes 10 at most, or --urgent for one job a thread); a waiting job gains 1 every half hour
  xn_queue.py drop <name>              takes a job out that has not started
  xn_queue.py pause "<why>" | resume   nothing new starts meanwhile; what runs goes on

alone: a timed flight, no build of this queue beside it.  gpu: a game or GPU test that may have builds beside it.  build: needs no GPU.
The command is what you would type yourself, started in the folder where you call this; it takes xn_lock.py itself, as always
(a job of kind "build" gets it here). One alone or gpu job at a time, up to BUILDS builds.
--minutes: how long it should take (default 10). After twice that and 2 minutes more its games are asked to stop, then its script.
--each: how long one game of the job may run (default 10 minutes); then that one is asked to stop and the job goes on with its next.
--no-preflight: skip the command checks both now and when the job starts.
--after: starts only when that job has ended well; if it failed, this one is not run. That job becomes as urgent as this one.
--no-game: an alone job that starts no game, such as a timed replay; it does not wait for the memory a game takes. If its scripts show a game, it counts as one all the same.
--end-stuck: a game of this job that hangs in its exit (told to stop or leaving, no new picture for 90 s) is ended by the queue: kill, a minute later kill -9.
Set it for your own test games; without it the queue only reports, as before. Never a game with runs/play or data/t_drive in its command line.
Every gpu and alone job needs two answers before it is taken (the gate, 1 Jan 2027, after a morning of games that decided nothing):
--tried "...": what passed without the GPU: the start, leftover files, the reader on made-up results.
--decides "YES: ... NO: ...": the one result it is for, and what we do for either answer. "NO: another game" is no answer.
--case REGEX [--case-by M]: the log line that shows the case came up. Not there M minutes (4) after the first scene label: its game is asked to stop. For a case that luck brings; better is a scene that makes it happen.
--yields: a game for idle hours, up to 6 hours (--minutes, --each). It starts only when no other game or GPU test is filed, however long it has waited, and its game is asked
to stop (its stop file) as soon as another one could run, somebody waits for the GPU lock, or the queue is paused because somebody plays.
A failed job ends only itself. The answer also names what makes a flight worthless although it ended: a camera (timed flights only) that was not where the
scene wanted it, a crash, GPU faults, the memory limit. Jobs are kept in runs/queue: job.json, out.txt, result.json.
"""
import argparse, fcntl, io, json, math, os, re, signal, subprocess, sys, time
from pathlib import Path
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import xn_lock as L
import xn_replays as replays

FOURTH = 110                                                             # a build this urgent does not wait for three others to end
BUILDS, KEEP_ENV = 3, re.compile(r"PATH|DEVELOPER_DIR|TREE|CACHE|PROG|LIST|HOME|LANG|USER|SHELL|LONG|SCENE|CONSOLE|SKIP|(XN|XNATIVE)_\w+")
SOON_S = 90                                                 # what a flight waits for a more urgent build: most take under half a minute
YIELDS, LONGEST = -1e6, 360                                 # a --yields job: behind everything, never rising; minutes
CAP, URGENT = 10, 50                                                    # threads must not overtake each other for ever
EACH = 10                                                   # minutes for one game, unless --each says more
OTHER_GB = 14                    # Even on a quiet Mac the system and other programs need this much.
RECENT_FLIGHTS = 5
RSS_OVER_GB = 3                  # rss_gb says more than a game takes: the median of 253 flights ends at 25.2, and 23 GB are enough for them (30 Dec); a guess until the memory notes at launch give the real growth
SLOW_S = float(os.environ.get("XN_QUEUE_SLOW_S", 60))      # what an overdue job gets to follow its game's stop file


def folder():
    d = Path(os.environ.get("XN_QUEUE_DIR") or L.lock_dir().parent / "queue"); d.mkdir(parents=True, exist_ok=True)
    return d
XCODE = "/Applications/Xcode-27.1.0.app/Contents/Developer"      # the one with the "metal" tool; a script's own DEVELOPER_DIR wins

def no_data(cmd, cwd):
    "worktrees a build goes into (its folder, a word of its command, a 'cd' in its script) that lack the data link; twice a day a build ended there after minutes (24 Dec)"
    text = [f"cd {cwd}"] + [f"cd {w}" for w in cmd]; root = Path(L.REPO)
    for w in cmd:
        f = Path(cwd) / w
        try:
            if f.suffix == ".sh" and f.stat().st_size < 65536: text += re.findall(r"^[^#\n]*\bcd\b[^\n]*", f.read_text(errors="replace"), re.M)
        except OSError: pass
    names = sorted({n for t in text for n in re.findall(r"\bcd\b[^;&|]*?\.worktrees/([\w.-]+)", t)})
    return [n for n in names if (root / ".worktrees" / n).is_dir() and not (root / ".worktrees" / n / "data").exists()]

def bench(): return Path(os.environ.get("XN_QUEUE_BENCH") or Path(L.REPO) / "runs/bench")


def put(path, data):
    """Whole or not at all: others read these files at any time."""
    t = path.with_name(f".{path.name}.{os.getpid()}"); t.write_text(json.dumps(data, indent=1)); os.replace(t, path)
def get(path):
    try: return json.loads(path.read_text())
    except FileNotFoundError: return None


class Job:
    def __init__(self, d): self.d, self.name = d, d.name; self.j, self.start, self.result = (get(d / f"{n}.json") for n in ("job", "start", "result"))
    def prio(self, now=None): return YIELDS if self.j.get("yields") else self.j["prio"] + ((now or time.time()) - self.j["added"]) / 1800
    def exists(self): return self.j is not None


DONE = {}                                                    # jobs that have ended: nothing of them changes any more, and 1,600 of them read twice a second took a third of a core (25 Dec 2026)
def jobs(q):
    out = []
    for e in os.scandir(q):
        j = DONE.get(e.path)
        if j is None:
            if not e.is_dir(): continue
            j = Job(q / e.name)
            if not j.exists(): continue
            if j.result: DONE[e.path] = j
        out.append(j)
    return out


def blocked(j, by):
    """Why its --after keeps it: a text to wait for, or ("failed", text)."""
    if j.j.get("hold"): return "held: " + j.j["hold"]
    for n in j.j["after"]:
        o = by.get(n)
        if not o: return "failed", f"there is no job {n}"
        if o.result and not o.result["ok"]: return "failed", f"{n} did not end well"
        if not o.result: return f"after {n}"
    return None


def memory_gb():
    if os.environ.get("XN_LOCK_USED_GB"):
        return tuple(map(float, os.environ["XN_LOCK_USED_GB"].split("/")))
    return L.used_gb()


def budget(needs, grew, memory):
    """What to wait for and what is free below the flight limit, in GB."""
    used, total = memory
    limit = total * L.FULL_PCT / 100
    wanted = max(needs or L.GAME_NEEDS_GB, grew or 0)
    return min(wanted, max(0, limit - OTHER_GB)), max(0, limit - used)


def room(needs=None, grew=None, memory=None):
    wanted, free = budget(needs, grew, memory or memory_gb())
    return wanted <= free


def first_script(cmd, cwd):
    for word in cmd:
        if word in ("-c", "-m"): return None
        if not word.startswith("-") and "=" not in word and word.endswith((".sh", ".py", ".zsh", ".bash")):
            return os.path.normpath(os.path.join(cwd, word))


def end_rss(flight):
    """Read the header and at most the last 64 KB of frame samples."""
    if not isinstance(flight, str) or not flight or flight in ('.', '..') or '/' in flight:
        return 0
    try:
        with (bench() / flight / "frames.tsv").open("rb") as f:
            head = f.readline(65536).rstrip(b"\r\n").split(b"\t")
            column = head.index(b"rss_gb")
            start = f.tell()
            tail = f.seek(0, 2) - 65536
            f.seek(max(start, tail))
            if tail > start: f.readline(65536)  # The first row may start in the middle of a number.
            lines = f.read(65536).splitlines()
    except (OSError, ValueError):
        return 0
    peak = 0
    for line in lines:
        cells = line.split(b"\t")
        if len(cells) != len(head): continue
        try: rss = float(cells[column])
        except ValueError: continue
        if math.isfinite(rss): peak = max(peak, rss)
    return peak


def time_warning(q, cmd, minutes, needs=None):
    """Read newest folders once. A failed flight still shows how much memory it used."""
    deadline = time.monotonic() + .24  # Leave room for printing and a slow file read.
    cwd = os.getcwd()
    script = first_script(cmd, cwd)
    if not script: return
    basename = os.path.basename(script)
    needle = basename.encode() if re.fullmatch(r"[a-zA-Z0-9_.-]+", basename) else b""
    recent, folders, flights = [], [], set()
    peak = 0
    try:
        with os.scandir(q) as entries:
            for e in entries:
                if time.monotonic() >= deadline: return
                if e.is_dir(follow_symlinks=False):
                    folders.append((e.stat(follow_symlinks=False).st_mtime_ns, e.path))
    except OSError:
        return
    for _, folder in sorted(folders, reverse=True):
        if time.monotonic() >= deadline: break
        try:
            # Avoid parsing thousands of unrelated jobs on a first run.
            with io.FileIO(folder + "/job.json") as f:
                data = f.read(8192)
                if len(data) == 8192: data += f.read()
            if needle not in data: continue
            job = json.loads(data)
            if first_script(job["cmd"], job.get("cwd", cwd)) != script: continue
            with open(folder + "/result.json", "rb") as f: result = json.load(f)
            if isinstance(result.get("flights"), list):
                for name in reversed(result["flights"]):
                    if len(flights) >= RECENT_FLIGHTS or time.monotonic() >= deadline: break
                    if not isinstance(name, str) or name in flights: continue
                    flights.add(name)
                    peak = max(peak, end_rss(name))
            if result["ok"] is not True: continue
            elapsed = float(result["minutes"])
            if not math.isfinite(elapsed) or elapsed < 0: continue
        except (OSError, ValueError, TypeError, KeyError, AttributeError, OverflowError, RecursionError):
            continue
        recent.append(elapsed)
        if len(recent) == 20: break
    longest, limit = max(recent, default=0), 2 * minutes + 2
    if longest > limit:
        suggest = math.ceil((longest - 2) / 2)
        print(f"--minutes {minutes:g} allows {limit:g} min. The longest of the last {len(recent)} successful runs of {basename} took {longest:g} min. Try --minutes {suggest}.")
    assumed = needs or L.GAME_NEEDS_GB
    if peak - RSS_OVER_GB > assumed:
        print(f"A recent flight of {basename} ended with {peak:g} GB, so this one waits for {peak - RSS_OVER_GB:g} GB instead of {assumed:g}.")
        return peak - RSS_OVER_GB


def preflight(cmd, cwd, env, adding=False, after=False):
    """Only an explicit refusal from a working checker can stop a job."""
    tool = Path(__file__).resolve().with_name("xn_preflight.py")
    try:
        r = subprocess.run([sys.executable, "-IB", str(tool), *(["--add"] if adding else []), "--", *cmd],
                           cwd=cwd, env=env, capture_output=True, text=True, errors="replace", timeout=10)
    except (OSError, subprocess.SubprocessError, ValueError) as e:
        return False, f"look at: preflight unavailable ({type(e).__name__})"
    lines = r.stdout.splitlines()
    refused = any(line.startswith("would fail: ") for line in lines)
    if r.returncode != int(refused) or r.stderr:
        return False, "look at: preflight did not finish normally"
    if after:
        lines = [line.replace("would fail: ", "look at: after dependency, check again: ", 1) for line in lines]
    return refused and not after, "\n".join(lines)


GAME_STARTS = re.compile(r"fly[-\w]*\.(?:sh|py)|xnative_launcher|startgame\.sh|game\.sh|play-best|xn_flight")


def starts_game(cmd, cwd):
    """Which part of the command starts a game, looked for in its scripts and those they name; None: no sign of one."""
    seen, todo = set(), list(cmd)
    for _ in range(3):
        nxt = []
        for w in todo:
            if m := GAME_STARTS.search(w): return m[0]
            f = Path(cwd) / w
            if f.suffix not in (".sh", ".py") or f in seen or not f.is_file(): continue
            seen.add(f); text = re.sub(r"(?m)^\s*#.*$", "", f.read_text(errors="replace"))
            if m := GAME_STARTS.search(text): return f"{m[0]} in {f.name}"
            nxt += re.findall(r"[\w./-]+\.(?:sh|py)", text)
        todo = nxt
    return None


SHORT_S = 900                    # so long no build begins behind a game that waits for memory (29 Dec: builds and tests by hand kept six games waiting); after that it isn't the builds
_short = [0.0, 0.0]              # since when, last seen


def short_for(now):
    """For how many seconds a game has waited for memory without a break."""
    if now - _short[1] > 60: _short[0] = now
    _short[1] = now
    return now - _short[0]


def replay_gate(j, busy):
    """Why a job with a replay may not start now, or None (xn_replays.py)."""
    return replays.why_not(j.name, j.j, j.d.parent, L.REPO, busy)


def replay_runs(j):
    return replays.starts(j.name, j.j, L.REPO)


_power = [0.0, None]
def power(kind):
    """Why a job must not start on battery, else None: games and replays never (1 January 2027: 100 minutes of games emptied it unseen, and the last ones ran at half speed), builds not below 30 percent."""
    if time.time() - _power[0] > 10:
        try: text = os.environ.get("XN_POWER") or subprocess.run(["pmset", "-g", "batt"], capture_output=True, text=True, timeout=5).stdout
        except (OSError, subprocess.SubprocessError): text = ""
        m = re.search(r"(\d+)%", text); _power[:] = time.time(), (int(m[1]) if m else 0) if "Battery Power" in text else None
    left = _power[1]
    if left is None or (kind == "build" and left >= 30): return None
    return f"THE MAC IS ON BATTERY, {left}% left: plug it in"


def choose(all_, now=None, memory=room, gate=replay_gate):
    """(jobs to start now, {name: why it waits}). One alone or gpu job at a time; no build starts beside an alone one, and none that is
    less urgent than a waiting alone job. That one waits for more urgent builds only, and only in their first SOON_S: xn_lock.py lets the others stand still meanwhile."""
    by = {j.name: j for j in all_}
    def enough(job):
        if job.get("grew"): return memory(job.get("needs"), job["grew"])
        return memory(job["needs"]) if job.get("needs") else memory()
    def urgent(j, seen=()):                                      # as urgent as the most urgent job that waits for it
        return max([j.prio(now)] + [urgent(o, (*seen, j.name)) for o in all_ if not o.result and j.name in o.j["after"] and o.name not in seen])
    runs = [j for j in all_ if j.start and not j.result]
    gpu = next((j for j in runs if j.j["kind"] != "build"), None); builds = sum(j.j["kind"] == "build" for j in runs)
    go, why, held, short = [], {}, False, False                  # held: an alone job is next, it waits for builds to end; short: a more urgent game waits for memory
    for j in sorted((j for j in all_ if not j.start and not j.result), key=lambda j: (-urgent(j), j.j["added"])):
        k = j.j["kind"]
        if b := blocked(j, by) or power(k): why[j.name] = b; continue
        if k != "build" and (b := gate(j, bool(gpu and gpu.start))): why[j.name] = b; continue
        if k == "build":
            if held: why[j.name] = "a timed flight goes first"
            elif short: why[j.name] = "a game waits for memory"
            elif gpu and gpu.j["kind"] == "alone": why[j.name] = f"{gpu.name} runs alone"
            elif gpu and replay_runs(gpu): why[j.name] = f"{gpu.name} is a replay, no build starts beside it"
            elif builds >= BUILDS + (urgent(j) >= FOURTH): why[j.name] = f"{builds} builds run"
            else: go.append(j); builds += 1
        elif not gpu and j.j.get("yields") and (o := next((o for o in all_ if o is not j and not o.result and o.j["kind"] != "build" and not o.j.get("hold") and not o.j.get("yields")), None)): why[j.name] = f"{o.name} is filed"
        elif gpu: why[j.name] = f"{gpu.name} runs" if gpu.start else f"{gpu.name} goes first"
        elif j.j["game"] and not enough(j.j):
            why[j.name] = "too little free memory for a game"
            short = short_for(now or time.time()) < SHORT_S
        elif j.j.get("memory") and not memory(j.j["memory"]): why[j.name] = f"too little free memory for the {j.j['memory']:g} GB it declared"
        elif k == "alone" and any(urgent(b) >= urgent(j) and (not b.start or (now or time.time()) - b.start["at"] < SOON_S) for b in runs + go if b.j["kind"] == "build"): why[j.name] = "more urgent builds are ending"; held = True; gpu = j
        else: go.append(j); gpu = j
    return go, why


def largest_programs(text):
    """ps gives resident memory in KiB. Combine processes with the same program name."""
    games = {"xnative_run", "xnative_launcher", "winmac.exe", "game_scarlett_master.exe"}
    games.update(os.environ.get("XN_LOCK_GAMES", "").lower().split())
    totals = {}
    for line in text.splitlines():
        parts = line.strip().split(None, 1)
        if len(parts) != 2 or not parts[0].isdecimal(): continue
        name = parts[1].replace("\\", "/").rsplit("/", 1)[-1]
        if name.lower() in games: continue
        totals[name] = totals.get(name, 0) + int(parts[0])
    top = sorted(totals, key=totals.get, reverse=True)[:3]
    return ", ".join(f"{name} {totals[name] * 1024 / 1e9:.2f} GB" for name in top)


def memory_note():
    """A missing measurement must not prevent launch."""
    def read(*cmd):
        try:
            return subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=1).stdout
        except (OSError, subprocess.SubprocessError):
            return ""
    try:
        used, total = memory_gb()
        memory = f"{used:.1f} of {total:.1f} GB"
    except (OSError, subprocess.SubprocessError, ValueError):
        memory = "unknown"
    swap = re.search(r"\bused\s*=\s*(\S+)", read("sysctl", "-n", "vm.swapusage"))
    programs = largest_programs(read("ps", "-axww", "-o", "rss=,comm="))
    return (f"[queue] Memory in use {memory}, swap in use {swap[1] if swap else 'unknown'}, "
            f"largest other programs {programs or 'unknown'}\n")


def launch(j):
    cmd = j.j["cmd"]
    if not j.j.get("no_preflight"):
        refused, message = preflight(cmd, j.j["cwd"], j.j["env"])
        if message:
            with open(j.d / "out.txt", "a") as log: print(message, file=log)
        if refused: return finish(j, -1, message)
    if j.j["kind"] == "build": cmd = [sys.executable, str(Path(L.REPO) / "runs/bin/xn_lock.py"), "build", "--", *cmd]
    out = open(j.d / "out.txt", "ab")
    if j.j["kind"] == "alone":
        out.write(memory_note().encode())
        out.flush()
    if j.j["kind"] != "build": replays.note(j.d.parent, j.name)
    # The shell notes the exit code, so the answer is there also when this program was started anew meanwhile.
    p = subprocess.Popen(["/bin/sh", "-c", 'd=$1; shift; "$@"; r=$?; echo $r > "$d/.rc"; mv "$d/.rc" "$d/rc"', "job", str(j.d), *cmd], cwd=j.j["cwd"], env=dict(j.j["env"], XN_JOB_STOP=str(j.d / "stop")),
                         stdin=subprocess.DEVNULL, stdout=out, stderr=out, start_new_session=True)
    put(j.d / "start.json", {"pid": p.pid, "at": time.time()})
    return p


def tags(j):
    """Its flights: folders of runs/bench whose name stands in its command or output and that were made since it began."""
    text = " ".join(j.j["cmd"]) + (j.d / "out.txt").read_text(errors="replace")[-200000:]
    try: new = [p for p in bench().iterdir() if p.is_dir() and p.stat().st_birthtime >= j.start["at"] - 1]
    except FileNotFoundError: return []
    return sorted((p for p in new if j.name == p.name or re.search(rf"(?<![\w-]){re.escape(p.name)}(?![\w-])", text) or p.name.startswith(j.name + "-")), key=lambda p: p.stat().st_birthtime)


BAD = [(re.compile(rb"\[GUEST_THREAD_DIED\]"), "a game thread crashed"), (re.compile(rb"HOST_FAULT"), "the program crashed"),
       (re.compile(rb"EXEC FAULT|DEVICE_LOST"), "GPU faults"), (re.compile(rb"\[CONTROL\] [^\n]*the script stops"), "the scene script stopped")]
def faults(R):
    """What makes this flight worthless."""
    out, far = [], 0.0
    try:
        with open(R / "log.txt", "rb") as f:
            for l in f:                                       # line by line: a log is up to 140 MB
                if b"drawn camera at most" in l and (m := re.search(rb"drawn camera at most ([\d.]+) m", l)): far = max(far, float(m[1]))
                for p, t in BAD:
                    if t not in out and p.search(l): out.append(t)
    except FileNotFoundError: return [f"{R.name}: no log"]
    if far > 0: out.append(f"the camera was up to {far} m off")
    m = get(R / "meta.json")
    if m and m.get("stopped"): out.append(m["stopped"])
    elif m and m.get("rc"): out.append(f"the game ended with exit code {m['rc']}")
    if not m: out.append("no meta.json: the bench program did not end by itself")
    return [f"{R.name}: {x}" for x in out]


LAP = re.compile(rb"label ((?:lap\w*|timed\w*|[A-Z]\d+(?:day|dusk|night))) ?\r?\n?$")
def compiled_late(R):
    """A lap that ran while shaders were still being compiled says nothing. Counts what the cache's own
    line says was compiled, not what was loaded, between a lap's label and the next label."""
    lap, last, at, n, no = None, 0, 0, {}, 0
    try:
        with open(R / "log.txt", "rb") as f:
            for l in f:
                if b"[CONTROL]" in l and b" label " in l:
                    if lap and last > at: n[lap] = n.get(lap, 0) + last - at
                    m = LAP.search(l.rstrip()); lap, at = m and not m[1].endswith(b"end") and m[1].decode(), last
                elif b"[CONTROL]" in l and b" NOT ready after " in l: no += 1
                elif b"[CACHE hb]" in l and (m := re.search(rb" compiled=(\d+)", l)): last = int(m[1])
    except FileNotFoundError: return []
    return [f"{R.name}: the scene stopped waiting for shaders {no} times, see 'NOT ready' in the log"] * (no > 0) + [f"{R.name}: {sum(n.values())} shaders were still compiled during the laps {' '.join(n)}; fly it again on this cache, or leave these laps out"] * (sum(n.values()) > 20)


def finish(j, rc, note=None):
    R = tags(j) if j.start else []
    bad = [x for r in R if (r / "log.txt").exists() or (r / "control.txt").exists() for x in faults(r)]
    if j.j["kind"] == "alone": bad += [x for r in R for x in compiled_late(r)]
    if note: bad.insert(0, note)
    # an untimed job judges its own pictures and may move the camera: that alone does not fail it (24 Dec: it took two finished drives along)
    gave = [f"made room at {(j.d / 'yielded').read_text().strip()}"] if (j.d / "yielded").exists() else []
    notes = gave + [b for b in bad if j.j["kind"] == "gpu" and ": the camera was up to " in b]; bad = [b for b in bad if b not in notes]
    if rc == 0 and not os.environ.get("XN_QUEUE_DIR") and j.j["kind"] == "alone" and j.start and not R and time.time() - j.start["at"] < 20: bad.append(f"{j.name}: it ended after {time.time() - j.start['at']:.0f} s without starting a game")   # survey-a, 26 Dec
    if (j.d / "stopped.txt").exists(): bad += (j.d / "stopped.txt").read_text().splitlines()
    if j.j.get("no_game") and R: bad.append(f"{j.name}: filed with --no-game, but it started {R[0].name}")
    put(j.d / "result.json", {"ok": rc == 0 and not bad, "rc": rc, "bad": bad, "notes": notes, "flights": [r.name for r in R], "unseen": bool(j.j["game"] and not R and j.start), "at": time.time(),
                              "minutes": round((time.time() - j.start["at"]) / 60, 1) if j.start else 0})


def running(pid):
    try: os.kill(pid, 0)
    except ProcessLookupError: return False
    except PermissionError: pass
    return not subprocess.run(["ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True).stdout.strip().startswith("Z")


def stood_still(j, all_, now):
    """Seconds a build stood still for timed runs beside it (xn_lock stops its programs): that time is not the build's. 24 December 2026:
    the unit tests of a merge were ended after 22 minutes, 17 of them standing still."""
    if j.j["kind"] != "build": return 0
    a = j.start["at"]
    return sum(max(0, min(now, o.result["at"] if o.result else now) - max(a, o.start["at"])) for o in all_ if o.start and o.j["kind"] == "alone")


def lock_waits(pid):
    """Does a job's program stand in the GPU lock's line, or hold the GPU and wait for builds to end (xn_lock)?"""
    d, fam = L.lock_dir(), set(L.family(pid)); o = get(d / "gpu-owner.json")
    if o and o.get("waiting") and o.get("pid") in fam: return True
    return any(p.name.rsplit("-", 1)[-1].isdigit() and int(p.name.rsplit("-", 1)[-1]) in fam for p in (d / "waiting").glob("[0-9]*"))


SEEN = {}                                                    # job: when `waited` last looked
def waited(j, now):
    """Seconds a flight or GPU job stood in the lock's line: not its own time either. 24 December 2026: wv-clean2 waited 11 minutes for a
    precompile, its limit put the stop file there, and the game that then started was stopped while it set itself up, which looked like a crash."""
    f = j.d / "waited"; s = float(f.read_text()) if f.exists() else 0.0
    last, SEEN[j.name] = SEEN.get(j.name, now), now
    if j.j["kind"] != "build" and lock_waits(j.start["pid"]): s += now - last; f.write_text(f"{s:.1f}")
    return s


def replaying(j):
    """Whether a replay of the job is alive: it follows the job's stop file (XN_JOB_STOP) by itself and is never ended by a signal."""
    rows = subprocess.run(["ps", "-o", "comm=", "-p", ",".join(map(str, L.family(j.start["pid"])))], capture_output=True, text=True).stdout.splitlines()
    return any(r.strip().rsplit("/", 1)[-1].startswith(REPLAYS) for r in rows)


def overdue(j, all_=()):
    """Asks its games to stop, a minute later its script. Never by force: a killed GPU program keeps its memory."""
    late = time.time() - j.start["at"] - stood_still(j, all_, time.time()) - waited(j, time.time()) - (2 * j.j["minutes"] + 2) * 60
    if late < 0: return
    if not (j.d / "late").exists():
        (j.d / "late").write_text(""); (j.d / "stop").touch()
        for r in tags(j):
            if not (r / "meta.json").exists(): (r / "stop").touch()
    elif late > SLOW_S and not L.games() and not replaying(j) and not (j.d / "ended").exists():
        (j.d / "ended").write_text("")
        try: os.killpg(j.start["pid"], signal.SIGTERM)
        except ProcessLookupError: pass


FIRST = {}                                                   # (job, holder of the GPU lock): when its game was first seen
def one_too_long(j):
    """Ends one game of a job that runs too long: ours by its stop file, WinMac's by SIGTERM to its script, which closes it properly."""
    limit = (j.j.get("each") or max(EACH, j.j["minutes"])) * 60; games = L.games(); o = get(L.lock_dir() / "gpu-owner.json")
    if not games or not o or o["pid"] not in L.family(j.start["pid"]) or o.get("waiting"): return      # waiting: it has the GPU, but its own game has not started
    k = j.name, o["pid"]
    if FIRST.setdefault(k, time.time()) + limit > time.time(): return
    FIRST[k] = time.time() + 86400                               # asked once
    with open(j.d / "stopped.txt", "a") as f: f.write(f"one flight was stopped after {limit / 60:g} minutes, {time.strftime('%H:%M')}\n")
    stop = [w.split("=", 1)[1] for p in games for w in subprocess.run(["ps", "-Eww", "-o", "command=", "-p", str(p)], capture_output=True, text=True, errors="replace").stdout.split() if w.startswith("XNATIVE_STOP_FILE=")]
    if stop: Path(stop[-1]).touch()
    else: os.kill(o["pid"], signal.SIGTERM)


CASE = {}                                                    # a flight's folder: [when its first label was seen, bytes read, the case came up, where that label stands]
def no_case(j, now=None):
    "Asks a game to stop when the case it is for (--case) has not come up in time. True: asked."
    if not j.j.get("case"): return False
    now = now or time.time(); asked = False
    for r in tags(j):
        if (r / "meta.json").exists() or (r / "stop").exists(): continue
        c = CASE.setdefault(str(r), [0, 0, False, 0]); at = max(c[3], c[1] - 1000)
        if c[2]: continue
        try:
            with open(r / "log.txt", "rb") as f: f.seek(at); new = f.read()
        except OSError: continue
        c[1] = at + len(new)
        if not c[0]:
            if not (m := re.search(rb"\[CONTROL\].* label ", new)): continue
            c[0] = now; c[3] = at + m.start(); new = new[m.start():]
        if re.search(j.j["case"], new.decode(errors="replace")): c[2] = True
        elif now - c[0] > j.j.get("case_by", 4) * 60:
            (r / "stop").touch(); asked = True
            with open(j.d / "stopped.txt", "a") as f: f.write(f"{r.name} was stopped after {j.j.get('case_by', 4):g} minutes, {time.strftime('%H:%M')}: its case did not come up ({j.j['case']})\n")
    return asked


STUCK_S, FORCE_S, STILL = float(os.environ.get("XN_QUEUE_STUCK_S", 90)), float(os.environ.get("XN_QUEUE_FORCE_S", 60)), {}      # STILL: (job, process) -> its last frame number and since when
def who(pid):
    "(start time, command line) of a process, or None: a number can belong to another program later"
    w = subprocess.run(["ps", "-ww", "-o", "lstart=,args=", "-p", str(pid)], capture_output=True, text=True, errors="replace").stdout.strip().split(None, 5)
    return (" ".join(w[:5]), w[5]) if len(w) == 6 else None

def ours(j, R, g):
    "is process g['pid'] still the very game this job started for the flight R, and nobody else's?"
    now = who(g["pid"])
    return bool(now) and list(now) == [g["born"], g["args"]] and f"runs/bench/{R.name}/" in g["args"] + "/" and not re.search(r"runs/play|data/t_drive", g["args"]) and g["pid"] in L.games()

def stuck(j, now=None):
    """Ends this job's own game when it hangs in its exit (evening-1, 26 Dec 2026: 15 minutes, everything behind it waited). Only the one started here, by its checked
    process number, normal signal first. In any doubt nothing happens and the limits above and the alarm report it as before."""
    now = now or time.time(); f = j.d / "games.json"; known = get(f) or {}
    if not j.j.get("end_stuck"): return
    fam = [p for p in L.games() if p in L.family(j.start["pid"])]
    for p in fam:                                            # seen while it still hangs on the job's own processes: remembered with its start time and command line
        if str(p) not in known and (w := who(p)): known[str(p)] = {"pid": p, "born": w[0], "args": w[1]}; put(f, known)
    for g in known.values():
        R = next((r for r in tags(j) if f"runs/bench/{r.name}/" in g["args"] + "/"), None)
        if not R or not ours(j, R, g): continue
        def say(what):
            line = f"[queue] {time.strftime('%H:%M:%S')}: the game of {j.name} ({R.name}, process {g['pid']}) hangs in its exit, picture {g['f3d']} for {g['still']:.0f} s: {what}"
            with open(j.d / "out.txt", "a") as o: o.write(line + "\n")
            with open(j.d.parent / "ended.txt", "a") as o: o.write(line + "\n")
            (j.d.parent / "alarm").write_text(line + "\n")
        if g.get("asked"):
            if now - g["asked"] > FORCE_S and not g.get("forced"): g["forced"] = now; put(f, known); say("still there, kill -9"); os.kill(g["pid"], signal.SIGKILL)
            continue
        try: log = open(R / "log.txt", "rb")
        except FileNotFoundError: continue
        with log:
            end = log.seek(0, 2); log.seek(max(0, end - 65536)); n = re.findall(rb"\bf3d=(\d+)", log.read())
            if not n: continue
            k, n = (j.name, g["pid"]), max(map(int, n)); leaving = (R / "stop").exists()
            if not leaving: log.seek(max(0, end - 4194304)); leaving = STILL.get(k, (None,))[0] == n and re.search(rb"XNATIVE_STOP_FILE detected|\[EXIT_DRAIN\]|\] window-exit: ", log.read()) is not None
        if not leaving or STILL.get(k, (None,))[0] != n: STILL[k] = n, now; continue      # the time counts from when it was both: leaving and without a new picture
        g["f3d"], g["still"] = n, now - STILL[k][1]
        if g["still"] > STUCK_S and ours(j, R, g):
            g["asked"] = now; put(f, known); say("kill"); os.kill(g["pid"], signal.SIGTERM)


STALE_S = float(os.environ.get("XN_QUEUE_STALE_S", 300))
def left_over(q, all_, now=None):
    """A game that began during a job and is still there STALE_S after that job ended holds up every flight (24 Dec 2026: three and a half hours).
    Writes it to <queue>/alarm, which `list` shows and `alarm` waits for. Never touches the game."""
    now, out = now or time.time(), []
    for p in L.games():
        w = subprocess.run(["ps", "-o", "etime=", "-p", str(p)], capture_output=True, text=True).stdout.strip()
        if not w: continue
        d, _, t = w.rpartition("-"); n = [int(x) for x in t.split(":")]
        born = time.time() - int(d or 0) * 86400 - sum(x * 60 ** i for i, x in enumerate(reversed(n)))
        j = next((j for j in all_ if j.start and j.result and j.start["at"] - 1 <= born <= j.result["at"]), None)
        if j and now - j.result["at"] > STALE_S and not any(o.start and not o.result and o.j["kind"] != "build" and o.start["at"] - 1 <= born for o in all_):
            out.append(f"the game of {j.name} (process {p}) is still there {(now - j.result['at']) / 60:.0f} minutes after its job ended; no flight can start. "
                       f"Thread {j.j.get('by') or 'unknown'} ends it itself, this one process only: check that {p} is still that game, kill {p}, wait a minute, only then kill -9 {p}; then tell the coordinator "
                       "(runs/research/decisions-2026-12-24.md, 07:53)")
    if out: (q / "alarm").write_text("\n".join(out) + "\n")
    elif not ((q / "alarm").exists() and (q / "alarm").read_text().startswith("[queue]") and time.time() - (q / "alarm").stat().st_mtime < 60): (q / "alarm").unlink(missing_ok=True)      # what `stuck` said stays for a minute


def alone(q):
    """Held while jobs are started, reordered or taken out."""
    f = open(q / "change", "w"); fcntl.flock(f, fcntl.LOCK_EX)
    return f


def wanted(j, all_, why, paused):
    """Why this --yields job must make room, or None."""
    if paused: return "the queue is paused: " + paused
    if n := next((o.name for o in all_ if o is not j and not o.j.get("yields") and why.get(o.name) == f"{j.name} runs"), None): return f"{n} waits"
    fam = L.family(j.start["pid"]); return next((f"somebody waits for the GPU lock: {t[:120]}" for p, t in L.waiting(L.lock_dir()) if int(p.name.rsplit("-", 1)[-1]) not in fam), None) if (L.lock_dir() / "waiting").is_dir() else None

def make_room(j, reason):
    """Asks its game to stop, never by force. Before there is a flight folder nothing can be asked: the next look does it."""
    if (j.d / "yielded").exists(): return
    if open_ := [r for r in tags(j) if not (r / "meta.json").exists()]:
        for r in open_: (r / "stop").touch()
        (j.d / "yielded").write_text(f"{time.strftime('%H:%M:%S')} {reason}\n")


REPLAYS = replays.REPLAYS                                     # hold up to 10 GB on the GPU; ended by a signal they take the display along
QUIET_S, QUIET_BAD_S = (float(x) for x in os.environ.get("XN_QUEUE_QUIET_S", "5,30").split(","))
FAMILY = {}                                                  # process of the GPU job that runs or ran last: its name


def watch_family(all_):
    """Notes which programs belong to the GPU job that runs, so that their end can be waited for also when the job itself is gone."""
    for j in all_:
        if j.start and not j.result and j.j["kind"] != "build":
            rows = subprocess.run(["ps", "-o", "pid=,comm=", "-p", ",".join(map(str, L.family(j.start["pid"])))], capture_output=True, text=True).stdout.splitlines()
            for r in rows:
                p, n = r.split(None, 1); n = n.strip().rsplit("/", 1)[-1]
                if L.gpu_user(n) or n.startswith(REPLAYS): FAMILY[int(p)] = n


def unsettled(all_, now):
    """Why the next GPU job must wait, or None: every GPU program of the last one is gone, and the driver had a moment to take its memory down.
    When replays of 10 GB were stopped and started within seconds, the display server once hung in the driver and macOS logged out."""
    for p, n in list(FAMILY.items()):
        name = subprocess.run(["ps", "-o", "comm=", "-p", str(p)], capture_output=True, text=True).stdout.strip().strip("()").rsplit("/", 1)[-1]
        if name and (name in n or n in name): return f"process {p} ({n}) of the last job is still ending"
    last = max((j for j in all_ if j.start and j.result and j.j["kind"] != "build"), key=lambda j: j.result["at"], default=None)
    if last:
        need = QUIET_BAD_S if (last.d / "late").exists() or (last.d / "stopped.txt").exists() or last.result.get("rc") not in (0, None) else QUIET_S
        if now - last.result["at"] < need: return f"{need:g} seconds of rest for the GPU after {last.name}"
    FAMILY.clear()


class NoCompiler(Exception): pass


def compiler_works(q):
    """Whether a program started by this server reaches the Mac's shader compiler. It does not once the app session that started the server has
    ended (31 December 2026: every game from 00:03 on died within a minute). A server cannot mend that, nor can one it starts itself."""
    probe = os.environ.get("XN_COMPILER_PROBE") or Path(L.REPO) / "runs/bin/compiler_probe"
    for _ in range(2):                                       # one refusal may be chance
        try: r = subprocess.run([str(probe)], stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=30)
        except (OSError, subprocess.TimeoutExpired): return True  # no answer is no proof: the jobs go on as before
        if r.returncode != 1: break
    note = q / "no_compiler"
    if r.returncode != 1: note.unlink(missing_ok=True); return True
    note.write_text(f"{time.strftime('%F %T')}: {r.stdout.strip()[:200]}\n"); return False


def tick(q):
    held = alone(q); all_ = jobs(q); watch_family(all_)
    for j in all_:
        if not j.start or j.result: continue
        rc, late = j.d / "rc", (j.d / "late").exists()
        if rc.exists() or not running(j.start["pid"]):
            finish(j, int(rc.read_text()) if rc.exists() else -1, f"took longer than {2 * j.j['minutes'] + 2:g} minutes" if late else None if rc.exists() else "its script was ended from outside, so this says nothing about what it tests" + (f" (the queue's server was replaced while it ran, {(j.d / 'server_new').read_text().strip()})" if (j.d / "server_new").exists() else ""))
        else:
            overdue(j, all_)
            if j.j["kind"] != "build":
                one_too_long(j)
                no_case(j)
                if int(time.time()) % 10 == 0 or STUCK_S < 10: stuck(j)
    if int(time.time()) % 10 == 0 or STALE_S < 10: left_over(q, jobs(q))
    paused = (q / "paused").read_text() or "?" if (q / "paused").exists() else ""
    if y := [j for j in jobs(q) if j.j.get("yields") and j.start and not j.result]:
        now = jobs(q); _, w = choose(now)
        for j in y:
            if reason := wanted(j, now, w, paused): make_room(j, reason)
    if paused: return
    all_ = jobs(q); go, why = choose(all_)
    for j in all_:
        if isinstance(w := why.get(j.name), tuple): finish(j, -1, "not run: " + w[1])
    if any(j.j["kind"] != "build" for j in go):
        if unsettled(all_, time.time()): go = [j for j in go if j.j["kind"] == "build"]
        elif not compiler_works(q): raise NoCompiler
    for j in go: launch(j)


def code():
    """When the text of this program or of the lock was last changed."""
    try: return tuple(Path(f).stat().st_mtime_ns for f in (__file__, L.__file__, replays.__file__))
    except OSError: return None


def renewed(q, was):
    """Whether the server should start over with its new text: it changed, it can be read, and nothing runs that watches over a job."""
    if (now := code()) in (None, was) or any(j.start and not j.result for j in jobs(q)) or unsettled(jobs(q), time.time()): return False
    try:
        for f in (__file__, L.__file__): compile(Path(f).read_text(), str(f), "exec")
    except (OSError, SyntaxError, ValueError): return False
    return now == code()


STARTED = code()


def serve(q):
    """Runs on its own: the caller's child ends at once, so the server has no parent command, and ending the process tree of whoever called
    takes neither the server nor its jobs along.
    It still ends by itself after 10 minutes without a job; to stop it: kill the process that `lsof -t runs/queue/server` names."""
    if os.fork(): os._exit(0)
    if os.getsid(0) != os.getpid(): os.setsid()
    for _ in range(100):                                     # until the parent is gone
        if os.getppid() == 1: break
        time.sleep(.01)
    f = open(q / "server", "w")
    try: fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError: return
    idle = time.time(); at = time.strftime("%F %T"); text = STARTED
    with open(q / "server.log", "a") as g: g.write(f"{at} server {os.getpid()} starts, parent {os.getppid()}\n")
    for j in jobs(q):                                        # started by an earlier server: the job's own log says so
        if j.start and not j.result:
            (j.d / "server_new").write_text(at + "\n")
            with open(j.d / "out.txt", "a") as g: g.write(f"[queue] {at}: the queue's server was replaced while this job ran\n")
    while time.time() - idle < 600:                          # ends by itself; add, wait and list start it again
        signal.signal(signal.SIGCHLD, signal.SIG_DFL)
        try:
            while os.waitpid(-1, os.WNOHANG)[0]: pass
        except ChildProcessError: pass
        if renewed(q, text):
            with open(q / "server.log", "a") as g: g.write(f"{time.strftime('%F %T')} server {os.getpid()} starts over with its new text\n")
            f.close(); return ensure(q)
        try: tick(q)
        except NoCompiler:                                     # jobs that run go on; the next add, wait or list starts a server from a living session
            with open(q / "server.log", "a") as g: g.write(f"{time.strftime('%F %T')} server {os.getpid()} ends: no shader compiler from here, no job was started\n")
            time.sleep(float(os.environ.get("XN_COMPILER_PAUSE", 10))); return     # a compiler that is really gone is asked six times a minute, not sixty
        except Exception as e:                                 # one odd job must not stop the others
            with open(q / "server.log", "a") as g: g.write(f"{time.strftime('%F %T')} {type(e).__name__}: {e}\n")
        if any(not j.result for j in jobs(q)): idle = time.time()
        time.sleep(1)


def ensure(q):
    """Starts the program that does the work, unless it runs. It outlives whoever called."""
    with open(q / "server", "a") as f:
        try: fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError: return
    subprocess.Popen([sys.executable, "-B", str(Path(__file__).resolve()), "serve"], cwd=q, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)


def sign():
    """Starts the sign that tells what runs, unless it runs or was hidden. Nothing here depends on it."""
    f = Path(L.REPO) / "runs/sign/start.sh"
    if os.environ.get("XN_QUEUE_DIR") or not f.exists(): return
    try: subprocess.run(["bash", str(f), "auto"], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
    except (OSError, subprocess.SubprocessError): pass


def idle(q, seconds):
    """Waits until neither a job of the queue nor anything else held the GPU for so long. Builds don't count as use of it."""
    since = time.time(); lock = os.open(L.lock_dir() / "gpu", os.O_RDWR | os.O_CREAT, 0o644)
    while time.time() - since < seconds:
        ensure(q); all_ = jobs(q); used = any(j.start and not j.result and j.j["kind"] != "build" for j in all_) or bool(L.games())
        if L.grab(lock, fcntl.LOCK_SH): fcntl.flock(lock, fcntl.LOCK_UN)
        else: used = True
        if used: since = time.time()
        time.sleep(1)
    print(f"The GPU has had nothing to do since {time.strftime('%H:%M:%S', time.localtime(since))}."); show(q)


def told(j):
    r = j.result
    return f"{j.name}: {'DONE' if r['ok'] else 'NOT GOOD'} after {r['minutes']} min, exit code {r['rc']}" + "".join(f"\n  {b}" for b in r["bad"] + [f"note: {n}" for n in r.get("notes", [])]) + (f"\n  flights: {' '.join(r['flights'])}" if r["flights"] else "") + ("\n  no folder of a flight found in runs/bench, so camera and faults are NOT checked" if r.get("unseen") else "") + f"\n  output: {j.d / 'out.txt'}"


def show(q):
    if (n := q / "no_compiler").exists(): print("NO GPU JOB STARTS: the shader compiler does not answer the queue's server, " + n.read_text().strip())
    all_ = jobs(q); now = time.time(); at = lambda t: time.strftime("%H:%M", time.localtime(t))
    waiting = [j for j in all_ if not j.start and not j.result]
    memory = memory_gb() if any(j.j["game"] for j in waiting) else None
    _, why = choose(all_, memory=lambda needs=None, grew=None: room(needs, grew, memory))
    if (q / "paused").exists(): print("PAUSED:", (q / "paused").read_text())
    if (q / "alarm").exists(): print("ALARM:", (q / "alarm").read_text().strip())
    for j in sorted((j for j in all_ if j.start and not j.result), key=lambda j: j.start["at"]): print(f"runs     {j.name:22} {j.j['kind']:5} since {at(j.start['at'])}, {(now - j.start['at']) / 60:.0f} of about {j.j['minutes']:g} min  {j.j['by']}")
    for j in sorted(waiting, key=lambda j: -j.prio()):
        detail = ""
        if j.j["game"]:
            wanted, free = budget(j.j.get("needs"), j.j.get("grew"), memory)
            detail = f"  needs {wanted:.1f} GB, {free:.1f} GB free below {L.FULL_PCT}%"
        print(f"waits    {j.name:22} {j.j['kind']:5} priority {j.prio():.1f}, about {j.j['minutes']:g} min  {j.j['by']}  {why.get(j.name, 'starts now')}{detail}")
    for j in sorted((j for j in all_ if j.result), key=lambda j: j.result["at"])[-10:]: print(f"{'done' if j.result['ok'] else 'NOT GOOD':8} {j.name:22} {j.j['kind']:5} {at(j.result['at'])}  {j.result['minutes']} min  {'; '.join(j.result['bad'])[:120]}")


def main():
    argv = sys.argv[1:]; cut = argv.index("--") if "--" in argv else len(argv)
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("what", choices="add wait idle alarm list hold prio drop pause resume serve".split()); p.add_argument("name", nargs="?"); p.add_argument("value", nargs="?")
    p.add_argument("--no-preflight", action="store_true")
    p.add_argument("--kind", choices=["alone", "gpu", "build"]); p.add_argument("--prio", type=float, default=0); p.add_argument("--minutes", type=float, default=10)
    p.add_argument("--each", type=float, default=EACH); p.add_argument("--urgent", action="store_true", help="add: priority 50, for one waiting or running job a thread (--by) at a time")
    p.add_argument("--after", action="append", default=[]); p.add_argument("--by", default=""); p.add_argument("--game", action="store_true", help="a gpu job that starts a game; one whose scripts show it counts as one anyway"); p.add_argument("--needs", type=float, help="GB of memory a short game grows by (18 to 23; without it 23, a long one)"); p.add_argument("--memory", type=float, help=f"GB that one program of a gpu or alone job without a game may take, 8 to {L.ALLOW_GB}: without it the guard ends it at {L.OUTSIDE_GB}; the job waits until there is room"); p.add_argument("--no-game", action="store_true", help="an alone job without a game, such as a timed replay: it need not wait for the memory a game takes"); p.add_argument("--yields", action="store_true", help="a long game for idle hours that makes room for everything else"); p.add_argument("--end-stuck", action="store_true", help="the queue ends this job's own game when it hangs in its exit")
    p.add_argument("--say", default="", help='what is tested, in plain words for the person: "Beach chairs, softer textures". Stands over the game\'s window and in the menu bar (tools/sign)')
    p.add_argument("--tried", default="", help="gpu and alone: what passed without the GPU"); p.add_argument("--decides", default="", help='gpu and alone: "YES: what we do then NO: what we do then"')
    p.add_argument("--case", default="", help="a line of the game's log that shows the case came up; without it the game is stopped early"); p.add_argument("--case-by", type=float, default=4, help="minutes after the first scene label")
    p.add_argument("--games", type=int, default=0, help="how many games the job starts, for \"2 of 3\" there; XN_SAY=... in front of a game's command names its part")
    a, cmd = p.parse_args(argv[:cut]), argv[cut + 1:]; q = folder()
    if a.what == "serve": return serve(q)
    if a.what == "list": ensure(q); return show(q)
    if a.what == "alarm":                                    # ends when there is one
        while not (q / "alarm").exists(): ensure(q); time.sleep(5)
        return print("ALARM:", (q / "alarm").read_text().strip())
    if a.what == "idle": return idle(q, float(a.name or 3) * 60)
    if a.what == "pause": return put_text(q / "paused", a.name or "no reason given")
    if a.what == "resume": (q / "paused").unlink(missing_ok=True); return ensure(q)
    if not a.name or not re.fullmatch(r"[A-Za-z0-9][\w.-]*", a.name): p.error("which job? Letters, digits, - _ .")
    d = q / a.name
    if a.what == "add":
        if not a.kind or not cmd: p.error("--kind and a command after -- are needed")
        if a.kind != "build" and not os.environ.get("XN_QUEUE_NO_GATE"):      # the variable is for the tests of this file
            if len(a.tried.strip()) < 15: sys.exit('not queued: --tried "..." is missing: what passed without the GPU (start, leftover files, the reader on made-up results)?')
            if not re.search(r"\bYES:\s*\S.*\bNO:\s*\S", a.decides, re.S): sys.exit('not queued: --decides "YES: ... NO: ..." is missing: which one result is it for, and what do we do for either answer?')
        if a.case:
            try: re.compile(a.case)
            except re.error as e: p.error(f"--case: {e}")
        if missing := [n for n in a.after if not Job(q / n).exists()]: sys.exit(f"there is no job {missing[0]}: add it first")
        if a.prio > CAP: print(f"priority {CAP} at most from add; ask the coordinator for more (xn_queue.py prio)"); a.prio = CAP
        if a.urgent:
            if not a.by: p.error("--urgent needs --by: one urgent job a thread")
            if other := [j.name for j in jobs(q) if not j.result and j.j.get("by") == a.by and j.j["prio"] > CAP]: print(f"not urgent: {other[0]} of the same thread is, and only one may be")
            else: a.prio = URGENT
        if a.yields and a.kind != "gpu": p.error("--yields goes with --kind gpu")
        if not 0 < a.minutes <= (LONGEST if a.yields else 60): p.error("--minutes: up to 60")
        if a.kind == "build" and not os.environ.get("XN_QUEUE_NO_DATA") and (w := no_data(cmd, os.getcwd())):
            sys.exit(f"not queued: the worktree {w[0]} has no data link, the build would fail. Make it with:  ln -s ../../data {L.REPO}/.worktrees/{w[0]}/data   (XN_QUEUE_NO_DATA=1: queue it anyway)")
        env = {k: v for k, v in os.environ.items() if KEEP_ENV.fullmatch(k) and k != "XN_LOCK_HELD"}
        if Path(XCODE).is_dir(): env.setdefault("DEVELOPER_DIR", XCODE)
        skip = a.no_preflight or bool(os.environ.get("XN_QUEUE_NO_CHECK"))
        if not skip:
            refused, message = preflight(cmd, os.getcwd(), env, adding=True, after=bool(a.after))
            if message: print(message)
            if refused: sys.exit("not queued, see preflight above (--no-preflight to skip)")
        if a.needs and not 18 <= a.needs <= L.GAME_NEEDS_GB: p.error("--needs: 18 to 23")
        if a.game and a.no_game: p.error("--game or --no-game")
        if a.memory and (a.kind == "build" or not L.OUTSIDE_GB < a.memory <= L.ALLOW_GB): p.error(f"--memory: over {L.OUTSIDE_GB}, at most {L.ALLOW_GB}, for a gpu or alone job")
        grew = time_warning(q, cmd, a.minutes, a.needs)
        sign_of = a.kind != "build" and starts_game(cmd, os.getcwd())
        if sign_of and (a.no_game or a.kind == "gpu" and not a.game): print(f"counts as a game and waits for its memory: {sign_of}")
        game = a.game or a.yields or bool(sign_of) or a.kind == "alone" and not a.no_game
        if a.memory and game: sys.exit("not queued: --memory is for jobs without a game")
        try: d.mkdir()
        except FileExistsError: sys.exit(f"the name {a.name} is taken")
        job = dict(cmd=cmd, no_preflight=skip, kind=a.kind, prio=a.prio, minutes=a.minutes, each=a.each, after=a.after, by=a.by, game=game, no_game=a.no_game, needs=a.needs, end_stuck=a.end_stuck, yields=a.yields, cwd=os.getcwd(), added=time.time(), env=env, say=a.say.strip(), games=a.games)
        if grew: job["grew"] = grew
        if a.memory: job["memory"] = a.memory
        job.update(tried=a.tried, decides=a.decides)
        if a.case: job.update(case=a.case, case_by=a.case_by)
        put(d / "job.json", job)
        if a.kind != "build" and not a.say.strip(): print('no --say "...": the person sees only the name of this job over its window')
        sign()
        ensure(q); print(f"{a.name} is in, {a.each:g} minutes at most for one game (--each). Run in the background: xn_queue.py wait {a.name}"); return
    if not Job(d).exists(): sys.exit(f"there is no job {a.name}")
    if a.what == "wait":
        while not (j := Job(d)).result:
            if not d.exists(): sys.exit(f"{a.name} was taken out")
            ensure(q); time.sleep(1)
        print(told(j)); return 0 if j.result["ok"] else 1
    held = alone(q); j = Job(d)
    if j.start or j.result: sys.exit(f"{a.name} has started already")
    if a.what == "hold":                                     # hold NAME "why"; without a reason it may go again
        j.j["hold"] = a.value or ""; return put(d / "job.json", j.j)
    if a.what == "prio":
        try: j.j["prio"] = float(a.value)
        except (TypeError, ValueError): p.error("which priority?")
        return put(d / "job.json", j.j)
    put(d / "result.json", {"ok": False, "rc": -1, "bad": ["taken out"], "flights": [], "at": time.time(), "minutes": 0})


def put_text(path, text): path.write_text(text)


if __name__ == "__main__":
    sys.exit(main())
