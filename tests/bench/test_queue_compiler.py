"""A server that cannot reach the shader compiler starts no GPU job and ends; builds still start; the next server that can takes the jobs."""
import os, shutil, subprocess, sys, tempfile, time
from pathlib import Path
from unittest.mock import patch
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/bench'))
import xn_queue as Q

with tempfile.TemporaryDirectory() as t:
    t = Path(t).resolve(); q = t / 'queue'; q.mkdir(); probe = t / 'probe'
    env = dict(XN_QUEUE_DIR=str(q), XN_LOCK_DIR=str(t / 'lock'), XN_LOCK_USED_GB='10/50', XN_COMPILER_PROBE=str(probe), XN_COMPILER_PAUSE='0')
    def answer(rc): probe.write_text(f'#!/bin/sh\necho reason\nexit {rc}\n'); probe.chmod(0o755)
    def job(name, kind):
        (q / name).mkdir(); Q.put(q / name / 'job.json', dict(name=name, cmd=['/bin/echo', 'ran'], kind=kind, prio=0, minutes=1, each=8, after=[], by='', game=False, no_game=True, needs=None, end_stuck=False, yields=False, cwd=str(t), added=time.time(), env=dict(os.environ), say='', games=0, no_preflight=True))
    with patch.dict(os.environ, env):
        assert Q.compiler_works(q), 'no probe there: go on as before'
        answer(1); job('b', 'build'); launched = []
        with patch.object(Q, 'launch', lambda j: launched.append(j.name)):
            Q.tick(q); assert launched == ['b'], 'a build needs no compiler'
            job('g', 'gpu'); launched.clear()
            try: Q.tick(q); assert False, 'must give up'
            except Q.NoCompiler: pass
            assert launched == [] and 'reason' in (q / 'no_compiler').read_text() and not (q / 'g/result.json').exists()
            with patch.object(Q.os, 'fork', lambda: 0), patch.object(Q.os, 'setsid', lambda: None), patch.object(Q.os, 'getppid', lambda: 1):
                a = time.time(); Q.serve(q); assert time.time() - a < 5 and launched == [] and 'no shader compiler' in (q / 'server.log').read_text(), 'the server ends'
            answer(0); Q.tick(q); assert 'g' in launched and not (q / 'no_compiler').exists()
        text = t / 'text.py'; text.write_text('a = 1\n')
        with patch.object(Q, '__file__', str(text)):
            was = Q.code(); (q / 'g/start.json').unlink(missing_ok=True)
            for n in 'bg': Q.put(q / n / 'start.json', dict(pid=1, at=1)); Q.put(q / n / 'result.json', dict(ok=True, rc=0, at=1))
            assert not Q.renewed(q, was), 'nothing changed'
            text.write_text('a = = 2\n'); os.utime(text, (5, 5)); assert not Q.renewed(q, was), 'a broken text is not taken'
            text.write_text('a = 2\n'); os.utime(text, (6, 6)); assert Q.renewed(q, was)
            job('h', 'gpu'); Q.put(q / 'h/start.json', dict(pid=os.getpid(), at=time.time())); assert not Q.renewed(q, was), 'not while a job runs'

        # the next GPU job waits until the replay of the last one is gone, and then a moment more
        replay = t / 'drawtape'; shutil.copy('/bin/bash', replay); subprocess.run(['codesign', '-s', '-', '-f', str(replay)], capture_output=True)
        p = subprocess.Popen(['/bin/sh', '-c', f'{replay} -c "while :; do read -t 1 x </dev/zero; done"; true'], start_new_session=True); time.sleep(.5)
        try:
            Q.put(q / 'h/start.json', dict(pid=p.pid, at=time.time())); h = Q.Job(q / 'h'); Q.watch_family([h])
            assert list(Q.FAMILY.values()) == ['drawtape'], Q.FAMILY
            assert Q.replaying(h), 'such a job is never ended by a signal'
            Q.put(q / 'h/result.json', dict(ok=True, rc=0, at=1)); h = Q.Job(q / 'h')
            assert 'still ending' in Q.unsettled([h], 1000)
        finally: os.killpg(p.pid, 9); p.wait()
        time.sleep(.3)
        assert '5 seconds' in Q.unsettled([h], 3) and Q.FAMILY and Q.unsettled([h], 7) is None and not Q.FAMILY
        h.result['rc'] = 143; assert '30 seconds' in Q.unsettled([h], 7) and Q.unsettled([h], 32) is None
        job('n', 'gpu'); launched.clear()
        with patch.object(Q, 'launch', lambda j: launched.append(j.name)), patch.object(Q, 'unsettled', lambda *a: 'wait'):
            Q.tick(q); assert not launched
print('Queue without compiler passed')
