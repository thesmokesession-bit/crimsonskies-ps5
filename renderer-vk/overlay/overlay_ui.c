/* overlay_ui.c - the overlay's settings model and controller-first
 * navigation (mirrors phase10-premium/overlay-mockup.html's script). No
 * Vulkan here: tests/ov_nav_test.c drives it directly. */
#include "overlay_ui.h"
#include <string.h>
#include <stdio.h>
#include <time.h>

/* ── the model ── */
static const char *const o_look[] = { "Classic", "Remastered" };
static const char *const o_render[] = { "Original (640 x 480)", "Half display", "Three quarters", "Match display" };
static const char *const o_aspect[] = { "Match screen", "4:3 original", "16:9 widescreen", "21:9 ultrawide", "32:9 super ultrawide" };
static const char *const o_pulp[] = { "Off", "Matinee", "Two-strip colour", "Newsreel" };
static const char *const o_filter[] = { "Bilinear", "Trilinear", "Anisotropic 4x", "Anisotropic 8x", "Anisotropic 16x" };
static const char *const o_curve[] = { "Linear", "Smooth", "Aggressive" };
static const char *const o_onoff[] = { "Off", "On" };

#define SEG(l, s, o, d, ds)  { l, R_SEG, s, o, (int)(sizeof o / sizeof *o), 0, 0, 0, NULL, -1, d, ds, NULL }
#define SEL(l, s, o, d, ds)  { l, R_SEL, s, o, (int)(sizeof o / sizeof *o), 0, 0, 0, NULL, -1, d, ds, NULL }
#define TOG(l, s, d, ds)     { l, R_TOG, s, NULL, 0, 0, 1, 1, NULL, -1, d, ds, NULL }
#define SL(l, s, a, b, st, u, dp, d, ds) { l, R_SL, s, NULL, 0, a, b, st, u, dp, d, ds, NULL }
#define ACT(l, s, ds)        { l, R_ACT, s, NULL, 0, 0, 0, 0, NULL, -1, 0, ds, NULL }

