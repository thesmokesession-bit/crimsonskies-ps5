/* present_hdr_test: the SDR -> HDR pass (shaders/present_hdr.frag) on lavapipe,
 * into offscreen A2B10G10R10 (HDR10 PQ) and RGBA16F (scRGB) images, read back and
 * compared with a C mirror of the shader math. The mirror itself is pinned to
 * published PQ codes (100/203/1000/10000 nits) and checked monotonic.
 * PRESENT_HDR_OK when all hold. Then the pulp look (PRESENT_PULP_OK): off = exact
 * pass-through; on = the C mirror of grade x vignette on a flat ramp (SDR and,
 * graded before the expansion, HDR10), zero-mean grain, bloom and shafts around a
 * bright disc falling off with distance. Build/run: tests/present_hdr.sh */
#include "nv2a_vk_present.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define W 256
#define H 4
static int fails;
#define CHECK(c, ...) do { if (!(c)) { if (fails++ < 12) { printf("FAIL: " __VA_ARGS__); printf("\n"); } } } while (0)

/* source: row 0 grey ramp, row 1 colours, row 2 white, row 3 black (bars) */
static void src_rgb(int x, int y, int c[3])
{
    if (y == 0) c[0] = c[1] = c[2] = x;
    if (y == 1) { c[0] = x; c[1] = (x * 7) & 255; c[2] = 255 - x; }
    if (y == 2) c[0] = c[1] = c[2] = 255;
    if (y == 3) c[0] = c[1] = c[2] = 0;
}

/* ── C mirror of present_hdr.frag ── */
static double s2l(double c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
static double pq(double nits)
{
    double y = pow(fmin(fmax(nits / 10000.0, 0.0), 1.0), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 78.84375);
}
static double nits_of(double Y, const Nv2aHdrParams *q)   /* the tone curve */
{
    double t = fmax(Y - 0.6, 0.0) / 0.4;
    return Y * q->paper + (q->peak - q->paper) * q->strength * t * t;
}
static void ref(const int c[3], const Nv2aHdrParams *q, double out[3])
{
    double l[3] = { s2l(c[0] / 255.0), s2l(c[1] / 255.0), s2l(c[2] / 255.0) };
    double Y = 0.2126 * l[0] + 0.7152 * l[1] + 0.0722 * l[2], n = nits_of(Y, q), rgb[3];
    for (int i = 0; i < 3; i++) rgb[i] = Y > 0 ? l[i] * n / Y : 0;
    if (q->mode == NV2A_HDR_PQ) {
        static const double m[3][3] = { { 0.6274040, 0.3292820, 0.0433136 },
                                        { 0.0690970, 0.9195400, 0.0113612 },
                                        { 0.0163916, 0.0880132, 0.8955950 } };
        for (int i = 0; i < 3; i++)
            out[i] = pq(fmax(m[i][0] * rgb[0] + m[i][1] * rgb[1] + m[i][2] * rgb[2], 0));
    } else {
        for (int i = 0; i < 3; i++) out[i] = rgb[i] / 80.0;
    }
}

static float half2f(uint16_t h)
{
    int e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? ldexpf((float)m, -24) : ldexpf((float)(m | 1024), e - 25);
    return h & 0x8000 ? -v : v;
}

static Nv2aVkDevice d;
static VkCommandBuffer cmd;
static void begin(void)
{
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, 0, NULL };
    vkResetCommandBuffer(cmd, 0);
    vkBeginCommandBuffer(cmd, &bi);
}
static void submit(void)
{
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    vkEndCommandBuffer(cmd);
    vkQueueSubmit(d.gfx_queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(d.gfx_queue);
}
static void bar(VkImage img, VkImageLayout a, VkImageLayout b)
{
    VkImageMemoryBarrier m;
    memset(&m, 0, sizeof(m));
    m.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    m.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; m.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    m.oldLayout = a; m.newLayout = b;
    m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    m.image = img;
    m.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    m.subresourceRange.levelCount = m.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, NULL, 0, NULL, 1, &m);
}
static uint32_t IW = W, IH = H;   /* size image() makes */
static VkImage image(VkFormat f, VkImageUsageFlags u, VkImageView *view)
{
    VkImageCreateInfo ii;
    memset(&ii, 0, sizeof(ii));
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO; ii.imageType = VK_IMAGE_TYPE_2D; ii.format = f;
    ii.extent.width = IW; ii.extent.height = IH; ii.extent.depth = 1;
    ii.mipLevels = ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL; ii.usage = u;
    VkImage img; VkMemoryRequirements mr; VkDeviceMemory mem;
    vkCreateImage(d.dev, &ii, NULL, &img);
    vkGetImageMemoryRequirements(d.dev, img, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, 0 };
    nv2a_vk_memtype(d.phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &ai.memoryTypeIndex);
    vkAllocateMemory(d.dev, &ai, NULL, &mem);   /* ponytail: test leaks to exit */
    vkBindImageMemory(d.dev, img, mem, 0);
    VkImageViewCreateInfo vi;
    memset(&vi, 0, sizeof(vi));
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO; vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = f;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = vi.subresourceRange.layerCount = 1;
    vkCreateImageView(d.dev, &vi, NULL, view);
    return img;
}

