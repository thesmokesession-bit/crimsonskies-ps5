// nv2a_rc.glsl - NV2A register combiners on the GPU.
//
// A line-for-line port of nv2a_rc_eval() in xboxrecomp/src/kernel/nv2a_combiner.c,
// which is the CPU reference and the test oracle (tests/rc_test.c). One shader
// interprets the combiner registers at run time, so no shader compiler ships in
// the game (the PS5 toolchain has none); the SPIR-V is built offline and embedded.
//
// Interpreted; nv2a_bk_rc.frag's RC_SPEC pipelines (nv2a_vk_rcspec.c) feed the
// words as specialization constants so the driver folds it per program.
//
// Register file (index = an input/output byte's low nibble):
//   0 zero  1 c0  2 c1  3 fog  4 v0  5 v1  6,7 zero  8-11 t0-t3  12 r0  13 r1
//   14 v1+r0 sum (final)  15 E*F (final)

// Same field order as Nv2aCombiner (54 uint32) + 2 pad = 14 uvec4, identical in
// std140 and std430, so the C struct can be copied in as-is.
struct RCState {
    uvec4 color_icw[2];
    uvec4 alpha_icw[2];
    uvec4 color_ocw[2];
    uvec4 alpha_ocw[2];
    uvec4 factor0[2];
    uvec4 factor1[2];
    uvec4 fin;   // final0, final1, final_c0, final_c1
    uvec4 ctl;   // control, stage_program, pad, pad
};

// RC_SPEC (nv2a_vk_rcspec.c, NV2A_VK_RC_SPEC): a pipeline per combiner program,
// its words as specialization constants so the driver folds this interpreter
// into straight-line code. Off (the default value), the words come from s.
// Constants 1-37: color_icw[8], alpha_icw[8], color_ocw[8], alpha_ocw[8],
// final0, final1, control, stage_program, ctl.w; factors, final constants and
// the fog colour (ctl.z) stay dynamic.
layout(constant_id = 0) const bool RC_SPEC = false;
#define SC(i) layout(constant_id = i) const uint SC##i = 0u;
SC(1) SC(2) SC(3) SC(4) SC(5) SC(6) SC(7) SC(8) SC(9) SC(10) SC(11) SC(12) SC(13) SC(14) SC(15) SC(16)
SC(17) SC(18) SC(19) SC(20) SC(21) SC(22) SC(23) SC(24) SC(25) SC(26) SC(27) SC(28) SC(29) SC(30) SC(31) SC(32)
SC(33) SC(34) SC(35) SC(36) SC(37)
RCState rc_spec_words(RCState s)
{
    if (RC_SPEC) {
        s.color_icw[0] = uvec4(SC1, SC2, SC3, SC4);     s.color_icw[1] = uvec4(SC5, SC6, SC7, SC8);
        s.alpha_icw[0] = uvec4(SC9, SC10, SC11, SC12);  s.alpha_icw[1] = uvec4(SC13, SC14, SC15, SC16);
        s.color_ocw[0] = uvec4(SC17, SC18, SC19, SC20); s.color_ocw[1] = uvec4(SC21, SC22, SC23, SC24);
        s.alpha_ocw[0] = uvec4(SC25, SC26, SC27, SC28); s.alpha_ocw[1] = uvec4(SC29, SC30, SC31, SC32);
        s.fin.xy = uvec2(SC33, SC34);
        s.ctl.x = SC35; s.ctl.y = SC36; s.ctl.w = SC37;
    }
    return s;
}

uint rc_w(uvec4 a[2], uint s) { return a[s >> 2u][s & 3u]; }

vec4 rc_unpack(uint c)
{
    return vec4(float((c >> 16u) & 0xFFu) / 255.0, float((c >> 8u) & 0xFFu) / 255.0,
                float(c & 0xFFu) / 255.0, float(c >> 24u) / 255.0);
}

