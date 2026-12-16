# X11 test environment for Debian-family distros (Linux Mint, LMDE, Ubuntu, Debian).
# Same interface for every distro: build deps + Xvfb + xsel, non-root "tester".
ARG BASE=linuxmintd/mint22.2-amd64
FROM ${BASE}

ENV DEBIAN_FRONTEND=noninteractive
# Mirrors are sometimes mid-sync (hash mismatch): retry, then fall back to the
# indexes already downloaded instead of failing the whole build.
RUN echo 'Acquire::Retries "5";' > /etc/apt/apt.conf.d/80retries \
    && printf '#!/bin/sh\nfor i in 1 2 3 4 5 6; do apt-get update && exit 0; echo "apt-get update failed ($i), retrying"; sleep 30; done\nexit 1\n' >/usr/local/bin/apt-update-retry \
    && chmod +x /usr/local/bin/apt-update-retry
RUN apt-update-retry && apt-get install -y --no-install-recommends \
        build-essential cmake pkg-config ca-certificates \
        libssl-dev libwayland-dev wayland-protocols libpipewire-0.3-dev \
        libx11-dev libxext-dev libxtst-dev libxfixes-dev libxdamage-dev libxrandr-dev \
        xvfb xauth xsel xclip x11-xkb-utils python3 curl procps \
        libcairo2 libpango-1.0-0 libpangocairo-1.0-0 \
    && rm -rf /var/lib/apt/lists/*
# Chromium for the WebRTC release smoke, where the distro ships a real .deb
# (Mint, LMDE, Debian). Ubuntu only has a snap stub: the smoke is skipped there.
RUN apt-update-retry && (apt-get install -y --no-install-recommends chromium fonts-dejavu-core \
        || echo "no chromium .deb: WebRTC smoke will be skipped") \
    && rm -rf /var/lib/apt/lists/*
# VA-API drivers so the host's hardware encoder works when run.sh passes the
# host GPU in (--device /dev/dri, read-only use of the device).
RUN apt-update-retry && (apt-get install -y --no-install-recommends libva-drm2 intel-media-va-driver mesa-va-drivers \
        || apt-get install -y --no-install-recommends libva-drm2 mesa-va-drivers || true) \
    && rm -rf /var/lib/apt/lists/*
ENV TR_CHROME_NO_SANDBOX=1

RUN useradd -m tester
USER tester
WORKDIR /home/tester
