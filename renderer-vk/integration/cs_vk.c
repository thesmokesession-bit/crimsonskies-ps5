/* cs_vk.c - Crimson Skies on the Vulkan NV2A back end (RECOMP_RENDERER=vk).
 * See renderer-vk/INTEGRATION-PLAN.md sections 1, 2 and 5. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "cs_vk.h"
#include "nv2a_backend_vk.h"
#include "overlay/overlay_game.h"   /* the remaster settings menu */

#if !defined(_WIN32) && !defined(__PROSPERO__)
#  define CS_VK_SDL 1
#  include <SDL.h>
#  include <SDL_vulkan.h>
#  include "video_player.h"   /* xbox_HostWindowSetVkHook (patches/0005) */
#endif
#ifdef _WIN32
#  include <windows.h>
#  include <vulkan/vulkan_win32.h>
#  include "video_player.h"   /* xbox_HostWindowSetVkHook (fb_present.c, phase7-pc) */
/* setenv(n, v, 0) as POSIX: no CRT setenv on Windows */
static int setenv(const char *n, const char *v, int over)
{
    return (!over && getenv(n)) ? 0 : _putenv_s(n, v);
}
#endif
#if defined(CS_VK_SDL) || defined(_WIN32)
#  define CS_VK_WINDOW 1     /* a desktop window hands us its native handle */
#endif

static int s_on, s_movie_fit = NV2A_FIT_ASPECT, s_base_fit = NV2A_FIT_FILL;
static int s_classic, s_have_p;                  /* cs_vk_set_classic; a present exists */
static uint32_t s_rw, s_rh, s_look;              /* remaster render size, present look */
void cs_ws_set_classic(int on);                  /* phase6-render/ws/cs_widescreen.c */

static uint32_t env_u(const char *n, uint32_t def)
{
    const char *e = getenv(n);
    return e && *e ? (uint32_t)strtoul(e, NULL, 10) : def;
}

static float env_fl(const char *n, float def)
{
    const char *e = getenv(n);
    return e && *e ? (float)strtod(e, NULL) : def;
}

/* Internal render size RECOMP_RENDER_W x H, default w x h, then register.
   RECOMP_RENDER_SCALE=0.5..1 (with a present): that share of the screen per
   axis, upscaled at present (FSR 1 unless RECOMP_UPSCALE=bilinear). */
static void cs_vk_register(uint32_t w, uint32_t h)
{
    float sc = env_fl("RECOMP_RENDER_SCALE", 0.0f);
    w = env_u("RECOMP_RENDER_W", w);
    h = env_u("RECOMP_RENDER_H", h);
    if (w && h && sc > 0.0f && sc < 1.0f && !getenv("RECOMP_RENDER_W")) {
        char v[16];
        if (sc < 0.25f) sc = 0.25f;
        w = (uint32_t)(w * sc + 0.5f) & ~1u; h = (uint32_t)(h * sc + 0.5f) & ~1u;
        snprintf(v, sizeof v, "%u", w); setenv("RECOMP_RENDER_W", v, 1);   /* the settings menu reads these */
        snprintf(v, sizeof v, "%u", h); setenv("RECOMP_RENDER_H", v, 1);
    }
    if (w && h)   /* else the back end's default (NV2A_RENDER_W/H or the guest size) */
        nv2a_backend_vk_set_render_size(w, h);
    s_rw = w; s_rh = h;
    nv2a_backend_register_with_present_sync(nv2a_backend_vk(), nv2a_backend_vk_present_sync);
    {   /* RESWAIT (cs_hle_hooks.c, RECOMP_HLE_RESWAIT=1): the snapshot table */
        extern int (*cs_hle_pin)(uint32_t, uint32_t, uint32_t, uint32_t);
        cs_hle_pin = nv2a_backend_vk_pin;
    }
    fprintf(stderr, "[VK] backend registered, render %ux%u\n", w, h);
}

#if defined(CS_VK_WINDOW) || defined(__PROSPERO__)
static Nv2aVkDevice  s_d;     /* the back end keeps pointers to both */
static Nv2aVkPresent s_p;

/* Device for presenting: + VK_EXT_hdr_metadata when RECOMP_HDR asks and the
   device has it (retried without; HDR then runs with no metadata). ie needs
   room for one more (nv2a_vk_present_hdr_exts). */
