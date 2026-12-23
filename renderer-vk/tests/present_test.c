/* present_test: a 640x480 frame scaled to a real swapchain (VK_EXT_headless_surface
 * on lavapipe) at 3840x2160, then resized. Each size in both fit modes (FILL: whole
 * screen; ASPECT: 4:3 with bars), switched per frame on one swapchain. Reads the
 * presented image back and checks bars/black, corners and bilinear samples. */
#include "nv2a_vk_present.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define SW 640
#define SH 480
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* source: R = x gradient, G = y gradient, B = 64; 8x8 solid corner blocks */
static uint32_t src_px(int x, int y)   /* 0xAARRGGBB = B8G8R8A8 bytes */
{
    if (x < 8 && y < 8)                return 0xFFFF0000;   /* TL red   */
    if (x >= SW - 8 && y < 8)          return 0xFF00FF00;   /* TR green */
    if (x < 8 && y >= SH - 8)          return 0xFF0000FF;   /* BL blue  */
    if (x >= SW - 8 && y >= SH - 8)    return 0xFFFFFFFF;   /* BR white */
    uint32_t r = (uint32_t)(x * 255 / (SW - 1)), g = (uint32_t)(y * 255 / (SH - 1));
    return 0xFF000000u | r << 16 | g << 8 | 64;
}

static VkBuffer rb; static VkDeviceMemory rbm; static uint8_t *rbp;

/* presented pixel as 0x00RRGGBB, whatever the swapchain's byte order */
static uint32_t px(const Nv2aVkPresent *p, uint32_t x, uint32_t y)
{
    const uint8_t *q = rbp + ((size_t)y * p->extent.width + x) * 4;
    if (p->format == VK_FORMAT_R8G8B8A8_UNORM) return (uint32_t)q[0] << 16 | q[1] << 8 | q[2];
    return (uint32_t)q[2] << 16 | q[1] << 8 | q[0];
}

static int near(uint32_t a, uint32_t b, int tol)
{
    for (int s = 0; s < 24; s += 8)
        if (abs((int)((a >> s) & 255) - (int)((b >> s) & 255)) > tol) return 0;
    return 1;
}

/* Expected bilinear value at dst pixel (dx,dy): Vulkan blit maps the dst pixel
   centre to src coord u and samples at u-0.5, clamped to edge. */
static uint32_t bilerp(uint32_t x0, uint32_t y0, uint32_t iw, uint32_t ih, uint32_t dx, uint32_t dy)
{
    double u = (dx + 0.5 - x0) * SW / iw - 0.5, v = (dy + 0.5 - y0) * SH / ih - 0.5;
    int x = (int)floor(u), y = (int)floor(v);
    double fx = u - x, fy = v - y, e[3] = { 0, 0, 0 };
    for (int k = 0; k < 4; k++) {
        int sx = x + (k & 1), sy = y + (k >> 1);
        sx = sx < 0 ? 0 : sx >= SW ? SW - 1 : sx; sy = sy < 0 ? 0 : sy >= SH ? SH - 1 : sy;
        uint32_t s = src_px(sx, sy);
        double w = ((k & 1) ? fx : 1 - fx) * ((k >> 1) ? fy : 1 - fy);
        e[0] += w * ((s >> 16) & 255); e[1] += w * ((s >> 8) & 255); e[2] += w * (s & 255);
    }
    return (uint32_t)lround(e[0]) << 16 | (uint32_t)lround(e[1]) << 8 | (uint32_t)lround(e[2]);
}

