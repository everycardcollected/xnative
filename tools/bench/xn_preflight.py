#!/usr/bin/env python3
"""xn_preflight.py [--add] -- COMMAND ...

Inspect the job in its own working directory and environment. Never source a
wrapper or run a job command. Only the system syntax parsers and the installed
scene parser run. A check yields (severity, explanation). Files, space and
builds may change while a job waits. --add leaves those as warnings.
"""
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
# The old installed program reads a file. The new one also checks control
# commands when reading from stdin. Neither comes from the job environment.
PARSERS = [(HERE/'scene_check', '-'), (ROOT/'runs/research/torture/scene_check', '/dev/stdin')]
WARN, START, ADD = range(3)
ASSIGN = re.compile(r'([a-zA-Z_]\w*)=(.*)', re.S)
SHELLS = ('bash', 'sh', 'zsh')
PYTHON = re.compile(r'python(?:\d+(?:\.\d+)*)?')


def path(base, word):
    return Path(os.path.abspath(base / word))


def linked(p):
    return any(d.name in ('data', 'build') and d.is_symlink() for d in reversed((p, *p.parents)))


VARIABLE = re.compile(r'\$\{(\w+)(?::-([^{}]*))?\}|\$([a-zA-Z_]\w*|\d)')


def expand(word, env):
    """Shell expansion does not expand dollar signs in the value again."""
    def replace(m):
        name = m[1] or m[3]
        if m[2] is not None and not env.get(name):
            return expand(m[2], env)
        return env.get(name, m[0])
    return VARIABLE.sub(replace, word)


# gap-rules-iso2. Keep quotes until after expansion. Only unquoted variable
# values split into fields, and assignments always keep the complete value.
TOKEN = re.compile(r"""'[^']*'|"(?:[^"\\]|\\.)*"|\\.|\$\{[^{}]*\}|[^\s'"\\$]+|\$\w*|\s+""")


def shell_words(part, env, split=True):
    if '$(' in part or '`' in part:
        return None
    words, field, prefix = [], None, True
    pos = 0
    for token in TOKEN.finditer(part+' '):
        if pos != token.start():
            return None
        pos = token.end()
        s = token[0]
        if s.isspace():
            if field is not None:
                words.append(field)
                if not ASSIGN.fullmatch(field) and field != 'export':
                    prefix = False
                field = None
            continue
        if field is None and s.startswith('#'):
            break
        if s.startswith("'"):
            s = s[1:-1]
        elif s.startswith('"'):
            s = expand(s[1:-1], env)
        elif s.startswith('\\'):
            s = s[1:]
        elif s.startswith('$'):
            s = expand(s, env)
            if split and not (prefix and ASSIGN.match(field or '')):
                for chunk in re.split(r'([ \t\n]+)', s):
                    if chunk and chunk.isspace():
                        if field is not None:
                            words.append(field)
                            field = None
                    elif chunk:
                        field = (field or '') + chunk
                continue
        field = (field or '') + s
    return words


def shell_parts(line):
    """Leave quoted text and the body of a refusal guard intact."""
    start = depth = 0
    for m in re.finditer(r"""'[^']*'|"(?:[^"\\]|\\.)*"|\\.|[{};]|(?<!\S)#""", line):
        if m[0] == '#':
            line = line[:m.start()]
            break
        if m[0] == '{':
            depth += 1
        if m[0] == '}':
            depth -= 1
        if m[0] == ';' and not depth:
            yield line[start:m.start()].strip()
            start = m.end()
    yield line[start:].strip()


def literal(s):
    return s and not re.search(r'[$`*?\[~\n]', s)


def options(args, key):
    for i, a in enumerate(args):
        if a == '--':
            break
        if a == key and i+1 < len(args):
            yield args[i+1]
        if a.startswith(key+'='):
            yield a[len(key)+1:]


class Job:
    def __init__(self, words, cwd, env, deadline, depth=0):
        self.cwd, self.env, self.deadline, self.depth = cwd, env.copy(), deadline, depth
        self.words = list(words)
        self.dirs = {cwd, ROOT}
        self.supplied = {}
        self.body = self.shell = self.name = ''
        self.args = []
        self.scenes = {}

    def run(self, cmd, data):
        return subprocess.run(cmd, input=data, capture_output=True, timeout=max(.01, self.deadline-time.monotonic()),
                              env={'PATH': '/usr/bin:/bin', 'LC_ALL': 'C'})


