#!/usr/bin/env bash
# Host-level e2e on X11: start the real `tailremote up` on the current
# (private Xvfb) display, check the HTTP API reports the X11 monitors, then run
# the upstream WebRTC release smoke (headless Chrome: page, video frames
# decoded, DataChannel input, CLI, clipboard) when a Chrome/Chromium exists.
# Usage: run_x11_e2e.sh run_host_smoke.sh <tailremote-binary> <web-dir> [animator]
# Run on an 800x450 screen: headless Chrome offers H.264 level 3.1, which at
# 60 fps fits 800x450, so the stream must arrive at the native screen size.
set -euo pipefail
BIN=$(realpath "$1"); WEB=$(realpath "$2")
ANIM=${3:-$(dirname "$BIN")/x11_animator}
HERE=$(cd "$(dirname "$0")" && pwd)
PORT=${TR_SMOKE_PORT:-17581}

TMPH=$(mktemp -d)
export HOME="$TMPH" XDG_CONFIG_HOME="$TMPH/.config" XDG_RUNTIME_DIR="$TMPH/run"
mkdir -p "$XDG_RUNTIME_DIR" "$TMPH/Downloads"; chmod 700 "$XDG_RUNTIME_DIR"

"$ANIM" &
anim=$!
"$BIN" up --port "$PORT" --https-port $((PORT + 1)) --no-serve --allow-local --web-dir "$WEB" \
  >"$TMPH/host.log" 2>&1 &
host=$!
cleanup() { kill "$host" "$anim" 2>/dev/null || true; wait "$host" "$anim" 2>/dev/null || true; }
trap cleanup EXIT

for _ in $(seq 1 50); do
  curl -fs -m 1 "http://127.0.0.1:$PORT/api/status" >"$TMPH/status.json" 2>/dev/null && break
  sleep 0.2
done
python3 - "$TMPH/status.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
d = s["displays"]
assert d and d[0]["width"] > 0 and any(x["primary"] for x in d), d
assert s["platform"] == "linux", s["platform"]
assert s.get("virtualDisplays") is False, "X11 cannot create virtual displays"
print("status OK:", [(x["id"], x["width"], x["height"]) for x in d])
PY
# ---- Direct Network is on by default (X11 port) -------------------------
DPORT=$(python3 -c 'import json,sys; d=json.load(open(sys.argv[1]))["direct"]; assert d["enabled"] is True, d; assert d["token"], d; print(d["port"])' "$TMPH/status.json")
TOKEN=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["direct"]["token"])' "$TMPH/status.json")
# A non-loopback address of this machine/container (loopback skips the token).
IP=$(python3 -c 'import socket; s=socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.connect(("10.255.255.255", 1)); print(s.getsockname()[0])' 2>/dev/null || true)
case "$IP" in ""|127.*) echo "direct check needs a non-loopback address"; exit 1;; esac
code=$(curl -s -o /dev/null -w '%{http_code}' "http://$IP:$DPORT/api/status")
[ "$code" = 401 ] || { echo "direct /api/status without token: HTTP $code (want 401)"; exit 1; }
curl -fs -c "$TMPH/jar" "http://$IP:$DPORT/?token=$TOKEN" | grep -q "<title>TailRemote</title>" \
  || { echo "direct /?token= did not serve the viewer"; exit 1; }
curl -fs -b "$TMPH/jar" "http://$IP:$DPORT/api/status" >/dev/null || { echo "direct cookie auth failed"; exit 1; }
grep -q "tr_auth" "$TMPH/jar" && curl -s -D - -o /dev/null "http://$IP:$DPORT/?token=$TOKEN" | grep -qi "^Set-Cookie: tr_auth=.*Max-Age=2592000" \
  || { echo "direct auth cookie is not persistent (Max-Age missing)"; exit 1; }
echo "direct OK: http://$IP:$DPORT/?token=*** (401 without token, cookie after token)"
"$BIN" status --port "$PORT" >"$TMPH/cli.txt" || true
grep -q "(linux/x11)" "$TMPH/cli.txt" && grep -q "^X11: .*xtest=yes" "$TMPH/cli.txt" || { cat "$TMPH/cli.txt"; echo "status output missing X11 lines"; exit 1; }

if grep -q "encoder=none" "$TMPH/cli.txt"; then
  echo "WebRTC smoke SKIPPED: no hardware H.264 encoder (VA-API/NVENC) in this environment"
  exit 77
