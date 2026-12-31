"""python3 tools/bench/test_xn_live.py: when an open game closes, what counts as done, and the hand-over of commands. No game."""
import sys, tempfile, threading, time
from pathlib import Path
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import xn_live as X

W = X.why_close
assert W(1000, 900, 990, False, True) is None                       # somebody works with it
assert "others wait" in W(1000, 900, 1000 - X.IDLE_S - 1, False, True)
assert W(1000, 900, 1000 - X.IDLE_S - 1, False, False) is None      # nobody waits: it may think longer
assert W(5000, 0, 5000, True, True) is None                         # never in the middle of a command
assert "minutes and others" in W(5000, 5000 - X.HOLD_S - 1, 4999, False, True)
assert W(5000, 5000 - X.ALONE_S - 1, 5000 - X.ALONE_S - 1, False, False)
assert W(5000, 5000 - X.MAX_S - 1, 4999, False, False) and not W(5000, 5000 - X.MAX_S - 1, 4999, True, False)

assert X.left_to_do("label ready\nlabel do-1\n", "x label ready\n")
assert not X.left_to_do("label ready\nlabel do-1\n", "x label ready\nx label do-1\n")
assert X.left_to_do("label do-1\n", "x label do-12\n")              # another label that only starts the same

with tempfile.TemporaryDirectory() as t:
    R = Path(t); (R / "control.txt").write_text("label ready\n"); (R / "log.txt").write_text("[CONTROL] f3d=1 line=1 label ready\n")
    lit = ["1"]
    def game():                                                       # a stand-in: runs each new line, reloads late, takes pictures
        done, late = 1, None
        while not (R / "meta.json").exists():
            for l in (R / "control.txt").read_text().splitlines()[done:]:
                done += 1
                with open(R / "log.txt", "a") as f:
                    f.write(f"[CONTROL] f3d=2 line={done} {l}\n")
                    if l.startswith("set SHADER_LIVE"): late = (time.time() + .5, l.split()[2])
                    if l == "dump":
                        assert not late, "picture before the shader was in"
                        for k in "01": (R / f"f_p{k}.png").write_text(k); f.write(f"DUMPED {R}/f_p{k}.png (tex=1 9x9 fmt=28 nz={5 if k == lit[0] else 0}/9 max=9)\n")
            if late and time.time() > late[0]:
                with open(R / "log.txt", "a") as f: f.write(f"[SHADER_LIVE] {late[1]} ready: 1\n")
                late = None
            time.sleep(.02)
    th = threading.Thread(target=game); th.start()
    try:
        X.act(R, ["set SHADER_LIVE 1"], "a", r"\[SHADER_LIVE\] 1 ready", timeout=5)
        assert (R / "a.png").read_text() == "1"
        lit[0] = "0"; X.act(R, [], "b", timeout=5); assert (R / "b.png").read_text() == "0"    # either image can be the one shown
        lit[0] = "none"
        try: X.act(R, [], "c", timeout=5); raise AssertionError("a black picture passed")
        except SystemExit as e: assert "black" in str(e)
        assert X.append(R, ["quit"]) and not X.append(R, ["label late"])
        try: X.act(R, ["wait 1"], None); raise AssertionError("a closing game took a command")
        except SystemExit as e: assert "closing" in str(e)
    finally: (R / "meta.json").write_text("{}"); th.join()
print("PASS xn_live")