# lamp-gpu1 and soot-round3. A script given to an interpreter needs read
# permission. A program invoked directly also needs execute permission.
def program(j):
    missing = START if j.depth else ADD   # the job's own script is refused when it is filed, unless --after says that another job may make it
    words = j.words[:]
    while words and words[0] in ('env', '/usr/bin/env'):
        if not shutil.which(words.pop(0)):
            yield missing, 'env is missing or not executable'
        if words and words[0] == '-i':
            j.env.clear()
            words.pop(0)
        if words and words[0] == '--':
            words.pop(0)
        if words and words[0].startswith('-'):
            return
        while words and (m := ASSIGN.fullmatch(words[0])):
            j.env[m[1]] = m[2]
            words.pop(0)
    j.supplied = {k: j.env.get(k, '') for k in ('TREE', 'CACHE', 'PROG', 'LIST')}
    if not words:
        return
    exe = words.pop(0)
    if not literal(exe) or exe in (':', 'cd', 'exit', 'export', 'read', 'source', 'umask', 'wait'):
        return
    if j.depth and (ASSIGN.match(exe) or re.search(r'[(){};<>|&^]', exe)):
        return
    if '/' in exe:
        file = path(j.cwd, exe)
        if linked(file):
            return
    else:
        folders = [path(j.cwd, d) for d in j.env.get('PATH', os.defpath).split(os.pathsep)]
        search = os.pathsep.join(str(d) for d in folders if not linked(d))
        found = shutil.which(exe, path=search)
        if not found and any(not literal(str(d)) or linked(d) for d in folders):
            return
        file = Path(found) if found else None
    if not file or not file.is_file() or not os.access(file, os.X_OK):
        yield missing, f'{exe} is missing or not executable'
        return
    interp = Path(exe).name
    if interp in SHELLS or PYTHON.fullmatch(interp):
        j.shell = interp if interp in SHELLS else 'python'
        while words and words[0].startswith('-'):
            flag = words.pop(0)
            if flag == '--':
                break
            if flag in ('-m', '-') or flag == '-s' and j.shell != 'python' or flag.startswith('--'):
                return
            if flag in ('-h', '-V', '-VV') or flag.startswith(('-m', '-c')) and len(flag)>2:
                return
            if 'c' in flag and words:
                j.name, j.body = '-c', words.pop(0)
                j.args = words[1:] if j.shell in SHELLS else words
                return
            if flag in ('-W', '-X', '-o', '-O') and words and (j.shell != 'python' or flag in ('-W','-X')):
                words.pop(0)
        if not words or not literal(words[0]):
            return
        script = words.pop(0)
        file = path(j.cwd, script)
        if linked(file):
            return
        if file == Path('/dev/null') or (j.depth and re.search(r'[()<>|;]', str(file))):
            return
        if file.exists() and not file.is_file() and not file.is_dir():
            return
        if j.shell == 'python' and (file.is_dir() or file.is_file() and file.suffix in ('.zip', '.pyz')):
            return
        if j.shell in SHELLS and not file.exists() and '/' not in script:
            for folder in j.env.get('PATH', os.defpath).split(os.pathsep):
                candidate = path(j.cwd, folder)/script
                if linked(candidate) or candidate.is_file():
                    return
        if not file.is_file() or not os.access(file, os.R_OK):
            yield missing, f'{file} is missing or unreadable'
            return
    j.name, j.args = str(file), words
    with file.open('rb') as f:
        header = f.read(256)
        if not j.shell:
            first = header.split(b'\n', 1)[0].decode(errors='replace')
            if first.startswith('#!'):
                shebang = first[2:].strip().split()
                if shebang and shebang[0].startswith('/'):
                    target = Path(shebang[0])
                    if not linked(target) and not os.access(target, os.X_OK):
                        yield missing, f'{file} needs {target}, which is missing or not executable'
                kind = re.search(r'\b(bash|zsh|sh|python[.\d]*)\b', first)
                if kind:
                    j.shell = 'python' if kind[1].startswith('python') else kind[1]
            elif file.suffix == '.sh':
                j.shell = 'bash'
            if not j.shell:
                return
        if file.stat().st_size > 1024*1024:
            yield WARN, f'{file} is too large to check'
            return
        j.body = (header + f.read(1024*1024)).decode(errors='surrogateescape')


