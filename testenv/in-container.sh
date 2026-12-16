#!/usr/bin/env bash
# Runs inside the test container: clean build from the read-only source, then
# unit tests + X11 e2e (private Xvfb) + host smoke. Writes /out/result.
set -uo pipefail
# Leave /out removable by the host user.
trap 'chmod -R a+rwX /out 2>/dev/null || true' EXIT
. /etc/os-release
echo "== distro: ${PRETTY_NAME}"
status=0
cmake -S /src/linux -B /tmp/build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
      -DTAILREMOTE_BACKEND=x11 -DTAILREMOTE_VERSION="${TAILREMOTE_VERSION:-2.2.0}" >/out/configure.log 2>&1 || { echo "configure FAILED"; tail -30 /out/configure.log; echo FAIL configure > /out/result; exit 1; }
cmake --build /tmp/build -j"$(nproc)" >/out/build.log 2>&1 || { echo "build FAILED"; grep -E "error|Error" /out/build.log | head -30; echo FAIL build > /out/result; exit 1; }
echo "build OK"
(cd /tmp/build && ctest --output-on-failure >/out/ctest.log 2>&1) || status=1
grep -E "tests passed|Failed|Skipped|\*\*\*" /out/ctest.log
# Keep the WebRTC smoke table in the log even when it passes.
(cd /tmp/build && ctest -V -R test_x11_host_smoke 2>&1 | grep -E "^[0-9]+: ([0-9]\. |OVERALL|.*SKIPPED|status OK|typed on host|installability errors|direct |soft keyboard)" | sed 's/^[0-9]*: /  smoke: /' | tee /out/smoke.txt)
# Upstream Wayland backend must keep compiling too.
if cmake -S /src/linux -B /tmp/build-wl -DCMAKE_BUILD_TYPE=Release -DTAILREMOTE_BACKEND=wayland >/out/wayland.log 2>&1 \
   && cmake --build /tmp/build-wl -j"$(nproc)" --target tailremote >>/out/wayland.log 2>&1; then
  echo "wayland backend build OK"
else
  echo "wayland backend build FAILED"; grep -E "error" /out/wayland.log | head; status=1
fi
# Debian family: produce the .deb that testenv/run.sh install-tests in a clean image.
if command -v dpkg-deb >/dev/null 2>&1; then
  if deb=$(/src/linux/packaging/x11/build-deb.sh /tmp/build /out/deb 2>/out/deb.log); then
    echo "deb: $(basename "$deb")"
  else
    echo "deb build FAILED"; cat /out/deb.log; status=1
  fi
fi
if [ $status -eq 0 ]; then echo PASS > /out/result; else echo FAIL tests > /out/result; fi
exit $status
