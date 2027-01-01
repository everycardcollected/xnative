#!/usr/bin/env python3
"""The sign's words, order and who owns a game, against a made-up queue. python3 -B tests/unit/test_xn_sign.py"""
import json, os, subprocess, sys, tempfile, time, unittest
from pathlib import Path
from unittest import mock
sys.dont_write_bytecode = True
T = tempfile.TemporaryDirectory(dir=Path(__file__).resolve().parent); R = Path(T.name)
os.environ.update(XN_SIGN_ROOT=str(R), XN_QUEUE_DIR=str(R / "queue"), XN_LOCK_DIR=str(R / "lock"), XN_QUEUE_BENCH=str(R / "runs/bench"))
HERE = Path(__file__).resolve().parents[2]; sys.path[:0] = [str(HERE / "tools/sign"), str(HERE / "tools/bench")]
import xn_sign as S
q = R / "queue"
for d in ("queue", "lock/waiting", "runs/bench", "runs/sign"): (R / d).mkdir(parents=True)


def job(n, start=None, result=None, **k):
    d = q / n; d.mkdir()
    j = dict(cmd=["true"], kind="gpu", prio=0, minutes=5, after=[], by="", game=False, cwd=str(R), added=time.time(), env={}); j.update(k)
    for f, v in (("job", j), ("start", start), ("result", result)):
        if v is not None: (d / f"{f}.json").write_text(json.dumps(v))
    if start: (d / "out.txt").write_text("")


class Sign(unittest.TestCase):
    def setUp(self): subprocess.run(["rm", "-rf", str(q)], check=True); q.mkdir(); (R / "runs/sign/words.txt").write_text("# c = no\nold = Old words\n@chairs = Beach chairs\n")
    def game(self, args, up, env=None):
        with mock.patch.object(S, "procargs", lambda p: (args.split(), env or {}) if p == 9 else ([], {})), mock.patch.object(S, "parents", lambda p: up): return S.game(q, 9)

    def test_words(self):
        w = S.words()
        self.assertEqual(S.say("a", {"say": "Given", "by": "chairs"}, w), "Given"); self.assertEqual(S.say("old", {"by": "chairs"}, w), "Old words")
        self.assertEqual(S.say("x", {"by": "chairs"}, w), "Beach chairs"); self.assertEqual(S.say("x-1", {}, w), "x-1 (no description)")

    def test_order(self):
        now = time.time(); job("done", {"pid": 1, "at": 1}, {"ok": True, "at": 2}); job("runs", {"pid": 999999, "at": now})
        job("low"); job("high", prio=5, after=["done"]); job("behind", prio=50, after=["low"]); job("held", hold="later")
        s = S.state(q); self.assertEqual([r["name"] for r in s["runs"]], ["runs"]); self.assertEqual([r["name"] for r in s["next"]], ["low", "high", "behind"]); self.assertIsNone(s["paused"])

    def test_part_and_count(self):
        for n in ("c-a", "c-b"): (R / "runs/bench" / n).mkdir(exist_ok=True)
        job("c", {"pid": 7, "at": time.time() - 60}, by="chairs", games=3, cmd=["x", "c-a", "c-b"])
        g = self.game(f"{R}/runs/play/version-34/build/xnative_run --temp {R}/runs/bench/c-b/t_drive", [9, 8, 7], {"XN_SAY": "softer textures"})
        self.assertEqual(g["title"], "Test: Beach chairs, softer textures (2 of 3)  ·  version 34"); self.assertEqual(g["short"], "Beach chairs 2/3")

    def test_own_game_is_never_a_test(self):
        job("c", {"pid": 7, "at": time.time() - 60})
        for t in ("runs/play/t_drive", "runs/play/slots/slot-3", "data/t_drive"):
            self.assertEqual(self.game(f"{R}/runs/play/version-34/build/xnative_run --save-dir {R}/runs/bench/x --temp {R}/{t}", [9, 7])["kind"], "own")
        self.assertEqual(self.game("/x/xnative_run --window", [9])["kind"], "own")

    def test_outside_the_queue(self):
        g = self.game(f"{R}/.worktrees/limits/build/xnative_run --temp {R}/runs/bench/look-1/t_drive", [9]); self.assertEqual(g["title"], "Test: look-1 (started outside the queue)  ·  trial build limits")

    def test_reads_a_real_process(self):
        p = subprocess.Popen([sys.executable, "-c", "import time;time.sleep(20)", "two words"], env={**os.environ, "XN_SAY": "part a"})
        try: time.sleep(.5); a, e = S.procargs(p.pid); self.assertEqual((a[-1], e.get("XN_SAY")), ("two words", "part a"))
        finally: p.kill(); p.wait()


unittest.main()
