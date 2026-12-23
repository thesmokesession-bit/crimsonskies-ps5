/* overlay_draw.c - the overlay layout: phase10-premium/overlay-mockup.html,
 * drawn with signed-distance shapes and text. All coordinates are the
 * mockup's 1920x1080 CSS pixels; a 4K target scales them by 2, an ultrawide
 * one centres the panel and blurs the whole frame. */
#include "overlay_draw.h"
#include "overlay_ui.h"
#include "overlay_font.h"
#include <math.h>
#include <string.h>
#include <stdio.h>

/* ── palette (the mockup's :root) ── */
#define OXBLOOD  0x2c0f13
#define LACQUER  0x1c0a0d
#define CRIMSON  0x9b1f28
#define BRASS    0xc9a24a
#define BRASS_HI 0xecd38c
#define BRASS_LO 0x7a5c22
#define CREAM    0xefe3c4
#define CREAM_DIM 0xb9ab8c
#define INK      0x2a1406
#define PIT      0x120709

#define PANEL_X 290.0f
#define PANEL_Y 110.0f
#define PANEL_W 1340.0f
#define PANEL_H 860.0f

typedef struct {
    OvVertex *v; int n, max;
    float ax, ay, am;      /* local -> target: x' = ax + x*am */
    float alpha;           /* layer opacity */
} B;
static B b;

static uint32_t rgba(uint32_t rgb, float a)
{
    a *= b.alpha;
    if (a < 0) a = 0;
    if (a > 1) a = 1;
    return ((rgb >> 16) & 255) | (rgb & 0xff00) | ((rgb & 255) << 16) | ((uint32_t)(a * 255.0f + 0.5f) << 24);
}
static void vert(float x, float y, float u, float v, uint32_t c, float p0, float p1, float p2, float p3, int kind)
{
    OvVertex *o;
    if (b.n >= b.max) return;
    o = &b.v[b.n++];
    o->x = b.ax + x * b.am; o->y = b.ay + y * b.am; o->u = u; o->v = v; o->col = c;
    o->p[0] = p0; o->p[1] = p1; o->p[2] = p2; o->p[3] = p3; o->kind = (float)kind;
}

/* ── shapes ── */
/* Axis-aligned or rotated (angle, radians, about the centre) rounded rect; ring > 0 draws only
   an inner ring of that width. c[4]: TL TR BR BL colours (a gradient across the box). */
static void rrect4(float cx, float cy, float hw, float hh, float r, float ring, float ang, const uint32_t c[4])
{
    float e = 1.5f / b.am, ca = cosf(ang), sa = sinf(ang);   /* 1.5 target px of AA margin */
    float s = b.am, X = hw + e, Y = hh + e;
    float lx[4] = { -X, X, X, -X }, ly[4] = { -Y, -Y, Y, Y };
    float px[4], py[4];
    int i, idx[6] = { 0, 1, 2, 0, 2, 3 };
    for (i = 0; i < 4; i++) { px[i] = cx + lx[i] * ca - ly[i] * sa; py[i] = cy + lx[i] * sa + ly[i] * ca; }
    for (i = 0; i < 6; i++) {
        int k = idx[i];
        vert(px[k], py[k], lx[k] * s, ly[k] * s, c[k], hw * s, hh * s, r * s, ring * s, 2);
    }
}
static void rrect(float x, float y, float w, float h, float r, uint32_t c)
{
    uint32_t cc[4] = { c, c, c, c };
    rrect4(x + w / 2, y + h / 2, w / 2, h / 2, r, 0, 0, cc);
}
static void rrect_v(float x, float y, float w, float h, float r, uint32_t top, uint32_t bot)
{
    uint32_t cc[4] = { top, top, bot, bot };
    rrect4(x + w / 2, y + h / 2, w / 2, h / 2, r, 0, 0, cc);
}
static void ring(float cx, float cy, float rad, float width, uint32_t c)
{
    uint32_t cc[4] = { c, c, c, c };
    rrect4(cx, cy, rad, rad, rad, width, 0, cc);
}
static void circle(float cx, float cy, float rad, uint32_t c)
{
    uint32_t cc[4] = { c, c, c, c };
    rrect4(cx, cy, rad, rad, rad, 0, 0, cc);
}
/* a line with round caps (a rotated capsule) */
static void line2(float x0, float y0, float x1, float y1, float wd, uint32_t c0, uint32_t c1)
{
    float dx = x1 - x0, dy = y1 - y0, len = sqrtf(dx * dx + dy * dy);
    uint32_t cc[4] = { c0, c1, c1, c0 };
    if (len <= 0) return;
    rrect4((x0 + x1) / 2, (y0 + y1) / 2, len / 2 + wd / 2, wd / 2, wd / 2, 0, atan2f(dy, dx), cc);
}
static void line(float x0, float y0, float x1, float y1, float wd, uint32_t c) { line2(x0, y0, x1, y1, wd, c, c); }
static void diamond(float cx, float cy, float half, uint32_t c)   /* a square turned 45 degrees, half = its half side */
{
    uint32_t cc[4] = { c, c, c, c };
    rrect4(cx, cy, half, half, 0, 0, 0.78539816f, cc);
}
/* triangle; aa bit i smooths the edge opposite vertex i */
static void tri(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t c0, uint32_t c1, uint32_t c2, int aa)
{
    float xs[3] = { x0, x1, x2 }, ys[3] = { y0, y1, y2 }, h[3];
    uint32_t cs[3] = { c0, c1, c2 };
    int i;
    float area = fabsf((x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0));
    for (i = 0; i < 3; i++) {
        float ex = xs[(i + 2) % 3] - xs[(i + 1) % 3], ey = ys[(i + 2) % 3] - ys[(i + 1) % 3];
        float el = sqrtf(ex * ex + ey * ey);
        h[i] = (aa >> i & 1) && el > 0 ? area / el * b.am : 1e5f;   /* vertex i's distance to its opposite edge */
    }
    for (i = 0; i < 3; i++)
        vert(xs[i], ys[i], 0, 0, cs[i], i == 0 ? h[0] : (h[0] > 1e4f ? 1e5f : 0),
             i == 1 ? h[1] : (h[1] > 1e4f ? 1e5f : 0), i == 2 ? h[2] : (h[2] > 1e4f ? 1e5f : 0), 0, 3);
}
static void quad4(float x, float y, float w, float h, uint32_t tl, uint32_t tr, uint32_t br, uint32_t bl)
{
    vert(x, y, 0, 0, tl, 0, 0, 0, 0, 0); vert(x + w, y, 0, 0, tr, 0, 0, 0, 0, 0); vert(x + w, y + h, 0, 0, br, 0, 0, 0, 0, 0);
    vert(x, y, 0, 0, tl, 0, 0, 0, 0, 0); vert(x + w, y + h, 0, 0, br, 0, 0, 0, 0, 0); vert(x, y + h, 0, 0, bl, 0, 0, 0, 0, 0);
}
static void soft_ellipse(float cx, float cy, float rx, float ry, float y0, float y1, float edge, uint32_t c)
{
    /* the part y0..y1 of an ellipse, alpha c.a at the centre to 0 at `edge` of the radius */
    float u0 = (y0 - cy) / ry, u1 = (y1 - cy) / ry;
    vert(cx - rx, y0, -1, u0, c, edge, 0, 0, 0, 5); vert(cx + rx, y0, 1, u0, c, edge, 0, 0, 0, 5); vert(cx + rx, y1, 1, u1, c, edge, 0, 0, 0, 5);
    vert(cx - rx, y0, -1, u0, c, edge, 0, 0, 0, 5); vert(cx + rx, y1, 1, u1, c, edge, 0, 0, 0, 5); vert(cx - rx, y1, -1, u1, c, edge, 0, 0, 0, 5);
}

