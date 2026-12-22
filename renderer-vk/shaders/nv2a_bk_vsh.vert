#version 450
// Vertex-program batches transformed on the GPU (RECOMP_VSH_GPU): nv2a_vsh.glsl runs the
// title's program on vertex idx[gl_VertexIndex], then this hands the fragment stage what
// nv2a_bk.vert (or, with -DVSH_RC, nv2a_bk_rc.vert) hands it from CPU-made vertices.
// Clip space as there: (ndc * w, z / 2^24-1 * w, w), w the program's own (clip) w, so
// the GPU's clipper does raster_xf_clipped's work; depth clamp on, near, w and far
// (SET_CLIP_MAX; RECOMP_CLIP_FAR=0: none) planes as clip distances.
#extension GL_GOOGLE_include_directive : require
#ifdef VSH_LIT               // + per-pixel lighting (nv2a_vk_gfx.c): set 1 is its light UBO
#define VSH_RC
layout(std430, set = 2, binding = 0) readonly buffer VB { uvec4 d[]; } vb;
layout(location = 14) out vec3 v_gn;    // as gfx_lit_vert.glsl
layout(location = 15) out vec3 v_gp;
#else
layout(std430, set = 1, binding = 0) readonly buffer VB { uvec4 d[]; } vb;
#endif
layout(push_constant) uniform PC { vec2 surf; uint textured, addr_u, addr_v, tex_w, tex_h, alpha_func, alpha_ref;
                                   layout(offset = 112) uint vbase; } pc;
#define VD(i) vb.d[pc.vbase + (i)]
#define IDX(i) VD(VD(2u).y + ((i) >> 2))[(i) & 3u]
#include "nv2a_vsh.glsl"
out gl_PerVertex { vec4 gl_Position; float gl_ClipDistance[3]; };
layout(location = 0) out vec4 v_col;      // smooth: NV2A interpolates oD0/oD1/oFog with 1/w, as texcoords
#ifdef VSH_RC
layout(location = 1) out vec4 v_spec;
layout(location = 2) out float v_fog;
layout(location = 3) out vec4 v_uv01;
layout(location = 4) out vec4 v_uv23;
layout(location = 5) out vec4 v_q;
layout(location = 6) out vec3 v_str1;
layout(location = 7) out vec3 v_str2;
layout(location = 8) out vec3 v_str3;
layout(location = 9) out float v_r0;
#else
layout(location = 1) out vec2 v_uv;
#endif
void main()
{
    uint i = uint(gl_VertexIndex);
    uint vid = IDX(i), oth = vid, r;
    bool line = vid >= 0x80000000u;     // a line segment's quad corner (raster_batch_gpu SEG)
    uint k = i % 6u;                    // corners A-, A+, B+, A-, B+, B-; ends A, B in entries 0, 1
    if (line) {
        uint ea = IDX(i - k) & 0x7FFFFFFFu, eb = IDX(i - k + 1u) & 0x7FFFFFFFu;
        bool atb = k == 2u || k == 4u || k == 5u;
        vid = atb ? eb : ea; oth = atb ? ea : eb;
    }
    VshV v;
    vec4 po = vec4(0.0);
    for (r = line ? 0u : 1u; r < 2u; r++) {   // a line runs the other end first, for the direction
        vsh_exec(r == 0u ? oth : vid);
        v = vsh_post();
        if (r == 0u) po = v.pos;
    }
    gl_Position = vec4((v.pos.xy / pc.surf * 2.0 - 1.0) * v.pos.w, v.pos.z / 16777215.0 * v.pos.w, v.pos.w);
    if (line) {   // 1 pixel wide (aa scale per axis), offset in clip space: constant on screen (raster_xf_line)
        vec3 c0 = vec3(v.pos.xy * v.pos.w, v.pos.w), c1 = vec3(po.xy * po.w, po.w);
        if (c0.z < 1e-3) c0 = mix(c0, c1, (1e-3 - c0.z) / (c1.z - c0.z));
        if (c1.z < 1e-3) c1 = mix(c1, c0, (1e-3 - c1.z) / (c0.z - c1.z));
        vec2 d = c1.xy / c1.z - c0.xy / c0.z;
        if (!(length(d) > 1e-6)) d = vec2(1.0, 0.0);
        d = normalize(d);
        if (k == 2u || k == 4u || k == 5u) d = -d;   // at B: d = A - B, so back to B - A
        float side = (k == 1u || k == 2u || k == 4u) ? 1.0 : -1.0;
        gl_Position.xy += vec2(-d.y, d.x) * side * 0.5 * uintBitsToFloat(VD(1u).xy) / pc.surf * 2.0 * v.pos.w;
    }
    gl_ClipDistance[0] = v.cd.x;
    gl_ClipDistance[1] = v.cd.y;
    gl_ClipDistance[2] = v.cd.z;
    v_col = v.col;
#ifdef VSH_RC
    v_spec = v.spec;
    v_fog = v.fog;
    v_uv01 = vec4(v.uv[0], v.uv[1]);
    v_uv23 = vec4(v.uv[2], v.uv[3]);
    v_q = v.q;
    v_str1 = v.str[0]; v_str2 = v.str[1]; v_str3 = v.str[2];
    v_r0 = v.r0;
#ifdef VSH_LIT
    vsh_world(v, vid);
    v_gn = v.nrm; v_gp = v.wpos;
#endif
#else
    v_uv = v.uv[0];
#endif
}
