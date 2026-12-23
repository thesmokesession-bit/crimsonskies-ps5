/*
 * controls -- the player's control settings (controls.ini) applied to SDL
 * game controllers, the keyboard and the mouse.
 *
 * The rules (remapping, deadzones, key bindings) are input_map.h's; this
 * file adds what a player sets on top of them: a response curve per stick,
 * the mouse as a stick, rumble strength, and the ini file that holds it all.
 * xinput_device.c's SDL backend reads pads through xbox_InputControlsPad and
 * the keyboard/mouse pad through xbox_InputControlsKeyboard.
 *
 * The file is controls.ini in the working directory, or RECOMP_INPUT_CONFIG.
 * A missing file means the built-in defaults, which are exactly what the
 * shipped controls.ini says.
 */
#ifndef XBOX_INPUT_CONTROLS_H
#define XBOX_INPUT_CONTROLS_H

#include <SDL.h>
#include "input_map.h"

#ifdef __cplusplus
extern "C" {
#endif

/* [joystick]: flight sticks, throttles, pedals (joystick.c). Each target (an
 * InputControl, or one stick axis below) takes up to JOY_SOURCES sources. */
enum { JOY_LSTICK_X = INPUT_CONTROL_COUNT, JOY_LSTICK_Y, JOY_RSTICK_X, JOY_RSTICK_Y,
       JOY_TARGET_COUNT };
enum { JOY_NONE, JOY_AXIS, JOY_BUTTON, JOY_HAT };
#define JOY_SOURCES 4
#define JOY_DEVICES 4
typedef struct JoyBind {
    uint8_t kind;             /* JOY_NONE/AXIS/BUTTON/HAT */
    uint8_t dev;              /* "N:" prefix: the Nth device opened */
    uint8_t index;            /* axis, button or hat number */
    uint8_t hat;              /* SDL_HAT_* bit of a hat source */
    uint8_t invert;
    uint8_t deadzone;         /* percent; 255 = the section's deadzone */
    uint8_t unused[2];
    float curve;              /* exponent; 0 = linear */
} JoyBind;

typedef struct ControlsConfig {
    InputPadMap pad;          /* [pad] remap, deadzones, thresholds */
    float curve[2];           /* [pad] curve_left/right: exponent, 1 = linear */
    InputBindings keys;       /* [keyboard] bindings */
    int keyboard;             /* [keyboard] enabled: keys+mouse are a pad on port 0 */
    int mouse_stick;          /* [mouse] stick: INPUT_STICK_* the mouse drives */
    float mouse_sens;         /* [mouse] sensitivity: full throw per 1000/sens counts */
    float mouse_return;       /* [mouse] return: recentre rate per second, 0 holds */
    int mouse_invert_y;       /* [mouse] invert_y */
    int rumble;               /* [rumble] strength, percent; 0 is off */
    int joy_enabled;          /* [joystick] enabled */
    char joy_device[JOY_DEVICES][64];  /* [joystick] device: names/GUIDs; none = any non-pad */
    uint8_t joy_deadzone;     /* [joystick] deadzone, percent */
    JoyBind joy[JOY_TARGET_COUNT][JOY_SOURCES];
} ControlsConfig;

/* The built-in defaults (the shipped controls.ini). */
void xbox_InputControlsDefaults(ControlsConfig *c);
/* Apply ini text on top of `c`. Returns the number of lines rejected. */
int  xbox_InputControlsParse(ControlsConfig *c, const char *text);
/* Defaults, then the file. -1 if the file cannot be read (c holds defaults). */
int  xbox_InputControlsLoad(ControlsConfig *c, const char *path);
/* The active settings, loaded once from RECOMP_INPUT_CONFIG or ./controls.ini. */
const ControlsConfig *xbox_InputControls(void);
/* Replace the active settings (tests, a future options menu). */
void xbox_InputControlsSet(const ControlsConfig *c);

/* Radial response curve: magnitude r becomes r^exponent, direction kept. */
void xbox_InputControlsCurve(SHORT *x, SHORT *y, float exponent);

/* An SDL game controller through the settings. Call with the joystick lock. */
void xbox_InputControlsPad(SDL_GameController *gc, XBOX_GAMEPAD *out);
/* Xbox vibration to the controller, scaled by [rumble] strength. */
int  xbox_InputControlsRumble(SDL_GameController *gc, const XBOX_VIBRATION *v);
/* The keyboard+mouse pad. 0 when disabled ([keyboard] enabled, or
 * RECOMP_KEYBOARD, which wins when set). */
int  xbox_InputControlsKeyboard(XBOX_INPUT_STATE *out);
/* [joystick]: a target name (an Xbox control or left_stick_x ... right_stick_y),
 * -1 if unknown; a binding value into out[], 0 ok, -1 rejected. */
int  xbox_InputJoyTargetFromName(const char *name);
int  xbox_InputJoyParse(JoyBind out[JOY_SOURCES], const char *value);
/* The joysticks as one pad, 1 if any is open. Call with the joystick lock. */
int  xbox_InputJoystickPoll(XBOX_GAMEPAD *out);
union SDL_Event;   /* (forward: the hot-plug test's stand-in SDL has none) */
/* Window events: mouse motion, and relative mouse mode for steering. */
void xbox_InputControlsSdlEvent(const union SDL_Event *ev);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_INPUT_CONTROLS_H */