static const OvRow k_picture[] = {
    SEG("Look", OV_S_LOOK, o_look, 1, "Classic draws the game as the original console did. Remastered turns on every upgrade below."),
    SEL("Render resolution", OV_S_RENDER, o_render, 3, "How sharp the 3D image is drawn. Match display renders at your screen's full size."),
    SEL("Aspect ratio", OV_S_ASPECT, o_aspect, 2, "Widens the view without stretching. Menus stay at their original shape."),
    TOG("HDR", OV_S_HDR, 0, "High dynamic range output for HDR displays. Needs HDR turned on in the system settings."),
    SL("Paper white", OV_S_PAPER, 80, 400, 10, " nits", OV_S_HDR, 200, "Brightness of menus and white surfaces. Raise it in a bright room."),
    SL("Peak brightness", OV_S_PEAK, 400, 2000, 50, " nits", OV_S_HDR, 1000, "Set this to your display's peak so sun glints and tracers don't clip."),
    SEL("Pulp style", OV_S_PULP, o_pulp, 0, "Grades the picture like a 1930s film print: warm grain, soft halation, inked shadows."),
    SL("Pulp strength", OV_S_PULP_STR, 0, 100, 5, "%", OV_S_PULP, 60, "How strong the film look is. Lower values keep colours close to the original."),
    SEL("Texture filtering", OV_S_FILTER, o_filter, 4, "Keeps ground and cloud textures crisp at shallow angles."),
    TOG("HD texture pack", OV_S_HDPACK, 1, "Replaces textures with the high-resolution pack when it is installed."),
};
static const OvRow k_controls[] = {
    ACT("Remap buttons", OV_S_REMAP, "Choose an Xbox control, then press the button you want for it. Saved to controls.ini."),
    SL("Stick deadzone", OV_S_DEADZONE, 0, 30, 1, "%", -1, 15, "Ignore small stick movement. Raise it if the plane drifts on its own."),
    SEL("Response curve", OV_S_CURVE, o_curve, 0, "Smooth gives fine aim near the centre and full turns at the edge."),
    TOG("Rumble", OV_S_RUMBLE, 1, "Controller vibration for gunfire, hits and engine strain."),
    SL("Rumble strength", OV_S_RUMBLE_STR, 0, 100, 5, "%", OV_S_RUMBLE, 100, "How hard the controller shakes."),
    SEL("Flight stick", OV_S_FLIGHTSTICK, o_onoff, 1, "Uses a connected flight stick and throttle when one is found."),
};
static const OvRow k_audio[] = {
    SL("Master volume", OV_S_VOL_MASTER, 0, 100, 5, "%", -1, 100, "Overall loudness of the game."),
    SL("Music", OV_S_VOL_MUSIC, 0, 100, 5, "%", -1, 100, "The score and menu music."),
    SL("Effects", OV_S_VOL_SFX, 0, 100, 5, "%", -1, 100, "Engines, guns, explosions and the world around you."),
    SL("Voice", OV_S_VOL_VOICE, 0, 100, 5, "%", -1, 100, "Dialogue and radio chatter."),
    TOG("3D headphone audio", OV_S_HRTF, 0, "Places sounds above, below and behind you on stereo headphones."),
};
static const OvRow k_gameplay[] = {
    TOG("Skip intro videos", OV_S_SKIP_INTROS, 1, "Goes straight to the title screen when the game starts."),
    ACT("Mission select", OV_S_MISSIONS, "Start from any mission. Your saved progress is not changed."),
};
#define PAGE(l, m, ...) { l, R_PAGE, -1, NULL, 0, 0, 0, 0, NULL, -1, 0, m, (const char *const[]){ __VA_ARGS__, NULL } }
static const OvRow k_codex[] = {
    PAGE("The fractured continent", "Placeholder page 1",
         "Placeholder lore. A short history of how the old nation split into rival states and why the skies became the only roads worth travelling.",
         "Final text is written for the remaster and does not reuse the game's own copy."),
    PAGE("Life aboard an airship", "Placeholder page 2",
         "Placeholder lore. Galleys, gun decks and the hangar hook that catches returning fighters in mid-air.",
         "Pages unlock as you play."),
    PAGE("The pirate code", "Placeholder page 3",
         "Placeholder lore. Shares of the take, rules for parley, and what happens to a crew member who breaks them."),
    PAGE("Aircraft of the era", "Placeholder page 4",
         "Placeholder lore. Pusher props, twin booms and the improvised weapons bolted onto them."),
    PAGE("Rivals and rogues", "Placeholder page 5",
         "Placeholder lore. The gangs, militias and private navies that share the sky."),
};
/* alias names only, never a real name. One PAGE per line; a role page is
   PAGE("Role", "Remaster credits", "Alias", ...). */
static const OvRow k_credits[] = {
    PAGE("Crimson Skies", "High Road to Revenge", "FASA Studio", "Microsoft Game Studios"),
    PAGE("The remaster", "Remaster by", "Perfect Eye"),
};
#define T(n, r, rd) { n, r, (int)(sizeof r / sizeof *r), rd }
OvTab ov_tabs[OV_NTABS] = {
    T("Picture", k_picture, 0), T("Controls", k_controls, 0), T("Audio", k_audio, 0),
    T("Gameplay", k_gameplay, 0), T("Codex", k_codex, 1), T("Credits", k_credits, 1),
};

const char *const ov_ctrl_name[OV_NCTRL] = { "a", "b", "x", "y", "black", "white", "left_trigger",
    "right_trigger", "start", "back", "left_thumb", "right_thumb" };
const char *const ov_ctrl_label[OV_NCTRL] = { "Xbox A", "Xbox B", "Xbox X", "Xbox Y", "Black", "White",
    "Left trigger", "Right trigger", "Start", "Back", "Left stick click", "Right stick click" };
