#version 450
// Present pass. src: the SDR frame already scaled to the swapchain size (bars
// included), sRGB-encoded UNORM, read texel for texel. Optional "1930s pulp" look
// (bloom, light shafts toward the brightest region, warm serial grade, vignette,
// grain), then out as SDR (sRGB), HDR10 (PQ, BT.2020) or scRGB (linear, 1.0 = 80
// nits). The look is graded in linear SDR before the HDR expansion.
// The C reference (tests/present_hdr_test.c) mirrors the grade/vignette and the
// HDR math; change both.
layout(set = 0, binding = 0) uniform sampler2D src;
layout(push_constant) uniform P {
    float paper;     // nits for SDR white (1.0)
    float peak;      // nits that SDR white reaches with full highlight strength
    float strength;  // 0 = no expansion (everything at paper white scale), 1 = full
    int   mode;      // 0 = SDR sRGB, 1 = HDR10 PQ, 2 = scRGB linear
    float pulp;      // 0 = off (pass-through), 1 = full look
    float grain;     // grain amount, 0..1
    uint  frame;     // grain seed
    float sharp;     // FSR 1 RCAS strength (exp2(-stops)) after an EASU upscale; 0 = off
} pc;
layout(location = 0) flat in vec3 sun;
layout(location = 0) out vec4 o;

const float KNEE = 0.6;   // linear luminance where expansion starts (sRGB ~0.8)
const vec3 L709 = vec3(0.2126, 0.7152, 0.0722);

vec3 srgb_to_linear(vec3 c)
{
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), greaterThan(c, vec3(0.04045)));
}
vec3 linear_to_srgb(vec3 c)
{
    return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, greaterThan(c, vec3(0.0031308)));
}
vec3 pq(vec3 nits)
{
    vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(0.1593017578125));
    return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));
}

ivec2 SZ;
vec3 at(vec2 q) { return srgb_to_linear(texelFetch(src, clamp(ivec2(q), ivec2(0), SZ - 1), 0).rgb); }
vec3 px(ivec2 p) { return texelFetch(src, clamp(p, ivec2(0), SZ - 1), 0).rgb; }

// FSR 1 RCAS (robust contrast-adaptive sharpening), FsrRcasF of AMD's ffx_fsr1.h
// (MIT, Copyright (c) 2021 Advanced Micro Devices, Inc.), no denoise. Perceptual
// (sRGB-encoded) in, linear out.
vec3 rcas(vec2 q)
{
    ivec2 p = ivec2(q);
    vec3 b = px(p + ivec2(0, -1)), d = px(p + ivec2(-1, 0)), e = px(p);
    vec3 f = px(p + ivec2(1, 0)), h = px(p + ivec2(0, 1));
    vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));
    vec3 hitMin = min(mn4, e) / max(4.0 * mx4, 1e-6);
    vec3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, -1e-6);
    vec3 l3 = max(-hitMin, hitMax);
    float lobe = max(-(0.25 - 1.0 / 16.0), min(max(l3.r, max(l3.g, l3.b)), 0.0)) * pc.sharp;
    return srgb_to_linear(clamp((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0), 0.0, 1.0));
}

vec3 bright(vec3 c) { return max(c - 0.7, 0.0) / 0.3; }

// Warm adventure-serial grade, linear in and out, c in [0,1].
vec3 grade(vec3 c, float k)
{
    float Y = dot(c, L709);
    vec3 g = mix(vec3(Y), c, 0.85) * vec3(1.06, 1.0, 0.86);      // a little less colour, warm
    vec3 s = sqrt(clamp(g, 0.0, 1.0));                            // ~perceptual
    s = mix(s, s * s * (3.0 - 2.0 * s), 0.35);                    // gentle S-curve
    g = s * s + vec3(0.012, 0.007, 0.0) * (1.0 - Y);              // warm lifted blacks
    return mix(c, clamp(g, 0.0, 1.0), k);
}
float vignette(vec2 q, float k)
{
    vec2 d = (q / vec2(SZ) - 0.5) * vec2(float(SZ.x) / float(SZ.y), 1.0);
    float r2 = dot(d, d) / dot(vec2(0.5 * float(SZ.x) / float(SZ.y), 0.5), vec2(0.5 * float(SZ.x) / float(SZ.y), 0.5));
    return 1.0 - 0.35 * k * r2;
}

void main()
{
    SZ = textureSize(src, 0);
    vec2 q = gl_FragCoord.xy;
    vec3 lin = pc.sharp > 0.0 ? rcas(q) : at(q);
    if (pc.pulp > 0.0) {
        float r = float(SZ.y) / 270.0;                            // 8 px at 2160 lines
        vec3 b = vec3(0.0);
        for (int i = 0; i < 12; i++) {                            // bloom: two rings of 12 taps
            vec2 d = vec2(cos(float(i) * 0.5236), sin(float(i) * 0.5236)) * r;
            b += bright(at(q + d * 1.5)) + bright(at(q + d * 4.0));
        }
        vec3 sh = vec3(0.0);                                      // shafts: march toward the sun
        if (sun.z > 0.0) {                                        // radial blur: dark things between cast shadows
            vec2 st = (sun.xy - q) / 16.0;
            float w = 1.0, f = length(sun.xy - q) / (0.25 * float(SZ.y));
            for (int i = 1; i <= 16; i++) { sh += bright(at(q + st * float(i))) * w; w *= 0.92; }
            sh *= sun.z / (16.0 * (1.0 + f * f));
        }
        lin = min(lin + pc.pulp * (0.6 * b / 24.0 + 0.5 * sh * vec3(1.0, 0.85, 0.6)), 1.0);
        lin = grade(lin, pc.pulp) * vignette(q, pc.pulp);
        uint h = uint(q.x) * 1973u + uint(q.y) * 9277u + pc.frame * 26699u;   // zero-mean grain
        h = (h ^ (h >> 13)) * 1274126177u; h ^= h >> 16;
        lin = max(lin + (float(h & 1023u) / 1023.0 - 0.5) * 0.08 * pc.grain * pc.pulp * sqrt(lin), 0.0);
    }
    if (pc.mode == 0) { o = vec4(linear_to_srgb(clamp(lin, 0.0, 1.0)), 1.0); return; }
    float Y = dot(lin, L709);
    // Below the knee: Y * paper (UI greys, mid tones). Above: + (peak - paper) * t^2,
    // same value and slope at the knee, monotonic, Y = 1 lands on paper + (peak-paper)*strength.
    float t = max(Y - KNEE, 0.0) / (1.0 - KNEE);
    float n = Y * pc.paper + (pc.peak - pc.paper) * pc.strength * t * t;
    vec3 rgb = Y > 0.0 ? lin * (n / Y) : vec3(0.0);   // nits, BT.709 primaries
    if (pc.mode == 1) {
        const mat3 to2020 = mat3(0.6274040, 0.0690970, 0.0163916,    // columns
                                 0.3292820, 0.9195400, 0.0880132,
                                 0.0433136, 0.0113612, 0.8955950);
        o = vec4(pq(max(to2020 * rgb, 0.0)), 1.0);
    } else {
        o = vec4(rgb / 80.0, 1.0);
    }
}
