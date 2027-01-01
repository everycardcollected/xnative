#!/usr/bin/env python3
"""xn_bench.py against made-up runs: what counts, what does not, and which frames are measured."""
import subprocess, json, re, sys, tempfile, time
from pathlib import Path
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import xn_bench as b

HEAD = "f d wall_ms ugpu_ms tex_conv_jobs pso_cnt exec_fault drops mtl_gb skip_draws skip_legacy".split()
FAST = {k: 0 for k in "render_cpu_ms guest_cpu_ms gpu_wait_ms tex_conv_ms pso_ms gpu_cnt enc bar d".split()}
SAMPLE = {"ac": True, "speed": 100, "swapouts": 5, "f3d": 400, "others": 1.0}
assert b.background(' 4 99.9\n31 80.0\n 4 50.1\n') == 1.5 and b.background('4 900\n') == b.BACK_CORES      # helpers at background priority, with a limit


def fake(tag, ms=30.0, frames=1000, meta={}, sample={}, log="", end=900, pso=0, fault=0, skip=0, fsr="[FSR4] mode=lite 1120x624 -> 1920x1080"):
    R = b.RUNS / tag; R.mkdir()
    rows = [[i, 5, 1, 1, 0, 0, 0, 0, 9, 7, 7] for i in range(200)]                       # menus: not 3D frames
    # before "timed" (3D frame 100) every frame is 500 ms: none of them may be counted
    rows += [[200 + i, 4000, 500 if i < 100 else ms, 20, 1, pso, fault * (i > 500), 0, 20, skip * (i == 500), 0] for i in range(frames)]
    (R / "frames.tsv").write_text("\n".join("\t".join(map(str, r)) for r in [HEAD, *rows]) + "\n")
    (R / "log.txt").write_text((fsr + "\n") + "[xnative] [CONTROL] f3d=100 line=3 label timed\n" + log +
                               (f"[xnative] [CONTROL] f3d={end} line=5 label done\n" if end else "") + "[EXIT_DRAIN] ok\n")
    (R / "meta.json").write_text(json.dumps({"stopped": None, "rc": 0, "timed": True, "commit": "x", "dirty": False,
                                             "samples": [SAMPLE, SAMPLE | sample], **meta}))
    return b.load(tag)


TMP = b.ROOT / "runs/tmp"; TMP.mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(dir=TMP) as d:
    b.RUNS = Path(d)
    _, rows, bad = fake("good")
    assert not bad, bad
    assert len(rows) == 800 and b.numbers(rows)["wall_p99"] == 30, "wrong frames measured"
    parts = b.split([FAST | {"wall_ms": 30, "ugpu_ms": 28}] * 95 + [FAST | {"wall_ms": 60, "ugpu_ms": 40}] * 5)
    assert (parts["typical"]["gpu_idle"], parts["slow"]["gpu_idle"]) == (2, 20), parts
    for tag, kw, why in [("battery", {"sample": {"ac": False}}, "battery"), ("hot", {"sample": {"speed": 80}}, "throttled"),
                         ("swap", {"sample": {"swapouts": 9999}}, "swapping"),
                         ("background", {"log": "[xnative] [CACHE hb] req=9 compiled=4 failed=0\n[xnative] [CACHE hb] req=9 compiled=6 failed=0\n"}, "compiling (2"),
                         ("metalfx", {"fsr": "[FSR4] unavailable in this build, using MetalFX Temporal"}, "not upscaled"),
                         ("busy", {"sample": {"others": 9.0}}, "other programs used 5.0 cores"), ("skipped", {"skip": 3}, "3 draws left out"), ("fault", {"fault": 1}, "GPU faults"), ("unfinished", {"end": 0}, "did not finish"),
                         ("short", {"end": 200}, "only 100"), ("exit", {"meta": {"rc": 3}}, "exit code 3"),
                         ("died", {"log": "[GUEST_THREAD_DIED] slot=1\n"}, "crashed"), ("untimed", {"meta": {"timed": False}}, "untimed")]:
        got = "; ".join(fake(tag, **kw)[2])
        assert why in got, f"{tag}: expected '{why}', got '{got}'"
