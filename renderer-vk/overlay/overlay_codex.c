/* overlay_codex.c - the Codex tab, built at start-up from the player's own disc
 * (data.zip, read where the game reads it; nothing of the game's text is in
 * this file or shipped). data.zip entries are stored (method 0), so this reads
 * the zip directory and copies entries out; any other method is skipped.
 *
 * Pages (at most OV_CODEX_MAX, the tab shows that many rows):
 *   the opening reel's narration (bink_subtitles.db, the first run of sentences);
 *   one per region (Sea Haven, Chicago, Arixo, Lost City): the mission screens'
 *     briefings (pandorams<r>*_screen.db) and objectives (pandora<r>*summary_screen.db);
 *   the four named characters with the most lines in the mission scripts (*.sdb,
 *     "Play dialogue <file>_<n>_<NAME>.wav with subtitle <line>"): their first lines;
 *   the hangar (config/airplanelist_player.dat) and the outfits aloft (zepspawner_*.db).
 * Each page is cut at a sentence end to fit the reading pane (no scrolling there). */
#include "overlay_ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define OV_CODEX_MAX 10
#define PAGE_CHARS 430
#define MAXP 8

static unsigned char *s_zip; static long s_zn;
static char s_pool[24576]; static size_t s_used;
static OvRow s_rows[OV_CODEX_MAX];
static const char *s_paras[OV_CODEX_MAX][MAXP + 1];
static int s_n;

static unsigned u16(const unsigned char *p) { return p[0] | p[1] << 8; }
static unsigned u32(const unsigned char *p) { return u16(p) | (unsigned)u16(p + 2) << 16; }

/* calls f(name, data, size, ctx) for each stored entry; 0 when the file is not a zip */
typedef void (*EntFn)(const char *name, const unsigned char *d, unsigned n, void *ctx);
static int zip_each(EntFn f, void *ctx)
{
    long e, i;
    unsigned cd, cnt, k, p;
    for (e = s_zn - 22; e >= 0 && e >= s_zn - 22 - 65535; e--) if (u32(s_zip + e) == 0x06054b50) break;
    if (e < 0 || e < s_zn - 22 - 65535) return 0;
    cnt = u16(s_zip + e + 10); cd = u32(s_zip + e + 16);
    for (k = 0, p = cd; k < cnt && p + 46 <= (unsigned long)s_zn && u32(s_zip + p) == 0x02014b50; k++) {
        unsigned meth = u16(s_zip + p + 10), sz = u32(s_zip + p + 20), nl = u16(s_zip + p + 28),
                 el = u16(s_zip + p + 30), cl = u16(s_zip + p + 32), lo = u32(s_zip + p + 42);
        char name[256];
        if (nl < sizeof name && p + 46 + nl <= (unsigned long)s_zn) {
            memcpy(name, s_zip + p + 46, nl); name[nl] = 0;
            for (i = 0; name[i]; i++) name[i] = (char)tolower((unsigned char)name[i]);
            if (meth == 0 && lo + 30 <= (unsigned long)s_zn) {
                unsigned d = lo + 30 + u16(s_zip + lo + 26) + u16(s_zip + lo + 28);
                if (d + sz <= (unsigned long)s_zn) f(name, s_zip + d, sz, ctx);
            }
        }
        p += 46 + nl + el + cl;
    }
    return 1;
}

static char *keep(const char *s, size_t n)
{
    char *o;
    if (s_used + n + 1 > sizeof s_pool) return NULL;
    o = s_pool + s_used; memcpy(o, s, n); o[n] = 0; s_used += n + 1;
    return o;
}

/* printable runs of at least min chars, NUL- or control-ended */
typedef void (*RunFn)(const char *s, unsigned n, void *ctx);
static void runs(const unsigned char *d, unsigned n, unsigned min, RunFn f, void *ctx)
{
    unsigned i = 0, a;
    while (i < n) {
        for (a = i; i < n && d[i] >= 0x20 && d[i] < 0x7f; i++) ;
        if (i - a >= min) f((const char *)d + a, i - a, ctx);
        i++;
    }
}

