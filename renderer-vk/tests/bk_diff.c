/*
 * bk_diff.c - the Vulkan back end against the toolkit's own CPU rasteriser.
 *
 * Runs the REAL executor (nv2a_pb_exec.c) on one method stream, either with no
 * back end (the CPU rasteriser draws into guest memory) or with the Vulkan back
 * end registered with present_sync (the GPU draws, then writes guest memory),
 * and dumps the surface. `cmp` then diffs two dumps:
 *   - a pixel is bad if any channel differs by more than 1 (the interface hands
 *     colours over packed to 8 bits; CPU rounds half-up, GPU to nearest),
 *   - a bad pixel on a colour boundary is an edge disagreement (the CPU includes
 *     pixels exactly on an edge for both windings, GPUs use a top-left rule),
 *   - a bad pixel in a flat interior is a shading bug and fails the gate.
 *
 * Render-state scenarios (step 4c): blend, depth, alpha, cull, mask, stencil.
 * The CPU rasteriser does not cull and has no stencil, so for `cull` and
 * `stencil` the cpu run draws the EXPECTED result directly (the surviving
 * triangles; the marked pixels in the pass colour) and the vk run draws the
 * stream that needs the feature. `depth` also dumps a second frame (<out>.z)
 * that reads the depth buffer back through the colour surface: 16 full-screen
 * quads at rising z, LESS and no write, so each pixel ends in the colour of
 * the deepest level still in front of what the first frame stored.
 *
 * Register combiners (step 4e): `rc` is the method stream of the toolkit's
 * tests/nv2a_backend_rc test (MOV vertex program; two stages t0 * diffuse,
 * then * t1 + specular, fog in the final combiner; swizzled stage 0, linear
 * projective stage 1) on a perspective quad over the surface. `rc3` runs four
 * stages: stage 0 projective too, stage 2 mode 0 (must read 0,0,0,1) and
 * stage 3 enabled with no texture (must read white), each feeding the result.
 *
 * Internal resolution (step 4g), run with NV2A_RENDER_W/H set:
 *   - BK_HI=<file> also dumps the high-res target (u32 w, u32 h, pixels) read
 *     through nv2a_backend_vk_frame_image. The reference is the CPU rasteriser
 *     drawing the same scene on a surface of the high-res size (cpu engine with
 *     BK_CPU_W/H: transform, clip and pitch scaled; texcoords unchanged).
 *     `scmp` holds the GPU's high-res image to it pixel for pixel, and both
 *     box-downsampled to the guest size, by the neighbour rule: interior 0,
 *     bad <= 3%. The box-downsample against the native CPU frame is printed as
 *     info only: averaging sx*sy samples of 1.3-pixel texels or sub-pixel
 *     slivers is not the CPU's one sample (tex: ~60% "bad"), that is the point
 *     of rendering high. It also proves the detail is real: near edges the
 *     high-res image must differ from the native run's image upscaled nearest
 *     on > 1% of pixels.
 *   - engine `persist`: frame 1 the scene, frame 2 nothing new (an off-surface
 *     triangle + flip): the high-res image must be bit-identical (no round trip
 *     through guest memory). Frame 3: the CPU writes a block of guest memory;
 *     the high-res image must pick it up (coherence). BK_PERSIST_OK.
 *
 * Presenting (engine `present`): the backend gets a caller-made device and a
 * VK_EXT_headless_surface present at 3840x2160 (nv2a_backend_vk_use), renders
 * at 3840x2160, and its flip presents FILL. The presented pixels must not be
 * black and their corners must match the guest frame's corners. BK_PRESENT_OK.
 *
 * Perf step: `texcache` draws the tex scene, then the CPU rewrites the texture
 * in place and the scene draws again; frame 2 is compared (BK_TEXCACHE_OK).
 * `flip2` (bk_diff.sh flip2): see flip2() and f2cmp() (BK_FLIP2_OK). `wbq`
 * prints how close a scaled run's guest copy is to the native CPU frame and to
 * the CPU's high-res frame box-downsampled (info, before/after).
 *
 *   bk_diff <scn> <cpu|vk|persist|present> <out>  run and dump
 *   bk_diff cmp <scn> <a> <b>                  compare, print BK_<SCN>_OK
 *   bk_diff scmp <scn> <cpu> <cpu_hi> <vk_hi> <native_vk>   scaled compare
 *   bk_diff f2cmp <cpu_out> <vk_out>           flip2 compare
 *   bk_diff wbq <scn> <cpu> <cpu_hi> <vk_guest>   writeback quality (info)
 */
#define _POSIX_C_SOURCE 200112L
#include "nv2a_backend.h"
#include "nv2a_backend_vk.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "third_party/stb_image.h"         /* implemented in the back end's object */
#include "third_party/stb_image_write.h"
#pragma weak stbi_load                      /* absent in pre-tex-step back ends (bk_bench.sh's base) */
#pragma weak stbi_write_png
#pragma weak stbi_image_free

#define MEM_BYTES 0x300000u          /* room for a 576x288 colour surface (+ rtt's second at RTT_AT) */
#define SW 96u
#define SH 64u
#define PITCH (g_w * 4u)
#define COLOR_AT 0x80000u
#define POS_AT   0x10000u
#define COL_AT   0x20000u
#define UV_AT    0x30000u
#define TEX_AT   0x40000u
#define ZETA_AT  0x180000u
#define ZS       16777215.0f          /* Z24: object z 0..1 -> depth units */
#define CLEAR_ARGB 0xFF203040u

static uint8_t s_mem[MEM_BYTES];
static int chan_diff(uint32_t a, uint32_t b);
static uint32_t g_w = SW, g_h = SH;     /* surface size: SW x SH, or the cpu high-res reference */

/* ---- what the executor expects the runtime to provide (as the toolkit tests do) */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
static volatile uint32_t s_pgraph_400b10;
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset)
{
    return offset == 0x400B10u ? &s_pgraph_400b10 : NULL;
}

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static void mf(uint32_t method, float f) { uint32_t u; memcpy(&u, &f, 4); m(method, u); }
static void put32(uint32_t at, uint32_t v) { memcpy(s_mem + at, &v, 4); }
static void putf(uint32_t at, float f) { memcpy(s_mem + at, &f, 4); }

static uint32_t g_seed = 0xC0FFEEu;
static uint32_t rnd(void) { g_seed ^= g_seed << 13; g_seed ^= g_seed >> 17; g_seed ^= g_seed << 5; return g_seed; }
static float rndf(float lo, float hi) { return lo + (hi - lo) * (float)(rnd() % 10001u) / 10000.0f; }

static float g_zscale = 1.0f;

/* Surface, transform and the vertex streams, as the toolkit's ffp test does. */
static void setup(int textured)
{
    /* composite: object (-1..1, y up) -> surface pixels (0..SW, 0..SH, y down).
       Textured: w = z + 1, so vertices with z > 0 are genuinely in perspective
       and the texcoords must interpolate perspective-correctly. */
    const float M[16] = { g_w / 2.0f, 0, 0, g_w / 2.0f,
                          0, -(g_h / 2.0f), 0, g_h / 2.0f,
                          0, 0, g_zscale, 0,
                          0, 0, textured ? 1.0f : 0.0f, 1 };
    uint32_t i;
    m(0x0208, 0x0008);                    /* SET_SURFACE_FORMAT: A8R8G8B8, no AA */
    m(0x0200, g_w << 16);                 /* CLIP_HORIZONTAL */
    m(0x0204, g_h << 16);                 /* CLIP_VERTICAL */
    m(0x020C, PITCH);                     /* SET_SURFACE_PITCH */
    m(0x0210, COLOR_AT);                  /* SET_SURFACE_COLOR_OFFSET */
    for (i = 0; i < 16; i++) mf(0x0680 + 4 * i, M[i]);
    m(0x1E94, 0);                         /* TRANSFORM_EXECUTION_MODE: fixed */
    m(0x1720, POS_AT); m(0x1760, 2 | (3 << 4) | (12 << 8));   /* attr 0: float3 position */
    m(0x172C, COL_AT); m(0x176C, 0 | (4 << 4) | (4 << 8));    /* attr 3: D3DCOLOR diffuse */
    if (textured) {
        m(0x1744, UV_AT); m(0x1784, 2 | (2 << 4) | (8 << 8)); /* attr 9: float2 texcoord 0 */
    }
}

/* triangle i: three vertices at index 3i; z NULL means z = 0 (w = 1) */
static void tri_z(uint32_t i, const float p[3][2], const uint32_t c[3], const float uv[3][2],
                  const float z[3])
{
    uint32_t k;
    for (k = 0; k < 3; k++) {
        uint32_t v = 3 * i + k;
        putf(POS_AT + 12 * v, p[k][0]); putf(POS_AT + 12 * v + 4, p[k][1]);
        putf(POS_AT + 12 * v + 8, z ? z[k] : 0.0f);
        put32(COL_AT + 4 * v, c[k]);
        if (uv) { putf(UV_AT + 8 * v, uv[k][0]); putf(UV_AT + 8 * v + 4, uv[k][1]); }
    }
    m(0x17FC, 5);                         /* BEGIN_END: triangles */
    m(0x1810, (3 * i) | (2u << 24));      /* DRAW_ARRAYS: start 3i, 3 vertices */
    m(0x17FC, 0);
}
static void tri(uint32_t i, const float p[3][2], const uint32_t c[3], const float uv[3][2])
{
    tri_z(i, p, c, uv, NULL);
}

static uint32_t rnd_argb(void) { return 0xFF000000u | (rnd() & 0x00FFFFFFu); }

