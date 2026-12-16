#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

# Runs the Docker image's iDroid on an arm64 Linux host without Docker running it: the image is
# used only to bring out its executables (ikernel, fwprep, gpu-host and its library, the web
# viewer, the entrypoint), which then run as ordinary processes on the host. macOS in the
# guest reaches the internet through the host's sockets, as in the container.
#
#   scripts/linux-native.sh extract IMAGE   copy the executables out of IMAGE into $DIR
#   scripts/linux-native.sh start           run docker/entrypoint.sh from $DIR (in the background)
#   scripts/linux-native.sh stop            end ikernel, the guest's processes and gpu-host
#
# $DIR is $IDROID_NATIVE_DIR, default ~/idroid-native: bin/, opt-idroid/ (what the image keeps in
# /opt/idroid, with the Metal bundle in docker/gpu-bundle-mac) and data/ (the volume: /data in
# the container). It needs sudo: it links /opt/idroid and /usr/local/bin/{ikernel,fwprep} (the
# paths entrypoint.sh uses) and runs as root, as the container does, so that the guest's files
# keep their owner. Packages: tini is not needed; libvulkan1, mesa-vulkan-drivers and
# python3-pil are (the image's runtime packages).
#
# Environment for start: IDROID_DEVICE (default MacBookAir10,1), IDROID_MAC_PANEL (default
# 1280x720@166), and every other IDROID_* and LP_* variable (IDROID_ARGS, IDROID_REFRESH,
# LP_NUM_THREADS, ...), which go on to docker/entrypoint.sh. The web viewer
# listens on 0.0.0.0:8080 (IDROID_WEB_PORT) and has no authentication.
set -eu

DIR=${IDROID_NATIVE_DIR:-$HOME/idroid-native}
LOG=$DIR/run.log

extract() {
    local image=$1 id
    mkdir -p "$DIR/bin" "$DIR/data"
    id=$(docker create --platform linux/arm64 "$image")
    trap 'docker rm "$id" >/dev/null' EXIT
    rm -rf "$DIR/opt-idroid"
    docker cp "$id:/opt/idroid" "$DIR/opt-idroid"
    docker cp "$id:/usr/local/bin/ikernel" "$DIR/bin/ikernel"
    docker cp "$id:/usr/local/bin/fwprep" "$DIR/bin/fwprep"
    echo "extracted $image into $DIR"
}

stop() {
    # ikernel and the guest's processes rename themselves (launchd, WindowServer, ...) and hold
    # the panel's port: find them by their executable.
    pkill -f '[w]eb-panel.py' || true
    pkill -x script || true
    local sig p e
    for sig in TERM KILL; do
        for p in /proc/[0-9]*; do
            e=$(readlink "$p/exe" 2>/dev/null || true)
            case "$e" in
            "$DIR"/*ikernel* | "$DIR"/*/gpu-host) kill "-$sig" "${p#/proc/}" 2>/dev/null || true ;;
            esac
        done
        sleep 2
    done
}

start() {
    [ -x "$DIR/bin/ikernel" ] || { echo "run '$0 extract IMAGE' first" >&2; exit 1; }
    sudo ln -sfn "$DIR/opt-idroid" /opt/idroid
    sudo ln -sf "$DIR/bin/ikernel" /usr/local/bin/ikernel
    sudo ln -sf "$DIR/bin/fwprep" /usr/local/bin/fwprep
    # Without a pty on stderr the macOS guest has stalled early in boot (cause not found).
    # Every IDROID_* and LP_* variable of this shell goes to the entrypoint (sudo drops them).
    local pass=() v
    for v in $(compgen -e | grep -E '^(IDROID_|LP_)'); do pass+=("$v=${!v}"); done
    sudo setsid nohup env \
        IDROID_DATA="$DIR/data" \
        IDROID_DEVICE="${IDROID_DEVICE:-MacBookAir10,1}" \
        IDROID_MAC_PANEL="${IDROID_MAC_PANEL:-1280x720@166}" \
        VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json \
        "${pass[@]}" \
        script -qfc /opt/idroid/docker/entrypoint.sh "$LOG" > /dev/null 2>&1 < /dev/null &
    echo "started; log $LOG; viewer http://0.0.0.0:${IDROID_WEB_PORT:-8080}"
}

case "${1:-}" in
extract) extract "${2:?image}" ;;
start) start ;;
stop) sudo env IDROID_NATIVE_DIR="$DIR" "$0" _stop ;;
_stop) stop ;;
*) sed -n '4,13p' "$0" >&2; exit 2 ;;
esac
