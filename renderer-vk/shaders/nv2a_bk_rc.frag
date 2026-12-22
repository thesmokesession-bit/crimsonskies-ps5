#version 450
#extension GL_GOOGLE_include_directive : require
// Combiner variant of nv2a_bk.frag, matching xf_rows()'s T->use_rc branch: each
// stage's texel (rc_stage_fetch), then nv2a_rc(), then the same 8-bit rounding and
// alpha test. A NULL stage texture is bound as the 1x1 white dummy, so it reads white.
#include "nv2a_rc.glsl"
#include "nv2a_bk_tex.glsl"
// colours and fog perspective-correct (smooth), as NV2A interpolates oD0/oD1/oFog
layout(location = 0) in vec4 v_col;
#ifdef NV2A_VK_NEG_SPEC
layout(location = 1) noperspective in vec4 v_spec; // test-only: affine specular
#else
layout(location = 1) in vec4 v_spec;
#endif
layout(location = 2) in float v_fog;
layout(location = 3) in vec4 v_uv01;
layout(location = 4) in vec4 v_uv23;
layout(location = 5) in vec4 v_q;
layout(location = 6) in vec3 v_str1;
layout(location = 7) in vec3 v_str2;
layout(location = 8) in vec3 v_str3;
layout(location = 9) in float v_r0;
layout(location = 0) out vec4 o;
layout(set = 0, binding = 0) uniform sampler2D tex0;   // decoded ARGB, texelFetch
layout(set = 0, binding = 1) uniform sampler2D tex1;
layout(set = 0, binding = 2) uniform sampler2D tex2;
layout(set = 0, binding = 3) uniform sampler2D tex3;
// st[i]: stage i's texture width, height, addr_u, addr_v; sf[i]: 0 texelFetch, n bk_sample (n taps)
// bm[i]: stage i's bump-env matrix (D3D BUMPENVMAT00, 01, 10, 11), modes 6/7
layout(std140, set = 0, binding = 4) uniform RC { RCState s; uvec4 st[4]; uvec4 sf; vec4 bm[4]; } rc;
RCState S;   // the combiner words in use (rc_spec_words, nv2a_rc.glsl)
layout(push_constant) uniform PC { vec2 surf; uint textured, addr_u, addr_v, tex_w, tex_h, alpha_func, alpha_ref, filt;
                                     uint wmode; uvec2 wr[8]; } pc;   // window clip: BkPush

