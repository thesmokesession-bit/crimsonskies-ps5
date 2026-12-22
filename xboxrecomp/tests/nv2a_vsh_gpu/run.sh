#!/bin/sh
# GPU vertex-program interpreter vs the CPU one (vsh_gpu_check.c). Needs glslangValidator,
# a C compiler, the Vulkan headers/loader and any Vulkan device (lavapipe is fine).
# sh run.sh       -> GATE_G1_OK when everything matches
# sh run.sh neg   -> the same with a planted fault in nv2a_vsh.glsl; prints GATE_G2_NEG_FAILED when it is caught
set -e
cd "$(dirname "$0")"
D=$(mktemp -d)
NEG=""; [ "$1" = neg ] && NEG=-DVSH_NEG
glslangValidator -V --target-env vulkan1.1 $NEG -I../../../renderer-vk/shaders -o "$D/t.spv" vsh_gpu_test.comp >/dev/null
cc -O1 -I../../src/kernel -o "$D/check" vsh_gpu_check.c -lvulkan -lm
if [ -n "$NEG" ]; then
    if "$D/check" "$D/t.spv"; then echo "planted fault NOT caught"; exit 1; else echo GATE_G2_NEG_FAILED; fi
else
    "$D/check" "$D/t.spv"
fi
