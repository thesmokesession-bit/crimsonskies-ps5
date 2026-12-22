/*
 * bk_bench.c - throughput of the Vulkan back end through the real executor.
 *
 * A synthetic frame: 2000 textured triangles in 50 batches of 40, every batch
 * through the register combiners (t0 * t1, two of 50 distinct 64x64 swizzled
 * A8R8G8B8 textures), on a 640x480 surface; frames alternate between two
 * surfaces (double buffering), each cleared, then flipped with present_sync.
 * 200 frames; the first 2 are warm-up (both targets made, textures cached),
 * the other 198 are timed and their uploads counted.
 *
 *   bk_bench <native|4x> [before_fps]
 *
 * Prints fps and per-frame upload bytes; with before_fps at 4x, BK_BENCH_OK
 * when fps >= 2 x before_fps and the steady-state texture upload is 0 B/frame.
 * Lavapipe rasterises on the CPU: only the ratio and the bytes mean anything.
 */
#define _POSIX_C_SOURCE 200112L
#include "nv2a_backend.h"
#include "nv2a_backend_vk.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MEM_BYTES (16u << 20)
#define SW 640u
#define SH 480u
#define SURF_A 0x200000u
#define SURF_B 0x400000u
#define TEX_AT 0x600000u
#define NTEX   50u
#define TEXB   (64u * 64u * 4u)
#define NTRI   2000u
#define PER    40u                          /* triangles per batch */
#define POS_AT 0x010000u                    /* float4 per vertex */
#define DIF_AT 0x030000u
#define TC0_AT 0x040000u                    /* float4 */
#define TC1_AT 0x060000u
#define FRAMES 200
#define WARM   2

static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide (as bk_diff.c) */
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

#pragma weak nv2a_backend_vk_stats          /* absent in the pre-change back end */

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static void putf(uint32_t at, float f) { memcpy(s_mem + at, &f, 4); }
static void put32(uint32_t at, uint32_t v) { memcpy(s_mem + at, &v, 4); }

static uint32_t g_seed = 0xBE7Cu;
static uint32_t rnd(void) { g_seed ^= g_seed << 13; g_seed ^= g_seed >> 17; g_seed ^= g_seed << 5; return g_seed; }
static float rndf(float lo, float hi) { return lo + (hi - lo) * (float)(rnd() % 10001u) / 10000.0f; }

static void mov(uint32_t in, uint32_t out, int final)   /* MOV o[out] <- v[in], as bk_diff.c */
{
    m(0x0B00, 0);
    m(0x0B04, (1u << 21) | (in << 9) | 0x1Bu);
    m(0x0B08, 2u << 26);
    m(0x0B0C, (0xFu << 12) | (1u << 11) | (out << 3) | (final ? 1u : 0u));
}
#define ICW(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static void setup(void)
{
    uint32_t i, k;
    m(0x0208, 0x0008);                      /* A8R8G8B8, no zeta */
    m(0x0200, SW << 16); m(0x0204, SH << 16); m(0x020C, SW * 4);
    m(0x1D90, 0xFF102030u);
    /* vertex program: oPos v0 (surface pixels, w 1), oD0 v3, oT0 v9, oT1 v10 */
    m(0x1E9C, 0);
    mov(0, 0, 0); mov(3, 3, 0); mov(9, 9, 0); mov(10, 10, 1);
    m(0x1EA0, 0);
    m(0x1E94, 2);
    for (i = 0; i < NTRI; i++) {            /* small random triangles over the surface */
        float cx = rndf(20, SW - 20), cy = rndf(20, SH - 20);
        for (k = 0; k < 3; k++) {
            uint32_t v = 3 * i + k;
            putf(POS_AT + 16 * v, cx + rndf(-18, 18)); putf(POS_AT + 16 * v + 4, cy + rndf(-18, 18));
            putf(POS_AT + 16 * v + 8, 0.5f); putf(POS_AT + 16 * v + 12, 1.0f);
            put32(DIF_AT + 4 * v, 0xFF000000u | (rnd() & 0xFFFFFFu));
            putf(TC0_AT + 16 * v, rndf(0, 1)); putf(TC0_AT + 16 * v + 4, rndf(0, 1));
            putf(TC0_AT + 16 * v + 8, 0); putf(TC0_AT + 16 * v + 12, 1);
            putf(TC1_AT + 16 * v, rndf(0, 2)); putf(TC1_AT + 16 * v + 4, rndf(0, 2));
            putf(TC1_AT + 16 * v + 8, 0); putf(TC1_AT + 16 * v + 12, 1);
        }
    }
    m(0x1720, POS_AT); m(0x1760, 2 | (4 << 4) | (16 << 8));
    m(0x172C, DIF_AT); m(0x176C, 0 | (4 << 4) | (4 << 8));
    m(0x1744, TC0_AT); m(0x1784, 2 | (4 << 4) | (16 << 8));
    m(0x1748, TC1_AT); m(0x1788, 2 | (4 << 4) | (16 << 8));
    for (i = 0; i < NTEX * TEXB / 4; i++)   /* 50 distinct textures */
        put32(TEX_AT + 4 * i, 0xFF000000u | (i / (TEXB / 4)) * 5u << 16 | (i * 7u & 0xFFu) << 8 | (i >> 4 & 0xFFu));
    for (k = 0; k < 2; k++) {               /* stages 0 and 1: swizzled 64x64 A8R8G8B8, wrap */
        m(0x1B04 + 0x40 * k, (0x06u << 8) | (1u << 16) | (6u << 20) | (6u << 24));
        m(0x1B08 + 0x40 * k, 1 | (1 << 8));
    }
    /* combiners: one stage r0 = t0 * t1, final = r0 */
    m(0x0AC0, ICW(8, 9, 0, 0)); m(0x0260, ICW(8 | 0x10, 9 | 0x10, 0, 0));
    m(0x1E40, 12u << 8); m(0x0AA0, 12u << 8);
    m(0x0288, ICW(0, 0, 0, 12)); m(0x028C, ICW(0, 0, 12 | 0x10, 0));
    m(0x1E70, 1u | (1u << 5));
    m(0x1E60, 1u | 0x1000u);
}

