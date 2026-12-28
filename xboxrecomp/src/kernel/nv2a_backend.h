/*
 * NV2A render back-end interface.
 *
 * The pushbuffer executor (nv2a_pb_exec.c) decodes what a title asks the GPU
 * to do. By default it carries that out itself, on the CPU, into guest memory.
 * A game project can instead register a back end -- a D3D11 renderer, say --
 * and the executor hands it the work in already-decoded form:
 *
 *   surface state + clears, triangles (transformed to surface pixels, with
 *   per-vertex colour and texel-space UVs), the texture each batch samples,
 *   and the flip that ends a frame.
 *
 * Everything is called on the NV2A poll thread, one call at a time, so a back
 * end may create its window and device lazily on the first call and pump its
 * window messages from flip().
 *
 * Fixed-function, pre-transformed and vertex-program batches all arrive the
 * same way: the executor transforms fixed-function vertices itself, runs
 * vertex programs on the CPU (nv2a_vsh_interp.c) and clips at the near plane,
 * so a back end only ever sees surface pixels. Blend, depth, alpha, cull and
 * stencil state arrive in Nv2aRenderState.
 *
 * Register combiners and texture stages 1-3 arrive in the fields appended to
 * Nv2aBatch (combiner, stage_texture, extra). A back end that ignores them
 * sees stage 0 and the diffuse colour, as before.
 */
#ifndef NV2A_BACKEND_H
#define NV2A_BACKEND_H

#include <stdint.h>
#include "nv2a_combiner.h"

/* The colour surface being drawn into, in real (anti-aliased) pixels.
 * aa_sx/aa_sy give the anti-aliasing factor, so width/aa_sx is the logical
 * size the title thinks it renders at (e.g. 640x480). */
typedef struct {
    uint32_t color_va;          /* guest address of pixel (0,0) */
    uint32_t width, height;     /* real pixels: the surface clip, or the whole surface when
                                   the clip is a view inside it (clip_w below) */
    uint32_t pitch;             /* bytes per row */
    uint32_t bytes_per_pixel;   /* 2 or 4 */
    uint32_t aa_sx, aa_sy;      /* 1 or 2 each */
    uint32_t swizzled;          /* SURFACE_FORMAT type 2: pixels in Morton order, as a
                                   swizzled texture of width x height (render to texture) */
    /* Appended: SET_SURFACE_CLIP when it is a part of the surface (a split-screen
     * view): draws and clears touch only this rectangle. clip_w 0: all of it. */
    uint32_t clip_x, clip_y, clip_w, clip_h;
} Nv2aSurface;

/* A texture as the title programmed it. uv in Nv2aVertex are in texels. */
typedef struct {
    uint32_t offset;            /* guest address of texel (0,0) */
    uint32_t width, height;
    uint32_t pitch;             /* linear formats only */
    uint32_t color;             /* NV097 colour-format code */
    uint32_t addr_u, addr_v;    /* NV097 wrap mode per axis (1 wrap, 3 clamp) */
    /* Mip levels stored after level 0 (the format word's MIPMAP_LEVELS; 1 for
     * a linear texture) and the raw SET_TEXTURE_FILTER word (MIN in bits
     * 16-23). A back end that ignores them samples level 0. */
    uint32_t levels, filter;
    uint32_t cube_stride;       /* a cube map: bytes between its six faces (+X -X +Y -Y
                                   +Z -Z, each width x height); 0: a plain texture */
    float    bump[4];           /* SET_TEXTURE_SET_BUMP_ENV_MAT (+0x28..+0x34): D3D's
                                   BUMPENVMAT00, 01, 10, 11, for stage modes 6/7,
                                   scaled to texels (00/10 x width, 01/11 x height
                                   when the coordinates are normalised) */
    uint32_t palette;           /* SZ_I8_A8R8G8B8 (0x0B): guest address of the 256-entry
                                   A8R8G8B8 palette (SET_TEXTURE_PALETTE); 0 otherwise */
} Nv2aTexture;

typedef struct {
    float    x, y, z;           /* surface pixels; z as the title produced it */
    float    rhw;               /* 1/w, 1 for pre-transformed batches */
    uint32_t diffuse;           /* 0xAARRGGBB */
    float    u, v;              /* texels */
} Nv2aVertex;

/* Render state as the title set it, in NV2A's own (OpenGL) enum values:
 * blend factors GL_ZERO/GL_ONE/0x300..0x308/0x8001..0x8004, equations
 * GL_FUNC_ADD 0x8006 etc., compare functions GL_NEVER 0x200 .. GL_ALWAYS 0x207.
 * color_mask uses NV2A's bytes: A 0x01000000, R 0x00010000, G 0x100, B 0x1. */
