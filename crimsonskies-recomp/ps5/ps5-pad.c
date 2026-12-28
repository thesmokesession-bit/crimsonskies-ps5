/* The console's controllers (scePad) as the Xbox pads on ports 0..3. xinput_device.c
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
int sceUserServiceGetLoginUserIdList(int32_t user_id[4]);   /* -1 = empty entry */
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

/* One Xbox controller port. The console ties every controller to a signed-in user, so
   a port belongs to a user: port 0 to the one who started the title, 1..3 to the others,
   each from the moment their controller is first seen on until they sign out. */
#define PORTS 4
static struct port {
	int32_t user;
	int handle;
	uint64_t retry_us;   /* no (re)open before this */
	uint64_t off_us;     /* "not connected" since, 0 = connected */
	int last, said;      /* the state log */
} s_port[PORTS] = { { -1, -1, 0, 0, -2, 0 }, { -1, -1, 0, 0, -2, 0 },
                    { -1, -1, 0, 0, -2, 0 }, { -1, -1, 0, 0, -2, 0 } };

static int16_t axis(uint8_t v, int flip)   /* 0..255 centre 128 -> Xbox, 12% dead zone */
{
	int x = (int)v - 128;
	if (x > -16 && x < 16) return 0;
	x = x * 32767 / 127;
	if (x > 32767) x = 32767;
	if (x < -32767) x = -32767;
	return (int16_t)(flip ? -x : x);
}

static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u; }

static int service_ready(void)
{
	static int init;
	if (!init) { sceUserServiceInitialize(NULL); init = scePadInit() >= 0; }
	return init;
}

static int open_user_pad(int32_t user)
{
	int h = scePadGetHandle(user, 0, 0);
	return h >= 0 ? h : scePadOpen(user, 0, 0, NULL);
}

/* Ports 1..3, about once a second: let go of a port whose user signed out, and give the
   first free one to a signed-in user whose controller is on. A user without a
   controller takes no port, so the pads in use stay on consecutive ports (the USB
   model plugs them in that order). */
static void assign_ports_locked(void)
{
	static uint64_t next;
	int32_t first = -1, users[4] = { -1, -1, -1, -1 };
	uint64_t now = now_us();
	if (now < next) return;
	next = now + 1000000;
	if (!service_ready() || sceUserServiceGetInitialUser(&first) < 0
	    || sceUserServiceGetLoginUserIdList(users) < 0) return;
	for (int p = 1; p < PORTS; p++) {
		int in = 0;
		for (int i = 0; i < 4; i++) in |= users[i] == s_port[p].user;
		if (s_port[p].user == -1 || in) continue;
		fprintf(stderr, "[PAD] port %d: user %d signed out\n", p, (int)s_port[p].user);
		s_port[p].user = -1; s_port[p].handle = -1;
	}
	for (int i = 0; i < 4; i++) {
		struct pad_sample s;
		int p, h, slot = 0;
		if (users[i] == -1 || users[i] == first) continue;
		for (p = 1; p < PORTS && s_port[p].user != users[i]; p++)
			if (!slot && s_port[p].user == -1) slot = p;
		if (p < PORTS || !slot) continue;            /* has a port, or none is free */
		memset(&s, 0, sizeof s);
		if ((h = open_user_pad(users[i])) < 0 || scePadReadState(h, &s) < 0 || !s.connected) continue;
		s_port[slot].user = users[i]; s_port[slot].handle = h;
		s_port[slot].retry_us = s_port[slot].off_us = 0;
		fprintf(stderr, "[PAD] port %d: user %d handle %d\n", slot, (int)users[i], h);
	}
}

