"""xn_queue.py with harmless jobs (sleep, sh) in a folder and lock of its own: order, one flight at a time, builds, failures, verdicts."""
import json, os, shutil, subprocess, sys, tempfile, time
from pathlib import Path
sys.dont_write_bytecode = True
H = Path(__file__).resolve().parent; sys.path.insert(0, str(H))
import xn_lock as L
base = Path(L.REPO) / "runs/tmp"; base.mkdir(parents=True, exist_ok=True)
T = Path(tempfile.mkdtemp(prefix="queue-", dir=base)); Q, B = T / "queue", T / "bench"; B.mkdir()
os.environ.pop("XN_LOCK_HELD", None)
os.environ.update(XN_QUEUE_NO_GATE="1", XN_QUEUE_QUIET_S="0.2,0.5", XN_QUEUE_DIR=str(Q), XN_QUEUE_BENCH=str(B), XN_LOCK_DIR=str(T / "lock"), XN_LOCK_USED_GB="20/50", XN_LOCK_PRESSURE="1", XN_LOCK_GAMES="no-such-game", XN_QUEUE_SLOW_S="1")
os.environ["XN_POWER"] = "Now drawing from 'AC Power'"; import xn_queue as X
def battery(text):
    os.environ["XN_POWER"] = text; X._power[0] = 0; return [X.power(k) is None for k in ("alone", "gpu", "build")]
assert battery("Now drawing from 'Battery Power' 80%; discharging") == [False, False, True] and battery("Now drawing from 'Battery Power' 29%;") == [False] * 3
assert battery("Now drawing from 'AC Power' 3%; charging") == [True] * 3


def q(*a, ok=True):
    r = subprocess.run([sys.executable, "-B", str(H / "xn_queue.py"), *map(str, a)], capture_output=True, text=True, timeout=60)
    assert ok is None or (r.returncode == 0) == ok, (a, r.returncode, r.stdout, r.stderr)
    return r.stdout + r.stderr
def res(n): return json.loads((Q / n / "result.json").read_text())
def begun(n): return json.loads((Q / n / "start.json").read_text())["at"]


def fake(name, kind, prio=0, added=0, start=None, result=None, after=()):
    j = X.Job.__new__(X.Job); j.d, j.name, j.start, j.result = Path(name), name, start and {"at": 50, "pid": 1}, result
    j.j = dict(kind=kind, prio=prio, added=added, after=list(after), minutes=1, by="", game=kind == "alone", cmd=["x"]); return j


def rules():
    def c(*js, **k):
        go, why = X.choose(js, 100, **k); return [j.name for j in go], why
    yes = dict(memory=lambda: True)
    assert c(fake("a", "alone"), fake("b", "alone", 1), **yes)[0] == ["b"]                              # priority
    assert c(fake("a", "alone", 0, 5), fake("b", "alone", 0, 1), **yes)[0] == ["b"]                     # then age
    assert X.choose([fake("old", "gpu", 0, 0), fake("new", "gpu", 1, 7200)], 7200)[0][0].name == "old"  # waiting counts
    assert c(fake("a", "alone", start=1), fake("b", "build"), fake("g", "gpu"), **yes)[0] == []         # nothing beside a timed one
    assert c(fake("g", "gpu", start=1), fake("b", "build"), fake("h", "gpu"), **yes)[0] == ["b"]        # builds beside a GPU test
    go, why = c(fake("b", "build", 3, start=1), fake("a", "alone", 2), fake("c", "build", 1), fake("g", "gpu"), **yes)
    assert go == [] and why["a"] == "more urgent builds are ending" and why["c"] == "a timed flight goes first"      # builds can't starve a flight
    assert c(fake("b", "build", start=1), fake("a", "alone", 2), **yes)[0] == ["a"]                      # a long test does not hold up a flight
    old = fake("b", "build", 3, start=1); old.start = {"at": 5}; assert c(old, fake("a", "alone", 2), **yes)[0] == ["a"]      # nor an urgent one for long
    assert c(*[fake(f"b{i}", "build") for i in range(5)], **yes)[0] == ["b0", "b1", "b2"]
    assert c(fake("a", "alone", 1), fake("g", "gpu"), memory=lambda: False)[0] == ["g"]                  # no memory for a game: others go on
    assert c(fake("a", "alone", 5), fake("b", "build"), memory=lambda: False)[0] == []                    # no build begins behind a game that waits for memory
    assert c(fake("a", "alone", 1), fake("b", "build", 5), memory=lambda: False)[0] == ["b"]                # a more urgent one does
    assert c(fake("a", "gpu", start=1, result={"ok": False}), fake("b", "gpu", after=["a"]))[1]["b"][0] == "failed"
    assert c(fake("a", "gpu"), fake("b", "gpu", 5, after=["a"]))[0] == ["a"]
    chain = [fake("make", "build", -1), fake("fly", "alone", 5, after=["test"]), fake("test", "build", -2, after=["make"]), fake("other", "alone", 3)]
    assert c(*chain, **yes)[0] == ["make"] and c(*chain[:1], chain[3], **yes)[0] == ["other"]            # a build is as urgent as what waits for it


