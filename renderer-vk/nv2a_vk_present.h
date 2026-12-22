/*
 * nv2a_vk_present.h - scale the guest-sized offscreen frame to a swapchain
 * (4K TV, desktop window) and present it. Default FILL stretches to the whole
 * screen: the game camera is patched to 16:9 hor+ and drawn anamorphic into
 * the 640x480 guest buffer, so the stretch un-squeezes it. ASPECT keeps 4:3
 * with black bars, for 4:3 content (movies).
 *
 * Desktop: the platform layer owns the window and makes the VkSurfaceKHR
 * (SDL_Vulkan_CreateSurface) from d->instance; this module never sees SDL.
 * PS5:     no window system; nv2a_vk_present_create_display picks a
 *          VK_KHR_display mode itself (3840x2160 at the highest refresh).
 *
 * Scaling is one vkCmdBlitImage with LINEAR filter into the fit rect,
 * after a black clear of the whole swapchain image. No shader in SDR.
 *
 * HDR (opt-in, env RECOMP_HDR=1|pq|scrgb): when the surface offers HDR10
 * (A2B10G10R10 + ST2084) or scRGB (RGBA16F + EXTENDED_SRGB_LINEAR, MoltenVK
 * EDR), the blit goes to an SDR intermediate and a fullscreen pass
 * (shaders/present_hdr.frag) expands it: SDR white -> RECOMP_HDR_PAPER_WHITE
 * nits (203), values above the knee lifted toward RECOMP_HDR_PEAK (1000) by
 * RECOMP_HDR_HIGHLIGHTS (0..1, default 1). No HDR colour space: SDR as before,
 * with a log line listing what the surface offers.
 *
 * Look, live (nv2a_vk_present_set_look, any thread, applied next frame):
 * "1930s pulp" post-process (env RECOMP_PULP=0..1, grain RECOMP_PULP_GRAIN=0..1,
 * default 0.5) in the same pass, graded in linear before any HDR expansion; pulp
 * 0 = the plain blit (SDR) / plain expansion (HDR), bit for bit as without it.
 * Classic: nearest upscale, no highlight expansion.
 */
#ifndef NV2A_VK_PRESENT_H
#define NV2A_VK_PRESENT_H
#include "nv2a_vk_device.h"

#define NV2A_PRESENT_MAX_IMAGES 8

typedef enum { NV2A_FIT_FILL = 0, NV2A_FIT_ASPECT = 1 } Nv2aFit;
typedef enum { NV2A_HDR_OFF = 0, NV2A_HDR_PQ = 1, NV2A_HDR_SCRGB = 2 } Nv2aHdrMode;

/* present pass push constants (present_pass.vert + present_hdr.frag) */
typedef struct {
    float paper, peak, strength; int32_t mode;   /* mode: 0 SDR, else an Nv2aHdrMode */
    float pulp, grain; uint32_t frame; float sharp; /* pulp 0 = no look; sharp: RCAS, 0 = off */
} Nv2aHdrParams;

/* The SDR -> HDR pass on its own (the present uses it; tests drive it into an
   offscreen image). Records into a framebuffer of fmt; leaves the attachment in
   COLOR_ATTACHMENT_OPTIMAL. src: a sampled view, SHADER_READ_ONLY_OPTIMAL,
   read texel for texel (same size as the target). */
typedef struct {
    VkFormat              fmt;
    VkRenderPass          rp;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout      pl;
    VkPipeline            pipe;
    VkDescriptorPool      pool;
    VkDescriptorSet       ds;
    VkSampler             smp;
} Nv2aVkHdrPass;
VkResult nv2a_vk_hdr_pass_create(Nv2aVkHdrPass *h, VkDevice dev, VkFormat fmt);
void nv2a_vk_hdr_pass_src(Nv2aVkHdrPass *h, VkDevice dev, VkImageView src);
void nv2a_vk_hdr_pass_record(const Nv2aVkHdrPass *h, VkCommandBuffer cmd, VkFramebuffer fb,
                             VkExtent2D ext, const Nv2aHdrParams *prm);
void nv2a_vk_hdr_pass_destroy(Nv2aVkHdrPass *h, VkDevice dev);
/* FSR 1 EASU on the same plumbing (shaders/present_easu.frag): src at render
   size, any size; writes the whole fb, rect = x, y, w, h of the fitted image in
   pixels, black around it. Destroy / set src with the hdr_pass calls. */
VkResult nv2a_vk_easu_pass_create(Nv2aVkHdrPass *h, VkDevice dev, VkFormat fmt);
void nv2a_vk_easu_pass_record(const Nv2aVkHdrPass *h, VkCommandBuffer cmd, VkFramebuffer fb,
                              VkExtent2D ext, const float rect[4]);

