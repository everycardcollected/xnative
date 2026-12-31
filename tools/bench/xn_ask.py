#!/usr/bin/env python3
"""Ask the running game a question about GPU time and get the answer in a minute or two.

  xn_ask.py ask  <name> --why "..." --by THREAD --arm old="set WRITE_VIEW 0" --arm new="set WRITE_VIEW 1" [--views duskG,dayF,duskE] [--pics] [--fine 0.15]
  xn_ask.py wait <name>        returns with the answer: run it in the background
  xn_ask.py list               what waits, what was answered
  xn_ask.py serve <tag>        the game itself, as an "alone" job of the queue; it answers what waits, then closes. "ask" does not start it.

An arm is a list of control lines ("set NAME VALUE", several with ;) or @FOLDER, or all of it ("set A 1;set B 0;@FOLDER;@FOLDER2", the folders
become one set): changed copies of compiled shaders, <first 16 digits of the SHA-256 of a library>.metallib each (src/exec/xn_shader_alt.inc). Every copy is checked first (xn_copies.py): one in which lanes of a group may skip a barrier can hang the GPU and is refused. The first arm is
the one the others are compared with. "set" lines must be given in every arm. A question may have five arms, three of them folders.
The first question about a new kind of switch: ask it with --slow too (60 frames to settle, 60 counted, three to four minutes a view). An effect that blends over time shows less in the short steps.

How it measures: the world stands still at a heavy view, each arm counts for 20 frames, then comes the next (5 frames after a change don't count), there and back, until the
95% range of the difference is within +-FINE ms or a quarter of the difference: 12 to 60 there-and-backs, half a minute to two minutes a view. The answer says NOTHING when a copy was never drawn or came late.
macOS's window server lifts our GPU time by 2.5 to 3.4 ms for every 100 ms of GPU time a second it uses. Its spells last seconds, so fast
changes give every arm the same share, and no step is thrown away: with somebody working on the Mac, a switch against itself shows -0.06 to
+0.14 ms that way, all within the range.
Standing views show steady GPU time only. runDay, runDusk: view F for 25 s with the world running. --views rideDusk,rideDay: the same while the camera drives a street for 32 s a lap, arms changing every 10 frames, two to six laps; laid over laps
without any change it gives +-0.5 to 0.6 ms a minute. It says nothing about the slowest frames, nor about switches that act for longer than some frames (streaming, caches).
Refused in the first seconds: an arm whose copies no pipeline uses, a switch this program doesn't have, an arm whose --expect line doesn't come. A switch that is set and still changes nothing
shows only with --expect: without it the answer "no difference" may mean "did nothing".
A question during which the game ends goes to the next game once more, then it is answered with FAILED. A line the game refuses fails only its own question.
--laps: each arm drives whole laps instead, in turn: frames a second, slowest 5%, memory traffic.
Files: runs/ask/<name>/ question.json, answer.json, answer.txt.
"""
import argparse, json, math, os, re, shutil, signal, statistics as st, subprocess, sys, time
from pathlib import Path
sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent; sys.path.insert(0, str(HERE))
import xn_bench as B
import xn_copies as C
import xn_live as X

ROOT = B.ROOT
ASK = Path(os.environ.get("XN_ASK_DIR") or ROOT / "runs/ask")
SKIP, LEN, BLOCK, LEAST, MOST, TOGETHER = 5, 10, 6, 18, 60, 4     # usual; frames after a change that don't count, frames that do, there-and-backs sent at once, fewest and most of them; questions answered on one tour of the views
SLOW = (60, 60, 2, 6, 12)                             # --slow: the same five, for what blends over many frames (lighting history, streaming)
WS_APART = 5.0                                        # ms/s by which the window server may differ between two arms; that is about 0.15 ms of our GPU time
IDLE_S, MAX_S, MEM_PCT = 20, 1200, 88                 # closes: nothing to answer, open so long, memory of the Mac
VIEWS = {"dayE": ("17 45", "-622 -186 22 -5 90"), "dayF": ("17 45", "-674 68 22 -5 0"), "duskE": ("18 50", "-622 -186 22 -5 90"), "duskF": ("18 50", "-674 68 22 -5 0"), "duskG": ("18 50", "-442 -168 22 -5 180")}
# Rides: the camera drives while the arms change every 10 frames. (clock, start, points); 32 s of street
STREET = ("-455 -60 22 -5 180", "0 -455 -60 22 -5 180|4 -442 -168 22 -5 180|6 -458 -186 22 -5 90|13 -650 -186 22 -5 90|15 -668 -170 22 -5 0|26 -676 158 22 -5 0|28 -690 174 26 -5 90|32 -770 174 34 -5 90")
STAND = ("-674 68 22 -5 0", "0 -674 68 22 -5 0|25 -674 68 22 -5 0")      # view F for 25 s with the world running
RIDES = {"rideDay": ("17 45", *STREET), "rideDusk": ("18 50", *STREET), "runDay": ("17 45", *STAND), "runDusk": ("18 50", *STAND)}
LAPS, LAPS_FINE = (3, 6), .5                          # --laps: rounds in which every arm drives one whole lap, fewest and most; ms
RIDE = (5, 10, 14, 28, 84); RIDE_FINE = .3            # as above: 14 there-and-backs fit into a lap of 700 frames; two laps at least, six at most
START = """# opened by tools/bench/xn_ask.py
# save save_worst_spin_base
until 120
stick 0 0 1 0
scene clock 17 45 0
scene weather extrasunny
scene go -455 -60 22 -5 180
scene settle 300
label ready
"""
T975 = [0, 12.71, 4.30, 3.18, 2.78, 2.57, 2.45, 2.36, 2.31, 2.26, 2.23, 2.20, 2.18, 2.16, 2.14, 2.13, 2.12, 2.11, 2.10, 2.09, 2.09, 2.08, 2.07, 2.07, 2.06, 2.06, 2.06, 2.05, 2.05, 2.05]


