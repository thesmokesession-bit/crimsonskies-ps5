#include <math.h>
/* ov_game_test: overlay_game.c against stand-ins for the game's knobs
 * (cs_vk, the back end, the present look, apu_audio_set, the input layer,
 * the guest CPU lock, SDL): each row reaches its knob, Classic -> Remastered
 * restores the menu's render size and pulp, the pause thread holds the guest
 * CPU while open and mutes, closing writes settings.ini / controls.ini (comments
 * kept), SDL pad/keyboard events drive the menu. Prints OV_GAME_OK. tests/run.sh */
#include "../overlay_game.h"
#include "../overlay_ui.h"
#include "apu.h"
#include "controls.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* ── stand-ins ── */
static int st_classic, st_rw, st_rh, st_nearest, st_acq, st_rel, st_lock = 1;
static float st_pulp = -1, st_grain = -1;
static char st_audio[8][2][32]; static int st_naudio;
static int st_vol[5] = { 100, 100, 100, 100, 0 };
static ControlsConfig st_cc;
void cs_vk_set_classic(int on) { st_classic = on; if (!on) { st_rw = 3840; st_rh = 2160; st_pulp = 0.5f; } }   /* cs_vk restores its own */
int cs_vk_classic(void) { return st_classic; }
void nv2a_backend_vk_set_render_size(uint32_t w, uint32_t h) { st_rw = (int)w; st_rh = (int)h; }
void nv2a_vk_present_set_look(Nv2aVkPresent *p, float pulp, float grain, int nearest, int flat) { (void)p; (void)flat; st_pulp = pulp; st_grain = grain; st_nearest = nearest; }
static int akey(const char *k)
{
    static const char *const n[] = { "volume_master", "volume_music", "volume_effects", "volume_voice", "headphones" };
    for (int i = 0; i < 5; i++) if (!strcmp(n[i], k)) return i;
    return -1;
}
int apu_audio_set(const char *key, const char *value)
{
    int i = akey(key);
    if (st_naudio < 8) { snprintf(st_audio[st_naudio][0], 32, "%s", key); snprintf(st_audio[st_naudio][1], 32, "%s", value); st_naudio++; }
    if (i < 0) return -1;
    st_vol[i] = atoi(value);
    return 0;
}
/* the bridge mixer: one voice, counts the clicks */
static APUMixerVoice st_voice; static int st_clicks;
int apu_mixer_alloc_voice(void) { return 0; }
APUMixerVoice *apu_mixer_get_voice(int slot) { return slot == 0 ? &st_voice : NULL; }
int apu_mixer_set_position(int slot, uint32_t off) { (void)slot; st_voice.play_offset = off; return 1; }
void apu_mixer_play(int slot, int looping) { (void)slot; (void)looping; st_clicks++; }
void apu_mixer_stop(int slot) { (void)slot; }
int apu_audio_get(const char *key) { int i = akey(key); return i < 0 ? -1 : st_vol[i]; }
/* controls.c's defaults, the parts the menu reads */
void xbox_InputControlsDefaults(ControlsConfig *c)
{
    memset(c, 0, sizeof *c);
    xbox_InputMap_PadMapDefaults(&c->pad);
    c->curve[0] = c->curve[1] = 1.0f;
    c->rumble = 100; c->joy_enabled = 1;
}
const ControlsConfig *xbox_InputControls(void) { return &st_cc; }
void xbox_InputControlsSet(const ControlsConfig *c) { st_cc = *c; }
int  xbox_GuestCpuOn(void) { return st_lock; }
void xbox_GuestCpuAcquire(void) { __sync_fetch_and_add(&st_acq, 1); }
int  xbox_GuestCpuRelease(int kind, uint32_t where) { (void)kind; (void)where; __sync_fetch_and_add(&st_rel, 1); return 1; }
VkResult overlay_vk_init(Nv2aVkDevice *d, VkFormat f, int m, float p) { (void)d; (void)f; (void)m; (void)p; return VK_SUCCESS; }
void overlay_vk_set_output(int m, float p) { (void)m; (void)p; }
SDL_GameController *SDL_GameControllerFromInstanceID(SDL_JoystickID id) { return (SDL_GameController *)(intptr_t)(id + 1); }
SDL_GameControllerType SDL_GameControllerGetType(SDL_GameController *gc) { return (intptr_t)gc == 6 ? SDL_CONTROLLER_TYPE_PS5 : SDL_CONTROLLER_TYPE_XBOXONE; }

