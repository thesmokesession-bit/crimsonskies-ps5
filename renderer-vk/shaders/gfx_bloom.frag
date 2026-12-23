#version 450
// Bloom and light glow (renderer-vk/nv2a_vk_gfx.c). bl: the scene at half size,
// box-filtered down 6 levels by blits. Levels 1-5, each a 4-tap tent, keep what
// is above the threshold; added onto the scene before the HUD.
layout(set = 0, binding = 0) uniform sampler2D bl;
layout(push_constant) uniform P { vec2 inv; float amount, thresh; } pc;   // inv: 1 / target size
layout(location = 0) out vec4 o;

void main()
{
    vec2 uv = gl_FragCoord.xy * pc.inv;
    vec3 b = vec3(0.0);
    float w = 1.0;
    for (int l = 1; l <= 5; l++) {
        vec2 t = pc.inv * exp2(float(l));          // half a texel of level l (level 0 is half size)
        vec3 c = 0.25 * (textureLod(bl, uv + vec2( t.x,  t.y), float(l)).rgb
                       + textureLod(bl, uv + vec2(-t.x,  t.y), float(l)).rgb
                       + textureLod(bl, uv + vec2( t.x, -t.y), float(l)).rgb
                       + textureLod(bl, uv + vec2(-t.x, -t.y), float(l)).rgb);
        b += w * max(c - pc.thresh, 0.0) / (1.0 - pc.thresh);
        w *= 0.8;
    }
    o = vec4(b * (pc.amount / 3.36), 0.0);         // 3.36 = sum of the level weights
}
