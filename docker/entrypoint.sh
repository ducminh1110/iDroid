#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

DATA="${IDROID_DATA:-/data}"
DEVICE="${IDROID_DEVICE:-iPhone14,7}"
MAC_DEVICE="MacBookAir10,1"
STATE="$DATA"
if [ "$DEVICE" = "$MAC_DEVICE" ]; then
  # macOS (experimental) keeps its firmware and root beside the phone's, as the Android app
  # does in files/mac/: one /data volume can hold both, and switching IDROID_DEVICE between
  # them never reinstalls either.
  STATE="$DATA/mac"
fi
FW_DIR="$STATE/firmware"
ROOT_DIR="$STATE/root"
PANEL_PORT="${IDROID_PANEL_PORT:-27042}"
WEB_PORT="${IDROID_WEB_PORT:-8080}"
REFRESH="${IDROID_REFRESH:-60}"

mkdir -p "$FW_DIR"

if [ ! -f "$ROOT_DIR/.system-volume" ] || [ ! -f "$ROOT_DIR/private/var/.data-volume" ]; then
  echo "[idroid] rootfs not initialized in $ROOT_DIR (device=$DEVICE)"
  LOCAL_IPSW="$(find "$FW_DIR" -maxdepth 1 -name '*.ipsw' | head -n 1 || true)"
  KEEP_FLAG=()
  if [ "${IDROID_KEEP_FIRMWARE:-0}" = "1" ]; then
    KEEP_FLAG=(-keep)
  fi
  if [ -n "$LOCAL_IPSW" ]; then
    echo "[idroid] installing from local IPSW: $LOCAL_IPSW"
    fwprep install -local-ipsw -firmware "$FW_DIR" -root "$ROOT_DIR" -ikernel /usr/local/bin/ikernel -device "$DEVICE" "${KEEP_FLAG[@]}" < "$LOCAL_IPSW"
  else
    python3 /opt/idroid/docker/fetch-firmware.py --device "$DEVICE" --out "$FW_DIR"
    echo "[idroid] preparing rootfs with fwprep install (device=$DEVICE)..."
    fwprep install -firmware "$FW_DIR" -root "$ROOT_DIR" -ikernel /usr/local/bin/ikernel -device "$DEVICE" "${KEEP_FLAG[@]}"
  fi
fi

# Install optional guest components if mounted under /opt/idroid/guest
REFRESH_JOBS=0
if [ "$DEVICE" = "$MAC_DEVICE" ]; then
  # The macOS builds of the guest components (scripts/build-dns.sh and scripts/build-audio.sh
  # make them next to the iOS ones, with a macOS SDK). The iOS ones are not installed here.
  # Without idroid-dns macOS has no network service and says it is offline (Safari: "You Are
  # Not Connected to the Internet"): the daemon publishes en0 and its DNS server to configd,
  # and the sockets themselves go through the host's. The image carries it in
  # docker/guest-mac/ (the Docker workflow puts it there).
  for d in /opt/idroid/guest/idroid-dns-mac /opt/idroid/docker/guest-mac/idroid-dns-mac; do
    if [ -f "$d" ]; then
      mkdir -p "$ROOT_DIR/usr/libexec"
      cp -f "$d" "$ROOT_DIR/usr/libexec/idroid-dns"
      chmod 755 "$ROOT_DIR/usr/libexec/idroid-dns"
      break
    fi
  done
  if [ -f /opt/idroid/guest/iDroidAudio-mac.driver/Contents/MacOS/iDroidAudio ] \
     && [ -f /opt/idroid/guest/iDroidAudio-mac.driver/Contents/Info.plist ]; then
    HAL_DIR="$ROOT_DIR/Library/Audio/Plug-Ins/HAL/iDroidAudio.driver"
    mkdir -p "$HAL_DIR/Contents/MacOS"
    cp -f /opt/idroid/guest/iDroidAudio-mac.driver/Contents/MacOS/iDroidAudio "$HAL_DIR/Contents/MacOS/iDroidAudio"
    cp -f /opt/idroid/guest/iDroidAudio-mac.driver/Contents/Info.plist "$HAL_DIR/Contents/Info.plist"
    chmod 755 "$HAL_DIR/Contents/MacOS/iDroidAudio"
    chmod 644 "$HAL_DIR/Contents/Info.plist"
  fi
  # fwprep job refreshes macOS's launchd pruning, shared-cache patches and DNS job. The app
  # runs it at every boot, so a root an older image prepared is brought up to date.
  REFRESH_JOBS=1