/* a page's text: appended sentences, stopped before PAGE_CHARS */
typedef struct { char buf[PAGE_CHARS + 64]; size_t n; int full, cap; } Text;   /* cap 0: PAGE_CHARS */
static int prose(const char *s, unsigned n)   /* a sentence, not a script command or a file name */
{
    unsigned sp = 0, i;
    if (n < 12 || memchr(s, ';', n) || memchr(s, '%', n) || memchr(s, '\\', n) || memchr(s, '_', n)) return 0;
    for (i = 0; i < n; i++) sp += s[i] == ' ';
#ifndef OV_NEG_KEEP_BUG   /* test-only: keep placeholder lines */
    for (i = 0; i + 6 <= n; i++)   /* dev placeholder lines ("BUGBUG", "BugBug: ...") */
        if ((s[i] | 32) == 'b' && (s[i + 1] | 32) == 'u' && (s[i + 2] | 32) == 'g' && (s[i + 3] | 32) == 'b') return 0;
#endif
    return sp >= 2;
}
static int sentence(const char *s, unsigned n)   /* prose that ends like a sentence: not a menu label or a title list */
{
    while (n && s[n - 1] == ' ') n--;
    return n && prose(s, n) && strchr(".!?", s[n - 1]) && s[0] != '~';
}
static void add(Text *t, const char *s, unsigned n, const char *sep)
{
    while (n && s[0] == ' ') s++, n--;
    while (n && s[n - 1] == ' ') n--;
    if (!strncmp(s, "~[bullet]", 9)) s += 9, n -= 9;
    if (t->full || !n) return;
    if (t->n + strlen(sep) + n > (size_t)(t->cap ? t->cap : PAGE_CHARS)) { t->full = 1; return; }
    if (t->n) { memcpy(t->buf + t->n, sep, strlen(sep)); t->n += strlen(sep); }
    memcpy(t->buf + t->n, s, n); t->n += n; t->buf[t->n] = 0;
}

static void page(const char *title, const char *meta, Text *paras, int np)
{
    OvRow *r;
    int i, k = 0;
    if (s_n >= OV_CODEX_MAX) return;
    for (i = 0; i < np && k < MAXP; i++) if (paras[i].n) s_paras[s_n][k++] = keep(paras[i].buf, paras[i].n);
    if (!k) return;
    s_paras[s_n][k] = NULL;
    r = &s_rows[s_n];
    memset(r, 0, sizeof *r);
    r->lab = keep(title, strlen(title)); r->kind = R_PAGE; r->s = -1; r->dep = -1;
    r->desc = keep(meta, strlen(meta)); r->paras = s_paras[s_n];
    s_n++;
}

/* ── the opening reel ── */
typedef struct { Text t; int started, done; } Reel;
static void reel_run(const char *s, unsigned n, void *c)
{
    Reel *r = c;
    if (r->done) return;
    if (n >= 20 && prose(s, n)) { r->started = 1; add(&r->t, s, n, " "); }
    else if (r->started) r->done = 1;
}
static void reel_ent(const char *name, const unsigned char *d, unsigned n, void *c)
{
    if (!strcmp(name, "ca/res/bink_subtitles.db")) runs(d, n, 4, reel_run, c);
}

/* ── regions ── */
typedef struct { const char *pre; Text brief, obj; } Region;
static void brief_run(const char *s, unsigned n, void *c) { if (sentence(s, n)) add(&((Region *)c)->brief, s, n, " "); }
static void obj_run(const char *s, unsigned n, void *c)
{
    char o[256];
    if (n <= 9 || n > 200 || strncmp(s, "~[bullet]", 9) || !prose(s + 9, n - 9)) return;
    while (n > 9 && s[n - 1] == ' ') n--;
    snprintf(o, sizeof o, "%.*s%s", (int)n - 9, s + 9, strchr(".!?", s[n - 1]) ? "" : ".");
    add(&((Region *)c)->obj, o, (unsigned)strlen(o), " ");
}
static void region_ent(const char *name, const unsigned char *d, unsigned n, void *c)
{
    Region *r = c;
    char a[64], b[64];
    snprintf(a, sizeof a, "ca/res/pandorams%s", r->pre);
    snprintf(b, sizeof b, "ca/res/pandora%s", r->pre);
    if (!strncmp(name, a, strlen(a)) && strstr(name, "_screen.db")) runs(d, n, 12, brief_run, c);
    else if (!strncmp(name, b, strlen(b)) && strstr(name, "summary_screen.db")) runs(d, n, 12, obj_run, c);
}

/* ── characters ── */
#define NSPK 48
typedef struct { char name[16]; int lines; Text t; int got; } Speaker;
typedef struct { Speaker sp[NSPK]; int n; const char *pre; } Cast;
static const char *const k_generic[] = { "NEUTRAL", "RED", "BLUE", "COP", "SKULL", "TRAIN", "BANDIT", "DEPUTY",
                                         "CABBIE", "MILITIA", "CIVILIAN", "SHERIFF", NULL };
