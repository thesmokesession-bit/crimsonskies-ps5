/* fsr_test: FSR 1 in the present chain on lavapipe. EASU (shaders/present_easu.frag)
 * upscales a 48x32 B8G8R8A8 frame 3x into a 160x96 target with a pillarboxed
 * 144x96 rect (8 px bars), then the present pass (present_hdr.frag) runs RCAS.
 * Checks: flat in = flat out; bars black; a smooth ramp matches the exact linear
 * value within 1 code (nearest misses by ~2); a hard edge is steeper than the
 * bilinear upscale of the same frame and never leaves the source range (no
 * ringing); RCAS off = pass-through, RCAS on steepens the edge and leaves flat
 * areas alone. FSR_TEST_OK when all hold. Build/run: tests/fsr_test.sh */
#include "nv2a_vk_present.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define SW 48
#define SH 32
#define OW 160
#define OH 96
#define RX 8      /* rect x: 144 wide = 3x */
static int fails;
#define CHECK(c, ...) do { if (!(c)) { if (fails++ < 12) { printf("FAIL: " __VA_ARGS__); printf("\n"); } } } while (0)

void overlay_draw_ex(VkCommandBuffer c, VkImage i, uint32_t w, uint32_t h, VkImageLayout l) { (void)c; (void)i; (void)w; (void)h; (void)l; }
void overlay_vk_forget_targets(void) {}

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
static VkImage image(uint32_t w, uint32_t h, VkImageUsageFlags u, VkImageView *view)
{
    VkImageCreateInfo ii;
    memset(&ii, 0, sizeof(ii));
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO; ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_B8G8R8A8_UNORM;
    ii.extent.width = w; ii.extent.height = h; ii.extent.depth = 1;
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
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = VK_FORMAT_B8G8R8A8_UNORM;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = vi.subresourceRange.layerCount = 1;
    vkCreateImageView(d.dev, &vi, NULL, view);
    return img;
}

static uint8_t srcpx[SH][SW], easu[OH][OW], rc0[OH][OW], rc1[OH][OW];
static VkImage si, mi, oi; static VkImageView sv, mv, ov;
static VkBuffer up, rb; static uint8_t *upp, *rbp;
static Nv2aVkHdrPass ep, hp;
static VkFramebuffer mfb, ofb;

static void readback(VkImage img, uint8_t out[OH][OW])
{
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.imageSubresource.layerCount = 1;
    c.imageExtent.width = OW; c.imageExtent.height = OH; c.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &c);
    submit();
    for (int y = 0; y < OH; y++)
        for (int x = 0; x < OW; x++) out[y][x] = rbp[(y * OW + x) * 4 + 1];   /* G; grey in */
}

