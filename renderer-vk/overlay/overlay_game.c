/* overlay_game.c - the remaster settings overlay inside Crimson Skies: binds
 * each row to the knob that already exists, pauses the guest while open, reads
 * the pads and keyboard from SDL events, writes settings.ini / controls.ini.
 *
 * Live (applied at once): Look (cs_vk_set_classic), Render resolution
 * (nv2a_backend_vk_set_render_size), Paper white / Peak (the present's HDR
 * params, when the game started in HDR), Pulp style + strength
 * (nv2a_vk_present_set_look), every control setting (xbox_InputControlsSet),
 * volumes and 3D headphone audio (apu_audio_set), Skip intro videos
 * (RECOMP_SKIP_INTROS, read at each movie).
 * Restart: Aspect ratio (RECOMP_ASPECT: camera/HUD patches read it once), HDR
 * (the swapchain's colour space), Texture filtering (samplers made at start),
 * HD texture pack (NV2A_TEX_PACK read at start); Paper white / Peak too when the
 * game started without HDR.
 *
 * Pause: a host thread takes the guest CPU (kernel_guest_cpu.c,
 * RECOMP_GUEST_LOCK=1, the title default): every guest thread stops at its
 * next kernel call or loop back edge, as when another thread holds the
 * console's one CPU; DPCs and the vblank keep running. The APU keeps mixing,
 * so the master volume is 0 while paused and restored after. Lock off: no
 * pause (logged), the overlay still works. The guest presents nothing while
 * paused, so the present must re-present the last frame (ov_game_wants_frames).
 */
#include "overlay_game.h"
#include "overlay_ui.h"
#include "../integration/cs_vk.h"
#include "apu.h"
#include "controls.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#ifndef M_PI
#  define M_PI 3.14159265358979323846
#endif
#ifdef _WIN32
#  include <windows.h>
#  include <direct.h>
#  define OV_MKDIR(d) _mkdir(d)
#  define setenv(n, v, o) _putenv_s(n, v)
#else
#  include <pthread.h>
#  include <sys/stat.h>
#  define OV_MKDIR(d) mkdir(d, 0755)
#endif

void nv2a_backend_vk_set_render_size(uint32_t w, uint32_t h);   /* nv2a_backend_vk.h (it pulls the whole NV2A state in) */

/* kernel_guest_cpu.c (kernel.h is the whole kernel; these three are all we use) */
int  xbox_GuestCpuOn(void);
void xbox_GuestCpuAcquire(void);
int  xbox_GuestCpuRelease(int kind, uint32_t where);
#define OV_GUEST_CPU_CALLBACK 1   /* kernel.h XBOX_GUEST_CPU_CALLBACK */

static Nv2aVkPresent *s_p;
static char s_settings[1100], s_controls[1100], s_pack[1024];
static int s_dirty[OV_S_COUNT], s_dirty_bind, s_master = 100;
static const float k_grain[4] = { 0.0f, 0.5f, 0.25f, 0.9f };   /* pulp styles: off, Matinee, Two-strip colour, Newsreel */
static const float k_curve[3] = { 1.0f, 2.0f, 0.6f };          /* Linear, Smooth, Aggressive */

static float env_f(const char *n, float def) { const char *e = getenv(n); return e && *e ? (float)atof(e) : def; }
static int env_on(const char *n) { const char *e = getenv(n); return e && *e && *e != '0'; }

/* ── the pause thread ── */
#ifdef _WIN32
static CRITICAL_SECTION s_mx; static CONDITION_VARIABLE s_cv;
#define LOCK() EnterCriticalSection(&s_mx)
#define UNLOCK() LeaveCriticalSection(&s_mx)
#define WAIT() SleepConditionVariableCS(&s_cv, &s_mx, INFINITE)
#define WAKE() WakeAllConditionVariable(&s_cv)
#else
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t s_cv = PTHREAD_COND_INITIALIZER;
#define LOCK() pthread_mutex_lock(&s_mx)
#define UNLOCK() pthread_mutex_unlock(&s_mx)
#define WAIT() pthread_cond_wait(&s_cv, &s_mx)
#define WAKE() pthread_cond_broadcast(&s_cv)
#endif
static int s_want, s_held, s_thread;

/* Its own thread: taking the guest CPU blocks until the running guest thread
   reaches a kernel call or back edge, and nothing that draws or reads input may wait for that. */
#ifdef _WIN32
static DWORD WINAPI pause_main(LPVOID a)
#else
static void *pause_main(void *a)
#endif
{
    (void)a;
    for (;;) {
        LOCK();
        while (!s_want) WAIT();
        UNLOCK();
        xbox_GuestCpuAcquire();
        LOCK();
        s_held = 1;
        WAKE();
        while (s_want) WAIT();
        s_held = 0;
        UNLOCK();
        xbox_GuestCpuRelease(OV_GUEST_CPU_CALLBACK, 0);
    }
#ifndef _WIN32
    return NULL;
#endif
}

