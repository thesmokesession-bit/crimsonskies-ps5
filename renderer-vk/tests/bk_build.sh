#!/bin/sh
# Build the back-end oracle: the real executor + the Vulkan back end + the harness.
# $1: extra cflags for the back end (negative control), $2: output binary,
# $3: back-end source (default nv2a_backend_vk.c; the perf baseline copy for before/after).
set -e
cd "$(dirname "$0")/.."
K=../xboxrecomp/src/kernel; S=../xboxrecomp/src
X=${1:-}; OUT=${2:-tests/bk_diff}; BE=${3:-nv2a_backend_vk.c}
mkdir -p /tmp/bkb
for f in nv2a_pb_exec nv2a_vsh_interp nv2a_combiner nv2a_flip_hold; do   # toolkit, as-is
  gcc -O1 -std=gnu11 -w -I$K -I$S -c $K/$f.c -o /tmp/bkb/$f.o
done
gcc -O1 -std=gnu11 -w -c tests/exec_stubs.c -o /tmp/bkb/exec_stubs.o
gcc -O2 -std=c11 -Wall -Wextra -Werror $X -I$K -Ishaders -I. -c $BE -o /tmp/bkb/be.o
gcc -O2 -std=c11 -Wall -Wextra -Werror -c nv2a_vk_device.c -o /tmp/bkb/dev.o
gcc -O2 -std=c11 -Wall -Wextra -Werror -c nv2a_vk_present.c -o /tmp/bkb/present.o
gcc -O2 -std=c11 -Wall -Wextra -Werror -I$K -I. -c tests/bk_diff.c -o /tmp/bkb/main.o
gcc /tmp/bkb/main.o /tmp/bkb/be.o /tmp/bkb/dev.o /tmp/bkb/present.o /tmp/bkb/nv2a_pb_exec.o /tmp/bkb/nv2a_vsh_interp.o \
    /tmp/bkb/nv2a_combiner.o /tmp/bkb/nv2a_flip_hold.o /tmp/bkb/exec_stubs.o -lvulkan -lm -lpthread -o "$OUT"
