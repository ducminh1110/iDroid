#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

# The GPU's host for a Linux machine (the Docker image), as build-gpu.sh lib and host make it for
# Android: reims-vgpu's library on Vulkan (libreims_vgpu.so), its shader compiler, and gpu-host,
# which carries the Metal bundle's commands out through whatever Vulkan driver the machine has
# (a GPU's, or Mesa's llvmpipe on the CPU). There is no display on Linux (gpu/host/host_linux.hpp):
# ikernel takes the panel's pictures from the surfaces' memory, which the GPU draws in place.
#
#   scripts/build-gpu-linux.sh [OUT]    OUT/bin/{gpu-host,reims-vgpu-compile}, OUT/lib/libreims_vgpu.so
#                                       (default build/gpu-linux)
#
# Needs the sources (scripts/gpu-sources.sh reims-vgpu metal2vulkan), the Rust toolchain
# reims-vgpu's rust-toolchain.toml names (rustup installs it), a C++ compiler, CMake, and what
# SDL3, which the library's window crate builds from source, needs on Linux (X11 and Wayland
# headers, libdrm, libudev: gpu/README.md).
set -eu
. "$(dirname "$0")/../gpu/env.sh"
OUT=${1:-$REPO/build/gpu-linux}
gpu_check_m2v
(cd "$RVG" &&
    cargo rustc --release -p reims-vgpu-c --lib --crate-type cdylib \
        --no-default-features --features vulkan -- -C link-arg=-Wl,-soname,libreims_vgpu.so &&
    cargo build --release -p reims-vgpu-c -p reims-vgpu-vulkan \
        --no-default-features --features reims-vgpu-c/vulkan --bin reims-vgpu-compile)
mkdir -p "$OUT/bin" "$OUT/lib" "$OUT/include"
cp "$RVG/target/release/libreims_vgpu_c.so" "$OUT/lib/libreims_vgpu.so"
cp "$RVG/target/release/reims-vgpu-compile" "$OUT/bin/"
cp "$RVG/crates/reims-vgpu-c/include/reims_vgpu.h" "$OUT/include/"
# The library carries its debug information (hundreds of MiB): the Docker image has no use for it.
# GPU_KEEP_SYMBOLS=1 keeps the function names (not the debug information) for perf: the Docker
# build takes it as --build-arg GPU_KEEP_SYMBOLS=1.
if [ -n "${GPU_KEEP_SYMBOLS:-}" ]; then
    strip --strip-debug "$OUT/lib/libreims_vgpu.so" "$OUT/bin/reims-vgpu-compile"
else
    strip --strip-unneeded "$OUT/lib/libreims_vgpu.so" "$OUT/bin/reims-vgpu-compile"
fi
${CXX:-g++} -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation \
    -I "$OUT/include" -I "$RVG/crates/reims-vgpu-graphics/include" -I "$RVG/guest/kext/src" \
    -I "$REPO/kernel" "$REPO/gpu/host/gpu-host.cpp" -o "$OUT/bin/gpu-host" \
    -L "$OUT/lib" -lreims_vgpu -pthread -static-libstdc++ \
    -Wl,-rpath,'$ORIGIN/../lib:$ORIGIN'
[ -n "${GPU_KEEP_SYMBOLS:-}" ] || strip --strip-unneeded "$OUT/bin/gpu-host"
echo "built $OUT"
