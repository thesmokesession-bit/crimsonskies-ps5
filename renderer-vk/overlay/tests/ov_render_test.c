/* ov_render_test: the overlay drawn offscreen on lavapipe over a placeholder
 * frame, compared with the reference PNGs in tests/ref (OV_WRITE_REF=1 writes
 * them). Also: closed = the frame untouched, bit for bit; a fade frame lies
 * between; HDR10 / scRGB targets encode an opaque UI colour at paper white.
 * Renders land in $OV_OUT (default /tmp/ov_out) for viewing.
 * Prints OV_RENDER_OK, OV_CLOSED_OK, OV_HDR_OK. Build/run: tests/run.sh */
#include "../overlay.h"
#include "../overlay_ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#define STB_IMAGE_IMPLEMENTATION
#include "../../third_party/stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../../third_party/stb_image_write.h"

static Nv2aVkDevice d;
static int fails;
static double T = 100;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* the mockup's placeholder sky (no game art), RGBA8 */
static void sky(uint8_t *p, int w, int h)
{
    static const float st[5] = { 0, .46f, .64f, .66f, 1 };
    static const int col[5][3] = { { 0x3e, 0x54, 0x68 }, { 0x7d, 0x8f, 0x96 }, { 0xc8, 0xb0, 0x8a }, { 0x5f, 0x5a, 0x52 }, { 0x3a, 0x37, 0x32 } };
    for (int y = 0; y < h; y++) {
        float t = (float)y / (float)(h - 1);
        int k = 0;
        while (k < 3 && t > st[k + 1]) k++;
        float u = (t - st[k]) / (st[k + 1] - st[k]);
        for (int x = 0; x < w; x++) {
            uint8_t *q = p + ((size_t)y * w + x) * 4;
            float c[3];
            for (int i = 0; i < 3; i++) c[i] = col[k][i] + (col[k + 1][i] - col[k][i]) * u;
            float fx = (float)x / w, ridge = 0.62f + 0.06f * sinf(fx * 21.0f) + 0.03f * sinf(fx * 57.0f);
            if (t > ridge) { c[0] = 0x2f; c[1] = 0x2d; c[2] = 0x29; }
            for (int cl = 0; cl < 3; cl++) {   /* three soft clouds */
                static const float cx[3] = { .23f, .62f, .9f }, cy[3] = { .19f, .15f, .29f }, rx[3] = { .14f, .18f, .15f };
                float dx = (fx - cx[cl]) / rx[cl], dy = (t - cy[cl]) / (rx[cl] * 0.4f), r = sqrtf(dx * dx + dy * dy);
                if (r < 1) for (int i = 0; i < 3; i++) c[i] += (240 - c[i]) * 0.75f * (1 - r);
            }
            q[0] = (uint8_t)c[0]; q[1] = (uint8_t)c[1]; q[2] = (uint8_t)c[2]; q[3] = 255;
        }
    }
}

