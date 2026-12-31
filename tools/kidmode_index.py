#!/usr/bin/env python3
"""Kid Mode offline indexer: capture directory -> audio_bleeps.bin. Python 3 stdlib only.

    kidmode_index.py --capture DIR --model ggml-large-v3.bin [--whisper /path/whisper-cli] [--words words.txt]
                     [-o audio_bleeps.bin]
    kidmode_index.py --self-test

-o defaults to <repo>/data/config/kidmode/audio_bleeps.bin, the path xnative_run loads at startup (the "[KID] on:"
line then reports A1=<n> entries); --whisper defaults to whisper-cli on PATH. The game archives cannot be indexed
directly: every .rpf is RPF9 with an encrypted table of contents, and the runtime keys clips on the decoder's first
packet anyway, so the clips come from a play with XNATIVE_KID_CAPTURE=DIR (--kid-capture DIR).

1. Reads DIR/index.tsv (written by the runtime's --kid-capture writer: key codec rate ch frames first_seen_unix).
   Every WAV not yet in DIR/asr.jsonl is resampled to 16 kHz mono and run through
   `whisper-cli -m MODEL -f WAV -ml 1 -sow -ojf -of TMP` (word-level timestamps); results are appended to asr.jsonl
   immediately, so the run is resumable.
2. Words are matched with a byte-exact port of the C sanitiser (src/app/kid_mode.c), reading the same built-in lists
   from src/app/kid_mode_words.inc. --self-test proves parity on tests/unit/kid_mode_vectors.txt.
   ASR words whisper censors itself ("f***", "s**t", "[BLEEP]") count as hits too.
3. Windows [t0, t1] ms are merged when they overlap or are < 40 ms apart. Keys seen with different frame counts are
   flagged AMBIG. The table is written sorted in the XNKB v1 format and coverage is printed.
"""

import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import wave

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_INC = os.path.normpath(os.path.join(HERE, "..", "src", "app", "kid_mode_words.inc"))
DEFAULT_VECTORS = os.path.normpath(os.path.join(HERE, "..", "tests", "unit", "kid_mode_vectors.txt"))
# xnative_run's rt_kid_start loads exactly this file (no env var); keep the two in sync.
DEFAULT_OUTPUT = os.path.normpath(os.path.join(HERE, "..", "data", "config", "kidmode", "audio_bleeps.bin"))
# Profanity whisper masks on its own: a letter next to a run of '*', a bare '***', or a bleep tag.
ASR_CENSORED = re.compile(r"[A-Za-z]\*+|\*+[A-Za-z]|^\W*\*{2,}\W*$|\[\s*(bleep|censored|expletive)\s*\]", re.I)

WMAX = 48
LINE_MAX = 512
BAD_LOG_MAX = 10
FLAG_AMBIG = 1
MERGE_GAP_MS = 40
FOLD = b"aaaaaa.ceeeeiiii.nooooo.ouuuuy..aaaaaa.ceeeeiiii.nooooo.ouuuuy.y"
SUFFIXES = [b"heads", b"iest", b"head", b"face", b"ers", b"ing", b"ier", b"es", b"ed", b"er", b"in", b"s", b"d", b"y"]


# Byte-exact port of the C sanitiser


def cp_is_punct(cp):
    return (cp < 0xC0 or cp == 0xD7 or cp == 0xF7 or 0x2000 <= cp <= 0x2BFF or 0x3000 <= cp <= 0x303F
            or 0xFE00 <= cp <= 0xFE0F or 0x1F000 <= cp <= 0x1FAFF)


def _seq(s, i, n):
    """(length, codepoint) of a complete UTF-8 sequence at s[i], or (1, None) if invalid/truncated."""
    c = s[i]
    if 0xC2 <= c <= 0xDF:
        L, cp = 2, c & 0x1F
    elif 0xE0 <= c <= 0xEF:
        L, cp = 3, c & 0x0F
    elif 0xF0 <= c <= 0xF4:
        L, cp = 4, c & 0x07
    else:
        return 1, None
    if L > n - i:
        return 1, None
    for k in range(1, L):
        b = s[i + k]
        if b & 0xC0 != 0x80:
            return 1, None
        cp = (cp << 6) | (b & 0x3F)
    return L, cp


def letter_len(s, i, n):
    c = s[i]
    if c < 0x80:
        c |= 0x20
        return 1 if ord("a") <= c <= ord("z") else 0
    L, cp = _seq(s, i, n)
    if cp is None:
        return 1
    return 0 if cp_is_punct(cp) else L


