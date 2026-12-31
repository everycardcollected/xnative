#!/usr/bin/env python3
"""Generate the console vtable slot table from tools/abi/slot_manifest.toml. Stdlib only.

Outputs (never edit by hand):
  include/xn_slot_manifest.h          bridge dispatch table, SLOT_UNKNOWN gate, SLOT_FIRST/SLOT_COUNT counters, decoder
  tools/abi/slot_recorder_schema.json recorder schema fragment (per-slot fields and op class)

Usage:
  python3 tools/abi/gen_slot_manifest.py            regenerate both files
  python3 tools/abi/gen_slot_manifest.py --check    exit 1 if the manifest is invalid, a generated file is stale, or the
                                                    bridge disagrees with it (handled slots, COM registrations, gate
                                                    calls, verified arg layouts)
  python3 tools/abi/gen_slot_manifest.py --counts   print per-class counts

Bridge facts are read from src/app/xnative_d3d12_bridge.inc and src/app/xnative_run.m with C comments stripped:
handled slots per dispatcher, the COM kind enum and com_register_kind_locked registrations, the d3d_slot_trap call that
opens every dispatcher, the d3d_slot_pretrap call that precedes receiver validation in com_slot_trampoline, and the
register/stack/XMM positions each exclusive case body reads (the live decode, compared with `args` for
verified-handler entries).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
import tomllib
from pathlib import Path
from typing import Any

MANIFEST = "tools/abi/slot_manifest.toml"
HEADER = "include/xn_slot_manifest.h"
SCHEMA = "tools/abi/slot_recorder_schema.json"
BRIDGE = "src/app/xnative_d3d12_bridge.inc"
RUN = "src/app/xnative_run.m"
GATE_LINE = "if (d3d_slot_trap(rt, ctx, kind, slot)) return;"
TITLE_TOKEN_RE = re.compile(r"\b(?:exe|dll):[0-9a-f]{3,}\b")

STATES = {"refuse": 1, "unverified-handler": 2, "verified-handler": 3}
CALLED = ("title", "unproven", "none")
EV_CLASSES = ("TITLE", "LIVE", "NAMEHINT")
FLAGS = ("silent-noop",)
OPS = ("none", "label32", "label64", "wait32", "wait64", "fence_signal", "fence_wait", "flush", "sync_top",
       "sync_bottom", "page_map", "page_pool_register", "page_pool_unregister", "submit", "present")
TYPES = ("u8", "u32", "u64", "ptr", "f32")
REGS = {"rcx": 0, "rdx": 1, "r8": 2, "r9": 3}
PRIORITY = {"list": (71, 72, 73, 74), "queue": (20, 28, 31, 34, 37), "dev": (67, 70, 71, 74, 75)}
ENTRY_KEYS = {"slot", "name", "state", "called", "ev", "title", "sdk", "args", "op", "flags", "disputed", "note"}
# name:type@loc, optionally ":ignored" when the live handler does not read that position (it is still recorded).
ARG_RE = re.compile(r"^([a-z_][a-z0-9_]*):(u8|u32|u64|ptr|f32)@(rcx|rdx|r8|r9|s(?:[4-9]|1[0-2])|xmm[0-3])(:ignored)?$")
SPEC_TOK_RE = re.compile(r"^(\d+)(?:-(\d+))?$")
ARGS_MAX = 10


class ManifestError(Exception):
    pass


# Load and validate
def _parse_slot_spec(spec: str, ifaces: dict[str, Any]) -> list[tuple[str, int]]:
    out: list[tuple[str, int]] = []
    for part in [p for p in spec.split(";") if p.strip()]:
        if ":" not in part:
            raise ManifestError(f"dispute slot spec {part!r}: want iface:a,b-c")
        iface, nums = part.split(":", 1)
        iface = iface.strip()
        if iface not in ifaces:
            raise ManifestError(f"dispute slot spec names unknown iface {iface!r}")
        for tok in nums.split(","):
            tok = tok.strip()
            m = SPEC_TOK_RE.match(tok)
            if not m:
                raise ManifestError(f"dispute slot spec {iface}:{tok!r}: want N or A-B with 0 <= A <= B")
            a = int(m.group(1))
            b = int(m.group(2)) if m.group(2) is not None else a
            if a > b:
                raise ManifestError(f"dispute slot spec {iface}:{tok}: inverted range")
            for s in range(a, b + 1):
                if s >= ifaces[iface]["nslots"]:
                    raise ManifestError(f"dispute slot {iface}:{s} >= nslots")
                out.append((iface, s))
    return out


def _parse_args(text: str, where: str) -> list[dict[str, Any]]:
    args: list[dict[str, Any]] = []
    names: set[str] = set()
    locs: set[str] = set()
    for tok in text.split():
        m = ARG_RE.match(tok)
        if not m:
            raise ManifestError(f"{where}: bad arg {tok!r} (want name:type@loc[:ignored])")
        name, ty, loc, ignored = m.group(1), m.group(2), m.group(3), bool(m.group(4))
        if name in names:
            raise ManifestError(f"{where}: duplicate arg name {name!r}")
        if loc in locs:
            raise ManifestError(f"{where}: two args at location {loc}")
        names.add(name)
        locs.add(loc)
        if loc in REGS:
            code = REGS[loc]
        elif loc.startswith("s"):
            code = int(loc[1:])
        else:
            code = 100 + int(loc[3:])
        args.append({"name": name, "type": ty, "loc": loc, "code": code, "ignored": ignored})
    if len(args) > ARGS_MAX:
        raise ManifestError(f"{where}: more than {ARGS_MAX} args")
    return args


def load(root: Path) -> dict[str, Any]:
    raw = (root / MANIFEST).read_bytes()
    try:
        doc = tomllib.loads(raw.decode("utf-8"))
    except (tomllib.TOMLDecodeError, UnicodeDecodeError) as exc:
        raise ManifestError(f"{MANIFEST}: {exc}") from exc
    if doc.get("schema") != 1:
        raise ManifestError("schema must be 1")
    ifaces = doc.get("iface") or {}
    ids = sorted(v["id"] for v in ifaces.values())
    if ids != list(range(len(ifaces))):
        raise ManifestError(f"iface ids must be 0..{len(ifaces) - 1}, got {ids}")
    for key, info in ifaces.items():
        for k in ("id", "kind", "name", "nslots", "handler"):
            if k not in info:
                raise ManifestError(f"iface.{key} lacks {k}")
        if not 0 < info["nslots"] <= 192:
            raise ManifestError(f"iface.{key}: nslots out of range")

    disputes: set[str] = set()
    tags: dict[tuple[str, int], str] = {}
    for d in doc.get("dispute") or []:
        did = d.get("id")
        if not did or did in disputes:
            raise ManifestError(f"dispute id {did!r} missing or duplicated")
        for k in ("issue", "settle", "slots"):
            if k not in d:
                raise ManifestError(f"dispute {did} lacks {k}")
        slots = _parse_slot_spec(d["slots"], ifaces)
        if not slots and not d.get("doc_only"):
            raise ManifestError(f"dispute {did} lists no slots (set doc_only = true for a documentation-only item)")
        for key in slots:
            if key in tags:
                raise ManifestError(f"{key[0]}:{key[1]} tagged by both {tags[key]} and {did}")
            tags[key] = did
        disputes.add(did)
    for n in range(1, 14):
        if f"D{n}" not in disputes:
            raise ManifestError(f"disagreement D{n} is not listed")

    slots_doc = doc.get("slots") or {}
    entries: dict[str, dict[int, dict[str, Any]]] = {}
    for key in slots_doc:
        if key not in ifaces:
            raise ManifestError(f"slots.{key}: unknown iface")
    for key, info in ifaces.items():
        table: dict[int, dict[str, Any]] = {}
        for e in slots_doc.get(key, []):
            where = f"{key}:{e.get('slot')}"
            unknown = set(e) - ENTRY_KEYS
            if unknown:
                raise ManifestError(f"{where}: unknown fields {sorted(unknown)}")
            s = e.get("slot")
            if not isinstance(s, int) or not 0 <= s < info["nslots"]:
                raise ManifestError(f"{where}: slot out of range")
            if s in table:
                raise ManifestError(f"{where}: duplicate entry")
            for k in ("name", "state", "called", "ev"):
                if k not in e:
                    raise ManifestError(f"{where}: lacks {k}")
            if e["state"] not in STATES:
                raise ManifestError(f"{where}: bad state {e['state']!r}")
            if e["called"] not in CALLED:
                raise ManifestError(f"{where}: bad called {e['called']!r}")
            ev = e["ev"]
            if not ev or any(x not in EV_CLASSES for x in ev) or len(set(ev)) != len(ev):
                raise ManifestError(f"{where}: bad ev {ev!r}")
            if ("TITLE" in ev) != bool(e.get("title")):
                raise ManifestError(f"{where}: TITLE evidence and a title pointer go together")
            if "TITLE" in ev and not TITLE_TOKEN_RE.search(e["title"]):
                raise ManifestError(f"{where}: TITLE evidence needs a title citation with an exe:/dll: RVA token")
            if ("NAMEHINT" in ev) != bool(e.get("sdk")):
                raise ManifestError(f"{where}: NAMEHINT evidence and an sdk name go together")
            st, called = e["state"], e["called"]
            # What each state needs as evidence.
            if st == "verified-handler":
                if not ("TITLE" in ev and "LIVE" in ev and called == "title") or e.get("disputed"):
                    raise ManifestError(f"{where}: verified-handler needs TITLE + LIVE, called=title, no dispute")
                if not e.get("args", "").strip():
                    raise ManifestError(f"{where}: verified-handler needs args (the arg layout it verifies)")
            elif st == "unverified-handler":
                if "LIVE" not in ev:
                    raise ManifestError(f"{where}: unverified-handler needs LIVE evidence")
                if called == "none":
                    raise ManifestError(f"{where}: a handler entry is called=title or called=unproven")
                if (called == "title") != ("TITLE" in ev):
                    raise ManifestError(f"{where}: called=title exactly when TITLE evidence exists")
            else:  # refuse
                if "LIVE" in ev:
                    raise ManifestError(f"{where}: refuse with a LIVE handler would change a handled slot")
                if called == "unproven":
                    raise ManifestError(f"{where}: refuse entries are called=title or called=none")
                if (called == "title") != ("TITLE" in ev):
                    raise ManifestError(f"{where}: called=title exactly when TITLE evidence exists")
            flags = e.get("flags", [])
            if any(f not in FLAGS for f in flags):
                raise ManifestError(f"{where}: bad flags {flags!r}")
            if "silent-noop" in flags and not (st == "unverified-handler" and called == "title"):
                raise ManifestError(f"{where}: silent-noop marks a title-called unverified handler")
            op = e.get("op", "none")
            if op not in OPS:
                raise ManifestError(f"{where}: bad op {op!r}")
            dis = e.get("disputed")
            if dis is not None:
                if dis not in disputes:
                    raise ManifestError(f"{where}: unknown dispute {dis!r}")
                if tags.get((key, s)) != dis:
                    raise ManifestError(f"{where}: disputed={dis} but the dispute's slot list does not name it")
            elif (key, s) in tags:
                raise ManifestError(f"{where}: listed by dispute {tags[(key, s)]} but not tagged disputed")
            args = _parse_args(e.get("args", ""), where)
            table[s] = {**e, "op": op, "flags": flags, "args": args, "state": st}
        entries[key] = table
        for p in PRIORITY.get(key, ()):
            if p not in table:
                raise ManifestError(f"priority slot {key}:{p} has no entry")
    return {"raw": raw, "ifaces": ifaces, "tags": tags, "entries": entries}


# Bridge analysis (comments stripped): handled slots, live decodes, COM registrations, gate wiring.
def strip_c_comments(text: str) -> str:
    """Remove // and /* */ comments, keeping string literals and line structure."""
    out: list[str] = []
    i, n = 0, len(text)
    while i < n:
        if text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
            continue
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("\n" * text.count("\n", i, j))
            i = j
            continue
        c = text[i]
        if c in "\"'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            out.append(text[i:j + 1])
            i = j + 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def _fn_body(lines: list[str], name: str) -> list[str] | None:
    for i, ln in enumerate(lines):
        if ln.startswith(f"static void {name}(") and ln.rstrip().endswith("{"):
            j = i + 1
            while j < len(lines) and not lines[j].startswith("}"):
                j += 1
            return lines[i + 1:j]
    return None