static void pause_guest(int on)
{
    char v[16];
    if (!xbox_GuestCpuOn()) {
        if (on) fprintf(stderr, "[OVERLAY] RECOMP_GUEST_LOCK is off: the game keeps running under the menu\n");
        return;
    }
    if (!s_thread) {
#ifdef _WIN32
        InitializeCriticalSection(&s_mx); InitializeConditionVariable(&s_cv);
        CloseHandle(CreateThread(NULL, 0, pause_main, NULL, 0, NULL));
#else
        pthread_t t;
        pthread_create(&t, NULL, pause_main, NULL);
        pthread_detach(t);
#endif
        s_thread = 1;
    }
    LOCK(); s_want = on; WAKE(); UNLOCK();
    snprintf(v, sizeof v, "%d", on ? 0 : s_master);
    apu_audio_set("volume_master", v);   /* the APU keeps playing looped voices */
}
int ov_game_paused(void) { int h; LOCK(); h = s_held; UNLOCK(); return h; }

/* ── settings -> knobs ── */
static void apply_render(void)
{
    uint32_t w = s_p ? s_p->extent.width : 0, h = s_p ? s_p->extent.height : 0;
    int v = ov_value(OV_S_RENDER);
    if (cs_vk_classic()) return;
    if (v == 0) { w = 640; h = 480; }
    else if (w && h) { w = (w * (uint32_t)(v + 1) / 4) & ~1u; h = (h * (uint32_t)(v + 1) / 4) & ~1u; }
    if (w && h) nv2a_backend_vk_set_render_size(w, h);
}
static void apply_look(void)
{
    int st = ov_value(OV_S_PULP), cl = cs_vk_classic();
    float pulp = st ? ov_value(OV_S_PULP_STR) / 100.0f : 0.0f;
    if (s_p) nv2a_vk_present_set_look(s_p, cl ? 0.0f : pulp, k_grain[st], cl, cl);
}
static void controls_edit(OvSetting s, int v)
{
    ControlsConfig c = *xbox_InputControls();
    switch (s) {
    case OV_S_DEADZONE: c.pad.deadzone_left = c.pad.deadzone_right = (uint8_t)v; break;
    case OV_S_CURVE: c.curve[0] = c.curve[1] = k_curve[v]; break;
    case OV_S_RUMBLE: case OV_S_RUMBLE_STR: c.rumble = ov_value(OV_S_RUMBLE) ? ov_value(OV_S_RUMBLE_STR) : 0; break;
    case OV_S_FLIGHTSTICK: c.joy_enabled = v; break;
    default: return;
    }
    /* ponytail: the guest reads these on its own thread; while the menu is open it is paused */
    xbox_InputControlsSet(&c);
}

static void on_changed(OvSetting s, int v)
{
    char n[16];
    s_dirty[s] = 1;
    switch (s) {
    case OV_S_LOOK:
        cs_vk_set_classic(!v);
        if (v) { apply_render(); }    /* cs_vk restores its start-up size and look; ours win */
#ifndef OV_NEG_NO_REAPPLY
        apply_look();
#endif
        break;
    case OV_S_RENDER: apply_render(); break;
    case OV_S_PAPER: case OV_S_PEAK:
        if (s_p && s_p->hdr.mode != NV2A_HDR_OFF) {   /* read by the present every frame */
            if (s == OV_S_PAPER) { s_p->hdr.paper = (float)v; overlay_vk_set_output(s_p->hdr.mode == NV2A_HDR_PQ ? OV_OUT_PQ : OV_OUT_SCRGB, (float)v); }
            else s_p->hdr.peak = (float)v;
            if (s_p->hdr.peak < s_p->hdr.paper) s_p->hdr.peak = s_p->hdr.paper;
        }
        break;
    case OV_S_PULP: case OV_S_PULP_STR: apply_look(); break;
    case OV_S_DEADZONE: case OV_S_CURVE: case OV_S_RUMBLE: case OV_S_RUMBLE_STR: case OV_S_FLIGHTSTICK:
        controls_edit(s, v); break;
    case OV_S_VOL_MASTER: s_master = v; break;   /* applied when the pause ends */
    case OV_S_VOL_MUSIC: snprintf(n, sizeof n, "%d", v); apu_audio_set("volume_music", n); break;
    case OV_S_VOL_SFX: snprintf(n, sizeof n, "%d", v); apu_audio_set("volume_effects", n); break;
    case OV_S_VOL_VOICE: snprintf(n, sizeof n, "%d", v); apu_audio_set("volume_voice", n); break;
    case OV_S_HRTF: apu_audio_set("headphones", v ? "1" : "0"); break;
    case OV_S_SKIP_INTROS: setenv("RECOMP_SKIP_INTROS", v ? "1" : "0", 1); break;
    default: break;   /* restart-only */
    }
    ov_game_save();   /* each change at once: a quit or crash with the menu open keeps it.
                         ponytail: one small file rewrite per step (slider repeat ~11/s) */
}
static void on_remapped(const char *control, const char *source)
{
    ControlsConfig c = *xbox_InputControls();
    int k = xbox_InputMap_ControlFromName(control), s = xbox_InputMap_SourceFromName(source);
    if (k < 0 || k >= INPUT_PAD_CONTROL_COUNT || s < 0) return;
    c.pad.source[k] = (uint8_t)s;
    xbox_InputControlsSet(&c);
    s_dirty_bind = 1;
    ov_game_save();
}
static void on_opened(int open)
{
    pause_guest(open);
    if (!open) ov_game_save();
}