fi
CHROME_ENV=${CHROME:-}
CHROME=""
for c in "$CHROME_ENV" google-chrome chromium chromium-browser google-chrome-stable; do
  [ -n "$c" ] && command -v "$c" >/dev/null 2>&1 || continue
  # Ubuntu's chromium is a snap stub that cannot run in a container.
  timeout 20 "$(command -v "$c")" --headless=new --no-sandbox --version >/dev/null 2>&1 \
    && { CHROME=$(command -v "$c"); break; }
done
if [ -z "$CHROME" ]; then
  echo "WebRTC smoke SKIPPED: no Chrome/Chromium in this environment"
  exit 77
fi
# "Install app" on Chrome: ask Chrome itself (DevTools installability check).
python3 "$HERE/pwa_installable.py" "http://127.0.0.1:$PORT/" "$CHROME" || { echo "viewer is not installable as a PWA"; exit 1; }

# Phone soft keyboard end to end, on the user's layout (us altgr-intl: dead keys).
REC=$(dirname "$BIN")/x11_key_recorder
if [ -x "$REC" ] && command -v setxkbmap >/dev/null 2>&1; then
  setxkbmap -layout us -variant altgr-intl
  kill "$anim" 2>/dev/null || true   # the animator window would steal focus
  "$REC" "$TMPH/typed.txt" 2500 >"$TMPH/rec.log" 2>&1 &
  rec=$!
  for _ in $(seq 1 30); do grep -q ready "$TMPH/rec.log" 2>/dev/null && break; sleep 0.1; done
  python3 "$HERE/soft_keyboard_e2e.py" "http://127.0.0.1:$PORT/" "$CHROME" "$TMPH/typed.txt" \
    || { wait "$rec" 2>/dev/null; echo "soft keyboard e2e FAILED"; tail -20 "$TMPH/host.log"; exit 1; }
  wait "$rec" 2>/dev/null || true
  setxkbmap -layout us
  "$ANIM" &
  anim=$!
else
  echo "soft keyboard e2e SKIPPED (no recorder or setxkbmap)"
fi

# The smoke calls `<cli> status` without --port: wrap it.
CLI="$TMPH/tailremote-cli"
printf '#!/bin/sh\nexec "%s" "$@" --port %s\n' "$BIN" "$PORT" >"$CLI"; chmod +x "$CLI"
AUDIO_ARGS=(--skip-audio-tone)
grep -q "pipewire=ok" "$TMPH/cli.txt" || { AUDIO_ARGS=(--skip-audio); echo "audio check SKIPPED: no PipeWire server"; }
python3 "$HERE/../../tests/e2e/release_smoke.py" --url "http://127.0.0.1:$PORT" \
  "${AUDIO_ARGS[@]}" --clipboard --cli "$CLI" --chrome "$CHROME" --timeout 40 || {
  echo "---- host log"; tail -40 "$TMPH/host.log"
  echo "---- host status"; "$BIN" status --port "$PORT" || true
  curl -fs -m 2 "http://127.0.0.1:$PORT/api/status" | python3 -c 'import json,sys; s=json.load(sys.stdin); print("lastSessionError:", s.get("lastSessionError")); print("sessions:", s.get("sessions"))' || true
  exit 1; }

# ---- Token survives a restart; full WebRTC session over the Direct URL ----
kill "$host" 2>/dev/null || true; wait "$host" 2>/dev/null || true
"$BIN" up --port "$PORT" --https-port $((PORT + 1)) --no-serve --allow-local --web-dir "$WEB" \
  >"$TMPH/host2.log" 2>&1 &
host=$!
for _ in $(seq 1 50); do
  curl -fs -m 1 "http://127.0.0.1:$PORT/api/status" >"$TMPH/status2.json" 2>/dev/null && break
  sleep 0.2
done
TOKEN2=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["direct"]["token"])' "$TMPH/status2.json")
[ "$TOKEN2" = "$TOKEN" ] || { echo "direct token changed across restart"; exit 1; }
echo "direct token persisted across restart"
python3 "$HERE/../../tests/e2e/release_smoke.py" --url "http://$IP:$DPORT/?token=$TOKEN" \
  "${AUDIO_ARGS[@]}" --cli "$CLI" --chrome "$CHROME" --timeout 40 || {
  echo "---- host log"; tail -40 "$TMPH/host2.log"; exit 1; }
