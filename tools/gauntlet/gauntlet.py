#!/usr/bin/env python3
"""The gauntlet: one short, always equal drive through easy, normal and hard places of the game, with two results: typical play and worst case.

  gauntlet.py run NAME --save FOLDER [--launcher PATH] [--cache FOLDER] [--set K=V ...]   play it (about 7 minutes) and print the result
  gauntlet.py report NAME_OR_FOLDER ...                                                   print the result of finished runs again
  gauntlet.py compare A[,A2..] B[,B2..]                                                   B against A, and which differences are too small to count

Needs a built xnative, your own copy of the game and any save of your own from free play (README.md). Python's standard library only.
Results go to runs/gauntlet/results/NAME: result.txt to share, result.json with all numbers. info.json: machine, build, every flag and setting. None holds names, folders or anything of the save."""
import argparse, bisect, csv, json, os, re, shutil, statistics as st, subprocess, sys, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
PLACES = json.loads((HERE / "places.json").read_text())
NOISE = json.loads((HERE / "noise.json").read_text()) if (HERE / "noise.json").exists() else None   # from pairs of equal runs, see README.md
SLOW, SPAN = 1000 / 30, 500     # a half second counts as below 30 FPS when its pictures took longer than 33.3 ms on average


def spans(w):
    """Share of the time, in percent, whose half seconds ran below 30 FPS. Single uneven pictures do not count: the game's calls jitter, the shown pictures hardly."""
    slow = total = t = n = 0
    for x in w:
        t += x; n += 1
        if t >= SPAN:
            total += t; slow += t * (t / n > SLOW); t = n = 0
    return 100 * slow / total if total else 0.0


