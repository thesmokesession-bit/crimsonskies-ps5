#include "nv2a_vk_present.h"
#include "overlay/overlay.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdatomic.h>
#include "shaders/present_pass.vert.spv.h"
#include "shaders/present_hdr.frag.spv.h"
#ifndef NV2A_EASU_SPV   /* tests/fsr_test.sh swaps in a broken build of it (negative control) */
#define NV2A_EASU_SPV "shaders/present_easu.frag.spv.h"
#endif
#include NV2A_EASU_SPV

void nv2a_vk_present_fit(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh,
                         Nv2aFit fit, VkOffset3D out[2])
{
    uint32_t w = dw, h = dh;
    if (fit == NV2A_FIT_ASPECT) {
        if ((uint64_t)dw * sh > (uint64_t)dh * sw)      /* wider: pillarbox */
            w = (uint32_t)(((uint64_t)sw * dh + sh / 2) / sh);
        else                                            /* taller: letterbox */
            h = (uint32_t)(((uint64_t)sh * dw + sw / 2) / sw);
    }
    out[0].x = (int32_t)((dw - w) / 2); out[0].y = (int32_t)((dh - h) / 2); out[0].z = 0;
#ifdef NV2A_PRESENT_NEG_ASPECT   /* negative control: bars not centred, image flush left */
    out[0].x = 0;
#endif
#ifdef NV2A_PRESENT_NEG_FILL     /* negative control: fill keeps the 4:3 pillar offset */
    if (fit == NV2A_FIT_FILL && (uint64_t)dw * sh > (uint64_t)dh * sw)
        out[0].x = (int32_t)((dw - (uint64_t)sw * dh / sh) / 2);
#endif
    out[1].x = (int32_t)(((dw - w) / 2) + w); out[1].y = out[0].y + (int32_t)h; out[1].z = 1;
}

/* ── SDR -> HDR pass ─────────────────────────────────────────────────── */
static VkShaderModule shader(VkDevice dev, const uint32_t *code, size_t bytes)
{
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, bytes, code };
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(dev, &ci, NULL, &m);
    return m;
}

static VkResult pass_create(Nv2aVkHdrPass *h, VkDevice dev, VkFormat fmt,
                            const uint32_t *frag, size_t frag_bytes)
{
    VkResult r;
    memset(h, 0, sizeof(*h));
    h->fmt = fmt;
    VkAttachmentDescription a;
    memset(&a, 0, sizeof(a));
    a.format = fmt; a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp;
    memset(&sp, 0, sizeof(sp));
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1; sp.pColorAttachments = &ref;
    /* the swapchain image's layout change waits for the acquire semaphore,
       which the submit waits on at COLOR_ATTACHMENT_OUTPUT */
    VkSubpassDependency dep = { VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0 };
    VkRenderPassCreateInfo rci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &a, 1, &sp, 1, &dep };
    if ((r = vkCreateRenderPass(dev, &rci, NULL, &h->rp)) != VK_SUCCESS) return r;

    VkDescriptorSetLayoutBinding b = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo dli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &b };
    if ((r = vkCreateDescriptorSetLayout(dev, &dli, NULL, &h->dsl)) != VK_SUCCESS) return r;
    VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Nv2aHdrParams) };
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &h->dsl, 1, &pcr };
    if ((r = vkCreatePipelineLayout(dev, &pli, NULL, &h->pl)) != VK_SUCCESS) return r;
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps };
    if ((r = vkCreateDescriptorPool(dev, &dpi, NULL, &h->pool)) != VK_SUCCESS) return r;
    VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, h->pool, 1, &h->dsl };
    if ((r = vkAllocateDescriptorSets(dev, &dai, &h->ds)) != VK_SUCCESS) return r;
    VkSamplerCreateInfo smi;
    memset(&smi, 0, sizeof(smi));
    smi.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;   /* texelFetch: filter unused */
    smi.addressModeU = smi.addressModeV = smi.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if ((r = vkCreateSampler(dev, &smi, NULL, &h->smp)) != VK_SUCCESS) return r;

    VkShaderModule vs = shader(dev, present_pass_vert_spv, sizeof(present_pass_vert_spv));
    VkShaderModule fs = shader(dev, frag, frag_bytes);
    VkPipelineShaderStageCreateInfo st[2];
    memset(st, 0, sizeof(st));
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi;
    memset(&vi, 0, sizeof(vi)); vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia;
    memset(&ia, 0, sizeof(ia)); ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps;
    memset(&vps, 0, sizeof(vps)); vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs;
    memset(&rs, 0, sizeof(rs)); rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms;
    memset(&ms, 0, sizeof(ms)); ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba;
    memset(&cba, 0, sizeof(cba));
    cba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb;
    memset(&cb, 0, sizeof(cb)); cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn };
    VkGraphicsPipelineCreateInfo gp;
    memset(&gp, 0, sizeof(gp));
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.stageCount = 2; gp.pStages = st;
    gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia; gp.pViewportState = &vps;
    gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pColorBlendState = &cb;
    gp.pDynamicState = &ds; gp.layout = h->pl; gp.renderPass = h->rp;
    r = vs && fs ? vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &h->pipe)
                 : VK_ERROR_INITIALIZATION_FAILED;
    if (vs) vkDestroyShaderModule(dev, vs, NULL);
    if (fs) vkDestroyShaderModule(dev, fs, NULL);
    return r;
}