typedef struct {
    uint32_t blend_enable, blend_src, blend_dst, blend_eq, blend_color;
    uint32_t alpha_test_enable, alpha_func, alpha_ref;   /* ref 0..255 */
    uint32_t depth_test_enable, depth_func, depth_write;
    uint32_t color_mask;
    uint32_t cull_enable, cull_face, front_face;
    uint32_t zeta_va;                                    /* 0: no depth surface */
    float    depth_min, depth_max;                       /* SET_CLIP_MIN/MAX */
    /* SET_STENCIL_*: compare function as above; ops GL_KEEP 0x1E00, GL_ZERO 0,
     * GL_REPLACE 0x1E01, GL_INCR 0x1E02, GL_DECR 0x1E03, GL_INVERT 0x150A,
     * GL_INCR_WRAP 0x8507, GL_DECR_WRAP 0x8508. Reset values GL_ALWAYS, masks
     * 0xFF, GL_KEEP. A title can confine a pass to the pixels an earlier pass
     * marked (a full-screen quad that only marked pixels pass); a back end
     * that ignores these draws that pass over the whole surface. */
    uint32_t stencil_enable, stencil_func, stencil_ref, stencil_func_mask;
    uint32_t stencil_write_mask, stencil_fail, stencil_zfail, stencil_zpass;
    /* Appended: SET_WINDOW_CLIP_TYPE/HORIZONTAL/VERTICAL (D3D SetScissors).
     * wclip 0: none (never set, or an inclusive rect covers the surface clip),
     * 1: draw only inside the union of the 8 rects, 2: only outside it. Rects
     * are x0, y0, x1, y1 in real (anti-aliased) surface pixels, x1/y1
     * exclusive. Clears ignore them, as on the NV2A. */
    uint32_t wclip;
    int32_t  wclip_rect[8][4];
    /* Appended: SET_POLY_OFFSET_FILL_ENABLE (0x338), SET_POLYGON_OFFSET_SCALE_FACTOR (0x384) / BIAS (0x388).
     * D3D ZBias n sets factor -0.25n, units -n (Crimson Skies decals 4, shadow receivers 1, damage mask 16). */
    uint32_t poly_fill;
    float    poly_factor, poly_units;
} Nv2aRenderState;

/* The register-combiner program, as the title wrote the registers. `rc` is
 * the raw words (ICW/OCW per stage, FACTOR0/1, the final combiner words,
 * COMBINER_CONTROL, SHADER_STAGE_PROGRAM); with `fog_color` and `pad` it is
 * 56 words, the RCState of renderer-vk/shaders/nv2a_rc.glsl, so a back end
 * can copy the whole struct into a UBO/SSBO as-is (fog_color lands in the
 * shader's ctl.z, which it does not read). */
typedef struct {
    Nv2aCombiner rc;
    uint32_t fog_color;         /* 0xAARRGGBB; already swapped from FOG_COLOR's
                                   R-in-bits-0-7. rgb is the fog register's rgb */
    uint32_t pad;
} Nv2aCombinerState;

/* Per-vertex inputs of the combiners, one per Nv2aVertex (same index). What
 * the CPU rasteriser computes per pixel from them, and a GPU must too:
 *   v1    = specular, interpolated affinely in screen space, like diffuse;
 *   fog   = (fog_color.rgb, fog), fog interpolated affinely;
 *   t[st] = texture st at (u/q, v/q), where u, v and q are each interpolated
 *           perspective-correctly with the vertex's rhw (stage 0's u, v are
 *           Nv2aVertex.u/.v), for stage modes 1-2 (PROJECT2D/3D). A stage
 *           whose mode is 0 reads (0,0,0,1); one whose texture is NULL reads
 *           white (1,1,1,1).
 * str[st-1] is stage st's raw s, t, r (not divided, not scaled), perspective-
 * correct like u, v: the cube map (3) and dot-product modes (12, 14, 17) read
 * them, with q[1..3] as the eye vector of DOT_RFLCT_SPEC.
 * ponytail: stage 0 has no str (cube on stage 0 reads like PROJECT2D). */
