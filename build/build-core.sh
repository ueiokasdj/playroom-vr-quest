#!/usr/bin/env bash
# Builds the emulator core for the headset NATIVELY on arm64 Debian trixie (the glibc the
# Bachata runtime ships): FEXCore, the shadps4 core, and libkgsl_compat.so.
# Usage: build/build-core.sh <source-dir (this repository)> <out-dir>
set -euo pipefail
src="$(cd "$1" && pwd)"; mkdir -p "$2"; out="$(cd "$2" && pwd)"
R="$src/shadps4-arm64-main"
export CC=clang CXX=clang++
echo "== FEXCore"
bash "$R/runtime/scripts/build-fexcore-smoke-aarch64.sh"
echo "== core"
B="$src/.work/arm64"
cmake -S "$R" -B "$B" -G Ninja \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_LINKER_TYPE=LLD \
  -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_SCAN_FOR_MODULES=OFF \
  -DENABLE_BACHATA_RUNTIME=ON -DENABLE_FEX_GUEST_CPU=ON \
  -DFEXCORE_GUEST_CPU_SOURCE_DIR="$R/runtime/sources/fex" \
  -DFEXCORE_GUEST_CPU_BUILD_DIR="$R/runtime/build/fexcore-smoke-build" \
  -DENABLE_USERFAULTFD=OFF -DENABLE_DISCORD_RPC=OFF -DENABLE_UPDATER=OFF -DENABLE_TESTS=OFF \
  -DSDL_X11_XCURSOR=OFF -DSDL_X11_XDBE=OFF -DSDL_X11_XINPUT=OFF -DSDL_X11_XFIXES=OFF \
  -DSDL_X11_XRANDR=OFF -DSDL_X11_XSCRNSAVER=OFF -DSDL_X11_XSHAPE=OFF -DSDL_X11_XSYNC=OFF \
  -DSDL_X11_XTEST=OFF -DSDL_WAYLAND=OFF
cmake --build "$B" --target shadps4
strip -o "$out/shadps4-arm64-fex" "$B/shadps4"
echo "== kgsl_compat"
clang -O2 -fPIC -shared "$src/quest-host/runtime/kgsl_compat.c" -lpthread -o "$out/libkgsl_compat.so"
file "$out"/* || true
ls -la "$out"
