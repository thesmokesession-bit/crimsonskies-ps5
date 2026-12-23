#!/bin/sh
# Before/after benchmark: the pre-change back end (/tmp/perf_base_backend.c, copied before the
# perf step) and the current one, each linked into tests/bk_bench.c, run one at a time at native
# and 4x. Prints BK_BENCH_OK when after >= 2x before at 4x with 0 steady-state texture upload bytes.
set -e
cd "$(dirname "$0")/.."
BASE=${BK_BASE:-/tmp/perf_base_backend.c}
link() {   # link <out>: the bench + the objects bk_build.sh just made
  gcc -O2 -std=c11 -Wall -Wextra -Werror -I../xboxrecomp/src/kernel -I. -c tests/bk_bench.c -o /tmp/bkb/bench.o
  gcc /tmp/bkb/bench.o /tmp/bkb/be.o /tmp/bkb/dev.o /tmp/bkb/present.o /tmp/bkb/nv2a_pb_exec.o \
      /tmp/bkb/nv2a_vsh_interp.o /tmp/bkb/nv2a_combiner.o /tmp/bkb/nv2a_flip_hold.o /tmp/bkb/exec_stubs.o \
      -lvulkan -lm -lpthread -o "$1"
}
# the base links the shaders of its time (BK_BASE_SH: the spv.h headers before the tex step's push-constant change)
sh tests/bk_build.sh "-I${BK_BASE_SH:-/tmp/texbase} -Wno-missing-field-initializers" /tmp/bk_diff_base "$BASE"; link /tmp/bk_bench_base   # the base predates Nv2aBackend.sync
sh tests/bk_build.sh; link tests/bk_bench_after
set +e
/tmp/bk_bench_base native 2>/dev/null | grep -v '^\s*\[GPU\]'
tests/bk_bench_after native 2>/dev/null | grep -v '^\s*\[GPU\]'
B=$(/tmp/bk_bench_base 4x 2>/dev/null | tee /dev/stderr | sed -n 's/.* \([0-9.]*\) fps$/\1/p')
tests/bk_bench_after 4x "$B" 2>/dev/null | grep -v '^\s*\[GPU\]'