# rays-cut-18-1 through -6. Bash accepts some zsh substitutions under -n.
def syntax(j):
    if not j.body:
        return
    data = j.body.encode(errors='surrogateescape')
    if j.shell == 'python':
        try:
            compile(data, j.name, 'exec')
        except (SyntaxError, ValueError) as e:
            yield ADD, f'{j.name}: {e}'
    else:
        shell = ['/bin/zsh', '-fn'] if j.shell == 'zsh' else ['/bin/bash', '--noprofile', '--norc', '-n']
        r = j.run(shell, data)
        if r.returncode == 2 or (j.shell == 'zsh' and r.returncode == 1):
            yield ADD, f'{j.name}: {r.stderr.decode(errors="replace")[:300]}'
        if j.shell == 'bash' and re.search(r'(?m)^[^#\n]*\$\{=\w+\}', j.body):
            yield WARN, f'{j.name}: bash may reject a zsh substitution like ${{=q}}'


# soot-road-1 (not built), gap-hits-bbsafe (missing input), fglate-3.
def inputs(j):
    if j.depth:
        return  # A wrapper may set these names for its own outputs.
    for a in j.args:
        if (m := ASSIGN.fullmatch(a)) and m[1] in j.supplied:
            j.supplied[m[1]] = m[2]
    for k, value in j.supplied.items():
        if not literal(value):
            continue
        # rays-rec-14 started inside the worktree and changed to the root.
        # Wrappers can also create inputs, or use an interpreter for PROG.
        paths = {path(d, value) for d in j.dirs}
        # Some jobs use an explicit root prefix without changing directory.
        for m in re.finditer(r'\$\{?(\w+)\}?/\$\{?'+k+r'\b', j.body):
            base = j.env.get(m[1])
            if literal(base) and os.path.isabs(base):
                paths.add(path(Path(base), value))
        if any(linked(p) or p.exists() for p in paths):
            continue
        if re.search(r'(?m)^[^#\n]*\b(mkdir|touch|cp|mv|install)\b[^\n]*\$\{?' + k + r'\b', j.body):
            continue
        if k == 'CACHE' and 'play_of' in j.body:
            continue
        yield WARN, f'{k}={value} is missing'
    if j.name.endswith('/xn_bench.py') and j.args[:1] == ['run']:
        for value in options(j.args, '--bin'):
            p = path(j.cwd, value)
            if literal(value) and not linked(p) and (not p.is_file() or not os.access(p, os.X_OK)):
                yield START, f'{p} is missing or not executable'


# yard-20h, yard-20p and yard-20x. yard_read.py called int(base) only
# when looking back through previous results, so this remains a warning.
def tags(j):
    if j.name.endswith('/yard-30.sh') and j.args and re.fullmatch(r'\d+\D\w*', j.args[0]):
        yield WARN, f'yard_read.py may need a numeric version instead of {j.args[0]}'
    if j.name.endswith('/xn_bench.py') and j.args[:1] == ['run'] and len(j.args) > 1:
        p = Path(j.env.get('XN_QUEUE_BENCH', ROOT/'runs/bench')) / j.args[1] / 'log.txt'
        if not linked(p) and p.exists():
            yield ADD, f'tag {j.args[1]} was used ({p})'
    if j.name.endswith('/probefly.py') and j.args:
        p = j.cwd/'runs/bench'/j.args[0]
        if not linked(p) and p.exists():
            yield WARN, f'{p} exists, probefly.py refused a used tag in probe-1'


# probe-1. Only a refusal in the script makes an existing folder fatal.
def used(j, line, level):
    m = re.match(r'''\[\s+-e\s+("[^"]+"|'[^']+'|\S+)\s+\]\s*&&\s*\{\s*echo\s+[^;]*tag [^;]*was used[^;]*;\s*exit\s+[1-9]''', line)
    if m:
        names = shell_words(m[1], j.env)
        if names and len(names) == 1 and literal(names[0]):
            p = path(j.cwd, names[0])
            if not linked(p) and p.exists():
                yield min(level, ADD), f'tag was used, {p} already exists'