VkResult nv2a_vk_hdr_pass_create(Nv2aVkHdrPass *h, VkDevice dev, VkFormat fmt)
{
    return pass_create(h, dev, fmt, present_hdr_frag_spv, sizeof(present_hdr_frag_spv));
}

VkResult nv2a_vk_easu_pass_create(Nv2aVkHdrPass *h, VkDevice dev, VkFormat fmt)
{
    return pass_create(h, dev, fmt, present_easu_frag_spv, sizeof(present_easu_frag_spv));
}

void nv2a_vk_hdr_pass_src(Nv2aVkHdrPass *h, VkDevice dev, VkImageView src)
{
    VkDescriptorImageInfo ii = { h->smp, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w;
    memset(&w, 0, sizeof(w));
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = h->ds; w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w.pImageInfo = &ii;
    vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
}

static void pass_begin(const Nv2aVkHdrPass *h, VkCommandBuffer cmd, VkFramebuffer fb, VkExtent2D ext)
{
    VkRenderPassBeginInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    bi.renderPass = h->rp; bi.framebuffer = fb; bi.renderArea.extent = ext;
    vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp = { 0, 0, (float)ext.width, (float)ext.height, 0, 1 };
    VkRect2D sc = { { 0, 0 }, ext };
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, h->pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, h->pl, 0, 1, &h->ds, 0, NULL);
}

void nv2a_vk_easu_pass_record(const Nv2aVkHdrPass *h, VkCommandBuffer cmd, VkFramebuffer fb,
                              VkExtent2D ext, const float rect[4])
{
    float q[8] = { rect[0], rect[1], rect[2], rect[3], 0, 0, 0, 0 };   /* q[4] = pulp for the vertex shader: off */
#ifdef NV2A_PRESENT_NEG_EASU   /* negative control: no upscale, the image stays render-sized */
    q[2] = q[3] = 1e9f;
#endif
    pass_begin(h, cmd, fb, ext);
    vkCmdPushConstants(cmd, h->pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(q), q);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
}

void nv2a_vk_hdr_pass_record(const Nv2aVkHdrPass *h, VkCommandBuffer cmd, VkFramebuffer fb,
                             VkExtent2D ext, const Nv2aHdrParams *prm)
{
    pass_begin(h, cmd, fb, ext);
    Nv2aHdrParams q = *prm;
#ifdef NV2A_PRESENT_NEG_HDR   /* negative control: paper white ignored (100 nits) */
    q.paper = 100.0f;
#endif
#ifdef NV2A_PRESENT_NEG_PULP  /* negative control: the look never applied */
    q.pulp = 0.0f;
#endif
    vkCmdPushConstants(cmd, h->pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(q), &q);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
}

void nv2a_vk_hdr_pass_destroy(Nv2aVkHdrPass *h, VkDevice dev)
{
    if (h->pipe) vkDestroyPipeline(dev, h->pipe, NULL);
    if (h->smp)  vkDestroySampler(dev, h->smp, NULL);
    if (h->pool) vkDestroyDescriptorPool(dev, h->pool, NULL);
    if (h->pl)   vkDestroyPipelineLayout(dev, h->pl, NULL);
    if (h->dsl)  vkDestroyDescriptorSetLayout(dev, h->dsl, NULL);
    if (h->rp)   vkDestroyRenderPass(dev, h->rp, NULL);
    memset(h, 0, sizeof(*h));
}

int nv2a_vk_present_hdr_wanted(void)
{
    const char *e = getenv("RECOMP_HDR");
    if (!e || !*e || !strcmp(e, "0")) return 0;
    return strcmp(e, "scrgb") ? 1 : 2;
}