static VkResult cs_vk_device(const char **ie, uint32_t n)
{
    const char *de[] = { "VK_KHR_swapchain", "VK_EXT_hdr_metadata" };
    n = nv2a_vk_present_hdr_exts(ie, n);
    if (nv2a_vk_present_hdr_wanted() && nv2a_vk_device_create_ex(&s_d, ie, n, de, 2) == VK_SUCCESS)
        return VK_SUCCESS;
    nv2a_vk_device_destroy(&s_d);
    return nv2a_vk_device_create_ex(&s_d, ie, n, de, 1);
}

/* RECOMP_ASPECT=auto: the screen's own aspect, reduced (3440x1440 -> 43:18).
   Before the guest starts: cs_widescreen.c reads RECOMP_ASPECT on first use. */
static void cs_vk_auto_aspect(uint32_t w, uint32_t h)
{
    const char *a = getenv("RECOMP_ASPECT");
    char v[32];
    uint32_t g = w, r = h, t;
    if (!a || strcmp(a, "auto") != 0 || !w || !h) return;
    while (r) { t = g % r; g = r; r = t; }
    snprintf(v, sizeof v, "%u:%u", w / g, h / g);
    setenv("RECOMP_ASPECT", v, 1);
    fprintf(stderr, "[VK] RECOMP_ASPECT=auto -> %s (%ux%u)\n", v, w, h);
}

/* RECOMP_DYNRES=1: dynamic resolution. Every 30 presents: mean frame time and
   mean GPU wait (g_vk_wait_ns: the walk thread blocked on the GPU). Over budget
   (1000/CS_FPS_CAP ms, or RECOMP_DYNRES_MS) with GPU waits over 2 ms -> one step
   down. The next window checks it: frame time not 5% better = the GPU was not
   the limit (a 30 fps menu, a CPU-bound stretch) -> step back up and bar that
   step down. GPU waits under 1 ms a frame for 3 windows, within budget -> one
   step up, unless that level was left for being slow. Bars last 10 s, doubling
   each time, so nothing ping-pongs (each change remakes the targets: a hitch).
   Steps: share of the screen per axis, down to RECOMP_DYNRES_MIN (0.5). */
extern uint64_t g_vk_wait_ns;              /* nv2a_pb_exec.c */
uint64_t xbox_HostNowNs(void);             /* platform/host_time.h */
static const float k_steps[] = { 1.0f, 0.83f, 0.75f, 0.67f, 0.58f, 0.5f };
#define N_STEPS (int)(sizeof k_steps / sizeof k_steps[0])
static int s_dyn_lvl, s_dyn_min, s_dyn_good, s_dyn_probe;
static double s_dyn_budget, s_dyn_ft0;
static uint64_t s_bar_up[N_STEPS], s_len_up[N_STEPS], s_bar_dn[N_STEPS], s_len_dn[N_STEPS];

static void dyn_apply(int lvl)
{
    uint32_t w = (uint32_t)(s_p.extent.width * k_steps[lvl] + 0.5f) & ~1u;
    uint32_t h = (uint32_t)(s_p.extent.height * k_steps[lvl] + 0.5f) & ~1u;
    s_dyn_lvl = lvl; s_rw = w; s_rh = h;
    if (!s_classic) nv2a_backend_vk_set_render_size(w, h);
}

static void bar(uint64_t *until, uint64_t *len, int i, uint64_t now)
{
    len[i] = len[i] ? len[i] * 2 : 10000000000ull;
    until[i] = now + len[i];
}

