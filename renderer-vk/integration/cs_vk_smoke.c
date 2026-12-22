/* cs_vk_smoke.c - cs_vk.c + patches/0005 (fb_present_sdl.c) against the real
 * renderer-vk on lavapipe, without the game. Modes:
 *   off      RECOMP_RENDERER unset: nothing registered, no movie hooks
 *   headless RECOMP_RENDERER=vk: back end registered once, movie hooks wrap
 *   window   + RECOMP_FB_WINDOW=1 under Xvfb: the SDL Vulkan window, frames
 *            presented from a non-main thread, movie fit FILL/ASPECT/FILL read
 *            back from the swapchain. Run with RECOMP_WINDOW_SCALE=1
 *            RECOMP_RENDER_W=640 RECOMP_RENDER_H=240.
 *   fallback a hook that declines: the toolkit's SDL_Renderer window, as today.
 *   classic  window mode, 50 live classic/remaster toggles: the back end's frame
 *            size follows (640x480 / RECOMP_RENDER_W x H), the widescreen hooks
 *            follow, frames keep presenting, memory stays flat.
 *   aspect   window mode, RECOMP_ASPECT as given: after the window, it must read
 *            $SMOKE_WANT_ASPECT (auto -> the drawable's reduced w:h; explicit kept).
 * Prints CS_VK_SMOKE_OK <mode>. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL.h>
#include "nv2a_backend_vk.h"
#include "cs_vk.h"
#include "video_player.h"

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

/* What the game and toolkit provide in a full build. */
_Thread_local uint32_t g_eax;
static uint8_t s_mem[0x1000 + 640 * 480 * 4];
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
int nv2a_backend_decode_texture(const Nv2aTexture *t, uint32_t *o) { (void)t; (void)o; return 0; }
void nv2a_backend_decode_src(const uint8_t *b) { (void)b; }
int (*cs_hle_pin)(uint32_t, uint32_t, uint32_t, uint32_t);   /* cs_hle_hooks.c, absent here */
void xbox_InputSdlEvent(const SDL_Event *e) { (void)e; }
void xbox_InputSdlInit(void) {}
void xbox_InputSetMainPump(int on) { (void)on; }
int xbox_InputAnyOpen(void) { return 0; }

static int n_reg, n_create, n_delete;
static uint32_t create_ret = 0x00ABC000u;
void nv2a_backend_register_with_present_sync(const Nv2aBackend *b, void (*ps)(void))
{
    CHECK(b == nv2a_backend_vk() && ps == nv2a_backend_vk_present_sync);
    n_reg++;
}
static void gen_create(void) { n_create++; g_eax = create_ret; }
static void gen_delete(void) { n_delete++; }
typedef void (*cs_fn)(void);
cs_fn recomp_lookup(uint32_t va) { return va == 0x00073250u ? gen_create : va == 0x00072B20u ? gen_delete : NULL; }

/* One frame the way the executor drives it: clear, present_sync, flip. */
static const Nv2aSurface k_surf = { 0x1000, 640, 480, 640 * 4, 4, 1, 1 };
static void frame(void)
{
    nv2a_backend_vk()->clear(&k_surf, NULL, 0xF0, 0xFF00FF00u, 0);
    nv2a_backend_vk_present_sync();
    nv2a_backend_vk()->flip();
}

static uint8_t *s_rb;
static uint32_t px(uint32_t x, uint32_t y)   /* presented pixel, 640 wide */
{
    vkQueueWaitIdle(nv2a_backend_vk_device()->gfx_queue);
    return *(uint32_t *)(s_rb + ((size_t)y * 640 + x) * 4) & 0x00FFFFFFu;
}

static int guest(void)   /* runs on the toolkit's guest pthread, like the poll thread */
{
    VkBuffer b; VkDeviceMemory m;
    uint32_t green = 0x0000FF00u;   /* R8G8B8A8 or B8G8R8A8: green is byte 1 either way */
    frame();                        /* first draw brings the back end up */
    CHECK(nv2a_backend_vk_device());
    CHECK(!nv2a_vk_buffer_create(nv2a_backend_vk_device(), 640 * 480 * 4,
                                 VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &b, &m));
    CHECK(!vkMapMemory(nv2a_backend_vk_device()->dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&s_rb));
    nv2a_backend_vk_present_readback(b);

    frame();
    printf("fill:   top 0x%06X centre 0x%06X\n", px(320, 10), px(320, 240));
    CHECK(px(320, 10) == green && px(320, 240) == green);
    cs_vk_movie_hook(0x00073250u)();          /* movie starts: ASPECT, 640x240 -> 640x320 bars */
    frame();
    printf("aspect: top 0x%06X centre 0x%06X\n", px(320, 10), px(320, 240));
    CHECK(px(320, 10) == 0 && px(320, 240) == green);
    cs_vk_movie_hook(0x00072B20u)();          /* movie deleted: FILL again */
    frame();
    printf("fill:   top 0x%06X centre 0x%06X\n", px(320, 10), px(320, 240));
    CHECK(px(320, 10) == green);
    return 7;
}

