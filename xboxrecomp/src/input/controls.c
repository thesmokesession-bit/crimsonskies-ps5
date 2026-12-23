/*
 * The player's control settings over SDL pads, keys and the mouse.
 * See controls.h; the file format is documented in controls.ini.
 */
#include "controls.h"
#ifdef CS_RENDERER_VK
int ov_game_blocks_input(void);   /* renderer-vk/overlay/overlay_game.c */
#endif
#include "keyboard.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The flight profile on top of keyboard.c's map: mouse and I/J/K/L (or the
 * keypad) fly on the left stick, W/S/A/D are the right stick, the mouse
 * buttons are the triggers. Parsed by the same reader as the file. */
static const char k_flight_keys[] =
    "[keyboard]\n"
    "a = Z, Space\n"
    "left_trigger = 1, Mouse2\n"
    "right_trigger = 3, Mouse1\n"
    "left_stick_up = I, Numpad8\n"
    "left_stick_down = K, Numpad2\n"
    "left_stick_left = J, Numpad4\n"
    "left_stick_right = L, Numpad6\n"
    "right_stick_up = W\n"
    "right_stick_down = S\n"
    "right_stick_left = A\n"
    "right_stick_right = D\n"
    "[joystick]\n"
    "enabled = 1\n"
    "deadzone = 5\n"
    "left_stick_x = axis0\n"
    "left_stick_y = axis1\n"
    "right_stick_x = axis2\n"
    "y = axis3 invert dz=10, button3\n"
    "b = axis3 dz=10, button2\n"
    "right_trigger = button0\n"
    "left_trigger = button1\n"
    "a = button4\n"
    "x = button5\n"
    "black = button6\n"
    "white = button7\n"
    "back = button8\n"
    "start = button9\n"
    "right_thumb = button10\n"
    "left_thumb = button11\n"
    "dpad_up = hat0_up\n"
    "dpad_down = hat0_down\n"
    "dpad_left = hat0_left\n"
    "dpad_right = hat0_right\n";

void xbox_InputControlsDefaults(ControlsConfig *c)
{
    memset(c, 0, sizeof *c);
    xbox_InputMap_PadMapDefaults(&c->pad);
    c->curve[0] = c->curve[1] = 1.0f;
    xbox_InputKeyboardBindings(&c->keys);
    xbox_InputControlsParse(c, k_flight_keys);
    c->keyboard = 1;
    c->mouse_stick = INPUT_STICK_LEFT;
    c->mouse_sens = 2.0f;
    c->mouse_return = 3.0f;
    c->rumble = 100;
}

/* ---- ini ------------------------------------------------------------------ */

static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = 0;
    return s;
}

static int stick_from_name(const char *v)
{
    if (!SDL_strcasecmp(v, "left"))  return INPUT_STICK_LEFT;
    if (!SDL_strcasecmp(v, "right")) return INPUT_STICK_RIGHT;
    if (!SDL_strcasecmp(v, "none"))  return INPUT_STICK_NONE;
    return -1;
}

static int pct(const char *v, int lo, int hi, uint8_t *out)
{
    char *end;
    long n = strtol(v, &end, 10);
    if (end == v || *end || n < lo || n > hi) return 0;
    *out = (uint8_t)n;
    return 1;
}

static int num(const char *v, double lo, double hi, float *out)
{
    char *end;
    double d = SDL_strtod(v, &end);
    if (end == v || *end || d < lo || d > hi) return 0;
    *out = (float)d;
    return 1;
}

/* ---- [joystick] bindings ------------------------------------------------------------- */

static const char *const k_axis_targets[] = {
    "left_stick_x", "left_stick_y", "right_stick_x", "right_stick_y",
};

int xbox_InputJoyTargetFromName(const char *name)
{
    int i = xbox_InputMap_ControlFromName(name);
    if (i >= 0) return i;
    for (i = 0; i < 4; i++)
        if (!SDL_strcasecmp(name, k_axis_targets[i])) return JOY_LSTICK_X + i;
    return -1;
}

