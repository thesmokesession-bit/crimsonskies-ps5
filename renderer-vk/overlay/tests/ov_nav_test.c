/* ov_nav_test: the overlay's navigation state machine (overlay_ui.c) without
 * Vulkan: open/close, tabs, dependent rows skipped, sliders clamp, defaults,
 * hooks, the remap capture, auto-repeat, the closed overlay ignoring input.
 * Prints OV_NAV_OK. Build/run: tests/run.sh */
#include "../overlay_ui.h"
#include <stdio.h>
#include <string.h>

static int fails, n_changed, last_s = -1, last_v = -1, n_open, last_open = -1, n_remap, n_mission;
static char last_ctl[32], last_src[32];
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)
static void on_changed(OvSetting s, int v) { n_changed++; last_s = (int)s; last_v = v; }
static void on_open(int o) { n_open++; last_open = o; }
static void on_remap(const char *c, const char *s) { n_remap++; snprintf(last_ctl, sizeof last_ctl, "%s", c); snprintf(last_src, sizeof last_src, "%s", s); }
static int on_mission(int i) { n_mission++; return i == 1 ? 0 : -1; }
static double T = 10;
static void key(OvButton b) { ov_test_clock(T); ov_press(b, 1, OV_GLYPH_XBOX); ov_press(b, 0, OV_GLYPH_XBOX); T += 0.05; }
static const char *focus_lab(void) { const OvRow *r = ov_focused_row(); return r ? r->lab : "(sub)"; }

