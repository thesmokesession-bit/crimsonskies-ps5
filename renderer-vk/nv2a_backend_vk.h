/*
 * nv2a_backend_vk.h - a Vulkan back end for xboxrecomp's Nv2aBackend interface
 * (xboxrecomp/src/kernel/nv2a_backend.h). The executor decodes the pushbuffer and
 * hands this back end clears, triangle batches and flips; it draws them on the GPU
 * instead of the CPU rasteriser.
 *
 * Register from the game's main, before the title submits work:
 *   nv2a_backend_register_with_present_sync(nv2a_backend_vk(),
 *                                           nv2a_backend_vk_present_sync);
 * present_sync writes each frame back into guest memory, so the existing window,
 * framebuffer dumps and any title that reads its own render targets keep working.
 */
#ifndef NV2A_BACKEND_VK_H
#define NV2A_BACKEND_VK_H

#include "nv2a_backend.h"
#include "nv2a_vk_device.h"
#include "nv2a_vk_present.h"

const Nv2aBackend *nv2a_backend_vk(void);
/* RESWAIT (cs_hle_hooks.c): snapshot len bytes at guest addr now; draws recorded before the
   title's fence `fence` passes (semaphore word at guest semp) read the snapshot. 0: table full. */
int nv2a_backend_vk_pin(uint32_t addr, uint32_t len, uint32_t fence, uint32_t semp);
void nv2a_backend_vk_present_sync(void);

/* Internal render size (the target), e.g. 3840x2160 for a 640x480 surface:
   sx = w/guest_w, sy = h/guest_h, non-uniform allowed. 0,0 = the surface size
   (the default). Env NV2A_RENDER_W / NV2A_RENDER_H set it too; this call wins.
   Takes effect at the next clear or draw. */
void nv2a_backend_vk_set_render_size(uint32_t w, uint32_t h);

/* The high-res frame for the presenter: the target, w x h, in
   TRANSFER_SRC_OPTIMAL. Valid between frames (after present_sync / flip);
   VK_NULL_HANDLE mid-frame or before the first draw. */
VkImage nv2a_backend_vk_frame_image(uint32_t *w, uint32_t *h);

/* The device the target lives on (NULL before the first draw). */
Nv2aVkDevice *nv2a_backend_vk_device(void);

/* Render on the caller's device (made with nv2a_vk_device_create_ex and the
   surface/swapchain extensions; its handles are copied, its target unused) and
   present every flip to p (made on that device, e.g. on the main thread before
   the guest starts). Call before registration. Never called: the back end
   makes its own headless device on first use and presents nothing. */
void nv2a_backend_vk_use(Nv2aVkDevice *d, Nv2aVkPresent *p);

/* Any thread; applied at the next flip. fit: an Nv2aFit (movies -> ASPECT). */
void nv2a_backend_vk_set_fit(int fit);
/* Classic look: textures sampled as exact nearest texels, no NV2A_TEX_PACK.
   Any thread; applied at the next flip (drops the texture cache once). */
void nv2a_backend_vk_set_classic(int on);
void nv2a_backend_vk_drop_textures(void);   /* guest WBINVD: re-decode every texture */
void nv2a_backend_vk_request_resize(uint32_t w, uint32_t h);

/* Counters since start (tests, benchmarks). Poll thread only. */
typedef struct {
    uint64_t loads, load_bytes;             /* guest surface -> target */
    uint64_t writebacks;                    /* target -> guest surface */
    uint64_t tex_uploads, tex_upload_bytes; /* texture cache misses and re-uploads */
    uint64_t tex_hashes, tex_hits;
    uint64_t tex_dumped, tex_replaced;      /* PNGs written to NV2A_TEX_DUMP, loaded from NV2A_TEX_PACK */
} Nv2aVkStats;

/* Texture modernisation, all by environment, read at bring-up (see the .c):
 *   NV2A_TEX_FILTER=nearest|bilinear|trilinear   default trilinear (mips + each stage's own
 *                                                SET_TEXTURE_FILTER); nearest = exact original
 *   NV2A_TEX_ANISO=1..16                         default 1 (opt-in taps along the footprint)
 *   NV2A_TEX_DUMP=<dir>   write each unique texture once: <hash16>_<w>x<h>_<fmt>.png
 *   NV2A_TEX_PACK=<dir>   load a same-named PNG of any size instead of the decode */
void nv2a_backend_vk_stats(Nv2aVkStats *out);

/* Test-only: a host-visible buffer of extent.w*h*4 bytes the flip's present
   copies the presented pixels into (nv2a_vk_present_frame's readback). */
void nv2a_backend_vk_present_readback(VkBuffer rb);

#endif /* NV2A_BACKEND_VK_H */