/* "[N:]axisK" | "[N:]buttonK" | "[N:]hatK_up/_down/_left/_right" */
static int joy_source(JoyBind *b, const char *w)
{
    static const struct { const char *n; uint8_t m; } hats[] = {
        { "up", SDL_HAT_UP }, { "down", SDL_HAT_DOWN }, { "left", SDL_HAT_LEFT }, { "right", SDL_HAT_RIGHT },
    };
    unsigned idx;
    int used = 0, i;
    char dir[8];

    memset(b, 0, sizeof *b);
    b->deadzone = 255;                       /* the section's deadzone */
    if (w[0] >= '0' && w[0] < '0' + JOY_DEVICES && w[1] == ':') {
        b->dev = (uint8_t)(w[0] - '0');
        w += 2;
    }
    if (sscanf(w, "axis%u%n", &idx, &used) == 1 && !w[used] && idx < 256) b->kind = JOY_AXIS;
    else if (sscanf(w, "button%u%n", &idx, &used) == 1 && !w[used] && idx < 256) b->kind = JOY_BUTTON;
    else if (sscanf(w, "hat%u_%7[a-z]%n", &idx, dir, &used) == 2 && !w[used] && idx < 256) {
        for (i = 0; i < 4; i++)
            if (!strcmp(dir, hats[i].n)) b->hat = hats[i].m;
        if (!b->hat) return 0;
        b->kind = JOY_HAT;
    } else
        return 0;
    b->index = (uint8_t)idx;
    return 1;
}

/* One modifier word after a source: invert, dz=N (percent), curve=X. */
static int joy_modifier(JoyBind *b, const char *w)
{
    char *end;
    if (!SDL_strcasecmp(w, "invert")) { b->invert = 1; return 1; }
    if (!SDL_strncasecmp(w, "dz=", 3)) {
        long p = strtol(w + 3, &end, 10);
        if (end == w + 3 || *end || p < 0 || p > 95) return 0;
        b->deadzone = (uint8_t)p;
        return 1;
    }
    if (!SDL_strncasecmp(w, "curve=", 6)) {
        double d = SDL_strtod(w + 6, &end);
        if (end == w + 6 || *end || d < 0.2 || d > 5.0) return 0;
        b->curve = (float)d;
        return 1;
    }
    return 0;
}

/* "axis1 invert dz=5, 1:button3": comma separated sources, each a word and
 * its modifiers. "none" binds nothing. */
int xbox_InputJoyParse(JoyBind out[JOY_SOURCES], const char *v)
{
    JoyBind b[JOY_SOURCES];
    char buf[256], *seg, *next;
    int n = 0;

    if (strlen(v) >= sizeof buf) return -1;
    memset(b, 0, sizeof b);
    strcpy(buf, v);
    for (seg = buf; seg; seg = next) {
        char *w = seg;
        int first = 1;
        if ((next = strchr(seg, ',')) != NULL) *next++ = 0;
        for (;;) {
            size_t len;
            w += strspn(w, " \t");
            if (!*w) break;
            len = strcspn(w, " \t");
            if (w[len]) w[len++] = 0;
            if (first && !SDL_strcasecmp(w, "none") && n == 0 && !next) break;
            if (first ? (n == JOY_SOURCES || !joy_source(&b[n++], w)) : !joy_modifier(&b[n - 1], w))
                return -1;
            first = 0;
            w += len;
        }
        if (first && (next || n)) return -1;     /* an empty source */
    }
    memcpy(out, b, sizeof b);
    return 0;
}