/* ── text ── */
enum { F_DECO, F_BODY, F_BOLD };
static int8_t s_kern[OV_NFONTS][OV_NGLYPHS][OV_NGLYPHS];
static int s_kern_ready;
static void kern_init(void)
{
    const OvKern *k;
    if (s_kern_ready) return;
    for (k = ov_kern; k->font != 255; k++) s_kern[k->font][k->a][k->b] = k->kern;
    s_kern_ready = 1;
}
static int next_glyph(const char **s)   /* UTF-8 -> glyph index, -1 at the end */
{
    const unsigned char *p = (const unsigned char *)*s;
    unsigned cp;
    if (!*p) return -1;
    if (*p < 0x80) { cp = *p; *s += 1; }
    else if ((*p & 0xE0) == 0xC0) { cp = (unsigned)(p[0] & 31) << 6 | (p[1] & 63); *s += 2; }
    else { cp = (unsigned)(p[0] & 15) << 12 | (unsigned)(p[1] & 63) << 6 | (p[2] & 63); *s += 3; }
    if (cp >= 32 && cp < 127) return (int)cp - 32;
    for (int i = 0; i < OV_NGLYPHS - 95; i++) if ((unsigned)ov_font_extra_cp[i] == cp) return 95 + i;
    return '?' - 32;
}
static float text_w(int f, float size, float track, const char *s)
{
    const OvFontData *fd = &ov_fonts[f];
    float k = size / fd->px, w = 0;
    int g, prev = -1;
    kern_init();
    while ((g = next_glyph(&s)) >= 0) {
        if (prev >= 0) w += s_kern[f][prev][g] * k + track;
        w += fd->g[g].adv * k;
        prev = g;
    }
    return w;
}
/* baseline of a line box of height lh at top (CSS: half-leading above) */
static float base_in(int f, float size, float top, float lh)
{
    const OvFontData *fd = &ov_fonts[f];
    float a = fd->ascent / fd->px * size, d = -fd->descent / fd->px * size;
    return top + (lh - (a + d)) / 2 + a;
}
/* align: 0 left, 1 centre, 2 right of x */
static float text(int f, float size, float x, float base, const char *s, uint32_t rgb, float a, int align, float track, float weight)
{
    const OvFontData *fd = &ov_fonts[f];
    float k = size / fd->px, w = text_w(f, size, track, s), sdf = k * b.am * fd->spread * 255.0f / 128.0f;
    uint32_t c = rgba(rgb, a);
    int g, prev = -1;
    x -= align == 1 ? w / 2 : align == 2 ? w : 0;
#ifdef OV_NEG_TEXT_SHIFT   /* negative control: every label 1 px off */
    x += 1;
#endif
    while ((g = next_glyph(&s)) >= 0) {
        const OvGlyph *gl = &fd->g[g];
        if (prev >= 0) x += s_kern[f][prev][g] * k + track;
        if (gl->w) {
            float x0 = x + gl->xoff * k, y0 = base + gl->yoff * k, x1 = x0 + gl->w * k, y1 = y0 + gl->h * k;
            float u0 = (float)gl->x / OV_ATLAS_W, v0 = (float)gl->y / OV_ATLAS_H;
            float u1 = (float)(gl->x + gl->w) / OV_ATLAS_W, v1 = (float)(gl->y + gl->h) / OV_ATLAS_H;
            vert(x0, y0, u0, v0, c, sdf, weight, 0, 0, 1); vert(x1, y0, u1, v0, c, sdf, weight, 0, 0, 1); vert(x1, y1, u1, v1, c, sdf, weight, 0, 0, 1);
            vert(x0, y0, u0, v0, c, sdf, weight, 0, 0, 1); vert(x1, y1, u1, v1, c, sdf, weight, 0, 0, 1); vert(x0, y1, u0, v1, c, sdf, weight, 0, 0, 1);
        }
        x += gl->adv * k;
        prev = g;
    }
    return w;
}
/* word-wrapped paragraph; returns the height used */
static float para(int f, float size, float lh, float x, float top, float width, const char *s, uint32_t rgb, float a, int align)
{
    char line[256], word[128];
    float y = top;
    int ln = 0;
    line[0] = 0;
    while (*s) {
        int wl = 0;
        while (*s == ' ') s++;
        while (*s && *s != ' ' && wl < 127) word[wl++] = *s++;
        word[wl] = 0;
        if (!wl) break;
        char trial[256];
        snprintf(trial, sizeof trial, "%s%s%s", line, ln ? " " : "", word);
        if (ln && text_w(f, size, 0, trial) > width) {
            text(f, size, align == 1 ? x + width / 2 : x, base_in(f, size, y, lh), line, rgb, a, align, 0, 0);
            y += lh;
            snprintf(line, sizeof line, "%s", word);
        } else snprintf(line, sizeof line, "%s", trial);
        ln = 1;
    }
    if (ln) { text(f, size, align == 1 ? x + width / 2 : x, base_in(f, size, y, lh), line, rgb, a, align, 0, 0); y += lh; }
    return y - top;
}

