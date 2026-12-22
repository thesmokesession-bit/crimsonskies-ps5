#!/bin/sh
# FSR 1 (EASU + RCAS) present chain on lavapipe: FSR_TEST_OK, then two negative
# controls that must fail: EASU replaced by nearest (shader -DEASU_NEG_NEAREST),
# and no upscale (NV2A_PRESENT_NEG_EASU). Prints FSR_NEG_OK when both fail.
set -e
cd "$(dirname "$0")/.."
mkdir -p /tmp/fsrt
b() {
  gcc -O2 -std=c11 -Wall -Wextra -Werror $1 -c nv2a_vk_present.c -o /tmp/fsrt/present.o
  gcc -O2 -std=c11 -Wall -Wextra -Werror -c nv2a_vk_device.c -o /tmp/fsrt/dev.o
  gcc -O2 -std=c11 -Wall -Wextra -Werror -I. -c tests/fsr_test.c -o /tmp/fsrt/main.o
  gcc /tmp/fsrt/main.o /tmp/fsrt/present.o /tmp/fsrt/dev.o -lvulkan -lm -o "$2"
}
b "" /tmp/fsrt/fsr_test
/tmp/fsrt/fsr_test
glslangValidator -V --target-env vulkan1.1 -DEASU_NEG_NEAREST --vn present_easu_frag_spv -o /tmp/fsrt/easu_neg.spv.h shaders/present_easu.frag >/dev/null
b "-DNV2A_EASU_SPV=\"/tmp/fsrt/easu_neg.spv.h\"" /tmp/fsrt/fsr_neg1
if /tmp/fsrt/fsr_neg1 >/tmp/fsrt/neg1.out 2>&1; then echo "NEG nearest not detected"; cat /tmp/fsrt/neg1.out; exit 1; fi
grep -m2 FAIL /tmp/fsrt/neg1.out
b -DNV2A_PRESENT_NEG_EASU /tmp/fsrt/fsr_neg2
if /tmp/fsrt/fsr_neg2 >/tmp/fsrt/neg2.out 2>&1; then echo "NEG no-upscale not detected"; cat /tmp/fsrt/neg2.out; exit 1; fi
grep -m2 FAIL /tmp/fsrt/neg2.out
echo FSR_NEG_OK
