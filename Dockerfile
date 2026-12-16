# SPDX-License-Identifier: GPL-3.0-or-later
# Runs unmodified iOS (arm64e), and experimentally macOS, natively on an arm64 Linux Docker
# host via ikernel (including Apple Silicon Macs via OrbStack, Docker Desktop, or Colima).
# Contains no Apple firmware: on first start, entrypoint.sh downloads the required
# IPSW members into /data (or uses a local *.ipsw placed in /data/firmware).
#
# Build locally:
#   docker build -t idroid .
#   # or: docker compose up --build
#
# Run (requires arm64 Linux >= 5.13 or Apple Silicon Docker VM, >= 8 GB RAM allocated to Docker, ~40 GB disk):
#   docker run --rm -it --platform linux/arm64 --security-opt seccomp=unconfined \
#     -p 127.0.0.1:8080:8080 -v idroid-data:/data ghcr.io/ducminh1110/idroid:latest
# Then open http://127.0.0.1:8080 (set -p 127.0.0.1:27042:27042 for tools/panel.py).
#
# Run macOS 27.2.1 (experimental, MacBook Air M1; ~14 GB download, ~65 GB disk) instead of
# the iPhone by choosing its device. The files live in /data/mac, beside the phone's in /data:
#   docker run ... -e IDROID_DEVICE=MacBookAir10,1 ...
# macOS needs a Metal device and has no CPU fallback. The image carries gpu-host (Metal's commands
# on Vulkan: scripts/build-gpu-linux.sh) and Mesa's drivers; llvmpipe draws on the CPU, a GPU's
# driver is used with `--device /dev/dri`. The guest's Metal driver, reims-graphics.bundle, needs
# Xcode: the Docker workflow's macOS job builds it into docker/gpu-bundle-mac/ before the image
# is built. A local `docker build` has none: mount one at /opt/idroid/guest/reims-graphics.bundle.
# The web viewer shows a landscape desktop with a real mouse, the keyboard and scrolling.
# IDROID_MAC_PANEL=WxH[@PPI] sets its size (default 1920x1080@166 with a GPU, 1280x720@166 without); IDROID_GPU=0 starts no GPU host.
#
# Optional macOS/Xcode-built guest components (mounted read-only under /opt/idroid/guest/):
#   -v ./build/guest-dns/idroid-dns:/opt/idroid/guest/idroid-dns:ro               (Network.framework DNS)
#   -v ./build/guest-audio/iDroidAudio.driver:/opt/idroid/guest/iDroidAudio.driver:ro  (PCM audio on :27043)
#   -v ./build/guest-installer/idroid-installd:/opt/idroid/guest/idroid-installd:ro    (.ipa installer)
# and, for IDROID_DEVICE=MacBookAir10,1, the macOS builds (scripts/build-dns.sh, build-audio.sh):
#   -v ./build/guest-dns/idroid-dns-mac:/opt/idroid/guest/idroid-dns-mac:ro
#   -v ./build/guest-audio-mac/iDroidAudio.driver:/opt/idroid/guest/iDroidAudio-mac.driver:ro

FROM gcc:14 AS ikernel-builder
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends cmake ninja-build && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY kernel ./kernel
RUN cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
 && cmake --build /build \
 && strip /build/ikernel

