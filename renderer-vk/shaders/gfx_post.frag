#version 450
// Scene effects with depth (renderer-vk/nv2a_vk_gfx.c, phase6-render/MODERN-GFX.md),
// drawn before the HUD in their own colour-only pass; one mode per draw, each with
// its own blend state:
//   0 motion blur  (alpha blend: the chain sampled along the reprojected velocity)
//   1 AO           (multiply: occlusion from the linear depth around the pixel)
//   2 sun rays     (add: march toward the game's sun c[100], sky pixels only)
//   3 dyn light    (dst*src + dst: lights from this frame's additive effect draws)
//   4 water        (premultiplied over: waves, fresnel, screen-space reflection, sun glint)
layout(set = 0, binding = 0) uniform sampler2D chain;   // the scene, half size, 6 levels (before these)
layout(set = 0, binding = 1) uniform sampler2D dep;     // the scene's depth (zn = clip z / w, D3D)
layout(std140, set = 0, binding = 2) uniform POST {
    mat4 inv_vp;    // clip (ndc x, y, zn, 1) -> world
    mat4 prev_vp;   // world -> last frame's clip
    vec4 px;        // xy 1/target size, zw target px per guest px
    vec4 vp;        // xy c[58] (guest viewport scale), zw c[59] (offset)
    vec4 zp;        // x a, y b: z_eye = b / (zn - a); z far; w focal length (target px)
    vec4 sun;       // xy sun (target px), z 1 when ahead of the camera, w sun-ray amount
    vec4 amt;       // x AO, y dyn light, z motion blur (already scaled by speed), w AO radius (world)
    vec4 sunc;      // rgb sun colour c[101]
    vec4 nl;        // x light count
    mat4 vpm;       // world -> clip (this frame)
    vec4 eye;       // xyz c[114]
    vec4 sund;      // xyz c[100] (towards the sun)
    vec4 sea;       // x sea level (world y), y time (s), z water amount
    vec4 skyc;      // rgb sky average
    vec4 l[32];     // per light: (px x, px y, z_eye, radius world), (rgb * strength, 0)
} U;
layout(push_constant) uniform PC { int mode; } pc;
layout(location = 0) out vec4 o;

float zeye(float zn) { return U.zp.y / (zn - U.zp.x); }      // a > 1 >= zn: never 0
float zat(vec2 p) { return texelFetch(dep, ivec2(clamp(p, vec2(0.0), 1.0 / U.px.xy - 1.0)), 0).r; }
bool sky(float zn) { return zn >= 0.99999 || zeye(zn) > 0.95 * U.zp.z; }
float hash(vec2 p) { return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))); }  // IGN

