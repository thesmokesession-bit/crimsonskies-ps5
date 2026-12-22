#!/bin/sh
# Compile shaders to SPIR-V and emit C arrays (no runtime compiler in the game).
set -e
cd "$(dirname "$0")"
for s in fullscreen.vert rc_test.frag nv2a_bk.vert nv2a_bk.frag nv2a_bk_rc.vert nv2a_bk_rc.frag nv2a_bk_down.comp present_pass.vert present_hdr.frag present_easu.frag gfx_bloom.frag gfx_post.frag; do
  n=$(echo "$s" | tr '.' '_')
  glslangValidator -V --target-env vulkan1.1 --vn "${n}_spv" -o "${s}.spv.h" "$s" >/dev/null
done
# the per-pixel lighting variants of the combiner shaders (renderer-vk/nv2a_vk_gfx.c)
for s in nv2a_bk_rc.vert nv2a_bk_rc.frag; do
  n=$(echo "$s" | sed 's/nv2a_bk_rc/nv2a_bk_rc_lit/' | tr '.' '_')
  glslangValidator -V --target-env vulkan1.1 -DGFX_LIT --vn "${n}_spv" -o "$(echo "$s" | sed 's/nv2a_bk_rc/nv2a_bk_rc_lit/').spv.h" "$s" >/dev/null
done
# GPU vertex programs (nv2a_bk_vsh.vert + nv2a_vsh.glsl): plain and combiner outputs
glslangValidator -V --target-env vulkan1.1 --vn nv2a_bk_vsh_vert_spv -o nv2a_bk_vsh.vert.spv.h nv2a_bk_vsh.vert >/dev/null
glslangValidator -V --target-env vulkan1.1 -DVSH_RC --vn nv2a_bk_vsh_rc_vert_spv -o nv2a_bk_vsh_rc.vert.spv.h nv2a_bk_vsh.vert >/dev/null
glslangValidator -V --target-env vulkan1.1 -DVSH_LIT --vn nv2a_bk_vsh_lit_vert_spv -o nv2a_bk_vsh_lit.vert.spv.h nv2a_bk_vsh.vert >/dev/null
