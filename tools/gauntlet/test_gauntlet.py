"""python3 -B tools/gauntlet/test_gauntlet.py: the reader against made-up runs with known answers, and with planted faults."""
import json, re, sys, tempfile, unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import gauntlet as G

NAMES = [p["name"] for p in G.PLACES["places"]]


def fake(ms, drop=None, end=True, car="e27d53063d3cef2d 2005d6b3452e4 0 0", compiled=(5, 5)):
    """A run in which place k takes ms(k) for every picture. Menu pictures (few draws) lie in between and must not be counted."""
    R = Path(tempfile.mkdtemp()); rows, log, f3d = ["f\td\twall_ms\tpso_cnt"], [], 0
    def add(n, w, d=900):
        nonlocal f3d
        for _ in range(n):
            rows.append(f"{len(rows)}\t{d}\t{w}\t0"); f3d += d >= 50
    label = lambda t: log.append(f"[xnative] [CONTROL] f3d={f3d} line=1 label {t}")
    add(40, 16, 3); add(200, 20); label("warm.drive"); log.append(f"[CACHE hb] req=1 compiled={compiled[0]}"); add(10, 90); label("warm.drive-end")
    log.append(f"[xnative] [SCENE] f3d=9 native 4bf5050 -> {car}, repeats refused 0"); label("car-end")
    for k in NAMES:
        label(k + ".jump"); add(100, 70); add(5, 16, 3)
        if k == drop: continue
        label(k + ".drive"); add(int(1000 // 50), 50); add(int(8000 / ms(k)), ms(k)); label(k + ".drive-end")     # a slow first second, left out
    log.append(f"[CACHE hb] req=1 compiled={compiled[1]}")
    if end: label("done")
    (R / "frames.tsv").write_text("\n".join(rows) + "\n"); (R / "log.txt").write_text("\n".join(log) + "\n"); return R


class Reader(unittest.TestCase):
    def test_even(self):
        r = G.result(fake(lambda k: 25)); self.assertTrue(r["valid"], r["why_not"])
        self.assertAlmostEqual(r["typical"]["fps"], 40, 1); self.assertAlmostEqual(r["worst"]["fps"], 40, 1); self.assertEqual(r["typical"]["below30"], 0)

    def test_worst_and_typical_are_apart(self):
        hard = {p["name"] for p in G.PLACES["places"] if not p["weight"]}
        r = G.result(fake(lambda k: 50 if k in hard else 25))
        self.assertAlmostEqual(r["typical"]["fps"], 40, 1)
        # Three hard places count only here. Two also count in typical play.
        self.assertAlmostEqual(r["worst"]["fps"], 28)
        self.assertAlmostEqual(r["worst"]["below30"], 60)

    def test_route_two(self):
        old = json.loads((G.HERE / "places-1.json").read_text())
        self.assertEqual((old["version"], len(old["places"])), (1, 16))
        self.assertEqual((G.PLACES["version"], len(NAMES)), (2, 12))
        removed = {"coast-road", "morning-road", "downtown", "stand-night"}
        self.assertEqual(NAMES, [p["name"] for p in old["places"] if p["name"] not in removed])
        places = G.PLACES["places"]
        self.assertEqual([p["name"] for p in places if p["worst"] and p["weight"]], ["west-dusk", "stand-dusk"])
        for kind, count, weight in (("driving",4,.51),("on foot",3,.275),("standing",2,.215)):
            weights = [p["weight"] for p in places if p["kind"] == kind and p["weight"]]
            self.assertEqual(weights, [weight/count]*count)
        self.assertEqual(len({p["title"] for p in places}), 12)

    def test_weights(self):
        self.assertAlmostEqual(sum(p["weight"] for p in G.PLACES["places"]), 1, 2)
        one = max(G.PLACES["places"], key=lambda p: p["weight"]); r = G.result(fake(lambda k: 50 if k == one["name"] else 25))
        self.assertAlmostEqual(r["typical"]["fps"], 40 - 20 * one["weight"], 1)

    def test_jitter_is_not_slow(self):
        self.assertEqual(G.spans([20, 40] * 200), 0); self.assertEqual(round(G.spans([25] * 400 + [40] * 250)), 50)

    def test_faults(self):
        for R, say in ((fake(lambda k: 25, drop=NAMES[3]), "no result for " + NAMES[3]), (fake(lambda k: 25, end=False), "did not reach its end"),
                       (fake(lambda k: 25, car="0 0 0 0"), "no car"), (fake(lambda k: 25, compiled=(5, 900)), "895 shaders")):
            r = G.result(R); self.assertFalse(r["valid"]); self.assertIn(say, " ".join(r["why_not"])); self.assertIn("DOES NOT COUNT", G.text(r))

    def test_route(self):
        for f in ("route.txt", "compare.txt"):
            t = (G.HERE / f).read_text()
            for p in G.PLACES["places"]:
                self.assertEqual(len(re.findall(rf"^label {p['name']}\.drive$", t, re.M)), 1); self.assertIn(f"label {p['name']}.drive-end", t)
            self.assertTrue(t.rstrip().endswith("quit")); self.assertNotRegex(t, r"/Users|/Volumes|save_|1228|1229")


class FrameGeneration(unittest.TestCase):
    def setUp(self): import tempfile; from pathlib import Path; self.d = Path(tempfile.mkdtemp())

    def test_menu_copy(self):
        a, b = self.d / "a", self.d / "b"; a.write_text("# mine\nframe_generation = Redstone Lite\npeople = 100%\n"); before = a.read_bytes(); G.menu(a, b)
        self.assertEqual(b.read_text(), "# mine\npeople = 100%\nframe_generation = Off\n"); self.assertEqual(a.read_bytes(), before)
        G.menu(None, b); self.assertEqual(b.read_text(), "frame_generation = Off\n")

    def test_only_off_counts(self):
        import json
        with self.assertRaises(SystemExit): G.check(self.d)
        for v in ("on", "unknown", "off"):
            (self.d / "info.json").write_text(json.dumps({"picture": {"Frame generation": v}}))
            if v == "off": G.check(self.d)
            else:
                with self.assertRaises(SystemExit): G.check(self.d)

    def test_what_was_in_force(self):
        import details
        f = self.d / "g"; f.write_text("frame_generation = Redstone Lite\n"); say = lambda log, args, env: details.picture(log, args, env)["Frame generation"]
        self.assertEqual(say("", ["--no-frame-gen"], {"XNATIVE_GFX_FILE": str(f)}), "unknown"); self.assertEqual(say("[FG_PACING] pairs=100", ["--no-frame-gen"], {}), "on")
        f.write_text("frame_generation = Off\n"); self.assertEqual(say("", ["--no-frame-gen"], {"XNATIVE_GFX_FILE": str(f)}), "off"); self.assertEqual(say("", [], {"WINMAC_METALFX_FG": "0"}), "off"); self.assertEqual(say("", [], {}), "unknown")
        self.assertEqual(say("[FG_PACING] p2_gpu_ms_med=0.069 n=22026", ["--no-frame-gen"], {"XNATIVE_GFX_FILE": str(f)}), "off")   # a line about GPU time, written in every run

    def test_game_under_wine(self):
        import details, usage; from unittest import mock
        R = [("91", "1", "0:00", "wine"), ("92", "1", "0:00", "wine"), ("93", "1", "0:00", "wine")]; env = lambda t: {"WINMAC_DATA_DIR": f"Z:\\r\\{t}\\data"}
        D = {91: ("w", ["Z:\\a\\winmac.exe"], env("t-1")), 92: ("w", ["C:\\windows\\services.exe"], env("t-1")), 93: ("w", ["Z:\\a\\winmac.exe"], env("t-10"))}
        with mock.patch.object(details, "program", D.get): self.assertEqual(set(usage.ours(R, "xnative_run|winmac", "/r/t-1")), {"91"})

    def test_helpers_of_the_game(self):
        import details, usage; from unittest import mock
        W = lambda fold: ("w", ["x"], {"WINEPREFIX": fold}); mine = {"91": W("/p/a")}
        R = [("91", "90", "0:00", "wine"), ("90", "1", "0:00", "winmac"), ("92", "1", "0:00", "wineserver"), ("93", "1", "0:00", "wineserver"), ("94", "91", "0:00", "wine"), ("95", "1", "0:00", "bash"), ("96", "1", "0:00", "python3")]
        D = {90: W("/p/x"), 92: W("/p/a"), 93: W("/p/b"), 94: None, 95: W("/p/a"), 96: W("/p/a")}
        with mock.patch.object(details, "program", D.get): self.assertEqual(usage.helpers(R, "xnative_run|winmac", mine), {"90", "92", "94"})

    def test_memory_and_power_from_macos(self):
        import os, usage
        before = usage.memory(os.getpid()); keep = bytearray(os.urandom(1 << 20) * 200); self.assertGreater(usage.memory(os.getpid()) - before, 190 << 20); del keep
        self.assertEqual(usage.memory(99999999), 0); self.assertGreaterEqual(usage.swap(), 0)
        self.assertEqual(usage.energy('"SystemLoadAccumulatorCount"=8140,"SystemLoad"=23408,"AccumulatedSystemLoad"=599741118'), [599741118, 8140]); self.assertIsNone(usage.energy(""))


if __name__ == "__main__": unittest.main()
