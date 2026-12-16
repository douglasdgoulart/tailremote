#!/usr/bin/env bash
# Runs as root in a FRESH base image (no build tools): install the .deb built
# for this distro, exercise the installed files, then remove it.
set -euo pipefail
DEB=$(ls /out/deb/*.deb | head -1)
echo "== install test: $(basename "$DEB")"
for i in 1 2 3 4 5 6; do apt-get update -qq && break; echo "apt-get update retry $i"; sleep 20; done
export DEBIAN_FRONTEND=noninteractive
# Ubuntu mirrors are sometimes mid-sync (404 on pool files): refresh and retry.
ok=0
for i in 1 2 3 4; do
  if apt-get install -y -qq "$DEB" xvfb xauth curl desktop-file-utils python3 >/tmp/apt.log 2>&1; then ok=1; break; fi
  grep -q "404  Not Found\|Hash Sum mismatch\|Unable to fetch" /tmp/apt.log || break
  echo "mirror out of sync, retry $i"; sleep 30; apt-get update -qq || true
done
[ $ok -eq 1 ] || { tail -30 /tmp/apt.log; echo "FAIL: apt could not install the package"; exit 1; }
echo "installed: $(dpkg-query -W -f='${Version}' tailremote)"

fail() { echo "FAIL: $*"; exit 1; }
for f in /usr/bin/tailremote /usr/share/tailremote/web/index.html \
         /usr/lib/systemd/user/tailremote-host.service /usr/share/applications/tailremote.desktop \
         /usr/share/icons/hicolor/scalable/apps/tailremote.svg; do
  [ -e "$f" ] || fail "missing $f"
done
desktop-file-validate /usr/share/applications/tailremote.desktop || fail "invalid .desktop"
if command -v systemd-analyze >/dev/null 2>&1; then
  systemd-analyze verify --user /usr/lib/systemd/user/tailremote-host.service 2>&1 | grep -v "^$" | grep -iv "Failed to connect\|Ignoring\|not found" && true
fi
tailremote --version | grep -q "linux/x11" || fail "--version is not the x11 build"
ldd /usr/bin/tailremote | grep -q "not found" && fail "unresolved libraries: $(ldd /usr/bin/tailremote | grep 'not found')"

useradd -m mintuser
su mintuser -c 'bash -s' <<'USER'
set -euo pipefail
Xvfb :55 -screen 0 1024x576x24 -nolisten tcp >/dev/null 2>&1 &
X=$!
trap 'kill $X $H 2>/dev/null || true' EXIT
for _ in $(seq 50); do [ -e /tmp/.X11-unix/X55 ] && break; sleep 0.1; done
export DISPLAY=:55
tailremote panel --render-preview /tmp/hub.png >/dev/null || { echo "FAIL: Hub UI could not render (cairo/pango)"; exit 1; }
tailremote up --no-serve >/tmp/host.log 2>&1 &
H=$!
for _ in $(seq 50); do curl -fs -m1 http://127.0.0.1:7442/api/status -o /tmp/s.json && break; sleep 0.2; done
python3 -c 'import json; s=json.load(open("/tmp/s.json")); d=s["displays"]; assert d[0]["width"]==1024, d; print("api/status OK", d[0]["id"], d[0]["width"], d[0]["height"])'
curl -fs http://127.0.0.1:7442/ | grep -q "<title>TailRemote</title>" || { echo "FAIL: viewer page not served from /usr/share/tailremote/web"; exit 1; }
tailremote status | tee /tmp/st.txt | head -3
grep -q "^X11: .*xtest=yes" /tmp/st.txt || { echo "FAIL: status X11 line"; exit 1; }
USER
apt-get remove -y -qq tailremote >/dev/null
[ ! -e /usr/bin/tailremote ] || fail "binary left after remove"
echo "install test PASS"
