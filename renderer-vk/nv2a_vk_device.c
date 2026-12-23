#define NV2A_VK_MEM_IMPL   /* this file calls the driver's vkAllocateMemory itself */
#include "nv2a_vk_device.h"
#include <string.h>

/* pick a physical device with a graphics queue; prefer a discrete GPU. */
static int pick_physical(VkInstance inst, VkPhysicalDevice *out, uint32_t *fam)
{
    uint32_t n = 0;
    if (vkEnumeratePhysicalDevices(inst, &n, NULL) != VK_SUCCESS || n == 0)
        return 0;
    if (n > 16) n = 16;
    VkPhysicalDevice devs[16];
    if (vkEnumeratePhysicalDevices(inst, &n, devs) != VK_SUCCESS)
        return 0;

    VkPhysicalDevice best = VK_NULL_HANDLE;
    uint32_t best_fam = 0;
    int best_discrete = -1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qn, NULL);
        if (qn == 0) continue;
        if (qn > 32) qn = 32;
        VkQueueFamilyProperties qf[32];
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qn, qf);
        for (uint32_t q = 0; q < qn; q++) {
            if (!(qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            VkPhysicalDeviceProperties props;
            vkGetPhysicalDeviceProperties(devs[i], &props);
            int discrete = (props.deviceType ==
                            VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? 1 : 0;
            if (discrete > best_discrete) {
                best_discrete = discrete; best = devs[i]; best_fam = q;
            }
            break;
        }
    }
    if (best == VK_NULL_HANDLE) return 0;
    *out = best; *fam = best_fam;
    return 1;
}

int nv2a_vk_memtype(VkPhysicalDevice phys, uint32_t type_bits,
                        VkMemoryPropertyFlags want, uint32_t *out)
{
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) &&
            (mp.memoryTypes[i].propertyFlags & want) == want) {
            *out = i; return 1;
        }
    }
    return 0;
}

/* MoltenVK (macOS) is a "portability" driver: a current loader hides it unless
   the instance asks for VK_KHR_portability_enumeration, and a device that
   advertises VK_KHR_portability_subset must enable it. Elsewhere neither exists
   and nothing is added. */
static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

#define NV2A_MAX_EXTS 16
static uint32_t with_ext(const char *out[NV2A_MAX_EXTS], const char *const *in, uint32_t n,
                         const char *extra)
{
    uint32_t k = 0;
    for (uint32_t i = 0; i < n && k < NV2A_MAX_EXTS - 1; i++) out[k++] = in[i];
    if (extra) out[k++] = extra;
    return k;
}

VkResult nv2a_vk_device_create(Nv2aVkDevice *d)
{
    return nv2a_vk_device_create_ex(d, NULL, 0, NULL, 0);
}

VkResult nv2a_vk_device_create_ex(Nv2aVkDevice *d, const char *const *inst_exts,
                                  uint32_t n_inst, const char *const *dev_exts,
                                  uint32_t n_dev)
{
    memset(d, 0, sizeof(*d));

    VkApplicationInfo app;
    memset(&app, 0, sizeof(app));
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "crimsonskies-nv2a";
    app.apiVersion = VK_API_VERSION_1_1;

    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    const char *iext[NV2A_MAX_EXTS];
    VkExtensionProperties ie[256];
    uint32_t nie = 256;
    if (vkEnumerateInstanceExtensionProperties(NULL, &nie, ie) < 0) nie = 0;
    int port = has_ext(ie, nie, "VK_KHR_portability_enumeration");
    ici.enabledExtensionCount = with_ext(iext, inst_exts, n_inst,
                                         port ? "VK_KHR_portability_enumeration" : NULL);
    ici.ppEnabledExtensionNames = iext;
    if (port) ici.flags |= 0x00000001; /* VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR */

    VkResult r = vkCreateInstance(&ici, NULL, &d->instance);
    if (r != VK_SUCCESS) return r;

    if (!pick_physical(d->instance, &d->phys, &d->gfx_family))
        return VK_ERROR_INITIALIZATION_FAILED;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci;
    memset(&qci, 0, sizeof(qci));
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = d->gfx_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    const char *dext[NV2A_MAX_EXTS];
    VkExtensionProperties de[512];
    uint32_t nde = 512;
    if (vkEnumerateDeviceExtensionProperties(d->phys, NULL, &nde, de) < 0) nde = 0;
    dci.enabledExtensionCount = with_ext(dext, dev_exts, n_dev,
        has_ext(de, nde, "VK_KHR_portability_subset") ? "VK_KHR_portability_subset" : NULL);
    dci.ppEnabledExtensionNames = dext;

    /* nv2a_backend_vk.c's GPU vertex programs clip with clip distances and
       clamp depth, as the CPU path does; without them they stay on the CPU. */
    VkPhysicalDeviceFeatures have, want;
    memset(&want, 0, sizeof(want));
    vkGetPhysicalDeviceFeatures(d->phys, &have);
    want.shaderClipDistance = have.shaderClipDistance;
    want.depthClamp = have.depthClamp;
    dci.pEnabledFeatures = &want;

    r = vkCreateDevice(d->phys, &dci, NULL, &d->dev);
    if (r != VK_SUCCESS) return r;
    vkGetDeviceQueue(d->dev, d->gfx_family, 0, &d->gfx_queue);

    VkCommandPoolCreateInfo pci;
    memset(&pci, 0, sizeof(pci));
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = d->gfx_family;
    r = vkCreateCommandPool(d->dev, &pci, NULL, &d->cmd_pool);
    if (r != VK_SUCCESS) return r;

    d->ready = 0; /* target not yet created */
    return VK_SUCCESS;
}

