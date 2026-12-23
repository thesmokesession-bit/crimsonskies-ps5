/* Crimson Skies widescreen hooks (phase6-render/WIDESCREEN.md).
 *
 * RECOMP_ASPECT unset or "4:3": every hook only calls the generated body (stock).
 * RECOMP_ASPECT=16:9 -> s = 0.75, 21:9 -> s = 0.5714, 32:9 -> s = 0.375.
 * RECOMP_ASPECT=auto: renderer-vk's cs_vk.c rewrites it to the screen's reduced w:h
 * before the guest starts (3440x1440 -> 43:18); left as "auto" (no Vulkan window) = stock.
 * RECOMP_ASPECT_LOG=1: "[WS] ..." lines on stderr (first 5 of each kind, then every 1000th).
 *
 * Each hook is a _gen wrapper: regen.sh passes this file to the recompiler with
 * --exclude-manual, which then emits the generated body as sub_X_gen and points every
 * direct caller and the dispatch table at the sub_X defined here.
 * At entry g_esp points at the return address; arguments start at g_esp + 4. */
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "recomp_types.h"
#include "cs_widescreen.h"

static float g_s;          /* 0 = not read yet */
static int g_w, g_h;
static int g_world2d;      /* > 0 while GunSight / CockpitUI draw: squeeze each draw about its own centre */
static volatile int g_classic;   /* cs_ws_set_classic: stock now, widescreen again after */

/* renderer-vk's classic look (cs_vk_set_classic): every hook behaves stock while
 * on. Live: each hook asks per call, so the next frame switches. */
void cs_ws_set_classic(int on) { g_classic = on; }

static float ws_s(void)
{
    if (g_s == 0.f)
        g_s = ws_parse(getenv("RECOMP_ASPECT"), &g_w, &g_h);
    return g_classic ? 1.f : g_s;
}

/* RECOMP_ASPECT_LOG=3: each caller (return address) of a hook once, to name effect passes. */
static void ws_caller(const char *hook, uint32_t ret, float v)
{
    static uint32_t seen[64]; static unsigned ns; static int on = -1;
    unsigned k;
    if (on < 0) on = getenv("RECOMP_ASPECT_LOG") && *getenv("RECOMP_ASPECT_LOG") == '3';
    for (k = 0; on && k < ns && seen[k] != ret; k++) {}
    if (on && k == ns && ns < 64) {
        seen[ns++] = ret;
        fprintf(stderr, "[WS] %s caller ret=%08X v=%.4f\n", hook, ret, v);
    }
}
static int ws_log(unsigned *n)
{
    static int on = -1;
    unsigned k = (*n)++;
    if (on < 0) {
        const char *e = getenv("RECOMP_ASPECT_LOG");
        on = e && *e == '1';
    }
    return on && (k < 5 || k % 1000 == 0);
}

/* A: projection builder (D3DXMatrixPerspectiveFovLH shape), cdecl
 * (out, fov, aspect = H/W, zn, zf). M[0][0] = cot(fov/2) * aspect, M[1][1] = cot(fov/2).
 * Scaling the aspect arg by s narrows M[0][0] only: vertical FOV unchanged. */
extern void sub_00031190_gen(void);
void sub_00031190(void)
{
    static unsigned n;
    uint32_t out = MEM32(g_esp + 4);
    ws_caller("proj", MEM32(g_esp), MEMF(g_esp + 0xC));
    if (ws_s() != 1.f)
        MEMF(g_esp + 0xC) *= g_s;
    sub_00031190_gen();
    if (ws_log(&n))
        fprintf(stderr, "[WS] proj m00=%.4f m11=%.4f m00/m11=%.4f s=%.4f\n",
                MEMF(out), MEMF(out + 0x14), MEMF(out) / MEMF(out + 0x14), g_s);
}

/* B: frustum build, thiscall (this, ?, camera), ret 8. Reads W/H only from the camera's
 * int RECT (+0x34 l, +0x38 t, +0x3C r, +0x40 b) at its start. Widen it for the call:
 * W*3w / H*4h = (W/H) / s exactly, so the cull edge matches A. Main and secondary
 * camera (sub_000681F0) both come through here. */
