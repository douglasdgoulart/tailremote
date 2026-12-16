#!/usr/bin/env bash
# Build and test the X11 backend in one distro container (kubik-style testenv).
# Usage: testenv/run.sh <distro> [out-dir]     (distros: see testenv/distros.txt)
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
DISTRO=${1:?usage: $0 <distro> [out-dir]}
OUT=$(realpath -m "${2:-$ROOT/testenv/out/$DISTRO}")
line=$(awk -v d="$DISTRO" '$1==d {print $2, $3}' "$ROOT/testenv/distros.txt")
[ -n "$line" ] || { echo "unknown distro: $DISTRO" >&2; exit 2; }
read -r CONTEXT BASE <<<"$line"
IMAGE="tailremote-testenv-$DISTRO"
# Earlier runs may leave files owned by the container user: clean via Docker.
rm -rf "$OUT" 2>/dev/null || docker run --rm -u root -v "$(dirname "$OUT"):/o" busybox rm -rf "/o/$(basename "$OUT")"
mkdir -p "$OUT"; chmod 777 "$OUT"
BUILD_ARGS=()
[ "$CONTEXT" = debian-family ] && BUILD_ARGS=(--build-arg BASE="$BASE")
if ! docker build -q "${BUILD_ARGS[@]}" -t "$IMAGE" "$ROOT/testenv/$CONTEXT" >"$OUT/image.log" 2>&1; then
  echo "FAIL image build (see $OUT/image.log)" >"$OUT/result"
  tail -15 "$OUT/image.log"
  exit 1
fi
# Pass the host GPU render nodes in (if any) so VA-API/NVENC encode works;
# the container gets the device's group, nothing on the host changes.
GPU_ARGS=()
for n in /dev/dri/renderD*; do
  [ -e "$n" ] || continue
  GPU_ARGS+=(--device "$n:$n" --group-add "$(stat -c %g "$n")")
done
set +e
docker run --rm --shm-size=256m "${GPU_ARGS[@]}" \
  -v "$ROOT:/src:ro" -v "$OUT:/out" \
  "$IMAGE" bash /src/testenv/in-container.sh
rc=$?
set -e
[ $rc -eq 0 ] || exit $rc

# Install test: the .deb into a fresh, unmodified base image of the same distro.
if [ "$(cat "$OUT/result" 2>/dev/null)" = PASS ] && ls "$OUT"/deb/*.deb >/dev/null 2>&1; then
  if docker run --rm -u root -v "$ROOT:/src:ro" -v "$OUT:/out:ro" "$BASE" \
       bash /src/testenv/install-test.sh >"$OUT/install.log" 2>&1; then
    tail -6 "$OUT/install.log"
  else
    tail -25 "$OUT/install.log"
    echo "FAIL install test" >"$OUT/result"
    exit 1
  fi
fi
