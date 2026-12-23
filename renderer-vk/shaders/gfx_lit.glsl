// Per-pixel lighting, metal specular, sky-matched ambient (renderer-vk/nv2a_vk_gfx.c,
// phase6-render/MODERN-GFX.md). Included by nv2a_bk_rc.frag with -DGFX_LIT:
//   nv2a_rc(rc.s, GFX_V0(v_col), ...)   the diffuse input (the game's oD0)
//   c = GFX_ADD(c);                      before pack_color: specular
// The game's lit programs (06A5D834 & co.) compute per vertex
//   oD0 = c[102] + c[101] * c[104] * max(dot(N, c[100]), 0)
// This does the same per pixel, with the same constants (the UBO below).
layout(location = 14) in vec3 v_gn;    // world normal, 0 = unlit vertex
layout(location = 15) in vec3 v_gp;    // world position
layout(std140, set = 1, binding = 0) uniform GFX {
    vec4 sun_dir;   // xyz c[100] (towards the sun)   w: per-pixel amount (0 = the game's vertex colour)
    vec4 sun;       // rgb c[101] * c[104]             w: specular amount
    vec4 amb;       // rgb c[102]                      w: sky-matched ambient amount
    vec4 eye;       // xyz c[114]                      w: specular exponent
    vec4 sky;       // rgb: sky average, last frame
} gfx;

float gfx_lum(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

// Ambient: the game's c[102], or (amb.w) a hemisphere between the fog colour
// (horizon, below) and the sky above, at c[102]'s brightness.
vec3 gfx_ambient(vec3 n)
{
    vec3 a = gfx.amb.rgb;
    if (gfx.amb.w <= 0.0) return a;
    vec3 h = mix(rc_unpack(rc.s.ctl.z).rgb, gfx.sky.rgb, clamp(n.y * 0.5 + 0.5, 0.0, 1.0));
    h *= gfx_lum(a) / max(gfx_lum(h), 1e-3);
    return mix(a, h, clamp(gfx.amb.w, 0.0, 1.0));
}

vec4 GFX_V0(vec4 vc)
{
    if (dot(v_gn, v_gn) < 1e-12) return vc;
    vec3 n = normalize(v_gn);
    vec3 a = gfx_ambient(n);
    vec3 px = clamp(a + gfx.sun.rgb * max(dot(n, gfx.sun_dir.xyz), 0.0), 0.0, 1.0);
    vec3 vx = clamp(vc.rgb - gfx.amb.rgb + a, 0.0, 1.0);     // vertex lighting, new ambient
    return vec4(mix(vx, px, clamp(gfx.sun_dir.w, 0.0, 1.0)), vc.a);
}

vec4 GFX_ADD(vec4 c)
{
    // Every lit draw: the game's sun-lit programs are its vehicles (planes, zeppelins).
    // (A cube-stage "metal" gate missed the wings: only small parts use the cube map.)
    if (gfx.sun.w <= 0.0 || dot(v_gn, v_gn) < 1e-12) return c;
    vec3 n = normalize(v_gn), l = gfx.sun_dir.xyz, v = normalize(gfx.eye.xyz - v_gp);
    float ndl = dot(n, l);
    if (ndl <= 0.0) return c;
    float e = gfx.eye.w;
    float s = pow(max(dot(n, normalize(l + v)), 0.0), e) * (e + 8.0) / 25.1327;   // Blinn, (e+8)/(8 pi)
    return vec4(c.rgb + gfx.sun.rgb * (s * gfx.sun.w * smoothstep(0.0, 0.2, ndl) * v_fog), c.a);
}
