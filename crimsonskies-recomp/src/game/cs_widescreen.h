/* Crimson Skies widescreen (Hor+, anamorphic): pure math shared by
 * cs_widescreen.c and ws_selftest.c. No game code here. */
#ifndef CS_WIDESCREEN_H
#define CS_WIDESCREEN_H

#include <stdio.h>

#ifndef WS_CENTRE
#define WS_CENTRE 320.f   /* ws_selftest's negative build overrides this */
#endif

/* "w:h" -> s = (4/3) / (w/h); unset, "4:3" or unparsable -> 1 (stock).
 * w, h come back too: the frustum hook uses them for an exact integer ratio. */
static inline float ws_parse(const char *e, int *w, int *h)
{
    int a = 4, b = 3;
    if (!e || sscanf(e, "%d:%d", &a, &b) != 2 || a <= 0 || b <= 0)
        a = 4, b = 3;
    *w = a;
    *h = b;
    return (4.f * (float)b) / (3.f * (float)a);
}

/* Anchor x for one 2D draw (640x480 pixel space) from its x bounds; -1 = keep.
 * Every 2D draw squeezes about the centre (the 4:3 layout sits in the middle);
 * a full-screen quad stays full width; a movie (fmv) always squeezes.
 * Per-draw edge anchors (left/right thirds) were dropped 2026-12-03: menus, framed
 * boxes and the name-entry highlight draw one element as several quads, which then
 * split apart, and no mission HUD draw used them (RECOMP_ASPECT_LOG=2 chain logs). */
static inline float ws_anchor(float lo, float hi, int fmv)
{
    if (!fmv && lo <= 1.f && hi >= 639.f)
        return -1.f;                        /* full-screen quad: stays full width */
    return WS_CENTRE;
}

static inline float ws_remap(float x, float a, float s) { return a + (x - a) * s; }

#endif
