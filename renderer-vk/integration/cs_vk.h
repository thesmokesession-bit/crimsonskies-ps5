/* cs_vk.h - Crimson Skies on the Vulkan NV2A back end (renderer-vk).
 * Built with -DCS_RENDERER_VK=ON, active with RECOMP_RENDERER=vk. */
#ifndef CS_VK_H
#define CS_VK_H
#include <stdint.h>

/* main.c, right before xbox_HostWindowMain: headless registers the back end
   (it makes its own device); windowed desktop hooks the SDL window and
   registers once the window's swapchain exists; PS5 opens the 4K display. */
void cs_vk_init_from_env(void);

/* recomp_lookup_manual: the MoviePlayer create/delete wrappers that switch the
   present fit for 4:3 movies, or NULL. */
void (*cs_vk_movie_hook(uint32_t xbox_va))(void);

/* Classic (original 640x480 look) / remaster, live, no restart: the future
   settings menu calls this; RECOMP_CLASSIC=1 starts classic. */
void cs_vk_set_classic(int on);
int cs_vk_classic(void);

#endif
