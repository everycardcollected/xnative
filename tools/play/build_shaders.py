#!/usr/bin/env python3
"""build_shaders.py count | start | stop | status | plan    builds every shader the game has announced, for exactly the version whose build folder this file lies in.
It is what "Build All Shaders" in the launcher runs. One process translates one shader at a time and only one may write finished
pipelines. So many processes translate a piece of the list each, others turn translated pieces into pipelines in a folder of their own, and those are added to the new cache.
- The version's cache is only read. The new one, caches/<version>-full-number, starts as a copy of it (file clones, no space). When every piece is done and every file
  is checked, one small file beside play.txt, "cache", names the new one; the launcher and the play script read it. Without that file they use the cache play.txt names.
- As many processes as cores and memory allow: one more only while enough stays free, the newest stops when it gets tight. What is finished stays finished.
- The test queue is paused as for playing and goes on however this ends."""
import collections, ctypes, fcntl, glob, hashlib, json, mmap, os, re, shutil, signal, struct, subprocess, sys, time
HERE = os.path.dirname(os.path.abspath(__file__)); V = os.path.dirname(HERE); E = os.environ
SIZE = int(E.get('BUILD_PIECE', 300)); LIMIT = int(E.get('BUILD_LIMIT', 0)); ALONE = E.get('BUILD_NO_LOCK') == '1'   # the last two only for tests
KEEP, TIGHT, DANGER = 11.0, 7.5, 4.5     # GB that must be free: to start one more, to go on with all, to go on with more than one
FLOOR = 60                               # GB of disk that are never used
SPEED = 12900 / 3600                     # pipelines a second, measured over a long build; a complete build here replaces it with its own
FAST, SMALL = 1.22 / 8, 0.16 / 1024      # the other end: seconds each with 8 processes, GB each, from 20 missing ones spread over the list. Half the time was one shader, so neither end is sure
HEAD = 496; WHY = 'building all shaders'

def plan():
    r = subprocess.run([HERE + '/xnative_launcher', '--run', '--play', '--print'], capture_output=True, text=True)
    if r.returncode: raise SystemExit(r.stderr.strip() or 'the version can\'t be read')
    line = lambda k: next((l[len(k) + 2:] for l in r.stdout.splitlines() if l.startswith(k + ': ')), '')
    argv = 'argv: ' + line('argv')
    env = dict(l[5:].split('=', 1) for l in r.stdout.splitlines() if l.startswith('env: '))
    for k in ('XNATIVE_GFX_FILE', 'XNATIVE_FIRST_PLAY', 'XNATIVE_SKIP_INTRO'): env.pop(k, None)
    at = lambda f: re.search(' ' + f + r' (\S+)', argv).group(1)
    exe = argv[6:].split(' ')[0]; pack = at('--shader-pack') if ' --shader-pack ' in argv else ''   # '': a version without a pack
    root = E.get('XNATIVE_ROOT') or exe.split('/runs/')[0]
    cache, names = line('cache_in_use').rstrip('/'), line('pack_list')   # the launcher finds them as the game does: which file a pack has, which folder goes with it
    if not cache or not names: raise SystemExit('The launcher beside build_shaders.py is older than it')
    if pack and (names == '-' or not os.path.isfile(names)): raise SystemExit(f'The list of the shader pack is missing: {pack}')
    if not cache.endswith(ENDS) or not os.path.isdir(cache): raise SystemExit('Start the game once first: this version has no shader folder yet')
    if not os.path.isfile(cache + '/worklist.declared.xnw'): raise SystemExit(f'The list of announced shaders is missing: {cache}')
    exe = E.get('BUILD_EXE') or exe
    if not os.access(exe, os.X_OK): raise SystemExit(f'The game program is missing: {exe}')
    return exe, cache, pack, env, root, at('--hw-rt') if ' --hw-rt ' in argv else 'only', names
ENDS = ('-number', '-fixed', '-own')              # a folder with one of these is used as it is (rt_fixed_cache_dir)
def split(d): return next(((d[:-len(e)], e) for e in ENDS if d.endswith(e)), (d, ''))

