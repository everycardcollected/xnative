"""Plants faults in src/exec/xn_places.m, one at a time; tests/unit/test_xn_places.m must fail with each."""
import os, shlex, subprocess, sys
build, cc, rest = sys.argv[1], shlex.split(sys.argv[2]), shlex.split(sys.argv[3])
src = open("src/exec/xn_places.m").read()
FAULTS = [
    ("work that is under way is forgotten when a texture goes", "p->_host.handed(p->_host.ctx, at);", "(void)0;"),
    ("only tickets count, not the async present", "p->_host.handed(p->_host.ctx, at);", "{ p->_host.handed(p->_host.ctx, at); at[3] = 0; }"),
    ("everything counts as ended", "p->_host.ended(p->_host.ctx, at);", "for (int i = 0; i < XN_PLACES_LINES; i++) at[i] = UINT64_MAX;"),
    ("the place is not tied to the texture", "objc_setAssociatedObject(t, &kLease, lease, OBJC_ASSOCIATION_RETAIN);", "objc_setAssociatedObject(t, &kLease, lease, OBJC_ASSOCIATION_ASSIGN);"),
    ("a view of a view is not known as placed", "tex = tex.parentTexture)", "tex = nil)"),
    ("a place in a heap that is not on the list yet", "(void)xnLedgerEnsureCommittedMtl(p->_ledger, h, nil, nil, nil, XN_LEDGER_COMMIT_BEFORE_PUBLISH);\n  if (xnLedgerIsCommitted(p->_ledger, xnLedgerPtrMtl(h))) return h;", "return h;"),
    ("a released heap stays on the list", "(void)xnLedgerCommit(p->_ledger, XN_LEDGER_COMMIT_BEFORE_MAP);", ""),
    ("no small buffer after a released heap", "if (!trigger) trigger = last;", ""),
    ("each release puts the small buffer off", "if (!trigger) trigger = last;", "trigger = last;"),
    ("no small buffer for heaps that came after the first", "trigger = last > trigger ? last : 0;", "trigger = 0;"),
    ("a large heap goes while the GPU works", "done &= g->_at[l] <= at[l];", "(void)0;"),
    ("a large heap waits only for tickets", "for (int l = 0; l < XN_PLACES_LINES; l++) done", "for (int l = 0; l < 1; l++) done"),
    ("a large heap stays on the list at the end", "for (id<MTLHeap> h in _big) xnLedgerRemoveMtl(_ledger, h);", ""),
    ("the buffer keeps a large heap alive", "[p->_big removeObjectForKey:g->_heap];", ""),
    ("the worker is woken and does not know why", "if (p->_make || ", "if ("),
    ("a taken spare heap wakes nobody", "_make = _poked = YES; pthread_cond_signal(&_wake);", "_make = YES;"),
]
missed = 0
for i, (what, a, b) in enumerate(FAULTS):
    assert src.count(a) == 1, what
    m, exe = f"{build}/glue_mutant.m", f"{build}/glue_mutant"
    open(m, "w").write(src.replace(a, b))
    subprocess.run(cc + ["-Wno-error", "-w", m, "tests/unit/test_xn_places.m"] + rest + ["-o", exe], check=True, stderr=subprocess.DEVNULL)
    try: rc = subprocess.run([exe], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=60).returncode
    except subprocess.TimeoutExpired: rc = "timeout"
    print(f"{'found ' if rc else 'MISSED'} {what} ({rc})")
    missed += not rc
    for f in (m, exe): os.remove(f)
print(f"{len(FAULTS) - missed} of {len(FAULTS)} found")
sys.exit(missed != 0)
