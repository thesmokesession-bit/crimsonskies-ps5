/* The register combiners and texture stages 1-3, seen through a back end.
 *
 * A title's method stream sets up a two-stage combiner program (t0 * diffuse,
 * then * t1 + specular, then fog in the final combiner), a swizzled stage 0
 * and a linear stage 1 texture and a vertex program that hands per-vertex
 * specular, fog and two texture coordinates (stage 1 projective, q != 1)
 * through. One triangle is drawn twice:
 *
 *   1. into a recording back end, which must receive the exact combiner
 *      words the methods wrote, stage 1's texture, and per-vertex extras
 *      equal to the values derived by hand from the program's inputs;
 *   2. on the CPU (no back end), and every pixel the CPU drew must equal
 *      nv2a_rc_eval() of the inputs a GPU would derive from the recorded
 *      batch alone, as nv2a_backend.h describes (affine colours and fog,
 *      perspective-correct u, v, q, then u/q).
 *
 * Prints BACKEND_RC_OK when every check holds. */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"
#include "nv2a_combiner.h"

#define MEM_BYTES 0x20000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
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
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

/* ---- the recording back end -------------------------------------------- */
static struct {
    int draws, has_rc, has_extra, has_tex0;
    uint32_t count;
    Nv2aVertex v[3];
    Nv2aVertexExtra x[3];
    Nv2aCombinerState cs;
    Nv2aTexture tex0;
    int has_stage[3];
    Nv2aTexture stage[3];
} R;

static void rec_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    int i;
    (void)s;
    R.draws++;
    R.count = b->count;
    memcpy(R.v, b->vertices, sizeof R.v);
    R.has_tex0 = b->texture != NULL;
    if (b->texture) R.tex0 = *b->texture;
    R.has_rc = b->combiner != NULL;
    if (b->combiner) R.cs = *b->combiner;
    R.has_extra = b->extra != NULL;
    if (b->extra) memcpy(R.x, b->extra, sizeof R.x);
    for (i = 0; i < 3; i++) {
        R.has_stage[i] = b->stage_texture[i] != NULL;
        if (b->stage_texture[i]) R.stage[i] = *b->stage_texture[i];
    }
}
static const Nv2aBackend s_rec = { NULL, rec_draw, NULL };

/* ---- driving the executor ---------------------------------------------- */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }
static void put32(uint32_t at, uint32_t v) { memcpy(s_mem + at, &v, 4); }
static void putf(uint32_t at, float f) { memcpy(s_mem + at, &f, 4); }
static uint32_t get32(uint32_t at) { uint32_t v; memcpy(&v, s_mem + at, 4); return v; }

static int s_fail, s_checks;
#define CHECK(c) do { s_checks++; if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)
static int near_(float a, float b) { return fabsf(a - b) < 1e-4f; }

/* vertex program: MOV o[out] <- v[in], all components */
static void mov(uint32_t in, uint32_t out, int final)
{
    m(0x0B00, 0);
    m(0x0B04, (1u << 21) | (in << 9) | 0x1Bu);            /* MAC mov, A = v[in].xyzw */
    m(0x0B08, 2u << 26);                                   /* A mux: input */
    m(0x0B0C, (0xFu << 12) | (1u << 11) | (out << 3) | (final ? 1u : 0u));
}

enum { ZERO = 0, FOG = 3, V0 = 4, V1 = 5, T0 = 8, T1 = 9, R0 = 12 };
#define ALPHA 0x10
#define INVERT 0x20
#define ICW(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

#define FB      0x8000u          /* 64x64 A8R8G8B8, pitch 256 */
#define TEX0    0x10000u         /* 64x32 swizzled A8R8G8B8 */
#define TEX1    0x12000u         /* 16x16 linear A8R8G8B8, pitch 64 */
#define TEX0_C  0xFF8040C0u
static uint32_t tex1_c(int u, int v) { return 0x80000040u | (uint32_t)(u * 16) << 16 | (uint32_t)(v * 16) << 8; }

/* the vertices: screen position with clip w, colours, fog coordinate,
 * stage 0 (s, t) and stage 1 (s, t, 0, q) */
static const float POS[3][4] = { { 4, 4, 0.5f, 1 }, { 60, 6, 0.5f, 2 }, { 8, 58, 0.5f, 4 } };
static const uint32_t DIF[3] = { 0xFF204080u, 0xC0806040u, 0x80FFC020u };
static const uint32_t SPE[3] = { 0x10102030u, 0x20304050u, 0x30000060u };
static const float FOGC[3] = { 1, 2, 3 };
static const float TC0[3][2] = { { 0.25f, 0.5f }, { 0.75f, 0.125f }, { 0.5f, 0.875f } };
/* stage 1 is linear: texels, projective (u/q: 0.5 .. 12, v/q: 0.25 .. 10) */
static const float TC1[3][4] = { { 0.5f, 0.25f, 0, 1 }, { 24, 4, 0, 2 }, { 2, 40, 0, 4 } };