/* ── button glyphs (drawn here: simple geometric shapes) ── */
typedef enum { G_OK, G_BACK, G_RESET, G_TL, G_TR, G_MOVE, G_OPEN } GlyphId;
static float key_w(const char *t) { return strlen(t) > 1 && (unsigned char)t[0] < 0x80 ? 20 + (float)strlen(t) * 9 : 34; }
static float keycap(float x, float y, const char *t)   /* y = top; 34 high */
{
    float w = key_w(t);
    rrect(x + 1, y + 1, w - 2, 32, 6, rgba(CREAM, 1));
    rrect(x + 1, y + 1, w - 2, 28, 6, rgba(BRASS_LO, 1));
    rrect(x + 2, y + 2, w - 4, 26, 5, rgba(0xf8f0db, 1));
    text(F_BOLD, (unsigned char)t[0] >= 0x80 ? 20 : 15, x + w / 2, y + 20.5f, t, INK, 1, 1, 0, 0);
    return w;
}
static void disc(float x, float y, uint32_t rim, uint32_t fill)   /* the round button body, 34 x 34 at x,y */
{
    circle(x + 17, y + 17, 16.25f, rgba(rim, 1));
    circle(x + 17, y + 17, 14.75f, rgba(fill, 1));
}
/* Button art shared with the in-game prompts (phase10-premium/prompts/make_prompts.py):
   PS dark disc + coloured symbol, Xbox coloured disc + light letter, shoulders dark pills. */
#define PS_RIM 0x0e1013
#define PS_FILL 0x22262b
static float pill(float x, float y, const char *t)   /* 44 x 30 at x, y+2 */
{
    rrect(x + 0.25f, y + 2.25f, 43.5f, 29.5f, 9.75f, rgba(0x5a5e62, 1));
    rrect(x + 1.75f, y + 3.75f, 40.5f, 26.5f, 8.25f, rgba(0x181c20, 1));
    text(F_BOLD, 14, x + 22, y + 2 + 20.5f, t, 0xeeeaee, 1, 1, 0, 0);
    return 44;
}
static float glyph(GlyphId id, OvGlyphs gs, float x, float y)   /* y = top of a 34 px slot; returns the width */
{
    static const char *const kb[] = { "Enter", "Esc", "R", "Q", "E", "", "F1" };
    if (gs == OV_GLYPH_KB) {
        if (id == G_MOVE) { keycap(x, y, "\xE2\x80\xB9"); keycap(x + 37, y, "\xE2\x80\xBA"); return 71; }
        return keycap(x, y, kb[id]);
    }
    if (id == G_TL) return pill(x, y, gs == OV_GLYPH_PS ? "L1" : "LB");
    if (id == G_TR) return pill(x, y, gs == OV_GLYPH_PS ? "R1" : "RB");
    if (id == G_MOVE) {   /* D-pad: a plus with four arrows */
        float c = 17;
        rrect(x + 12.25f, y + 2.25f, 9.5f, 29.5f, 1, rgba(BRASS, 1));
        rrect(x + 2.25f, y + 12.25f, 29.5f, 9.5f, 1, rgba(BRASS, 1));
        rrect(x + 13.75f, y + 3.75f, 6.5f, 26.5f, 0, rgba(PIT, 1));
        rrect(x + 3.75f, y + 13.75f, 26.5f, 6.5f, 0, rgba(PIT, 1));
        uint32_t g = rgba(BRASS_HI, 1);
        tri(x + c, y + 6, x + 20, y + 10, x + 14, y + 10, g, g, g, 7);
        tri(x + c, y + 28, x + 14, y + 24, x + 20, y + 24, g, g, g, 7);
        tri(x + 6, y + c, x + 10, y + 14, x + 10, y + 20, g, g, g, 7);
        tri(x + 28, y + c, x + 24, y + 20, x + 24, y + 14, g, g, g, 7);
        return 34;
    }
    if (id == G_OPEN) {
        if (gs == OV_GLYPH_PS) {   /* touchpad */
            rrect(x, y + 6, 44, 22, 5, rgba(BRASS, 1));
            rrect(x + 1.5f, y + 7.5f, 41, 19, 3.5f, rgba(PIT, 1));
            line(x + 22, y + 10, x + 22, y + 24, 1.2f, rgba(BRASS_HI, 0.8f));
            return 44;
        }
        disc(x, y, BRASS, PIT); ring(x + 17, y + 17, 9, 2.2f, rgba(BRASS_HI, 1)); circle(x + 17, y + 17, 3, rgba(BRASS_HI, 1));
        return 34;
    }
    if (gs == OV_GLYPH_PS) {
        disc(x, y, PS_RIM, PS_FILL);
        if (id == G_OK) { line(x + 11, y + 11, x + 23, y + 23, 2.4f, rgba(0x8fb0ec, 1)); line(x + 23, y + 11, x + 11, y + 23, 2.4f, rgba(0x8fb0ec, 1)); }
        if (id == G_BACK) ring(x + 17, y + 17, 7.7f, 2.4f, rgba(0xf0645a, 1));
        if (id == G_RESET) {
            uint32_t c = rgba(0x4cc6a4, 1);
            line(x + 17, y + 10, x + 24.5f, y + 23, 2.2f, c); line(x + 24.5f, y + 23, x + 9.5f, y + 23, 2.2f, c); line(x + 9.5f, y + 23, x + 17, y + 10, 2.2f, c);
        }
        return 34;
    }
    {
        static const char *const l[] = { "A", "B", "Y" };
        static const uint32_t rim[] = { 0x173f0c, 0x5a0e0a, 0x6a5006 }, fill[] = { 0x31801a, 0xb01e18, 0xe0b018 };
        disc(x, y, rim[id], fill[id]);
        text(F_BOLD, 17, x + 17, y + 23.5f, l[id], 0xece6ec, 1, 1, 0, 0.35f);
    }
    return 34;
}
static float glyph_w(GlyphId id, OvGlyphs gs)
{
    if (gs == OV_GLYPH_KB) { static const char *const kb[] = { "Enter", "Esc", "R", "Q", "E", "", "F1" }; return id == G_MOVE ? 71 : key_w(kb[id]); }
    if (id == G_TL || id == G_TR) return 44;
    if (id == G_OPEN && gs == OV_GLYPH_PS) return 44;
    return 34;
}