VkResult nv2a_vk_target_create(Nv2aVkDevice *d, uint32_t w, uint32_t h,
                               VkFormat fmt)
{
    d->width = w; d->height = h; d->color_format = fmt;

    VkImageCreateInfo ii;
    memset(&ii, 0, sizeof(ii));
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent.width = w; ii.extent.height = h; ii.extent.depth = 1;
    ii.mipLevels = 1; ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
               VK_IMAGE_USAGE_TRANSFER_SRC_BIT |  /* copied out at present */
               VK_IMAGE_USAGE_TRANSFER_DST_BIT;   /* loaded from the guest surface */
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = vkCreateImage(d->dev, &ii, NULL, &d->color_img);
    if (r != VK_SUCCESS) return r;

    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(d->dev, d->color_img, &mr);
    uint32_t mt;
    if (!nv2a_vk_memtype(d->phys, mr.memoryTypeBits,
                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &mt))
        return VK_ERROR_INITIALIZATION_FAILED;
    VkMemoryAllocateInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mt;
    r = nv2a_vk_alloc_mem(d->dev, &ai, &d->color_mem);
    if (r != VK_SUCCESS) return r;
    r = vkBindImageMemory(d->dev, d->color_img, d->color_mem, 0);
    if (r != VK_SUCCESS) return r;

    VkImageViewCreateInfo vi;
    memset(&vi, 0, sizeof(vi));
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = d->color_img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    r = vkCreateImageView(d->dev, &vi, NULL, &d->color_view);
    if (r != VK_SUCCESS) return r;

    VkAttachmentDescription at;
    memset(&at, 0, sizeof(at));
    at.format = fmt;
    at.samples = VK_SAMPLE_COUNT_1_BIT;
    at.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    at.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkAttachmentReference ar;
    memset(&ar, 0, sizeof(ar));
    ar.attachment = 0;
    ar.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkSubpassDescription sp;
    memset(&sp, 0, sizeof(sp));
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1;
    sp.pColorAttachments = &ar;
    VkRenderPassCreateInfo rp;
    memset(&rp, 0, sizeof(rp));
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp.attachmentCount = 1; rp.pAttachments = &at;
    rp.subpassCount = 1; rp.pSubpasses = &sp;
    /* The frame is copied out by a transfer after the pass, and the next frame
       clears the image the last copy read. The implicit dependencies make
       neither safe, so state both (strict drivers like RADV need them). */
    VkSubpassDependency dep[2];
    memset(dep, 0, sizeof(dep));
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;            /* prior copy-out -> clear */
    dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].srcSubpass = 0;                              /* draws -> copy-out */
    dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    rp.dependencyCount = 2; rp.pDependencies = dep;
    r = vkCreateRenderPass(d->dev, &rp, NULL, &d->render_pass);
    if (r != VK_SUCCESS) return r;
    /* Same pass, keeping the contents: compatible with the same framebuffer
       (passes differing only in load op and layouts are compatible). */
    at.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    at.initialLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    r = vkCreateRenderPass(d->dev, &rp, NULL, &d->render_pass_load);
    if (r != VK_SUCCESS) return r;

    VkFramebufferCreateInfo fi;
    memset(&fi, 0, sizeof(fi));
    fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fi.renderPass = d->render_pass;
    fi.attachmentCount = 1; fi.pAttachments = &d->color_view;
    fi.width = w; fi.height = h; fi.layers = 1;
    r = vkCreateFramebuffer(d->dev, &fi, NULL, &d->framebuffer);
    if (r != VK_SUCCESS) return r;

    d->ready = 1;
    return VK_SUCCESS;
}

