"""What a run was: the machine, the build, every flag and setting, what was really drawn. Read by itself while and after the game runs (usage.py), for any game; "unknown" where a thing cannot be read.
Nothing private goes into it: no user, host or serial number, and of a path only its last part."""
import ctypes as C, ctypes.util, hashlib, json, os, pwd, re, shutil, subprocess, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
FAMILY = re.compile(r"^(XNATIVE_|WINMAC_|WINE|MTL_|METAL_|MVK_|DXMT_|DXVK_|D3DM_|ROSETTA_|DYLD_|RAYS$|BRIDGE_|RUST_LOG$|MallocNano)")   # variables that can change how a game runs
SECRET = re.compile(r"KEY$|TOKEN|SECRET|PASSW|COOKIE", re.I)


def out(*c):
    try: return subprocess.run(c, capture_output=True, text=True, errors="replace", timeout=60).stdout.strip()
    except (OSError, subprocess.TimeoutExpired): return ""


def logins():
    """Login names of whoever runs this and of whoever owns these files: a job of a queue may run as "root", which names nobody and is a word of every web page."""
    names = {os.environ.get("USER"), os.environ.get("LOGNAME")}
    for uid in (os.getuid(), HERE.stat().st_uid):
        try: names.add(pwd.getpwuid(uid).pw_name)
        except KeyError: pass
    return names - {None, "", "root"}


def plain(s):
    """A text without the way to a file: /a/b/c.txt and Z:\\a\\b\\c.txt become c.txt."""
    name = lambda p: re.split(r"[\\/]", p.rstrip("\\/"))[-1]
    if re.match(r"(?:[A-Za-z]:[\\/]|/)\S", s) and "\n" not in s and not re.search(r"[=:,;]\S*/", s[3:]): s = name(s)      # all of it is one path, which may hold spaces
    else: s = re.sub(r"(?:(?<![\w])[A-Za-z]:[\\/]|(?<![\w.])[/~])[^\s:,;'\"=]*", lambda m: name(m[0]), s)
    for u in logins():
        if len(u) > 2: s = re.sub(rf"\b{re.escape(u)}\b", "user", s)
    return s


def display():
    """Refresh rate of the main display in Hz, as the system has it set now."""
    try:
        g = C.CDLL("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics"); g.CGDisplayCopyDisplayMode.restype = C.c_void_p; g.CGDisplayModeGetRefreshRate.restype = C.c_double; g.CGDisplayModeGetRefreshRate.argtypes = [C.c_void_p]
        return round(g.CGDisplayModeGetRefreshRate(g.CGDisplayCopyDisplayMode(g.CGMainDisplayID())))
    except (OSError, AttributeError): return None


def machine():
    h, d, pm = out("system_profiler", "SPHardwareDataType"), out("system_profiler", "SPDisplaysDataType"), out("pmset", "-g"); get = lambda p, s, n="unknown": (re.search(p, s) or [0, n])[1]
    mode = {"0": "automatic", "1": "low power", "2": "high power"}.get(get(r"powermode\s+(\d)", pm, get(r"lowpowermode\s+(\d)", pm)), "unknown"); hz = display(); disk = shutil.disk_usage(HERE)
    cores = get(r"Total Number of Cores: (\d+)", d); mem = int(out("sysctl", "-n", "hw.memsize") or 0)
    return {"Mac": f"{get(r'Model Name: (.+)', h)} ({out('sysctl', '-n', 'hw.model') or 'unknown'})", "Chip": out("sysctl", "-n", "machdep.cpu.brand_string") or "unknown", "CPU cores": get(r"Total Number of Cores: (.+)", h), "GPU cores": cores,
            "Memory": f"{mem / 2**30:.0f} GB", "macOS": f"{out('sw_vers', '-productVersion')} ({out('sw_vers', '-buildVersion')})", "Display": f"{get(r'Resolution: (.+)', d)}, " + (f"up to {hz} Hz" if hz else "refresh rate unknown"),
            "Power": "mains" if "AC Power" in out("pmset", "-g", "batt") else "battery", "Power mode": mode, "Free disk space": f"{disk.free / 1e9:.0f} GB of {disk.total / 1e9:.0f} GB"}


