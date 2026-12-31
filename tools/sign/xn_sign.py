#!/usr/bin/env python3
"""What the sign (xn_sign.m) shows: which test runs, in plain words. Only reads; the queue decides nothing by it.

  xn_sign.py state        what runs, what waits in which order, as JSON
  xn_sign.py game PID     is this game a test or the user's own, and what its window should say, as JSON

The words of a job, first one that is there:
  1. "say" in its job.json                       xn_queue.py add ... --say "Beach chairs, softer textures" --games 3
  2. runs/sign/words.txt, a line  JOB = words    for jobs that wait already; the file is read each time
  3. the same file, a line  @THREAD = words      the thread that filed it (--by)
  4. the job's name, with "no description"
A part of a job that starts several games: XN_SAY="softer textures" in front of that game's command. Games are counted by themselves; the total needs --games.
"""
import ctypes, json, os, re, subprocess, sys
from pathlib import Path
sys.dont_write_bytecode = True
W = Path(os.environ.get("XN_SIGN_ROOT") or subprocess.check_output(["git", "-C", str(Path(__file__).resolve().parent), "rev-parse", "--path-format=absolute", "--git-common-dir"], text=True).strip() + "/..").resolve()
sys.path.insert(0, str(W / "tools/bench"))
import xn_queue as Q

OWN = re.compile(r"--temp \S*/(runs/play|data/t_drive)")        # the user's saves: such a game is never called a test


def words():
    out = {}
    try: lines = (W / "runs/sign/words.txt").read_text(errors="replace").splitlines()
    except OSError: return out
    for l in lines:
        k, eq, v = l.partition("=")
        if eq and v.strip() and not l.startswith("#"): out[k.strip()] = v.strip()
    return out


def say(name, job, w=None):
    w = words() if w is None else w; by = job.get("by") or ""
    return str(job.get("say") or "").strip() or w.get(name) or (w.get("@" + by) if by else None) or f"{name} (no description)"


def live(q):
    """The jobs that have not ended, and those they wait for. The thousands of others are only looked at, not read."""
    out = {}
    def take(n):
        if n in out: return
        j = Q.Job(q / n)
        if not j.exists(): return
        out[n] = j
        for a in j.j["after"]: take(a)
    for e in os.scandir(q):
        if e.is_dir() and not os.path.exists(e.path + "/result.json"): take(e.name)
    return list(out.values())


def state(q):
    all_, w = live(q), words(); _, why = Q.choose(all_, memory=lambda *_: True); by = {j.name: j for j in all_}
    def urgent(j, seen=()): return max([j.prio()] + [urgent(o, (*seen, j.name)) for o in all_ if not o.result and j.name in o.j["after"] and o.name not in seen])
    def row(j): return {"name": j.name, "say": say(j.name, j.j, w), "kind": j.j["kind"], "minutes": j.j["minutes"]}
    runs = [dict(row(j), pid=j.start["pid"], since=j.start["at"], waits=j.j["kind"] != "build" and Q.lock_waits(j.start["pid"])) for j in all_ if j.start and not j.result]
    held = lambda j: isinstance(Q.blocked(j, by), str) and j.j.get("hold")
    waits = [row(j) for j in sorted((j for j in all_ if not j.start and not j.result and not held(j)), key=lambda j: (Q.blocked(j, by) is not None, -urgent(j), j.j["added"]))]
    try: paused = (q / "paused").read_text().strip() or "paused"
    except OSError: paused = None
    return {"paused": paused, "runs": sorted(runs, key=lambda r: r["since"]), "next": waits}


def procargs(pid):
    """(arguments, environment) of a process of ours, read from the system: no ps, so it costs nothing beside a timed test."""
    libc = ctypes.CDLL(None); n = ctypes.c_size_t(1 << 20); buf = ctypes.create_string_buffer(n.value); mib = (ctypes.c_int * 3)(1, 49, pid)   # CTL_KERN, KERN_PROCARGS2
    if libc.sysctl(mib, 3, buf, ctypes.byref(n), None, 0): return [], {}
    raw = buf.raw[:n.value]; argc = int.from_bytes(raw[:4], sys.byteorder); rest = raw[4:]
    rest = rest[rest.find(b"\0"):].lstrip(b"\0"); f = [x.decode(errors="replace") for x in rest.split(b"\0")]
    return f[:argc], dict(x.split("=", 1) for x in f[argc:] if "=" in x)


def parents(pid):
    """The process, its parent and so on, without the first process of the Mac."""
    rows = {}
    for l in Q.subprocess.run(["ps", "-axo", "pid=,ppid="], capture_output=True, text=True).stdout.splitlines():
        a, b = map(int, l.split()); rows[a] = b
    out = []
    while pid > 1 and pid not in out: out.append(pid); pid = rows.get(pid, 0)
    return out


def version(path):
    if m := re.search(r"/runs/play/version-([\w.]+)/", path): return "version " + m[1]
    if m := re.search(r"/\.worktrees/([\w.-]+)/", path): return "trial build " + m[1]
    return "WinMac" if re.search(r"winmac", path, re.I) else ""


def title(what, part="", n=0, total=0, vers=""):
    count = f" ({n} of {total})" if total >= max(n, 2) and n else f" (game {n})" if n > 1 else ""
    return "Test: " + what + (f", {part}" if part else "") + count + (f"  ·  {vers}" if vers else "")


def game(q, pid):
    args, env = procargs(pid); line = " ".join(args)
    if not args: return {"kind": "gone"}
    if OWN.search(line): return {"kind": "own"}
    up = parents(pid); j = next((j for j in live(q) if j.start and not j.result and j.start["pid"] in up), None)
    vers = version(line if re.search(r"winmac", line, re.I) else args[0])
    if not j and vers == "WinMac":                            # Wine cuts the tie to the job that started it; only one test runs at a time
        one = [x for x in live(q) if x.start and not x.result and x.j["kind"] != "build"]; j = one[0] if len(one) == 1 else None; up += [j.start["pid"]] if j else []
    if not j:
        m = re.search(r"runs/(?:bench|launcher|wreck|research)/([\w.-]+)", line)
        return {"kind": "test", "short": m[1], "title": title(f"{m[1]} (started outside the queue)", vers=vers)} if m else {"kind": "own"}      # in doubt it is the user's
    part = env.get("XN_SAY") or next((e["XN_SAY"] for p in up[1:up.index(j.start["pid"]) + 1] if "XN_SAY" in (e := procargs(p)[1])), "")
    flights = [r.name for r in Q.tags(j)]; n = next((i + 1 for i, r in enumerate(flights) if f"runs/bench/{r}/" in line + "/"), 0)
    total = int(j.j.get("games") or 0); what = say(j.name, j.j)
    return {"kind": "test", "job": j.name, "short": what + (f" {n}/{total}" if total > 1 and n else ""), "title": title(what, part, n, total, vers)}


if __name__ == "__main__":
    q = Q.folder()
    if sys.argv[1:] == ["state"]: print(json.dumps(state(q)))
    elif len(sys.argv) == 3 and sys.argv[1] == "game": print(json.dumps(game(q, int(sys.argv[2]))))
    else: sys.exit(__doc__)
