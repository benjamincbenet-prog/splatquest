#!/bin/sh
# Builds the Steam Frame client (Linux arm64) inside Valve's Steam Linux Runtime 3.0 (sniper)
# SDK container, emulated with qemu-user on x86 hosts. Output: build/frame/ (upload this folder
# with the SteamOS Devkit Client; start command "splatquest", runtime "Steam Linux Runtime 3.0 ARM64 (Sniper)").
set -e
cd "$(dirname "$0")/.."
IMAGE=registry.gitlab.steamos.cloud/steamrt/sniper/sdk/arm64:latest
podman run --rm --platform linux/arm64 -v "$PWD":/src:Z -w /src "$IMAGE" sh -c '
  cmake -S . -B build/arm64 -G Ninja -DCMAKE_BUILD_TYPE=Release >/dev/null &&
  ninja -C build/arm64 splatquest openxr_loader &&
  rm -rf build/frame && mkdir -p build/frame/lib build/frame/splats &&
  cp build/arm64/splatquest build/frame/ && strip build/frame/splatquest &&
  cp -P build/arm64/third_party/OpenXR-SDK/src/loader/libopenxr_loader.so.1* build/frame/lib/ &&
  file build/frame/splatquest'
cp README.md build/frame/README.md 2>/dev/null || true
ls -la build/frame build/frame/lib