static void dyn_frame(void)
{
    static uint64_t t0, w0;
    static unsigned n;
    uint64_t now = xbox_HostNowNs();
    if (!t0 || s_classic) { t0 = now; w0 = g_vk_wait_ns; n = 0; return; }
    if (++n < 30) return;
    double ft = (double)(now - t0) / 1e6 / n, gw = (double)(g_vk_wait_ns - w0) / 1e6 / n;
    int lvl = s_dyn_lvl;
    const char *why = NULL;
    t0 = now; w0 = g_vk_wait_ns; n = 0;
    if (s_dyn_probe && --s_dyn_probe) {         /* first window after a step down: holds the remake hitch */
    } else if (s_dyn_ft0 > 0.0) {               /* the second: did it help? */
        if (ft > s_dyn_ft0 * 0.95) {
            lvl--; why = "no gain, back";
            bar(s_bar_dn, s_len_dn, lvl, now);
            s_len_up[lvl] /= 2; s_bar_up[lvl] = 0;   /* not a failed level: undo its up-bar */
        }
        s_dyn_ft0 = 0.0;
    } else if (ft > s_dyn_budget + 1.0 && gw > 2.0 && lvl < s_dyn_min && now >= s_bar_dn[lvl]) {
        lvl++; s_dyn_good = 0; s_dyn_probe = 2; s_dyn_ft0 = ft;
        bar(s_bar_up, s_len_up, lvl - 1, now); why = "gpu-bound";
    } else if (ft <= s_dyn_budget + 1.0 && gw < 1.0 && lvl > 0 && ++s_dyn_good >= 3) {
        s_dyn_good = 0;
        if (now >= s_bar_up[lvl - 1]) { lvl--; why = "headroom"; }
    } else if (gw >= 1.0) s_dyn_good = 0;
    if (lvl != s_dyn_lvl) {
        dyn_apply(lvl);
        fprintf(stderr, "[DYNRES] %.2f -> %ux%u (%s: frame %.1f ms, gpu wait %.1f ms, budget %.1f)\n",
                (double)k_steps[lvl], s_rw, s_rh, why, ft, gw, s_dyn_budget);
    }
}

static void dyn_init(void)
{
    float mn = env_fl("RECOMP_DYNRES_MIN", 0.5f), sc = env_fl("RECOMP_RENDER_SCALE", 1.0f);
    float cap = env_fl("CS_FPS_CAP", 30.0f);
    const char *e = getenv("RECOMP_DYNRES");
    if (!e || *e != '1' || !s_p.extent.width) return;
    s_dyn_budget = env_fl("RECOMP_DYNRES_MS", 1000.0f / (cap > 0.0f ? cap : 30.0f));
    for (s_dyn_min = 0; s_dyn_min < N_STEPS - 1 && k_steps[s_dyn_min + 1] >= mn - 0.001f; s_dyn_min++) {}
    for (s_dyn_lvl = 0; s_dyn_lvl < s_dyn_min && k_steps[s_dyn_lvl] > sc + 0.001f; s_dyn_lvl++) {}
    dyn_apply(s_dyn_lvl);
    s_p.frame_cb = dyn_frame;
    fprintf(stderr, "[DYNRES] on: budget %.1f ms, start %.2f (%ux%u), min %.2f\n",
            s_dyn_budget, (double)k_steps[s_dyn_lvl], s_rw, s_rh, (double)k_steps[s_dyn_min]);
}

/* Device + present made: present every flip from the poll thread, render at
   the screen size unless RECOMP_RENDER_W/H say otherwise. */
static void cs_vk_adopt(const char *what)
{
    cs_vk_auto_aspect(s_p.extent.width, s_p.extent.height);
    s_base_fit = s_p.fit;
    s_look = atomic_load(&s_p.look);
    s_have_p = 1;
    nv2a_backend_vk_use(&s_d, &s_p);
    fprintf(stderr, "[VK] %s %ux%u\n", what, s_p.extent.width, s_p.extent.height);
    cs_vk_register(s_p.extent.width, s_p.extent.height);
    dyn_init();
    if (s_classic) cs_vk_set_classic(1);   /* RECOMP_CLASSIC=1 at start */
    ov_game_init(&s_d, &s_p);              /* after the look is set: the menu shows it */
}
#endif

#ifdef CS_VK_WINDOW
static int env_on(const char *n) { const char *e = getenv(n); return e && *e && *e != '0'; }

static void on_resize(int w, int h) { nv2a_backend_vk_request_resize((uint32_t)w, (uint32_t)h); }
#endif

#ifdef _WIN32
/* Window thread (fb_present.c fb_thread), HWND just made, guest not started.
   0 = the toolkit keeps its GDI/D3D11 presenter (CPU renderer readback). */