_SLOT_COND_RE = re.compile(r"slot == \d+(?: \|\| slot == \d+)*")


def _parse_scope(lines: list[str], ind: str) -> tuple[set[int], list[tuple[list[int], list[str]]]]:
    """Slots handled in one dispatch scope at indent `ind`: pre-switch `if (slot == N ...) {` blocks and the cases of
    `switch (slot) {`. Returns (handled, [(labels, body lines)])."""
    handled: set[int] = set()
    bodies: list[tuple[list[int], list[str]]] = []
    case_re = re.compile(rf"^{ind}  case \d+:")
    i = 0
    while i < len(lines):
        ln = lines[i].rstrip()
        m = re.match(rf"^{ind}if \((.*)\) \{{$", ln)
        if m and _SLOT_COND_RE.fullmatch(m.group(1)):
            labels = [int(x) for x in re.findall(r"slot == (\d+)", m.group(1))]
            j = i + 1
            while j < len(lines) and lines[j].rstrip() != f"{ind}}}":
                j += 1
            handled |= set(labels)
            bodies.append((labels, lines[i + 1:j]))
            i = j + 1
            continue
        if ln == f"{ind}switch (slot) {{":
            j = i + 1
            group: list[int] = []
            body: list[str] = []
            while j < len(lines) and lines[j].rstrip() != f"{ind}}}":
                cur = lines[j].rstrip()
                if case_re.match(cur):
                    labels = [int(x) for x in re.findall(r"case (\d+):", cur)]
                    rest = re.sub(r"case \d+:\s*", "", cur).strip()
                    if group and not body:
                        group += labels  # label-only lines extend the group
                    else:
                        if group:
                            bodies.append((group, body))
                        group = labels
                        body = []
                    handled |= set(labels)
                    if rest:
                        body.append(re.sub(r"case \d+:\s*", "", cur))
                elif re.match(rf"^{ind}  default:", cur):
                    if group:
                        bodies.append((group, body))
                    group, body = [], []
                elif group:
                    body.append(cur)
                j += 1
            if group:
                bodies.append((group, body))
            i = j + 1
            continue
        i += 1
    return handled, bodies


