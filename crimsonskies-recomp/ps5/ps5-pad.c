/* The console's controller (scePad) as the Xbox pad on port 0. xinput_device.c
   asks here first on PROSPERO; the title reads it through the USB model
   (RECOMP_USB, set in ps5-support.c). Layout and bits: ref-ps5 platform.c/.h. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include "xinput_xbox.h"

int sceUserServiceInitialize(const void *params);
int sceUserServiceGetInitialUser(int32_t *user_id);
int scePadInit(void);
int scePadOpen(int32_t user_id, int32_t port_type, int32_t index, const void *params);
int scePadGetHandle(int32_t user_id, int32_t port_type, int32_t index);
int scePadReadState(int32_t handle, void *sample);
/* weak: a stub library without it still links; then there is no haptic tick */
int scePadSetVibration(int32_t handle, const void *param) __attribute__((weak));

struct pad_sample {
	uint32_t buttons;
	uint8_t left_x, left_y, right_x, right_y, l2, r2;
	uint8_t reserved[66];
	int32_t connected;
	uint64_t timestamp_us;
	uint8_t extension[16];
	uint8_t connected_count;
	uint8_t remaining[15];
};
_Static_assert(sizeof(struct pad_sample) == 120, "the console's pad samples are 120 bytes");

enum { L3 = 0x2, R3 = 0x4, OPTIONS = 0x8, UP = 0x10, RIGHT = 0x20, DOWN = 0x40, LEFT = 0x80,
       L1 = 0x400, R1 = 0x800, TRIANGLE = 0x1000, CIRCLE = 0x2000, CROSS = 0x4000,
       SQUARE = 0x8000, TOUCH = 0x100000, INTERCEPTED = 0x80000000u };

static int s_handle = -1, s_wait;

static int16_t axis(uint8_t v, int flip)   /* 0..255 centre 128 -> Xbox, 12% dead zone */
{
	int x = (int)v - 128;
	if (x > -16 && x < 16) return 0;
	x = x * 32767 / 127;
	if (x > 32767) x = 32767;
	if (x < -32767) x = -32767;
	return (int16_t)(flip ? -x : x);
}

static int read_pad_locked(struct pad_sample *sp)
{
	/* (Re)open: at start, and after the pad went away (turned off, slept,
	   reconnected): retry about once a second of polls rather than giving up.
	   ponytail: player 1 only; per-user scan for split screen. */
	if (s_handle < 0 && s_wait-- <= 0) {
		static int init, said;
		int32_t user = -1;
		s_wait = 60;
		if (!init) { sceUserServiceInitialize(NULL); init = scePadInit() >= 0; }
		if (init && sceUserServiceGetInitialUser(&user) >= 0) {
			s_handle = scePadGetHandle(user, 0, 0);
			if (s_handle < 0) s_handle = scePadOpen(user, 0, 0, NULL);
		}
		if (said++ < 20) fprintf(stderr, "[PAD] user %d handle %d\n", (int)user, s_handle);
	}
	if (s_handle < 0) return 0;
	memset(sp, 0, sizeof *sp);
	int r = scePadReadState(s_handle, sp);
	{	/* log every change of pad state (read error, connected, shell has it), so a
		   console log shows why input stopped; cap the lines */
		static int last = -2, said;
		int st = r < 0 ? -1 : !sp->connected ? 0 : (sp->buttons & INTERCEPTED) ? 2 : 1;
		if (st != last && said++ < 200)
			fprintf(stderr, "[PAD] state %d (read %#x, handle %d)\n", st, (unsigned)r, s_handle);
		last = st;
	}
	{	/* RECOMP_PAD_FAKE=1 (test-only): pilotless runs keep a "connected", idle pad when the
		   real one sleeps, so the game never stops on "reconnect the controller" */
		static int fake = -1;
		if (fake < 0) { const char *e = getenv("RECOMP_PAD_FAKE"); fake = e && *e == '1'; }
		if (fake && (r < 0 || !sp->connected)) {
			memset(sp, 0, sizeof *sp); sp->connected = 1;
			sp->left_x = sp->left_y = sp->right_x = sp->right_y = 128; return 1;
		}
	}
	if (r < 0) { s_handle = -1; return 0; }
	{	/* RECOMP_PAD_HOLD=<hex button mask> (test-only, ownerdrops): held on top of the pad, e.g.
		   0x1000 = Triangle (the game's turbo) so a pilotless test run reaches turbo's heat haze */
		static int said; static uint32_t hold = 1;
		if (hold == 1) { const char *e = getenv("RECOMP_PAD_HOLD"); hold = e && *e ? (uint32_t)strtoul(e, NULL, 0) : 0; }
		if (hold && sp->connected) { sp->buttons |= hold; if (!said++) fprintf(stderr, "[PAD] holding %#x (RECOMP_PAD_HOLD)\n", (unsigned)hold); }
	}
	if (!sp->connected) {   /* a re-paired pad can leave the old handle reading
	                           "not connected" forever: reopen after ~2 s of that */
		static int off;
		if (++off > 120) { off = 0; s_handle = -1; s_wait = 0; }
		return 0;
	}
	return 1;
}

