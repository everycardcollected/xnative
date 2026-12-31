#!/usr/bin/env python3
"""Keeps the GPU for one job, also between its runs. Builds go on; only a timed run stops those.

  xn_hold.py <minutes> <start of the job's command line | until:/path> <word> [word ...]

A waiting GPU run whose folder or command contains one of the words goes first; all others stay in the queue.
The hold ends 5 s after the job ends (or when the file after "until:" exists), after <minutes>, or when this program is stopped (SIGTERM).
It takes a place in the GPU queue behind the words, so runs that already wait respect it too.
"""
import fcntl, json, os, signal, subprocess, sys, time
from pathlib import Path
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import xn_lock as L

NAME = "HELD-FOR-ONE-JOB"


def main():
    minutes, job, words = float(sys.argv[1]), sys.argv[2], sys.argv[3:]
    d = L.lock_dir(); order = d / "order.txt"
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    me = open(d / "hold", "a+")
    fcntl.flock(me, fcntl.LOCK_EX | fcntl.LOCK_NB)            # `xn_lock.py status` shows it
    before = order.read_text() if order.exists() else ""
    ticket = place = None
    try:
        order.write_text("\n".join([*words, NAME]) + "\n" + before)
        ticket, place = L.enlist(d, [NAME])
        end, seen, gone = time.time() + 60 * minutes, False, None
        print("hold on", time.strftime("%H:%M:%S"), flush=True)
        while time.time() < end:
            runs = any(l.strip().startswith(job) for l in subprocess.run(["ps", "-axo", "command="], capture_output=True, text=True).stdout.splitlines())
            seen |= runs
            gone = None if runs or not seen else gone or time.time()
            if job.startswith("until:"):
                if Path(job[6:]).exists(): break
                gone = None
            if gone and time.time() - gone > 5: break
            time.sleep(1)
    finally:
        now = order.read_text()
        for w in (*words, NAME): now = now.replace(w + "\n", "", 1)
        order.write_text(now)
        if place: place.unlink(missing_ok=True)
        print("hold off", time.strftime("%H:%M:%S"), flush=True)


if __name__ == "__main__":
    main()