_STACK_RE = re.compile(r"d3d_read_stack_u64\(rt,\s*g\[CPU_RSP\],\s*(\d+)\)")


def _live_locs(body: list[str]) -> set[str] | None:
    """Positions an exclusive case body reads, or None when they cannot be extracted (helper takes g/ctx/slot, bulk
    stack reads, other RSP uses)."""
    text = "\n".join(body)
    if re.search(r"[(,]\s*g\s*[,)]", text) or "d3d_read_stack_u64s" in text or re.search(r"\bslot\b", text):
        return None
    if re.search(r"[(,]\s*ctx\s*[,)]", re.sub(r"d3d_arg_f32\(ctx,", "", text)):
        return None
    stack = _STACK_RE.findall(text)
    if len(re.findall(r"g\[CPU_RSP\]", text)) != len(stack):
        return None
    regs = {r.lower() for r in re.findall(r"g\[CPU_(RCX|RDX|R8|R9)\]", text)}
    xmm = {f"xmm{n}" for n in re.findall(r"d3d_arg_f32\(ctx,\s*(\d+)\)", text)}
    return regs | {f"s{n}" for n in stack} | xmm


def _com_kind_ids(run_text: str) -> dict[str, int]:
    m = re.search(r"typedef enum \{([^}]*)\}\s*XnComKind;", run_text)
    if not m:
        raise ManifestError(f"{RUN}: XnComKind enum not found")
    ids: dict[str, int] = {}
    nxt = 0
    for tok in m.group(1).split(","):
        tok = tok.strip()
        if not tok:
            continue
        mm = re.fullmatch(r"(COM_KIND_\w+)(?:\s*=\s*(\d+))?", tok)
        if not mm:
            raise ManifestError(f"{RUN}: cannot parse XnComKind entry {tok!r}")
        v = int(mm.group(2)) if mm.group(2) else nxt
        ids[mm.group(1)] = v
        nxt = v + 1
    return ids


_REG_RE = re.compile(r'com_register_kind_locked\(rt,\s*(COM_KIND_\w+),\s*"([^"]*)",\s*(\d+),\s*(\w+)\)')