uint32_t nv2a_vk_present_hdr_exts(const char **ie, uint32_t n)
{
    VkExtensionProperties e[256];
    uint32_t ne = 256;
    if (!nv2a_vk_present_hdr_wanted() || vkEnumerateInstanceExtensionProperties(NULL, &ne, e) < 0) return n;
    for (uint32_t i = 0; i < ne; i++)
        if (!strcmp(e[i].extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) {
            ie[n++] = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME;
            break;
        }
    return n;
}

static float env_f(const char *n, float def)
{
    const char *e = getenv(n);
    return e && *e ? (float)strtod(e, NULL) : def;
}

/* Per-swapchain HDR resources: the SDR intermediate, its view, one view +
   framebuffer per swapchain image. Freed by hdr_free (also on every rebuild). */
static void hdr_free(Nv2aVkPresent *p)
{
    VkDevice dev = p->d->dev;
    for (uint32_t i = 0; i < NV2A_PRESENT_MAX_IMAGES; i++) {
        if (p->fbs[i])   vkDestroyFramebuffer(dev, p->fbs[i], NULL);
        if (p->views[i]) vkDestroyImageView(dev, p->views[i], NULL);
        p->fbs[i] = VK_NULL_HANDLE; p->views[i] = VK_NULL_HANDLE;
    }
    if (p->mid_fb)   vkDestroyFramebuffer(dev, p->mid_fb, NULL);
    p->mid_fb = VK_NULL_HANDLE;
    if (p->mid_view) vkDestroyImageView(dev, p->mid_view, NULL);
    if (p->mid)      vkDestroyImage(dev, p->mid, NULL);
    if (p->mid_mem)  vkFreeMemory(dev, p->mid_mem, NULL);
    p->mid_view = VK_NULL_HANDLE; p->mid = VK_NULL_HANDLE; p->mid_mem = VK_NULL_HANDLE;
}

static VkImageView view_of(VkDevice dev, VkImage img, VkFormat fmt)
{
    VkImageViewCreateInfo vi;
    memset(&vi, 0, sizeof(vi));
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = vi.subresourceRange.layerCount = 1;
    VkImageView v = VK_NULL_HANDLE;
    vkCreateImageView(dev, &vi, NULL, &v);
    return v;
}

static VkResult hdr_build(Nv2aVkPresent *p)
{
    Nv2aVkDevice *d = p->d;
    VkResult r;
    hdr_free(p);
    if (p->hp.fmt != p->format) {
        nv2a_vk_hdr_pass_destroy(&p->hp, d->dev);
        if ((r = nv2a_vk_hdr_pass_create(&p->hp, d->dev, p->format)) != VK_SUCCESS) return r;
    }
    VkImageCreateInfo ii;
    memset(&ii, 0, sizeof(ii));
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_B8G8R8A8_UNORM;   /* what SDR presents */
    ii.extent.width = p->extent.width; ii.extent.height = p->extent.height; ii.extent.depth = 1;
    ii.mipLevels = ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;   /* + EASU target */
    if ((r = vkCreateImage(d->dev, &ii, NULL, &p->mid)) != VK_SUCCESS) return r;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(d->dev, p->mid, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, 0 };
    if (!nv2a_vk_memtype(d->phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &ai.memoryTypeIndex))
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if ((r = vkAllocateMemory(d->dev, &ai, NULL, &p->mid_mem)) != VK_SUCCESS) return r;
    vkBindImageMemory(d->dev, p->mid, p->mid_mem, 0);
    if (!(p->mid_view = view_of(d->dev, p->mid, ii.format))) return VK_ERROR_INITIALIZATION_FAILED;
    nv2a_vk_hdr_pass_src(&p->hp, d->dev, p->mid_view);
    for (uint32_t i = 0; i < p->n_images; i++) {
        if (!(p->views[i] = view_of(d->dev, p->images[i], p->format))) return VK_ERROR_INITIALIZATION_FAILED;
        VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, p->hp.rp, 1,
                                       &p->views[i], p->extent.width, p->extent.height, 1 };
        if ((r = vkCreateFramebuffer(d->dev, &fi, NULL, &p->fbs[i])) != VK_SUCCESS) return r;
    }
    /* VK_EXT_hdr_metadata, when the device enabled it (NULL otherwise) */
    PFN_vkSetHdrMetadataEXT md = (PFN_vkSetHdrMetadataEXT)vkGetDeviceProcAddr(d->dev, "vkSetHdrMetadataEXT");
    if (md && p->hdr.mode) {
        VkHdrMetadataEXT m;   /* BT.2020 primaries, D65 */
        memset(&m, 0, sizeof(m));
        m.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT;
        m.displayPrimaryRed.x = 0.708f; m.displayPrimaryRed.y = 0.292f;
        m.displayPrimaryGreen.x = 0.170f; m.displayPrimaryGreen.y = 0.797f;
        m.displayPrimaryBlue.x = 0.131f; m.displayPrimaryBlue.y = 0.046f;
        m.whitePoint.x = 0.3127f; m.whitePoint.y = 0.3290f;
        m.maxLuminance = p->hdr.peak; m.minLuminance = 0.0f;
        m.maxContentLightLevel = p->hdr.peak; m.maxFrameAverageLightLevel = p->hdr.paper;
        md(d->dev, 1, &p->swapchain, &m);
    }
    return VK_SUCCESS;
}