extern void sub_0007AEB0_gen(void);
void sub_0007AEB0(void)
{
    static unsigned n;
    uint32_t self = g_ecx, cam = MEM32(g_esp + 8);
    uint32_t r = MEM32(cam + 0x3C), b = MEM32(cam + 0x40);
    int on = ws_s() != 1.f;
    if (on) {
        MEM32(cam + 0x3C) = MEM32(cam + 0x34) + (r - MEM32(cam + 0x34)) * 3u * (uint32_t)g_w;
        MEM32(cam + 0x40) = MEM32(cam + 0x38) + (b - MEM32(cam + 0x38)) * 4u * (uint32_t)g_h;
    }
    sub_0007AEB0_gen();
    if (on) {
        MEM32(cam + 0x3C) = r;
        MEM32(cam + 0x40) = b;
    }
    if (ws_log(&n))   /* near-plane corner x / y = W/H */
        fprintf(stderr, "[WS] frus W/H=%.4f s=%.4f\n", MEMF(self + 0xC) / MEMF(self + 0x10), g_s);
}

/* C: D3DDevice_DrawVerticesUP, stdcall (prim, count, pData, stride), ret 0x10.
 * Pre-transformed 640x480 draws (rhw == 1 on every vertex) get x remapped per draw,
 * then restored after the body copied them into the pushbuffer. The movie quad
 * (return address 0x00071F4D, sub_00071E00) is squeezed about the centre whatever
 * its rhw, which pillarboxes it 4:3: the presenter needs no aspect mode for movies. */
#define WS_MAXV 4096u   /* ponytail: bigger batches pass through unremapped */
#define WS_FMV_RET 0x00071F4Du
/* The turbo (Y) screen effect's composite quad: drawn over the 3D view in back-buffer
 * pixels (1280 wide, e.g. x 265..1033), so it lines up with the Hor+ world only when
 * left alone; squeezed about 320 it slid left and part of it read black. Seen only
 * while turbo is on (RECOMP_ASPECT_LOG=3 caller log, runs 2008-2011).
 * ponytail: by return address; if another effect draws through this helper, key it
 * on the bound render target instead. */
#define WS_TURBO_RET 0x0002B892u
/* Bound colour surface: D3D__pDevice (0x210BE8) + 0x19F4, as SetRenderTarget
 * (sub_00202C40) stores it and GetRenderTarget (sub_00203240) reads it. */
static uint32_t ws_rt(void)
{
    uint32_t dev = MEM32(0x210BE8u);
    return dev ? MEM32(dev + 0x19F4) : 0;
}
/* Its width: linear surfaces (Size +0x10 != 0) carry width-1 in Size bits 0-11,
 * swizzled ones log2 width in Format (+0xC) bits 20-23. Under 640 = an effect
 * target (turbo's 256x128 at 0x80408000), whose 2D draws are in its own pixels:
 * remapping them about x=320 left columns unwritten (turbo's black left third). */