static void scene_untex(void)
{
    uint32_t i, n = 0;
    /* a large Gouraud triangle, two slivers, one mostly off-surface, both windings */
    const float big[3][2] = { { -0.9f, -0.8f }, { 0.95f, -0.6f }, { 0.1f, 0.92f } };
    const float sl1[3][2] = { { -1.0f, 0.10f }, { 1.0f, 0.13f }, { 0.4f, 0.16f } };
    const float sl2[3][2] = { { 0.70f, -1.0f }, { 0.72f, 1.0f }, { 0.75f, 0.0f } };
    const float off[3][2] = { { 0.6f, 0.6f }, { 1.7f, 0.9f }, { 0.9f, 1.8f } };
    const uint32_t c3[3] = { 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu };
    tri(n++, big, c3, NULL);
    tri(n++, sl1, c3, NULL);
    tri(n++, sl2, c3, NULL);
    tri(n++, off, c3, NULL);
    for (i = 0; i < 20; i++) {            /* random triangles, random winding */
        float p[3][2]; uint32_t c[3]; int k;
        float cx = rndf(-1.1f, 1.1f), cy = rndf(-1.1f, 1.1f), r = rndf(0.05f, 0.6f);
        for (k = 0; k < 3; k++) { p[k][0] = cx + rndf(-r, r); p[k][1] = cy + rndf(-r, r); c[k] = rnd_argb(); }
        tri(n++, p, c, NULL);
    }
}

/* ---- window clip (SET_WINDOW_CLIP_*): `wclip` --------------------------------
   Guest-pixel rects, end exclusive, scaled to the cpu high-res reference. A, B, C
   are full quads under: one inclusive rect; two inclusive (overlapping) rects;
   two exclusive rects over the rows >= 40. D is scene_untex() under one inclusive
   rect touching the surface's right edge (slanted edges: scmp's detail). `wexp`
   checks a dump against the rects drawn by hand. */
static const int WA[4] = { 4, 4, 28, 24 }, WB[2][4] = { { 34, 4, 50, 14 }, { 44, 10, 60, 24 } };
static const int WC[2][4] = { { 10, 46, 30, 56 }, { 60, 42, 80, 62 } }, WD[4] = { 64, 0, 96, 40 };
#define WCOL_A 0xFFC03020u
#define WCOL_B 0xFF20C040u
#define WCOL_C 0xFF3050E0u
static void wc_rect(uint32_t slot, const int r[4])
{
    uint32_t x0 = (uint32_t)r[0] * g_w / SW, x1 = (uint32_t)r[2] * g_w / SW;
    uint32_t y0 = (uint32_t)r[1] * g_h / SH, y1 = (uint32_t)r[3] * g_h / SH;
    m(0x02C0 + 4 * slot, x0 | (x1 - 1) << 16);   /* xmin | xmax (inclusive) << 16 */
    m(0x02E0 + 4 * slot, y0 | (y1 - 1) << 16);
}
static void wc_quad(uint32_t *n, float top, uint32_t argb)
{
    const float qa[3][2] = { { -1.2f, top }, { 1.2f, top }, { 1.2f, -1.2f } };
    const float qb[3][2] = { { -1.2f, top }, { 1.2f, -1.2f }, { -1.2f, -1.2f } };
    const uint32_t c[3] = { argb, argb, argb };
    tri((*n)++, qa, c, NULL);
    tri((*n)++, qb, c, NULL);
}
static void scene_untex(void);
static void scene_wclip(void)
{
    uint32_t n = 100;
    const int full[4] = { 0, 0, (int)SW, (int)SH };
    m(0x02B4, 0); wc_rect(0, WA); wc_quad(&n, 1.2f, WCOL_A);
    wc_rect(0, WB[0]); wc_rect(1, WB[1]); wc_quad(&n, 1.2f, WCOL_B);
    m(0x02B4, 1); wc_rect(0, WC[0]); wc_rect(1, WC[1]);
    wc_quad(&n, 1.0f - 2.0f * 40 / SH, WCOL_C);              /* rows 40.. */
    m(0x02B4, 0); wc_rect(0, WD); scene_untex();
    wc_rect(0, full);                                         /* D3D's reset: the whole surface */
}
/* Split screen: views of one surface, each under its own SET_SURFACE_CLIP with its own
   clear, then a full-surface draw over them (the HUD), as Crimson Skies' two-player
   arena does. `split` is two halves, `split4` four quarters. The triangles cross the
   views' edges, and a window clip reaching out of the last view must not widen it. */