/* present one frame, read it back, check it for a dw x dh screen; returns fails */
static int run(Nv2aVkPresent *p, Nv2aVkDevice *d, uint32_t dw, uint32_t dh, Nv2aFit fit)
{
    p->fit = fit;
    int f0 = fails;
    if (rb) { vkUnmapMemory(d->dev, rbm); vkDestroyBuffer(d->dev, rb, NULL); vkFreeMemory(d->dev, rbm, NULL); }
    if (nv2a_vk_buffer_create(d, (VkDeviceSize)dw * dh * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &rb, &rbm)
        || vkMapMemory(d->dev, rbm, 0, VK_WHOLE_SIZE, 0, (void **)&rbp)) { printf("FAIL: readback\n"); exit(1); }
    memset(rbp, 0xAB, (size_t)dw * dh * 4);
    CHECK(p->extent.width == dw && p->extent.height == dh, "extent %ux%u want %ux%u",
          p->extent.width, p->extent.height, dw, dh);
    VkResult r = nv2a_vk_present_frame(p, d->color_img, SW, SH, rb);
    CHECK(r == VK_SUCCESS, "present_frame %d", r);
    vkQueueWaitIdle(d->gfx_queue);

    { uint64_t hsum = 1469598103934665603ull; size_t q;   /* SDR bit-identity: FNV-1a of the readback */
      for (q = 0; q < (size_t)dw * dh * 4; q++) hsum = (hsum ^ rbp[q]) * 1099511628211ull;
      printf("SUM %d %ux%u %016llx\n", (int)fit, dw, dh, (unsigned long long)hsum); }
    /* expected: FILL = whole screen; ASPECT = 4:3 into the screen, centred */
    uint32_t iw = dw, ih = dh;
    if (fit == NV2A_FIT_ASPECT) { if (dw * 3 > dh * 4) iw = dh * 4 / 3; else ih = dw * 3 / 4; }
    uint32_t x0 = (dw - iw) / 2, y0 = (dh - ih) / 2;
    uint32_t bar_l = 0, bar_r = 0, nonblack_in_bars = 0, black_in_image = 0;
    for (uint32_t y = 0; y < dh; y += 7)          /* bars: every row sampled at stride 7 */
        for (uint32_t x = 0; x < dw; x++) {
            int in = x >= x0 && x < x0 + iw && y >= y0 && y < y0 + ih;
            if (!in && px(p, x, y) != 0) nonblack_in_bars++;
            if (in && px(p, x, y) == 0) black_in_image++;   /* source has no black */
        }
    uint32_t ym = dh / 2;                          /* measured bar width on the middle row */
    while (bar_l < dw && px(p, bar_l, ym) == 0) bar_l++;
    while (bar_r < dw && px(p, dw - 1 - bar_r, ym) == 0) bar_r++;
    CHECK(nonblack_in_bars == 0, "%u non-black pixels in the bars", nonblack_in_bars);
    CHECK(black_in_image == 0, "%u black pixels in the image", black_in_image);
    CHECK(bar_l == x0 && bar_r == dw - x0 - iw, "bars %u/%u want %u/%u", bar_l, bar_r, x0, dw - x0 - iw);

    uint32_t c[4] = { px(p, x0, y0), px(p, x0 + iw - 1, y0), px(p, x0, y0 + ih - 1),
                      px(p, x0 + iw - 1, y0 + ih - 1) };
    uint32_t want[4] = { 0xFF0000, 0x00FF00, 0x0000FF, 0xFFFFFF };
    for (int i = 0; i < 4; i++) CHECK(c[i] == want[i], "corner %d = %06X want %06X", i, c[i], want[i]);

    /* centre + a pixel straddling the red block's right edge (proves LINEAR, not NEAREST) */
    uint32_t cx = dw / 2, cy = dh / 2, ex = x0 + 8 * iw / SW, ey = y0 + 3 * ih / SH;
    uint32_t got = px(p, cx, cy), exp = bilerp(x0, y0, iw, ih, cx, cy);
    uint32_t egot = px(p, ex, ey), eexp = bilerp(x0, y0, iw, ih, ex, ey);
    CHECK(near(got, exp, 2), "centre %06X want %06X (tol 2)", got, exp);
    CHECK(near(egot, eexp, 2), "edge %06X want %06X (tol 2)", egot, eexp);
    printf("%s %ux%u: black in image %u, image %ux%u at x=%u, bars L=%u R=%u, corners %06X %06X %06X %06X, "
           "centre %06X exp %06X, edge %06X exp %06X, mode %d fmt %d\n",
           fit == NV2A_FIT_FILL ? "FILL  " : "ASPECT", dw, dh, black_in_image, iw, ih, x0, bar_l, bar_r,
           c[0], c[1], c[2], c[3], got, exp, egot, eexp, p->mode, p->format);
    return fails - f0;
}