def program(pid):
    """(path of the program, its arguments, its environment) of a running process of this user."""
    lib = C.CDLL(ctypes.util.find_library("c")); mib = (C.c_int * 3)(1, 49, pid); n = C.c_size_t(1 << 20); b = C.create_string_buffer(n.value)   # KERN_PROCARGS2
    if lib.sysctl(mib, 3, b, C.byref(n), None, C.c_size_t(0)): return None
    raw = b.raw[:n.value]; count = int.from_bytes(raw[:4], "little"); path, _, rest = raw[4:].partition(b"\0"); parts = rest.lstrip(b"\0").split(b"\0"); s = lambda x: x.decode(errors="replace")
    env = {}
    for e in parts[count:]:
        k, eq, v = s(e).partition("=")
        if eq and k: env.setdefault(k, v)
    return s(path), [s(p) for p in parts[:count]], env


def here(p):
    """A path in a Windows game's words, on this Mac."""
    return Path(re.sub(r"^[Zz]:", "", p).replace("\\", "/")) if re.match(r"^[Zz]:\\", p) else Path(p)


def commit_of(files):
    """(commit, uncommitted changes, program) of the first file that lies in a source tree or beside a COMMIT file."""
    for f in files:
        f = here(f)
        if not f.is_file(): continue
        for d in f.parents:
            if (d / "COMMIT").is_file(): return (d / "COMMIT").read_text().strip()[:40], "unknown (a kept copy of a build)", f
            if (d / ".git").exists():
                n = len([l for l in out("git", "-C", str(d), "status", "--porcelain", "--untracked-files=no").splitlines()])
                return out("git", "-C", str(d), "rev-parse", "HEAD"), f"{n} changed files" if n else "none", f
    return "unknown", "unknown", next((here(f) for f in files if here(f).is_file()), None)


def compiler(f):
    b = f.read_bytes(); m = re.search(rb"rustc version ([\d.]+[^\"\0)]{0,30}\)?)", b) or re.search(rb"(Apple clang version [\d.]+ \([\w.-]+\))", b); t = m[1].decode(errors="replace").strip() if m else "unknown"
    sdk = re.search(r"sdk ([\d.]+)", out("xcrun", "vtool", "-show-build", str(f))) if not f.suffix else None
    kind = "release" if "release" in f.parts else "debug" if "debug" in f.parts else "unknown"
    return {"Compiler": ("rustc " if m and b"rustc" in m[0] else "") + t + (f", macOS SDK {sdk[1]}" if sdk else ""), "Build type": kind, "Program": f"{f.name}, SHA-256 {hashlib.sha256(b).hexdigest()[:16]}"}


def short(v):
    """A long list as its start, its length and a check sum, so that two runs can still be compared."""
    return v if len(v) <= 120 else f"{v[:60]}... ({len(re.split('[,;]', v))} entries, SHA-256 {hashlib.sha256(v.encode()).hexdigest()[:12]})"


def last(p, text, n=None):
    m = re.findall(p, text, re.M); return m[-1] if m else n