def seq_len(s, i, n):
    return _seq(s, i, n)[0]


def norm(s):
    out = bytearray()
    n = len(s)
    i = 0
    while i < n:
        c = s[i]
        if c == 0x27:
            pass
        elif c < 0x80:
            out.append(c + 32 if 0x41 <= c <= 0x5A else c)
        elif c == 0xC3 and i + 1 < n and 0x80 <= s[i + 1] <= 0xBF and FOLD[s[i + 1] - 0x80] != 0x2E:
            out.append(FOLD[s[i + 1] - 0x80])
            i += 1
        else:
            out.append(c)
        i += 1
    return bytes(out)


def _alnum(c):
    return 0x30 <= c <= 0x39 or 0x41 <= c <= 0x5A or 0x61 <= c <= 0x7A


LEET = {0x30: 0x6F, 0x31: 0x69, 0x33: 0x65, 0x34: 0x61, 0x35: 0x73, 0x24: 0x73, 0x40: 0x61}  # 0 1 3 4 5 $ @


def _ascii_letter(c):
    return 0x61 <= (c | 0x20) <= 0x7A


def _word_byte(c):
    return _alnum(c) or c == 0x24 or c == 0x40 or c >= 0x80


def entry_norm(src):
    """User-file entry body -> normalised bytes, or None if malformed."""
    n = len(src)
    if n == 0 or n > WMAX:
        return None
    i = 0
    while i < n:
        L = letter_len(src, i, n)
        if L:
            i += L
        elif src[i] == 0x27:
            i += 1
        else:
            return None
    m = norm(src)
    return m if 0 < len(m) < WMAX else None


