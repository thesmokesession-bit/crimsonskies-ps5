/* HLE L0 glue: _gen wrappers on XDK 5659 D3D8 entry points (jobs/hle-scope/sites.txt,
 * names from XbSymbolDatabase). regen.sh hands this file to the recompiler, which emits
 * each body as sub_X_gen and points callers + dispatch at sub_X here.
 *
 * RECOMP_HLE unset or 0: every wrapper only calls the generated body (stock binary).
 * RECOMP_HLE=1 turns on what follows:
 *   RECOMP_HLE_SWAPQ=N (1..8, default 1 = stock): D3DDevice_Swap waits on the fence of
 *     swap N-n instead of N-1, so the guest may run n frames ahead of walk/record/GPU.
 *   "[HLE] ..." every 300 swaps: D3D_BlockOnTime (BlockOnFence, wait at 0x002050FF)
 *     ms/swap by caller chain (BlockOnTime ret < D3D caller ret < its caller ret), and
 *     swaps in flight (swap fences not yet passed by the GPU time, sampled at each Swap).
 * At entry g_esp points at the return address; arguments start at g_esp + 4. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>
#include "recomp_types.h"

static int g_on = -1, g_q = 1, g_rw;
/* TEXTRING state (defined with sub_0002F930 below) */
static int tr_on = -1;
static uint32_t tr_tex, tr_cur_t;
/* RESWAIT: renderer-vk's snapshot table, set by cs_vk.c (NULL: no back end, the wait stays) */
int (*cs_hle_pin)(uint32_t addr, uint32_t len, uint32_t fence, uint32_t semp);
extern uint32_t xbox_ContiguousAllocatedBytes(void);
static int hle_on(void)
{
    if (g_on < 0) {
        const char *e = getenv("RECOMP_HLE"), *q = getenv("RECOMP_HLE_SWAPQ"), *w = getenv("RECOMP_HLE_RESWAIT");
        g_q = q ? atoi(q) : 1;
        g_q = g_q < 1 ? 1 : g_q > 8 ? 8 : g_q;
        g_rw = w && atoi(w) > 0 && cs_hle_pin != NULL;
        g_on = e && atoi(e) > 0;
        if (g_on) fprintf(stderr, "[HLE] on: swap queue %d, reswait %d\n", g_q, g_rw);
    }
    return g_on;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* return addresses of the wrapped D3D callers below, innermost last */
static RECOMP_TLS uint32_t t_rs[8];
static RECOMP_TLS int t_rn;
/* the recompiler's manual scan wants each "extern void sub_X_gen(void);" + "void sub_X(void)" spelled out */
static void chain(void (*gen)(void))
{
    if (!hle_on()) { gen(); return; }
    int n = t_rn++;
    if (n >= 0 && n < 8) t_rs[n] = MEM32(g_esp);
    gen();
    t_rn = n;   /* ponytail: restores depth even if the body unwound past a pop */
}
extern void sub_00205110_gen(void);
void sub_00205110(void) { chain(sub_00205110_gen); }   /* D3D_MakeRequestedSpace_8 (push buffer full) */
extern void sub_002052B0_gen(void);
void sub_002052B0(void) { chain(sub_002052B0_gen); }   /* D3D_KickOffAndWaitForIdle */
extern void sub_00205350_gen(void);
void sub_00205350(void) { chain(sub_00205350_gen); }   /* VB/palette Lock2 resource wait */
extern void sub_002053E0_gen(void);
void sub_002053E0(void) { chain(sub_002053E0_gen); }   /* D3D_DestroyResource */
extern void sub_00209170_gen(void);
void sub_00209170(void) { chain(sub_00209170_gen); }   /* Lock2DSurface */
extern void sub_00209210_gen(void);
void sub_00209210(void) { chain(sub_00209210_gen); }   /* Lock3DSurface */
extern void sub_002061F0_gen(void);
void sub_002061F0(void) { chain(sub_002061F0_gen); }   /* D3DDevice_Swap */

#define NK 48
static struct { uint32_t k[3]; uint64_t ns; uint32_t n; } g_acc[NK];
static uint64_t g_swaps, g_inflight, g_wait_ns;
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_hist[16];   /* fence each Swap waited on (stock), newest at g_nh-1 */
static unsigned g_nh;

static void account(uint32_t a, uint32_t b, uint32_t c, uint64_t ns)
{
    int i;
    for (i = 0; i < NK && g_acc[i].n && (g_acc[i].k[0] != a || g_acc[i].k[1] != b || g_acc[i].k[2] != c); i++) {}
    if (i == NK) i = NK - 1;   /* full: last slot collects the rest */
    if (!g_acc[i].n) { g_acc[i].k[0] = a; g_acc[i].k[1] = b; g_acc[i].k[2] = c; }
    g_acc[i].ns += ns; g_acc[i].n++;
    g_wait_ns += ns;
}

static void report(void)
{
    int i, j, o[NK], m = 0;
    for (i = 0; i < NK && g_acc[i].n; i++) o[m++] = i;
    for (i = 1; i < m; i++)
        for (j = i; j > 0 && g_acc[o[j]].ns > g_acc[o[j - 1]].ns; j--) { int t = o[j]; o[j] = o[j - 1]; o[j - 1] = t; }
    fprintf(stderr, "[HLE] 300 swaps: BlockOnTime %.2f ms/swap, %.2f swaps in flight (queue %d); by caller (ret<d3d<outer ms/swap waits/swap):",
            g_wait_ns / 1e6 / 300, g_inflight / 300.0, g_q);
    for (i = 0; i < m && i < 8; i++)
        fprintf(stderr, " %08X<%08X<%08X %.2f/%.2f", g_acc[o[i]].k[0], g_acc[o[i]].k[1], g_acc[o[i]].k[2],
                g_acc[o[i]].ns / 1e6 / 300, g_acc[o[i]].n / 300.0);
    fputc('\n', stderr);
    for (i = 0; i < NK; i++) g_acc[i].n = 0, g_acc[i].ns = 0;
    g_wait_ns = 0; g_inflight = 0;
}

/* D3D_BlockOnResource(pResource): resource header Common +0, Data +4, Lock +8, Format +0xC,
 * Size +0x10. In the push buffer since the last fence (sub_00205480) -> waits for the newest
 * fence (ret 0x00205310 / 0x00205334), else on its Lock time (ret 0x00205344).
 * "[HLE] BlockOnResource" every 300 swaps: top resources by wait. */
#define NR 32
static uint64_t g_pins, g_pin_skips;   /* RESWAIT: BlockOnResource calls snapshotted / waited */
static struct { uint32_t hdr, data, fmt, size, common; uint64_t ns; uint32_t n; } g_res[NR];
static void res_report(void)
{
    int i, j, o[NR], m = 0;
    for (i = 0; i < NR && g_res[i].n; i++) o[m++] = i;
    for (i = 1; i < m; i++)
        for (j = i; j > 0 && g_res[o[j]].ns > g_res[o[j - 1]].ns; j--) { int t = o[j]; o[j] = o[j - 1]; o[j - 1] = t; }
    fprintf(stderr, "[HLE] BlockOnResource 300 swaps (pinned %.2f/swap, kept wait %.2f/swap; hdr data fmt size common ms/swap calls/swap):",
            g_pins / 300.0, g_pin_skips / 300.0);
    g_pins = g_pin_skips = 0;
    for (i = 0; i < m && i < 6; i++)
        fprintf(stderr, " %08X %08X %08X %08X %08X %.2f/%.2f", g_res[o[i]].hdr, g_res[o[i]].data, g_res[o[i]].fmt,
                g_res[o[i]].size, g_res[o[i]].common, g_res[o[i]].ns / 1e6 / 300, g_res[o[i]].n / 300.0);
    fputc('\n', stderr);
    for (i = 0; i < NR; i++) g_res[i].n = 0, g_res[i].ns = 0, g_res[i].hdr = 0;
}
/* RESWAIT (RECOMP_HLE_RESWAIT=1): BlockOnResource's waits (rets 0x205310 / 0x205334: the
 * resource is in the push buffer since the last fence, D3D issues a fence and waits for it;
 * 0x205344: waits for the fence of its last draw, resource +8) are replaced by a snapshot
 * of the texture's bytes for the draws recorded before that fence passes
 * (nv2a_backend_vk_pin). The fence D3D would have issued is still issued, so the draws
 * after the rewrite come after it. Only linear textures and their surfaces (Size != 0);
 * a swizzled or mip-mapped texture keeps the wait. */
static RECOMP_TLS uint32_t t_res;   /* the resource BlockOnResource is in */
static RECOMP_TLS int t_pinned;     /* ... and a snapshot was taken in this call, for fence t_pf */
static RECOMP_TLS uint32_t t_pf;
static int rw_log(void)   /* RECOMP_HLE_RESWAIT_LOG=1: the first 120 BlockOnResource waits */
{
    static int on = -1; static unsigned n;
    if (on < 0) { const char *e = getenv("RECOMP_HLE_RESWAIT_LOG"); on = e && atoi(e) > 0; }
    return on && n++ < 120;
}
static int res_pin(uint32_t r, uint32_t fence, uint32_t semp)
{
    uint32_t c = MEM32(r), d = MEM32(r + 4), z = MEM32(r + 0x10);
    uint32_t ty = c & 0x70000;   /* D3DCOMMON_TYPE: 4 texture, 5 surface (LockRect goes through the level's surface) */
    if ((ty != 0x40000 && ty != 0x50000) || !z) return 0;
    uint32_t h = ((z >> 12) & 0xFFFu) + 1, pitch = ((z >> 24) + 1) * 64, len = pitch * h;
    uint32_t va = d < xbox_ContiguousAllocatedBytes() ? 0x80000000u + d : d;   /* as nv2a_pb_exec dma_resolve */
    return cs_hle_pin(va, len, fence, semp);
}
extern void sub_002052D0_gen(void);
void sub_002052D0(void)
{
    if (!hle_on()) { sub_002052D0_gen(); return; }
    uint32_t r = MEM32(g_esp + 4);
    uint32_t d = r ? MEM32(r + 4) : 0, f = r ? MEM32(r + 0xC) : 0, z = r ? MEM32(r + 0x10) : 0, c = r ? MEM32(r) : 0;
    uint64_t t0 = now_ns();
    t_res = g_rw || tr_on > 0 ? r : 0; t_pinned = 0;
    chain(sub_002052D0_gen);
    t_res = 0; t_pinned = 0;
    uint64_t dt = now_ns() - t0;
    if (dt < 20000) return;   /* under 20 us: no wait, not worth the lock */
    pthread_mutex_lock(&g_mx);
    int i;
    for (i = 0; i < NR && g_res[i].n && g_res[i].hdr != r; i++) {}
    if (i == NR) i = NR - 1;
    if (!g_res[i].n) { g_res[i].hdr = r; g_res[i].data = d; g_res[i].fmt = f; g_res[i].size = z; g_res[i].common = c; }
    g_res[i].ns += dt; g_res[i].n++;
    pthread_mutex_unlock(&g_mx);
}

/* D3D_BlockOnTime(time, flag) */
extern void sub_00204FA0_gen(void);
void sub_00204FA0(void)
{
    if (!hle_on()) { sub_00204FA0_gen(); return; }
    uint32_t ret = MEM32(g_esp), t = MEM32(g_esp + 4);
    if (tr_on > 0 && t_res && tr_tex && (ret == 0x00205310u || ret == 0x00205334u || ret == 0x00205344u)
        && (t_res == tr_tex || ((MEM32(t_res) & 0x70000u) == 0x50000u && MEM32(t_res + 0x14) == tr_tex))) {
        /* __TextSurface__ (or its level-0 surface): this call's ring slot was last drawn before fence time
           tr_cur_t, so wait for that instead of the newest fence (RE 12-16: bind bits stay untouched) */
        MEM32(g_esp + 4) = t = tr_cur_t;
    } else if (g_rw && t_res && (ret == 0x00205310u || ret == 0x00205334u || ret == 0x00205344u)) {
        uint32_t dev = MEM32(0x210BE8u), r = t_res, ctr = MEM32(dev + 0x2C), semp = MEM32(dev + 0x30);
        uint32_t sem = semp ? MEM32(semp) : 0;
        const char *what;
        if ((int32_t)(sem - t) >= 0) what = "passed";   /* D3D returns at once too */
        else if (t_pinned && (int32_t)(t - t_pf) <= 0) what = "covered";   /* the snapshot taken earlier in this call stands for this fence too */
        else {
            if (t == ctr) {   /* BlockOnTime issues the fence it would wait for when none is out yet (any
                                 flag): without it the draws after the rewrite would precede the fence and
                                 read the snapshot (hint box = $0) */
                extern void sub_00204EF0(void);
                PUSH32(g_esp, 0); PUSH32(g_esp, 0x00204FCFu); RECOMP_ABI_CALL(0x00204EF0u, sub_00204EF0);   /* D3D_SetFence(0) */
            }
            t_res = 0;   /* the gen's own calls see no resource */
            if (res_pin(r, t, semp)) { g_pins++; t_pinned = 1; t_pf = t; what = "pin"; }
            else { g_pin_skips++; what = NULL; }   /* refused (table full / not pinnable): the real wait */
            t_res = r;
        }
        if (rw_log()) {
            uint32_t c = MEM32(r);
            fprintf(stderr, "[RW] ret=%08X r=%08X ty=%X data=%08X t=%08X ctr=%08X sem=%08X -> %s\n", ret, r, (c >> 16) & 7,
                    MEM32(r + 4), t, ctr, sem, what ? what : "WAIT");
        }
        if (what) { g_esp += 12; return; }   /* ret 8 */
    }
    int n = t_rn, swap = ret == 0x00206250u || ret == 0x00206290u;
    uint32_t b = n >= 1 && n <= 8 ? t_rs[n - 1] : 0, c = n >= 2 && n <= 9 ? t_rs[n - 2] : 0;
    if (swap) {
        pthread_mutex_lock(&g_mx);
        uint32_t dev = MEM32(0x210BE8u), gpu = dev ? MEM32(MEM32(dev + 0x30)) : 0;
        unsigned i, fl = 1;   /* this frame */
        for (i = g_nh > 16 ? g_nh - 16 : 0; i < g_nh; i++)
            fl += (int32_t)(gpu - g_hist[i & 15]) < 0;
        g_inflight += fl;
        if (g_q > 1 && g_nh)   /* stock waits F(N-1) = t; queue q waits F(N-q), recorded q-1 swaps ago */
            MEM32(g_esp + 4) = g_hist[(g_nh >= (unsigned)(g_q - 1) ? g_nh - (g_q - 1) : 0) & 15];
        g_hist[g_nh++ & 15] = t;
        pthread_mutex_unlock(&g_mx);
    }
    uint64_t t0 = now_ns();
    sub_00204FA0_gen();
    uint64_t dt = now_ns() - t0;
    pthread_mutex_lock(&g_mx);
    account(ret, b, c, dt);
    if (swap && ++g_swaps % 300 == 0) { report(); res_report(); }
    pthread_mutex_unlock(&g_mx);
}

/* TEXTRING (RECOMP_HLE_TEXTRING=1, needs RECOMP_HLE=1; RE 12-16 section D): every text line
 * (RenderTextToSurface 0x2F930) clears and redraws the one 512x64 __TextSurface__ and draws its quad at
 * once, so each line's lock waits for the GPU to finish the line before (2 waits/frame in combat, the
 * main thread's biggest stall once the swap throttle was gone). Here each call gets its own 64 KB of
 * contiguous memory from a ring: the texture's Data (+4) is pointed at the slot before the call, so the
 * memset, XFONT, the icon copies and the quad's SetTexture all use it; draws already recorded keep their
 * own address. The lock then only has to wait for the draw that last used THIS slot: the texture's bind
 * bits (Common 0x780000) are cleared and its fence (+8) set to the D3D time recorded when the slot was
 * last used, so BlockUntilNotBusy returns at once when that has passed and waits (correctly) when not.
 * Texture object: *(*(*(u32*)0x3219C8 + 0x224) + 0x4C). Device 0x210BE8: +0x2C next fence time. */
#define TR_N 64
extern uint32_t xbox_ContiguousAlloc(uint32_t size, uint32_t align);
static uint32_t tr_va[TR_N], tr_t[TR_N];
static int tr_i;
static uint64_t tr_calls, tr_fresh;
extern void sub_0002F930_gen(void);
void sub_0002F930(void)
{
    if (tr_on < 0) {
        const char *e = getenv("RECOMP_HLE_TEXTRING");
        tr_on = e && atoi(e) > 0 && hle_on();
        if (tr_on) {
            int i;
            uint32_t base = xbox_ContiguousAlloc(TR_N * 0x10000u, 0x1000u);
            if (!base) tr_on = 0;
            for (i = 0; tr_on && i < TR_N; i++) tr_va[i] = base + (uint32_t)i * 0x10000u;
            fprintf(stderr, "[HLE] text ring: %s (%d x 64 KB at %08X)\n", tr_on ? "on" : "FAILED", TR_N, base);
        }
    }
    uint32_t g = tr_on ? MEM32(0x3219C8u) : 0, gt = g ? MEM32(g + 0x224) : 0, tex = gt ? MEM32(gt + 0x4C) : 0;
    uint32_t dev = MEM32(0x210BE8u);
    if (!tex || !dev) { sub_0002F930_gen(); return; }
    int i = tr_i++ % TR_N;
    tr_calls++;
    if (!tr_t[i]) tr_fresh++;
    {   /* The one real surface keeps the last line's pixels between calls: a call that returns without
           redrawing, or a quad drawn later from the same texture, still shows them. Carry them into the new
           slot (PS5 12-16 the developer clips: a half-width strip of noise under the money and on the menus' bottom
           bar = a slot that was never written). 64 KB a line. */
        uint32_t cur = MEM32(tex + 4) | 0x80000000u;
        if (cur != tr_va[i]) memcpy((void *)XBOX_PTR(tr_va[i]), (const void *)XBOX_PTR(cur), 0x10000);
    }
    MEM32(tex + 4) = tr_va[i] & 0x0FFFFFFFu;            /* Data: physical (the CPU view ORs 0x80000000) */
    /* The locks in this call (0x8E910, XFONT's, the icon copy) wait in BlockOnTime for tr_cur_t, the fence after
       this slot's last draw (sub_00204FA0 above). Common (bind count) and +8 are D3D's: never touched (RE 12-16:
       clearing the bind bits underflows the count and makes every lock a full flush, the R57 slowdown). */
    tr_tex = tex;
    tr_cur_t = tr_t[i] ? tr_t[i] : MEM32(MEM32(dev + 0x30));   /* fresh slot: the GPU's time now = passed */
    sub_0002F930_gen();
    tr_t[i] = MEM32(dev + 0x2C);                         /* this line's quad is before the next fence D3D issues */
    if (tr_calls % 20000 == 0)
        fprintf(stderr, "[HLE] text ring: %llu lines\n", (unsigned long long)tr_calls);
}
