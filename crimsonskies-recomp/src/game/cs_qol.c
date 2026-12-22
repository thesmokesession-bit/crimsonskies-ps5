/* cs_qol.c - player conveniences: settings.ini, skip the intro movies, Discord
 * status. See cs_qol.h and phase3-input/settings.ini.
 *
 * Game hooks go through recomp_lookup_manual (indirect calls only: a direct
 * call in gen/ cannot be hooked without a regen), so nothing here changes the
 * recompiler's output or the release's gen/ hash list. */
#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cs_qol.h"

#ifdef _WIN32
#  include <windows.h>
#  include <direct.h>
#  define qol_mkdir(p) _mkdir(p)
#  define strcasecmp_qol _stricmp
#  define strncasecmp_qol _strnicmp
static int setenv(const char *n, const char *v, int over)
{
    return (!over && getenv(n)) ? 0 : _putenv_s(n, v);
}
#else
#  include <strings.h>
#  include <sys/stat.h>
#  ifndef __PROSPERO__
#    include <pthread.h>
#    include <sys/socket.h>
#    include <sys/time.h>
#    include <sys/un.h>
#    include <unistd.h>
#  endif
#  define strcasecmp_qol strcasecmp
#  define strncasecmp_qol strncasecmp
#  define qol_mkdir(p) mkdir(p, 0755)
#  ifdef MSG_NOSIGNAL
#    define MSG_NOSIGNAL_QOL MSG_NOSIGNAL   /* Discord quitting must not SIGPIPE the game */
#  else
#    define MSG_NOSIGNAL_QOL 0              /* macOS: SO_NOSIGPIPE below */
#  endif
#endif

static int env_on(const char *n) { const char *e = getenv(n); return e && *e && *e != '0'; }

/* ── settings.ini ──────────────────────────────────────────────────────── */

/* friendly name -> the variable the runtime reads */
static const char *const k_settings[][3] = {
    { "video", "aspect", "RECOMP_ASPECT" },
    { "video", "fullscreen", "RECOMP_FULLSCREEN" },
    { "video", "window_scale", "RECOMP_WINDOW_SCALE" },
    { "video", "render_width", "RECOMP_RENDER_W" },
    { "video", "render_height", "RECOMP_RENDER_H" },
    { "video", "fit", "NV2A_PRESENT_FIT" },
    { "video", "movie_fit", "RECOMP_MOVIE_FIT" },
    { "video", "present_mode", "NV2A_PRESENT_MODE" },
    { "video", "filter", "NV2A_TEX_FILTER" },
    { "video", "aniso", "NV2A_TEX_ANISO" },
    { "game", "skip_intros", "RECOMP_SKIP_INTROS" },
    { "controls", "file", "RECOMP_INPUT_CONFIG" },
    { "controls", "keyboard", "RECOMP_KEYBOARD" },
    { "controls", "rumble", "RECOMP_RUMBLE" },
    { "online", "enabled", "RECOMP_NET" },
    { "online", "room", "RECOMP_NET_ROOM" },
    { "online", "port", "RECOMP_NET_PORT" },
    { "discord", "enabled", "RECOMP_DISCORD" },
    { "discord", "app_id", "RECOMP_DISCORD_APP_ID" },
};

static char s_dir[1024], s_file[1100];   /* the settings folder and file in use */
static int s_loaded = -1;                /* lines applied; -1 = no file */

static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}

/* A setting's variable: the table, or a raw RECOMP_ / NV2A_ / CRIMSONSKIES_ name. */
static const char *setting_env(const char *sec, const char *key)
{
    size_t i;
    for (i = 0; i < sizeof k_settings / sizeof k_settings[0]; i++)
        if (!strcmp(sec, k_settings[i][0]) && !strcmp(key, k_settings[i][1]))
            return k_settings[i][2];
    if (!strncmp(key, "RECOMP_", 7) || !strncmp(key, "NV2A_", 5) || !strncmp(key, "CRIMSONSKIES_", 13))
        return key;
    return NULL;
}

/* Apply ini text: each set value becomes its variable unless the environment
 * already has it. Returns lines applied; bad lines are logged. */
int cs_qol_settings_apply(const char *text)
{
    char sec[32] = "", line[1024];
    int n = 0, lineno = 0;
    const char *p = text;

    while (*p) {
        size_t len = strcspn(p, "\n");
        char *s, *eq;
        const char *env;
        snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line ? len : sizeof line - 1), p);
        p += len + (p[len] == '\n');
        lineno++;
        s = line + strcspn(line, ";#");
        *s = 0;
        s = trim(line);
        if (!*s) continue;
        if (*s == '[') {
            snprintf(sec, sizeof sec, "%.*s", (int)strcspn(s + 1, "]"), s + 1);
            continue;
        }
        if (!(eq = strchr(s, '=')) || (*eq = 0, !(env = setting_env(sec, trim(s))))) {
            fprintf(stderr, "[SETTINGS] line %d ignored: '%s' in [%s]\n", lineno, trim(s), sec);
            continue;
        }
        s = trim(eq + 1);
        if (!*s) continue;                 /* blank = the built-in default */
        if (!strcmp(env, "RECOMP_INPUT_CONFIG") && s[0] != '/' && s[0] != '\\' && s[1] != ':' && s_dir[0]) {
            char path[1200];               /* relative to the settings folder */
            snprintf(path, sizeof path, "%s/%s", s_dir, s);
            setenv(env, path, 0);
        } else
            setenv(env, s, 0);
        n++;
    }
    return n;
}

#ifdef CS_RELEASE
static void settings_dir(char *out, size_t n)
{
#if defined(__PROSPERO__)
    snprintf(out, n, "/data/homebrew/PPSA53021");
#elif defined(_WIN32)
    const char *a = getenv("APPDATA");
    snprintf(out, n, "%s\\CrimsonSkiesRecomp", a ? a : ".");
#elif defined(__APPLE__)
    const char *h = getenv("HOME");
    snprintf(out, n, "%s/Library/Application Support/CrimsonSkiesRecomp", h ? h : ".");
#else
    const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    if (x && *x) snprintf(out, n, "%s/CrimsonSkiesRecomp", x);
    else snprintf(out, n, "%s/.config/CrimsonSkiesRecomp", h ? h : ".");
#endif
}

/* The template written on a release's first start: every setting, commented
 * out at its default, so the player edits a line instead of reading docs. */