def put(p, d): t = p.with_name("." + p.name); t.write_text(json.dumps(d, indent=1)); os.replace(t, p)
def get(p):
    try: return json.loads(p.read_text())
    except (OSError, ValueError): return None


# The question
def switches(src=None):
    """{name: (lowest, highest)} the control script takes, from the program's own table; a limit that is not a number is None."""
    t = (src or HERE.parents[1] / "src/app/xnative_control.inc").read_text(); num = lambda s: float(s) if re.fullmatch(r"-?[\d.]+", s) else None
    return {m[1]: (num(m[2]), num(m[3])) for m in re.finditer(r'\{"([A-Z0-9_]+)", *&?[^,]+, *([^,]+), *([^}]+)\}', t[t.index("g_ctl_switches[] = {"):])}


def parse_arm(text, known):
    """(name, control lines, folder or None), or an error text."""
    name, eq, what = text.partition("=")
    if not eq or not re.fullmatch(r"[a-z0-9]{1,12}", name): return f"arm {text!r}: give name=what, the name of small letters and digits"
    parts = [l.strip() for l in what.split(";") if l.strip()]; lines, folders = [l for l in parts if l[0] != "@"], []
    for l in parts:
        if l[0] != "@": continue
        d = Path(l[1:]).resolve(); folders.append(str(d))
        if not str(d).startswith(str(ROOT) + "/") or not list(d.glob("*.metallib")): return f"arm {name}: no .metallib in {d}, or not inside the repository"
    folder = folders[0] if len(folders) == 1 else folders or None
    for l in lines:
        m = re.fullmatch(r"set ([A-Z0-9_]+) (\d+)", l)
        if not m or m[1] in ("SHADER_ALT", "SHADER_ALT_LOAD", "SHADER_LIVE", "PASS_DUMP"): return f"arm {name}: only lines like \"set NAME 1\": {l!r}"
        if m[1] not in known: return f"arm {name}: the game has no live switch {m[1]}"
        lo, hi = known[m[1]]
        if (lo is not None and int(m[2]) < lo) or (hi is not None and int(m[2]) > hi): return f"arm {name}: {m[1]} takes {lo} to {hi}"
    return name, lines, folder


def join(folders, to):
    """Several folders of copies as one set. Two different copies of the same library can't both run: an error text; else None."""
    to.mkdir(parents=True); have = {}
    for f in folders:
        for x in sorted(Path(f).glob("*.metallib")):
            b = x.read_bytes(); k = x.name[:16]
            if k in have and have[k][1] != b: return f"{x.name} is in {have[k][0]} and in {f}, with different contents: make one copy that has both changes"
            if k not in have: have[k] = f, b; (to / x.name).write_bytes(b)
    return None


def ask(a):
    if not re.fullmatch(r"[a-z0-9-]{2,40}", a.name): sys.exit("a name of small letters, digits and -")
    arms = [parse_arm(x, switches()) for x in a.arm]
    for x in arms:
        if isinstance(x, str): sys.exit(x)
    if not 2 <= len(arms) <= 5 or len({x[0] for x in arms}) < len(arms) or sum(x[2] is not None for x in arms) > 3: sys.exit("two to five arms with different names, at most three folders")
    if len({frozenset(l.split()[1] for l in x[1]) for x in arms}) > 1: sys.exit("every arm must set the same switches, else a change stays in place for the next arm")
    views = a.views.split(","); expect = dict(x.partition("=")[::2] for x in a.expect)
    if set(expect) - {x[0] for x in arms}: sys.exit("--expect ARM=REGEX: no such arm")
    for x in expect.values():
        try: re.compile(x)
        except re.error as e: sys.exit(f"--expect {x!r}: {e}")
    if any(v not in VIEWS and v not in RIDES for v in views): sys.exit("views: " + ", ".join([*VIEWS, *RIDES]))
    if a.laps and (set(views) - set(RIDES) or a.beside or a.slow): sys.exit("--laps: rides only (" + ", ".join(RIDES) + "), without --slow and --beside")
    if a.slow and set(views) & set(RIDES): sys.exit("--slow is for standing views: a ride changes too fast for what blends over a second")
    d = ASK / a.name
    if d.exists(): sys.exit(f"{d} is there already: pick another name")
    made = ASK / f".{a.name}.{os.getpid()}"
    for i, (n, l, f) in enumerate(arms):
        if isinstance(f, list):
            if why := join(f, made / n): shutil.rmtree(made); sys.exit(f"arm {n}: {why}")
            arms[i] = n, l, str(made / n)
    for n, _, f in arms:
        if not f: continue
        bad, many = C.check(f)
        for file, why in bad: print(f"arm {n}: {file} must not run: {why}")
        if bad: shutil.rmtree(made, ignore_errors=True); sys.exit(f"refused: {len(bad)} of {many} copies in {f} could hang the GPU or can't be checked. Take them out of the folder and ask again")
    d.mkdir(parents=True)
    for i, (n, l, f) in enumerate(arms):                                     # what was checked is what runs, whatever happens to the folder
        if f: shutil.copytree(f, d / n, ignore=lambda _, names: [x for x in names if not x.endswith(".metallib")]); arms[i] = n, l, str(d / n)
    shutil.rmtree(made, ignore_errors=True)
    put(d / "question.json", {"name": a.name, "why": a.why, "by": a.by, "arms": arms, "views": views, "pics": a.pics, "slow": a.slow, "laps": a.laps, "rounds": a.rounds, "beside": a.beside, "fine": a.fine, "expect": expect, "game": a.game, "at": time.time(), "tries": 0})
    print(f"asked; run in the background: xn_ask.py wait {a.name}")


