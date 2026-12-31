"""Run with python3. Recreate only the relevant wrapper lines in a private folder.
No historical job, queue server, game, GPU lock or job-supplied checker runs.
"""
from contextlib import redirect_stdout
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT/'tools/bench'))
import xn_preflight as pre
import xn_queue as queue

CASES = json.loads(Path(__file__).with_name('preflight_cases.json').read_text())   # commands of real jobs: failed, and fine ones once refused wrongly
jobs = {j['name']:j for j in CASES['failed']}
found = {}


def file(name, body='', executable=False):
    p = Path(name)
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(body)
    if executable:
        p.chmod(0o755)
    return p


def check(cmd, rc=0, match='', adding=False):
    with redirect_stdout(io.StringIO()) as output:
        result = pre.main((['--add'] if adding else []) + ['--', *cmd])
    lines = output.getvalue()
    assert result == rc and match in lines, (cmd, result, lines)
    if not match:
        assert not lines, (cmd, lines)
    if not rc:
        assert all(l.startswith('look at: ') for l in lines.splitlines())
    return lines


def replay(name, body, match, rc=1):
    # Map stored absolute names to our fixtures before any file access.
    cmd = [w.replace('/work/xnative/', '').replace('/private/tmp/', 'scratch/')
           for w in jobs[name]['cmd']]
    script = next(w for w in cmd if w.endswith(('.sh','.py')) and '=' not in w)
    file(script, body, cmd[0] == script)
    check(cmd, rc, match)
    found[name] = rc


def history():
    replay('lamp-gpu1', 'build/test_fsr4_lamp_gpu\n', 'missing or not executable')
    replay('redstone-comb2', '#!/bin/zsh\nruns/research/redstone/comb/peek\n', 'comb/peek')
    file('runs/research/faults/blackcar/tape/check2.sh')
    replay('soot-round3', 'D=runs/research/faults/blackcar/tape\n$D/check2.sh\n', 'not executable')
    file('runs/bench/scene_ok.sh', '#!/bin/bash\nruns/pack-free/check.sh "$1"\n', True)
    file('runs/pack-free/check.sh', '#!/bin/bash\nexit 0\n')
    replay('pf-warm-2', 'runs/bench/scene_ok.sh "$SCENE" || exit 2\n', 'not executable')
    for i in range(1,7):
        replay(f'rays-cut-18-{i}', 'echo ${=q}\n', 'substitution', 0)
    for suffix in 'hpx':
        replay('yard-20'+suffix, 'echo "$1"\n', 'numeric version', 0)
    Path('runs/bench/probe-1').mkdir()
    replay('probe-1', 'raise RuntimeError("never execute me")\n', 'exists', 0)
    with patch.object(pre.shutil, 'disk_usage', return_value=pre.shutil._ntuple_diskusage(0,0,40*1024**3)):
        replay('film-3', """free=$(df -g . | awk 'NR==2 {print $4}')
[ "$free" -ge 50 ] || { echo "only $free GB free"; exit 1; }
""", '40 GB free')
    file('trial/build/gpuc_build_id.h', 'first')
    file('runs/play/version-27/build/gpuc_build_id.h', 'second')
    replay('np-1h', '''TREE=trial
PROG=runs/play/version-27/build
cmp -s "$TREE/build/gpuc_build_id.h" "$PROG/gpuc_build_id.h" || { echo "other shader ids"; exit 2; }
''', 'other shader ids')
    file('runs/bench/scene_ok.sh', '#!/bin/bash\nexit 0\n', True)
    file('runs/winmac-gap/mega-strokes.txt', 'scene weather sunny\n')
    replay('mega-strokes-1', '''runs/bench/scene_ok.sh runs/winmac-gap/mega-strokes.txt || exit 2
[ "$last" = quit ] || { echo "does not end with quit"; exit 2; }
''', 'does not end with quit')
    assert len(found) == 17 and sum(found.values()) == 7
    for rc in (1,0):
        group = [jobs[n] for n, code in found.items() if code == rc]
        print(f'{len(group)} {"refusals" if rc else "warnings"} in reconstructed jobs')