void nv2a_vk_begin_pass(Nv2aVkDevice *d, VkCommandBuffer cmd, uint32_t argb)
{
    VkClearValue cv;
    memset(&cv, 0, sizeof(cv));
    cv.color.float32[0] = ((argb >> 16) & 0xFF) / 255.0f; /* R */
    cv.color.float32[1] = ((argb >>  8) & 0xFF) / 255.0f; /* G */
    cv.color.float32[2] = ((argb >>  0) & 0xFF) / 255.0f; /* B */
    cv.color.float32[3] = ((argb >> 24) & 0xFF) / 255.0f; /* A */

    VkRenderPassBeginInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    bi.renderPass = d->render_pass;
    bi.framebuffer = d->framebuffer;
    bi.renderArea.extent.width = d->width;
    bi.renderArea.extent.height = d->height;
    bi.clearValueCount = 1; bi.pClearValues = &cv;
    vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
}

void nv2a_vk_end_pass(VkCommandBuffer cmd) { vkCmdEndRenderPass(cmd); }

void nv2a_vk_begin_pass_keep(Nv2aVkDevice *d, VkCommandBuffer cmd)
{
    VkRenderPassBeginInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    bi.renderPass = d->render_pass_load;
    bi.framebuffer = d->framebuffer;
    bi.renderArea.extent.width = d->width;
    bi.renderArea.extent.height = d->height;
    vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
}

void nv2a_vk_cmd_clear(VkCommandBuffer cmd, uint32_t argb,
                       uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    VkClearAttachment ca;
    memset(&ca, 0, sizeof(ca));
    ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ca.colorAttachment = 0;
    ca.clearValue.color.float32[0] = ((argb >> 16) & 0xFF) / 255.0f;
    ca.clearValue.color.float32[1] = ((argb >>  8) & 0xFF) / 255.0f;
    ca.clearValue.color.float32[2] = ((argb >>  0) & 0xFF) / 255.0f;
    ca.clearValue.color.float32[3] = ((argb >> 24) & 0xFF) / 255.0f;
    VkClearRect cr;
    memset(&cr, 0, sizeof(cr));
    cr.rect.offset.x = (int32_t)x; cr.rect.offset.y = (int32_t)y;
    cr.rect.extent.width = w; cr.rect.extent.height = h;
    cr.layerCount = 1;
    vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);
}

void nv2a_vk_record_clear(Nv2aVkDevice *d, VkCommandBuffer cmd, uint32_t argb)
{
    nv2a_vk_begin_pass(d, cmd, argb);
    nv2a_vk_end_pass(cmd);
}

VkResult nv2a_vk_buffer_create(Nv2aVkDevice *d, VkDeviceSize size,
                               VkBufferUsageFlags usage, int host_visible,
                               VkBuffer *buf, VkDeviceMemory *mem)
{
    VkBufferCreateInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult r = vkCreateBuffer(d->dev, &bi, NULL, buf);
    if (r != VK_SUCCESS) return r;

    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(d->dev, *buf, &mr);
    VkMemoryPropertyFlags want = host_visible
        ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
        : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    uint32_t mt;
    if (!nv2a_vk_memtype(d->phys, mr.memoryTypeBits, want, &mt))
        return VK_ERROR_INITIALIZATION_FAILED;
    VkMemoryAllocateInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mt;
    r = nv2a_vk_alloc_mem(d->dev, &ai, mem);
    if (r != VK_SUCCESS) return r;
    return vkBindBufferMemory(d->dev, *buf, *mem, 0);
}

VkShaderModule nv2a_vk_shader(Nv2aVkDevice *d, const uint32_t *code, size_t bytes)
{
    VkShaderModuleCreateInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    si.codeSize = bytes;
    si.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(d->dev, &si, NULL, &m) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return m;
}