class WordLists:
    def __init__(self, inc_path, user_path=None, log=None):
        self.log = log or (lambda line: None)
        builtin = {"EXACT": [], "PREFIX": [], "INFIX": [], "ALLOW": [], "STRICT": []}
        with open(inc_path, "rb") as f:
            for m in re.finditer(rb'KID_(EXACT|PREFIX|INFIX|ALLOW|STRICT)\("([^"]*)"\)', f.read()):
                builtin[m.group(1).decode()].append(m.group(2))
        if not builtin["EXACT"]:
            raise SystemExit("no KID_EXACT entries in %s" % inc_path)
        ue, up, ua, strict, relaxed, nodef = [], [], [], False, False, False
        if user_path:
            try:
                with open(user_path, "rb") as f:
                    raw = f.read()
            except OSError as e:
                self.log("[KID] words: %s not readable (%s), using built-ins" % (user_path, e.strerror))
                raw = None
            if raw is not None:
                bad = 0
                for lineno, line in enumerate(raw.split(b"\n"), 1):
                    if len(line) >= LINE_MAX - 1:
                        why = "too long"
                    else:
                        p = line.rstrip(b"\r\n \t").lstrip(b" \t")
                        why = None
                        if not p or p.startswith(b"#"):
                            continue
                        if p.startswith(b"@"):
                            if p == b"@strict":
                                strict = True
                            elif p == b"@relaxed":
                                relaxed = True
                            elif p == b"@no-defaults":
                                nodef = True
                            else:
                                why = "unknown directive"
                        elif p.startswith(b"!"):
                            e = entry_norm(p[1:])
                            if e:
                                ua.append(e)
                            else:
                                why = "bad allow entry"
                        elif len(p) > 1 and p.endswith(b"*"):
                            e = entry_norm(p[:-1])
                            if e:
                                up.append(e)
                            else:
                                why = "bad prefix entry"
                        else:
                            e = entry_norm(p)
                            if e:
                                ue.append(e)
                            else:
                                why = "bad entry"
                    if why:
                        if bad < BAD_LOG_MAX:
                            self.log("[KID] words: %s:%u: bad line (%s), skipped" % (user_path, lineno, why))
                        bad += 1
        strict_on = strict or (not nodef and not relaxed)  # the strict tier is a default; "@relaxed" drops it
        self.exact = set(ue) | (set(builtin["STRICT"]) if strict_on else set())
        self.prefix = set(up)
        self.infix = set()
        self.allow = set(ua)
        if not nodef:
            self.exact |= set(builtin["EXACT"])
            self.prefix |= set(builtin["PREFIX"])
            self.infix |= set(builtin["INFIX"])
            self.allow |= set(builtin["ALLOW"])
        self.prefix = sorted(self.prefix)
        self.infix = sorted(self.infix)

    def classify(self, w):
        if w in self.allow:
            return False
        if w in self.exact:
            return True
        n = len(w)
        for suf in SUFFIXES:
            sl = len(suf)
            if n < sl + 2 or not w.endswith(suf):
                continue
            base = w[: n - sl]
            if base in self.exact:
                return True
            if len(base) >= 3 and base[-1] == base[-2] and base[:-1] in self.exact:
                return True
        if any(w.startswith(p) for p in self.prefix):
            return True
        return any(p in w for p in self.infix)

    def leet_end(self, s, i, n):
        """End of a profane leet token (sh1t, $hit, a$$) starting at s[i], else 0. Mirrors kid_leet_end."""
        if i and _word_byte(s[i - 1]):
            return 0
        out = bytearray()
        j = i
        letters = leet = False
        while j < n and j - i < WMAX:
            c = s[j]
            if _ascii_letter(c):
                letters = True
                out.append(c | 0x20)
            elif c in LEET:
                leet = True
                out.append(LEET[c])
            else:
                break
            j += 1
        if not letters or not leet or (j < n and _word_byte(s[j])):
            return 0
        return j if self.classify(bytes(out)) else 0

    def mask(self, data):
        """Returns (masked bytes, number of words masked). Same length as data."""
        s = bytearray(data)
        n = len(s)
        i = masked = 0
        while i < n:
            c = s[i]
            if c == 0x7E:  # ~...~ within 64 B, no space
                lim = min(n - 1, i + 64)
                j = i + 1
                while j <= lim and s[j] != 0x7E and s[j] != 0x20:
                    j += 1
                i = j + 1 if (j <= lim and s[j] == 0x7E and j > i + 1) else i + 1
                continue
            if c == 0x3C:  # <...> within 256 B
                lim = min(n - 1, i + 256)
                j = i + 1
                while j <= lim and s[j] != 0x3E:
                    j += 1
                i = j + 1 if j <= lim else i + 1
                continue
            if c == 0x26:  # &[#A-Za-z0-9]{1,10};
                j = i + 1
                while j < n and j - (i + 1) <= 10 and (s[j] == 0x23 or _alnum(s[j])):
                    j += 1
                cnt = j - (i + 1)
                i = j + 1 if (1 <= cnt <= 10 and j < n and s[j] == 0x3B) else i + 1
                continue
            if c in LEET or _ascii_letter(c):
                e = self.leet_end(s, i, n)
                if e:
                    for q in range(i + 1, e):
                        s[q] = 0x2A
                    masked += 1
                    i = e
                    continue
            if c == 0x24:  # $font
                j = i + 1
                while j < n and (_alnum(s[j]) or s[j] == 0x5F):
                    j += 1
                i = j if j > i + 1 else i + 1
                continue
            L0 = letter_len(s, i, n)
            if not L0:
                i += seq_len(s, i, n)
                continue
            start = j = i
            while j < n:
                L = letter_len(s, j, n)
                if L:
                    j += L
                    continue
                if s[j] == 0x27 and j + 1 < n and letter_len(s, j + 1, n):
                    j += 1
                    continue
                break
            i = j
            if j - start > WMAX:
                continue
            if not self.classify(norm(bytes(s[start:j]))):
                continue
            for q in range(start + L0, j):
                if s[q] != 0x27:
                    s[q] = 0x2A
            masked += 1
        return bytes(s), masked


# XNKB v1 table


def asr_word_profane(lists, text):
    """One ASR word (whisper text, may carry punctuation) -> True if Kid Mode masks it or whisper censored it."""
    if lists.mask(text.encode("utf-8"))[1]:
        return True
    return ASR_CENSORED.search(text) is not None


def merge_windows(wins):
    out = []
    for t0, t1 in sorted(wins):
        t1 = max(t1, t0 + 1)
        if out and t0 - out[-1][1] < MERGE_GAP_MS:
            out[-1][1] = max(out[-1][1], t1)
        else:
            out.append([t0, t1])
    return [tuple(w) for w in out]