static const char k_template[] =
    "; Crimson Skies settings. Uncomment a line (remove the first ;) and change\n"
    "; it; read at every start. An environment variable of the same name wins.\n"
    "; Any RECOMP_* / NV2A_* variable can also be set here as NAME = value.\n"
    "[video]\n"
    "; aspect = 16:9          ; 4:3 = the original picture; 16:9, 21:9 = widescreen\n"
    "; fullscreen = 1\n"
    "; window_scale = 2       ; window size in multiples of 640x480\n"
    "; render_width = 0       ; internal resolution; 0 = the window or screen size\n"
    "; render_height = 0\n"
    "; fit = fill             ; fill the screen, or aspect (keep shape, bars)\n"
    "; movie_fit = aspect     ; movies: aspect (4:3 with bars) or fill\n"
    "; present_mode = fifo    ; fifo (vsync), mailbox, immediate (no vsync)\n"
    "; filter = trilinear     ; texture filter: nearest, bilinear, trilinear\n"
    "; aniso = 16             ; anisotropic filtering, 1-16\n"
    "[game]\n"
    "; skip_intros = 1        ; skip the publisher/studio logos and the first attract movie\n"
    "[controls]\n"
    "; file = controls.ini    ; next to this file (pads, keyboard, flight sticks)\n"
    "; keyboard = 1\n"
    "[online]\n"
    "; enabled = 0\n"
    "; room =\n"
    "[discord]\n"
    "; enabled = 0            ; show what you are flying in Discord\n"
    "; app_id =               ; a Discord application ID (discord.com/developers)\n";
#endif

/* Before main(): every RECOMP_* the player set in settings.ini is in the
 * environment by the time main.c, cs_firstrun.c and the runtime read it. */
void cs_qol_settings_load(void)
{
    const char *path = getenv("RECOMP_SETTINGS");
    char ctl[1200];
    FILE *f;
    long size;
    char *text;
    static int done;

    if (done++) return;   /* ps5-support.c calls it early, the constructor again */
    if (path && *path)
        snprintf(s_file, sizeof s_file, "%s", path);
    else {
#ifdef CS_RELEASE
        settings_dir(s_dir, sizeof s_dir);
        for (char *q = s_dir + 1; *q; q++)   /* mkdir -p */
            if (*q == '/' || *q == '\\') { char ch = *q; *q = 0; qol_mkdir(s_dir); *q = ch; }
        qol_mkdir(s_dir);
        snprintf(s_file, sizeof s_file, "%s/settings.ini", s_dir);
        if (!(f = fopen(s_file, "r")) && (f = fopen(s_file, "w")) != NULL)
            fputs(k_template, f);
        if (f) fclose(f);
#else
        snprintf(s_file, sizeof s_file, "settings.ini");   /* dev runs: the working dir only */
#endif
    }
    setenv("RECOMP_SETTINGS", s_file, 0);   /* the settings menu writes the same file */
    if (!s_dir[0]) {                     /* the folder of the file, for relative paths */
        const char *sl = strrchr(s_file, '/'), *bs = strrchr(s_file, '\\');
        if (bs > sl) sl = bs;
        snprintf(s_dir, sizeof s_dir, "%.*s", sl ? (int)(sl - s_file) : 1, sl ? s_file : ".");
    }
    if ((f = fopen(s_file, "rb")) != NULL) {
        fseek(f, 0, SEEK_END);
        size = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (size >= 0 && (text = (char *)calloc(1, (size_t)size + 1)) != NULL) {
            if (fread(text, 1, (size_t)size, f) == (size_t)size)
                s_loaded = cs_qol_settings_apply(text);
            free(text);
        }
        fclose(f);
    }
    /* controls.ini next to settings.ini, when the player has one there */
    snprintf(ctl, sizeof ctl, "%s/controls.ini", s_dir);
    if ((f = fopen(ctl, "r")) != NULL) {
        fclose(f);
        setenv("RECOMP_INPUT_CONFIG", ctl, 0);
    }
#ifdef CS_RELEASE
    setenv("RECOMP_SKIP_INTROS", "1", 0);   /* a release starts at the title */
#endif
}

#if defined(_MSC_VER)
#  pragma section(".CRT$XCU", read)
static void cs_qol_ctor(void) { cs_qol_settings_load(); }
__declspec(allocate(".CRT$XCU")) static void (*s_ctor)(void) = cs_qol_ctor;
#else
__attribute__((constructor)) static void cs_qol_ctor(void) { cs_qol_settings_load(); }
#endif

/* ── intro movies ──────────────────────────────────────────────────────── */

/* The splash chain (data.zip ca/res/splash*_screen.db): Splash plays
 * MS_game_studios.bik, Splash2 fasalogo.bik, Splash3 AttractMode.bik, each a
 * SimpleMovieChooser whose command ("PopMenu; goto Splash2" ...) runs once its
 * movie is over. Story cutscenes have other names; the title and main menu
 * play AttractMode.bik through AttractMovieWidget, which is not hooked. */
int cs_qol_is_intro(const char *name)
{
    static const char *const k_intros[] = { "ms_game_studios", "fasalogo", "attractmode" };
    const char *b = name, *p;
    size_t i, n;

    for (p = name; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':') b = p + 1;
    n = strcspn(b, ".");
    if (b[n] && strcasecmp_qol(b + n, ".bik")) return 0;
    for (i = 0; i < sizeof k_intros / sizeof k_intros[0]; i++)
        if (strlen(k_intros[i]) == n && !strncasecmp_qol(b, k_intros[i], n)) return 1;
    return 0;
}

#ifdef _MSC_VER
#  define QOL_TLS __declspec(thread)
#else
#  define QOL_TLS _Thread_local
#endif
#ifndef RECOMP_REGFILE /* PS5: platform/recomp_regfile.h */
extern QOL_TLS uint32_t g_eax, g_ecx, g_esp;
#endif
extern ptrdiff_t g_xbox_mem_offset;
typedef void (*qol_fn)(void);
extern qol_fn recomp_lookup(uint32_t xbox_va);   /* gen dispatch: no gen names here */

#define QOL_PTR(va) ((char *)((uintptr_t)(uint32_t)(va) + g_xbox_mem_offset))

/* SimpleMovieChooser start (vtable slot, 0x000BFE70), thiscall, plain ret:
 * MoviePlayer::Play(this + 0x158 = the .bik name, 0, 0). Not calling it
 * leaves the player's "playing" byte (+0x128) at 0, so the chooser's update
 * (0x000BFDC0) runs its command on the next frame: the next screen. */
static void chooser_start(void)
{
    char name[257];

    snprintf(name, sizeof name, "%s", QOL_PTR(g_ecx + 0x158));   /* 256-byte field */
    if (cs_qol_is_intro(name)) {
        fprintf(stderr, "[QOL] skipped intro %s\n", name);
        g_esp += 4;                      /* ret */
        return;
    }
    recomp_lookup(0x000BFE70u)();
}

/* ── Discord status ────────────────────────────────────────────────────
 * Discord's local IPC, no SDK: frames of (opcode u32, length u32, JSON) over
 * discord-ipc-N, a Unix socket in $XDG_RUNTIME_DIR / $TMPDIR / /tmp, or the
 * named pipe \\.\pipe\discord-ipc-N on Windows. Op 0 = handshake
 * {"v":1,"client_id":ID}; op 1 = a command (SET_ACTIVITY). Off unless
 * RECOMP_DISCORD=1 and RECOMP_DISCORD_APP_ID is set; Discord not running =
 * nothing happens (retried every 15 s). */