def analyze(root: Path, m: dict[str, Any]) -> dict[str, Any]:
    """Bridge facts plus every disagreement with the manifest (`errors`)."""
    bridge = strip_c_comments((root / BRIDGE).read_text(encoding="utf-8", errors="ignore"))
    run = strip_c_comments((root / RUN).read_text(encoding="utf-8", errors="ignore"))
    blines = bridge.split("\n")
    rlines = run.split("\n")
    ifaces = m["ifaces"]
    errs: list[str] = []
    handled: dict[str, set[int]] = {k: set() for k in ifaces}
    decode: dict[tuple[str, int], set[str] | None] = {}
    kind_to_iface = {info["kind"]: k for k, info in ifaces.items()}
    by_handler: dict[str, list[str]] = {}
    for k, info in ifaces.items():
        by_handler.setdefault(info["handler"], []).append(k)

    def take(keys: list[str], h: set[int], bodies: list[tuple[list[int], list[str]]]) -> None:
        for k in keys:
            handled[k] |= h
            seen: dict[int, int] = {}
            for labels, _ in bodies:
                for s in labels:
                    seen[s] = seen.get(s, 0) + 1
            for labels, body in bodies:
                for s in labels:
                    exclusive = len(labels) == 1 and seen[s] == 1 and len(keys) == 1
                    decode[(k, s)] = _live_locs(body) if exclusive else None

    for handler, keys in by_handler.items():
        body = _fn_body(blines, handler)
        if body is None:
            errs.append(f"{BRIDGE}: dispatcher {handler} not found")
            continue
        first = next((ln.strip() for ln in body if ln.strip()), "")
        if first != GATE_LINE:
            errs.append(f"{BRIDGE}: {handler} does not open with `{GATE_LINE}` (slots would skip the slot gate)")
        if len(keys) == 1:
            h, bodies = _parse_scope(body, "  ")
            take(keys, h, bodies)
            continue
        i = 0
        while i < len(body):
            mk = re.match(r"^  if \((kind == .*)\) \{$", body[i].rstrip())
            if not mk:
                i += 1
                continue
            j = i + 1
            while j < len(body) and body[j].rstrip() != "  }":
                j += 1
            kinds = re.findall(r"COM_KIND_\w+", mk.group(1))
            keys_here = [kind_to_iface[x] for x in kinds if x in kind_to_iface]
            h, bodies = _parse_scope(body[i + 1:j], "    ")
            take(keys_here, h, bodies)
            i = j + 1

    # Slots with LIVE evidence are the handled slots.
    for key, table in m["entries"].items():
        live = {s for s, e in table.items() if "LIVE" in e["ev"]}
        for s in sorted(handled[key] - live):
            errs.append(f"{key}:{s}: the bridge handles this slot but the manifest does not admit it "
                        f"(the gate would refuse a handled slot)")
        for s in sorted(live - handled[key]):
            errs.append(f"{key}:{s}: manifest claims LIVE but {ifaces[key]['handler']} has no case for it")

    # verified-handler: declared positions (minus :ignored) equal the live decode, where it can be extracted.
    status: dict[tuple[str, int], str] = {}
    for key, table in m["entries"].items():
        for s, e in table.items():
            if "LIVE" not in e["ev"]:
                continue
            locs = decode.get((key, s))
            if locs is None:
                status[(key, s)] = "unchecked"
                continue
            declared = {a["loc"] for a in e["args"] if not a["ignored"]}
            ignored = {a["loc"] for a in e["args"] if a["ignored"]}
            ok = declared == locs and not (ignored & locs)
            status[(key, s)] = "checked" if ok else "mismatch"
            if not ok and e["state"] == "verified-handler":
                errs.append(f"{key}:{s}: verified-handler args read {sorted(declared)} (ignored {sorted(ignored)}) but "
                            f"the live decode in {ifaces[key]['handler']} reads {sorted(locs)}")

    # COM kinds and registrations.
    try:
        kind_ids = _com_kind_ids(run)
    except ManifestError as exc:
        errs.append(str(exc))
        kind_ids = {}
    regs: dict[str, list[tuple[str, int, str]]] = {}
    for text in (bridge, run):
        for k, name, n, fn in _REG_RE.findall(text):
            regs.setdefault(k, []).append((name, int(n), fn))
    for key, info in ifaces.items():
        kind = info["kind"]
        if kind not in kind_ids:
            errs.append(f"iface.{key}: kind {kind} is not in the XnComKind enum")
        got = regs.get(kind, [])
        if len(got) != 1:
            errs.append(f"iface.{key}: kind {kind} has {len(got)} com_register_kind_locked registrations, want 1")
            continue
        name, n, fn = got[0]
        if (name, n, fn) != (info["name"], info["nslots"], info["handler"]):
            errs.append(f"iface.{key}: registration of {kind} is ({name!r}, {n}, {fn}) but the manifest says "
                        f"({info['name']!r}, {info['nslots']}, {info['handler']})")
    gated_handlers = set(by_handler)
    for kind, lst in regs.items():
        for _, _, fn in lst:
            if fn in gated_handlers and kind not in kind_to_iface:
                errs.append(f"{kind} is dispatched by gated {fn} but has no manifest iface (it would bypass the gate)")

    # Refused and unknown slots trap in com_slot_trampoline before receiver validation.
    tramp = _fn_body(rlines, "com_slot_trampoline")
    if tramp is None:
        errs.append(f"{RUN}: com_slot_trampoline not found")
    else:
        t = "\n".join(tramp)
        p, u = t.find("d3d_slot_pretrap("), t.find("com_unwrap_proxy_pin(")
        if p < 0 or u < 0 or p > u:
            errs.append(f"{RUN}: com_slot_trampoline must call d3d_slot_pretrap before receiver validation "
                        f"(com_unwrap_proxy_pin)")
    # The SLOT_UNKNOWN line goes out in one write.
    hook = _fn_body(blines, "d3d_slot_hook_log")
    if hook is None or "xn_slot_write_line(" not in "\n".join(hook) or "rt_log(" in "\n".join(hook):
        errs.append(f"{BRIDGE}: d3d_slot_hook_log must emit each line with one xn_slot_write_line (not rt_log)")
    return {"status": status, "kind_ids": kind_ids, "errors": errs}


# Counts
def counts(m: dict[str, Any], a: dict[str, Any] | None = None) -> dict[str, int]:
    c = {"verified": 0, "verified_live_decode_checked": 0, "verified_live_decode_unchecked": 0,
         "unverified_called_unproven": 0, "unverified_title_called": 0, "refuse_explicit": 0,
         "refuse_implicit": 0, "disputed": 0, "disputed_explicit": 0, "silent_noop": 0, "admitted": 0, "slots_total": 0}
    for key, info in m["ifaces"].items():
        table = m["entries"][key]
        c["slots_total"] += info["nslots"]
        for s in range(info["nslots"]):
            e = table.get(s)
            if (key, s) in m["tags"]:
                c["disputed"] += 1
                if e is not None:
                    c["disputed_explicit"] += 1
            if e is None:
                c["refuse_implicit"] += 1
                continue
            st = e["state"]
            if st == "verified-handler":
                c["verified"] += 1
                if a is not None:
                    chk = a["status"].get((key, s)) == "checked"
                    c["verified_live_decode_checked" if chk else "verified_live_decode_unchecked"] += 1
            elif st == "unverified-handler":
                c["unverified_title_called" if e["called"] == "title" else "unverified_called_unproven"] += 1
            else:
                c["refuse_explicit"] += 1
            if st != "refuse":
                c["admitted"] += 1
            if "silent-noop" in e["flags"]:
                c["silent_noop"] += 1
    c["refuse"] = c["refuse_explicit"] + c["refuse_implicit"]
    return c