/* One sample, from the guest's poll or the settings menu's (the ack thread, which
   keeps reading while the menu has paused the guest). 1 = a connected pad. */
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static int read_pad(struct pad_sample *sp)
{
	int ok;
	pthread_mutex_lock(&s_lock);
	ok = read_pad_locked(sp);
	pthread_mutex_unlock(&s_lock);
	return ok;
}

/* The settings menu's navigation tick: the light motor briefly (the menu polls
   ps5_pad_buttons at ~120 Hz, which turns it off after ~30 ms). No-op without
   scePadSetVibration or a pad. */
static uint64_t s_vib_off_us;
static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u; }
static void vibrate(uint8_t small)
{
	struct { uint8_t large, small; } v = { 0, small };
	pthread_mutex_lock(&s_lock);
	if (scePadSetVibration && s_handle >= 0) scePadSetVibration(s_handle, &v);
	pthread_mutex_unlock(&s_lock);
}
void ps5_pad_haptic_tick(void) { if (!scePadSetVibration) return; vibrate(90); s_vib_off_us = now_us() + 30000; }
static void haptic_off_due(void) { if (s_vib_off_us && now_us() >= s_vib_off_us) { s_vib_off_us = 0; vibrate(0); } }

/* Raw buttons for the settings menu (renderer-vk/overlay/overlay_game.c); 0 = no pad. */
int ps5_pad_buttons(uint32_t *buttons)
{
	struct pad_sample s;
	if (!read_pad(&s)) return 0;
	*buttons = s.buttons & INTERCEPTED ? 0 : s.buttons;
	haptic_off_due();
	return 1;
}

int ov_game_blocks_input(void);   /* the settings menu is up: the game sees a pad at rest */

/* 1 = filled from the console's pad; 0 = none (the caller tries SDL). */
int ps5_pad_poll(unsigned port, XBOX_GAMEPAD *g)
{
	struct pad_sample s;
	if (port != 0) return 0;
	if (!read_pad(&s)) return 0;
	memset(g, 0, sizeof *g);
	{	static int lastb = -1;
		int bl = ov_game_blocks_input();
		if (bl != lastb) { fprintf(stderr, "[PAD] settings menu blocks game input: %d\n", bl); lastb = bl; }
		if (s.buttons & INTERCEPTED || bl) return 1;   /* the shell or the menu has the pad: at rest */
	}
	uint32_t b = s.buttons;
	if (b & UP) g->wButtons |= XBOX_GAMEPAD_DPAD_UP;
	if (b & DOWN) g->wButtons |= XBOX_GAMEPAD_DPAD_DOWN;
	if (b & LEFT) g->wButtons |= XBOX_GAMEPAD_DPAD_LEFT;
	if (b & RIGHT) g->wButtons |= XBOX_GAMEPAD_DPAD_RIGHT;
	if (b & OPTIONS) g->wButtons |= XBOX_GAMEPAD_START;
	/* TOUCH (the touchpad press) opens the settings menu, so it no longer sends Back */
	if (b & L3) g->wButtons |= XBOX_GAMEPAD_LEFT_THUMB;
	if (b & R3) g->wButtons |= XBOX_GAMEPAD_RIGHT_THUMB;
	g->bAnalogButtons[XBOX_BUTTON_A] = b & CROSS ? 255 : 0;
	g->bAnalogButtons[XBOX_BUTTON_B] = b & CIRCLE ? 255 : 0;
	g->bAnalogButtons[XBOX_BUTTON_X] = b & SQUARE ? 255 : 0;
	g->bAnalogButtons[XBOX_BUTTON_Y] = b & TRIANGLE ? 255 : 0;
	g->bAnalogButtons[XBOX_BUTTON_BLACK] = b & R1 ? 255 : 0;
	g->bAnalogButtons[XBOX_BUTTON_WHITE] = b & L1 ? 255 : 0;
	g->bAnalogButtons[XBOX_BUTTON_LTRIGGER] = s.l2;
	g->bAnalogButtons[XBOX_BUTTON_RTRIGGER] = s.r2;
	g->sThumbLX = axis(s.left_x, 0);  g->sThumbLY = axis(s.left_y, 1);   /* pad Y is down */
	g->sThumbRX = axis(s.right_x, 0); g->sThumbRY = axis(s.right_y, 1);
	return 1;
}