static char s_status[2][128] = { "In menus", "" };   /* details, state */
static volatile int s_status_gen = 1;

/* ponytail: unlocked; a reader can catch a half-written line, which the next
 * update (one per status change) replaces. A lock if that is ever seen. */
void cs_qol_status(const char *details, const char *state)
{
    if (!strcmp(s_status[0], details) && !strcmp(s_status[1], state ? state : "")) return;
    snprintf(s_status[0], sizeof s_status[0], "%s", details);
    snprintf(s_status[1], sizeof s_status[1], "%s", state ? state : "");
    s_status_gen++;
}

#ifndef __PROSPERO__   /* PC only: no Discord on the console */
#ifdef _WIN32
typedef HANDLE qol_ipc;
#  define QOL_IPC_NONE INVALID_HANDLE_VALUE
static qol_ipc ipc_open(void)
{
    char name[64];
    int i;
    for (i = 0; i < 10; i++) {
        HANDLE h;
        snprintf(name, sizeof name, "\\\\.\\pipe\\discord-ipc-%d", i);
        h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) return h;
    }
    return QOL_IPC_NONE;
}
static int ipc_write(qol_ipc h, const void *p, int n) { DWORD w; return WriteFile(h, p, (DWORD)n, &w, NULL) && (int)w == n; }
static int ipc_read(qol_ipc h, void *p, int n) { DWORD r; return ReadFile(h, p, (DWORD)n, &r, NULL) ? (int)r : -1; }
static void ipc_close(qol_ipc h) { CloseHandle(h); }
static void qol_sleep(int ms) { Sleep((DWORD)ms); }
static long qol_pid(void) { return (long)GetCurrentProcessId(); }
#else
typedef int qol_ipc;
#  define QOL_IPC_NONE (-1)
static qol_ipc ipc_open(void)
{
    const char *dirs[] = { getenv("XDG_RUNTIME_DIR"), getenv("TMPDIR"), getenv("TMP"), getenv("TEMP"), "/tmp" };
    struct sockaddr_un a;
    struct timeval tv = { 2, 0 };
    size_t d;
    int i, fd;
    for (d = 0; d < sizeof dirs / sizeof dirs[0]; d++)
        for (i = 0; dirs[d] && i < 10; i++) {
            memset(&a, 0, sizeof a);
            a.sun_family = AF_UNIX;
            snprintf(a.sun_path, sizeof a.sun_path, "%s/discord-ipc-%d", dirs[d], i);
            if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0) return QOL_IPC_NONE;
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#  ifdef SO_NOSIGPIPE
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &(int){ 1 }, sizeof(int));
#  endif
            if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0) return fd;
            close(fd);
        }
    return QOL_IPC_NONE;
}
static int ipc_write(qol_ipc fd, const void *p, int n) { return send(fd, p, (size_t)n, MSG_NOSIGNAL_QOL) == n; }
static int ipc_read(qol_ipc fd, void *p, int n) { return (int)recv(fd, p, (size_t)n, 0); }
static void ipc_close(qol_ipc fd) { close(fd); }
static void qol_sleep(int ms) { usleep((useconds_t)ms * 1000); }
static long qol_pid(void) { return (long)getpid(); }
#endif

/* One frame out, then Discord's answer read and dropped. 1 = ok. */
static int ipc_frame(qol_ipc h, uint32_t op, const char *json)
{
    unsigned char hdr[8], buf[4096];
    uint32_t n = (uint32_t)strlen(json), i, len;
    int got;
    for (i = 0; i < 4; i++) { hdr[i] = (unsigned char)(op >> 8 * i); hdr[4 + i] = (unsigned char)(n >> 8 * i); }
    if (!ipc_write(h, hdr, 8) || !ipc_write(h, json, (int)n)) return 0;
    for (i = 0; i < 8; i += (uint32_t)got)
        if ((got = ipc_read(h, hdr + i, (int)(8 - i))) <= 0) return 0;
    len = hdr[4] | hdr[5] << 8 | hdr[6] << 16 | (uint32_t)hdr[7] << 24;
    if ((hdr[0] | hdr[1] | hdr[2] | hdr[3]) == 2) return 0;   /* op 2: Discord closed us */
    while (len) {
        if ((got = ipc_read(h, buf, (int)(len < sizeof buf ? len : sizeof buf))) <= 0) return 0;
        len -= (uint32_t)got;
    }
    return 1;
}

/* s as a JSON string body: quotes, backslashes and control bytes escaped */
static void json_str(char *out, size_t n, const char *s)
{
    size_t k = 0;
    for (; *s && k + 7 < n; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') { out[k++] = '\\'; out[k++] = (char)ch; }
        else if (ch < 32) k += (size_t)snprintf(out + k, n - k, "\\u%04x", ch);
        else out[k++] = (char)ch;
    }
    out[k] = 0;
}

static void discord_loop(void)
{
    const char *id = getenv("RECOMP_DISCORD_APP_ID");
    char msg[1024], d[260], st[260], cid[64];
    qol_ipc h = QOL_IPC_NONE;
    long start = (long)time(NULL), nonce = 0;
    int sent = 0;

    json_str(cid, sizeof cid, id);
    for (;;) {
        if (h == QOL_IPC_NONE) {
            if ((h = ipc_open()) == QOL_IPC_NONE) { qol_sleep(15000); continue; }
            snprintf(msg, sizeof msg, "{\"v\":1,\"client_id\":\"%s\"}", cid);
            if (!ipc_frame(h, 0, msg)) { ipc_close(h); h = QOL_IPC_NONE; qol_sleep(15000); continue; }
            fprintf(stderr, "[DISCORD] connected\n");
            sent = 0;
        }
        if (sent != s_status_gen) {
            sent = s_status_gen;
            json_str(d, sizeof d, s_status[0]);
            json_str(st, sizeof st, s_status[1]);
            snprintf(msg, sizeof msg, "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%ld,\"activity\":"
                     "{\"details\":\"%s\"%s%s%s,\"timestamps\":{\"start\":%ld}}},\"nonce\":\"%ld\"}",
                     qol_pid(), d, st[0] ? ",\"state\":\"" : "", st, st[0] ? "\"" : "", start, ++nonce);
            if (!ipc_frame(h, 1, msg)) { ipc_close(h); h = QOL_IPC_NONE; continue; }
        }
        qol_sleep(1000);
    }
}

#ifdef _WIN32
static DWORD WINAPI discord_thread(LPVOID p) { (void)p; discord_loop(); return 0; }
#else
static void *discord_thread(void *p) { (void)p; discord_loop(); return NULL; }
#endif

void cs_qol_discord_start(void)
{
    static int started;
    const char *id = getenv("RECOMP_DISCORD_APP_ID");
    if (started || !env_on("RECOMP_DISCORD") || !id || !*id) return;
    started = 1;
#ifdef _WIN32
    CloseHandle(CreateThread(NULL, 0, discord_thread, NULL, 0, NULL));
#else
    {
        pthread_t t;
        if (pthread_create(&t, NULL, discord_thread, NULL) == 0) pthread_detach(t);
    }
#endif
}
#else
void cs_qol_discord_start(void) {}
#endif