static void cast_run(const char *s, unsigned n, void *c)
{
    Cast *k = c;
    const char *w, *e, *u;
    char nm[16];
    int i;
    if (n < 30 || strncmp(s, "Play dialogue ", 14)) return;
    if (!(w = strstr(s, ".wav with subtitle ")) || w > s + n) return;
    for (u = w; u > s && u[-1] != '_'; u--) ;
    if ((size_t)(w - u) >= sizeof nm || w == u) return;
    memcpy(nm, u, (size_t)(w - u)); nm[w - u] = 0;
    for (i = 0; nm[i]; i++) nm[i] = (char)toupper((unsigned char)nm[i]);
    for (i = 0; k_generic[i]; i++) if (!strcmp(nm, k_generic[i])) return;
    for (i = 0; i < k->n && strcmp(k->sp[i].name, nm); i++) ;
    if (i == k->n) { if (k->n == NSPK) return; snprintf(k->sp[k->n++].name, 16, "%s", nm); }
    k->sp[i].lines++;
    if (!k->pre) return;   /* counting pass */
    e = w + 19;
    if (k->sp[i].got < 3 && prose(e, (unsigned)(s + n - e)) && s + n - e >= 40 && s + n - e <= 150) {
        char q[200];
        int m = snprintf(q, sizeof q, "\"%.*s\"", (int)(s + n - e), e);
        if (k->sp[i].t.n && strstr(k->sp[i].t.buf, q)) return;
        add(&k->sp[i].t, q, (unsigned)m, "\n");
        if (!k->sp[i].t.full) k->sp[i].got++;
    }
}
static void cast_ent(const char *name, const unsigned char *d, unsigned n, void *c)
{
    Cast *k = c;
    size_t l = strlen(name);
    if (l < 4 || strcmp(name + l - 4, ".sdb")) return;
    if (k->pre && strncmp(name, k->pre, strlen(k->pre))) return;
    runs(d, n, 30, cast_run, c);
}

/* ── hangar + outfits ── */
typedef struct { Text planes, outfits; } Hangar;
static void words(Text *t, const char *s, unsigned n)   /* "PF_CajunSeaplane" / "hollywood_knights" -> "Cajun Seaplane" / "Hollywood Knights" */
{
    char o[64];
    unsigned i, k = 0;
    int up = 1;
    for (i = 0; i < n && k < sizeof o - 2; i++) {
        char ch = s[i];
        if (ch == '_') { if (k && o[k - 1] != ' ') o[k++] = ' '; up = 1; continue; }
        if (k && isupper((unsigned char)ch) && islower((unsigned char)s[i - 1])) o[k++] = ' ';
        o[k++] = up ? (char)toupper((unsigned char)ch) : ch; up = 0;
    }
    o[k] = 0;
    if (!strcmp(o, "Dopple Ganger")) snprintf(o, sizeof o, "Doppleganger");   /* PF_DoppleGanger */
    k = (unsigned)strlen(o);
    if (t->n && strstr(t->buf, o)) return;
    add(t, o, k, ", ");
}
static int has(const unsigned char *d, unsigned n, const char *w)
{
    size_t l = strlen(w), i;
    for (i = 0; i + l <= n; i++) if (!memcmp(d + i, w, l)) return 1;
    return 0;
}
static void hangar_ent(const char *name, const unsigned char *d, unsigned n, void *c)
{
    Hangar *h = c;
    if (!strcmp(name, "ca/res/config/airplanelist_player.dat")) {
        unsigned i = 0, a;
        while (i < n) {
            for (a = i; i < n && d[i] != '\r' && d[i] != '\n'; i++) ;
            if (i - a > 3 && !memcmp(d + a, "PF_", 3) && !has(d + a, i - a, "Upgrade") && !has(d + a, i - a, "_MP") && !has(d + a, i - a, "Super"))
                words(&h->planes, (const char *)d + a + 3, i - a - 3);
            i++;
        }
    } else if (!strncmp(name, "ca/res/zepspawner_", 18) && strncmp(name + 18, "amb_", 4)
               && strncmp(name + 18, "pandora", 7) && strncmp(name + 18, "skulls_mine", 11)) {
        words(&h->outfits, name + 18, (unsigned)(strlen(name) - 18 - 3));
    }
}

static int by_lines(const void *a, const void *b) { return ((const Speaker *)b)->lines - ((const Speaker *)a)->lines; }

