/*
 * overlay.h - the in-game remaster settings overlay (art-deco / pulp look,
 * phase10-premium/overlay-mockup.html). Immediate-mode UI drawn in its own
 * Vulkan pass over the presented frame: a blurred, dimmed copy of the frame,
 * then the panel. Controller first: D-pad / stick + A/B, LB/RB switch tabs,
 * Y resets a setting; button prompts follow the last device (Xbox,
 * PlayStation, keyboard glyphs, drawn here).
 *
 * Threads: everything below is for one thread at a time; the game calls the
 * input functions and overlay_draw from the thread that presents (see
 * overlay_game.c for the in-game wiring and the pause).
 *
 * Present owner (nv2a_vk_present.c), per frame, after the frame is in the
 * swapchain image:
 *     overlay_draw(cmd, image, w, h);              SDR: image in TRANSFER_DST_OPTIMAL
 *     overlay_draw_ex(cmd, image, w, h, layout);   any layout, e.g. COLOR_ATTACHMENT_OPTIMAL after the HDR pass
 * Both return 0 and record nothing while the overlay is closed (frames are
 * then bit-identical to no overlay). The image must have TRANSFER_SRC and
 * COLOR_ATTACHMENT usage (the swapchain has both). While overlay_visible(),
 * the guest may be paused: keep presenting the last frame at display rate so
 * the overlay animates (overlay_game.c says when).
 */
#ifndef OVERLAY_H
#define OVERLAY_H
#include <vulkan/vulkan.h>
#include <stdint.h>
#include "../nv2a_vk_device.h"

/* ── input ── */
typedef enum { OV_UP, OV_DOWN, OV_LEFT, OV_RIGHT, OV_OK, OV_BACK, OV_TL, OV_TR, OV_RESET,
               OV_OPEN, OV_NBUTTONS } OvButton;
typedef enum { OV_GLYPH_XBOX, OV_GLYPH_PS, OV_GLYPH_KB } OvGlyphs;

/* A nav button went down (1) or up (0) on device dev. Directions auto-repeat
   while held (380 ms, then every 90 ms). OV_OPEN toggles the overlay. */
void ov_press(OvButton b, int down, OvGlyphs dev);
/* While ov_capturing(): a pad's physical control (controls.ini source name:
   "south", "left_shoulder", ...) was pressed; binds it to the control being remapped. */
int  ov_capturing(void);
void ov_capture(const char *source);

/* ── settings ── */
typedef enum {
    OV_S_LOOK, OV_S_RENDER, OV_S_ASPECT, OV_S_HDR, OV_S_PAPER, OV_S_PEAK, OV_S_PULP,
    OV_S_PULP_STR, OV_S_FILTER, OV_S_HDPACK,
    OV_S_REMAP, OV_S_DEADZONE, OV_S_CURVE, OV_S_RUMBLE, OV_S_RUMBLE_STR, OV_S_FLIGHTSTICK,
    OV_S_VOL_MASTER, OV_S_VOL_MUSIC, OV_S_VOL_SFX, OV_S_VOL_VOICE, OV_S_HRTF,
    OV_S_SKIP_INTROS, OV_S_MISSIONS,
    OV_S_COUNT
} OvSetting;

/* Values: toggles 0/1; lists an option index (see overlay_ui.c k_rows);
   sliders the number shown (nits, percent). */
typedef struct {
    void (*changed)(OvSetting s, int value);          /* each change, at once */
    void (*remapped)(const char *control, const char *source);   /* controls.ini names */
    void (*opened)(int open);                         /* 1 at open, 0 when the close starts */
    int  (*mission_start)(int index);                 /* NULL: mission select unavailable */
} OvHooks;

void ov_init(const OvHooks *h);               /* defaults; then ov_load to set what the game uses */
void ov_load(OvSetting s, int value);         /* set without calling changed */
int  ov_value(OvSetting s);
void ov_set_available(OvSetting s, int on);   /* off: row dimmed, skipped, "Not available" */
void ov_set_restart(OvSetting s, int on);     /* change applies after a restart (shown in the card) */
void ov_load_binding(const char *control, const char *source);
void ov_set_display(uint32_t w, uint32_t h);  /* for the render size labels */
void ov_set_missions(const char *const *names, int n);

int  ov_open(void);       /* open (taking input) */
int  ov_visible(void);    /* open, or still fading out */
void ov_set_open(int open);

/* ── drawing ── */
#define OV_OUT_UNORM 0    /* B8G8R8A8/R8G8B8A8_UNORM: values are sRGB-encoded */
#define OV_OUT_SRGB  1    /* *_SRGB formats */
#define OV_OUT_PQ    2    /* HDR10: A2B10G10R10 + ST2084 */
#define OV_OUT_SCRGB 3    /* RGBA16F extended sRGB linear */
VkResult overlay_vk_init(Nv2aVkDevice *d, VkFormat fmt, int out_mode, float paper_nits);
void overlay_vk_set_output(int out_mode, float paper_nits);
void overlay_vk_forget_targets(void);   /* swapchain re-made (after vkDeviceWaitIdle) */
void overlay_vk_destroy(void);
int  overlay_draw(VkCommandBuffer cmd, VkImage target, uint32_t w, uint32_t h);
int  overlay_draw_ex(VkCommandBuffer cmd, VkImage target, uint32_t w, uint32_t h, VkImageLayout layout);

/* Tests: a fixed clock (seconds); < 0 = the monotonic clock. */
void ov_test_clock(double t);

#endif