int main(void)
{
    OvHooks h = { on_changed, on_remap, on_open, on_mission };
    const OvState *s;
    ov_test_clock(T);
    ov_init(&h);
    s = ov_state();

    /* closed: only the open button does anything */
    key(OV_DOWN); key(OV_OK); key(OV_TR); key(OV_BACK);
    CHECK(!ov_open() && n_changed == 0 && s->tab == 0 && s->focus == 0, "closed overlay reacted");
    key(OV_OPEN);
    CHECK(ov_open() && n_open == 1 && last_open == 1, "open: %d %d", ov_open(), n_open);

    /* Picture: HDR is off, so Paper white / Peak are skipped; Pulp style Off skips Pulp strength */
    key(OV_DOWN); key(OV_DOWN); key(OV_DOWN);
    CHECK(!strcmp(focus_lab(), "HDR"), "3 down: %s", focus_lab());
    key(OV_DOWN);
    CHECK(!strcmp(focus_lab(), "Pulp style"), "dependent rows not skipped: %s", focus_lab());
    key(OV_DOWN);
    CHECK(!strcmp(focus_lab(), "Texture filtering"), "pulp strength not skipped: %s", focus_lab());
    key(OV_UP); key(OV_UP);
    CHECK(!strcmp(focus_lab(), "HDR"), "up: %s", focus_lab());
    key(OV_OK);   /* HDR on */
    CHECK(ov_value(OV_S_HDR) == 1 && last_s == OV_S_HDR && last_v == 1, "toggle: %d", ov_value(OV_S_HDR));
    key(OV_DOWN);
    CHECK(!strcmp(focus_lab(), "Paper white"), "dependent row now enabled: %s", focus_lab());

    /* slider: step, clamp at max, Y = default */
    key(OV_RIGHT);
    CHECK(ov_value(OV_S_PAPER) == 210 && last_v == 210, "paper +1 step: %d", ov_value(OV_S_PAPER));
    for (int i = 0; i < 60; i++) key(OV_RIGHT);
    CHECK(ov_value(OV_S_PAPER) == 400, "clamp: %d", ov_value(OV_S_PAPER));
    key(OV_RESET);
    CHECK(ov_value(OV_S_PAPER) == 200, "reset: %d", ov_value(OV_S_PAPER));

    /* wrap: up from the first row goes to the last enabled row */
    while (s->focus) key(OV_UP);
    key(OV_UP);
    CHECK(!strcmp(focus_lab(), "HD texture pack"), "wrap up: %s", focus_lab());
    key(OV_DOWN);
    CHECK(s->focus == 0, "wrap down: %d", s->focus);

    /* list values clamp with left/right, cycle with A; Look is a segment */
    key(OV_LEFT);
    CHECK(ov_value(OV_S_LOOK) == 0, "look left -> classic");
    key(OV_LEFT);
    CHECK(ov_value(OV_S_LOOK) == 0, "look clamps");
    key(OV_OK);
    CHECK(ov_value(OV_S_LOOK) == 1, "A cycles");

    /* restart-only settings mark the change pending */
    ov_set_restart(OV_S_ASPECT, 1);
    key(OV_DOWN); key(OV_DOWN); key(OV_RIGHT);
    CHECK(ov_value(OV_S_ASPECT) == 3 && s->pending[OV_S_ASPECT], "aspect pending: %d %d", ov_value(OV_S_ASPECT), s->pending[OV_S_ASPECT]);

    /* tabs wrap both ways and land on the first row */
    key(OV_TL);
    CHECK(s->tab == 5 && s->focus == 0, "TL from Picture: tab %d", s->tab);
    key(OV_TR); key(OV_TR);
    CHECK(s->tab == 1 && s->focus == 0, "TR: tab %d", s->tab);

    /* remap: A opens the list, A starts the capture, a pad button binds it */
    key(OV_OK);
    CHECK(s->sub == OV_SUB_REMAP, "remap list");
    key(OV_DOWN);
    key(OV_OK);
    CHECK(ov_capturing() && s->capture == 1, "capture Xbox B");
    key(OV_BACK);   /* a pad's B is bindable: it does not cancel */
    CHECK(ov_capturing(), "pad B cancelled the capture");
    ov_capture("south");
    CHECK(!ov_capturing() && n_remap == 1 && !strcmp(last_ctl, "b") && !strcmp(last_src, "south") && s->bind[1] == 1,
          "bind: %d %s %s", n_remap, last_ctl, last_src);
    key(OV_RESET);
    CHECK(n_remap == 2 && !strcmp(last_src, "east") && s->bind[1] == 2, "remap default: %s", last_src);
    key(OV_OK);
    ov_test_clock(T); ov_press(OV_BACK, 1, OV_GLYPH_KB); ov_press(OV_BACK, 0, OV_GLYPH_KB);
    CHECK(!ov_capturing(), "keyboard Esc cancels");
    key(OV_OK);
    T += 5.5; ov_frame(T);
    CHECK(!ov_capturing(), "capture times out");
    ov_capture("west");
    CHECK(n_remap == 2, "capture after timeout bound");
    key(OV_BACK);
    CHECK(s->sub == OV_SUB_NONE && !strcmp(focus_lab(), "Remap buttons") && ov_open(), "B leaves the list: %s", focus_lab());

    /* Gameplay: mission select is unavailable (no hook data) and skipped */
    key(OV_TR); key(OV_TR);
    CHECK(s->tab == 3, "gameplay tab %d", s->tab);
    key(OV_DOWN);
    CHECK(!strcmp(focus_lab(), "Skip intro videos"), "unavailable row not skipped: %s", focus_lab());
    {
        static const char *const m[] = { "Mission 1", "Mission 2" };
        ov_set_missions(m, 2);
        key(OV_DOWN); key(OV_OK); key(OV_DOWN); key(OV_OK);
        CHECK(n_mission == 1 && !ov_open() && last_open == 0, "mission start closes: %d %d", n_mission, ov_open());
        key(OV_OPEN);
    }

    /* auto-repeat: held down 1 s = 1 + 1 + floor((1 - 0.38) / 0.09) = 8 moves on Audio's 5 rows */
    key(OV_TL); key(OV_TL);   /* to Picture... */
    while (s->tab != 2) key(OV_TR);
    ov_test_clock(T); ov_press(OV_DOWN, 1, OV_GLYPH_XBOX);
    for (double t = T; t <= T + 1.0001; t += 0.01) ov_frame(t);
    ov_press(OV_DOWN, 0, OV_GLYPH_XBOX);
    CHECK(s->focus == 8 % 5, "repeat: focus %d", s->focus);
    T += 1.1;

    /* the glyph follows the last device */
    ov_test_clock(T); ov_press(OV_DOWN, 1, OV_GLYPH_PS); ov_press(OV_DOWN, 0, OV_GLYPH_PS);
    CHECK(s->glyph == OV_GLYPH_PS, "glyph PS");

    /* B on the top level closes; the fade then ends and input is ignored again */
    key(OV_BACK);
    CHECK(!ov_open() && last_open == 0, "B closes");
    T += 1; ov_test_clock(T);
    CHECK(!ov_visible(), "faded out");
    {
        int c = n_changed;
        key(OV_RIGHT);
        CHECK(n_changed == c, "closed overlay changed a value");
    }
    printf(fails ? "OV_NAV_FAILED %d\n" : "OV_NAV_OK\n", fails);
    return fails != 0;
}