// PS_INPUTMAPPING
float rc_map_in(float x, uint b)
{
    float p = x < 0.0 ? 0.0 : x;
    switch ((b >> 5u) & 7u) {
    case 0u: return p;
    case 1u: return 1.0 - clamp(x, 0.0, 1.0);
    case 2u: return 2.0 * p - 1.0;
    case 3u: return -2.0 * p + 1.0;
    case 4u: return p - 0.5;
    case 5u: return -p + 0.5;
    case 6u: return x;
    default: return -x;
    }
}

// PS_COMBINEROUTPUT scale/bias
float rc_map_out(float x, uint m)
{
    if (m == 0x08u) return x - 0.5;
    if (m == 0x10u) return x * 2.0;
    if (m == 0x18u) return (x - 0.5) * 2.0;
    if (m == 0x20u) return x * 4.0;
    if (m == 0x30u) return x * 0.5;
    return x;
}
vec3 rc_map_out3(vec3 x, uint m)
{
    return vec3(rc_map_out(x.x, m), rc_map_out(x.y, m), rc_map_out(x.z, m));
}

// RGB portion: the alpha bit replicates .a
vec3 rc_rgb(vec4 r, uint b)
{
    vec3 v = (b & 0x10u) != 0u ? vec3(r.a) : r.rgb;
    return vec3(rc_map_in(v.x, b), rc_map_in(v.y, b), rc_map_in(v.z, b));
}
// alpha portion: the alpha bit picks .a over .b
float rc_alpha(vec4 r, uint b) { return rc_map_in((b & 0x10u) != 0u ? r.a : r.b, b); }

// One general-combiner stage on the register file R (nv2a_rc). A function so the
// specialized pipelines (RC_SPEC, nv2a_bk_rc.frag) can call it with constant st.
vec4 R[16];
void rc_stage(RCState s, uint st, uint flags)
{
    uint icw = rc_w(s.color_icw, st), ocw = rc_w(s.color_ocw, st);
    uint aicw = rc_w(s.alpha_icw, st), aocw = rc_w(s.alpha_ocw, st);
    uint fl = ocw >> 12u, afl = aocw >> 12u;

    R[1] = rc_unpack(rc_w(s.factor0, (flags & 0x010u) != 0u ? st : 0u));
    R[2] = rc_unpack(rc_w(s.factor1, (flags & 0x100u) != 0u ? st : 0u));
    bool mux = (flags & 1u) != 0u ? (R[12].a >= 0.5)
                                  : ((int(R[12].a * 255.0) & 1) != 0);

    // both portions read before either writes
    uint bA = icw >> 24u, bB = icw >> 16u, bC = icw >> 8u, bD = icw;
    vec3 A = rc_rgb(R[bA & 0xFu], bA), B = rc_rgb(R[bB & 0xFu], bB);
    vec3 C = rc_rgb(R[bC & 0xFu], bC), D = rc_rgb(R[bD & 0xFu], bD);
    uint cA = aicw >> 24u, cB = aicw >> 16u, cC = aicw >> 8u, cD = aicw;
    float aA = rc_alpha(R[cA & 0xFu], cA), aB = rc_alpha(R[cB & 0xFu], cB);
    float aC = rc_alpha(R[cC & 0xFu], cC), aD = rc_alpha(R[cD & 0xFu], cD);

    float dab = A.x * B.x + A.y * B.y + A.z * B.z;
    float dcd = C.x * D.x + C.y * D.y + C.z * D.z;
    vec3 pab = (fl & 2u) != 0u ? vec3(dab) : A * B;
    vec3 pcd = (fl & 1u) != 0u ? vec3(dcd) : C * D;
    vec3 sum = (fl & 4u) != 0u ? (mux ? pcd : pab) : pab + pcd;
    uint m = fl & 0x38u;
    vec3 ab = clamp(rc_map_out3(pab, m), -1.0, 1.0);
    vec3 cd = clamp(rc_map_out3(pcd, m), -1.0, 1.0);
    vec3 ms = clamp(rc_map_out3(sum, m), -1.0, 1.0);

    float pa = aA * aB, pc = aC * aD;
    float asum = (afl & 4u) != 0u ? (mux ? pc : pa) : pa + pc;
    uint am = afl & 0x38u;
    float aab = clamp(rc_map_out(pa, am), -1.0, 1.0);
    float acd = clamp(rc_map_out(pc, am), -1.0, 1.0);
    float ams = clamp(rc_map_out(asum, am), -1.0, 1.0);

    // RGB destinations; blue-to-alpha also writes the destination's .a
    uint d = (ocw >> 4u) & 0xFu;
    if (d != 0u) { R[d].rgb = ab; if ((fl & 0x80u) != 0u) R[d].a = ab.z; }
    d = ocw & 0xFu;
    if (d != 0u) { R[d].rgb = cd; if ((fl & 0x40u) != 0u) R[d].a = cd.z; }
    d = (ocw >> 8u) & 0xFu;
    if (d != 0u) R[d].rgb = ms;
    d = (aocw >> 4u) & 0xFu; if (d != 0u) R[d].a = aab;
    d = aocw & 0xFu;         if (d != 0u) R[d].a = acd;
    d = (aocw >> 8u) & 0xFu; if (d != 0u) R[d].a = ams;
    R[0] = vec4(0.0);   // register 0 is zero whatever was written to it
}