# Emit
def _cstr(s: str | None) -> str:
    if s is None:
        return "NULL"
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


_RUNTIME = r'''
// ---- lookup ----
static inline const XnSlotEntry *xn_slot_entry(unsigned iface, unsigned slot) {
  if (iface >= XN_SLOT_IF_N || slot >= xn_slot_ifaces[iface].nslots) return NULL;
  return &xn_slot_ifaces[iface].tab[slot];
}
static inline unsigned xn_slot_nslots(unsigned iface) { return iface < XN_SLOT_IF_N ? xn_slot_ifaces[iface].nslots : 0u; }
static inline const char *xn_slot_iface_name(unsigned iface) { return iface < XN_SLOT_IF_N ? xn_slot_ifaces[iface].name : "?"; }
static inline int xn_slot_admitted(unsigned iface, unsigned slot) {
  const XnSlotEntry *e = xn_slot_entry(iface, slot);
  return e != NULL && e->state >= XN_SLOT_ST_UNVERIFIED;
}
static inline const char *xn_slot_state_name(uint8_t st) {
  return st == XN_SLOT_ST_VERIFIED ? "verified-handler" : st == XN_SLOT_ST_UNVERIFIED ? "unverified-handler"
       : st == XN_SLOT_ST_REFUSE ? "refuse" : "unknown";
}

// ---- SLOT_FIRST / SLOT_COUNT counters (one instance per process, owned by the bridge) ----
typedef struct { uint64_t caller; uint64_t a[4]; } XnSlotFirst;
typedef struct {
  _Atomic uint64_t count[XN_SLOT_IF_N][XN_SLOT_MAX];
  _Atomic uint8_t seen[XN_SLOT_IF_N][XN_SLOT_MAX];   // 2: SLOT_FIRST published by the call whose count was 1
  XnSlotFirst first[XN_SLOT_IF_N][XN_SLOT_MAX];
  _Atomic uint64_t overflow[XN_SLOT_IF_N];          // calls to slots >= XN_SLOT_MAX (bounds their SLOT_UNKNOWN log)
} XnSlotCounters;

typedef struct {
  void *ctx;
  uint64_t (*caller)(void *ctx);                                   // guest return address ([RSP] at the thunk)
  const char *(*module)(void *ctx, uint64_t va, uint64_t *base);   // module containing va, or NULL
  void (*log)(void *ctx, const char *line);
} XnSlotHooks;

#define XN_SLOT_TRAP_LOG_MAX 8

static inline void xn_slot_caller_rva(const XnSlotHooks *h, uint64_t caller, const char **mod, uint64_t *rva) {
  uint64_t base = 0;
  const char *m = (h && h->module) ? h->module(h->ctx, caller, &base) : NULL;
  *mod = m ? m : "?";
  *rva = m ? caller - base : 0;
}

// The slot gate, run at the top of every bridge dispatcher before typed dispatch. Returns 0 to admit the call to its
// typed handler (silently), or XN_SLOT_E_NOTIMPL for a refused or unknown slot after logging SLOT_UNKNOWN (first
// XN_SLOT_TRAP_LOG_MAX calls per slot). Counts every call with one relaxed atomic; the call whose count is 1 (and only
// it) writes SLOT_FIRST and publishes it with a release store. Without counters (c == NULL) every trap logs.
static inline uint32_t xn_slot_gate(XnSlotCounters *c, unsigned iface, unsigned slot, const uint64_t a[4],
                                    const XnSlotHooks *h) {
  const XnSlotEntry *e = xn_slot_entry(iface, slot);
  int admit = e != NULL && e->state >= XN_SLOT_ST_UNVERIFIED;
  uint64_t n = 1;
  uint64_t caller = 0;
  int have_caller = 0;
  if (c && iface < XN_SLOT_IF_N) {
    if (slot < XN_SLOT_MAX) {
      n = atomic_fetch_add_explicit(&c->count[iface][slot], 1, memory_order_relaxed) + 1;
      if (__builtin_expect(n == 1, 0)) {
        caller = (h && h->caller) ? h->caller(h->ctx) : 0;
        have_caller = 1;
        XnSlotFirst *f = &c->first[iface][slot];
        f->caller = caller;
        for (int i = 0; i < 4; i++) f->a[i] = a ? a[i] : 0;
        atomic_store_explicit(&c->seen[iface][slot], 2, memory_order_release);
      }
    } else {
      n = atomic_fetch_add_explicit(&c->overflow[iface], 1, memory_order_relaxed) + 1;
    }
  }
  if (admit) return 0;
  if (n <= XN_SLOT_TRAP_LOG_MAX && h && h->log) {
    if (!have_caller) caller = h->caller ? h->caller(h->ctx) : 0;
    const char *mod;
    uint64_t rva;
    xn_slot_caller_rva(h, caller, &mod, &rva);
    char line[512];
    snprintf(line, sizeof line,
             "SLOT_UNKNOWN iface=%s slot=%u (+0x%x) state=%s name=%s dispute=%s caller=0x%llx (%s+0x%llx) "
             "rcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx n=%llu -> E_NOTIMPL",
             xn_slot_iface_name(iface), slot, slot * 8u, xn_slot_state_name(e ? e->state : XN_SLOT_ST_UNKNOWN),
             (e && e->name) ? e->name : "-", (e && e->dispute) ? e->dispute : "-", (unsigned long long)caller, mod,
             (unsigned long long)rva, (unsigned long long)(a ? a[0] : 0), (unsigned long long)(a ? a[1] : 0),
             (unsigned long long)(a ? a[2] : 0), (unsigned long long)(a ? a[3] : 0), (unsigned long long)n);
    h->log(h->ctx, line);
  }
  return XN_SLOT_E_NOTIMPL;
}

// ---- COM kind entry points (the bridge passes its XnComKind value) ----
static inline int xn_slot_iface_of_kind_id(uint32_t kind) {
  return kind < XN_SLOT_KIND_MAX ? (int)xn_slot_kind_iface[kind] : -1;
}

// Dispatcher entry: every call of a gated kind goes through the gate. 0 = admit, else E_NOTIMPL (RAX).
static inline uint32_t xn_slot_trap_kind(XnSlotCounters *c, uint32_t kind, uint32_t slot, const uint64_t a[4],
                                         const XnSlotHooks *h) {
  int iface = xn_slot_iface_of_kind_id(kind);
  if (iface < 0) return 0;
  return xn_slot_gate(c, (unsigned)iface, slot, a, h);
}

// Trampoline entry, before receiver validation: a refused or unknown slot of a gated kind traps here whatever its
// register shape (C-sret calls included). Admitted slots return 0 untouched and uncounted, so they keep their exact
// existing path (receiver validation, then the dispatcher, whose xn_slot_trap_kind counts them).
static inline uint32_t xn_slot_pretrap_kind(XnSlotCounters *c, uint32_t kind, uint32_t slot, const uint64_t a[4],
                                            const XnSlotHooks *h) {
  int iface = xn_slot_iface_of_kind_id(kind);
  if (iface < 0 || xn_slot_admitted((unsigned)iface, slot)) return 0;
  return xn_slot_gate(c, (unsigned)iface, slot, a, h);
}

// One complete line (prefix + line + newline) in a single write(2), so concurrent lines never interleave.
static inline int xn_slot_write_line(int fd, const char *prefix, const char *line) {
  char buf[640];
  int n = snprintf(buf, sizeof buf, "%s%s\n", prefix ? prefix : "", line ? line : "");
  if (n < 0) return -1;
  if ((size_t)n >= sizeof buf) {
    n = (int)sizeof buf - 1;
    buf[n - 1] = '\n';
  }
  return write(fd, buf, (size_t)n) == (ssize_t)n ? 0 : -1;
}

// SLOT_COUNT for every called slot and SLOT_FIRST where recorded.
static inline void xn_slot_dump(XnSlotCounters *c, const XnSlotHooks *h) {
  if (!c || !h || !h->log) return;
  char line[512];
  for (unsigned i = 0; i < XN_SLOT_IF_N; i++) {
    for (unsigned s = 0; s < xn_slot_ifaces[i].nslots; s++) {
      uint64_t n = atomic_load_explicit(&c->count[i][s], memory_order_relaxed);
      if (!n) continue;
      const XnSlotEntry *e = &xn_slot_ifaces[i].tab[s];
      snprintf(line, sizeof line, "SLOT_COUNT iface=%s slot=%u name=%s state=%s n=%llu", xn_slot_ifaces[i].name, s,
               e->name ? e->name : "-", xn_slot_state_name(e->state), (unsigned long long)n);
      h->log(h->ctx, line);
      if (atomic_load_explicit(&c->seen[i][s], memory_order_acquire) == 2) {
        const XnSlotFirst *f = &c->first[i][s];
        const char *mod;
        uint64_t rva;
        xn_slot_caller_rva(h, f->caller, &mod, &rva);
        snprintf(line, sizeof line,
                 "SLOT_FIRST iface=%s slot=%u caller=0x%llx (%s+0x%llx) rcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx",
                 xn_slot_ifaces[i].name, s, (unsigned long long)f->caller, mod, (unsigned long long)rva,
                 (unsigned long long)f->a[0], (unsigned long long)f->a[1], (unsigned long long)f->a[2],
                 (unsigned long long)f->a[3]);
        h->log(h->ctx, line);
      }
    }
  }
}

// ---- decode: the manifest arg shape -> recorder fields (tools/abi/slot_recorder_schema.json) ----
typedef struct {
  uint8_t op;
  uint8_t n;
  uint16_t missing;                          // bit i: field i not available (stack beyond nstk, or an XMM arg)
  const char *names[XN_SLOT_ARGS_MAX];
  uint64_t v[XN_SLOT_ARGS_MAX];
} XnSlotDecoded;

static inline int xn_slot_op_is_sync_or_wait(uint8_t op) {
  return op == XN_SLOT_OP_WAIT32 || op == XN_SLOT_OP_WAIT64 || op == XN_SLOT_OP_FENCE_WAIT ||
         op == XN_SLOT_OP_SYNC_TOP || op == XN_SLOT_OP_SYNC_BOTTOM;
}

// a[0..3] = RCX, RDX, R8, R9 (after sret normalisation); stk[i] = stack argument 4 + i. Returns 0, or -1 when the slot
// has no manifest entry.
static inline int xn_slot_decode(unsigned iface, unsigned slot, const uint64_t a[4], const uint64_t *stk,
                                 unsigned nstk, XnSlotDecoded *out) {
  const XnSlotEntry *e = xn_slot_entry(iface, slot);
  memset(out, 0, sizeof *out);
  if (!e || e->state == XN_SLOT_ST_UNKNOWN) return -1;
  out->op = e->op;
  out->n = e->nargs;
  for (unsigned i = 0; i < e->nargs; i++) {
    const XnSlotArg *ar = &e->args[i];
    uint64_t v = 0;
    if (ar->loc < 4 && a) v = a[ar->loc];
    else if (ar->loc >= 4 && ar->loc < 100 && (unsigned)(ar->loc - 4) < nstk && stk) v = stk[ar->loc - 4];
    else out->missing |= (uint16_t)(1u << i);
    switch (ar->type) {
      case XN_SLOT_T_U8: v = (uint8_t)v; break;
      case XN_SLOT_T_U32: v = (uint32_t)v; break;
      default: break;
    }
#if defined(XN_MUTANT_TruncateWait64)
    // MUTANT TruncateWait64: the 64-bit wait value truncated to 32 bits.
    if (e->op == XN_SLOT_OP_WAIT64 && ar->type == XN_SLOT_T_U64 && strcmp(ar->name, "ref") == 0) v = (uint32_t)v;
#endif
    out->names[i] = ar->name;
    out->v[i] = v;
  }
#if defined(XN_MUTANT_DecodeSyncAsFlush)
  // MUTANT DecodeSyncAsFlush: a sync/wait slot decoded as a flush.
  if (xn_slot_op_is_sync_or_wait(out->op)) out->op = XN_SLOT_OP_FLUSH;
#endif
  return 0;
}

static inline int xn_slot_decoded_get(const XnSlotDecoded *d, const char *name, uint64_t *v) {
  for (unsigned i = 0; i < d->n; i++) {
    if (d->names[i] && strcmp(d->names[i], name) == 0) {
      *v = d->v[i];
      return !(d->missing & (1u << i));
    }
  }
  return 0;
}
'''


