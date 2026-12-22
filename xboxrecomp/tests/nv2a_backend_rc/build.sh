#!/bin/sh
# Build and run the combiner back-end test with plain gcc (no -j).
#   sh build.sh         -> runs the test, prints BACKEND_RC_OK
#   sh build.sh neg-word -> executor copy that drops COLOR_ICW[1] from the batch
#   sh build.sh neg-uv   -> executor copy that swaps stage 1's u and v
# The negatives patch a /tmp copy of nv2a_pb_exec.c; the tree is untouched.
set -e
cd "$(dirname "$0")"
K=../../src/kernel; S=../../src; O=/tmp/nv2a_backend_rc; MODE=${1:-}
mkdir -p $O
EXEC=$K/nv2a_pb_exec.c
case "$MODE" in
neg-word) sed 's|cs.rc = s_gpu.rc;|cs.rc = s_gpu.rc; cs.rc.color_icw[1] = 0;|' $EXEC > $O/exec.c ;;
neg-uv)   sed 's|x->uv\[st - 1\]\[0\] = v->tex\[st\]\[0\] \* su;|x->uv[st - 1][0] = v->tex[st][1] * sv;|' $EXEC > $O/exec.c ;;
"")       cp $EXEC $O/exec.c ;;
*)        echo "unknown mode $MODE"; exit 2 ;;
esac
cmp -s $EXEC $O/exec.c && [ -n "$MODE" ] && { echo "negative patch did not apply"; exit 2; }
gcc -O1 -std=gnu11 -w -I$K -I$S -c $O/exec.c -o $O/exec.o
for f in nv2a_vsh_interp nv2a_combiner nv2a_flip_hold; do
  gcc -O1 -std=gnu11 -w -I$K -I$S -c $K/$f.c -o $O/$f.o
done
gcc -O1 -std=gnu11 -w -c ../../../renderer-vk/tests/exec_stubs.c -o $O/exec_stubs.o
gcc -O1 -std=c11 -Wall -Wextra -Werror -I$K -c nv2a_backend_rc_test.c -o $O/test.o
gcc $O/test.o $O/exec.o $O/nv2a_vsh_interp.o $O/nv2a_combiner.o $O/nv2a_flip_hold.o \
    $O/exec_stubs.o -lm -lpthread -o $O/nv2a_backend_rc_test
$O/nv2a_backend_rc_test
