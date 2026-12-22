#!/bin/sh
# overlay shaders -> SPIR-V C arrays (no runtime compiler in the game)
set -e
cd "$(dirname "$0")"
for s in overlay.vert overlay.frag; do
  n=$(echo "$s" | tr '.' '_')
  glslangValidator -V --target-env vulkan1.1 --vn "${n}_spv" -o "${s}.spv.h" "$s" >/dev/null
done
