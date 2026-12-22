#version 450
#extension GL_GOOGLE_include_directive : require
// Back-end fragment stage, matching xf_rows() in nv2a_pb_exec.c without combiners:
// diffuse, times the nearest texel when textured, then the alpha test. Texel addressing is wrap_coord()'s:
// floor to a signed texel, then wrap (1), mirror (2) or clamp (anything else).
// pc.filt != 0 (a filter mode or a pack, tex step): bk_sample() instead.
#include "nv2a_bk_tex.glsl"
layout(location = 0) in vec4 v_col;
layout(location = 1) in vec2 v_uv;
layout(location = 0) out vec4 o;
layout(set = 0, binding = 0) uniform sampler2D tex;   // decoded ARGB, read with texelFetch
layout(push_constant) uniform PC { vec2 surf; uint textured, addr_u, addr_v, tex_w, tex_h, alpha_func, alpha_ref, filt;
                                     uint wmode; uvec2 wr[8]; } pc;   // window clip: BkPush

// GLSL leaves % undefined for negative operands (C does not), so use floor division.
int pmod(int a, int n) { return a - n * int(floor(float(a) / float(n))); }
int wrap_coord(int c, int n, uint mode)
{
    if (n <= 0) return 0;
    if (mode == 1u) return pmod(c, n);
    if (mode == 2u) { int m = pmod(c, 2 * n); return m < n ? m : 2 * n - 1 - m; }
    return c < 0 ? 0 : (c >= n ? n - 1 : c);
}
void main()
{
    vec4 c = v_col;
    if (pc.textured != 0u && pc.filt != 0u) {
        c *= bk_sample(tex, v_uv, vec2(pc.tex_w, pc.tex_h), pc.filt);
    } else if (pc.textured != 0u) {
        int u = wrap_coord(int(floor(v_uv.x)), int(pc.tex_w), pc.addr_u);
        int v = wrap_coord(int(floor(v_uv.y)), int(pc.tex_h), pc.addr_v);
        c *= texelFetch(tex, ivec2(u, v), 0);
    }
    // pack_color(): clamp and round half-up to 8 bits, so blending and the alpha
    // test see the same source value the CPU does.
    c = floor(clamp(c, 0.0, 1.0) * 255.0 + 0.5) / 255.0;
    if (pc.alpha_func != 0u) {          // alpha_test_pass(): 8-bit alpha vs ref & 0xFF
        int v = int(c.a * 255.0 + 0.5), r = int(pc.alpha_ref & 255u);
        bool p;
        switch (pc.alpha_func) {
        case 0x200u: p = false;  break;
        case 0x201u: p = v <  r; break;
        case 0x202u: p = v == r; break;
        case 0x203u: p = v <= r; break;
        case 0x204u: p = v >  r; break;
        case 0x205u: p = v != r; break;
        case 0x206u: p = v >= r; break;
        default:     p = true;   break;
        }
        if (!p) discard;
    }
    if (pc.wmode != 0u && !bk_wclip_pass(pc.wmode, pc.wr)) discard;
    o = c;
}