typedef struct { VkImage img; VkDeviceMemory mem; VkBuffer buf; VkDeviceMemory bmem; void *map; uint32_t w, h, bpp; VkFormat fmt; } Tgt;
static void tgt_make(Tgt *t, uint32_t w, uint32_t h, VkFormat fmt, uint32_t bpp)
{
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkMemoryRequirements mr; uint32_t mt = 0;
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    memset(t, 0, sizeof *t);
    t->w = w; t->h = h; t->fmt = fmt; t->bpp = bpp;
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = fmt; ii.extent.width = w; ii.extent.height = h; ii.extent.depth = 1;
    ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    vkCreateImage(d.dev, &ii, NULL, &t->img);
    vkGetImageMemoryRequirements(d.dev, t->img, &mr);
    nv2a_vk_memtype(d.phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &mt);
    ai.allocationSize = mr.size; ai.memoryTypeIndex = mt;
    vkAllocateMemory(d.dev, &ai, NULL, &t->mem);
    vkBindImageMemory(d.dev, t->img, t->mem, 0);
    nv2a_vk_buffer_create(&d, (VkDeviceSize)w * h * bpp, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &t->buf, &t->bmem);
    vkMapMemory(d.dev, t->bmem, 0, VK_WHOLE_SIZE, 0, &t->map);
}
static void tgt_free(Tgt *t)
{
    vkDeviceWaitIdle(d.dev);
    overlay_vk_forget_targets();
    vkUnmapMemory(d.dev, t->bmem);
    vkDestroyBuffer(d.dev, t->buf, NULL); vkFreeMemory(d.dev, t->bmem, NULL);
    vkDestroyImage(d.dev, t->img, NULL); vkFreeMemory(d.dev, t->mem, NULL);
}
static void bar(VkCommandBuffer c, VkImage img, VkImageLayout a, VkImageLayout b)
{
    VkImageMemoryBarrier m = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    m.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; m.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    m.oldLayout = a; m.newLayout = b; m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; m.image = img;
    m.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; m.subresourceRange.levelCount = 1; m.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &m);
}
/* buffer (the frame) -> image -> overlay -> buffer; returns overlay_draw's result */
static int frame(Tgt *t, const void *src, VkImageLayout layout)
{
    VkCommandBufferAllocateInfo ca = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkBufferImageCopy c; VkCommandBuffer cmd; int drew;
    memcpy(t->map, src, (size_t)t->w * t->h * t->bpp);
    ca.commandPool = d.cmd_pool; ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ca.commandBufferCount = 1;
    vkAllocateCommandBuffers(d.dev, &ca, &cmd);
    vkBeginCommandBuffer(cmd, &bi);
    memset(&c, 0, sizeof c);
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.imageSubresource.layerCount = 1;
    c.imageExtent.width = t->w; c.imageExtent.height = t->h; c.imageExtent.depth = 1;
    bar(cmd, t->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cmd, t->buf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    if (layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) bar(cmd, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, layout);
    drew = layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL ? overlay_draw(cmd, t->img, t->w, t->h)
                                                          : overlay_draw_ex(cmd, t->img, t->w, t->h, layout);
    bar(cmd, t->img, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(cmd, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->buf, 1, &c);
    vkEndCommandBuffer(cmd);
    si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    vkQueueSubmit(d.gfx_queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(d.gfx_queue);
    vkFreeCommandBuffers(d.dev, d.cmd_pool, 1, &cmd);
    return drew;
}

static const char *outdir(void) { const char *o = getenv("OV_OUT"); return o && *o ? o : "/tmp/ov_out"; }
/* compare with tests/ref/<name>.png: a channel more than 3 off counts; at most 0.05% of pixels may */
static void compare(const char *name, const uint8_t *px, int w, int h)
{
    char p[512];
    int rw, rh, rc;
    long bad = 0;
    int maxd = 0;
    snprintf(p, sizeof p, "%s/%s.png", outdir(), name);
    stbi_write_png(p, w, h, 4, px, w * 4);
    snprintf(p, sizeof p, "tests/ref/%s.png", name);
    if (getenv("OV_WRITE_REF")) { stbi_write_png(p, w, h, 4, px, w * 4); printf("  wrote %s\n", p); return; }
    uint8_t *ref = stbi_load(p, &rw, &rh, &rc, 4);
    CHECK(ref && rw == w && rh == h, "%s: no reference %s", name, p);
    if (!ref) return;
    for (long i = 0; i < (long)w * h; i++) {
        int m = 0;
        for (int k = 0; k < 3; k++) { int dd = abs((int)px[i * 4 + k] - (int)ref[i * 4 + k]); if (dd > m) m = dd; }
        if (m > 3) bad++;
        if (m > maxd) maxd = m;
    }
    printf("  %-16s %dx%d differing px %ld (max %d)\n", name, w, h, bad, maxd);
    CHECK(bad <= (long)w * h / 2000, "%s: %ld pixels differ from the reference (max %d)", name, bad, maxd);
    stbi_image_free(ref);
}

static void key(OvButton b, OvGlyphs g) { ov_test_clock(T); ov_press(b, 1, g); ov_press(b, 0, g); T += 0.05; }
static void settle(void) { T += 3; ov_test_clock(T); }
static void reset_ui(void)
{
    ov_init(NULL);
    ov_set_display(1920, 1080);
    ov_set_restart(OV_S_ASPECT, 1); ov_set_restart(OV_S_HDR, 1); ov_set_restart(OV_S_FILTER, 1); ov_set_restart(OV_S_HDPACK, 1);
    ov_load(OV_S_PULP, 1); ov_load(OV_S_PULP_STR, 60);
}

static void scenario(const char *name, Tgt *t, const uint8_t *bg, OvGlyphs g, const OvButton *keys)
{
    reset_ui();
    if (t->w != 1920) ov_set_display(t->w, t->h);
    key(OV_OPEN, g);
    for (; keys && *keys != OV_NBUTTONS; keys++) key(*keys, g);
    settle();
    CHECK(frame(t, bg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) == 1, "%s: overlay_draw drew nothing", name);
    compare(name, t->map, (int)t->w, (int)t->h);
}

static double pq_nits(double e)
{
    double p = pow(e, 1.0 / 78.84375);
    return 10000.0 * pow(fmax(p - 0.8359375, 0) / (18.8515625 - 18.6875 * p), 1.0 / 0.1593017578125);
}
static double s2l(double c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }

int main(void)
{
    Tgt t;
    uint8_t *bg;
    const uint32_t W = 1920, H = 1080;
    VkResult r = nv2a_vk_device_create(&d);
    if (r != VK_SUCCESS) { printf("no Vulkan device (%d)\n", r); return 2; }
    char mk[600]; snprintf(mk, sizeof mk, "mkdir -p %s", outdir()); if (system(mk)) {}
    if ((r = overlay_vk_init(&d, VK_FORMAT_R8G8B8A8_UNORM, OV_OUT_UNORM, 203)) != VK_SUCCESS) { printf("FAIL: overlay_vk_init %d\n", r); return 1; }

    /* ── closed: nothing recorded, the frame bit for bit ── */
    tgt_make(&t, W, H, VK_FORMAT_R8G8B8A8_UNORM, 4);
    bg = malloc((size_t)W * H * 4);
    sky(bg, (int)W, (int)H);
    stbi_write_png("/tmp/ov_bg.png", (int)W, (int)H, 4, bg, (int)W * 4);
    reset_ui();
    ov_test_clock(T);
    {
        int n = frame(&t, bg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        CHECK(n == 0 && !memcmp(t.map, bg, (size_t)W * H * 4), "closed: the frame changed (drew %d)", n);
        key(OV_OPEN, OV_GLYPH_XBOX);
        T += 0.12; ov_test_clock(T);   /* mid fade-in */
        CHECK(frame(&t, bg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) == 1 && memcmp(t.map, bg, (size_t)W * H * 4), "fade: nothing drawn");
        {
            uint8_t *mid = malloc((size_t)W * H * 4);
            memcpy(mid, t.map, (size_t)W * H * 4);
            settle();
            frame(&t, bg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            CHECK(memcmp(mid, t.map, (size_t)W * H * 4) != 0, "fade: the mid frame equals the open frame");
            free(mid);
        }
        key(OV_BACK, OV_GLYPH_XBOX);   /* B closes */
        T += 0.1; ov_test_clock(T);
        CHECK(ov_visible() && !ov_open(), "close: not fading out");
        settle();
        n = frame(&t, bg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        CHECK(n == 0 && !memcmp(t.map, bg, (size_t)W * H * 4), "after close: the frame changed (drew %d)", n);
        if (!fails) printf("OV_CLOSED_OK\n");
    }
    int f0 = fails;

    /* ── the screens, against the references ── */
    {
        static const OvButton k_kb[] = { OV_DOWN, OV_NBUTTONS };
        static const OvButton k_hdr[] = { OV_DOWN, OV_DOWN, OV_DOWN, OV_OK, OV_DOWN, OV_RIGHT, OV_NBUTTONS };
        static const OvButton k_ctl[] = { OV_TR, OV_DOWN, OV_NBUTTONS };
        static const OvButton k_aud[] = { OV_TR, OV_TR, OV_DOWN, OV_LEFT, OV_LEFT, OV_NBUTTONS };
        static const OvButton k_game[] = { OV_TL, OV_TL, OV_TL, OV_NBUTTONS };
        static const OvButton k_codex[] = { OV_TL, OV_TL, OV_DOWN, OV_NBUTTONS };
        static const OvButton k_cred[] = { OV_TL, OV_DOWN, OV_NBUTTONS };
        static const OvButton k_remap[] = { OV_TR, OV_OK, OV_DOWN, OV_DOWN, OV_DOWN, OV_DOWN, OV_DOWN, OV_DOWN, OV_DOWN, OV_NBUTTONS };
        static const OvButton k_cap[] = { OV_TR, OV_OK, OV_DOWN, OV_OK, OV_NBUTTONS };
        scenario("picture_xbox", &t, bg, OV_GLYPH_XBOX, NULL);
        scenario("picture_kb", &t, bg, OV_GLYPH_KB, k_kb);
        scenario("picture_hdr_on", &t, bg, OV_GLYPH_XBOX, k_hdr);
        scenario("controls_ps", &t, bg, OV_GLYPH_PS, k_ctl);
        scenario("audio_xbox", &t, bg, OV_GLYPH_XBOX, k_aud);
        scenario("gameplay_kb", &t, bg, OV_GLYPH_KB, k_game);
        scenario("codex_xbox", &t, bg, OV_GLYPH_XBOX, k_codex);
        scenario("credits_ps", &t, bg, OV_GLYPH_PS, k_cred);
        scenario("remap_ps", &t, bg, OV_GLYPH_PS, k_remap);
        scenario("capture_xbox", &t, bg, OV_GLYPH_XBOX, k_cap);
    }
    if (getenv("OV_CODEX_DIR")) {   /* the player's disc: stills only, never a reference */
        static const int pg[] = { 0, 1, 5, 9 };
        extern int ov_codex_load(const char *);
        CHECK(ov_codex_load(getenv("OV_CODEX_DIR")) >= 4, "codex: fewer than 4 pages from the disc");
        for (int i = 0; i < 4; i++) {
            char nm[64];
            reset_ui(); key(OV_OPEN, OV_GLYPH_XBOX); key(OV_TL, OV_GLYPH_XBOX); key(OV_TL, OV_GLYPH_XBOX);
            for (int k = 0; k < pg[i]; k++) key(OV_DOWN, OV_GLYPH_XBOX);
            settle(); frame(&t, bg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            snprintf(nm, sizeof nm, "%s/codex_disc_%d.png", outdir(), pg[i]);
            stbi_write_png(nm, (int)t.w, (int)t.h, 4, t.map, (int)t.w * 4);
        }
        if (!fails) printf("OV_CODEX_DISC_OK\n");
    }
    tgt_free(&t);
    {   /* 4K and ultrawide */
        static const uint32_t sz[2][2] = { { 3840, 2160 }, { 3440, 1440 } };
        static const char *nm[2] = { "picture_4k", "picture_3440" };
        for (int i = 0; i < 2; i++) {
            uint8_t *b2 = malloc((size_t)sz[i][0] * sz[i][1] * 4);
            sky(b2, (int)sz[i][0], (int)sz[i][1]);
            tgt_make(&t, sz[i][0], sz[i][1], VK_FORMAT_R8G8B8A8_UNORM, 4);
            scenario(nm[i], &t, b2, OV_GLYPH_XBOX, NULL);
            tgt_free(&t);
            free(b2);
        }
    }
    if (fails == f0) printf("OV_RENDER_OK\n");
    f0 = fails;

    /* ── HDR10 (PQ) and scRGB: an opaque UI colour lands at paper white ── */
    {
        /* the gauge's dark ring (INK 0x2a1406, opaque) at panel (830+47+180, 206+22+180-159) */
        const uint32_t px = 290 + 830 + 47 + 180, py = 110 + 206 + 22 + 180 - 159;
        const double ink[3] = { 0x2a / 255.0, 0x14 / 255.0, 0x06 / 255.0 }, paper = 300;
        uint8_t *b2 = calloc((size_t)W * H, 8);
        overlay_vk_destroy();
        overlay_vk_init(&d, VK_FORMAT_A2B10G10R10_UNORM_PACK32, OV_OUT_PQ, (float)paper);
        tgt_make(&t, W, H, VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4);
        reset_ui(); key(OV_OPEN, OV_GLYPH_XBOX); settle();
        CHECK(frame(&t, b2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) == 1, "pq: nothing drawn");
        {
            uint32_t v = ((uint32_t *)t.map)[py * W + px];
            double e[3] = { (v & 1023) / 1023.0, ((v >> 10) & 1023) / 1023.0, ((v >> 20) & 1023) / 1023.0 };
            static const double m[3][3] = { { 0.6274040, 0.3292820, 0.0433136 }, { 0.0690970, 0.9195400, 0.0113612 }, { 0.0163916, 0.0880132, 0.8955950 } };
            for (int i = 0; i < 3; i++) {
                double want = (m[i][0] * s2l(ink[0]) + m[i][1] * s2l(ink[1]) + m[i][2] * s2l(ink[2])) * paper;
                double got = pq_nits(e[i]);
                CHECK(fabs(got - want) <= 0.05 * want + 0.05, "pq: channel %d %.3f nits, want %.3f", i, got, want);
            }
            /* the panel's top area is far darker than paper white, the title near cream */
        }
        tgt_free(&t);
        overlay_vk_destroy();
        overlay_vk_init(&d, VK_FORMAT_R16G16B16A16_SFLOAT, OV_OUT_SCRGB, (float)paper);
        tgt_make(&t, W, H, VK_FORMAT_R16G16B16A16_SFLOAT, 8);
        reset_ui(); key(OV_OPEN, OV_GLYPH_XBOX); settle();
        CHECK(frame(&t, b2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) == 1, "scrgb: nothing drawn");
        {
            uint16_t *h4 = (uint16_t *)t.map + ((size_t)py * W + px) * 4;
            for (int i = 0; i < 3; i++) {
                uint16_t hv = h4[i];
                int ex = (hv >> 10) & 31, mt = hv & 1023;
                double got = ex == 0 ? ldexp(mt, -24) : ldexp(mt | 1024, ex - 25), want = s2l(ink[i]) * paper / 80.0;
                CHECK(fabs(got - want) <= 0.03 * want + 0.002, "scrgb: channel %d %.4f, want %.4f", i, got, want);
            }
        }
        tgt_free(&t);
        free(b2);
    }
    if (fails == f0) printf("OV_HDR_OK\n");
    overlay_vk_destroy();
    free(bg);
    nv2a_vk_device_destroy(&d);
    printf(fails ? "OV_RENDER_FAILED %d\n" : "OV_ALL_OK\n", fails);
    return fails != 0;
}