/* What Discord shows, from two console commands the UI runs as text
 * (command table at 0x002E4300.., entries {name, flags, handler, help}):
 *   "mission [-build1] <path>"  handler 0x00022040   (UI string 0x00295D1C)
 *   "endmission"                handler 0x00026330
 * Both stdcall (argv, argc), ret 8; argv is an array of 0x20-byte strings,
 * text inline at +8 while the capacity at +0x1C is below 16, else at [+8]. */
#define QOL_U32(va) (*(volatile uint32_t *)QOL_PTR(va))

static const char *qol_arg(uint32_t argv, int i)
{
    uint32_t o = argv + 0x20u * (uint32_t)i;
    return QOL_U32(o + 0x1C) < 16 ? QOL_PTR(o + 8) : QOL_PTR(QOL_U32(o + 8));
}

/* "<dir>\\SH_Tutorial.bin" -> "SH Tutorial"; mp_* maps are multiplayer */
void cs_qol_mission_status(const char *path)
{
    char name[96], state[96] = "";
    const char *b = path, *p, *room = getenv("RECOMP_NET_ROOM");
    size_t i;
    for (p = path; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':') b = p + 1;
    snprintf(name, sizeof name, "%.*s", (int)strcspn(b, "."), b);
    for (i = 0; name[i]; i++)
        if (name[i] == '_') name[i] = ' ';
    if (!strncasecmp_qol(b, "mp_", 3)) {
        if (env_on("RECOMP_NET") && room && *room)
            snprintf(state, sizeof state, "Online: room %s", room);
        snprintf(name, sizeof name, "Multiplayer: %.*s", (int)strcspn(b + 3, "."), b + 3);
    }
    cs_qol_status(name, state);
}

static void cmd_mission(void)
{
    uint32_t argv = QOL_U32(g_esp + 4);
    int argc = (int)QOL_U32(g_esp + 8), i;
    for (i = argc - 1; i > 0 && i < 16; i--)
        if (qol_arg(argv, i)[0] != '-') {
            cs_qol_mission_status(qol_arg(argv, i));
            break;
        }
    recomp_lookup(0x00022040u)();
}

static void cmd_endmission(void)
{
    recomp_lookup(0x00026330u)();
    cs_qol_status("In menus", NULL);
}

/* ── frame cap (PROGRESS-CHECKLIST.md section 2) ───────────────────────────── */

/* The 30 fps cap is the game's own limiter, not D3D (its present interval is
 * ONE): sub_00130380 spins on Timer::Tick (sub_0012FB70) until the frame has
 * taken the period at app+8 (1/30 NTSC, 1/25 PAL; app = [0x003219CC]).
 * CS_FPS_CAP=<n> rewrites that period to 1/n before every Game::Update
 * (0x000467B0, reached through an indirect call); 0 = no limiter (D3D's
 * vblank is then the cap). Unset: not hooked, stock behaviour.
 * The sim's dt is the frame time in whole ms (app+0x20 -> [0x003219AC],
 * _ftol2 truncation): at 60 fps 16.68 ms reads 16, game time runs ~4% slow.
 * The game also loses a frame's render time when Game::Update itself takes
 * longer than the period: the loop-end Tick (0x0013070C) then fires too and
 * its short ms replaces the frame's (never at 30 fps, often at 60: 1080p Mac
 * mission game clock x0.80-0.90 in busy windows, 14002). The carry gives the
 * sim the wall time since the last Update instead, in whole ms with the
 * fraction kept (CS_DT_CARRY=0 off); a gap over 250 ms (load) resets it. */
#define CS_APP_VA       0x003219CCu
#define CS_FRAME_MS_VA  0x003219ACu
#define CS_GAME_SECS_VA 0x003219C0u   /* sum of clamped dt, the game's clock */
extern uint64_t xbox_HostNowNs(void);
static int s_fps_cap = -1, s_dt_carry;

static uint64_t qol_u64(uint32_t va)
{
    return (uint64_t)QOL_U32(va) | (uint64_t)QOL_U32(va + 4) << 32;
}

/* Profile ([FPS] main line): the main thread inside / outside Game::Update, its time
   blocked in waits (win32_compat.c), the walk thread's busy time and D3D kick waits.
   Weak: a host without them reads 0. */
extern volatile uint32_t g_guest_main_tid __attribute__((weak));
extern uint64_t g_guest_main_wait_ns __attribute__((weak)), g_nv2a_walk_ns __attribute__((weak)),
                g_nv2a_kickwait_ns __attribute__((weak)), g_guest_main_cpuwait_ns __attribute__((weak));
extern uint32_t GetCurrentThreadId(void);
extern uint64_t g_guest_main_kind_ns[3] __attribute__((weak));
extern void xbox_MainWaitReport(double per) __attribute__((weak));
extern int xbox_MainWaitFrame(char *buf, int size) __attribute__((weak));
static uint64_t mp_upd_ns, mp_upd_wait_ns;
static uint64_t mp_get(uint64_t *p) { return p ? *p : 0; }

/* CS_PROF_US=<us> (diag): sample the guest main thread's host PC every <us> us (a timer thread sends it
 * SIGPROF; the handler stores uc's PC). Every [FPS] report prints the top PCs and the runtime address of
 * game_update_capped; symbolize offline with the unstripped ELF (jobs/ps5-elf/<hash>.unstripped):
 * ELF address = PC - (anchor - ELF address of game_update_capped). */
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__PROSPERO__)
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#define PROF_N 65536u
static uint64_t prof_pc[PROF_N];
static volatile uint32_t prof_n;
static pthread_t prof_main;
/* CS_PROF_THREAD=walk|record (diag, with CS_PROF_US): sample the NV2A walk thread (nv2a_pb_scan.c) or the
   Vulkan record thread (nv2a_backend_vk.c rq_main) instead of the main thread. Same [PROF] report. */
