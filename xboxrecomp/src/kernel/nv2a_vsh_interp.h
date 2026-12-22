/**
 * NV2A vertex program interpreter, for the software pushbuffer executor.
 *
 * The executor (nv2a_pb_exec.c) could only draw vertices that arrive already
 * in screen space. A title running vertex programs -- every 3D scene on the
 * Xbox -- sends model-space positions and lets the GPU transform them, so
 * those batches were counted and skipped. This runs the uploaded program on
 * the CPU, one vertex at a time, and hands back the outputs the rasteriser
 * needs.
 *
 * Programs and constants arrive through the pushbuffer exactly as the GPU
 * would take them (SET_TRANSFORM_PROGRAM_LOAD / _PROGRAM, _CONSTANT_LOAD /
 * _CONSTANT), so the executor forwards those methods here and nothing about
 * a title's D3D state has to be known.
 *
 * Instruction encoding: the field table at the top of nv2a_vsh_interp.c.
 * Portable C; no
 * graphics API.
 */
#ifndef XBOXRECOMP_NV2A_VSH_INTERP_H
#define XBOXRECOMP_NV2A_VSH_INTERP_H

#include <stdint.h>

#define NV2A_VSH_SLOTS      136     /* program memory, 128-bit instructions */
#define NV2A_VSH_CONSTANTS  192     /* c[0..191]; D3D's c0 is c[96]          */
#define NV2A_VSH_INPUTS     16      /* v0..v15                                */

/* What one vertex comes out as. Position is whatever the program wrote to
 * oPos: on Xbox D3D that is already screen space -- x, y in pixels, z in the
 * depth buffer's range -- because the runtime appends the viewport transform
 * and the divide by w to every shader, with w left as the clip-space w. */
typedef struct {
    float pos[4];
    float d0[4], d1[4];
    float fog[4];
    float tex[4][4];
    float nrm[4], wpos[4];    /* world normal / position, see nv2a_vsh_set_world_out */
} Nv2aVshOutput;

void nv2a_vsh_set_load_slot(uint32_t slot);           /* _PROGRAM_LOAD      */
void nv2a_vsh_program_word(uint32_t word);            /* _PROGRAM(i)        */
void nv2a_vsh_set_start_slot(uint32_t slot);          /* _PROGRAM_START     */
void nv2a_vsh_set_constant_load(uint32_t index);      /* _CONSTANT_LOAD     */
void nv2a_vsh_constant_word(uint32_t word);           /* _CONSTANT(i)       */
void nv2a_vsh_set_cxt_write(uint32_t enable);         /* _CXT_WRITE_EN      */

/* Run the program from the start slot on one vertex. Inputs are the ten
 * attribute values as floats. Returns 0 if there is no program to run (no
 * FINAL flag within program memory), which the caller treats as "cannot
 * transform this batch" rather than drawing garbage. */
int  nv2a_vsh_run(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out);
int  nv2a_vsh_run_n(const float (*in)[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out, int n);

/* Per-pixel lighting support: a program that reads input v1 (the normal) and
 * c[light_c] (the title's sun) also outputs nrm = rows c[world_c..+2] x v1 and
 * wpos = the same rows x v0 (a title's world matrix). 0, 0 = off (nrm, wpos
 * stay 0, no cost). Crimson Skies: 100, 110 (phase6-render/MODERN-GFX.md). */
void nv2a_vsh_set_world_out(uint32_t light_c, uint32_t world_c);

/* c[index].comp reads as the title's value times factor (1: off), from now on
 * and at every later write. Returns the title's own value. One constant at a
 * time. Crimson Skies: 115, 1 (1 / fog range), for a longer draw distance. */
float nv2a_vsh_set_const_scale(uint32_t index, uint32_t comp, float factor);

/* The current program for a GPU interpreter (renderer-vk/shaders/nv2a_vsh.glsl):
 * *words = its raw instructions from the start slot to FINAL, *inputs = a mask of
 * the inputs v0..v15 it reads. Returns the instruction count, 0 without a FINAL. */
uint32_t nv2a_vsh_program_words(const uint32_t (**words)[4], uint32_t *inputs);
/* What nv2a_vsh_run_n adds to the current program's outputs (set_world_out):
 * 0 nothing, 1 nrm and wpos, 2 wpos only; *world_c = the world rows. */
int nv2a_vsh_world_mode(uint32_t *world_c);

/* Direct access, for the self-test. */
void nv2a_vsh_set_constant(uint32_t index, const float v[4]);
const float *nv2a_vsh_constant(uint32_t index);   /* for traces */
/* One component of a constant, raw bits: the viewport methods write c[58]
 * (scale) and c[59] (offset) a word at a time rather than via _CONSTANT. */
void nv2a_vsh_constant_component(uint32_t index, uint32_t comp, uint32_t word);
void nv2a_vsh_set_instruction(uint32_t slot, const uint32_t words[4]);

#endif
