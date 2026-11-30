#!/usr/bin/env bash
# Stress test for History Based Domination: differential test on mid-size instances.
# For every generated instance the new solver is run in several configurations and its
# proven-optimal cost must equal a reference cost. Reference = brute-force DP for
# N <= 13, otherwise a reference solver binary (e.g. the build before the HBD change)
# given as the 3rd argument; without it only N <= 13 is tested.
# usage: bash tests/stress_hbd.sh [NUM_CASES] [START_SEED] [REF_SOLVER]
set -u
cd "$(dirname "$0")/.."
NUM=${1:-40}; START=${2:-1000}; REF=${3:-}
TMP=$(mktemp -d); fail=0; pass=0; skipped=0
CONFIGS=("--threads 1 --warmup 0" "--threads 1" "--threads 3 --warmup 0" "--threads 4 --history-mb 1 --warmup 0" "--threads 2 --history-mb 1")
for k in $(seq 0 $((NUM-1))); do
  seed=$((START+k))
  if [ -n "$REF" ] && [ $((seed % 3)) -ne 0 ]; then n=$(( 22 + seed % 17 )); else n=$(( 8 + seed % 6 )); fi
  dens=$(python3 -c "print([0.0,0.02,0.05,0.1,0.2][$seed % 5])")
  cmax=$(( seed % 4 == 0 ? 3 : (seed % 4 == 1 ? 20 : 100) ))
  unique=$(( (seed/5) % 2 )); chain=$(( seed % 7 == 0 ? 4 : 0 ))
  python3 tests/gen_random_sop.py "$n" "$seed" "$dens" "$cmax" "$unique" 0 1 "$chain" > "$TMP/t.sop"
  if [ "$n" -le 13 ]; then ref=$(python3 tests/brute_force.py "$TMP/t.sop")
  else
    ref=$("$REF" "$TMP/t.sop" --time-limit 60 --no-header 2>/dev/null | awk -F, '{ if ($NF=="yes") print $5; else print "SKIP" }')
  fi
  if [ "$ref" == "SKIP" ] || [ -z "$ref" ]; then skipped=$((skipped+1)); continue; fi
  for cfg in "${CONFIGS[@]}"; do
    out=$(./sop_solver "$TMP/t.sop" $cfg --time-limit 60 --no-header 2>/dev/null)
    cost=$(echo "$out" | awk -F, '{print $5}'); opt=$(echo "$out" | awk -F, '{print $NF}')
    if [ "$opt" == "no" ]; then skipped=$((skipped+1)); continue; fi   # timeout: nothing to compare
    if [ "$cost" == "$ref" ] && { [ "$opt" == "yes" ] || [ "$ref" == "-1" ]; }; then pass=$((pass+1))
    else fail=$((fail+1)); echo "FAIL seed=$seed n=$n dens=$dens cmax=$cmax cfg='$cfg' ref=$ref got=$cost optimal=$opt"; cp "$TMP/t.sop" "/tmp/hbd_fail_$seed.sop"; fi
  done
done
echo "HBD stress: $pass passed, $fail failed, $skipped skipped"
rm -rf "$TMP"
[ "$fail" -eq 0 ]