/* ── settings.ini / controls.ini ── */
static void mkdir_parents(const char *path)
{
    char d[1200];
    snprintf(d, sizeof d, "%s", path);
    for (char *q = d + 1; *q; q++)
        if (*q == '/' || *q == '\\') { char c = *q; *q = 0; OV_MKDIR(d); *q = c; }   /* existing ones just fail */
}
static char *read_all(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *t;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    t = calloc(1, (size_t)(n > 0 ? n : 0) + 1);
    if (t && n > 0 && fread(t, 1, (size_t)n, f) != (size_t)n) { free(t); t = NULL; }
    fclose(f);
    return t;
}
/* the key of a line ("key = v" or "; key = v" when commented), lower-case match */
static int line_key(const char *l, const char *key, int *commented)
{
    size_t k = strlen(key);
    *commented = 0;
    while (*l == ' ' || *l == '\t') l++;
    if (*l == ';' || *l == '#') { *commented = 1; l++; while (*l == ' ' || *l == '\t') l++; }
    for (size_t i = 0; i < k; i++) if ((l[i] | 32) != (key[i] | 32)) return 0;
    l += k;
    while (*l == ' ' || *l == '\t') l++;
    return *l == '=';
}
int ov_ini_set(const char *path, const char *section, const char *key, const char *value)
{
    char *t = read_all(path), *out, tmp[1200], **ln, *p;
    int n = 0, cap = 64, sec = -1, end = -1, hit = -1, com_hit = -1, i, rc;
    FILE *f;
    size_t tl;
    if (!t && !(t = calloc(1, 1))) return -1;
    tl = strlen(t);   /* before the split puts NULs in */
    ln = malloc(sizeof *ln * (size_t)cap);
    for (p = t; ln && *p; ) {   /* split in place */
        if (n == cap) ln = realloc(ln, sizeof *ln * (size_t)(cap *= 2));
        ln[n++] = p;
        p += strcspn(p, "\n");
        if (*p) *p++ = 0;
    }
    if (!ln) { free(t); return -1; }
    for (i = 0; i < n; i++) {
        const char *s = ln[i] + strspn(ln[i], " \t");
        int com;
        if (*s == '[') {
            if (sec >= 0 && end < 0) end = i;
            if (!strncmp(s + 1, section, strlen(section)) && s[1 + strlen(section)] == ']' && sec < 0) sec = i;
        } else if (sec >= 0 && end < 0 && line_key(ln[i], key, &com)) {
            if (!com && hit < 0) hit = i;
            if (com && com_hit < 0) com_hit = i;
        }
    }
    if (hit < 0) hit = com_hit;   /* "; key = default" becomes the set line */
    out = malloc(tl + (size_t)n + strlen(section) + strlen(key) + strlen(value) + 64);
    if (!out) { free(t); free(ln); return -1; }
    out[0] = 0;
    for (i = 0; i < n; i++) {
        if (i == hit) { strcat(out, key); strcat(out, " = "); strcat(out, value); }
        else strcat(out, ln[i]);
        strcat(out, "\n");
        if (i == sec && hit < 0) { strcat(out, key); strcat(out, " = "); strcat(out, value); strcat(out, "\n"); }
    }
    if (sec < 0) { strcat(out, n ? "\n[" : "["); strcat(out, section); strcat(out, "]\n");
                   strcat(out, key); strcat(out, " = "); strcat(out, value); strcat(out, "\n"); }
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    mkdir_parents(tmp);   /* a first run: the save folder may not exist yet */
    rc = -1;
    if ((f = fopen(tmp, "wb")) != NULL) {
        rc = fputs(out, f) < 0;
        rc |= fclose(f) != 0;
        if (!rc) { remove(path); rc = rename(tmp, path) ? -1 : 0; }   /* Windows rename does not replace */
    }
    free(t); free(ln); free(out);
    return rc;
}