def picture(log, args, env):
    """What was really drawn, from what the games themselves say while they run."""
    j = " ".join(args); r = last(r"ffxDispatch\(UPSCALE\).*?\((\d+x\d+) fmt.*?\((\d+x\d+) fmt", log) or last(r"first FSR 4 frame encoded (\d+x\d+) -> (\d+x\d+)", log) or last(r"\[FSR4\] mode=\S+ (\d+x\d+) -> (\d+x\d+)", log)
    fsr = last(r"\[FSR4\] mode=(\S+) \d", log) or (env.get("WINMAC_FSR4_MODE") if env.get("WINMAC_FSR4") == "1" else None)
    pick = choices(env).get("menu: frame_generation")      # the menu's file counts more than the flag (xnative_gfxmenu.inc)
    if "[FG_PACING] pairs=" in log or re.search(r"Frame Generation active|FG settle active|projected interpolation active", log): fg = "on"
    elif "frame generation not asked for" in log or env.get("WINMAC_METALFX_FG") == "0" or "--no-frame-gen" in j and (pick or "Off") == "Off": fg = "off"
    else: fg = "unknown"
    kind = "none" if fg == "off" else "unknown"
    if fg == "on":
        if re.search(r"FG settle active", log): kind = "WinMac's own, from the motion between two pictures"
        elif "projected interpolation active" in log: kind = "WinMac's own, from the motion between two pictures"
        elif "winmac_metal" in log: kind = "Apple MetalFX"
        elif "[Redstone]" in log and "ready" in log: kind = f"AMD {pick}" if pick and "Redstone" in pick else "AMD Redstone"
        elif pick and "Redstone" in pick: kind = f"unknown ({pick} was chosen but did not load)"
        elif pick or "--frame-gen" in j: kind = {"Apple": "Apple MetalFX", None: "Apple MetalFX", "Off": "Apple MetalFX"}.get(pick, pick)
    cap = env.get("WINMAC_FRAME_RATE") or last(r"--fps-cap (\d+)", j)
    return {"Drawn size": r[0] if r else "unknown", "Shown size": last(r"drawable=(\d+x\d+)", log) or (r[1] if r else "unknown"), "Upscaler": f"FSR 4 ({fsr})" if fsr else last(r"^setting: upscaler=(\S+)", log, "unknown"), "Frame generation": fg, "Kind of frame generation": kind,
            "Frame limit": f"{cap} FPS" if cap else "unknown", "Vsync": last(r"\bvsync[ =:]+(\w+)", log, "unknown"), "Console mode": env.get("XNATIVE_CONSOLE_MODE") or env.get("WINMAC_CONSOLE") or last(r"^setting: console=(\S+)", log) or "unknown"}


def shaders(log, args, env, text_after):
    pack = env.get("XNATIVE_SHADER_PACK") or (args[args.index("--shader-pack") + 1] if "--shader-pack" in args[:-1] else None); own = [env[k] for k in ("XNATIVE_MATCH_SHADERS", "XNATIVE_WIRE_SHADERS") if env.get(k) not in (None, "", "none")]
    if any(k.startswith("XNATIVE_") for k in env): kind = f"pack {plain(pack)}" if pack and pack != "none" else "our own, translated from the game"
    elif any(k.startswith("WINMAC_") for k in env): kind = "its own, translated from the game"
    else: kind = "unknown"
    c = [int(x) for x in re.findall(r"\[CACHE hb\].*? compiled=(\d+)", text_after)]; whole = re.findall(r"\[CACHE hb\].*? compiled=(\d+)", log); c = c or ([0] if whole and whole[-1] == "0" else []); w = re.findall(r"shader translated.*cached=false", text_after)
    return {"Shaders": kind + (", with " + ", ".join(plain(o) for o in own) if own else ""), "Shaders built while playing the route": "unknown" if not text_after else str(c[-1] - c[0]) if c else str(len(w)) if "WINMAC_CONSOLE" in env or "winmac" in log[:2000] else "unknown"}


def choices(env):
    """The graphics menu's choices, when they lie in a file of the kind "name = value"."""
    f = env.get("XNATIVE_GFX_FILE"); f = Path(f) if f else None; o = {}
    if f and f.is_file():
        for l in f.read_text(errors="replace").splitlines():
            k, eq, v = l.partition(" = ")
            if eq and not k.startswith(("#", "custom_")): o["menu: " + k.strip()] = plain(v.strip())
    return o


def game(files, env):
    """The game's own program and version, from the folder it was started from."""
    for f in list(files) + list(env.values()):
        f = here(f); f = f / "game_scarlett_master.exe" if f.is_dir() else f
        if f.name.endswith("_master.exe") and f.is_file():
            x = next((p for p in f.parent.iterdir() if p.name.lower() in ("appxmanifest.xml", "microsoftgame.config")), None); v = re.search(r'<Identity[^>]*?Version="([\d.]+)"', x.read_text(errors="replace"), re.S) if x else None
            return {"Game version": v[1] if v else "unknown", "Game program": f"SHA-256 {hashlib.sha256(f.read_bytes()).hexdigest()[:16]}"}
    return {"Game version": "unknown", "Game program": "unknown"}