static uint32_t ws_rt_w(uint32_t rt)
{
    uint32_t sz = MEM32(rt + 0x10);
    return sz ? (sz & 0xFFFu) + 1 : 1u << ((MEM32(rt + 0xC) >> 20) & 0xFu);
}
extern void sub_001FFA10_gen(void);
void sub_001FFA10(void)
{
    static float old[WS_MAXV];
    static unsigned n_log;
    uint32_t ret = MEM32(g_esp), n = MEM32(g_esp + 8), p = MEM32(g_esp + 0xC);
    uint32_t st = MEM32(g_esp + 0x10), i = 0;
    float lo = 1e9f, hi = -1e9f, a = -1.f;
    int fmv = ret == WS_FMV_RET;
    uint32_t rt = ws_rt();
    if (ws_s() != 1.f && ret != WS_TURBO_RET && (!rt || ws_rt_w(rt) >= 640)
        && n && n <= WS_MAXV && st >= 16) {
        for (i = 0; i < n; i++) {
            float x = MEMF(p + i * st);
            if (!fmv && MEMF(p + i * st + 0xC) != 1.f)
                break;
            lo = x < lo ? x : lo;
            hi = x > hi ? x : hi;
        }
        /* GunSight/CockpitUI: their sprites sit where the squeezed VP matrix puts them,
           but are sized in pixels (the dials are 128x128 squares, the sight 64x64), so
           each draw is squeezed about its own centre: same place, right shape
           (base PS5 16:9 log 2026-12-22; before, the dials read 1.31:1). A draw inside the
           last one it fits in (the ammo digits on their dial) shares that one's centre, so
           a gauge and the parts drawn on it shrink as one piece.
           ponytail: last-container only; nested gauges drawn out of order would split. */
        if (i == n && g_world2d) {
            static float plo = 1.f, phi = -1.f, pylo, pyhi;
            float ylo = 1e9f, yhi = -1e9f, y;
            for (i = 0; i < n; i++) {
                y = MEMF(p + i * st + 4);
                ylo = y < ylo ? y : ylo;
                yhi = y > yhi ? y : yhi;
            }
            if (lo >= plo - 1.f && hi <= phi + 1.f && ylo >= pylo - 1.f && yhi <= pyhi + 1.f)
                a = (plo + phi) * 0.5f;
            else
                a = (lo + hi) * 0.5f, plo = lo, phi = hi, pylo = ylo, pyhi = yhi;
        } else if (i == n)
            a = ws_anchor(lo, hi, fmv);
    }
    /* Movies zoom by default: full width, y scaled about the centre by the same
       factor, so the film keeps its shape and its own letterbox bars fall off
       screen. RECOMP_MOVIE_FIT=aspect keeps the 4:3 pillarbox. */
    int zoom = fmv && a >= 0.f && !(getenv("RECOMP_MOVIE_FIT") && !strcmp(getenv("RECOMP_MOVIE_FIT"), "aspect"));
    uint32_t c = zoom ? 4 : 0;   /* the coordinate changed: y for a zoom, else x */
    for (i = 0; a >= 0.f && i < n; i++) {
        old[i] = MEMF(p + i * st + c);
        MEMF(p + i * st + c) = zoom ? 240.f + (old[i] - 240.f) / g_s : ws_remap(old[i], a, g_s);
    }
    sub_001FFA10_gen();
    for (i = 0; a >= 0.f && i < n; i++)
        MEMF(p + i * st + c) = old[i];
    {   /* RECOMP_ASPECT_LOG=3: each (caller, render target) once, to name effect draws */
        static uint32_t seen[64][2]; static unsigned ns; static int on = -1;
        unsigned k;
        if (on < 0) on = getenv("RECOMP_ASPECT_LOG") && *getenv("RECOMP_ASPECT_LOG") == '3';
        for (k = 0; on && k < ns && (seen[k][0] != ret || seen[k][1] != (rt ^ (uint32_t)g_world2d)); k++) {}
        if (on && k == ns && ns < 64) {
            seen[ns][0] = ret; seen[ns++][1] = rt ^ (uint32_t)g_world2d;
            fprintf(stderr, "[WS] caller ret=%08X rt=%08X data=%08X w=%u n=%u st=%u prim=%u world2d=%d rhw0=%.2f anchor=%.0f xy",
                    ret, rt, rt ? MEM32(rt + 4) : 0, rt ? ws_rt_w(rt) : 0, n, st, MEM32(g_esp + 4), g_world2d, n ? MEMF(p + 0xC) : 0.f, a);
            for (i = 0; i < n && i < 4; i++)
                fprintf(stderr, " (%.1f,%.1f)", MEMF(p + i * st), MEMF(p + i * st + 4));
            fputc('\n', stderr);
        }
    }
    if (a >= 0.f && ws_log(&n_log))
        fprintf(stderr, "[WS] hud ret=%08X n=%u x=[%.1f,%.1f] anchor=%.0f -> [%.1f,%.1f]\n",
                ret, n, lo, hi, a, ws_remap(lo, a, g_s), ws_remap(hi, a, g_s));
}

/* World-anchored 2D: GunSight::vtbl_9 and CockpitUI::vtbl_9 place sprites with
 * sub_0002B660 (the VP matrix, already squeezed by A) and reach sub_001FFA10 through
 * the shared 2D helpers (0xEC270 -> 0x2DEC0 -> 0x2C8E0; 0xD3350 -> 0x124C10 -> 0x12B230
 * -> 0x2F1D0), so return addresses cannot tell them apart: flag them instead.
 * ponytail: depth counter; an SEH longjmp out of the body would leave it set. */
extern void sub_000EC270_gen(void);
void sub_000EC270(void)
{
    g_world2d++;
    sub_000EC270_gen();
    g_world2d--;
}

extern void sub_000D3350_gen(void);
void sub_000D3350(void)
{
    g_world2d++;
    sub_000D3350_gen();
    g_world2d--;
}