void ov_game_set_paths(const char *settings_ini, const char *controls_ini)
{
    if (settings_ini) snprintf(s_settings, sizeof s_settings, "%s", settings_ini);
    if (controls_ini) snprintf(s_controls, sizeof s_controls, "%s", controls_ini);
}
static void default_paths(void)
{
    const char *e;
    if (!s_settings[0]) {
        if ((e = getenv("RECOMP_SETTINGS")) && *e) snprintf(s_settings, sizeof s_settings, "%s", e);
        else if ((e = getenv("RECOMP_INPUT_CONFIG")) && *e && strstr(e, "controls.ini")) {   /* cs_qol: the user folder */
            snprintf(s_settings, sizeof s_settings, "%.*ssettings.ini", (int)(strstr(e, "controls.ini") - e), e);
        } else snprintf(s_settings, sizeof s_settings, "settings.ini");
    }
    if (!s_controls[0]) {
        const char *sl = strrchr(s_settings, '/'), *bs = strrchr(s_settings, '\\');
        if (bs > sl) sl = bs;
        if ((e = getenv("RECOMP_INPUT_CONFIG")) && *e) snprintf(s_controls, sizeof s_controls, "%s", e);
        else snprintf(s_controls, sizeof s_controls, "%.*scontrols.ini", sl ? (int)(sl - s_settings + 1) : 0, s_settings);   /* cs_qol reads it there */
    }
}

int ov_game_save(void)
{
    static const char *const aspect[] = { "auto", "4:3", "16:9", "21:9", "32:9" };
    static const char *const filt[] = { "bilinear", "trilinear", "trilinear", "trilinear", "trilinear" };
    static const char *const aniso[] = { "1", "1", "4", "8", "16" };
    static const char *const vol[][2] = { { "RECOMP_AUDIO_VOLUME_MASTER", NULL }, { "RECOMP_AUDIO_VOLUME_MUSIC", NULL },
                                          { "RECOMP_AUDIO_VOLUME_EFFECTS", NULL }, { "RECOMP_AUDIO_VOLUME_VOICE", NULL } };
    char v[64];
    int r = 0, i;
    const char *S = s_settings, *C = s_controls;
#define SET(f, sec, k, val) (r |= ov_ini_set(f, sec, k, val))
    default_paths();
    if (s_dirty[OV_S_LOOK]) SET(S, "remaster", "RECOMP_CLASSIC", ov_value(OV_S_LOOK) ? "0" : "1");
    if (s_dirty[OV_S_RENDER]) {
        uint32_t w = 0, h = 0;
        int rv = ov_value(OV_S_RENDER);
        if (rv == 0) { w = 640; h = 480; }
        else if (rv < 3 && s_p) { w = (s_p->extent.width * (uint32_t)(rv + 1) / 4) & ~1u; h = (s_p->extent.height * (uint32_t)(rv + 1) / 4) & ~1u; }
        snprintf(v, sizeof v, "%u", w); SET(S, "video", "render_width", v);
        snprintf(v, sizeof v, "%u", h); SET(S, "video", "render_height", v);
    }
    if (s_dirty[OV_S_ASPECT]) SET(S, "video", "aspect", aspect[ov_value(OV_S_ASPECT)]);
    if (s_dirty[OV_S_HDR]) SET(S, "remaster", "RECOMP_HDR", ov_value(OV_S_HDR) ? "1" : "0");
    if (s_dirty[OV_S_PAPER]) { snprintf(v, sizeof v, "%d", ov_value(OV_S_PAPER)); SET(S, "remaster", "RECOMP_HDR_PAPER_WHITE", v); }
    if (s_dirty[OV_S_PEAK]) { snprintf(v, sizeof v, "%d", ov_value(OV_S_PEAK)); SET(S, "remaster", "RECOMP_HDR_PEAK", v); }
    if (s_dirty[OV_S_PULP] || s_dirty[OV_S_PULP_STR]) {
        int st = ov_value(OV_S_PULP);
        snprintf(v, sizeof v, "%.2f", st ? ov_value(OV_S_PULP_STR) / 100.0 : 0.0); SET(S, "remaster", "RECOMP_PULP", v);
        snprintf(v, sizeof v, "%.2f", k_grain[st]); SET(S, "remaster", "RECOMP_PULP_GRAIN", v);
    }
    if (s_dirty[OV_S_FILTER]) { SET(S, "video", "filter", filt[ov_value(OV_S_FILTER)]); SET(S, "video", "aniso", aniso[ov_value(OV_S_FILTER)]); }
    if (s_dirty[OV_S_HDPACK]) SET(S, "remaster", "NV2A_TEX_PACK", ov_value(OV_S_HDPACK) ? s_pack : "");
    for (i = 0; i < 4; i++)
        if (s_dirty[OV_S_VOL_MASTER + i]) { snprintf(v, sizeof v, "%d", ov_value((OvSetting)(OV_S_VOL_MASTER + i))); SET(S, "remaster", vol[i][0], v); }
    if (s_dirty[OV_S_HRTF]) SET(S, "remaster", "RECOMP_AUDIO_HEADPHONES", ov_value(OV_S_HRTF) ? "1" : "0");
    if (s_dirty[OV_S_SKIP_INTROS]) SET(S, "game", "skip_intros", ov_value(OV_S_SKIP_INTROS) ? "1" : "0");
    /* controls.ini */
    {
        const ControlsConfig *c = xbox_InputControls();
        if (s_dirty[OV_S_DEADZONE]) { snprintf(v, sizeof v, "%d", ov_value(OV_S_DEADZONE)); SET(C, "pad", "deadzone_left", v); SET(C, "pad", "deadzone_right", v); }
        if (s_dirty[OV_S_CURVE]) { snprintf(v, sizeof v, "%.1f", k_curve[ov_value(OV_S_CURVE)]); SET(C, "pad", "curve_left", v); SET(C, "pad", "curve_right", v); }
        if (s_dirty[OV_S_RUMBLE] || s_dirty[OV_S_RUMBLE_STR]) { snprintf(v, sizeof v, "%d", c->rumble); SET(C, "rumble", "strength", v); }
        if (s_dirty[OV_S_FLIGHTSTICK]) SET(C, "joystick", "enabled", ov_value(OV_S_FLIGHTSTICK) ? "1" : "0");
        if (s_dirty_bind)
            for (i = INPUT_START; i < INPUT_PAD_CONTROL_COUNT; i++)
                SET(C, "pad", xbox_InputMap_ControlName(i), xbox_InputMap_SourceName(c->pad.source[i]));
    }
#undef SET
    if (!r) { memset(s_dirty, 0, sizeof s_dirty); s_dirty_bind = 0; }
    else fprintf(stderr, "[OVERLAY] could not write %s / %s\n", S, C);
    return r;
}