def write_bin(path, table):
    """table: {key: (flags, [(start_ms, end_ms), ...])}"""
    ents, wins = [], []
    for key in sorted(table):
        flags, ws = table[key]
        ws = merge_windows(ws)[:0xFFFF]
        if not ws:
            continue
        ents.append(struct.pack("<QIHH", key, len(wins), len(ws), flags))
        wins.extend(struct.pack("<II", a, b) for a, b in ws)
    blob = struct.pack("<4sIIIQ", b"XNKB", 1, len(ents), len(wins), 0) + b"".join(ents) + b"".join(wins)
    d = os.path.dirname(os.path.abspath(path))
    os.makedirs(d, exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(blob)
    os.replace(tmp, path)
    return len(ents), len(wins)


# Capture directory, whisper


def read_index(capdir):
    rows = {}
    path = os.path.join(capdir, "index.tsv")
    if not os.path.exists(path):
        raise SystemExit("%s: no index.tsv (capture clips first: run a play with XNATIVE_KID_CAPTURE=%s)" % (capdir, capdir))
    with open(path, encoding="utf-8") as f:
        for line in f:
            p = line.rstrip("\n").split("\t")
            if len(p) < 6 or line.startswith("#"):
                continue
            try:
                key = int(p[0], 16)
                # Check the sample rate and channel count, but keep only the frame count.
                _, _, frames = int(p[2]), int(p[3]), int(p[4])
            except ValueError:
                continue
            rows.setdefault(key, []).append(frames)
    return rows


def read_asr(path):
    done = {}
    if os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            for line in f:
                try:
                    r = json.loads(line)
                    done[int(r["key"], 16)] = r
                except (ValueError, KeyError):
                    continue
    return done


def to_16k_mono(src, dst):
    with wave.open(src, "rb") as w:
        ch, sw, rate, n = w.getnchannels(), w.getsampwidth(), w.getframerate(), w.getnframes()
        raw = w.readframes(n)
    if sw != 2:
        raise ValueError("%s: %d-byte samples" % (src, sw))
    pcm = struct.unpack("<%dh" % (len(raw) // 2), raw)
    mono = [sum(pcm[i * ch:(i + 1) * ch]) / ch for i in range(len(pcm) // ch)] if ch > 1 else list(pcm)
    out_n = int(len(mono) * 16000 / rate) if rate else 0
    res = []
    for k in range(out_n):
        x = k * rate / 16000.0
        i = int(x)
        f = x - i
        a = mono[i]
        b = mono[i + 1] if i + 1 < len(mono) else a
        res.append(int(max(-32768, min(32767, round(a + (b - a) * f)))))
    with wave.open(dst, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(16000)
        w.writeframes(struct.pack("<%dh" % len(res), *res))


def run_whisper(whisper, model, wav, tmpdir):
    wav16 = os.path.join(tmpdir, "in16k.wav")
    to_16k_mono(wav, wav16)
    base = os.path.join(tmpdir, "out")
    cmd = [whisper, "-m", model, "-f", wav16, "-ml", "1", "-sow", "-ojf", "-of", base]
    r = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    if r.returncode != 0:
        raise RuntimeError("whisper-cli failed (%d): %s" % (r.returncode, r.stderr.decode(errors="replace")[-400:]))
    with open(base + ".json", encoding="utf-8") as f:
        data = json.load(f)
    words = []
    for seg in data.get("transcription", []):
        text = seg.get("text", "").strip()
        off = seg.get("offsets", {})
        if text and "from" in off and "to" in off:
            words.append([int(off["from"]), int(off["to"]), text])
    return words


def index(args):
    lists = WordLists(args.words_inc, args.words, log=print)
    capdir = args.capture
    rows = read_index(capdir)
    asr_path = os.path.join(capdir, "asr.jsonl")
    done = read_asr(asr_path)
    todo = [k for k in sorted(rows) if k not in done and os.path.exists(os.path.join(capdir, "%016x.wav" % k))]
    if todo and not args.whisper:
        args.whisper = shutil.which("whisper-cli")
    if todo and not (args.whisper and args.model):
        raise SystemExit("%d clip(s) need ASR: pass --model (and --whisper unless whisper-cli is on PATH)" % len(todo))
    with tempfile.TemporaryDirectory(prefix="kidmode_") as tmp, open(asr_path, "a", encoding="utf-8") as out:
        for n, key in enumerate(todo, 1):
            wav = os.path.join(capdir, "%016x.wav" % key)
            try:
                words = run_whisper(args.whisper, args.model, wav, tmp)
            except (RuntimeError, ValueError, OSError, json.JSONDecodeError) as e:
                print("[%d/%d] %016x: %s" % (n, len(todo), key, e), file=sys.stderr)
                continue
            rec = {"key": "%016x" % key, "words": words}
            out.write(json.dumps(rec) + "\n")
            out.flush()
            done[key] = rec
            print("[%d/%d] %016x: %d word(s)" % (n, len(todo), key, len(words)))
    table, speech, hits = {}, 0, 0
    for key, counts in rows.items():
        rec = done.get(key)
        if not rec or not rec.get("words"):
            continue
        speech += 1
        wins = [(t0, t1) for t0, t1, text in rec["words"] if asr_word_profane(lists, text)]
        if not wins:
            continue
        flags = FLAG_AMBIG if len(set(counts)) > 1 else 0
        table[key] = (flags, wins)
        hits += 1
    ne, nwin = write_bin(args.output, table)
    print("coverage: clips=%d speech_clips=%d clips_with_hits=%d windows=%d -> %s (%d entries)"
          % (len(rows), speech, hits, nwin, args.output, ne))
    if os.path.abspath(args.output) != os.path.abspath(DEFAULT_OUTPUT):
        print("note: xnative_run loads %s only; copy the table there to use it" % DEFAULT_OUTPUT)
    return ne


# Self-test


def self_test(args):
    lists = WordLists(args.words_inc)
    with open(args.vectors, "rb") as f:
        lines = f.read().split(b"\n")
    n = ok = 0
    for line in lines:
        line = line.rstrip(b"\r")
        if not line or line.startswith(b"#"):
            continue
        n += 1
        if b"\t" not in line:
            print("FAIL vector %d: no tab" % n)
            continue
        src, want = line.split(b"\t", 1)
        got, _ = lists.mask(src)
        if got == want and len(got) == len(src):
            ok += 1
        else:
            print("FAIL vector %d: %r -> %r, want %r" % (n, src.decode("utf-8", "replace"),
                                                         got.decode("utf-8", "replace"), want.decode("utf-8", "replace")))
    extra = 0
    # Check window merging and the order of entries and windows on disk.
    assert merge_windows([(100, 200), (230, 300), (400, 500), (150, 180)]) == [(100, 300), (400, 500)]
    extra += 1
    with tempfile.TemporaryDirectory(prefix="kidmode_st_") as tmp:
        p = os.path.join(tmp, "t.bin")
        write_bin(p, {5: (0, [(10, 20), (75, 90)]), 2: (FLAG_AMBIG, [(0, 5)]), 9: (0, [])})
        with open(p, "rb") as f:
            got = struct.unpack("<4sIIIQ QIHH QIHH 6I", f.read())
        assert got == (b"XNKB", 1, 2, 3, 0, 2, 0, 1, FLAG_AMBIG, 5, 1, 2, 0, 0, 5, 10, 20, 75, 90), got
        extra += 1
    # User-file rules.
    with tempfile.TemporaryDirectory(prefix="kidmode_st_") as tmp:
        p = os.path.join(tmp, "words.txt")
        with open(p, "wb") as f:
            f.write(b"# c\n!fuck\ndarn\nfrick*\n  heck  \r\nbad word\n@bogus\n")
        logs = []
        wl = WordLists(args.words_inc, p, log=logs.append)
        assert wl.mask(b"fuck shit darn darned fricking heck")[0] == b"fuck s*** d*** d***** f******* h***"
        assert sum("bad line" in x for x in logs) == 2
        with open(p, "wb") as f:
            f.write(b"@no-defaults\n@strict\ndarn\n")
        wl = WordLists(args.words_inc, p)
        assert wl.mask(b"fuck shit darn damn hell bloody")[0] == b"fuck shit d*** d*** h*** b*****"
        with open(p, "wb") as f:
            f.write(b"@relaxed\n")
        wl = WordLists(args.words_inc, p)  # the strict tier is a default: @relaxed drops it, the rest stays
        assert wl.mask(b"fuck damn hell crap sh1t")[0] == b"f*** damn hell crap s***"
        with open(p, "wb") as f:
            f.write(b"@no-defaults\nheck\n")
        wl = WordLists(args.words_inc, p)
        assert wl.mask(b"fuck damn heck")[0] == b"fuck damn h***"
        extra += 1
    # whisper's own censoring counts; clean words with '*' elsewhere do not.
    for w, want in ((" fuck,", True), ("F***", True), ("s**t!", True), ("***", True), ("[BLEEP]", True),
                    (" ducks", False), ("5*3", False), ("Hello.", False), ("*", False)):
        assert asr_word_profane(lists, w) == want, (w, want)
    extra += 1
    # End to end: capture dir (index.tsv + WAVs) -> fake whisper-cli -> XNKB table the C loader accepts.
    with tempfile.TemporaryDirectory(prefix="kidmode_e2e_") as tmp:
        cap = os.path.join(tmp, "cap")
        os.makedirs(cap)
        keys = [0x0123456789abcdef, 0xfedcba9876543210, 0x1111]
        with open(os.path.join(cap, "index.tsv"), "w") as f:
            for i, k in enumerate(keys):
                f.write("%016x\tO\t48000\t1\t%d\t0\n" % (k, 4800 + i))
                with wave.open(os.path.join(cap, "%016x.wav" % k), "wb") as w:
                    w.setnchannels(1)
                    w.setsampwidth(2)
                    w.setframerate(48000)
                    w.writeframes(b"\0\0" * 4800)
            f.write("%016x\tO\t48000\t1\t9999\t0\n" % keys[0])  # seen again with another length: AMBIG
            f.write("%016x\tO\t48000\t1\tx\t0\n" % 0x2222)  # a damaged line: no clip
        assert sorted(read_index(cap)) == sorted(keys)
        fake = os.path.join(tmp, "whisper-cli")
        with open(fake, "w") as f:  # words by call order: a hit; a clean word + a censored hit; a clean word
            f.write("#!%s\nimport json, os, sys\n" % sys.executable)
            f.write("a = sys.argv; out = a[a.index('-of') + 1]; n = os.path.join(os.path.dirname(out), 'n')\n")
            f.write("i = int(open(n).read()) if os.path.exists(n) else 0; open(n, 'w').write(str(i + 1))\n")
            f.write("W = [[(100, 400, ' Fucking')], [(50, 90, ' oh'), (1000, 1300, ' s**t')], [(0, 50, ' hello')]][i]\n")
            f.write("json.dump({'transcription': [{'text': t, 'offsets': {'from': a0, 'to': a1}} for a0, a1, t in W]},"
                    " open(out + '.json', 'w'))\n")
        os.chmod(fake, 0o755)
        out = os.path.join(tmp, "sub", "audio_bleeps.bin")
        ns = argparse.Namespace(words_inc=args.words_inc, words=None, capture=cap, whisper=fake, model="m", output=out)
        import contextlib, io
        with contextlib.redirect_stdout(io.StringIO()):
            ne = index(ns)
        with open(out, "rb") as f:
            got = struct.unpack("<4sIIIQ QIHH QIHH 4I", f.read())
        # Only the two clips with hits have entries, in key order.
        assert ne == 2 and got == (b"XNKB", 1, 2, 2, 0, 0x1111, 0, 1, 0, keys[0], 1, 1, FLAG_AMBIG, 100, 400, 1000, 1300), got
        with contextlib.redirect_stdout(io.StringIO()):  # resumable: asr.jsonl is reused, whisper not run again
            index(argparse.Namespace(**dict(vars(ns), whisper=None)))
        extra += 1
    pct = 100.0 * ok / n if n else 0.0
    print("self-test: %d/%d vectors pass (%.0f%% parity), %d extra checks pass" % (ok, n, pct, extra))
    return 0 if n >= 60 and ok == n else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--capture", help="capture directory (index.tsv + <key>.wav)")
    ap.add_argument("--whisper", help="path to whisper.cpp whisper-cli")
    ap.add_argument("--model", help="whisper model, e.g. ggml-large-v3.bin")
    ap.add_argument("--words", help="user word file (same format as <repo>/data/config/kidmode/words.txt)")
    ap.add_argument("--words-inc", default=DEFAULT_INC, help="built-in list (default: %(default)s)")
    ap.add_argument("--vectors", default=DEFAULT_VECTORS, help="self-test vectors (default: %(default)s)")
    ap.add_argument("-o", "--output", default=DEFAULT_OUTPUT, help="audio_bleeps.bin to write (default: %(default)s)")
    ap.add_argument("--self-test", action="store_true", help="check parity with the C sanitiser vectors and exit")
    args = ap.parse_args()
    if args.self_test:
        return self_test(args)
    if not args.capture:
        ap.error("--capture is required (or --self-test)")
    index(args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