def render_header(m: dict[str, Any], a: dict[str, Any]) -> str:
    sha = hashlib.sha256(m["raw"]).hexdigest()
    ifaces = sorted(m["ifaces"].items(), key=lambda kv: kv[1]["id"])
    c = counts(m)
    kind_ids = {info["kind"]: a["kind_ids"].get(info["kind"], -1) for _, info in ifaces}
    kind_max = max([v for v in kind_ids.values() if v >= 0] + [-1]) + 1
    o: list[str] = []
    w = o.append
    w("// GENERATED by tools/abi/gen_slot_manifest.py from tools/abi/slot_manifest.toml. DO NOT EDIT.")
    w("// Console vtable slot manifest: default refuse; an unknown or refused slot traps before typed dispatch.")
    w("#ifndef XN_SLOT_MANIFEST_H")
    w("#define XN_SLOT_MANIFEST_H")
    w("")
    w("#include <stdatomic.h>")
    w("#include <stdint.h>")
    w("#include <stdio.h>")
    w("#include <string.h>")
    w("#include <unistd.h>")
    w("")
    w(f'#define XN_SLOT_MANIFEST_SHA256 "{sha}"')
    w("#define XN_SLOT_E_NOTIMPL 0x80004001u")
    w("#define XN_SLOT_MAX 192")
    w(f"#define XN_SLOT_ARGS_MAX {ARGS_MAX}")
    w(f"#define XN_SLOT_N_ADMITTED {c['admitted']}u")
    w("")
    w("enum {")
    for key, info in ifaces:
        w(f"  XN_SLOT_IF_{key.upper()} = {info['id']},")
    w(f"  XN_SLOT_IF_N = {len(ifaces)}")
    w("};")
    w("")
    w("// XnComKind values (src/app/xnative_run.m enum, checked against com_register_kind_locked by gen_slot_manifest.py --check).")
    for key, info in ifaces:
        w(f"#define XN_SLOT_KINDID_{key.upper()} {kind_ids[info['kind']]}u  // {info['kind']}")
    w(f"#define XN_SLOT_KIND_MAX {kind_max}u")
    w("// Where COM_KIND_* exist (the bridge), prove the generated ids match the enum at compile time.")
    asserts = " ".join(f'_Static_assert({info["kind"]} == XN_SLOT_KINDID_{key.upper()}, "{info["kind"]} id");'
                       for key, info in ifaces)
    w(f"#define XN_SLOT_KIND_STATIC_ASSERTS {asserts}")
    w("")
    w("enum { XN_SLOT_ST_UNKNOWN = 0, XN_SLOT_ST_REFUSE = 1, XN_SLOT_ST_UNVERIFIED = 2, XN_SLOT_ST_VERIFIED = 3 };")
    w("enum {")
    w("  XN_SLOT_F_CALLED_TITLE = 1u << 0, XN_SLOT_F_CALLED_UNPROVEN = 1u << 1, XN_SLOT_F_SILENT_NOOP = 1u << 2,")
    w("  XN_SLOT_F_DISPUTED = 1u << 3, XN_SLOT_F_EV_TITLE = 1u << 4, XN_SLOT_F_EV_LIVE = 1u << 5,")
    w("  XN_SLOT_F_EV_NAMEHINT = 1u << 6")
    w("};")
    w("enum {")
    w("  " + ", ".join(f"XN_SLOT_OP_{op.upper()} = {i}" for i, op in enumerate(OPS)))
    w("};")
    w("enum { " + ", ".join(f"XN_SLOT_T_{t.upper()} = {i}" for i, t in enumerate(TYPES)) + " };")
    w("")
    w("typedef struct { const char *name; uint8_t type; uint8_t loc; } XnSlotArg;  // loc: 0-3 RCX..R9, 4+ stack, 100+ XMM")
    w("typedef struct {")
    w("  const char *name;")
    w("  const char *dispute;")
    w("  const XnSlotArg *args;")
    w("  uint8_t state, op, nargs;")
    w("  uint16_t flags;")
    w("} XnSlotEntry;")
    w("")
    for key, info in ifaces:
        table = m["entries"][key]
        for s in sorted(table):
            args = table[s]["args"]
            if not args:
                continue
            items = ", ".join(f"{{{_cstr(a['name'])}, XN_SLOT_T_{a['type'].upper()}, {a['code']}}}" for a in args)
            w(f"static const XnSlotArg xn_slot_args_{key}_{s}[] = {{{items}}};")
    w("")
    for key, info in ifaces:
        table = m["entries"][key]
        w(f"// {info['name']} ({info['nslots']} slots), dispatched by {info['handler']}")
        w(f"static const XnSlotEntry xn_slot_tab_{key}[{info['nslots']}] = {{")
        for s in range(info["nslots"]):
            e = table.get(s)
            dis = m["tags"].get((key, s))
            if e is None:
                if dis:
                    w(f"  [{s}] = {{NULL, {_cstr(dis)}, NULL, XN_SLOT_ST_UNKNOWN, XN_SLOT_OP_NONE, 0, XN_SLOT_F_DISPUTED}},")
                continue
            fl = []
            fl.append("XN_SLOT_F_CALLED_TITLE" if e["called"] == "title" else
                      "XN_SLOT_F_CALLED_UNPROVEN" if e["called"] == "unproven" else None)
            if "silent-noop" in e["flags"]:
                fl.append("XN_SLOT_F_SILENT_NOOP")
            if dis:
                fl.append("XN_SLOT_F_DISPUTED")
            for evc, flag in (("TITLE", "XN_SLOT_F_EV_TITLE"), ("LIVE", "XN_SLOT_F_EV_LIVE"),
                              ("NAMEHINT", "XN_SLOT_F_EV_NAMEHINT")):
                if evc in e["ev"]:
                    fl.append(flag)
            flags = " | ".join(f for f in fl if f) or "0"
            st = {"refuse": "XN_SLOT_ST_REFUSE", "unverified-handler": "XN_SLOT_ST_UNVERIFIED",
                  "verified-handler": "XN_SLOT_ST_VERIFIED"}[e["state"]]
            args_ref = f"xn_slot_args_{key}_{s}" if e["args"] else "NULL"
            w(f"  [{s}] = {{{_cstr(e['name'])}, {_cstr(dis)}, {args_ref}, {st}, XN_SLOT_OP_{e['op'].upper()}, "
              f"{len(e['args'])}, {flags}}},")
        w("};")
        w("")
    w("static const struct {")
    w("  const char *name;")
    w("  uint16_t nslots;")
    w("  uint32_t kind_id;")
    w("  const XnSlotEntry *tab;")
    w("} xn_slot_ifaces[XN_SLOT_IF_N] = {")
    for key, info in ifaces:
        w(f"  {{{_cstr(info['name'])}, {info['nslots']}, XN_SLOT_KINDID_{key.upper()}, xn_slot_tab_{key}}},")
    w("};")
    w("")
    w("// XnComKind value -> manifest iface (-1: not gated).")
    by_id = {kind_ids[info["kind"]]: f"XN_SLOT_IF_{key.upper()}" for key, info in ifaces if kind_ids[info["kind"]] >= 0}
    w(f"static const int8_t xn_slot_kind_iface[XN_SLOT_KIND_MAX] = {{")
    w("  " + ", ".join(by_id.get(i, "-1") for i in range(kind_max)))
    w("};")
    w(_RUNTIME.rstrip("\n"))
    w("")
    w("#endif  // XN_SLOT_MANIFEST_H")
    return "\n".join(o) + "\n"