/* EASU into mid (made by hdr_build): its pass once, mid's framebuffer per mid. */
static VkResult easu_build(Nv2aVkPresent *p)
{
    VkResult r;
    if (!p->ep.pipe && (r = nv2a_vk_easu_pass_create(&p->ep, p->d->dev, VK_FORMAT_B8G8R8A8_UNORM)) != VK_SUCCESS)
        return r;
    VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, p->ep.rp, 1,
                                   &p->mid_view, p->extent.width, p->extent.height, 1 };
    return vkCreateFramebuffer(p->d->dev, &fi, NULL, &p->mid_fb);
}

static uint32_t u8f(float v) { return v <= 0.0f ? 0u : v >= 1.0f ? 255u : (uint32_t)(v * 255.0f + 0.5f); }
void nv2a_vk_present_set_look(Nv2aVkPresent *p, float pulp, float grain, int nearest, int flat)
{
    atomic_store(&p->look, u8f(pulp) | u8f(grain) << 8 | (nearest ? NV2A_LOOK_NEAREST : 0u)
                           | (flat ? NV2A_LOOK_FLAT : 0u));
}

static VkPresentModeKHR pick_mode(Nv2aVkPresent *p)
{
    const char *e = getenv("NV2A_PRESENT_MODE");
    VkPresentModeKHR want = VK_PRESENT_MODE_FIFO_KHR;
    if (e && !strcmp(e, "mailbox"))   want = VK_PRESENT_MODE_MAILBOX_KHR;
    if (e && !strcmp(e, "immediate")) want = VK_PRESENT_MODE_IMMEDIATE_KHR;
    uint32_t n = 8;
    VkPresentModeKHR m[8];
    vkGetPhysicalDeviceSurfacePresentModesKHR(p->d->phys, p->surface, &n, m);
    for (uint32_t i = 0; i < n; i++) if (m[i] == want) return want;
    return VK_PRESENT_MODE_FIFO_KHR;   /* always supported */
}

