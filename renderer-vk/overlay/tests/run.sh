#!/bin/sh
# All overlay gates on lavapipe: nav state machine, renders vs tests/ref, closed = untouched, HDR encode,
# overlay_game.c bindings + pause + ini writes (stand-ins), then the negative controls (each must FAIL its gate). Prints OV_GATES_OK at the end.
set -e
cd "$(dirname "$0")/.."
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
# generated files match their sources (font atlas, SPIR-V)
sh tools/bake_font.sh /tmp/ov_font_check.h 2>/dev/null && cmp /tmp/ov_font_check.h overlay_font.h && echo OV_FONT_SAME
for s in overlay.vert overlay.frag; do n=$(echo $s | tr . _); glslangValidator -V --target-env vulkan1.1 --vn ${n}_spv -o /tmp/ov_$s.spv.h shaders/$s >/dev/null; cmp /tmp/ov_$s.spv.h shaders/$s.spv.h; done && echo OV_SPV_SAME
# clang too, warnings as errors
for f in overlay_ui overlay_draw overlay_vk overlay_codex; do clang -std=c11 -Wall -Wextra -Werror -I.. -c $f.c -o /dev/null; done
clang -std=c11 -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L -I.. -I../../xboxrecomp/src/input -I../../xboxrecomp/src -I../../xboxrecomp/src/apu -I/usr/include/SDL2 -c overlay_game.c -o /dev/null && echo OV_CLANG_OK
sh tests/build.sh
./tests/ov_nav_test
mkdir -p /tmp/ov_codex && python3 tests/mkzip.py /tmp/ov_codex/data.zip && ./tests/ov_codex_test
./tests/ov_game_test
./tests/ov_render_test >/tmp/ov_rt.out 2>&1 || { cat /tmp/ov_rt.out; exit 1; }
cat /tmp/ov_rt.out
if grep -q "Validation Error\|VUID-" /tmp/ov_rt.out; then echo "validation errors"; exit 1; fi
neg() {   # $1 flags, $2 suffix, $3 binary, $4 marker that must be missing
  sh tests/build.sh "$1" "$2"
  ./tests/$3$2 >/tmp/ov_neg$2.out 2>&1 && { echo "NEG $1: passed"; exit 1; }
  if grep -q "$4" /tmp/ov_neg$2.out; then echo "NEG $1: $4 printed"; exit 1; fi
  grep -m1 FAIL /tmp/ov_neg$2.out
  echo "OV_NEG_OK $1"
}
neg -DOV_NEG_NO_SKIP _ns ov_nav_test OV_NAV_OK
neg -DOV_NEG_DRAW_CLOSED _dc ov_render_test OV_CLOSED_OK
neg -DOV_NEG_TEXT_SHIFT _ts ov_render_test OV_RENDER_OK
neg -DOV_NEG_NO_REAPPLY _nr ov_game_test OV_GAME_OK
neg -DOV_NEG_KEEP_BUG _kb ov_codex_test OV_CODEX_OK
rm -f tests/ov_*_test_ns tests/ov_*_test_dc tests/ov_*_test_ts tests/ov_*_test_nr tests/ov_*_test_kb
echo OV_GATES_OK