static Nv2aCombiner expect_rc(void)
{
    Nv2aCombiner rc;
    memset(&rc, 0, sizeof rc);
    rc.control = 2 | 0x1000;                       /* two stages, per-stage c0 */
    rc.stage_program = 1 | (1 << 5);               /* stages 0, 1: PROJECT2D */
    rc.color_icw[0] = ICW(T0, V0, ZERO, ZERO);
    rc.alpha_icw[0] = ICW(T0 | ALPHA, V0 | ALPHA, ZERO, ZERO);
    rc.color_ocw[0] = R0 << 8;
    rc.alpha_ocw[0] = R0 << 8;
    rc.color_icw[1] = ICW(R0, T1, V1, ZERO | INVERT);   /* r0 * t1 + v1 */
    rc.alpha_icw[1] = ICW(R0 | ALPHA, T1 | ALPHA, ZERO, ZERO);
    rc.color_ocw[1] = R0 << 8;
    rc.alpha_ocw[1] = R0 << 8;
    rc.factor0[0] = 0x11223344u; rc.factor0[1] = 0x55667788u;
    rc.factor1[0] = 0x99AABBCCu;
    rc.final0 = ICW(FOG | ALPHA, R0, FOG, ZERO);   /* lerp(fog, r0, fog factor) */
    rc.final1 = ICW(ZERO, ZERO, R0 | ALPHA, 0);
    rc.final_c0 = 0xDEADBEEFu; rc.final_c1 = 0x01020304u;
    return rc;
}

static void program_combiners(const Nv2aCombiner *rc)
{
    int s;
    for (s = 0; s < 8; s++) {
        m(0x0AC0 + 4 * s, rc->color_icw[s]);
        m(0x0260 + 4 * s, rc->alpha_icw[s]);
        m(0x1E40 + 4 * s, rc->color_ocw[s]);
        m(0x0AA0 + 4 * s, rc->alpha_ocw[s]);
        m(0x0A60 + 4 * s, rc->factor0[s]);
        m(0x0A80 + 4 * s, rc->factor1[s]);
    }
    m(0x0288, rc->final0); m(0x028C, rc->final1);
    m(0x1E20, rc->final_c0); m(0x1E24, rc->final_c1);
    m(0x1E70, rc->stage_program);
    m(0x1E60, rc->control);
}

static void draw(void) { m(0x17FC, 5); m(0x1810, 2u << 24); m(0x17FC, 0); }

/* What a GPU computes at pixel (px, py) from the recorded batch alone. */
static int model_pixel(float px, float py, uint32_t *argb)
{
    const Nv2aVertex *a = &R.v[0], *b = &R.v[1], *c = &R.v[2];
    float w0 = (b->x - a->x) * (py - a->y) - (b->y - a->y) * (px - a->x);
    float w1 = (c->x - b->x) * (py - b->y) - (c->y - b->y) * (px - b->x);
    float w2 = (a->x - c->x) * (py - c->y) - (a->y - c->y) * (px - c->x);
    float area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
    float l[3], v0[4], v1[4], fog[4], t[4][4], out[4], col[3][4], spe[3][4], pw, u, v, q;
    int k, j;

    if (!((w0 >= 0 && w1 >= 0 && w2 >= 0) || (w0 <= 0 && w1 <= 0 && w2 <= 0)))
        return 0;
    l[0] = w1 / area; l[1] = w2 / area; l[2] = w0 / area;
    for (k = 0; k < 3; k++) {
        nv2a_rc_unpack(R.v[k].diffuse, col[k]);
        nv2a_rc_unpack(R.x[k].specular, spe[k]);
    }
    nv2a_rc_unpack(R.cs.fog_color, fog);
    fog[3] = 0;
    for (j = 0; j < 4; j++) {
        v0[j] = v1[j] = 0;
        for (k = 0; k < 3; k++) { v0[j] += l[k] * col[k][j]; v1[j] += l[k] * spe[k][j]; }
    }
    for (k = 0; k < 3; k++) fog[3] += l[k] * R.x[k].fog;
    /* stage 0 is one colour; stage 1: extra uv[0] and q[1], each
     * perspective-correct (weights l * rhw), then u/q, nearest, wrap */
    nv2a_rc_unpack(R.has_tex0 ? TEX0_C : 0xFFFFFFFFu, t[0]);
    pw = u = v = q = 0;
    for (k = 0; k < 3; k++) {
        float wk = l[k] * R.v[k].rhw;
        pw += wk;
        u += wk * R.x[k].uv[0][0]; v += wk * R.x[k].uv[0][1]; q += wk * R.x[k].q[1];
    }
    u /= pw; v /= pw; q /= pw;
    if (R.has_stage[0]) {
        int iu = ((int)floorf(u / q) % 16 + 16) % 16, iv = ((int)floorf(v / q) % 16 + 16) % 16;
        nv2a_rc_unpack(tex1_c(iu, iv), t[1]);
    } else {
        t[1][0] = t[1][1] = t[1][2] = t[1][3] = 1;
    }
    for (k = 2; k < 4; k++) { t[k][0] = t[k][1] = t[k][2] = 0; t[k][3] = 1; }
    nv2a_rc_eval(&R.cs.rc, v0, v1, fog, (const float (*)[4])t, out);
    {
        uint32_t bb[4];
        for (j = 0; j < 4; j++) bb[j] = (uint32_t)(out[j] * 255.0f + 0.5f);
        *argb = bb[3] << 24 | bb[0] << 16 | bb[1] << 8 | bb[2];
    }
    return 1;
}

