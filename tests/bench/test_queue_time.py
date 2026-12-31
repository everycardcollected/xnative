"""Exercise the add-time advice with private queue files and no server."""
from contextlib import redirect_stdout
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import time
from unittest.mock import patch

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT/'tools/bench'))
import xn_queue as queue


def test_history(q):
    cmd = ['env', 'SKIP=irrelevant.sh', 'python3', '-B', 'run.py', 'helper.sh']
    assert queue.first_script(cmd, str(q)) == str(q/'run.py')
    assert queue.first_script(['echo', 'ok'], str(q)) is None

    # Share the identical old records. Each job still has its own directory.
    records = {}
    def record(folder, name, value):
        data = json.dumps(value)
        if data in records:
            os.link(records[data], folder/name)
        else:
            (folder/name).write_text(data)
            records[data] = folder/name

    def job(i, script, minutes, ok=True):
        folder = q/str(5000-i)
        folder.mkdir()
        record(folder, 'job.json', dict(cmd=['python3', script, str(i) if i<30 else 'a'], cwd=str(q)))
        record(folder, 'result.json', dict(minutes=minutes, ok=ok))
        if i >= 4974:
            os.utime(folder, (2000000000+i, 2000000000+i))
        return folder

    job(4974, 'rare.sh', 9)
    for i in range(4974):
        job(i, 'other/run.py', 700)
    job(4975, 'run.py', 93)  # 21st successful run
    job(4976, str(q/'run.py'), 17.5)
    for i in range(4977,4996):
        job(i, './run.py', 4)
    job(4996, 'run.py', 100, False)
    job(4997, 'other/run.py', 70)
    job(4998, 'broken.sh', 3).joinpath('job.json').write_text('{')
    job(4999, 'run.py', 3).joinpath('result.json').unlink()

    def measure(args, minutes):
        start = time.perf_counter()
        with redirect_stdout(io.StringIO()) as out:
            queue.time_warning(q, args, minutes)
        elapsed = time.perf_counter() - start
        print(f'{Path(queue.first_script(args, str(q))).name} in 5000 folders took {elapsed:.3f} s')
        assert elapsed < .3, elapsed
        return out.getvalue()

    line = measure(cmd, 7)
    assert len(line.splitlines()) == 1 and '16 min' in line and '17.5 min' in line and '--minutes 8' in line, line
    assert not measure(cmd, 7.75)
    assert '9 min' in measure(['bash','rare.sh'], 3)
    assert not measure(['bash','new.sh'], 1)
    with patch.object(queue.time, 'monotonic', side_effect=[0, 1]):
        assert not measure(cmd, 1)

    # Add still accepts the chosen estimate and keeps it for list.
    with patch.dict(os.environ, XN_QUEUE_DIR=str(q)), patch.object(queue, 'ensure'), patch.object(queue, 'sign'), \
            patch.object(sys, 'argv', ['xn_queue.py','add','fresh','--kind','gpu','--no-preflight','--minutes','7','--', *cmd]), \
            redirect_stdout(io.StringIO()) as out:
        queue.main()
    assert '--minutes 8' in out.getvalue()
    assert queue.Job(q/'fresh').j['minutes'] == 7


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        os.chdir(tmp)
        try:
            test_history(Path.cwd())
        finally:
            os.chdir(ROOT)
    print('Queue history passed')