ROOT = E.get('XNATIVE_ROOT') or V.split('/runs/')[0]
ALONE = ALONE or not os.path.isfile(ROOT + '/runs/bin/xn_lock.py')   # a fresh copy of the code has neither the lock nor the queue
NAME = os.path.basename(V); O = V + '/shaders'; STATUS = O + '/status.json'; POINTER = V + '/cache'
CACHES = E.get('BUILD_CACHES') or ROOT + '/caches'

def write(path, text):
    t = f'{path}.{os.getpid()}.tmp'
    with open(t, 'w') as f: f.write(text); f.flush(); os.fsync(f.fileno())
    os.rename(t, path)
def read(path, other=None):
    try: return json.load(open(path))
    except (OSError, ValueError): return {} if other is None else other
def status(**more):
    s = read(STATUS); s.update(more); s['time'] = int(time.time()); os.makedirs(O, exist_ok=True); write(STATUS, json.dumps(s, indent=1)); return s
def running():
    """The process that builds, or 0: it holds the lock as long as it lives."""
    try: f = open(O + '/lock', 'r+')
    except OSError: return 0
    try: fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB); return 0
    except OSError: return int(f.read().strip() or 1)
    finally: f.close()
def free_disk():
    if E.get('BUILD_FREE_FILE'): return float(open(E['BUILD_FREE_FILE']).read())   # for the test
    s = os.statvfs(ROOT); return s.f_bavail * s.f_frsize / 2**30
def free_memory():
    """GB no program holds: all but wired, compressed and programs' own memory (as xn_lock.py counts it)."""
    vm = dict(re.findall(r'^"?([^":]+)"?:\s+(\d+)', subprocess.run(['/usr/bin/vm_stat'], capture_output=True, text=True).stdout, re.M)); n = lambda k: int(vm.get(k, 0))
    held = n('Pages wired down') + n('Pages occupied by compressor') + max(0, n('Anonymous pages') - n('Pages purgeable'))
    return (os.sysconf('SC_PHYS_PAGES') * os.sysconf('SC_PAGE_SIZE') - held * os.sysconf('SC_PAGE_SIZE')) / 2**30

# The list: worklist.declared.xnw is what the game announced, worklist.xnw what it built (gfx_pso.c, XnWorkItemHdr)
def size(m, o):
    """The length of the entry at o by its own header, 0: none that the game could have written."""
    if o + HEAD > len(m) or m[o:o + 4] != b'XNW1': return 0
    kind, = struct.unpack_from('<I', m, o + 4); a, b, c = struct.unpack_from('<3I', m, o + 480)
    return HEAD + a + b + c if kind <= 2 and max(a, b, c) <= 16 << 20 and (c and not a and not b if kind == 2 else a and not c) else 0
def following(m, o):
    """Where the next entry begins, from o: behind one that a game could not finish, if good ones come after it (xnWlNext in src/gfx/xn_worklist.h)."""
    while True:
        n = size(m, o); end = o + n if n and o + n <= len(m) else len(m)
        if n and o + n == end and (end == len(m) or size(m, end)): return o
        g = m.find(b'XNW1', o + 1, end + 3)
        while g >= 0 and not size(m, g): g = m.find(b'XNW1', g + 1, end + 3)
        if g < 0: return o
        o = g
def items(path):
    if not os.path.exists(path) or not os.path.getsize(path): return
    with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        o = 0
        while (o := following(m, o)) + HEAD <= len(m):
            h = bytearray(m[o:o + HEAD])
            if h[:4] != b'XNW1': raise SystemExit(f'{path} is damaged at {o}')
            n = struct.unpack_from('<3I', h, 480); a = o; o += HEAD; parts = []
            if o + sum(n) > len(m): return   # the last one was cut off
            for k in n: parts.append(hashlib.blake2b(m[o:o + k], digest_size=8).digest() if k else b''); o += k
            name = hashlib.sha256(b'XNW1_ITEM_KEY_V1' + h[:216] + h[296:360] + h[472:476] + h[360:472] + h[480:492] + m[a + HEAD:o]).digest()   # the game's own name for it (wlItemKeyHex)
            kind = h[4]; h[216:296] = bytes(80); h[492:496] = bytes(4); h[16:20] = bytes(4)
            yield hashlib.blake2b(bytes(h) + b''.join(parts), digest_size=8).digest(), kind, parts, a, o - a, name