/* ── the gauge (card-local, its 360x360 box at gx, gy) ── */
static void gauge(float gx, float gy, float needle01, const char *val)
{
    const float cx = gx + 180, cy = gy + 180;
    uint32_t bz[4] = { rgba(0xf1d991, 1), rgba(0xb88f3a, 1), rgba(0x5e4317, 1), rgba(0xb88f3a, 1) };
    uint32_t face[4] = { rgba(0xefe2c2, 1), rgba(0xefe2c2, 1), rgba(0xd8c79f, 1), rgba(0xd8c79f, 1) };
    rrect4(cx, cy, 176, 176, 176, 0, 0, bz);
    circle(cx, cy, 162, rgba(INK, 1));
    rrect4(cx, cy, 156, 156, 156, 0, 0, face);
    soft_ellipse(cx, cy - 28, 150, 150, cy - 156, cy + 122, 1.0f, rgba(0xf6edd6, 0.7f));
    for (int i = 0; i <= 40; i++) {
        float a = (-120 + i * 6) * 3.14159265f / 180, sn = sinf(a), cs = cosf(a);
        int maj = i % 4 == 0;
        float r1 = maj ? 122 : 132, r2 = 146;
        line(cx + r1 * sn, cy - r1 * cs, cx + r2 * sn, cy - r2 * cs, maj ? 3 : 1.3f, rgba(INK, 1));
        if (maj) {
            char n[4];
            snprintf(n, sizeof n, "%d", i / 4);
            text(F_DECO, 21, cx + 102 * sn, cy - 102 * cs + 7, n, INK, 1, 1, 0, 0);
        }
    }
    for (int i = 0; i < 12; i++) {   /* the red arc, 84..120 degrees */
        float a0 = (84 + i * 3) * 3.14159265f / 180, a1 = (84 + (i + 1) * 3) * 3.14159265f / 180;
        line(cx + 146 * sinf(a0), cy - 146 * cosf(a0), cx + 146 * sinf(a1), cy - 146 * cosf(a1), 7, rgba(CRIMSON, 1));
    }
    {
        char v[40];
        snprintf(v, sizeof v, "%s", val);
        if (strlen(v) > 18) { v[17] = 0; strcat(v, "\xE2\x80\xA6"); }
        text(F_BOLD, 22, cx, gy + 300, v, INK, 1, 1, 0, 0.3f);
    }
    {
        float ang = (needle01 < 0 ? -120 : -120 + 240 * needle01) * 3.14159265f / 180;
        float cs = cosf(ang), sn = sinf(ang);
        /* kite (180,52) (188,182) (180,214) (172,182), rotated about the hub */
#define RX(x, y) (cx + ((x) - 180) * cs - ((y) - 180) * sn)
#define RY(x, y) (cy + ((x) - 180) * sn + ((y) - 180) * cs)
        uint32_t c = rgba(CRIMSON, 1);
        tri(RX(180, 52), RY(180, 52), RX(188, 182), RY(188, 182), RX(180, 214), RY(180, 214), c, c, c, 1 | 4);
        tri(RX(180, 52), RY(180, 52), RX(180, 214), RY(180, 214), RX(172, 182), RY(172, 182), c, c, c, 1 | 2);
#undef RX
#undef RY
    }
    rrect4(cx, cy, 15, 15, 15, 0, 0, bz);
    circle(cx, cy, 5, rgba(INK, 1));
}