typedef struct {
    uint32_t specular;          /* 0xAARRGGBB, the vertex's oD1 */
    float    fog;               /* fog factor 0..1, after the fog unit
                                   (1: no fog, fog disabled) */
    float    uv[3][2];          /* stages 1-3: texels, scaled like stage 0's
                                   (x width/height for swizzled/DXT) */
    float    q[4];              /* stages 0-3: the coordinate's q (1 if unset) */
    float    str[3][3];         /* stages 1-3: raw s, t, r */
    float    nrm[3], wpos[3];   /* world normal and position for per-pixel
                                   lighting (renderer-vk/nv2a_vk_gfx.c); all 0
                                   unless nv2a_vsh_set_world_out is on and the
                                   program lights with it */
    float    r0;                /* stage 0's raw r (PROJECT3D depth compare: shadow taps) */
} Nv2aVertexExtra;

typedef struct {
    const Nv2aVertex  *vertices;    /* triangle list: count is a multiple of 3 */
    uint32_t           count;
    const Nv2aTexture *texture;     /* NULL: untextured */
    const Nv2aRenderState *state;
    /* Appended for the register combiners. combiner is NULL when the
     * executor's own path would not run them for this batch (combiners never
     * programmed, RECOMP_NO_COMBINERS, or a screen-space batch): then draw
     * texture * diffuse as before and ignore the rest. When it is set, every
     * pixel's colour (before alpha test and blend) is nv2a_rc() of the inputs
     * described at Nv2aVertexExtra, and extra is set too. stage_texture[i] is
     * stage i+1's texture: NULL unless the combiners are on, the stage's mode
     * is non-zero and the stage is usable. */
    const Nv2aCombinerState *combiner;
    const Nv2aTexture *stage_texture[3];
    const Nv2aVertexExtra *extra;   /* count entries, or NULL */
    /* Appended: set when the back end runs the vertex program itself (vsh_ok
     * said yes): vertices and extra are NULL, count is vsh->idx's length. */
    const struct Nv2aVshBatch *vsh;
} Nv2aBatch;

/* A vertex-program batch for the GPU (RECOMP_VSH_GPU, nv2a_pb_exec.c
 * raster_batch_gpu; renderer-vk/shaders/nv2a_vsh.glsl runs it). idx is a
 * triangle list of vertex numbers, in the CPU path's corner order; vertex v
 * is nin vec4s at in + v * nin * 4, its inputs v0..v15 in order, slot[k] = the
 * position of input k or 0xFF. The rest is what the CPU path applies after
 * the program (xf_post, backend_from_xf, fog_factor, raster_xf_clipped). */
/* The vertex gather of a vsh batch, run by the back end (its record thread) instead of the
 * walk (RECOMP_GATHER_DEFER, default on): input k of vertex v is read from base[k] +
 * ix[v] * stride[k] in format type[k] (fetch_attr's), or is imm[k] (mode 0). The walk
 * checked every range; inl/inl_bytes: an inline array's payload the bases point into. */
typedef struct Nv2aGather {
    const uint8_t *base[16];
    uint32_t stride[16];
    uint8_t  type[16], size[16], mode[16], in_inl[16];
    float    imm[16][4];
    const uint32_t *ix;
    const uint8_t *inl;
    uint32_t inl_bytes;
} Nv2aGather;
void nv2a_gather_run(const Nv2aGather *g, uint32_t nin, uint32_t first, uint32_t nv, float *out);

typedef struct Nv2aVshBatch {
    const uint32_t (*prog)[4];      /* raw instructions, start slot .. FINAL */
    uint32_t nprog;
    const float (*c)[4];            /* c[0..191] */
    const uint32_t *idx;
    const float *in;
    uint32_t nverts, nin;
    uint8_t  slot[16];
    uint32_t near_z, fog_enable, fog_mode;
    float    aa[2], near_off;       /* aa scale; viewport z offset (c[59].z) */
    float    fog[2];                /* fog_param[0..1] */
    float    tsc[4][2];             /* texel scale per stage */
    uint32_t world, world_c;        /* nv2a_vsh_world_mode: world normal/position outputs */
    Nv2aVertexExtra probe;          /* vertex 0's nrm and wpos, for the back end's per-batch looks */
    const Nv2aGather *gather;       /* set: in is NULL and the back end gathers (nv2a_gather_run) */
    float    far_z;                 /* far clip plane in screen z (SET_CLIP_MAX), 0 = none (RECOMP_CLIP_FAR) */
    uint32_t in_keep;               /* 1: `in` is a vertex-cache block (NV2A_VCACHE) that stays valid until the
                                       record thread has run this draw: the ring carries the pointer, not a copy */
} Nv2aVshBatch;

