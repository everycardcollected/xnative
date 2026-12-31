#!/usr/bin/env python3
"""One open game for picture questions: go to a spot, switch a setting or a shader, take a picture, decide the next step.

  xn_live.py open  <tag> --question "..." [--bin LAUNCHER] [--at "X Y Z PITCH YAW"] [--alone] [--cache DIR] [--env K=V] [--set K=V]    run this one in the background
  xn_live.py ready <tag>                       waits until the game stands at the spot (or says that it ended)
  xn_live.py do    <tag> "<line>" ["<line>"...] [--pic NAME]      lines of a control script (include/xn_control.h); waits until they ran
  xn_live.py shader <tag> <guest hash> <xnative_run of another build> [<hash> <program>...] [--pic NAME]      that build's version of the shader
  xn_live.py shader <tag> off [--pic NAME]     the running program's own shaders again
  xn_live.py skip  <tag> <item>... [--pic NAME]    leaves draws out: a pipeline's key like 1a2b3c4d, or "draws 0 2" for half of all, "draws 0 4" ...; none: skip nothing
  xn_live.py list  <tag>                       writes runs/bench/<tag>/live/pipelines.tsv: the key and the guest hashes of every pipeline (also puts the own shaders back)
  xn_live.py close <tag>

Which shader draws a fault? "skip" halves of all draws until one key is left, look its guest hashes up in the list.
"draws" keeps full-screen passes and compute: without the last pass the screen shows an old picture, without compute the GPU can hang.

A picture is taken 40 3D frames after the change: runs/bench/<tag>/<NAME>.png.
Speeds from such a game mean nothing: builds run beside it. It holds the GPU slot, so it closes by itself: IDLE_S seconds
without a command while others wait, HOLD_S after it opened while others wait, ALONE_S without a command when nobody waits, MAX_S after it opened in any case.
"""
import argparse, fcntl, os, re, shutil, subprocess, sys, time
from pathlib import Path
sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import xn_lock as L

ROOT = HERE.parents[1]
RUNS = (ROOT / "runs/bench") if (ROOT / "runs/bench").exists() else ROOT.parents[1] / "runs/bench"
IDLE_S, HOLD_S, ALONE_S, MAX_S = 60, 480, 600, 900   # MAX_S: memory was only measured for the first minutes
AT = "-458 -186 22 -5 90"
START = """# An open game, driven by tools/bench/xn_live.py
# save save_worst_spin_base
until 120
stick 0 0 1 0
scene clock 17 45 0
scene weather extrasunny
scene go {at}
scene settle 300
label ready
"""


def text(p): return p.read_text(errors="replace") if p.exists() else ""


class Log:
    """The lines of a log this tool looks for, read piece by piece: a log is 40 to 140 MB, and reading all of it five times a second
    takes this program 2.3 GB, enough to end a run at the memory limit."""
    WORDS = re.compile(rb"CONTROL|DUMPED|SHADER_LIVE|SHADER_ALT|RT_SHADER|SKIP|the script stops")

    def __init__(self, path): self.path, self.pos, self.rest, self.kept = path, 0, b"", ""

    def text(self):
        if not self.path.exists(): return self.kept
        if self.path.stat().st_size < self.pos: self.__init__(self.path)
        with open(self.path, "rb") as f:
            f.seek(self.pos)
            while part := f.read(1 << 20):
                self.pos += len(part); lines = (self.rest + part).split(b"\n"); self.rest = lines.pop()
                self.kept += "".join(l.decode(errors="replace") + "\n" for l in lines if self.WORDS.search(l))
        return self.kept


LOGS = {}
def log_text(R): return LOGS.setdefault(R, Log(R / "log.txt")).text()


def left_to_do(control, log):
    """Is a command still waiting? The last label of the script has not run yet."""
    want = re.findall(r"^label (\S+)", control, re.M)
    return bool(want) and f" label {want[-1]}\n" not in log


def why_close(now, opened, active, busy, waiting):
    """The reason to close the game, or None. opened, active: when it became ready, when the last command came or ended."""
    if busy: return None
    if waiting and now - active > IDLE_S: return f"no command for {IDLE_S} s and others wait"
    if waiting and now - opened > HOLD_S: return f"open for {HOLD_S // 60} minutes and others wait"
    if now - opened > MAX_S: return f"open for {MAX_S // 60} minutes, the most one game may"
    if now - active > ALONE_S: return f"no command for {ALONE_S // 60} minutes"


def append(R, lines):
    """Adds lines unless the script already ends. All at once: the game reads the file as it grows."""
    with open(R / "control.txt", "r+") as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        if re.search(r"^quit$", f.read(), re.M): return False
        f.seek(0, os.SEEK_END); f.write("\n".join(lines) + "\n")
    return True


def ended(R): return (R / "meta.json").exists() or "the script stops" in log_text(R)