static int guest_aspect(void)
{
    const char *a = getenv("RECOMP_ASPECT"), *w = getenv("SMOKE_WANT_ASPECT");
    frame();
    printf("RECOMP_ASPECT after window: %s (want %s)\n", a ? a : "(unset)", w);
    CHECK(a && w && !strcmp(a, w));
    return 7;
}

static int s_ws_classic = -1;
void cs_ws_set_classic(int on) { s_ws_classic = on; }   /* cs_widescreen.c in the game */
static long rss_kb(void)
{
    long pages = 0, res = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f) { if (fscanf(f, "%ld %ld", &pages, &res) != 2) res = 0; fclose(f); }
    return res * 4;
}
static int guest_classic(void)
{
    VkBuffer b; VkDeviceMemory m;
    uint32_t w, h, rw = (uint32_t)atoi(getenv("RECOMP_RENDER_W")), rh = (uint32_t)atoi(getenv("RECOMP_RENDER_H"));
    long r10 = 0;
    frame();
    CHECK(!nv2a_vk_buffer_create(nv2a_backend_vk_device(), 640 * 480 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &b, &m));
    CHECK(!vkMapMemory(nv2a_backend_vk_device()->dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&s_rb));
    nv2a_backend_vk_present_readback(b);
    for (int k = 0; k < 100; k++) {
        int on = !(k & 1);
        cs_vk_set_classic(on);
        frame(); frame();                    /* applied at the flip, drawn at the next clear */
        CHECK(nv2a_backend_vk_frame_image(&w, &h));
        if (k < 2 || k == 99) printf("toggle %d %s: frame %ux%u, ws classic %d, centre 0x%06X\n", k,
                                     on ? "classic " : "remaster", w, h, s_ws_classic, px(320, 240));
        CHECK(cs_vk_classic() == on && s_ws_classic == on);
        CHECK(on ? (w == 640 && h == 480) : (w == rw && h == rh));
        uint32_t c = px(320, 240);           /* classic: the plain green; remaster: pulp-graded green */
        CHECK(on ? c == 0x0000FF00u : (c != 0x0000FF00u && (c >> 8 & 255) > (c >> 16 & 255) && (c >> 8 & 255) > (c & 255)));
        if (k == 19) r10 = rss_kb();
    }
    printf("RSS after 10 rounds %ld kB, after 50 %ld kB\n", r10, rss_kb());
    CHECK(rss_kb() - r10 < 8192);
    return 7;
}

static int decline(void *win) { (void)win; return 0; }
static int guest_cpu(void) { return 5; }

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "off")) {
        unsetenv("RECOMP_RENDERER");
        cs_vk_init_from_env();
        CHECK(n_reg == 0 && !cs_vk_movie_hook(0x00073250u) && !cs_vk_movie_hook(0x00072B20u));
    } else if (!strcmp(mode, "headless")) {
        setenv("RECOMP_RENDERER", "vk", 1);
        unsetenv("RECOMP_FB_WINDOW");
        cs_vk_init_from_env();
        CHECK(n_reg == 1);
        CHECK(!cs_vk_movie_hook(0x00012345u));
        cs_vk_movie_hook(0x00073250u)();
        create_ret = 0;                       /* failed create: no start line */
        cs_vk_movie_hook(0x00073250u)();
        cs_vk_movie_hook(0x00072B20u)();
        CHECK(n_create == 2 && n_delete == 1);
    } else if (!strcmp(mode, "window")) {
        setenv("RECOMP_RENDERER", "vk", 1);
        setenv("RECOMP_FB_WINDOW", "1", 1);
        cs_vk_init_from_env();
        CHECK(n_reg == 0);                    /* deferred to the window hook */
        CHECK(xbox_HostWindowMain(guest) == 7);
        CHECK(n_reg == 1 && n_create == 1 && n_delete == 1);
    } else if (!strcmp(mode, "classic")) {
        setenv("RECOMP_RENDERER", "vk", 1);
        setenv("RECOMP_FB_WINDOW", "1", 1);
        cs_vk_init_from_env();
        CHECK(xbox_HostWindowMain(guest_classic) == 7);
    } else if (!strcmp(mode, "aspect")) {
        setenv("RECOMP_RENDERER", "vk", 1);
        setenv("RECOMP_FB_WINDOW", "1", 1);
        cs_vk_init_from_env();
        CHECK(xbox_HostWindowMain(guest_aspect) == 7);
    } else if (!strcmp(mode, "fallback")) {    /* hook declines: SDL_Renderer window as before */
        setenv("RECOMP_FB_WINDOW", "1", 1);
        xbox_HostWindowSetVkHook(decline, NULL);
        CHECK(xbox_HostWindowMain(guest_cpu) == 5);
    } else {
        printf("usage: %s off|headless|window|classic|aspect|fallback\n", argv[0]);
        return 2;
    }
    printf("CS_VK_SMOKE_OK %s\n", mode);
    return 0;
}
