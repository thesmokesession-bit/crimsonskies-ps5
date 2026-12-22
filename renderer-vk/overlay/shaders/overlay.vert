#version 450
// overlay.vert - the overlay's triangles, target pixels -> clip space.
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
layout(location = 2) in vec4 a_col;   // RGBA8 unorm, sRGB-encoded
layout(location = 3) in vec4 a_prm;
layout(location = 4) in float a_kind;
layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec4 v_col;
layout(location = 2) out vec4 v_prm;
layout(location = 3) flat out int v_kind;
layout(push_constant) uniform P { vec2 inv_half; int mode; float paper; float alpha; float p0, p1, p2; } pc;
void main()
{
    gl_Position = vec4(a_pos * pc.inv_half - 1.0, 0.0, 1.0);
    v_uv = a_uv; v_col = a_col; v_prm = a_prm; v_kind = int(a_kind + 0.5);
}
