#!/usr/bin/env python3
import os, shutil, subprocess, sys, tempfile, time
from pathlib import Path
TMP = str(Path(__file__).resolve().parents[2]).split("/.worktrees/")[0] + "/runs/tmp"; os.makedirs(TMP, exist_ok=True)
L = str(Path(__file__).with_name("xn_lock.py"))
env = dict(os.environ, XN_LOCK_DIR=tempfile.mkdtemp(dir=TMP)); env.pop("XN_LOCK_HELD", None)
env.update(XN_LOCK_REPO=env["XN_LOCK_DIR"], XN_LOCK_GAMES="stand_in_game")      # a game or job that runs meanwhile is nobody's business here
def run(*a): return subprocess.run([sys.executable, L, *a], env=env, capture_output=True, text=True)
def ok(kind, t=0.5): return run(kind, "--timeout", str(t), "--", "true").returncode == 0
def bg(kind, secs):
    q = subprocess.Popen([sys.executable, L, kind, "--", "sleep", str(secs)], env=env); time.sleep(0.7); return q

b = bg("build", 4)
assert "builds: running" in run("status").stdout
assert ok("build") and ok("gpu"), "builds share the machine with builds and untimed GPU runs"
assert not ok("bench"), "a timed run waits for builds"
t = bg("bench", 5)
assert not ok("build"), "a waiting timed run holds off new builds"
b.wait(); time.sleep(0.6)
assert "bench" in run("status").stdout and "blocked" in run("status").stdout
assert not ok("gpu") and not ok("bench") and not ok("build"), "a timed run is alone"
t.wait()
g = bg("gpu", 3); w = bg("bench", 0)
assert ok("build"), "a timed run queued behind GPU work leaves builds alone"
assert not ok("gpu"), "one GPU run at a time"
g.wait(); w.wait()
k = bg("bench", 5); k.kill(); k.wait()
assert not ok("gpu") and not ok("build"), "the lock follows the child when the wrapper dies"
assert run("bench", "--timeout", "10", "--", "sh", "-c", "exit 7").returncode == 7
L7 = [l.split("\t") for l in (Path(env["XN_LOCK_DIR"]) / "gpu.tsv").read_text().splitlines()]
assert L7[-1][4:6] == ["bench", "7"] and L7[-1][7] == "sh -c exit 7" and L7[-1][0] <= L7[-1][1] <= L7[-1][2] <= L7[-1][3], L7[-1]
assert all(l[4] != "build" for l in L7), "builds have their own log"
assert run("status").stdout == "gpu: free\nbuilds: none\n"
d = Path(env["XN_LOCK_DIR"]); (d / "order.txt").write_text("urgent\n"); out = d / "ran"
g = bg("gpu", 3)
late = [subprocess.Popen([sys.executable, L, "gpu", "--", "sh", "-c", f"echo {n} >> {out}"], env=env) for n in ("a",)]
time.sleep(0.5)
late += [subprocess.Popen([sys.executable, L, "gpu", "--", "sh", "-c", f"echo {n} >> {out}"], env=env) for n in ("dead",)]
time.sleep(0.5); late[1].kill(); late[1].wait()
late += [subprocess.Popen([sys.executable, L, "gpu", "--", "sh", "-c", f"echo {n} >> {out}"], env=env) for n in ("b",)]
time.sleep(0.5)
late += [subprocess.Popen([sys.executable, L, "gpu", "--", "sh", "-c", f"echo {n} >> {out}"], env=env) for n in ("urgent",)]
time.sleep(0.5)
assert run("status").stdout.count("waiting:") == 3
for q in late: q.wait()
assert out.read_text().split() == ["urgent", "a", "b"], "named runs first, then by arrival; a dead one holds nobody up"
(d / "build-order.txt").write_text("urgent\n"); out.unlink()
full = [bg("build", 8) for _ in range(9)]
assert not ok("build"), "only so many builds at once"
late = []
for n in ("a", "urgent"):
    late.append(subprocess.Popen([sys.executable, L, "build", "--", "sh", "-c", f"echo {n} >> {out}; sleep 1"], env=env)); time.sleep(0.4)