const char *const ov_src_name[OV_NSRC] = { "none", "south", "east", "west", "north", "back", "guide",
    "start", "left_stick_click", "right_stick_click", "left_shoulder", "right_shoulder", "dpad_up",
    "dpad_down", "dpad_left", "dpad_right", "misc1", "touchpad", "paddle1", "paddle2", "paddle3",
    "paddle4", "left_trigger", "right_trigger", "left_stick_up", "left_stick_down", "left_stick_left",
    "left_stick_right", "right_stick_up", "right_stick_down", "right_stick_left", "right_stick_right", "" };
/* controls.ini's shipped [pad]: a=south b=east x=west y=north black=right_shoulder white=left_shoulder ... */
const int ov_ctrl_default[OV_NCTRL] = { 1, 2, 3, 4, 11, 10, 22, 23, 7, 5, 8, 9 };
static const char *const k_src_xbox[OV_NSRC] = { "None", "A", "B", "X", "Y", "View", "Guide", "Menu", "LS",
    "RS", "LB", "RB", "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Share", "Touchpad",
    "Paddle 1", "Paddle 2", "Paddle 3", "Paddle 4", "LT", "RT", "Left stick up", "Left stick down",
    "Left stick left", "Left stick right", "Right stick up", "Right stick down", "Right stick left",
    "Right stick right", "" };
static const char *const k_src_ps[OV_NSRC] = { "None", "Cross", "Circle", "Square", "Triangle", "Create",
    "PS", "Options", "L3", "R3", "L1", "R1", "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Mic",
    "Touchpad", "Paddle 1", "Paddle 2", "Paddle 3", "Paddle 4", "L2", "R2", "Left stick up",
    "Left stick down", "Left stick left", "Left stick right", "Right stick up", "Right stick down",
    "Right stick left", "Right stick right", "" };

const char *ov_src_label(int src, OvGlyphs g)
{
    if (src < 0 || src >= OV_NSRC - 1) return "?";
    return g == OV_GLYPH_PS ? k_src_ps[src] : k_src_xbox[src];
}

/* ── state ── */
static OvState g;
static OvHooks hk;
static double s_test_clock = -1;

