"""Tests of xn_ask.py without a game: python3 -B tools/bench/test_xn_ask.py"""
import random, sys, tempfile, unittest
from pathlib import Path
sys.dont_write_bytecode = True; sys.path.insert(0, str(Path(__file__).resolve().parent))
import hashlib, json, xn_ask as A, xn_copies as C


def steps(true, drift=0., noise=.15, blocks=24, seed=1, arms=2):
    """What a flight would give: the arm is `true` ms longer, the level rises by `drift` ms a step."""
    r = random.Random(seed); out = []; n = 0; q = {"name": "q", "arms": [["a", [], None]] + [[f"b{i}", [], None] for i in range(arms - 1)]}
    for b in range(0, blocks, A.BLOCK):
        for blk, k, _ in A.block_lines(q, "dayE", b, {})[1]:
            v = 36 + n * drift + (true if k else 0) + r.gauss(0, noise); out.append((blk, k, [v, v, v])); n += 1
    return out


class T(unittest.TestCase):
    def test_finds_a_difference_and_its_sign(self):
        d, r, n = A.difference(steps(-1.16), 1, 0, 1); self.assertAlmostEqual(d, -1.16, delta=.1); self.assertLess(r, .1); self.assertEqual(n, 24)
    def test_even_drift_falls_out(self):
        d, r, _ = A.difference(steps(0, drift=.1, noise=0), 1, 0, 1); self.assertAlmostEqual(d, 0, places=6)
    def test_equal_arms_are_rarely_called_different(self):
        wrong = sum(abs(d) > r for s in range(400) for d, r, _ in [A.difference(steps(0, drift=.02, seed=s), 1, 0, 1)]); self.assertLess(wrong / 400, .09); self.assertGreater(wrong, 2)   # 5% by design: none at all would mean the range is far too wide
    def test_blocks_with_a_spoiled_step_do_not_count(self):
        s = steps(-1); s[0] = (*s[0][:2], None); self.assertEqual(A.difference(s, 1, 0, 1)[2], 23); self.assertIsNone(A.difference([(b, k, None) for b, k, _ in s], 1, 0, 1))
    def test_spells_of_another_program_fall_out(self):
        r = random.Random(3); wrong = 0; N = 200
        for _ in range(N):
            out = []; level = 0; q = {"name": "q", "arms": [["a", [], None], ["b", [], None]]}
            for blk, k, _ in A.block_lines(q, "dayE", 0, {})[1] + [x for b in range(A.BLOCK, 24, A.BLOCK) for x in A.block_lines(q, "dayE", b, {})[1]]:
                if r.random() < .1: level = 2 - level                      # 2 ms up or down, for five seconds or so
                v = 36 + level + r.gauss(0, .3); out.append((blk, k, [v] * 3))
            d, w, _ = A.difference(out, 1, 0, 1); wrong += abs(d) > w
        self.assertLess(wrong / N, .12)
    def test_window_server(self):
        w = [(t, 90. if t == 5 else 5.) for t in range(10)]; self.assertEqual(A.window_server(w, [(7, 8)]), 5); self.assertAlmostEqual(A.window_server(w, [(3.5, 4.5)]), 47.5); self.assertIsNone(A.window_server(w, [(30, 31)]))
    def test_answer_warns_when_arms_met_different_spells(self):
        q = {"name": "q", "why": "?", "at": 0, "arms": [["a", [], None], ["b", [], None]]}; d = {c: (-1., .1, 24) for c in ("wall_ms", "ugpu_ms", "gpu_sum_ms")}
        r = lambda w: A.tell(q, {"dayE": {"base": [36, 35, 35], "arms": {"b": d}, "seconds": 60, "pipeline_steps": 0, "steps": 96, "window_server": w, "late": [0, 0]}}, [], 60)
        self.assertNotIn("WARNING", r([40, 43])); self.assertIn("WARNING", r([40, 50])); self.assertIn("NOT RECORDED", r([None, 4])); self.assertIn("SHORTER", r([40, 40]))
    def test_copies(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); (d / "libs").mkdir(); (d / "new").mkdir(); names = {}
            for t in ("one", "two"): h = hashlib.sha256(t.encode()).hexdigest()[:16]; names[t] = h; (d / "libs" / f"{h}.aaaa.cs.metallib").write_text(t)
            put = lambda h, t: (d / "new" / f"{h}.metallib").write_text(t); asked = []
            count = lambda p: asked.append(p.name) or {"one": 0, "two": 3, "safe": 0, "same": 3, "hangs": 1, "odd": None}[p.read_text()]
            run = lambda: C.check(d / "new", d / "libs", count, d / "kept.json")
            put(names["one"], "safe"); put(names["two"], "same"); self.assertEqual(run(), ([], 2)); n = len(asked); run(); self.assertEqual(len(asked), n)       # looked at once
            put(names["one"], "hangs"); self.assertEqual([b[0][:16] for b in run()[0]], [names["one"]])                                                      # the same name with other content is looked at again
            put(names["one"], "odd"); self.assertEqual(len(run()[0]), 1); put(names["one"], "safe"); put("0" * 16, "safe"); self.assertIn("no original", run()[0][0][1])
    def test_slow(self):
        q = {"name": "q", "slow": True, "arms": [["a", [], None], ["b", [], None]]}; L, N = A.block_lines(q, "dayE", 0, {}); self.assertEqual(L[:1], ["wait 60"]); self.assertEqual(len(N), 8); self.assertGreaterEqual(A.SLOW[3], 6)
    def test_arms(self):
        k = A.switches(); self.assertIn("WRITE_VIEW", k); self.assertIn("SHADER_ALT", k)
        self.assertEqual(A.parse_arm("new=set WRITE_VIEW 1", k), ("new", ["set WRITE_VIEW 1"], None))
        for bad in ("new=set NOBODY 1", "new=quit", "New=set WRITE_VIEW 1", "new=set WRITE_VIEW 1;quit", "new=@/tmp", "new=set SHADER_ALT 1", "new=set WRITE_VIEW 99"): self.assertIsInstance(A.parse_arm(bad, k), str, bad)
    def test_waits_only_after_a_change(self):
        q = {"name": "q", "arms": [["a", ["set X 0"], None], ["b", ["set X 1"], None]]}; L, N = A.block_lines(q, "dayE", 0, {}); arm = [k for _, k, _ in N]
        self.assertEqual(sum(l == f"wait {A.SKIP}" for l in L), 1 + sum(a != b for a, b in zip(arm, arm[1:]))); now = None; it = iter(arm)
        for l in L:
            if l.startswith("set X"): now = int(l[-1])
            if l.startswith("label") and not l.endswith(".end"): self.assertEqual(now, next(it))                     # every step runs with its own arm's line
        self.assertEqual(A.block_lines(q, "dayE", A.BLOCK, {})[1][0][1], 1)
    def test_ride(self):
        q = {"name": "q", "fine": .2, "arms": [["a", ["set X 0"], None], ["b", ["set X 1"], None]]}; sent = []
        class G:
            frames = type("F", (), {"rows": [(30., 30., 30., 0.)] * 9999, "read": lambda s: 9999, "when": lambda s, f: f / 30})()
            whos = lambda s: []
            def run(s, L, **k):
                sent.append(L); n = 0; out = []
                for l in L:
                    if l.startswith("wait"): n += int(l[5:])
                    if l.startswith("label"): out.append(f"[CONTROL] f3d={n} line=1 {l}\n")
                return "".join(out) + "set 1 to 0: 90 with copies, 10 late\n"
        m = A.measure_(G(), q, "rideDusk", {}); L = sent[0]; self.assertEqual(len(sent), 2)                                     # nothing differs and nothing scatters: two laps are enough
        self.assertLess(L.index("scene roll"), L.index("set X 0")); self.assertEqual(L[-1], "scene join"); self.assertEqual(sum(l.startswith("scene point") for l in L), 8)
        self.assertLessEqual(sum(int(l[5:]) for l in L if l.startswith("wait")), 760); self.assertNotEqual(sent[0][-0 or L.index("scene roll") + 1], sent[1][L.index("scene roll") + 1])     # inside one lap; the next lap begins with the other arm
        self.assertIn("20 of 200", A.tell({**q, "why": "?", "at": 0}, {"rideDusk": m}, [], 1))
    def test_rides_go_last(self):
        q = lambda n, v, f=None: {"name": n, "views": v, "arms": [["a", [], None], ["b", [], f]]}
        Q = [q("ride", ["rideDusk"]), q("folder", ["duskG"], "/f"), q("plain", ["duskG"])]; self.assertEqual([x["name"] for x in A.batch(Q)[0]], ["plain"]); self.assertEqual([x["name"] for x in A.batch(Q[:2])[0]], ["folder"]); self.assertEqual([x["name"] for x in A.batch(Q[:1])[0]], ["ride"]); self.assertEqual([x["name"] for x in A.batch([{**Q[2], "slow": True}, *Q[:2]])[0]], ["folder"])
    def test_arms_that_do_nothing(self):
        log = {"set RAY_OWN 64": "[RAYS] ours", "set RAY_OWN 0": "[RAYS] refused"}
        class G: words = b"xx\0RAY_OWN\0yy"; has = {"/none": 0, "/some": 3}; slots = {"/some": 1}; run = lambda s, L, **k: " ".join(log.get(l, "") for l in L)
        q = lambda *arms, **k: {"name": "q", "arms": list(arms), **k}; own, pack = ["ours", ["set RAY_OWN 64"], None], ["pack", ["set RAY_OWN 0"], None]
        self.assertIsNone(A.no_effect(G(), q(own, pack))); self.assertIn("no switch RAY_OW", A.no_effect(G(), q(own, ["b", ["set RAY_OW 1"], None]))); self.assertIn("no switch AY_OWN_2", A.no_effect(G(), q(["b", ["set AY_OWN_2 1"], None])))
        self.assertIn("arm x: none", A.no_effect(G(), q(own, ["x", [], "/none"]))); self.assertIsNone(A.no_effect(G(), q(own, ["x", [], "/some"]))); self.assertIsNone(A.no_effect(G(), q(own, ["x", [], "/not yet loaded"])))
        self.assertIsNone(A.missing(G(), q(own, pack))); self.assertIsNone(A.missing(G(), q(own, pack, expect={"ours": "RAYS. ours"}))); self.assertIn("arm pack", A.missing(G(), q(own, pack, expect={"ours": "ours", "pack": "RAYS. pack"})))
    def test_own_game(self):
        with tempfile.TemporaryDirectory() as d:
            old, A.ASK = A.ASK, Path(d)
            try:
                for n, g in (("one", {}), ("two", {"game": "probes"})): (Path(d) / n).mkdir(); A.put(Path(d) / n / "question.json", {"name": n, "at": 0, **g})
                names = lambda *g: sorted(q["name"] for q in A.waiting(*g)); self.assertEqual((names(), names(""), names("probes")), (["one", "two"], ["one"], ["two"]))
            finally: A.ASK = old
        self.assertRaises(SystemExit, A.serve, type("a", (), {"pack": None, "cache": "/x", "game": ""}))
    def test_several_folders(self):
        with tempfile.TemporaryDirectory(dir=A.ROOT / "runs") as d:
            d = Path(d)
            for f, n, t in (("a", "1" * 16, "x"), ("b", "1" * 16, "x"), ("b", "2" * 16, "y"), ("c", "1" * 16, "z")): (d / f).mkdir(exist_ok=True); (d / f / f"{n}.metallib").write_text(t)
            n, l, f = A.parse_arm(f"m=set X 1;@{d}/a;@{d}/b;set Y 0", {"X": (0, 1), "Y": (0, 1)}); self.assertEqual((l, len(f)), (["set X 1", "set Y 0"], 2)); self.assertIsNone(A.join(f, d / "ab")); self.assertEqual(len(list((d / "ab").iterdir())), 2)
            self.assertIn("different contents", A.join([d / "a", d / "c"], d / "ac")); self.assertEqual(A.parse_arm(f"m=@{d}/a", {})[2], str((d / "a").resolve()))
    def test_laps(self):
        q = {"name": "q", "laps": True, "why": "?", "at": 0, "arms": [["ours", ["set X 0"], None], ["match", ["set X 1"], None]]}; r = random.Random(4); order = []
        class F:
            rows = []; read = lambda s: len(s.rows); when = lambda s, f: f / 30
        class G:
            frames = F(); whos = lambda s: []; powf = "/none"
            def run(s, L, **k):
                x = int(next(l for l in L if l.startswith("set X"))[-1]); order.append(x); assert "scene roll" not in L and "scene play" in L; n = next(l for l in L if l.endswith(".end"))[6:-4]; a = len(F.rows)
                lap = r.gauss(0, .2); F.rows += [(m := 36 - 3 * x + lap + r.gauss(0, 1) + (20 if i % 15 == 0 else 0), m - 1, m, 0.) for i in range(800)]
                return f"[CONTROL] f3d={a} line=1 label {n}\n[CONTROL] f3d={len(F.rows)} line=1 label {n}.end\n"
        m = A.measure(G(), q, "rideDusk", {}); self.assertEqual(order[:4], [0, 1, 1, 0]); self.assertAlmostEqual(m["arms"]["match"]["ugpu_ms"][0], -3, delta=.6); self.assertGreater(m["level"]["match"]["fps"], m["level"]["ours"]["fps"]); self.assertGreater(m["level"]["ours"]["slow5_ms"], 50)
        t = A.tell(q, {"rideDusk": m}, [], 1); self.assertIn("match", t); self.assertIn("not recorded", t); self.assertLessEqual(len(m["each"]), 12)
    def test_ride_pics_and_health(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); (d / "q").mkdir(); (d / "a.png").write_text("dark"); sent = []
            for f in (100, 320, 540):
                (d / f"f{f}_p0.png").write_text(""); (d / f"f{f}_p1.png").write_text(str(f))
            class G:
                def run(s, L, **k): sent.append(L); return "\n".join(f"DUMPED {d}/f{f}_p{i}.png 1x1 nz={i * 9}/9" for f in (100, 320, 540) for i in (0, 1))
            old, A.ASK = A.ASK, d
            try: A.ride_pics(G(), {"name": "q", "arms": [["exact", ["set X 0"], None], ["match", ["set X 1"], "F"]]}, "rideDusk", {"F": 2})
            finally: A.ASK = old
            self.assertEqual([x.read_text() for x in sorted((d / "q").iterdir())], ["100", "320", "540"] * 2); self.assertIn("set SHADER_ALT 2", sent[1]); self.assertEqual((sent[0].count("dump"), sent[0][-1]), (3, "scene join"))
        self.assertIn("can't be read", A.health(Path("/none/none"))[0])
    def test_traffic(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "p"; h = {f"PMP0/DCS BW/{u} {w}": {"  10GB/s": 1.} for u in ("PACC", "MACC0", "MACC1") for w in ("RD", "WR")} | {"PMP0/DCS BW/AMCC RD+WR": {"  96GB/s": .5, " 112GB/s": .5}}
            p.write_text(json.dumps({"t": 5, **h}) + "\n" + json.dumps({"t": 50, "PMP0/DCS BW/AMCC RD+WR": {"  16GB/s": 1}}) + "\n{cut"); self.assertEqual(A.traffic(p, [(4, 6)]), [57.0, 96.0, 0]); self.assertIsNone(A.traffic(p, [(8, 9)])); self.assertIsNone(A.traffic("/none", []))
    def test_enough(self):
        self.assertTrue(A.enough(0, .19, 18, .2, 18)); self.assertFalse(A.enough(0, .19, 12, .2, 18)); self.assertTrue(A.enough(-1.3, .3, 12, .2, 18)); self.assertFalse(A.enough(-1.3, .3, 6, .2, 18)); self.assertFalse(A.enough(-.5, .3, 40, .2, 18))
    def test_every_arm_stands_twice_in_a_block(self):
        q = {"name": "q", "arms": [["a", [], None], ["b", [], "/f"], ["c", [], "/g"]]}; L, N = A.block_lines(q, "dayE", 0, {"/f": 2, "/g": 3})
        for b in range(A.BLOCK): self.assertEqual(sorted(k for x, k, _ in N if x == b), [0, 0, 1, 1, 2, 2])
        self.assertEqual({l for l in L if l.startswith("set")}, {"set SHADER_ALT 0", "set SHADER_ALT 2", "set SHADER_ALT 3"}); self.assertTrue(all(len(l) < 256 for l in L))
    def test_frames_in_pieces(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "f"; F = A.Frames(p); self.assertEqual(F.read(), 0); h = "f\td\twall_ms\tugpu_ms\tspan_ms\tgpu_sum_ms\tpso_ms\n"
            p.write_text(h + "1\t0\t9\t9\t9\t9\t0\n2\t900\t36.5\t35\t0\t3"); self.assertEqual(F.read(), 0)
            with open(p, "a") as f: f.write("4.5\t0\n3\t900\t30\t29\t0\t28\t2\n")
            self.assertEqual(F.read(), 2); self.assertEqual(F.rows[0], (36.5, 35., 34.5, 0.))
    def test_batch(self):
        q = lambda n, *f: {"name": n, "views": ["duskG"], "arms": [["a", [], None]] + [[f"b{i}", [], x] for i, x in enumerate(f)]}
        got, f = A.batch([q("1", "/a", "/b"), q("2", "/a"), q("3", "/a", "/c"), q("4", "/d")]); self.assertEqual([x["name"] for x in got], ["1", "2", "3"]); self.assertEqual(f, ["/a", "/b", "/c"]); self.assertEqual([x["name"] for x in A.batch([q("1", "/a"), q("2")])[0]], ["2"])


if __name__ == "__main__": unittest.main()