assert run("status").stdout.count("waiting build:") == 2
for q in full + late: q.wait()
assert out.read_text().split() == ["urgent", "a"]
assert run("build", "--timeout", "5", "--", sys.executable, L, "build", "--", "true").returncode == 0, "a build inside a build"
env["XN_LOCK_LONG_S"] = "1"; g = bg("gpu", 3); time.sleep(1)
assert "warning" in run("status").stdout, "a long GPU job is named"
g.wait(); del env["XN_LOCK_LONG_S"]
was = (d / "order.txt").read_text()
job = subprocess.Popen(["sleep", "7.25"])
h = subprocess.Popen([sys.executable, str(Path(L).with_name("xn_hold.py")), "1", "sleep 7.25", "chosen"], env=env); time.sleep(1.5)
assert ok("build", 1) and not ok("gpu", 1), "a hold stops other GPU runs, not builds"
assert run("gpu", "--timeout", "3", "--", "sh", "-c", "true chosen").returncode == 0, "and lets the job through"
assert "hold:" in run("status").stdout
h.wait(20); job.wait()
assert ok("build", 2) and ok("gpu", 2) and (d / "order.txt").read_text() == was, "it ends with the job"
got = subprocess.run([sys.executable, L, "gpu", "--", "sh", "-c", "echo $TMPDIR $TMPPREFIX"], env=env | {"TMPDIR": "/tmp/"}, capture_output=True, text=True).stdout.strip()
assert got == f"{TMP} {TMP}/zsh", got
env["XN_LOCK_PAUSE_S"] = "1"; (d / "ticks").write_text("")
job = subprocess.Popen([sys.executable, L, "build", "--", "sh", "-c", f"for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25; do echo x >> {d}/ticks; sleep 0.2; done"], env=env, stderr=subprocess.PIPE, text=True); time.sleep(1)
seen = run("bench", "--timeout", "9", "--", "sh", "-c", f"wc -l < {d}/ticks; sleep 2; wc -l < {d}/ticks").stdout.split()
assert len(seen) == 2 and seen[0] == seen[1] and 0 < int(seen[0]) < 25, f"a build stands still during a timed run: {seen}"
assert job.wait(30) == 0 and "stood still" in job.stderr.read() and len((d / "ticks").read_text().split()) == 25, "and goes on afterwards"
del env["XN_LOCK_PAUSE_S"]

# a flight lets running builds go on while it loads, and stops them at its first scene label
fake = d / "xnative_launcher"; fake.write_text("#!/bin/sh\necho loading; sleep 3; echo '[xnative] [CONTROL] f3d=9 line=4 label ready'; sleep 1; wc -l < $1; sleep 2; wc -l < $1; echo end\n"); fake.chmod(0o755)
def flown(more={}, use="sleep"):
    (d / "ticks").write_text(""); (d / "log.txt").write_text("")
    job = subprocess.Popen([sys.executable, L, "build", "--", "sh", "-c", f"for i in $(seq 1 45); do echo x >> {d}/ticks; {use} 0.2; done"], env=env, stderr=subprocess.PIPE, text=True); time.sleep(1)
    with open(d / "log.txt", "a") as f: q = subprocess.Popen([sys.executable, L, "bench", "--", str(fake), str(d / "ticks")], env=env | more, stdout=f, stderr=f)
    time.sleep(2); early = len((d / "ticks").read_text().split()); new = ok("build"); q.wait(); t = (d / "log.txt").read_text(); n = [int(x) for x in t.split() if x.isdigit()]
    assert job.wait(40) == 0 and len((d / "ticks").read_text().split()) == 45, "and it goes on afterwards"
    return early, new, n, t
