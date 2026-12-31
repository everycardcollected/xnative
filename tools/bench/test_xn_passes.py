#!/usr/bin/env python3
"""xn_passes.py on made-up runs whose answers are known."""
import contextlib, io, json, sys, tempfile
from pathlib import Path
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import xn_bench as b, xn_passes as x

HEAD = "f d wall_ms ugpu_ms enc bar gpu_wait_ms tex_conv_jobs pso_cnt exec_fault drops mtl_gb".split()
CS, PS, SKEW, near = f"{0xabc:016x}", f"{0xdef:016x}", 500.0, lambda a, b: abs(a - b) < 2e-3
SHADE, DRAW = f"compute {CS}", "render 1120x624 RGBA8/RGBA16F/D32F"


def fake(tag, frames=640, slow_every=20, extra=8.0, blind=()):
    """Blocks of 32 timed and 32 untimed frames; a timed one is 1 ms longer. A frame: nothing submitted for 2 ms, 1 ms of
    waiting, shade 6 ms, draw 10 ms (the last 2 ms of shade overlap it), 1 ms untimed at the buffer's end, present 3 ms on
    another queue, then nothing until the end. Every 20th frame shades `extra` ms longer. GPU counter = host - SKEW."""
    R = b.RUNS / tag; R.mkdir(parents=True)
    t, rows, out, log = 1000.0, [HEAD], ["F\t0\t0\t4000\t1000.0"], []
    P = lambda i, k, kind, s, e, *rest: out.append("\t".join(map(str, ["P", i, k, kind, f"{s - SKEW:.9f}", f"{e - SKEW:.9f}", *rest])))
    for f in range(1, frames + 1):
        on, more = (f - 1) // 32 % 2 == 0, extra if f % slow_every == 0 else 0.0
        at = lambda ms: t + ms / 1000
        shade, wall = 6 + more, 25 + more + on
        s, e = at(3), at(3 + shade + 8 + 1)
        if f in blind: out.append(f"S\tticket\t{f + 5000}\t{at(0.1):.9f}\t{at(0.2):.9f}")     # a command buffer nobody timed
        if on:
            P(f, 0, "compute", s, at(3 + shade), 0, 0, "/0", 4, 0, 64, 8, 8, 1, 1, 0, "0" * 16, "0" * 16, CS, "0" * 16, "00000007")
            P(f, 1, "render", at(1 + shade), at(11 + shade), 1120, 624, "70,115,/252", 900, 0, 0, 0, 0, 0, 12, 0, CS, PS, "0" * 16, "0" * 16, "00000008")
            out.append(f"T\t{f}\t{f}\t0\t{at(2):.9f}\t{s:.9f}\t{e:.9f}\t2\t0")
        out += [f"S\tticket\t{f}\t{s:.9f}\t{e:.9f}", f"S\tpresent\t0\t{e:.9f}\t{e + 0.003:.9f}"]
        # Blocked from 1 ms before the frame until 1.5 ms into it: 1.5 ms of the first gap, and 1 ms of the frame before.
        log.append(f"[GUEST_WAIT tid=7 n=1 all=0 ms_arg=9] res=0x0 obj=event blk_s={at(-1):.6f} end_s={at(1.5):.6f} ms=2.5 set_s=0 set_to_wake_ms=0 set_by=game+0x12")
        t += wall / 1000
        out.append(f"F\t{f}\t{f}\t4000\t{t:.9f}")
        rows.append([f, 4000, wall, 20, 50 + on, 9, more, 0, 0, 0, 0, 20])
    out.append("P\t9999\t0\tcomp")                                                       # the run ended in the middle of a line
    (R / "passes.tsv").write_text("\n".join(out))
    (R / "frames.tsv").write_text("\n".join("\t".join(map(str, r)) for r in rows) + "\n")
    (R / "log.txt").write_text("\n".join(["[CONTROL] f3d=0 line=1 label timed", *log, f"[CONTROL] f3d={frames} line=2 label done", "[EXIT_DRAIN]"]))
    (R / "meta.json").write_text(json.dumps({"stopped": None, "rc": 0, "timed": True, "passes": True, "commit": "x", "dirty": False, "samples": []}))