typedef struct {
    Nv2aVkDevice    *d;
    VkSurfaceKHR     surface;
    int              own_surface;          /* display path made it */
    VkSwapchainKHR   swapchain;
    VkFormat         format;
    VkExtent2D       extent;               /* actual swapchain size */
    uint32_t         want_w, want_h;       /* used when the surface has no fixed size */
    VkPresentModeKHR mode;
    uint32_t         n_images;
    VkImage          images[NV2A_PRESENT_MAX_IMAGES];
    VkSemaphore      done[NV2A_PRESENT_MAX_IMAGES];  /* per image: render -> present */
    VkSemaphore      acquired;
    VkFence          fence;
    VkCommandBuffer  cmd;
    Nv2aFit          fit;      /* read every frame: set per frame (movies -> ASPECT).
                                  Starts FILL, or env NV2A_PRESENT_FIT=fill|aspect */
    int              hdr_want;             /* env RECOMP_HDR: 0 off, 1 any (PQ first), 2 scRGB first */
    Nv2aHdrParams    hdr;                  /* hdr.mode != OFF: the swapchain is HDR */
    Nv2aVkHdrPass    hp;
    VkImage          mid;                  /* HDR: SDR intermediate, extent-sized */
    VkDeviceMemory   mid_mem;
    VkImageView      mid_view;
    VkImageView      views[NV2A_PRESENT_MAX_IMAGES];
    VkFramebuffer    fbs[NV2A_PRESENT_MAX_IMAGES];
    _Atomic uint32_t look;                 /* NV2A_LOOK_* bits, nv2a_vk_present_set_look */
    int              upscale;              /* env RECOMP_UPSCALE: 1 fsr (default), 0 bilinear (blit) */
    float            sharp;                /* RCAS exp2(-RECOMP_FSR_SHARP stops, default 0.2) */
    Nv2aVkHdrPass    ep;                   /* EASU pass into mid */
    VkFramebuffer    mid_fb;               /* mid as ep's attachment */
    VkImageView      src_view;             /* this frame's game image, made per frame */
    void           (*frame_cb)(void);      /* called first in every present_frame (cs_vk.c dynamic resolution) */
    uint32_t         frame_no;
} Nv2aVkPresent;

#define NV2A_LOOK_PULP(l)  ((float)((l) & 255u) / 255.0f)
#define NV2A_LOOK_GRAIN(l) ((float)(((l) >> 8) & 255u) / 255.0f)
#define NV2A_LOOK_NEAREST  (1u << 16)     /* classic: nearest upscale */
#define NV2A_LOOK_FLAT     (1u << 17)     /* classic: HDR without highlight expansion */

/* Any thread, takes effect at the next frame. pulp, grain 0..1. */
void nv2a_vk_present_set_look(Nv2aVkPresent *p, float pulp, float grain, int nearest, int flat);

/* Instance extensions for HDR: appends VK_EXT_swapchain_colorspace to ie[0..n)
   when RECOMP_HDR asks for it and the loader has it; returns the new count.
   ie needs room for one more. Device: also ask for VK_EXT_hdr_metadata
   (optional; without it no metadata is sent). */
uint32_t nv2a_vk_present_hdr_exts(const char **ie, uint32_t n);
int nv2a_vk_present_hdr_wanted(void);

/* Make the device with nv2a_vk_device_create_ex: instance VK_KHR_surface + the
   platform's surface ext, device VK_KHR_swapchain. */

/* Swapchain on a caller-made surface (caller destroys the surface after
   nv2a_vk_present_destroy). w,h: wanted size when the surface does not dictate
   one (headless, Wayland); a window's own size wins otherwise. Present mode:
   FIFO, or env NV2A_PRESENT_MODE=mailbox|immediate when the surface supports it. */
VkResult nv2a_vk_present_create(Nv2aVkPresent *p, Nv2aVkDevice *d,
                                VkSurfaceKHR surface, uint32_t w, uint32_t h);

/* PS5 / bare metal: pick a VK_KHR_display mode of w x h with the highest
   refresh (falls back to the largest mode), make the surface, then as above.
   Needs VK_KHR_display in the instance extensions. VK_ERROR_INITIALIZATION_FAILED
   when there is no display/plane (e.g. lavapipe without DRM). */
VkResult nv2a_vk_present_create_display(Nv2aVkPresent *p, Nv2aVkDevice *d,
                                        uint32_t w, uint32_t h);

/* Scale src (sw x sh, TRANSFER_SRC_OPTIMAL, left in that layout) to the next
   swapchain image and present. OUT_OF_DATE/SUBOPTIMAL recreate the swapchain
   and return VK_SUCCESS (that frame may be dropped). readback: VK_NULL_HANDLE
   normally; tests pass a host-visible buffer of extent.w*h*4 bytes (8 for
   scRGB) to get the presented pixels (valid after vkQueueWaitIdle). */
extern void (*nv2a_vk_present_prof)(VkCommandBuffer cmd, int op);   /* 0 begun, 1 before end; NULL off */
VkResult nv2a_vk_present_frame(Nv2aVkPresent *p, VkImage src, uint32_t sw,
                               uint32_t sh, VkBuffer readback);

/* Window resized: recreate at w x h (the OUT_OF_DATE path, made explicit). */
VkResult nv2a_vk_present_resize(Nv2aVkPresent *p, uint32_t w, uint32_t h);

/* Destination rect for sw x sh in dw x dh: FILL = the whole screen; ASPECT =
   centred, aspect kept. */
void nv2a_vk_present_fit(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh,
                         Nv2aFit fit, VkOffset3D out[2]);

void nv2a_vk_present_destroy(Nv2aVkPresent *p);

/* Internal 4K rendering (not done here; the backend owns it). Today the
   backend renders at guest size and this module upscales. For a sharp 4K the
   backend must: (1) nv2a_vk_target_create(scale*guest_w, scale*guest_h);
   (2) multiply screen-space vertex x,y (and rect clears/scissors) by scale, or
   set the viewport to the scaled target with the guest-sized projection;
   (3) on readback to guest memory, blit the target down to guest size first
   (vkCmdBlitImage LINEAR into a guest-sized image, then copy to the buffer)
   because guest memory stays 640x480; (4) when loading guest memory into the
   target (begin_pass_keep path) blit it up by scale; (5) pass the scaled
   size as sw,sh to nv2a_vk_present_frame. Texel-space uv stay as they are. */

#endif /* NV2A_VK_PRESENT_H */