env["XN_LOCK_USED_GB"] = "10/50"; early, new, n, t = flown()
assert early >= 9 and not new, f"it ran while the game loaded, and no new one started: {early} {new}"
assert n[0] == n[1] < 45 and "builds stand still 0" in t and "NOT ALONE" not in t, (n, t)
env["XN_LOCK_PAUSE_S"] = "0.1"
early, new, n, t = flown({"XN_LOCK_STRICT": "1"}); assert "builds stand" not in t and n[0] == n[1], (n, t)
env["XN_LOCK_USED_GB"] = "26/50"; early, new, n, t = flown(); assert "builds stand" not in t and n[0] == n[1], "too little memory: they stand still from the start"
env["XN_LOCK_USED_GB"] = "10/50"; early, new, n, t = flown({"XN_LOCK_LOAD_S": "1"}); assert "builds stand" in t and n[0] == n[1], "no label for too long"
shutil.copy("/bin/sleep", d / "gpu_sleep"); subprocess.run(["codesign", "-f", "-s", "-", str(d / "gpu_sleep")], capture_output=True)
del env["XN_LOCK_PAUSE_S"]; job = subprocess.Popen([sys.executable, L, "build", "--", str(d / "gpu_sleep"), "4"], env=env); time.sleep(1); (d / "log.txt").write_text(""); (d / "ticks").write_text("")
with open(d / "log.txt", "a") as f: q = subprocess.Popen([sys.executable, L, "bench", "--", str(fake), str(d / "ticks")], env=env, stdout=f, stderr=f)
time.sleep(1.5); assert "loading" not in (d / "log.txt").read_text(), "a build that may use the GPU ends first"
job.wait(); q.wait(); assert "end" in (d / "log.txt").read_text() and ok("bench", 2); del env["XN_LOCK_USED_GB"]
env["XN_LOCK_MEM_GB"] = "0.1"      # the memory is held by a child of the job, as with a test started by make
r = run("build", "--", "sh", "-c", f"{sys.executable} -c 'import time; x = bytearray(b\"x\") * 300000000; time.sleep(20)'; echo went on")
assert r.returncode != 0 and "ENDED" in r.stderr and "went on" not in r.stdout, r
assert float([l for l in (d / "jobs.tsv").read_text().splitlines() if "bytearray" in l][-1].split("\t")[2]) > 0.1, "its peak is in the log"
r = run("build", "--", sys.executable, "-c", "import signal, time; signal.signal(15, signal.SIG_IGN); x = bytearray(b'x') * 300000000; time.sleep(60)")
assert r.returncode == 128 + 9, "one that ignores the polite end is ended by force"
assert run("build", "--", "sh", "-c", "sleep 1.2; exit 3").returncode == 3, "a small job is left alone"
# Programs from this repository have "xnative" in their path. Only the game, a game under Wine and GPU tests are spared, by file name.
sys.path.insert(0, str(Path(L).parent)); import xn_lock
for n in ("/Volumes/x/xnative-v2/build/xnative_run", "xnative_launcher", "/x/xnative-v2/refs/wine-cx/wine64-preloader", "Z:\\x\\winmac.exe", "/x/build/test_pack_check_gpu"): assert xn_lock.gpu_user(n), n
for n in ("/Volumes/x/xnative-v2/refs/winmac/target/release/winmac", "/x/xnative-v2/build/test_mem_gate0", "/usr/bin/clang", "sh", ""): assert not xn_lock.gpu_user(n), n
home = d / "xnative-v2"; home.mkdir(); (home / "loop.c").write_text("""#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(int c, char **v) { (void)c; if (v[2][0] == 'm') { signal(SIGTERM, SIG_IGN); memset(malloc(300000000), 1, 300000000); sleep(12); return 0; }
  for (int i = 0; i < 25; i++) { FILE *f = fopen(v[1], "a"); fputs("x\\n", f); fclose(f); usleep(200000); } return 0; }
""")
def program(name): subprocess.run(["cc", str(home / "loop.c"), "-o", str(home / name)], check=True); return str(home / name)
env["XN_LOCK_PAUSE_S"] = "1"; del env["XN_LOCK_MEM_GB"]
for name, still in (("test_mem", True), ("xnative_run", False)):
    (d / "ticks").write_text(""); job = subprocess.Popen([sys.executable, L, "build", "--", program(name), str(d / "ticks"), "t"], env=env, stderr=subprocess.PIPE, text=True); time.sleep(1)
    n = run("bench", "--timeout", "20", "--", "sh", "-c", f"wc -l < {d}/ticks; sleep 1; wc -l < {d}/ticks").stdout.split()
    assert job.wait(30) == 0 and ("stood still" in job.stderr.read()) == still and n[0] == n[1] and (int(n[0]) < 25) == still, (name, n)
