/* overlay_vk.c - the overlay's own Vulkan pass over the presented frame:
 * copy the frame into a small mip chain (the blur), then draw the triangle
 * list from overlay_draw.c with shaders/overlay.{vert,frag}, blending onto
 * the target. One overlay per process. */
#include "overlay.h"
#include "overlay_draw.h"
#include "overlay_ui.h"
#include "overlay_font.h"
#include "shaders/overlay.vert.spv.h"
#include "shaders/overlay.frag.spv.h"
#include <string.h>
#include <stdio.h>

#define NTARGETS 8
#define NBLUR 5
typedef struct { VkImage img; uint32_t w, h; VkImageView view; VkFramebuffer fb; } Target;
typedef struct { float inv_half[2]; int32_t mode; float paper, alpha, p0, p1, p2; } Push;

static struct {
    Nv2aVkDevice *d;
    VkFormat fmt;
    int mode; float paper;
    VkRenderPass rp;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkPipeline pipe;
    VkDescriptorPool pool;
    VkDescriptorSet ds;
    VkSampler smp;
    VkImage atlas; VkDeviceMemory atlas_mem; VkImageView atlas_view;
    VkBuffer vb[2]; VkDeviceMemory vb_mem[2]; OvVertex *vmap[2]; int slot;
    VkImage blur[NBLUR]; VkDeviceMemory blur_mem[NBLUR]; VkImageView blur_view;
    uint32_t bw[NBLUR], bh[NBLUR], blur_w, blur_h; int nblur;
    Target t[NTARGETS]; int tnext;
} V;