def local():
    check(['bash','-c','touch forbidden'])
    check(['env','TREE=made/later','bash','-c','mkdir -p "$TREE"'])
    check(['bash','-c','if false; then\n ./missing\nfi'], 0, 'missing')
    check(['bash','-c','[ -x ./missing ] || { echo "not built"; exit 2; }'], 1, 'required -x')
    check(['bash','-c','echo ok && python3 missing.py'], 0, 'missing.py')
    check(['bash','-c','echo "not a script"'])
    check(['bash','-c','[ -e ./empty ] && echo ok'])
    check(['python3','-c','raise Exception("do not run")'])
    check(['bash','-c','if then'], 1, 'syntax')
    check(['python3','-c','break'], 1, 'outside loop')
    file('bad.py', 'def broken(:\n')
    check(['python3','-B','bad.py'], 1, 'bad.py')
    file('empty.sh', '#!/bin/bash\n# touch forbidden\n')
    check(['./empty.sh'], 1, 'not executable')
    check(['bash','empty.sh'])
    check(['env','PROG=empty.sh','bash','empty.sh'])
    check(['./absent'], 1, 'missing')
    check(['./absent'], 1, 'missing', adding=True)
    check(['env','TREE=','bash','empty.sh'])
    for k in ('TREE','CACHE','PROG','LIST'):
        check(['env', k+'=lost/item','bash','empty.sh'], 0, k+'=')
    with patch.dict(os.environ, LIST='lost/list'):
        check(['bash','empty.sh'], 0, 'LIST=')
    file('guard.sh', '''t=$2; [ -e "runs/bench/$t" ] && { echo "tag $t was used"; exit 2; }
''')
    check(['bash','guard.sh','68','probe-1'], 1, 'tag was used', adding=True)
    check(['bash','guard.sh','68','free'])
    file('multi.sh', '[ -e "runs/bench/$1" ] && {\n echo "tag $1 was used"\n exit 2\n}\n')
    check(['bash','multi.sh','probe-1'], 1, 'tag was used')
    check(['bash','empty.sh','probe-1'])
    file('ok.py', 'raise SystemExit(1)\n')
    check(['env','TREE=trial','PROG=trial/build','LIST=ok.py','CACHE=trial','python3','ok.py'])
    check(['bash','-c','[ -e missing ] && ./optional'], 0)
    file('trial/build/gpuc_build_id.h', 'second')
    check(['bash','runs/research/no-pack/fly.sh'])
    check(['bash','empty.sh','--scene',str(ROOT/'tests/bench/pair-example.txt')])
    file('good.txt', 'scene go 0 0 0 0 0\nscene roll\nscene join\nquit\n')
    check(['env','SCENE=good.txt','bash','empty.sh'])
    file('refused.txt','scene clock 33 0 0\nquit\n')
    check(['bash','empty.sh','--scene','refused.txt'], 0, 'would refuse')
    check(['bash','runs/bench/scene_ok.sh','refused.txt'], 1, 'would refuse')
    file('bad-control.txt','wait nonsense\nquit\n')
    check(['env','SCENE=bad-control.txt','bash','empty.sh'], 0, 'would refuse')
    check(['bash','runs/bench/scene_ok.sh','bad-control.txt'], 1, 'would refuse')
    file('switch.txt','set BAR_MAP 3\nquit\n')
    check(['env','SCENE=switch.txt','bash','empty.sh'], 0, 'BAR_MAP')
    file('danger.sh','#!/bin/bash\ntouch forbidden\n', True)
    check(['env','BASH_ENV=./danger.sh','SCENE_CHECK=./danger.sh','bash','empty.sh'])
    assert not Path('forbidden').exists()


def false_alarms():
    root = Path.cwd()/'stand-ins'
    picture = root/'.worktrees/picture-check'
    picture.mkdir(parents=True)
    def inside(word):
        return word.replace('/work/xnative', str(root)).replace('/private/tmp/', str(root/'scratch')+'/')

    cases = CASES['fine']
    for job in cases:
        cmd = list(map(inside, job['cmd']))
        cwd = Path(inside(job['cwd']))
        script = next(w for w in cmd if w.endswith('.sh') and '=' not in w)
        assert Path(script).is_relative_to(root) and cwd.is_relative_to(root)
        body = ['#!/bin/bash']
        if 'TREE=.worktrees/picture-check' in cmd:
            # The historical flight made its own tag. During the original
            # preflight that tag was free, so create it only for the repeat.
            body += [f'W="{root}"; cd "$W" || exit 1; t=$2',
                     '[ -e runs/bench/$t ] && { echo "tag $t was used"; exit 2; }']
            tag = root/'runs/bench'/job['name']
            if job['name'] == 'picture-6':
                file(root/'long.txt', 'scene   slow5% mean\nlamps.0.w4.jump 30.8\n')
                file(root/'summary.py', 'pass')
                body += ['grep foo bar || P=runs/play/play-best-version68.sh',
                         'python3 summary.py > long.txt 2>&1']
        else:
            for i, line in enumerate(job['said'].splitlines()):
                command = inside(line.removeprefix('would fail: ').removesuffix(' is missing or not executable'))
                source = next(w for w in command.split() if w.endswith(('.py','.sh')))
                assert Path(source).is_relative_to(root)
                file(source, 'exit 0' if source.endswith('.sh') else 'raise RuntimeError("never run")')
                body += [f'cmd{i}="{command}"', f'$cmd{i}']
        file(script, '\n'.join(body)+'\n', True)
        before = Path.cwd()
        os.chdir(cwd)
        try:
            check(cmd)
            if 'TREE=.worktrees/picture-check' in cmd:
                tag.mkdir(parents=True)
                lines = check(cmd, 1, 'tag was used')
                assert len(lines.splitlines()) == 1, lines
        finally:
            os.chdir(before)
    print(f'{len(cases)} successful job stand-ins passed without findings')


