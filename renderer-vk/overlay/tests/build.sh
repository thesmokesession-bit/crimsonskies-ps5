#!/bin/sh
# Build the overlay tests. $1: extra cflags (negative controls), $2: suffix of the binaries.
set -e
cd "$(dirname "$0")/.."
X=${1:-}; S=${2:-}
mkdir -p /tmp/ovb$S
F="-O2 -std=c11 -Wall -Wextra -Werror"
for f in overlay_ui overlay_draw overlay_vk overlay_codex; do gcc $F $X -I.. -c $f.c -o /tmp/ovb$S/$f.o; done
gcc $F -c ../nv2a_vk_device.c -o /tmp/ovb$S/dev.o
gcc -O2 -std=c11 -w -I.. -c tests/ov_render_test.c -o /tmp/ovb$S/rt.o
gcc /tmp/ovb$S/rt.o /tmp/ovb$S/overlay_ui.o /tmp/ovb$S/overlay_draw.o /tmp/ovb$S/overlay_vk.o /tmp/ovb$S/overlay_codex.o /tmp/ovb$S/dev.o -lvulkan -lm -o tests/ov_render_test$S
gcc $F $X -I.. tests/ov_codex_test.c overlay_codex.c overlay_ui.c -lm -o tests/ov_codex_test$S
gcc $F $X -I.. tests/ov_nav_test.c overlay_ui.c overlay_codex.c -lm -o tests/ov_nav_test$S
# overlay_game.c against stand-ins (tests/ov_game_test.c) + the real input_map.c / controls defaults
XR=../../xboxrecomp/src
GI="-I.. -I$XR/input -I$XR -I$XR/apu -I/usr/include/SDL2"
gcc $F $X -D_POSIX_C_SOURCE=200809L $GI -c overlay_game.c -o /tmp/ovb$S/game.o
gcc -O2 -std=gnu11 -w $GI -c tests/ov_game_test.c -o /tmp/ovb$S/gt.o
gcc -O2 -std=gnu11 -w $GI -c $XR/input/input_map.c -o /tmp/ovb$S/im.o
gcc /tmp/ovb$S/gt.o /tmp/ovb$S/game.o /tmp/ovb$S/overlay_ui.o /tmp/ovb$S/overlay_codex.o /tmp/ovb$S/im.o -w -lpthread -lm -o tests/ov_game_test$S
