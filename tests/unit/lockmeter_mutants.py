"""lockmeter_mutants.py DIR: each rule of xn_lockmeter.h taken out once; test_lockmeter must fail on the check named beside it."""
import os,subprocess,sys
d=sys.argv[1]; os.makedirs(d,exist_ok=True); src=open("include/xn_lockmeter.h").read(); bad=0
for name,old,new,want in [
  ("a condition's wait counts as a hold","{ if (xnLockIsExec(m)) xnLockDone(XN_LK_EXEC); }\nstatic inline void xnLockExecBack","{ (void)m; }\nstatic inline void xnLockExecBack","sleeper"),
  ("the wait is booked on the waiter as holder","xnLockBook((uint32_t)id, site, holder,","xnLockBook((uint32_t)id, site, site,","keeper"),
  ("never tries again","while (xnLockClock() < end)","while (0 && end)","some < .3"),
  ("every mutex counts as Exec.lock","{ return m == atomic_load_explicit(&g_xn_lock_exec, memory_order_relaxed); }","{ return m != NULL; }","rows_used() == before"),
]:
    assert src.count(old)==1,name
    open(d+"/xn_lockmeter.h","w").write(src.replace(old,new))
    subprocess.run(["clang","-arch","arm64","-mmacosx-version-min=26.4","-std=gnu11","-O2","-w","-I"+d,"tests/unit/test_lockmeter.c","-lpthread","-o",d+"/t"],check=True)
    try: out=subprocess.run([d+"/t"],capture_output=True,text=True,timeout=60).stdout
    except subprocess.TimeoutExpired: out=""
    seen=any(l.startswith("FAIL") and want in l for l in out.splitlines()); bad+=not seen
    print("seen  " if seen else "MISSED",name)
sys.exit(bad!=0)
