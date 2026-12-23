/* overlay_draw.h - the overlay as a triangle list (overlay_draw.c), drawn by
 * overlay_vk.c with shaders/overlay.{vert,frag}. Internal. */
#ifndef OVERLAY_DRAW_H
#define OVERLAY_DRAW_H
#include <stdint.h>

/* kind: 0 flat/gradient, 1 SDF text (prm.x px per atlas unit, prm.y weight px),
   2 rounded rect / circle / ring (uv local px; prm half w, half h, radius, ring width),
   3 triangle (prm.xyz distance to each edge, px), 4 the blurred frame (uv 0..1),
   5 soft ellipse (uv -1..1, alpha falls to 0 at radius prm.x) */
typedef struct { float x, y, u, v; uint32_t col; float p[4]; float kind; } OvVertex;  /* col: RGBA8, sRGB */

#define OV_MAX_VERTS 120000
/* Build the overlay for a w x h target at time now; returns the vertex count
   (0 when closed and faded out). */
int ov_build(OvVertex *out, int max, uint32_t w, uint32_t h, double now);
#endif
