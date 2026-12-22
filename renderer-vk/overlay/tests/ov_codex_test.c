/* ov_codex_test.c - overlay_codex.c against a made-up stored zip (tests/mkzip.py, no game text):
   pages built, placeholder lines and upgrade/MP planes dropped, ambient zeps dropped, page caps kept. */
#include "../overlay_ui.h"
#include <stdio.h>
#include <string.h>
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)
static const OvRow *find(const char *lab)
{
    for (int i = 0; i < ov_tabs[4].n; i++) if (!strcmp(ov_tabs[4].rows[i].lab, lab)) return &ov_tabs[4].rows[i];
    return NULL;
}
static int has(const OvRow *r, const char *w)
{
    for (int i = 0; r && r->paras[i]; i++) if (strstr(r->paras[i], w)) return 1;
    return 0;
}
int main(int c, char **v)
{
    const OvRow *r;
    int n = ov_codex_load(c > 1 ? v[1] : "/tmp/ov_codex");
    CHECK(n == 4, "pages %d, expected 4", n);
    r = find("A World on Fire");
    CHECK(r && has(r, "Zebras ruled the clouds.") && !has(r, "Short"), "reel page");
    r = find("Sea Haven");
    CHECK(r && has(r, "Fog rolls over the docks every night.") && has(r, "Sink the barge.") && !has(r, "PICK ONE"), "region page");
    r = find("Ozzie");
    CHECK(r && has(r, "We fly at dawn and we fly fast, partner.") && !has(r, "placeholder"), "speaker page");
    CHECK(!find("Neutral"), "generic speaker kept");
    r = find("Hangar and Rogues");
    CHECK(r && has(r, "Sky Cutter") && !has(r, "Upgrade") && !has(r, "Mp") && has(r, "Iron Gulls") && !has(r, "Amb"), "hangar page");
    for (int i = 0; i < ov_tabs[4].n; i++)
        for (int k = 0; ov_tabs[4].rows[i].paras[k]; k++) CHECK(strlen(ov_tabs[4].rows[i].paras[k]) <= 430, "page %d over the cap", i);
    CHECK(ov_codex_load("/nonexistent") == 0 && ov_tabs[4].n == n, "missing zip changed the tab");
    if (!fails) printf("OV_CODEX_OK\n");
    return fails != 0;
}