void main()
{
    vec2 p = gl_FragCoord.xy, uv = p * U.px.xy;
    float zn = zat(p);
    if (pc.mode == 0) {                                   // motion blur
        vec2 g = p / U.px.zw;                             // guest px
        vec4 w = U.inv_vp * vec4((g - U.vp.zw) / U.vp.xy, zn, 1.0);
        vec4 c = U.prev_vp * vec4(w.xyz / w.w, 1.0);
        if (c.w <= 0.0) discard;
        vec2 v = p - ((c.xy / c.w) * U.vp.xy + U.vp.zw) * U.px.zw;   // px moved since last frame
        float len = length(v);
        if (len < 1.0) discard;
        v *= min(1.0, 0.08 / (len * U.px.y)) * 0.5;      // cap at 8% of the height, half a frame
        vec3 s = vec3(0.0);
        for (int i = 0; i < 8; i++) s += textureLod(chain, (p - v * (float(i) / 7.0 - 0.5)) * U.px.xy, 0.0).rgb;
        float zf = smoothstep(40.0, 200.0, zeye(zn));      // near: the player's plane, moving with the camera
        o = vec4(s / 8.0, U.amt.z * zf * clamp(len * U.px.y * 40.0, 0.0, 1.0));
    } else if (pc.mode == 1) {                            // AO
        if (sky(zn)) { o = vec4(1.0); return; }
        float z = zeye(zn), r = clamp(U.amt.w * U.zp.w / z, 3.0, 0.06 / U.px.y), occ = 0.0;
        // the surface's own plane: 1/z is linear across the screen for a plane; the smaller of the
        // one-sided differences per axis, so an edge next to the pixel does not tilt it
        float w0 = 1.0 / z;
        float fx = 1.0 / zeye(zat(p + vec2(1.0, 0.0))) - w0, bx = w0 - 1.0 / zeye(zat(p - vec2(1.0, 0.0)));
        float fy = 1.0 / zeye(zat(p + vec2(0.0, 1.0))) - w0, by = w0 - 1.0 / zeye(zat(p - vec2(0.0, 1.0)));
        vec2 gw = vec2(abs(fx) < abs(bx) ? fx : bx, abs(fy) < abs(by) ? fy : by);
        float a0 = hash(p) * 6.2831853;
        for (int i = 0; i < 12; i++) {
            float t = (float(i) + 0.5) / 12.0, a = a0 + float(i) * 2.3999632;   // golden angle spiral
            vec2 off = vec2(cos(a), sin(a)) * r * sqrt(t);
            float wpl = w0 + dot(gw, off);                // the plane's 1/z there
            if (wpl <= 0.0) continue;
            float d = 1.0 / wpl - zeye(zat(p + off));     // > 0: the sample stands out of the plane
            occ += step(0.01 * z, d) * (1.0 - smoothstep(0.0, U.amt.w * 2.0, d));
        }
        o = vec4(vec3(1.0 - U.amt.x * 0.6 * occ / 12.0), 1.0);
    } else if (pc.mode == 2) {                            // sun rays
        if (U.sun.z <= 0.0) discard;
        vec2 st = (U.sun.xy - p) / 32.0;
        vec3 s = vec3(0.0);
        float w = 1.0, j = hash(p);
        for (int i = 0; i < 32; i++) {
            vec2 q = p + st * (float(i) + j);
            if (sky(zat(q))) s += max(textureLod(chain, q * U.px.xy, 1.0).rgb - 0.55, 0.0) * w;
            w *= 0.95;
        }
        float f = length(U.sun.xy - p) * U.px.y;          // fall off away from the sun
        o = vec4(s / 32.0 * U.sun.w * 2.0 * U.sunc.rgb / (1.0 + 4.0 * f * f), 0.0);
    } else if (pc.mode == 4) {                            // water
        if (sky(zn)) discard;
        vec4 w4 = U.inv_vp * vec4((p / U.px.zw - U.vp.zw) / U.vp.xy, zn, 1.0);
        vec3 wp = w4.xyz / w4.w;
        float z = zeye(zn);
        if (U.sea.w > 0.0) {                              // CS_GFX_WATER_DBG: red above sea, green below (100 units), blue depth bands
            o = vec4(clamp((wp.y - U.sea.x) / 100.0, 0.0, 1.0), clamp((U.sea.x - wp.y) / 100.0, 0.0, 1.0), fract(z / 500.0), 1.0);
            return;
        }
        // The game's water is an overlay without depth write: under it the depth holds the seabed.
        // Anything at or below sea level is sea; its surface is where the view ray meets y = sea.
        if (wp.y > U.sea.x - 0.25 + 0.0007 * z) discard;   // below sea level only (beaches at y 0..2 stay dry); slack for depth precision far out
        vec3 dir = wp - U.eye.xyz;
        if (U.eye.y <= U.sea.x || dir.y >= -1e-6) discard;
        wp = U.eye.xyz + dir * ((U.sea.x - U.eye.y) / dir.y);
        vec3 V = normalize(U.eye.xyz - wp);
        float t = U.sea.y;                                // waves: 4 travelling sines, slope only
        vec2 q = wp.xz, gr = vec2(0.0);
        const vec3 wv[4] = vec3[](vec3(0.9, 0.4, 0.031), vec3(-0.5, 0.85, 0.047), vec3(0.2, -0.98, 0.083), vec3(-0.8, -0.6, 0.13));
        for (int i = 0; i < 4; i++) {
            vec2 d = normalize(wv[i].xy);
            gr += d * cos(dot(q, d) * wv[i].z + t * (1.2 + float(i) * 0.37)) * (0.35 / float(i + 1));
        }
        gr /= 1.0 + length(wp - U.eye.xyz) / 600.0;       // calmer far out: no striped aliasing at the horizon
        vec3 n = normalize(vec3(-gr.x, 1.0, -gr.y) * vec3(0.12, 1.0, 0.12));
        float F = 0.02 + 0.98 * pow(1.0 - max(dot(n, V), 0.0), 5.0);
        vec3 r = reflect(-V, n), refl = dot(U.skyc.rgb, vec3(1.0)) > 0.0 ? U.skyc.rgb : textureLod(chain, uv, 4.0).rgb;
        float dist = 2.0;                                 // screen-space reflection: march the ray
        vec2 last = p;
        for (int i = 0; i < 24; i++) {
            vec4 c = U.vpm * vec4(wp + r * dist, 1.0);
            if (c.w <= 0.0) break;
            vec2 s = ((c.xy / c.w) * U.vp.xy + U.vp.zw) * U.px.zw;
            if (any(lessThan(s, vec2(0.0))) || any(greaterThan(s * U.px.xy, vec2(1.0)))) {   // off screen: the colour at the edge
                if (i > 0) refl = textureLod(chain, last * U.px.xy, 3.0).rgb;
                break;
            }
            last = s;
            float zs = zat(s);
            if (!sky(zs) && c.w > zeye(zs) + 0.5) { refl = textureLod(chain, s * U.px.xy, 0.0).rgb; break; }
            if (sky(zs)) refl = textureLod(chain, s * U.px.xy, 1.0).rgb;
            dist *= 1.45;
        }
        float g = pow(max(dot(n, normalize(U.sund.xyz + V)), 0.0), 600.0) * 10.0;   // sun glint
        float k = U.sea.z;
        o = vec4(refl * F * k + U.sunc.rgb * g * k, F * k);
    } else {                                              // dynamic light from effects
        if (sky(zn)) discard;
        float z = zeye(zn);
        vec3 s = vec3(0.0);
        for (int i = 0; i < int(U.nl.x); i++) {
            vec4 a = U.l[2 * i], b = U.l[2 * i + 1];
            float dpx = length(a.xy - p) * z / U.zp.w;    // screen distance in world units at this depth
            float d = sqrt(dpx * dpx + (z - a.z) * (z - a.z)) / a.w;
            s += b.rgb / (1.0 + d * d * 4.0);
        }
        o = vec4(s * U.amt.y, 0.0);
    }
}