/* One key = value in a section; 1 if accepted. */
static int apply(ControlsConfig *c, const char *sec, const char *k, const char *v)
{
    int n;
    uint8_t u8;

    if (!SDL_strcasecmp(sec, "pad")) {
        if ((n = xbox_InputMap_ControlFromName(k)) >= 0 && n < INPUT_PAD_CONTROL_COUNT) {
            int s = xbox_InputMap_SourceFromName(v);
            if (s < 0) return 0;
            c->pad.source[n] = (uint8_t)s;
            return 1;
        }
        if (!SDL_strcasecmp(k, "left_stick") || !SDL_strcasecmp(k, "right_stick")) {
            if ((n = stick_from_name(v)) < 0) return 0;
            *(k[0] == 'l' || k[0] == 'L' ? &c->pad.left_stick : &c->pad.right_stick) = (uint8_t)n;
            return 1;
        }
        if (!SDL_strcasecmp(k, "deadzone_left"))     return pct(v, 0, 95, &c->pad.deadzone_left);
        if (!SDL_strcasecmp(k, "deadzone_right"))    return pct(v, 0, 95, &c->pad.deadzone_right);
        if (!SDL_strcasecmp(k, "trigger_threshold")) return pct(v, 0, 95, &c->pad.trigger_threshold);
        if (!SDL_strcasecmp(k, "button_threshold"))  return pct(v, 1, 100, &c->pad.button_threshold);
        if (!SDL_strcasecmp(k, "curve_left"))        return num(v, 0.2, 5.0, &c->curve[0]);
        if (!SDL_strcasecmp(k, "curve_right"))       return num(v, 0.2, 5.0, &c->curve[1]);
        return 0;
    }
    if (!SDL_strcasecmp(sec, "keyboard")) {
        if (!SDL_strcasecmp(k, "enabled")) {
            if (!pct(v, 0, 1, &u8)) return 0;
            c->keyboard = u8;
            return 1;
        }
        if (!SDL_strcasecmp(k, "diagonal")) {
            if (!SDL_strcasecmp(v, "full"))  { c->keys.diagonal = INPUT_DIAGONAL_FULL;  return 1; }
            if (!SDL_strcasecmp(v, "round")) { c->keys.diagonal = INPUT_DIAGONAL_ROUND; return 1; }
            return 0;
        }
        if ((n = xbox_InputMap_ControlFromName(k)) < 0) return 0;
        return xbox_InputMap_BindingsParse(&c->keys, n, v) == 0;
    }
    if (!SDL_strcasecmp(sec, "mouse")) {
        if (!SDL_strcasecmp(k, "stick")) {
            if ((n = stick_from_name(v)) < 0) return 0;
            c->mouse_stick = n;
            return 1;
        }
        if (!SDL_strcasecmp(k, "sensitivity")) return num(v, 0.01, 100.0, &c->mouse_sens);
        if (!SDL_strcasecmp(k, "return"))      return num(v, 0.0, 100.0, &c->mouse_return);
        if (!SDL_strcasecmp(k, "invert_y")) {
            if (!pct(v, 0, 1, &u8)) return 0;
            c->mouse_invert_y = u8;
            return 1;
        }
        return 0;
    }
    if (!SDL_strcasecmp(sec, "joystick")) {
        if (!SDL_strcasecmp(k, "enabled")) {
            if (!pct(v, 0, 1, &u8)) return 0;
            c->joy_enabled = u8;
            return 1;
        }
        if (!SDL_strcasecmp(k, "deadzone")) return pct(v, 0, 95, &c->joy_deadzone);
        if (!SDL_strcasecmp(k, "device")) {     /* any, or up to four names/GUIDs */
            char buf[JOY_DEVICES * 64], *p = buf, *e;
            memset(c->joy_device, 0, sizeof c->joy_device);
            if (!SDL_strcasecmp(v, "any")) return 1;
            if (strlen(v) >= sizeof buf) return 0;
            strcpy(buf, v);
            for (n = 0; p; p = e, n++) {
                if ((e = strchr(p, ',')) != NULL) *e++ = 0;
                p = trim(p);
                if (n == JOY_DEVICES || !*p || strlen(p) >= sizeof c->joy_device[0]) return 0;
                strcpy(c->joy_device[n], p);
            }
            return 1;
        }
        if ((n = xbox_InputJoyTargetFromName(k)) < 0) return 0;
        return xbox_InputJoyParse(c->joy[n], v) == 0;
    }
    if (!SDL_strcasecmp(sec, "rumble") && !SDL_strcasecmp(k, "strength")) {
        if (!pct(v, 0, 100, &u8)) return 0;
        c->rumble = u8;
        return 1;
    }
    return 0;
}

