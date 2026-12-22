#version 450
// Present pass: one triangle over the screen. With the pulp look on, also finds
// the brightest cell of a 16x9 grid over the frame (the "sun") once per vertex,
// handed flat to the fragment shader for its light shafts.
layout(set = 0, binding = 0) uniform sampler2D src;
layout(push_constant) uniform P {
    float paper, peak, strength; int mode;
    float pulp, grain; uint frame; float sharp;
} pc;
layout(location = 0) flat out vec3 sun;   // xy: pixel, z: 0..1 how bright

void main()
{
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
    sun = vec3(0.0);
    if (pc.pulp <= 0.0) return;
    vec2 sz = vec2(textureSize(src, 0));
    float best = -1.0;
    for (int j = 0; j < 9; j++)
        for (int i = 0; i < 16; i++) {
            vec2 q = (vec2(i, j) + 0.5) * sz / vec2(16.0, 9.0);
            vec3 c = texelFetch(src, ivec2(q), 0).rgb;
            float y = dot(c * c, vec3(0.2126, 0.7152, 0.0722));   // ~linear luma
            if (y > best) { best = y; sun.xy = q; }
        }
    sun.z = smoothstep(0.55, 0.95, best);
}