/* run the pass into fmt with q, compare every texel; returns fails added */
static int run(VkImageView srcv, VkFormat fmt, Nv2aHdrParams q, VkBuffer rb, const uint8_t *rbp, const char *name)
{
    int f0 = fails;
    double maxd = 0;
    Nv2aVkHdrPass hp;
    VkImageView dv;
    VkImage dst = image(fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &dv);
    if (nv2a_vk_hdr_pass_create(&hp, d.dev, fmt)) { printf("FAIL: hdr pass %s\n", name); exit(1); }
    nv2a_vk_hdr_pass_src(&hp, d.dev, srcv);
    VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, hp.rp, 1, &dv, W, H, 1 };
    VkFramebuffer fb;
    vkCreateFramebuffer(d.dev, &fi, NULL, &fb);
    begin();
    VkExtent2D ext = { W, H };
    nv2a_vk_hdr_pass_record(&hp, cmd, fb, ext, &q);
    bar(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.imageSubresource.layerCount = 1;
    c.imageExtent.width = W; c.imageExtent.height = H; c.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &c);
    submit();

    double prev = -1;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int s[3]; double e[3], g[3];
            src_rgb(x, y, s); ref(s, &q, e);
            if (q.mode == NV2A_HDR_PQ) {
                uint32_t v; memcpy(&v, rbp + ((size_t)y * W + x) * 4, 4);
                for (int i = 0; i < 3; i++) {
                    g[i] = (double)((v >> (10 * i)) & 1023);
                    double want = e[i] * 1023.0;
                    maxd = fmax(maxd, fabs(g[i] - want));
                    CHECK(fabs(g[i] - want) <= 1.0, "%s (%d,%d) ch%d code %.0f want %.2f", name, x, y, i, g[i], want);
                }
            } else {
                for (int i = 0; i < 3; i++) {
                    uint16_t h; memcpy(&h, rbp + ((size_t)y * W + x) * 8 + 2 * i, 2);
                    g[i] = half2f(h);
                    double tol = 2e-3 * fabs(e[i]) + 1e-6;
                    maxd = fmax(maxd, fabs(g[i] - e[i]) / (fabs(e[i]) + 1e-6));
                    CHECK(fabs(g[i] - e[i]) <= tol, "%s (%d,%d) ch%d %.6f want %.6f", name, x, y, i, g[i], e[i]);
                }
            }
            if (y == 0) {   /* grey ramp: the presented value never goes down */
                CHECK(g[1] >= prev, "%s ramp not monotonic at %d: %.4f < %.4f", name, x, g[1], prev);
                prev = g[1];
            }
            if (y == 3) CHECK(g[0] == 0 && g[1] == 0 && g[2] == 0, "%s black not 0 at %d", name, x);
        }
    /* white, read back: the published number for the expected nits */
    double wn = q.paper + (q.peak - q.paper) * q.strength, wg;
    if (q.mode == NV2A_HDR_PQ) { uint32_t v; memcpy(&v, rbp + ((size_t)2 * W) * 4, 4); wg = (v >> 10) & 1023; }
    else { uint16_t h; memcpy(&h, rbp + ((size_t)2 * W) * 8 + 2, 2); wg = half2f(h) * 80.0; }
    printf("%-22s white -> %s %.3f (expect %.0f nits%s), max dev %.4g %s, %s\n", name,
           q.mode == NV2A_HDR_PQ ? "PQ code" : "nits", wg, wn,
           q.mode == NV2A_HDR_PQ ? (wn == 203 ? " = 594" : wn == 1000 ? " = 769" : "") : "",
           maxd, q.mode == NV2A_HDR_PQ ? "codes" : "rel", fails == f0 ? "ok" : "FAIL");
    if (q.mode == NV2A_HDR_PQ && wn == 203)  CHECK(fabs(wg - 594) <= 1, "%s white PQ %.0f != 594", name, wg);
    if (q.mode == NV2A_HDR_PQ && wn == 1000) CHECK(fabs(wg - 769) <= 1, "%s white PQ %.0f != 769", name, wg);
    if (q.mode == NV2A_HDR_SCRGB) CHECK(fabs(wg - wn) <= 2e-3 * wn, "%s white %.3f nits != %.0f", name, wg, wn);
    nv2a_vk_hdr_pass_destroy(&hp, d.dev);
    vkDestroyFramebuffer(d.dev, fb, NULL);
    return fails - f0;
}


