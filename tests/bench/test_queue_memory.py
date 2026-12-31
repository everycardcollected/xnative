"""Run with python3. All folders and measurements are made up. No job starts."""
from contextlib import redirect_stdout
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1]/'tools/bench'))
import xn_queue as queue


def history(q, bench):
    def flight(name, body):
        folder = bench/name
        folder.mkdir()
        (folder/'frames.tsv').write_text(body)

    def job(order, script, flights, ok=True, minutes=5):
        d = q/str(100-order)  # Name order disagrees with modification time.
        d.mkdir()
        queue.put(d/'job.json', dict(cmd=['bash', script], cwd=os.getcwd(), kind='alone'))
        queue.put(d/'result.json', dict(ok=ok, minutes=minutes, flights=flights, bad=[], at=order))
        os.utime(d, (order, order))

    flight('blast-1', 'n\trss_gb\td\n1\t49\t2\n' + '2\t17\t3\n'*12000 +
           '3\t30.3\t4\n4\t29\t4\n5\tinf\t4\n6\tbad\t4\n7\t42')
    flight('small', 'rss_gb\tn\n23.5\t5\n')
    flight('old', 'n\trss_gb\n1\t42\n')
    flight('legacy', 'n\td\n2\t40\n')
    job(1, 'blast.sh', ['old'])
    job(2, './blast.sh', ['small', 'legacy'], minutes=15)
    job(3, 'blast.sh', ['missing', 'blast-1', 'tail'], ok=False, minutes=80)
    job(4, 'other/blast.sh', ['old'])
    job(5, 'short.sh', ['small'])

    def add(name, script, *options):
        argv = ['xn_queue.py', 'add', name, '--kind', 'alone', '--minutes', '5',
                '--no-preflight', *options, '--', 'bash', script]
        with patch.object(sys, 'argv', argv), patch.object(queue, 'ensure'), \
                patch.object(queue, 'sign'), redirect_stdout(io.StringIO()) as out:
            queue.main()
        return queue.Job(q/name), out.getvalue()

    with patch.object(os, 'scandir', wraps=os.scandir) as scan:
        heavy, text = add('heavy', 'blast.sh')
        scan.assert_called_once_with(q)
    assert round(heavy.j['grew'], 6) == 27.3 and heavy.j['minutes'] == 5
    assert text.count('30.3 GB') == 1 and 'instead of 23' in text and '15 min' in text and '80 min' not in text, text
    light, text = add('light', 'short.sh')
    assert 'grew' not in light.j and '20.5 GB' not in text and '23.5 GB' not in text
    custom, text = add('custom', 'short.sh', '--needs', '18')
    assert custom.j['grew'] == 20.5 and 'instead of 18' in text
    return heavy, light, custom


def waiting(q, heavy, light, custom):
    # Of 50 GB, 45.5 GB can be used. 25.5 GB is enough only for the smaller games.
    with patch.dict(os.environ, XN_LOCK_USED_GB='20/50'):
        assert queue.room() and not queue.room(None, 30.3)
        assert queue.choose([heavy, light])[0] == [light]
        with redirect_stdout(io.StringIO()) as out:
            queue.show(q)
        line = next(s for s in out.getvalue().splitlines() if 'heavy' in s)
        assert 'about 5 min' in line and '27.3 GB' in line and '25.5 GB free' in line, line
    with patch.dict(os.environ, XN_LOCK_USED_GB='26/50'):
        assert not queue.room(21, 18) and queue.room(18)
        assert not queue.choose([custom])[0]
    with patch.dict(os.environ, XN_LOCK_USED_GB='14/48'):
        assert queue.room(23, 100) and queue.choose([heavy])[0] == [heavy]
    with patch.dict(os.environ, XN_LOCK_USED_GB='14.1/48'):
        assert not queue.room(23, 100)
        heavy.j['grew'] = 100; queue.put(q/'heavy'/'job.json', heavy.j)   # more than this Mac can give: the cap
        with redirect_stdout(io.StringIO()) as out:
            queue.show(q)
        assert 'needs 29.7 GB, 29.6 GB free' in out.getvalue()


def launch(job):
    def sample(cmd, **kwargs):
        if cmd[0] == 'sysctl':
            assert 'vm.swapusage' in cmd
            text = 'total = 12288.00M  used = 9216.00M  free = 3072.00M (encrypted)'
        else:
            assert cmd[0] == 'ps'
            text = (' 8000000 /bin/xnative_run\n7000000 WinMac.exe\n6000000 xnative_launcher\n'
                    ' 1000000 /first/Worker App\n2000000 /second/Worker App\n'
                    '2500000 Editor\n500000 fourth\n1250000 third\ninvalid\n')
        return subprocess.CompletedProcess(cmd, 0, stdout=text)

    def start(*args, **kwargs):
        # The note must already be visible before the command begins.
        assert (job.d/'out.txt').read_text().endswith('\n')
        return type('Child', (), {'pid': 123})

    path = job.d/'out.txt'
    with patch.object(subprocess, 'Popen', side_effect=start) as popen, patch.object(queue.replays, 'note'), \
            patch.object(subprocess, 'run', side_effect=sample), patch.dict(os.environ, XN_LOCK_USED_GB='16/50'):
        queue.launch(job)
        line = path.read_text()
        assert line.count('\n') == 1 and '16.0 of 50.0 GB' in line and '9216.00M' in line
        assert line.index('Worker App 3.07 GB') < line.index('Editor') < line.index('third')
        assert all(s not in line for s in ['fourth', 'xnative', 'WinMac'])
        with patch.object(subprocess, 'run', side_effect=subprocess.TimeoutExpired('ps', 1)), \
                patch.object(queue, 'memory_gb', side_effect=OSError):
            queue.launch(job)
        assert 'unknown' in path.read_text().splitlines()[-1] and popen.call_count == 2
        job.j['kind'] = 'gpu'
        queue.launch(job)
        assert len(path.read_text().splitlines()) == 2


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(dir=HERE) as tmp:
        q, bench = Path(tmp)/'queue', Path(tmp)/'bench'
        q.mkdir()
        bench.mkdir()
        with patch.dict(os.environ, XN_QUEUE_DIR=str(q), XN_QUEUE_BENCH=str(bench)):
            jobs = history(q, bench)
            waiting(q, *jobs)
            launch(jobs[0])
    print('Queue memory tests passed')
