/* Crisp text at 4K (hdtext agent, 2026-12-22). All game text is CPU-rasterised by XFONT into the one
 * 512x64 LIN_A4R4G4B4 __TextSurface__ (RE answers sections 1, 11), then drawn as one quad: at 4K each
 * 640x480 texel spreads over ~4.5 screen pixels and the glyphs look soft. text_hd() makes a 4x image of
 * that surface (2048x256, same layout; the renderer normalises coordinates by the guest size, so the
 * quad's UVs are unchanged): Catmull-Rom upscale of the premultiplied channels, then the glyph edges are
 * re-cut (smoothstep around half coverage) for alpha (fill + drop shadow) and for the fill's luminance.
 * Text colour = the most common colour of the opaque bright texels; texels whose colour is not a shade
 * of it (button icons, the token wings) are grouped and their boxes get the plain cubic upscale.
 * Positions, colour, alpha and fades are those of the guest pixels (same image, more texels).
 * In/out: straight 0xAARRGGBB as nv2a_backend_decode_texture writes. NULL: nothing visible (caller keeps
 * the plain decode). ponytail: re-cut from the 1x coverage, not an HD font: corners round by ~1/4 texel. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define THD_S 4
static float thd_ss(float x)            /* smoothstep(0.5-0.18, 0.5+0.18, x) */
{
    float t = (x - 0.32f) / 0.36f;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    return t * t * (3 - 2 * t);
}
static void thd_w(int o, int *i0, float w[4])   /* Catmull-Rom taps i0..i0+3 for output texel o */
{
    float x = (o + 0.5f) / THD_S - 0.5f, f, f2, f3;
    int i = (int)floorf(x);
    f = x - i; f2 = f * f; f3 = f2 * f;
    *i0 = i - 1;
    w[0] = (-f3 + 2 * f2 - f) * 0.5f; w[1] = (3 * f3 - 5 * f2 + 2) * 0.5f;
    w[2] = (-3 * f3 + 4 * f2 + f) * 0.5f; w[3] = (f3 - f2) * 0.5f;
}
static uint32_t *text_hd(const uint32_t *src, int w, int h)
{
    int x, y, k, c, x0 = w, y0 = h, x1 = -1, y1 = -1;
    for (y = 0; y < h; y++) for (x = 0; x < w; x++)
        if (src[y * w + x] >> 24) { if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
    if (x1 < 0) return NULL;
    /* working box: the visible texels + the cubic's 2-texel support */
    x0 = x0 - 2 < 0 ? 0 : x0 - 2; y0 = y0 - 2 < 0 ? 0 : y0 - 2;
    x1 = x1 + 3 > w ? w : x1 + 3; y1 = y1 + 3 > h ? h : y1 + 3;
    int bw = x1 - x0, bh = y1 - y0, n = bw * bh, ow = bw * THD_S, oh = bh * THD_S;
    float *pl = (float *)malloc(sizeof(float) * (size_t)(4 * n + 4 * (size_t)ow * bh));
    uint8_t *bad = (uint8_t *)calloc((size_t)n * 3, 1), *dil = bad + n, *ico = bad + 2 * n;
    uint32_t *out = (uint32_t *)calloc((size_t)w * THD_S * h * THD_S, 4);
    int *stk = (int *)malloc(sizeof(int) * (size_t)n);
    unsigned hist[4096];
    if (!pl || !bad || !out || !stk) { free(pl); free(bad); free(out); free(stk); return NULL; }
    float *P = pl, *H = pl + 4 * n;           /* P: premul R,G,B,A planes (n each); H: horizontal pass */
    float am = 0;
    for (y = 0; y < bh; y++) for (x = 0; x < bw; x++) {
        uint32_t v = src[(y + y0) * w + x + x0];
        float a = (v >> 24) / 255.f;
        int j = y * bw + x;
        for (c = 0; c < 3; c++) P[c * n + j] = ((v >> (16 - 8 * c)) & 255) / 255.f * a;
        P[3 * n + j] = a;
    }
    /* text colour: the most frequent straight colour (4 bits a channel) of visible texels whose straight
       colour is at least half bright (fill and its edges; the black drop shadow and dark icon texels drop out) */
    memset(hist, 0, sizeof hist);
    for (k = 0; k < n; k++) {
        uint32_t v = src[(k / bw + y0) * w + k % bw + x0];
        uint32_t r = (v >> 20) & 15, g2 = (v >> 12) & 15, b2 = (v >> 4) & 15, mx = r > g2 ? r : g2;
        if (b2 > mx) mx = b2;
        if ((v >> 24) && mx >= 8) hist[r << 8 | g2 << 4 | b2]++;
    }
    int best = 0;
    for (k = 1; k < 4096; k++) if (hist[k] > hist[best]) best = k;
    if (!hist[best]) best = 0;       /* no bright texel: dark text (the tutorial's black lines); C = black */
    float cs[3] = { (best >> 8) / 15.f, ((best >> 4) & 15) / 15.f, (best & 15) / 15.f }, cm;
    cm = cs[0] > cs[1] ? cs[0] : cs[1]; if (cs[2] > cm) cm = cs[2];
    float lm, C[3] = { 0, 0, 0 };
    for (c = 0; c < 3 && cm > 0; c++) C[c] = cs[c] / cm;
    /* not a shade of C -> icon; dilate 1, then each 8-connected group's box + 2 */
    for (k = 0; k < n; k++) {
        float l = P[k] > P[n + k] ? P[k] : P[n + k]; if (P[2 * n + k] > l) l = P[2 * n + k];
        for (c = 0; c < 3; c++) if (fabsf(P[c * n + k] - l * C[c]) > 0.12f) bad[k] = 1;
    }
    for (y = 0; y < bh; y++) for (x = 0; x < bw; x++) if (bad[y * bw + x])
        for (k = 0; k < 9; k++) { int yy = y + k / 3 - 1, xx = x + k % 3 - 1;
            if (yy >= 0 && yy < bh && xx >= 0 && xx < bw) dil[yy * bw + xx] = 1; }
    for (k = 0; k < n; k++) if (dil[k] == 1) {
        int sp = 0, gx0 = k % bw, gx1 = gx0, gy0 = k / bw, gy1 = gy0;
        stk[sp++] = k; dil[k] = 2;
        while (sp) {
            int q = stk[--sp], qx = q % bw, qy = q / bw, d;
            gx0 = qx < gx0 ? qx : gx0; gx1 = qx > gx1 ? qx : gx1; gy0 = qy < gy0 ? qy : gy0; gy1 = qy > gy1 ? qy : gy1;
            for (d = 0; d < 9; d++) { int yy = qy + d / 3 - 1, xx = qx + d % 3 - 1;
                if (yy >= 0 && yy < bh && xx >= 0 && xx < bw && dil[yy * bw + xx] == 1) { dil[yy * bw + xx] = 2; stk[sp++] = yy * bw + xx; } }
        }
        for (y = gy0 - 2; y <= gy1 + 2; y++) for (x = gx0 - 2; x <= gx1 + 2; x++)
            if (y >= 0 && y < bh && x >= 0 && x < bw) ico[y * bw + x] = 1;
    }
    /* the text's alpha (a fade can be lower than an icon's): the highest 4-bit alpha level that at least 2% of
       the visible non-icon texels reach (a few icon-edge texels outside the boxes do not count) */
    {
        unsigned ah[16] = { 0 }, vis = 0, cum = 0;
        for (k = 0; k < n; k++) if (!ico[k] && P[3 * n + k] > 0) { ah[(int)(P[3 * n + k] * 15 + 0.5f)]++; vis++; }
        am = 0;
        for (k = 15; k > 0 && !am; k--) { cum += ah[k]; if (cum * 50 >= vis && cum) am = k / 15.f; }
    }
    lm = cm * am;
    /* horizontal pass: H[c][y][x], bh rows x ow, 4 planes (taps clamped at the box edge) */
    int *ti = (int *)malloc(sizeof(int) * 4 * (size_t)(ow > oh ? ow : oh));
    float *tw = (float *)malloc(sizeof(float) * 4 * (size_t)(ow > oh ? ow : oh)), *U = (float *)malloc(sizeof(float) * 4 * (size_t)ow);
    if (!ti || !tw || !U) { free(ti); free(tw); free(U); free(pl); free(bad); free(stk); free(out); return NULL; }
    for (x = 0; x < ow; x++) {
        int i0; thd_w(x, &i0, tw + 4 * x);
        for (k = 0; k < 4; k++) { int xi = i0 + k; ti[4 * x + k] = xi < 0 ? 0 : xi >= bw ? bw - 1 : xi; }
    }
    for (c = 0; c < 4; c++) for (y = 0; y < bh; y++) {
        const float *r = P + c * n + y * bw; float *hr = H + ((size_t)c * bh + y) * ow;
        for (x = 0; x < ow; x++) {
            const int *q = ti + 4 * x; const float *wq = tw + 4 * x;
            hr[x] = r[q[0]] * wq[0] + r[q[1]] * wq[1] + r[q[2]] * wq[2] + r[q[3]] * wq[3];
        }
    }
    /* vertical pass a row at a time (U[c][x]), then the re-cut, written straight into the 4x image */
    for (y = 0; y < oh; y++) {
        int i0, yi[4]; float wt[4];
        thd_w(y, &i0, wt);
        for (k = 0; k < 4; k++) { yi[k] = i0 + k; yi[k] = yi[k] < 0 ? 0 : yi[k] >= bh ? bh - 1 : yi[k]; }
        for (c = 0; c < 4; c++) {
            const float *h0 = H + ((size_t)c * bh + yi[0]) * ow, *h1 = H + ((size_t)c * bh + yi[1]) * ow,
                        *h2 = H + ((size_t)c * bh + yi[2]) * ow, *h3 = H + ((size_t)c * bh + yi[3]) * ow;
            float *u = U + (size_t)c * ow;
            for (x = 0; x < ow; x++) {
                float v = h0[x] * wt[0] + h1[x] * wt[1] + h2[x] * wt[2] + h3[x] * wt[3];
                u[x] = v < 0 ? 0 : v > 1 ? 1 : v;
            }
        }
        const uint8_t *icr = ico + (y / THD_S) * bw;
        uint32_t *orow = out + (size_t)(y + y0 * THD_S) * (w * THD_S) + x0 * THD_S;
        for (x = 0; x < ow; x++) {
            float ua = U[3 * (size_t)ow + x], a, pc[3];
            if (ua < 1.f / 512) continue;
            float ur = U[x], ug = U[(size_t)ow + x], ub = U[2 * (size_t)ow + x];
            if (icr[x / THD_S]) {
                a = ua; pc[0] = ur; pc[1] = ug; pc[2] = ub;
            } else {
                float ul = ur > ug ? ur : ug, f; if (ub > ul) ul = ub;
                a = am > 0 ? am * thd_ss(ua / am) : 0;
                f = lm > 0 ? thd_ss(ul / lm) * lm : 0;
                pc[0] = f * C[0]; pc[1] = f * C[1]; pc[2] = f * C[2];
            }
            if (a < 1.f / 512) continue;
            float ia = 255.f / a;
            uint32_t v = (uint32_t)(a * 255 + 0.5f) << 24;
            for (c = 0; c < 3; c++) { float sv = (pc[c] > a ? a : pc[c]) * ia; v |= (uint32_t)(sv + 0.5f) << (16 - 8 * c); }
            orow[x] = v;
        }
    }
    free(ti); free(tw); free(U);
    free(pl); free(bad); free(stk);
    return out;
}