/* ── pulp look ── */
#define PW 256
#define PH 144
static double l2s(double c) { return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1 / 2.4) - 0.055; }
static void grade(double c[3], double k)   /* mirror of present_hdr.frag grade() */
{
    double Y = 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2], w[3] = { 1.06, 1.0, 0.86 }, lift[3] = { 0.012, 0.007, 0 };
    for (int i = 0; i < 3; i++) {
        double g = (Y + (c[i] - Y) * 0.85) * w[i], s = sqrt(fmin(fmax(g, 0), 1));
        s = s + (s * s * (3 - 2 * s) - s) * 0.35;
        g = fmin(fmax(s * s + lift[i] * (1 - Y), 0), 1);
        c[i] = c[i] + (g - c[i]) * k;
    }
}
static double vign(double x, double y, double k)
{
    double ax = (double)PW / PH, dx = (x / PW - 0.5) * ax, dy = y / PH - 0.5;
    return 1 - 0.35 * k * (dx * dx + dy * dy) / (0.25 * ax * ax + 0.25);
}
/* source images: 0 flat ramp (no brights), 1 dark with a white disc at (200,30) r 6 */
static void psrc(int img, int x, int y, int c[3])
{
    if (img == 0) { c[0] = c[1] = c[2] = x * 180 / (PW - 1); c[0] = (c[0] + 20) > 255 ? 255 : c[0] + (y & 1) * 20; return; }
    c[0] = c[1] = c[2] = (x - 200) * (x - 200) + (y - 30) * (y - 30) <= 36 ? 255 : 30;
}
/* run the pass on source img into fmt; out: per pixel channel values (8-bit codes / PQ codes) */
static void prun(int img, VkFormat fmt, Nv2aHdrParams q, double *out)
{
    VkImageView sv, dv;
    IW = PW; IH = PH;
    VkImage si = image(VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &sv);
    VkImage dst = image(fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &dv);
    VkBuffer up, rb; VkDeviceMemory upm, rbm; uint8_t *upp, *rbp;
    nv2a_vk_buffer_create(&d, PW * PH * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1, &up, &upm);
    nv2a_vk_buffer_create(&d, PW * PH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &rb, &rbm);
    vkMapMemory(d.dev, upm, 0, VK_WHOLE_SIZE, 0, (void **)&upp);
    vkMapMemory(d.dev, rbm, 0, VK_WHOLE_SIZE, 0, (void **)&rbp);
    for (int y = 0; y < PH; y++)
        for (int x = 0; x < PW; x++) {
            int c[3]; uint8_t *o = upp + (y * PW + x) * 4;
            psrc(img, x, y, c);
            o[0] = (uint8_t)c[2]; o[1] = (uint8_t)c[1]; o[2] = (uint8_t)c[0]; o[3] = 255;
        }
    Nv2aVkHdrPass hp;
    nv2a_vk_hdr_pass_create(&hp, d.dev, fmt);
    nv2a_vk_hdr_pass_src(&hp, d.dev, sv);
    VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, hp.rp, 1, &dv, PW, PH, 1 };
    VkFramebuffer fb;
    vkCreateFramebuffer(d.dev, &fi, NULL, &fb);
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.imageSubresource.layerCount = 1;
    c.imageExtent.width = PW; c.imageExtent.height = PH; c.imageExtent.depth = 1;
    begin();
    bar(si, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cmd, up, si, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    bar(si, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkExtent2D ext = { PW, PH };
    nv2a_vk_hdr_pass_record(&hp, cmd, fb, ext, &q);
    bar(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &c);
    submit();
    for (int i = 0; i < PW * PH; i++) {
        uint32_t v; memcpy(&v, rbp + i * 4, 4);
        for (int k = 0; k < 3; k++)
            out[i * 3 + k] = fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ? (double)((v >> (10 * k)) & 1023)
                                                                         : (double)rbp[i * 4 + 2 - k];   /* BGRA -> R,G,B */
    }
    nv2a_vk_hdr_pass_destroy(&hp, d.dev);   /* ponytail: images/buffers leak to exit (test) */
    vkDestroyFramebuffer(d.dev, fb, NULL);
}

static int pulp_tests(void)
{
    int f0 = fails;
    static double a[PW * PH * 3], b[PW * PH * 3];
    const VkFormat U8 = VK_FORMAT_B8G8R8A8_UNORM, PQF = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    /* off: SDR pass-through, exact */
    prun(0, U8, (Nv2aHdrParams){ 203, 1000, 1, 0, 0, 0, 0, 0 }, a);
    int nd = 0;
    for (int y = 0; y < PH; y++) for (int x = 0; x < PW; x++) {
        int c[3]; psrc(0, x, y, c);
        for (int k = 0; k < 3; k++) nd += a[(y * PW + x) * 3 + k] != c[k];
    }
    CHECK(nd == 0, "pulp off: %d channel values changed", nd);
    printf("pulp off (SDR): %d of %d values differ from the input\n", nd, PW * PH * 3);
    /* on, no grain, flat ramp: mirror of grade x vignette (SDR and HDR10) */
    double md = 0, mh = 0;
    prun(0, U8, (Nv2aHdrParams){ 203, 1000, 1, 0, 1, 0, 0, 0 }, a);
    prun(0, PQF, (Nv2aHdrParams){ 203, 1000, 1, NV2A_HDR_PQ, 1, 0, 0, 0 }, b);
    for (int y = 0; y < PH; y++) for (int x = 0; x < PW; x++) {
        int c[3]; double l[3], e[3], hq[3];
        psrc(0, x, y, c);
        for (int k = 0; k < 3; k++) l[k] = s2l(c[k] / 255.0);
        grade(l, 1);
        double v = vign(x + 0.5, y + 0.5, 1);
        int gi[3];
        for (int k = 0; k < 3; k++) { l[k] = fmin(fmax(l[k] * v, 0), 1); e[k] = l2s(l[k]) * 255; }
        for (int k = 0; k < 3; k++) { md = fmax(md, fabs(a[(y * PW + x) * 3 + k] - e[k]));
            CHECK(fabs(a[(y * PW + x) * 3 + k] - e[k]) <= 1.0, "pulp SDR (%d,%d) ch%d %.0f want %.2f", x, y, k, a[(y * PW + x) * 3 + k], e[k]); }
        /* HDR: the graded linear value through the same expansion (ref() takes 8-bit input; inline) */
        double Y = 0.2126 * l[0] + 0.7152 * l[1] + 0.0722 * l[2];
        Nv2aHdrParams q = { 203, 1000, 1, 1, 0, 0, 0, 0 };
        double n = nits_of(Y, &q), rgb[3];
        static const double m[3][3] = { { 0.6274040, 0.3292820, 0.0433136 }, { 0.0690970, 0.9195400, 0.0113612 },
                                        { 0.0163916, 0.0880132, 0.8955950 } };
        for (int k = 0; k < 3; k++) rgb[k] = Y > 0 ? l[k] * n / Y : 0;
        for (int k = 0; k < 3; k++) { hq[k] = pq(fmax(m[k][0] * rgb[0] + m[k][1] * rgb[1] + m[k][2] * rgb[2], 0)) * 1023;
            mh = fmax(mh, fabs(b[(y * PW + x) * 3 + k] - hq[k]));
            CHECK(fabs(b[(y * PW + x) * 3 + k] - hq[k]) <= 1.0, "pulp HDR (%d,%d) ch%d %.0f want %.2f", x, y, k, b[(y * PW + x) * 3 + k], hq[k]); }
        (void)gi;
    }
    int mid = (PH / 2 * PW + PW / 2) * 3, cor = (2 * PW + 2) * 3;
    printf("pulp on, flat ramp: SDR max dev %.2f, HDR10 (graded before expansion) max dev %.2f codes; centre RGB %.0f %.0f %.0f (warm)\n",
           md, mh, a[mid], a[mid + 1], a[mid + 2]);
    CHECK(a[mid] > a[mid + 2] + 8, "grade not warm");
    CHECK(a[(PH / 2 * PW + 2) * 3 + 1] <= a[mid + 1], "vignette");
    (void)cor;
    /* grain: zero-mean, bounded, present */
    prun(0, U8, (Nv2aHdrParams){ 203, 1000, 1, 0, 1, 1, 7, 0 }, b);
    double sum = 0, mx = 0; int nz = 0;
    for (int i = 0; i < PW * PH * 3; i++) { double dd = b[i] - a[i]; sum += dd; mx = fmax(mx, fabs(dd)); nz += dd != 0; }
    printf("grain: mean %.3f, max %.0f, %d of %d values moved\n", sum / (PW * PH * 3), mx, nz, PW * PH * 3);
    CHECK(fabs(sum / (PW * PH * 3)) < 0.3 && mx <= 12 && nz > PW * PH, "grain");
    /* bloom + shafts around the bright disc: brighter than the graded background,
       more so nearer the sun */
    prun(1, U8, (Nv2aHdrParams){ 203, 1000, 1, 0, 1, 0, 0, 0 }, a);
    double bg[3], prev = 1e9; int x;
    printf("disc: ");
    for (x = 191; x >= 40; x -= x > 180 ? 11 : 20) {   /* along y = 30, away from the sun at x = 200 */
        int c[3]; psrc(1, x, 30, c);
        for (int k = 0; k < 3; k++) bg[k] = s2l(c[k] / 255.0);
        grade(bg, 1);
        double e = l2s(fmin(bg[1] * vign(x + 0.5, 30.5, 1), 1)) * 255, g = a[(30 * PW + x) * 3 + 1];
        printf("x%d %+.0f ", x, g - e);
        CHECK(g - e >= 0 && g <= prev + 1e-9, "light at x=%d: %.0f over bg %.1f (prev %.0f)", x, g, e, prev);
        if (x == 191) CHECK(g - e >= 6, "no glow next to the sun (%.0f)", g - e);
        prev = g;
    }
    printf("\n");
    return fails - f0;
}

int main(void)
{
    /* 1. the mirror against published ST 2084 codes, and its curve */
    CHECK(fabs(pq(100) - 0.50808) < 5e-4, "pq(100) %.5f", pq(100));
    CHECK(fabs(pq(203) - 0.58069) < 5e-4, "pq(203) %.5f", pq(203));
    CHECK(fabs(pq(1000) - 0.75183) < 5e-4, "pq(1000) %.5f", pq(1000));
    CHECK(fabs(pq(10000) - 1.0) < 1e-9, "pq(10000) %.5f", pq(10000));
    Nv2aHdrParams cv[3] = { { 203, 1000, 1, 1, 0, 0, 0, 0 }, { 203, 4000, 1, 1, 0, 0, 0, 0 }, { 100, 600, 0.3f, 2, 0, 0, 0, 0 } };
    for (int k = 0; k < 3; k++) {
        double prev = -1;
        for (int i = 0; i <= 10000; i++) {
            double Y = i / 10000.0, n = nits_of(Y, &cv[k]);
            CHECK(n >= prev, "curve %d not monotonic at Y=%.4f", k, Y);
            if (Y <= 0.6) CHECK(fabs(n - Y * cv[k].paper) < 1e-9, "curve %d below knee moved Y=%.4f", k, Y);
            prev = n;
        }
        CHECK(fabs(nits_of(1, &cv[k]) - (cv[k].paper + (cv[k].peak - cv[k].paper) * cv[k].strength)) < 1e-9,
              "curve %d white", k);
    }
    int bad_math = fails;
    printf("mirror: pq(203)=%.5f pq(1000)=%.5f, curves monotonic, knee flat: %s\n",
           pq(203), pq(1000), bad_math ? "FAIL" : "ok");

    /* 2. the shader on lavapipe */
    if (nv2a_vk_device_create(&d)) { printf("FAIL: device\n"); return 1; }
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL,
                                        d.cmd_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    vkAllocateCommandBuffers(d.dev, &cai, &cmd);
    VkImageView sv;
    VkImage si = image(VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &sv);
    VkBuffer up, rb; VkDeviceMemory upm, rbm; uint8_t *upp, *rbp;
    nv2a_vk_buffer_create(&d, W * H * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1, &up, &upm);
    nv2a_vk_buffer_create(&d, W * H * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &rb, &rbm);
    vkMapMemory(d.dev, upm, 0, VK_WHOLE_SIZE, 0, (void **)&upp);
    vkMapMemory(d.dev, rbm, 0, VK_WHOLE_SIZE, 0, (void **)&rbp);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int c[3]; uint8_t *q = upp + (y * W + x) * 4;
            src_rgb(x, y, c);
            q[0] = (uint8_t)c[2]; q[1] = (uint8_t)c[1]; q[2] = (uint8_t)c[0]; q[3] = 255;   /* BGRA */
        }
    begin();
    bar(si, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.imageSubresource.layerCount = 1;
    c.imageExtent.width = W; c.imageExtent.height = H; c.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(cmd, up, si, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    bar(si, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    submit();

    int bad = 0;
    bad += run(sv, VK_FORMAT_A2B10G10R10_UNORM_PACK32, (Nv2aHdrParams){ 203, 1000, 1, NV2A_HDR_PQ, 0, 0, 0, 0 }, rb, rbp, "PQ 203/1000 s1");
    bad += run(sv, VK_FORMAT_A2B10G10R10_UNORM_PACK32, (Nv2aHdrParams){ 203, 1000, 0, NV2A_HDR_PQ, 0, 0, 0, 0 }, rb, rbp, "PQ 203 no highlights");
    bad += run(sv, VK_FORMAT_R16G16B16A16_SFLOAT, (Nv2aHdrParams){ 203, 1000, 1, NV2A_HDR_SCRGB, 0, 0, 0, 0 }, rb, rbp, "scRGB 203/1000 s1");
    bad += run(sv, VK_FORMAT_R16G16B16A16_SFLOAT, (Nv2aHdrParams){ 80, 400, 0.5f, NV2A_HDR_SCRGB, 0, 0, 0, 0 }, rb, rbp, "scRGB 80/400 s.5");
    if (!bad && !bad_math && !fails) printf("PRESENT_HDR_OK\n");
    if (!pulp_tests()) printf("PRESENT_PULP_OK\n");
    printf("fails=%d\n", fails);
    return fails != 0;
}