def long_rules():
    yes = dict(memory=lambda: True)
    def long(name="long", **k): j = fake(name, "gpu", **k); j.j["yields"] = True; return j
    c = lambda *js: X.choose(js, 1e6, **yes)
    assert [j.name for j in c(long())[0]] == ["long"] and [j.name for j in c(long(), fake("b", "build", start=1))[0]] == ["long"]
    go, why = c(long(added=0), fake("g", "gpu", -9, added=1e6)); assert [j.name for j in go] == ["g"] and why["long"] == "g runs" or why["long"] == "g goes first"      # however long it waited
    go, why = c(long(), fake("mk", "build", start=1), fake("a", "alone", after=["mk"])); assert go == [] and why["long"] == "a is filed"      # no start for the minutes until a build ends
    h = fake("h", "gpu"); h.j["hold"] = "later"; assert [j.name for j in c(long(), h)[0]] == ["long"]
    run = long(start=1); real, L.family = L.family, lambda pid: [1]
    try:
        w = lambda *js, paused="": X.wanted(run, (run, *js), c(run, *js)[1], paused)
        assert w() is None and w(fake("b", "build")) is None and w(fake("a", "alone", after=["mk"]), fake("mk", "build", start=1)) is None and w(long("other")) is None
        assert w(fake("a", "alone")) == "a waits" and "the person" in w(paused="the person is playing")
    finally: L.family = real


def links():
    w = T / ".worktrees"; (w / "with").mkdir(parents=True); (w / "bare").mkdir(); (w / "with/data").symlink_to(T); old, L.REPO = L.REPO, str(T)
    sh = T / "b.sh"; sh.write_text(f"#!/bin/bash\n# cd {w}/bare is only a remark\ncd {w}/with && make\n")
    try:
        assert X.no_data(["bash", str(sh)], "/") == [] and X.no_data(["make"], str(w / "bare")) == ["bare"] and X.no_data(["make", "-C", f"{w}/bare"], "/") == ["bare"]
        sh.write_text(f"W={T}; cd $W/.worktrees/bare || exit 1\ngrep x $W/.worktrees/with/a\n"); assert X.no_data(["b.sh"], str(T)) == ["bare"]
        assert X.no_data(["make"], str(w / "gone")) == []
    finally: L.REPO = old


