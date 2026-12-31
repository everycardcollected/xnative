#!/bin/bash
# The gate for short copies: the real thing must pass, and every planted fault must be found.
# A run in which too little happened (rc 2) is neither a pass nor a find.
B=${1:-build}
"$B/test_mem_gate0" 12 || exit 1
for fault in 1 2 3 4 5 6 7 8 9; do
  "$B/test_mem_gate$fault" 10 > /dev/null 2> "$B/gate_fault.txt"
  rc=$?
  if [ $rc = 1 ] && grep -q "FAULT FOUND" "$B/gate_fault.txt"; then
    echo "planted fault $fault: $(grep -m1 'FAULT FOUND' "$B/gate_fault.txt")"
  else
    echo "planted fault $fault: MISSED (rc $rc)"; exit 1
  fi
done
echo "PASS test_mem_gate"
