#version 450
// Back-end vertex stage: Nv2aVertex (x, y in surface pixels, z, rhw, diffuse, u, v
// in texels) to clip space. w = 1/rhw so texcoords interpolate perspective-correctly,
// as the CPU path divides by interpolated 1/w; colour too (smooth), as NV2A does.
layout(location = 0) in vec4 a_pos;     // x, y, z, rhw
layout(location = 1) in vec4 a_col;     // diffuse (ARGB packed, unpacked by the format)
layout(location = 2) in vec2 a_uv;      // texels
layout(location = 0) out vec4 v_col;
layout(location = 1) out vec2 v_uv;
layout(push_constant) uniform PC { vec2 surf; uint textured, addr_u, addr_v, tex_w, tex_h, alpha_func, alpha_ref; } pc;
void main()
{
    float w = a_pos.w > 0.0 ? 1.0 / a_pos.w : 1.0;
    vec2 ndc = a_pos.xy / pc.surf * 2.0 - 1.0;   // surface pixels -> NDC, any target size
    // z arrives in the title's units (Z24: 0..2^24-1); depth is z/w-interpolated,
    // i.e. affine in screen space, as xf_rows() interpolates it.
    // ponytail: Z24 scale assumed (the interface does not carry the zeta format).
    float zn = clamp(a_pos.z / 16777215.0, 0.0, 1.0);
    gl_Position = vec4(ndc * w, zn * w, w);
    v_col = a_col;
    v_uv = a_uv;
}