/* frame -> EASU -> easu[], then present pass with sharp 0 -> rc0[], sharp 1 -> rc1[] */
static void run(void)
{
    VkBufferImageCopy c;
    for (int y = 0; y < SH; y++)
        for (int x = 0; x < SW; x++) { uint8_t *q = upp + (y * SW + x) * 4; q[0] = q[1] = q[2] = srcpx[y][x]; q[3] = 255; }
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.imageSubresource.layerCount = 1;
    c.imageExtent.width = SW; c.imageExtent.height = SH; c.imageExtent.depth = 1;
    begin();
    bar(si, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cmd, up, si, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    bar(si, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    float rect[4] = { RX, 0, 3 * SW, 3 * SH };
    VkExtent2D ext = { OW, OH };
    nv2a_vk_easu_pass_record(&ep, cmd, mfb, ext, rect);
    bar(mi, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    readback(mi, easu);
    for (int k = 0; k < 2; k++) {
        Nv2aHdrParams q = { 203, 1000, 1, 0, 0, 0, 0, k ? 1.0f : 0.0f };
        begin();
        bar(mi, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        nv2a_vk_hdr_pass_record(&hp, cmd, ofb, ext, &q);
        bar(oi, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        bar(mi, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        readback(oi, k ? rc1 : rc0);
    }
}

static double bilin(double fx)   /* the row's bilinear value at source x (texel units, centres at +0.5) */
{
    double u = fx - 0.5; int x0 = (int)floor(u); double t = u - x0;
    int a = x0 < 0 ? 0 : x0 > SW - 1 ? SW - 1 : x0, b = x0 + 1 > SW - 1 ? SW - 1 : x0 + 1 < 0 ? 0 : x0 + 1;
    return srcpx[0][a] * (1 - t) + srcpx[0][b] * t;
}

int main(void)
{
    if (nv2a_vk_device_create(&d)) { printf("FAIL: device\n"); return 1; }
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL,
                                        d.cmd_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    VkDeviceMemory upm, rbm;
    vkAllocateCommandBuffers(d.dev, &cai, &cmd);
    si = image(SW, SH, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &sv);
    mi = image(OW, OH, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &mv);
    oi = image(OW, OH, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &ov);
    nv2a_vk_buffer_create(&d, SW * SH * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1, &up, &upm);
    nv2a_vk_buffer_create(&d, OW * OH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &rb, &rbm);
    vkMapMemory(d.dev, upm, 0, VK_WHOLE_SIZE, 0, (void **)&upp);
    vkMapMemory(d.dev, rbm, 0, VK_WHOLE_SIZE, 0, (void **)&rbp);
    if (nv2a_vk_easu_pass_create(&ep, d.dev, VK_FORMAT_B8G8R8A8_UNORM)
        || nv2a_vk_hdr_pass_create(&hp, d.dev, VK_FORMAT_B8G8R8A8_UNORM)) { printf("FAIL: passes\n"); return 1; }
    nv2a_vk_hdr_pass_src(&ep, d.dev, sv);
    nv2a_vk_hdr_pass_src(&hp, d.dev, mv);
    VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, ep.rp, 1, &mv, OW, OH, 1 };
    vkCreateFramebuffer(d.dev, &fi, NULL, &mfb);
    fi.renderPass = hp.rp; fi.pAttachments = &ov;
    vkCreateFramebuffer(d.dev, &fi, NULL, &ofb);

    /* 1. flat */
    memset(srcpx, 150, sizeof srcpx);
    run();
    int dev = 0;
    for (int y = 0; y < OH; y++)
        for (int x = 0; x < OW; x++) {
            int in = x >= RX && x < RX + 3 * SW;
            int e = abs(easu[y][x] - (in ? 150 : 0));
            if (e > dev) dev = e;
            CHECK(e <= 1, "flat (%d,%d) %d want %d", x, y, easu[y][x], in ? 150 : 0);
            CHECK(abs(rc1[y][x] - easu[y][x]) <= 1, "flat RCAS moved (%d,%d) %d -> %d", x, y, easu[y][x], rc1[y][x]);
        }
    printf("flat: max dev %d, bars black\n", dev);

    /* 2. smooth ramp (3 codes per source texel), interior only */
    for (int y = 0; y < SH; y++) for (int x = 0; x < SW; x++) srcpx[y][x] = (uint8_t)(40 + 3 * x);
    run();
    double rmax = 0;
    for (int x = RX + 6; x < RX + 3 * SW - 6; x++) {
        double want = bilin((x - RX + 0.5) / 3.0), e = fabs(easu[OH / 2][x] - want);
        if (e > rmax) rmax = e;
    }
    printf("ramp: max |easu - linear| %.2f codes\n", rmax);
    CHECK(rmax <= 1.0, "ramp off linear by %.2f codes", rmax);

    /* 3. hard edge 32 | 224 at source x = 24 */
    for (int y = 0; y < SH; y++) for (int x = 0; x < SW; x++) srcpx[y][x] = x < 24 ? 32 : 224;
    run();
    int ge = 0, g0 = 0, g1 = 0, lo = 255, hi = 0;
    double gb = 0;
    for (int x = RX; x < RX + 3 * SW - 1; x++) {
        int y = OH / 2;
        ge = abs(easu[y][x + 1] - easu[y][x]) > ge ? abs(easu[y][x + 1] - easu[y][x]) : ge;
        g0 = abs(rc0[y][x + 1] - rc0[y][x]) > g0 ? abs(rc0[y][x + 1] - rc0[y][x]) : g0;
        g1 = abs(rc1[y][x + 1] - rc1[y][x]) > g1 ? abs(rc1[y][x + 1] - rc1[y][x]) : g1;
        double b = fabs(bilin((x + 1 - RX + 0.5) / 3.0) - bilin((x - RX + 0.5) / 3.0));
        if (b > gb) gb = b;
        if (easu[y][x] < lo) lo = easu[y][x];
        if (easu[y][x] > hi) hi = easu[y][x];
    }
    for (int y = 0; y < OH; y++) for (int x = RX; x < RX + 3 * SW; x++)
        CHECK(abs(rc0[y][x] - easu[y][x]) <= 1, "RCAS off not pass-through (%d,%d) %d -> %d", x, y, easu[y][x], rc0[y][x]);
    printf("edge: max step bilinear %.1f, EASU %d, RCAS off %d, RCAS on %d; EASU range %d..%d\n", gb, ge, g0, g1, lo, hi);
    CHECK(ge > gb * 1.2, "EASU edge %d not steeper than bilinear %.1f", ge, gb);
    CHECK(lo >= 31 && hi <= 225, "EASU rings: %d..%d outside 32..224", lo, hi);
    CHECK(g1 > ge, "RCAS on: edge %d not steeper than %d", g1, ge);
    if (!fails) printf("FSR_TEST_OK\n");
    printf("fails=%d\n", fails);
    return fails != 0;
}