def render_schema(m: dict[str, Any], a: dict[str, Any]) -> str:
    sha = hashlib.sha256(m["raw"]).hexdigest()
    ifaces = sorted(m["ifaces"].items(), key=lambda kv: kv[1]["id"])
    slots = []
    for key, info in ifaces:
        for s, e in sorted(m["entries"][key].items()):
            slots.append({
                "iface": key, "iface_name": info["name"], "slot": s, "name": e["name"], "state": e["state"],
                "called": e["called"], "op": e["op"], "disputed": m["tags"].get((key, s)),
                "live_decode": a["status"].get((key, s)),
                "fields": [{"name": x["name"], "type": x["type"], "loc": x["loc"], "live_read": not x["ignored"]}
                           for x in e["args"]],
            })
    doc = {
        "schema": "xn.slot_recorder.v1",
        "generated_by": "tools/abi/gen_slot_manifest.py",
        "manifest_sha256": sha,
        "record_kinds": {
            "SLOT_FIRST": ["iface", "slot", "caller", "caller_module", "caller_rva", "rcx", "rdx", "r8", "r9"],
            "SLOT_COUNT": ["iface", "slot", "n"],
            "SLOT_UNKNOWN": ["iface", "slot", "state", "dispute", "caller", "caller_module", "caller_rva", "rcx", "rdx",
                             "r8", "r9", "n"],
            "SLOT_CALL": ["iface", "slot", "op", "fields"],
        },
        "ops": list(OPS),
        "types": list(TYPES),
    }
    head = json.dumps(doc, indent=1)
    rows = ",\n".join("  " + json.dumps(s, separators=(", ", ": ")) for s in slots)
    return head[:-2] + ',\n "slots": [\n' + rows + "\n ]\n}\n"


