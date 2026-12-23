#!/bin/sh
# Build the present test: present module + device module + harness.
# $1: extra cflags for the present module (negative control), $2: output binary.
set -e
cd "$(dirname "$0")/.."
X=${1:-}; OUT=${2:-tests/present_test}
mkdir -p /tmp/prb
gcc -O2 -std=c11 -Wall -Wextra -Werror $X -c nv2a_vk_present.c -o /tmp/prb/present.o
gcc -O2 -std=c11 -Wall -Wextra -Werror -c nv2a_vk_device.c -o /tmp/prb/dev.o
gcc -O2 -std=c11 -Wall -Wextra -Werror $X -I. -c tests/present_test.c -o /tmp/prb/main.o
gcc /tmp/prb/main.o /tmp/prb/present.o /tmp/prb/dev.o -lvulkan -lm -o "$OUT"
