# X11 test environment for Fedora (same interface as ../debian-family).
FROM fedora:latest

RUN dnf -y install --setopt=install_weak_deps=False \
        gcc make cmake pkgconf-pkg-config openssl-devel \
        wayland-devel wayland-protocols-devel pipewire-devel \
        libX11-devel libXext-devel libXtst-devel libXfixes-devel libXdamage-devel libXrandr-devel \
        xorg-x11-server-Xvfb setxkbmap xkbcomp xsel xclip cairo pango python3 curl procps-ng which chromium dejavu-sans-fonts \
    && dnf clean all

# Fedora's own VA drivers have H.264 encode disabled; the Intel driver with
# H.264 lives in RPM Fusion. Enabled inside this test image only.
RUN dnf -y install \
        "https://mirrors.rpmfusion.org/free/fedora/rpmfusion-free-release-$(rpm -E %fedora).noarch.rpm" \
        "https://mirrors.rpmfusion.org/nonfree/fedora/rpmfusion-nonfree-release-$(rpm -E %fedora).noarch.rpm" \
    && dnf -y install --setopt=install_weak_deps=False --skip-unavailable \
        intel-media-driver libva mesa-va-drivers-freeworld \
    && dnf clean all
ENV TR_CHROME_NO_SANDBOX=1

RUN useradd -m tester
USER tester
WORKDIR /home/tester
