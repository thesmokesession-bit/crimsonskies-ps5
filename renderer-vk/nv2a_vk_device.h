/*
 * nv2a_vk_device.h - Vulkan device + offscreen render target for the NV2A
 * backend. Headless by design: the NV2A executor renders into an offscreen
 * color target sized independently of the guest surface (the 4K lever), and
 * the present seam blits that target out (SDL on desktop, VK_KHR_display on PS5).
 *
 * Run and tested on Mesa lavapipe (a conformant CPU Vulkan driver) in the
 * cloud workspace, so correctness is verified without a GPU. Performance and
 * the real drivers (RADV on PS5, MoltenVK on macOS, desktop Vulkan on Windows)
 * are run gates on that hardware.
 */
#ifndef NV2A_VK_DEVICE_H
#define NV2A_VK_DEVICE_H
#include <vulkan/vulkan.h>
#include <stdint.h>

typedef struct {
    VkInstance        instance;
    VkPhysicalDevice  phys;
    VkDevice          dev;
    uint32_t          gfx_family;
    VkQueue           gfx_queue;
    VkCommandPool     cmd_pool;

    /* offscreen color target, sized scale*guest_w x scale*guest_h */
    uint32_t          width, height;
    VkFormat          color_format;
    VkImage           color_img;
    VkDeviceMemory    color_mem;
    VkImageView       color_view;
    VkRenderPass      render_pass;       /* clears on begin */
    VkRenderPass      render_pass_load;  /* keeps the target's contents */
    VkFramebuffer     framebuffer;

    int               ready;   /* device + target created */
} Nv2aVkDevice;

/* Bring up instance+device+graphics queue+command pool. Returns VK_SUCCESS or
   the first failing VkResult. Headless: no extensions. */
VkResult nv2a_vk_device_create(Nv2aVkDevice *d);

/* Same, enabling the given instance and device extensions. Presenting needs
   VK_KHR_surface + the platform's surface ext (SDL_Vulkan_GetInstanceExtensions,
   VK_KHR_display on PS5, VK_EXT_headless_surface in tests) and VK_KHR_swapchain. */
VkResult nv2a_vk_device_create_ex(Nv2aVkDevice *d, const char *const *inst_exts,
                                  uint32_t n_inst, const char *const *dev_exts,
                                  uint32_t n_dev);

/* (Re)create the offscreen color target + render pass + framebuffer at w x h.
   Call when the guest surface size or the scale changes. */
VkResult nv2a_vk_target_create(Nv2aVkDevice *d, uint32_t w, uint32_t h,
                               VkFormat fmt);

/* Begin the target's render pass, clearing to argb (0xAARRGGBB); draws go
   between begin and end. The caller owns command-buffer begin/submit. */
void nv2a_vk_begin_pass(Nv2aVkDevice *d, VkCommandBuffer cmd, uint32_t argb);
void nv2a_vk_end_pass(VkCommandBuffer cmd);

/* Begin the pass keeping what the target already holds (the CPU path draws into
   guest memory that persists, so the GPU target must too). Valid once the
   target has been through one pass (it is then in TRANSFER_SRC_OPTIMAL). */
void nv2a_vk_begin_pass_keep(Nv2aVkDevice *d, VkCommandBuffer cmd);

/* Inside a pass: clear the rect (target pixels) to argb (0xAARRGGBB). */
void nv2a_vk_cmd_clear(VkCommandBuffer cmd, uint32_t argb,
                       uint32_t x, uint32_t y, uint32_t w, uint32_t h);

/* Record a clear of the color target to argb (begin + end with no draws). */
void nv2a_vk_record_clear(Nv2aVkDevice *d, VkCommandBuffer cmd, uint32_t argb);

/* A buffer with bound memory; host_visible picks HOST_VISIBLE|HOST_COHERENT
   (mappable), otherwise DEVICE_LOCAL. */
VkResult nv2a_vk_buffer_create(Nv2aVkDevice *d, VkDeviceSize size,
                               VkBufferUsageFlags usage, int host_visible,
                               VkBuffer *buf, VkDeviceMemory *mem);

/* Index of a memory type in type_bits with all of `want`; 0 if none. */
int nv2a_vk_memtype(VkPhysicalDevice phys, uint32_t type_bits,
                    VkMemoryPropertyFlags want, uint32_t *out);

/* A shader module from embedded SPIR-V (bytes = sizeof the array). */
VkShaderModule nv2a_vk_shader(Nv2aVkDevice *d, const uint32_t *code, size_t bytes);

/* Destroy only the target (image, view, render passes, framebuffer) so it can
   be re-created at a new size. Wait idle first. */
void nv2a_vk_target_destroy(Nv2aVkDevice *d);

/* Tear down (reverse order). Safe on a partially-created device. */
void nv2a_vk_device_destroy(Nv2aVkDevice *d);

/* Allocation accounting (silent-exit diag, wb-20261207): every renderer
   vkAllocateMemory / vkFreeMemory goes through these; the heartbeat reads the
   live total. ponytail: fixed table, linear scan on free. */
VkResult nv2a_vk_alloc_mem(VkDevice dev, const VkMemoryAllocateInfo *ai, VkDeviceMemory *mem);
void nv2a_vk_free_mem(VkDevice dev, VkDeviceMemory mem);
void nv2a_vk_mem_stats(uint64_t *live_bytes, uint32_t *live_n, uint64_t *fails, uint64_t *peak_bytes);
#ifndef NV2A_VK_MEM_IMPL
#undef vkAllocateMemory
#undef vkFreeMemory
#define vkAllocateMemory(d, ai, cb, m) nv2a_vk_alloc_mem(d, ai, m)
#define vkFreeMemory(d, m, cb) nv2a_vk_free_mem(d, m)
#endif

#endif /* NV2A_VK_DEVICE_H */
