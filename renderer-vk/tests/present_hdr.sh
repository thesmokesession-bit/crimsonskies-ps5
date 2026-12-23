#!/bin/sh
# HDR pass + pulp test (PRESENT_HDR_OK, PRESENT_PULP_OK) + negative controls (paper white forced to
# 100 nits / pulp never applied: must FAIL, no OK marker). Prints PRESENT_HDR_NEG_OK, PRESENT_PULP_NEG_OK.
set -e
cd "$(dirname "$0")/.."
mkdir -p /tmp/prh
b() {
  gcc -O2 -std=c11 -Wall -Wextra -Werror $1 -c nv2a_vk_present.c -o /tmp/prh/present.o
  gcc -O2 -std=c11 -Wall -Wextra -Werror -c nv2a_vk_device.c -o /tmp/prh/dev.o
  gcc -O2 -std=c11 -Wall -Wextra -Werror -I. -c tests/present_hdr_test.c -o /tmp/prh/main.o
  gcc /tmp/prh/main.o /tmp/prh/present.o /tmp/prh/dev.o -lvulkan -lm -o "$2"
}
b "" tests/present_hdr_test
./tests/present_hdr_test
b -DNV2A_PRESENT_NEG_HDR tests/present_hdr_test_neg
if ./tests/present_hdr_test_neg >/tmp/prhneg.out 2>&1; then echo "NEG_HDR not detected"; cat /tmp/prhneg.out; exit 1; fi
grep -m3 FAIL /tmp/prhneg.out
if grep -q PRESENT_HDR_OK /tmp/prhneg.out; then echo "NEG_HDR: PRESENT_HDR_OK printed under the bug"; exit 1; fi
echo PRESENT_HDR_NEG_OK
b -DNV2A_PRESENT_NEG_PULP tests/present_hdr_test_negp
./tests/present_hdr_test_negp >/tmp/prhnegp.out 2>&1 || true
grep -m2 "FAIL: pulp\|FAIL: grade\|FAIL: no glow" /tmp/prhnegp.out
if grep -q PRESENT_PULP_OK /tmp/prhnegp.out; then echo "NEG_PULP: PRESENT_PULP_OK printed under the bug"; exit 1; fi
echo PRESENT_PULP_NEG_OK
