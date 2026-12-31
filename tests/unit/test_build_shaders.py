#!/usr/bin/env python3
"""test_build_shaders.py: tools/play/build_shaders.py with stand-ins for the game, the launcher, the lock and the queue, in a folder of its own. Nothing real is built or paused."""
import hashlib, json, os, shutil, signal, struct, subprocess, sys, time
REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
T = f'{REPO}/build/test_build_shaders.{os.getpid()}'; R = T + '/root'; B = R + '/runs/play/version-9/build'; C = R + '/caches/play-9-number'
good = bad = 0
def check(c, what):
    global good, bad
    if c: good += 1
    else: bad += 1; print('[FAIL]', what)
def put(p, x, mode=0o644):
    os.makedirs(os.path.dirname(p), exist_ok=True); open(p, 'wb').write(x if isinstance(x, bytes) else x.encode()); os.chmod(p, mode)
def record(kind, a, b=b'', flags=0):
    h = bytearray(496); h[:4] = b'XNW1'; struct.pack_into('<I', h, 4, kind); struct.pack_into('<I', h, 300, flags); struct.pack_into('<3I', h, 480, *((0, 0, len(a)) if kind == 2 else (len(a), len(b), 0)))
    return bytes(h) + a + b
FAKE = '''#!''' + sys.executable + '''
import fcntl, hashlib, os, re, struct, sys, time
a = sys.argv; at = lambda f: a[a.index(f) + 1]; c = at('--cache'); d = open(at('--precompile'), 'rb').read(); L = []; o = 0
while o < len(d): n = 496 + sum(struct.unpack_from('<3I', d, o + 480)); L.append(d[o:o + n]); o += n
slow = float(os.environ.get('FAKE_SLOW', 0)); time.sleep(slow)
S = os.environ.get('XNATIVE_PRECOMPILE_STAGES_ONLY') == '1'
if S:
    for x in L: open(c + '/stages/' + hashlib.sha256(x).hexdigest(), 'wb').write(x)
    print(f'[PRECOMPILE STAGES_ONLY shard=0/1] done={len(L)} ok={len(L)} refused=0 fail=0 | x'); sys.exit(0)
lost = os.environ.get('FAKE_LOST')
if lost and not os.path.exists(lost):   # built, and then nothing could be written
    open(lost, 'w').write(at('--precompile')); print(f'[PRECOMPILE] DONE: {len(L)}/{len(L)} OK (0 refused, 0 fail) in 1s — NOT sealed: {c}'); sys.exit(1)
p = c + '/pipelines/manifest'; m = open(p, 'rb').read(); g = struct.unpack_from('<II32sII', m); s = [struct.unpack_from('<32sQ', m, 48 + 40 * i) for i in range(g[3])]; e = [struct.unpack_from('<32sII', m, 48 + 40 * g[3] + 40 * i) for i in range(g[4])]
have = {x[0] for x in e}; new = [k for k in (hashlib.sha256(x).digest() for x in L) if k not in have]
for x in L: assert os.path.exists(c + '/stages/' + hashlib.sha256(x).hexdigest()) or hashlib.sha256(x).digest() in have, 'not translated'
if new:
    b = b''.join(new); q = hashlib.sha256(b).digest(); open(f'{c}/pipelines/{q.hex()}.mtl4a', 'wb').write(b); s.append((q, len(b))); e += [(k, len(s) - 1, 0) for k in new]
    if os.environ.get('FAKE_BAD'): open(f'{c}/pipelines/{q.hex()}.mtl4a', 'ab').write(b'!')
    m = struct.pack('<II32sII', g[0], g[1], g[2], len(s), len(e)) + b''.join(struct.pack('<32sQ', *x) for x in s) + b''.join(struct.pack('<32sII', *x) for x in e); open(p + '.t', 'wb').write(m + hashlib.sha256(m).digest()); os.rename(p + '.t', p)
key = lambda x: hashlib.sha256(b'XNW1_ITEM_KEY_V1' + x[:216] + x[296:360] + x[472:476] + x[360:472] + x[480:492] + x[496:]).hexdigest()
import json; json.dump({'compiled': [key(x) for x in (L[1:] if os.environ.get('FAKE_SKIP') else L)], 'refused': [], 'failed': []}, open(c + '/precompile.' + os.path.basename(at('--precompile')) + '.manifest.json', 'w'))
print(f'[PRECOMPILE] CACHE: pipelines requests={len(L)} mem_hits=0 archive_hits={len(L) - len(new)} cold={len(new)} failed=0'); print(f'[PRECOMPILE] DONE: {len(L)}/{len(L)} OK (0 refused, 0 fail) in 1s — sealed to {c}'); print('[PRECOMPILE] MANIFEST: path=x')
'''
LAYOUTS = {'number': ('-number', 'pack_number.json'), 'old': ('-fixed', 'pack.json')}   # r87_10_number and its like have no pack.json; packs before had only that
def fresh(n=40, built=10, layout='number'):
    global C
    end, names = LAYOUTS[layout]; C = R + '/caches/play-9' + end
    subprocess.run(['/bin/rm', '-rf', R]); items = [record(0 if i % 3 else 1, b'g%d' % (i // 4), b'p%d' % i) for i in range(n)]
    for f in ('stages', 'metallib', 'pipelines'): os.makedirs(f'{C}/{f}')
    keys = [hashlib.sha256(x).digest() for x in items[:built]]; b = b''.join(keys); q = hashlib.sha256(b).digest(); put(f'{C}/pipelines/{q.hex()}.mtl4a', b); put(C + '/pipelines/lock', '')
    m = struct.pack('<II32sII', 1, 1, bytes(32), 1, built) + struct.pack('<32sQ', q, len(b)) + b''.join(struct.pack('<32sII', k, 0, 0) for k in keys); put(C + '/pipelines/manifest', m + hashlib.sha256(m).digest())
    put(C + '/worklist.xnw', b''.join(items[:built])); put(C + '/worklist.declared.xnw', b''.join(items)); put(f'{R}/pack/{names}', '{}')
    shutil.copy(REPO + '/tools/play/build_shaders.py', os.path.join(os.makedirs(B) or B, 'build_shaders.py')); put(B + '/xnative_run', FAKE, 0o755)
    put(B + '/xnative_launcher', f'#!/bin/sh\necho "argv: {B}/xnative_run --cache {R}/caches/play-9 --shader-pack {R}/pack --hw-rt only --temp x"\necho "env: XNATIVE_MATCH_WINMAC=1"\necho "cache_in_use: {C}"\n[ -f {R}/pack/{names} ] && echo "pack_list: {R}/pack/{names}" || echo "pack_list: -"\n', 0o755)
    put(R + '/runs/bin/xn_lock.py', 'import os,sys\nos.execvp(sys.argv[sys.argv.index("--") + 1], sys.argv[sys.argv.index("--") + 1:])\n')
    put(R + '/tools/bench/xn_queue.py', f'import os,sys\np="{R}/runs/queue/paused"\nos.makedirs(os.path.dirname(p), exist_ok=True)\nopen(p,"w").write(sys.argv[2]) if sys.argv[1]=="pause" else os.unlink(p)\nopen("{R}/queue.log","a").write(sys.argv[1]+" ")\n')
def tool(*a, **env): return subprocess.run([sys.executable, '-B', B + '/build_shaders.py', *a], env=dict(os.environ, XNATIVE_ROOT=R, BUILD_PIECE='5', **env), capture_output=True, text=True)
def state(): return json.loads(tool('status').stdout)
def until(f, s=60):
    end = time.time() + s
    while time.time() < end:
        x = state()
        if f(x): return x
        time.sleep(0.2)
    return state()
def sums(d): return {os.path.relpath(p + '/' + f, d): hashlib.sha256(open(p + '/' + f, 'rb').read()).hexdigest() for p, _, fs in os.walk(d) for f in fs}
def log(): return open(R + '/queue.log').read() if os.path.exists(R + '/queue.log') else ''
def pointer(): return open(R + '/runs/play/version-9/cache').read().strip() if os.path.exists(R + '/runs/play/version-9/cache') else ''
def entries(d): return struct.unpack_from('<I', open(d + '/pipelines/manifest', 'rb').read(), 44)[0]
try:
    # From beginning to end: the old cache is untouched, the new one has everything, the queue goes on.
    fresh(); old = sums(C); c = json.loads(tool('count').stdout); check((c['pipelines'], c['missing']) == (40, 30), c)
    check(tool('start').returncode == 0, 'start'); s = until(lambda x: not x['running']); new = R + '/caches/version-9-full-number'
    check(s['state'] == 'complete' and s['done'] == 30, s); check(sums(C) == old, 'the present cache was changed'); check(pointer() == 'caches/version-9-full-number' and entries(new) == 40, pointer())
    check(log().split() == ['pause', 'resume'], log()); check(sorted(os.listdir(R + '/caches')) == ['play-9-number', 'version-9-full-number'], os.listdir(R + '/caches'))
    p = next(f for f in os.listdir(new + '/pipelines') if f.endswith('.mtl4a')); check(all(os.stat(f'{new}/pipelines/{f}').st_nlink == 1 for f in os.listdir(new + '/pipelines')), 'a hard link')
    # A fresh copy of the code, without the lock: it builds all the same and leaves the queue alone.
    fresh(); os.remove(R + '/runs/bin/xn_lock.py'); tool('start'); s = until(lambda x: not x['running']); check(s['state'] == 'complete' and s['done'] == 30 and log() == '', s)
    # A pack and a cache of the old layout: the same, with -fixed; everything of its own is cleared away.
    fresh(layout='old'); old = sums(C); p = json.loads(tool('plan').stdout); check(p['cache'] == C and p['pack_list'].endswith('/pack.json') and p['new'].endswith('version-9-full-fixed'), p)
    tool('start'); s = until(lambda x: not x['running']); check(s['state'] == 'complete' and pointer() == 'caches/version-9-full-fixed' and entries(R + '/caches/version-9-full-fixed') == 40 and sums(C) == old, s)
    check(sorted(os.listdir(R + '/caches')) == ['play-9-fixed', 'version-9-full-fixed'], os.listdir(R + '/caches'))
    # What can't be found is said, and nothing starts, not even the pause of the queue.
    for gone, words in (('/pack/pack_number.json', 'list of the shader pack is missing'), ('/caches/play-9-number/worklist.declared.xnw', 'announced shaders is missing'), ('/caches/play-9-number', 'Start the game once first')):
        fresh(); subprocess.run(['/bin/rm', '-rf', R + gone]); before = sorted(os.listdir(R + '/caches'))
        for w in ('count', 'start'): r = tool(w); check(r.returncode == 1 and words in json.loads(r.stdout)['error'], (w, gone, r.stdout, r.stderr))
        check(log() == '' and not state()['running'] and sorted(os.listdir(R + '/caches')) == before and not os.path.exists(R + '/runs/play/version-9/shaders'), gone)
    # What an earlier build reported counts as built. After a complete build nothing is missing, and what the game announces later is all that is built then.
    fresh(); name = lambda x: hashlib.sha256(b'XNW1_ITEM_KEY_V1' + x[:216] + x[296:360] + x[472:476] + x[360:472] + x[480:492] + x[496:]).hexdigest()
    one = lambda i: record(0 if i % 3 else 1, b'g%d' % (i // 4), b'p%d' % i); put(C + '/precompile.0001.xnw.manifest.json', json.dumps({'compiled': [name(one(i)) for i in range(20, 24)]}))
    check(json.loads(tool('count').stdout)['missing'] == 26, 'the reports of earlier builds'); tool('start'); s = until(lambda x: not x['running']); new = R + '/caches/version-9-full-number'; check(s['state'] == 'complete' and s['done'] == 26, s)
    put(B + '/xnative_launcher', open(B + '/xnative_launcher').read().replace(C, new), 0o755); check(json.loads(tool('count').stdout)['missing'] == 0, 'all built')
    with open(new + '/worklist.declared.xnw', 'ab') as f: f.write(b''.join(one(i) for i in range(40, 43)))
    check(json.loads(tool('count').stdout)['missing'] == 3, 'three new ones'); tool('start'); s = until(lambda x: not x['running']); check(s['state'] == 'complete' and s['total'] == 3 and pointer() == 'caches/version-9-full-2-number', (s, pointer()))
    # A game ended while it wrote to the list, and later ones wrote behind it: only that entry is lost. One at the end, too.
    fresh(); half = record(0, b'h' * 900, b'i' * 90)
    for cut in (3, 300, 700, len(half) - 1):
        put(C + '/worklist.declared.xnw', b''.join(one(i) for i in range(20)) + half[:cut] + b''.join(one(i) for i in range(20, 40)) + half[:cut]); r = tool('count'); c = json.loads(r.stdout)
        check(r.returncode == 0 and (c.get('pipelines'), c.get('missing')) == (40, 30), (cut, c))
    put(C + '/worklist.declared.xnw', b''.join(one(i) for i in range(20)) + bytes(600)); check(tool('count').returncode == 1, 'zeros at the end of the list')
    # The Mac goes off in the middle: the pause of the queue is left over, the finished pieces, too. Continue goes on with the rest and takes the pause back.
    fresh(); old = sums(C); tool('start', FAKE_SLOW='0.7'); until(lambda x: x.get('done', 0) >= 5); holder = int(open(R + '/runs/play/version-9/shaders/lock').read()); pid = state()['pid']
    kids = [int(x) for x in subprocess.run(['/usr/bin/pgrep', '-P', str(pid)], capture_output=True, text=True).stdout.split()]
    for x in (holder, pid, *kids):
        try: os.kill(x, signal.SIGKILL)
        except ProcessLookupError: pass
    time.sleep(1); D = R + '/runs/play/version-9/shaders/done/'; times = {f: os.stat(D + f).st_mtime for f in os.listdir(D)}
    check(not state()['running'] and os.path.exists(R + '/runs/queue/paused') and not pointer() and sums(C) == old and times, (state(), log()))
    tool('start'); s = until(lambda x: not x['running']); check(s['state'] == 'complete' and s['done'] == 30 and entries(new) == 40 and not os.path.exists(R + '/runs/queue/paused') and sums(C) == old, s)
    check(all(os.stat(D + f).st_mtime == t for f, t in times.items()), 'a finished piece was built again')
    # The same with Play instead of Continue: "stop" takes the pause back.
    put(R + '/runs/queue/paused', 'building all shaders'); check(tool('stop').returncode == 0 and not os.path.exists(R + '/runs/queue/paused'), 'the pause is left over')
    # Stopped and continued: finished pieces stay, no pointer before the end.
    fresh(); tool('start', FAKE_SLOW='0.7'); until(lambda x: x.get('done', 0) >= 5); check(tool('stop').returncode == 0, 'stop'); s = state(); n = s['done']
    check(s['state'] == 'stopped' and not s['running'] and not pointer() and n >= 5, s); check(log().split() == ['pause', 'resume'], log())
    done = set(os.listdir(R + '/runs/play/version-9/shaders/done')); times = {f: os.stat(f'{R}/runs/play/version-9/shaders/done/{f}').st_mtime for f in done}
    tool('start'); s = until(lambda x: not x['running']); check(s['state'] == 'complete' and pointer() and entries(new) == 40, s)
    check(all(os.stat(f'{R}/runs/play/version-9/shaders/done/{f}').st_mtime == t for f, t in times.items()), 'a finished piece was built again')
    # The worker crashes: said, the queue goes on, the next start continues.
    fresh(); tool('start', FAKE_SLOW='1'); until(lambda x: x['state'] == 'building'); pid = state()['pid']; os.kill(pid, signal.SIGKILL); s = until(lambda x: not x['running'])
    check(s['state'] == 'failed' and not pointer() and log().split() == ['pause', 'resume'], (s, log())); time.sleep(1.5); tool('start'); s = until(lambda x: not x['running']); check(s['state'] == 'complete', s)
    # Damaged files never count, and the present cache stays in use.
    fresh(); old = sums(C); tool('start', FAKE_BAD='1'); s = until(lambda x: not x['running']); check(s['state'] == 'failed' and not pointer() and sums(C) == old, s)
    # A shader the program leaves out without a word is said.
    fresh(); tool('start', FAKE_SKIP='1'); s = until(lambda x: not x['running']); check(s['state'] == 'failed' and '6 shaders were skipped' in s['note'] and not pointer(), s)
    time.sleep(1.5); tool('start'); s = until(lambda x: not x['running']); check(s['state'] == 'complete' and entries(R + '/caches/version-9-full-number') == 40, ('Continue builds the left-out ones', s))
    # A piece that was built but could not be saved is not done: it is built again.
    fresh(); F = T + '/lost'; tool('start', FAKE_LOST=F); s = until(lambda x: not x['running']); check(os.path.exists(F) and s['state'] == 'complete' and entries(R + '/caches/version-9-full-number') == 40, s)
    # The disk gets full: too little at the beginning is said and nothing is made; in the middle it stops by itself, and goes on once there is room.
    fresh(); F = T + '/free'; put(F, '50'); c = json.loads(tool('count', BUILD_FREE_FILE=F).stdout); check(not c['room'] and c['free'] == 50 and c['seconds'] >= c['seconds_low'] > 0 and c['gb'] >= c['gb_low'], c)
    tool('start', BUILD_FREE_FILE=F); s = until(lambda x: not x['running']); check(s['state'] == 'failed' and 'Not enough space' in s['note'] and os.listdir(R + '/caches') == ['play-9-number'], s)
    old = sums(C); put(F, '500'); check(json.loads(tool('count', BUILD_FREE_FILE=F).stdout)['room'], 'room'); tool('start', BUILD_FREE_FILE=F, FAKE_SLOW='0.7'); until(lambda x: x.get('done', 0) >= 5); put(F, '59'); s = until(lambda x: not x['running'])
    check(s['state'] == 'stopped' and '59 GB free' in s['note'] and 5 <= s['done'] < 30 and not pointer() and log().split() == ['pause', 'resume'] * 2 and sums(C) == old, (s, log()))
    whole = struct.unpack_from('<I', open(R + '/caches/version-9-full-number/pipelines/manifest', 'rb').read(), 44)[0]; check(whole >= 10 + s['done'], f'what was finished is not in the new cache: {whole}')
    put(F, '500'); tool('start', BUILD_FREE_FILE=F); s = until(lambda x: not x['running']); check(s['state'] == 'complete' and entries(new) == 40 and not s['note'], s)
    # A pause of the queue that was there before is left alone.
    fresh(10); put(R + '/runs/queue/paused', 'the person is playing'); check(json.loads(tool('count').stdout)['missing'] == 0, 'nothing is missing'); tool('start'); s = until(lambda x: not x['running'])
    check(s['state'] == 'complete' and not pointer() and log() == '' and open(R + '/runs/queue/paused').read() == 'the person is playing', (s, log()))
finally: subprocess.run(['/bin/rm', '-rf', T]) if not bad else print('kept:', T)
print(f'test_build_shaders: {good} passed, {bad} failed'); sys.exit(bad > 0)
