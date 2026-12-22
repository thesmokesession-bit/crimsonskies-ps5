/* overlay_game.h - the overlay wired into Crimson Skies (overlay_game.c).
 *
 * Who calls what (see the report / GATES-overlay.md for the patches):
 *   cs_vk.c cs_vk_adopt, after the present exists:  ov_game_init(&s_d, &s_p);
 *   the SDL event loop, next to xbox_InputControlsSdlEvent:  ov_game_sdl_event(&ev);
 *   controls.c xbox_InputControlsPad / ...Keyboard, at the end:
 *       if (ov_game_blocks_input()) memset(out, 0, sizeof *out);   (the game sees a neutral pad)
 *   nv2a_vk_present.c, after the frame is in the swapchain image: overlay_draw / overlay_draw_ex;
 *       while ov_game_wants_frames(), present the last frame again at display rate (the guest is paused);
 *       on swapchain re-creation (after the idle wait): overlay_vk_forget_targets().
 *   cs_qol.c: ov_game_set_paths(settings.ini, controls.ini) once it knows them.
 */
#ifndef OVERLAY_GAME_H
#define OVERLAY_GAME_H
#include "overlay.h"
#include "../nv2a_vk_present.h"

void ov_game_init(Nv2aVkDevice *d, Nv2aVkPresent *p);
void ov_game_set_paths(const char *settings_ini, const char *controls_ini);
union SDL_Event;
int  ov_game_sdl_event(const union SDL_Event *ev);   /* 1: the overlay used it (open) */
int  ov_game_blocks_input(void);                     /* the game must see a neutral pad */
int  ov_game_wants_frames(void);                     /* visible: keep presenting */
int  ov_game_paused(void);
void ov_game_tick(void);   /* each ack-thread tick (vk_idle): test script + the PS5 pad */                           /* the pause thread holds the guest CPU */
/* write the changed settings now (also done when the overlay closes); 0 ok */
int  ov_game_save(void);
/* settings file edit: set key in [section] (replacing the line, uncommenting
   "; key =" or adding it), keeping every other line. 0 ok. */
int  ov_ini_set(const char *path, const char *section, const char *key, const char *value);
#endif