static VkResult build_swapchain(Nv2aVkPresent *p)
{
    Nv2aVkDevice *d = p->d;
    vkDeviceWaitIdle(d->dev);
    overlay_vk_forget_targets();   /* the menu's framebuffers point at the old images */
    VkSurfaceCapabilitiesKHR c;
    VkResult r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(d->phys, p->surface, &c);
    if (r != VK_SUCCESS) return r;
    VkExtent2D ext = c.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
        ext.width = p->want_w; ext.height = p->want_h;
        if (ext.width  < c.minImageExtent.width)  ext.width  = c.minImageExtent.width;
        if (ext.height < c.minImageExtent.height) ext.height = c.minImageExtent.height;
        if (ext.width  > c.maxImageExtent.width)  ext.width  = c.maxImageExtent.width;
        if (ext.height > c.maxImageExtent.height) ext.height = c.maxImageExtent.height;
    }
    if (!ext.width || !ext.height) return VK_SUCCESS;   /* minimised: keep old */

    /* UNORM: the guest frame is already gamma-encoded, an sRGB target would
       re-encode it. */
    uint32_t nf = 32;
    VkSurfaceFormatKHR f[32];
    vkGetPhysicalDeviceSurfaceFormatsKHR(d->phys, p->surface, &nf, f);
    if (!nf) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkSurfaceFormatKHR sf = f[0];
    for (uint32_t i = 0; i < nf; i++)
        if (f[i].format == VK_FORMAT_B8G8R8A8_UNORM || f[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            sf = f[i]; break;
        }
    /* HDR: HDR10 (PQ) or scRGB, the env's preference first; else SDR above */
    Nv2aHdrMode hm = NV2A_HDR_OFF;
    for (uint32_t i = 0; p->hdr_want && i < nf; i++) {
        Nv2aHdrMode m = NV2A_HDR_OFF;
        if (f[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT
                && (f[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32
                    || f[i].format == VK_FORMAT_A2R10G10B10_UNORM_PACK32)) m = NV2A_HDR_PQ;
        if (f[i].colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT
                && f[i].format == VK_FORMAT_R16G16B16A16_SFLOAT) m = NV2A_HDR_SCRGB;
#ifdef NV2A_PRESENT_TEST_HDR_ON_SDR   /* test-only: run the HDR path on lavapipe's 8-bit swapchain */
        if (f[i].format == VK_FORMAT_B8G8R8A8_UNORM) m = NV2A_HDR_PQ;
#endif
        if (m && (!hm || (int)m == p->hdr_want)) { hm = m; sf = f[i]; }
    }
    if (p->hdr_want && !p->swapchain) {   /* once: what the surface/display offers */
        fprintf(stderr, "[VK] HDR requested; surface offers %u formats:", nf);
        for (uint32_t i = 0; i < nf; i++) fprintf(stderr, " %d/%d", f[i].format, f[i].colorSpace);
        fprintf(stderr, hm ? "; %s, paper %.0f nits, peak %.0f, highlights %.2f\n"
                           : "; no HDR10/scRGB colour space, SDR%s\n",
                hm == NV2A_HDR_PQ ? "HDR10 PQ" : hm ? "scRGB" : "",
                p->hdr.paper, p->hdr.peak, p->hdr.strength);
    }
    p->hdr.mode = hm;

    /* NV2A_SWAP_EXTRA (default 1): images past the minimum. FIFO blocks the record thread in present once every
       image is queued; PS5 r44's busiest window had it blocked 7.7 ms a flip, and the guest's text-lock fences wait
       behind that. One more image lets a slow frame queue instead of stalling (one frame more latency). */
    static int extra = -1;
    if (extra < 0) { const char *e = getenv("NV2A_SWAP_EXTRA"); extra = e && *e ? atoi(e) : 1; if (extra < 0) extra = 0; }
    uint32_t count = c.minImageCount + (uint32_t)extra;
    if (c.maxImageCount && count > c.maxImageCount) count = c.maxImageCount;
    fprintf(stderr, "[VK] swapchain: %u images (min %u, max %u)\n", count, c.minImageCount, c.maxImageCount);
    VkSwapchainCreateInfoKHR si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    si.surface = p->surface;
    si.minImageCount = count;
    si.imageFormat = sf.format;
    si.imageColorSpace = sf.colorSpace;
    si.imageExtent = ext;
    si.imageArrayLayers = 1;
    si.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                  | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;   /* the pass: HDR, or pulp turned on live */
    si.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    si.preTransform = (c.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                    ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : c.currentTransform;
    si.compositeAlpha = (c.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                    ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                    : (VkCompositeAlphaFlagBitsKHR)(c.supportedCompositeAlpha & -c.supportedCompositeAlpha);
    si.presentMode = p->mode = pick_mode(p);
    si.clipped = VK_TRUE;
    si.oldSwapchain = p->swapchain;
    VkSwapchainKHR sc;
    r = vkCreateSwapchainKHR(d->dev, &si, NULL, &sc);
    if (r != VK_SUCCESS) return r;
    hdr_free(p);   /* views of the old images go first */
    if (p->swapchain) vkDestroySwapchainKHR(d->dev, p->swapchain, NULL);
    p->swapchain = sc;
    p->format = sf.format;
    p->extent = ext;
    p->n_images = NV2A_PRESENT_MAX_IMAGES;
    r = vkGetSwapchainImagesKHR(d->dev, sc, &p->n_images, p->images);
    if (r < 0) return r;

    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, NULL, 0 };
    for (uint32_t i = 0; i < p->n_images; i++)
        if (!p->done[i] && (r = vkCreateSemaphore(d->dev, &sci, NULL, &p->done[i])) != VK_SUCCESS)
            return r;
    if (hm && (r = hdr_build(p)) != VK_SUCCESS) {
        fprintf(stderr, "[VK] HDR pass setup failed (VkResult %d)\n", r);
        return r;
    }
    return VK_SUCCESS;
}

static VkResult create(Nv2aVkPresent *p, Nv2aVkDevice *d, VkSurfaceKHR surface,
                       uint32_t w, uint32_t h, int own)
{
    memset(p, 0, sizeof(*p));
    p->d = d; p->surface = surface; p->own_surface = own;
    p->want_w = w; p->want_h = h;
    const char *e = getenv("NV2A_PRESENT_FIT");
    p->fit = e && !strcmp(e, "aspect") ? NV2A_FIT_ASPECT : NV2A_FIT_FILL;
    p->hdr_want = nv2a_vk_present_hdr_wanted();
    p->hdr.paper = env_f("RECOMP_HDR_PAPER_WHITE", 203.0f);
    p->hdr.peak = env_f("RECOMP_HDR_PEAK", 1000.0f);
    p->hdr.strength = env_f("RECOMP_HDR_HIGHLIGHTS", 1.0f);
    if (p->hdr.peak < p->hdr.paper) p->hdr.peak = p->hdr.paper;   /* keeps the curve monotonic */
    nv2a_vk_present_set_look(p, env_f("RECOMP_PULP", 0.0f), env_f("RECOMP_PULP_GRAIN", 0.5f), 0, 0);
    e = getenv("RECOMP_UPSCALE");
    p->upscale = !(e && !strcmp(e, "bilinear"));   /* fsr unless asked: only runs when the image is upscaled */
    p->sharp = exp2f(-env_f("RECOMP_FSR_SHARP", 0.2f));

    VkBool32 ok = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(d->phys, d->gfx_family, surface, &ok);
    if (!ok) return VK_ERROR_SURFACE_LOST_KHR;   /* ponytail: no separate present queue */

    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, NULL, 0 };
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT };
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL,
                                        d->cmd_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    VkResult r;
    if ((r = vkCreateSemaphore(d->dev, &sci, NULL, &p->acquired)) != VK_SUCCESS) return r;
    if ((r = vkCreateFence(d->dev, &fci, NULL, &p->fence)) != VK_SUCCESS) return r;
    if ((r = vkAllocateCommandBuffers(d->dev, &cai, &p->cmd)) != VK_SUCCESS) return r;
    return build_swapchain(p);
}

VkResult nv2a_vk_present_create(Nv2aVkPresent *p, Nv2aVkDevice *d,
                                VkSurfaceKHR surface, uint32_t w, uint32_t h)
{
    return create(p, d, surface, w, h, 0);
}

VkResult nv2a_vk_present_create_display(Nv2aVkPresent *p, Nv2aVkDevice *d,
                                        uint32_t w, uint32_t h)
{
    /* UNVERIFIED on hardware: lavapipe has no DRM display. PS5 run pending. */
    uint32_t nd = 4;
    VkDisplayPropertiesKHR dp[4];
    if (vkGetPhysicalDeviceDisplayPropertiesKHR(d->phys, &nd, dp) < 0 || !nd)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkDisplayKHR disp = dp[0].display;   /* ponytail: first display (the TV) */

    uint32_t nm = 64;
    VkDisplayModePropertiesKHR mp[64];
    if (vkGetDisplayModePropertiesKHR(d->phys, disp, &nm, mp) < 0 || !nm)
        return VK_ERROR_INITIALIZATION_FAILED;
    int best = -1, best_exact = 0;
    uint64_t best_area = 0;
    uint32_t best_hz = 0;
    for (uint32_t i = 0; i < nm; i++) {
        VkExtent2D v = mp[i].parameters.visibleRegion;
        uint32_t hz = mp[i].parameters.refreshRate;   /* mHz: 119880 = 119.88 */
        int exact = v.width == w && v.height == h;
        uint64_t area = (uint64_t)v.width * v.height;
        if (best < 0 || exact > best_exact ||
            (exact == best_exact && (exact ? hz > best_hz
                                           : (area > best_area || (area == best_area && hz > best_hz))))) {
            best = i; best_exact = exact; best_area = area; best_hz = hz;
        }
    }

    fprintf(stderr, "[VK] display mode %ux%u @ %u.%03u Hz (of %u modes)\n",
            mp[best].parameters.visibleRegion.width, mp[best].parameters.visibleRegion.height,
            best_hz / 1000, best_hz % 1000, nm);

    uint32_t np = 8;
    VkDisplayPlanePropertiesKHR pp[8];
    if (vkGetPhysicalDeviceDisplayPlanePropertiesKHR(d->phys, &np, pp) < 0) return VK_ERROR_INITIALIZATION_FAILED;
    int plane = -1;
    for (uint32_t i = 0; i < np && plane < 0; i++) {
        uint32_t ns = 4;
        VkDisplayKHR sup[4];
        if (vkGetDisplayPlaneSupportedDisplaysKHR(d->phys, i, &ns, sup) < 0) continue;
        for (uint32_t k = 0; k < ns; k++) if (sup[k] == disp) { plane = (int)i; break; }
    }
    if (plane < 0) return VK_ERROR_INITIALIZATION_FAILED;

    VkDisplaySurfaceCreateInfoKHR ci;
    memset(&ci, 0, sizeof(ci));
    ci.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR;
    ci.displayMode = mp[best].displayMode;
    ci.planeIndex = (uint32_t)plane;
    ci.planeStackIndex = pp[plane].currentStackIndex;
    ci.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    ci.globalAlpha = 1.0f;
    ci.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    ci.imageExtent = mp[best].parameters.visibleRegion;
    VkSurfaceKHR s;
    VkResult r = vkCreateDisplayPlaneSurfaceKHR(d->instance, &ci, NULL, &s);
    if (r != VK_SUCCESS) return r;
    return create(p, d, s, ci.imageExtent.width, ci.imageExtent.height, 1);
}

static void barrier(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to,
                    VkAccessFlags src_a, VkAccessFlags dst_a)
{
    VkImageMemoryBarrier b;
    memset(&b, 0, sizeof(b));
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = src_a; b.dstAccessMask = dst_a;
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
    /* ponytail: ALL_COMMANDS both sides; narrow stages if a profile shows it */
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, NULL, 0, NULL, 1, &b);
}