else
  if [ -f /opt/idroid/guest/idroid-dns ]; then
    mkdir -p "$ROOT_DIR/usr/libexec"
    cp -f /opt/idroid/guest/idroid-dns "$ROOT_DIR/usr/libexec/idroid-dns"
    chmod 755 "$ROOT_DIR/usr/libexec/idroid-dns"
    REFRESH_JOBS=1
  fi

  if [ -f /opt/idroid/guest/idroid-installd ]; then
    mkdir -p "$ROOT_DIR/usr/libexec"
    cp -f /opt/idroid/guest/idroid-installd "$ROOT_DIR/usr/libexec/idroid-installd"
    chmod 755 "$ROOT_DIR/usr/libexec/idroid-installd"
    REFRESH_JOBS=1
  fi

  if [ -f /opt/idroid/guest/iDroidAudio.driver/iDroidAudio ] && [ -f /opt/idroid/guest/iDroidAudio.driver/Info.plist ]; then
    HAL_DIR="$ROOT_DIR/Library/Audio/Plug-Ins/HAL/iDroidAudio.driver"
    mkdir -p "$HAL_DIR"
    cp -f /opt/idroid/guest/iDroidAudio.driver/iDroidAudio "$HAL_DIR/iDroidAudio"
    cp -f /opt/idroid/guest/iDroidAudio.driver/Info.plist "$HAL_DIR/Info.plist"
    chmod 755 "$HAL_DIR/iDroidAudio"
    chmod 644 "$HAL_DIR/Info.plist"
  fi
fi

if [ "$REFRESH_JOBS" = "1" ]; then
  fwprep job -root "$ROOT_DIR" >/dev/null || true
fi