extern pthread_t g_nv2a_walk_thread __attribute__((weak)), g_nv2a_rq_thread __attribute__((weak));
extern volatile int g_nv2a_walk_thread_ok __attribute__((weak)), g_nv2a_rq_thread_ok __attribute__((weak));
static int prof_who;   /* 0 main, 1 walk, 2 record */
static void prof_sig(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = (ucontext_t *)ctx;
    uint64_t pc;
    uint32_t i = prof_n;
    (void)sig; (void)si;
#if defined(__APPLE__) && defined(__aarch64__)
    pc = (uint64_t)uc->uc_mcontext->__ss.__pc;
#elif defined(__APPLE__)
    pc = (uint64_t)uc->uc_mcontext->__ss.__rip;
#else
    pc = (uint64_t)uc->uc_mcontext.mc_rip;
#endif
    if (i < PROF_N) { prof_pc[i] = pc; prof_n = i + 1; }
}
static void *prof_thread(void *a)
{
    useconds_t us = (useconds_t)(uintptr_t)a;
    for (;;) {
        usleep(us);
        if (prof_who == 1) { if (&g_nv2a_walk_thread_ok && g_nv2a_walk_thread_ok) pthread_kill(g_nv2a_walk_thread, SIGPROF); }
        else if (prof_who == 2) { if (&g_nv2a_rq_thread_ok && g_nv2a_rq_thread_ok) pthread_kill(g_nv2a_rq_thread, SIGPROF); }
        else pthread_kill(prof_main, SIGPROF);
    }
    return NULL;
}
static void game_update_capped(void);
static void prof_start(void)
{
    static int done;
    const char *e;
    struct sigaction sa;
    pthread_t t;
    if (done) return;
    done = 1;
    if (!(e = getenv("CS_PROF_US")) || atoi(e) <= 0) return;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = prof_sig;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, NULL);
    prof_main = pthread_self();
    {   const char *w = getenv("CS_PROF_THREAD");
        prof_who = w && !strcmp(w, "walk") ? 1 : w && !strcmp(w, "record") ? 2 : 0; }
    pthread_create(&t, NULL, prof_thread, (void *)(uintptr_t)atoi(e));
    fprintf(stderr, "[PROF] %s thread sampled every %s us; anchor game_update_capped=%p\n",
            prof_who == 1 ? "walk" : prof_who == 2 ? "record" : "main", e, (void *)game_update_capped);
}
static int prof_cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
#define PROF_TOP 160   /* PCs per [PROF] line (was 60: the walk profile's tail was a third of its samples) */
static void prof_report(void)
{
    static uint64_t buf[PROF_N], top_pc[PROF_TOP];
    static uint32_t top_c[PROF_TOP];
    uint32_t n = prof_n, i, j, k, c;
    if (!n) return;
    memcpy(buf, prof_pc, n * sizeof *buf);
    prof_n = 0;
    qsort(buf, n, sizeof *buf, prof_cmp);
    memset(top_c, 0, sizeof top_c);
    for (i = 0; i < n; i = j) {
        for (j = i; j < n && buf[j] == buf[i]; j++) ;
        c = j - i;
        for (k = 0; k < PROF_TOP && top_c[k] >= c; k++) ;
        if (k < PROF_TOP) {
            memmove(&top_c[k + 1], &top_c[k], (PROF_TOP - 1 - k) * sizeof *top_c);
            memmove(&top_pc[k + 1], &top_pc[k], (PROF_TOP - 1 - k) * sizeof *top_pc);
            top_c[k] = c; top_pc[k] = buf[i];
        }
    }
    fprintf(stderr, "[PROF] %u samples (anchor %p):", n, (void *)game_update_capped);
    for (k = 0; k < PROF_TOP && top_c[k]; k++) fprintf(stderr, " %llx:%u", (unsigned long long)top_pc[k], top_c[k]);
    fprintf(stderr, "\n");
}
#else
static void prof_start(void) {}
static void prof_report(void) {}
#endif

/* [STALL] (hang diag, jobs/lead/hang/AUDIT.md): no Game::Update has finished for 5 s. One line then, again
 * every 10 s while it lasts, and one when updates resume. It names the main thread's kernel wait in progress
 * by guest caller (002050FF = D3D BlockOnTime 0x204FA0 asleep at 0x2050FD, with fence and semaphore;
 * 002029B3 = vblank wait 0x202990) or, with none, the last kernel call and the host PC: a guest spin
 * (DSound's APU free-space loops behind guard 0x236ED0 = last call 00236EEE; D3D's fence spin 0x2050D7; the
 * frame limiter 0x12FB70). Symbolize the PC as for [PROF] (anchor). Code-like words from the guest stack follow.
 * Only with game_update_capped hooked (CS_FPS_CAP set; the shipping env sets 0); armed from boot then. */
static void game_update_capped(void);
extern QOL_TLS uint32_t g_xbox_kernel_caller;
extern volatile uint32_t g_main_wait_caller __attribute__((weak));
extern volatile uint64_t g_main_wait_t0 __attribute__((weak));
extern uint32_t xbox_VblankCount(void) __attribute__((weak));
static volatile uint64_t s_upd_end_ns;          /* the main thread's last Game::Update end */
static volatile uint32_t *s_main_kc, *s_main_esp;
/* This thread's kernel caller and guest esp, read from the watch thread; the clock starts now. Called at the
   first hook lookup (boot: the title's init and a relaunched mission's load run before any Game::Update) and
   again at the first Game::Update. */
static void stall_arm(void)
{
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__PROSPERO__)
    prof_main = pthread_self();
