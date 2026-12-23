#!/bin/sh
# Negative controls, both must FAIL the present test:
#  NEG_FILL:   fill keeps the 4:3 pillar offset (left bar, image squeezed) -> no PRESENT_FILL_OK
#  NEG_ASPECT: aspect rect not centred (starts at x=0, stretched)          -> no PRESENT_4K_OK
cd "$(dirname "$0")/.."
for n in FILL:PRESENT_FILL_OK ASPECT:PRESENT_4K_OK; do
  m=${n%%:*}; k=${n#*:}
  sh tests/present_build.sh -DNV2A_PRESENT_NEG_$m tests/present_test_neg || exit 1
  if ./tests/present_test_neg >/tmp/prneg.out 2>&1; then
    echo "NEG_$m: negative control did NOT detect the bug"; cat /tmp/prneg.out; exit 1
  fi
  grep -c FAIL /tmp/prneg.out | sed "s/^/NEG_$m fails: /"
  grep -m3 FAIL /tmp/prneg.out
  if grep -q "$k" /tmp/prneg.out; then echo "NEG_$m: $k printed under the bug"; exit 1; fi
done
echo PRESENT_NEG_OK
