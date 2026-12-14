#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds and runs the host-side tests (tests/host) on the device, or on this machine with
# IDROID_TARGET=local (scripts/device.sh). Only there may a build/host/ binary brought from
# another machine's build be run, where there is no NDK (it has none for arm64 Linux).
#   scripts/test-host.sh [build]    build: only builds (for another machine to run)
set -e
cd "$(dirname "$0")/.."
export ANDROID_SERIAL="${ANDROID_SERIAL:-emulator-5554}"
NDK="${ANDROID_NDK:-$HOME/dev/env/android-sdk/ndk/29.0.14206865}"
CXX="$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin 2>/dev/null | head -1)/clang++"
TARGET="${IDROID_TARGET:-shell}"
case "$TARGET" in
  shell|app|local) ;;
  *) echo "IDROID_TARGET=$TARGET: shell, app or local" >&2; exit 1 ;;
esac
mkdir -p build/host
if [ -x "$CXX" ]; then
  # --gc-sections: the test calls into the kernel's own files, and drops what it does not.
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/locktest.cpp kernel/commpage.cpp kernel/shm.cpp kernel/counter.cpp kernel/bsd_lock.cpp kernel/proc.cpp kernel/darwin.cpp \
    -o build/host/locktest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/waittest.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/waittest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/pathtest.cpp kernel/path.cpp kernel/darwin.cpp -o build/host/pathtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/fdtest.cpp kernel/bsd_fd.cpp kernel/darwin.cpp kernel/path.cpp -o build/host/fdtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/socktest.cpp kernel/bsd_net.cpp kernel/shm.cpp kernel/counter.cpp kernel/darwin.cpp -o build/host/socktest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/stattest.cpp kernel/darwin.cpp kernel/path.cpp -o build/host/stattest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/xattrtest.cpp kernel/darwin.cpp kernel/path.cpp -o build/host/xattrtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,-z,separate-code \
    tests/host/fileporttest.cpp kernel/fileport.cpp kernel/ipc.cpp kernel/shm.cpp kernel/counter.cpp kernel/log.cpp -o build/host/fileporttest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -Wl,-z,separate-code tests/host/torchtest.cpp kernel/torch.cpp kernel/hostlink.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/torchtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,-z,separate-code \
    tests/host/wifitest.cpp kernel/wifi.cpp kernel/hostlink.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/wifitest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/sensorstest.cpp kernel/sensors.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/sensorstest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/machotest.cpp -o build/host/machotest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/msgtest.cpp kernel/ipc.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/msgtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/memobjtest.cpp kernel/memobj.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/memobjtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/iokittest.cpp kernel/iokit.cpp kernel/path.cpp kernel/darwin.cpp kernel/shm.cpp kernel/counter.cpp kernel/log.cpp \
    -o build/host/iokittest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/signtest.cpp -o build/host/signtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    tests/host/framehinttest.cpp -ldl -o build/host/framehinttest
  "$(dirname "$CXX")/clang" --target=aarch64-linux-android33 -std=gnu11 -O2 -static \
    tests/host/vulkanadapttest.c -o build/host/vulkanadapttest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/iosurfacetest.cpp kernel/iosurface.cpp -o build/host/iosurfacetest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    tests/host/plainformtest.cpp -o build/host/plainformtest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    tests/host/regiontest.cpp -o build/host/regiontest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    tests/host/commpagetest.cpp kernel/commpage.cpp kernel/counter.cpp -o build/host/commpagetest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/aiotest.cpp kernel/bsd_aio.cpp kernel/shm.cpp kernel/counter.cpp kernel/darwin.cpp -o build/host/aiotest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/shareabletest.cpp kernel/vm.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/shareabletest
  "$CXX" --target=aarch64-linux-android33 -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -pthread \
    tests/host/threadinfotest.cpp kernel/mig.cpp kernel/signals.cpp -o build/host/threadinfotest
elif [ "$1" = build ] || [ "$TARGET" != local ]; then
  echo "test-host.sh: no NDK ($NDK)" >&2
  exit 1
elif [ ! -f build/host/locktest ] || [ ! -f build/host/pathtest ] || [ ! -f build/host/waittest ] || [ ! -f build/host/stattest ] || [ ! -f build/host/torchtest ] || [ ! -f build/host/iokittest ] || [ ! -f build/host/threadinfotest ] || [ ! -f build/host/vulkanadapttest ]; then
  echo "test-host.sh: no NDK ($NDK) and no build/host binaries from another machine" >&2
  exit 1