static void frame(int f)
{
    uint32_t k;
    m(0x0210, f & 1 ? SURF_B : SURF_A);
    m(0x1D94, 0xF0);
    for (k = 0; k < NTRI / PER; k++) {
        m(0x1B00, TEX_AT + k * TEXB);
        m(0x1B40, TEX_AT + (k + 7) % NTEX * TEXB);
        m(0x17FC, 5);
        m(0x1810, (PER * 3 * k) | ((PER * 3 - 1) << 24));
        m(0x17FC, 0);
    }
    m(0x0130, 0);                           /* present_sync + flip */
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

int main(int argc, char **argv)
{
    int hi = argc > 1 && !strcmp(argv[1], "4x"), f;
    double before = argc > 2 ? atof(argv[2]) : 0, t0 = 0, fps, ratio;
    Nv2aVkStats s0, s1;
    uint32_t w = 0, h = 0;
    const int n = FRAMES - WARM;
    memset(&s0, 0, sizeof s0); memset(&s1, 0, sizeof s1);
    setenv("NV2A_TEX_FILTER", "nearest", 0);   /* comparable with the perf step; NV2A_TEX_FILTER=trilinear for the cost */
    if (hi) nv2a_backend_vk_set_render_size(4 * SW, 4 * SH);
    nv2a_backend_register_with_present_sync(nv2a_backend_vk(), nv2a_backend_vk_present_sync);
    setup();
    for (f = 0; f < FRAMES; f++) {
        if (f == WARM) {
            if (nv2a_backend_vk_stats) nv2a_backend_vk_stats(&s0);
            t0 = now();
        }
        frame(f);
    }
    fps = n / (now() - t0);
    nv2a_backend_vk_frame_image(&w, &h);
    printf("bk_bench %s: target %ux%u, %d frames (2 surfaces, %u tris, %u combiner draws, %u textures) %.2f fps\n",
           hi ? "4x" : "native", w, h, n, NTRI, NTRI / PER, NTEX, fps);
    if (!nv2a_backend_vk_stats) {
        printf("  per frame: (this back end has no counters)\n");
        return 0;
    }
    nv2a_backend_vk_stats(&s1);
    printf("  per frame: texture upload %.0f B (%.2f uploads), texture hashes %.2f, hits %.2f; surface loads %.2f (%.0f B), writebacks %.2f\n",
           (double)(s1.tex_upload_bytes - s0.tex_upload_bytes) / n, (double)(s1.tex_uploads - s0.tex_uploads) / n,
           (double)(s1.tex_hashes - s0.tex_hashes) / n, (double)(s1.tex_hits - s0.tex_hits) / n, (double)(s1.loads - s0.loads) / n,
           (double)(s1.load_bytes - s0.load_bytes) / n, (double)(s1.writebacks - s0.writebacks) / n);
    if (!hi || before <= 0) return 0;
    ratio = fps / before;
    printf("  after/before at 4x: %.2f x\n", ratio);
    if (ratio >= 2.0 && s1.tex_upload_bytes == s0.tex_upload_bytes) { printf("BK_BENCH_OK\n"); return 0; }
    return 1;
}
