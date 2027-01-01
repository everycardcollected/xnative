"""Which jobs of the queue start a replay (drawtape, raytape, tilerace), and whether one may start now.
A replay holds up to 10 GB on the GPU. On 31 December 2026 the display hung twice behind one: at 00:02 after replays were killed, at 14:18 in the
release of one that had ended by itself. Before the second hang the graphics driver held 7.4 GB of kernel memory, after the restart 0.2 GB.
The file no_replays in the queue's folder, with the reason as its text, stops them all.
At 19:22 a third one, started while a job prepared pipelines, loaded too slowly and then waited 228 s for one batch of its unmapping; such a job
ran near the two hangs as well. So none starts while pipelines are prepared, and the queue starts no build beside one.
So: no replay above a limit of that memory, and none without the ending that gives its memory back in steps."""
import hashlib, os, re, subprocess, time
from pathlib import Path

REPLAYS = ("drawtape", "raytape", "tilerace")
GENTLE = b"XN_REPLAY_GENTLE_END_1"        # stands in the program, tools/raytape/replay.h
GENTLE2 = b"XN_REPLAY2_GENTLE_END_1"      # the same for the player of tools/replay2, which has its own rules: one load, a memory limit, no restart after an error
LIMIT_GB = 1.5                             # until the games after the restart give a better one; the file kernel_gb in the queue's folder changes it
AGE_S, SCRIPTS_S = 10, 60                   # so long a reading of the memory and of a job's scripts holds
WORD = re.compile(r"""[^\s"'`;|&<>()=,]+""")
MACHO = {b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe"}


def kernel_gb():
    """The graphics driver's kernel memory (IOGPUFamily.API) in GB; None: can't be read."""
    try: text = subprocess.run(["/usr/bin/zprint"], stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace", timeout=10).stdout
    except (OSError, subprocess.SubprocessError): return None
    m = re.search(r"IOGPUFamily\.API\s.*?(\d+)K\s*$", text, re.M)
    return int(m[1]) / 1048576 if m else None


def limit(q):
    try: return float((q / "kernel_gb").read_text())
    except (OSError, ValueError): return LIMIT_GB


def program(p):
    try:
        with open(p, "rb") as f: return f.read(4) in MACHO
    except OSError: return False


def player(p):
    """The player of tools/replay2; its bare name is too common, so the folder counts too."""
    return Path(p).name == "play" and "replay2" in Path(p).parts


def gentle(p):
    try: return (GENTLE2 if player(p) else GENTLE) in Path(p).read_bytes()
    except OSError: return False


def expand(word, names):
    for _ in range(4):
        new = re.sub(r"\$(?:\{(\w+)(?::?-([^}]*))?\}|(\w+))", lambda m: names.get(m[1] or m[3], m[2] or m[0]), word)
        if new == word: break
        word = new
    return word


def replays(cmd, cwd, repo):
    """(replay programs the command starts, names that look like one but lead to no file). Read from the command and from the scripts it names, four
    deep. A name put together while the script runs can't be followed; it counts as a replay that can't be looked at."""
    found, lost, seen = set(), set(), set()
    at = next((i for i, w in enumerate(cmd) if w.endswith((".sh", ".py", ".zsh", ".bash"))), len(cmd))
    todo = [(w, [Path(cwd)], {str(i): v for i, v in enumerate(cmd[at + 1:], 1)}) for w in cmd]
    for _ in range(5):
        nxt = []
        for word, bases, names in todo:
            word = expand(word, names); base = word.rsplit("/", 1)[-1]
            replay = player(word) or base.startswith(REPLAYS) and Path(base).suffix not in (".sh", ".py", ".md", ".txt", ".mm", ".m", ".inc", ".h", ".tsv", ".json", ".log")
            script = base.endswith((".sh", ".py", ".zsh", ".bash"))
            if not replay and not script: continue
            files = [b / word for b in bases + [Path(repo)]] if "$" not in word else []
            f = next((f for f in files if f.exists()), None)
            if replay:
                if f and f.is_file() and program(f): found.add(os.path.realpath(f))
                elif not f and "/" in word: lost.add(word)
                continue
            if base == "watched.sh": continue                     # names no program itself, it starts the one it is given
            if not f or not f.is_file() or (f := Path(os.path.realpath(f))) in seen: continue
            seen.add(f); text = re.sub(r"(?m)^\s*#.*$", "", f.read_text(errors="replace"))
            here = {**{k: v for k, v in names.items() if k.isdigit()}, "0": str(f), "PWD": str(repo)}
            here.update({k: v for k, v in re.findall(r"""(?:^|[\s;(])(\w+)=["']?([^\s"';&|()]+)""", text)})
            for k in re.findall(r"""(\w+)=["']?\$\(cd ["']?\$\(dirname""", text): here[k] = str(f.parent)
            inside = [f.parent, *bases]
            for to in re.findall(r"""(?:^|[\s;&|{(])cd ["']?([^\s"';&|)]+)""", text):
                if "$" not in (to := expand(to, here)): inside.append(f.parent / to)
            nxt += [(w, inside, here) for w in dict.fromkeys(WORD.findall(text))]
        todo = nxt
    return found, lost


_read, _why = [0.0, None], {}
_made = [0.0, None]
MAKES = r"^[^ ]*xnative_run --(precompile|compile-stage|stage-keys)|^[^ ]*[Pp]ython[^ ]* .*ahead\.py"     # programs that prepare pipelines; watched.sh has the same


def making():
    """Whether a program prepares pipelines now (one that stands still counts too); also when that can't be read."""
    try: return subprocess.run(["/usr/bin/pgrep", "-f", MAKES], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, timeout=10).returncode != 1
    except (OSError, subprocess.SubprocessError): return True


STANDING = "NO REPLAY OF ANY KIND: ground82-3"      # how the block of 31 Dec 2026 begins; watched.sh puts another text there after a bad ending
def replay2_ok(job, q):
    """The user's yes of 1 Jan 2027, 09:15 PST: runs of tools/replay2 without asking each time, one at a time, at most 1 GB (2 GB since 10:03 PST, their answer on a card), and a full stop after any
    stall or chip error. So past the standing block goes only: kind alone, `bash .../watched.sh PLAYER ...` and nothing around it, a player whose md5
    stands in runs/queue/replay2_ok (Megacook writes it after a review), -limit-mib up to 5120 once (the user, 1 Jan 2027, 11:38 PST). Any other text in no_replays stops it too."""
    c = job.get("cmd") or []
    try:
        if not (q / "no_replays").read_text().startswith(STANDING) or job.get("kind") != "alone" or len(c) < 4 or c[0] not in ("bash", "/bin/bash"): return False
        if Path(c[1]).name != "watched.sh" or "# replay2 checks" not in Path(c[1]).read_text() or not player(c[2]) or not os.path.isabs(c[2]): return False
        if "-sets-ok" in c: return False      # changed compute shaders: no, says the review of 1 Jan 2027 (REVIEW19.md, 2.3), until every write is checked against the pages that get restored
        if c.count("-limit-mib") != 1 or not 0 < int(c[c.index("-limit-mib") + 1]) <= 5120: return False
        return hashlib.md5(Path(c[2]).read_bytes()).hexdigest() in (q / "replay2_ok").read_text().split()
    except (OSError, ValueError, IndexError): return False


def look(name, job, repo, now):
    if name not in _why or now - _why[name][0] > SCRIPTS_S: _why[name] = now, replays(job["cmd"], job.get("cwd") or repo, repo)
    return _why[name][1]


def starts(name, job, repo, now=None):
    """Whether this job starts a replay: no build may start beside it."""
    return job.get("kind") != "build" and bool(job.get("cmd")) and bool(look(name, job, repo, now or time.time())[0])


def why_not(name, job, q, repo, busy=False, now=None):
    """Why this GPU job may not start now, or None. Only for jobs that start a replay. busy: another GPU job runs, nothing is looked at beside it."""
    now = now or time.time()
    if busy or job.get("kind") == "build" or not job.get("cmd"): return None
    found, lost = look(name, job, repo, now)
    if job.get("game"): lost = ()                            # games have folders and names with these words
    if not found and not lost: return None
    if (stop := q / "no_replays").exists() and not replay2_ok(job, q): return "no replay for now: " + (stop.read_text().strip() or "no reason given")
    if old := sorted(p for p in found if not gentle(p)): return f"replay program without the new ending, build it again: {old[0].removeprefix(str(repo) + '/')}"
    if lost: return f"can't find the replay program it starts, write its path out: {sorted(lost)[0]}"
    if now - _made[0] > AGE_S: _made[:] = now, making()
    if _made[1]: return "no replay while pipelines are prepared"
    if now - _read[0] > AGE_S: _read[:] = now, kernel_gb()
    if _read[1] is None: return "no replay: the graphics driver's kernel memory can't be read (zprint)"
    if _read[1] > (most := limit(q)): return f"no replay: the graphics driver holds {_read[1]:.1f} GB of kernel memory, limit {most:g} (only a restart is known to free it)"
    return None


def note(q, name):
    """One line before each GPU job, so that the growth from job to job can be read."""
    gb = kernel_gb()
    with (q / "kernel.tsv").open("a") as f: f.write(f"{time.strftime('%F %T')}\t{'?' if gb is None else f'{gb:.3f}'}\t{name}\n")