/* ── start-up: the menu shows what the game is using ── */
void ov_game_init(Nv2aVkDevice *d, Nv2aVkPresent *p)
{
    static const OvHooks h = { on_changed, on_remapped, on_opened, NULL };
    const ControlsConfig *c = xbox_InputControls();
    const char *e;
    int mode = OV_OUT_UNORM, i;
    s_p = p;
    ov_init(&h);
    ov_codex_load(getenv("CRIMSONSKIES_DIR"));   /* NULL: "game", as main.c */
    ov_set_display(p->extent.width, p->extent.height);
    ov_load(OV_S_LOOK, !cs_vk_classic());
    {
        uint32_t rw = (uint32_t)env_f("RECOMP_RENDER_W", 0), W = p->extent.width;
        ov_load(OV_S_RENDER, !rw || rw >= W ? 3 : rw <= 640 ? 0 : rw * 8 <= W * 5 ? 1 : 2);
    }
    {
        const char *a = getenv("RECOMP_ASPECT");
        float x = 0, y = 0, q;
        if (a && sscanf(a, "%f:%f", &x, &y) == 2 && y > 0) {
            q = x / y;
            ov_load(OV_S_ASPECT, q < 1.5f ? 1 : q < 2.0f ? 2 : q < 3.0f ? 3 : 4);
        } else ov_load(OV_S_ASPECT, a && !strcmp(a, "auto") ? 0 : 1);
    }
    ov_load(OV_S_HDR, p->hdr.mode != NV2A_HDR_OFF);   /* what runs (RECOMP_HDR asked, the display had it) */
    ov_load(OV_S_PAPER, (int)(p->hdr.paper + 0.5f));
    ov_load(OV_S_PEAK, (int)(p->hdr.peak + 0.5f));
    {
        float pulp = env_f("RECOMP_PULP", 0), grain = env_f("RECOMP_PULP_GRAIN", 0.5f);
        int st = 1;
        for (i = 2; i < 4; i++) if (fabsf(k_grain[i] - grain) < fabsf(k_grain[st] - grain)) st = i;
        ov_load(OV_S_PULP, pulp > 0 ? st : 0);
        ov_load(OV_S_PULP_STR, pulp > 0 ? (int)(pulp * 100 + 0.5f) : 60);
    }
    {
        const char *f = getenv("NV2A_TEX_FILTER");
        int an = (int)env_f("NV2A_TEX_ANISO", 1);
        ov_load(OV_S_FILTER, f && !strcmp(f, "bilinear") ? 0 : f && !strcmp(f, "nearest") ? 0 : an >= 16 ? 4 : an >= 8 ? 3 : an >= 4 ? 2 : 1);
    }
    if ((e = getenv("NV2A_TEX_PACK")) && *e) { snprintf(s_pack, sizeof s_pack, "%s", e); ov_load(OV_S_HDPACK, 1); }
    else { ov_load(OV_S_HDPACK, 0); ov_set_available(OV_S_HDPACK, 0); }
    ov_load(OV_S_DEADZONE, c->pad.deadzone_left);
    ov_load(OV_S_CURVE, c->curve[0] > 1.5f ? 1 : c->curve[0] < 0.9f ? 2 : 0);
    ov_load(OV_S_RUMBLE, c->rumble > 0);
    ov_load(OV_S_RUMBLE_STR, c->rumble > 0 ? c->rumble : 100);
    ov_load(OV_S_FLIGHTSTICK, c->joy_enabled);
    for (i = INPUT_START; i < INPUT_PAD_CONTROL_COUNT; i++) {
        const char *cn = xbox_InputMap_ControlName(i), *sn = xbox_InputMap_SourceName(c->pad.source[i]);
        if (cn && sn) ov_load_binding(cn, sn);
    }
    s_master = apu_audio_get("volume_master");
    ov_load(OV_S_VOL_MASTER, s_master);
    ov_load(OV_S_VOL_MUSIC, apu_audio_get("volume_music"));
    ov_load(OV_S_VOL_SFX, apu_audio_get("volume_effects"));
    ov_load(OV_S_VOL_VOICE, apu_audio_get("volume_voice"));
    ov_load(OV_S_HRTF, apu_audio_get("headphones") == 1);
    ov_load(OV_S_SKIP_INTROS, env_on("RECOMP_SKIP_INTROS"));
#ifdef __PROSPERO__   /* ps5-pad.c reads the console's pad itself: controls.ini is not used there */
    for (i = OV_S_REMAP; i <= OV_S_FLIGHTSTICK; i++) ov_set_available((OvSetting)i, 0);
#endif
    ov_set_restart(OV_S_ASPECT, 1); ov_set_restart(OV_S_HDR, 1); ov_set_restart(OV_S_FILTER, 1); ov_set_restart(OV_S_HDPACK, 1);
    if (p->hdr.mode == NV2A_HDR_OFF) { ov_set_restart(OV_S_PAPER, 1); ov_set_restart(OV_S_PEAK, 1); }
    if (p->hdr.mode == NV2A_HDR_PQ) mode = OV_OUT_PQ;
    else if (p->hdr.mode == NV2A_HDR_SCRGB) mode = OV_OUT_SCRGB;
    else if (p->format == VK_FORMAT_B8G8R8A8_SRGB || p->format == VK_FORMAT_R8G8B8A8_SRGB) mode = OV_OUT_SRGB;
    if (d && overlay_vk_init(d, p->format, mode, p->hdr.paper) != VK_SUCCESS)
        fprintf(stderr, "[OVERLAY] Vulkan setup failed: no settings menu\n");
    default_paths();
    fprintf(stderr, "[OVERLAY] ready: settings %s, controls %s\n", s_settings, s_controls);
}