#endif
    s_main_esp = (volatile uint32_t *)&g_esp;
    __atomic_store_n(&s_upd_end_ns, xbox_HostNowNs(), __ATOMIC_RELAXED);
    s_main_kc = &g_xbox_kernel_caller;
}
void cs_qol_stall_check(void)
{
    static uint64_t last_log, stalled_since;
    uint64_t end = __atomic_load_n(&s_upd_end_ns, __ATOMIC_RELAXED), now, w0;
    uint32_t wc, esp, i, k;
    char st[160];
    int n = 0;
    if (!end || !s_main_kc) return;
    now = xbox_HostNowNs();
    {   /* A Bink movie plays inside one Game::Update: MoviePlayer [Game+0x114], playing byte +0x128 (set
           0x728C0 from Play 0x73270, cleared 0x72420, read by 0x000BFDC0). Not a stall: the clock restarts.
           ponytail: a hang inside the movie loop is not reported; a frame counter if one ever happens. */
        uint32_t gm = QOL_U32(0x003219C8u), mp = gm && gm < 0x04000000u ? QOL_U32(gm + 0x114) : 0;
        if (mp && mp < 0x04000000u && *(volatile uint8_t *)QOL_PTR(mp + 0x128)) {
            __atomic_store_n(&s_upd_end_ns, now, __ATOMIC_RELAXED);
            return;
        }
    }
    if (now - end < 5000000000ull) {
        if (stalled_since && end > stalled_since) {
            fprintf(stderr, "[STALL] main thread running again after %.1f s\n", (end - stalled_since) / 1e9);
            fflush(stderr);
            stalled_since = 0;
        }
        return;
    }
    if (stalled_since == end && now - last_log < 10000000000ull) return;
    stalled_since = end; last_log = now;
    w0 = &g_main_wait_t0 ? g_main_wait_t0 : 0;
    wc = &g_main_wait_caller ? g_main_wait_caller : 0;
    esp = *s_main_esp;
    st[0] = 0;
    for (i = 0, k = 0; i < 64 && k < 10 && esp; i++) {   /* return-address-like words: the XBE's code */
        uint32_t v = QOL_U32(esp + 4 * i);
        if (v >= 0x00011000u && v < 0x0028E000u) { n += snprintf(st + n, sizeof st - (size_t)n, " %08X", v); k++; }
    }
    if (w0 && wc == 0x002050FFu) {
        uint32_t dev = QOL_U32(0x00210BE8u), semp = dev ? QOL_U32(dev + 0x30) : 0;   /* main.c CS_D3D_DEVICE_PTR_VA */
        fprintf(stderr, "[STALL] main thread: no Game::Update end for %.0f s; in D3D BlockOnTime 0x204FA0 wait"
                " (caller 002050FF) %.1f s, fence %08X sem %08X; vblanks %u; stack:%s\n", (now - end) / 1e9,
                (now - w0) / 1e9, QOL_U32(esp + 40), semp ? QOL_U32(semp) : 0, xbox_VblankCount ? xbox_VblankCount() : 0, st);
    } else if (w0) {
        fprintf(stderr, "[STALL] main thread: no Game::Update end for %.0f s; in kernel wait from guest %08X%s %.1f s;"
                " vblanks %u; stack:%s\n", (now - end) / 1e9, wc, wc == 0x002029B3u ? " (vblank wait 0x202990)" : "",
                (now - w0) / 1e9, xbox_VblankCount ? xbox_VblankCount() : 0, st);
    } else {
        uint64_t pc = 0;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__PROSPERO__)
        {   static int inst;
            uint32_t n0;
            if (!inst) {
                struct sigaction sa;
                memset(&sa, 0, sizeof sa);
                sa.sa_sigaction = prof_sig;
                sa.sa_flags = SA_SIGINFO | SA_RESTART;
                sigemptyset(&sa.sa_mask);
                sigaction(SIGPROF, &sa, NULL);
                inst = 1;
            }
            n0 = prof_n;
            if (n0 < PROF_N) { pthread_kill(prof_main, SIGPROF); usleep(2000); if (prof_n > n0) pc = prof_pc[prof_n - 1]; }
        }
#endif
        uint32_t kc = *s_main_kc;
        fprintf(stderr, "[STALL] main thread: no Game::Update end for %.0f s; not in a kernel wait (guest code or a spin),"
                " last kernel call from guest %08X%s, host pc %llx (anchor %p); stack:%s\n", (now - end) / 1e9, kc,
                kc == 0x00236EEEu ? " (DSound guard 0x236ED0 raise: APU free-space spin 0xFE820010)" : "",
                (unsigned long long)pc, (void *)game_update_capped, st);
    }
    fflush(stderr);
}

/* CS_AUTOCMD="<console commands>" (test aid): runs them through Game::ExecCommand 0x0003D160 (thiscall,
 * ecx = Game [0x003219C8], args cmd, 0, 1, -1, ret 0x10) once the game clock passes CS_AUTOCMD_START seconds
 * (default 60), then every CS_AUTOCMD_EVERY (default 10). RE re-scratch-spider.md: startup.cmd runs at
 * Game::Init before a mission loads, and "wait" cannot delay it, so mid-mission commands need this. Final_Boss
 * spider phase: "god 1;damage DS_Zep_Tesla1 1000000000;damage DS_Zep_Tesla2 1000000000;repair Zep_Pandora". */
extern uint32_t xbox_ContiguousAlloc(uint32_t size, uint32_t align);
/* thiscall guest call: ret + n args pushed, the callee pops them (ret 4n); eax back. ecx restored. */
static uint32_t gcall(uint32_t fn, uint32_t self, int n, const uint32_t *a)
{
    uint32_t ecx = g_ecx, eax, i;
    g_esp -= 4u * (uint32_t)(n + 1);
    QOL_U32(g_esp) = 0;
    for (i = 0; i < (uint32_t)n; i++) QOL_U32(g_esp + 4 + 4 * i) = a[i];
    g_ecx = self;
    recomp_lookup(fn)();
    eax = g_eax; g_ecx = ecx;
    return eax;
}
/* CS_AUTOCMD_WATCH=name,name,... (RE re-scratch-spider.md Q2b): after each autocmd, FindByName 0x000823C0
 * (ecx = [Game+0x104], args name, type; type 0 = any, 0x0028ED4C = "Unit") per name: entity, vtable, health
 * +0x164 / max +0x168 (ints). CS_AUTOCMD_STEER=<name>: aim Player0's fly-to autopilot 0x001501B0
 * (args &pos, 1.0f, 0, 0) at that entity's position (vtable +0xBC, thiscall, returns a vec3 pointer). */
static void autocmd_watch(uint32_t game, uint32_t ecx, float g)
{
    static const char *watch, *steer;
    static uint32_t buf;                           /* guest scratch: names, then a vec3 */
    char list[512], *tok, *nx;
    uint32_t mgr = QOL_U32(game + 0x104), off = 0;
    (void)ecx;
    if (!watch) {
        watch = getenv("CS_AUTOCMD_WATCH"); if (!watch) watch = "";
        steer = getenv("CS_AUTOCMD_STEER"); if (!steer) steer = "";
        if (*watch || *steer) buf = xbox_ContiguousAlloc(0x1000u, 0x1000u);
    }
    if (!buf || !mgr) return;
    snprintf(list, sizeof list, "%s", watch);
    for (tok = list; *tok; tok = nx) {
        if ((nx = strchr(tok, ','))) *nx++ = 0; else nx = tok + strlen(tok);
        uint32_t na = buf + off, a[2], p0, pu;
        size_t L = strlen(tok) + 1;
        if (off + L > 0x800) break;
        memcpy(QOL_PTR(na), tok, L); off += (uint32_t)L;
        a[0] = na; a[1] = 0;           p0 = gcall(0x000823C0u, mgr, 2, a);
        a[0] = na; a[1] = 0x0028ED4Cu; pu = gcall(0x000823C0u, mgr, 2, a);
        fprintf(stderr, "[WATCH] %.1f s %s: any %#x unit %#x vt %#x hp %d/%d\n", (double)g, tok, p0, pu,
                p0 ? QOL_U32(p0) : 0, p0 ? (int)QOL_U32(p0 + 0x164) : 0, p0 ? (int)QOL_U32(p0 + 0x168) : 0);
    }
    if (*steer) {
        uint32_t na = buf + 0x800, nb = buf + 0x900, a[4], tgt, me, pos;
        size_t L = strlen(steer) + 1;
        if (L > 0x100) return;
        memcpy(QOL_PTR(na), steer, L); memcpy(QOL_PTR(nb), "Player0", 8);
        a[0] = na; a[1] = 0; tgt = gcall(0x000823C0u, mgr, 2, a);
        a[0] = nb; a[1] = 0; me = gcall(0x000823C0u, mgr, 2, a);
        if (!tgt || !me) return;
        pos = gcall(QOL_U32(QOL_U32(tgt) + 0xBC), tgt, 0, a);
        if (!pos) return;
        memcpy(QOL_PTR(buf + 0xA00), QOL_PTR(pos), 12);
        { float one = 1.0f; memcpy(&a[1], &one, 4); }
        a[0] = buf + 0xA00; a[2] = 0; a[3] = 0;
        gcall(0x001501B0u, me, 4, a);
        {   /* CS_AUTOCMD_WARP=<units> (test-only): also put Player0 that far from the target (behind
               and above it), so a pilotless run sees it up close at every autocmd */
            static float warp = -1.0f;
            uint32_t mp;
            if (warp < 0.0f) { const char *e = getenv("CS_AUTOCMD_WARP"); warp = e && *e ? (float)atof(e) : 0.0f; }
            if (warp > 0.0f && (mp = gcall(QOL_U32(QOL_U32(me) + 0xBC), me, 0, a))) {
                float t[3], m[3];
                memcpy(t, QOL_PTR(buf + 0xA00), 12);
                m[0] = t[0]; m[1] = t[1] + warp * 0.35f; m[2] = t[2] - warp;
                memcpy(QOL_PTR(mp), m, 12);
                fprintf(stderr, "[WATCH] warp Player0 to %.0f %.0f %.0f\n", m[0], m[1], m[2]);
            }
        }
        { float v[3]; memcpy(v, QOL_PTR(buf + 0xA00), 12);
          fprintf(stderr, "[WATCH] steer Player0 %#x -> %s %#x at %.0f %.0f %.0f\n", me, steer, tgt, v[0], v[1], v[2]); }
    }
}
/* CS_AUTOCMD_FLY=x0,y0,z0,x1,y1,z1 (test-only, water3): at each autocmd put Player0 at p0 and aim its
   fly-to autopilot 0x001501B0 at p1, so a pilotless run flies a chosen line (e.g. low over the river). */