typedef struct {
    /* flags: CLEAR_SURFACE bits (Z 0x1, stencil 0x2, colour 0xF0).
     * zstencil: SET_ZSTENCIL_CLEAR_VALUE (depth in the top 24 bits for Z24S8). */
    void (*clear)(const Nv2aSurface *s, const Nv2aRenderState *rs,
                  uint32_t flags, uint32_t argb, uint32_t zstencil);
    void (*draw)(const Nv2aSurface *s, const Nv2aBatch *b);
    void (*flip)(void);
    /* Appended (may be NULL): a point the title can wait on -- a semaphore
     * release (0x1D70) or WAIT_FOR_IDLE (0x0110). After it the title may
     * rewrite memory that earlier draws read (Crimson Skies renders every
     * menu string into one 512x64 texture, draws it, waits, renders the next),
     * so a back end that caches guest memory must look at it again. */
    void (*sync)(void);
    /* Appended (may be NULL): once per ack-thread tick, outside any walk
     * (the settings menu re-presents the last frame while the guest is paused). */
    void (*idle)(void);
    /* Appended (may be NULL): can draw() take an Nv2aBatch.vsh batch of this
     * many bytes now (additive: blend dst ONE)? Asked per batch; no: the CPU
     * transforms it. */
    int (*vsh_ok)(uint32_t bytes, int additive);
    /* Appended (may be NULL): the segment walk is about to read commands up to
     * a new PUT. Whatever the title wrote after a sync() can only be drawn from
     * here on, so a back end may hold its sync() re-check until this call.
     * The DMA walk (RECOMP_PB_WALK=dma) never calls it. */
    void (*seg)(void);
    /* Appended (may be NULL: written at once): publish DMA_GET. D3D frees what
     * the commands before GET used (a texture it rewrites), so a back end that
     * runs draws later than the walk must hold GET back until it has read them. */
    void (*get_write)(volatile uint32_t *reg, uint32_t v);
    /* Appended (may be NULL): the semaphore release and the kick's fence latch
     * (0x400B10), in order with the draws before them; 0: not taken, the
     * executor writes it now. */
    int (*guest_write)(volatile uint32_t *p, uint32_t v);
    /* Appended (may be NULL): a software method is about to reach the title's
     * interrupt handler, which wakes D3D: everything before it is done here. */
    void (*fence)(void);
    /* Appended (may be NULL): raise the software method through isr once
     * everything before it is done; 1: taken (queued), 0: the executor does
     * fence() + isr itself. Only without flip pacing. */
    int (*swm)(int (*isr)(uint32_t, uint32_t, uint32_t), uint32_t subch, uint32_t method, uint32_t param);
} Nv2aBackend;

/* Register (or, with NULL, remove) the back end. Call before the title starts
 * submitting work; the executor must also be enabled (RECOMP_PB_EXEC). */
void nv2a_backend_register(const Nv2aBackend *backend);

/* Register a back end that must synchronize a surface into guest memory
 * before the flip's window snapshot or framebuffer dump. present_sync runs
 * synchronously on the executor thread and must complete pending GPU work and
 * readback before returning; it must not present a window. flip still runs
 * after the snapshot and dump. A NULL present_sync disables synchronization;
 * a NULL backend removes both registrations. A later nv2a_backend_register
 * call replaces both registrations. */
void nv2a_backend_register_with_present_sync(const Nv2aBackend *backend,
                                             void (*present_sync)(void));

/* Decode a whole texture to 0xAARRGGBB, row-major, width*height entries.
 * Handles every format the executor can sample (swizzled, linear, DXT).
 * Returns 0 if the format is not supported. */
int nv2a_backend_decode_texture(const Nv2aTexture *tex, uint32_t *argb_out);
/* Decode this thread's next textures from bytes (a snapshot) instead of guest memory; NULL: guest. */
void nv2a_backend_decode_src(const uint8_t *bytes);

/* Where BACK_END_WRITE_SEMAPHORE_RELEASE (0x1D70) values land: the guest VA
 * of the semaphore the title reads GPU progress from (for XDK D3D, the
 * pointer at device+0x30). The executor writes each release there once it
 * has executed everything before it -- which is
 * what lets D3D's fence waits and ring-space checks see real progress.
 *
 * ponytail: the title supplies the address instead of the executor resolving
 * the semaphore context DMA object through RAMIN. */
void nv2a_pb_set_semaphore_target(uint32_t guest_va);

#endif /* NV2A_BACKEND_H */
