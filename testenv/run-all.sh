#!/usr/bin/env bash
# Run the whole suite on every distro in testenv/distros.txt, in parallel.
# Usage: testenv/run-all.sh [distro...]   Exit code != 0 if any distro fails.
set -uo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
mapfile -t ALL < <(awk '!/^#/ && NF {print $1}' "$ROOT/testenv/distros.txt")
DISTROS=("${@:-${ALL[@]}}")
[ $# -gt 0 ] && DISTROS=("$@")
OUTROOT="$ROOT/testenv/out"
mkdir -p "$OUTROOT"
declare -A PIDS
for d in "${DISTROS[@]}"; do
  "$ROOT/testenv/run.sh" "$d" "$OUTROOT/$d" >"$OUTROOT/$d.log" 2>&1 &
  PIDS[$d]=$!
done
fail=0
printf '%-10s %s\n' DISTRO RESULT
for d in "${DISTROS[@]}"; do
  wait "${PIDS[$d]}"; rc=$?
  res=$(cat "$OUTROOT/$d/result" 2>/dev/null || echo "FAIL (rc=$rc, see testenv/out/$d.log)")
  printf '%-10s %s\n' "$d" "$res"
  [ "$res" = PASS ] || fail=1
done
exit $fail