/* ── controls on a row: right edge at xr, vertical centre cy ── */
static void row_control(const OvState *s, const OvRow *r, float xr, float cy, double now)
{
    char buf[48];
    int v = s->val[r->s];
    const char *vt = ov_value_text(r, buf, sizeof buf);
    if (r->kind == R_SEG) {
        float w[8], tot = 8, x;
        for (int i = 0; i < r->nopts; i++) { w[i] = text_w(F_BOLD, 19, 0, r->opts[i]) + 32; tot += w[i] + (i ? 2 : 0); }
        x = xr - tot;
        rrect(x, cy - 20, tot, 40, 20, rgba(BRASS_LO, 1));
        rrect(x + 1, cy - 19, tot - 2, 38, 19, rgba(LACQUER, 1));
        x += 4;
        for (int i = 0; i < r->nopts; i++) {
            if (i == v) rrect_v(x, cy - 16, w[i], 32, 16, rgba(BRASS_HI, 1), rgba(BRASS, 1));
            text(F_BOLD, 19, x + w[i] / 2, cy + 2 + 6.5f, r->opts[i], i == v ? 0x2a1406 : CREAM_DIM, 1, 1, 0, 0);
            x += w[i] + 2;
        }
    } else if (r->kind == R_SEL) {
        float bw = text_w(F_BOLD, 22, 0, vt), mid;
        if (bw < 220) bw = 220;
        mid = xr - 10 - 14 - bw / 2;
        text(F_BOLD, 22, mid, cy + 2 + 8, vt, BRASS_HI, 1, 1, 0, 0);
        {
            float xl = mid - bw / 2 - 14 - 10, xrr = xr - 10;
            uint32_t cl = rgba(BRASS, v == 0 ? 0.18f : 0.9f), cr = rgba(BRASS, v == r->nopts - 1 ? 0.18f : 0.9f);
            tri(xl, cy + 2, xl + 10, cy + 2 - 7, xl + 10, cy + 2 + 7, cl, cl, cl, 7);
            tri(xrr + 10, cy + 2, xrr, cy + 2 + 7, xrr, cy + 2 - 7, cr, cr, cr, 7);
        }
    } else if (r->kind == R_TOG) {
        float k = ov_tw(&s->knob[r->s], now), x = xr - 64;
        uint32_t off = 0x140608, on = CRIMSON;
        rrect(x, cy - 15 + 2, 64, 30, 15, rgba(BRASS_LO, 1));
        rrect(x + 1, cy - 14 + 2, 62, 28, 14, rgba(k > 0.5f ? on : off, 1));
        {   /* brass knob with a highlight */
            float kx = x + 3 + 11 + 34 * (k < 0 ? 0 : k > 1.2f ? 1.2f : k), ky = cy + 2;
            uint32_t kn[4] = { rgba(0xf6e6b3, 1), rgba(BRASS, 1), rgba(BRASS_LO, 1), rgba(BRASS, 1) };
            rrect4(kx, ky, 11, 11, 11, 0, 0, kn);
        }
        text(F_BOLD, 22, x - 12, cy + 2 + 8, v ? "On" : "Off", BRASS_HI, 1, 2, 0, 0);
    } else if (r->kind == R_SL) {
        float p = (float)(v - r->min) / (float)(r->max - r->min), tx = xr - 110 - 16 - 250, ty = cy + 2 - 3;
        text(F_BOLD, 22, xr, cy + 2 + 8, vt, BRASS_HI, 1, 2, 0, 0);
        rrect(tx, ty, 250, 6, 3, rgba(BRASS_LO, 1));
        rrect(tx + 1, ty + 1, 248, 4, 2, rgba(0x140608, 1));
        if (p > 0) {
            uint32_t f[4] = { rgba(CRIMSON, 1), rgba(0xc84a3c, 1), rgba(0xc84a3c, 1), rgba(CRIMSON, 1) };
            rrect4(tx + 125 * p, ty + 3, 125 * p, 3, 3, 0, 0, f);
        }
        {
            uint32_t th[4] = { rgba(BRASS_HI, 1), rgba(BRASS, 1), rgba(BRASS_LO, 1), rgba(BRASS, 1) };
            diamond(tx + 250 * p, ty + 3, 9.0f, rgba(LACQUER, 1));
            rrect4(tx + 250 * p, ty + 3, 7, 7, 0, 0, 0.78539816f, th);
        }
    } else if (r->kind == R_ACT) {
        int avail = s->avail[r->s];
        float w = 0;
        if (avail) {
            uint32_t c = rgba(BRASS_HI, 1);
            tri(xr, cy + 2, xr - 8, cy + 2 - 5, xr - 8, cy + 2 + 5, c, c, c, 7);
            w = 20;
        }
        text(F_BODY, 20, xr - w, cy + 2 + 7, vt, avail ? BRASS_HI : CREAM_DIM, 1, 2, 0, 0.25f);
    }
}

/* ── the panel ── */
static const float k_px[8] = { 28, PANEL_W - 28, PANEL_W, PANEL_W, PANEL_W - 28, 28, 0, 0 };
static const float k_py[8] = { 0, 0, 28, PANEL_H - 28, PANEL_H, PANEL_H, PANEL_H - 28, 28 };

static uint32_t mix_rgb(uint32_t a, uint32_t c, float t)
{
    int r = (int)(((a >> 16) & 255) * (1 - t) + ((c >> 16) & 255) * t + 0.5f);
    int g = (int)(((a >> 8) & 255) * (1 - t) + ((c >> 8) & 255) * t + 0.5f);
    int bb = (int)((a & 255) * (1 - t) + (c & 255) * t + 0.5f);
    return (uint32_t)(r << 16 | g << 8 | bb);
}

/* distance along (dx,dy) from (x,y) inside the body to its chamfered outline */
static float ray_exit(float x, float y, float dx, float dy)
{
    float best = 3000;
    for (int i = 0; i < 8; i++) {
        int j = (i + 1) % 8;
        float ex = k_px[j] - k_px[i], ey = k_py[j] - k_py[i], den = dx * ey - dy * ex;
        if (fabsf(den) < 1e-6f) continue;
        float t = ((k_px[i] - x) * ey - (k_py[i] - y) * ex) / den, u = ((k_px[i] - x) * dy - (k_py[i] - y) * dx) / den;
        if (t > 0.5f && u >= -1e-4f && u <= 1.0001f && t < best) best = t;
    }
    return best;
}

static void panel_body(void)
{
    const float cx = PANEL_W / 2, cy = PANEL_H / 2;
    int i;
    for (i = 0; i < 8; i++) {   /* the chamfered body, a fan; only the rim is smoothed */
        int j = (i + 1) % 8;
        tri(cx, cy, k_px[i], k_py[i], k_px[j], k_py[j], rgba(mix_rgb(OXBLOOD, LACQUER, 0.5f), 1),
            rgba(mix_rgb(OXBLOOD, LACQUER, k_py[i] / PANEL_H), 1), rgba(mix_rgb(OXBLOOD, LACQUER, k_py[j] / PANEL_H), 1), 1);
    }
    /* crimson glow from the top edge */
    soft_ellipse(cx, 0, PANEL_W * 0.45f, PANEL_H * 0.6f, 0, PANEL_H * 0.6f, 0.7f, rgba(CRIMSON, 0.38f));
    /* sunburst: a 2-degree ray every 6 degrees from the top centre (repeating-conic-gradient) */
    for (i = 0; i < 60; i++) {
        float a0 = (270 + i * 6) * 3.14159265f / 180, a1 = a0 + 2 * 3.14159265f / 180;
        float d0x = sinf(a0), d0y = -cosf(a0), d1x = sinf(a1), d1y = -cosf(a1), t0, t1;
        if (d0y <= 0.001f && d1y <= 0.001f) continue;
        t0 = ray_exit(cx, 0, d0x, d0y); t1 = ray_exit(cx, 0, d1x, d1y);   /* clipped to the chamfered body */
        {
            uint32_t c = rgba(BRASS, 0.045f);
            tri(cx, 0, cx + d0x * t0, d0y * t0, cx + d1x * t1, d1y * t1, c, c, c, 0);
        }
    }
    /* inset shadow along the straight edges */
    quad4(28, 0, PANEL_W - 56, 90, rgba(0, 0.3f), rgba(0, 0.3f), rgba(0, 0), rgba(0, 0));
    quad4(28, PANEL_H - 90, PANEL_W - 56, 90, rgba(0, 0), rgba(0, 0), rgba(0, 0.3f), rgba(0, 0.3f));
    quad4(0, 28, 90, PANEL_H - 56, rgba(0, 0.3f), rgba(0, 0), rgba(0, 0), rgba(0, 0.3f));
    quad4(PANEL_W - 90, 28, 90, PANEL_H - 56, rgba(0, 0), rgba(0, 0.3f), rgba(0, 0.3f), rgba(0, 0));
}