vec4 nv2a_rc(RCState s, vec4 v0, vec4 v1, vec4 fog,
             vec4 t0, vec4 t1, vec4 t2, vec4 t3)
{
    for (int i = 0; i < 16; i++) R[i] = vec4(0.0);
    R[3] = fog; R[4] = v0; R[5] = v1;
    R[8] = t0; R[9] = t1; R[10] = t2; R[11] = t3;

    uint n = s.ctl.x & 0xFFu, flags = s.ctl.x >> 8u;
    if (n > 8u) n = 8u;
    // r0.a starts as texture 0's alpha, or 1 with stage 0 off
    R[12].a = (s.ctl.y & 0x1Fu) != 0u ? t0.a : 1.0;

    if (RC_SPEC) {             // constant n: every stage's words fold (no loop, no indexed R)
        if (n > 0u) rc_stage(s, 0u, flags); if (n > 1u) rc_stage(s, 1u, flags);
        if (n > 2u) rc_stage(s, 2u, flags); if (n > 3u) rc_stage(s, 3u, flags);
        if (n > 4u) rc_stage(s, 4u, flags); if (n > 5u) rc_stage(s, 5u, flags);
        if (n > 6u) rc_stage(s, 6u, flags); if (n > 7u) rc_stage(s, 7u, flags);
    } else
    for (uint st = 0u; st < n; st++) rc_stage(s, st, flags);

    vec4 o;
    if ((s.fin.x | s.fin.y) != 0u) {
        uint f0 = s.fin.x, f1 = s.fin.y, ff = f1 & 0xFFu;
        R[1] = rc_unpack(s.fin.z);
        R[2] = rc_unpack(s.fin.w);
        // V1R0 sum: optional complements (0x40 v1, 0x20 r0), clamp (0x80)
        vec3 a = (ff & 0x40u) != 0u ? 1.0 - R[5].rgb : R[5].rgb;
        vec3 b = (ff & 0x20u) != 0u ? 1.0 - R[12].rgb : R[12].rgb;
        R[14] = vec4((ff & 0x80u) != 0u ? clamp(a + b, 0.0, 1.0) : a + b, 0.0);
        uint bE = f1 >> 24u, bF = f1 >> 16u;
        vec3 E = rc_rgb(R[bE & 0xFu], bE), F = rc_rgb(R[bF & 0xFu], bF);
        R[15] = vec4(E * F, 0.0);
        uint bA = f0 >> 24u, bB = f0 >> 16u, bC = f0 >> 8u, bD = f0;
        vec3 A = rc_rgb(R[bA & 0xFu], bA), B = rc_rgb(R[bB & 0xFu], bB);
        vec3 C = rc_rgb(R[bC & 0xFu], bC), D = rc_rgb(R[bD & 0xFu], bD);
        o.rgb = D + C * (1.0 - A) + B * A;        // D + mix(C, B, A)
        uint bG = f1 >> 8u;
        o.a = rc_alpha(R[bG & 0xFu], bG);          // alpha from G
    } else {
        o = R[12];
    }
    return clamp(o, 0.0, 1.0);
}