static void split_clip(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    m(0x0200, x | w << 16); m(0x0204, y | h << 16);
}
static void scene_split(uint32_t cols)
{
    static const uint32_t bg[4] = { 0xFF603010u, 0xFF105060u, 0xFF306010u, 0xFF501060u };
    const float hud[3][2] = { { -0.2f, 0.3f }, { 0.2f, 0.3f }, { 0.0f, -0.3f } };
    const uint32_t white[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    const int wide[4] = { 8, 20, 80, 56 }, full[4] = { 0, 0, (int)SW, (int)SH };
    uint32_t v, n = 100, w = g_w / cols, h = g_h / 2;
    for (v = 0; v < 2 * cols; v++) {
        split_clip(v % cols * w, v / cols * h, w, h);
        m(0x1D90, bg[v]);
        m(0x1D94, 0xF3);
        scene_untex();
    }
    m(0x02B4, 0); wc_rect(0, wide); wc_quad(&n, 0.0f, 0xFFC0C020u);
    wc_rect(0, full);
    split_clip(0, 0, g_w, g_h);
    tri(120, hud, white, NULL);
}
static int in_r(const int r[4], uint32_t x, uint32_t y)
{
    return (int)x >= r[0] && (int)x < r[2] && (int)y >= r[1] && (int)y < r[3];
}
static int load(const char *pa, uint32_t *A);
static int wexp(const char *p)
{
    static uint32_t A[SW * SH];
    uint32_t x, y, bad = 0;
    if (!load(p, A)) return 2;
    for (y = 0; y < SH; y++)
        for (x = 0; x < SW; x++) {
            uint32_t e = CLEAR_ARGB;
            if (in_r(WD, x, y)) continue;                     /* D: cmp's job */
            if (in_r(WA, x, y)) e = WCOL_A;
            if (in_r(WB[0], x, y) || in_r(WB[1], x, y)) e = WCOL_B;
            if (y >= 40 && !in_r(WC[0], x, y) && !in_r(WC[1], x, y)) e = WCOL_C;
            if (A[y * SW + x] != e && bad++ < 5)
                fprintf(stderr, "  wexp (%u,%u): %08X, expected %08X\n", x, y, A[y * SW + x], e);
        }
    printf("wexp %s: %u px differ from the hand-drawn rects\n", p, bad);
    return bad != 0;
}

/* A 16x16 linear A8R8G8B8 texture (LIN_A8R8G8B8 = 0x12), wrap in U, mirror in V
   (BK_TEX_ADDR=<word> overrides SET_TEXTURE_ADDRESS: texpack's clamp run). */
#define TW 16u
static uint32_t tex_texel(uint32_t x, uint32_t y)
{
    return 0xFF000000u | ((x * 16u) << 16) | ((y * 16u) << 8) | (((x ^ y) & 1) ? 0xFFu : 0x20u);
}
static void tex_setup(void)
{
    uint32_t x, y;
    const char *ad = getenv("BK_TEX_ADDR");
    for (y = 0; y < TW; y++)
        for (x = 0; x < TW; x++)
            put32(TEX_AT + 4 * (y * TW + x), tex_texel(x, y));
    m(0x1B00, TEX_AT);                    /* SET_TEXTURE_OFFSET */
    m(0x1B04, 0x12u << 8);                /* SET_TEXTURE_FORMAT: LIN_A8R8G8B8 */
    m(0x1B08, ad ? (uint32_t)strtoul(ad, NULL, 0) : 1u | (2u << 8));   /* U wrap, V mirror */
    m(0x1B10, (TW * 4u) << 16);           /* SET_TEXTURE_CONTROL1: pitch */
    m(0x1B1C, (TW << 16) | TW);           /* SET_TEXTURE_IMAGE_RECT */
}

/* texrw: one texture rewritten between two draws of one frame, after a sync
   point (WAIT_FOR_IDLE), as Crimson Skies renders each menu string through one
   texture. The right half must show the new texels, the left half the old. */
static void scene_texrw(void)
{
    const float la[3][2] = { { -1.2f, 1.2f }, { 0.0f, 1.2f }, { 0.0f, -1.2f } };
    const float lb[3][2] = { { -1.2f, 1.2f }, { 0.0f, -1.2f }, { -1.2f, -1.2f } };
    const float ra[3][2] = { { 0.0f, 1.2f }, { 1.2f, 1.2f }, { 1.2f, -1.2f } };
    const float rb[3][2] = { { 0.0f, 1.2f }, { 1.2f, -1.2f }, { 0.0f, -1.2f } };
    const float ua[3][2] = { { 0, 0 }, { 16, 0 }, { 16, 16 } }, ub[3][2] = { { 0, 0 }, { 16, 16 }, { 0, 16 } };
    const uint32_t w3[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t x, y;
    tri(0, la, w3, ua); tri(1, lb, w3, ub);
    m(0x0110, 0);                         /* WAIT_FOR_IDLE: the title may rewrite now */
    for (y = 0; y < TW; y++)
        for (x = 0; x < TW; x++)
            put32(TEX_AT + 4 * (y * TW + x), ~tex_texel(x, y) | 0xFF000000u);
    tri(2, ra, w3, ua); tri(3, rb, w3, ub);
}

static void scene_tex(void)
{
    uint32_t i, n = 0;
    /* a perspective quad (z 0 at the bottom, 1.5 at the top) with texcoords
       running well outside the texture, so wrap and mirror both show */
    const float qa[3][2] = { { -0.9f, -0.9f }, { 0.9f, -0.9f }, { 0.9f, 0.9f } };
    const float qb[3][2] = { { -0.9f, -0.9f }, { 0.9f, 0.9f }, { -0.9f, 0.9f } };
    const float ua[3][2] = { { -20, -12 }, { 44, -12 }, { 44, 40 } };
    const float ub[3][2] = { { -20, -12 }, { 44, 40 }, { -20, 40 } };
    const float za[3] = { 0, 0, 1.5f }, zb[3] = { 0, 1.5f, 1.5f };
    const uint32_t w3[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    tri_z(n++, qa, w3, ua, za);
    tri_z(n++, qb, w3, ub, zb);
    for (i = 0; i < 8; i++) {             /* random modulated triangles */
        float p[3][2], uv[3][2]; uint32_t c[3]; int k;
        float cx = rndf(-0.8f, 0.8f), cy = rndf(-0.8f, 0.8f), r = rndf(0.1f, 0.4f);
        for (k = 0; k < 3; k++) {
            p[k][0] = cx + rndf(-r, r); p[k][1] = cy + rndf(-r, r);
            uv[k][0] = rndf(-30, 30); uv[k][1] = rndf(-30, 30); c[k] = rnd_argb();
        }
        tri(n++, p, c, uv);
    }
}

/* ---- tex step: filtering ---------------------------------------------------- */

/* bilin: one full-surface quad at w = 1 over tex_setup()'s texture (U wrap, V
   mirror), u and v -6..10 texels: 6x magnified, both seams inside. */
#define BU0 (-6.0f)
#define BU1 10.0f
static void scene_bilin(void)
{
    const float qa[3][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 } }, qb[3][2] = { { -1, -1 }, { 1, 1 }, { -1, 1 } };
    const uint32_t w3[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    float ua[3][2], ub[3][2];
    int k;
    for (k = 0; k < 3; k++) {             /* surface x = 48(X+1), y = 32(1-Y) */
        ua[k][0] = BU0 + (BU1 - BU0) * (qa[k][0] + 1) / 2; ua[k][1] = BU0 + (BU1 - BU0) * (1 - qa[k][1]) / 2;
        ub[k][0] = BU0 + (BU1 - BU0) * (qb[k][0] + 1) / 2; ub[k][1] = BU0 + (BU1 - BU0) * (1 - qb[k][1]) / 2;
    }
    tri(0, qa, w3, ua);
    tri(1, qb, w3, ub);
}

/* aniso: a ground plane receding to w = 9 (horizon at surface y 8), vertical
   stripes 2 texels wide (16x16, wrap), u -48..48 across (1 texel a pixel), v 0..128 into the distance. */
static void scene_aniso(void)
{
    const float qa[3][2] = { { -1, -1 }, { 1, -1 }, { 17, -1.25f } }, qb[3][2] = { { -1, -1 }, { 17, -1.25f }, { -1, -1.25f } };
    const float ua[3][2] = { { -48, 0 }, { 48, 0 }, { 48, 128 } }, ub[3][2] = { { -48, 0 }, { 48, 128 }, { -48, 128 } };
    const float za[3] = { 0, 0, 8 }, zb[3] = { 0, 8, 8 };
    const uint32_t w3[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t x, y;
    for (y = 0; y < TW; y++)
        for (x = 0; x < TW; x++) put32(TEX_AT + 4 * (y * TW + x), (x >> 1) & 1 ? 0xFFF0F0F0u : 0xFF101010u);
    m(0x1B08, 1u | (1u << 8));
    tri_z(0, qa, w3, ua, za);
    tri_z(1, qb, w3, ub, zb);
}

/* ---- step 4c: render state ------------------------------------------------ */

static uint32_t n_tri;                    /* next triangle slot in the streams */

/* colours: random bits under rmask, OR fixed bits */
static void rnd_tri(float p[3][2], uint32_t c[3], float lo, float hi, uint32_t rmask, uint32_t fixed)
{
    int k;
    float cx = rndf(-0.9f, 0.9f), cy = rndf(-0.9f, 0.9f), r = rndf(lo, hi);
    for (k = 0; k < 3; k++) {
        p[k][0] = cx + rndf(-r, r); p[k][1] = cy + rndf(-r, r);
        c[k] = (rnd() & rmask) | fixed;
    }
}
static void rnd_tris(int n, float lo, float hi, uint32_t rmask, uint32_t fixed)
{
    while (n--) { float p[3][2]; uint32_t c[3]; rnd_tri(p, c, lo, hi, rmask, fixed); tri(n_tri++, p, c, NULL); }
}
#define OPAQUE 0x00FFFFFFu, 0xFF000000u   /* random RGB, alpha 0xFF */
#define ANY    0xFFFFFFFFu, 0u            /* random RGB and alpha */
/* object-space quad (x0,y0)-(x1,y1), one colour, depth z (0..1) */
static void quad(float x0, float y0, float x1, float y1, uint32_t col, float z)
{
    const float a[3][2] = { { x0, y0 }, { x1, y0 }, { x1, y1 } };
    const float b[3][2] = { { x0, y0 }, { x1, y1 }, { x0, y1 } };
    const uint32_t c[3] = { col, col, col };
    const float zz[3] = { z, z, z };
    tri_z(n_tri++, a, c, NULL, zz);
    tri_z(n_tri++, b, c, NULL, zz);
}
static void background(void)             /* opaque Gouraud cover for blend/mask */
{
    const float a[3][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 } };
    const float b[3][2] = { { -1, -1 }, { 1, 1 }, { -1, 1 } };
    const uint32_t ca[3] = { 0xFF2080C0u, 0xFFE0A020u, 0xFF40E060u };
    const uint32_t cb[3] = { 0xFF2080C0u, 0xFF40E060u, 0xFFC03090u };
    tri(n_tri++, a, ca, NULL);
    tri(n_tri++, b, cb, NULL);
}

static void scene_blend(void)
{
    background();
    m(0x0304, 1);                                  /* SET_BLEND_ENABLE */
    m(0x0350, 0x8006);                             /* SET_BLEND_EQUATION: ADD */
    m(0x0344, 0x0302); m(0x0348, 0x0303);          /* SRC_ALPHA, ONE_MINUS_SRC_ALPHA */
    rnd_tris(10, 0.2f, 0.6f, ANY);
    m(0x0344, 0x0001); m(0x0348, 0x0001);          /* ONE, ONE: additive */
    rnd_tris(5, 0.2f, 0.5f, 0x3F3F3F3Fu, 0u);
    m(0x0344, 0x0306); m(0x0348, 0x0000);          /* DST_COLOR, ZERO: modulate */
    rnd_tris(3, 0.2f, 0.5f, ANY);
    m(0x034C, 0x80C04020u);                        /* SET_BLEND_COLOR */
    m(0x0344, 0x8001); m(0x0348, 0x8004);          /* CONSTANT_COLOR, ONE_MINUS_CONSTANT_ALPHA */
    rnd_tris(3, 0.2f, 0.5f, ANY);
    m(0x0350, 0x800B); m(0x0344, 0x0001); m(0x0348, 0x0001);   /* REVERSE_SUBTRACT */
    rnd_tris(2, 0.2f, 0.5f, 0x7F7F7F7Fu, 0u);
    m(0x0350, 0x8008);                             /* MAX */
    rnd_tris(2, 0.2f, 0.5f, ANY);
    m(0x0304, 0);
}

static void scene_mask(void)
{
    background();
    m(0x0358, 0x01010000u); rnd_tris(6, 0.2f, 0.6f, ANY);   /* A and R only */
    m(0x0358, 0x00000100u); rnd_tris(6, 0.2f, 0.6f, ANY);   /* G only */
    m(0x0358, 0x01000001u); rnd_tris(4, 0.2f, 0.6f, ANY);   /* A and B */
    m(0x0358, 0x00000000u); rnd_tris(2, 0.3f, 0.6f, ANY);   /* nothing */
    m(0x0358, 0x01010101u);
}

static void scene_alpha(void)
{
    background();
    m(0x0300, 1);                                  /* SET_ALPHA_TEST_ENABLE */
    m(0x033C, 0x204); m(0x0340, 0x80);             /* GREATER 0x80 */
    rnd_tris(10, 0.2f, 0.6f, ANY);
    m(0x033C, 0x203); m(0x0340, 0x40);             /* LEQUAL 0x40 */
    rnd_tris(5, 0.2f, 0.6f, ANY);
    m(0x0300, 0);
}

/* random overlapping triangles, each vertex at its own depth */
static void depth_tris(int n)
{
    while (n--) {
        float p[3][2], z[3]; uint32_t c[3]; int k;
        rnd_tri(p, c, 0.5f, 1.0f, OPAQUE);
        for (k = 0; k < 3; k++) z[k] = rndf(0.1f, 0.9f);
        tri_z(n_tri++, p, c, NULL, z);
    }
}

static void scene_depth(void)
{
    m(0x030C, 1); m(0x035C, 1);                    /* DEPTH_TEST_ENABLE, DEPTH_MASK */
    m(0x0354, 0x201); depth_tris(12);              /* LESS + write */
    m(0x0354, 0x203); depth_tris(6);               /* LEQUAL + write */
    m(0x035C, 0); m(0x0354, 0x201); depth_tris(5); /* LESS, no write */
}

/* Frame 2 of `depth`: the depth buffer, read back as colour. */
static void depth_probe(void)
{
    int k;
    m(0x1D94, 0xF0);                               /* colour only: depth stays */
    m(0x030C, 1); m(0x035C, 0); m(0x0354, 0x201);
    for (k = 0; k < 16; k++)
        quad(-1, -1, 1, 1, 0xFF000000u | ((uint32_t)k * 16u << 16)
                         | ((((uint32_t)k * 5u) & 15u) * 16u + 8u) << 8 | (((uint32_t)k * 11u) & 15u) * 16u,
             ((float)k + 0.5f) / 16.0f);
}

/* Visual winding in surface pixels (y down): -1 counter-clockwise, 1 clockwise. */
static int winding(const float p[3][2])
{
    float s = 0; int k;
    for (k = 0; k < 3; k++) {
        const float *a = p[k], *b = p[(k + 1) % 3];
        float ax = SW / 2.0f * (a[0] + 1), ay = SH / 2.0f * (1 - a[1]);
        float bx = SW / 2.0f * (b[0] + 1), by = SH / 2.0f * (1 - b[1]);
        s += ax * by - bx * ay;
    }
    return s < 0 ? -1 : 1;
}

/* cull on, both windings; ref (cpu) submits only what GL culling keeps */
static void cull_pass(int ref, uint32_t face, uint32_t front, int n)
{
    m(0x039C, face); m(0x03A0, front);             /* SET_CULL_FACE, SET_FRONT_FACE */
    while (n--) {
        float p[3][2]; uint32_t c[3];
        int is_front, culled;
        rnd_tri(p, c, 0.5f, 1.0f, OPAQUE);
        is_front = winding(p) == (front == 0x900 ? 1 : -1);
        culled = face == 0x408 || (face == 0x405 && !is_front) || (face == 0x404 && is_front);
        if (!(ref && culled)) tri(n_tri++, p, c, NULL);
    }
}

static void scene_cull(int ref)
{
    m(0x0308, 1);                                  /* SET_CULL_FACE_ENABLE */
    cull_pass(ref, 0x405, 0x901, 16);              /* BACK, front CCW */
    cull_pass(ref, 0x404, 0x900, 16);              /* FRONT, front CW */
    cull_pass(ref, 0x405, 0x900, 8);               /* BACK, front CW */
    cull_pass(ref, 0x408, 0x901, 3);               /* FRONT_AND_BACK: nothing */
    m(0x0308, 0);
    rnd_tris(2, 0.3f, 0.6f, OPAQUE);                    /* cull off: both drawn */
}

#define STENCIL_Q 0xFFE04080u
static void scene_stencil(int ref)
{
    int k;
    float p[6][3][2]; uint32_t c[6][3];
    background();
    for (k = 0; k < 6; k++) rnd_tri(p[k], c[k], 0.3f, 0.7f, OPAQUE);
    if (ref) {                                     /* expected: the marked pixels in Q */
        const uint32_t q[3] = { STENCIL_Q, STENCIL_Q, STENCIL_Q };
        for (k = 0; k < 6; k++) tri(n_tri++, p[k], q, NULL);
        return;
    }
    m(0x032C, 1);                                  /* SET_STENCIL_TEST_ENABLE */
    m(0x0364, 0x207); m(0x0368, 1);                /* FUNC ALWAYS, REF 1 */
    m(0x036C, 0xFF); m(0x0360, 0xFF);              /* FUNC_MASK, write MASK */
    m(0x0370, 0x1E00); m(0x0374, 0x1E00); m(0x0378, 0x1E01);   /* KEEP KEEP REPLACE */
    m(0x0358, 0);                                  /* mark only: no colour */
    for (k = 0; k < 6; k++) tri(n_tri++, p[k], c[k], NULL);
    m(0x0358, 0x01010101u);
    m(0x0364, 0x202);                              /* EQUAL 1 */
    m(0x0378, 0x1E00);
    quad(-1, -1, 1, 1, STENCIL_Q, 0.5f);           /* full screen: only marked pixels pass */
    m(0x032C, 0);
}

/* ---- step 4e: register combiners (stream from xboxrecomp/tests/nv2a_backend_rc) */

static void mov(uint32_t in, uint32_t out, int final)   /* MOV o[out] <- v[in] */
{
    m(0x0B00, 0);
    m(0x0B04, (1u << 21) | (in << 9) | 0x1Bu);
    m(0x0B08, 2u << 26);
    m(0x0B0C, (0xFu << 12) | (1u << 11) | (out << 3) | (final ? 1u : 0u));
}

enum { R_ZERO = 0, R_C0 = 1, R_FOG = 3, R_V0 = 4, R_V1 = 5, R_T0 = 8, R_T1 = 9, R_T2 = 10, R_T3 = 11, R_R0 = 12 };
#define R_ALPHA  0x10
#define R_INVERT 0x20
#define ICW(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define RC_POS  0x50000u
#define RC_DIF  0x51000u
#define RC_SPE  0x51100u
#define RC_FOG  0x51200u
#define RC_TC0  0x51300u
#define RC_TC1  0x51400u
#define RC_TC2  0x51500u
#define RC_TC3  0x51600u
#define RC_TEX0 0x60000u                  /* 64x32 swizzled A8R8G8B8 */
#define RC_TEX1 0x62000u                  /* 16x16 linear A8R8G8B8, pitch 64 */

static void scene_rc(int four)
{
    /* a quad (two triangles) over most of the surface, w 1..4: strong perspective */
    static const float POS[4][4] = { { 3, 2, 0.5f, 1 }, { 93, 5, 0.5f, 2 }, { 90, 62, 0.5f, 4 }, { 5, 59, 0.5f, 1.5f } };
    static const uint32_t DIF[4] = { 0xFF204080u, 0xC0806040u, 0x80FFC020u, 0xE040A0F0u };
    static const uint32_t SPE[4] = { 0x10102030u, 0x60C04020u, 0x3000C060u, 0x40402080u };
    static const float FOGC[4] = { 1, 2, 3, 4 };
    static const float TC0[4][4] = { { 0.25f, 0.5f, 0, 1 }, { 1.75f, 0.125f, 0, 1.5f },
                                     { 1.5f, 1.875f, 0, 3 }, { -0.5f, 1.25f, 0, 1 } };
    static const float TC1[4][4] = { { 0.5f, 0.25f, 0, 1 }, { 48, 4, 0, 2 }, { 2, 60, 0, 4 }, { -12, 30, 0, 1.5f } };
    static const float TC2[4][4] = { { 3, 1, 0, 1 }, { 5, 2, 0, 1 }, { 7, 3, 0, 1 }, { 9, 4, 0, 1 } };
    static const int idx[6] = { 0, 1, 2, 0, 2, 3 };
    uint32_t i;
    int k, st;
    Nv2aCombiner rc;

    memset(&rc, 0, sizeof rc);
    rc.control = (uint32_t)(four ? 4 : 2) | 0x1000u;   /* per-stage c0 */
    rc.color_icw[0] = ICW(R_T0, R_V0, R_ZERO, R_ZERO);
    rc.alpha_icw[0] = ICW(R_T0 | R_ALPHA, R_V0 | R_ALPHA, R_ZERO, R_ZERO);
    rc.color_icw[1] = ICW(R_R0, R_T1, R_V1, R_ZERO | R_INVERT);   /* r0 * t1 + v1 */
    rc.alpha_icw[1] = ICW(R_R0 | R_ALPHA, R_T1 | R_ALPHA, R_ZERO, R_ZERO);
    /* rc3: r0 = r0 * t3 + t2 (t2 must be black, t3 white), r0.a *= t2.a; then
       r0 = r0 * t3.a + v1 * c0, r0.a *= t3.a */
    rc.color_icw[2] = ICW(R_R0, R_T3, R_T2, R_ZERO | R_INVERT);
    rc.alpha_icw[2] = ICW(R_R0 | R_ALPHA, R_T2 | R_ALPHA, R_ZERO, R_ZERO);
    rc.color_icw[3] = ICW(R_R0, R_T3 | R_ALPHA, R_V1, R_C0);
    rc.alpha_icw[3] = ICW(R_R0 | R_ALPHA, R_T3 | R_ALPHA, R_ZERO, R_ZERO);
    for (st = 0; st < 4; st++) rc.color_ocw[st] = rc.alpha_ocw[st] = R_R0 << 8;
    rc.factor0[0] = 0x11223344u; rc.factor0[1] = 0x55667788u; rc.factor0[3] = 0x80406080u;
    rc.factor1[0] = 0x99AABBCCu;
    rc.final0 = ICW(R_FOG | R_ALPHA, R_R0, R_FOG, R_ZERO);       /* lerp(fog, r0, fog factor) */
    rc.final1 = ICW(R_ZERO, R_ZERO, R_R0 | R_ALPHA, 0);
    rc.final_c0 = 0xDEADBEEFu; rc.final_c1 = 0x01020304u;
    rc.stage_program = 1u | (1u << 5) | (four ? (1u << 15) : 0u);  /* rc3: stage 2 mode 0, stage 3 mode 1 */

    /* vertex program: oPos v0, oD0 v3, oD1 v4, oFog v5, oT0..oT3 v9..v12 */
    m(0x1E9C, 0);
    mov(0, 0, 0); mov(3, 3, 0); mov(4, 4, 0); mov(5, 5, 0); mov(9, 9, 0); mov(10, 10, 0);
    mov(11, 11, 0); mov(12, 12, 1);
    m(0x1EA0, 0);
    m(0x1E94, 2);                                  /* TRANSFORM_EXECUTION_MODE: program */
    for (k = 0; k < 6; k++) {
        int v = idx[k];
        for (i = 0; i < 4; i++) {
            putf(RC_POS + 16 * k + 4 * i, POS[v][i] * (i == 0 ? (float)g_w / SW : i == 1 ? (float)g_h / SH : 1.0f));
            putf(RC_TC0 + 16 * k + 4 * i, !four && i == 3 ? 1.0f : TC0[v][i]);  /* rc: q0 = 1 */
            putf(RC_TC1 + 16 * k + 4 * i, TC1[v][i]);
            putf(RC_TC2 + 16 * k + 4 * i, TC2[v][i]);
            putf(RC_TC3 + 16 * k + 4 * i, TC2[3 - v][i]);
        }
        put32(RC_DIF + 4 * k, DIF[v]);
        put32(RC_SPE + 4 * k, SPE[v]);
        putf(RC_FOG + 4 * k, FOGC[v]);
    }
    m(0x1720, RC_POS); m(0x1760, 2 | (4 << 4) | (16 << 8));     /* v0: float4 */
    m(0x172C, RC_DIF); m(0x176C, 0 | (4 << 4) | (4 << 8));      /* v3: D3DCOLOR */
    m(0x1730, RC_SPE); m(0x1770, 0 | (4 << 4) | (4 << 8));      /* v4: D3DCOLOR */
    m(0x1734, RC_FOG); m(0x1774, 2 | (1 << 4) | (4 << 8));      /* v5: float1 */
    m(0x1744, RC_TC0); m(0x1784, 2 | (4 << 4) | (16 << 8));     /* v9..v12: float4 */
    m(0x1748, RC_TC1); m(0x1788, 2 | (4 << 4) | (16 << 8));
    m(0x174C, RC_TC2); m(0x178C, 2 | (4 << 4) | (16 << 8));
    m(0x1750, RC_TC3); m(0x1790, 2 | (4 << 4) | (16 << 8));

    /* stage 0: swizzled 64x32, a pattern by memory index (both engines decode it);
       stage 1: linear 16x16 gradient. Both wrap. Stage 3 never gets a texture. */
    for (i = 0; i < 64 * 32; i++)
        put32(RC_TEX0 + 4 * i, 0xFF000000u | ((i * 37u) & 0xFFu) << 16 | ((i >> 3) & 0xFFu) << 8
                               | (0xC0u ^ (i & 0x3Fu)));
    for (i = 0; i < 16 * 16; i++)
        put32(RC_TEX1 + 4 * i, 0x80000040u | (i % 16 * 16) << 16 | (i / 16 * 16) << 8);
    m(0x1B00, RC_TEX0); m(0x1B04, (0x06u << 8) | (1u << 16) | (6u << 20) | (5u << 24));
    m(0x1B08, 1 | (1 << 8));
    m(0x1B40, RC_TEX1); m(0x1B44, (0x12u << 8) | (1u << 16));
    m(0x1B50, 64u << 16); m(0x1B5C, (16u << 16) | 16u);
    m(0x1B48, 1 | (1 << 8));
    if (four) {                                    /* stage 2 has a texture, but mode 0 */
        m(0x1B80, RC_TEX1); m(0x1B84, (0x12u << 8) | (1u << 16));
        m(0x1B90, 64u << 16); m(0x1B9C, (16u << 16) | 16u);
        m(0x1B88, 1 | (1 << 8));
    }
    if (four && getenv("BK_RC_ST3")) {             /* texpack only: stage 3 textured too */
        m(0x1BC0, RC_TEX1); m(0x1BC4, (0x12u << 8) | (1u << 16));
        m(0x1BD0, 64u << 16); m(0x1BDC, (16u << 16) | 16u);
        m(0x1BC8, 1 | (1 << 8));
    }

    /* fog: linear, factor 0.25 d; colour R in bits 0-7 */
    m(0x02A4, 1); m(0x029C, 0x2601); m(0x02A8, 0x00332211u);
    mf(0x09C0, 1.0f); mf(0x09C4, 0.25f);

    for (st = 0; st < 8; st++) {
        m(0x0AC0 + 4 * (uint32_t)st, rc.color_icw[st]); m(0x0260 + 4 * (uint32_t)st, rc.alpha_icw[st]);
        m(0x1E40 + 4 * (uint32_t)st, rc.color_ocw[st]); m(0x0AA0 + 4 * (uint32_t)st, rc.alpha_ocw[st]);
        m(0x0A60 + 4 * (uint32_t)st, rc.factor0[st]);   m(0x0A80 + 4 * (uint32_t)st, rc.factor1[st]);
    }
    m(0x0288, rc.final0); m(0x028C, rc.final1);
    m(0x1E20, rc.final_c0); m(0x1E24, rc.final_c1);
    m(0x1E70, rc.stage_program);
    m(0x1E60, rc.control);

    m(0x17FC, 5); m(0x1810, 5u << 24); m(0x17FC, 0);   /* 6 vertices: two triangles */
}

static int dump(const char *out)
{
    FILE *f = fopen(out, "wb");
    uint32_t y;
    if (!f) return 2;
    for (y = 0; y < SH; y++) fwrite(s_mem + COLOR_AT + y * PITCH, 1, SW * 4, f);
    fclose(f);
    return 0;
}

/* Read the backend's high-res target into *px (malloc'd), as a presenter
   would get it from nv2a_backend_vk_frame_image. */
static int hi_read(uint32_t **px, uint32_t *w, uint32_t *h)
{
    Nv2aVkDevice *d = nv2a_backend_vk_device();
    VkImage img = nv2a_backend_vk_frame_image(w, h);
    VkBuffer b; VkDeviceMemory bm; void *p; VkCommandBuffer c;
    VkDeviceSize n;
    if (!d || !img) return 0;
    n = (VkDeviceSize)*w * *h * 4;
    if (nv2a_vk_buffer_create(d, n, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &b, &bm) != VK_SUCCESS) return 0;
    {
        VkCommandBufferAllocateInfo ai; VkCommandBufferBeginInfo bi; VkBufferImageCopy r; VkSubmitInfo si;
        memset(&ai, 0, sizeof ai); memset(&bi, 0, sizeof bi); memset(&r, 0, sizeof r); memset(&si, 0, sizeof si);
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO; ai.commandPool = d->cmd_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
        vkAllocateCommandBuffers(d->dev, &ai, &c);
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        vkBeginCommandBuffer(c, &bi);
        r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; r.imageSubresource.layerCount = 1;
        r.imageExtent.width = *w; r.imageExtent.height = *h; r.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, 1, &r);
        vkEndCommandBuffer(c);
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &c;
        vkQueueSubmit(d->gfx_queue, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(d->gfx_queue);
        vkFreeCommandBuffers(d->dev, d->cmd_pool, 1, &c);
    }
    *px = (uint32_t *)malloc((size_t)n);
    vkMapMemory(d->dev, bm, 0, n, 0, &p);
    if (*px) memcpy(*px, p, (size_t)n);
    vkUnmapMemory(d->dev, bm);
    vkDestroyBuffer(d->dev, b, NULL); vkFreeMemory(d->dev, bm, NULL);
    return *px != NULL;
}

static int hi_dump(const char *out)
{
    uint32_t *px, w, h, hd[2];
    FILE *f;
    if (!hi_read(&px, &w, &h) || !(f = fopen(out, "wb"))) { fprintf(stderr, "no high-res image\n"); return 2; }
    hd[0] = w; hd[1] = h;
    fwrite(hd, 4, 2, f); fwrite(px, 4, (size_t)w * h, f);
    fclose(f); free(px);
    return 0;
}

static int cpu_hi_dump(const char *out)     /* the cpu surface, in hi_dump's format */
{
    uint32_t hd[2] = { g_w, g_h }, y;
    FILE *f = fopen(out, "wb");
    if (!f) return 2;
    fwrite(hd, 4, 2, f);
    for (y = 0; y < g_h; y++) fwrite(s_mem + COLOR_AT + y * PITCH, 1, (size_t)g_w * 4, f);
    fclose(f);
    return 0;
}

/* Frames 2 and 3 of `persist` (see the header). */
static int persist(void)
{
    uint32_t *a, *b, *c, w, h, w2, h2, x, y;
    long diff = 0, miss = 0;
    const float off[3][2] = { { 1.5f, 1.5f }, { 1.9f, 1.6f }, { 1.6f, 1.9f } };
    const uint32_t c3[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    if (!hi_read(&a, &w, &h)) return 2;
    tri(200, off, c3, NULL);              /* off the surface: draws nothing */
    m(0x0130, 0);
    if (!hi_read(&b, &w2, &h2) || w2 != w || h2 != h) return 2;
    for (x = 0; x < w * h; x++) diff += a[x] != b[x];
    for (y = 0; y < 8; y++)               /* the CPU writes guest rows 0-7, columns 0-15 */
        for (x = 0; x < 16; x++) put32(COLOR_AT + y * PITCH + 4 * x, 0xFF00FF00u);
    m(0x0130, 0);
    if (!hi_read(&c, &w2, &h2)) return 2;
    for (y = 0; y < 7 * h / SH; y++)      /* its high-res footprint, less the LINEAR-blended border */
        for (x = 0; x < 15 * w / SW; x++) miss += c[y * w + x] != 0xFF00FF00u;
    printf("persist %ux%u: frame 2 vs frame 1: %ld of %u px differ; guest write seen: %ld of %u footprint px wrong\n",
           w, h, diff, w * h, miss, (7 * h / SH) * (15 * w / SW));
    free(a); free(b); free(c);
    if (w == SW || diff || miss) return 1;
    printf("BK_PERSIST_OK\n");
    return 0;
}

/* ---- perf step: texture cache and per-surface targets ------------------------ */

#pragma weak nv2a_backend_vk_stats          /* absent in the pre-change back end */

/* texcache frame 2: the CPU rewrites the texture in place (same address,
   format, size), then the same kind of scene draws again. */
static void texcache_frame2(void)
{
    uint32_t i, v;
    for (i = 0; i < TW * TW; i++) {
        memcpy(&v, s_mem + TEX_AT + 4 * i, 4);
        put32(TEX_AT + 4 * i, ~v | 0xFF000000u);
    }
    m(0x1D94, 0xF0);
    scene_tex();
    m(0x0130, 0);
}

#define COLOR_AT2 0x100000u                /* flip2's second surface */
static int surf_dump(const char *out, const char *suffix, uint32_t at)   /* hi_dump's format */
{
    char p[512];
    uint32_t hd[2] = { g_w, g_h }, y;
    FILE *f;
    snprintf(p, sizeof p, "%s%s", out, suffix);
    if (!(f = fopen(p, "wb"))) return 2;
    fwrite(hd, 4, 2, f);
    for (y = 0; y < g_h; y++) fwrite(s_mem + at + y * PITCH, 1, (size_t)g_w * 4, f);
    fclose(f);
    return 0;
}

/* flip2: four frames alternating surfaces A, B, A, B; frames 1-2 clear, 3-4
   draw on top (persistence). The cpu run (at BK_CPU_W/H) dumps both surfaces;
   the vk run (NV2A_RENDER_W/H set) dumps both guest surfaces (<out>.a/.b),
   the high-res target after frames 3 and 4 (<out>.ha/.hb), and fails if any
   surface was loaded from guest memory in frames 3-4. */
static int flip2(int ref, const char *out)
{
    Nv2aVkStats s0, s1;
    char p[512];
    int f, r = 0;
    memset(&s0, 0, sizeof s0); memset(&s1, 0, sizeof s1);
    for (f = 1; f <= 4; f++) {
        m(0x0210, f & 1 ? COLOR_AT : COLOR_AT2);
        if (f <= 2) m(0x1D94, 0xF0);
        rnd_tris(10, 0.3f, 0.9f, OPAQUE);
        m(0x0130, 0);
        if (f == 2 && !ref && nv2a_backend_vk_stats) nv2a_backend_vk_stats(&s0);
        if (f >= 3 && !ref) {
            snprintf(p, sizeof p, "%s.h%c", out, f == 3 ? 'a' : 'b');
            if (hi_dump(p)) return 2;
        }
    }
    if (ref) return surf_dump(out, ".ha", COLOR_AT) | surf_dump(out, ".hb", COLOR_AT2);
    if (!nv2a_backend_vk_stats) { printf("flip2: no stats in this back end\n"); return 1; }
    nv2a_backend_vk_stats(&s1);
    printf("flip2: surface loads frames 1-2 %llu, frames 3-4 %llu; writebacks %llu\n",
           (unsigned long long)s0.loads, (unsigned long long)(s1.loads - s0.loads),
           (unsigned long long)s1.writebacks);
    if (s1.loads != s0.loads) { printf("flip2: FAIL: a surface round-tripped through guest memory\n"); r = 1; }
    return r | surf_dump(out, ".a", COLOR_AT) | surf_dump(out, ".b", COLOR_AT2);
}

#define PW 3840u
#define PH 2160u
static Nv2aVkDevice s_pd;
static Nv2aVkPresent s_pp;
static VkBuffer s_prb; static VkDeviceMemory s_prbm;

static int present_setup(void)
{
    const char *ext[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME };
    const char *dext = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkHeadlessSurfaceCreateInfoEXT hci = { VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT, NULL, 0 };
    VkSurfaceKHR surf;
    PFN_vkCreateHeadlessSurfaceEXT mk;
    if (nv2a_vk_device_create_ex(&s_pd, ext, 2, &dext, 1)) { printf("FAIL: device\n"); return 0; }
    mk = (PFN_vkCreateHeadlessSurfaceEXT)vkGetInstanceProcAddr(s_pd.instance, "vkCreateHeadlessSurfaceEXT");
    if (!mk || mk(s_pd.instance, &hci, NULL, &surf)) { printf("FAIL: headless surface\n"); return 0; }
    if (nv2a_vk_present_create(&s_pp, &s_pd, surf, PW, PH)) { printf("FAIL: present_create\n"); return 0; }
    s_pp.fit = NV2A_FIT_ASPECT;           /* the setter must win: FILL below */
    if (nv2a_vk_buffer_create(&s_pd, (VkDeviceSize)s_pp.extent.width * s_pp.extent.height * 4,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &s_prb, &s_prbm)) return 0;
    nv2a_backend_vk_use(&s_pd, &s_pp);
    nv2a_backend_vk_set_fit(NV2A_FIT_FILL);
    nv2a_backend_vk_present_readback(s_prb);
    nv2a_backend_vk_set_render_size(PW, PH);
    return 1;
}

/* After the flip presented: compare the presented corners to the guest's. */
static int present_check(void)
{
    uint8_t *q;
    uint32_t i, black = 0, ew = s_pp.extent.width, eh = s_pp.extent.height, fails = 0, iw, ih;
    int rgba = s_pp.format == VK_FORMAT_R8G8B8A8_UNORM || s_pp.format == VK_FORMAT_R8G8B8A8_SRGB;
    const uint32_t gx[4] = { 0, SW - 1, 0, SW - 1 }, gy[4] = { 0, 0, SH - 1, SH - 1 };
    const uint32_t px[4] = { 0, ew - 1, 0, ew - 1 }, py[4] = { 0, 0, eh - 1, eh - 1 };
    vkQueueWaitIdle(s_pd.gfx_queue);
    nv2a_backend_vk_frame_image(&iw, &ih);
    if (vkMapMemory(s_pd.dev, s_prbm, 0, VK_WHOLE_SIZE, 0, (void **)&q)) return 1;
    for (i = 0; i < ew * eh; i++) black += !(q[4 * i] | q[4 * i + 1] | q[4 * i + 2]);
    printf("present: target %ux%u, swapchain %ux%u fmt %d, fit %d, %u black px\n", iw, ih, ew, eh, s_pp.format, s_pp.fit, black);
    for (i = 0; i < 4; i++) {
        const uint8_t *s0 = q + 4 * ((size_t)py[i] * ew + px[i]);
        uint32_t got = 0xFF000000u | (uint32_t)s0[rgba ? 0 : 2] << 16 | (uint32_t)s0[1] << 8 | s0[rgba ? 2 : 0];
        uint32_t want;
        memcpy(&want, s_mem + COLOR_AT + gy[i] * PITCH + 4 * gx[i], 4);
        printf("  corner %u: presented %06X guest %06X\n", i, got & 0xFFFFFFu, want & 0xFFFFFFu);
        fails += chan_diff(got, want | 0xFF000000u) > 8;
    }
    vkUnmapMemory(s_pd.dev, s_prbm);
    if (fails || black || iw != PW || ih != PH || ew != PW || eh != PH || s_pp.fit != NV2A_FIT_FILL) return 1;
    printf("BK_PRESENT_OK\n");
    return 0;
}

/* ---- hd-menu step: render target as texture: `rtt` ---------------------------
   Surface B (RTT_AT) gets 24 text-like strokes (thin slanted bars, alpha 0x80, no
   blend); then surface A (COLOR_AT) one quad over the whole surface sampling B as a
   LIN_X8R8G8B8 texture (0x1E: alpha must read 1), clamp, texel = pixel. All in g_w x
   g_h, so the cpu run at BK_CPU_W/H is the reference at that size. The vk run also
   dumps guest B (<out>.b), what a back end without the rtt path samples. */
#define RTT_AT 0x200000u
static void scene_rtt(void)
{
    const float qa[3][2] = { { -1, 1 }, { 1, 1 }, { 1, -1 } }, qb[3][2] = { { -1, 1 }, { 1, -1 }, { -1, -1 } };
    const float ua[3][2] = { { 0, 0 }, { (float)g_w, 0 }, { (float)g_w, (float)g_h } };
    const float ub[3][2] = { { 0, 0 }, { (float)g_w, (float)g_h }, { 0, (float)g_h } };
    const uint32_t w3[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu }, s3[3] = { 0x80FFFFFFu, 0x80FFFFFFu, 0x80FFFFFFu };
    uint32_t i, n = 0;
    m(0x0210, RTT_AT); m(0x1D90, 0xFF000000u); m(0x1D94, 0xF0);   /* B: black, so A is all "drawn" */
    for (i = 0; i < 24; i++) {            /* a stroke: two triangles, ~2 guest px wide */
        float cx = rndf(-0.85f, 0.85f), cy = rndf(-0.85f, 0.85f), a = rndf(0.0f, 3.14159f), l = rndf(0.1f, 0.3f);
        float dx = cosf(a) * l, dy = sinf(a) * l, nx = -sinf(a) * 0.02f, ny = cosf(a) * 0.03f;
        const float p0[3][2] = { { cx - dx - nx, cy - dy - ny }, { cx + dx - nx, cy + dy - ny }, { cx + dx + nx, cy + dy + ny } };
        const float p1[3][2] = { { cx - dx - nx, cy - dy - ny }, { cx + dx + nx, cy + dy + ny }, { cx - dx + nx, cy - dy + ny } };
        tri(n++, p0, s3, NULL); tri(n++, p1, s3, NULL);
    }
    m(0x1B00, RTT_AT);                    /* SET_TEXTURE_OFFSET: surface B */
    m(0x1B04, 0x1Eu << 8);                /* SET_TEXTURE_FORMAT: LIN_X8R8G8B8 */
    m(0x1B08, 3u | (3u << 8));            /* clamp, clamp */
    m(0x1B10, PITCH << 16);               /* SET_TEXTURE_CONTROL1: pitch */
    m(0x1B1C, (g_w << 16) | g_h);         /* SET_TEXTURE_IMAGE_RECT */
    m(0x0210, COLOR_AT); m(0x1D90, CLEAR_ARGB); m(0x1D94, 0xF0);
    tri(n++, qa, w3, ua); tri(n++, qb, w3, ub);
}

/* rttcmp: the vk high-res image and guest B upscaled nearest (what sampling guest
   memory gives), each against the cpu high-res reference: pixels off by > 8. The
   rtt image must be within scmp's bar (checked there) and have under a quarter of
   the guest upscale's misses: sharper, not just different. */
static uint32_t *hi_load(const char *p, uint32_t *w, uint32_t *h);
static int rttcmp(const char *pchi, const char *phi, const char *pgb)
{
    uint32_t *C, *H, *G, cw, ch, w, h, gw, gh, X, Y;
    long vk = 0, up = 0;
    int r;
    if (!(C = hi_load(pchi, &cw, &ch)) || !(H = hi_load(phi, &w, &h)) || !(G = hi_load(pgb, &gw, &gh))) return 2;
    if (cw != w || ch != h || gw != SW || gh != SH) return 2;
    for (Y = 0; Y < h; Y++)
        for (X = 0; X < w; X++) {
            uint32_t c = C[Y * w + X] | 0xFF000000u;   /* 0x1E: alpha reads 1 */
            vk += chan_diff(H[Y * w + X], c) > 8;
            up += chan_diff(G[(Y * SH / h) * SW + X * SW / w] | 0xFF000000u, c) > 8;
        }
    r = !(vk * 4 < up);
    printf("rtt@%ux%u sharpness: %ld px off the cpu reference sampling the target, %ld sampling guest memory upscaled: %s\n",
           w, h, vk, up, r ? "NOT sharper" : "ok");
    free(C); free(H); free(G);
    return r;
}

static int run(const char *scn, const char *engine, const char *out)
{
    int filt = !strcmp(scn, "bilin") || !strcmp(scn, "aniso");
    int textured = !strcmp(scn, "tex") || !strcmp(scn, "texcache") || !strcmp(scn, "texrw") || !strcmp(scn, "rtt") || filt;
    int ref = !strcmp(engine, "cpu");
    const char *hi = getenv("BK_HI");
    if (ref && getenv("BK_CPU_W") && getenv("BK_CPU_H")) {
        g_w = (uint32_t)atoi(getenv("BK_CPU_W")); g_h = (uint32_t)atoi(getenv("BK_CPU_H"));
    }
    int state = strcmp(scn, "untex") && strcmp(scn, "flip2") && !textured;
    if (!strcmp(engine, "present") && !present_setup()) return 1;
    if (!ref)
        nv2a_backend_register_with_present_sync(nv2a_backend_vk(), nv2a_backend_vk_present_sync);
    if (state) g_zscale = ZS;
    setup(textured);
    m(0x1D90, CLEAR_ARGB);                /* SET_COLOR_CLEAR_VALUE */
    if (!strcmp(scn, "flip2")) return flip2(ref, out);
    if (state) {
        m(0x0208, 0x0028);                /* SET_SURFACE_FORMAT: A8R8G8B8, Z24S8 */
        m(0x0214, ZETA_AT);               /* SET_SURFACE_ZETA_OFFSET */
        m(0x1D8C, 0xFFFFFF00u);           /* ZSTENCIL_CLEAR_VALUE: far, stencil 0 */
        m(0x1D94, 0xF3);                  /* CLEAR_SURFACE: colour, Z, stencil */
    } else {
        m(0x1D94, 0xF0);                  /* CLEAR_SURFACE: colour */
    }
    if (getenv("BK_WCLIP_FULL")) {        /* a window clip covering the surface: must change nothing */
        const int full[4] = { 0, 0, (int)SW, (int)SH };
        m(0x02B4, 0); wc_rect(0, full);
    }
    if (filt) { tex_setup(); if (!strcmp(scn, "bilin")) scene_bilin(); else scene_aniso(); }
    else if (!strcmp(scn, "texrw")) { tex_setup(); scene_texrw(); }
    else if (!strcmp(scn, "rtt")) scene_rtt();
    else if (textured) { tex_setup(); scene_tex(); }      /* texcache: frame 1 */
    else if (!strcmp(scn, "untex")) scene_untex();
    else if (!strcmp(scn, "blend")) scene_blend();
    else if (!strcmp(scn, "mask")) scene_mask();
    else if (!strcmp(scn, "alpha")) scene_alpha();
    else if (!strcmp(scn, "depth")) scene_depth();
    else if (!strcmp(scn, "cull")) scene_cull(ref);
    else if (!strcmp(scn, "stencil")) scene_stencil(ref);
    else if (!strcmp(scn, "rc")) scene_rc(0);
    else if (!strcmp(scn, "rc3")) scene_rc(1);
    else if (!strcmp(scn, "wclip")) scene_wclip();
    else if (!strcmp(scn, "split")) scene_split(1);
    else if (!strcmp(scn, "split4")) scene_split(2);
    else { fprintf(stderr, "unknown scenario %s\n", scn); return 2; }
    m(0x0130, 0);                         /* end of frame: present_sync, present, flip */
    if (!strcmp(scn, "texcache")) {
        texcache_frame2();
        if (!ref && nv2a_backend_vk_stats) {
            Nv2aVkStats st;
            nv2a_backend_vk_stats(&st);
            printf("texcache: texture hashes %llu, uploads %llu (%llu B), hits %llu\n",
                   (unsigned long long)st.tex_hashes, (unsigned long long)st.tex_uploads,
                   (unsigned long long)st.tex_upload_bytes, (unsigned long long)st.tex_hits);
        }
    }
    if (!ref && (getenv("NV2A_TEX_DUMP") || getenv("NV2A_TEX_PACK"))) {
        Nv2aVkStats st;
        nv2a_backend_vk_stats(&st);
        printf("texstats %s: dumped %llu, replaced %llu\n", scn,
               (unsigned long long)st.tex_dumped, (unsigned long long)st.tex_replaced);
    }
    if (g_w == SW && dump(out)) return 2;
    if (!ref && !strcmp(scn, "rtt") && surf_dump(out, ".b", RTT_AT)) return 2;
    if (!strcmp(engine, "persist")) return persist();
    if (!strcmp(engine, "present")) return present_check();
    if (hi && (ref ? cpu_hi_dump(hi) : hi_dump(hi))) return 2;
    if (!strcmp(scn, "depth")) {
        char zo[512];
        depth_probe();
        m(0x0130, 0);
        snprintf(zo, sizeof zo, "%s.z", out);
        return dump(zo);
    }
    return 0;
}

static int chan_diff(uint32_t a, uint32_t b)
{
    int k, d = 0;
    for (k = 0; k < 32; k += 8) {
        int x = abs((int)((a >> k) & 0xFF) - (int)((b >> k) & 0xFF));
        if (x > d) d = x;
    }
    return d;
}

static int load(const char *pa, uint32_t *A)
{
    FILE *fa = fopen(pa, "rb");
    int ok = fa && fread(A, 4, SW * SH, fa) == SW * SH;
    if (fa) fclose(fa);
    if (!ok) fprintf(stderr, "cannot read %s\n", pa);
    return ok;
}

/* A (cpu) vs B: 0 when interior 0 and bad <= maxbad percent */
static int cmp_px(const char *scn, const uint32_t *A, const uint32_t *B, uint32_t W, uint32_t Hh, double maxbad)
{
    long same = 0, within1 = 0, bad = 0, edge = 0, interior = 0, maxd = 0, drawn = 0;
    uint32_t x, y;
    for (y = 0; y < Hh; y++)
        for (x = 0; x < W; x++) {
            uint32_t a = A[y * W + x], b = B[y * W + x];
            int d = chan_diff(a, b), boundary = 0, dx, dy;
            if (a != CLEAR_ARGB) drawn++;
            if (d > maxd) maxd = d;
            if (d == 0) { same++; continue; }
            if (d <= 1) { within1++; continue; }
            bad++;
            for (dy = -1; dy <= 1; dy++)
                for (dx = -1; dx <= 1; dx++) {
                    int nx = (int)x + dx, ny = (int)y + dy;
                    if (nx < 0 || ny < 0 || nx >= (int)W || ny >= (int)Hh) continue;
                    if (chan_diff(A[ny * W + nx], a) > 8) boundary = 1;
                }
            if (boundary) edge++; else interior++;
            if (!boundary && interior <= 5)
                fprintf(stderr, "  interior mismatch at (%u,%u): cpu %08X vk %08X\n", x, y, a, b);
        }
    {
        long total = (long)W * Hh;
        double badpct = 100.0 * (double)bad / (double)total;
        printf("%s: %ld px, drawn by cpu %ld | identical %ld, within 1 step %ld, bad %ld (%.2f%%: edge %ld, interior %ld), max channel diff %ld\n",
               scn, total, drawn, same, within1, bad, badpct, edge, interior, maxd);
        if (drawn > total / 4 && interior == 0 && badpct <= maxbad) return 0;
    }
    return 1;
}

static int cmp1(const char *scn, const char *pa, const char *pb)
{
    static uint32_t A[SW * SH], B[SW * SH];
    if (!load(pa, A) || !load(pb, B)) return 2;
    return cmp_px(scn, A, B, SW, SH, 0.5);
}

static uint32_t *hi_load(const char *p, uint32_t *w, uint32_t *h)
{
    uint32_t hd[2], *H = NULL;
    FILE *f = fopen(p, "rb");
    if (f && fread(hd, 4, 2, f) == 2 && (H = (uint32_t *)malloc((size_t)hd[0] * hd[1] * 4))
        && fread(H, 4, (size_t)hd[0] * hd[1], f) == (size_t)hd[0] * hd[1]) { *w = hd[0]; *h = hd[1]; }
    else { free(H); H = NULL; fprintf(stderr, "cannot read %s\n", p); }
    if (f) fclose(f);
    return H;
}

/* Box-downsample H (w x h) to SW x SH: each guest pixel averages the target
   pixels whose centres fall inside it. */
static void box(const uint32_t *H, uint32_t w, uint32_t h, uint32_t *D)
{
    double sx = (double)w / SW, sy = (double)h / SH;
    uint32_t x, y, X, Y;
    for (y = 0; y < SH; y++)
        for (x = 0; x < SW; x++) {
            uint32_t x0 = (uint32_t)ceil(x * sx - 0.5), x1 = (uint32_t)ceil((x + 1) * sx - 0.5);
            uint32_t y0 = (uint32_t)ceil(y * sy - 0.5), y1 = (uint32_t)ceil((y + 1) * sy - 0.5);
            double acc[4] = { 0, 0, 0, 0 }; uint32_t n = 0, v = 0; int k;
            for (Y = y0; Y < y1; Y++)
                for (X = x0; X < x1; X++, n++)
                    for (k = 0; k < 4; k++) acc[k] += (H[Y * w + X] >> (8 * k)) & 0xFF;
            for (k = 0; k < 4; k++) v |= (uint32_t)(acc[k] / n + 0.5) << (8 * k);
            D[y * SW + x] = v;
        }
}

static int scmp(const char *scn, const char *pcpu, const char *pchi, const char *phi, const char *pnat)
{
    static uint32_t A[SW * SH], N[SW * SH], DC[SW * SH], DV[SW * SH];
    uint32_t *C, *H, w, h, cw, ch, X, Y;
    long near = 0, detail = 0;
    double sx, sy;
    char lab[64];
    int r;
    if (!load(pcpu, A) || !load(pnat, N) || !(C = hi_load(pchi, &cw, &ch)) || !(H = hi_load(phi, &w, &h))) return 2;
    if (cw != w || ch != h) { fprintf(stderr, "size %ux%u vs %ux%u\n", cw, ch, w, h); return 2; }
    sx = (double)w / SW; sy = (double)h / SH;
    snprintf(lab, sizeof lab, "%s@%ux%u", scn, w, h);
    r = cmp_px(lab, C, H, w, h, 3.0);                 /* high-res, pixel for pixel */
    box(C, w, h, DC); box(H, w, h, DV);
    snprintf(lab, sizeof lab, "%s@%ux%u box", scn, w, h);
    r |= cmp_px(lab, DC, DV, SW, SH, 3.0);           /* both box-downsampled */
    snprintf(lab, sizeof lab, "  info %s@%ux%u box vs native cpu", scn, w, h);
    cmp_px(lab, A, DV, SW, SH, 100.0);
    for (Y = 0; Y < h; Y++)               /* near an edge: the native pixel has a differing neighbour */
        for (X = 0; X < w; X++) {
            int gx = (int)(X / sx), gy = (int)(Y / sy), dx, dy, edge = 0;
            uint32_t nv = N[gy * SW + gx];
            for (dy = -1; dy <= 1; dy++)
                for (dx = -1; dx <= 1; dx++)
                    if (gx + dx >= 0 && gy + dy >= 0 && gx + dx < (int)SW && gy + dy < (int)SH
                        && chan_diff(N[(gy + dy) * SW + gx + dx], nv) > 8) edge = 1;
            if (!edge) continue;
            near++;
            detail += chan_diff(H[Y * w + X], nv) > 8;
        }
    printf("%s@%ux%u detail: %ld of %ld near-edge px differ from native upscaled nearest (%.2f%%)\n",
           scn, w, h, detail, near, near ? 100.0 * detail / near : 0.0);
    free(C); free(H);
    if (r || !near || 100.0 * detail / near <= 1.0) return 1;
    printf("%s@%ux%u ok\n", scn, w, h);
    return 0;
}

/* Writeback quality: the guest copy of a scaled run against the native CPU
   frame and against the CPU's high-res frame box-downsampled; mean absolute
   channel error and the cmp_px row for each. Info only (measures before/after). */
static double mae(const uint32_t *A, const uint32_t *B)
{
    double s = 0; uint32_t i; int k;
    for (i = 0; i < SW * SH; i++)
        for (k = 0; k < 32; k += 8) s += abs((int)((A[i] >> k) & 0xFF) - (int)((B[i] >> k) & 0xFF));
    return s / (SW * SH * 4.0);
}
static int wbq(const char *scn, const char *pcpu, const char *pchi, const char *pvk)
{
    static uint32_t A[SW * SH], V[SW * SH], DC[SW * SH];
    uint32_t *C, cw, ch;
    char lab[64];
    if (!load(pcpu, A) || !load(pvk, V) || !(C = hi_load(pchi, &cw, &ch))) return 2;
    box(C, cw, ch, DC);
    snprintf(lab, sizeof lab, "wbq %s@%ux%u vs native cpu (mae %.3f)", scn, cw, ch, mae(A, V));
    cmp_px(lab, A, V, SW, SH, 100.0);
    snprintf(lab, sizeof lab, "wbq %s@%ux%u vs box(cpu %ux%u) (mae %.3f)", scn, cw, ch, cw, ch, mae(DC, V));
    cmp_px(lab, DC, V, SW, SH, 100.0);
    free(C);
    return 0;
}

/* flip2: per surface, the high-res target after its last frame vs the CPU at
   that size (pixel for pixel), and the guest copy vs the CPU's box-downsampled. */
static int f2cmp(const char *pcpu, const char *pvk)
{
    static uint32_t D[SW * SH];
    int r = 0, k;
    for (k = 0; k < 2; k++) {
        char p[512], lab[64];
        uint32_t *C, *H, *G, cw, ch, w, h, gw, gh;
        snprintf(p, sizeof p, "%s.h%c", pcpu, 'a' + k); C = hi_load(p, &cw, &ch);
        snprintf(p, sizeof p, "%s.h%c", pvk, 'a' + k);  H = hi_load(p, &w, &h);
        snprintf(p, sizeof p, "%s.%c", pvk, 'a' + k);   G = hi_load(p, &gw, &gh);
        if (!C || !H || !G || cw != w || ch != h || gw != SW || gh != SH) { free(C); free(H); free(G); return 2; }
        snprintf(lab, sizeof lab, "flip2 %c@%ux%u", 'A' + k, w, h);
        r |= cmp_px(lab, C, H, w, h, 3.0);
        box(C, w, h, D);
        snprintf(lab, sizeof lab, "flip2 %c guest vs box(cpu %ux%u)", 'A' + k, w, h);
        r |= cmp_px(lab, D, G, SW, SH, 3.0);
        free(C); free(H); free(G);
    }
    if (!r) printf("BK_FLIP2_OK\n");
    return r;
}

/* ---- tex step: checks --------------------------------------------------------- */

/* png4x: in.png nearest-upscaled 4x into out.png; with recolour, RGB inverted. */
static int png4x(const char *in, const char *out, int recolour)
{
    int w, h, c, x, y, k, r;
    uint8_t *a = stbi_load(in, &w, &h, &c, 4), *b;
    if (!a || !(b = (uint8_t *)malloc((size_t)w * h * 64))) { fprintf(stderr, "cannot read %s\n", in); return 2; }
    for (y = 0; y < 4 * h; y++)
        for (x = 0; x < 4 * w; x++)
            for (k = 0; k < 4; k++) {
                uint8_t v = a[4 * ((y / 4) * w + x / 4) + k];
                b[4 * (y * 4 * w + x) + k] = recolour && k < 3 ? (uint8_t)(255 - v) : v;
            }
    r = !stbi_write_png(out, 4 * w, 4 * h, 4, b, 16 * w);
    stbi_image_free(a); free(b);
    return r;
}

/* regcmp: a recoloured pack (b) against the original (a) must change exactly
   the textured region: every drawn pixel of a (here all textured), none other. */
static int regcmp(const char *pa, const char *pb)
{
    static uint32_t A[SW * SH], B[SW * SH];
    long in = 0, chg = 0, out = 0;
    uint32_t i;
    if (!load(pa, A) || !load(pb, B)) return 2;
    for (i = 0; i < SW * SH; i++) {
        if (A[i] != CLEAR_ARGB) { in++; chg += A[i] != B[i]; }
        else out += A[i] != B[i];
    }
    printf("texpack recolour: textured region %ld px, %ld changed (%.2f%%); outside %ld changed\n",
           in, chg, in ? 100.0 * chg / in : 0.0, out);
    return !(in > SW * SH / 4 && out == 0 && chg * 100 >= in * 99);
}

/* bilcmp: scene_bilin() through the back end against bilinear computed here
   (texel centres at +0.5, U wrap, V mirror), max channel diff <= 2. */
static int wrapc(int c, int n, int mode)
{
    int m2;
    if (mode == 1) return ((c % n) + n) % n;
    if (mode == 2) { m2 = ((c % (2 * n)) + 2 * n) % (2 * n); return m2 < n ? m2 : 2 * n - 1 - m2; }
    return c < 0 ? 0 : c >= n ? n - 1 : c;
}
static int bilcmp(const char *pv)
{
    static uint32_t V[SW * SH];
    uint32_t x, y;
    int maxd = 0, d, k, j;
    if (!load(pv, V)) return 2;
    for (y = 0; y < SH; y++)
        for (x = 0; x < SW; x++) {
            float u = BU0 + (BU1 - BU0) * ((float)x + 0.5f) / SW - 0.5f, v = BU0 + (BU1 - BU0) * ((float)y + 0.5f) / SH - 0.5f;
            int x0 = (int)floorf(u), y0 = (int)floorf(v);
            float wx = u - (float)x0, wy = v - (float)y0, acc[4] = { 0, 0, 0, 0 };
            uint32_t ref = 0;
            for (k = 0; k < 4; k++) {
                uint32_t t = tex_texel((uint32_t)wrapc(x0 + (k & 1), TW, 1), (uint32_t)wrapc(y0 + (k >> 1), TW, 2));
                float wt = (k & 1 ? wx : 1 - wx) * (k >> 1 ? wy : 1 - wy);
                for (j = 0; j < 4; j++) acc[j] += wt * (float)((t >> (8 * j)) & 0xFF);
            }
            for (j = 0; j < 4; j++) ref |= (uint32_t)floorf(acc[j] + 0.5f) << (8 * j);
            d = chan_diff(ref, V[y * SW + x]);
            if (d > maxd) maxd = d;
        }
    printf("bilinear vs CPU reference: max channel diff %d\n", maxd);
    return maxd > 2;
}

/* anicmp: the plane at aniso 1 and 16 (trilinear) against the CPU drawing it at
   8x8 the size, box-downsampled (64 point samples a pixel): 16 must differ from
   1 and be closer to the supersampled reference (mean abs channel error). */
static int anicmp(const char *p1, const char *p16, const char *phi)
{
    static uint32_t A[SW * SH], B[SW * SH], R[SW * SH];
    uint32_t *C, cw, ch, i;
    long dif = 0;
    double e1, e16;
    if (!load(p1, A) || !load(p16, B) || !(C = hi_load(phi, &cw, &ch))) return 2;
    box(C, cw, ch, R);
    for (i = 0; i < SW * SH; i++) dif += chan_diff(A[i], B[i]) > 2;
    e1 = mae(A, R); e16 = mae(B, R);
    printf("aniso: 1 vs 16: %ld px differ (> 2 steps); mean abs error vs %ux%u box: aniso 1 %.3f, aniso 16 %.3f\n",
           dif, cw, ch, e1, e16);
    free(C);
    return !(dif * 100 > SW * SH && e16 < e1);
}

static int cmp(const char *scn, const char *pa, const char *pb)
{
    int r = cmp1(scn, pa, pb);
    char up[32]; size_t i;
    if (!strcmp(scn, "depth")) {          /* and the depth buffer, read back */
        char za[512], zb[512];
        snprintf(za, sizeof za, "%s.z", pa); snprintf(zb, sizeof zb, "%s.z", pb);
        r |= cmp1("depth.z", za, zb);
    }
    if (r) return r;
    for (i = 0; scn[i] && i < sizeof up - 1; i++) up[i] = (char)(scn[i] >= 'a' && scn[i] <= 'z' ? scn[i] - 32 : scn[i]);
    up[i] = 0;
    printf("BK_%s_OK\n", up);
    return 0;
}

int main(int argc, char **argv)
{
    setenv("NV2A_TEX_FILTER", "nearest", 0);   /* the oracle is the exact original; a test may ask otherwise */
    if (argc == 5 && !strcmp(argv[1], "cmp")) return cmp(argv[2], argv[3], argv[4]);
    if (argc == 3 && !strcmp(argv[1], "wexp")) return wexp(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "f2cmp")) return f2cmp(argv[2], argv[3]);
    if ((argc == 4 || argc == 5) && !strcmp(argv[1], "png4x")) return png4x(argv[2], argv[3], argc == 5);
    if (argc == 4 && !strcmp(argv[1], "regcmp")) return regcmp(argv[2], argv[3]);
    if (argc == 5 && !strcmp(argv[1], "rttcmp")) return rttcmp(argv[2], argv[3], argv[4]);
    if (argc == 3 && !strcmp(argv[1], "bilcmp")) return bilcmp(argv[2]);
    if (argc == 5 && !strcmp(argv[1], "anicmp")) return anicmp(argv[2], argv[3], argv[4]);
    if (argc == 6 && !strcmp(argv[1], "wbq")) return wbq(argv[2], argv[3], argv[4], argv[5]);
    if (argc == 7 && !strcmp(argv[1], "scmp")) return scmp(argv[2], argv[3], argv[4], argv[5], argv[6]);
    if (argc == 4) return run(argv[1], argv[2], argv[3]);
    fprintf(stderr, "usage: bk_diff <untex|tex|blend|depth|alpha|cull|mask|stencil|rc|rc3|texcache|flip2> <cpu|vk> <out>"
                    " | bk_diff cmp <scn> <a> <b>\n");
    return 2;
}