def open_game(a, extra):
    R = RUNS / a.tag
    if R.exists(): sys.exit(f"{R} is there already: pick another tag")
    R.mkdir(parents=True)
    (R / "start.txt").write_text(START.format(at=a.at)); (R / "live").mkdir(exist_ok=True); (R / "live/skip.txt").write_text("")
    cmd = [sys.executable, "-B", str(HERE / "xn_bench.py"), "run", a.tag, "--question", a.question, "--scene", str(R / "start"), "--untimed", *(["--alone"] if a.alone else []), *(["--cache", a.cache] if a.cache else []),
           "--env", f"XNATIVE_SHADER_LIVE={R / 'live'}", "--env", "XNATIVE_SKIP_INTRO=1",
           "--env", f"XNATIVE_SKIP_PIPELINES={R / 'live/skip.txt'}"] + [x for e in a.env for x in ("--env", e)] + [x for v in a.set for x in ("--set", v)] + (["--bin", a.bin] if a.bin else [])
    p = subprocess.Popen(cmd + ["--", "--dump-frames", str(R / "dumps"), *extra])
    d, opened, active, was_busy = L.lock_dir(), None, 0, True
    while p.poll() is None:
        time.sleep(2)
        control, log = text(R / "control.txt"), log_text(R)
        if " label ready\n" not in log or re.search(r"^quit$", control, re.M): continue
        now, busy = time.time(), left_to_do(control, log)
        opened = opened or now
        if busy or was_busy: active = now
        active, was_busy = max(active, (R / "control.txt").stat().st_mtime), busy
        why = why_close(now, opened, active, busy, bool(L.waiting(d)))
        if why and append(R, ["scene timescale 1", "quit"]): print("closing:", why, flush=True)
    return p.returncode


def ready(R):
    while " label ready\n" not in log_text(R):
        if ended(R): sys.exit("the game ended, see " + str(R / "log.txt"))
        time.sleep(1)
    print("ready")


def act(R, lines, pic, until=None, timeout=180):
    """Runs lines and waits for them. until: a pattern the log must show before a picture is taken."""
    log = R / "log.txt"
    if " label ready\n" not in log_text(R): sys.exit("the game is not open yet: xn_live.py ready <tag>")
    seen = len(log_text(R)); n = time.time_ns() // 1000
    def run(ls, name, pattern=None):
        if not append(R, [*ls, f"label {name}"]): sys.exit("the game is closing: open another one")
        end = time.time() + timeout
        while True:
            t = log_text(R)[seen:]
            if f" label {name}\n" in t and (not pattern or re.search(pattern, t)): return t
            if ended(R): sys.exit("the game ended or refused a line:\n" + "\n".join(l for l in t.splitlines() if "CONTROL" in l)[-600:])
            if time.time() > end: sys.exit(f"nothing after {timeout} s, see {log}")
            time.sleep(.2)
    t = run(lines, f"do-{n}", until)
    if pic:
        t = run(["wait 40", "dump", "wait 3"], f"pic-{n}", r"DUMPED \S+_p1\.png .*nz=")
        # The game shows one of two images; the other is black. nz: how many pixels of an image are not.
        shots = re.findall(r"DUMPED (\S+_p[01]\.png) .*nz=(\d+)/", t)[-2:]
        best = max(shots, key=lambda s: int(s[1]))
        if not int(best[1]): sys.exit("the picture is all black: " + best[0])
        shutil.copyfile(best[0], R / f"{pic}.png"); print(R / f"{pic}.png")
    return t


def main():
    argv, extra = (sys.argv[1:], []) if "--" not in sys.argv else (sys.argv[1:sys.argv.index("--")], sys.argv[sys.argv.index("--") + 1:])
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("what", choices=["open", "ready", "do", "shader", "skip", "list", "close"]); a.add_argument("tag"); a.add_argument("words", nargs="*")
    a.add_argument("--question", default=""); a.add_argument("--alone", action="store_true"); a.add_argument("--cache"); a.add_argument("--bin"); a.add_argument("--at", default=AT); a.add_argument("--env", action="append", default=[]); a.add_argument("--set", action="append", default=[])
    a.add_argument("--pic")
    a = a.parse_args(argv)
    R = RUNS / a.tag
    if a.what == "open": return open_game(a, extra)
    if a.what == "ready": return ready(R)
    if not (R / "live").exists(): sys.exit(f"{R} is not an open game of this tool")
    if a.what == "close": print("closing" if append(R, ["scene timescale 1", "quit"]) else "it is closing already"); return
    if a.what == "do": act(R, a.words, a.pic); return
    if a.what == "skip":
        if any(not re.fullmatch(r"[0-9a-f]{8}|draws \d+ \d+", w) for w in a.words): sys.exit('give keys of 8 hex digits, or "draws 0 2"')
        cs = {l.split("\t")[0] for l in text(R / "live/pipelines.tsv").splitlines() if "\tcs\t" in l}
        if cs & set(a.words): sys.exit("a compute pipeline: leaving those out can hang the GPU")
        (R / "live/skip.new").write_text("".join(w + "\n" for w in a.words)); os.replace(R / "live/skip.new", R / "live/skip.txt")
        at = len(log_text(R))
        time.sleep(1.8); act(R, ["wait 5"], a.pic)               # the game looks twice a second
        print("\n".join(l for l in log_text(R)[at:].splitlines() if "[SKIP]" in l)); return
    if a.what == "list" or a.words == ["off"]: gen = 0
    else:
        pairs = list(zip(a.words[::2], a.words[1::2]))
        if not pairs or len(a.words) % 2 or any(not re.fullmatch(r"[0-9a-f]{16}", h) or not os.access(Path(p).resolve(), os.X_OK) for h, p in pairs):
            sys.exit("give pairs: 16 hex digits of the guest shader and the xnative_run of the other build (or: off)")
        gen = 1 + max([int(p.stem) for p in (R / "live").glob("*.txt") if p.stem.isdigit()] or [0])
        (R / "live" / f"{gen}.txt").write_text("".join(f"{h} {Path(p).resolve()}\n" for h, p in pairs))
    # The pictures before and after differ by the shader only when the change is really in: wait for the game to say so.
    t = act(R, [f"set SHADER_LIVE {gen}"], a.pic, rf"\[SHADER_LIVE\] {gen} ready")
    print("\n".join(l for l in t.splitlines() if "[SHADER_LIVE]" in l))


if __name__ == "__main__":
    sys.exit(main())