int ov_game_blocks_input(void) { return ov_visible(); }

/* ── input that is not an SDL event: a test script and the console's pad ──
   Both run on the thread that draws the menu (nv2a_backend_vk.c vk_idle). */
#ifdef __PROSPERO__
#  define OV_PAD_GLYPHS OV_GLYPH_PS
int ps5_pad_buttons(uint32_t *buttons);   /* crimsonskies-recomp/ps5/ps5-pad.c */
void ps5_pad_haptic_tick(void);           /* ps5-pad.c: a short light vibration, if scePad has it */
/* Touchpad press opens and closes; Cross OK, Circle / Options back, Triangle default,
   L1 / R1 tabs, D-pad moves (scePad bits, ps5-pad.c). */
static void ps5_tick(void)
{
    static const struct { uint32_t bit; OvButton b; } k[] = {
        { 0x10, OV_UP }, { 0x40, OV_DOWN }, { 0x80, OV_LEFT }, { 0x20, OV_RIGHT }, { 0x4000, OV_OK },
        { 0x2000, OV_BACK }, { 0x8, OV_BACK }, { 0x1000, OV_RESET }, { 0x400, OV_TL }, { 0x800, OV_TR },
        { 0x100000, OV_OPEN } };
    static uint32_t was;
    uint32_t b, ch;
    if (!ps5_pad_buttons(&b)) return;
    ch = b ^ was; was = b;
    for (size_t i = 0; i < sizeof k / sizeof *k; i++) {
        int down = !!(b & k[i].bit);
        if (!(ch & k[i].bit)) continue;
        if (k[i].b == OV_OPEN) { if (down) { ov_press(OV_OPEN, 1, OV_GLYPH_PS); ov_press(OV_OPEN, 0, OV_GLYPH_PS); } }
        else if (ov_open() || !down) ov_press(k[i].b, down, OV_GLYPH_PS);
    }
}
#else
#  define OV_PAD_GLYPHS OV_GLYPH_XBOX
#endif

/* RECOMP_OV_SCRIPT=<ms>:<button>,... presses menu buttons at times from the first tick
   (open up down left right ok back tl tr reset), each held 100 ms. For test runs. */