# macOS is a landscape desktop, not a phone: give it a panel (as the app does through
# Device.macPanelGeometry) and a desktop pointer (--touch-rotate 0). Set IDROID_MAC_PANEL
# to WxH[@PPI] for another size; IDROID_ARGS and the command line come later and win.
DEVICE_ARGS=()
WEB_MODE=ios
if [ "$DEVICE" = "$MAC_DEVICE" ]; then
  # Without a GPU (no /dev/dri render node) Vulkan is Mesa's llvmpipe, which draws every pixel on
  # the CPU: a smaller desktop there is 2.25x fewer pixels. IDROID_MAC_PANEL overrides either.
  if ls /dev/dri/renderD* >/dev/null 2>&1; then
    MAC_PANEL="${IDROID_MAC_PANEL:-1920x1080@166}"
  else
    MAC_PANEL="${IDROID_MAC_PANEL:-1280x720@166}"
    echo "[idroid] no GPU device (/dev/dri): Vulkan runs on the CPU (llvmpipe), desktop ${MAC_PANEL%@*}" >&2
  fi
  DEVICE_ARGS=(--panel "$MAC_PANEL" --touch-rotate 0)
  WEB_MODE=mac

  # macOS's WindowServer (SkyLight) aborts after 30 s without a Metal device, and unlike iOS it
  # has no CPU fallback. Its device is reims-graphics.bundle (the guest's Metal driver, built
  # with Xcode by the Docker workflow's macOS job, or mounted at
  # /opt/idroid/guest/reims-graphics.bundle) and gpu-host, which carries its commands out on
  # Vulkan: a GPU's driver (docker run --device /dev/dri), or Mesa's llvmpipe on the CPU.
  GPU_ARGS=()
  BUNDLE=""
  for b in /opt/idroid/guest/reims-graphics.bundle /opt/idroid/docker/gpu-bundle-mac/reims-graphics.bundle; do
    if [ -f "$b/Contents/MacOS/reims-graphics" ]; then BUNDLE="$b"; break; fi
  done
  GPU_HOST=/opt/idroid/gpu/bin/gpu-host
  if [ "${IDROID_GPU:-1}" = "0" ]; then
    echo "[idroid] IDROID_GPU=0: no GPU host; macOS will not reach its desktop (no Metal device)" >&2
  elif [ -z "$BUNDLE" ]; then
    echo "[idroid] WARNING: no Metal driver (reims-graphics.bundle) in this image and none mounted at" >&2
    echo "[idroid] /opt/idroid/guest/reims-graphics.bundle: expect 'No suitable Metal devices present'." >&2
    echo "[idroid] The image's macOS bundle comes from the Docker workflow's macOS job." >&2
  elif [ ! -x "$GPU_HOST" ]; then
    echo "[idroid] WARNING: no gpu-host in this image: expect 'No suitable Metal devices present'." >&2
  else
    EXT="$ROOT_DIR/System/Library/Extensions"
    mkdir -p "$EXT" "$STATE/gpu/tmp"
    rm -rf "$EXT/reims-graphics.bundle"
    cp -a "$BUNDLE" "$EXT/reims-graphics.bundle"
    chmod -R a+rX "$EXT/reims-graphics.bundle"
    # IDROID_GPU_ARGS: extra gpu-host flags, such as --trace-draws (docs/development.md).
    GPU_SOCKET="@idroid.gpu"
    GPU_LOG="$STATE/gpu-host.log"
    : > "$GPU_LOG"
    HOME="$STATE/gpu" TMPDIR="$STATE/gpu/tmp" "$GPU_HOST" -v ${IDROID_GPU_ARGS:-} --mode "${MAC_PANEL%@*}" "$GPU_SOCKET" >> "$GPU_LOG" 2>&1 &
    GPU_PID=$!
    for _ in $(seq 1 150); do
      if grep -q "gpu-host: listening on $GPU_SOCKET" "$GPU_LOG" 2>/dev/null; then break; fi
      if ! kill -0 "$GPU_PID" 2>/dev/null; then break; fi
      sleep 0.2
    done
    if grep -q "gpu-host: listening on $GPU_SOCKET" "$GPU_LOG" 2>/dev/null && kill -0 "$GPU_PID" 2>/dev/null; then
      echo "[idroid] GPU host is up ($(grep -m1 -o 'deviceName[^,]*' "$GPU_LOG" || echo 'Vulkan device')); log: $GPU_LOG"
      # What the app gives ikernel with a GPU (Gpu.options): the guest draws through it.
      GPU_ARGS=(--gpu "$GPU_SOCKET" --gpu-not cameracaptured
                --guest-env RB_DISABLE_GPU=1
                --guest-env CA_DISABLE_COMPUTE_BLUR=1
                --guest-env CA_DISABLE_BACKDROP_COMPUTE=1)
    else
      echo "[idroid] WARNING: the GPU host did not start (no usable Vulkan device?); last lines of $GPU_LOG:" >&2
      tail -n 8 "$GPU_LOG" >&2 || true
      echo "[idroid] macOS will not reach its desktop without a Metal device." >&2
    fi
  fi
  DEVICE_ARGS+=("${GPU_ARGS[@]}")
fi

if [ "$WEB_PORT" != "0" ]; then
  python3 /opt/idroid/docker/web-panel.py \
    --panel-host 127.0.0.1 \
    --panel-port "$PANEL_PORT" \
    --listen-host 0.0.0.0 \
    --listen-port "$WEB_PORT" \
    --mode "$WEB_MODE" &
fi

if [ "$#" -gt 0 ]; then
  exec ikernel --root "$ROOT_DIR" --panel-port "$PANEL_PORT" --refresh "$REFRESH" "${DEVICE_ARGS[@]}" "$@"
fi

# shellcheck disable=SC2086
exec ikernel --root "$ROOT_DIR" --panel-port "$PANEL_PORT" --refresh "$REFRESH" "${DEVICE_ARGS[@]}" ${IDROID_ARGS:-} /sbin/launchd