static void build(void)
{
    static const struct { const char *pre, *name; } reg[] = {
        { "sh", "Sea Haven" }, { "ch", "Chicago" }, { "ax", "Arixo" }, { "lc", "Lost City" } };
    static const char *const order[] = { "ca/res/sh_", "ca/res/ch_", "ca/res/ax_", "ca/res/lc_", "ca/res/" };
    Reel rl;
    Cast *k = calloc(1, sizeof *k);
    Hangar hg;
    int i, j;
    memset(&rl, 0, sizeof rl);
    zip_each(reel_ent, &rl);
    page("A World on Fire", "From the opening reel", &rl.t, 1);
    for (i = 0; i < 4; i++) {
        Region r;
        Text t[2];
        char meta[64];
        memset(&r, 0, sizeof r); r.pre = reg[i].pre; r.brief.cap = 250; r.obj.cap = 170;
        zip_each(region_ent, &r);
        t[0] = r.brief; t[1] = r.obj;
        snprintf(meta, sizeof meta, "Dispatches from %s", reg[i].name);
        page(reg[i].name, meta, t, 2);
    }
    if (k) {
        zip_each(cast_ent, k);                                      /* count every speaker */
        qsort(k->sp, (size_t)k->n, sizeof *k->sp, by_lines);
        for (j = 0; j < 5; j++) { k->pre = order[j]; zip_each(cast_ent, k); }   /* first lines, story order */
        for (i = 0, j = 0; i < k->n && j < 4; i++) {
            static const char *const nice[][2] = { { "BIGJOHN", "Big John" }, { "DRHANCOCK", "Dr. Hancock" },
                                                   { "DECARLO", "DeCarlo" }, { NULL, NULL } };
            char nm[24];
            int m;
            if (!k->sp[i].t.n) continue;
            snprintf(nm, sizeof nm, "%c", k->sp[i].name[0]);
            for (m = 1; k->sp[i].name[m]; m++) nm[m] = (char)tolower((unsigned char)k->sp[i].name[m]);
            nm[m] = 0;
            for (m = 0; nice[m][0]; m++) if (!strcmp(k->sp[i].name, nice[m][0])) snprintf(nm, sizeof nm, "%s", nice[m][1]);
            {   /* one paragraph per quote */
                Text q[3];
                char *p = k->sp[i].t.buf, *e;
                int nq = 0;
                memset(q, 0, sizeof q);
                while (nq < 3 && *p) { e = strchr(p, '\n'); add(&q[nq++], p, (unsigned)(e ? e - p : (long)strlen(p)), ""); if (!e) break; p = e + 1; }
                page(nm, "In their own words", q, nq);
            }
            j++;
        }
        free(k);
    }
    memset(&hg, 0, sizeof hg);
    zip_each(hangar_ent, &hg);
    {
        Text t[2];
        memset(t, 0, sizeof t);
        if (hg.planes.n) { add(&t[0], "Planes in the hangar:", 21, ""); add(&t[0], hg.planes.buf, (unsigned)hg.planes.n, " "); add(&t[0], ".", 1, ""); }
        if (hg.outfits.n) { add(&t[1], "Outfits aloft:", 14, ""); add(&t[1], hg.outfits.buf, (unsigned)hg.outfits.n, " "); add(&t[1], ".", 1, ""); }
        page("Hangar and Rogues", "From the flight roster", t, 2);
    }
}

/* Reads <dir>/data.zip and fills the Codex tab; returns the page count (0: tab unchanged). */
int ov_codex_load(const char *dir)
{
    char p[1100];
    FILE *f;
    snprintf(p, sizeof p, "%s/data.zip", dir && *dir ? dir : "game");
    if (!(f = fopen(p, "rb"))) { fprintf(stderr, "[OV] codex: no %s\n", p); return 0; }
    fseek(f, 0, SEEK_END); s_zn = ftell(f); fseek(f, 0, SEEK_SET);
    if (s_zn <= 0 || !(s_zip = malloc((size_t)s_zn)) || fread(s_zip, 1, (size_t)s_zn, f) != (size_t)s_zn) {
        fclose(f); free(s_zip); s_zip = NULL; return 0;
    }
    fclose(f);
    s_n = 0; s_used = 0;
    build();
    free(s_zip); s_zip = NULL;
    if (s_n) ov_set_codex(s_rows, s_n);
    fprintf(stderr, "[OV] codex: %d pages from %s (%zu chars)\n", s_n, p, s_used);
    return s_n;
}
