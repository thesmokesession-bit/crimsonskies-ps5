// Per-pixel lighting, vertex side (renderer-vk/nv2a_vk_gfx.c). Included by
// nv2a_bk_rc.vert when compiled with -DGFX_LIT; gfx_vert() at the end of main.
// Nv2aVertexExtra.nrm / .wpos: world normal and position (all 0: unlit vertex).
layout(location = 12) in vec3 a_nrm;
layout(location = 13) in vec3 a_wpos;
layout(location = 14) out vec3 v_gn;   // perspective-correct: world-space values
layout(location = 15) out vec3 v_gp;
void gfx_vert() { v_gn = a_nrm; v_gp = a_wpos; }