# soot-road-1. Some wrappers check the launcher and exit before calling it.
def required_path(j, part, level):
    m = re.match(r"""\[\s+(!\s+)?-([xefdr])\s+("[^"]+"|[^ ]+)\s+\]\s*(\|\||&&)\s*(?:\{[^}]*?;\s*)?exit\s+[1-9]""", part)
    if not m or bool(m[1]) != (m[4] == '&&'):
        return
    names = shell_words(m[3], j.env)
    if not names or len(names) != 1 or not literal(names[0]):
        return
    p = path(j.cwd, names[0])
    if linked(p):
        return
    tests = {'e': p.exists, 'f': p.is_file, 'd': p.is_dir,
             'x': lambda: os.access(p, os.X_OK), 'r': lambda: os.access(p, os.R_OK)}
    if not tests[m[2]]():
        yield min(START, level), f'{p} fails the required -{m[2]} check'


# film-3. Only use a limit tied to a free-space test and a refusal.
def disk(j, line, level):
    if not line.startswith(('[', 'if ', '((')) or 'exit' not in line or not re.search(r'free|space|disk|df\b', line, re.I):
        return
    m = re.search(r'(?:-lt|-ge|-le|-gt|<|>=)\s*["\']?(\d+)\b', expand(line, j.env))
    if not m:
        return
    size = int(m[1])
    unit = re.search(r'\b([KMG])i?B\b', line, re.I)
    df = re.search(r'\bdf\s+(-[a-zA-Z]+)\s+([^ |;)]+)', j.body)
    if not unit and not df:
        return
    key = df[1][-1].upper() if df else unit[1].upper()
    if df and unit and unit[1].upper() != key:
        level = WARN
        key = unit[1].upper()
    if key not in ('K','M','G'):
        return
    target = expand(df[2].strip('"'), j.env) if df else '.'
    if not literal(target):
        return
    p = path(j.cwd, target)
    if linked(p):
        return
    if '-gt' in line or '-le' in line:
        size += 1
    free = shutil.disk_usage(p).free // (1024 ** (' KMG'.index(key)))
    if free < size:
        exact = re.search(r'(-l[te]\s+\d+\s*\]+\s*&&|-g[et]\s+\d+\s*\]+\s*\|\|)', expand(line, j.env))
        # Only a direct reading of the available column proves the units.
        source = re.match(r'\[\s+"?\$\{?(\w+)', line)
        if not source or not re.search(r'\bexit\s+[1-9]', line):
            level = WARN
        elif not re.search(r'(?m)^\s*'+source[1]+r"""=\$\(df\s+-[gkm]\s+[^|;]+\|\s*awk\s+'[^']*\{\s*print\s+\$4\s*\}'\s*\)""", j.body):
            level = WARN
        yield min(level, START) if exact and df else WARN, f'{p} has {free} {key}B free, script asks for {size} {key}B'


# np-1h. Compare exactly the two files passed to cmp, never an arbitrary
# version from another flight.
def shaders(j, line, level):
    if 'gpuc_build_id.h' not in line or not re.match(r'(?:/usr/bin/)?cmp\s', line):
        return
    m = re.search(r'\bcmp\s+(?:-s\s+)?(\S*gpuc_build_id.h"?)\s+(\S*gpuc_build_id.h"?)', line)
    if not m:
        return
    files = [expand(w.strip('"'), j.env) for w in m.groups()]
    if not all(map(literal, files)):
        return
    a, b = [path(j.cwd, w) for w in files]
    if linked(a) or linked(b):
        return
    error = min(level, START) if re.match(r'\s*(?:&&\s*\[.*?\]\s*)?\|\|\s*(?:\{[^}]*?;\s*)?exit\s+[1-9]', line[m.end():]) else WARN
    if not a.is_file() or not b.is_file():
        yield error, f'missing shader id file {a if not a.is_file() else b}'
    elif a.read_bytes() != b.read_bytes():
        yield error, f'other shader ids in {a} and {b}'


