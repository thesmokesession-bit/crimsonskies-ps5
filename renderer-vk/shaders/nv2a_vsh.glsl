// nv2a_vsh.glsl - NV2A vertex programs on the GPU (RECOMP_VSH_GPU, nv2a_pb_exec.c
// raster_batch_gpu). One shader for every program: it runs the raw instruction words
// the way nv2a_vsh_interp.c's decoded path does (same field table, same read, write
// and output rules, same MAC/ILU arithmetic), then what the CPU path does after the
// program (xf_post, backend_from_xf, fog_factor; near/w clipping as clip distances).
// No runtime shader compiler is needed (the PS5 has none): the program is data.
//
// The includer defines VD(i): uvec4 number i of this batch's block, laid out by
// nv2a_backend_vk.c vsh_block():
//   0  nin, nprog, flags (1 combiners, 2 near-plane clip, 4 fog on, 8/16 world out:
//      lit / water, nv2a_vsh_run_n), fog mode
//   1  floats: aa scale x, y, viewport z offset (c[59].z), fog param 0
//   2  fog param 1 (float), index offset, input offset, world rows c[n..n+2]
//   3  input -> slot bytes (16), 0xFF = not read
//   4  texel scale stage 0 (u, v), stage 1;  5  stages 2, 3
//   6  x: far clip z (SET_CLIP_MAX, screen z units), 0 = no far clip (RECOMP_CLIP_FAR)
//   16 c[0..191];  208 program words, start slot .. FINAL
// Inputs: vertex v's used inputs are nin vec4s at input offset + v * nin.
// Tested against the CPU interpreter: xboxrecomp/tests/nv2a_vsh_gpu.
#define VSH_C 16u
#define VSH_P 208u
#define VSH_INF uintBitsToFloat(0x7F800000u)

vec4 R[13];             // R0..R11, then oPos (R12)
vec4 O[13];             // o[1..12]: 3 diffuse, 4 specular, 5 fog, 9..12 texture 0..3
int  A0;
// Block flags (VD(0).z) 32: fast reads (NV2A_VK_VSHFAST, nv2a_backend_vk.c vsh_block): a c[] read without
// A0 is one scalar load (it was a vector load waited on at once: A0 is per vertex, so every c[] address
// was), and the input layout words are read once. 128: diagnostic, the program does not run
// (NV2A_VK_VSHDIAG=1, broken picture).
uint VF, VNIN, VIOFF;
uvec4 VSLOT;

vec4 vsh_in(uint vid, uint v)
{
    uint s = bitfieldExtract(VD(3u)[v >> 2], int((v & 3u) * 8u), 8);
    return s == 0xFFu ? vec4(0.0, 0.0, 0.0, 1.0)
                      : uintBitsToFloat(VD(VD(2u).z + vid * VD(0u).x + s));
}

vec4 vsh_in_f(uint vid, uint v)                       // vsh_in with the layout words read once
{
    uint s = bitfieldExtract(VSLOT[v >> 2], int((v & 3u) * 8u), 8);
    return s == 0xFFu ? vec4(0.0, 0.0, 0.0, 1.0) : uintBitsToFloat(VD(VIOFF + vid * VNIN + s));
}

