#!/usr/bin/env bash
# Run every config in input/ and check that each one ends with all
# processes finished. Usage (from ossim/hk261_ossim_demacOprx):
#   ./scripts/run_tests.sh            # 1 round
#   ./scripts/run_tests.sh 3          # 3 rounds (catches timing races)
# Logs go to logs/<test>.out. Exit code is non-zero if any test fails.

ROUNDS=${1:-1}
TIMEOUT=${TIMEOUT:-30}
cd "$(dirname "$0")/.." || exit 1

make all >/dev/null 2>&1 || { echo "BUILD FAILED (run 'make all' to see errors)"; exit 1; }
mkdir -p logs

pass=0; total=0; failed=""
for r in $(seq 1 "$ROUNDS"); do
  for f in $(ls input | grep -v '^proc$'); do
    want=$(awk 'NR==1{print $3}' "input/$f")
    timeout "$TIMEOUT" ./os "$f" > "logs/$f.out" 2>&1
    rc=$?
    got=$(grep -c 'has finished' "logs/$f.out")
    total=$((total+1))
    if [ "$rc" -eq 0 ] && [ "$got" = "$want" ]; then
      pass=$((pass+1))
    else
      [ "$rc" -eq 124 ] && why="TIMEOUT" || why="rc=$rc"
      failed="$failed\n  round $r: $f ($why, finished $got/$want)"
    fi
  done
done

echo "PASS $pass/$total"
if [ -n "$failed" ]; then
  echo -e "FAILED:$failed"
  exit 1
fi
