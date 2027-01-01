#!/usr/bin/env python3
"""picture_check.py: did a new version damage the picture?
  picture_check.py judge TAG            reads the check game TAG (tools/picture/game.sh), replays the recorded lighting with the shaders that game really played; first line and exit code: CLEAN 0, DAMAGED 1 (or a change nobody accepted), NOT CHECKED 2 (a part of the check did not work)
  picture_check.py accept TAG "reason"  makes what TAG played the new reference (a change on purpose); noted in ACCEPTED.md. Short faults and early starts cannot be accepted, only repaired
What it judges, what it cannot see and how to read it: tools/picture/README.md. Results: runs/research/picture-check/TAG/VERDICT.md."""
import glob, hashlib, json, os, re, shutil, subprocess, sys, time
from pathlib import Path
HERE = Path(__file__).resolve().parent; REPO = HERE.parents[1]; ROOT = Path(subprocess.check_output(["git", "-C", str(HERE), "rev-parse", "--path-format=absolute", "--git-common-dir"], text=True).strip()).parent; REF = ROOT / "runs/picture-reference"
KEYS = {"c9cd1910": "d699b1ba2552b947", "21846425": "55d87af28220c51f", "7b29e959": "b9759034cf60373f", "d19cf140": "aadfa55da9f766d4"}   # recorded job: the game's shader
WIRES = 0.5     # share of the pictures in which wires must darken 200 pixels or more: version 82 had 0%, version 83 had 86% (check83-1), 99% at places with wires (wires-short-6)
FAIL = 12       # cells of the flash watch; the game reports from 6 on
NAMES = {"c9cd1910": "spread of the moving zone", "21846425": "final gather, first", "7b29e959": "final gather, second", "d19cf140": "time step of the light"}
FIRST = {"c9cd1910": "ae3f0313b35e35f1", "21846425": "aaf5bc13d6488c0a", "7b29e959": "84e617b3cbfefdba", "d19cf140": "597a75a8993a3864"}   # for the first reference
sha = lambda p: hashlib.sha256(Path(p).read_bytes()).hexdigest()[:16]


def played(tag):
    """{(shader, stage): {name of the library: hash of the file that plays for it}} of every pipeline the game made; a copy from the match folder stands in for the library it replaces.
    Kept in TAG/shaders.tsv; of the libraries themselves (1 GB) only those of the recorded light steps stay."""
    out = ROOT / "runs/research/picture-check" / tag; d = out / "libs"; T = out / "shaders.tsv"
    if not T.exists():
        m = re.search(r"\[SHADER_ALT\] set 1: \d+ copies in (\S+),", (ROOT / "runs/bench" / tag / "log.txt").read_text(errors="replace")); copies = {}
        for p in glob.glob(m[1] + "/*.metallib") if m else []: copies[os.path.basename(p)[:16]] = p
        rows = []
        for p in sorted(d.glob("*.metallib")):
            k = p.name.split(".")
            if len(k) != 4: continue
            if k[0] in copies and k[1] in KEYS.values(): shutil.copy(copies[k[0]], p)      # what the replay runs
            rows.append(f"{k[1]}\t{k[2]}\t{k[0]}\t{sha(copies[k[0]]) if k[0] in copies else k[0]}\n")
        T.write_text("".join(rows))
        for p in d.glob("*.metallib"):
            if p.name.split(".")[1] not in KEYS.values(): p.unlink()
    P = {}
    for l in T.read_text().splitlines(): g, s, name, f = l.split("\t"); P.setdefault((g, s), {})[name] = f
    return P


def sources(tag):
    """What decides which file plays: the translator's id and every file of the pack and of the folder with copies. Which variants of a shader a game makes differs from game to game; these do not."""
    out = ROOT / "runs/research/picture-check" / tag; f = out / "sources.json"
    if not f.exists():
        t = (ROOT / "runs/bench" / tag / "log.txt").read_text(errors="replace"); pack = re.search(r"\[SHADER_PACK\] dir=(\S+) loaded", t)[1]; copies = re.search(r"\[SHADER_ALT\] set 1: \d+ copies in (\S+),", t)[1]
        build = re.search(r"^program: (.+)$", (out / "program.txt").read_text(), re.M)[1]
        f.write_text(json.dumps({"translator": (Path(build) / "gpuc_build_id.h").read_text(), "pack": {p.name: sha(p) for p in sorted(Path(pack).glob("*.metallib"))}, "copies": {p.name: sha(p) for p in sorted(Path(copies).glob("*.metallib"))}}))
    return json.loads(f.read_text())


