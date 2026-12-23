#version 450
// Combiner variant of nv2a_bk.vert: the same position, diffuse and stage-0 uv, plus
// Nv2aVertexExtra from binding 1. Everything perspective-correct (w = 1/rhw), colours and
// fog too, as NV2A does (smooth; raster_xf_triangle's affine colour is a CPU-path departure).
layout(location = 0) in vec4 a_pos;     // x, y, z, rhw
layout(location = 1) in vec4 a_col;     // diffuse
layout(location = 2) in vec2 a_uv;      // stage 0, texels
layout(location = 3) in vec4 a_spec;    // specular (ARGB packed, unpacked by the format)
layout(location = 4) in float a_fog;
layout(location = 5) in vec2 a_uv1;     // stages 1-3, texels
layout(location = 6) in vec2 a_uv2;
layout(location = 7) in vec2 a_uv3;
layout(location = 8) in vec4 a_q;       // stages 0-3
layout(location = 9) in vec3 a_str1;    // stages 1-3: raw s, t, r (cube / dot-product modes)
layout(location = 10) in vec3 a_str2;
layout(location = 11) in vec3 a_str3;
layout(location = 14) in float a_r0;    // stage 0's raw r (shadow-map compare)
layout(location = 0) out vec4 v_col;
layout(location = 1) out vec4 v_spec;
layout(location = 2) out float v_fog;
layout(location = 3) out vec4 v_uv01;
layout(location = 4) out vec4 v_uv23;
layout(location = 5) out vec4 v_q;
layout(location = 6) out vec3 v_str1;
layout(location = 7) out vec3 v_str2;
layout(location = 8) out vec3 v_str3;
layout(location = 9) out float v_r0;    // not 14/15: the lit variant's (gfx_lit_vert.glsl)
layout(push_constant) uniform PC { vec2 surf; uint textured, addr_u, addr_v, tex_w, tex_h, alpha_func, alpha_ref; } pc;
#ifdef GFX_LIT                // per-pixel lighting variant (renderer-vk/nv2a_vk_gfx.c)
#extension GL_GOOGLE_include_directive : require
#include "gfx_lit_vert.glsl"
#endif
void main()
{
    float w = a_pos.w > 0.0 ? 1.0 / a_pos.w : 1.0;
    vec2 ndc = a_pos.xy / pc.surf * 2.0 - 1.0;
    float zn = clamp(a_pos.z / 16777215.0, 0.0, 1.0);   // as nv2a_bk.vert (Z24 assumed)
    gl_Position = vec4(ndc * w, zn * w, w);
    v_col = a_col;
    v_spec = a_spec;
    v_fog = a_fog;
    v_uv01 = vec4(a_uv, a_uv1);
    v_uv23 = vec4(a_uv2, a_uv3);
    v_q = a_q;
    v_r0 = a_r0;
    v_str1 = a_str1; v_str2 = a_str2; v_str3 = a_str3;
#ifdef GFX_LIT
    gfx_vert();
#endif
}
