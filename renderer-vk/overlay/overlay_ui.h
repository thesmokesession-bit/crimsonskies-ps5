/* overlay_ui.h - the overlay's model and navigation state, shared by
 * overlay_ui.c (state machine) and overlay_draw.c (layout). Internal. */
#ifndef OVERLAY_UI_H
#define OVERLAY_UI_H
#include "overlay.h"

typedef enum { R_SEG, R_SEL, R_TOG, R_SL, R_ACT, R_PAGE } OvRowKind;
typedef struct {
    const char *lab;
    OvRowKind kind;
    int s;                       /* OvSetting, -1 for pages */
    const char *const *opts; int nopts;
    int min, max, step; const char *unit;
    int dep;                     /* OvSetting that must be non-zero, -1 none */
    int def;
    const char *desc;            /* pages: the meta line */
    const char *const *paras;    /* pages: paragraphs (codex) or names (credits), NULL-ended */
} OvRow;
typedef struct { const char *name; const OvRow *rows; int n; int read; } OvTab;

enum { OV_SUB_NONE, OV_SUB_REMAP, OV_SUB_MISSIONS };
#define OV_NTABS 6
#define OV_NCTRL 12
#define OV_NSRC 33
#define OV_MAXMISSIONS 32

typedef struct { float a, b; double t0; float dur; int ease; } OvTween;

typedef struct {
    int open, tab, focus, sub, subfocus, capture;   /* capture: control index or -1 */
    double capture_t0, now, close_t0;
    OvGlyphs glyph;
    int val[OV_S_COUNT], avail[OV_S_COUNT], restart[OV_S_COUNT], pending[OV_S_COUNT];
    int bind[OV_NCTRL];                              /* source index per control */
    uint32_t disp_w, disp_h;
    const char *missions[OV_MAXMISSIONS]; int nmissions;
    OvTween fade, focus_y, ink_x, ink_w, needle, knob[OV_S_COUNT], pulse;
    int held[OV_NBUTTONS]; double rep_at[OV_NBUTTONS];
} OvState;

extern OvTab ov_tabs[OV_NTABS];                      /* Codex rows: ov_set_codex */
extern const char *const ov_ctrl_name[OV_NCTRL];     /* controls.ini keys */
extern const char *const ov_ctrl_label[OV_NCTRL];
extern const char *const ov_src_name[OV_NSRC];       /* controls.ini source names */
extern const int ov_ctrl_default[OV_NCTRL];

const OvState *ov_state(void);
void ov_set_codex(const OvRow *rows, int n);   /* overlay_codex.c: pages read from the disc */
int  ov_codex_load(const char *game_dir);      /* <game_dir>/data.zip -> Codex tab; page count */
void ov_frame(double now);                /* repeats, timeouts, close end */
double ov_clock(void);
float ov_tw(const OvTween *t, double now);
int  ov_row_enabled(const OvRow *r);
const OvRow *ov_focused_row(void);        /* NULL in a sub list */
const char *ov_value_text(const OvRow *r, char *buf, int n);
const char *ov_src_label(int src, OvGlyphs g);
float ov_needle_target(void);             /* 0..1, < 0 = rest */
int  ov_rows(void);                       /* rows in the visible list */
int  ov_focus_index(void);                /* index in the visible list */
#define OV_SUB_VISIBLE 9
int  ov_sub_first(void);                  /* first sub-list entry shown (the list scrolls) */
#endif
