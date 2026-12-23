#!/bin/sh
# Build the GPU combiner test. $1: include dir searched first (negative control), $2: output.
set -e
cd "$(dirname "$0")/.."
K=../xboxrecomp/src/kernel
EXTRA=${1:+-I$1}
gcc -O2 -std=c11 -I"$K" -c "$K/nv2a_combiner.c" -o /tmp/rct_comb.o
gcc -O2 -std=c11 -Wall -Wextra -Werror -c nv2a_vk_device.c -o /tmp/rct_dev.o
gcc -O2 -std=c11 -Wall -Wextra -Werror $EXTRA -Ishaders -I. -I"$K" -c tests/rc_test.c -o /tmp/rct_main.o
gcc /tmp/rct_main.o /tmp/rct_dev.o /tmp/rct_comb.o -lvulkan -lm -o "${2:-tests/rc_test}"