static int on_window(void *hwnd)
{
    const char *ie[3] = { "VK_KHR_surface", "VK_KHR_win32_surface" };
    VkWin32SurfaceCreateInfoKHR ci = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
    VkSurfaceKHR surf;
    RECT rc;
    VkResult r;

    ci.hinstance = GetModuleHandleA(NULL);
    ci.hwnd = (HWND)hwnd;
    GetClientRect((HWND)hwnd, &rc);
    if ((r = cs_vk_device(ie, 2)) != VK_SUCCESS
            || (r = vkCreateWin32SurfaceKHR(s_d.instance, &ci, NULL, &surf)) != VK_SUCCESS
            || (r = nv2a_vk_present_create(&s_p, &s_d, surf, (uint32_t)rc.right,
                                           (uint32_t)rc.bottom)) != VK_SUCCESS) {
        /* ponytail: a half-made device leaks; the process owns it anyway */
        fprintf(stderr, "[VK] window setup failed (VkResult %d); CPU renderer\n", r);
        return 0;
    }
    cs_vk_adopt("present");
    return 1;
}
#endif

#ifdef CS_VK_SDL

/* Main thread, window made with SDL_WINDOW_VULKAN, guest not started yet.
   0 = the toolkit falls back to its SDL_Renderer window (CPU renderer). */
static int on_window(void *win)
{
    const char *ie[16];
    unsigned n = 15;   /* one free for HDR */
    VkSurfaceKHR surf;
    VkResult r = VK_ERROR_INITIALIZATION_FAILED;   /* for the SDL calls */
    int w, h;

    if (!SDL_Vulkan_GetInstanceExtensions(win, &n, ie)
            || (r = cs_vk_device(ie, n)) != VK_SUCCESS
            || !SDL_Vulkan_CreateSurface(win, s_d.instance, &surf))
        goto fail;
    SDL_Vulkan_GetDrawableSize(win, &w, &h);
    if ((r = nv2a_vk_present_create(&s_p, &s_d, surf, (uint32_t)w, (uint32_t)h)) != VK_SUCCESS)
        goto fail;
    {   /* fullscreen: the drawable may still be the windowed size; auto takes the display's */
        SDL_DisplayMode dm;
        if ((SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN)
                && SDL_GetDesktopDisplayMode(SDL_GetWindowDisplayIndex(win), &dm) == 0)
            cs_vk_auto_aspect((uint32_t)dm.w, (uint32_t)dm.h);
    }
    cs_vk_adopt("present");
    return 1;
fail:   /* ponytail: a half-made device leaks; the process owns it anyway */
    fprintf(stderr, "[VK] window setup failed (VkResult %d, SDL: %s); CPU renderer\n",
            r, SDL_GetError());
    return 0;
}
#endif

void cs_vk_init_from_env(void)
{
    const char *r = getenv("RECOMP_RENDERER"), *mf = getenv("RECOMP_MOVIE_FIT");

    if (!r || strcmp(r, "vk") != 0)
        return;
    s_on = 1;
    /* The executor emits every odd triangle of a strip reversed unless asked
       (nv2a_pb_exec.c strip_alt_winding); the CPU raster ignores winding, a
       GPU culls those triangles (half-black full-screen quads, measured). */
    setenv("RECOMP_STRIP_ALT_WINDING", "1", 0);
    {
        /* Present fit follows widescreen: a widescreen (RECOMP_ASPECT=w:h or
           auto, not 4:3) image is anamorphic, so it fills the screen and its
           hooks already pillarbox movies; a 4:3 image keeps its shape with bars.
           auto becomes the screen's w:h in cs_vk_adopt (4:3 screen: stock). */
        const char *a = getenv("RECOMP_ASPECT");
        int ws = a && *a && strcmp(a, "4:3") != 0;
        setenv("NV2A_PRESENT_FIT", ws ? "fill" : "aspect", 0);
        s_movie_fit = s_base_fit = ws ? NV2A_FIT_FILL : NV2A_FIT_ASPECT;
        if (mf && strcmp(mf, "fill") == 0) s_movie_fit = NV2A_FIT_FILL;
        if (mf && strcmp(mf, "aspect") == 0) s_movie_fit = NV2A_FIT_ASPECT;
    }
    if ((r = getenv("RECOMP_CLASSIC")) && *r == '1') {   /* start in the original look */
        s_classic = 1;
        cs_ws_set_classic(1);
    }
    if (!getenv("RECOMP_PB_EXEC"))
        fprintf(stderr, "[VK] RECOMP_RENDERER=vk needs RECOMP_PB_EXEC=1\n");

#if defined(__PROSPERO__)
    {
        const char *ie[3] = { "VK_KHR_surface", "VK_KHR_display" };
        VkResult res = cs_vk_device(ie, 2);
        if (res == VK_SUCCESS)
            res = nv2a_vk_present_create_display(&s_p, &s_d, 3840, 2160);
        if (res != VK_SUCCESS) {
            fprintf(stderr, "[VK] display failed (VkResult %d); CPU renderer\n", res);
            return;
        }
        cs_vk_adopt("display");
    }
#elif defined(CS_VK_WINDOW)
    if (env_on("RECOMP_FB_WINDOW") && !env_on("RECOMP_HEADLESS")) {
#  ifdef __APPLE__
        /* SDL must load the loader the game links, or the instance and the
           surface come from two loaders. Homebrew's path; override if elsewhere. */
        setenv("SDL_VULKAN_LIBRARY", "/opt/homebrew/lib/libvulkan.1.dylib", 0);
#  endif
        xbox_HostWindowSetVkHook(on_window, on_resize);   /* registers from on_window */
        return;
    }
    cs_vk_register(0, 0);   /* headless: the back end makes its own device */
    if (s_classic) cs_vk_set_classic(1);
#endif
}