const OvState *ov_state(void) { return &g; }
void ov_set_codex(const OvRow *rows, int n)
{
    if (!rows || n <= 0) return;
    ov_tabs[4].rows = rows; ov_tabs[4].n = n;
    if (g.tab == 4 && g.focus >= n) g.focus = 0;
}
void ov_test_clock(double t) { s_test_clock = t; }
double ov_clock(void)
{
    struct timespec ts;
    if (s_test_clock >= 0) return s_test_clock;
#ifdef __PROSPERO__
    clock_gettime(CLOCK_MONOTONIC, &ts);   /* the console's libc has no timespec_get */
#else
    timespec_get(&ts, TIME_UTC);   /* C11, MSVC too; ponytail: wall clock, a clock step skews one fade */
#endif
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* eases: 0 ease-out (cubic-bezier(.22,1,.36,1) ~ quint out), 1 settle (back out, the needle/knob overshoot) */
float ov_tw(const OvTween *t, double now)
{
    double u = t->dur > 0 ? (now - t->t0) / t->dur : 1;
    if (u >= 1) return t->b;
    if (u <= 0) return t->a;
    if (t->ease == 1) { const double c = 1.45, c3 = c + 1; double v = u - 1; u = 1 + c3 * v * v * v + c * v * v; }
    else { double v = 1 - u; u = 1 - v * v * v * v * v; }
    return (float)(t->a + (t->b - t->a) * u);
}
static void tw(OvTween *t, float to, float dur, int ease)
{
    if (t->b == to && t->dur) return;
    t->a = ov_tw(t, g.now); t->b = to; t->t0 = g.now; t->dur = dur; t->ease = ease;
}
static void tw_jump(OvTween *t, float v) { t->a = t->b = v; t->dur = 0; }

static const OvRow *find_row(int s)
{
    for (int i = 0; i < OV_NTABS; i++)
        for (int j = 0; j < ov_tabs[i].n; j++)
            if (ov_tabs[i].rows[j].s == s) return &ov_tabs[i].rows[j];
    return NULL;
}

void ov_init(const OvHooks *h)
{
    memset(&g, 0, sizeof g);
    memset(&hk, 0, sizeof hk);
    if (h) hk = *h;
    g.capture = -1;
    g.glyph = OV_GLYPH_XBOX;
    for (int s = 0; s < OV_S_COUNT; s++) {
        const OvRow *r = find_row(s);
        g.val[s] = r ? r->def : 0;
        g.avail[s] = 1;
        tw_jump(&g.knob[s], (float)g.val[s]);
    }
    for (int i = 0; i < OV_NCTRL; i++) g.bind[i] = ov_ctrl_default[i];
    g.avail[OV_S_MISSIONS] = 0;   /* until ov_set_missions with a mission_start hook */
    tw_jump(&g.needle, -1);
}

void ov_load(OvSetting s, int v) { if ((unsigned)s < OV_S_COUNT) { g.val[s] = v; tw_jump(&g.knob[s], (float)v); } }
int  ov_value(OvSetting s) { return (unsigned)s < OV_S_COUNT ? g.val[s] : 0; }
void ov_set_available(OvSetting s, int on) { if ((unsigned)s < OV_S_COUNT) g.avail[s] = on; }
void ov_set_restart(OvSetting s, int on) { if ((unsigned)s < OV_S_COUNT) g.restart[s] = on; }
void ov_set_display(uint32_t w, uint32_t h) { g.disp_w = w; g.disp_h = h; }
void ov_set_missions(const char *const *names, int n)
{
    g.nmissions = n > OV_MAXMISSIONS ? OV_MAXMISSIONS : n;
    for (int i = 0; i < g.nmissions; i++) g.missions[i] = names[i];
    g.avail[OV_S_MISSIONS] = g.nmissions > 0 && hk.mission_start;
}
static int src_index(const char *name)
{
    for (int i = 0; i < OV_NSRC - 1; i++) if (!strcmp(ov_src_name[i], name)) return i;
    return -1;
}
void ov_load_binding(const char *control, const char *source)
{
    int s = src_index(source);
    for (int i = 0; i < OV_NCTRL; i++)
        if (!strcmp(ov_ctrl_name[i], control) && s >= 0) g.bind[i] = s;
}

int ov_row_enabled(const OvRow *r)
{
    if (r->kind == R_PAGE) return 1;
    if (!g.avail[r->s]) return 0;
#ifdef OV_NEG_NO_SKIP   /* negative control: dependent rows never disabled */
    return 1;
#endif
    return r->dep < 0 || g.val[r->dep] != 0;
}
static const OvTab *tab(void) { return &ov_tabs[g.tab]; }
const OvRow *ov_focused_row(void) { return g.sub ? NULL : &tab()->rows[g.focus]; }
int ov_rows(void)
{
    if (g.sub == OV_SUB_REMAP) return OV_NCTRL + 1;
    if (g.sub == OV_SUB_MISSIONS) return g.nmissions + 1;
    return tab()->n;
}
int ov_sub_first(void)
{
    int n = ov_rows() - 1, f = g.subfocus - OV_SUB_VISIBLE / 2;
    if (f > n - OV_SUB_VISIBLE) f = n - OV_SUB_VISIBLE;
    return f < 0 ? 0 : f;
}
int ov_focus_index(void) { return g.sub ? g.subfocus - ov_sub_first() + 1 : g.focus; }

const char *ov_value_text(const OvRow *r, char *buf, int n)
{
    int v = g.val[r->s];
    if (r->kind == R_SL) { snprintf(buf, (size_t)n, "%d%s", v, r->unit); return buf; }
    if (r->kind == R_TOG) return v ? "On" : "Off";
    if (r->s == OV_S_RENDER && g.disp_w && v > 0) {   /* 2/4, 3/4, 4/4 of the display */
        snprintf(buf, (size_t)n, "%u x %u", (g.disp_w * (uint32_t)(v + 1) / 4) & ~1u, (g.disp_h * (uint32_t)(v + 1) / 4) & ~1u);
        return buf;
    }
    if (r->opts && v >= 0 && v < r->nopts) return r->opts[v];
    if (r->kind == R_ACT) return r->s == OV_S_REMAP ? "Edit" : g.avail[r->s] ? "Open" : "Not available yet";
    return "";
}

float ov_needle_target(void)
{
    const OvRow *r;
    if (g.sub) return g.sub == OV_SUB_REMAP ? (float)g.subfocus / (OV_NCTRL - 1)
                                            : (g.nmissions > 1 ? (float)g.subfocus / (g.nmissions - 1) : 0);
    r = ov_focused_row();
    if (!r || r->kind == R_PAGE || r->kind == R_ACT) return -1;
    if (r->kind == R_SL) return (float)(g.val[r->s] - r->min) / (float)(r->max - r->min);
    if (r->kind == R_TOG) return (float)g.val[r->s];
    return r->nopts > 1 ? (float)g.val[r->s] / (float)(r->nopts - 1) : 0;
}

/* ── animation targets follow the state ── */
static void retarget(void)
{
    tw(&g.focus_y, (float)ov_focus_index(), 0.26f, 0);
    tw(&g.needle, ov_needle_target(), 0.55f, 1);
    /* ink: overlay_draw measures the tab; it animates by tab index */
    tw(&g.ink_x, (float)g.tab, 0.34f, 0);
}

static void set_value(int s, int v)
{
    if (v == g.val[s]) return;
    g.val[s] = v;
    tw(&g.knob[s], (float)v, 0.28f, 1);
    if (g.restart[s]) g.pending[s] = 1;
    if (hk.changed) hk.changed((OvSetting)s, v);
}

static void move(int d)
{
    if (g.sub) { int n = ov_rows() - 1; g.subfocus = (g.subfocus + d + n) % n; return; }
    const OvTab *t = tab();
    int i = g.focus;
    for (int k = 0; k < t->n; k++) {
        i = (i + d + t->n) % t->n;
        if (ov_row_enabled(&t->rows[i])) break;
    }
    g.focus = i;
}
static void first_enabled(void)
{
    g.focus = 0;
    if (!ov_row_enabled(&tab()->rows[0])) move(1);
}

static void adjust(int d)
{
    const OvRow *r = ov_focused_row();
    int v;
    if (!r || r->kind == R_PAGE || r->kind == R_ACT || !ov_row_enabled(r)) return;
    v = g.val[r->s];
    if (r->kind == R_SL) { v += d * r->step; if (v < r->min) v = r->min; if (v > r->max) v = r->max; }
    else if (r->kind == R_TOG) v = d > 0;
    else { v += d; if (v < 0) v = 0; if (v > r->nopts - 1) v = r->nopts - 1; }
    set_value(r->s, v);
}

void ov_set_open(int open)
{
    open = !!open;
    if (open == g.open) return;
    g.now = ov_clock();
    g.open = open;
    if (open) { g.sub = OV_SUB_NONE; g.capture = -1; if (!ov_row_enabled(&tab()->rows[g.focus])) first_enabled();
                tw_jump(&g.focus_y, (float)ov_focus_index()); tw_jump(&g.ink_x, (float)g.tab);
                tw_jump(&g.needle, -1); }
    else g.close_t0 = g.now;
    tw(&g.fade, (float)open, open ? 0.32f : 0.26f, 0);
    if (hk.opened) hk.opened(open);
    retarget();
}
int ov_open(void) { return g.open; }
int ov_visible(void) { return g.open || ov_tw(&g.fade, ov_clock()) > 0.0f; }
int ov_capturing(void) { return g.open && g.capture >= 0; }

void ov_capture(const char *source)
{
    int s = src_index(source);
    if (!ov_capturing() || s < 0) return;
    g.bind[g.capture] = s;
    if (hk.remapped) hk.remapped(ov_ctrl_name[g.capture], ov_src_name[s]);
    g.capture = -1;
    tw_jump(&g.pulse, 1); tw(&g.pulse, 0, 0.32f, 0);
}

static void press(OvButton b)
{
    const OvRow *r;
    if (!g.open) { if (b == OV_OPEN) ov_set_open(1); return; }
    if (g.capture >= 0) {              /* pad buttons bind through ov_capture */
        if ((b == OV_BACK && g.glyph == OV_GLYPH_KB) || b == OV_OPEN) g.capture = -1;
        return;
    }
    switch (b) {
    case OV_UP: move(-1); break;
    case OV_DOWN: move(1); break;
    case OV_LEFT: adjust(-1); break;
    case OV_RIGHT: adjust(1); break;
    case OV_TL: case OV_TR:
        g.sub = OV_SUB_NONE;
        g.tab = (g.tab + (b == OV_TR ? 1 : -1) + OV_NTABS) % OV_NTABS;
        first_enabled();
        tw_jump(&g.focus_y, (float)g.focus);
        break;
    case OV_RESET:
        if (g.sub == OV_SUB_REMAP) {
            int c = g.subfocus;
            if (g.bind[c] != ov_ctrl_default[c]) {
                g.bind[c] = ov_ctrl_default[c];
                if (hk.remapped) hk.remapped(ov_ctrl_name[c], ov_src_name[g.bind[c]]);
            }
        } else if (!g.sub && (r = ov_focused_row()) && r->kind != R_PAGE && r->kind != R_ACT && ov_row_enabled(r))
            set_value(r->s, r->def);
        break;
    case OV_OK:
        tw_jump(&g.pulse, 1); tw(&g.pulse, 0, 0.32f, 0);
        if (g.sub == OV_SUB_REMAP) { g.capture = g.subfocus; g.capture_t0 = g.now; break; }
        if (g.sub == OV_SUB_MISSIONS) {
            if (hk.mission_start && hk.mission_start(g.subfocus) == 0) ov_set_open(0);
            break;
        }
        r = ov_focused_row();
        if (!r || r->kind == R_PAGE || !ov_row_enabled(r)) break;
        if (r->kind == R_ACT) { g.sub = r->s == OV_S_REMAP ? OV_SUB_REMAP : OV_SUB_MISSIONS; g.subfocus = 0;
                                tw_jump(&g.focus_y, 1); }
        else if (r->kind == R_TOG) set_value(r->s, !g.val[r->s]);
        else if (r->kind == R_SEL || r->kind == R_SEG) set_value(r->s, (g.val[r->s] + 1) % r->nopts);
        break;
    case OV_BACK:
        if (g.sub) { int s = g.sub == OV_SUB_REMAP ? OV_S_REMAP : OV_S_MISSIONS;
                     g.sub = OV_SUB_NONE; for (int i = 0; i < tab()->n; i++) if (tab()->rows[i].s == s) g.focus = i;
                     tw_jump(&g.focus_y, (float)g.focus); }
        else ov_set_open(0);
        break;
    case OV_OPEN: ov_set_open(0); break;
    default: break;
    }
}

void ov_press(OvButton b, int down, OvGlyphs dev)
{
    if ((unsigned)b >= OV_NBUTTONS) return;
    g.now = ov_clock();
    if (!down) { g.held[b] = 0; return; }
    g.glyph = dev;   /* the open press too (PS5 touchpad): the first frame shows this device's glyphs */
    if (g.held[b]) return;   /* key repeat from the OS: ours does it */
    g.held[b] = 1;
    g.rep_at[b] = g.now + 0.38;
    press(b);
    retarget();
}

void ov_frame(double now)
{
    g.now = now;
    if (g.open && g.capture >= 0 && now - g.capture_t0 > 5.0) g.capture = -1;
    for (int b = OV_UP; b <= OV_RIGHT; b++)
        if (g.held[b] && g.open && now >= g.rep_at[b]) { g.rep_at[b] = now + 0.09; press((OvButton)b); retarget(); }
}
