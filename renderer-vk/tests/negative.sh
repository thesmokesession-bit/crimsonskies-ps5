#!/bin/sh
# Negative control: a deliberately wrong shader must FAIL the match test.
cd "$(dirname "$0")/.."
T=$(mktemp -d)
cp shaders/nv2a_rc.glsl shaders/rc_test.frag "$T"/
# break one input mapping (expand-normal 2p-1 -> 2p+1)
sed -i 's/case 2u: return 2.0 \* p - 1.0;/case 2u: return 2.0 * p + 1.0;/' "$T/nv2a_rc.glsl"
grep -q '2.0 \* p + 1.0' "$T/nv2a_rc.glsl" || { echo "mutation not applied"; exit 1; }
(cd "$T" && glslangValidator -V --target-env vulkan1.1 --vn rc_test_frag_spv -o rc_test.frag.spv.h rc_test.frag >/dev/null) || exit 1
sh tests/build.sh "$T" /tmp/rc_test_neg || exit 1
if /tmp/rc_test_neg >/tmp/neg.out 2>&1; then echo "negative control did NOT detect the bug"; cat /tmp/neg.out; exit 1; fi
grep -E 'outliers' /tmp/neg.out
echo RC_NEGATIVE_CONTROL_OK