def numbers(w):
    w = list(w); worst = sorted(w)[-max(1, len(w) // 100):]
    return {"ms": st.fmean(w), "fps": 1000 / st.fmean(w), "below30": spans(w), "low1": 1000 / st.fmean(worst), "longest_ms": max(w), "pictures": len(w)}


def together(rows):
    """Several places as one, each with its weight: the mean picture time by share of TIME, so that a slow place counts for its seconds, not its pictures."""
    k = sum(q for q, _ in rows); m = lambda f: sum(q * f(n) for q, n in rows) / k
    fps = m(lambda n: n["fps"])
    return {"fps": fps, "ms": 1000 / fps, "below30": m(lambda n: n["below30"]), "low1": min(n["low1"] for _, n in rows)}


def frames(R, route=PLACES):
    """A finished run: the picture times of every place from its first moment, pipelines made there, and why the run does not count. Knows xnative's files and WinMac's."""
    if (R / "scene.log").exists(): return frames_timed(R, route)
    log = (R / "log.txt").read_text(errors="replace")
    at = {n: int(f) for f, n in re.findall(r"\[CONTROL\] f3d=(\d+) line=\d+ label (\S+)", log)}
    W, made = [], []
    with open(R / "frames.tsv", errors="replace") as f:
        for r in csv.DictReader(f, delimiter="\t"):
            try: d, w, p = int(r["d"] or 0), float(r["wall_ms"] or 0), int(float(r.get("pso_cnt") or 0))
            except (ValueError, TypeError): continue
            if d >= 50: W.append(w); made.append(p)          # a picture of the game world; menus draw less
    places, new = {}, 0
    for p in route["places"]:
        a, b = at.get(p["name"] + ".drive"), at.get(p["name"] + ".drive-end")
        if a is not None and b is not None and b <= len(W): places[p["name"]] = W[a:b]; new += sum(made[a:b])
    bad = [] if "done" in at else ["the run did not reach its end"]
    if "GUEST_THREAD_DIED" in log: bad.append("the game crashed")
    if "label car-end" in log and not re.search(r"native 4bf5050 -> (?!0 0 )", log): bad.append("no car was found, so the drives had none")
    s = re.search(r"label warm\.drive(.*)label done", log, re.S)
    c = [int(x) for x in re.findall(r"\[CACHE hb\].*? compiled=(\d+)", s[1])] if s else []
    if c and c[-1] - c[0] > 100: bad.append(f"{c[-1] - c[0]} shaders were still being made; run it once more")
    return places, bad, new


def frames_timed(R, route=PLACES):
    """Also the way in for any other program: scene.log with lines 'label NAME unix_ms=N', frames.csv with the columns unix_ms (when the picture was done) and interval_ms."""
    log = (R / "scene.log").read_text(errors="replace"); at = {n: int(t) for n, t in re.findall(r"label (\S+) .*?unix_ms=(\d+)", log)}
    with open(R / "frames.csv", errors="replace") as f: F = [(int(r["unix_ms"]), float(r["interval_ms"]), int(r.get("gpu_errors") or 0)) for r in csv.DictReader(f)]
    places = {}
    for p in route["places"]:
        a, b = at.get(p["name"] + ".drive"), at.get(p["name"] + ".drive-end")
        if a and b: places[p["name"]] = [w for t, w, _ in F if a < t <= b]
    bad = [] if "done" in at else ["the run did not reach its end"]
    if any(e for *_, e in F): bad.append("the GPU reported errors")
    return places, bad, 0


def shown(R, route=PLACES, gaps=None):
    """What reached the screen, by place: every picture with the moment macOS showed it, also the made-up ones of frame generation. Knows xnative's shown.tsv, WinMac's log with WINMAC_PACE_32=1,
    and for other programs shown.csv with the columns shown_ns (clock of CAMetalDrawable.presentedTime) and made (0 or 1). {} when a run has none of them."""
    S = []
    if (R / "shown.tsv").exists():
        for r in csv.DictReader((R / "shown.tsv").read_text(errors="replace").splitlines(), delimiter="\t"):
            try: S.append((int(r["shown_ns"]), r["even"] == "101"))
            except (ValueError, TypeError): pass
    elif (R / "shown.csv").exists(): S = [(int(r["shown_ns"]), r["made"] == "1") for r in csv.DictReader((R / "shown.csv").read_text().splitlines())]
    elif (R / "winmac.log").exists():
        with (R / "winmac.log").open(errors="replace") as f: S = [(int(m[2]), m[1] != "0") for l in f if (m := re.search(r"pace32 display frame=\d+ fg=(\d) shown_ns=(\d+)", l))]
    at = {}
    if (R / "usage.jsonl").exists():
        for l in (R / "usage.jsonl").read_text().splitlines():
            if '"up"' in l and l.endswith("}"): d = json.loads(l); at.setdefault(d["label"], d["up"])
    S = sorted(x for x in S if x[0] > 0); T = [x[0] for x in S]; out = {}
    for p in route["places"]:
        a, b = at.get(p["name"] + ".drive"), at.get(p["name"] + ".drive-end")
        if a is None or b is None: continue
        q = S[bisect.bisect_left(T, (a + 1) * 1e9):bisect.bisect_left(T, (b - .3) * 1e9)]      # labels are up to 0.15 s late
        if len(q) < 50: continue
        g = [(y[0] - x[0]) / 1e6 for x, y in zip(q, q[1:])]
        if gaps is not None: gaps[p["name"]] = g
        out[p["name"]] = {"shown": 1000 / st.fmean(g), "made": 100 * sum(m for _, m in q) / len(q), "uneven": st.fmean(abs(y - x) for x, y in zip(g, g[1:])), "gap99": sorted(g)[int(.99 * len(g))]}
    return out


def read(R):
    """Numbers by place. The first second of each is left out: the camera starts to move and textures come in."""
    return scores(*frames(R))


def scores(F, bad, new, route=PLACES):
    places = {}
    for n, W in F.items():
        i, t = 0, 0
        while i < len(W) and t < 1000: t += W[i]; i += 1
        if len(W) - i > 50: places[n] = numbers(W[i:])
    missing = [p["name"] for p in route["places"] if p["name"] not in places]
    if missing: bad.append("no result for " + ", ".join(missing))
    return places, bad, new


def result(R):
    places, bad, new = read(R)
    typical = [(p["weight"], places[p["name"]]) for p in PLACES["places"] if p["weight"] and p["name"] in places]
    worst = [(1, places[p["name"]]) for p in PLACES["places"] if p["worst"] and p["name"] in places]
    info = json.loads((R / "info.json").read_text()) if (R / "info.json").exists() else {}
    res = {"gauntlet": PLACES["version"], "info": info, "valid": not bad, "why_not": bad, "pipelines_made": new,
           "typical": together(typical) if typical else None, "worst": together(worst) if worst else None, "places": places, "shown": shown(R)}
    (R / "result.json").write_text(json.dumps(res, indent=1))
    return res


def text(res):
    i = res["info"]; m = i.get("machine", {}); L = []
    L.append(f"The gauntlet, version {res['gauntlet']}" + ("" if res["valid"] else "   DOES NOT COUNT: " + "; ".join(res["why_not"])))
    if m: L.append(f"{m['Chip']}, {m['GPU cores']} GPU cores, {m['Memory']}, macOS {m['macOS']}" + (", ON BATTERY" if m["Power"] != "mains" else ""))
    if i.get("picture"): q = i["picture"]; L.append(f"version {i['version']}, {q['Drawn size']} drawn, {q['Shown size']} shown, {q['Upscaler']}, frame generation {q['Frame generation']} ({q.get('Kind of frame generation', 'unknown')}); all details in info.json")
    L += ["", f"{'':16}{'FPS':>6}{'time below 30 FPS':>20}{'slowest 1%':>13}"]
    row = lambda n, r, mark="": f"{n:16}{r['fps']:6.1f}{r['below30']:19.0f}%{r['low1']:9.1f} FPS{mark}"
    for k, n in (("typical", "TYPICAL PLAY"), ("worst", "WORST CASE")):
        if res[k]: L.append(row(n, res[k]))
    L.append("")
    for p in PLACES["places"]:
        if p["name"] in res["places"]:
            L.append(row(p["name"], res["places"][p["name"]], "   " + ("[typical + worst] " if p["weight"] and p["worst"] else "[worst] " if p["worst"] else "") + p["what"]))
    if res.get("shown"):
        L += ["", f"{'on the screen':16}{'shown FPS':>10}{'made up':>9}{'uneven by':>11}{'longest 1%':>12}"] + [f"{n:16}{q['shown']:10.1f}{q['made']:8.0f}%{q['uneven']:8.1f} ms{q['gap99']:9.1f} ms" for n, q in res["shown"].items()]
    L += ["", "Totals: the slowest 1% is that of the slowest place."]
    return "\n".join(L)


def find(name):
    for R in (Path(name), *(top / d / name for top in (ROOT, Path.cwd()) for d in ("runs/gauntlet/results", "runs/bench", "runs/winmac"))):
        if (R / "log.txt").exists() or (R / "scene.log").exists(): return R
    sys.exit(f"no run called {name}")


def compare(a, b):
    A, B = ([result(find(n)) for n in x.split(",")] for x in (a, b))
    for r in A + B:
        if not r["valid"]: print("careful, one run does not count:", "; ".join(r["why_not"]))
    if len({json.dumps(r["info"].get("machine", {}).get("Chip")) for r in A + B}) > 1: print("different Macs")
    print(f"{'':16}{'before':>8}{'after':>8}{'change':>9}   FPS")
    def line(n, get, noise):
        x, y = ([get(r) for r in S if get(r)] for S in (A, B))
        if not x or not y: return
        d = st.fmean(y) - st.fmean(x); limit = noise and 2 * noise * (1 / len(x) + 1 / len(y)) ** .5
        print(f"{n:16}{st.fmean(x):8.1f}{st.fmean(y):8.1f}{d:+9.2f}   " + ("" if limit is None else f"counts (limit {limit:.2f})" if abs(d) > limit else f"too small to count (limit {limit:.2f})"))
    N = NOISE or {}
    for k, n in (("typical", "TYPICAL PLAY"), ("worst", "WORST CASE")): line(n, lambda r: r[k] and r[k]["fps"], N.get(k))
    print()
    for p in PLACES["places"]: line(p["name"], lambda r: r["places"].get(p["name"], {}).get("fps"), N.get("place"))
    if not NOISE: print("\nNot known yet how much two equal runs differ (noise.json is missing).")


def menu(src, to, kind="Off"):
    """A copy of a menu file with frame generation off, or on with one kind; the menu's file counts more than the flag --no-frame-gen. src, or None for the menu's defaults, stays as it is."""
    L = [l for l in Path(src).read_text().splitlines() if not re.match(r"\s*frame_generation\s*=", l)] if src else []
    Path(to).write_text("\n".join(L + [f"frame_generation = {kind}"]) + "\n")


def check(R, want="off"):
    """What was really in force, from the run's own files; ends the program when frame generation was not as wanted, or nobody can say."""
    f = R / "info.json"; pic = json.loads(f.read_text()).get("picture", {}) if f.exists() else {}; fg = pic.get("Frame generation", "unknown"); S = shown(R); made = [p["made"] for p in S.values()]
    if fg != want: sys.exit(f"{R.name} DOES NOT COUNT: frame generation was {fg}, it has to be {want}" + ("" if f.exists() else " (no info.json)"))
    if want == "on" and not (made and max(made) > 10): sys.exit(f"{R.name} DOES NOT COUNT: " + ("hardly any made-up picture reached the screen" if made else "nobody wrote down which pictures reached the screen"))
    if want == "off" and made and max(made) > 0: sys.exit(f"{R.name} DOES NOT COUNT: made-up pictures reached the screen although frame generation was off")
    print(f"{R.name}: frame generation was {fg}" + (f" ({pic.get('Kind of frame generation')}), {st.fmean(made):.0f}% of the shown pictures were made up" if want == "on" else ""))


def run(a):
    if any(re.match(r"frame_gen=(?!off$)", s) for s in a.set): sys.exit("use --frame-generation for that")
    R = ROOT / "runs/gauntlet/results" / a.name
    if R.exists(): sys.exit(f"there is a result called {a.name} already; choose another name")
    launcher, save = Path(a.launcher).resolve(), Path(a.save).expanduser().resolve()
    if not launcher.exists(): sys.exit(f"not built yet: {launcher}")
    if not (save / "saves").is_dir(): sys.exit(f"{save} holds no folder 'saves'. Give the folder the game keeps its saves in (README.md)")
    R.mkdir(parents=True)
    own = any((save / "saves").glob("Player*"))                          # the drive the game plays on; else a snapshot with a folder per player
    shutil.copytree(save, R / ("drive" if own else "save"))              # a copy: the run never touches the player's own
    shutil.copy(HERE / "route.txt", R / "control.txt")
    env = {"XNATIVE_CONTROL": R / "control.txt", "XNATIVE_STOP_FILE": R / "stop", "XNATIVE_SKIP_INTRO": 1, "XNATIVE_GFX_FILE": R / "graphics.txt", "XNATIVE_SHOWN_TSV": R / "shown.tsv"}
    menu(a.graphics, R / "graphics.txt", a.frame_generation)
    keys = ",".join(f"{f}:A:60" for f in range(3000, 300000, 1500))      # past the title screen
    cmd = [launcher, "--run", "--profile", "bench", "--set", f"save_dir={'' if own else R / 'save'}"]
    if a.cache:   # a copy of the shader cache, made by the file system in seconds without using room; benchmarks never write into the player's
        for tail in ("", "-number", "-fixed"):
            src, to = Path(a.cache.rstrip("/") + tail), ROOT / "caches" / ("gauntlet-" + Path(a.cache).name + tail)
            if src.is_dir() and not to.exists(): subprocess.run(["cp", "-c", "-R", src, to], check=True)
        cmd += ["--set", f"cache_dir={ROOT / 'caches' / ('gauntlet-' + Path(a.cache).name)}"]
    for s in a.set + ([] if a.frame_generation == "Off" else ["frame_gen=on"]): cmd += ["--set", s]
    for k, v in env.items(): cmd += ["--env", f"{k}={v}"]
    cmd += ["--", "--window", "--temp", R / "drive", "--frames-tsv", R / "frames.tsv", "--keys", keys]
    cmd = [str(x) for x in cmd]
    clean = {k: v for k, v in os.environ.items() if not k.startswith("XNATIVE_")}
    print("Starting the game. Please leave the Mac alone for about 7 minutes; the game window has to stay visible.", flush=True)
    with open(R / "log.txt", "wb") as log:
        p = subprocess.Popen(cmd, env=clean, stdout=log, stderr=subprocess.STDOUT)
        usage = subprocess.Popen([sys.executable, "-B", str(HERE / "usage.py"), str(R / "usage.jsonl"), str(R / "log.txt")])
        awake = subprocess.Popen(["caffeinate", "-dis", "-w", str(p.pid)])
        began = time.time()
        while p.poll() is None:
            time.sleep(2)
            tail = (R / "log.txt").open("rb"); tail.seek(max(0, os.path.getsize(R / "log.txt") - 65536)); last = tail.read(); tail.close()
            if re.search(rb"\[CONTROL\] [^\n]*the script stops", last) or time.time() - began > 1500: (R / "stop").touch()   # the clean way out; never kill it
        awake.terminate(); (R / "usage.jsonl.stop").touch(); usage.wait()
    for d in ("save", "drive"): shutil.rmtree(R / d, ignore_errors=True)   # nothing of the save stays in the result
    show(R); check(R, "off" if a.frame_generation == "Off" else "on")


def show(R):
    t = text(result(R)); (R / "result.txt").write_text(t + "\n"); print(t)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter); s = p.add_subparsers(dest="do", required=True)
    r = s.add_parser("run"); r.add_argument("name"); r.add_argument("--save", required=True, help="folder with your saves; it is copied")
    r.add_argument("--launcher", default=str(ROOT / "build/xnative_launcher")); r.add_argument("--cache", help="your shader cache, so that nothing is compiled while timing")
    r.add_argument("--graphics", help="a file with choices of the graphics menu; without it the menu's defaults"); r.add_argument("--set", action="append", default=[], help="a launcher setting, such as render_scale=quality")
    r.add_argument("--frame-generation", default="Redstone Lite", metavar="KIND", help="the made-up picture between two real ones, as in the graphics menu (Redstone Lite, Redstone, ANR, Apple), or Off")
    m = s.add_parser("menu", help="a copy of a menu file with frame generation off, or on with a kind such as \"Redstone Lite\""); m.add_argument("src"); m.add_argument("to"); m.add_argument("kind", nargs="?", default="Off")
    k = s.add_parser("check", help="was frame generation really off in these runs?"); k.add_argument("runs", nargs="+"); k.add_argument("--on", action="store_true", help="was it really on?")
    q = s.add_parser("report"); q.add_argument("runs", nargs="+")
    c = s.add_parser("compare"); c.add_argument("a"); c.add_argument("b")
    a = p.parse_args()
    if a.do == "run": run(a)
    elif a.do == "menu": menu(a.src, a.to, a.kind)
    elif a.do == "check":
        for n in a.runs: check(find(n), "on" if a.on else "off")
    elif a.do == "report":
        for n in a.runs: show(find(n))
    else: compare(a.a, a.b)


if __name__ == "__main__": main()