void (*nv2a_vk_present_prof)(VkCommandBuffer, int);   /* GPU timestamps (nv2a_backend_vk.c NV2A_VK_GPUPROF) */
VkResult nv2a_vk_present_frame(Nv2aVkPresent *p, VkImage src, uint32_t sw,
                               uint32_t sh, VkBuffer readback)
{
    Nv2aVkDevice *d = p->d;
    if (p->frame_cb) p->frame_cb();
    vkWaitForFences(d->dev, 1, &p->fence, VK_TRUE, UINT64_MAX);   /* one frame in flight */
    uint32_t idx;
    VkResult r = vkAcquireNextImageKHR(d->dev, p->swapchain, UINT64_MAX, p->acquired,
                                       VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) return build_swapchain(p);   /* drop this frame */
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return r;
    int suboptimal = r == VK_SUBOPTIMAL_KHR;
    uint32_t lk = atomic_load(&p->look);
    Nv2aHdrParams prm = p->hdr;
    prm.pulp = NV2A_LOOK_PULP(lk); prm.grain = NV2A_LOOK_GRAIN(lk); prm.frame = p->frame_no++;
    if (lk & NV2A_LOOK_FLAT) prm.strength = 0.0f;
    VkOffset3D fo[2];
    nv2a_vk_present_fit(sw, sh, p->extent.width, p->extent.height, p->fit, fo);
    /* FSR 1 when the fitted image is bigger than the render size: EASU into mid,
       RCAS in the present pass; the classic nearest look keeps the blit */
    int fsr = p->upscale && !(lk & NV2A_LOOK_NEAREST)
           && ((uint32_t)(fo[1].x - fo[0].x) > sw || (uint32_t)(fo[1].y - fo[0].y) > sh);
    prm.sharp = fsr ? p->sharp : 0.0f;
    /* the pass for HDR, the pulp look or FSR; else the plain blit (SDR as it always was) */
    int hdr = p->hdr.mode != NV2A_HDR_OFF || prm.pulp > 0.0f || fsr;
    if (hdr && !p->mid && (r = hdr_build(p)) != VK_SUCCESS) {   /* pulp turned on: made once */
        fprintf(stderr, "[VK] present pass setup failed (VkResult %d)\n", r);
        hdr_free(p);
        if (p->hdr.mode == NV2A_HDR_OFF) { atomic_store(&p->look, lk & ~255u); prm.pulp = 0.0f; hdr = 0; }
        else return r;
        p->upscale = fsr = 0; prm.sharp = 0.0f;
    }
    if (p->src_view) { vkDestroyImageView(d->dev, p->src_view, NULL); p->src_view = VK_NULL_HANDLE; }   /* last frame's: its fence is done */
    if (fsr && !p->mid_fb && (r = easu_build(p)) != VK_SUCCESS) {
        fprintf(stderr, "[VK] FSR setup failed (VkResult %d): bilinear upscale\n", r);
        p->upscale = fsr = 0; prm.sharp = 0.0f;
        hdr = p->hdr.mode != NV2A_HDR_OFF || prm.pulp > 0.0f;
    }
    if (fsr && !(p->src_view = view_of(d->dev, src, VK_FORMAT_B8G8R8A8_UNORM))) {   /* backend targets: B8G8R8A8_UNORM, sampled */
        fsr = 0; prm.sharp = 0.0f;
        hdr = p->hdr.mode != NV2A_HDR_OFF || prm.pulp > 0.0f;
    }
    if (fsr) {
        static uint32_t lw, lh;
        nv2a_vk_hdr_pass_src(&p->ep, d->dev, p->src_view);
        if (lw != sw || lh != sh) {
            lw = sw; lh = sh;
            fprintf(stderr, "[VK] upscale fsr %ux%u -> %dx%d (RCAS %.2f)\n", sw, sh,
                    fo[1].x - fo[0].x, fo[1].y - fo[0].y, (double)p->sharp);
        }
    }
    VkImage dst = hdr ? p->mid : p->images[idx];   /* the pass: the SDR frame goes to mid first */
    VkCommandBuffer cmd = p->cmd;

    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    vkResetCommandBuffer(cmd, 0);
    vkBeginCommandBuffer(cmd, &bi);
    if (nv2a_vk_present_prof) nv2a_vk_present_prof(cmd, 0);
    VkImageLayout cur = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    VkAccessFlags wrote = VK_ACCESS_TRANSFER_WRITE_BIT;
    if (fsr) {   /* EASU: the render-sized frame -> mid at the swapchain size, bars black */
        float rect[4] = { (float)fo[0].x, (float)fo[0].y, (float)(fo[1].x - fo[0].x), (float)(fo[1].y - fo[0].y) };
        barrier(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        nv2a_vk_easu_pass_record(&p->ep, cmd, p->mid_fb, p->extent, rect);
        barrier(cmd, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        cur = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        wrote = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    } else {
    barrier(cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT);
    /* ponytail: clear even in FILL (blit covers it all); one transfer op, skip if profiled */
    VkClearColorValue black;
    memset(&black, 0, sizeof(black));
    black.float32[3] = 1.0f;
    VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
    barrier(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

    VkImageBlit bl;
    memset(&bl, 0, sizeof(bl));
    bl.srcSubresource.aspectMask = bl.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bl.srcSubresource.layerCount = bl.dstSubresource.layerCount = 1;
    bl.srcOffsets[1].x = (int32_t)sw; bl.srcOffsets[1].y = (int32_t)sh; bl.srcOffsets[1].z = 1;
    bl.dstOffsets[0] = fo[0]; bl.dstOffsets[1] = fo[1];
    vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &bl, lk & NV2A_LOOK_NEAREST ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    }

    if (hdr) {
        barrier(cmd, dst, cur, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                wrote, VK_ACCESS_SHADER_READ_BIT);
        nv2a_vk_hdr_pass_record(&p->hp, cmd, p->fbs[idx], p->extent, &prm);
        dst = p->images[idx];
        cur = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        wrote = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    }
    overlay_draw_ex(cmd, dst, p->extent.width, p->extent.height, cur);   /* the settings menu; nothing while closed */
    if (readback) {
        barrier(cmd, dst, cur, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                wrote, VK_ACCESS_TRANSFER_READ_BIT);
        cur = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        VkBufferImageCopy c;
        memset(&c, 0, sizeof(c));
        c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        c.imageSubresource.layerCount = 1;
        c.imageExtent.width = p->extent.width; c.imageExtent.height = p->extent.height;
        c.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(cmd, dst, cur, readback, 1, &c);
    }
    barrier(cmd, dst, cur, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, wrote, 0);
    if (nv2a_vk_present_prof) nv2a_vk_present_prof(cmd, 1);
    vkEndCommandBuffer(cmd);

    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT
                            | (hdr ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : 0);
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1; si.pWaitSemaphores = &p->acquired; si.pWaitDstStageMask = &ws;
    si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1; si.pSignalSemaphores = &p->done[idx];
    vkResetFences(d->dev, 1, &p->fence);
    if ((r = vkQueueSubmit(d->gfx_queue, 1, &si, p->fence)) != VK_SUCCESS) return r;

    VkPresentInfoKHR pi;
    memset(&pi, 0, sizeof(pi));
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &p->done[idx];
    pi.swapchainCount = 1; pi.pSwapchains = &p->swapchain; pi.pImageIndices = &idx;
    r = vkQueuePresentKHR(d->gfx_queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR || suboptimal)
        return build_swapchain(p);
    return r;
}

VkResult nv2a_vk_present_resize(Nv2aVkPresent *p, uint32_t w, uint32_t h)
{
    p->want_w = w; p->want_h = h;
    return build_swapchain(p);
}

void nv2a_vk_present_destroy(Nv2aVkPresent *p)
{
    Nv2aVkDevice *d = p->d;
    if (!d || !d->dev) return;
    vkDeviceWaitIdle(d->dev);
    hdr_free(p);
    nv2a_vk_hdr_pass_destroy(&p->hp, d->dev);
    nv2a_vk_hdr_pass_destroy(&p->ep, d->dev);
    if (p->src_view) vkDestroyImageView(d->dev, p->src_view, NULL);
    for (uint32_t i = 0; i < NV2A_PRESENT_MAX_IMAGES; i++)
        if (p->done[i]) vkDestroySemaphore(d->dev, p->done[i], NULL);
    if (p->acquired)  vkDestroySemaphore(d->dev, p->acquired, NULL);
    if (p->fence)     vkDestroyFence(d->dev, p->fence, NULL);
    if (p->cmd)       vkFreeCommandBuffers(d->dev, d->cmd_pool, 1, &p->cmd);
    if (p->swapchain) vkDestroySwapchainKHR(d->dev, p->swapchain, NULL);
    if (p->own_surface && p->surface) vkDestroySurfaceKHR(d->instance, p->surface, NULL);
    memset(p, 0, sizeof(*p));
}