def compiled(cache):
    """What is in the cache though the game's list of built ones doesn't say so: the reports of earlier builds, and built.keys of a build here."""
    s = set()
    for f in glob.glob(glob.escape(cache) + '/precompile.*.xnw.manifest.json'): s.update(map(bytes.fromhex, read(f).get('compiled', [])))
    try: d = open(cache + '/built.keys', 'rb').read()
    except OSError: d = b''
    s.update(d[i:i + 32] for i in range(0, len(d) - 31, 32)); return s
def missing(cache):
    built = {}; lack = {}; there = compiled(cache)
    for k, kind, parts, _, _, _ in items(cache + '/worklist.xnw'): built.setdefault(k, parts)
    known = {p for parts in built.values() for p in parts if p}; total = set(built)
    for k, kind, parts, a, n, name in items(cache + '/worklist.declared.xnw'):
        total.add(k)
        if k in built or k in lack: continue
        if name in there: built[k] = parts; known.update(p for p in parts if p); continue
        new = sum(p not in known for p in parts if p)
        lack[k] = ((0 if not new else 1 if kind == 1 else 2, new, parts), a, n)   # likely ones first; the same shaders side by side
    return len(total), sorted(lack.values(), key=lambda x: x[0])
def folder_gb(d): return sum(e.stat().st_size for s in ('pipelines', 'stages', 'metallib') if os.path.isdir(f'{d}/{s}') for e in os.scandir(f'{d}/{s}')) / 2**30
def sign(cache): return [cache] + [os.path.getsize(p) if os.path.exists(p) else 0 for p in (cache + '/worklist.declared.xnw', cache + '/worklist.xnw', cache + '/built.keys')] + [len(glob.glob(glob.escape(cache) + '/precompile.*.xnw.manifest.json'))]
def count(cache):
    c = read(O + '/count.json')
    if c.get('of') != sign(cache):
        total, lack = missing(cache); left = len(lack)
        c = {'of': sign(cache), 'pipelines': total, 'missing': left, 'gb': round(folder_gb(cache) / max(1, total - len(lack)) * left, 1)}
        os.makedirs(O, exist_ok=True); write(O + '/count.json', json.dumps(c))
    free = free_disk(); own = read(O + '/speed.json').get('speed'); n = c['missing']; most = int(n / (own or SPEED))
    lists = os.path.getsize(cache + '/worklist.declared.xnw') / 2**30 * n / max(1, c['pipelines']) + (1 if n else 0)   # the pieces of the list, the logs
    # The copy of the cache and the finishers' folders are file clones: they need space only for what is new, once, and the present cache's files stay shared.
    c = dict(c, gb=round(c['gb'] + lists, 1)); low = round(n * SMALL + lists, 1)
    return dict(c, seconds=most, seconds_low=min(most, most if own else int(n * FAST)), gb_low=min(c['gb'], low), free=round(free), keep=FLOOR, room=free >= c['gb'] + FLOOR)

# The new cache
def manifest(p):
    d = open(p + '/manifest', 'rb').read()
    if hashlib.sha256(d[:-32]).digest() != d[-32:]: raise SystemExit(p + ': the list of pipelines is damaged')
    mg, ver, idn, ns, ne = struct.unpack_from('<II32sII', d, 0); o = 48
    if len(d) != 48 + 40 * ns + 40 * ne + 32: raise SystemExit(p + ': the list of pipelines has the wrong length')
    return (mg, ver, idn), [struct.unpack_from('<32sQ', d, o + 40 * i) for i in range(ns)], [struct.unpack_from('<32sII', d, o + 40 * ns + 40 * i) for i in range(ne)]
LIBC = ctypes.CDLL(None, use_errno=True)
def clone(a, b):   # a copy, never a link: writing to one doesn't reach the other
    t = f'{b}.{os.getpid()}.part'
    if LIBC.clonefile(a.encode(), t.encode(), 0): shutil.copyfile(a, t)
    os.rename(t, b)