static void panel_trim(void)
{
    int i;
    for (i = 0; i < 8; i++) {   /* outer brass rule, gradient by height */
        int j = (i + 1) % 8;
        float y0 = k_py[i] / PANEL_H, y1 = k_py[j] / PANEL_H;
        uint32_t c0 = y0 < 0.5f ? mix_rgb(BRASS_HI, BRASS, y0 * 2) : mix_rgb(BRASS, BRASS_LO, y0 * 2 - 1);
        uint32_t c1 = y1 < 0.5f ? mix_rgb(BRASS_HI, BRASS, y1 * 2) : mix_rgb(BRASS, BRASS_LO, y1 * 2 - 1);
        float ix0 = k_px[i] < PANEL_W / 2 ? k_px[i] + 1 : k_px[i] - 1, iy0 = k_py[i] < PANEL_H / 2 ? k_py[i] + 1 : k_py[i] - 1;
        float ix1 = k_px[j] < PANEL_W / 2 ? k_px[j] + 1 : k_px[j] - 1, iy1 = k_py[j] < PANEL_H / 2 ? k_py[j] + 1 : k_py[j] - 1;
        line2(ix0, iy0, ix1, iy1, 2, rgba(c0, 1), rgba(c1, 1));
    }
    {   /* inner rule, 9 px in */
        static const float px[8] = { 36, PANEL_W - 36, PANEL_W - 10, PANEL_W - 10, PANEL_W - 36, 36, 10, 10 };
        static const float py[8] = { 10, 10, 36, PANEL_H - 36, PANEL_H - 10, PANEL_H - 10, PANEL_H - 36, 36 };
        for (i = 0; i < 8; i++) line(px[i], py[i], px[(i + 1) % 8], py[(i + 1) % 8], 1, rgba(BRASS, 0.45f));
    }
    {   /* the fan crest at the top centre */
        static const float fx[] = { 600, 620, 640, 700, 720, 740 };
        line(670, 0, 670, 22, 1, rgba(BRASS, 0.55f));
        for (i = 0; i < 6; i++) line(670, 22, fx[i], 0, 1, rgba(BRASS, 0.55f));
        diamond(670, 22, 4.25f, rgba(BRASS, 1));
    }
    line(306, 63, 380, 63, 1.5f, rgba(BRASS, 1)); line(960, 63, 1034, 63, 1.5f, rgba(BRASS, 1));
    diamond(301, 63, 3.5f, rgba(BRASS, 1)); diamond(1039, 63, 3.5f, rgba(BRASS, 1));
    line(60, 196, 1280, 196, 1, rgba(BRASS, 0.35f));
    line(60, 780, 1280, 780, 1, rgba(BRASS, 0.35f));
    circle(40, 40, 3, rgba(BRASS, 1)); circle(1300, 40, 3, rgba(BRASS, 1));
    circle(40, 820, 3, rgba(BRASS, 1)); circle(1300, 820, 3, rgba(BRASS, 1));
}

static float tab_x[OV_NTABS], tab_w[OV_NTABS];
static void tabs(const OvState *s, double now)
{
    float tot = 0, x;
    int i;
    for (i = 0; i < OV_NTABS; i++) { tab_w[i] = text_w(F_BODY, 24, 0, ov_tabs[i].name) + 44; tot += tab_w[i] + (i ? 6 : 0); }
    x = PANEL_W / 2 - tot / 2;
    for (i = 0; i < OV_NTABS; i++) {
        tab_x[i] = x;
        text(F_BODY, 24, x + tab_w[i] / 2, 132 + base_in(F_BODY, 24, 10, 24 * 1.25f) + 3, ov_tabs[i].name,
             i == s->tab ? BRASS_HI : CREAM_DIM, 1, 1, 0, 0.2f);
        x += tab_w[i] + 6;
    }
    {   /* ink under the active tab, sliding between tabs */
        float t = ov_tw(&s->ink_x, now), f = t - floorf(t);
        int a = (int)floorf(t), c = a + 1 < OV_NTABS ? a + 1 : a;
        float ix = tab_x[a] + (tab_x[c] - tab_x[a]) * f + 14, iw = tab_w[a] + (tab_w[c] - tab_w[a]) * f - 28;
        uint32_t cl = rgba(BRASS_HI, 0), cm = rgba(BRASS_HI, 1);
        quad4(ix, 132 + 46, iw / 2, 3, cl, cm, cm, cl);
        quad4(ix + iw / 2, 132 + 46, iw / 2, 3, cm, cl, cl, cm);
        diamond(ix + iw / 2, 132 + 46 + 1, 4, rgba(BRASS_HI, 1));
    }
    glyph(G_TL, s->glyph, 60, 132 + 8);
    glyph(G_TR, s->glyph, PANEL_W - 60 - glyph_w(G_TR, s->glyph), 132 + 8);
}