FROM golang:1.26 AS fwprep-builder
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends patch zlib1g-dev && rm -rf /var/lib/apt/lists/*
WORKDIR /src/tools/fwprep
COPY tools/fwprep/go.mod tools/fwprep/go.sum ./
RUN go mod download
COPY tools/fwprep ./
RUN CGO_ENABLED=1 ./with-apfs.sh build -trimpath -ldflags="-s -w" -o /build/fwprep . \
 && MODS="$(go env GOMODCACHE)" \
 && { \
      echo "== Go $(go env GOVERSION)"; cat "$(go env GOROOT)/LICENSE"; echo; \
      if [ -f aea/LICENSE ]; then echo "== tools/fwprep/aea"; cat aea/LICENSE; echo; fi; \
      go version -m /build/fwprep | awk '$1 == "dep" { print $2, $3 }' | while read -r mod ver; do \
        dir="$MODS/$(echo "$mod" | sed 's/[A-Z]/!&/g' | tr 'A-Z' 'a-z')@$ver"; \
        lic="$(ls "$dir"/LICENSE* "$dir"/LICENCE* "$dir"/COPYING* "$dir"/UNLICENSE* 2>/dev/null | head -n 1)"; \
        echo "== $mod $ver"; \
        if [ -n "$lic" ]; then cat "$lic"; else echo "(no license file: https://pkg.go.dev/$mod@$ver)"; fi; \
        echo; \
      done; \
    } > /build/NOTICES.txt

# The GPU's host for macOS (gpu/host, scripts/build-gpu-linux.sh): reims-vgpu's library, which
# carries the guest's Metal commands out on Vulkan, built from the pinned sources and this tree's
# patches (gpu/sources.lock, gpu/patches). Debian trixie like the image it goes into: its glibc and
# Mesa are what the library runs on there.
FROM debian:trixie-slim AS gpu-builder
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \
      ca-certificates curl git build-essential cmake ninja-build pkg-config python3 binutils \
      libasound2-dev libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxfixes-dev libxi-dev \
      libxss-dev libxtst-dev libxkbcommon-dev libdrm-dev libgbm-dev libgl-dev libegl-dev \
      libdbus-1-dev libudev-dev libwayland-dev wayland-protocols libdecor-0-dev libvulkan-dev \
    && rm -rf /var/lib/apt/lists/*
ENV RUSTUP_HOME=/opt/rustup CARGO_HOME=/opt/cargo PATH=/opt/cargo/bin:$PATH
RUN curl -fsSL https://sh.rustup.rs | sh -s -- -y --profile minimal --default-toolchain none
WORKDIR /src
COPY gpu/sources.lock gpu/env.sh ./gpu/
COPY gpu/patches ./gpu/patches
COPY gpu/host ./gpu/host
COPY scripts/gpu-sources.sh scripts/build-gpu-linux.sh ./scripts/
COPY kernel ./kernel
# --build-arg GPU_KEEP_SYMBOLS=1 keeps the library's function names, for profiling with perf.
ARG GPU_KEEP_SYMBOLS=
RUN scripts/gpu-sources.sh reims-vgpu metal2vulkan \
 && (cd work/src/reims-vgpu && rustup toolchain install) \
 && GPU_KEEP_SYMBOLS=$GPU_KEEP_SYMBOLS scripts/build-gpu-linux.sh /out

FROM debian:trixie-slim
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \
      ca-certificates \
      zlib1g \
      python3 \
      python3-pil \
      tini \
      libvulkan1 \
      mesa-vulkan-drivers \
    && rm -rf /var/lib/apt/lists/*

COPY --from=ikernel-builder /build/ikernel /usr/local/bin/ikernel
COPY --from=fwprep-builder /build/fwprep /usr/local/bin/fwprep
COPY --from=fwprep-builder /build/NOTICES.txt /usr/share/doc/idroid/NOTICES.txt
COPY --from=gpu-builder /out/bin /opt/idroid/gpu/bin
COPY --from=gpu-builder /out/lib /opt/idroid/gpu/lib
COPY LICENSE /usr/share/doc/idroid/LICENSE
COPY tools/panel.py /opt/idroid/tools/panel.py
COPY docker/ /opt/idroid/docker/
RUN chmod +x /opt/idroid/docker/entrypoint.sh /opt/idroid/docker/fetch-firmware.py /opt/idroid/docker/web-panel.py /opt/idroid/tools/panel.py

ENV IDROID_DATA=/data \
    IDROID_DEVICE=iPhone14,7 \
    IDROID_GPU=1 \
    IDROID_PANEL_BIND=0.0.0.0 \
    IDROID_PANEL_PORT=27042 \
    IDROID_WEB_PORT=8080 \
    IDROID_REFRESH=60

VOLUME ["/data"]
EXPOSE 8080 27042 27043

ENTRYPOINT ["/usr/bin/tini", "-g", "--", "/opt/idroid/docker/entrypoint.sh"]
