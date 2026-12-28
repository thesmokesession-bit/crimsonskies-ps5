/* Host check of ps5-pad.c's port assignment against a pretend console.
 *
 *   cc -I ../xboxrecomp/src -I ../xboxrecomp/src/input ps5/tools/test-pad.c -o /tmp/test-pad && /tmp/test-pad
 */
#include <time.h>
static long s_now = 100;   /* seconds; the test moves it */
static int fake_clock(int id, struct timespec *t) { (void)id; t->tv_sec = s_now; t->tv_nsec = 0; return 0; }
#define clock_gettime fake_clock
#include "../ps5-pad.c"
#undef NDEBUG
#include <assert.h>

/* User u's controller has handle 10 + u. */
static int32_t users[4] = { 1, -1, -1, -1 };
static int on[8], opened[8], blocked;
static uint32_t held[8];
int sceUserServiceInitialize(const void *p) { (void)p; return 0; }
int sceUserServiceGetInitialUser(int32_t *u) { *u = 1; return 0; }
int sceUserServiceGetLoginUserIdList(int32_t u[4]) { memcpy(u, users, sizeof users); return 0; }
int scePadInit(void) { return 0; }
int scePadGetHandle(int32_t u, int32_t t, int32_t i) { (void)t, (void)i; return opened[u] ? 10 + u : -1; }
int scePadOpen(int32_t u, int32_t t, int32_t i, const void *p) { (void)t, (void)i, (void)p; opened[u] = 1; return 10 + u; }
int scePadReadState(int32_t h, void *out)
{
	struct pad_sample *s = out;
	s->connected = on[h - 10]; s->buttons = held[h - 10];
	s->left_x = s->left_y = s->right_x = s->right_y = 128;
	return 0;
}
static uint8_t motor[8][2];
int scePadSetVibration(int32_t h, const void *v) { memcpy(motor[h - 10], v, 2); return 0; }
int ov_game_blocks_input(void) { return blocked; }

static int a_held(unsigned port)   /* -1 = no pad */
{
	XBOX_GAMEPAD g;
	return ps5_pad_poll(port, &g) ? g.bAnalogButtons[XBOX_BUTTON_A] == 255 : -1;
}

int main(void)
{
	on[1] = 1;
	assert(a_held(0) == 0 && a_held(1) == -1 && a_held(2) == -1 && a_held(4) == -1);

	/* a second user signs in without a controller, a third with one: the third is player 2 */
	users[1] = 5; users[2] = 3; on[3] = 1; held[3] = CROSS;
	assert(!ps5_pad_connected(1));              /* not before the next scan */
	s_now += 2;
	assert(ps5_pad_connected(1) && !ps5_pad_connected(2));
	assert(a_held(0) == 0 && a_held(1) == 1);   /* each port reads its own controller */

	/* the other one turns theirs on later: player 3 */
	s_now += 2; on[5] = 1;
	assert(ps5_pad_connected(2) && a_held(2) == 0 && a_held(1) == 1);

	/* player 2's controller sleeps and comes back: same port */
	on[3] = 0; assert(a_held(1) == -1);
	s_now += 3; assert(a_held(1) == -1);
	s_now += 3; on[3] = 1; a_held(1); assert(a_held(1) == 1 && s_port[1].user == 3);

	/* player 2 signs out; user 7 takes the port, and player 3 keeps theirs */
	users[2] = -1; s_now += 2; assert(a_held(1) == -1);
	users[2] = 7; on[7] = 1; s_now += 2;
	assert(a_held(1) == 0 && s_port[1].user == 7 && s_port[2].user == 5);

	/* the settings menu puts every port at rest; it reads player 1 only */
	held[7] = CROSS; blocked = 1; assert(a_held(1) == 0);
	uint32_t b; assert(ps5_pad_buttons(&b) && b == 0);
	blocked = 0; assert(ps5_pad_buttons(&b) && a_held(1) == 1);

	/* rumble reaches the port's own controller, and the menu stops it */
	assert(ps5_pad_rumble(1, 0xFFFF, 0x8000) && motor[7][0] == 255 && motor[7][1] == 128 && !motor[1][0]);
	assert(!ps5_pad_rumble(3, 1, 1) && !ps5_pad_rumble(4, 1, 1));
	blocked = 1; ps5_pad_buttons(&b); assert(!motor[7][0] && !motor[7][1]);

	puts("PASS: ps5-pad.c port assignment");
	return 0;
}