static VkResult image(uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags u, VkImage *img, VkDeviceMemory *mem)
{
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    uint32_t mt = 0;
    VkResult r;
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = f; ii.extent.width = w; ii.extent.height = h; ii.extent.depth = 1;
    ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = u; ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if ((r = vkCreateImage(V.d->dev, &ii, NULL, img)) != VK_SUCCESS) return r;
    vkGetImageMemoryRequirements(V.d->dev, *img, &mr);
    nv2a_vk_memtype(V.d->phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &mt);
    ai.allocationSize = mr.size; ai.memoryTypeIndex = mt;
    if ((r = vkAllocateMemory(V.d->dev, &ai, NULL, mem)) != VK_SUCCESS) return r;
    return vkBindImageMemory(V.d->dev, *img, *mem, 0);
}
static VkImageView view(VkImage img, VkFormat f)
{
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkImageView v = VK_NULL_HANDLE;
    vi.image = img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = f;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; vi.subresourceRange.levelCount = 1; vi.subresourceRange.layerCount = 1;
    vkCreateImageView(V.d->dev, &vi, NULL, &v);
    return v;
}
static void barrier(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static VkResult upload_atlas(void)
{
    VkBuffer sb; VkDeviceMemory sm; void *p;
    VkCommandBufferAllocateInfo ca = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkBufferImageCopy c; VkCommandBuffer cmd; VkResult r;
    if ((r = image(OV_ATLAS_W, OV_ATLAS_H, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   &V.atlas, &V.atlas_mem)) != VK_SUCCESS) return r;
    V.atlas_view = view(V.atlas, VK_FORMAT_R8_UNORM);
    if ((r = nv2a_vk_buffer_create(V.d, sizeof ov_atlas, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1, &sb, &sm)) != VK_SUCCESS) return r;
    vkMapMemory(V.d->dev, sm, 0, VK_WHOLE_SIZE, 0, &p);
    memcpy(p, ov_atlas, sizeof ov_atlas);
    vkUnmapMemory(V.d->dev, sm);
    ca.commandPool = V.d->cmd_pool; ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ca.commandBufferCount = 1;
    if ((r = vkAllocateCommandBuffers(V.d->dev, &ca, &cmd)) != VK_SUCCESS) return r;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    barrier(cmd, V.atlas, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&c, 0, sizeof c);
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.imageSubresource.layerCount = 1;
    c.imageExtent.width = OV_ATLAS_W; c.imageExtent.height = OV_ATLAS_H; c.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(cmd, sb, V.atlas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    barrier(cmd, V.atlas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    vkEndCommandBuffer(cmd);
    si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    r = vkQueueSubmit(V.d->gfx_queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(V.d->gfx_queue);
    vkFreeCommandBuffers(V.d->dev, V.d->cmd_pool, 1, &cmd);
    vkDestroyBuffer(V.d->dev, sb, NULL);
    vkFreeMemory(V.d->dev, sm, NULL);
    return r;
}

static void write_ds(void)
{
    VkDescriptorImageInfo ii[2] = { { V.smp, V.atlas_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                                    { V.smp, V.blur_view ? V.blur_view : V.atlas_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } };
    VkWriteDescriptorSet w[2];
    memset(w, 0, sizeof w);
    for (int i = 0; i < 2; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[i].dstSet = V.ds; w[i].dstBinding = (uint32_t)i;
        w[i].descriptorCount = 1; w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[i].pImageInfo = &ii[i];
    }
    vkUpdateDescriptorSets(V.d->dev, 2, w, 0, NULL);
}

VkResult overlay_vk_init(Nv2aVkDevice *d, VkFormat fmt, int out_mode, float paper_nits)
{
    VkResult r;
    VkDevice dev = d->dev;
    memset(&V, 0, sizeof V);
    V.d = d; V.fmt = fmt; V.mode = out_mode; V.paper = paper_nits > 0 ? paper_nits : 203;
    {
        VkAttachmentDescription a = { 0 };
        VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkSubpassDescription sp = { 0 };
        VkRenderPassCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
        a.format = fmt; a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &ref;
        ci.attachmentCount = 1; ci.pAttachments = &a; ci.subpassCount = 1; ci.pSubpasses = &sp;
        if ((r = vkCreateRenderPass(dev, &ci, NULL, &V.rp)) != VK_SUCCESS) return r;
    }
    {
        VkDescriptorSetLayoutBinding bd[2] = { { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
                                               { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL } };
        VkDescriptorSetLayoutCreateInfo li = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        VkPushConstantRange pr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push) };
        VkPipelineLayoutCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 };
        VkDescriptorPoolCreateInfo poi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        VkSamplerCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        li.bindingCount = 2; li.pBindings = bd;
        if ((r = vkCreateDescriptorSetLayout(dev, &li, NULL, &V.dsl)) != VK_SUCCESS) return r;
        pi.setLayoutCount = 1; pi.pSetLayouts = &V.dsl; pi.pushConstantRangeCount = 1; pi.pPushConstantRanges = &pr;
        if ((r = vkCreatePipelineLayout(dev, &pi, NULL, &V.pl)) != VK_SUCCESS) return r;
        poi.maxSets = 1; poi.poolSizeCount = 1; poi.pPoolSizes = &ps;
        if ((r = vkCreateDescriptorPool(dev, &poi, NULL, &V.pool)) != VK_SUCCESS) return r;
        dai.descriptorPool = V.pool; dai.descriptorSetCount = 1; dai.pSetLayouts = &V.dsl;
        if ((r = vkAllocateDescriptorSets(dev, &dai, &V.ds)) != VK_SUCCESS) return r;
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if ((r = vkCreateSampler(dev, &si, NULL, &V.smp)) != VK_SUCCESS) return r;
    }
    {
        VkShaderModule vs = nv2a_vk_shader(d, overlay_vert_spv, sizeof overlay_vert_spv);
        VkShaderModule fs = nv2a_vk_shader(d, overlay_frag_spv, sizeof overlay_frag_spv);
        VkPipelineShaderStageCreateInfo st[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL },
                                                  { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL } };
        VkVertexInputBindingDescription vb = { 0, sizeof(OvVertex), VK_VERTEX_INPUT_RATE_VERTEX };
        VkVertexInputAttributeDescription va[5] = {
            { 0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(OvVertex, x) }, { 1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(OvVertex, u) },
            { 2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(OvVertex, col) }, { 3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(OvVertex, p) },
            { 4, 0, VK_FORMAT_R32_SFLOAT, offsetof(OvVertex, kind) } };
        VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
        VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
        VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
        VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
        VkPipelineColorBlendAttachmentState ba = { 0 };
        VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
        VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
        VkPipelineDynamicStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
        VkGraphicsPipelineCreateInfo gp = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
        vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &vb;
        vi.vertexAttributeDescriptionCount = 5; vi.pVertexAttributeDescriptions = va;
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        vp.viewportCount = 1; vp.scissorCount = 1;
        rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        ba.blendEnable = VK_TRUE;
        ba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA; ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; ba.colorBlendOp = VK_BLEND_OP_ADD;
        ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; ba.alphaBlendOp = VK_BLEND_OP_ADD;
        ba.colorWriteMask = 0xF;
        cb.attachmentCount = 1; cb.pAttachments = &ba;
        ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
        gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia; gp.pViewportState = &vp;
        gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pColorBlendState = &cb; gp.pDynamicState = &ds;
        gp.layout = V.pl; gp.renderPass = V.rp;
        r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &V.pipe);
        vkDestroyShaderModule(dev, vs, NULL);
        vkDestroyShaderModule(dev, fs, NULL);
        if (r != VK_SUCCESS) return r;
    }
    for (int i = 0; i < 2; i++) {
        if ((r = nv2a_vk_buffer_create(d, sizeof(OvVertex) * OV_MAX_VERTS, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, 1,
                                       &V.vb[i], &V.vb_mem[i])) != VK_SUCCESS) return r;
        vkMapMemory(dev, V.vb_mem[i], 0, VK_WHOLE_SIZE, 0, (void **)&V.vmap[i]);
    }
    if ((r = upload_atlas()) != VK_SUCCESS) return r;
    write_ds();
    return VK_SUCCESS;
}

void overlay_vk_set_output(int out_mode, float paper_nits) { V.mode = out_mode; if (paper_nits > 0) V.paper = paper_nits; }

static void blur_free(void)
{
    for (int i = 0; i < NBLUR; i++) {
        if (V.blur[i]) vkDestroyImage(V.d->dev, V.blur[i], NULL);
        if (V.blur_mem[i]) vkFreeMemory(V.d->dev, V.blur_mem[i], NULL);
        V.blur[i] = VK_NULL_HANDLE; V.blur_mem[i] = VK_NULL_HANDLE;
    }
    if (V.blur_view) vkDestroyImageView(V.d->dev, V.blur_view, NULL);
    V.blur_view = VK_NULL_HANDLE;
    V.blur_w = V.blur_h = 0;
}
/* halvings down to about 1/16 of a 1080p frame's height (CSS blur(16px)), scaled with the target */
static int blur_ensure(uint32_t w, uint32_t h)
{
    uint32_t cw = w, ch = h;
    if (V.blur_w == w && V.blur_h == h) return 1;
    vkDeviceWaitIdle(V.d->dev);   /* a new size: the old chain may still be in use */
    blur_free();
    V.nblur = 0;
    while (V.nblur < NBLUR && ch > 80) {
        cw = cw / 2 ? cw / 2 : 1; ch = ch / 2 ? ch / 2 : 1;
        if (image(cw, ch, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                  | VK_IMAGE_USAGE_SAMPLED_BIT, &V.blur[V.nblur], &V.blur_mem[V.nblur]) != VK_SUCCESS) return 0;
        V.bw[V.nblur] = cw; V.bh[V.nblur] = ch;
        V.nblur++;
    }
    if (!V.nblur) return 0;
    V.blur_view = view(V.blur[V.nblur - 1], VK_FORMAT_R16G16B16A16_SFLOAT);
    V.blur_w = w; V.blur_h = h;
    write_ds();
    return 1;
}

static Target *target(VkImage img, uint32_t w, uint32_t h)
{
    Target *t;
    VkFramebufferCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    for (int i = 0; i < NTARGETS; i++)
        if (V.t[i].img == img && V.t[i].w == w && V.t[i].h == h) return &V.t[i];
    t = &V.t[V.tnext];
    V.tnext = (V.tnext + 1) % NTARGETS;
    if (t->fb) { vkDeviceWaitIdle(V.d->dev); vkDestroyFramebuffer(V.d->dev, t->fb, NULL); vkDestroyImageView(V.d->dev, t->view, NULL); }
    t->img = img; t->w = w; t->h = h;
    t->view = view(img, V.fmt);
    fi.renderPass = V.rp; fi.attachmentCount = 1; fi.pAttachments = &t->view;
    fi.width = w; fi.height = h; fi.layers = 1;
    if (vkCreateFramebuffer(V.d->dev, &fi, NULL, &t->fb) != VK_SUCCESS) { t->fb = VK_NULL_HANDLE; return NULL; }
    return t;
}

void overlay_vk_forget_targets(void)
{
    if (!V.d) return;
    for (int i = 0; i < NTARGETS; i++) {
        if (V.t[i].fb) vkDestroyFramebuffer(V.d->dev, V.t[i].fb, NULL);
        if (V.t[i].view) vkDestroyImageView(V.d->dev, V.t[i].view, NULL);
    }
    memset(V.t, 0, sizeof V.t);
}

int overlay_draw_ex(VkCommandBuffer cmd, VkImage img, uint32_t w, uint32_t h, VkImageLayout layout)
{
    int n;
    Target *t;
#ifdef OV_NEG_DRAW_CLOSED   /* negative control: the pass runs while closed */
    if (!V.pipe) return 0;
#else
    if (!V.pipe || !ov_visible()) return 0;
#endif
    n = ov_build(V.vmap[V.slot], OV_MAX_VERTS, w, h, ov_clock());
    if (!n || !blur_ensure(w, h) || !(t = target(img, w, h))) return 0;
    /* the frame -> the blur chain (each blit halves, LINEAR: a box filter) */
    barrier(cmd, img, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    {
        VkImage src = img;
        uint32_t sw = w, sh = h;
        for (int i = 0; i < V.nblur; i++) {
            VkImageBlit bl;
            memset(&bl, 0, sizeof bl);
            bl.srcSubresource.aspectMask = bl.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            bl.srcSubresource.layerCount = bl.dstSubresource.layerCount = 1;
            bl.srcOffsets[1].x = (int32_t)sw; bl.srcOffsets[1].y = (int32_t)sh; bl.srcOffsets[1].z = 1;
            bl.dstOffsets[1].x = (int32_t)V.bw[i]; bl.dstOffsets[1].y = (int32_t)V.bh[i]; bl.dstOffsets[1].z = 1;
            barrier(cmd, V.blur[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.blur[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
            barrier(cmd, V.blur[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    i == V.nblur - 1 ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            src = V.blur[i]; sw = V.bw[i]; sh = V.bh[i];
        }
    }
    barrier(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    {
        VkRenderPassBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 };
        VkRect2D sc = { { 0, 0 }, { w, h } };
        VkDeviceSize off = 0;
        Push p;
        memset(&p, 0, sizeof p);
        p.inv_half[0] = 2.0f / (float)w; p.inv_half[1] = 2.0f / (float)h;
        p.mode = V.mode; p.paper = V.paper; p.alpha = 1;
        bi.renderPass = V.rp; bi.framebuffer = t->fb; bi.renderArea = sc;
        vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, V.pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, V.pl, 0, 1, &V.ds, 0, NULL);
        vkCmdBindVertexBuffers(cmd, 0, 1, &V.vb[V.slot], &off);
        vkCmdPushConstants(cmd, V.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof p, &p);
        vkCmdDraw(cmd, (uint32_t)n, 1, 0, 0);
        vkCmdEndRenderPass(cmd);
    }
    barrier(cmd, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, layout);
    V.slot ^= 1;
    return 1;
}

int overlay_draw(VkCommandBuffer cmd, VkImage img, uint32_t w, uint32_t h)
{
    return overlay_draw_ex(cmd, img, w, h, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
}

void overlay_vk_destroy(void)
{
    VkDevice dev;
    if (!V.d) return;
    dev = V.d->dev;
    vkDeviceWaitIdle(dev);
    overlay_vk_forget_targets();
    blur_free();
    for (int i = 0; i < 2; i++) { if (V.vb[i]) vkDestroyBuffer(dev, V.vb[i], NULL); if (V.vb_mem[i]) vkFreeMemory(dev, V.vb_mem[i], NULL); }
    if (V.atlas_view) vkDestroyImageView(dev, V.atlas_view, NULL);
    if (V.atlas) vkDestroyImage(dev, V.atlas, NULL);
    if (V.atlas_mem) vkFreeMemory(dev, V.atlas_mem, NULL);
    if (V.smp) vkDestroySampler(dev, V.smp, NULL);
    if (V.pool) vkDestroyDescriptorPool(dev, V.pool, NULL);
    if (V.pipe) vkDestroyPipeline(dev, V.pipe, NULL);
    if (V.pl) vkDestroyPipelineLayout(dev, V.pl, NULL);
    if (V.dsl) vkDestroyDescriptorSetLayout(dev, V.dsl, NULL);
    if (V.rp) vkDestroyRenderPass(dev, V.rp, NULL);
    memset(&V, 0, sizeof V);
}