vec4 vsh_src(uvec4 w, uint k, uint vid)
{
    uint neg, swz, mux, reg;
    vec4 s;
    if (k == 0u) {
        neg = bitfieldExtract(w.y, 8, 1); swz = bitfieldExtract(w.y, 0, 8);
        mux = bitfieldExtract(w.z, 26, 2); reg = bitfieldExtract(w.z, 28, 4);
    } else if (k == 1u) {
        neg = bitfieldExtract(w.z, 25, 1); swz = bitfieldExtract(w.z, 17, 8);
        mux = bitfieldExtract(w.z, 11, 2); reg = bitfieldExtract(w.z, 13, 4);
    } else {
        neg = bitfieldExtract(w.z, 10, 1); swz = bitfieldExtract(w.z, 2, 8);
        mux = bitfieldExtract(w.w, 28, 2);
        reg = bitfieldExtract(w.z, 0, 2) << 2 | bitfieldExtract(w.w, 30, 2);
    }
    if (mux == 1u)
        s = R[reg <= 12u ? reg : 0u];                 // 13..15 read R0
    else if (mux == 2u) {
        uint v = bitfieldExtract(w.y, 9, 4);
        s = (VF & 32u) != 0u ? vsh_in_f(vid, v) : vsh_in(vid, v);
    } else if ((VF & 32u) != 0u && bitfieldExtract(w.w, 1, 1) == 0u) {   // c[] without A0: uniform
        uint ci = bitfieldExtract(w.y, 13, 8);
        s = uintBitsToFloat(VD(VSH_C + (ci < 192u ? ci : 0u)));
    } else {                                          // mux 0 reads c[] too
        int ci = int(bitfieldExtract(w.y, 13, 8));
        if (bitfieldExtract(w.w, 1, 1) != 0u) ci += A0;
        if (ci < 0 || ci >= 192) ci = 0;
        s = uintBitsToFloat(VD(VSH_C + uint(ci)));
    }
    s = vec4(s[swz >> 6], s[(swz >> 4) & 3u], s[(swz >> 2) & 3u], s[swz & 3u]);
    return neg != 0u ? -s : s;
}