int pmod(int a, int n) { return a - n * int(floor(float(a) / float(n))); }
int wrap_coord(int c, int n, uint mode)            // as nv2a_bk.frag
{
    if (n <= 0) return 0;
    if (mode == 1u) return pmod(c, n);
    if (mode == 2u) { int m = pmod(c, 2 * n); return m < n ? m : 2 * n - 1 - m; }
    return c < 0 ? 0 : (c >= n ? n - 1 : c);
}
// rc_stage_fetch(): mode 0 reads (0,0,0,1); PROJECT2D/3D the nearest texel at (u/q, v/q).
// Cube map (3) and the dot-product modes (12, 14, 17) are in main().
// Bump-env (6, 7) is in main(). ponytail: other modes (pass-through, clip plane, DOT_ST/ZW, DOT_RFLCT_DIFF,
// DOT_STR_3D) sample like PROJECT2D, and a cube on stage 0 too. Filtering: the stage's
// sampler (SET_TEXTURE_FILTER min/mag/mip, tex_samp) via bk_sample, or texelFetch (nearest mode).
vec4 stage(sampler2D t, uint i, vec2 uv, float q, float r)
{
    if (((S.ctl.y >> (5u * i)) & 0x1Fu) == 0u) return vec4(0.0, 0.0, 0.0, 1.0);
    if (q == 0.0) q = 1.0;
    if ((rc.sf[i] & 0x80000000u) != 0u) {
        // A shadow map (a zeta surface's depth image, sf = flag | NOCOL_SCALE): the
        // texel at (s/q, t/q) is compared with r/q in the depth units the vertex
        // shader wrote (z / 16777215), by SET_SHADOW_COMPARE_FUNC (ctl.w bits 24-26,
        // NEVER..ALWAYS): 1 passes, 0 fails (xemu psh.c shadow taps).
        // RE 2026-12-17 (Crimson Skies ZShadow, bind 0x89E90): the test is STORED func r
        // (LEQUAL: caster depth <= receiver depth -> 1 = shadowed, receiver x0.4), and the
        // map is bound with Border addressing, border colour 0xFFFFFFFF: a tap outside the
        // map reads max depth (lit). It was r func stored with the edge texel repeated,
        // which darkened every receiver near every caster (the black Die Spinne).
        // ponytail: shadow maps are always border-addressed here (the one title using them).
        float k = float(rc.sf[i] & 0xFFu);
        vec2 sz = vec2(rc.st[i].xy) * k;
        vec2 tc = floor(uv / q * k);
        float dz = any(lessThan(tc, vec2(0.0))) || any(greaterThanEqual(tc, sz)) ? 1.0
                 : texelFetch(t, ivec2(tc), 0).r;
        float z = r / q / 16777215.0;
        uint f = (S.ctl.w >> 24u) & 7u;
        bool p = f == 1u ? dz < z : f == 2u ? dz == z : f == 3u ? dz <= z : f == 4u ? dz > z
               : f == 5u ? dz != z : f == 6u ? dz >= z : f == 7u;
        return vec4(p ? 1.0 : 0.0);
    }
    uvec4 d = rc.st[i];
    if (rc.sf[i] != 0u) return bk_sample(t, uv / q, vec2(d.xy), rc.sf[i]);
    int u = wrap_coord(int(floor(uv.x / q)), int(d.x), d.z);
    int v = wrap_coord(int(floor(uv.y / q)), int(d.y), d.w);
    return texelFetch(t, ivec2(u, v), 0);
}
// A cube map is bound as its six faces stacked (w x 6h, +X -X +Y -Y +Z -Z;
// nv2a_backend_vk.c frame_tex). Face and (s, t) as nv2a_pb_exec.c rc_cube. The stage's
// own sampler (min/mag/mip from SET_TEXTURE_FILTER, tex_samp) filters it; the game's env
// cubes are POINT min/mag, MIP LINEAR (filter 0x01052000, RE water.pso / CH_Escape).
// The level is computed here (isotropic, as NV2A) and capped at the level where a face is
// 1 texel: below it the stacked chain mixes faces (256x1536 -> 1x6 -> 1x3). The coordinate
// is clamped half a texel of the coarsest level read inside the face, so neither bilinear
// nor the next level crosses a seam (level 0 only was clamped: lower levels bled the
// neighbouring face into the far water as a white line, a85b ch_boss).
vec4 cube(sampler2D t, vec3 d)
{
    vec3 a = abs(d);
    float face, ma, sc, tc;
    if (a.x >= a.y && a.x >= a.z) { face = d.x > 0.0 ? 0.0 : 1.0; ma = a.x; sc = d.x > 0.0 ? -d.z : d.z; tc = -d.y; }
    else if (a.y >= a.z)          { face = d.y > 0.0 ? 2.0 : 3.0; ma = a.y; sc = d.x; tc = d.y > 0.0 ? d.z : -d.z; }
    else                          { face = d.z > 0.0 ? 4.0 : 5.0; ma = a.z; sc = d.z > 0.0 ? d.x : -d.x; tc = -d.y; }
    if (ma == 0.0) ma = 1.0;
    vec2 sz = vec2(textureSize(t, 0)) * vec2(1.0, 1.0 / 6.0);
    vec2 f = (vec2(sc, tc) / ma + 1.0) * 0.5;
    vec2 gx = dFdx(f), gy = dFdy(f);
    // ponytail: a face seam inside the 2x2 quad jumps the gradient; those pixels take level 0
    float lod = max(max(abs(gx.x), abs(gx.y)), max(abs(gy.x), abs(gy.y))) > 0.5 ? 0.0
              : clamp(log2(max(length(gx * sz), length(gy * sz))), 0.0,
                      min(log2(min(sz.x, sz.y)), float(textureQueryLevels(t) - 1)));   // NV2A_VK_MIP_MIN cuts the chain
    float m = 0.5 * exp2(ceil(lod));
    vec2 p = clamp(f * sz, vec2(m), sz - m);
    return textureLod(t, vec2(p.x / sz.x, (face * sz.y + p.y) / (6.0 * sz.y)), lod);
}
// SET_DOT_RGBMAPPING for stage i (ctl.w bits 4(i-1)..+2): xemu psh.c sign1/2/3.
// ponytail: the HILO modes (4-7) read like MINUS_1_TO_1_D3D.
vec3 dotmap(vec4 c, uint i)
{
    uint m = (S.ctl.w >> (4u * (i - 1u))) & 7u;
    vec3 x = c.rgb * 255.0;
    if (m == 0u) return c.rgb;
    if (m == 2u) return mix((x + 0.5) / 127.5, (x - 255.5) / 127.5, step(128.0, x));
    if (m == 3u) return (x - 127.5) / 127.5;
    return (x - 128.0) / 127.0;
}
uint smode(uint i) { return (S.ctl.y >> (5u * i)) & 0x1Fu; }
// Stage i's bump offset from the previous stage's texel p, in texels (bm arrives scaled
// to texels: nv2a_pb_exec.c backend_tex).
vec2 bump(uint i, vec4 p)
{
    vec2 x = p.rg * 255.0;
    vec2 d = mix(x, x - 256.0, step(127.5, x)) / 127.0;     // signed bytes: (du, dv)
    vec4 m = rc.bm[i];
    return vec2(m.x * d.x + m.z * d.y, m.y * d.x + m.w * d.y);
}
bool isdot(uint m) { return m == 12u || m == 14u || m == 17u; }
#ifdef GFX_LIT                // per-pixel lighting variant (renderer-vk/nv2a_vk_gfx.c)
#include "gfx_lit.glsl"
#else
#define GFX_V0(c) (c)
#endif
void main()
{
    S = rc_spec_words(rc.s);
#ifdef NV2A_VK_NEG_Q
    float q1 = 1.0;                                    // test-only: stage 1 not divided by q
#else
    float q1 = v_q.y;
#endif
    vec4 t0 = stage(tex0, 0u, v_uv01.xy, v_q.x, v_r0), t1 = stage(tex1, 1u, v_uv01.zw, q1, v_str1.z);
    vec4 t2 = stage(tex2, 2u, v_uv23.xy, v_q.z, v_str2.z), t3 = stage(tex3, 3u, v_uv23.zw, v_q.w, v_str3.z);
    // Texture-shader modes past PROJECT2D/3D (xemu psh.c): a dot stage dots its s,t,r
    // with the mapped texel of its source stage (SET_SHADER_OTHER_STAGE_INPUT: stage 2
    // bit 16, stage 3 bits 20-21 of ctl.w) and reads zero; stage 3 then looks up its
    // cube at n = (dot1, dot2, dot3), or (DOT_RFLCT_SPEC) at n reflected about the eye
    // vector e = (q1, q2, q3). The Crimson Skies sea (program 64621) is that last one.
    vec3 dots = vec3(0.0);
    uint m1 = smode(1u), m2 = smode(2u), m3 = smode(3u);
    // BUMPENVMAP (6) / _LUM (7, luminance scale not applied): the stage reads at
    // (u, v) + M * (du, dv), du/dv the previous stage's red and green as signed bytes
    // (Q8W8V8U8 is A8B8G8R8, 0x3A), in texels (as nv2a_pb_exec.c
    // rc_stage_fetch). The turbo heat haze (sub_0008C790) wobbles its copy this way.
    if (m1 == 6u || m1 == 7u) t1 = stage(tex1, 1u, v_uv01.zw + q1 * bump(1u, t0), q1, v_str1.z);
    if (m2 == 6u || m2 == 7u) t2 = stage(tex2, 2u, v_uv23.xy + v_q.z * bump(2u, t1), v_q.z, v_str2.z);
    if (m3 == 6u || m3 == 7u) t3 = stage(tex3, 3u, v_uv23.zw + v_q.w * bump(3u, t2), v_q.w, v_str3.z);
    if (m1 == 3u) t1 = cube(tex1, v_str1);
    if (m2 == 3u) t2 = cube(tex2, v_str2);
    if (m3 == 3u) t3 = cube(tex3, v_str3);
    if (isdot(m1)) { dots.x = dot(v_str1, dotmap(t0, 1u)); t1 = vec4(0.0); }
    if (isdot(m2)) {
        vec4 s2 = ((S.ctl.w >> 16u) & 1u) != 0u ? t1 : t0;
        dots.y = dot(v_str2, dotmap(s2, 2u)); t2 = vec4(0.0);
    }
    if (isdot(m3)) {
        uint in3 = (S.ctl.w >> 20u) & 3u;
        vec4 s3 = in3 == 2u ? t2 : in3 == 1u ? t1 : t0;
        dots.z = dot(v_str3, dotmap(s3, 3u));
        if (m3 == 17u) t3 = vec4(0.0);
        else if (m3 == 14u) t3 = cube(tex3, dots);
        else {
            vec3 e = v_q.yzw;
            float nn = dot(dots, dots);
            t3 = cube(tex3, nn != 0.0 ? 2.0 * dots * dot(dots, e) / nn - e : -e);
        }
    }
    vec4 c = nv2a_rc(S, GFX_V0(v_col), v_spec, vec4(rc_unpack(S.ctl.z).rgb, v_fog), t0, t1, t2, t3);
#ifdef GFX_LIT
    c = GFX_ADD(c);
#endif
    c = floor(clamp(c, 0.0, 1.0) * 255.0 + 0.5) / 255.0;   // pack_color()
    if (pc.alpha_func != 0u) {                         // alpha_test_pass(), as nv2a_bk.frag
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
