#!/bin/bash
# Pages that keep their address: the real thing must pass (plain and under the address sanitizer) and every planted fault must
# be found. 1: used again before the GPU is done. 2: a missing side stays unmapped. 3: an unmap after a map of the same batch
# is taken for an ordinary one. 4: a side an earlier use left mapped stays. 5: a page given up stays mapped for the GPU, seen at the end of the batch.
# 6: no limit on what the pool grows for kept pages. 7: it goes on growing while the Mac is short of memory.
# 8: an address unmapped twice loses the page it is kept with.
B=${1:-build}
for v in 0 _asan; do "$B/test_stay_put$v" || { echo "test_stay_put$v FAILED"; exit 1; }; done
for fault in 1 2 3 4 5 6 7 8; do
  out=$("$B/test_stay_put$fault" 2>&1); rc=$?
  if [ $rc = 1 ] && grep -q "FAULT FOUND" <<< "$out"; then echo "planted fault $fault: $(grep -m1 'FAULT FOUND' <<< "$out")"
  else echo "planted fault $fault: MISSED (rc $rc)"; exit 1; fi
done
echo "PASS stay_put with 8 planted faults found"