int xbox_InputControlsParse(ControlsConfig *c, const char *text)
{
    char sec[32] = "";
    int bad = 0, lineno = 0;
    const char *p = text;

    while (*p) {
        size_t len = strcspn(p, "\n");
        char *line = (char *)malloc(len + 1), *s, *eq;
        if (!line) return bad + 1;
        memcpy(line, p, len);
        line[len] = 0;
        p += len + (p[len] == '\n');
        lineno++;
        s = line + strcspn(line, ";#");   /* comments */
        *s = 0;
        s = trim(line);
        if (*s == '[') {
            char *e = strchr(s, ']');
            if (e && e - s - 1 < (int)sizeof sec) {
                memcpy(sec, s + 1, (size_t)(e - s - 1));
                sec[e - s - 1] = 0;
            } else {
                bad++;
                fprintf(stderr, "  [INPUT] controls.ini:%d: bad section\n", lineno);
            }
        } else if (*s) {
            eq = strchr(s, '=');
            if (eq) *eq = 0;
            if (!eq || !apply(c, sec, trim(s), trim(eq + 1))) {
                bad++;
                fprintf(stderr, "  [INPUT] controls.ini:%d: ignored '%s' in [%s]\n",
                        lineno, trim(s), sec);
            }
        }
        free(line);
    }
    return bad;
}

int xbox_InputControlsLoad(ControlsConfig *c, const char *path)
{
    size_t size;
    char *text;
    int bad;

    xbox_InputControlsDefaults(c);
    text = (char *)SDL_LoadFile(path, &size);   /* NUL-terminated */
    if (!text)
        return -1;
    bad = xbox_InputControlsParse(c, text);
    SDL_free(text);
    return bad;
}

static ControlsConfig s_cfg;
static SDL_atomic_t s_loaded;
static SDL_SpinLock s_load_lock;

const ControlsConfig *xbox_InputControls(void)
{
    if (!SDL_AtomicGet(&s_loaded)) {
        SDL_AtomicLock(&s_load_lock);
        if (!SDL_AtomicGet(&s_loaded)) {
            const char *path = getenv("RECOMP_INPUT_CONFIG");
            int bad;
            if (!path || !*path)
                path = "controls.ini";
            bad = xbox_InputControlsLoad(&s_cfg, path);
            fprintf(stderr, bad < 0 ? "  [INPUT] %s not found: default controls\n"
                                    : "  [INPUT] controls from %s (%d lines ignored)\n",
                    path, bad);
            SDL_AtomicSet(&s_loaded, 1);
        }
        SDL_AtomicUnlock(&s_load_lock);
    }
    return &s_cfg;
}

/* ponytail: not atomic against a poll in flight; fine for start-up and tests. */
void xbox_InputControlsSet(const ControlsConfig *c)
{
    SDL_AtomicLock(&s_load_lock);
    s_cfg = *c;
    SDL_AtomicSet(&s_loaded, 1);
    SDL_AtomicUnlock(&s_load_lock);
}

/* ---- sticks --------------------------------------------------------------- */

void xbox_InputControlsCurve(SHORT *x, SHORT *y, float exponent)
{
    double r = sqrt((double)*x * *x + (double)*y * *y) / 32767.0, k;
    if (r <= 0.0 || exponent == 1.0f)
        return;
    if (r > 1.0) r = 1.0;
    k = pow(r, (double)exponent - 1.0);
    *x = (SHORT)lrint(*x * k);
    *y = (SHORT)lrint(*y * k);
}

