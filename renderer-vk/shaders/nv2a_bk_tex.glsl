// Filtered sampling for nv2a_bk.frag and nv2a_bk_rc.frag (tex step). uv in texels of
// the ORIGINAL texture, size its size: normalising by it makes a pack of any size line
// up. Wrap/mirror/clamp come from the sampler's address modes (one per NV2A mode pair).
// The sampler carries the stage's own min/mag/mip filter (SET_TEXTURE_FILTER). n = 1
// (default, NV2A has no anisotropy and the game never asks for it): one textureGrad.
// NV2A_TEX_ANISO=n opt-in, as the CPU path's aniso_footprint(): up to n taps spread over the longer
// texel gradient, each with the major gradient shortened by the tap count so the LOD
// follows the minor axis. Call in uniform control flow (derivatives).
vec4 bk_sample(sampler2D t, vec2 uv, vec2 size, uint n)
{
    vec2 c = uv / size, dx = dFdx(c), dy = dFdy(c), ts = vec2(textureSize(t, 0));
    float lx = length(dx * ts), ly = length(dy * ts), hi = max(lx, ly), lo = min(lx, ly);
    vec2 maj = lx >= ly ? dx : dy, mn = lx >= ly ? dy : dx;
    // ponytail: 1e-3 slack, so a 1:1 footprint (hi/lo a rounding over 1) is one tap, not two half-texel-apart
    int taps = hi <= 1e-6 ? 1 : lo <= 1e-6 ? int(n) : int(clamp(ceil(hi / lo - 1e-3), 1.0, float(n)));
    vec4 s = vec4(0.0);
    for (int i = 0; i < taps; i++)
        s += textureGrad(t, c + maj * ((float(i) + 0.5) / float(taps) - 0.5), maj / float(taps), mn);
    return s / float(taps);
}

// Window clip (Nv2aRenderState.wclip, BkPush.wmode): 1 keep pixels inside one of the
// 8 rects, 2 keep pixels outside all; rects in target pixels, x0 | x1 << 16, y0 | y1 << 16,
// ends exclusive. Called after sampling, so the discard leaves derivatives alone.
bool bk_wclip_pass(uint mode, uvec2 r[8])
{
    uvec2 p = uvec2(gl_FragCoord.xy);
    bool in_any = false;
    for (int i = 0; i < 8; i++)
        in_any = in_any || (p.x >= (r[i].x & 0xFFFFu) && p.x < (r[i].x >> 16)
                         && p.y >= (r[i].y & 0xFFFFu) && p.y < (r[i].y >> 16));
    return in_any == (mode == 1u);
}