# lamp-gpu1, redstone-comb2 and soot-round3. Follow simple calls only.
# A program inside a conditional or after a build may never be needed.
def wrapper(j):
    if j.shell not in SHELLS:
        return
    j.env.update({str(i): a for i, a in enumerate([j.name, *j.args])})
    j.env['PWD'] = str(j.cwd)
    level = ADD
    body = j.body.replace('\\\n', ' ')
    # Join the short echo-and-exit guards that span several lines.
    guard = r'(\][ \t]*(?:&&|\|\|)\s*\{)\s*(echo [^;\n]*)[;\n]\s*(exit \d+)[;\n]\s*\}'
    body = re.sub(guard, r'\1 \2; \3; }', body)
    for line in body.splitlines():
        if time.monotonic() > j.deadline:
            raise TimeoutError()
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        if '<<' in line:
            # A here document can contain arbitrary shell-looking data.
            return
        if line.startswith('if [ -n "$TREE" ]; then ') and line.endswith('fi'):
            if not j.env.get('TREE'):
                continue
            line = line.split('then ', 1)[1]
        elif line.startswith(('if ', 'case ', 'for ', 'while ', 'function ')) or '()' in line:
            level = WARN
        for part in shell_parts(line):
            if not part:
                continue
            if part.startswith(('if ', 'then ', 'for ', 'case ', 'while ', 'until ', 'else ', 'function ')):
                level = WARN
            required = level
            if any(v and not os.path.isabs(v) and re.search(r'\$\{?'+k+r'\b', part)
                   for k,v in j.supplied.items()):
                required = WARN
            for check in (used, required_path, disk, shaders):
                yield from check(j, part, required)
            words = shell_words(part, j.env, j.shell != 'zsh')
            if words is None:
                # Do not parse data inside a substitution as another command.
                if part.startswith('cd '):
                    level = WARN
                continue
            if not words:
                continue
            local = j.env.copy()
            if words[0] == 'export':
                words.pop(0)
            while words and (m := ASSIGN.fullmatch(words[0])):
                local[m[1]] = m[2]
                words.pop(0)
            if not words:
                j.env = local
                continue
            args = words
            exe = args[0]
            while exe == 'cd' and len(args)>1:
                if args[1] == '--':
                    args.pop(1)
                if len(args)>1 and literal(args[1]) and not args[1].startswith('-'):
                    j.cwd = path(j.cwd, args[1])
                    j.env['PWD'] = str(j.cwd)
                    j.dirs.add(j.cwd)
                    local['PWD'] = str(j.cwd)
                else:
                    level = WARN
                if len(args)>3 and args[2] == '&&':
                    args, exe = args[3:], args[3]
                else:
                    break
            if exe == 'cd':
                continue
            if exe in ('make', 'mv', 'cp', 'touch', 'install', 'chmod', 'clang', 'clang++', 'exit', 'return', 'shift', 'source', '.', 'eval', 'read', 'rm', 'unset'):
                level = WARN
            if exe == 'play_of' and 'version-$v' in j.body and local.get('v'):
                j.env['V'] = 'version-' + local['v']
            if exe in ('exec', 'command') and len(args)>1:
                args, exe = args[1:], args[1]
            if not literal(exe) or exe.startswith(('#','[','{')):
                continue
            if Path(exe).name in ('scene_ok.sh', 'pair_check.sh', 'scene_check') and len(args)>1:
                remember(j, args[1], min(required, level))
            if j.depth >= 3:
                continue
            required = min(required, level)
            if 'IFS' in local or j.shell == 'zsh' and '$' in part:
                required = WARN
            while args:
                cut = next((i for i, word in enumerate(args) if word in ('&&','||','|','&')), len(args))
                call = args[:cut]
                if args[cut:cut+1] == ['||']:
                    fallback = args[cut+1:]
                    if not fallback or fallback[0] != 'exit' or fallback[1:2] == ['0']:
                        required = WARN
                if call and not ASSIGN.match(call[0]) and ('/' in call[0] or call[0] in SHELLS or PYTHON.fullmatch(call[0])):
                    child = Job(call, j.cwd, local, j.deadline, j.depth+1)
                    child.dirs = j.dirs
                    for severity, reason in inspect(child):
                        yield min(required, severity), reason
                args = args[cut+1:]
                required = WARN


def remember(j, word, level, bench=False):
    if not literal(word):
        return
    p = path(j.cwd, word)
    choices = [p, Path(str(p)+'.txt'), j.cwd/'runs/winmac-gap'/f'{word}.txt', HERE/'scenes'/f'{word}.txt']
    if bench:
        choices = [Path(j.name).parent/'scenes'/f'{word}.txt']
    for candidate in choices:
        if not linked(candidate) and candidate.is_file():
            j.scenes[candidate] = max(j.scenes.get(candidate, WARN), min(level, START))
            return
    if bench:
        j.scenes[choices[0]] = START


