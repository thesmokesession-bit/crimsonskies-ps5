/*
 * Flight sticks, throttles and rudder pedals (HOTAS) through SDL's joystick
 * API, merged onto the pad on port 0 like the keyboard. The settings are the
 * [joystick] section of controls.ini, parsed in controls.c; see controls.h.
 *
 * SDL game controllers (pads) are left to the pad path: with "device = any"
 * only joysticks SDL has no pad mapping for are opened here. A device named
 * in "device =" is opened whatever it is.
 */
#include "controls.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- devices -------------------------------------------------------------- */

static SDL_Joystick *s_dev[JOY_DEVICES];
static int s_count = -1;

static int matches(int i, const char *want)
{
    char guid[33];
    const char *name = SDL_JoystickNameForIndex(i);
    size_t n = strlen(want), k;

    SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(i), guid, sizeof guid);
    if (n == 32 && !SDL_strcasecmp(want, guid)) return 1;
    if (!name) return 0;
    for (k = 0; name[k]; k++)                      /* case-blind substring */
        if (!SDL_strncasecmp(name + k, want, n)) return 1;
    return 0;
}

/* Open the joysticks the settings name; again whenever one comes or goes. */
static void refresh(const ControlsConfig *c)
{
    int n = SDL_NumJoysticks(), i, k, gone = 0;
    char guid[33];

    static char want[JOY_DEVICES][64];

    for (k = 0; k < JOY_DEVICES; k++)
        gone |= s_dev[k] && !SDL_JoystickGetAttached(s_dev[k]);
    if (n == s_count && !gone && !memcmp(want, c->joy_device, sizeof want))
        return;
    s_count = n;
    memcpy(want, c->joy_device, sizeof want);
    for (k = 0; k < JOY_DEVICES; k++)
        if (s_dev[k]) { SDL_JoystickClose(s_dev[k]); s_dev[k] = NULL; }
    if (!c->joy_device[0][0]) {                   /* any: every non-pad joystick */
        for (i = 0, k = 0; i < n && k < JOY_DEVICES; i++)
            if (!SDL_IsGameController(i) && (s_dev[k] = SDL_JoystickOpen(i)) != NULL) k++;
    } else {
        for (k = 0; k < JOY_DEVICES && c->joy_device[k][0]; k++)
            for (i = 0; i < n && !s_dev[k]; i++)
                if (matches(i, c->joy_device[k]))
                    s_dev[k] = SDL_JoystickOpen(i);
    }
    for (k = 0; k < JOY_DEVICES; k++)
        if (s_dev[k]) {
            SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(s_dev[k]), guid, sizeof guid);
            fprintf(stderr, "  [INPUT] joystick %d: %s (guid %s, %d axes, %d buttons, %d hats)\n",
                    k, SDL_JoystickName(s_dev[k]), guid, SDL_JoystickNumAxes(s_dev[k]),
                    SDL_JoystickNumButtons(s_dev[k]), SDL_JoystickNumHats(s_dev[k]));
        }
}

/* Deadzone (rescaled so the end of travel is still full) then curve. */
static float shape(float f, int dz, float curve)
{
    float a = fabsf(f), d = dz / 100.f;
    if (a > 1.f) a = 1.f;
    if (a <= d) return 0.f;
    a = (a - d) / (1.f - d);
    if (curve > 0.f && curve != 1.f) a = powf(a, curve);
    return f < 0 ? -a : a;
}

static float bigger(float a, float b) { return fabsf(b) > fabsf(a) ? b : a; }

int xbox_InputJoystickPoll(XBOX_GAMEPAD *out)
{
    const ControlsConfig *c = xbox_InputControls();
    float stick[4] = { 0 }, an[8] = { 0 }, dir[8] = { 0 };
    int t, s, any = 0;

    if (!c->joy_enabled)
        return 0;
    refresh(c);
    for (s = 0; s < JOY_DEVICES; s++)
        any |= s_dev[s] != NULL;
    if (!any)
        return 0;
    memset(out, 0, sizeof *out);
    for (t = 0; t < JOY_TARGET_COUNT; t++)
        for (s = 0; s < JOY_SOURCES; s++) {
            const JoyBind *b = &c->joy[t][s];
            SDL_Joystick *j = b->kind && b->dev < JOY_DEVICES ? s_dev[b->dev] : NULL;
            float v;
            if (!j)
                continue;
            if (b->kind == JOY_AXIS) {
                v = SDL_JoystickGetAxis(j, b->index) / 32767.f;
                /* SDL's Y is down, the Xbox's up (as the pad path flips it) */
                if (b->invert ^ (t == JOY_LSTICK_Y || t == JOY_RSTICK_Y)) v = -v;
                if (t == INPUT_LEFT_TRIGGER || t == INPUT_RIGHT_TRIGGER)
                    v = (v + 1.f) / 2.f;        /* a lever: its whole travel */
                v = shape(v, b->deadzone == 255 ? c->joy_deadzone : b->deadzone, b->curve);
            } else {
                v = (b->kind == JOY_BUTTON ? SDL_JoystickGetButton(j, b->index)
                                           : (SDL_JoystickGetHat(j, b->index) & b->hat)) ? 1.f : 0.f;
            }
            if (t >= JOY_LSTICK_X)
                stick[t - JOY_LSTICK_X] = bigger(stick[t - JOY_LSTICK_X], v);
            else if (v > 0.f) {
                if (t >= INPUT_LSTICK_UP) dir[t - INPUT_LSTICK_UP] = fmaxf(dir[t - INPUT_LSTICK_UP], v);
                else if (t >= INPUT_A) an[t - INPUT_A] = fmaxf(an[t - INPUT_A], v);
                else if (v * 100.f >= c->pad.button_threshold) out->wButtons |= (WORD)(1u << t);
            }
        }
    /* stick directions (up down left right) from buttons or hats */
    stick[0] = bigger(stick[0], dir[3] - dir[2]);
    stick[1] = bigger(stick[1], dir[0] - dir[1]);
    stick[2] = bigger(stick[2], dir[7] - dir[6]);
    stick[3] = bigger(stick[3], dir[4] - dir[5]);
    out->sThumbLX = (SHORT)lrintf(stick[0] * 32767.f);
    out->sThumbLY = (SHORT)lrintf(stick[1] * 32767.f);
    out->sThumbRX = (SHORT)lrintf(stick[2] * 32767.f);
    out->sThumbRY = (SHORT)lrintf(stick[3] * 32767.f);
    for (s = 0; s < 8; s++)
        out->bAnalogButtons[s] = (BYTE)lrintf(an[s] * 255.f);
    return 1;
}
