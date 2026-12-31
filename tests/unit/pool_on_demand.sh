#!/bin/bash
# The short pool queue and the listing order: the real thing must pass (plain, and under both sanitizers), and every
# planted fault must be found. 1: marked before the commit. 2: no end mark. 3: check and take in two lock holds.
# 4: a late block nobody lists. 5: a page in use without its address in the pool view. 6: an extent not held while listed.
B=${1:-build}
for v in 0 _asan _tsan; do "$B/test_pool_on_demand$v" || { echo "test_pool_on_demand$v FAILED"; exit 1; }; done
for fault in 1 2 3 4 5 6; do
  out=$("$B/test_pool_on_demand$fault" 2>&1); rc=$?
  if [ $rc = 1 ] && grep -q "FAULT FOUND" <<< "$out"; then echo "planted fault $fault: $(grep -m1 'FAULT FOUND' <<< "$out")"
  else echo "planted fault $fault: MISSED (rc $rc)"; exit 1; fi
done
echo "PASS pool_on_demand with 6 planted faults found"
