#!/bin/bash
# Runs every auto-pick scenario in its own process (a real reset clears all globals).
# usage: run_auto.sh <binary> ; runs every auto scenario in its own process
B=$(readlink -f "$1"); D=$(mktemp -d /tmp/autorun.XXXX); cd "$D"
total_p=0; total_f=0; procs_failed=0
run() { out=$("$B" "$@" 2>&1); rc=$?
  echo "$out" | grep -E "FAIL|TEST BUG|^    " | sed "s/^/[$*] /"
  line=$(echo "$out" | grep "checks passed"); p=$(echo "$line" | sed -E 's/.*passed: ([0-9]+).*/\1/'); f=$(echo "$line" | sed -E 's/.*failed: ([0-9]+).*/\1/')
  total_p=$((total_p + ${p:-0}))
  total_f=$((total_f + ${f:-0}))
  if [[ $rc -ne 0 ]]; then
    procs_failed=$((procs_failed + 1))
  fi
}
for t in udp firebase behind notarget nocamera obstacle obstacle_local wifidrop twice fbdown udpjunk; do run $t; done
for k in 0 1 2 3 4 5 6 7 8; do run stops $k; done
for k in 0 1 2 3; do run grabnow $k; done
for k in 0 1 2; do run obstacle_resume $k; done
echo "TOTAL checks passed: $total_p  failed: $total_f  (processes with failures: $procs_failed)"
[[ $total_f -eq 0 && $procs_failed -eq 0 ]]