def gate():
    """A gpu or alone job names what passed before and what it decides; a build needs neither."""
    del os.environ["XN_QUEUE_NO_GATE"]
    try:
        t, d = ("--tried", "the start and the reader, without the GPU"), ("--decides", "YES: it ships NO: closed, no second game")
        assert "--tried" in q("add", "g1", "--kind", "gpu", *d, "--", "true", ok=False) and "--decides" in q("add", "g1", "--kind", "alone", *t, "--", "true", ok=False)
        assert "--decides" in q("add", "g1", "--kind", "gpu", *t, "--decides", "YES: it ships", "--", "true", ok=False) and not (Q / "g1").exists()
        q("pause", "the test of the gate"); q("add", "g1", "--kind", "gpu", *t, *d, "--", "true"); q("add", "b1", "--kind", "build", "--", "true")
        assert json.loads((Q / "g1/job.json").read_text())["decides"] == d[1]; q("drop", "g1"); q("drop", "b1"); q("resume")
    finally: os.environ["XN_QUEUE_NO_GATE"] = "1"


def replay2():
    """Only the reviewed player of tools/replay2, watched and limited, gets past the standing block; nothing gets past a bad ending."""
    import hashlib
    import xn_replays as R
    d = T / "r/replay2"; d.mkdir(parents=True); k = T / "r"; w = k / "watched.sh"; w.write_text("# replay2 checks\n"); p = d / "play"; p.write_bytes(b"a player")
    (k / "no_replays").write_text(R.STANDING + " froze it"); ok = lambda *c, kind="alone": R.replay2_ok(dict(kind=kind, cmd=[str(x) for x in c]), k)
    good = ("bash", w, p, "new1", "-limit-mib", 2048); assert not ok(*good)                                    # no list yet
    (k / "replay2_ok").write_text(hashlib.md5(b"a player").hexdigest() + " reviewed\n"); assert ok(*good)
    assert not ok(*good, kind="gpu") and not ok(*good[:3], "new1") and ok(*good[:-1], 5120) and not ok(*good[:-1], 5121) and not ok(*good, "-limit-mib", 9000) and not ok(*good, "-sets-ok") and not ok("bash", p, *good[2:])
    assert not ok("bash", "-c", *good[1:]) and not ok("bash", w, k / "drawtape", *good[3:]) and not ok("sh", *good[1:])
    (k / "no_replays").write_text("a replay ended badly (09:30): x"); assert not ok(*good)
    (k / "no_replays").write_text(R.STANDING); p.write_bytes(b"another"); assert not ok(*good)


def case():
    """A game whose case does not come up is asked to stop, once; one whose case came up goes on."""
    def go(name, log, later=""):
        R = B / name; R.mkdir(); (R / "log.txt").write_text(log); j = fake(name, "gpu", start=1); j.d = T / f"job-{name}"; j.d.mkdir(); (j.d / "out.txt").write_text("")
        j.start = {"at": 0, "pid": 1}; j.j.update(case=r"queued [1-9]", case_by=2); r = [X.no_case(j, 1000)]
        with open(R / "log.txt", "a") as f: f.write(later)
        r += [X.no_case(j, 1060), X.no_case(j, 1121), X.no_case(j, 1300)]; return r, (R / "stop").exists(), (j.d / "stopped.txt").exists()
    label = "[CONTROL] f3d=9 line=3 label a.drive\n"
    assert go("case-no", label) == ([False, False, True, False], True, True)
    assert go("case-yes", label, "x queued 3 ranges\n") == ([False] * 4, False, False)
    assert go("case-loads", "queued 5 while it loads\n") == ([False] * 4, False, False)                     # no label yet: the clock has not begun
    assert go("case-before", "queued 5 while it loads\n" + label)[1]                                        # what came before the first label does not count


def flight(name, log, meta):
    """A command that leaves the folder of a flight behind."""
    return ["sh", "-c", f"mkdir {B}/{name}; printf '%s\\n' '{log}' > {B}/{name}/log.txt; echo '{meta}' > {B}/{name}/meta.json"]