static void autocmd_fly(uint32_t game)
{
    static float p[6]; static int on = -1; static uint32_t buf;
    uint32_t mgr = QOL_U32(game + 0x104), a[4], me, mp;
    if (on < 0) {
        const char *e = getenv("CS_AUTOCMD_FLY");
        on = e && sscanf(e, "%f,%f,%f,%f,%f,%f", &p[0], &p[1], &p[2], &p[3], &p[4], &p[5]) == 6;
        if (on) buf = xbox_ContiguousAlloc(0x1000u, 0x1000u);
    }
    if (!on || !buf || !mgr) return;
    memcpy(QOL_PTR(buf), "Player0", 8);
    a[0] = buf; a[1] = 0; me = gcall(0x000823C0u, mgr, 2, a);
    if (!me || !(mp = gcall(QOL_U32(QOL_U32(me) + 0xBC), me, 0, a))) return;
    memcpy(QOL_PTR(mp), p, 12);
    memcpy(QOL_PTR(buf + 0x100), p + 3, 12);
    { float one = 1.0f; memcpy(&a[1], &one, 4); }
    a[0] = buf + 0x100; a[2] = 0; a[3] = 0;
    gcall(0x001501B0u, me, 4, a);
    fprintf(stderr, "[WATCH] fly Player0 %.0f %.0f %.0f -> %.0f %.0f %.0f\n", p[0], p[1], p[2], p[3], p[4], p[5]);
}
static void autocmd(void)
{
    static const char *cmd;
    static uint32_t va;
    static float start = 60.0f, every = 10.0f, next;
    float g;
    uint32_t game = QOL_U32(0x003219C8u), ecx = g_ecx, n;
    if (!cmd) {
        const char *e = getenv("CS_AUTOCMD");
        cmd = e && *e ? e : "";
        if (*cmd) {
            if ((e = getenv("CS_AUTOCMD_START")) && *e) start = (float)atof(e);
            if ((e = getenv("CS_AUTOCMD_EVERY")) && *e) every = (float)atof(e);
            n = (uint32_t)strlen(cmd) + 1;
            va = xbox_ContiguousAlloc((n + 0xFFFu) & ~0xFFFu, 0x1000u);
            if (va) memcpy(QOL_PTR(va), cmd, n);
            /* Mac job runner env values allow no space or ';': there '+' = space, '/' = ';' (no command uses either) */
            for (char *c = va ? (char *)QOL_PTR(va) : NULL; c && *c; c++) *c = *c == '+' ? ' ' : *c == '/' ? ';' : *c;
            next = start;
            fprintf(stderr, "[AUTOCMD] \"%s\" from %.0f s every %.0f s (guest %#x)\n", cmd, start, every, va);
        }
    }
    if (!*cmd || !va || !game) return;
    memcpy(&g, QOL_PTR(CS_GAME_SECS_VA), 4);
    if (g < next) { if (g + 300.0f < next) next = start; return; }   /* clock went back (a restart): start over */
    next = g + every;
    g_esp -= 20;                                   /* ret, cmd, 0, 1, -1: the callee pops them (ret 0x10) */
    QOL_U32(g_esp) = 0; QOL_U32(g_esp + 4) = va; QOL_U32(g_esp + 8) = 0;
    QOL_U32(g_esp + 12) = 1; QOL_U32(g_esp + 16) = 0xFFFFFFFFu;
    g_ecx = game;
    recomp_lookup(0x0003D160u)();
    g_ecx = ecx;                                   /* Game::Update's this */
    fprintf(stderr, "[AUTOCMD] ran at game clock %.1f s\n", (double)g);
    autocmd_watch(game, ecx, g);
    autocmd_fly(game);
}