# A precompile of stages only stands still although it is our game: with the word and the variable, not with one of them.
for word, value, still in (("--precompile", "1", True), ("--precompile", "0", False), ("t", "1", False)):
    (d / "ticks").write_text(""); job = subprocess.Popen([sys.executable, L, "build", "--", "sh", "-c", f"XNATIVE_PRECOMPILE_STAGES_ONLY={value} {home}/xnative_run {d}/ticks {word}; true"], env=env, stderr=subprocess.PIPE, text=True); time.sleep(1)
    n = run("bench", "--timeout", "20", "--", "sh", "-c", f"wc -l < {d}/ticks; sleep 1; wc -l < {d}/ticks").stdout.split()
    assert job.wait(30) == 0 and ("stood still" in job.stderr.read()) == still and n[0] == n[1] and (int(n[0]) < 25) == still, (word, value, n)
env["XN_LOCK_MEM_GB"] = "0.1"
assert run("build", "--", str(home / "test_mem"), "-", "m").returncode == 128 + 9, "a program from the repository is ended by force"
assert run("build", "--", str(home / "xnative_run"), "-", "m").returncode == 0, "the game never is"
del env["XN_LOCK_MEM_GB"]
# Memory: nothing new starts while macOS is short of it, and a program outside the queue is ended, but only one of ours.
assert subprocess.run([sys.executable, L, "build", "--timeout", "1", "--", "true"], env=env | {"XN_LOCK_PRESSURE": "2"}).returncode == 75
env["XN_LOCK_OUTSIDE_GB"] = "0.1"; other = Path(tempfile.mkdtemp(dir=TMP))
q = bg("build", 14)
def eats(name, where): program(name); return subprocess.Popen([str(home / name), "-", "m"], cwd=where)
stray, halted, game, theirs = eats("picture", home), eats("halted", home), eats("xnative_run", home), eats("elsewhere", other)
time.sleep(0.2); os.kill(halted.pid, 17)       # SIGSTOP
assert stray.wait(12) == -9 and halted.wait(12) == -9, "ended outside the queue, also when it stands still"
assert game.wait(20) == 0 and theirs.wait(20) == 0, "the game and programs from other folders are left alone"
assert (d / "guard.log").read_text().count("ended pid") == 2; q.wait()
# A game over its own limit is asked by its stop file, one without by SIGTERM, a GPU test by SIGTERM; none is forced.
env["XN_LOCK_GAME_GB"] = "0.2"; env["XN_LOCK_WAIT_S"] = "3"; q = bg("gpu", 16); stop = d / "stop"; program("some_gpu")
asked = subprocess.Popen([str(home / "xnative_run"), "-", "m"], cwd=home, env=env | {"XNATIVE_STOP_FILE": str(stop)})
heard = home / "heard"; heard.write_text("")
(home / "deaf.c").write_text("""#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
static void h(int s) { (void)s; int f = open("heard", O_WRONLY | O_APPEND); write(f, "t", 1); close(f); }
int main(void) { signal(SIGTERM, h); memset(malloc(300000000), 1, 300000000); for (int i = 0; i < 100; i++) usleep(100000); return 0; }
""")
(home / "b").mkdir(); subprocess.run(["cc", str(home / "deaf.c"), "-o", str(home / "b" / "xnative_run")], check=True)
deaf = subprocess.Popen([str(home / "b" / "xnative_run")], cwd=home, env=env | {"XNATIVE_STOP_FILE": str(d / "stop2")})
polite, plain = eats("some_gpu", home), subprocess.Popen([sys.executable, "-c", "import time; x = bytearray(b'x') * 300000000; time.sleep(30)"], cwd=home)
assert asked.wait(20) == 0 and stop.exists() and polite.wait(20) == 0 and plain.wait(5) == -15, "asked, not forced"
assert deaf.wait(20) == 0 and (d / "stop2").exists() and heard.read_text() == "t", "a game that ignores its stop file gets one SIGTERM, no more"
q.wait(); del env["XN_LOCK_GAME_GB"]; other.rmdir(); del env["XN_LOCK_OUTSIDE_GB"]
# One game at a time, also when somebody started one without the queue.
program("stand_in_game"); shown = subprocess.Popen([str(home / "stand_in_game"), str(d / "ticks"), "t", "--no-auto-precompile", "--hud", "compact"])      # as every flight; only the word --precompile makes it none
time.sleep(0.5); assert not ok("gpu", 1) and not ok("bench", 1) and ok("build", 1), "no second game"
kept = subprocess.Popen([sys.executable, L, "gpu", "--", "true"], env=env, stderr=subprocess.PIPE, text=True); time.sleep(0.8)
assert "for another game to end" in (d / "gpu-owner.json").read_text() and "stand_in_game" in (d / "gpu-owner.json").read_text(), "the status names whom it waits for"
shown.wait(); assert ok("gpu", 2) and ok("bench", 2)
assert kept.wait(5) == 0
for word in (["--precompile", "x"], ["--compile-stage", "x"], ["--stage-keys", "x"], ["--stage-keys"]):       # our program, but it only makes shaders: no flight waits for it
    maker = subprocess.Popen([str(home / "stand_in_game"), str(d / "ticks"), "t", *word])
    time.sleep(0.5); assert ok("gpu", 1) and maker.poll() is None, word[0] + " is no game"
    maker.kill(); maker.wait()
