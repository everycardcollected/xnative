"""No replay starts from the queue without the ending that gives its memory back in steps, nor while the graphics driver holds much kernel memory. No GPU."""
import os, sys, tempfile, time
from pathlib import Path
from unittest.mock import patch
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/bench'))
import xn_queue as Q, xn_replays as R

OLD, NEW = b"\xcf\xfa\xed\xfe old", b"\xcf\xfa\xed\xfe " + R.GENTLE
assert (gb := R.kernel_gb()) is None or 0 < gb < 100
with tempfile.TemporaryDirectory() as t:
    repo = Path(t).resolve(); q = repo / 'runs/queue'; q.mkdir(parents=True); (repo / 'bin').mkdir(); (repo / 'deep').mkdir()
    (repo / 'bin/drawtape').write_bytes(NEW); (repo / 'bin/drawtape-old').write_bytes(OLD); (repo / 'deep/raytape').write_bytes(OLD)
    def script(name, text): (repo / name).write_text(text); return ['bash', name]
    def why(cmd, gb=.2, busy=False, making=False, **job):
        R._why.clear(); R._read[:] = 0., None; R._made[:] = 0., None
        with patch.object(R, 'kernel_gb', lambda: gb), patch.object(R, 'making', lambda: making): return R.why_not('j', dict(dict(kind='gpu', cmd=cmd, cwd=str(repo)), **job), q, repo, busy)
    plain = script('a.sh', f'cd {repo} || exit 1\nP=bin/drawtape; T=runs/drawtape/drawtape-3/tape\n"$P" $T 21 -runs 5\n')
    assert why(plain) is None and '7.4 GB' in why(plain, 7.4) and 'can\'t be read' in why(plain, None)
    assert why(plain, 7.4, busy=True) is None and why(plain, 7.4, kind='build') is None
    assert 'pipelines' in why(plain, making=True) and why(['bash', 'none.sh'], making=True) is None and R.making() in (True, False)
    (q / 'kernel_gb').write_text('8\n'); assert why(plain, 7.4) is None; (q / 'kernel_gb').unlink()
    (q / 'no_replays').write_text('ask first\n'); assert 'ask first' in why(plain) and why(['bash', 'none.sh']) is None; (q / 'no_replays').unlink()
    assert 'without the new ending' in why(['bin/drawtape-old', 'tape', '1'])
    assert 'drawtape-old' in why(script('b.sh', 'R=bin\nfor s in 1 2; do bash c.sh $s; done\n') if script('c.sh', '$R/x\nB=bin/drawtape-old\n$B tape $1\n') else 0)
    assert 'deep/raytape' in why(script('deep/run.sh', 'here=$(cd "$(dirname "$0")" && pwd)\ncd "$here"\n./raytape tape 1\n'))
    assert 'drawtape-old' in why([*script('d.sh', 'bin/$2 tape\n'), 'x', 'drawtape-old'])
    assert "can't find" in why(script('e.sh', 'for v in a b; do $v/drawtape tape 1; done\n'))
    assert why(script('f.sh', '# bin/drawtape-old tape 1\necho no replay\n'), 7.4) is None
    script('watched.sh', 'mkdir -p ${X:-$(pwd)}/runs/drawtape\n"$@"\n')
    assert why(script('h.sh', 'bash watched.sh bin/drawtape tape 1\n')) is None and 'drawtape-old' in why(script('i.sh', 'bash watched.sh bin/drawtape-old tape 1\n'))
    game = script('g.sh', 'env XN_CACHE=caches/drawtape fly.sh drawtape-6 drawtape\n')
    assert why(game, 7.4, game=True) is None, 'games may run'
    # In the queue: the replay waits and says why, the game behind it goes.
    def job(name, **j):
        (q / name).mkdir(); Q.put(q / name / 'job.json', dict(dict(kind='gpu', prio=0, minutes=1, after=[], by='', game=False, cwd=str(repo), env={}, added=time.time()), **j)); return Q.Job(q / name)
    all_ = [job('replay', cmd=plain, prio=5), job('game', cmd=game, game=True)]
    R._why.clear(); R._read[:] = 0., None; R._made[:] = 0., None
    with patch.object(R, 'kernel_gb', lambda: 7.4), patch.object(R, 'making', lambda: False), patch.object(Q.L, 'REPO', repo):
        go, w = Q.choose(all_, memory=lambda *a: True)
    assert [j.name for j in go] == ['game'] and 'kernel memory' in w['replay'], (go, w)
    # A replay that runs keeps builds from starting, a game does not.
    all_.append(job('build', kind='build', cmd=['make']))
    for name, goes in (('replay', False), ('game', True)):
        Q.put(q / name / 'start.json', dict(pid=1, at=time.time())); now_ = [Q.Job(j.d) for j in all_]
        with patch.object(Q.L, 'REPO', repo): go, w = Q.choose([j for j in now_ if j.name in (name, 'build')], memory=lambda *a: True)
        assert ('build' in [j.name for j in go]) == goes, (name, go, w)
    with patch.object(R, 'kernel_gb', lambda: 7.4): R.note(q, 'game')
    assert (q / 'kernel.tsv').read_text().endswith('\t7.400\tgame\n')
print('Replay gate passed')