fi
# fdtest, xattrtest and machotest need nothing of Android: without the NDK, this machine builds them.
if [ "$TARGET" = local ] && [ ! -x build/host/fdtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/fdtest.cpp kernel/bsd_fd.cpp kernel/darwin.cpp kernel/path.cpp -o build/host/fdtest
fi
# socktest needs nothing of Android either.
if [ "$TARGET" = local ] && [ ! -x build/host/socktest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/socktest.cpp kernel/bsd_net.cpp kernel/shm.cpp kernel/counter.cpp kernel/darwin.cpp -o build/host/socktest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/fileporttest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/fileporttest.cpp kernel/fileport.cpp kernel/ipc.cpp kernel/shm.cpp kernel/counter.cpp kernel/log.cpp -o build/host/fileporttest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/machotest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/machotest.cpp -o build/host/machotest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/xattrtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/xattrtest.cpp kernel/darwin.cpp kernel/path.cpp -o build/host/xattrtest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/msgtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/msgtest.cpp kernel/ipc.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/msgtest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/sensorstest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/sensorstest.cpp kernel/sensors.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/sensorstest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/memobjtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/memobjtest.cpp kernel/memobj.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/memobjtest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/signtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/signtest.cpp -o build/host/signtest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/framehinttest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    tests/host/framehinttest.cpp -o build/host/framehinttest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/iosurfacetest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/iosurfacetest.cpp kernel/iosurface.cpp -o build/host/iosurfacetest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/plainformtest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti \
    tests/host/plainformtest.cpp -o build/host/plainformtest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/regiontest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    tests/host/regiontest.cpp -o build/host/regiontest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/wifitest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/wifitest.cpp kernel/wifi.cpp kernel/hostlink.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/wifitest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/commpagetest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    tests/host/commpagetest.cpp kernel/commpage.cpp kernel/counter.cpp -o build/host/commpagetest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/aiotest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/aiotest.cpp kernel/bsd_aio.cpp kernel/shm.cpp kernel/counter.cpp kernel/darwin.cpp -o build/host/aiotest
fi
if [ "$TARGET" = local ] && [ ! -x build/host/shareabletest ]; then
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    tests/host/shareabletest.cpp kernel/vm.cpp kernel/shm.cpp kernel/counter.cpp -o build/host/shareabletest
fi
# Exercise the native Linux workqueue and its guest upcall, with no firmware.
if [ "$TARGET" = local ] && [ ! -x build/host/workqtest ]; then
  sources=
  for src in kernel/*.cpp; do
    [ "$src" = kernel/main.cpp ] || sources="$sources $src"
  done
  "${CXX_HOST:-c++}" -std=gnu++20 -O2 -fno-exceptions -fno-rtti -fno-stack-protector -static \
    tests/host/workqtest.cpp kernel/entry.S $sources -o build/host/workqtest
fi
[ "$1" = build ] && exit 0
if [ "$TARGET" = local ]; then
  . scripts/device.sh
  chmod 755 build/host/locktest build/host/pathtest build/host/fdtest build/host/waittest build/host/socktest build/host/stattest build/host/xattrtest build/host/torchtest build/host/sensorstest build/host/wifitest build/host/fileporttest build/host/machotest build/host/msgtest build/host/memobjtest build/host/iokittest build/host/signtest build/host/framehinttest build/host/iosurfacetest build/host/plainformtest build/host/regiontest build/host/commpagetest build/host/aiotest build/host/shareabletest build/host/threadinfotest
  build/host/machotest
  build/host/pathtest
  build/host/fdtest
  build/host/waittest
  build/host/socktest
  build/host/stattest
  build/host/xattrtest
  build/host/torchtest
  build/host/wifitest
  build/host/fileporttest
  build/host/sensorstest
  build/host/msgtest
  build/host/memobjtest
  build/host/iokittest
  build/host/signtest
  build/host/framehinttest
  chmod 755 build/host/vulkanadapttest
  build/host/vulkanadapttest
  build/host/iosurfacetest
  build/host/plainformtest
  build/host/regiontest
  build/host/commpagetest
  build/host/aiotest
  build/host/shareabletest
  build/host/threadinfotest
  build/host/workqtest
  exec build/host/locktest
fi
adb push -q build/host/locktest build/host/pathtest build/host/fdtest build/host/waittest build/host/socktest build/host/stattest build/host/xattrtest build/host/torchtest build/host/sensorstest build/host/wifitest build/host/fileporttest build/host/machotest build/host/msgtest build/host/memobjtest build/host/iokittest build/host/signtest build/host/framehinttest build/host/iosurfacetest build/host/plainformtest build/host/regiontest build/host/commpagetest build/host/aiotest build/host/shareabletest build/host/threadinfotest /data/local/tmp/idroid/ >/dev/null
adb shell /data/local/tmp/idroid/machotest
adb shell /data/local/tmp/idroid/pathtest
adb shell /data/local/tmp/idroid/fdtest
adb shell /data/local/tmp/idroid/waittest
adb shell /data/local/tmp/idroid/socktest
adb shell /data/local/tmp/idroid/stattest
adb shell /data/local/tmp/idroid/xattrtest
adb shell /data/local/tmp/idroid/torchtest
adb shell /data/local/tmp/idroid/wifitest
adb shell /data/local/tmp/idroid/fileporttest
adb shell /data/local/tmp/idroid/sensorstest
adb shell /data/local/tmp/idroid/msgtest
adb shell /data/local/tmp/idroid/memobjtest
adb shell /data/local/tmp/idroid/iokittest
adb shell /data/local/tmp/idroid/signtest
adb shell /data/local/tmp/idroid/framehinttest
adb push -q build/host/vulkanadapttest /data/local/tmp/idroid/ >/dev/null
adb shell /data/local/tmp/idroid/vulkanadapttest
adb shell /data/local/tmp/idroid/iosurfacetest
adb shell /data/local/tmp/idroid/plainformtest
adb shell /data/local/tmp/idroid/regiontest
adb shell /data/local/tmp/idroid/commpagetest
adb shell /data/local/tmp/idroid/aiotest
adb shell /data/local/tmp/idroid/shareabletest
adb shell /data/local/tmp/idroid/threadinfotest
adb shell /data/local/tmp/idroid/locktest