# Memory beside a game: a job that would fill it waits until the game ends, small ones pass it. Without a game nothing waits.
env["XN_LOCK_USED_GB"] = "23/50"               # 23 used and 23 for the game: 46, the limit is 45.5; without a game there is room
assert ok("build", 1), "no game, no wait"
def flight(secs): q = subprocess.Popen([sys.executable, L, "gpu", "--", "sh", "-c", f"true xnative_launcher; sleep {secs}"], env=env); time.sleep(0.7); return q
g = flight(5); r = run("build", "--timeout", "1", "--", "true")
assert r.returncode == 75 and "waits for memory" in r.stderr, r
late = subprocess.Popen([sys.executable, L, "build", "--", "sh", "-c", "true held"], env=env, stderr=subprocess.PIPE, text=True); time.sleep(0.8)
assert "waiting for memory:" in run("status").stdout and late.poll() is None
g.wait(); assert late.wait(5) == 0 and "waiting for memory" not in run("status").stdout, "it goes on when the game ends"
env["XN_LOCK_USED_GB"] = "21/50"               # 44 with the game: room for a small job, not for one that took 6 GB last time
big = ["sh", "-c", f"echo big >> {out}"]; out.unlink(missing_ok=True)
with open(d / "jobs.tsv", "a") as f: f.write("\t".join(["2026-12-22 18:32:57", "18:35:14", "6.05", "0", "/x", " ".join(big)]) + "\n")
g = flight(4); late = subprocess.Popen([sys.executable, L, "build", "--", *big], env=env, stderr=subprocess.DEVNULL); time.sleep(0.8)
assert run("build", "--timeout", "2", "--", "sh", "-c", f"echo small >> {out}").returncode == 0, "a small one passes the big one"
assert late.poll() is None; g.wait(); assert late.wait(5) == 0 and out.read_text().split() == ["small", "big"]
del env["XN_LOCK_USED_GB"]; assert not [p for p in (d / "waiting-builds").iterdir()], "no places left behind"
shutil.rmtree(env["XN_LOCK_DIR"])
print("PASS")
