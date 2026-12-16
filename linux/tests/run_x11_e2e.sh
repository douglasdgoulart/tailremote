#!/usr/bin/env bash
# Run an X11 e2e binary inside a private Xvfb so it never touches the
# user's live desktop session. Usage: run_x11_e2e.sh <binary> [args...]
set -euo pipefail
if ! command -v Xvfb >/dev/null 2>&1; then
  echo "Xvfb not installed; skipping (apt install xvfb)" >&2
  exit 77
fi

# Pick a free display number.
num=90
while [ -e "/tmp/.X11-unix/X${num}" ] || [ -e "/tmp/.X${num}-lock" ]; do
  num=$((num + 1))
done

Xvfb ":${num}" -screen 0 "${TR_XVFB_SCREEN:-1280x720x24}" -nolisten tcp +extension RANDR \
  +extension DAMAGE +extension XFIXES +extension XTEST +extension MIT-SHM >/dev/null 2>&1 &
xvfb_pid=$!
trap 'kill "${xvfb_pid}" 2>/dev/null || true; wait "${xvfb_pid}" 2>/dev/null || true' EXIT

for _ in $(seq 1 50); do
  [ -e "/tmp/.X11-unix/X${num}" ] && break
  sleep 0.1
done

export DISPLAY=":${num}"
export TR_X11_E2E_XVFB=1
unset XAUTHORITY
"$@"