def merge(main, parts):
    """Adds the pipelines main doesn't have. Every new file is checked against its name, the new list replaces the old one in one step."""
    parts = [p for p in parts if os.path.exists(p + '/manifest')]
    if not parts: return 0
    if not os.path.exists(main + '/manifest'):
        os.makedirs(main, exist_ok=True)
        h, S, _E = manifest(parts[0])
        for sha, _ in S: clone(f'{parts[0]}/{sha.hex()}.mtl4a', f'{main}/{sha.hex()}.mtl4a')
        clone(parts[0] + '/manifest', main + '/manifest'); open(main + '/lock', 'a').close(); return len(_E) + merge(main, parts[1:])
    with open(main + '/lock', 'a+') as lk:
        fcntl.flock(lk, fcntl.LOCK_EX | fcntl.LOCK_NB)
        h, S, En = manifest(main); have = {e[0] for e in En}; names = {s[0] for s in S}; n0 = len(have)
        for p in parts:
            h2, S2, E2 = manifest(p)
            if h2 != h: raise SystemExit(p + ': made for another system')
            by = collections.defaultdict(list)
            for k, s, f in E2:
                if k not in have: by[s].append((k, f))
            for s, ks in sorted(by.items()):
                sha, size = S2[s]; a = f'{p}/{sha.hex()}.mtl4a'
                if sha in names or not os.path.exists(a): continue
                x = open(a, 'rb').read()
                if len(x) != size or hashlib.sha256(x).digest() != sha: continue   # damaged: left out
                if not os.path.exists(f'{main}/{sha.hex()}.mtl4a'): clone(a, f'{main}/{sha.hex()}.mtl4a')
                S.append((sha, size)); names.add(sha)
                for k, f in ks: En.append((k, len(S) - 1, f)); have.add(k)
        if len(have) > n0:
            En.sort(key=lambda e: e[1])   # grouped by file, as the game writes them
            d = struct.pack('<II32sII', *h, len(S), len(En)) + b''.join(struct.pack('<32sQ', *s) for s in S) + b''.join(struct.pack('<32sII', *e) for e in En)
            t = f'{main}/.manifest.merge.{os.getpid()}.tmp'
            with open(t, 'wb') as w: w.write(d + hashlib.sha256(d).digest()); w.flush(); os.fsync(w.fileno())
            os.rename(t, main + '/manifest')
        return len(have) - n0
def whole(p):
    """Every file of the list is there and is what its name says. The number of pipelines."""
    _, S, En = manifest(p)
    for sha, size in S:
        h = hashlib.sha256(); n = 0
        with open(f'{p}/{sha.hex()}.mtl4a', 'rb') as f:
            while b := f.read(1 << 22): h.update(b); n += len(b)
        if n != size or h.digest() != sha: raise SystemExit(f'{sha.hex()}.mtl4a is damaged')
    return len(En)

