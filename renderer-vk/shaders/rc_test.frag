#version 450
#extension GL_GOOGLE_include_directive : require
// Test-only: each row of the target runs one combiner program, each pixel its
// own inputs, so one draw checks many programs against nv2a_rc_eval. With RC_SPEC
// (rc_test.c RC_TEST_SPEC=1) one pipeline per row, its program as constants.
#include "nv2a_rc.glsl"
struct RCIn { vec4 v0, v1, fog, t0, t1, t2, t3, pad; };
layout(std430, set = 0, binding = 0) readonly buffer Cfgs { RCState cfg[]; };
layout(std430, set = 0, binding = 1) readonly buffer Ins  { RCIn    ins[]; };
layout(push_constant) uniform PC { uint width; } pc;
layout(location = 0) out vec4 o;
void main()
{
    uvec2 p = uvec2(gl_FragCoord.xy);
    RCIn i = ins[p.y * pc.width + p.x];
    o = nv2a_rc(rc_spec_words(cfg[p.y]), i.v0, i.v1, i.fog, i.t0, i.t1, i.t2, i.t3);
}
