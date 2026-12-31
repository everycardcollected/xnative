"""The GPU's clock steps and the Mac's heat, read without admin rights (IOReport, notifyd). states() covers the time since the last call."""
import ctypes as C, re, subprocess

V = C.c_void_p
_io = None


class _Report:
    def __init__(self):
        cf, io = C.CDLL("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation"), C.CDLL("/usr/lib/libIOReport.dylib")
        def f(lib, name, res, *args):
            x = getattr(lib, name); x.restype, x.argtypes = res, args
            return x
        make = f(cf, "CFStringCreateWithCString", V, V, C.c_char_p, C.c_uint32)
        text = f(cf, "CFStringGetCString", C.c_bool, V, C.c_char_p, C.c_long, C.c_uint32)
        self.free, self.key = f(cf, "CFRelease", None, V), make(None, b"IOReportChannels", 0x08000100)
        self.value, self.count, self.at = f(cf, "CFDictionaryGetValue", V, V, V), f(cf, "CFArrayGetCount", C.c_long, V), f(cf, "CFArrayGetValueAtIndex", V, V, C.c_long)
        group = f(io, "IOReportCopyChannelsInGroup", V, V, V, C.c_uint64, C.c_uint64, C.c_uint64)
        subscribe = f(io, "IOReportCreateSubscription", V, V, V, C.POINTER(V), C.c_uint64, V)
        self.sample, self.delta = f(io, "IOReportCreateSamples", V, V, V, V), f(io, "IOReportCreateSamplesDelta", V, V, V, V)
        self.n, self.name, self.time = f(io, "IOReportStateGetCount", C.c_int, V), f(io, "IOReportStateGetNameForIndex", V, V, C.c_int), f(io, "IOReportStateGetResidency", C.c_int64, V, C.c_int)
        def read(p):
            b = C.create_string_buffer(64)
            return b.value.decode() if p and text(p, b, 64, 0x08000100) else "?"
        self.read, self.chan = read, V()
        ch = group(make(None, b"GPU Stats", 0x08000100), make(None, b"GPU Performance States", 0x08000100), 0, 0, 0)
        self.sub = subscribe(None, ch, C.byref(self.chan), 0, None) if ch else None
        if not self.sub: raise OSError("no GPU performance states")
        self.last = self.sample(self.sub, self.chan, None)

    def states(self):
        now = self.sample(self.sub, self.chan, None)
        d = self.delta(self.last, now, None)
        self.free(self.last); self.last = now
        c = self.at(self.value(d, self.key), 0)
        t = {self.read(self.name(c, k)): self.time(c, k) for k in range(self.n(c))}
        self.free(d)
        total = sum(t.values()) or 1
        return {k: round(v / total, 3) for k, v in t.items() if v / total >= 0.001}


def states():
    """{"OFF": share, "P1": share, ...}: P states are clock steps, the highest number is the fastest. {} when it can't be read."""
    global _io
    try:
        if _io is None: _io = _Report()
        return _io.states()
    except Exception:
        return {}


def heat():
    """macOS's thermal pressure: 0 none, 1 and up: it slows the Mac down. -1 unknown."""
    try: return int(re.search(r"(\d+)\s*$", subprocess.run(["notifyutil", "-g", "com.apple.system.thermalpressurelevel"], capture_output=True, text=True, timeout=5).stdout)[1])
    except Exception: return -1