def replay(files, out):
    "{output: hash} of every tape, with the files given for the recorded jobs"
    exe = REPO / "build/picture_replay"; src = HERE / "replay.mm"
    if not exe.exists() or exe.stat().st_mtime < src.stat().st_mtime:
        exe.parent.mkdir(exist_ok=True); subprocess.run(["xcrun", "clang++", "-std=c++20", "-fobjc-arc", "-O2", "-framework", "Metal", "-framework", "Foundation", "-lz", str(src), "-o", str(exe)], check=True)
    H = {}; text = ""
    for t in sorted((REF / "tapes").iterdir()):
        r = subprocess.run([str(exe), str(t), str(out / "replay"), *[f"{k}={f}" for k, f in files.items()]], capture_output=True, text=True); text += f"== {t.name}\n{r.stdout}{r.stderr}"
        if r.returncode: raise RuntimeError(f"the replay of {t.name} failed: {r.stderr[-300:]}")
        for l in r.stdout.splitlines():
            if l.startswith("= "): _, k, h = l.split(); H[f"{t.name}.{k}"] = h
    (out / "replay.txt").write_text(text); return H


def reference(): f = REF / "reference.json"; return json.loads(f.read_text()) if f.exists() else None


def light(tag, out):
    "libraries for the recorded jobs, hashes of what they write; None and why if it is not clear which library plays"
    P = played(tag); names = {}; ref = reference(); was = ref["light_libraries"] if ref else FIRST
    for k, g in KEYS.items():
        v = P.get((g, "cs"), {})
        if was[k] in v: names[k] = was[k]; continue
        new = [n for n in v if not ref or n not in ref["shaders"].get(f"{g}.cs", {})]
        if len(new) != 1: return P, names, None, f"{NAMES[k]} ({g}) is not {was[k]} any more, and {len(new)} new libraries could be it"
        names[k] = new[0]
    return P, names, replay({k: str(out / "libs" / f"{n}.{KEYS[k]}.cs.metallib") for k, n in names.items()}, out), ""


def accept(tag, why):
    out = ROOT / "runs/research/picture-check" / tag; P, names, H, no = light(tag, out)
    if H is None: sys.exit(no)
    old = reference(); REF.mkdir(exist_ok=True)
    if old: shutil.copy(REF / "reference.json", REF / f"reference-before-{tag}.json")
    keep = dict(old["shaders"]) if old else {}; keep.update({f"{g}.{s}": v for (g, s), v in P.items()})
    (REF / "reference.json").write_text(json.dumps({"tag": tag, "why": why, "light_libraries": names, "sources": sources(tag), "shaders": keep, "light": H}, indent=0))
    with open(REF / "ACCEPTED.md", "a") as f: f.write(f"- {time.strftime('%Y-%m-%d %H:%M')} {tag}: {why} ({len(P)} shaders, {len(H)} light outputs)\n")
    print(f"{tag} is the reference now: {len(P)} shaders of this game, {len(keep)} in all, {len(H)} light outputs")


def pictures(out, hits, look):
    "a sheet (before, fault, after) of the real hits; films of anything else go. Says where the sheet is"
    import flash
    said = ""
    for d in ("flash", "dark"):
        F = {int(p.name.split("_")[1]): p for p in (out / d).glob("film_*.bin")}; H = [(int(re.search(r"f3d=(\d+)", l)[1]), int(re.search(r"(?: for| black for) (\d+):", l)[1])) for l in hits + look if l.startswith("[" + d.upper())]
        for p in (out / d).glob("film_*.bin"):
            f = int(p.name.split("_")[1])
            if not any(h - 3 <= f <= h + n + 2 for h, n in H): p.unlink()
        S = [(0, n, h, 0, 0, 320, 180) for h, n in H if h in F][:24]
        if S: flash.sheet(F, S, out / f"{d}.png"); said += f" {out}/{d}.png"
    return said