void nv2a_vk_target_destroy(Nv2aVkDevice *d)
{
    if (!d->dev) return;
    if (d->framebuffer) vkDestroyFramebuffer(d->dev, d->framebuffer, NULL);
    if (d->render_pass) vkDestroyRenderPass(d->dev, d->render_pass, NULL);
    if (d->render_pass_load) vkDestroyRenderPass(d->dev, d->render_pass_load, NULL);
    if (d->color_view)  vkDestroyImageView(d->dev, d->color_view, NULL);
    if (d->color_img)   vkDestroyImage(d->dev, d->color_img, NULL);
    if (d->color_mem)   nv2a_vk_free_mem(d->dev, d->color_mem);
    d->framebuffer = VK_NULL_HANDLE; d->render_pass = VK_NULL_HANDLE;
    d->render_pass_load = VK_NULL_HANDLE; d->color_view = VK_NULL_HANDLE;
    d->color_img = VK_NULL_HANDLE; d->color_mem = VK_NULL_HANDLE;
    d->width = d->height = 0; d->ready = 0;
}

void nv2a_vk_device_destroy(Nv2aVkDevice *d)
{
    if (!d->dev) { if (d->instance) vkDestroyInstance(d->instance, NULL); return; }
    nv2a_vk_target_destroy(d);
    if (d->cmd_pool)    vkDestroyCommandPool(d->dev, d->cmd_pool, NULL);
    vkDestroyDevice(d->dev, NULL);
    if (d->instance)    vkDestroyInstance(d->instance, NULL);
    memset(d, 0, sizeof(*d));
}

/* ---- allocation accounting (wb-20261207) ----------------------------------
   PS5 has no vkGetDeviceMemory totals a title can read; this is what the renderer
   itself holds. A failed allocation is counted and logged (first 8, then every
   256th): on the console an exhausted heap is otherwise silent (the texture draws
   white, or the process ends with no line). */
#include <stdio.h>
#include <pthread.h>
#define MEMT_CAP 8192
static struct { VkDeviceMemory m; VkDeviceSize sz; } s_memt[MEMT_CAP];
static uint32_t s_memn; static uint64_t s_memb, s_mempeak, s_memfail;
static pthread_mutex_t s_memmu = PTHREAD_MUTEX_INITIALIZER;
VkResult nv2a_vk_alloc_mem(VkDevice dev, const VkMemoryAllocateInfo *ai, VkDeviceMemory *mem)
{
    VkResult r = vkAllocateMemory(dev, ai, NULL, mem);
    int i;
    pthread_mutex_lock(&s_memmu);
    if (r != VK_SUCCESS) {
        if (++s_memfail <= 8 || s_memfail % 256 == 0)
            fprintf(stderr, "[VKBE] vkAllocateMemory %llu KB type %u failed (%d) #%llu; live %u allocs %llu MB\n",
                    (unsigned long long)(ai->allocationSize >> 10), ai->memoryTypeIndex, (int)r,
                    (unsigned long long)s_memfail, s_memn, (unsigned long long)(s_memb >> 20));
    } else {
        for (i = 0; i < MEMT_CAP && s_memt[i].m; i++) ;
        if (i < MEMT_CAP) { s_memt[i].m = *mem; s_memt[i].sz = ai->allocationSize; }
        s_memn++; s_memb += ai->allocationSize;
        if (s_memb > s_mempeak) s_mempeak = s_memb;
    }
    pthread_mutex_unlock(&s_memmu);
    return r;
}
void nv2a_vk_free_mem(VkDevice dev, VkDeviceMemory mem)
{
    int i;
    if (!mem) return;
    pthread_mutex_lock(&s_memmu);
    for (i = 0; i < MEMT_CAP; i++)
        if (s_memt[i].m == mem) { s_memb -= s_memt[i].sz; s_memt[i].m = VK_NULL_HANDLE; s_memt[i].sz = 0; break; }
    if (s_memn) s_memn--;
    pthread_mutex_unlock(&s_memmu);
    vkFreeMemory(dev, mem, NULL);
}
void nv2a_vk_mem_stats(uint64_t *live_bytes, uint32_t *live_n, uint64_t *fails, uint64_t *peak_bytes)
{
    pthread_mutex_lock(&s_memmu);
    if (live_bytes) *live_bytes = s_memb;
    if (live_n) *live_n = s_memn;
    if (fails) *fails = s_memfail;
    if (peak_bytes) *peak_bytes = s_mempeak;
    pthread_mutex_unlock(&s_memmu);
}