def waiting(game=None):
    """The questions without an answer; game: only those for that game (ask --game, serve --game)."""
    Q = [q for d in ASK.glob("*") if (q := get(d / "question.json")) and not (d / "answer.json").exists() and game in (None, q.get("game", ""))]
    return sorted(Q, key=lambda q: q["at"])


def answer(q, ok, text, data=None):
    d = ASK / q["name"]; (d / "answer.txt").write_text(text + "\n"); put(d / "answer.json", {"ok": ok, "at": time.time(), **(data or {})}); print(text, flush=True)


# The numbers
class Frames:
    """frames.tsv of the running game, read piece by piece: one row for every 3D frame."""
    COLS = ("wall_ms", "ugpu_ms", "gpu_sum_ms", "pso_ms")   # the last: pipelines made or loaded while a frame waited; such a step does not count
    def __init__(self, path): self.path, self.pos, self.rest, self.at, self.rows, self.cum, self.off = path, 0, "", None, [], [0.], None
    def read(self):
        if not self.path.exists(): return len(self.rows)
        with open(self.path, errors="replace") as f: f.seek(self.pos); t = self.rest + f.read(); self.pos = f.tell()
        lines = t.split("\n"); self.rest = lines.pop()
        for l in lines:
            c = l.replace("\0", "").split("\t")
            if self.at is None:
                if "wall_ms" in c: self.at = [c.index("d")] + [c.index(x) for x in self.COLS]
            elif len(c) > max(self.at) and c[self.at[0]].isdigit() and int(c[self.at[0]]) >= B.D3: self.rows.append(tuple(float(c[i] or 0) for i in self.at[1:])); self.cum.append(self.cum[-1] + self.rows[-1][0] / 1e3)
        late = time.time() - self.cum[-1]                    # a row is read late, never early: the smallest offset is the right one
        self.off = late if self.off is None or late < self.off or late > self.off + 2 else self.off   # 2 s: time passed that no 3D frame counted
        return len(self.rows)
    def when(self, f): return self.off + self.cum[min(f, len(self.cum) - 1)]


def window_server(who, spans):
    """Its mean GPU time, ms a second, over these spans of time, each sample weighted by how much of it lies inside (a sample covers the time since the one before). None: not recorded."""
    num = den = 0.
    for (t0, _), (t1, g) in zip(who, who[1:]):
        for a, b in spans:
            o = min(b, t1) - max(a, t0)
            if o > 0: num += o * g; den += o
    return num / den if den else None


def difference(steps, arm, base, col):
    """steps: [(block, arm, values or None)]. Difference of the means, block by block (each arm stands there twice, once on the way there and once back, so an even drift falls out), and its 95% range."""
    by = {}
    for b, k, v in steps:
        if v is not None: by.setdefault(b, {}).setdefault(k, []).append(v[col])
    d = [st.fmean(x[arm]) - st.fmean(x[base]) for x in by.values() if len(x.get(arm, ())) == 2 and len(x.get(base, ())) == 2]
    if len(d) < 3: return None
    return st.fmean(d), T975[min(len(d) - 1, len(T975) - 1)] * st.stdev(d) / math.sqrt(len(d)), len(d)


# The game
class Ended(Exception): pass