static double T = 50;
static void pad(int which, int btn, int down)
{
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = down ? SDL_CONTROLLERBUTTONDOWN : SDL_CONTROLLERBUTTONUP;
    e.cbutton.which = which; e.cbutton.button = (Uint8)btn;
    ov_test_clock(T);
    ov_game_sdl_event((union SDL_Event *)&e);
    T += 0.05;
}
static void tap(int which, int btn) { pad(which, btn, 1); pad(which, btn, 0); }
static int keyev(int sym, int down)
{
    SDL_Event e;
    int r;
    memset(&e, 0, sizeof e);
    e.type = down ? SDL_KEYDOWN : SDL_KEYUP; e.key.keysym.sym = sym;
    ov_test_clock(T);
    r = ov_game_sdl_event((union SDL_Event *)&e);
    T += 0.05;
    return r;
}
static void wait_held(int want)
{
    for (int i = 0; i < 200 && ov_game_paused() != want; i++) usleep(5000);
}
static char *slurp(const char *p)
{
    static char buf[16384];
    FILE *f = fopen(p, "rb");
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) fclose(f);
    buf[n] = 0;
    return buf;
}

int main(void)
{
    Nv2aVkPresent p;
    const char *S = "/tmp/ov_game_settings.ini", *C = "/tmp/ov_game_controls.ini";
    FILE *f;
    memset(&p, 0, sizeof p);
    p.extent.width = 3840; p.extent.height = 2160; p.format = VK_FORMAT_B8G8R8A8_UNORM;
    p.hdr.mode = NV2A_HDR_PQ; p.hdr.paper = 203; p.hdr.peak = 1000;
    xbox_InputControlsDefaults(&st_cc);
    setenv("RECOMP_ASPECT", "43:18", 1); setenv("RECOMP_PULP", "0.6", 1); setenv("RECOMP_PULP_GRAIN", "0.9", 1);
    setenv("NV2A_TEX_PACK", "/packs/hd", 1); setenv("RECOMP_SKIP_INTROS", "1", 1); unsetenv("RECOMP_RENDER_W");
    f = fopen(S, "w"); fputs("; Crimson Skies settings\n[video]\n; aspect = 16:9          ; comment\nfullscreen = 1\n[game]\n; skip_intros = 1\n", f); fclose(f);
    f = fopen(C, "w"); fputs("[pad]\na = south\nb = east\ndeadzone_left = 15\n[rumble]\nstrength = 100\n", f); fclose(f);
    ov_game_set_paths(S, C);
    ov_test_clock(T);
    ov_game_init(NULL, &p);

    /* the menu shows what the game runs with */
    CHECK(ov_value(OV_S_LOOK) == 1 && ov_value(OV_S_RENDER) == 3 && ov_value(OV_S_ASPECT) == 3, "init look/render/aspect %d %d %d",
          ov_value(OV_S_LOOK), ov_value(OV_S_RENDER), ov_value(OV_S_ASPECT));
    CHECK(ov_value(OV_S_PULP) == 3 && ov_value(OV_S_PULP_STR) == 60, "init pulp %d %d", ov_value(OV_S_PULP), ov_value(OV_S_PULP_STR));
    CHECK(ov_value(OV_S_HDPACK) == 1 && ov_value(OV_S_DEADZONE) == 15 && ov_value(OV_S_PAPER) == 203, "init pack/deadzone/paper");
    CHECK(ov_state()->restart[OV_S_ASPECT] && !ov_state()->restart[OV_S_PAPER], "restart flags (HDR running: paper is live)");

    /* open with F1: the pause thread takes the guest CPU, master volume 0 */
    CHECK(keyev(SDLK_F1, 1) == 1, "F1 not taken"); keyev(SDLK_F1, 0);
    wait_held(1);
    CHECK(ov_open() && ov_game_paused() && st_acq == 1 && st_vol[0] == 0, "pause: open %d held %d acq %d vol %d",
          ov_open(), ov_game_paused(), st_acq, st_vol[0]);
    CHECK(ov_game_blocks_input() && ov_game_wants_frames(), "input not blocked while open");

    /* Picture rows reach their knobs (keyboard) */
    keyev(SDLK_LEFT, 1); keyev(SDLK_LEFT, 0);   /* Look -> Classic */
    CHECK(st_classic == 1 && st_pulp == 0 && st_nearest == 1, "classic: %d pulp %.2f", st_classic, st_pulp);
    keyev(SDLK_RIGHT, 1); keyev(SDLK_RIGHT, 0); /* back to Remastered: our size + pulp, not cs_vk's start-up ones */
    CHECK(st_classic == 0 && st_rw == 3840 && st_pulp > 0.59f && st_pulp < 0.61f && st_grain > 0.89f, "remaster restore: %dx%d pulp %.2f grain %.2f",
          st_rw, st_rh, st_pulp, st_grain);
    keyev(SDLK_DOWN, 1); keyev(SDLK_DOWN, 0); keyev(SDLK_LEFT, 1); keyev(SDLK_LEFT, 0);   /* render: Three quarters */
    CHECK(st_rw == 2880 && st_rh == 1620, "render 3/4: %dx%d", st_rw, st_rh);
    /* HDR on at start: paper white is live */
    ov_test_clock(T);
    {
        for (int i = 0; i < 3; i++) { keyev(SDLK_DOWN, 1); keyev(SDLK_DOWN, 0); }
        CHECK(!strcmp(ov_focused_row()->lab, "Paper white"), "focus %s", ov_focused_row()->lab);
        keyev(SDLK_RIGHT, 1); keyev(SDLK_RIGHT, 0);
        CHECK(p.hdr.paper == 213.0f, "paper live: %.0f", p.hdr.paper);
    }
    /* Pulp strength (pad, PlayStation id 5) */
    for (int i = 0; i < 3; i++) tap(5, SDL_CONTROLLER_BUTTON_DPAD_DOWN);
    CHECK(!strcmp(ov_focused_row()->lab, "Pulp strength") && ov_state()->glyph == OV_GLYPH_PS, "focus %s glyph %d", ov_focused_row()->lab, ov_state()->glyph);
    tap(5, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
    CHECK(st_pulp > 0.64f && st_pulp < 0.66f && st_grain > 0.89f, "pulp 65: %.2f", st_pulp);

    /* Controls: deadzone, rumble, remap through a captured pad button */
    tap(0, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
    tap(0, SDL_CONTROLLER_BUTTON_DPAD_DOWN); tap(0, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
    CHECK(st_cc.pad.deadzone_left == 16 && st_cc.pad.deadzone_right == 16, "deadzone %d", st_cc.pad.deadzone_left);
    tap(0, SDL_CONTROLLER_BUTTON_DPAD_DOWN); tap(0, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);   /* curve Smooth */
    CHECK(st_cc.curve[0] == 2.0f, "curve %.1f", st_cc.curve[0]);
    tap(0, SDL_CONTROLLER_BUTTON_DPAD_DOWN); tap(0, SDL_CONTROLLER_BUTTON_A);   /* rumble off */
    CHECK(st_cc.rumble == 0, "rumble off: %d", st_cc.rumble);
    tap(0, SDL_CONTROLLER_BUTTON_DPAD_UP); tap(0, SDL_CONTROLLER_BUTTON_DPAD_UP); tap(0, SDL_CONTROLLER_BUTTON_DPAD_UP);
    tap(0, SDL_CONTROLLER_BUTTON_A);                         /* Remap buttons */
    tap(0, SDL_CONTROLLER_BUTTON_A);                         /* capture Xbox A */
    CHECK(ov_capturing(), "capture");
    tap(0, SDL_CONTROLLER_BUTTON_B);                         /* bind A to the east button */
    CHECK(!ov_capturing() && st_cc.pad.source[INPUT_A] == INPUT_SRC_EAST, "remap A: %d", st_cc.pad.source[INPUT_A]);
    tap(0, SDL_CONTROLLER_BUTTON_B);                         /* back out of the list */

    /* Audio: music volume through apu_audio_set; master is applied when the pause ends */
    tap(0, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
    tap(0, SDL_CONTROLLER_BUTTON_DPAD_LEFT);                 /* master 95 */
    tap(0, SDL_CONTROLLER_BUTTON_DPAD_DOWN); tap(0, SDL_CONTROLLER_BUTTON_DPAD_LEFT);
    CHECK(st_vol[1] == 95 && st_vol[0] == 0, "music %d master %d", st_vol[1], st_vol[0]);
    tap(0, SDL_CONTROLLER_BUTTON_DPAD_DOWN); tap(0, SDL_CONTROLLER_BUTTON_DPAD_DOWN); tap(0, SDL_CONTROLLER_BUTTON_DPAD_DOWN);
    tap(0, SDL_CONTROLLER_BUTTON_A);
    CHECK(st_vol[4] == 1, "headphones %d", st_vol[4]);
    /* Picture: aspect (restart) */
    tap(0, SDL_CONTROLLER_BUTTON_LEFTSHOULDER); tap(0, SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
    tap(0, SDL_CONTROLLER_BUTTON_DPAD_DOWN); tap(0, SDL_CONTROLLER_BUTTON_DPAD_DOWN); tap(0, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
    CHECK(ov_value(OV_S_ASPECT) == 4 && ov_state()->pending[OV_S_ASPECT], "aspect 32:9 pending");

    /* the game sees nothing while open; Start resumes; then the pause ends and master is restored */
    tap(0, SDL_CONTROLLER_BUTTON_START);
    wait_held(0);
    CHECK(!ov_open() && !ov_game_paused() && st_rel == 1 && st_vol[0] == 95, "resume: open %d held %d rel %d master %d",
          ov_open(), ov_game_paused(), st_rel, st_vol[0]);
    {
        const char *s = slurp(S);
        CHECK(strstr(s, "; Crimson Skies settings\n") && strstr(s, "aspect = 32:9\nfullscreen = 1\n") && !strstr(s, "; aspect"), "settings.ini aspect:\n%s", s);
        CHECK(strstr(s, "render_width = 2880") && strstr(s, "render_height = 1620"), "render size not saved");
        CHECK(strstr(s, "[remaster]") && strstr(s, "RECOMP_PULP = 0.65") && strstr(s, "RECOMP_PULP_GRAIN = 0.90")
              && strstr(s, "RECOMP_HDR_PAPER_WHITE = 213") && strstr(s, "RECOMP_AUDIO_VOLUME_MUSIC = 95")
              && strstr(s, "RECOMP_AUDIO_HEADPHONES = 1") && strstr(s, "RECOMP_CLASSIC = 0"), "settings.ini:\n%s", s);
        CHECK(!strstr(s, "\nskip_intros = "), "untouched settings written");
        s = slurp(C);
        CHECK(strstr(s, "a = east\n") && strstr(s, "b = east\n") && strstr(s, "deadzone_left = 16\n") && strstr(s, "deadzone_right = 16\n")
              && strstr(s, "curve_left = 2.0") && strstr(s, "[rumble]\nstrength = 0\n"), "controls.ini:\n%s", s);
    }
    /* closed: pad events go to the game, the keyboard too */
    T += 1; ov_test_clock(T);
    CHECK(!ov_game_blocks_input(), "input still blocked after the fade");
    CHECK(keyev(SDLK_DOWN, 1) == 0, "closed overlay took a key");
    /* Back + Start together opens */
    pad(0, SDL_CONTROLLER_BUTTON_BACK, 1); pad(0, SDL_CONTROLLER_BUTTON_START, 1);
    pad(0, SDL_CONTROLLER_BUTTON_START, 0); pad(0, SDL_CONTROLLER_BUTTON_BACK, 0);
    CHECK(ov_open(), "Back+Start did not open");
    wait_held(1);
    tap(0, SDL_CONTROLLER_BUTTON_B);
    wait_held(0);
    CHECK(st_acq == 2 && st_rel == 2, "second pause %d %d", st_acq, st_rel);
    /* lock off: no pause, menu still works */
    st_lock = 0;
    tap(0, SDL_CONTROLLER_BUTTON_GUIDE);
    CHECK(ov_open() && st_acq == 2, "lock off: open %d acq %d", ov_open(), st_acq);
    tap(0, SDL_CONTROLLER_BUTTON_GUIDE);
    {   /* PS5 playtest: the touchpad open shows PlayStation glyphs at once; a change with the menu
           still open is on disk, in a save folder that did not exist (first run) */
        char d[128], S2[160], C2[160];
        snprintf(d, sizeof d, "/tmp/ov_first_%d", (int)getpid());
        snprintf(S2, sizeof S2, "%s/save/settings.ini", d); snprintf(C2, sizeof C2, "%s/save/controls.ini", d);
        ov_game_set_paths(S2, C2);
        if (ov_open()) { ov_set_open(0); T += 1; ov_test_clock(T); }
        ov_press(OV_OPEN, 1, OV_GLYPH_PS); ov_press(OV_OPEN, 0, OV_GLYPH_PS);
        CHECK(ov_open() && ov_state()->glyph == OV_GLYPH_PS, "touchpad open: glyphs %d, expected PlayStation", ov_state()->glyph);
        for (int i = 0; i < 6 && ov_state()->tab != 2; i++) { ov_press(OV_TR, 1, OV_GLYPH_PS); ov_press(OV_TR, 0, OV_GLYPH_PS); }
        ov_press(OV_LEFT, 1, OV_GLYPH_PS); ov_press(OV_LEFT, 0, OV_GLYPH_PS);
        CHECK(ov_open() && strstr(slurp(S2), "RECOMP_AUDIO_VOLUME_MASTER = "), "change not on disk while open (%s)", S2);
        {   /* menu feel: a move clicks once, nothing moving stays silent; volume = Master x Effects */
            int c0;
            T += 0.02; ov_test_clock(T); ov_game_tick();
            c0 = st_clicks;
            T += 0.02; ov_test_clock(T); ov_game_tick();
            CHECK(st_clicks == c0, "click with nothing moving");
            ov_press(OV_DOWN, 1, OV_GLYPH_PS); ov_press(OV_DOWN, 0, OV_GLYPH_PS);
            T += 0.02; ov_test_clock(T); ov_game_tick();
            T += 0.02; ov_test_clock(T); ov_game_tick();
            CHECK(st_clicks == c0 + 1 && st_voice.pcm_data && st_voice.pcm_bytes == 2400 && st_voice.sample_rate == 48000,
                  "move: clicks %d (expected %d), pcm %d bytes", st_clicks, c0 + 1, (int)st_voice.pcm_bytes);
            CHECK(fabsf(st_voice.volume - ov_value(OV_S_VOL_MASTER) * ov_value(OV_S_VOL_SFX) / 10000.0f) < 1e-4f, "click volume %.3f", st_voice.volume);
        }
        ov_set_open(0);
    }
    printf(fails ? "OV_GAME_FAILED %d\n" : "OV_GAME_OK\n", fails);
    return fails != 0;
}