class Build:
    def __init__(self):
        self.exe, self.cache, self.pack, self.env, _, self.rt, self.list = plan(); self.stop = False; self.kids = []; self.peak = {'t': 1.5, 'f': 3.0}; self.bad = collections.Counter()
        for s in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP): signal.signal(s, lambda *_: setattr(self, 'stop', True))
        for d in ('chunks', 'staged', 'done', 'log'): os.makedirs(f'{O}/{d}', exist_ok=True)
        self.job = read(O + '/job.json')
    def sha(self):   # what the shaders depend on
        h = hashlib.sha256(open(self.exe, 'rb').read()); h.update(open(self.list, 'rb').read() if self.pack else b'no pack'); return h.hexdigest()
    def prepare(self):
        me = {'from': self.cache, 'for': self.sha()}
        if self.job and all(self.job.get(k) == v for k, v in me.items()) and os.path.isdir(self.job['to']): return True
        status(state='preparing', done=0, total=0, note='')
        for d in ('chunks', 'staged', 'done'):   # pieces of another program or cache
            for f in os.listdir(f'{O}/{d}'): os.unlink(f'{O}/{d}/{f}')
        total, lack = missing(self.cache)
        if count(self.cache)['missing'] == 0: return False
        if LIMIT: lack = lack[len(lack) // LIMIT // 2::max(1, len(lack) // LIMIT)][:LIMIT]   # a test: spread evenly over all that is missing
        with open(self.cache + '/worklist.declared.xnw', 'rb') as f:
            for i in range(0, len(lack), SIZE):
                with open(f'{O}/chunks/{i // SIZE:04d}.xnw', 'wb') as w:
                    for _, a, n in lack[i:i + SIZE]: f.seek(a); w.write(f.read(n))
        need = count(self.cache)['gb'] * len(lack) / max(1, count(self.cache)['missing'])
        if free_disk() < need + FLOOR: raise SystemExit(f'Not enough space: about {need:.0f} GB are needed and {FLOOR} GB stay free, but there are {free_disk():.0f} GB.')
        n = 1
        while os.path.exists(to := f'{CACHES}/{NAME}-full{"" if n == 1 else f"-{n}"}' + split(self.cache)[1]): n += 1
        making = to + '.making'; os.makedirs(CACHES, exist_ok=True); shutil.rmtree(making, ignore_errors=True)
        if subprocess.run(['/bin/cp', '-cRp', self.cache, making]).returncode: raise SystemExit('The cache could not be copied.')
        os.rename(making, to)
        self.job = dict(me, to=to, count=len(lack), all=total, seconds=0); write(O + '/job.json', json.dumps(self.job)); return True
    def names(self, d): return {f.split('.')[0] for f in os.listdir(f'{O}/{d}')}
    def fin(self, i):   # a finisher's own pipelines; the translated shaders are the new cache's
        a, end = split(self.job['to']); d = f'{a}-part-{i}{end}'
        if not os.path.isdir(d):
            t = d + '.new'; shutil.rmtree(t, ignore_errors=True); os.makedirs(t)
            for s in ('stages', 'metallib'): os.makedirs(f'{self.job["to"]}/{s}', exist_ok=True); os.symlink(f'{self.job["to"]}/{s}', f'{t}/{s}')
            if os.path.isdir(self.job['to'] + '/pipelines'): subprocess.run(['/bin/cp', '-cRp', self.job['to'] + '/pipelines', t + '/pipelines'], check=True)
            os.rename(t, d)
        return d
    def begin(self, kind, name, slot):
        env = dict(E, **self.env); cache = self.job['to']
        if kind == 't': env['XNATIVE_PRECOMPILE_STAGES_ONLY'] = '1'
        else: cache = self.fin(slot); env.update(XNATIVE_ARCHIVE_MMAP_MIRROR_MB='0', XNATIVE_CACHE_REPACK='0')
        log = open(f'{O}/log/{name}.{kind}.log', 'wb')
        p = subprocess.Popen(['/usr/bin/nice', '-n', '5', self.exe, '--precompile', f'{O}/chunks/{name}.xnw', '--jobs', '4' if kind == 't' else '8', '--cache', cache, *(['--shader-pack', self.pack] if self.pack else []), '--hw-rt', self.rt],
                             env=env, stdout=log, stderr=log, stdin=subprocess.DEVNULL)
        log.close(); self.kids.append(dict(p=p, kind=kind, name=name, slot=slot, stopped=False))
    def ended(self, k):
        text = open(f'{O}/log/{k["name"]}.{k["kind"]}.log', 'rb').read().decode('utf-8', 'replace')
        if k['stopped'] or k['p'].returncode in (130, 143, -15): return   # again later; what it finished is kept
        m = re.search(r'\[PRECOMPILE STAGES_ONLY.*ok=(\d+) refused=(\d+) fail=(\d+)' if k['kind'] == 't' else r'\[PRECOMPILE\] DONE: (\d+)/\d+ OK \((\d+) refused, (\d+) fail', text)
        if k['kind'] == 'f' and not ('sealed to ' in text and '[PRECOMPILE] MANIFEST:' in text): m = None   # built, but not saved with its report: a full disk
        if m:
            write(f'{O}/{"staged" if k["kind"] == "t" else "done"}/{k["name"]}', json.dumps({'ok': int(m[1]), 'refused': int(m[2]), 'failed': int(m[3])})); return
        self.bad[k['name'] + k['kind']] += 1
        if self.bad[k['name'] + k['kind']] >= 3: raise SystemExit(f'Piece {k["name"]} does not get through; its log: {O}/log/{k["name"]}.{k["kind"]}.log')
    def size(self, name): return min(SIZE, self.job['count'] - int(name) * SIZE)
    def parts(self):
        a, end = split(os.path.basename(self.job['to'])); base = a + '-part-'
        return [f'{CACHES}/{d}' for d in sorted(os.listdir(CACHES)) if d.startswith(base) and d.endswith(end)]
    def merge(self): return merge(self.job['to'] + '/pipelines', [p + '/pipelines' for p in self.parts()])
    def work(self):
        cores = os.cpu_count() or 8; started = last = saved = time.time(); before = self.job['seconds']; first = sum(map(self.size, self.names('done'))); free = 0
        while True:
            for k in [k for k in self.kids if k['p'].poll() is not None]: self.kids.remove(k); self.ended(k)
            chunks, staged, done = self.names('chunks'), self.names('staged'), self.names('done'); busy = {k['name'] for k in self.kids}; now = time.time()
            if chunks <= done and not self.kids: break
            if self.stop or free_disk() < FLOOR:
                if not self.stop: status(note=f'Stopped: the disk has only {free_disk():.0f} GB free, {FLOOR} GB always stay free')
                break
            free = free_memory(); rss = self.rss()
            for k in self.kids: self.peak[k['kind']] = max(self.peak[k['kind']], rss.get(k['p'].pid, 0))
            live = [k for k in self.kids if not k['stopped']]
            if len(live) > 1 and (free < TIGHT and now - last > 4 or free < DANGER):
                for k in live[-1:] if free >= DANGER else live[1:]: k['p'].terminate(); k['stopped'] = True
                last = now + 20   # let the memory come back before anything starts again
            elif now - last > 1.5 and len(self.kids) < cores:
                fins = [k for k in self.kids if k['kind'] == 'f']; f = sorted((staged - done) - busy); t = sorted(chunks - staged - done - busy)
                kind = 'f' if f and (len(fins) < max(1, cores // 3) or not t) else 't' if t else None
                if kind and (not self.kids or free - self.peak[kind] > KEEP):
                    self.begin(kind, (f if kind == 'f' else t)[0], min(set(range(1, cores + 1)) - {k['slot'] for k in fins})); last = now
            if now - saved > 60:
                saved = now; self.merge()
            n = sum(map(self.size, done)); per = (n - first) / (now - started)
            self.job['seconds'] = before + int(now - started); write(O + '/job.json', json.dumps(self.job))
            status(state='building', pid=os.getpid(), done=n, total=self.job['count'], jobs=len(self.kids), free_gb=round(free, 1), left=int((self.job['count'] - n) * max(1 / per, FAST)) if n - first >= 2 * SIZE else 0)
            time.sleep(1)
        for k in self.kids:
            if k['p'].poll() is None: k['p'].terminate()
        for k in self.kids: k['p'].wait()   # it saves what it has; never killed
        for k in self.kids: k['stopped'] = True; self.ended(k)
        self.kids = []; self.merge()
        return self.names('chunks') <= self.names('done')
    def rss(self):
        if not self.kids: return {}
        r = subprocess.run(['/bin/ps', '-o', 'pid=,rss=', '-p', ','.join(str(k['p'].pid) for k in self.kids)], capture_output=True, text=True).stdout.split()
        return {int(a): int(b) / 2**20 for a, b in zip(r[::2], r[1::2])}
    def check(self):
        """Complete, sound, nothing of the old cache lost, and the game would find what it asks for. Only then the pointer."""
        status(state='checking'); to = self.job['to']
        merge(to + '/pipelines', [self.cache + '/pipelines'])   # what playing added meanwhile
        for s in ('stages', 'metallib'):
            for e in os.scandir(f'{self.cache}/{s}') if os.path.isdir(f'{self.cache}/{s}') else ():
                if e.is_file() and not os.path.exists(f'{to}/{s}/{e.name}'): clone(e.path, f'{to}/{s}/{e.name}')
        for w in ('worklist.xnw', 'worklist.declared.xnw'):
            if os.path.exists(f'{self.cache}/{w}'): clone(f'{self.cache}/{w}', f'{to}/{w}')
        n = whole(to + '/pipelines')
        old, new = {e[0] for e in manifest(self.cache + '/pipelines')[2]}, {e[0] for e in manifest(to + '/pipelines')[2]}
        if not old <= new: raise SystemExit(f'{len(old - new)} pipelines of the present cache are missing in the new one')
        if self.stop: return
        want = {x[5] for c in self.names('chunks') for x in items(f'{O}/chunks/{c}.xnw')}; got = set(); refused = set()   # every single one: the game's reports name what it built
        for p in self.parts():
            for f in glob.glob(glob.escape(p) + '/precompile.*.xnw.manifest.json'):
                j = read(f); got.update(map(bytes.fromhex, j.get('compiled', []))); refused.update(bytes.fromhex(x if isinstance(x, str) else x['key']) for k in ('refused', 'failed') for x in j.get(k, []))
            left = {e[0] for e in manifest(p + '/pipelines')[2]} - new if os.path.exists(p + '/pipelines/manifest') else ()
            if left: raise SystemExit(f'{len(left)} new pipelines did not get into the new cache')
        silent = want - got - refused
        for c in self.names('done') if silent else ():   # "Continue" builds these pieces again
            if silent & {x[5] for x in items(f'{O}/chunks/{c}.xnw')}: os.unlink(f'{O}/done/{c}')
        if silent: raise SystemExit(f'{len(silent)} shaders were skipped without a word, the first: {min(silent).hex()}')
        name = sorted(self.names('chunks'))[-1]; log = f'{O}/log/check.log'   # the last piece once more: nothing may be left to build
        with open(log, 'wb') as f:
            subprocess.run([self.exe, '--precompile', f'{O}/chunks/{name}.xnw', '--jobs', '4', '--cache', to, *(['--shader-pack', self.pack] if self.pack else []), '--hw-rt', self.rt], env=dict(E, **self.env, XNATIVE_CACHE_REPACK='0'), stdout=f, stderr=f, stdin=subprocess.DEVNULL)
        m = re.search(r'archive_hits=(\d+) cold=(\d+)', open(log, 'rb').read().decode('utf-8', 'replace')); lost = sum(read(f'{O}/done/{d}').get('failed', 0) for d in self.names('done'))
        if not m or not int(m[1]) or int(m[2]) > read(f'{O}/done/{name}').get('failed', 0): raise SystemExit(f'The check of the new shaders did not go through: {log}')
        t = to + '/built.keys.tmp'   # also what can't be built: it is not tried again
        with open(t, 'wb') as f: f.write(b''.join(sorted(compiled(to) | {x[5] for c in self.names('chunks') for x in items(f'{O}/chunks/{c}.xnw')}))); f.flush(); os.fsync(f.fileno())
        os.rename(t, to + '/built.keys')
        write(to + '/full.json', json.dumps({'version': NAME, 'pipelines': self.job['all'], 'failed': lost}))
        if not LIMIT or E.get('BUILD_ADOPT') == '1':
            write(POINTER, os.path.relpath(to, ROOT) + '\n')
        for p in self.parts(): shutil.rmtree(p)   # made here, everything in them is in the new cache
        if self.job['count'] >= 1000 and self.job['seconds']: write(O + '/speed.json', json.dumps({'speed': self.job['count'] / self.job['seconds']}))
        os.unlink(O + '/job.json')
        status(state='complete', done=self.job['count'], total=self.job['count'], pipelines=n, failed=lost, built=len(want & got), left=0, jobs=0, to=to)
    def run(self):
        s = {}
        try:
            if not self.prepare(): s = dict(state='complete', note='Every shader in the list was built already.')
            elif self.work() and not self.stop: self.check()
            if not s and read(STATUS).get('state') != 'complete': s = dict(state='stopped')
        except SystemExit as e: s = dict(state='failed', note=str(e))
        except Exception as e: s = dict(state='failed', note=f'{type(e).__name__}: {e}')
        finally:
            for k in self.kids:
                if k['p'].poll() is None: k['p'].terminate()
            for k in self.kids: k['p'].wait()
        if s: status(jobs=0, left=0, pid=0, **s)
        return 1 if s.get('state') == 'failed' else 0

def queue(*a): return None if ALONE else subprocess.run([sys.executable, '-B', ROOT + '/tools/bench/xn_queue.py', *a], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
def release():
    p = ROOT + '/runs/queue/paused'
    if not ALONE and os.path.exists(p) and open(p).read().strip() == WHY: queue('resume')
def main():
    what = sys.argv[1] if len(sys.argv) > 1 else ''
    if what in ('stop', 'start') and not running(): release()   # the Mac went off during a build: nobody else takes the pause of the queue back
    if what in ('count', 'plan', 'start') and not (what == 'start' and running()):   # what can't be found is said before anything starts
        try: p = plan()
        except SystemExit as e: print(json.dumps({'error': str(e)})); return 1
    if what == 'count': print(json.dumps(count(p[1])))
    elif what == 'plan': print(json.dumps(dict(zip(('program', 'cache', 'pack', 'env', 'root', 'hw_rt', 'pack_list'), p), new=f'{CACHES}/{NAME}-full{split(p[1])[1]}', pointer=POINTER, state=O), indent=1))
    elif what == 'status': print(json.dumps(dict(read(STATUS), running=bool(running()))))
    elif what == 'stop':
        if p := running():
            if p > 1: os.kill(p, signal.SIGTERM)
            for _ in range(240):
                if not running(): break
                time.sleep(0.5)
            else: print('still stopping'); return 1
        print('stopped')
    elif what == 'start':   # returns at once; the build goes on when the launcher is closed
        if running(): print('it is already running'); return 0
        os.makedirs(O, exist_ok=True); status(state='waiting', note='', pid=0)
        with open(O + '/build.log', 'ab') as log: subprocess.Popen([sys.executable, '-B', os.path.abspath(__file__), '_hold'], stdout=log, stderr=log, stdin=subprocess.DEVNULL, start_new_session=True)
        for _ in range(100):
            if running(): return 0
            time.sleep(0.05)
        print(json.dumps({'error': f'The build did not start: {O}/build.log'})); return 1
    elif what == '_hold':   # stays in front of the worker, so that the queue goes on even if that one crashes
        f = open(O + '/lock', 'a+')
        try: fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError: return 0
        f.truncate(0); f.write(str(os.getpid())); f.flush()
        kid = None; ended = []
        signal.signal(signal.SIGTERM, lambda *_: (ended.append(1), kid and kid.poll() is None and os.kill(kid.pid, signal.SIGTERM)))
        paused = os.path.exists(ROOT + '/runs/queue/paused')
        if not ALONE and not paused: queue('pause', WHY)
        subprocess.Popen(['/usr/bin/caffeinate', '-i', '-w', str(os.getpid())])
        cmd = [sys.executable, '-B', os.path.abspath(__file__), '_work']
        try:
            if not ended: kid = subprocess.Popen(cmd if ALONE else [sys.executable, '-I', '-B', ROOT + '/runs/bin/xn_lock.py', 'bench', '--', *cmd]); r = kid.wait()
            s = read(STATUS)
            if s.get('state') not in ('complete', 'stopped', 'failed'): status(state='stopped' if ended else 'failed', pid=0, jobs=0, left=0, note='' if ended else 'The build ended unexpectedly. What is finished is kept.')
        finally: release()
    elif what == '_work':
        try: b = Build()
        except SystemExit as e: status(state='failed', note=str(e), jobs=0, left=0, pid=0); return 1
        return b.run()
    else: print(__doc__.split('\n')[0]); return 2
    return 0
if __name__ == '__main__': sys.exit(main())
