#version 450
// overlay.frag - the overlay's shapes (signed distances in target pixels),
// SDF text, and the blurred frame; encoded for the target (sRGB unorm,
// *_SRGB, HDR10 PQ at paper white, scRGB).
layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_col;
layout(location = 2) in vec4 v_prm;
layout(location = 3) flat in int v_kind;
layout(location = 0) out vec4 o_col;
layout(binding = 0) uniform sampler2D u_atlas;
layout(binding = 1) uniform sampler2D u_blur;
layout(push_constant) uniform P { vec2 inv_half; int mode; float paper; float alpha; float p0, p1, p2; } pc;

float s2l(float c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
vec3 s2l(vec3 c) { return vec3(s2l(c.r), s2l(c.g), s2l(c.b)); }
float l2s(float c) { return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }
vec3 l2s(vec3 c) { return vec3(l2s(c.r), l2s(c.g), l2s(c.b)); }
vec3 pq_enc(vec3 nits)
{
    vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(0.1593017578125));
    return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));
}
vec3 pq_dec(vec3 e)
{
    vec3 p = pow(clamp(e, 0.0, 1.0), vec3(1.0 / 78.84375));
    return 10000.0 * pow(max(p - 0.8359375, 0.0) / (18.8515625 - 18.6875 * p), vec3(1.0 / 0.1593017578125));
}
const mat3 TO2020 = mat3(0.6274040, 0.0690970, 0.0163916, 0.3292820, 0.9195400, 0.0880132, 0.0433136, 0.0113612, 0.8955950);

// an sRGB-encoded UI colour -> the target's encoding
vec3 encode(vec3 s)
{
    if (pc.mode == 0) return s;
    vec3 l = s2l(s);
    if (pc.mode == 1) return l;
    if (pc.mode == 2) return pq_enc(TO2020 * l * pc.paper);
    return l * pc.paper / 80.0;
}

float sd_rrect(vec2 p, vec2 b, float r)
{
    vec2 q = abs(p) - b + r;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

void main()
{
    vec4 c = v_col;
    if (v_kind == 1) {
        float t = texture(u_atlas, v_uv).r;
        c.a *= clamp((t - 128.0 / 255.0) * v_prm.x + 0.5 + v_prm.y, 0.0, 1.0);
    } else if (v_kind == 2) {
        float d = sd_rrect(v_uv, v_prm.xy, v_prm.z);
        if (v_prm.w > 0.0) d = abs(d + v_prm.w * 0.5) - v_prm.w * 0.5;
        c.a *= clamp(0.5 - d, 0.0, 1.0);
    } else if (v_kind == 3) {
        c.a *= clamp(min(v_prm.x, min(v_prm.y, v_prm.z)) + 0.5, 0.0, 1.0);
    } else if (v_kind == 5) {
        c.a *= max(1.0 - length(v_uv) / v_prm.x, 0.0);
    } else if (v_kind == 4) {
        // blurred frame: a 3x3 tent over the smallest mip of the copy, dimmed (brightness .42),
        // desaturated (.75) and vignetted, in the target's own encoding
        vec2 ts = 1.0 / vec2(textureSize(u_blur, 0));
        vec3 s = vec3(0.0);
        for (int y = -1; y <= 1; y++)
            for (int x = -1; x <= 1; x++)
                s += texture(u_blur, v_uv + vec2(x, y) * ts * 0.75).rgb * ((2.0 - abs(float(x))) * (2.0 - abs(float(y))));
        s /= 16.0;
        vec3 l = pc.mode == 0 ? s : pc.mode == 1 ? s : pc.mode == 2 ? pq_dec(s) / pc.paper : s * 80.0 / pc.paper;
        float lum = dot(l, pc.mode == 2 ? vec3(0.2627, 0.6780, 0.0593) : vec3(0.2126, 0.7152, 0.0722));
        l = mix(vec3(lum), l, 0.75) * (pc.mode == 0 ? 0.42 : 0.42 * 0.42);   // linear targets: the sRGB-space .42, squared-ish
        vec2 q = (v_uv - vec2(0.5, 0.45)) * 2.0;
        float v = smoothstep(0.4, 1.0, length(q) * 0.75);
        l *= 1.0 - 0.55 * v;
        vec3 o = pc.mode <= 1 ? l : pc.mode == 2 ? pq_enc(l * pc.paper) : l * pc.paper / 80.0;
        o_col = vec4(o, c.a * pc.alpha);
        return;
    }
    o_col = vec4(encode(c.rgb), c.a * pc.alpha);
}
