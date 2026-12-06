#!/bin/sh
# Compiles shaders/*.{vert,frag} to SPIR-V word lists in src/gen/ (checked in, so the Linux
# arm64 build doesn't need glslc). Run after editing a shader.
set -e
cd "$(dirname "$0")/.."
GLSLC=${GLSLC:-$(ls -d "$HOME"/Android/Sdk/ndk/*/shader-tools/linux-x86_64/glslc | tail -1)}
mkdir -p src/gen
for s in shaders/*.vert shaders/*.frag shaders/*.comp; do
  "$GLSLC" -O --target-env=vulkan1.1 -mfmt=num "$s" -o "src/gen/$(basename "$s").inc"
done
echo "compiled $(ls src/gen | wc -l) shaders"