static void script_tick(double t)
{
    static const char *const nm[OV_NBUTTONS] = { "up", "down", "left", "right", "ok", "back", "tl", "tr", "reset", "open" };
    static const char *p;
    static double t0, up_at;
    static int init, held = -1;
    char *e;
    double ms;
    size_t n;
    if (!init) { init = 1; p = getenv("RECOMP_OV_SCRIPT"); t0 = t; }
    if (held >= 0 && t >= up_at) { ov_press((OvButton)held, 0, OV_PAD_GLYPHS); held = -1; }
    if (!p || !*p || held >= 0) return;
    ms = strtod(p, &e);
    if (*e != ':' || (t - t0) * 1000 < ms) return;
    n = strcspn(e + 1, ",");
    for (int i = 0; i < OV_NBUTTONS; i++)
        if (strlen(nm[i]) == n && !strncmp(e + 1, nm[i], n)) {
            fprintf(stderr, "[OVERLAY] script %.0f ms: %s\n", (t - t0) * 1000, nm[i]);
            ov_press((OvButton)i, 1, OV_PAD_GLYPHS);
            held = i; up_at = t + 0.1;
        }
    p = e + 1 + n;
    if (*p == ',') p++;
}

/* ── menu feel: a soft click (made here, no asset) and, on PS5, a short DualSense tick
   whenever the highlight, tab, list or a value moves. The bridge mixer is summed after the
   master mute the pause applies, so the click is scaled by the player's Master x Effects. ── */
#define CLICK_N 1200   /* 25 ms at 48 kHz, mono */
static int16_t s_click[CLICK_N];
static int s_click_slot = -2;
static void click(void)
{
    APUMixerVoice *v;
    if (s_click_slot == -2) {   /* first use: a 2.2 kHz tick with a 4 ms decay and a breath of noise */
        uint32_t r = 22695477u;
        for (int i = 0; i < CLICK_N; i++) {
            double t = i / 48000.0;
            r = r * 1664525u + 1013904223u;
            s_click[i] = (int16_t)(32767 * (0.20 * exp(-t / 0.004) * sin(2 * M_PI * 2200 * t)
                                            + 0.06 * exp(-t / 0.0015) * ((double)(r >> 8) / (1u << 24) * 2 - 1)));
        }
        s_click_slot = apu_mixer_alloc_voice();
    }
    if (s_click_slot < 0 || !(v = apu_mixer_get_voice(s_click_slot))) return;
    apu_mixer_stop(s_click_slot);
    v->pcm_data = s_click; v->pcm_bytes = sizeof s_click; v->num_channels = 1; v->sample_rate = 48000;
    v->volume = (float)(ov_value(OV_S_VOL_MASTER) * ov_value(OV_S_VOL_SFX)) / 10000.0f;
    apu_mixer_set_position(s_click_slot, 0);
    apu_mixer_play(s_click_slot, 0);
#ifdef __PROSPERO__
    ps5_pad_haptic_tick();
#endif
}
static void feel_tick(void)
{
    static uint32_t was;
    const OvState *st = ov_state();
    uint32_t sig = 2166136261u;
    int f[6];
    f[0] = st->tab; f[1] = st->focus; f[2] = st->sub; f[3] = st->subfocus; f[4] = st->capture; f[5] = 0;
    for (int i = 0; i < OV_S_COUNT; i++) f[5] = f[5] * 31 + st->val[i];
    for (int i = 0; i < 6; i++) sig = (sig ^ (uint32_t)f[i]) * 16777619u;
    if (ov_open() && was && sig != was) click();
    was = ov_open() ? sig : 0;
}

void ov_game_tick(void)
{
    static double next;
    double t = ov_clock();
    if (t < next) return;
    next = t + 0.008;   /* ~120 Hz is plenty for buttons */
    script_tick(t);
#ifdef __PROSPERO__
    ps5_tick();
#endif
    feel_tick();
}
int ov_game_wants_frames(void) { return ov_visible(); }

/* ── SDL input: opens with the Guide/PS button, the touchpad, Back+Start or F1 ── */
static OvGlyphs pad_glyphs(SDL_JoystickID id)
{
#if SDL_VERSION_ATLEAST(2, 0, 12)
    SDL_GameController *gc = SDL_GameControllerFromInstanceID(id);
    SDL_GameControllerType t = gc ? SDL_GameControllerGetType(gc) : SDL_CONTROLLER_TYPE_UNKNOWN;
    if (t == SDL_CONTROLLER_TYPE_PS3 || t == SDL_CONTROLLER_TYPE_PS4
#  if SDL_VERSION_ATLEAST(2, 0, 14)
        || t == SDL_CONTROLLER_TYPE_PS5
#  endif
        ) return OV_GLYPH_PS;
#else
    (void)id;
#endif
    return OV_GLYPH_XBOX;
}
static const char *const k_btn_src[] = {   /* SDL_GameControllerButton -> controls.ini source */
    "south", "east", "west", "north", "back", "guide", "start", "left_stick_click", "right_stick_click",
    "left_shoulder", "right_shoulder", "dpad_up", "dpad_down", "dpad_left", "dpad_right",
    "misc1", "paddle1", "paddle2", "paddle3", "paddle4", "touchpad" };
