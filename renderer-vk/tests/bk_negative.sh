#!/bin/sh
# Negative controls: a back end built with one deliberate bug must FAIL the oracle
# on the scenario that exercises it. $1 (optional): run only that control.
#   channel order (step 4) on untex; step 4c: blend, depth, alpha, cull, mask, stencil;
#   step 4e: specular interpolated with perspective (SPEC), stage 1 not divided by q (Q),
#   both in nv2a_bk_rc.frag, built into a header in /tmp/bkneg_sh searched before shaders/;
#   step 4g: round trip through guest memory every frame (ROUNDTRIP) on persist, viewport
#   left at the surface size (VIEWPORT) on scaled; perf step: texture cache ignoring the content
#   hash (TEXHASH) on texcache, one colour target only (SLOTS1) on flip2; tex step: coordinates
#   normalised by the pack's size (PACKNORM) on texpack, every sampler CLAMP_TO_EDGE (WRAP) on bilinear;
#   wclip step: window clip ignored (WCLIP) on wclip; no re-hash at a sync point and no new image
#   for a texture rewritten mid-frame (MIDFRAME) on texrw; hd-menu step: a render target sampled from
#   guest memory, not its scaled image (RTT), on rtt.
cd "$(dirname "$0")/.."
fails=0
neg() {   # neg <macro> <scenario> [shader: also build nv2a_bk_rc.frag with the macro]
  X="-D$1"
  if [ -n "$3" ]; then
    mkdir -p /tmp/bkneg_sh
    glslangValidator -V --target-env vulkan1.1 -D$1 --vn nv2a_bk_rc_frag_spv \
      -o /tmp/bkneg_sh/nv2a_bk_rc.frag.spv.h shaders/nv2a_bk_rc.frag >/dev/null || { echo "shader $1 failed"; exit 1; }
    X="$X -I/tmp/bkneg_sh"
  fi
  sh tests/bk_build.sh "$X" tests/bk_diff_neg >/dev/null || { echo "build $1 failed"; exit 1; }
  if [ "$2" = persist ]; then   # persist alone: BK_PERSIST_OK must not print
    NV2A_RENDER_W=384 NV2A_RENDER_H=256 tests/bk_diff_neg untex persist /tmp/bk_persist.bin >/tmp/bkneg.out 2>&1
    if grep -q BK_PERSIST_OK /tmp/bkneg.out; then echo "$1: negative control did NOT detect the bug on $2"; fails=1
    else echo "$1 on $2: FAILS as it must:"; grep '^persist' /tmp/bkneg.out; fi
    return
  fi
  if BK_BIN=tests/bk_diff_neg sh tests/bk_diff.sh "$2" >/tmp/bkneg.out 2>&1; then
    echo "$1: negative control did NOT detect the bug on $2"; fails=1
  else
    echo "$1 on $2: FAILS as it must:"; grep -E '^[a-z.0-9@x]+( box)?: |detail|DIFFERS|sharpness|^bilinear' /tmp/bkneg.out
  fi
}
for c in NV2A_VK_NEGATIVE_CONTROL:untex NV2A_VK_NEG_BLEND:blend NV2A_VK_NEG_DEPTH:depth \
         NV2A_VK_NEG_ALPHA:alpha NV2A_VK_NEG_CULL:cull NV2A_VK_NEG_MASK:mask NV2A_VK_NEG_STENCIL:stencil \
         NV2A_VK_NEG_ROUNDTRIP:persist NV2A_VK_NEG_VIEWPORT:scaled \
         NV2A_VK_NEG_TEXHASH:texcache NV2A_VK_NEG_SLOTS1:flip2 \
         NV2A_VK_NEG_PACKNORM:texpack NV2A_VK_NEG_WRAP:bilinear NV2A_VK_NEG_WCLIP:wclip NV2A_VK_NEG_MIDFRAME:texrw \
         NV2A_VK_NEG_RTT:rtt; do
  [ -n "$1" ] && [ "$1" != "${c#*:}" ] && continue
  neg "${c%%:*}" "${c#*:}"
done
for c in NV2A_VK_NEG_SPEC:rc NV2A_VK_NEG_Q:rc; do
  [ -n "$1" ] && [ "$1" != "${c%%:*}" ] && [ "$1" != "${c#*:}" ] && continue
  neg "${c%%:*}" "${c#*:}" shader
done
sh tests/bk_build.sh >/dev/null || exit 1
[ $fails = 0 ] && echo BK_NEG_OK