def write(R, seen, log_path, started):
    """info.json, after the game has ended. seen: program() of the game while it ran, or None."""
    path, args, env = seen or ("", [], {}); logs = [p for p in sorted(Path(log_path).parent.glob("*")) if p.suffix in (".log", ".txt") and p.stat().st_size < 1 << 28 and p.name not in ("control.txt", "result.txt", "scene.txt")]
    text = re.sub(r"\x1b\[[0-9;]*m", "", "\n".join(p.read_text(errors="replace") for p in logs)); route = env.get("XNATIVE_CONTROL") or env.get("WINMAC_SCENE"); route = here(route) if route else None
    m = re.search(r"label warm\.drive\b", text); t = last(r"label warm\.drive .*?unix_ms=(\d+)", text)
    if t: stamp = time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(int(t) / 1000)); after = "\n".join(l for l in text.splitlines() if l[:4].isdigit() and l[:19] >= stamp)
    else: after = text[m.start():] if m else ""
    # a program in a source tree, then what the arguments name; a game started through Wine is the .exe behind it
    files = [a for a in args + list(env.values()) if a.lower().endswith(".exe") and not a.lower().endswith("_master.exe")] + [path]; commit, dirty, f = commit_of(files); said = last(r"^winmac: (v\S+ \([0-9a-f]+\))", text) or last(r"\bversion-(\d+)/build", " ".join(files))
    own = re.search(r"\(([0-9a-f]{7,40})\)", said or ""); commit += "" if not own or commit.startswith(own[1]) else f" in its folder now, but the program says {own[1]}"
    b = {"Version": said or "unknown", "Commit": commit, "Uncommitted changes": dirty, **(compiler(f) if f else {"Compiler": "unknown", "Build type": "unknown", "Program": "unknown"})}
    made = re.search(r"^CFLAGS\s*[:?]?=.*?(-O\w+)", out("git", "-C", str(f.parent), "show", f"{commit[:40]}:Makefile"), re.M) if f and re.match("[0-9a-f]{40}$", commit) else None
    if b["Build type"] == "unknown" and made: b["Build type"] = f"{made[1]} (the Makefile of this commit)"
    sav = env.get("XNATIVE_SAVE_DIR") or (args[args.index("--save-dir") + 1] if "--save-dir" in args[:-1] else None)
    g = {**game(args + [path] + re.findall(r"^setting: game=(\S+)", text, re.M), env), "Save": plain(sav) if sav else "unknown", "Route": f"SHA-256 {hashlib.sha256(b"\n".join(l for l in route.read_bytes().splitlines() if not l.startswith(b"#"))).hexdigest()[:16]}" if route and route.is_file() else "unknown"}
    flags = {**{k: plain(v) for k, v in sorted(env.items()) if FAMILY.match(k) and not SECRET.search(k)}, **choices(env)}
    for k, v in re.findall(r"^setting: (\w+)=(.*?)(?: \[[\w-]+\])?$", text, re.M): flags.setdefault("setting: " + k, plain(v))
    a = [x for x in (plain(x) for x in args[1:])]; pairs = {}
    for i, x in enumerate(a):
        if x.startswith("--"): pairs[x] = a[i + 1] if i + 1 < len(a) and not a[i + 1].startswith("--") and not a[i + 1].endswith(".exe") else "on"
    info = {"filmed": os.environ.get("GAUNTLET_FILMED") == "1", "date": time.strftime("%Y-%m-%d", time.localtime(started)), "started": round(started), "version": said or commit[:8], "machine": machine(), "build": b, "picture": picture(text, args, env), "shaders": shaders(text, args, env, after), "game": g, "flags": {k: short(v) for k, v in {**pairs, **flags}.items()}}
    (Path(R) / "info.json").write_text(json.dumps(info, indent=1)); return info
