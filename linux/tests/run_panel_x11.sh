#!/usr/bin/env bash
# Hub window e2e on X11 (inside a private Xvfb via run_x11_e2e.sh):
#   1. seeded fuzz: random clicks/keys/resizes must finish with [panel-fuzz] PASS
#   2. interactive: window appears with a rendered UI and closes on WM_DELETE.
# Usage: run_x11_e2e.sh run_panel_x11.sh <tailremote> <x11_window_probe> [out.ppm]
set -euo pipefail
BIN=$1; PROBE=$2; SHOT=${3:-}
TMPH=$(mktemp -d)
export HOME="$TMPH" XDG_CONFIG_HOME="$TMPH/.config" TAILREMOTE_PANEL_NO_PEER_PROBE=1

if ! "$BIN" panel --render-preview "$TMPH/preview.png" >/dev/null 2>&1; then
  echo "SKIPPED: Hub UI needs libcairo2 + libpango (not installed here)"
  exit 77
fi

for seed in 1 7 42; do
  out=$(timeout 60 "$BIN" panel --port 1 --fuzz-seed "$seed" --fuzz-steps 240 2>&1) || { echo "$out"; echo "fuzz seed=$seed crashed"; exit 1; }
  echo "$out" | grep -q "\[panel-fuzz\] PASS" || { echo "$out"; echo "fuzz seed=$seed did not pass"; exit 1; }
  echo "fuzz seed=$seed OK"
done

"$BIN" panel --port 1 >"$TMPH/panel.log" 2>&1 &
pid=$!
rc=0
"$PROBE" TailRemote 10 $SHOT || rc=$?
for _ in $(seq 1 50); do kill -0 "$pid" 2>/dev/null || break; sleep 0.1; done
if kill -0 "$pid" 2>/dev/null; then
  kill "$pid"; echo "panel did not close on WM_DELETE_WINDOW"; cat "$TMPH/panel.log"; exit 1
fi
wait "$pid" || { echo "panel exited non-zero"; cat "$TMPH/panel.log"; exit 1; }
[ $rc -eq 0 ] || { echo "probe failed rc=$rc"; cat "$TMPH/panel.log"; exit 1; }
echo "panel OK"
