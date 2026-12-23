#!/bin/sh
# The five toolkit back-end tests of ../nv2a_ffp_backend (as its CMakeLists
# runs them), built with plain gcc plus renderer-vk/tests/exec_stubs.c for the
# report hooks this tree lacks. Prints TOOLKIT_BACKEND_5_OK if all pass.
set -e
cd "$(dirname "$0")/../nv2a_ffp_backend"
K=../../src/kernel; S=../../src; O=/tmp/nv2a_toolkit_tests
mkdir -p $O
for f in nv2a_pb_exec nv2a_vsh_interp nv2a_combiner nv2a_flip_hold; do
  gcc -O1 -std=gnu11 -w -I$K -I$S -c $K/$f.c -o $O/$f.o
done
gcc -O1 -std=gnu11 -w -c ../../../renderer-vk/tests/exec_stubs.c -o $O/stubs.o
gcc -O1 -std=gnu11 -w -I$K -I$S -c nv2a_backend_fixture.c -o $O/fixture.o
LIBS="$O/nv2a_pb_exec.o $O/nv2a_vsh_interp.o $O/nv2a_combiner.o $O/nv2a_flip_hold.o $O/stubs.o -lm -lpthread"
for t in nv2a_ffp_backend_test nv2a_present_sync_test nv2a_backend_contract_test; do
  gcc -O1 -std=gnu11 -w -I$K -I$S $t.c $O/fixture.o $LIBS -o $O/$t
done
gcc -O1 -std=gnu11 -w -I$K -I$S nv2a_clear_present_test.c $LIBS -o $O/nv2a_clear_present_test
pass=0
run() { name=$1; shift; if "$@" >$O/$name.log 2>&1; then pass=$((pass+1)); echo "PASS $name"; else echo "FAIL $name"; tail -5 $O/$name.log; fi; }
run ffp-backend   $O/nv2a_ffp_backend_test
run strip-winding env RECOMP_STRIP_ALT_WINDING=1 $O/nv2a_ffp_backend_test
run backend-contract $O/nv2a_backend_contract_test
run clear-present $O/nv2a_clear_present_test
run present-sync  env RECOMP_FB_DUMP_FLIPS=1 RECOMP_FB_DUMP=$O/nv2a-present-sync- \
    $O/nv2a_present_sync_test $O/nv2a-present-sync-
echo "passed $pass/5"
[ $pass -eq 5 ] && echo TOOLKIT_BACKEND_5_OK