/* InputSource -> SDL button. */
static const int8_t k_buttons[INPUT_SRC_LEFT_TRIGGER] = {
    [INPUT_SRC_NONE] = -1,
    [INPUT_SRC_SOUTH] = SDL_CONTROLLER_BUTTON_A, [INPUT_SRC_EAST] = SDL_CONTROLLER_BUTTON_B,
    [INPUT_SRC_WEST] = SDL_CONTROLLER_BUTTON_X,  [INPUT_SRC_NORTH] = SDL_CONTROLLER_BUTTON_Y,
    [INPUT_SRC_BACK] = SDL_CONTROLLER_BUTTON_BACK, [INPUT_SRC_GUIDE] = SDL_CONTROLLER_BUTTON_GUIDE,
    [INPUT_SRC_START] = SDL_CONTROLLER_BUTTON_START,
    [INPUT_SRC_LEFT_STICK_CLICK] = SDL_CONTROLLER_BUTTON_LEFTSTICK,
    [INPUT_SRC_RIGHT_STICK_CLICK] = SDL_CONTROLLER_BUTTON_RIGHTSTICK,
    [INPUT_SRC_LEFT_SHOULDER] = SDL_CONTROLLER_BUTTON_LEFTSHOULDER,
    [INPUT_SRC_RIGHT_SHOULDER] = SDL_CONTROLLER_BUTTON_RIGHTSHOULDER,
    [INPUT_SRC_DPAD_UP] = SDL_CONTROLLER_BUTTON_DPAD_UP, [INPUT_SRC_DPAD_DOWN] = SDL_CONTROLLER_BUTTON_DPAD_DOWN,
    [INPUT_SRC_DPAD_LEFT] = SDL_CONTROLLER_BUTTON_DPAD_LEFT, [INPUT_SRC_DPAD_RIGHT] = SDL_CONTROLLER_BUTTON_DPAD_RIGHT,
    [INPUT_SRC_MISC1] = SDL_CONTROLLER_BUTTON_MISC1, [INPUT_SRC_TOUCHPAD] = SDL_CONTROLLER_BUTTON_TOUCHPAD,
    [INPUT_SRC_PADDLE1] = SDL_CONTROLLER_BUTTON_PADDLE1, [INPUT_SRC_PADDLE2] = SDL_CONTROLLER_BUTTON_PADDLE2,
    [INPUT_SRC_PADDLE3] = SDL_CONTROLLER_BUTTON_PADDLE3, [INPUT_SRC_PADDLE4] = SDL_CONTROLLER_BUTTON_PADDLE4,
};

static int16_t pos(int v) { return (int16_t)(v > 0 ? (v > 32767 ? 32767 : v) : 0); }
static int16_t flip(int v) { return (int16_t)(v <= -32767 ? 32767 : -v); }

void xbox_InputControlsPad(SDL_GameController *gc, XBOX_GAMEPAD *out)
{
    const ControlsConfig *c = xbox_InputControls();
    InputRaw raw;
    int i;

    memset(&raw, 0, sizeof raw);
    for (i = INPUT_SRC_SOUTH; i < INPUT_SRC_LEFT_TRIGGER; i++)
        raw.src[i] = SDL_GameControllerGetButton(gc, (SDL_GameControllerButton)k_buttons[i]) ? 32767 : 0;
    raw.src[INPUT_SRC_LEFT_TRIGGER]  = pos(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERLEFT));
    raw.src[INPUT_SRC_RIGHT_TRIGGER] = pos(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERRIGHT));
    /* SDL's Y points down, the Xbox's up; centre stays 0, -32768 clamps. */
    raw.lx = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTX);
    raw.ly = flip(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTY));
    raw.rx = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTX);
    raw.ry = flip(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTY));
    raw.src[INPUT_SRC_LSTICK_UP] = pos(raw.ly);    raw.src[INPUT_SRC_LSTICK_DOWN] = pos(-raw.ly);
    raw.src[INPUT_SRC_LSTICK_LEFT] = pos(-raw.lx); raw.src[INPUT_SRC_LSTICK_RIGHT] = pos(raw.lx);
    raw.src[INPUT_SRC_RSTICK_UP] = pos(raw.ry);    raw.src[INPUT_SRC_RSTICK_DOWN] = pos(-raw.ry);
    raw.src[INPUT_SRC_RSTICK_LEFT] = pos(-raw.rx); raw.src[INPUT_SRC_RSTICK_RIGHT] = pos(raw.rx);

    xbox_InputMap_PadMap(&c->pad, &raw, out);
    /* A/B/X/Y/Black/White are pressure buttons on the Xbox: one bound to a
     * trigger or a stick direction keeps that travel instead of 255. */
    for (i = 0; i < 6; i++) {
        int s = c->pad.source[INPUT_A + i];
        if (out->bAnalogButtons[XBOX_BUTTON_A + i] && s >= INPUT_SRC_LEFT_TRIGGER)
            out->bAnalogButtons[XBOX_BUTTON_A + i] = (BYTE)(raw.src[s] >> 7);
    }
    xbox_InputControlsCurve(&out->sThumbLX, &out->sThumbLY, c->curve[0]);
    xbox_InputControlsCurve(&out->sThumbRX, &out->sThumbRY, c->curve[1]);