/* ── Movies: 4:3 FMV presented with bars (plan section 5) ──────────────── */
typedef void (*cs_fn)(void);
extern cs_fn recomp_lookup(uint32_t xbox_va);   /* gen dispatch: no gen names here */
#ifndef RECOMP_REGFILE /* PS5: platform/recomp_regfile.h */
#ifdef _MSC_VER                                 /* thread-local, as main.c spells it */
extern __declspec(thread) uint32_t g_eax;
#else
extern _Thread_local uint32_t g_eax;
#endif
#endif

static void movie_create(void)   /* MoviePlayer class create, 0x00073250 */
{
    recomp_lookup(0x00073250u)();
    if (g_eax) {
        int f = s_classic ? NV2A_FIT_ASPECT : s_movie_fit;
        nv2a_backend_vk_set_fit(f);
        fprintf(stderr, "[MOVIE] start 0x%08X fit=%s\n", g_eax, f == NV2A_FIT_ASPECT ? "ASPECT" : "FILL");
    }
}

static void movie_delete(void)   /* instance vtable 0x00296C08 slot 0: deleting dtor */
{
    recomp_lookup(0x00072B20u)();
    int f = s_classic ? NV2A_FIT_ASPECT : s_base_fit;
    nv2a_backend_vk_set_fit(f);
    fprintf(stderr, "[MOVIE] stop fit=%s\n", f == NV2A_FIT_ASPECT ? "ASPECT" : "FILL");
}

void (*cs_vk_movie_hook(uint32_t xbox_va))(void)
{
    if (!s_on) return NULL;
    if (xbox_va == 0x00073250u) return movie_create;
    if (xbox_va == 0x00072B20u) return movie_delete;
    return NULL;
}

/* ── Classic / remaster, live (the settings menu calls this; RECOMP_CLASSIC=1
   starts classic). Classic: the guest's 640x480 render size, nearest upscale,
   4:3 with bars, exact nearest texels, no pack, no pulp, no HDR highlight
   expansion, stock (4:3) camera and HUD. Remaster: what the env asked for.
   Any thread; the back end and present apply it at the next flip. ── */
void cs_vk_set_classic(int on)
{
    s_classic = on = !!on;
    cs_ws_set_classic(on);
    if (!s_on) return;
    nv2a_backend_vk_set_classic(on);
    nv2a_backend_vk_set_render_size(on ? 640 : s_rw, on ? 480 : s_rh);
    nv2a_backend_vk_set_fit(on ? NV2A_FIT_ASPECT : s_base_fit);
#if defined(CS_VK_WINDOW) || defined(__PROSPERO__)
    if (s_have_p)
        nv2a_vk_present_set_look(&s_p, on ? 0.0f : NV2A_LOOK_PULP(s_look), NV2A_LOOK_GRAIN(s_look), on, on);
#endif
    fprintf(stderr, "[VK] look %s\n", on ? "classic" : "remaster");
}

int cs_vk_classic(void) { return s_classic; }