def judge(tag):
    out = ROOT / "runs/research/picture-check" / tag; L = (out / "lines.txt").read_text(errors="replace").splitlines(); bad, blind, good, note = [], [], [], []
    # 1 short faults
    tail = [l for l in L if " pictures judged" in l and "FLASH" in l]; m = re.search(r"\[DARK\] (\d+) pictures judged, (\d+) left out, (\d+) hits; FLASH (\d+) hits, (.*)", tail[-1]) if tail else None
    if not m or m[5] != "on" or int(m[1]) < 3000: blind.append(f"short faults: the watch did not see enough pictures ({m[0] if m else 'no line in the log'})")
    else:
        A = [(int(re.search(r"f3d=(\d+)", l)[1]), re.search(r"label (\S+)", l)[1]) for l in L if "[CONTROL] f3d=" in l and " label " in l]; num = lambda l: int(re.search(r"f3d=(\d+)", l)[1])
        at = lambda f: next((n for a, n in reversed(A) if a <= f), "start"); F = [(l, at(num(l)), int(re.search(r": (\d+) of", l)[1])) for l in L if l.startswith("[FLASH] f3d")]
        shown = [l for l, n, c in F if ".w4." in n]; counts = lambda n, c: c >= FAIL and n.endswith(".drive")   # after a jump the game still loads and takes its traffic away and back
        look = [f"{l} ({n})" for l, n, c in F if ".w4." not in n and not counts(n, c) and n != "start"]; hits = [f"{l} ({n})" for l, n, c in F if ".w4." not in n and counts(n, c)]
        dark = [l for l in L if l.startswith("[DARK] f3d") and ".w4." not in at(num(l))]; note += [f"to look at, small or while the game still loads after a jump: {len(look)}"] + ["  " + l for l in look[:12]]
        if not shown: blind.append("short faults: single wrong pictures were shown on purpose (WAIT_CHECK 4) and the watch saw none of them")
        sheets = pictures(out, hits + dark, look)
        (bad if hits or dark else good).append(f"short faults: {len(hits)} of any kind, {len(dark)} dark, in {int(m[1])} pictures ({m[2]} left out)" + (f"; before, fault, after:{sheets}" if hits or dark else "") + f"; of the wrong pictures shown on purpose it saw {len(shown)}")
        bad.extend("  " + l for l in (hits + dark)[:20])
    # 2 passes that start too early
    W = [l for l in L if l.startswith("[WAIT_CHECK]")]; real = [l for l in W if "STARTED TOO EARLY" in l or "SOMETHING BEHIND" in l or "A DRAW WAS LEFT OUT" in l]; plant = sum("planted fault, noticed" in l for l in W)
    if not plant: blind.append(f"steps that start too early: the planted fault was not noticed")
    (bad if real else good).append(f"steps that start too early: {len(real)}; planted faults noticed: {plant}"); bad.extend("  " + l for l in real[:20])
    other = [l for l in W if "not to be judged, versions changed" in l]   # another pipeline for the same draw: no missing wait. With READY_AT_FRAME 1 there should be none
    if other: note += [f"steps not to be judged because a version of a pipeline changed between the step and its repeat: {len(other)}"] + ["  " + l for l in other[:5]]
    note += [l for l in W if " SUM" in l][-1:]
    # 3 overhead wires: laid over the picture by a pass of ours, which may run and show nothing (versions 74 to 82)
    C = [re.search(r"COUNT f3d=\d+: wires visible in (\d+) of (\d+) pictures, (\d+) pixels each, (\d+) at most; counter wrong in (\d+)", l) for l in L if l.startswith("[WIRES] 3: COUNT")]
    if not C or not C[-1] or int(C[-1][2]) < 1000 or int(C[-1][5]): blind.append("overhead wires: counted in fewer than 1,000 pictures (WIRES_COUNT), or the counter missed pixels")
    else:
        seen, of, mean, most = map(int, C[-1].groups()[:4]); ok = seen >= WIRES * of
        (good if ok else bad).append(f"overhead wires: visible in {seen} of {of} pictures with wires near the road, {mean} pixels each, {most} at most" + ("" if ok else f"; {WIRES:.0%} of the pictures are needed"))
        K = [re.search(r"of an unknown kind (\d+)\)", l) for l in L if "drawn the OLD WAY" in l]; kind = int(K[-1][1]) if K and K[-1] else None
        if kind is None: blind.append("overhead wires: the game's last line about wires drawn the old way is missing")
        elif kind: bad.append(f"overhead wires: {kind} draws of wires our program does not know, drawn the game's way")
    # 4 shaders and lighting against the reference
    log = (ROOT / "runs/bench" / tag / "log.txt").read_text(errors="replace"); packless = not re.search(r"\[SHADER_PACK\] dir=\S+ loaded", log)
    if packless:   # every shader is another one on purpose: there is nothing to compare with
        note.append("without a shader pack: shaders and lighting are NOT compared with the reference, look at the pictures")
        c = re.findall(r"\[SHADER_ALT\] (set \d: \d+ copies in \S+)", log)
        if c: bad.append("ready-made copies played although no pack was asked for: " + "; ".join(c))
    # 5 a surface's bytes brought home without a wait, compared with the old way (HOME_ASYNC 2, game.sh)
    c = re.search(r"\[HOME_ASYNC\] queued .*?checked (\d+)", log); n = re.search(r"\[HOME_ASYNC\] queued (\d+) ranges", log); d = re.search(r"\[HOME_ASYNC\] compared (\d+) parts, differing (\d+), skipped (\d+)", log)
    if d and c:
        (bad if int(d[2]) else good).append(f"surface bytes brought home: {n[1] if n else '?'} without a wait; {c[1]} cases, {d[1]} parts compared with the old way, {d[2]} differing, {d[3]} skipped")
        if int(d[2]): bad.extend("  " + x for x in re.findall(r"\[HOME_ASYNC\] byte .*", log))
    elif n: (good if int(n[1]) else blind).append(f"surface bytes brought home without a wait: {n[1]} ranges, no comparison in this mode" + ("" if int(n[1]) else "; the case did not come up, so this game says nothing about it"))
    elif "[HOME_ASYNC]" in log: blind.append("surface bytes brought home: the game's last lines about them are missing")
    ref = reference(); P, _, H, no = ({}, {}, None, "") if packless else light(tag, out)
    if H is None and not packless: blind.append("lighting: " + no)
    if packless: pass
    elif ref:
        was, now = ref["sources"], sources(tag); named = {n: g for (g, _), v in P.items() for n in v}; ran = {g for g, _ in P}
        if was["translator"] != now["translator"]: bad.append("shaders: the translator is another one, so any of our own shaders may have changed; only the lighting below is compared")
        c = [(n.split(".")[0], "pack") for n in sorted(set(was["pack"]) | set(now["pack"])) if was["pack"].get(n) != now["pack"].get(n)]
        c += [(named.get(n[:16], "of library " + n[:16]), "copy") for n in sorted(set(was["copies"]) | set(now["copies"])) if was["copies"].get(n) != now["copies"].get(n)]
        (bad if c else good).append(f"shaders: {len(c)} files of the pack or the copies changed since the reference ({ref['tag']}), {sum(g in ran for g, _ in c)} of them ran here; {len(P)} shaders ran in all")
        bad.extend(f"  changed: {g} ({w})" + ("" if g in ran else ", did not run here") for g, w in c[:60])
        if H is not None:
            d = sorted(k for k in ref["light"] if H.get(k) != ref["light"][k]); (bad if d else good).append(f"lighting: {len(ref['light']) - len(d)} of {len(ref['light'])} recorded outputs the same, byte for byte")
            for k in KEYS:
                n = sum(f".{k}." in x for x in d)
                if n: bad.append(f"  other light: {NAMES[k]} ({KEYS[k]}), {n} outputs; {out}/replay.txt")
    else: blind.append("no reference yet: picture_check.py accept TAG \"reason\"")
    v = "DAMAGED" if bad else "NOT CHECKED" if blind else "CLEAN"
    t = "\n".join([v, "", f"Picture check {tag}. DAMAGED: something was found, or a change nobody accepted. NOT CHECKED: a part of the check did not work, so nothing is proven.", "", *["NOT CHECKED: " + x for x in blind], *["BAD: " + x if not x.startswith("  ") else x for x in bad], *["good: " + x for x in good], *note, "",
                   "A change on purpose: `picture_check.py accept " + tag + " \"reason\"`. What this cannot see: tools/picture/README.md"]) + "\n"
    (out / "VERDICT.md").write_text(t); print(t); return 1 if bad else 2 if blind else 0


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "judge": sys.exit(judge(sys.argv[2]))
    if len(sys.argv) == 4 and sys.argv[1] == "accept" and len(sys.argv[3]) > 5: accept(sys.argv[2], sys.argv[3]); sys.exit(0)
    sys.exit(__doc__)