#ifdef CS_RENDERER_VK
    if (ov_game_blocks_input()) memset(out, 0, sizeof *out);   /* the settings menu has the pad */
#endif
}

int xbox_InputControlsRumble(SDL_GameController *gc, const XBOX_VIBRATION *v)
{
    int s = xbox_InputControls()->rumble;
    /* SDL rumble needs a duration; the title re-sends while it wants it. */
    return SDL_GameControllerRumble(gc, (Uint16)((unsigned)v->wLeftMotorSpeed * s / 100),
                                    (Uint16)((unsigned)v->wRightMotorSpeed * s / 100), 1000);
}

/* ---- keyboard and mouse --------------------------------------------------- */

/* Mouse counts since the last poll, added on the window's thread. */
static SDL_atomic_t s_mdx, s_mdy;
static double s_mx, s_my;        /* the mouse stick, -1..1, poll side only */
static Uint64 s_mlast;

void xbox_InputControlsSdlEvent(const union SDL_Event *ev)
{
    const ControlsConfig *c = xbox_InputControls();

    if (!c->keyboard || c->mouse_stick == INPUT_STICK_NONE)
        return;
    switch (ev->type) {
    case SDL_MOUSEMOTION:
        SDL_AtomicAdd(&s_mdx, ev->motion.xrel);
        SDL_AtomicAdd(&s_mdy, ev->motion.yrel);
        return;
    case SDL_MOUSEBUTTONDOWN:
        /* A click in the window grabs the mouse for steering; losing the
         * focus (Cmd-Tab, Alt-Tab) gives it back, which SDL does itself. */
        if (!SDL_GetRelativeMouseMode())
            SDL_SetRelativeMouseMode(SDL_TRUE);
        return;
    }
}

static void mouse_stick(const ControlsConfig *c, XBOX_GAMEPAD *g)
{
    Uint64 now = SDL_GetTicks64();
    double dt = s_mlast ? (now - s_mlast) / 1000.0 : 0.0, k;
    int dx = SDL_AtomicSet(&s_mdx, 0), dy = SDL_AtomicSet(&s_mdy, 0);
    XBOX_GAMEPAD m;

    s_mlast = now;
    if (dt > 0.1) dt = 0.1;
    k = exp(-c->mouse_return * dt);       /* springs back like a stick */
    s_mx = s_mx * k + dx * c->mouse_sens / 1000.0;
    s_my = s_my * k + (c->mouse_invert_y ? dy : -dy) * c->mouse_sens / 1000.0;
    if (s_mx > 1) s_mx = 1; else if (s_mx < -1) s_mx = -1;
    if (s_my > 1) s_my = 1; else if (s_my < -1) s_my = -1;

    memset(&m, 0, sizeof m);
    if (c->mouse_stick == INPUT_STICK_LEFT) {
        m.sThumbLX = (SHORT)lrint(s_mx * 32767); m.sThumbLY = (SHORT)lrint(s_my * 32767);
    } else if (c->mouse_stick == INPUT_STICK_RIGHT) {
        m.sThumbRX = (SHORT)lrint(s_mx * 32767); m.sThumbRY = (SHORT)lrint(s_my * 32767);
    }
    xbox_InputMap_PadMerge(g, &m);
}

int xbox_InputControlsKeyboard(XBOX_INPUT_STATE *out)
{
    static DWORD packet;
    const ControlsConfig *c = xbox_InputControls();
    const char *env = getenv("RECOMP_KEYBOARD");
    uint8_t down[INPUT_KEY_COUNT];
    int vk;

    if (env && *env ? *env == '0' : !c->keyboard)
        return 0;
    for (vk = 0; vk < INPUT_KEY_COUNT; vk++)
        down[vk] = (uint8_t)xbox_FramebufferKeyDown(vk);
    memset(out, 0, sizeof *out);
    xbox_InputMap_KeysResolve(&c->keys, down, &out->Gamepad);
    if (c->mouse_stick != INPUT_STICK_NONE)
        mouse_stick(c, &out->Gamepad);
#ifdef CS_RENDERER_VK
    if (ov_game_blocks_input()) memset(&out->Gamepad, 0, sizeof out->Gamepad);
#endif
    out->dwPacketNumber = ++packet;   /* the title looks for edges */
    return 1;
}