static void list(const OvState *s, double now)
{
    const float lx = 56, ly = 212;
    const OvTab *t = &ov_tabs[s->tab];
    float fy = ov_tw(&s->focus_y, now) * 54, pulse = ov_tw(&s->pulse, now);
    int i;
    /* focus bar */
    {
        float y = ly + fy;
        uint32_t a = rgba(BRASS, 0.26f + 0.25f * pulse), m = rgba(BRASS, 0.07f), z = rgba(BRASS, 0);
        quad4(lx, y + 3, 730 * 0.7f, 48, a, m, m, a);
        quad4(lx + 730 * 0.7f, y + 3, 730 * 0.3f, 48, m, z, z, m);
        line(lx, y + 3.5f, lx + 730, y + 3.5f, 1, rgba(BRASS_HI, 0.35f));
        line(lx, y + 50.5f, lx + 730, y + 50.5f, 1, rgba(BRASS_HI, 0.18f));
        quad4(lx, y + 3, 5, 48, rgba(BRASS_HI, 1), rgba(BRASS_HI, 1), rgba(BRASS_LO, 1), rgba(BRASS_LO, 1));
        diamond(lx + 17, y + 27, 5, rgba(BRASS_HI, 1));
    }
    if (s->sub) {
        const char *title = s->sub == OV_SUB_REMAP ? "Remap buttons" : "Mission select";
        char crumb[64];
        snprintf(crumb, sizeof crumb, "%s \xE2\x80\xBA %s", t->name, title);
        text(F_BODY, 24, lx + 28, ly + 27 + 2 + 8, crumb, BRASS, 1, 0, 0, 0);
        int n = s->sub == OV_SUB_REMAP ? OV_NCTRL : s->nmissions, first = ov_sub_first();
        for (i = first; i < n && i < first + OV_SUB_VISIBLE; i++) {
            float cy = ly + (i - first + 1) * 54 + 27;
            const char *lab = s->sub == OV_SUB_REMAP ? ov_ctrl_label[i] : s->missions[i];
            text(F_BODY, 22, lx + 50, cy + 2 + 7.5f, lab, CREAM_DIM, 1, 0, 0, 0);
            if (s->sub == OV_SUB_REMAP)
                text(F_BOLD, 22, lx + 706, cy + 2 + 8, ov_src_label(s->bind[i], s->glyph), BRASS_HI, 1, 2, 0, 0);
            else
                text(F_BODY, 20, lx + 706, cy + 2 + 7, "Start here", BRASS_HI, 1, 2, 0, 0);
        }
        {   /* more above / below */
            uint32_t c = rgba(BRASS, 0.8f);
            if (first > 0) tri(lx + 365, ly + 54 + 2, lx + 371, ly + 54 + 9, lx + 359, ly + 54 + 9, c, c, c, 7);
            if (first + OV_SUB_VISIBLE < n) tri(lx + 365, ly + 552 - 2, lx + 359, ly + 552 - 9, lx + 371, ly + 552 - 9, c, c, c, 7);
        }
        return;
    }
    for (i = 0; i < t->n; i++) {
        const OvRow *r = &t->rows[i];
        float cy = ly + i * 54 + 27, a = ov_row_enabled(r) ? 1 : 0.35f;
        float save = b.alpha;
        b.alpha *= a;
        text(F_BODY, r->kind == R_PAGE ? 23 : 24, lx + 28, cy + 2 + 8, r->lab, CREAM, 1, 0, 0, 0);
        if (r->kind != R_PAGE) row_control(s, r, lx + 706, cy, now);
        b.alpha = save;
    }
}

static void card(const OvState *s, double now)
{
    const float x = 830, y = 206, w = 454, h = 558;
    const OvRow *r = ov_focused_row();
    char buf[48];
    rrect_v(x, y, w, h, 6, rgba(0, 0.28f), rgba(0, 0.12f));
    {
        uint32_t c = rgba(BRASS, 0.28f), cc[4] = { c, c, c, c };
        rrect4(x + w / 2, y + h / 2, w / 2, h / 2, 6, 1, 0, cc);
    }
    if (!s->sub && r && r->kind == R_PAGE) {   /* the reading pane: Codex, Credits */
        float ty = y + 38;
        ty += para(F_DECO, 34, 34 * 1.15f, x + 40, ty, w - 80, r->lab, CREAM, 1, 0) + 8;
        text(F_BODY, 17, x + 40, base_in(F_BODY, 17, ty, 17 * 1.25f), r->desc, BRASS, 1, 0, 0, 0);
        ty += 17 * 1.25f + 22;
        for (int i = 0; r->paras[i]; i++) {
            if (s->tab == 5) { text(F_BODY, 24, x + 40, base_in(F_BODY, 24, ty, 24 * 1.9f), r->paras[i], CREAM, 1, 0, 0, 0); ty += 24 * 1.9f; }
            else ty += para(F_BODY, 21, 21 * 1.58f, x + 40, ty, w - 80, r->paras[i], CREAM_DIM, 1, 0) + 16;
        }
        return;
    }
    {
        const char *name, *desc, *val;
        float n = ov_tw(&s->needle, now);
        if (s->sub == OV_SUB_REMAP) {
            name = "Remap buttons";
            desc = s->glyph == OV_GLYPH_PS ? "Choose a game control (named as on the original pad), then press the button you want for it."
                                           : "Choose an Xbox control, then press the button you want for it. Saved to controls.ini.";
            val = ov_ctrl_label[s->subfocus];
        } else if (s->sub == OV_SUB_MISSIONS) {
            name = "Mission select"; desc = "Pick a mission to start from. Your save is not changed.";
            val = s->nmissions ? s->missions[s->subfocus] : "";
        } else { name = r->lab; desc = r->desc; val = ov_value_text(r, buf, sizeof buf); }
        gauge(x + 47, y + 22, n < -0.5f ? -1 : n, val);
        text(F_DECO, 30, x + w / 2, base_in(F_DECO, 30, y + 392, 33), name, CREAM, 1, 1, 0, 0);
        float dh = para(F_BODY, 20, 29, x + 36, y + 436, w - 72, desc, CREAM_DIM, 1, 1);
        if (!s->sub && r && s->restart[r->s])
            para(F_BODY, 18, 26, x + 36, y + 436 + dh + 6, w - 72,
                 s->pending[r->s] ? "Changed: applies the next time the game starts." : "Applies the next time the game starts.",
                 BRASS, 1, 1);
        if (!s->sub && r && r->kind != R_ACT && !s->avail[r->s])
            para(F_BODY, 18, 26, x + 36, y + 436 + dh + 6, w - 72, "Not available on this system.", BRASS, 1, 1);
    }
}