# rays-rec-10 and sky-reads-3. Source can differ from the binary, so
# a missing switch in the source is only evidence to look at the build.
def switches(j, scene, lines):
    names = {parts[1] for line in lines if len(parts := line.split()) == 3 and parts[0] == b'set'}
    if not names:
        return
    tree = j.env.get('TREE')
    source = (path(j.cwd, tree) if literal(tree) else ROOT) / 'src/app/xnative_control.inc'
    if linked(source) or not source.is_file():
        return
    text = source.read_bytes()
    for key in sorted(names):
        if not key.startswith((b'GFX_', b'HUD_')) and b'"'+key+b'"' not in text:
            yield WARN, f'{scene}: {key.decode(errors="replace")} is not in {source}, check the chosen build'


# mega-strokes-1, ray-block-1 and pair-tiles4. The game handles roll and
# join before its scene parser, as in pair_check.sh. Do not run SCENE_CHECK
# or a checker supplied by the job. Switch registration depends on the build.
def scenes(j):
    if Path(j.name).name in ('scene_ok.sh', 'pair_check.sh', 'scene_check') and j.args:
        remember(j, j.args[0], START)
    if not j.depth and j.env.get('SCENE'):
        remember(j, j.env['SCENE'], WARN)
    for word in options(j.args, '--scene'):
        bench = j.name.endswith('/xn_bench.py') and j.args[:1] == ['run']
        remember(j, word, START if bench else WARN, bench)
    if j.name.endswith('/pair.sh') and j.args:
        remember(j, 'pair-'+j.args[0], WARN)
    for word in j.args:
        # A redirected report like picture-6/long.txt can start with "scene".
        if word.endswith('.scene') and '=' not in word:
            remember(j, word, WARN)
    for p, level in j.scenes.items():
        if linked(p):
            continue
        if not p.is_file():
            yield level, f'missing scene {p}'
            continue
        if p.stat().st_size > 1024*1024:
            yield WARN, f'{p} is too large to check'
            continue
        lines = p.read_bytes().splitlines()
        yield from switches(j, p, lines)
        commands = [l.strip() for l in lines if l.strip() and not l.lstrip().startswith(b'#')]
        if 'does not end with quit' in j.body and commands[-1:] != [b'quit']:
            yield level, f'{p} does not end with quit'
        for i, line in enumerate(lines, 1):
            if len(line) >= 255 or (('pair_check.sh' in j.body or j.name.endswith('/pair_check.sh')) and len(line) > 250):
                yield level, f'{p} line {i} is too long'
            if line.strip() == b'scene roll':
                lines[i-1] = b'scene play'
            if line.strip() == b'scene join':
                lines[i-1] = b'wait 1'
        parser = next(((f, arg) for f, arg in PARSERS if f.is_file() and os.access(f, os.X_OK)), None)
        if parser:
            r = j.run(parser, b'\n'.join(lines)+b'\n')
            if r.returncode == 1 and b'the game would refuse' in r.stdout:
                for msg in r.stdout.decode(errors='replace').splitlines()[:5]:
                    yield level, f'{p} {msg}'
            elif r.returncode:
                yield WARN, f'could not check {p}'
        else:
            yield WARN, f'no scene_check installed for {p}'


CHECKS = [program, syntax, tags, wrapper, inputs, scenes]


def inspect(j):
    for check in CHECKS:
        if time.monotonic() > j.deadline:
            raise TimeoutError()
        try:
            yield from check(j)
        except (TimeoutError, subprocess.TimeoutExpired):
            raise TimeoutError() from None
        except (OSError, ValueError, subprocess.SubprocessError) as e:
            yield WARN, f'{check.__name__} could not check {j.name}: {e}'


def main(argv):
    adding = argv[:1] == ['--add']
    if adding:
        argv = argv[1:]
    if len(argv)<2 or argv[0] != '--':
        print('usage: xn_preflight.py [--add] -- command ...', file=sys.stderr)
        return 2
    findings = {}
    try:
        for severity, reason in inspect(Job(argv[1:], Path.cwd(), os.environ, time.monotonic()+1.5)):
            msg = ' '.join(reason.splitlines())[:500]
            findings[msg] = max(findings.get(msg, WARN), severity)
    except TimeoutError:
        print('look at: preflight ran out of time')
        return 0
    fail = False
    for msg, severity in findings.items():
        bad = severity >= (ADD if adding else START)
        print('would fail:' if bad else 'look at:', msg)
        fail |= bad
    return int(fail)


def expired(signum, frame):
    raise TimeoutError()


if __name__ == '__main__':
    signal.signal(signal.SIGALRM, expired)
    signal.setitimer(signal.ITIMER_REAL, 1.65)
    sys.exit(main(sys.argv[1:]))