class Game:
    def __init__(self, tag, bin_, pack, env, cache=None):
        self.R = R = X.RUNS / tag
        if R.exists(): sys.exit(f"{R} is there already: pick another tag")
        R.mkdir(parents=True); (R / "start.txt").write_text(START); self.alt = R / "alt"
        for k in "123": (self.alt / k).mkdir(parents=True)
        self.whof = R / "who.jsonl"; self.frames = Frames(R / "frames.tsv"); self.n = 0; self.slots = {}; self.gen = 0; self.has = {}; self.words = Path(bin_).with_name("xnative_run").read_bytes()
        cmd = [sys.executable, "-B", str(HERE / "xn_bench.py"), "run", tag, "--question", "questions of runs/ask", "--scene", str(R / "start"), "--untimed", "--alone", "--bin", bin_, *(["--pack", str(Path(pack).resolve())] if pack else []), *(["--cache", str(Path(cache).resolve())] if cache else []),
               "--env", "XNATIVE_SKIP_INTRO=1", "--env", "XNATIVE_CACHE_SPEC_HEAVY=8", "--env", f"XNATIVE_SHADER_ALT_LIVE={self.alt}", *(x for e in env for x in ("--env", e)), "--", "--dump-frames", str(R / "dumps")]
        self.who = subprocess.Popen(["nice", "-n", "10", sys.executable, "-B", str(ROOT / "runs/plan/gpu_who.py"), "2400", "0.4", str(self.whof)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.powf = R / "power.jsonl"; self.power = subprocess.Popen(["nice", "-n", "10", sys.executable, "-B", str(ROOT / "runs/research/two-levels/power.py"), str(self.powf), "2400"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.p = subprocess.Popen(cmd)

    def log(self): return X.log_text(self.R)
    def alive(self): return self.p.poll() is None and "the script stops" not in self.log()
    def ready(self):
        while " label ready\n" not in self.log():
            if not self.alive(): raise Ended("the game ended before it stood at its first place")
            time.sleep(.5)

    def run(self, lines, until=None, timeout=90):
        """Sends lines, waits until they ran (and until a pattern stands in the log). The new part of the log."""
        self.n += 1; name = f"ask-{self.n}"; seen = len(self.log())
        if not X.append(self.R, [*lines, f"label {name}"]): raise Ended("the game is closing")
        end = time.time() + timeout
        while True:
            self.frames.read(); t = self.log()[seen:]
            if f" label {name}\n" in t and (not until or re.search(until, t)): return t
            if not self.alive(): raise Ended("the game ended, or refused a line: " + " ".join(l for l in t.splitlines() if "the script stops" in l)[-300:])
            if time.time() > end: raise Ended(f"nothing for {timeout} s")
            time.sleep(.1)

    def load(self, folders):
        """Puts these folders into the three sets, compiled for the view we stand at. {folder: set}"""
        for f in folders:
            if f in self.slots: continue
            k = next((k for k in (1, 2, 3) if k not in self.slots.values()), None)
            if k is None: k = self.slots.pop(next(o for o in self.slots if o not in folders))
            d = self.alt / str(k)
            for x in d.iterdir(): x.unlink()
            for x in Path(f).glob("[0-9a-f]*.metallib"): shutil.copyfile(x, d / x.name)
            t = self.run(["set SHADER_ALT 0", "wait 12", f"set SHADER_ALT_LOAD {k}"], rf"\[SHADER_ALT\] load \d+ of set {k} ready", 900)
            print("  " + re.search(r"\[SHADER_ALT\] load \d+ of set.*", t)[0], flush=True); self.slots[f] = k; m = re.search(r"ready: (\d+) copies, (\d+) of \d+ pipelines have one", t); self.has[f] = int(m[2]) if m else None
        return self.slots

    def warm(self, ks, lines={}, back=()):
        """Draws with every set until nothing comes late: the view may need pipelines the last one did not. lines: {set: control lines of its arm}, a copy of
        a version that only runs with them is not drawn without; back: the lines of the usual arm. {set: draws and dispatches with copies in 20 frames, or None: still late}"""
        out = {}
        for k in ks:
            end = time.time() + 300
            while True:
                t = self.run([*lines.get(k, ()), f"set SHADER_ALT {k}", "wait 20", "set SHADER_ALT 0", "wait 12", *back])
                m = re.findall(rf"set {k} to 0: (\d+) with copies, (\d+) late", t)
                if m and m[-1][1] == "0" or not m: out[k] = int(m[-1][0]) if m else 0; break
                if time.time() > end: out[k] = None; break
                time.sleep(1)
        return out

    def whos(self):
        try: return [(r["t"], sum(c for n, c in r["gpu_ms_per_s"].items() if n.startswith("WindowServer"))) for l in self.whof.read_text().splitlines()[-1500:] if (r := json.loads(l))]
        except (OSError, ValueError): return []

    def close(self):
        if self.p.poll() is None: X.append(self.R, ["scene timescale 1", "quit"])
        try: self.p.wait(120)
        except subprocess.TimeoutExpired: (self.R / "stop").touch(); self.p.wait()
        [(x.terminate(), x.wait()) for x in (self.who, self.power)]


def pace(q, v=None): return RIDE if v in RIDES else SLOW if q.get("slow") else (SKIP, LEN, BLOCK, LEAST, MOST)


def block_lines(q, v, first, slots):
    """BLOCK times all arms there and back: the lines and the label names."""
    L, N, arms, was = [], [], q["arms"], None; skip, long, block, _, _ = pace(q, v)
    for b in range(first, first + block):
        order = list(range(len(arms))); r = first // block % len(order); order = order[r:] + order[:r]        # another arm begins with each batch
        for i, k in enumerate(order + order[::-1]):
            _, lines, folder = arms[k]; n = f"{q['name']}.{v}.{b}.{i}.{k}"
            if k != was: L += [*lines, *([f"set SHADER_ALT {slots[folder] if folder else 0}"] if any(x[2] for x in arms) else []), f"wait {skip}"]     # nothing changed: nothing to wait for
            was = k; L += [f"label {n}", f"wait {long}", f"label {n}.end"]; N.append((b, k, n))
    return L, N


def measure(g, q, v, slots):
    """One question at the view we stand at, with its --beside command running if it has one."""
    if q.get("laps"): return measure_laps(g, q, v, slots)
    if not q.get("beside"): return measure_(g, q, v, slots)
    with open(ASK / q["name"] / "beside.txt", "ab") as f: p = subprocess.Popen(["/bin/bash", "-c", q["beside"]], cwd=ROOT, stdin=subprocess.DEVNULL, stdout=f, stderr=f, start_new_session=True)
    try:
        time.sleep(5); out = measure_(g, q, v, slots)
        if p.poll() is not None: raise Ended(f"the command beside {q['name']} ended by itself, exit {p.returncode}")
        return out
    finally:
        try: os.killpg(p.pid, signal.SIGTERM)          # its own group: only what we started here
        except ProcessLookupError: pass
        p.wait()


def lap_values(rows):
    """Of one lap, the first second left out: mean frame time, GPU time and GPU sum, the frame time that 5% of the frames exceed, frames a second, share of frames over 33.4 ms (%)."""
    t = i = 0
    while i < len(rows) and t < 1000: t += rows[i][0]; i += 1
    rows = rows[i:]; w = sorted(x[0] for x in rows); m = st.fmean(w); return [m, st.fmean(x[1] for x in rows), st.fmean(x[2] for x in rows), w[int(.95 * (len(w) - 1))], 1000 / m, 100 * sum(x > 33.4 for x in w) / len(w)]


LAP_COLS = ("wall_ms", "ugpu_ms", "gpu_sum_ms", "slow5_ms", "fps", "over")


def paired(steps, arm, base, col):
    """steps: [(round, arm, values)]. Difference round by round, and its 95% range."""
    v = {(b, k): x[col] for b, k, x in steps}; d = [v[b, arm] - v[b, base] for b in sorted({b for b, _, _ in steps}) if (b, arm) in v and (b, base) in v]
    return (st.fmean(d), T975[len(d) - 1] * st.stdev(d) / math.sqrt(len(d)), len(d)) if len(d) > 2 else None


def measure_laps(g, q, v, slots):
    """Every arm drives whole laps in turn, the order turned round each round: for big differences, and for what acts slowly; also shows the slowest frames."""
    A_ = q["arms"]; steps, spans, t0, late = [], {k: [] for k in range(len(A_))}, time.time(), [0, 0]; K = range(1, len(A_)); made = [0.] * len(A_); order = list(range(len(A_)))
    for b in range(q.get("rounds") or LAPS[1]):
        for k in order if b % 2 == 0 else order[::-1]:
            _, lines, f = A_[k]; n = f"{q['name']}.{v}.{b}.0.{k}"
            t = g.run([*lines, *([f"set SHADER_ALT {slots[f] if f else 0}"] if any(x[2] for x in A_) else []), *lap(v)[:-1], f"label {n}", "scene play", f"label {n}.end"], timeout=300)
            for m in re.finditer(r"set [123] to \d: (\d+) with copies, (\d+) late", t): late[0] += int(m[1]); late[1] += int(m[2])
            at = {m[2]: int(m[1]) for m in re.finditer(r"\[CONTROL\] f3d=(\d+) line=\d+ label (\S+)", t)}; end = time.time() + 10
            while g.frames.read() < at[n + ".end"] and time.time() < end: time.sleep(.1)
            rows = g.frames.rows[at[n]:at[n + ".end"]]; spans[k].append((g.frames.when(at[n]), g.frames.when(at[n + ".end"]))); made[k] += sum(x[3] for x in rows); steps.append((b, k, lap_values(rows)))
        D = {k: paired(steps, k, 0, 1) for k in K}
        if not q.get("rounds") and b + 1 >= LAPS[0] and all(D[k] and (D[k][1] <= LAPS_FINE or abs(D[k][0]) >= 4 * D[k][1]) for k in K): break
    level = lambda k: {c: st.fmean(x[i] for b, j, x in steps if j == k) for i, c in enumerate(LAP_COLS)}
    return {"laps": len(steps) // len(A_), "seconds": round(time.time() - t0, 1), "window_server": [window_server(g.whos(), spans[k]) for k in spans], "memory": [traffic(g.powf, spans[k]) for k in spans], "pso_ms": made, "late": late, "steps": len(steps), "pipeline_steps": 0,
            "level": {A_[k][0]: level(k) for k in order}, "each": [[b, A_[k][0], x] for b, k, x in steps], "arms": {A_[k][0]: {c: paired(steps, k, 0, i) for i, c in enumerate(LAP_COLS)} for k in K}}


def traffic(file, spans):
    """Memory traffic, GB/s, from the recorded power counters: (processors, whole chip, share of time the fast cluster's counter stood at its end of 32 GB/s; the first number is then too low). None: not recorded."""
    mean = lambda h, step: sum((float(re.search(r"\d+", k)[0]) - step / 2) * x for k, x in h.items()) / max(1e-9, sum(h.values())); out = []
    try: L = Path(file).read_text().splitlines()
    except OSError: return None
    for l in L:
        try: x = json.loads(l)
        except ValueError: continue
        if any(a + .5 <= x["t"] <= b for a, b in spans) and "PMP0/DCS BW/AMCC RD+WR" in x:
            c = lambda u, w: x.get(f"PMP0/DCS BW/{u} {w}", {}); out.append((sum(mean(c(u, w), 1) for u in ("PACC", "MACC0", "MACC1") for w in ("RD", "WR")), mean(c("AMCC", "RD+WR"), 16), 100 * c("PACC", "RD").get("  32GB/s", 0)))
    return [round(st.fmean(x[i] for x in out), 1) for i in range(3)] if out else None


def enough(mean, range_, n, fine, least):
    """Fine enough, or so far from zero that more steps change nothing about the verdict (eight times its own standard error: not chance, although we look after every batch)."""
    return n >= least and range_ <= fine or n >= least * 2 / 3 and abs(mean) >= 4 * range_


def lap(v):
    """To the start of the ride, wait until the street has loaded, off."""
    clock, at, way = RIDES[v]; return [f"scene clock {clock} 0", f"scene go {at}", "scene settle 300", f"scene clock {clock} 0", "scene clear", *(f"scene point {p}" for p in way.split("|")), "scene roll"]


def measure_(g, q, v, slots):
    skip, long, block, least, most = pace(q, v); fine = max(q["fine"], RIDE_FINE) if v in RIDES else q["fine"]; late = [0, 0]; spans = {k: [] for k in range(len(q["arms"]))}; steps, made, b, t0 = [], 0, 0, time.time(); K = range(1, len(q["arms"]))
    while b < most:
        L, N = block_lines(q, v, b, slots); t = g.run([*lap(v), *L, "scene join"] if v in RIDES else L, timeout=300); b += block
        for m in re.finditer(r"set [123] to \d: (\d+) with copies, (\d+) late", t): late[0] += int(m[1]); late[1] += int(m[2])
        at = {m[2]: int(m[1]) for m in re.finditer(r"\[CONTROL\] f3d=(\d+) line=\d+ label (\S+)", t)}; last = max(at.values()); end = time.time() + 10
        while g.frames.read() < last and time.time() < end: time.sleep(.1)
        for r, k, n in N:
            f0, f1 = at[n], at[n + ".end"]; rows = g.frames.rows[f0:f1]; spans[k].append((g.frames.when(f0), g.frames.when(f1)))
            busy = sum(x[3] for x in rows) > 1; made += busy; steps.append((r, k, None if busy or len(rows) < long else [st.fmean(x[c] for x in rows) for c in range(3)]))
        D = {k: difference(steps, k, 0, 1) for k in K}
        if all(D[k] and enough(*D[k], fine, least) for k in K): break
    usual = [s[2] for s in steps if s[1] == 0 and s[2]]
    out = {"seconds": round(time.time() - t0, 1), "window_server": [window_server(g.whos(), spans[k]) for k in spans], "pipeline_steps": made, "steps": len(steps), "late": late, "base": [st.fmean(x[c] for x in usual) for c in range(3)] if usual else None, "arms": {}}
    for k in K: out["arms"][q["arms"][k][0]] = {c: difference(steps, k, 0, i) for i, c in enumerate(Frames.COLS[:3])}
    return out


def tell(q, res, notes, took):
    base = q["arms"][0][0]; names = [a[0] for a in q["arms"]]; T = [f"{q['name']}: {q['why']}" + (f" (beside it ran: {q['beside']})" if q.get("beside") else ""), f"  ms of GPU time a frame against {base}, with the 95% range; {took:.0f} s in the game, {time.time() - q['at']:.0f} s since asked"]
    for v, r in res.items():
        if "laps" in r:
            for k, (n, l) in enumerate(r["level"].items()):
                d = r["arms"].get(n); f = lambda c: f"({d[c][0]:+.2f} ±{d[c][1]:.2f})" if d and d[c] else ""; m = r["memory"][k]
                T.append(f"  {v:8} {n:10} {l['fps']:5.1f} fps {f('fps')}  GPU {l['ugpu_ms']:.2f} {f('ugpu_ms')}  frame {l['wall_ms']:.2f} {f('wall_ms')}  slowest 5% {l['slow5_ms']:.1f} {f('slow5_ms')}  over 33.4 ms {l['over']:.0f}%"
                         + f"  window server {r['window_server'][k] or -1:.0f} ms/s  memory " + (f"processors {m[0]:.0f}{'+' if m[2] > 5 else ''} of {m[1]:.0f} GB/s" if m else "not recorded") + (f"  {r['pso_ms'][k]:.0f} ms waited for pipelines" if r["pso_ms"][k] > 5 else ""))
            T.append(f"  {v:8} {r['laps']} laps an arm, {r['seconds']:.0f} s" + (f"; WARNING: {r['late'][1]} of {sum(r['late'])} draws came without their copy" if r["late"][1] > .02 * sum(r["late"]) else "")); continue
        for n, d in r["arms"].items():
            g, w = d["ugpu_ms"], d["wall_ms"]
            if not g or not r["base"]: T.append(f"  {v:6} {n:12} NO ANSWER: too few quiet steps (in {r['pipeline_steps']} of {r['steps']} pipelines were made)"); continue
            word = "SHORTER" if g[0] < -g[1] else "LONGER" if g[0] > g[1] else "no difference seen"
            T.append(f"  {v:6} {n:12} GPU {r['base'][1]:6.2f} {g[0]:+6.2f} ±{g[1]:.2f}   frame {r['base'][0]:6.2f} {w[0]:+6.2f} ±{w[1]:.2f}   {word}   ({g[2]} there-and-backs, {r['seconds']:.0f} s{', ' + str(r['pipeline_steps']) + ' steps with new pipelines left out' if r['pipeline_steps'] else ''})")
        if v in RIDES: T.append(f"  {v:6} while driving: the mean only, says nothing about the slowest frames" + (f"; WARNING: {r['late'][1]} of {sum(r['late'])} draws came without their copy, the difference is too small by that share" if r["late"][1] > .02 * sum(r["late"]) else ""))
        W = r["window_server"]; T.append(f"  {v:6} window server, GPU ms a second: " + ("NOT RECORDED, so this view proves nothing" if None in W else ", ".join(f"{n} {w:.0f}" for n, w in zip(names, W)) + ("   WARNING: not the same for all arms, ask again" if max(W) - min(W) > WS_APART else "")))
    return "\n".join(T + ["  " + n for n in notes])


def no_effect(g, q):
    """Why an arm of this question can't do what it says in this game, or None. Known before a single frame is counted."""
    for n, lines, f in q["arms"]:
        for l in lines:
            if l.split()[1].encode() + b"\0" not in g.words: return f"arm {n}: this program has no switch {l.split()[1]}: the branch it lives on is not merged into the open game's program"
        if f and g.has.get(f) == 0: return f"arm {n}: none of the game's pipelines uses the shaders its copies replace. Are they named after the libraries this program really loads (its shader pack, its cache)?"
    return None


def missing(g, q):
    """Runs every arm for a moment and looks for the log line the question expects of it (--expect ARM=REGEX). The first arm that stays silent, or None."""
    for n, lines, f in q["arms"]:
        want = (q.get("expect") or {}).get(n)
        if want and not re.search(want, g.run([*lines, *([f"set SHADER_ALT {g.slots[f]}"] if f else []), "wait 90", "set SHADER_ALT 0"])): return f"arm {n}: the log has no line like {want!r} within 90 frames, so nothing shows that it acts"
    return None


def batch(qs):
    """The questions that go together: rides last and slow ones before them, they take longest; those without folders first, they need no compiling; then in the order they were asked, as long as their folders fit into the three sets."""
    qs = [q for q in qs if not set(q["views"]) & set(RIDES)] or qs
    qs = [q for q in qs if not q.get("slow")] or qs
    qs = [q for q in qs if not any(a[2] for a in q["arms"])] or qs
    out, folders = [], []
    for q in qs:
        f = list(dict.fromkeys(folders + [a[2] for a in q["arms"] if a[2]]))
        if len(out) == TOGETHER or out and len(f) > 3: break
        out.append(q); folders = f
    return out, folders


def serve(a):
    if (a.pack or a.cache) and not a.game: sys.exit("a game with its own pack or cache needs --game NAME, else it answers questions meant for the usual one")
    for x in (a.pack, a.cache):
        if x and not (Path(x).exists() or Path(x + "-fixed").exists()): sys.exit(f"{x} is not there")
    g = Game(a.tag, a.bin, a.pack, a.env, a.cache); opened = idle = time.time(); now = None
    try:
        g.ready(); g.run(["stick 0 0 1 0", "scene off", "wait 3"]); opened = idle = time.time(); print(f"open", flush=True)
        while True:
            Q = waiting(a.game); mem = B.vm_now()[0]
            if time.time() - opened > MAX_S or mem > MEM_PCT: print(f"closing: open for {time.time() - opened:.0f} s, memory {mem:.0f}%, {len(Q)} questions left"); break
            if not Q:
                if time.time() - idle > IDLE_S: print("closing: nothing to answer"); break
                if not g.alive(): raise Ended("the game ended")
                time.sleep(1); g.frames.read(); continue
            qs, folders = batch(Q); began = time.time(); res, notes = {q["name"]: {} for q in qs}, {q["name"]: [] for q in qs}
            checked = set()
            for q in list(qs):
                if why := no_effect(g, q): answer(q, False, f"{q['name']}: REFUSED, {why}", {"tag": a.tag}); qs.remove(q)
            folders = [f for f in folders if any(f == x[2] for q in qs for x in q["arms"])]
            for q in qs: q["tries"] += 1; put(ASK / q["name"] / "question.json", q)
            for v in [v for v in (*VIEWS, *RIDES) if any(v in q["views"] for q in qs)]:
                now = None
                if not any(v in q["views"] for q in qs): continue                              # its questions were refused meanwhile
                clock, at = (VIEWS.get(v) or RIDES[v])[:2]; ride = v in RIDES
                if ride: g.run(["scene timescale 1", "scene weather extrasunny", f"scene clock {clock} 0", f"scene go {at}", "wait 300"], timeout=120)
                else: g.run(["scene timescale 1", f"scene clock {clock} 0", "scene weather extrasunny", f"scene go {at}", "wait 300", "scene timescale 0", "wait 60"], timeout=120)
                slots = g.load(folders)
                for q in list(qs):
                    if q["name"] in checked: continue
                    now = q; checked.add(q["name"])
                    if why := no_effect(g, q) or missing(g, q): answer(q, False, f"{q['name']}: REFUSED, {why}", {"tag": a.tag}); qs.remove(q)
                now = None; folders = [f for f in folders if any(f == x[2] for q in qs for x in q["arms"])]
                if not any(v in q["views"] for q in qs): continue
                drawn = g.warm([slots[f] for f in folders], {slots[f]: l for q in qs for _, l, f in q["arms"] if f and l}, [l for q in qs for l in q["arms"][0][1]])
                if ride:                                                                    # a lap for nothing with every folder and one without: the street loads, its pipelines are made
                    for f in [*folders, None]: g.run([f"set SHADER_ALT {slots[f] if f else 0}", *lap(v), "scene join", "set SHADER_ALT 0", "wait 12"], timeout=300)
                for q in qs:
                    if v not in q["views"]: continue
                    now = q; mine = {n: slots[f] for n, _, f in q["arms"] if f}; void = [n for n, k in mine.items() if not drawn[k]]
                    if void: notes[q["name"]].append(f"{v}: SAYS NOTHING, the copies of {', '.join(void)} were not drawn here, or never got ready"); continue
                    res[q["name"]][v] = measure(g, q, v, slots); notes[q["name"]] += [f"{v}: {n}: {drawn[k] / 20:.0f} draws and dispatches a frame with copies" for n, k in mine.items()]
                    if q["pics"] and ride: ride_pics(g, q, v, slots)
                    elif q["pics"]:
                        for n, lines, f in q["arms"]: X.act(g.R, [*lines, f"set SHADER_ALT {slots[f] if f else 0}", "wait 12"], f"{q['name']}-{v}-{n}"); shutil.move(g.R / f"{q['name']}-{v}-{n}.png", ASK / q["name"] / f"{v}-{n}.png")
                    g.run([*q["arms"][0][1], "set SHADER_ALT 0", "wait 8"]); (ASK / q["name"] / "so-far.txt").write_text(tell(q, res[q["name"]], notes[q["name"]], time.time() - began) + "\n")
                for q in [q for q in qs if v == [x for x in (*VIEWS, *RIDES) if x in q["views"]][-1]]: answer(q, bool(res[q["name"]]), tell(q, res[q["name"]], notes[q["name"]], time.time() - began), {"views": res[q["name"]], "notes": notes[q["name"]], "tag": a.tag})
            idle = time.time(); now = None
    except (Ended, SystemExit) as e:
        print("ENDED:", e, flush=True); refused = "the script stops" in g.log()
        for q in waiting(a.game):
            if q["tries"] >= 2 or (now and q["name"] == now["name"] and refused): answer(q, False, f"{q['name']}: FAILED, {'the game refused a line of it' if refused else 'the game ended twice with it'}: {e}", {"tag": a.tag})
        g.close(); return 1
    g.close(); bad = health(g.R); print("HEALTH: " + ("; ".join(bad) if bad else "nothing found: no dead thread, no GPU fault, no frame over 1 s, clean end")); return 0


PIC_AT = (300, 520, 740)                               # frames after the start of a lap


def ride_pics(g, q, v, slots):
    """Three pictures of every arm while it drives. The arms are not at the same spot to the metre: for finding faults, not for comparing pixel by pixel."""
    for n, lines, f in q["arms"]:
        L = [*lines, f"set SHADER_ALT {slots[f] if f else 0}", *lap(v)]; was = 0
        for k in PIC_AT: L += [f"wait {k - was}", "dump"]; was = k
        t = g.run([*L, "wait 5", "scene join"], timeout=300); by = {}
        for path, frame, nz in re.findall(r"DUMPED (\S+?(\d+)_p[01]\.png) .*?nz=(\d+)/", t): by.setdefault(frame, []).append((int(nz), path))      # the game shows one of two images; the other is black
        for i, (_, two) in enumerate(sorted(by.items(), key=lambda x: int(x[0])), 1):
            if max(two)[0]: shutil.copyfile(max(two)[1], ASK / q["name"] / f"{v}-{n}-{i}.png")


def health(R):
    """After the end: what went wrong in the whole game, standing, driving and loading. An empty list: nothing."""
    try: meta, rows, bad = B.load(R.name)
    except (OSError, ValueError, KeyError) as e: return [f"the run can't be read: {e}"]
    log = X.log_text(R); bad = [b for b in bad if b not in ("untimed",) and "timed frames" not in b and "did not finish" not in b]
    head, *lines = (R / "frames.tsv").read_text(errors="replace").split("\n"); c = {k: i for i, k in enumerate(head.split("\t"))}; rows = [l.split("\t") for l in lines if l.count("\t") == len(c) - 1]
    if rows and "exec_fault" in c and float(rows[-1][c["exec_fault"]] or 0): bad.append(f"GPU faults: {rows[-1][c['exec_fault']]}")
    hung = [float(x[c["wall_ms"]] or 0) for x in rows if x[c["d"]].isdigit() and int(x[c["d"]]) >= B.D3]; hung = [x for x in hung if x > 1000]
    if hung: bad.append(f"{len(hung)} frames over 1 s, the longest {max(hung) / 1e3:.1f} s (loading a place can do that)")
    return bad + [a for a in B.alarms(log) if a.startswith("WARNING")]


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter); s = p.add_subparsers(dest="what", required=True)
    q = s.add_parser("ask"); q.add_argument("name"); q.add_argument("--why", required=True); q.add_argument("--by", required=True); q.add_argument("--arm", action="append", default=[]); q.add_argument("--views", default="duskG,dayF,duskE"); q.add_argument("--pics", action="store_true"); q.add_argument("--game", default="", help="only for a game served with the same --game: one with another pack, cache or program"); q.add_argument("--expect", action="append", default=[], metavar="ARM=REGEX", help="a log line this arm must produce within 90 frames, else the question is refused: a switch can be set and still do nothing"); q.add_argument("--rounds", type=int, default=0, help="with --laps: exactly so many laps an arm"); q.add_argument("--laps", action="store_true", help="every arm drives whole laps in turn: for differences of a ms and more and for switches that act slowly; shows fps and the slowest frames, 4 to 9 minutes a ride"); q.add_argument("--slow", action="store_true"); q.add_argument("--beside", default="", help="a command that runs while this question is measured, ended after it: what does it do to the answer?"); q.add_argument("--fine", type=float, default=.2)
    w = s.add_parser("wait"); w.add_argument("name"); s.add_parser("list")
    v = s.add_parser("serve"); v.add_argument("tag"); v.add_argument("--bin", default=str(HERE.parents[1] / "build/xnative_launcher")); v.add_argument("--pack"); v.add_argument("--cache", help="another shader cache than caches/xnative; with NAME the game uses NAME-fixed if that is there"); v.add_argument("--game", default="", help="answers only the questions asked with the same --game"); v.add_argument("--env", action="append", default=[])
    a = p.parse_args(); ASK.mkdir(parents=True, exist_ok=True)
    if a.what == "ask": return ask(a)
    if a.what == "serve": return serve(a)
    if a.what == "list":
        for q in waiting(): print(f"waits     {q['name'] + (' (game ' + q['game'] + ')' if q.get('game') else ''):24} {q['by']:16} since {time.strftime('%H:%M', time.localtime(q['at']))}  {q['why']}")
        for d in sorted((d for d in ASK.glob("*") if (d / "answer.json").exists()), key=lambda d: (d / "answer.json").stat().st_mtime)[-10:]: print(("answered  " if get(d / "answer.json")["ok"] else "NO ANSWER ") + d.name)
        return
    d = ASK / a.name
    if not (d / "question.json").exists(): sys.exit(f"nobody asked {a.name}")
    while not (d / "answer.json").exists(): time.sleep(1)
    print((d / "answer.txt").read_text(), end=""); return 0 if get(d / "answer.json")["ok"] else 1


if __name__ == "__main__": sys.exit(main())