one = FAST | dict.fromkeys("ugpu_ms tex_conv_jobs pso_cnt drops mtl_gb".split(), 0) | {"wall_ms": 30}
frozen = b.numbers([one] * 9 + [one | {"wall_ms": 5300}])
assert (frozen["over_1s"], frozen["wall_max"]) == (1, 5300), frozen
got = subprocess.run([sys.executable, b.__file__, "run", "x", "--env", "XNATIVE_NO_GPU=1"], capture_output=True, text=True)
assert got.returncode and "refused" in got.stderr, got
with tempfile.NamedTemporaryFile() as f:                       # a script that can't go on ends the flight; other lines don't
    for line, want in ((b"[xnative] [CONTROL] f3d=1145 line=27 BAD LINE, the script stops: go 0 0 60 -85 0\n", True),
                       (b"[xnative] [CONTROL] line 9: the scene failed, the script stops\n", True),
                       (b"[xnative] [CONTROL] f3d=1145 line=26 dump\n", False), (b"[xnative] [CONTROL] f3d=480 NOT settled in time\n", False)):
        f.seek(0); f.truncate(); f.write(b"[TEXMEM] x\n" * 5000 + line + b"[TEXMEM] y\n" * 5000); f.flush()
        assert b.script_stopped(f.name) == want, line
# Memory: the same number as vm_stat's, the stop file at the limit and not below it, and what the flight swapped.
vm = dict(re.findall(r'^"?([^":]+)"?:\s+(\d+)', b.out("vm_stat"), re.M)); now = b.vm_now(); n = lambda k: int(vm[k])
held = n("Pages wired down") + n("Pages occupied by compressor") + n("Anonymous pages") - n("Pages purgeable")
assert abs(held * 16384 * 100 / b.MEMSIZE - now[0]) < 4 and abs(now[1] - n("Swapouts")) < 5000 and abs(now[2] - n("Swapins")) < 5000, (now, vm)
with tempfile.TemporaryDirectory() as t:
    for top, stops in ((b.MAC_MAX_PCT - 0.1, False), (b.MAC_MAX_PCT, True)):
        steps = iter([[70, 100, 5], [top, 6204, 5]]); last = [80, 6204, 5]
        m = b.Memory(Path(t) / f"stop{stops}", lambda: next(steps, last)); m.start(); time.sleep(4 * b.MEM_EVERY_S)
        got = m.result(); m.join(5)
        assert (m.stop.exists(), bool(m.why)) == (stops, stops) and got == {"peak_pct": round(top, 1), "swapped_out_mb": 100, "swapped_in_mb": 0}, (top, got, m.why)
# Untimed or with pass times on purpose is not a failure; anything else is, also beside it.
P, F, T = "pass times were on", "faults were planted on purpose: 2", "only 12 timed frames"
for bad, want in (([], False), (["untimed"], True), ([P], True), (["untimed", T, F], True), ([T], False), ([F], False), (["untimed", "GPU faults"], False),
                  ([P, "on battery"], False), ([P, "the CPU was throttled"], False)):
    assert b.asked_for(bad) == want, bad
# Only programs with a loader need a matching pack.
from types import SimpleNamespace as NS
with tempfile.TemporaryDirectory(dir=TMP) as t:
    root, was = Path(t).resolve(), b.ROOT; b.ROOT = root
    for p, name in (("r87_7_lanes", "pack.json"), ("r87_7_number", "pack.json"), ("r87_8_number", "pack_number.json")):
        d = root / "data/shader-packs" / p; d.mkdir(parents=True); (d / name).write_text(p)
    for n, text in (("old", b"x"), ("trial", b"x[RT_PLACES_ON]y"), ("new", b"x[RT_PLACES_ON]y pack_number.json"), ("own", b"shader_pack=none stages_only=")): (root / n).mkdir(); (root / n / "xnative_run").write_bytes(text)
    for prog, pack, cache, want in (("own", "", "xnative", ("none", "xnative")), ("old", "", "xnative", ("r87_7_lanes", "xnative")), ("old", "", "mine-fixed", ("r87_7_lanes", "mine-fixed")), ("old", "r87_7_number", "xnative", None), ("old", "r87_8_number", "xnative", None),
                                    ("trial", "r87_7_number", "bundle-fixed", ("r87_7_number", "bundle-fixed")), ("trial", "", "xnative", ("r87_7_lanes", "xnative")), ("trial", "r87_8_number", "xnative", None),
                                    ("new", "", "xnative", ("r87_8_number", "xnative-number")), ("new", "", "xnative-fixed", ("r87_8_number", "xnative-number")), ("new", "", "mine-fixed", ("r87_8_number", "mine-fixed")),
                                    ("new", "r87_7_lanes", "xnative-fixed", ("r87_7_lanes", "xnative-fixed"))):
        a = NS(bin=str(root / prog / "xnative_launcher"), pack=pack and str(root / "data/shader-packs" / pack), cache=str(root / "caches" / cache), env=[]); why = b.fit(a)
        assert (bool(why) if want is None else not why and (Path(a.pack).name, Path(a.cache).name) == want), (prog, pack, cache, why, a)
    b.ROOT = was
print("PASS")