static int read_pad_locked(unsigned port, struct pad_sample *sp)
{
	struct port *p = &s_port[port];
	if (port) assign_ports_locked();
	/* (Re)open: at start, and after the pad went away (turned off, slept,
	   reconnected): retry about once a second rather than giving up. */
	if (p->handle < 0 && now_us() >= p->retry_us) {
		static int said;
		p->retry_us = now_us() + 1000000;
		if (service_ready()) {
			if (port == 0 && sceUserServiceGetInitialUser(&p->user) < 0) p->user = -1;
			if (p->user != -1) {
				p->handle = open_user_pad(p->user);
				if (said++ < 20) fprintf(stderr, "[PAD] port %u: user %d handle %d\n", port, (int)p->user, p->handle);
			}
		}
	}
	if (p->handle < 0) return 0;
	memset(sp, 0, sizeof *sp);
	int r = scePadReadState(p->handle, sp);
	{	/* log every change of pad state (read error, connected, shell has it), so a
		   console log shows why input stopped; cap the lines */
		int st = r < 0 ? -1 : !sp->connected ? 0 : (sp->buttons & INTERCEPTED) ? 2 : 1;
		if (st != p->last && p->said++ < 200)
			fprintf(stderr, "[PAD] port %u: state %d (read %#x, handle %d)\n", port, st, (unsigned)r, p->handle);
		p->last = st;
	}
	{	/* RECOMP_PAD_FAKE=1 (test-only): pilotless runs keep a "connected", idle pad when the
		   real one sleeps, so the game never stops on "reconnect the controller" */
		static int fake = -1;
		if (fake < 0) { const char *e = getenv("RECOMP_PAD_FAKE"); fake = e && *e == '1'; }
		if (port == 0 && fake && (r < 0 || !sp->connected)) {
			memset(sp, 0, sizeof *sp); sp->connected = 1;
			sp->left_x = sp->left_y = sp->right_x = sp->right_y = 128; return 1;
		}
	}
	if (r < 0) { p->handle = -1; return 0; }
	{	/* RECOMP_PAD_HOLD=<hex button mask> (test-only, ownerdrops): held on top of the pad, e.g.
		   0x1000 = Triangle (the game's turbo) so a pilotless test run reaches turbo's heat haze */
		static int said; static uint32_t hold = 1;
		if (hold == 1) { const char *e = getenv("RECOMP_PAD_HOLD"); hold = e && *e ? (uint32_t)strtoul(e, NULL, 0) : 0; }
		if (port == 0 && hold && sp->connected) { sp->buttons |= hold; if (!said++) fprintf(stderr, "[PAD] holding %#x (RECOMP_PAD_HOLD)\n", (unsigned)hold); }
	}
	if (!sp->connected) {   /* a re-paired pad can leave the old handle reading
	                           "not connected" forever: reopen after ~2 s of that */
		if (!p->off_us) p->off_us = now_us();
		else if (now_us() - p->off_us > 2000000) { p->off_us = 0; p->handle = -1; p->retry_us = 0; }
		return 0;
	}
	p->off_us = 0;
	return 1;
}

/* One sample, from the guest's poll or the settings menu's (the ack thread, which
   keeps reading while the menu has paused the guest). 1 = a connected pad. */
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static int read_pad(unsigned port, struct pad_sample *sp)
{
	int ok;
	pthread_mutex_lock(&s_lock);
	ok = read_pad_locked(port, sp);
	pthread_mutex_unlock(&s_lock);
	return ok;
}

/* The settings menu's navigation tick: the light motor briefly (the menu polls
   ps5_pad_buttons at ~120 Hz, which turns it off after ~30 ms). No-op without
   scePadSetVibration or a pad. */
static uint64_t s_vib_off_us;
static int vibrate(unsigned port, uint8_t large, uint8_t small)
{
	struct { uint8_t large, small; } v = { large, small };
	int ok = 0;
	pthread_mutex_lock(&s_lock);
	if (scePadSetVibration && s_port[port].handle >= 0) ok = scePadSetVibration(s_port[port].handle, &v) >= 0;
	pthread_mutex_unlock(&s_lock);
	return ok;
}
/* The game's rumble (xinput_device.c), Xbox motor speeds 0..65535. 1 = the pad took it. */
int ps5_pad_rumble(unsigned port, unsigned left, unsigned right)
{
	return port < PORTS && vibrate(port, (uint8_t)(left >> 8), (uint8_t)(right >> 8));
}
void ps5_pad_haptic_tick(void) { if (!scePadSetVibration) return; vibrate(0, 0, 90); s_vib_off_us = now_us() + 30000; }
static void haptic_off_due(void) { if (s_vib_off_us && now_us() >= s_vib_off_us) { s_vib_off_us = 0; vibrate(0, 0, 0); } }

int ov_game_blocks_input(void);   /* the settings menu is up: the game sees a pad at rest */

/* Player 1's raw buttons for the settings menu (renderer-vk/overlay/overlay_game.c); 0 = no pad. */
int ps5_pad_buttons(uint32_t *buttons)
{
	struct pad_sample s;
	static int was;
	int menu = ov_game_blocks_input();
	if (menu && !was)   /* the menu pauses the game, which then cannot stop its own rumble */
		for (unsigned p = 0; p < PORTS; p++) vibrate(p, 0, 0);
	was = menu;
	if (!read_pad(0, &s)) return 0;
	*buttons = s.buttons & INTERCEPTED ? 0 : s.buttons;
	haptic_off_due();
	return 1;
}

/* 1 = a controller is on for this port. The USB model asks before it plugs in pads 2..4. */
int ps5_pad_connected(unsigned port)
{
	struct pad_sample s;
	return port < PORTS && read_pad(port, &s);
}

/* 1 = filled from the console's pad; 0 = none (the caller tries SDL). */
int ps5_pad_poll(unsigned port, XBOX_GAMEPAD *g)
{
	struct pad_sample s;
	if (port >= PORTS || !read_pad(port, &s)) return 0;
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