int main(void)
{
    const char *ext[4] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME,
                           VK_KHR_DISPLAY_EXTENSION_NAME };
    Nv2aVkDevice d;
    const char *dext = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    uint32_t ne = nv2a_vk_present_hdr_exts(ext, 3);   /* + swapchain_colorspace under RECOMP_HDR */
    printf("instance exts %u%s\n", ne, ne > 3 ? " (+VK_EXT_swapchain_colorspace)" : "");
    if (nv2a_vk_device_create_ex(&d, ext, ne, &dext, 1)) { printf("FAIL: device\n"); return 1; }
    if (nv2a_vk_target_create(&d, SW, SH, VK_FORMAT_B8G8R8A8_UNORM)) { printf("FAIL: target\n"); return 1; }

    /* fill the source the way the backend leaves it: TRANSFER_SRC_OPTIMAL */
    VkBuffer up; VkDeviceMemory upm; uint32_t *upp;
    if (nv2a_vk_buffer_create(&d, SW * SH * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1, &up, &upm)
        || vkMapMemory(d.dev, upm, 0, VK_WHOLE_SIZE, 0, (void **)&upp)) { printf("FAIL: upload\n"); return 1; }
    for (int y = 0; y < SH; y++) for (int x = 0; x < SW; x++) upp[y * SW + x] = src_px(x, y);
    VkCommandBuffer cmd;
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL,
                                        d.cmd_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    vkAllocateCommandBuffers(d.dev, &cai, &cmd);
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, 0, NULL };
    vkBeginCommandBuffer(cmd, &bi);
    VkImageMemoryBarrier b;
    memset(&b, 0, sizeof(b));
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = d.color_img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = b.subresourceRange.layerCount = 1;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.imageSubresource.layerCount = 1;
    c.imageExtent.width = SW; c.imageExtent.height = SH; c.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(cmd, up, d.color_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    b.oldLayout = b.newLayout; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    vkQueueSubmit(d.gfx_queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(d.gfx_queue);

    VkHeadlessSurfaceCreateInfoEXT hci = { VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT, NULL, 0 };
    VkSurfaceKHR surf;
    if (vkCreateHeadlessSurfaceEXT(d.instance, &hci, NULL, &surf)) { printf("FAIL: headless surface\n"); return 1; }
    Nv2aVkPresent p;
    VkResult r = nv2a_vk_present_create(&p, &d, surf, 3840, 2160);
    if (r) { printf("FAIL: present_create %d\n", r); return 1; }

    printf("default fit %d (%s), hdr mode %d\n", p.fit, p.fit == NV2A_FIT_FILL ? "fill" : "aspect", p.hdr.mode);
#ifdef NV2A_PRESENT_TEST_HDR_ON_SDR
    /* the HDR swapchain path (mid image, pass, per-image framebuffers, resize),
       PQ codes in 8 bits: bars 0, white corner PQ(1000 nits) = 0.7518 -> 192 */
    int badh = p.hdr.mode != NV2A_HDR_PQ;
    uint32_t sz[3][2] = { { 3840, 2160 }, { 1920, 1080 }, { 3840, 2160 } };
    for (int k = 0; k < 3; k++) {
        if (k) badh += nv2a_vk_present_resize(&p, sz[k][0], sz[k][1]) != VK_SUCCESS;
        uint32_t dw = sz[k][0], dh = sz[k][1], x0 = (dw - dh * 4 / 3) / 2, bars = 0;
        p.fit = NV2A_FIT_ASPECT;
        if (rb) { vkUnmapMemory(d.dev, rbm); vkDestroyBuffer(d.dev, rb, NULL); vkFreeMemory(d.dev, rbm, NULL); }
        nv2a_vk_buffer_create(&d, (VkDeviceSize)dw * dh * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &rb, &rbm);
        vkMapMemory(d.dev, rbm, 0, VK_WHOLE_SIZE, 0, (void **)&rbp);
        badh += nv2a_vk_present_frame(&p, d.color_img, SW, SH, rb) != VK_SUCCESS;
        vkQueueWaitIdle(d.gfx_queue);
        for (uint32_t y = 0; y < dh; y += 17) for (uint32_t x = 0; x < x0; x++) bars |= px(&p, x, y) | px(&p, dw - 1 - x, y);
        uint32_t w = px(&p, dw - x0 - 1, dh - 1), mid = px(&p, dw / 2, dh / 2);
        printf("HDR-on-SDR %ux%u: bars %06X, white corner %06X (want C0C0C0 +-1), centre %06X\n", dw, dh, bars, w, mid);
        badh += bars != 0 || !near(w, 0xC0C0C0, 1) || mid == 0;
    }
    if (!badh) printf("PRESENT_HDR_SWAPCHAIN_OK\n");
    nv2a_vk_present_destroy(&p);
    vkDestroySurfaceKHR(d.instance, surf, NULL);
    vkUnmapMemory(d.dev, rbm); vkDestroyBuffer(d.dev, rb, NULL); vkFreeMemory(d.dev, rbm, NULL);
    vkUnmapMemory(d.dev, upm); vkDestroyBuffer(d.dev, up, NULL); vkFreeMemory(d.dev, upm, NULL);
    nv2a_vk_device_destroy(&d);
    return badh != 0;
#endif
    /* per-frame switch on one swapchain: fill, aspect (movie), fill */
    int badfill = run(&p, &d, 3840, 2160, NV2A_FIT_FILL);
    int bad4k = run(&p, &d, 3840, 2160, NV2A_FIT_ASPECT);
    badfill += run(&p, &d, 3840, 2160, NV2A_FIT_FILL);
    bad4k += run(&p, &d, 3840, 2160, NV2A_FIT_ASPECT);
    if (!badfill) printf("PRESENT_FILL_OK\n");
    if (!bad4k) printf("PRESENT_4K_OK\n");

    VkSwapchainKHR old = p.swapchain;
    int badrs = nv2a_vk_present_resize(&p, 1920, 1080) != VK_SUCCESS;
    CHECK(p.swapchain != old, "swapchain not recreated");
    for (int f = 0; f < 2; f++) badrs += run(&p, &d, 1920, 1080, (Nv2aFit)f);   /* 16:9 window */
    badrs += nv2a_vk_present_resize(&p, 800, 800) != VK_SUCCESS;
    for (int f = 0; f < 2; f++) badrs += run(&p, &d, 800, 800, (Nv2aFit)f);     /* letterbox path */
    badrs += nv2a_vk_present_resize(&p, 3840, 2160) != VK_SUCCESS;
    for (int f = 0; f < 2; f++) badrs += run(&p, &d, 3840, 2160, (Nv2aFit)f);   /* back up */
    if (!badrs && fails == 0) printf("PRESENT_RESIZE_OK\n");

    /* ultrawide screens: FILL covers 21:9 / 32:9 edge to edge (the anamorphic
       game image), ASPECT pillarboxes 4:3 (movies without the ws hooks) */
    int baduw = 0;
    baduw += nv2a_vk_present_resize(&p, 3440, 1440) != VK_SUCCESS;
    for (int f = 0; f < 2; f++) baduw += run(&p, &d, 3440, 1440, (Nv2aFit)f);
    baduw += nv2a_vk_present_resize(&p, 5120, 1440) != VK_SUCCESS;
    for (int f = 0; f < 2; f++) baduw += run(&p, &d, 5120, 1440, (Nv2aFit)f);
    if (!baduw) printf("PRESENT_ULTRAWIDE_OK\n");

    /* live look toggle on one swapchain, 50 rounds: classic = 4:3 bars + nearest
       (every pixel of a row is exactly a source texel), remaster = filled +
       bilinear (run()'s checks); every 10th remaster round with the pulp look on
       (filled, and not the plain image). */
    int badtg = nv2a_vk_present_resize(&p, 3840, 2160) != VK_SUCCESS;
    badtg += run(&p, &d, 3840, 2160, NV2A_FIT_FILL);   /* readback buffer at this size */
    for (int k = 0; k < 50 && !badtg; k++) {
        nv2a_vk_present_set_look(&p, 0, 0, 1, 1);
        p.fit = NV2A_FIT_ASPECT;
        badtg += nv2a_vk_present_frame(&p, d.color_img, SW, SH, rb) != VK_SUCCESS;
        vkQueueWaitIdle(d.gfx_queue);
        uint32_t y = 1234, nb = 0, bars = 0;
        for (uint32_t x = 0; x < 480; x++) bars |= px(&p, x, y) | px(&p, 3839 - x, y);
        CHECK(bars == 0 && px(&p, 480, y) != 0 && px(&p, 3359, y) != 0, "classic: bars wrong");
        badtg += bars != 0 || !px(&p, 480, y) || !px(&p, 3359, y);
        for (uint32_t x = 480; x < 480 + 2880; x++) {
            double u = (x + 0.5 - 480) * SW / 2880.0, v = (y + 0.5) * SH / 2160.0;
            uint32_t s0 = src_px((int)u, (int)v) & 0xFFFFFF;
            nb += px(&p, x, y) != s0;
        }
        CHECK(nb == 0, "classic: %u pixels of row %u are not nearest texels", nb, y);
        badtg += nb != 0;
        if (k % 10 == 9) {
            nv2a_vk_present_set_look(&p, 1, 0, 0, 0);
            p.fit = NV2A_FIT_FILL;
            nv2a_vk_present_frame(&p, d.color_img, SW, SH, rb);
            vkQueueWaitIdle(d.gfx_queue);
            uint32_t edge = px(&p, 0, 1080), plain = bilerp(0, 0, 3840, 2160, 0, 1080);
            CHECK(edge != 0 && !near(edge, plain, 2), "pulp round %d: left edge %06X (plain %06X)", k, edge, plain);
            badtg += edge == 0 || near(edge, plain, 2);
        }
        nv2a_vk_present_set_look(&p, 0, 0, 0, 0);
        badtg += run(&p, &d, 3840, 2160, NV2A_FIT_FILL);
    }
    if (!badtg) printf("PRESENT_TOGGLE_OK (50 rounds classic/remaster, pulp every 10th)\n");

    /* VK_KHR_display: lavapipe has no DRM display; just show the guard holds */
    Nv2aVkPresent pd;
    memset(&pd, 0, sizeof(pd));
    r = nv2a_vk_present_create_display(&pd, &d, 3840, 2160);
    printf("display path: %d (%s)\n", r, r == VK_SUCCESS ? "presenting" : "no display, guarded");
    nv2a_vk_present_destroy(&pd);

    nv2a_vk_present_destroy(&p);
    vkDestroySurfaceKHR(d.instance, surf, NULL);
    vkUnmapMemory(d.dev, rbm); vkDestroyBuffer(d.dev, rb, NULL); vkFreeMemory(d.dev, rbm, NULL);
    vkUnmapMemory(d.dev, upm); vkDestroyBuffer(d.dev, up, NULL); vkFreeMemory(d.dev, upm, NULL);
    nv2a_vk_device_destroy(&d);
    printf("fails=%d\n", fails);
    return fails != 0;
}