vec4 vsh_mac(uint op, vec4 a, vec4 b, vec4 c)
{
    switch (op) {
    case 2u: return a * b;
    case 3u: return a + c;
    case 4u: return a * b + c;
    case 5u: return vec4(a.x * b.x + a.y * b.y + a.z * b.z);
#ifdef VSH_NEG                                        // test-only planted fault
    case 6u: return vec4(a.x * b.x + a.y * b.y + a.z * b.z + a.w);
#else
    case 6u: return vec4(a.x * b.x + a.y * b.y + a.z * b.z + b.w);        // dph
#endif
    case 7u: return vec4(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
    case 8u: return vec4(1.0, a.y * b.y, a.z, b.w);                       // dst
    case 9u: return mix(b, a, lessThan(a, b));
    case 10u: return mix(b, a, greaterThanEqual(a, b));
    case 11u: return vec4(lessThan(a, b));
    case 12u: return vec4(greaterThanEqual(a, b));
    case 13u: A0 = int(floor(a.x + 0.001)); return a;                    // arl
    default: return a;                                                    // mov, 14, 15
    }
}

vec4 vsh_ilu(uint op, vec4 c)
{
    float x = c.x;
    switch (op) {
    case 2u: return vec4(x == 0.0 ? VSH_INF : 1.0 / x);                   // rcp
    case 3u: {                                                            // rcc
        float f = 1.0 / x;
        if (abs(f) < 5.42101e-20) f = f < 0.0 ? -5.42101e-20 : 5.42101e-20;
        if (abs(f) > 1.884467e19) f = f < 0.0 ? -1.884467e19 : 1.884467e19;
        return vec4(f);
    }
    case 4u: return vec4(1.0 / sqrt(abs(x)));                             // rsq
    case 5u: { float fl = floor(x); return vec4(exp2(fl), x - fl, exp2(x), 1.0); }
    case 6u: {                                                            // log
        float ax = abs(x), e;
        int ex;
        if (ax == 0.0) return vec4(-VSH_INF, 1.0, -VSH_INF, 1.0);
        if (isinf(ax) || isnan(ax)) e = floor(log2(ax));
        else { frexp(ax, ex); e = float(ex - 1); }    // = floorf(log2f(ax)), exactly
        return vec4(e, ax / exp2(e), log2(ax), 1.0);
    }
    case 7u: {                                                            // lit
        float nl = c.x > 0.0 ? c.x : 0.0, nh = c.y > 0.0 ? c.y : 0.0;
        float p = c.w < -127.9961 ? -127.9961 : (c.w > 127.9961 ? 127.9961 : c.w), s = 0.0;
        if (c.x > 0.0)                                // powf(nh, p); pow() leaves 0^p undefined
            s = nh == 0.0 ? (p > 0.0 ? 0.0 : (p == 0.0 ? 1.0 : VSH_INF)) : pow(nh, p);
        return vec4(1.0, nl, s, 1.0);
    }
    default: return c;                                                    // mov
    }
}

bvec4 vsh_mask(uint m) { return bvec4((m & 8u) != 0u, (m & 4u) != 0u, (m & 2u) != 0u, (m & 1u) != 0u); }

// Run this batch's program on vertex vid: R[12] = oPos, O[] = the outputs.
void vsh_exec(uint vid)
{
    uint n, i;
    VF = VD(0u).z; VNIN = VD(0u).x; VIOFF = VD(2u).z; VSLOT = VD(3u);
    n = (VF & 128u) != 0u ? 0u : VD(0u).y;
    for (i = 0u; i < 13u; i++) { R[i] = vec4(0.0); O[i] = vec4(0.0); }
    O[3].w = O[4].w = O[9].w = O[10].w = O[11].w = O[12].w = 1.0;   // vsh_init_regs
    A0 = 0;
    for (i = 0u; i < n; i++) {
        uvec4 w = VD(VSH_P + i);
        uint mac = bitfieldExtract(w.y, 21, 4), ilu = bitfieldExtract(w.y, 25, 3);
        uint tdst = bitfieldExtract(w.w, 20, 4), it = mac != 0u ? 1u : tdst;   // MAC + ILU: ILU writes R1
        uint mm = mac != 0u && mac != 13u ? bitfieldExtract(w.w, 24, 4) : 0u;
        uint im = ilu != 0u ? bitfieldExtract(w.w, 16, 4) : 0u;
        uint om = bitfieldExtract(w.w, 12, 4), oa = bitfieldExtract(w.w, 3, 8);
        vec4 a = mac != 0u ? vsh_src(w, 0u, vid) : vec4(0.0);           // dec_reads()
        vec4 b = mac == 2u || (mac >= 4u && mac <= 12u) ? vsh_src(w, 1u, vid) : vec4(0.0);
        vec4 c = mac == 3u || mac == 4u || ilu != 0u ? vsh_src(w, 2u, vid) : vec4(0.0);
        vec4 m = mac != 0u ? vsh_mac(mac, a, b, c) : vec4(0.0);
        vec4 l = ilu != 0u ? vsh_ilu(ilu, c) : vec4(0.0);
        if (mm != 0u && tdst <= 12u) R[tdst] = mix(R[tdst], m, vsh_mask(mm));
        if (im != 0u && it <= 12u) R[it] = mix(R[it], l, vsh_mask(im));
        if (om != 0u && bitfieldExtract(w.w, 11, 1) != 0u) {           // to o[]; c[] writes: CPU path only
            vec4 s = bitfieldExtract(w.w, 2, 1) != 0u ? l : m;
            if (oa == 0u) R[12] = mix(R[12], s, vsh_mask(om));
            else if (oa < 13u) O[oa] = mix(O[oa], s, vsh_mask(om));
        }
        if (bitfieldExtract(w.w, 0, 1) != 0u) break;                   // FINAL
    }
}

vec4 vsh_sat(vec4 c)                                   // c > 1 ? 1 : c >= 0 ? c : 0 (NaN -> 0)
{
    return mix(mix(vec4(0.0), c, greaterThanEqual(c, vec4(0.0))), vec4(1.0), greaterThan(c, vec4(1.0)));
}

vec4 vsh_byte(vec4 c) { return floor(vsh_sat(c) * 255.0 + 0.5) / 255.0; }   // pack_color + UNORM

float vsh_fog(float d)                                 // nv2a_pb_exec.c fog_factor
{
    uint mode = VD(0u).w;
    float px = uintBitsToFloat(VD(1u).w), py = uintBitsToFloat(VD(2u).x), f;
    if ((VD(0u).z & 4u) == 0u) return 1.0;
    if (isinf(d)) return mode == 0x801u || mode == 0x802u || mode == 0x803u ? 0.0 : 1.0;
    if (mode == 0x800u || mode == 0x802u) f = px + exp2(d * py * 16.0) - 1.5;
    else if (mode == 0x801u || mode == 0x803u) f = px + exp2(-d * d * py * py * 32.0) - 1.5;
    else f = px + d * py - 1.0;
    if (mode == 0x802u || mode == 0x803u || mode == 0x804u) f = abs(f);
    if (isnan(f)) f = 1.0;
    return f < 0.0 ? 0.0 : (f > 1.0 ? 1.0 : f);
}

vec2 vsh_tsc(uint st) { uvec4 t = VD(4u + (st >> 1)); return uintBitsToFloat((st & 1u) != 0u ? t.zw : t.xy); }

struct VshV {
    vec4 pos;           // x, y snapped surface pixels; z as the title made it; w (clip w)
    vec3 cd;            // clip distances: w >= 1e-3, near plane (raster_xf_clipped), far plane
    vec4 col, spec;
    float fog, r0;
    vec2 uv[4];         // texels
    vec4 q;
    vec3 str[3];        // stages 1-3: raw s, t, r
    vec3 nrm, wpos;     // world normal / position (per-pixel lighting, water), else 0
};

VshV vsh_post()
{
    VshV v;
    vec4 p = R[12], h1 = uintBitsToFloat(VD(1u));
    uint st;
    if ((p.w == 0.0 || isinf(p.w)) && floatBitsToUint(p.w) < 0x80000000u) p.w = 1.0;   // xf_post
    p.xy *= h1.xy;
    v.pos = vec4(trunc(p.xy * 16.0) * 0.0625, p.z, p.w);                               // nv_snap
    float fz = uintBitsToFloat(VD(6u).x);   // NV2A culls z past SET_CLIP_MAX; depth clamp alone drew it at the far plane
    v.cd = vec3(p.w - 1e-3, (VD(0u).z & 2u) != 0u ? p.z * p.w - h1.z * p.w : 1.0, fz > 0.0 ? fz * p.w - p.z * p.w : 1.0);
    if (any(isnan(v.cd)) || any(isinf(v.cd))) v.cd = vec3(-1.0);   // ponytail: CPU drops the whole triangle
    v.col = vsh_byte(vsh_sat(O[3]));
    v.spec = vsh_byte(vsh_sat(O[4]));
    v.fog = vsh_fog(O[5].x);
    v.r0 = O[9].z;
    for (st = 0u; st < 4u; st++) v.uv[st] = O[9u + st].xy * vsh_tsc(st);
    v.q = vec4(O[9].w, O[10].w, O[11].w, O[12].w);
    for (st = 0u; st < 3u; st++) v.str[st] = O[10u + st].xyz;
    v.nrm = v.wpos = vec3(0.0);
    return v;
}

// nv2a_vsh_run_n's world outputs: rows c[n..n+2] x v1 (normal, lit programs only)
// and x v0 (position). Needs the vertex number vsh_exec ran.
void vsh_world(inout VshV v, uint vid)
{
    uint f = VD(0u).z, wc = VD(2u).w, i;
    vec4 p = vsh_in(vid, 0u), n = vsh_in(vid, 1u);
    if ((f & 24u) == 0u) return;
    for (i = 0u; i < 3u; i++) {
        vec4 m = uintBitsToFloat(VD(VSH_C + wc + i));
        if ((f & 8u) != 0u) v.nrm[i] = m.x * n.x + m.y * n.y + m.z * n.z;
        v.wpos[i] = m.x * p.x + m.y * p.y + m.z * p.z + m.w * p.w;
    }
}