static int chan_diff(uint32_t x, uint32_t y)
{
    int s, d = 0;
    for (s = 0; s < 32; s += 8) {
        int e = abs((int)((x >> s) & 0xFF) - (int)((y >> s) & 0xFF));
        if (e > d) d = e;
    }
    return d;
}

int main(void)
{
    Nv2aCombiner rc = expect_rc();
    uint32_t i;
    int k, x, y, px_n = 0, px_bad = 0, maxd = 0, distinct = 0;
    uint32_t prev = 0;

    /* surface: 64x64 A8R8G8B8, no anti-aliasing */
    m(0x0208, 0x0008);
    m(0x0200, 64u << 16); m(0x0204, 64u << 16);
    m(0x020C, 256); m(0x0210, FB);
    m(0x0358, 0x01010101u);                              /* colour writes on */

    /* vertex program: oPos <- v0, oD0 <- v3, oD1 <- v4, oFog <- v5,
     * oT0 <- v9, oT1 <- v10 */
    m(0x1E9C, 0);
    mov(0, 0, 0); mov(3, 3, 0); mov(4, 4, 0); mov(5, 5, 0); mov(9, 9, 0); mov(10, 10, 1);
    m(0x1EA0, 0);
    m(0x1E94, 2);                                        /* TRANSFORM_EXECUTION_MODE: program */

    for (k = 0; k < 3; k++) {
        for (i = 0; i < 4; i++) putf(0x2000 + 16 * k + 4 * i, POS[k][i]);
        put32(0x3000 + 4 * k, DIF[k]);
        put32(0x3100 + 4 * k, SPE[k]);
        putf(0x3200 + 4 * k, FOGC[k]);
        putf(0x3300 + 8 * k, TC0[k][0]); putf(0x3304 + 8 * k, TC0[k][1]);
        for (i = 0; i < 4; i++) putf(0x3400 + 16 * k + 4 * i, TC1[k][i]);
    }
    m(0x1720, 0x2000); m(0x1760, 2 | (4 << 4) | (16 << 8));   /* v0: float4 */
    m(0x172C, 0x3000); m(0x176C, 0 | (4 << 4) | (4 << 8));    /* v3: D3DCOLOR */
    m(0x1730, 0x3100); m(0x1770, 0 | (4 << 4) | (4 << 8));    /* v4: D3DCOLOR */
    m(0x1734, 0x3200); m(0x1774, 2 | (1 << 4) | (4 << 8));    /* v5: float1 */
    m(0x1744, 0x3300); m(0x1784, 2 | (2 << 4) | (8 << 8));    /* v9: float2 */
    m(0x1748, 0x3400); m(0x1788, 2 | (4 << 4) | (16 << 8));   /* v10: float4 */

    /* textures: solid colours, swizzled A8R8G8B8 (0x06), wrap */
    for (i = 0; i < 64 * 32; i++) put32(TEX0 + 4 * i, TEX0_C);
    for (i = 0; i < 16 * 16; i++) put32(TEX1 + 4 * i, tex1_c((int)(i % 16), (int)(i / 16)));
    m(0x1B00, TEX0); m(0x1B04, (0x06u << 8) | (1u << 16) | (6u << 20) | (5u << 24));
    m(0x1B08, 1 | (1 << 8));
    m(0x1B40, TEX1); m(0x1B44, (0x12u << 8) | (1u << 16));   /* LIN_A8R8G8B8 */
    m(0x1B50, 64u << 16);                                    /* CONTROL1: pitch */
    m(0x1B5C, (16u << 16) | 16u);                            /* IMAGE_RECT */
    m(0x1B48, 1 | (1 << 8));

    /* fog: linear, factor = 1 + 0.25 d - 1 = 0.25 d; colour R in bits 0-7 */
    m(0x02A4, 1); m(0x029C, 0x2601); m(0x02A8, 0x00332211u);
    mf(0x09C0, 1.0f); mf(0x09C4, 0.25f);

    program_combiners(&rc);

    /* ---- 1. through the back end ---- */
    nv2a_backend_register(&s_rec);
    draw();
    CHECK(R.draws == 1);
    CHECK(R.count == 3);
    CHECK(R.has_rc);
    CHECK(R.has_extra);
    CHECK(memcmp(&R.cs.rc, &rc, sizeof rc) == 0);
    for (k = 0; k < 54; k++)
        if (((const uint32_t *)&R.cs.rc)[k] != ((const uint32_t *)&rc)[k])
            printf("  combiner word %d: got %08X want %08X\n", k,
                   ((const uint32_t *)&R.cs.rc)[k], ((const uint32_t *)&rc)[k]);
    CHECK(R.cs.fog_color == 0x00112233u);
    CHECK(R.cs.pad == 0);
    CHECK(sizeof(Nv2aCombinerState) == 56 * 4);          /* nv2a_rc.glsl RCState */
    CHECK(R.has_tex0 && R.tex0.offset == TEX0 && R.tex0.width == 64 && R.tex0.height == 32);
    CHECK(R.has_stage[0]);
    CHECK(R.stage[0].offset == TEX1 && R.stage[0].width == 16 && R.stage[0].height == 16);
    CHECK(R.stage[0].pitch == 64 && R.stage[0].levels == 1);
    CHECK(R.stage[0].color == 0x12 && R.stage[0].addr_u == 1 && R.stage[0].addr_v == 1);
    CHECK(!R.has_stage[1] && !R.has_stage[2]);           /* modes 0: unused */
    for (k = 0; k < 3; k++) {
        CHECK(near_(R.v[k].x, POS[k][0]) && near_(R.v[k].y, POS[k][1]));
        CHECK(near_(R.v[k].z, POS[k][2]) && near_(R.v[k].rhw, 1.0f / POS[k][3]));
        CHECK(R.v[k].diffuse == DIF[k]);
        CHECK(near_(R.v[k].u, TC0[k][0] * 64) && near_(R.v[k].v, TC0[k][1] * 32));
        CHECK(R.x[k].specular == SPE[k]);
        CHECK(near_(R.x[k].fog, 0.25f * FOGC[k]));
        /* linear: texels as given, not stage 0's 64x32 scale */
        CHECK(near_(R.x[k].uv[0][0], TC1[k][0]) && near_(R.x[k].uv[0][1], TC1[k][1]));
        CHECK(near_(R.x[k].q[0], 1.0f) && near_(R.x[k].q[1], TC1[k][3]));
        CHECK(near_(R.x[k].q[2], 1.0f) && near_(R.x[k].q[3], 1.0f));   /* unwritten: 0,0,0,1 */
    }

    /* ---- 2. on the CPU, against the model of the recorded batch ---- */
    nv2a_backend_register(NULL);
    memset(s_mem + FB, 0, 64 * 256);
    draw();
    for (y = 0; y < 64; y++)
        for (x = 0; x < 64; x++) {
            uint32_t want, got = get32(FB + 256 * y + 4 * x);
            int d;
            if (!model_pixel((float)x + 0.5f, (float)y + 0.5f, &want))
                continue;
            px_n++;
            if (got != prev) { distinct++; prev = got; }
            d = chan_diff(got, want);
            if (d > maxd) maxd = d;
            if (d > 1 && px_bad++ < 4)
                printf("  pixel %d,%d: cpu %08X model %08X\n", x, y, got, want);
        }
    printf("pixels compared %d (colour changes along rows %d), max channel diff %d,"
           " over 1: %d; checks %d\n", px_n, distinct, maxd, px_bad, s_checks);
    CHECK(px_n > 1000);
    CHECK(distinct > 100);               /* texture, colours and fog all vary */
    CHECK(px_bad == 0);

    /* the screen-space path: no combiners there, so none passed on */
    nv2a_backend_register(&s_rec);
    m(0x1E94, 0);                                        /* fixed, no composite */
    for (k = 0; k < 3; k++) putf(0x2000 + 16 * k + 12, 1.0f);
    R.draws = 0;
    draw();
    CHECK(R.draws == 1 && !R.has_rc && !R.has_extra);
    CHECK(!R.has_stage[0] && !R.has_stage[1] && !R.has_stage[2]);

    if (s_fail)
        return 1;
    printf("BACKEND_RC_OK\n");
    return 0;
}