try:
    rules(); long_rules(); gate(); case(); replay2(); links()
    q("pause", "filling it")
    q("add", "one", "--kind", "alone", "--", "sh", "-c", "sleep 1.5; echo hello")
    q("add", "two", "--kind", "alone", "--prio", 3, "--", "sleep", "1.5")
    q("add", "make", "--kind", "build", "--prio", -1, "--", "sh", "-c", "echo built $XN_LOCK_HELD")
    q("add", "bad", "--kind", "gpu", "--prio", -2, "--", "sh", "-c", "exit 7")
    q("add", "behind", "--kind", "gpu", "--after", "bad", "--", "true")
    q("add", "gone", "--kind", "gpu", "--", "true"); q("drop", "gone")
    assert "10 at most" in q("add", "pushy", "--kind", "gpu", "--prio", 99, "--", "true") and json.loads((Q / "pushy/job.json").read_text())["prio"] == 10; q("drop", "pushy")
    prio = lambda n: json.loads((Q / n / "job.json").read_text())["prio"]; urgent = lambda n, by: q("add", n, "--kind", "gpu", "--urgent", "--by", by, "--", "true")
    urgent("u1", "A"); assert "u1 of the same thread" in urgent("u2", "A"); urgent("u3", "B"); assert (prio("u1"), prio("u2"), prio("u3")) == (50, 0, 50)
    q("drop", "u1"); urgent("u4", "A"); assert prio("u4") == 50
    for n in ("u2", "u3", "u4"): q("drop", n)
    q("add", "one", "--kind", "gpu", "--", "true", ok=False); q("add", "x", "--kind", "gpu", "--after", "nobody", "--", "true", ok=False)
    q("add", "last", "--kind", "gpu", "--prio", 9, "--", "true"); q("prio", "last", -9)
    time.sleep(2); assert not list(Q.glob("*/start.json")), "started although paused"
    assert "PAUSED: filling it" in q("list"); q("resume")
    assert "DONE" in q("wait", "one") and "hello" in (Q / "one/out.txt").read_text()
    q("wait", "last"); q("wait", "make")
    assert begun("one") >= res("two")["at"] - .1 and begun("make") >= res("one")["at"] - .1 and begun("last") >= res("bad")["at"] - .1
    assert begun("one") - res("two")["at"] < 3, "a gap between two jobs"
    assert "built 1" in (Q / "make/out.txt").read_text()                                                  # it had the lock
    assert res("bad")["rc"] == 7 and "bad did not end well" in q("wait", "behind", ok=False) and not (Q / "behind/start.json").exists()
    assert "taken out" in q("wait", "gone", ok=False); q("drop", "one", ok=False)
    # What a flight is worth.
    good, cam = "drawn camera at most 0.0 m from its last pose", "drawn camera at most 3.5 m from its last pose"
    for n, log, meta, want in (("f-good", good, '{"stopped": null, "rc": 0}', None), ("f-cam", cam, '{"stopped": null}', "3.5 m off"), ("f-mem", good, '{"stopped": "the Mac at 92%"}', "92%"),
                               ("f-died", "[GUEST_THREAD_DIED] x", '{"stopped": null}', "thread crashed"), ("f-rc", good, '{"stopped": null, "rc": -10}', "exit code -10")):
        q("add", n, "--kind", "alone", "--", *flight(n, log, meta))
        out = q("wait", n, ok=want is None); assert n in res(n)["flights"] and (want or "DONE") in out, out
    q("add", "f-pics", "--kind", "gpu", "--", *flight("f-pics", cam, '{"stopped": null}'))                  # untimed: a moved camera is said, not held against it
    out = q("wait", "f-pics"); assert "DONE" in out and "note: f-pics: the camera was up to 3.5 m off" in out, out
    q("add", "nofolder", "--kind", "alone", "--", "true"); assert "NOT checked" in q("wait", "nofolder")
    # Nothing to do for a while: said after the last GPU job, not while one runs.
    q("add", "busy", "--kind", "gpu", "--", "sleep", "3"); t = time.time()
    assert "nothing to do since" in q("idle", .03) and time.time() - t > 4 and res("busy")["at"] < time.time() - .3
    # The program that starts jobs is ended meanwhile: the job goes on, its answer is not lost, and it is not started twice.
    q("add", "stays", "--kind", "gpu", "--", "sh", "-c", f"echo x >> {T}/count; sleep 3; exit 0"); time.sleep(1.5)
    srv = subprocess.run(["lsof", "-t", str(Q / "server")], capture_output=True, text=True).stdout.split(); assert srv
    for p in srv: os.kill(int(p), 15)
    q("wait", "stays"); assert (T / "count").read_text() == "x\n"
    log = (Q / "stays/out.txt").read_text(); assert "the queue's server was replaced while this job ran" in log, log
    # The server hangs on nobody: the whole process tree of the one who started it is ended, and the server and its job go on.
    for p in subprocess.run(["lsof", "-t", str(Q / "server")], capture_output=True, text=True).stdout.split(): os.kill(int(p), 15)
    time.sleep(.5); q("add", "outlives", "--kind", "gpu", "--", "sh", "-c", f"sleep 4; echo y > {T}/outlived")
    w = subprocess.Popen([sys.executable, "-B", str(H / "xn_queue.py"), "wait", "outlives"], stdout=subprocess.DEVNULL); time.sleep(2)
    srv = subprocess.run(["lsof", "-t", str(Q / "server")], capture_output=True, text=True).stdout.split(); assert srv
    par = lambda p: subprocess.run(["ps", "-o", "ppid=", "-p", str(p)], capture_output=True, text=True).stdout.strip()
    assert all(par(p) == "1" for p in srv), [par(p) for p in srv]
    w.kill(); w.wait(); q("wait", "outlives"); assert (T / "outlived").exists() and res("outlives")["ok"]
    # A series: the first game runs too long and is asked to stop, by its stop file or by a signal to what started it; the second one runs.
    for n, how in (("ser-file", f"XNATIVE_STOP_FILE={B}/halt"), ("ser-sig", "X=1")):
        (B / "halt").unlink(missing_ok=True)
        g = f"{T}/no-such-game"; Path(f"{T}/g.c").write_text(f'#include <unistd.h>\nint main(void){{while(access("{B}/halt",0))usleep(100000);}}\n')
        subprocess.run(["clang", "-o", g, f"{T}/g.c"], check=True)
        lock = f"{sys.executable} -B {H}/xn_lock.py gpu --"
        q("add", n, "--kind", "gpu", "--each", .05, "--", "sh", "-c", f"{lock} env {how} {g}; echo first; echo second")
        out = q("wait", n, ok=False); assert "one flight was stopped" in out and "second" in (Q / n / "out.txt").read_text(), out
        assert (B / "halt").exists() == (n == "ser-file")
    # One that takes too long: its game gets the stop file first, then the script ends.
    d = Q / "slow"; q("add", "slow", "--kind", "gpu", "--minutes", 1, "--", "sh", "-c", f"mkdir {B}/slow; sleep 60"); time.sleep(2.5)
    s = json.loads((d / "start.json").read_text()); s["at"] -= 239; X.put(d / "start.json", s)
    out = q("wait", "slow", ok=False); assert "took longer" in out and (B / "slow/stop").exists(), out
    # A long game for idle hours makes room: for another job, for the user, for somebody in the lock's line. It ends well and says so.
    game = lambda n: ["sh", "-c", f"mkdir {B}/{n}; until [ -e {B}/{n}/stop ]; do sleep .1; done; echo '{{\"stopped\": null, \"rc\": 0}}' > {B}/{n}/meta.json; : > {B}/{n}/log.txt"]
    def made_room(n, why): out = q("wait", n); assert "DONE" in out and "made room at" in out and why in out, out
    q("add", "l0", "--kind", "alone", "--yields", "--", "true", ok=False); q("add", "l0", "--kind", "gpu", "--minutes", 200, "--", "true", ok=False)
    q("add", "l1", "--kind", "gpu", "--yields", "--minutes", 200, "--", *game("l1")); time.sleep(3); assert (B / "l1").exists() and not (B / "l1/stop").exists()
    q("add", "l1b", "--kind", "build", "--", "true"); q("wait", "l1b"); assert not (B / "l1/stop").exists(), "a build needs no room"
    q("add", "short", "--kind", "gpu", "--", "true"); q("wait", "short"); made_room("l1", "short waits"); assert begun("short") >= res("l1")["at"] - .1
    q("add", "l2", "--kind", "gpu", "--yields", "--", *game("l2")); time.sleep(3); q("pause", "the person is playing"); made_room("l2", "the person is playing"); q("resume")
    q("add", "l3", "--kind", "gpu", "--yields", "--", *game("l3")); time.sleep(3); (L.lock_dir() / "waiting").mkdir(exist_ok=True)
    f, p = L.enlist(L.lock_dir(), ["direct"]); made_room("l3", "waits for the GPU lock"); p.unlink(); f.close()
    import types   # a build's clock stands still beside a timed run
    J = lambda kind, a, b=None: types.SimpleNamespace(j={"kind": kind}, start={"at": a}, result=b and {"at": b})
    b = J("build", 100); others = [J("alone", 50, 160), J("alone", 200), J("build", 100, 300), J("gpu", 100, 300)]
    assert X.stood_still(b, others, 260) == 120 and X.stood_still(J("alone", 100), others, 260) == 0
    # The time in the lock's line is not a flight's either: only while it waits, and never for one whose own game runs.
    (B.parent / "wj").mkdir(exist_ok=True); w = types.SimpleNamespace(name="wj", d=B.parent / "wj", j={"kind": "alone"}, start={"at": 0, "pid": os.getpid()})
    real, X.lock_waits = X.lock_waits, lambda pid: True; assert X.waited(w, 100) == 0 and X.waited(w, 700) == 600
    X.lock_waits = lambda pid: False; assert X.waited(w, 900) == 600; X.lock_waits = lambda pid: True; assert X.waited(w, 910) == 610; X.lock_waits = real
    D = L.lock_dir(); own = D / "gpu-owner.json"; (D / "waiting").mkdir(exist_ok=True); was = own.read_text() if own.exists() else None
    own.write_text(json.dumps({"pid": os.getpid()})); assert not X.lock_waits(os.getpid())
    own.write_text(json.dumps({"pid": os.getpid(), "waiting": "for builds to end"})); assert X.lock_waits(os.getpid())
    own.unlink(); t = D / "waiting" / f"1-{os.getpid()}"; t.write_text(""); assert X.lock_waits(os.getpid()); t.unlink()
    if was: own.write_text(was)
    # A held job waits, and so does what comes after it; let go it runs.
    (Q / "paused").write_text("test"); q("add", "stay", "--kind", "gpu", "--", "true"); q("hold", "stay", "not yet"); q("add", "next", "--kind", "gpu", "--", "true"); q("resume")
    q("wait", "next"); assert not X.Job(Q / "stay").start and "held: not yet" in q("list"); q("hold", "stay"); q("wait", "stay")
    # A game that outlives its job: an alarm after STALE_S, gone with the game. While a job that began before it runs, there is none.
    q("add", "keeps", "--kind", "gpu", "--", "true"); q("wait", "keeps"); old = subprocess.Popen(["sleep", "30"]); now = time.time()
    s, r = (json.loads((Q / "keeps" / f"{n}.json").read_text()) for n in ("start", "result")); s["at"], r["at"] = now - 60, now + 1
    X.put(Q / "keeps/start.json", s); X.put(Q / "keeps/result.json", r); real, L.games = L.games, lambda: [old.pid]; al = Q / "alarm"; J = X.jobs(Q)
    X.left_over(Q, J, now + 200); assert not al.exists(), "too early"
    X.left_over(Q, J, now + 310); assert "the game of keeps" in al.read_text() and "Thread unknown" in al.read_text()
    k = next(j for j in J if j.name == "keeps"); kept, k.result = k.result, None; X.left_over(Q, J, now + 310); assert not al.exists(), "its job still runs"
    k.result = kept; X.left_over(Q, J, now + 310); assert al.exists()
    old.kill(); old.wait(); L.games = lambda: []; X.left_over(Q, J, now + 310); assert not al.exists(); L.games = real
    # A game that hangs in its exit (stand-ins, no real game): ended only when it is this job's own, checked, leaving, and without a new picture.
    X.STUCK_S, X.FORCE_S = 5, 5; (T / "s.c").write_text("#include <signal.h>\n#include <unistd.h>\n#include <string.h>\nint main(int c, char **v) { if (strstr(v[1], \"deaf\")) signal(SIGTERM, SIG_IGN); for (;;) pause(); }\n")
    game = T / "no-such-game"; subprocess.run(["clang", "-o", str(game), str(T / "s.c")], check=True); real_games, L.games = L.games, lambda: [p.pid for p in up if p.poll() is None]; up = []; rel = {}
    def stand(n, mode, extra="", marked=True, flag=True):
        R = B / n; R.mkdir(); (R / "log.txt").write_text("x f3d=7 y\n"); marked and (R / "stop").touch()
        p = subprocess.Popen([str(game), mode, f"--log=/x/runs/bench/{n}/log.txt", *([extra] if extra else [])], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); up.append(p); d = Q / n; d.mkdir(); (d / "out.txt").write_text("")
        X.put(d / "job.json", dict(cmd=["x", n], kind="gpu", prio=0, added=time.time(), after=[], minutes=9, by="", game=True, end_stuck=flag)); X.put(d / "start.json", {"pid": os.getpid(), "at": time.time() - 2}); return p, X.Job(d)
    def over(j, *times): [X.stuck(j, now + t) for t in times]; time.sleep(.3)
    now = time.time(); time.sleep(.2)
    p, j = stand("st-hang", "x"); over(j, 0, 4); assert p.poll() is None, "too early"; over(j, 6); assert p.poll() == -15 and "hangs in its exit, picture 7" in (Q / "st-hang/out.txt").read_text()
    p, j = stand("st-deaf", "deaf"); time.sleep(.2); over(j, 0, 6, 10); assert p.poll() is None, "the normal signal gets its time"; over(j, 12); assert p.poll() == -9
    p, j = stand("st-moves", "x"); over(j, 0); (B / "st-moves/log.txt").write_text("x f3d=8 y\n"); over(j, 6); assert p.poll() is None, "it still shows pictures"
    p, j = stand("st-plays", "x", marked=False); over(j, 0, 6, 12); assert p.poll() is None, "nobody told it to stop"
    (B / "st-plays/log.txt").write_text("[EXIT_DRAIN] stop file\nx f3d=7 y\n"); over(j, 20, 26); assert p.poll() == -15, "its log says that it leaves"
    p, j = stand("st-quits", "x"); over(j, 0); p.kill(); p.wait(); over(j, 6); assert "hangs" not in (Q / "st-quits/out.txt").read_text(), "it ended by itself"
    p, j = stand("st-other", "x"); over(j, 0); g = X.get(Q / "st-other/games.json"); g[str(p.pid)]["born"] = "Mon Jan 1 00:00:00 2024"; X.put(Q / "st-other/games.json", g); over(j, 6, 20); assert p.poll() is None, "the number belongs to another program now"
    for n, w in (("st-person", "/x/runs/play/version-16/build"), ("st-drive", "--drive=/x/data/t_drive")): p, j = stand(n, "x", w); over(j, 0, 6, 20); assert p.poll() is None, "the person's game"
    p, j = stand("st-unasked", "x", flag=False); over(j, 0, 6, 20); assert p.poll() is None, "its thread did not ask for this"
    [p.kill() for p in up if p.poll() is None]; [p.wait() for p in up]; L.games = real_games
    print("PASS xn_queue")
finally:
    for p in globals().get("up", []): p.poll() is None and p.kill()
    for p in subprocess.run(["lsof", "-t", str(Q / "server")], capture_output=True, text=True).stdout.split(): os.kill(int(p), 15)
    time.sleep(.3); shutil.rmtree(T, ignore_errors=True)