static void game_update_capped(void)
{
    prof_start();
    {   static int armed;
        if (!armed) { armed = 1; stall_arm(); }   /* surely the main thread now (cs_qol_hook armed it at boot) */
    }
    autocmd();
    static uint64_t last_ctr, w0, n0, n;
    static double carry, added;
    static float g0;
    uint32_t app = QOL_U32(CS_APP_VA);
    uint64_t now = xbox_HostNowNs();

    if (app) {
        float period = s_fps_cap > 0 ? 1.0f / (float)s_fps_cap : 0.0f, g;
        uint64_t ctr = qol_u64(app + 0x18), freq = qol_u64(app + 0x10);
        memcpy(QOL_PTR(app + 8), &period, 4);
        if (s_dt_carry && last_ctr && ctr != last_ctr && freq) {
            uint32_t ms = QOL_U32(CS_FRAME_MS_VA);
            double f = (double)(ctr - last_ctr) * 1000.0 / (double)freq - ms;
            if (f >= 0 && f < 250 && ms == QOL_U32(app + 0x20)) {
                uint32_t k;
                carry += f;
                k = (uint32_t)carry;
                if (k) {
                    carry -= k;
                    added += k;
                    QOL_U32(CS_FRAME_MS_VA) = ms + k;
                    QOL_U32(app + 0x20) = ms + k;
                }
            } else {
                carry = 0;
            }
        }
        last_ctr = ctr;
        n++;
        memcpy(&g, QOL_PTR(CS_GAME_SECS_VA), 4);
        if (!w0) {
            w0 = now; g0 = g; n0 = n;
        } else if (now - w0 >= 10000000000ull) {
            double w = (double)(now - w0) / 1e9;
            fprintf(stderr, "[FPS] cap %d carry %d: %.2f updates/s, game clock +%.3f s"
                    " in %.3f s wall (x%.4f), carry +%.0f ms\n", s_fps_cap, s_dt_carry,
                    (double)(n - n0) / w, (double)(g - g0), w, (double)(g - g0) / w, added);
            {   /* where the main thread's frame goes, ms per update */
                static uint64_t u0, uw0, mw0, wk0, kw0, cw0;
                uint64_t mw = mp_get(&g_guest_main_wait_ns), wk = mp_get(&g_nv2a_walk_ns), kw = mp_get(&g_nv2a_kickwait_ns),
                         cw = mp_get(&g_guest_main_cpuwait_ns);
                double k = (double)(n - n0) * 1e6, upd = (mp_upd_ns - u0) / k, uw = (mp_upd_wait_ns - uw0) / k,
                       all = (double)(now - w0) / k, aw = (mw - mw0) / k;
                fprintf(stderr, "[FPS] main ms/update: %.2f wall = Update %.2f (blocked %.2f) + outside %.2f (blocked %.2f,"
                        " limiter spin + loop); walk thread busy %.2f, D3D kick wait %.2f, guest CPU wait %.2f\n", all, upd, uw,
                        all - upd, aw - uw, (wk - wk0) / k, (kw - kw0) / k, (cw - cw0) / k);
                if (g_guest_main_kind_ns) {
                    static uint64_t kd0[3];
                    fprintf(stderr, "[FPS] main blocked ms/update: object waits %.2f, Sleep %.2f, yields %.2f\n",
                            (g_guest_main_kind_ns[0] - kd0[0]) / k, (g_guest_main_kind_ns[1] - kd0[1]) / k,
                            (g_guest_main_kind_ns[2] - kd0[2]) / k);
                    memcpy(kd0, g_guest_main_kind_ns, sizeof kd0);
                }
                if (xbox_MainWaitReport) xbox_MainWaitReport(k);
                prof_report();
                u0 = mp_upd_ns; uw0 = mp_upd_wait_ns; mw0 = mw; wk0 = wk; kw0 = kw; cw0 = cw;
            }
            fflush(stderr);
            w0 = now; g0 = g; n0 = n; added = 0;
        }
    }
    {
        uint64_t t0 = xbox_HostNowNs(), mw = mp_get(&g_guest_main_wait_ns);
        if (&g_guest_main_tid && !g_guest_main_tid) g_guest_main_tid = GetCurrentThreadId();
        static uint64_t kd[3], hitch_ns, last_end;
        static unsigned nh;
        uint64_t k0[3] = { 0, 0, 0 };
        if (&g_guest_main_kind_ns) memcpy(k0, g_guest_main_kind_ns, sizeof k0);
        if (!hitch_ns) { const char *h = getenv("RECOMP_HITCH_MS"); hitch_ns = (h && *h ? strtoull(h, NULL, 10) : 50) * 1000000ull; if (!hitch_ns) hitch_ns = ~0ull; }
        recomp_lookup(0x000467B0u)();
        {
            uint64_t t1 = xbox_HostNowNs(), d = t1 - t0, bw = mp_get(&g_guest_main_wait_ns) - mw;
            mp_upd_ns += d;
            mp_upd_wait_ns += bw;
            /* [GHITCH]: an update over RECOMP_HITCH_MS (default 50): where the main thread's time went,
               waits by guest caller (file reads included); the rest is CPU, D3D's busy spins or the limiter */
            if (d >= hitch_ns && last_end && xbox_MainWaitFrame) {
                char cb[400];
                xbox_MainWaitFrame(cb, sizeof cb);
                if (&g_guest_main_kind_ns) for (int i = 0; i < 3; i++) kd[i] = g_guest_main_kind_ns[i] - k0[i];
                if (++nh <= 200 || nh % 50 == 0)
                    fprintf(stderr, "[GHITCH] update %.1f ms: waits %.1f (object %.1f, Sleep %.1f, yield %.1f), rest %.1f; callers:%s\n",
                            d / 1e6, bw / 1e6, kd[0] / 1e6, kd[1] / 1e6, kd[2] / 1e6, (d - bw) / 1e6, cb);
            } else if (xbox_MainWaitFrame) xbox_MainWaitFrame(NULL, 0);
            last_end = t1;
            __atomic_store_n(&s_upd_end_ns, t1, __ATOMIC_RELAXED);
        }
    }
}

/* ── hooks ─────────────────────────────────────────────────────────────── */

void (*cs_qol_hook(uint32_t xbox_va))(void)
{
    static int said, skip, discord;
    if (!said) {   /* the log file is open by now (cs_firstrun) */
        said = 1;
        fprintf(stderr, s_loaded < 0 ? "[SETTINGS] %s: none, defaults\n"
                                     : "[SETTINGS] %s: %d values\n", s_file, s_loaded);
        skip = env_on("RECOMP_SKIP_INTROS");
        discord = env_on("RECOMP_DISCORD") && getenv("RECOMP_DISCORD_APP_ID");
        cs_qol_discord_start();
        if (getenv("CS_FPS_CAP") && *getenv("CS_FPS_CAP")) {
            s_fps_cap = atoi(getenv("CS_FPS_CAP"));
            s_dt_carry = !getenv("CS_DT_CARRY") || env_on("CS_DT_CARRY");
            fprintf(stderr, "[FPS] cap %d (0 = vblank only), dt carry %d\n", s_fps_cap, s_dt_carry);
        }
        if (s_fps_cap >= 0) stall_arm();   /* [STALL] from boot, when Game::Update ends will be stamped */
        {   /* CS_PB_SIZE=<bytes>: D3D's pushbuffer ring (D3D__PushBufferSize 0x0021338C, 0 = the
               XDK default 0x80000 set at device creation, sub_002066B0). The main thread spends
               most of a mission frame in D3D's make-space wait (0x002050FF): a bigger ring lets
               it run further ahead of the GPU. Opt-in; must land before the device is made. */
            const char *e = getenv("CS_PB_SIZE");
            if (e && *e) {
                uint32_t want = (uint32_t)strtoul(e, NULL, 0), had = QOL_U32(0x0021338Cu);
                if (want >= 0x80000u && want <= 0x800000u && !had) QOL_U32(0x0021338Cu) = want;
                fprintf(stderr, "[FPS] pushbuffer ring %#x (was %#x%s)\n", QOL_U32(0x0021338Cu), had,
                        had ? ": device made already, unchanged" : "");
            }
        }
    }
    if (xbox_va == 0x000BFE70u && skip) return chooser_start;
    if (xbox_va == 0x000467B0u && s_fps_cap >= 0) return game_update_capped;
    if (xbox_va == 0x00022040u && discord) return cmd_mission;
    if (xbox_va == 0x00026330u && discord) return cmd_endmission;
    return NULL;
}
