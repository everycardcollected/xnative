"""The guard lets a queue job have the memory it declared, and nothing else. Sizes are made up and nothing is ever killed: os.kill only notes."""
import os, subprocess, sys, tempfile, threading, time
from pathlib import Path
from unittest.mock import patch
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/bench'))
import xn_lock as L, xn_queue as Q


class Enough(BaseException): pass


def ended(d, pid, gb, pressure=1):
    """Would the guard end this process if it were that large?"""
    killed, looks = [], []
    def nap(_):
        looks.append(1)
        if len(looks) > 2: raise Enough
    with patch.object(L, 'footprint', lambda p: gb * 1e9 if p == pid else 0), patch.object(L, 'in_repo', lambda p: p == pid), \
         patch.object(L, 'pressure', lambda: pressure), patch.object(L.time, 'sleep', nap), patch.object(L.os, 'kill', lambda p, s: killed.append(p)):
        try: L.guard(d)
        except Enough: pass
    assert set(killed) <= {pid}
    return bool(killed)


with tempfile.TemporaryDirectory() as t:
    d = Path(t).resolve() / 'lock'; d.mkdir(); q = d.parent / 'queue'; os.chdir(d.parent)
    def start(name, **job):
        (q / name).mkdir(parents=True); Q.put(q / name / 'job.json', dict(dict(kind='gpu', cmd=['/bin/sleep', '60'], cwd=str(d), env=dict(os.environ), no_preflight=True), **job))
        return Q.launch(Q.Job(q / name))
    def inner(p):   # the program itself, not the shell that leads the session
        for _ in range(50):
            r = subprocess.run(['pgrep', '-P', str(p.pid)], capture_output=True, text=True).stdout.split()
            if r: return int(r[0])
            time.sleep(.05)
    ps = [start('plain'), start('ten', memory=12), start('odd', memory='x'), start('much', memory=40)]
    try:
        plain, ten, odd, much = map(inner, ps)
        assert ended(d, plain, 10) and not ended(d, plain, 7) and ended(d, odd, 10)
        assert not ended(d, ten, 10), 'declared 12, uses 10'
        assert ended(d, ten, 12.5), 'more than declared'
        assert ended(d, ten, 10, pressure=4), 'nothing declared counts under pressure'
        assert ended(d, much, 15) and not ended(d, much, 13.9), 'the cap'
        assert L.allowed(d, os.getpid()) == 0 and L.allowed(d / 'other', ten) == 0 and L.allowed(d, 999999999) == 0
    finally:
        for p in ps: os.killpg(p.pid, 9)

    Path('a.sh').write_text('echo played\n'); env = dict(os.environ, XN_QUEUE_DIR=str(q), XN_LOCK_DIR=str(d), XN_LOCK_USED_GB='40/50')
    def add(*a):
        with patch.dict(os.environ, env), patch.object(Q, 'ensure'), patch.object(Q, 'sign'), patch.object(sys, 'argv', ['xn_queue.py', 'add', *a, '--', 'bash', 'a.sh']):
            try: Q.main()
            except SystemExit as e: return e.code
    assert add('b', '--kind', 'build', '--memory', '10') and add('c', '--kind', 'gpu', '--memory', '20') and add('g', '--kind', 'gpu', '--memory', '10', '--game')
    assert not add('ok', '--kind', 'gpu', '--memory', '10'); j = Q.Job(q / 'ok')
    with patch.dict(os.environ, env):
        assert Q.choose([j])[0] == [] and 'declared' in Q.choose([j])[1]['ok']
        os.environ['XN_LOCK_USED_GB'] = '20/50'; assert Q.choose([j])[0] == [j]
print('Declared memory passed')