def check(root: Path) -> list[str]:
    """All findings of --check: invalid manifest, stale generated files, bridge disagreement."""
    try:
        m = load(root)
    except (OSError, ManifestError) as exc:
        return [f"{MANIFEST}: {exc}"]
    try:
        a = analyze(root, m)
    except (OSError, ManifestError) as exc:
        return [f"{BRIDGE}: {exc}"]
    errs: list[str] = []
    for rel, want in ((HEADER, render_header(m, a)), (SCHEMA, render_schema(m, a))):
        p = root / rel
        try:
            have = p.read_text(encoding="utf-8")
        except OSError:
            errs.append(f"{rel}: missing (run python3 tools/abi/gen_slot_manifest.py)")
            continue
        if have != want:
            errs.append(f"{rel}: stale against {MANIFEST} (run python3 tools/abi/gen_slot_manifest.py)")
    errs.extend(a["errors"])
    return errs


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", default=str(Path(__file__).resolve().parents[2]))
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--counts", action="store_true")
    args = ap.parse_args(argv)
    root = Path(args.root).resolve()
    if args.check:
        errs = check(root)
        for e in errs:
            print(e, file=sys.stderr)
        return 1 if errs else 0
    try:
        m = load(root)
    except ManifestError as exc:
        print(f"{MANIFEST}: {exc}", file=sys.stderr)
        return 1
    a = analyze(root, m)
    if args.counts:
        print(json.dumps(counts(m, a), indent=1))
        return 0
    errs = a["errors"]
    for e in errs:
        print(e, file=sys.stderr)
    (root / HEADER).write_text(render_header(m, a), encoding="utf-8")
    (root / SCHEMA).write_text(render_schema(m, a), encoding="utf-8")
    print(f"wrote {HEADER} and {SCHEMA}")
    return 1 if errs else 0


if __name__ == "__main__":
    sys.exit(main())