def expect(run, frames, want, table="share"):
    for n, ms in want.items():
        got = run.mean(frames, table, n)
        assert near(got, ms), f"{run.tag} {table} {n}: {got:.4f}, expected {ms}"


with tempfile.TemporaryDirectory() as d:
    b.ROOT, b.RUNS = Path(d), Path(d) / "runs/bench"
    fake("one"); fake("two", extra=3.0); fake("gap", blind={40 * 5, 70})
    r = x.Run("one")
    assert "pass times were on" in b.load("one")[2], "a traced run must not pass for a benchmark"
    assert len(r.frames) == 320 and len(r.slow) == 16 and r.clock_err < 0.6e-3, (len(r.frames), r.clock_err)
    # 16 of the 320 timed frames are slow ones, so the slowest 5% are exactly those.
    base = {DRAW: 9, "other queue: present": 3, x.NOTHING: 2 + 5, x.WAITING: 1, x.UNTIMED: 1}
    err = r.clock_err * 1000
    assert abs(r.mean(r.slow, "share", SHADE) - 13) <= err + 2e-3 and abs(r.mean(r.median, "share", SHADE) - 5) <= err + 2e-3
    for n, ms in base.items(): assert abs(r.mean(r.slow, "share", n) - ms) <= 2 * err + 2e-3, (n, r.mean(r.slow, "share", n), ms, err)
    for f in r.slow + r.median: assert near(sum(f["share"].values()) * 1000, f["row"]["wall_ms"]), "the shares must add up to the frame"
    expect(r, r.slow, {SHADE: 14, DRAW: 10}, "own")
    expect(r, r.slow, {"GUEST_WAIT tid=7 set_by=game+0x12": 1.5 + 1}, "wait")
    c = r.cost()
    assert near(c["wall_ms"][0], 1) and near(c["enc"][0], 1) and near(c["bar"][0], 0), c
    assert len(x.Run("gap").frames) == 320 - 2 and not {70} & {f["row"]["f"] for f in x.Run("gap").frames}, "a frame with untimed work was used"

    # WinMac: 5 s reports over 40 ms frames (125 a report); the shader is known by its container.
    W = Path(d) / "runs/winmac/w"; W.mkdir(parents=True)
    box = b"DXBC" + bytes(range(41)); name = "ab" * 8
    C = Path(d) / "refs/winmac-cache/shader-containers/ab"; C.mkdir(parents=True); (C / (name + "0" * 48 + ".bin")).write_bytes(box)
    (W / "run.txt").write_text("window_unix_ms=0..20000\n")
    (W / "frames.csv").write_text("frame,unix_ms,interval_ms\n" + "".join(f"{i},{i * 40},40\n" for i in range(1, 600)))
    rep = lambda ms: (f"winmac_metal: gpu times (5 s, 9 submits): compute\nwinmac_metal: render passes by size (5 s): 1120x624 9 passes 9 draws {ms} ms; 64x64 1 passes 1 draws 125 ms;\n"
                      f"winmac_metal:   by pipeline 0x10: {ms * 2}.0 ms in 3 encoders (1 with other pipelines too), 4 dispatches\n")
    (W / "winmac.log").write_text("\x1b[32mINFO\x1b[0m metal: compute pipeline made handle=0x10 shaders=[compute " + name + "] threads=[8, 8, 1]\n" +
                                  rep(9999) + rep(250) * 3 + rep(7777))
    with contextlib.redirect_stdout(io.StringIO()): w = x.winmac("w")
    assert near(w["render 1120x624"], 2) and near(w["render 64x64"], 1) and near(w[f"compute {x.gfx_hash(box)}"], 4), w

    for args, want in (["one"], "FRAME"), (["one", "two"], "median frames"), (["one", "winmac/w"], "render 1120x624"):
        text = io.StringIO(); sys.argv = ["xn_passes.py", *args]
        with contextlib.redirect_stdout(text): x.main()
        assert want in text.getvalue(), text.getvalue()
        if "-v" in sys.argv or args == ["one"]: shown = text.getvalue()
    two = [l for l in text.getvalue().split("\n") if l.endswith(DRAW[:15])]
    assert two and two[0].split()[1] == "2.00", two
print(shown); print("PASS")