static int s_back_down, s_start_down, s_axis_dir[2];

int ov_game_sdl_event(const union SDL_Event *ev)
{
    const SDL_Event *e = (const SDL_Event *)ev;
    OvButton b = OV_NBUTTONS;
    int down;
    switch (e->type) {
    case SDL_CONTROLLERBUTTONDOWN: case SDL_CONTROLLERBUTTONUP: {
        int btn = e->cbutton.button;
        OvGlyphs g = pad_glyphs(e->cbutton.which);
        down = e->type == SDL_CONTROLLERBUTTONDOWN;
        if (btn == SDL_CONTROLLER_BUTTON_BACK) s_back_down = down;
        if (btn == SDL_CONTROLLER_BUTTON_START) s_start_down = down;
        if (down && ov_capturing() && btn != SDL_CONTROLLER_BUTTON_GUIDE && btn < (int)(sizeof k_btn_src / sizeof *k_btn_src)) {
            ov_capture(k_btn_src[btn]);
            return 1;
        }
        switch (btn) {
        case SDL_CONTROLLER_BUTTON_A: b = OV_OK; break;
        case SDL_CONTROLLER_BUTTON_B: b = OV_BACK; break;
        case SDL_CONTROLLER_BUTTON_Y: b = OV_RESET; break;
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: b = OV_TL; break;
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: b = OV_TR; break;
        case SDL_CONTROLLER_BUTTON_DPAD_UP: b = OV_UP; break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN: b = OV_DOWN; break;
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT: b = OV_LEFT; break;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: b = OV_RIGHT; break;
        case SDL_CONTROLLER_BUTTON_GUIDE: b = OV_OPEN; break;
#if SDL_VERSION_ATLEAST(2, 0, 14)
        case SDL_CONTROLLER_BUTTON_TOUCHPAD: b = OV_OPEN; break;
#endif
        case SDL_CONTROLLER_BUTTON_BACK: case SDL_CONTROLLER_BUTTON_START:
            if (down && s_back_down && s_start_down) b = OV_OPEN;
            else if (ov_open() && btn == SDL_CONTROLLER_BUTTON_START) b = OV_BACK;   /* Start also resumes */
            break;
        default: break;
        }
        if (b == OV_NBUTTONS) return ov_open();
        if (b == OV_OPEN) {   /* an edge: the chord's release comes from other buttons */
            if (down) { ov_press(b, 1, g); ov_press(b, 0, g); }
            return 1;
        }
        if (!ov_open()) return 0;
        ov_press(b, down, g);
        return 1;
    }
    case SDL_CONTROLLERAXISMOTION: {
        int a = e->caxis.axis, v = e->caxis.value;
        OvGlyphs g = pad_glyphs(e->caxis.which);
        if (ov_capturing() && v > 16000 && (a == SDL_CONTROLLER_AXIS_TRIGGERLEFT || a == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)) {
            ov_capture(a == SDL_CONTROLLER_AXIS_TRIGGERLEFT ? "left_trigger" : "right_trigger");
            return 1;
        }
        if (a == SDL_CONTROLLER_AXIS_LEFTX || a == SDL_CONTROLLER_AXIS_LEFTY) {
            int k = a == SDL_CONTROLLER_AXIS_LEFTY, dir = v > 18000 ? 1 : v < -18000 ? -1 : 0;
            int was = s_axis_dir[k];
            if (abs(v) > 12000 && was) dir = was;   /* hysteresis */
            if (dir != was) {
                OvButton neg = k ? OV_UP : OV_LEFT, pos = k ? OV_DOWN : OV_RIGHT;
                if (was) ov_press(was < 0 ? neg : pos, 0, g);
                if (dir && ov_open()) ov_press(dir < 0 ? neg : pos, 1, g);
                s_axis_dir[k] = dir;
            }
        }
        return ov_open();
    }
    case SDL_KEYDOWN: case SDL_KEYUP:
        down = e->type == SDL_KEYDOWN;
        if (e->key.repeat) return ov_open();
        switch (e->key.keysym.sym) {
        case SDLK_F1: b = OV_OPEN; break;
        case SDLK_UP: b = OV_UP; break;
        case SDLK_DOWN: b = OV_DOWN; break;
        case SDLK_LEFT: b = OV_LEFT; break;
        case SDLK_RIGHT: b = OV_RIGHT; break;
        case SDLK_RETURN: case SDLK_SPACE: b = OV_OK; break;
        case SDLK_ESCAPE: case SDLK_BACKSPACE: b = OV_BACK; break;
        case SDLK_q: b = OV_TL; break;
        case SDLK_e: b = OV_TR; break;
        case SDLK_r: b = OV_RESET; break;
        default: break;
        }
        if (b == OV_NBUTTONS || (b != OV_OPEN && !ov_open())) return ov_open();
        ov_press(b, down, OV_GLYPH_KB);
        return 1;
    default:
        return 0;
    }
}