static void footer(const OvState *s)
{
    struct { GlyphId g; GlyphId g2; const char *lab; } it[6];
    int n = 0;
    const OvRow *r = ov_focused_row();
    const OvTab *t = &ov_tabs[s->tab];
    float x, tot = 0;
    if (!t->read && !s->sub && r && (r->kind == R_SL || r->kind == R_SEL || r->kind == R_SEG) && ov_row_enabled(r))
        it[n].g = G_MOVE, it[n].g2 = G_MOVE, it[n++].lab = "Adjust";
    {
        const char *ok = NULL;
        if (s->sub) ok = s->sub == OV_SUB_REMAP ? "Rebind" : "Start mission";
        else if (r && !t->read && ov_row_enabled(r)) ok = r->kind == R_ACT ? "Open" : r->kind == R_TOG ? "Toggle" : r->kind == R_SL ? NULL : "Change";
        if (ok) it[n].g = G_OK, it[n].g2 = G_OK, it[n++].lab = ok;
    }
    if ((!t->read && !s->sub) || s->sub == OV_SUB_REMAP) it[n].g = G_RESET, it[n].g2 = G_RESET, it[n++].lab = "Default";
    it[n].g = G_TL; it[n].g2 = G_TR; it[n++].lab = "Switch tab";
    it[n].g = G_BACK; it[n].g2 = G_BACK; it[n++].lab = s->sub ? "Back" : "Resume game";
    for (int i = 0; i < n; i++)
        tot += glyph_w(it[i].g, s->glyph) + (it[i].g2 != it[i].g ? 9 + glyph_w(it[i].g2, s->glyph) : 0) + 9
             + text_w(F_BODY, 21, 0, it[i].lab) + (i ? 30 : 0);
    x = PANEL_W - 60 - tot;
    for (int i = 0; i < n; i++) {
        x += glyph(it[i].g, s->glyph, x, 792 + 5);
        if (it[i].g2 != it[i].g) x += 9 + glyph(it[i].g2, s->glyph, x + 9, 792 + 5);
        x += 9;
        x += text(F_BODY, 21, x, 792 + 5 + 17 + 2 + 7, it[i].lab, CREAM, 1, 0, 0, 0) + 30;
    }
}

static void capture_dialog(const OvState *s, double now)
{
    const float cx = PANEL_W / 2, cy = PANEL_H / 2, w = 470, h = 196;
    int left = 5 - (int)(now - s->capture_t0);
    char hint[48];
    for (int i = 0; i < 8; i++) {
        int j = (i + 1) % 8;
        uint32_t c = rgba(0x120507, 0.72f);
        tri(cx, cy, k_px[i], k_py[i], k_px[j], k_py[j], c, c, c, 1);
    }
    rrect(cx - w / 2 - 8, cy - h / 2 - 8, w + 16, h + 16, 2, rgba(BRASS, 0.15f));
    rrect(cx - w / 2, cy - h / 2, w, h, 0, rgba(BRASS, 1));
    rrect_v(cx - w / 2 + 2, cy - h / 2 + 2, w - 4, h - 4, 0, rgba(OXBLOOD, 1), rgba(LACQUER, 1));
    text(F_BODY, 22, cx, cy - h / 2 + 34 + 22, "Press the new button for", CREAM_DIM, 1, 1, 0, 0);
    text(F_DECO, 40, cx, cy - h / 2 + 34 + 30 + 46, ov_ctrl_label[s->capture], CREAM, 1, 1, 0, 0);
    if (s->glyph == OV_GLYPH_KB) {
        float gw = glyph_w(G_BACK, s->glyph), tw = text_w(F_BODY, 21, 0, "Cancel"), x0 = cx - (gw + 9 + tw) / 2;
        glyph(G_BACK, s->glyph, x0, cy - h / 2 + 130);
        text(F_BODY, 21, x0 + gw + 9, cy - h / 2 + 130 + 26, "Cancel", CREAM, 1, 0, 0, 0);
    } else {
        snprintf(hint, sizeof hint, "Cancels in %d s", left < 1 ? 1 : left);
        text(F_BODY, 20, cx, cy - h / 2 + 130 + 24, hint, CREAM_DIM, 1, 1, 0, 0);
    }
}

int ov_build(OvVertex *out, int max, uint32_t w, uint32_t h, double now)
{
    const OvState *s = ov_state();
    float f, sc, ox, oy, ps;
    ov_frame(now);
    f = ov_tw(&s->fade, now);
#ifdef OV_NEG_DRAW_CLOSED
    if (f <= 0) f = 0.02f;
#endif
    if (f <= 0) return 0;
    b.v = out; b.n = 0; b.max = max;
    sc = fminf((float)w / 1920.0f, (float)h / 1080.0f);
    ox = ((float)w - 1920.0f * sc) / 2; oy = ((float)h - 1080.0f * sc) / 2;
    /* the frame: blurred, dimmed, vignetted (shader kind 4), fading in */
    b.ax = 0; b.ay = 0; b.am = 1; b.alpha = f;
    {
        uint32_t c = rgba(0xffffff, 1);
        float W = (float)w, H = (float)h;
        vert(0, 0, 0, 0, c, 0, 0, 0, 0, 4); vert(W, 0, 1, 0, c, 0, 0, 0, 0, 4); vert(W, H, 1, 1, c, 0, 0, 0, 0, 4);
        vert(0, 0, 0, 0, c, 0, 0, 0, 0, 4); vert(W, H, 1, 1, c, 0, 0, 0, 0, 4); vert(0, H, 0, 1, c, 0, 0, 0, 0, 4);
    }
    /* the panel: rises 18 px and grows from 97.5% while it fades in */
    ps = 0.975f + 0.025f * f;
    b.am = sc * ps;
    b.ax = ox + (960.0f - (PANEL_W / 2) * ps) * sc;
    b.ay = oy + (540.0f - (PANEL_H / 2) * ps + 18.0f * (1 - f)) * sc;
    panel_body();
    panel_trim();
    text(F_DECO, 54, PANEL_W / 2, base_in(F_DECO, 54, 34, 54), "Remaster settings", CREAM, 1, 1, 54 * 0.03f, 0);
    text(F_BODY, 19, PANEL_W / 2, base_in(F_BODY, 19, 93, 19 * 1.25f), "Game paused", CREAM_DIM, 1, 1, 19 * 0.06f, 0);
    tabs(s, now);
    list(s, now);
    card(s, now);
    footer(s);
    if (s->capture >= 0) capture_dialog(s, now);
    return b.n;
}
