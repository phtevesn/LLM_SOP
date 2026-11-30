#!/usr/bin/env bash
# Invariant test for History Based Domination (needs `make verify`).
# Runs the verification build (every history entry that is read or written is re-checked
# against an exact DP over the unvisited nodes) on small instances and also compares the
# final cost with the brute-force reference. Any violated invariant aborts the solver.
# usage: [NO_ILS=1] [FAKE_UB=1] bash tests/verify_hbd.sh [NUM_CASES] [START_SEED]
#   FAKE_UB=1 emulates a rival thread lowering the incumbent mid-search (final costs are then not
#   compared; only the history-entry invariants are checked).
#   NO_ILS=1 disables the heuristic so that the branch and bound discovers all solutions itself.
set -u
cd "$(dirname "$0")/.."
[ -x ./sop_solver_verify ] || { echo "run 'make verify' first"; exit 2; }
NUM=${1:-40}; START=${2:-5000}
TMP=$(mktemp -d); fail=0; pass=0
CONFIGS=("--threads 1 --warmup 0" "--threads 3 --warmup 0" "--threads 4 --history-mb 1 --warmup 0" "--threads 8 --warmup 0" "--threads 8 --history-mb 1")
for k in $(seq 0 $((NUM-1))); do
  seed=$((START+k)); n=$(( 9 + seed % 5 ))
  [ -n "${NO_ILS:-}" ] && n=$(( 13 + seed % 6 ))   # larger: the exact search has to find solutions itself
  dens=$(python3 -c "print([0.0,0.03,0.08,0.15,0.3][$seed % 5])")
  cmax=$(( seed % 3 == 0 ? 2 : (seed % 3 == 1 ? 9 : 100) ))
  python3 tests/gen_random_sop.py "$n" "$seed" "$dens" "$cmax" $(( (seed/5)%2 )) 0 1 > "$TMP/t.sop"
  if [ -n "${FAKE_UB:-}" ]; then ref=0; else ref=$(python3 tests/brute_force.py "$TMP/t.sop"); fi
  for cfg in "${CONFIGS[@]}"; do
    if [ -n "${FAKE_UB:-}" ]; then   # rival-thread emulation: only the entry invariants are checked
      env SOP_HBD_FAKE_UB=1 ${NO_ILS:+SOP_HBD_NO_ILS=1} ./sop_solver_verify "$TMP/t.sop" $cfg --no-header >/dev/null 2>"$TMP/err.txt"; rc=$?
      if [ $rc -eq 0 ]; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL(fake-ub) seed=$seed n=$n cfg='$cfg' rc=$rc"; grep -m1 "VERIFY" "$TMP/err.txt"; fi
      continue
    fi
    out=$(env ${NO_ILS:+SOP_HBD_NO_ILS=1} ./sop_solver_verify "$TMP/t.sop" $cfg --no-header 2>"$TMP/err.txt"); rc=$?
    cost=$(echo "$out" | awk -F, '{print $5}'); opt=$(echo "$out" | awk -F, '{print $NF}')
    if [ $rc -eq 0 ] && [ "$cost" == "$ref" ] && { [ "$opt" == "yes" ] || [ "$ref" == "-1" ]; }; then pass=$((pass+1))
    else fail=$((fail+1)); echo "FAIL seed=$seed n=$n cfg='$cfg' rc=$rc ref=$ref got=$cost optimal=$opt"; grep -m1 "VERIFY" "$TMP/err.txt"; cp "$TMP/t.sop" "/tmp/hbdv_fail_$seed.sop"; fi
  done
done
echo "HBD invariant test: $pass passed, $fail failed"
rm -rf "$TMP"
[ "$fail" -eq 0 ]