def shell_cases():
    file('a script.py', 'pass')
    check(['bash', '-c', 'C="python3 -B"; $C "a script.py"'])
    check(['bash', '-c', 'C="python3 -B missing.py arg"; $C'], 1, 'missing.py is missing')
    check(['bash', '-c', 'C="python3 -B"; ${C} bad.py'], 1, 'bad.py')
    file('two words.sh', '#!/bin/bash\nexit 0\n', True)
    check(['bash', '-c', 'C="./two words.sh"; "$C"'])
    check(['bash', '-c', 'C=./missing; echo \'$C\''])
    check(['bash', '-c', """grep foo bar || P=runs/play/play-best-version74.sh
p=$(bash runs/bench/scene_ok.sh)
bash /dev/null
python3 /dev/null
echo "foo; s/^commit //p" | sed 's/^commit //'
"""])
    check(['bash', '-c', 'echo "foo; ./missing; bar"'])
    check(['bash', '-c', 'printf x > long.txt; echo ok', 'job', 'out.py'])
    check(['bash', '-c', 'python3 actual-missing.py'], 1, 'missing or unreadable')
    file('first/list')
    file('second/program')
    Path('last/cache').mkdir(parents=True)
    check(['env', 'TREE=trial', 'LIST=list', 'PROG=program', 'CACHE=cache',
           'bash', '-c', 'cd first; cd ../second; cd ../last'])
    check(['env', 'TREE=tools', 'bash', 'empty.sh'])
    check(['env', 'CACHE=cache', 'bash', '-c', 'cd first && cd ../last'])
    check(['env', 'LIST=list', 'bash', '-c', f'W="{Path.cwd()}/first"; echo "$W/$LIST"'])
    check(['bash', '-c', './optional || exit 0'], 0, 'optional')
    check(['env', 'TREE=missing', 'bash', 'empty.sh'], 0, 'TREE=missing')
    check(['env', 'TREE=missing', 'bash', '-c', 'echo "$TREE"'], 0, 'TREE=missing')


def integration():
    q = Path.cwd()/'queue'
    env = dict(os.environ, XN_QUEUE_DIR=str(q), XN_QUEUE_NO_DATA='1')
    cmd = ['bash', 'guard.sh', '68', 'probe-1']
    def add(name, *flags, command=cmd):
        with patch.object(sys, 'argv', ['xn_queue.py','add',name,'--kind','gpu',*flags,'--',*command]), redirect_stdout(io.StringIO()) as out:
            queue.main()
        return out.getvalue()
    with patch.dict(os.environ, env, clear=True), patch.object(queue,'ensure'), patch.object(queue,'sign'):
        try:
            add('refused')
            raise AssertionError('used tag queued')
        except SystemExit as e:
            assert 'not queued' in str(e)
        add('producer', command=['bash','empty.sh'])
        assert 'look at:' in add('later','--after','producer')
        assert 'look at:' in add('generated','--after','producer',command=['bash','after.sh'])
        file('after.sh', 'echo ready\n')
        job = queue.Job(q/'generated')
        assert queue.preflight(job.j['cmd'], job.j['cwd'], job.j['env']) == (False, '')
        queue.finish(job, 0)
        add('skip','--no-preflight')
        assert queue.Job(q/'skip').j['no_preflight']
        queue.finish(queue.Job(q/'producer'), 0)
        bad = queue.Job(q/'later')
        assert queue.launch(bad) is None
        bad = queue.Job(q/'later')
        assert not bad.start and 'NOT GOOD' in queue.told(bad) and 'tag was used' in queue.told(bad)
        assert [j.name for j in queue.choose(queue.jobs(q))[0]] == ['skip']
        with patch.object(queue.subprocess, 'Popen') as start, patch.object(queue.replays, 'note'):
            start.return_value.pid = 123
            queue.launch(queue.Job(q/'skip'))
            start.assert_called_once()
        for failure in (OSError(), subprocess.TimeoutExpired('check',10)):
            with patch.object(queue.subprocess, 'run', side_effect=failure):
                assert not queue.preflight(cmd, '.', env)[0]
        with patch.object(queue.subprocess,'run',return_value=subprocess.CompletedProcess([],1,'','traceback')):
            assert not queue.preflight(cmd, '.', env)[0]


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp, patch.dict(os.environ, {'PATH':'/opt/homebrew/bin:/usr/bin:/bin'}, clear=True):
        # Build a private copy, so this also works without an installed checker.
        dev = Path('/Applications/Xcode-27.1.0.app/Contents/Developer')
        checker = Path(tmp)/'scene_check'
        subprocess.run([dev/'Toolchains/XcodeDefault.xctoolchain/usr/bin/clang++',
                        '-isysroot', dev/'Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk',
                        '-x', 'c', ROOT/'tools/bench/scene_check.c', '-o', checker],
                       check=True, env=dict(os.environ, TMPDIR=tmp))
        pre.PARSERS = [(checker, '-')]
        os.chdir(tmp)
        try:
            history()
            local()
            false_alarms()
            shell_cases()
            integration()
        finally:
            os.chdir(ROOT)
    print('Preflight and queue checks passed')
