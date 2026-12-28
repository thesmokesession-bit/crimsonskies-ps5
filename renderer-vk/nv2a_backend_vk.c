/*
 * nv2a_backend_vk.c - Vulkan implementation of the toolkit's Nv2aBackend.
 *
 * Matches xf_rows() in nv2a_pb_exec.c for what the interface carries today:
 * affine diffuse, perspective-correct stage-0 texcoords, nearest texel with
 * wrap/mirror/clamp. Proven against the CPU rasteriser by tests/bk_diff.c.
 *
 * Calls arrive on the NV2A poll thread one at a time (nv2a_backend.h), so the
 * state below needs no locking and the device is created on the first call.
 *
 * Render state (step 4c) follows the executor, not textbook GL: put_pixel()'s
 * blend factors/equations and colour mask, alpha_test_pass() on the 8-bit
 * alpha, depth_pass() with the write after the alpha test. Two things the CPU
 * rasteriser does not do at all, culling and stencil, are done as the NV2A
 * (GL) defines them; tests/bk_diff.c checks those against the CPU drawing the
 * expected result directly.
 *
 * ponytail (each a known ceiling, upgrade when a title needs it):
 *  - depth lives on the GPU only, as the executor keeps it host-side (s_zbufs)
 *    and never in guest memory: no zeta load/writeback. One depth image for
 *    every zeta surface; binding a different zeta_va resets it to far (the
 *    executor keeps four). Z24 scaling assumed (Z16 titles: depth compares
 *    still order correctly, clears to the Z24 reading of the clear value).
 *  - depth_min/max are ignored, as the executor ignores them.
 *
 * Performance (perf step):
 *  - texture cache: decoded textures stay on the GPU keyed by (offset, format,
 *    w, h, pitch, levels) + a 64-bit FNV-1a of the guest's level-0 source
 *    bytes. A texture is hashed at most once per epoch (bumped at every flip
 *    and writeback), so a title rewriting one in place (movies) re-uploads on
 *    its next frame. LRU over NV2A_TEX_CACHE_MB (default 256); an entry the
 *    frame being recorded uses is never evicted. The executor's sync() (a
 *    semaphore release or WAIT_FOR_IDLE, after which the title may rewrite a
 *    texture) bumps the epoch too, and a texture rewritten after this frame
 *    used it gets a new image (Crimson Skies: every menu string goes through
 *    one 512x64 texture). ponytail: linear lookup over TEXC_CAP entries, a
 *    hash table if it ever shows in a profile; retired images wait for the LRU.
 *  - per-surface targets: up to SLOT_CAP scaled colour targets keyed by
 *    color_va (LRU), so a double-buffered title flipping between two surfaces
 *    never reloads either from guest memory. g.d's colour-target fields alias
 *    the current slot (never nv2a_vk_target_create'd here, so never
 *    nv2a_vk_device_destroy them). Leaving a slot that was drawn since its last
 *    writeback writes it back (render-to-texture reads guest memory); a slot is
 *    loaded only when created or when guest memory no longer hashes to what we
 *    last wrote or loaded for it. present_sync still writes the current one.
 *    Depth stays one image keyed by zeta_va as before (never round-tripped).
 *  - render target as texture (hd-menu step): a texture at another slot's
 *    surface (same size, pitch and pixel size, guest memory still what we
 *    wrote back) is a GPU copy of that slot's scaled image, not a decode of
 *    the guest-size writeback (rtt_slot/rtt_copy), so a title that draws into
 *    one surface and then samples it (Crimson Skies: the 1280x480 back buffer
 *    each frame) keeps the internal resolution. Unscaled targets take the old
 *    path (bit-identical). Textures at a slot's address are never dumped.
 *
 * Internal resolution (step 4g): the target is NV2A_RENDER_W x NV2A_RENDER_H
 * (or nv2a_backend_vk_set_render_size), not the surface size; 0 = the surface
 * size, exactly as before. Vertices stay in surface pixels: the shaders map
 * them to NDC with pc.surf and the viewport is the whole target, so scaling
 * (non-uniform too, 640x480 -> 3840x2160) needs no shader change. Clears and
 * the scissor already cover the whole target; only triangles are drawn.
 * Guest memory stays surface-sized: writeback blits the target down into a
 * surface-sized image first, a load blits guest memory up. A load happens on a
 * surface switch, and at the start of a frame only when guest memory no longer
 * hashes to what we last wrote or loaded (the CPU or executor wrote it), so the
 * high-res image is never round-tripped through the guest size.
 *  - the writeback is a box average over all target pixels whose centres
 *    fall in each guest pixel (nv2a_bk_down.comp, straight into the readback
 *    buffer); the load is still a LINEAR up blit.
 *
 * Presenting (nv2a_backend_vk_use): with a caller-made device + present, the
 * back end renders on that device and vk_flip presents the target itself.
 *  - ponytail: the backend and the present share the caller's command pool;
 *    safe because both run on the NV2A poll thread after setup (present_create
 *    on the main thread happens before the guest starts).
 *
 * Register combiners (step 4e): a batch with `combiner` set draws through a
 * second pipeline variant (nv2a_bk_rc.vert/.frag; the old shaders are
 * untouched) with Nv2aVertexExtra at vertex binding 1, the four stage
 * textures at bindings 0-3 and the RCState + per-stage sizes/wrap in a UBO at
 * binding 4.
 *  - ponytail: the UBOs live in a per-frame host-visible arena (RC_CAP draws a
 *    frame; more draw without combiners) and each stage texture is decoded and
 *    uploaded per draw, like stage 0. Same upgrade: a texture cache.
 *
 * Texture modernisation (tex step), every stage, set once from the environment:
 *  - NV2A_TEX_FILTER=nearest|bilinear|trilinear (default trilinear) and
 *    NV2A_TEX_ANISO=1..16 (default 1). nearest is the exact original: the
 *    texelFetch path, bit-identical to before. Otherwise a stage samples with
 *    textureGrad at texel/size_original through a sampler whose address modes
 *    are the stage's (REPEAT / MIRRORED_REPEAT / CLAMP_TO_EDGE). trilinear
 *    builds the mip chain and the sampler follows the stage's own
 *    SET_TEXTURE_FILTER word (tex_samp: MAG bits 24-27, MIN bits 16-23 -> mag,
 *    min and mip filter), as NV2A does: RE 2026-12-20, Crimson Skies sets
 *    0x02062000 (LINEAR, LINEAR_MIPMAP_LINEAR) on walls/terrain/roads, 0x01052000
 *    (POINT, NEAREST_MIPMAP_LINEAR) on env cubes, water stage 3 and the droplet,
 *    0x01012000 (POINT, no mip) on point UI; it never writes LODBIAS or
 *    MAXANISOTROPY. bilinear forces LINEAR without mips. Anisotropy is off by
 *    default (NV2A_TEX_ANISO 16 was the tex step's default: shader taps along the
 *    longer gradient, the CPU path's aniso_footprint; walls shimmered unlike the
 *    game). ponytail: the title's LOD bias and max anisotropy are not read
 *    (Crimson Skies writes neither); a pack image on a no-mip stage samples level 0.
 *  - NV2A_TEX_DUMP=<dir>: each decoded texture not already there is written
 *    once as <dir>/<hash16>_<w>x<h>_<fmt>.png (hash: the cache's FNV-1a of the
 *    guest source bytes, fmt the NV097 colour code in hex).
 *  - NV2A_TEX_PACK=<dir>: a PNG of that name, any size, replaces the decode.
 *    Coordinates stay texel/size_original, so a 4x pack lines up; a replaced
 *    texture is sampled even in nearest mode (with a NEAREST sampler).
 *  - AA: no MSAA (multisampled targets, resolves and a draw to load guest
 *    memory into one: not cheap here). NV2A_RENDER_W/H above the surface size
 *    + the box writeback is supersampling, which is the AA option.
 *  ponytail: PNG via vendored stb (third_party/), synchronous on the poll thread
 *  at first upload; mips only for the trilinear mode.
 */
#include "nv2a_backend_vk.h"
#include "nv2a_vk_device.h"
#include "nv2a_vk_present.h"
#include "nv2a_bk.vert.spv.h"
#include "nv2a_bk.frag.spv.h"
#include "nv2a_bk_rc.vert.spv.h"
#include "nv2a_bk_rc.frag.spv.h"
#include "nv2a_bk_down.comp.spv.h"
#include "nv2a_bk_vsh.vert.spv.h"
#include "nv2a_bk_vsh_rc.vert.spv.h"
#include "nv2a_bk_vsh_lit.vert.spv.h"
#include "../d3d/d3d8_swizzle.h"
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <dirent.h>
#include <unistd.h>                   /* usleep: NV2A_TEX_PACK_DELAY_MS */

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define STBI_ONLY_PNG
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STB_IMAGE_IMPLEMENTATION
#include "third_party/stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "third_party/stb_image_write.h"
#pragma GCC diagnostic pop
#include "text_hd.h"                      /* crisp 4x __TextSurface__ (NV2A_TEXT_HD, frame_tex_body) */

extern ptrdiff_t xbox_GetMemoryOffset(void);

#define VTX_STRIDE 28u              /* sizeof(Nv2aVertex) */
#define VTX_CAP    (256u * 1024u)   /* vertices per frame */
#define TEX_CAP    2048             /* draws per submit (descriptor sets); more submit and go on */
#define TEXC_CAP   1024             /* cached textures */
#ifdef NV2A_VK_NEG_SLOTS1
#define SLOT_CAP   1                /* test-only: one target, every switch reloads */
#else
#define SLOT_CAP   6                /* colour targets kept (per guest surface; 6: two sizes at one address, ownerdrops) */
#endif
#define XTR_STRIDE 112u             /* sizeof(Nv2aVertexExtra) */
#define RC_CAP     2048             /* combiner draws per submit; more submit and go on */
#define RC_SLOT    512u             /* bytes per UBO slot: >= sizeof(BkRcUbo), any UBO alignment */

_Static_assert(sizeof(Nv2aVertex) == VTX_STRIDE, "Nv2aVertex layout changed");
_Static_assert(offsetof(Nv2aVertex, diffuse) == 16 && offsetof(Nv2aVertex, u) == 20,
               "Nv2aVertex layout changed");

_Static_assert(sizeof(Nv2aVertexExtra) == XTR_STRIDE && offsetof(Nv2aVertexExtra, uv) == 8
               && offsetof(Nv2aVertexExtra, q) == 32
               && offsetof(Nv2aVertexExtra, str) == 48 && offsetof(Nv2aVertexExtra, nrm) == 84
               && offsetof(Nv2aVertexExtra, wpos) == 96
               && offsetof(Nv2aVertexExtra, r0) == 108, "Nv2aVertexExtra layout changed");
_Static_assert(sizeof(Nv2aCombinerState) == 224, "Nv2aCombinerState is not nv2a_rc.glsl's RCState");

typedef struct {                    /* nv2a_bk_rc.frag's UBO (std140) */
    Nv2aCombinerState cs;
    uint32_t st[4][4];              /* per stage: width, height, addr_u, addr_v */
    uint32_t sf[4];                 /* per stage: 0 texelFetch, n >= 1 sampled, up to n aniso taps */
    float    bm[4][4];              /* per stage: bump-env matrix 00, 01, 10, 11 (modes 6/7) */
} BkRcUbo;
_Static_assert(sizeof(BkRcUbo) <= RC_SLOT, "RC_SLOT too small");

typedef struct { VkImage img; VkDeviceMemory mem; VkImageView view; uint32_t mips; } BkTex;

typedef struct {                    /* a cached texture; img == 0: free */
    BkTex t;
    uint32_t off, fmt, w, h, pitch, levels, epoch;
    uint32_t iw, ih, rep, rtt;      /* the image's size (a pack's, if rep; a target's, if rtt) */
    int32_t pk;                     /* async pack: index + 1 of a pack file still decoding (original drawn) */
    uint32_t pkb;                   /* pack ready, flips found in flight in a row (pk_flip) */
    uint64_t hash, lru, serial, bytes;   /* serial: the frame that last used it */
    uint64_t rsub;                  /* the recording submit (fq.nsub) that last used it */
    uint32_t raw;                   /* NV2A_VK_SYNC_CHECK: sync() count when last hashed */
    uint32_t wseq, pal, hb;         /* NV2A_VK_WT: write sequence, palette and length at the hash (0: untracked) */
    uint32_t wpre, wsuf, wpalhot;   /* NV2A_VK_WT: bytes at the ends on hot pages, palette on a hot page: compared by value */
    uint64_t whh;                   /* NV2A_VK_WT: their hash at the protect */
    uint32_t wdirty;                /* NV2A_VK_WT: writes found in a burst (120 frames); past NV2A_VK_WT_GIVEUP: hashed plain */
    uint64_t wdframe;               /* NV2A_VK_WT: frame of the last write found; plain hashing ends 300 frames after it */
} TexEnt;

typedef struct {                    /* a colour target for one guest surface; col.img == 0: free */
    BkTex col;
    Nv2aSurface surf;
    uint32_t w, h;
    uint64_t ghash, lru;            /* ghash: guest surface hash at our last writeback/load */
    uint32_t wseq, wva, wlen;       /* surf_same: NV2A_VK_WT sequence of the protect before the last matching hash, its range */
    int dirty;                      /* drawn since the last writeback (deferred: pending) */
    uint64_t gen;                   /* frames begun on it: an rtt copy of a pending target re-copies */
    uint32_t wbn, rtn, cpw;         /* diag ([WB] 150 flips): writebacks, sampled as a GPU copy, guest hash mismatches */
} Slot;

typedef struct {                    /* the shaders' push-constant block, 112 bytes */
    float    surf[2];
    uint32_t textured, addr_u, addr_v, tex_w, tex_h, alpha_func, alpha_ref;
    uint32_t filt;                  /* as BkRcUbo.sf (fragment stages only) */
    uint32_t wmode, wpad;           /* window clip, fragment only: bk_wclip_pass() */
    uint32_t wr[8][2];              /* target pixels: x0 | x1 << 16, y0 | y1 << 16 */
} BkPush;

/* Render state a pipeline bakes in (stencil ref/masks and the blend constant
   are dynamic). Built zeroed, so memcmp compares it. */
typedef struct {
    uint32_t blend, src, dst, eq, cmask, cull, front;
    uint32_t ztest, zfunc, zwrite, st, sfunc, sfail, szfail, szpass;
    uint32_t rc;                    /* the combiner variant */
    uint32_t vsh;                   /* the vertex program runs here (nv2a_bk_vsh.vert) */
} PipeKey;

#ifndef PIPE_CAP                    /* ponytail: linear cache; flushed when full */
#define PIPE_CAP 128                /* 64 + the vertex-program variants */
#endif
#define DEPTH_W  1280u              /* as the executor's NV_ZBUF_W/H */
#define ZS_CAP   4                  /* depth images kept, one per zeta surface */
/* Colour-less (depth-only) targets, i.e. the game's shadow maps: target pixels
   per guest pixel. 1 = the original 256x256; raise it for sharper shadows (the
   shadow taps scale their coordinates by it, nv2a_bk_rc.frag stage()). */
#ifndef NOCOL_SCALE
#define NOCOL_SCALE 1u
#endif
static uint32_t gfx_nocol_scale(void);
static int gfx_p8_off(void);              /* nv2a_vk_gfx.c: CS_GFX_P8AB test toggle */   /* nv2a_vk_gfx.c: NOCOL_SCALE x the shadow upgrade (1, 2 or 4) */
#define DEPTH_H  1024u

static struct {
    int up, failed;
    Nv2aVkDevice d;
    VkDescriptorSetLayout dsl, dsl_rc;
    VkPipelineLayout pl, pl_rc;
    VkShaderModule vs, fs, vs_rc, fs_rc;
    struct { PipeKey k; VkPipeline p; } pipes[PIPE_CAP]; int npipes;
    VkPipelineCache pcache;          /* nv2a_vk_rcspec.c pcache(): every pipeline, saved to disk */
    VkPipeline bound;
    VkRenderPass rp;                /* colour + depth/stencil, both kept */
    VkFramebuffer fb;
    VkFormat ds_fmt; VkImage ds_img; VkDeviceMemory ds_mem; VkImageView ds_view;
    uint32_t ds_w, ds_h, zeta_va;   /* the bound depth image (zs[zcur]) and its zeta surface */
    VkImageView ds_dview;           /* its depth aspect, for sampling */
    struct { uint32_t va, w, h, ro; VkImage img; VkDeviceMemory mem; VkImageView view, dview; } zs[ZS_CAP];
    int zcur, zclear;               /* zclear: clear the bound one (far) at the next begin_frame */
    TexEnt zte[ZS_CAP];             /* zs[i] sampled as a texture (a shadow map) */
    VkSampler samp;
    VkSampler fsamp[2][2][3][3][3]; /* mag, min (0 point, 1 linear), mip (0 none, 1 nearest, 2 linear),
                                       address mode u, v (tex_samp) */
    uint32_t filt, aniso;           /* 0 nearest, 1 bilinear, 2 trilinear; max taps */
    const char *dump_dir, *pack_dir;
    VkBuffer vbuf; VkDeviceMemory vmem; uint8_t *vmap; uint32_t vused;
    VkBuffer xbuf; VkDeviceMemory xmem; uint8_t *xmap;   /* Nv2aVertexExtra, parallel to vbuf */
    VkBuffer ubuf; VkDeviceMemory umem; uint8_t *umap; uint32_t nrc;   /* RC UBO arena */
    uint32_t ndraw;                 /* draws recorded since the last submit */
    VkDescriptorPool dpool;         /* per frame, reset at frame end */
    VkDescriptorPool dpool_fixed;   /* the dummy texture's set */
    BkTex dummy; VkDescriptorSet dummy_set;
    VkCommandBuffer cmd; int rec;
    int scissored;                  /* the window-clip scissor is set */
    VkBuffer rb; VkDeviceMemory rbm; VkDeviceSize rb_size;
    Nv2aSurface surf; int have_surf;      /* the current slot's surface */
    uint32_t req_w, req_h; int req_read;   /* render size asked for; 0 = surface size */
    BkTex gimg; uint32_t gimg_w, gimg_h;   /* guest-sized upload stage for scaled loads */
    Slot slots[SLOT_CAP]; Slot *cur;
    TexEnt tc[TEXC_CAP];
    uint64_t tc_bytes, tc_budget, tick, serial;   /* serial: frames submitted */
    uint32_t epoch;                 /* textures re-hashed once per epoch */
    VkDescriptorSetLayout dsl_down; VkPipelineLayout pl_down; VkPipeline down;
    VkShaderModule cs_down; VkDescriptorSet down_set;
    Nv2aVkStats st;
    int use_dev;                    /* g.d's device came from nv2a_backend_vk_use */
    Nv2aVkPresent *p;               /* flip presents here when set */
    VkBuffer p_rb;                  /* test-only: presented pixels */
    int warned_vtx, warned_tex, warned_rc;
} g;

/* Hitch log (RECOMP_HITCH_MS, default 50; 0 off): a frame (flip to flip) longer
   than that logs where its time went; every 150 flips a frame-time percentile
   line. Reads and fence re-waits are counted by kernel_bridge.c (weak: test
   links without it read 0). */
uint64_t xbox_HostNowNs(void);
static struct { uint64_t pack_ns, pack_n, miss_ns, miss_n, free_n, free_b, pipe_ns, pipe_n, pipe_flush, dec_ns, up_ns; } hz;
extern uint64_t g_hitch_read_n __attribute__((weak)), g_hitch_read_ns __attribute__((weak)),
                g_hitch_read_b __attribute__((weak)), g_hitch_rewait_n __attribute__((weak)),
                g_nv2a_walk_ns __attribute__((weak));   /* nv2a_pb_scan.c: NV2A thread busy in walks */

/* Deferred writeback (perf; NV2A_VK_WB_DEFER, default 1, 0 = the old writeback at
   every target switch). Leaving a target submits its commands without waiting
   (soft_finish) and leaves it pending (dirty): guest memory keeps its last
   writeback. A texture at a pending target's address samples a GPU copy of it
   (rtt_slot, unscaled targets too); one that cannot (another size or format) writes
   it back first (wb_sync, counted as [WB] on-demand). present_sync writes every
   pending target back once per frame (finish_frame(2)); NV2A_VK_WB_DEFER=2 writes
   only the current one there, so the back buffer stays GPU-only.
   ponytail: no fences: the per-flip finish waits idle anyway, so command buffers,
   oneshots, staging buffers and framebuffers retired since are freed there (an
   async readback ring is the upgrade if that wait shows). A guest CPU read of a
   pending surface is not detected (it reads the last flip's pixels); a CPU write is
   (begin_frame's hash check reloads it; [WB] cpu writes). */
#define RCMD 64                 /* command buffers for soft submits, a ring (each waits only for its own fence) */
#define WD_N 256                /* retired oneshots / staging buffers kept until their fence */
#define WD_FB 64                /* retired framebuffers */
/* Record-thread stalls by kind (perf, arena-20261207): time the thread that owns g
   spent waiting, '[VK] stalls/150 flips' and per [HITCH] frame. */
enum { ST_ARENA, ST_CMD, ST_LAP, ST_RETIRE, ST_TEXB, ST_FINISH, ST_ONESHOT, ST_PRESENT, ST_N };
static const char *const st_name[ST_N] = { "arena", "cmdbuf", "fencelap", "retire", "texbudget", "finish", "oneshot", "present" };
static uint64_t st_ns[ST_N], st_n[ST_N];
static void st_add(int k, uint64_t t0) { st_ns[k] += xbox_HostNowNs() - t0; st_n[k]++; }
/* A failing submit, wait or fence (VK_ERROR_DEVICE_LOST on the console ends the process
   with no line otherwise): logged and flushed, first 8 then every 1000th (wb-20261207). */
static VkResult vkck(VkResult r, const char *what)
{
    static unsigned n;
    if (r != VK_SUCCESS && r != VK_TIMEOUT && (++n <= 8 || n % 1000 == 0)) {
        fprintf(stderr, "[VKBE] %s: VkResult %d%s (#%u)\n", what, (int)r, r == VK_ERROR_DEVICE_LOST ? " DEVICE_LOST" : "", n);
        fflush(stderr);
    }
    return r;
}
#include "nv2a_vk_prof.c"   /* NV2A_VK_GPUPROF=1: GPU ms by kind of work; =2: also per main-target draw key */
static int s_defer = -1;
static int defer_on(void)
{
    if (s_defer < 0) {
        const char *e = getenv("NV2A_VK_WB_DEFER");
        s_defer = e && *e ? atoi(e) : 1;
        fprintf(stderr, "[WB] deferred writeback %d (NV2A_VK_WB_DEFER=0: off)\n", s_defer);
    }
    return s_defer;
}
static struct {
    VkCommandBuffer prim, cmd[RCMD]; int cnext;      /* g.cmd: prim, or a ring one after a soft submit */
    uint64_t cseq[RCMD];                             /* the fence seq of each ring buffer's last submit */
    VkCommandBuffer one[WD_N]; int none;             /* retired until their fence */
    VkBuffer buf[WD_N]; VkDeviceMemory mem[WD_N]; int nbuf;
    VkFramebuffer fb[WD_FB]; int nfb;
    int inflight;                                    /* submits not waited for */
    VkBuffer rb[SLOT_CAP]; VkDeviceMemory rbm[SLOT_CAP]; VkDeviceSize rbs[SLOT_CAP];   /* per-slot readback */
    VkDescriptorSet ds[SLOT_CAP];
    uint64_t soft, ondemand, cpuw, maxq;                      /* maxq: deepest fenced-submit backlog seen ([WB] diag) */
    uint64_t oseq[WD_N], bseq[WD_N], fsub[WD_FB];           /* per retired item: fence seq (one, buf) / recording submit (fb) */
} wd;

/* Fences on the deferred submits (perf, NV2A_VK_WB_DEFER=3 / record thread): what a
   finished submit used is freed without waiting the queue idle (retired textures,
   oneshots, staging buffers, framebuffers). fq.sseq: fenced submits made; sdone: the
   ones known complete. A recording submit r (fq.nsub counts them) is done when its
   fence seq is. ponytail: FQ fences in a ring; a slot still pending is waited for. */
#define FQ 256
static struct { VkFence f[FQ]; uint64_t seq[FQ], sseq, sdone, nsub, subseq[FQ]; int on; } fq = { .on = -1 };
static int fq_on(void)                      /* NV2A_VK_FENCES=0: no fences, the old idle-wait frees */
{
    if (fq.on < 0) { const char *e = getenv("NV2A_VK_FENCES"); fq.on = !(e && e[0] == '0'); }
    return fq.on;
}
static VkFence fq_next(void)
{
    int k = (int)(fq.sseq % FQ);
    if (!fq_on()) return VK_NULL_HANDLE;
    if (!fq.f[k]) {
        VkFenceCreateInfo fi; memset(&fi, 0, sizeof fi);
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (vkck(vkCreateFence(g.d.dev, &fi, NULL, &fq.f[k]), "vkCreateFence") != VK_SUCCESS) { fq.f[k] = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
    } else {
        if (fq.seq[k] > fq.sdone) {             /* the ring is a full lap behind */
            uint64_t t0 = xbox_HostNowNs();
            vkck(vkWaitForFences(g.d.dev, 1, &fq.f[k], VK_TRUE, UINT64_MAX), "vkWaitForFences lap");
            fq.sdone = fq.seq[k];
            st_add(ST_LAP, t0);
        }
        vkResetFences(g.d.dev, 1, &fq.f[k]);
    }
    fq.seq[k] = ++fq.sseq;
    return fq.f[k];
}
static void fq_poll(void)
{
    if (!fq_on()) return;
    while (fq.sdone < fq.sseq) {
        int k = (int)(fq.sdone % FQ);           /* seq sdone + 1 lives in slot sdone % FQ (fq_next); was (sdone + 1) % FQ:
                                                   the newest submit read the previous lap's signaled fence as done */
        if (!fq.f[k] || fq.seq[k] != fq.sdone + 1 || vkWaitForFences(g.d.dev, 1, &fq.f[k], VK_TRUE, 0) != VK_SUCCESS) break;   /* a poll (PS5 has no vkGetFenceStatus) */
        fq.sdone++;
    }
}
static int sub_done(uint64_t r)
{
    return fq_on() && r < fq.nsub && (fq.nsub - r >= FQ || fq.subseq[r % FQ] <= fq.sdone);
}
static void sub_mark(uint64_t seq) { fq.subseq[fq.nsub % FQ] = seq; fq.nsub++; }

/* Arena slices (perf, arena-20261207): the per-recording arenas (vertices + extras,
   combiner UBOs, vertex-program blocks, light UBOs) and the descriptor pool are cut
   into NSL slices. A slice 3/4 full at a submit, or full at a draw, moves on to the
   next one, which waits only for the fence of the last submit that used it (one
   ~3 slices back), instead of the queue going idle. Counters are slice-relative;
   finish_frame (an idle) restarts the current slice. */
#define NSL 4
#define VTX_SL (VTX_CAP / NSL)
static struct { int cur; uint64_t seq[NSL]; VkDescriptorPool pool[NSL]; uint64_t rot; } asl;

/* The queue is idle: free what was retired. */
static void wd_free(void)
{
    int i;
    if (wd.none) vkFreeCommandBuffers(g.d.dev, g.d.cmd_pool, (uint32_t)wd.none, wd.one);
    for (i = 0; i < wd.nbuf; i++) { vkDestroyBuffer(g.d.dev, wd.buf[i], NULL); vkFreeMemory(g.d.dev, wd.mem[i], NULL); }
    for (i = 0; i < wd.nfb; i++) vkDestroyFramebuffer(g.d.dev, wd.fb[i], NULL);
    wd.none = wd.nbuf = wd.nfb = 0;
    wd.inflight = 0;
}
static void wd_wait(int kind)                        /* timed as a plain wait ([GPU] phases vkwait) */
{
    extern uint64_t g_vk_wait_ns, g_vk_waits[2];
    uint64_t t0 = xbox_HostNowNs();
    vkck(vkQueueWaitIdle(g.d.gfx_queue), "vkQueueWaitIdle");
    fq.sdone = fq.sseq;
    g_vk_wait_ns += xbox_HostNowNs() - t0;
    g_vk_waits[0]++;
    st_add(kind, t0);
}
/* Wait for fenced submit `seq` only (not the queue); with fences off, idle. */
static void fq_wait(uint64_t seq, int kind)
{
    int k = (int)((seq - 1) % FQ);             /* fq_next: seq N lives in slot (N - 1) % FQ */
    uint64_t t0;
    if (!fq_on()) { wd_wait(kind); return; }
    if (seq <= fq.sdone) return;
    if (fq.seq[k] != seq || !fq.f[k]) { wd_wait(kind); return; }   /* not in the ring: cannot happen (laps wait) */
    t0 = xbox_HostNowNs();
    vkck(vkWaitForFences(g.d.dev, 1, &fq.f[k], VK_TRUE, UINT64_MAX), "vkWaitForFences");
    fq.sdone = seq;                             /* one queue: earlier submits finished too */
    st_add(kind, t0);
}
/* Free retired items whose submit finished; 1 if anything was freed. */
static int wd_reap(void)
{
    int i, n, got = 0;
    if (!fq_on()) return 0;
    fq_poll();
    for (i = n = 0; i < wd.none; i++)
        if (wd.oseq[i] <= fq.sdone) { vkFreeCommandBuffers(g.d.dev, g.d.cmd_pool, 1, &wd.one[i]); got = 1; }
        else { wd.one[n] = wd.one[i]; wd.oseq[n++] = wd.oseq[i]; }
    wd.none = n;
    for (i = n = 0; i < wd.nbuf; i++)
        if (wd.bseq[i] <= fq.sdone) { vkDestroyBuffer(g.d.dev, wd.buf[i], NULL); vkFreeMemory(g.d.dev, wd.mem[i], NULL); got = 1; }
        else { wd.buf[n] = wd.buf[i]; wd.mem[n] = wd.mem[i]; wd.bseq[n++] = wd.bseq[i]; }
    wd.nbuf = n;
    for (i = n = 0; i < wd.nfb; i++)
        if (sub_done(wd.fsub[i])) { vkDestroyFramebuffer(g.d.dev, wd.fb[i], NULL); got = 1; }
        else { wd.fb[n] = wd.fb[i]; wd.fsub[n++] = wd.fsub[i]; }
    wd.nfb = n;
    return got;
}
static int wd_has_room(void) { return wd.none < WD_N && wd.nbuf < WD_N && wd.nfb < WD_FB; }
static void wd_room(int full)                        /* a retire list is full: free finished ones, else wait */
{
    if (!full || (wd_reap() && wd_has_room())) return;
    if (fq_on() && fq.sdone < fq.sseq) { fq_wait(fq.sdone + 1, ST_RETIRE); if (wd_reap() && wd_has_room()) return; }
    wd_wait(ST_RETIRE); wd_free();
}

/* ---- small helpers ------------------------------------------------------ */

static VkCommandBuffer oneshot_begin(void)
{
    VkCommandBufferAllocateInfo ai; memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = g.d.cmd_pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer c = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(g.d.dev, &ai, &c) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi; memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(c, &bi);
    pf_open(c);
    return c;
}

static void oneshot_end(VkCommandBuffer c)
{
    pf_mark(c, PK_ONESHOT); pf_close(c);
    vkEndCommandBuffer(c);
    VkSubmitInfo si; memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &c;
    vkck(vkQueueSubmit(g.d.gfx_queue, 1, &si, VK_NULL_HANDLE), "vkQueueSubmit oneshot");
    uint64_t t0 = xbox_HostNowNs();
    vkck(vkQueueWaitIdle(g.d.gfx_queue), "vkQueueWaitIdle oneshot");
    st_add(ST_ONESHOT, t0);
    vkFreeCommandBuffers(g.d.dev, g.d.cmd_pool, 1, &c);
}

/* oneshot_end without the wait when deferring: queue order is the only ordering
   needed (it runs before the frame being recorded, after earlier submits). */
static void oneshot_go(VkCommandBuffer c)
{
    if (!defer_on()) { oneshot_end(c); return; }
    pf_mark(c, PK_ONESHOT); pf_close(c);
    vkEndCommandBuffer(c);
    VkSubmitInfo si; memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &c;
    vkck(vkQueueSubmit(g.d.gfx_queue, 1, &si, fq_next()), "vkQueueSubmit oneshot_go");
    wd_room(wd.none == WD_N);
    wd.oseq[wd.none] = fq.sseq; wd.one[wd.none++] = c;
    wd.inflight++;
}

static void mip_barrier(VkCommandBuffer c, VkImage img, uint32_t base, uint32_t count,
                        VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da,
                        VkPipelineStageFlags ss, VkPipelineStageFlags ds)
{
    VkImageMemoryBarrier b; memset(&b, 0, sizeof b);
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = from; b.newLayout = to; b.srcAccessMask = sa; b.dstAccessMask = da;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.baseMipLevel = base; b.subresourceRange.levelCount = count;
    b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(c, ss, ds, 0, 0, NULL, 0, NULL, 1, &b);
}

static void image_barrier(VkCommandBuffer c, VkImage img, VkImageLayout from, VkImageLayout to,
                          VkAccessFlags sa, VkAccessFlags da,
                          VkPipelineStageFlags ss, VkPipelineStageFlags ds)
{
    VkImageMemoryBarrier b; memset(&b, 0, sizeof b);
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = from; b.newLayout = to; b.srcAccessMask = sa; b.dstAccessMask = da;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(c, ss, ds, 0, 0, NULL, 0, NULL, 1, &b);
}

/* Copy w*h ARGB pixels into a staging buffer, then into img (TRANSFER_DST),
   leaving it in `final` layout. */
static int upload(VkImage img, uint32_t w, uint32_t h, const uint32_t *argb, VkImageLayout final,
                  VkAccessFlags final_access, VkPipelineStageFlags final_stage)
{
    VkBuffer sb; VkDeviceMemory sm; void *p;
    VkDeviceSize bytes = (VkDeviceSize)w * h * 4;
    if (nv2a_vk_buffer_create(&g.d, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1, &sb, &sm) != VK_SUCCESS)
        return 0;
    vkMapMemory(g.d.dev, sm, 0, bytes, 0, &p);
    memcpy(p, argb, (size_t)bytes);
    vkUnmapMemory(g.d.dev, sm);
    VkCommandBuffer c = oneshot_begin();
    image_barrier(c, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  0, VK_ACCESS_TRANSFER_WRITE_BIT,   /* after submits still reading it (deferred) */
                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy r; memset(&r, 0, sizeof r);
    r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; r.imageSubresource.layerCount = 1;
    r.imageExtent.width = w; r.imageExtent.height = h; r.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(c, sb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    image_barrier(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, final,
                  VK_ACCESS_TRANSFER_WRITE_BIT, final_access,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, final_stage);
    oneshot_go(c);
    if (defer_on()) { wd_room(wd.nbuf == WD_N); wd.bseq[wd.nbuf] = fq.sseq; wd.buf[wd.nbuf] = sb; wd.mem[wd.nbuf++] = sm; return 1; }
    vkDestroyBuffer(g.d.dev, sb, NULL);
    vkFreeMemory(g.d.dev, sm, NULL);
    return 1;
}

/* The device's largest 2D image side. A garbage surface clip or image rect from a bad
   pushbuffer read (65280 = 0xFF00 after "[FENCE] release backwards") is refused here:
   MoltenVK asserts and aborts on it, other drivers fail the create. */
static uint32_t max_dim(void)
{
    static uint32_t m;
    if (!m) { VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(g.d.phys, &p); m = p.limits.maxImageDimension2D; }
    return m;
}

static VkFormat g_img_fmt = VK_FORMAT_B8G8R8A8_UNORM;   /* img_create/view_create format; bc_create sets BC1-3 */
/* A device-local w x h B8G8R8A8 image (no view) with usage and mips levels. */
static int img_create(uint32_t w, uint32_t h, uint32_t mips, VkImageUsageFlags usage, BkTex *t)
{
    memset(t, 0, sizeof *t);
    if (!w || !h || w > max_dim() || h > max_dim()) {
        static unsigned n;
        if (++n <= 5 || n % 1000 == 0) fprintf(stderr, "[VKBE] image %ux%u over the device limit %u: skipped (#%u)\n", w, h, max_dim(), n);
        return 0;
    }
    t->mips = mips;
    VkImageCreateInfo ii; memset(&ii, 0, sizeof ii);
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = g_img_fmt;
    ii.extent.width = w; ii.extent.height = h; ii.extent.depth = 1;
    ii.mipLevels = mips; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    if (vkCreateImage(g.d.dev, &ii, NULL, &t->img) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(g.d.dev, t->img, &mr);
    uint32_t mt;
    if (!nv2a_vk_memtype(g.d.phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &mt))
        return 0;
    VkMemoryAllocateInfo ai; memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size; ai.memoryTypeIndex = mt;
    if (vkAllocateMemory(g.d.dev, &ai, NULL, &t->mem) != VK_SUCCESS) return 0;
    vkBindImageMemory(g.d.dev, t->img, t->mem, 0);
    return 1;
}

static int view_create(BkTex *t, int one_alpha)   /* one_alpha: alpha reads 1 (X8R8G8B8, R5G6B5) */
{
    VkImageViewCreateInfo vi; memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = t->img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = g_img_fmt;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = t->mips; vi.subresourceRange.layerCount = 1;
    if (one_alpha) vi.components.a = VK_COMPONENT_SWIZZLE_ONE;
    return vkCreateImageView(g.d.dev, &vi, NULL, &t->view) == VK_SUCCESS;
}

/* Levels 1.. each a LINEAR half-size blit of the one above (level 0 in
   TRANSFER_SRC); every level ends SHADER_READ_ONLY. */
static void tex_mips_rec(VkCommandBuffer c, BkTex *t, uint32_t w, uint32_t h)   /* recorded into c */
{
    uint32_t i;
    for (i = 1; i < t->mips; i++) {
        VkImageBlit r; memset(&r, 0, sizeof r);
        r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        r.srcSubresource.mipLevel = i - 1; r.dstSubresource.mipLevel = i;
        r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1;
        r.srcOffsets[1].x = (int32_t)(w >> (i - 1) ? w >> (i - 1) : 1);
        r.srcOffsets[1].y = (int32_t)(h >> (i - 1) ? h >> (i - 1) : 1); r.srcOffsets[1].z = 1;
        r.dstOffsets[1].x = (int32_t)(w >> i ? w >> i : 1);
        r.dstOffsets[1].y = (int32_t)(h >> i ? h >> i : 1); r.dstOffsets[1].z = 1;
        mip_barrier(c, t->img, i, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdBlitImage(c, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &r, VK_FILTER_LINEAR);
        mip_barrier(c, t->img, i, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    }
    mip_barrier(c, t->img, 0, t->mips, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
}

static int tex_mips(BkTex *t, uint32_t w, uint32_t h)
{
    VkCommandBuffer c = oneshot_begin();
    tex_mips_rec(c, t, w, h);
    oneshot_go(c);
    return 1;
}

/* Every level from argb in one copy: level i a 2x2 box average of level i-1, made
   on the CPU. The GPU blit chain (tex_mips) left the lower levels black on PS5 (distant
   terrain black in the sh_scouting intro, lead R7 vs R8); NV2A_VK_GPU_MIPS=1 goes back to it. */
static int upload_mips(BkTex *t, uint32_t w, uint32_t h, const uint32_t *argb)
{
    VkBufferImageCopy r[16]; VkBuffer sb; VkDeviceMemory sm; void *p; uint8_t *ch, *dst;
    size_t total = 0, off = 0; uint32_t i, x, y, k, n = t->mips < 16 ? t->mips : 16;
    for (i = 0; i < n; i++) total += (size_t)(w >> i ? w >> i : 1) * (h >> i ? h >> i : 1) * 4;
    if (!(ch = (uint8_t *)malloc(total))) return 0;
    memcpy(ch, argb, (size_t)w * h * 4);
    memset(r, 0, sizeof r);
    for (i = 0; i < n; i++) {
        uint32_t lw = w >> i ? w >> i : 1, lh = h >> i ? h >> i : 1;
        r[i].bufferOffset = off;
        r[i].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        r[i].imageSubresource.mipLevel = i; r[i].imageSubresource.layerCount = 1;
        r[i].imageExtent.width = lw; r[i].imageExtent.height = lh; r[i].imageExtent.depth = 1;
        if (i) {
            uint32_t pw = w >> (i - 1) ? w >> (i - 1) : 1, ph = h >> (i - 1) ? h >> (i - 1) : 1;
            const uint8_t *src = ch + r[i - 1].bufferOffset;
            dst = ch + off;
            for (y = 0; y < lh; y++) {
                uint32_t y0 = 2 * y < ph ? 2 * y : ph - 1, y1 = 2 * y + 1 < ph ? 2 * y + 1 : ph - 1;
                for (x = 0; x < lw; x++) {
                    uint32_t x0 = 2 * x < pw ? 2 * x : pw - 1, x1 = 2 * x + 1 < pw ? 2 * x + 1 : pw - 1;
                    for (k = 0; k < 4; k++)
                        dst[((size_t)y * lw + x) * 4 + k] = (uint8_t)((src[((size_t)y0 * pw + x0) * 4 + k]
                            + src[((size_t)y0 * pw + x1) * 4 + k] + src[((size_t)y1 * pw + x0) * 4 + k]
                            + src[((size_t)y1 * pw + x1) * 4 + k] + 2) >> 2);
                }
            }
        }
        off += (size_t)lw * lh * 4;
    }
    if (nv2a_vk_buffer_create(&g.d, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1, &sb, &sm) != VK_SUCCESS) { free(ch); return 0; }
    vkMapMemory(g.d.dev, sm, 0, total, 0, &p);
    memcpy(p, ch, total);
    vkUnmapMemory(g.d.dev, sm);
    free(ch);
    VkCommandBuffer c = oneshot_begin();
    mip_barrier(c, t->img, 0, t->mips, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkCmdCopyBufferToImage(c, sb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, r);
    mip_barrier(c, t->img, 0, t->mips, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    oneshot_go(c);
    if (defer_on()) { wd_room(wd.nbuf == WD_N); wd.bseq[wd.nbuf] = fq.sseq; wd.buf[wd.nbuf] = sb; wd.mem[wd.nbuf++] = sm; return 1; }
    vkDestroyBuffer(g.d.dev, sb, NULL);
    vkFreeMemory(g.d.dev, sm, NULL);
    return 1;
}

/* Level 0 from argb, then the mips. */
/* NV2A_VK_ZBIAS (default 1): NV2A polygon offset (0x338 / 0x384 / 0x388) as Vulkan depth bias. Without it the
   game's ZBias layers (decals 4, dynamic-light redraws 4, shadow receivers 1, damage mask 16; RE re-flicker.md)
   z-fought their walls: impact craters and wall lighting flickered frame to frame. 0: off (no bias, as before). */
static int zbias_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NV2A_VK_ZBIAS"); on = !(e && e[0] == '0'); }
    return on;
}
static int tex_upload(BkTex *t, uint32_t w, uint32_t h, const uint32_t *argb)
{
    static int gpu = -1;
    if (gpu < 0) { const char *e = getenv("NV2A_VK_GPU_MIPS"); gpu = e && atoi(e); }
    if (t->mips > 1 && !gpu && t->mips <= 16) return upload_mips(t, w, h, argb);
    if (t->mips <= 1)
        return upload(t->img, w, h, argb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    return upload(t->img, w, h, argb, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT) && tex_mips(t, w, h);
}

/* NV2A_VK_BC (default 1): DXT1/3/5 (0x0C/0x0E/0x0F) uploaded as BC1/2/3 blocks, no CPU decode. PS5 r41: the CPU
   DXT decode was 118 ms of the 127 ms hangar-exit hitch (22 textures). Mips are the guest's own levels (they follow
   level 0 in memory), cut by NV2A_VK_MIP_MIN; a texture with one level under trilinear keeps the decode path, so it
   still gets GPU mips. */
static int bc_mip_min(void)
{
    static int m = -1;
    if (m < 0) { const char *e = getenv("NV2A_VK_MIP_MIN"); m = e && *e ? atoi(e) : 0; }
    return m;
}
/* NV2A_VK_BC_FLOOR=<bytes> (default 0 = off, test switch, spider RE jobs/lead/re-spider-glitch.md): also stop a BC
   chain (guest DXT and .bcx pack) before a level smaller than this many bytes. NV2A_VK_MIP_MIN=64 was proven on
   RGBA8 only (R35: a 64x64 level is 16384 bytes); BC levels of the same pixel size are 4-8x smaller. 16384 tests
   the same byte floor for BC1-3/BC7 on PS5. */
static uint32_t bc_floor(void)
{
    static int f = -1;
    if (f < 0) { const char *e = getenv("NV2A_VK_BC_FLOOR"); f = e && *e ? atoi(e) : 0; }
    return (uint32_t)f;
}
static VkFormat bc_vkfmt(uint32_t c)
{
    return c == 0x0C ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK : c == 0x0E ? VK_FORMAT_BC2_UNORM_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
}
static int bc_use(const Nv2aTexture *t, int any)   /* any: also one level under trilinear (no GPU mips) */
{
    static int on = -1;
    if (t->color != 0x0C && t->color != 0x0E && t->color != 0x0F) return 0;
    if (on < 0) {
        const char *e = getenv("NV2A_VK_BC");
        uint32_t k;
        on = !(e && e[0] == '0');
        for (k = 0; on && k < 3; k++) {
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(g.d.phys, bc_vkfmt(k == 0 ? 0x0C : k == 1 ? 0x0E : 0x0F), &fp);
            if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) on = 0;
        }
        fprintf(stderr, "[VK] DXT textures: %s\n", on ? "uploaded as BC1-3 (no CPU decode)" : "CPU decode");
    }
    if (!on || t->width < 4 || t->height < 4 || (t->width & 3) || (t->height & 3)) return 0;
    if (!any && g.filt == 2 && t->levels < 2 && t->width > 64 && t->height > 64) return 0;
    return 1;
}
/* Level count and total bytes bc_create will upload for t. */
static uint32_t bc_levels(const Nv2aTexture *t, uint64_t *total)
{
    uint32_t bs = t->color == 0x0C ? 8 : 16, n = 0, i, lv = t->levels ? t->levels : 1, mm = (uint32_t)bc_mip_min();
    uint64_t sum = 0;
    for (i = 0; i < lv && i < 16; i++) {
        uint32_t w = t->width >> i, h = t->height >> i;
        if (i && (g.filt != 2 || w < 4 || h < 4 || (mm && (w < h ? w : h) < mm)
                  || ((w + 3) / 4) * ((h + 3) / 4) * bs < bc_floor())) break;
        sum += (uint64_t)((w + 3) / 4) * ((h + 3) / 4) * bs;
        n++;
    }
    if (total) *total = sum;
    return n;
}
/* n levels of 4x4 blocks (bs bytes each) of format f, w0 x h0 at level 0, from src (level 0 first). */
static int bc_up(BkTex *bt, VkFormat f, uint32_t w0, uint32_t h0, uint32_t n, uint32_t bs, const uint8_t *src)
{
    uint64_t total = 0;
    uint32_t i;
    VkBuffer sb; VkDeviceMemory sm; void *p;
    VkBufferImageCopy r[16];
    VkDeviceSize off = 0;
    int ok;
    for (i = 0; i < n; i++) total += (uint64_t)(((w0 >> i) + 3) / 4) * (((h0 >> i) + 3) / 4) * bs;
    g_img_fmt = f;
    ok = img_create(w0, h0, n, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, bt);
    if (ok) ok = view_create(bt, 0);
    g_img_fmt = VK_FORMAT_B8G8R8A8_UNORM;
    if (!ok) return 0;
    if (nv2a_vk_buffer_create(&g.d, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1, &sb, &sm) != VK_SUCCESS) return 0;
    vkMapMemory(g.d.dev, sm, 0, total, 0, &p);
    memcpy(p, src, (size_t)total);
    vkUnmapMemory(g.d.dev, sm);
    memset(r, 0, sizeof r);
    for (i = 0; i < n; i++) {
        uint32_t w = w0 >> i, h = h0 >> i;
        r[i].bufferOffset = off;
        r[i].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        r[i].imageSubresource.mipLevel = i; r[i].imageSubresource.layerCount = 1;
        r[i].imageExtent.width = w; r[i].imageExtent.height = h; r[i].imageExtent.depth = 1;
        off += (VkDeviceSize)((w + 3) / 4) * ((h + 3) / 4) * bs;
    }
    VkCommandBuffer c = oneshot_begin();
    mip_barrier(c, bt->img, 0, n, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkCmdCopyBufferToImage(c, sb, bt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, r);
    mip_barrier(c, bt->img, 0, n, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    oneshot_go(c);
    if (defer_on()) { wd_room(wd.nbuf == WD_N); wd.bseq[wd.nbuf] = fq.sseq; wd.buf[wd.nbuf] = sb; wd.mem[wd.nbuf++] = sm; return 1; }
    vkDestroyBuffer(g.d.dev, sb, NULL);
    vkFreeMemory(g.d.dev, sm, NULL);
    return 1;
}
static int bc_create(BkTex *bt, const Nv2aTexture *t, const uint8_t *src)
{
    return bc_up(bt, bc_vkfmt(t->color), t->width, t->height, bc_levels(t, NULL), t->color == 0x0C ? 8 : 16, src);
}

/* A sampled B8G8R8A8 texture (same bytes as the guest's ARGB) from argb, with
   a full mip chain in the trilinear mode. */
static int tex_create(uint32_t w, uint32_t h, const uint32_t *argb, BkTex *t, int one_alpha)
{
    uint32_t mips = 1;
    /* NV2A_VK_MIP_MIN=<px> (default 0 = full chain): stop the chain before a level whose smaller side
       is under px. PS5 test: levels >0 sampled black (12-07); the suspect is the packed mip tail of
       small levels, which a floor of 64-128 px never creates. */
    static int mipmin = -1;
    if (mipmin < 0) { const char *e = getenv("NV2A_VK_MIP_MIN"); mipmin = e && *e ? atoi(e) : 0; }
    /* !argb = a render target sampled as a texture (rtt_copy fills it). PS5 r46: its mips made rtt_copy a
       one-shot submit plus a GPU mip build every flip (m.copy 1.2-3.5 ms/flip on the record thread), undoing
       the inline copy (r31). Level 0 only; NV2A_VK_RTT_MIPS=1: full chain as before. */
    static int rttm = -1;
    if (rttm < 0) { const char *e = getenv("NV2A_VK_RTT_MIPS"); rttm = e && e[0] == '1'; }
    while (g.filt == 2 && (argb || rttm) && ((w | h) >> mips)
           && (!mipmin || ((w < h ? w : h) >> mips) >= (uint32_t)mipmin)) mips++;
    if (!img_create(w, h, mips, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                                | (mips > 1 ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0), t)) return 0;
    return (!argb || tex_upload(t, w, h, argb)) && view_create(t, one_alpha);   /* !argb: rtt_copy fills it */
}

/* Render target as texture: level 0 of t (w x h) = the colour target src (TRANSFER_SRC,
   its frame already submitted and waited), then the mips. */
static void pf_pass(void);
/* rtt_copy into the frame's own command buffer: the pass ends (target -> TRANSFER_SRC, its final
   layout), the copy records, the pass resumes (g.rp loads). PS5 r31: the separate one-shot submit
   of D3D's 2x AA Present downsample (the 1280x480 back buffer sampled every frame, RE 13.2) cost the
   record thread 4.4-6.5 ms a flip. NV2A_VK_RTT_INLINE=0: one-shot as before. */
static int rtt_inline_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NV2A_VK_RTT_INLINE"); on = !(e && e[0] == '0'); }
    return on;
}
static int rtt_copy(BkTex *t, VkImage src, uint32_t w, uint32_t h)
{
    VkImageCopy r; memset(&r, 0, sizeof r);
    int mips = t->mips > 1;
    int inl = g.rec && !mips && rtt_inline_on();
    VkCommandBuffer c;
    if (inl) { pf_pass(); vkCmdEndRenderPass(g.cmd); c = g.cmd; }
    else c = oneshot_begin();
    r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1;
    r.extent.width = w; r.extent.height = h; r.extent.depth = 1;
    mip_barrier(c, t->img, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkCmdCopyImage(c, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    mip_barrier(c, t->img, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                mips ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, mips ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT,
                mips ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    if (inl) {
        VkRenderPassBeginInfo rb; memset(&rb, 0, sizeof rb);
        rb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rb.renderPass = g.rp; rb.framebuffer = g.fb;
        rb.renderArea.extent.width = g.d.width; rb.renderArea.extent.height = g.d.height;
        vkCmdBeginRenderPass(g.cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
        VkViewport vp = { 0, 0, (float)g.d.width, (float)g.d.height, 0, 1 };
        VkRect2D sc = { { 0, 0 }, { g.d.width, g.d.height } };
        vkCmdSetViewport(g.cmd, 0, 1, &vp);
        vkCmdSetScissor(g.cmd, 0, 1, &sc);
        g.scissored = 0;
        g.bound = VK_NULL_HANDLE;
        return 1;
    }
    oneshot_go(c);
    return !mips || tex_mips(t, w, h);
}

static void tex_destroy(BkTex *t)
{
    if (t->view) vkDestroyImageView(g.d.dev, t->view, NULL);
    if (t->img)  vkDestroyImage(g.d.dev, t->img, NULL);
    if (t->mem)  vkFreeMemory(g.d.dev, t->mem, NULL);
    memset(t, 0, sizeof *t);
}

static VkDescriptorSet tex_set(VkDescriptorPool pool, const BkTex *t, VkSampler sm)
{
    VkDescriptorSetAllocateInfo ai; memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &g.dsl;
    VkDescriptorSet s = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(g.d.dev, &ai, &s) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkDescriptorImageInfo ii = { sm, t->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w; memset(&w, 0, sizeof w);
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = s; w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w.pImageInfo = &ii;
    vkUpdateDescriptorSets(g.d.dev, 1, &w, 0, NULL);
    return s;
}

/* ---- bring-up ------------------------------------------------------------ */

/* GL enums (nv2a_backend.h) -> Vulkan, defaulting as the executor does. */
static VkBlendFactor vk_factor(uint32_t f)
{
    switch (f) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
#ifdef NV2A_VK_NEG_BLEND
    case 0x0302: return VK_BLEND_FACTOR_ONE;           /* test-only: wrong factor */
#else
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
#endif
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default:     return f ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ZERO;
    }
}

static VkBlendOp vk_blend_op(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0xF005: return VK_BLEND_OP_REVERSE_SUBTRACT;  /* REVSUB_SIGNED, as xemu */
    case 0xF006: return VK_BLEND_OP_ADD;               /* ADD_SIGNED, as xemu */
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default:     return VK_BLEND_OP_ADD;
    }
}

/* GL_NEVER 0x200 .. GL_ALWAYS 0x207 are VkCompareOp 0..7 in the same order;
   xemu stores them as param & 0xF, so bare 0..7 decode the same. */
static VkCompareOp vk_compare(uint32_t f)
{
    return ((f & ~0xFu) == 0x200 || f <= 7) && (f & 0xF) <= 7 ? (VkCompareOp)(f & 0xF)
                                                              : VK_COMPARE_OP_ALWAYS;
}

static VkStencilOp vk_stencil_op(uint32_t op)
{
    switch (op) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;
    }
}

static PipeKey pipe_key(const Nv2aRenderState *rs, int rc)
{
    PipeKey k;
    memset(&k, 0, sizeof k);
    k.rc = (uint32_t)rc & 3u;           /* 0 fixed, 1 combiners, 2 combiners + per-pixel lighting */
    k.vsh = (uint32_t)rc >> 2;          /* + 4: a GPU vertex-program batch */
    if (!rs) { k.cmask = 0xF; return k; }
    /* put_pixel() skips blending for ONE/ZERO; so does a disabled key */
    if (rs->blend_enable && !(rs->blend_src == 1 && rs->blend_dst == 0)) {
        k.blend = 1; k.src = rs->blend_src; k.dst = rs->blend_dst; k.eq = rs->blend_eq;
    }
#ifdef NV2A_VK_NEG_MASK
    k.cmask = 0xF;                                      /* test-only: mask ignored */
#else
    k.cmask = ((rs->color_mask & 0x00010000u) ? 1u : 0u) | ((rs->color_mask & 0x00000100u) ? 2u : 0u)
            | ((rs->color_mask & 0x00000001u) ? 4u : 0u) | ((rs->color_mask & 0x01000000u) ? 8u : 0u);
#endif
    if (rs->cull_enable) {
        k.cull = rs->cull_face == 0x404 ? VK_CULL_MODE_FRONT_BIT
               : rs->cull_face == 0x408 ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_BACK_BIT;
        k.front = rs->front_face == 0x900 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
#ifdef NV2A_VK_NEG_CULL
        k.front = !k.front;                             /* test-only: winding flipped */
#endif
    }
    if (rs->zeta_va) {      /* xf_rows(): a depth buffer when testing or writing */
        if (rs->depth_test_enable || rs->depth_write) {
            k.ztest = 1;
            k.zfunc = rs->depth_test_enable ? vk_compare(rs->depth_func) : VK_COMPARE_OP_ALWAYS;
#ifdef NV2A_VK_NEG_DEPTH
            if (k.zfunc == VK_COMPARE_OP_LESS) k.zfunc = VK_COMPARE_OP_GREATER;  /* test-only */
#endif
            k.zwrite = rs->depth_write ? 1 : 0;
        }
        if (rs->stencil_enable) {
            k.st = 1; k.sfunc = vk_compare(rs->stencil_func);
#ifdef NV2A_VK_NEG_STENCIL
            k.sfunc = VK_COMPARE_OP_ALWAYS;             /* test-only: stencil ignored */
#endif
            k.sfail = vk_stencil_op(rs->stencil_fail);
            k.szfail = vk_stencil_op(rs->stencil_zfail);
            k.szpass = vk_stencil_op(rs->stencil_zpass);
        } else {   /* game stencil off (Crimson Skies never turns it on): each drawn pixel gets stencil 1
                      (ref in vk_draw_body). The game's Z+stencil clear zeroes it every frame, so the bloom
                      (nv2a_vk_gfx.c gfx_make_pipe) skips pixels no draw touched: it fed back into them
                      every frame, the white far-water line (jobs/lead/water2/RESULT.md) */
            k.st = 1; k.sfunc = VK_COMPARE_OP_ALWAYS; k.szpass = VK_STENCIL_OP_REPLACE;
        }
    }
    return k;
}

static VkShaderModule gfx_vs_lit, gfx_fs_lit;    /* nv2a_vk_gfx.c: the per-pixel lighting variant (rc == 2) */
static VkPipelineLayout gfx_pl_lit;

/* GPU vertex programs (Nv2aBatch.vsh, nv2a_bk_vsh.vert): set 1 is one storage
   buffer, a per-recording arena of batch blocks (vsh_block); push constant 112 is
   the batch's block, in uvec4s. Up on the first vsh_ok() that finds the device
   features (clip distances, depth clamp); state -1: not available, CPU path. */
#define VSH_CAP (32u << 20)
#define VSH_SL (VSH_CAP / NSL)                  /* one arena slice; a block fits one */
static struct {
    int state;
    VkDescriptorSetLayout dsl; VkPipelineLayout pl, pl_rc, pl_lit;   /* pl_lit: set 1 the light UBO, set 2 ours */
    VkShaderModule vs, vs_rc, vs_lit;
    VkBuffer buf; VkDeviceMemory mem; uint8_t *map; uint32_t used;
    VkDescriptorPool pool; VkDescriptorSet set;
} gv;

static VkPipelineCache pcache(void);
/* spec: NULL the generic pipeline, else nv2a_vk_rcspec.c's 37 combiner words (rc 1 only) */
static VkPipeline make_pipeline(const PipeKey *k, const uint32_t *spec)
{
    VkPipelineShaderStageCreateInfo st[2]; memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;   st[0].module = k->rc == 2 ? gfx_vs_lit : k->rc ? g.vs_rc : g.vs; st[0].pName = "main";
    if (k->vsh) st[0].module = k->rc == 2 ? gv.vs_lit : k->rc ? gv.vs_rc : gv.vs;
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = k->rc == 2 ? gfx_fs_lit : k->rc ? g.fs_rc : g.fs; st[1].pName = "main";
    VkSpecializationMapEntry sme[38];
    uint32_t sd[38];
    VkSpecializationInfo si;
    if (spec && k->rc == 1) {           /* nv2a_bk_rc.frag: id 0 RC_SPEC, ids 1-37 the words */
        uint32_t i;
        for (i = 0; i < 38; i++) { sme[i].constantID = i; sme[i].offset = 4 * i; sme[i].size = 4; }
        sd[0] = VK_TRUE; memcpy(sd + 1, spec, 37 * 4);
        si.mapEntryCount = 38; si.pMapEntries = sme; si.dataSize = sizeof sd; si.pData = sd;
        st[1].pSpecializationInfo = &si;
    }

    VkVertexInputBindingDescription vb[2] = { { 0, VTX_STRIDE, VK_VERTEX_INPUT_RATE_VERTEX },
                                              { 1, XTR_STRIDE, VK_VERTEX_INPUT_RATE_VERTEX } };
    VkVertexInputAttributeDescription va[15] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 },               /* x y z rhw */
#ifdef NV2A_VK_NEGATIVE_CONTROL
        { 1, 0, VK_FORMAT_R8G8B8A8_UNORM, 16 },  /* test-only: deliberately wrong channel order */
#else
        { 1, 0, VK_FORMAT_B8G8R8A8_UNORM, 16 },  /* 0xAARRGGBB little-endian = B G R A bytes */
#endif
        { 2, 0, VK_FORMAT_R32G32_SFLOAT, 20 },                    /* u v (texels) */
        { 3, 1, VK_FORMAT_B8G8R8A8_UNORM, 0 },                    /* specular, as diffuse */
        { 4, 1, VK_FORMAT_R32_SFLOAT, 4 },                        /* fog */
        { 5, 1, VK_FORMAT_R32G32_SFLOAT, 8 },                     /* uv[0..2]: stages 1-3 */
        { 6, 1, VK_FORMAT_R32G32_SFLOAT, 16 },
        { 7, 1, VK_FORMAT_R32G32_SFLOAT, 24 },
        { 8, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 32 },              /* q[0..3] */
        { 9, 1, VK_FORMAT_R32G32B32_SFLOAT, 48 },                 /* str[0..2]: stages 1-3 s,t,r */
        { 10, 1, VK_FORMAT_R32G32B32_SFLOAT, 60 },
        { 11, 1, VK_FORMAT_R32G32B32_SFLOAT, 72 },
        { 12, 1, VK_FORMAT_R32G32B32_SFLOAT, 84 },                /* nrm: world normal (nv2a_vk_gfx.c) */
        { 13, 1, VK_FORMAT_R32G32B32_SFLOAT, 96 },                /* wpos: world position */
        { 14, 1, VK_FORMAT_R32_SFLOAT, 108 },                     /* r0: stage 0's raw r */
    };
    VkPipelineVertexInputStateCreateInfo vi; memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = k->rc ? 2 : 1; vi.pVertexBindingDescriptions = vb;
    vi.vertexAttributeDescriptionCount = k->rc ? 15 : 3; vi.pVertexAttributeDescriptions = va;
    if (k->vsh) vi.vertexBindingDescriptionCount = vi.vertexAttributeDescriptionCount = 0;   /* reads set 1 */
    VkPipelineInputAssemblyStateCreateInfo ia; memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps; memset(&vps, 0, sizeof vps);
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1; vps.scissorCount = 1;                 /* dynamic */
    VkPipelineRasterizationStateCreateInfo rs; memset(&rs, 0, sizeof rs);
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1;
    rs.cullMode = k->cull; rs.frontFace = (VkFrontFace)k->front;
    rs.depthClampEnable = k->vsh;       /* the CPU path never clips far; near/w: clip distances */
    rs.depthBiasEnable = zbias_on();    /* NV2A polygon offset: set per draw (vk_draw_body) */
    VkPipelineMultisampleStateCreateInfo ms; memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo dss; memset(&dss, 0, sizeof dss);
    dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    dss.depthTestEnable = k->ztest; dss.depthWriteEnable = k->zwrite;
    dss.depthCompareOp = (VkCompareOp)k->zfunc;
    dss.stencilTestEnable = k->st;
    dss.front.failOp = (VkStencilOp)k->sfail; dss.front.depthFailOp = (VkStencilOp)k->szfail;
    dss.front.passOp = (VkStencilOp)k->szpass; dss.front.compareOp = (VkCompareOp)k->sfunc;
    dss.back = dss.front;                                        /* masks/ref: dynamic */
    VkPipelineColorBlendAttachmentState ba; memset(&ba, 0, sizeof ba);
    ba.colorWriteMask = k->cmask;
    ba.blendEnable = k->blend;
    ba.srcColorBlendFactor = ba.srcAlphaBlendFactor = vk_factor(k->src);
    ba.dstColorBlendFactor = ba.dstAlphaBlendFactor = vk_factor(k->dst);
    ba.colorBlendOp = ba.alphaBlendOp = vk_blend_op(k->eq);
    VkPipelineColorBlendStateCreateInfo cb; memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyn[7] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                              VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                              VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                              VK_DYNAMIC_STATE_DEPTH_BIAS };
    VkPipelineDynamicStateCreateInfo ds; memset(&ds, 0, sizeof ds);
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = zbias_on() ? 7 : 6; ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gp; memset(&gp, 0, sizeof gp);
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vps; gp.pRasterizationState = &rs; gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &dss;
    gp.pColorBlendState = &cb; gp.pDynamicState = &ds; gp.layout = k->rc == 2 ? gfx_pl_lit : k->rc ? g.pl_rc : g.pl;
    if (k->vsh) gp.layout = k->rc == 2 ? gv.pl_lit : k->rc ? gv.pl_rc : gv.pl;
    gp.renderPass = g.rp;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g.d.dev, pcache(), 1, &gp, NULL, &p) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return p;
}

/* Colour (the device module's target) + depth/stencil, both loaded and kept:
   the CPU path's surfaces and depth buffers persist, so the GPU's must too. */
static int make_render_pass(void)
{
    VkAttachmentDescription at[2]; memset(at, 0, sizeof at);
    at[0].format = VK_FORMAT_B8G8R8A8_UNORM; at[0].samples = VK_SAMPLE_COUNT_1_BIT;
    at[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; at[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    at[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[0].initialLayout = at[0].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    at[1].format = g.ds_fmt; at[1].samples = VK_SAMPLE_COUNT_1_BIT;
    at[1].loadOp = at[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    at[1].storeOp = at[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    at[1].initialLayout = at[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference cr = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference dr = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp; memset(&sp, 0, sizeof sp);
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr; sp.pDepthStencilAttachment = &dr;
    VkSubpassDependency dep[2]; memset(dep, 0, sizeof dep);   /* as the device module's pass */
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL; dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dep[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                        | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                         | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                         | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[1].srcSubpass = 0; dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo rp; memset(&rp, 0, sizeof rp);
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp.attachmentCount = 2; rp.pAttachments = at;
    rp.subpassCount = 1; rp.pSubpasses = &sp;
    rp.dependencyCount = 2; rp.pDependencies = dep;
    return vkCreateRenderPass(g.d.dev, &rp, NULL, &g.rp) == VK_SUCCESS;
}

/* D24S8 if the device renders it, else D32+S8 (RADV has no D24S8). */
static VkFormat pick_ds_format(void)
{
    const VkFormat c[2] = { VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT };
    int i;
    for (i = 0; i < 2; i++) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g.d.phys, c[i], &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) return c[i];
    }
    return VK_FORMAT_UNDEFINED;
}

/* The depth/stencil image, at least DEPTH_W x DEPTH_H like the executor's, so
   it outlives colour-target resizes; left in DEPTH_STENCIL_ATTACHMENT_OPTIMAL.
   Its contents are set (far) the first time a zeta surface binds. */
static int ensure_depth(uint32_t w, uint32_t h)
{
    if (g.ds_img && g.ds_w >= w && g.ds_h >= h) return 1;
    if (g.ds_img) {
        vkDeviceWaitIdle(g.d.dev);
        vkDestroyImageView(g.d.dev, g.ds_view, NULL);
        vkDestroyImageView(g.d.dev, g.ds_dview, NULL);
        vkDestroyImage(g.d.dev, g.ds_img, NULL);
        vkFreeMemory(g.d.dev, g.ds_mem, NULL);
        g.ds_img = VK_NULL_HANDLE;
    }
    g.ds_w = w > DEPTH_W ? w : DEPTH_W; g.ds_h = h > DEPTH_H ? h : DEPTH_H;
    g.zclear = 1;                               /* new contents: far at the next begin_frame */
    VkImageCreateInfo ii; memset(&ii, 0, sizeof ii);
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = g.ds_fmt;
    ii.extent.width = g.ds_w; ii.extent.height = g.ds_h; ii.extent.depth = 1;
    ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL; ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (vkCreateImage(g.d.dev, &ii, NULL, &g.ds_img) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(g.d.dev, g.ds_img, &mr);
    uint32_t mt;
    if (!nv2a_vk_memtype(g.d.phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &mt))
        return 0;
    VkMemoryAllocateInfo ai; memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size; ai.memoryTypeIndex = mt;
    if (vkAllocateMemory(g.d.dev, &ai, NULL, &g.ds_mem) != VK_SUCCESS) return 0;
    vkBindImageMemory(g.d.dev, g.ds_img, g.ds_mem, 0);
    VkImageViewCreateInfo vi; memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = g.ds_img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = g.ds_fmt;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    vi.subresourceRange.levelCount = 1; vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(g.d.dev, &vi, NULL, &g.ds_view) != VK_SUCCESS) return 0;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (vkCreateImageView(g.d.dev, &vi, NULL, &g.ds_dview) != VK_SUCCESS) return 0;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    g.zs[g.zcur].img = g.ds_img; g.zs[g.zcur].mem = g.ds_mem; g.zs[g.zcur].view = g.ds_view;
    g.zs[g.zcur].dview = g.ds_dview; g.zs[g.zcur].w = g.ds_w; g.zs[g.zcur].h = g.ds_h; g.zs[g.zcur].ro = 0;
    VkCommandBuffer c = oneshot_begin();
    VkImageMemoryBarrier b; memset(&b, 0, sizeof b);
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    b.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = g.ds_img; b.subresourceRange = vi.subresourceRange;
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                         0, 0, NULL, 0, NULL, 1, &b);
    oneshot_end(c);
    return 1;
}

static int make_framebuffer(void)
{
    VkImageView v[2] = { g.d.color_view, g.ds_view };
    VkFramebufferCreateInfo fi; memset(&fi, 0, sizeof fi);
    fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fi.renderPass = g.rp; fi.attachmentCount = 2; fi.pAttachments = v;
    fi.width = g.d.width; fi.height = g.d.height; fi.layers = 1;
    if (g.fb && wd.inflight) { wd_room(wd.nfb == WD_FB); if (wd.inflight) { wd.fsub[wd.nfb] = fq.nsub; wd.fb[wd.nfb++] = g.fb; } else vkDestroyFramebuffer(g.d.dev, g.fb, NULL); }
    else if (g.fb) vkDestroyFramebuffer(g.d.dev, g.fb, NULL);
    g.fb = VK_NULL_HANDLE;
    return vkCreateFramebuffer(g.d.dev, &fi, NULL, &g.fb) == VK_SUCCESS;
}

static int ensure_up(void)
{
    if (g.up) return 1;
    if (g.failed) return 0;
    if (!g.use_dev && nv2a_vk_device_create(&g.d) != VK_SUCCESS) goto fail;

    VkDescriptorSetLayoutBinding lb; memset(&lb, 0, sizeof lb);
    lb.binding = 0; lb.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    lb.descriptorCount = 1; lb.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo lci; memset(&lci, 0, sizeof lci);
    lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    lci.bindingCount = 1; lci.pBindings = &lb;
    if (vkCreateDescriptorSetLayout(g.d.dev, &lci, NULL, &g.dsl) != VK_SUCCESS) goto fail;

    VkPushConstantRange pcr; memset(&pcr, 0, sizeof pcr);
    pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.size = sizeof(BkPush);
    VkPipelineLayoutCreateInfo plci; memset(&plci, 0, sizeof plci);
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1; plci.pSetLayouts = &g.dsl;
    plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(g.d.dev, &plci, NULL, &g.pl) != VK_SUCCESS) goto fail;
    {   /* the combiner variant: stage textures 0-3, then the RC UBO */
        VkDescriptorSetLayoutBinding rb[5]; int i;
        memset(rb, 0, sizeof rb);
        for (i = 0; i < 5; i++) {
            rb[i].binding = (uint32_t)i; rb[i].descriptorCount = 1;
            rb[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            rb[i].descriptorType = i < 4 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                         : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        }
        lci.bindingCount = 5; lci.pBindings = rb;
        if (vkCreateDescriptorSetLayout(g.d.dev, &lci, NULL, &g.dsl_rc) != VK_SUCCESS) goto fail;
        plci.pSetLayouts = &g.dsl_rc;
        if (vkCreatePipelineLayout(g.d.dev, &plci, NULL, &g.pl_rc) != VK_SUCCESS) goto fail;
    }

    VkSamplerCreateInfo sci; memset(&sci, 0, sizeof sci);   /* texelFetch ignores it */
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(g.d.dev, &sci, NULL, &g.samp) != VK_SUCCESS) goto fail;
    {   /* texture filtering (header comment); a sampler per NV2A address mode pair */
        const char *f = getenv("NV2A_TEX_FILTER"), *a = getenv("NV2A_TEX_ANISO");
        const VkSamplerAddressMode am[3] = { VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
                                             VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
        int u, v, mg, mn, mp;
        g.filt = !f ? 2 : !strcmp(f, "nearest") ? 0 : !strcmp(f, "bilinear") ? 1 : 2;
        g.aniso = a ? (uint32_t)strtoul(a, NULL, 10) : 1;
        g.aniso = g.filt == 0 ? 1 : g.aniso < 1 ? 1 : g.aniso > 16 ? 16 : g.aniso;
        g.dump_dir = getenv("NV2A_TEX_DUMP"); g.pack_dir = getenv("NV2A_TEX_PACK");
        for (mg = 0; mg < 2; mg++) for (mn = 0; mn < 2; mn++) for (mp = 0; mp < 3; mp++)
        for (u = 0; u < 3; u++)
            for (v = 0; v < 3; v++) {
                sci.magFilter = mg ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                sci.minFilter = mn ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                sci.mipmapMode = mp == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
                sci.maxLod = mp ? VK_LOD_CLAMP_NONE : 0.25f;   /* 0.25: Vulkan's non-mipmapped idiom, min/mag still chosen */
#ifdef NV2A_VK_NEG_WRAP
                sci.addressModeU = sci.addressModeV = am[2];          /* test-only: wrap mode ignored */
#else
                sci.addressModeU = am[u]; sci.addressModeV = am[v];
#endif
                if (vkCreateSampler(g.d.dev, &sci, NULL, &g.fsamp[mg][mn][mp][u][v]) != VK_SUCCESS) goto fail;
            }
    }

    if (nv2a_vk_buffer_create(&g.d, (VkDeviceSize)VTX_CAP * VTX_STRIDE,
                              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, 1, &g.vbuf, &g.vmem) != VK_SUCCESS)
        goto fail;
    void *vm;
    if (vkMapMemory(g.d.dev, g.vmem, 0, VK_WHOLE_SIZE, 0, &vm) != VK_SUCCESS) goto fail;
    g.vmap = (uint8_t *)vm;
    if (nv2a_vk_buffer_create(&g.d, (VkDeviceSize)VTX_CAP * XTR_STRIDE,
                              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, 1, &g.xbuf, &g.xmem) != VK_SUCCESS)
        goto fail;
    if (vkMapMemory(g.d.dev, g.xmem, 0, VK_WHOLE_SIZE, 0, &vm) != VK_SUCCESS) goto fail;
    g.xmap = (uint8_t *)vm;
    if (nv2a_vk_buffer_create(&g.d, (VkDeviceSize)RC_CAP * NSL * RC_SLOT,
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 1, &g.ubuf, &g.umem) != VK_SUCCESS)
        goto fail;
    if (vkMapMemory(g.d.dev, g.umem, 0, VK_WHOLE_SIZE, 0, &vm) != VK_SUCCESS) goto fail;
    g.umap = (uint8_t *)vm;

    VkDescriptorPoolSize ps[3] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, TEX_CAP + 4 * RC_CAP },
                                   { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, RC_CAP },
                                   { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 } };
    VkDescriptorPoolCreateInfo dpci; memset(&dpci, 0, sizeof dpci);
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = TEX_CAP + RC_CAP; dpci.poolSizeCount = 2; dpci.pPoolSizes = ps;
    for (int k = 0; k < NSL; k++)               /* one per arena slice */
        if (vkCreateDescriptorPool(g.d.dev, &dpci, NULL, &asl.pool[k]) != VK_SUCCESS) goto fail;
    g.dpool = asl.pool[asl.cur];
    ps[0].descriptorCount = 2 + SLOT_CAP; ps[1] = ps[2]; ps[1].descriptorCount = 1 + SLOT_CAP;
    dpci.maxSets = 2 + SLOT_CAP;                /* the dummy's set + the box pass's + one per slot (wb_record) */
    if (vkCreateDescriptorPool(g.d.dev, &dpci, NULL, &g.dpool_fixed) != VK_SUCCESS) goto fail;
    {   /* the writeback box pass: target (sampled) -> readback buffer */
        VkDescriptorSetLayoutBinding db[2]; memset(db, 0, sizeof db);
        db[0].binding = 0; db[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        db[1].binding = 1; db[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        db[0].descriptorCount = db[1].descriptorCount = 1;
        db[0].stageFlags = db[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        lci.bindingCount = 2; lci.pBindings = db;
        if (vkCreateDescriptorSetLayout(g.d.dev, &lci, NULL, &g.dsl_down) != VK_SUCCESS) goto fail;
        pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT; pcr.size = 16;
        plci.pSetLayouts = &g.dsl_down;
        if (vkCreatePipelineLayout(g.d.dev, &plci, NULL, &g.pl_down) != VK_SUCCESS) goto fail;
        g.cs_down = nv2a_vk_shader(&g.d, nv2a_bk_down_comp_spv, sizeof nv2a_bk_down_comp_spv);
        VkComputePipelineCreateInfo cp; memset(&cp, 0, sizeof cp);
        cp.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cp.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cp.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT; cp.stage.module = g.cs_down; cp.stage.pName = "main";
        cp.layout = g.pl_down;
        if (!g.cs_down || vkCreateComputePipelines(g.d.dev, VK_NULL_HANDLE, 1, &cp, NULL, &g.down) != VK_SUCCESS)
            goto fail;
        VkDescriptorSetAllocateInfo dai; memset(&dai, 0, sizeof dai);
        dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dai.descriptorPool = g.dpool_fixed; dai.descriptorSetCount = 1; dai.pSetLayouts = &g.dsl_down;
        if (vkAllocateDescriptorSets(g.d.dev, &dai, &g.down_set) != VK_SUCCESS) goto fail;
    }
    {   /* texture cache budget, MB: NV2A_TEX_CACHE_MB, else (or "auto") a quarter of the
           largest device-local heap, 768..3072 (the whole HD pack with mips is ~1.8 GB;
           768 evicted pack textures in a mission and re-decoded them: hitch log 2026-12-06) */
        const char *e = getenv("NV2A_TEX_CACHE_MB");
        VkPhysicalDeviceMemoryProperties mp; uint64_t heap = 0; uint32_t i;
        vkGetPhysicalDeviceMemoryProperties(g.d.phys, &mp);
        for (i = 0; i < mp.memoryHeapCount; i++)
            if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT && mp.memoryHeaps[i].size > heap) heap = mp.memoryHeaps[i].size;
        if (e && strtoul(e, NULL, 10)) g.tc_budget = (uint64_t)strtoul(e, NULL, 10) << 20;
        else { uint64_t q = heap / 4 >> 20; g.tc_budget = (q < 768 ? 768 : q > 3072 ? 3072 : q) << 20; }
        fprintf(stderr, "[VK] texture cache %llu MB (device-local heap %llu MB, NV2A_TEX_CACHE_MB %s)\n",
                (unsigned long long)(g.tc_budget >> 20), (unsigned long long)(heap >> 20), e ? e : "unset");
    }

    { const uint32_t white = 0xFFFFFFFFu;            /* bound when untextured */
      if (!tex_create(1, 1, &white, &g.dummy, 0)) goto fail; }
    g.dummy_set = tex_set(g.dpool_fixed, &g.dummy, g.samp);
    if (!g.dummy_set) goto fail;

    g.vs = nv2a_vk_shader(&g.d, nv2a_bk_vert_spv, sizeof nv2a_bk_vert_spv);
    g.fs = nv2a_vk_shader(&g.d, nv2a_bk_frag_spv, sizeof nv2a_bk_frag_spv);
    g.vs_rc = nv2a_vk_shader(&g.d, nv2a_bk_rc_vert_spv, sizeof nv2a_bk_rc_vert_spv);
    g.fs_rc = nv2a_vk_shader(&g.d, nv2a_bk_rc_frag_spv, sizeof nv2a_bk_rc_frag_spv);
    g.ds_fmt = pick_ds_format();
    if (!g.vs || !g.fs || !g.vs_rc || !g.fs_rc || g.ds_fmt == VK_FORMAT_UNDEFINED || !make_render_pass()) goto fail;

    VkCommandBufferAllocateInfo cai; memset(&cai, 0, sizeof cai);
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = g.d.cmd_pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(g.d.dev, &cai, &g.cmd) != VK_SUCCESS) goto fail;

    g.up = 1;
    return 1;
fail:
    g.failed = 1;
    fprintf(stderr, "[VKBE] Vulkan bring-up failed; the back end draws nothing\n");
    return 0;
}

/* ---- guest surface <-> target -------------------------------------------- */

static uint8_t *guest(uint32_t va) { return (uint8_t *)xbox_GetMemoryOffset() + va; }

#define FNV_SEED 1469598103934665603ull

/* FNV-1a, 8 bytes a step: ~0.2 ms for 640x480x4. */
static uint64_t fnv(uint64_t h, const uint8_t *p, size_t n)
{
    uint64_t v;
    size_t i;
    for (i = 0; i + 8 <= n; i += 8) { memcpy(&v, p + i, 8); h = (h ^ v) * 1099511628211ull; }
    for (; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

static uint64_t surf_hash(const Nv2aSurface *s)
{
    uint64_t h = FNV_SEED;
    uint32_t y;
    if (!s->color_va) return 0;                 /* no colour surface: nothing in guest memory */
    for (y = 0; y < s->height; y++)
        h = fnv(h, guest(s->color_va) + (size_t)y * s->pitch, (size_t)s->width * s->bytes_per_pixel);
    return h;
}
#define guest_hash() surf_hash(&g.surf)
extern uint32_t xbox_WtProtect(uint32_t va, uint32_t len) __attribute__((weak));
extern int xbox_WtClean(uint32_t va, uint32_t len, uint32_t s) __attribute__((weak));
/* Slot sl's guest bytes still hash to sl->ghash. The 2.4 MB surface hash cost the record thread
   ms a flip on PS5 (begin_frame at every command buffer, rtt_slot at every sample of a target).
   With NV2A_VK_WT the pages are write-protected before a hash that matched: no write since (any
   thread, ours included) means still the same, no hash. NV2A_VK_SURF_CHECK=0: hash every time. */
static int surf_same(Slot *sl)
{
    static int on = -1;
    uint32_t va = sl->surf.color_va, len = sl->surf.pitch * sl->surf.height;
    if (on < 0) { const char *e = getenv("NV2A_VK_SURF_CHECK"); on = !(e && e[0] == '0') && xbox_WtProtect; }
    if (!va) return surf_hash(&sl->surf) == sl->ghash;
    if (on && sl->wseq && sl->wva == va && sl->wlen == len && xbox_WtClean(va, len, sl->wseq)) return 1;
    sl->wseq = on ? xbox_WtProtect(va, len) : 0;   /* before the hash: a later write shows */
    sl->wva = va; sl->wlen = len;
    if (surf_hash(&sl->surf) == sl->ghash) return 1;
    sl->wseq = 0;                               /* differs: ghash is not these bytes */
    return 0;
}

static int scaled(void) { return g.d.width != g.surf.width || g.d.height != g.surf.height; }

/* Record a whole-image blit src (TRANSFER_SRC) -> dst (any layout, contents
   dropped), leaving dst in TRANSFER_SRC_OPTIMAL. */
static void blit(VkCommandBuffer c, VkImage src, uint32_t sw, uint32_t sh,
                 VkImage dst, uint32_t dw, uint32_t dh)
{
    VkImageBlit r; memset(&r, 0, sizeof r);
    r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1;
    r.srcOffsets[1].x = (int32_t)sw; r.srcOffsets[1].y = (int32_t)sh; r.srcOffsets[1].z = 1;
    r.dstOffsets[1].x = (int32_t)dw; r.dstOffsets[1].y = (int32_t)dh; r.dstOffsets[1].z = 1;
    image_barrier(c, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  0, VK_ACCESS_TRANSFER_WRITE_BIT,   /* after earlier reads (the present's blit) */
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkCmdBlitImage(c, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &r, VK_FILTER_LINEAR);
    image_barrier(c, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
}

/* A swizzled target keeps its pixels in Morton order, where a swizzled texture
   of its size reads them (Crimson Skies' turbo effect: 256x128). Copy between
   that and row order (to_lin: swz -> lin). ponytail: per pixel; w, h powers of
   two (the clip; the format's log2 size is the same in every title seen). */
static void swz_copy(uint8_t *swz, uint8_t *lin, uint32_t w, uint32_t h, uint32_t bpp, int to_lin)
{
    uint32_t mx, my, x, y;
    xbox_swizzle_masks(w, h, &mx, &my);
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            uint8_t *s = swz + (size_t)(swizzle_deposit(x, mx) | swizzle_deposit(y, my)) * bpp;
            uint8_t *l = lin + ((size_t)y * w + x) * bpp;
            if (to_lin) memcpy(l, s, bpp); else memcpy(s, l, bpp);
        }
}

static void load_from_guest(void)
{
    uint32_t w = g.surf.width, h = g.surf.height, x, y, bpp = g.surf.bytes_per_pixel;
    uint32_t *px;
    uint8_t *lin;
    if (!g.surf.color_va) return;               /* no colour surface (depth-only pass) */
    px = (uint32_t *)malloc((size_t)w * h * 4);
    lin = g.surf.swizzled ? (uint8_t *)malloc((size_t)w * h * bpp) : NULL;
    if (!px) { free(lin); return; }
    if (lin) swz_copy(guest(g.surf.color_va), lin, w, h, bpp, 1);
    for (y = 0; y < h; y++) {
        const uint8_t *row = lin ? lin + (size_t)y * w * bpp : guest(g.surf.color_va) + (size_t)y * g.surf.pitch;
        if (g.surf.bytes_per_pixel == 4) {
            memcpy(px + (size_t)y * w, row, (size_t)w * 4);
        } else {                                  /* R5G6B5, as put_pixel reads it */
            for (x = 0; x < w; x++) {
                uint32_t t = ((const uint16_t *)row)[x];
                px[(size_t)y * w + x] = 0xFF000000u | ((t & 0xF800u) << 8)
                                      | ((t & 0x07E0u) << 5) | ((t & 0x001Fu) << 3);
            }
        }
    }
    if (!scaled()) {
        upload(g.d.color_img, w, h, px, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    } else if (upload(g.gimg.img, w, h, px, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT)) {
        VkCommandBuffer c = oneshot_begin();
        blit(c, g.gimg.img, w, h, g.d.color_img, g.d.width, g.d.height);
        oneshot_go(c);
    }
    free(px);
    free(lin);
    g.cur->ghash = guest_hash();
    g.st.loads++; g.st.load_bytes += (uint64_t)w * h * 4;
}

static void write_to_guest(Slot *sl, const void *m)   /* m: the slot's readback (wb_record) */
{
    uint32_t w = sl->surf.width, h = sl->surf.height, x, y, bpp = sl->surf.bytes_per_pixel;
    if (!sl->surf.color_va) { sl->dirty = 0; return; }   /* no colour surface: never written back */
    const uint32_t *src = (const uint32_t *)m;
    uint8_t *lin = sl->surf.swizzled ? (uint8_t *)malloc((size_t)w * h * bpp) : NULL;
    for (y = 0; y < h; y++) {
        uint8_t *row = lin ? lin + (size_t)y * w * bpp : guest(sl->surf.color_va) + (size_t)y * sl->surf.pitch;
        if (sl->surf.bytes_per_pixel == 4) {
            memcpy(row, src + (size_t)y * w, (size_t)w * 4);
        } else {
            for (x = 0; x < w; x++) {
                uint32_t a = src[(size_t)y * w + x];
                ((uint16_t *)row)[x] = (uint16_t)(((a >> 8) & 0xF800) | ((a >> 5) & 0x07E0)
                                                | ((a >> 3) & 0x001F));
            }
        }
    }
    if (lin) { swz_copy(guest(sl->surf.color_va), lin, w, h, bpp, 0); free(lin); }
    sl->ghash = surf_hash(&sl->surf);
    sl->dirty = 0;
    g.epoch++;                                  /* guest memory changed: textures re-hash */
    g.st.writebacks++;
}

static void clear_ds(VkImageAspectFlags aspects, uint32_t zstencil, VkRect2D rect);

static void begin_frame(void)
{
    if (g.rec) return;
#ifdef NV2A_VK_NEG_ROUNDTRIP
    load_from_guest();                          /* test-only: round-trip every frame */
#else
    /* The 2.4 MB surface hash ran at every command-buffer start (4-6 a flip in missions, the record
       thread's top self-time). With NV2A_VK_WT the surface pages are write-protected before the hash:
       no write since (any thread, ours included) means the same bytes, no hash. A hot or untracked
       range returns 0 and hashes as before. NV2A_VK_SURF_CHECK=0: hash every start. */
    if (!surf_same(g.cur)) {                    /* someone else wrote the surface */
        if (g.cur->dirty && defer_on()) wd.cpuw++;   /* over a pending (deferred) target: its GPU pixels lost */
        load_from_guest();
    }
#endif
    g.cur->dirty = 1;
    g.cur->gen++;
    VkCommandBufferBeginInfo bi; memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    vkResetCommandBuffer(g.cmd, 0);
    vkBeginCommandBuffer(g.cmd, &bi);
    pf_open(g.cmd); pd_open(g.cmd);
    VkRenderPassBeginInfo rb; memset(&rb, 0, sizeof rb);
    rb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rb.renderPass = g.rp; rb.framebuffer = g.fb;
    rb.renderArea.extent.width = g.d.width; rb.renderArea.extent.height = g.d.height;
    vkCmdBeginRenderPass(g.cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
#ifdef NV2A_VK_NEG_VIEWPORT
    VkViewport vp = { 0, 0, (float)g.surf.width, (float)g.surf.height, 0, 1 };   /* test-only: unscaled */
#else
    VkViewport vp = { 0, 0, (float)g.d.width, (float)g.d.height, 0, 1 };   /* the whole (scaled) target */
#endif
    VkRect2D sc = { { 0, 0 }, { g.d.width, g.d.height } };
    vkCmdSetViewport(g.cmd, 0, 1, &vp);
    vkCmdSetScissor(g.cmd, 0, 1, &sc);
    g.scissored = 0;
    g.bound = VK_NULL_HANDLE;
    if (g.zclear) {                             /* a depth image new to its zeta surface */
        clear_ds(VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0xFFFFFF00u, sc);
        g.zclear = 0;
    }
    g.rec = 1;
}

/* Record slot sl's readback (the box average when scaled) into its buffer; outside a pass. */
static int wb_record(VkCommandBuffer c, Slot *sl)
{
    int i = (int)(sl - g.slots);
    uint32_t sw = sl->surf.width, sh = sl->surf.height;
    VkDeviceSize need = (VkDeviceSize)sw * sh * 4;
    if (wd.rbs[i] < need) {                     /* every earlier use was waited for */
        if (wd.rb[i]) { vkDestroyBuffer(g.d.dev, wd.rb[i], NULL); vkFreeMemory(g.d.dev, wd.rbm[i], NULL); }
        wd.rb[i] = VK_NULL_HANDLE; wd.rbs[i] = 0;
        if (nv2a_vk_buffer_create(&g.d, need, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                  1, &wd.rb[i], &wd.rbm[i]) != VK_SUCCESS) { wd.rb[i] = VK_NULL_HANDLE; return 0; }
        wd.rbs[i] = need;
    }
    VkBufferMemoryBarrier hb; memset(&hb, 0, sizeof hb);   /* make it visible to the host */
    hb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    hb.srcQueueFamilyIndex = hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    hb.buffer = wd.rb[i]; hb.size = VK_WHOLE_SIZE;
    if (sl->w != sw || sl->h != sh) {           /* box average into rb (nv2a_bk_down.comp) */
        uint32_t pc[4] = { sl->w, sl->h, sw, sh };
        if (!wd.ds[i]) {
            VkDescriptorSetAllocateInfo dai; memset(&dai, 0, sizeof dai);
            dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            dai.descriptorPool = g.dpool_fixed; dai.descriptorSetCount = 1; dai.pSetLayouts = &g.dsl_down;
            if (vkAllocateDescriptorSets(g.d.dev, &dai, &wd.ds[i]) != VK_SUCCESS) { wd.ds[i] = VK_NULL_HANDLE; return 0; }
        }
        VkDescriptorImageInfo ii = { g.samp, sl->col.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkDescriptorBufferInfo bi = { wd.rb[i], 0, VK_WHOLE_SIZE };
        VkWriteDescriptorSet w[2]; memset(w, 0, sizeof w);
        w[0].sType = w[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[0].dstSet = w[1].dstSet = wd.ds[i]; w[0].descriptorCount = w[1].descriptorCount = 1;
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[0].pImageInfo = &ii;
        w[1].dstBinding = 1; w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[1].pBufferInfo = &bi;
        vkUpdateDescriptorSets(g.d.dev, 2, w, 0, NULL);   /* not in use: every readback is waited for */
        image_barrier(c, sl->col.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, g.down);
        vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl_down, 0, 1, &wd.ds[i], 0, NULL);
        vkCmdPushConstants(c, g.pl_down, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
        vkCmdDispatch(c, (sw + 7) / 8, (sh + 7) / 8, 1);
        image_barrier(c, sl->col.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT,
                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        hb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 0, NULL, 1, &hb, 0, NULL);
    } else {
        VkBufferImageCopy r; memset(&r, 0, sizeof r);
        r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; r.imageSubresource.layerCount = 1;
        r.imageExtent.width = sw; r.imageExtent.height = sh; r.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(c, sl->col.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, wd.rb[i], 1, &r);
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 0, NULL, 1, &hb, 0, NULL);
    }
    return 1;
}

/* After wb_record's submit was waited for: its pixels into guest memory. */
extern uint64_t g_vk_wait_ns, g_vk_wait_wb_ns, g_vk_waits[2];   /* perf, defined in nv2a_pb_exec.c */
static uint64_t g_wb_rt_reads, g_wb_syncs;   /* perf diag: texture lookups at a slot address; sync() calls */
static void wb_copy(Slot *sl)
{
    /* perf diag: which surfaces are written back, the copy's CPU time, and how
       many texture lookups hit a slot's address ([WB] every 600 writebacks). */
    static struct { uint32_t va, w, h, n; } wt[8];
    static uint32_t nwb; static uint64_t cp_ns;
    uint64_t xbox_HostNowNs(void);
    uint64_t t1 = xbox_HostNowNs();
    int k, i = (int)(sl - g.slots);
    void *m;
    if (vkMapMemory(g.d.dev, wd.rbm[i], 0, VK_WHOLE_SIZE, 0, &m) != VK_SUCCESS) return;
    {   /* NV2A_VK_WB_LOG=1 (diag, wb-20261207): what each writeback carried, every 64th pixel:
           mean grey and the share of non-black pixels; first 40 then every 300th */
        static int on = -1; static unsigned nl;
        if (on < 0) { const char *e = getenv("NV2A_VK_WB_LOG"); on = e && e[0] == '1'; }
        if (on && (++nl <= 40 || nl % 300 == 0)) {
            const uint32_t *px = (const uint32_t *)m;
            uint64_t sum = 0, nz = 0, n = (uint64_t)sl->surf.width * sl->surf.height, j, cnt = 0;
            for (j = 0; j < n; j += 64, cnt++) {
                uint32_t c = px[j] & 0xFFFFFFu;
                sum += ((c >> 16) + ((c >> 8) & 255) + (c & 255)) / 3; nz += c != 0;
            }
            fprintf(stderr, "[WBLOG] #%u va %#x %ux%u gen %llu fence %llu/%llu %s: mean %llu nonblack %.1f%%\n", nl,
                    sl->surf.color_va, sl->surf.width, sl->surf.height, (unsigned long long)sl->gen,
                    (unsigned long long)fq.sdone, (unsigned long long)fq.sseq, sl->dirty ? "pending" : "clean",
                    (unsigned long long)(cnt ? sum / cnt : 0), cnt ? 100.0 * nz / cnt : 0.0);
        }
    }
    write_to_guest(sl, m);
    vkUnmapMemory(g.d.dev, wd.rbm[i]);
    sl->wbn++;
    cp_ns += xbox_HostNowNs() - t1;
    for (k = 0; k < 8 && wt[k].n && (wt[k].va != sl->surf.color_va || wt[k].w != sl->surf.width); k++) ;
    if (k < 8) { wt[k].va = sl->surf.color_va; wt[k].w = sl->surf.width; wt[k].h = sl->surf.height; wt[k].n++; }
    if (++nwb % 600 == 0) {
        fprintf(stderr, "[WB] 600 writebacks: copy %.2f ms each, %llu texture lookups at a slot address,"
                " %llu syncs; soft submits %llu, on-demand %llu, cpu writes %llu;", cp_ns / 600e6,
                (unsigned long long)g_wb_rt_reads, (unsigned long long)g_wb_syncs, (unsigned long long)wd.soft,
                (unsigned long long)wd.ondemand, (unsigned long long)wd.cpuw);
        for (k = 0; k < 8 && wt[k].n; k++)
            fprintf(stderr, " %#x %ux%u x%u", wt[k].va, wt[k].w, wt[k].h, wt[k].n);
        fprintf(stderr, "\n");
        memset(wt, 0, sizeof wt); cp_ns = 0; g_wb_rt_reads = 0; g_wb_syncs = 0;
        wd.soft = wd.ondemand = wd.cpuw = 0;
    }
}

/* A pending target must be in guest memory now (a texture read it another way). */
static void wb_sync(Slot *sl)
{
    VkCommandBuffer c = oneshot_begin();
    int ok = wb_record(c, sl);
    oneshot_end(c);                             /* waits idle */
    wd_free();
    if (ok) wb_copy(sl);
    wd.ondemand++;
}

/* End the frame: submit, wait, optionally write targets into guest memory
   (1: the current one, 2: every pending one), and free everything the frame used. */
static void finish_frame(int writeback)
{
    Slot *wl[SLOT_CAP];
    int nw = 0, i, keep;
    if (!g.up || !g.have_surf || !g.d.ready) return;
    /* No colour surface (a depth-only pass): write_to_guest copies nothing, so
       skip the readback copy and its wait for the host (perf).
       NV2A_VK_WB_NOCOLOUR=0: the old readback. */
    static int nocol = -1;
    if (nocol < 0) { const char *e = getenv("NV2A_VK_WB_NOCOLOUR"); nocol = !(e && e[0] == '0'); }
    if (nocol && !g.surf.color_va) { if (writeback == 1) writeback = 0; if (g.cur) g.cur->dirty = 0; }   /* as write_to_guest did */
    if (writeback == 2) {
        for (i = 0; i < SLOT_CAP; i++)
            if (g.slots[i].col.img && g.slots[i].surf.color_va && (g.slots[i].dirty || (&g.slots[i] == g.cur && g.rec)))
                wl[nw++] = &g.slots[i];
    } else if (writeback && g.cur) wl[nw++] = g.cur;
    if (!g.rec) {
        if (!nw && !wd.inflight) return;
        keep = g.cur->dirty;
        begin_frame();                          /* nothing drawn: still copy out / wait */
        g.cur->dirty = keep;
    }
    nv2a_vk_end_pass(g.cmd);
    pf_pass();
    for (i = 0; i < nw; i++)
        if (!wb_record(g.cmd, wl[i])) wl[i] = NULL;
    if (nw) pf_mark(g.cmd, PK_WB);
    pf_close(g.cmd);
    vkEndCommandBuffer(g.cmd);
    VkSubmitInfo si; memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &g.cmd;
    vkck(vkQueueSubmit(g.d.gfx_queue, 1, &si, VK_NULL_HANDLE), "vkQueueSubmit finish_frame");
    {   /* perf: GPU wait on the ack thread ([GPU] phases vkwait, nv2a_pb_exec.c) */
        uint64_t xbox_HostNowNs(void);
        uint64_t t0 = xbox_HostNowNs();
        vkck(vkQueueWaitIdle(g.d.gfx_queue), "vkQueueWaitIdle finish_frame");
        fq.sdone = fq.sseq; sub_mark(fq.sseq);   /* this recording, and every fenced submit, finished */
        t0 = xbox_HostNowNs() - t0;
        g_vk_wait_ns += t0;
        g_vk_waits[nw ? 1 : 0]++;
        if (nw) g_vk_wait_wb_ns += t0;
        st_ns[ST_FINISH] += t0; st_n[ST_FINISH]++;
    }
    for (i = 0; i < nw; i++)
        if (wl[i]) wb_copy(wl[i]);
    wd_free();
    if (wd.prim) g.cmd = wd.prim;
    wd.cnext = 0;
    g.serial++;                                 /* this frame's textures are evictable now */
    vkResetDescriptorPool(g.d.dev, g.dpool, 0);
    g.vused = 0;
    gv.used = 0;
    g.nrc = 0;
    g.ndraw = 0;
    g.rec = 0;
}

static TexEnt *tc_victim(void);
static void tc_free(TexEnt *e);
/* End g.cmd's commands and submit them with a fence, without waiting; recording
   goes on in the next ring buffer, which waits only for its own last submit. */
static void soft_submit(void)
{
    int i;
    nv2a_vk_end_pass(g.cmd);
    pf_pass(); pf_close(g.cmd);
    vkEndCommandBuffer(g.cmd);
    VkSubmitInfo si; memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &g.cmd;
    vkck(vkQueueSubmit(g.d.gfx_queue, 1, &si, fq_next()), "vkQueueSubmit soft");
    sub_mark(fq.sseq);
    if (fq.sseq - fq.sdone > wd.maxq) wd.maxq = fq.sseq - fq.sdone;
    if (!wd.prim) wd.prim = g.cmd;
    for (i = 0; i < RCMD; i++) if (wd.cmd[i] == g.cmd) wd.cseq[i] = fq.sseq;
    g.rec = 0;
    i = wd.cnext;
    if (!wd.cmd[i]) {
        VkCommandBufferAllocateInfo ai; memset(&ai, 0, sizeof ai);
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = g.d.cmd_pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(g.d.dev, &ai, &wd.cmd[i]) != VK_SUCCESS) {
            wd.cmd[i] = VK_NULL_HANDLE;
            wd_wait(ST_CMD); wd_free(); wd.cnext = 0;   /* fall back: the primary, idle */
            g.cmd = wd.prim;
            return;
        }
    } else if (fq_on()) fq_wait(wd.cseq[i], ST_CMD);
    else if (i == 0) { wd_wait(ST_CMD); wd_free(); }   /* no fences: a lap of the ring waits idle */
    wd.cnext = (i + 1) % RCMD;
    g.cmd = wd.cmd[i];
    wd.inflight++; wd.soft++;
}

/* Move the arenas on to the next slice (submitting what is recorded): waits only
   for the last submit that used that slice; without fences, idle once per lap. */
static void asl_next(void)
{
    if (g.rec) soft_submit();
    asl.seq[asl.cur] = fq.sseq;                 /* every submit that used this slice is at or before it */
    asl.cur = (asl.cur + 1) % NSL;
    if (fq_on()) fq_wait(asl.seq[asl.cur], ST_ARENA);
    else if (asl.cur == 0) { wd_wait(ST_ARENA); wd_free(); }
    asl.rot++;
    g.serial++;                                 /* a new recording (gfx light arena); textures: tc_busy */
    g.dpool = asl.pool[asl.cur];
    vkResetDescriptorPool(g.d.dev, g.dpool, 0);
    g.vused = 0; gv.used = 0; g.nrc = 0; g.ndraw = 0;
}

static TexEnt *tc_victim(void);
static void tc_free(TexEnt *e);
/* Deferred: end the target's commands and submit them without waiting; the
   arenas, descriptor pool and textures stay in use until their fences. */
static void soft_finish(void)
{
    if (g.cur && !g.surf.color_va) g.cur->dirty = 0;   /* nothing to write back */
    if (!g.rec) return;
    soft_submit();
    if (g.surf.color_va) g.epoch++;             /* the target changed: textures at its address re-check */
    /* DEFER=3 has no per-flip drain: over the texture budget, free what finished
       submits used; past budget + 1/4 with every entry in flight, wait for the
       oldest fence (one at a time), never the queue. */
    if (defer_on() == 3 && g.tc_bytes > g.tc_budget) {
        TexEnt *v;
        fq_poll();
        while (g.tc_bytes > g.tc_budget && (v = tc_victim())) tc_free(v);
        while (fq_on() && g.tc_bytes > g.tc_budget + g.tc_budget / 4 && fq.sdone < fq.sseq) {
            fq_wait(fq.sdone + 1, ST_TEXB);
            while (g.tc_bytes > g.tc_budget && (v = tc_victim())) tc_free(v);
        }
    }
    if (g.nrc > RC_CAP / 4 * 3 || g.ndraw > TEX_CAP / 4 * 3 || g.vused > VTX_SL / 4 * 3
        || gv.used > VSH_SL / 4 * 3)
        asl_next();
}

static int same_surf(const Nv2aSurface *a, const Nv2aSurface *b)
{
    return a->color_va == b->color_va && a->width == b->width && a->height == b->height
        && a->pitch == b->pitch && a->bytes_per_pixel == b->bytes_per_pixel && a->swizzled == b->swizzled;
}

/* Make sl current: g.d's target fields and g.surf alias it, one framebuffer. */
static int bind_slot(Slot *sl)
{
    g.cur = sl; sl->lru = ++g.tick;
    g.surf = sl->surf; g.have_surf = 1;
    g.d.color_img = sl->col.img; g.d.color_view = sl->col.view;
    g.d.width = sl->w; g.d.height = sl->h; g.d.ready = 1;
    if (!ensure_depth(sl->w, sl->h) || !make_framebuffer()) return 0;
    if (scaled() && (g.gimg_w < sl->surf.width || g.gimg_h < sl->surf.height)) {
        tex_destroy(&g.gimg);
        if (!img_create(sl->surf.width, sl->surf.height, 1,
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &g.gimg)) return 0;
        g.gimg_w = sl->surf.width; g.gimg_h = sl->surf.height;
    }
    return 1;
}

static int slot_split(void);
/* Point the target at surface s: leave the current slot (written back if it
   was drawn since), then reuse s's slot, whose contents are checked against
   guest memory at the next begin_frame, or make one (LRU) and load it. */
static int ensure_target(const Nv2aSurface *s)
{
    uint32_t tw, th;
    Slot *sl = NULL;
    int i;
    if (!s->width || !s->height) return 0;
    if (!g.req_read) {                          /* env once; the setter wins */
        const char *ew = getenv("NV2A_RENDER_W"), *eh = getenv("NV2A_RENDER_H");
        g.req_w = ew ? (uint32_t)strtoul(ew, NULL, 10) : 0;
        g.req_h = eh ? (uint32_t)strtoul(eh, NULL, 10) : 0;
        g.req_read = 1;
    }
    tw = !s->color_va ? s->width * gfx_nocol_scale() : g.req_w && g.req_h ? g.req_w : s->width;
    th = !s->color_va ? s->height * gfx_nocol_scale() : g.req_w && g.req_h ? g.req_h : s->height;
    if (tw > max_dim() || th > max_dim() || s->width > max_dim() || s->height > max_dim()) {
        static unsigned n;                      /* a garbage clip: draw nothing, keep the device */
        if (++n <= 5 || n % 1000 == 0)
            fprintf(stderr, "[VKBE] surface %#x %ux%u over the device limit: draws skipped (#%u)\n", s->color_va, s->width, s->height, n);
        return 0;
    }
    if (g.cur && tw == g.cur->w && th == g.cur->h && same_surf(s, &g.cur->surf)) return 1;
    if (g.cur) { if (defer_on()) soft_finish(); else finish_frame(g.cur->dirty); }
    for (i = 0; i < SLOT_CAP; i++)              /* s's slot, else a free one, else the LRU */
        if (g.slots[i].col.img && g.slots[i].surf.color_va == s->color_va
            && (!slot_split() || (g.slots[i].w == tw && g.slots[i].h == th && same_surf(s, &g.slots[i].surf)))) { sl = &g.slots[i]; break; }
    for (i = 0; !sl && i < SLOT_CAP; i++)
        if (!g.slots[i].col.img) sl = &g.slots[i];
    if (!sl)
        for (sl = &g.slots[0], i = 1; i < SLOT_CAP; i++)
            if (g.slots[i].lru < sl->lru) sl = &g.slots[i];
    if (sl->col.img && sl->w == tw && sl->h == th && same_surf(s, &sl->surf)) {
        if (!bind_slot(sl)) { g.failed = 1; return 0; }
        return 1;
    }
    /* (re)make the slot. Slots other than the current one are never dirty:
       leaving one writes it back (deferred: a pending one is written back here). */
    if (sl->col.img && sl->dirty && sl->surf.color_va) wb_sync(sl);
    vkDeviceWaitIdle(g.d.dev);
    wd_free();
    tex_destroy(&sl->col);
    memset(sl, 0, sizeof *sl);
    if (!img_create(tw, th, 1, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                            | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &sl->col)
        || !view_create(&sl->col, 0)) { g.failed = 1; return 0; }
    sl->surf = *s; sl->w = tw; sl->h = th;
    if (!bind_slot(sl)) { g.failed = 1; return 0; }
    load_from_guest();
    return 1;
}

/* ---- the Nv2aBackend callbacks -------------------------------------------- */

/* Surface pixel edge -> target pixel edge: the first target pixel whose
   centre lies at or past it (the box-downsample's rule), clamped. */
static uint32_t wc_edge(int32_t v, uint32_t surf, uint32_t target)
{
    double t = ceil((double)v * target / surf - 0.5);
    return t < 0 ? 0 : t > target ? target : (uint32_t)t;
}

/* The part of the current target that s draws into: a split-screen view, or all of it. */
static VkRect2D view_rect(const Nv2aSurface *s)
{
    VkRect2D r = { { 0, 0 }, { g.d.width, g.d.height } };
    if (s->clip_w) {
        uint32_t x0 = wc_edge((int32_t)s->clip_x, s->width, g.d.width);
        uint32_t y0 = wc_edge((int32_t)s->clip_y, s->height, g.d.height);
        r.offset.x = (int32_t)x0; r.offset.y = (int32_t)y0;
        r.extent.width = wc_edge((int32_t)(s->clip_x + s->clip_w), s->width, g.d.width) - x0;
        r.extent.height = wc_edge((int32_t)(s->clip_y + s->clip_h), s->height, g.d.height) - y0;
    }
    return r;
}

/* Inside the pass: clear depth (Z24 in the top 24 bits) and/or stencil (low 8). */
static void clear_ds(VkImageAspectFlags aspects, uint32_t zstencil, VkRect2D rect)
{
    VkClearAttachment ca; memset(&ca, 0, sizeof ca);
    ca.aspectMask = aspects;
    ca.clearValue.depthStencil.depth = (float)((double)(zstencil >> 8) / 16777215.0);
    ca.clearValue.depthStencil.stencil = zstencil & 0xFFu;
    VkClearRect cr; memset(&cr, 0, sizeof cr);
    cr.rect = rect; cr.layerCount = 1;
    vkCmdClearAttachments(g.cmd, 1, &ca, 1, &cr);
}

/* A zeta surface the depth image does not hold yet starts far, stencil 0, as
   zbuf_current() starts a new buffer at 3.4e38. Call inside the frame. */
/* zs[i]'s layout: sampled (ro, a shadow map read by a later pass) or attached. */
static void zs_layout(int i, int ro)
{
    VkCommandBuffer c = oneshot_begin();
    VkImageMemoryBarrier b; memset(&b, 0, sizeof b);
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = ro ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    b.newLayout = ro ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    b.srcAccessMask = ro ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT;
    b.dstAccessMask = ro ? VK_ACCESS_SHADER_READ_BIT
                         : VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = g.zs[i].img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
    /* NV2A_VK_ZS_FULLBAR=1 (diag, wb-20261207): ALL_COMMANDS both sides. Mode 3 lets
       the next frame's shadow pass (this image as attachment) be submitted while the
       last frame's draws still sample it; the stage masks above should order that. */
    static int full = -1;
    if (full < 0) { const char *e = getenv("NV2A_VK_ZS_FULLBAR"); full = e && e[0] == '1'; }
    if (full) { b.srcAccessMask |= VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT; b.dstAccessMask |= VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT; }
    vkCmdPipelineBarrier(c, full ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : ro ? VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         full ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : ro ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                         0, 0, NULL, 0, NULL, 1, &b);
    oneshot_go(c);
    g.zs[i].ro = ro;
}

/* Each zeta surface has its own depth image, as the NV2A's live in guest memory:
   a depth-only pass (the shadow map) leaves the scene's depth intact. One new
   to its image starts far, stencil 0, as zbuf_current() starts a new buffer at
   3.4e38. Called before begin_frame: a different image ends the pass. */
static int bind_zeta(const Nv2aRenderState *rs)
{
    int i, j = -1;
    if (!rs || !rs->zeta_va || rs->zeta_va == g.zeta_va) return 1;
    if (g.rec) { if (defer_on()) soft_finish(); else finish_frame(0); }
    for (i = 0; i < ZS_CAP; i++) {
        if (g.zs[i].va == rs->zeta_va) { j = i; break; }
        if (j < 0 && (!g.zs[i].img || !g.zs[i].va)) j = i;   /* free, or not yet a zeta's */
    }
    if (j < 0) j = (g.zcur + 1) % ZS_CAP;      /* ponytail: round robin once all are in use */
    g.zcur = j;
    g.ds_img = g.zs[j].img; g.ds_mem = g.zs[j].mem; g.ds_view = g.zs[j].view;
    g.ds_dview = g.zs[j].dview; g.ds_w = g.zs[j].w; g.ds_h = g.zs[j].h;
    if (g.zs[j].img && g.zs[j].ro) zs_layout(j, 0);
    if (g.zs[j].va != rs->zeta_va) g.zclear = 1;
    g.zs[j].va = g.zeta_va = rs->zeta_va;
    return ensure_depth(g.d.width, g.d.height) && make_framebuffer();
}

/* nv2a_vk_gfx.c's undrawn-pixel fill: allowed when the frame's stencil clear came before any draw on that
   surface this frame (gameplay: the copy goes to the other surface first). A screen that draws a background
   and then clears Z+stencil for a 3D model is left alone. */
static uint32_t s_fill_drawn_va; static int s_fill_ok;
static void vk_clear(const Nv2aSurface *s, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    VkImageAspectFlags a = 0;
    if (!ensure_up() || !ensure_target(s) || !bind_zeta(rs)) return;
    begin_frame();
    VkRect2D vr = view_rect(s);
    if (flags & 0xF0u)
        nv2a_vk_cmd_clear(g.cmd, argb, (uint32_t)vr.offset.x, (uint32_t)vr.offset.y, vr.extent.width, vr.extent.height);
    if (!rs || !rs->zeta_va) return;
    if (flags & 0x1u) a |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (flags & 0x2u) a |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (a) clear_ds(a, zstencil, vr);
    if (a & VK_IMAGE_ASPECT_STENCIL_BIT) s_fill_ok = s_fill_drawn_va != s->color_va;
}

/* The cached pipeline for rs, created on first use. A full cache flushes the
   frame (submit + wait, no writeback) so its pipelines can be destroyed. */
#include "nv2a_vk_rcspec.c"   /* NV2A_VK_RC_SPEC: combiner pipelines specialized per program */
static VkPipeline pipeline_for(const Nv2aRenderState *rs, int rc, const Nv2aCombinerState *cs)
{
    PipeKey k = pipe_key(rs, rc);
    VkPipeline sp;
    int i;
    if ((rc & 3) == 1 && cs && (sp = rcs_get(&k, cs))) return sp;
    for (i = 0; i < g.npipes; i++)
        if (!memcmp(&g.pipes[i].k, &k, sizeof k)) return g.pipes[i].p;
    if (g.npipes == PIPE_CAP) {
        hz.pipe_flush++;
        finish_frame(0);
        for (i = 0; i < g.npipes; i++) vkDestroyPipeline(g.d.dev, g.pipes[i].p, NULL);
        g.npipes = 0;
    }
    uint64_t t0 = xbox_HostNowNs();
    VkPipeline p = make_pipeline(&k, NULL);
    hz.pipe_ns += xbox_HostNowNs() - t0; hz.pipe_n++;
    if (p) { g.pipes[g.npipes].k = k; g.pipes[g.npipes].p = p; g.npipes++; }
    else {   /* the draw is skipped: say so (first few, then every 1000th) */
        static unsigned nf;
        if (++nf <= 3 || nf % 1000 == 0) fprintf(stderr, "[VKBE] pipeline create failed (rc %d) (#%u)\n", rc, nf);
    }
    return p;
}

/* Bytes of t's level 0 in guest memory (what the decoder reads, see
   nv2a_pb_exec.c sample_tex); 0 for a format it cannot decode. */
static size_t tex_src_bytes(const Nv2aTexture *t)
{
    size_t w = t->width, h = t->height, bpp, swz = 0;
    switch (t->color) {
    case 0x0C: return (w + 3) / 4 * ((h + 3) / 4) * 8;              /* DXT1 */
    case 0x0E: case 0x0F: return (w + 3) / 4 * ((h + 3) / 4) * 16;  /* DXT3, DXT5 */
    case 0x06: case 0x07: case 0x3A: case 0x3B: case 0x3C: swz = 1; /* fall through */
    case 0x12: case 0x1E: case 0x3F: case 0x40: case 0x41: bpp = 4; break;
    case 0x02: case 0x03: case 0x04: case 0x05: swz = 1; /* fall through */
    case 0x10: case 0x11: case 0x1C: case 0x1D: case 0x24: case 0x25: bpp = 2; break;
    case 0x0B: if (!t->palette || gfx_p8_off()) return 0; /* P8: index bytes (+ the palette in the hash) */
               /* fall through */
    case 0x00: case 0x19: swz = 1; /* fall through */
    case 0x13: case 0x1F: bpp = 1; break;
    default: return 0;
    }
    return swz ? w * h * bpp : (size_t)t->pitch * (h - 1) + ((w + 1) & ~(size_t)1) * bpp;
}

/* A draw recorded or in flight still uses e: by its submit's fence; without fences,
   used since the last idle (serial). */
static int tc_busy(const TexEnt *e) { return fq_on() ? !sub_done(e->rsub) : e->serial == g.serial; }

/* The LRU cache entry no draw of the frame being recorded uses; NULL if none. */
static TexEnt *tc_victim(void)
{
    TexEnt *v = NULL, *r = NULL;            /* r: a retired one (off ~0u): never drawn again, goes first */
    int i;
    for (i = 0; i < TEXC_CAP; i++) {
        TexEnt *e = &g.tc[i];
        if (!e->t.img || tc_busy(e)) continue;   /* in flight */
        if (e->off == ~0u) { if (!r || e->lru < r->lru) r = e; }
        else if (!v || e->lru < v->lru) v = e;
    }
    return r ? r : v;
}

static void tc_free(TexEnt *e)
{
    hz.free_n++; hz.free_b += e->bytes;
    g.tc_bytes -= e->bytes;
    tex_destroy(&e->t);
    memset(e, 0, sizeof *e);
}

/* ── classic look (cs_vk_set_classic, picture agent): exact nearest texels, no
   pack. Requested from any thread, applied at the next flip; switching drops the
   texture cache (packs and filtered uploads re-made in the new mode). ── */
static _Atomic int s_classic_req = -1;
static int s_classic;
void nv2a_backend_vk_set_classic(int on) { atomic_store(&s_classic_req, on ? 1 : 0); }
/* The game runs WBINVD (sub_001300A0) when a mission finishes loading: every level
   texture is in memory from here on. Drop the cache so nothing decoded mid-load (the
   $lmap lightmap, black intro mountains on PS5) survives. NV2A_VK_WBINVD_DROP=0: off. */
static _Atomic int s_drop_req;
void nv2a_backend_vk_drop_textures(void) { atomic_store(&s_drop_req, 1); }
static void classic_apply(void)
{
    int c = atomic_exchange(&s_classic_req, -1), i;
    if (atomic_exchange(&s_drop_req, 0)) {
        const char *e = getenv("NV2A_VK_WBINVD_DROP");
        if (!e || atoi(e)) {
            vkDeviceWaitIdle(g.d.dev);
            for (i = 0; i < TEXC_CAP; i++) if (g.tc[i].t.img) tc_free(&g.tc[i]);
            fprintf(stderr, "[VK] wbinvd: texture cache dropped\n");
        }
    }
    if (c < 0 || c == s_classic) return;
    s_classic = c;
    vkDeviceWaitIdle(g.d.dev);                  /* the last frame may still read them */
    for (i = 0; i < TEXC_CAP; i++) if (g.tc[i].t.img) tc_free(&g.tc[i]);
}

/* A PNG as malloc'd ARGB (*w x *h), or NULL. */
static uint32_t *png_argb(const char *p, uint32_t *w, uint32_t *ht)
{
    uint32_t *px = NULL, i;
    int x, y, c;
    uint8_t *b = stbi_load(p, &x, &y, &c, 4);
    if (!b) return NULL;
    if ((px = (uint32_t *)malloc((size_t)x * y * 4)))
        for (i = 0; i < (uint32_t)(x * y); i++)
            px[i] = (uint32_t)b[4 * i + 3] << 24 | (uint32_t)b[4 * i] << 16 | (uint32_t)b[4 * i + 1] << 8 | b[4 * i + 2];
    stbi_image_free(b);
    *w = (uint32_t)x; *ht = (uint32_t)y;
    return px;
}

/* Async pack (hitch fix; NV2A_TEX_PACK_ASYNC=0 = the old decode on this thread at
   first use, 50-200 ms per 2048 PNG on PS5). The pack folder is listed once; a
   texture with a pack file draws its original while a worker thread decodes the PNG;
   at a flip the cached original is dropped (PK_SWAPS a flip) and its next use
   uploads the pack pixels, which are freed at the flip after. An evicted pack
   texture is decoded again the same way. st: 0 idle, 1 queued, 2 ready (px), 3 failed. */
typedef struct { uint64_t h; uint32_t w, ht, fmt; _Atomic int st; uint32_t *px, pw, ph, used, age;
                 uint32_t bc, lv; } PackEnt;   /* bc: a .bcx file (Vulkan format, lv levels of blocks in px) */
static PackEnt *pk_hit;                 /* the entry pk_take returned pixels of (record thread) */
static PackEnt *pk; static int npk, pk_on = -1, *pk_q; static unsigned pk_qh, pk_qt;
static pthread_mutex_t pk_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pk_cv = PTHREAD_COND_INITIALIZER;
static unsigned s_ret[8];   /* diag ([FT] line, per 150 flips): retires by cause (same-bytes, busy rewrite, pack rewrite, pk_flip busy, pk_flip free) + pack decodes queued, slot-full / over-budget evictions */
#define PK_BUSY 60                  /* pk_flip: flips in flight in a row before a ready pack replaces a busy original */
#define PK_SWAPS 4                  /* ponytail: originals swapped for packs per flip, spreads the uploads */
static int pk_cmp(const void *a, const void *b)
{
    const PackEnt *x = (const PackEnt *)a, *y = (const PackEnt *)b;
    return x->h != y->h ? (x->h > y->h) - (x->h < y->h) : x->w != y->w ? (int)x->w - (int)y->w
         : x->ht != y->ht ? (int)x->ht - (int)y->ht : (int)x->fmt - (int)y->fmt;
}
/* .bcx (jobs/lead/packbc/pack2bcx.py): 'BCX1', u32 vkformat, w, h, levels, data bytes, 0, 0, then the
   levels' blocks. Returns the block data (malloc'd), NULL when unreadable or not BC7. */
static uint32_t *bcx_read(const char *p, uint32_t *w, uint32_t *ht, uint32_t *lv)
{
    uint32_t hd[8];
    uint8_t *b = NULL;
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    if (fread(hd, 4, 8, f) == 8 && !memcmp(hd, "BCX1", 4) && hd[1] == 145 && hd[2] && hd[3]
        && hd[4] && hd[4] <= 16 && (b = (uint8_t *)malloc(hd[5])) && fread(b, 1, hd[5], f) != hd[5]) { free(b); b = NULL; }
    fclose(f);
    if (b) { *w = hd[2]; *ht = hd[3]; *lv = hd[4]; }
    return (uint32_t *)b;
}
/* Levels of a .bcx pack to upload (the trilinear chain down to NV2A_VK_MIP_MIN, else level 0) and their bytes. */
static int bc_mip_min(void);
static uint64_t bcx_bytes(const PackEnt *f, uint32_t *n)
{
    uint32_t i, mm = (uint32_t)bc_mip_min(), lim = mm > 4 ? mm : 4;
    uint64_t sum = 0;
    for (i = 0; i < f->lv; i++) {
        uint32_t w = f->pw >> i, h = f->ph >> i;
        if (i && (g.filt != 2 || (w < h ? w : h) < lim || ((w + 3) / 4) * ((h + 3) / 4) * 16 < bc_floor())) break;
        sum += (uint64_t)((w + 3) / 4) * ((h + 3) / 4) * 16;
    }
    *n = i;
    return sum;
}
static void *pk_worker(void *arg)
{
    char p[1024];
    (void)arg;
    for (;;) {
        int i;
        pthread_mutex_lock(&pk_mu);
        while (pk_qh == pk_qt) pthread_cond_wait(&pk_cv, &pk_mu);
        i = pk_q[pk_qh++ % (unsigned)npk];
        pthread_mutex_unlock(&pk_mu);
        snprintf(p, sizeof p, "%s/%016llx_%ux%u_%02x.%s", g.pack_dir, (unsigned long long)pk[i].h,
                 pk[i].w, pk[i].ht, pk[i].fmt, pk[i].bc ? "bcx" : "png");
        pk[i].px = pk[i].bc ? bcx_read(p, &pk[i].pw, &pk[i].ph, &pk[i].lv) : png_argb(p, &pk[i].pw, &pk[i].ph);
        {   /* diag: NV2A_TEX_PACK_DELAY_MS slows each decode (pack swaps land mid-flight, a slow disk) */
            static int dly = -1;
            if (dly < 0) { const char *e = getenv("NV2A_TEX_PACK_DELAY_MS"); dly = e ? atoi(e) : 0; }
            if (dly > 0) usleep((useconds_t)dly * 1000);
        }
        atomic_store(&pk[i].st, pk[i].px ? 2 : 3);
    }
    return NULL;
}
static int pk_init(void)
{
    DIR *d; struct dirent *de; int cap = 0, nbc = 0, nbc_dup = 0, bcok;
    const char *e = getenv("NV2A_TEX_PACK_ASYNC");
    {   /* NV2A_TEX_PACK_BC (default 1): use .bcx (BC7, mips made offline) over .png when the device samples BC7 */
        const char *x = getenv("NV2A_TEX_PACK_BC");
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g.d.phys, VK_FORMAT_BC7_UNORM_BLOCK, &fp);
        bcok = !(x && x[0] == '0') && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
    }
    pthread_attr_t at; pthread_t th;
    pk_on = 0;
    if (!g.pack_dir || (e && !atoi(e)) || !(d = opendir(g.pack_dir))) return 0;
    while ((de = readdir(d))) {
        unsigned long long h; unsigned w, ht, fmt; char ext[8];
        if (sscanf(de->d_name, "%16llx_%ux%u_%x.%3s", &h, &w, &ht, &fmt, ext) != 5
            || (strcmp(ext, "png") && (strcmp(ext, "bcx") || !bcok))) continue;
        if (npk == cap && !(pk = (PackEnt *)realloc(pk, (size_t)(cap = cap ? 2 * cap : 512) * sizeof *pk))) { npk = 0; break; }
        memset(&pk[npk], 0, sizeof *pk);
        pk[npk].h = h; pk[npk].w = w; pk[npk].ht = ht; pk[npk].fmt = fmt; pk[npk].bc = ext[0] == 'b'; npk++;
    }
    closedir(d);
    if (!npk || !(pk_q = (int *)malloc((size_t)npk * sizeof *pk_q))) return 0;
    qsort(pk, (size_t)npk, sizeof *pk, pk_cmp);
    {   /* a key with both files: keep the .bcx */
        int i2, o = 0;
        for (i2 = 0; i2 < npk; i2++) {
            if (o && !pk_cmp(&pk[o - 1], &pk[i2])) { if (pk[i2].bc) pk[o - 1] = pk[i2]; nbc_dup++; continue; }
            pk[o++] = pk[i2];
        }
        npk = o;
        for (i2 = 0; i2 < npk; i2++) nbc += pk[i2].bc;
    }
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 1u << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pk_on = pthread_create(&th, &at, pk_worker, NULL) == 0;
    fprintf(stderr, "[VK] pack async: %d textures indexed (%d BC7 .bcx, %d with both), worker %s\n", npk, nbc, nbc_dup,
            pk_on ? "up" : "FAILED (sync decode)");
    return pk_on;
}
/* The pack pixels for (t, h) when decoded (owned by pk: never free them), else NULL
   with *pi = index + 1 when a pack file exists (queued now if idle). */
static uint32_t *pk_take(const Nv2aTexture *t, uint64_t h, uint32_t *w, uint32_t *ht, int32_t *pi)
{
    PackEnt k, *f;
    int st;
    k.h = h; k.w = t->width; k.ht = t->height; k.fmt = t->color;
    pk_hit = NULL;
    if (!(f = (PackEnt *)bsearch(&k, pk, (size_t)npk, sizeof *pk, pk_cmp))) return NULL;
    st = atomic_load(&f->st);
    if (st == 2) { f->used = 1; *w = f->pw; *ht = f->ph; pk_hit = f; return f->px; }
    if (st == 3) return NULL;
    *pi = (int32_t)(f - pk) + 1;
    if (st == 0) {
        atomic_store(&f->st, 1); s_ret[5]++;
        pthread_mutex_lock(&pk_mu);
        pk_q[pk_qt++ % (unsigned)npk] = (int)(f - pk);
        pthread_cond_signal(&pk_cv);
        pthread_mutex_unlock(&pk_mu);
    }
    return NULL;
}
/* At a flip: drop originals whose pack is ready (their next use uploads it); free
   pack pixels uploaded since the last flip, or ready but unused for 600 flips. */
static void pk_flip(void)
{
    int i, n = 0;
    static int swaps = -1;                      /* diag: NV2A_TEX_PACK_SWAPS overrides PK_SWAPS (0: never swap a cached original) */
    if (swaps < 0) { const char *e = getenv("NV2A_TEX_PACK_SWAPS"); swaps = e ? atoi(e) : PK_SWAPS; }
    static int pkbusy = -1;
    if (pkbusy < 0) { const char *e = getenv("NV2A_TEX_PACK_BUSY"); pkbusy = e ? atoi(e) : PK_BUSY; }
    if (pk_on <= 0) return;
    for (i = 0; i < TEXC_CAP; i++) {
        TexEnt *e = &g.tc[i];
        if (!e->t.img || !e->pk) continue;
        int st = atomic_load(&pk[e->pk - 1].st);
        if (st == 3) e->pk = 0;
        else if (st == 2) {
            /* drawn every frame (the HUD): always busy here, right after the frame's submit, so it never
               swapped and its pack aged out unused (hudhd 2026-12-21). Retire it like a rewritten texture:
               recorded draws keep the old image, the next use uploads the pack, vk_flip frees the old one
               once its submit is done. Only after PK_BUSY flips in a row (pkfix 2026-12-22): a pool texture
               the game swaps out within a second keeps its original, as before the HUD fix (PS5 CH_Boss:
               ~1 MB pack uploads every flip, 541 MB retired). NV2A_TEX_PACK_BUSY overrides (0: at once). */
            int busy = tc_busy(e);
            if (busy && ++e->pkb < (uint32_t)pkbusy) continue;
            if (n >= swaps) continue;
            if (busy) { e->off = ~0u; e->hash = 0; e->pk = 0; s_ret[3]++; } else { tc_free(e); s_ret[4]++; }   /* hash 0: the same-bytes lookup must not take the original back */
            n++;
        }
    }
    for (i = 0; i < npk; i++)
        if (atomic_load(&pk[i].st) == 2 && (pk[i].used || ++pk[i].age > 600)) {
            free(pk[i].px); pk[i].px = NULL; pk[i].used = pk[i].age = 0;
            atomic_store(&pk[i].st, 0);
        }
}

/* NV2A_VK_TEXLOG=1 (diag, wb-20261207): every upload of a texture of 256x256 or more
   (first 400): address, size, format, hash, how dark the decoded original is, and the
   pack image used (or that one is still decoding). Tells a black texture that was
   uploaded black (torn/partial/zero bytes, bad palette) from one the GPU shows black. */
static float dark_share(const uint32_t *px, size_t n)
{
    size_t i, d = 0, c = 0;
    if (!px || !n) return -1.0f;
    for (i = 0; i < n; i += 97, c++) { uint32_t v = px[i]; if (((v >> 16) & 255) + ((v >> 8) & 255) + (v & 255) < 24) d++; }
    return c ? 100.0f * (float)d / (float)c : 0.0f;
}
static void texlog(const Nv2aTexture *t, uint64_t h, const uint32_t *argb, const uint32_t *px, uint32_t pw, uint32_t ph, int32_t pi)
{
    static int on = -1; static unsigned n;
    if (on < 0) { const char *e = getenv("NV2A_VK_TEXLOG"); on = e && e[0] == '1'; }
    if (!on || (size_t)t->width * t->height < 65536 || ++n > 400) return;
    fprintf(stderr, "[TEXLOG] #%u va %#x %ux%u fmt %#x pal %#x hash %016llx orig dark %.0f%% | pack %s %ux%u dark %.0f%%\n", n,
            t->offset, t->width, t->height, t->color, t->palette, (unsigned long long)h,
            dark_share(argb, (size_t)t->width * t->height), px ? "yes" : pi ? "decoding" : "none", pw, ph,
            dark_share(px, (size_t)pw * ph));
}

/* NV2A_TEX_DUMP / NV2A_TEX_PACK for the decoded texture t (hash h, argb):
   writes argb as <dump>/<name> unless that exists; returns a pack's pixels
   (malloc'd ARGB, *w x *h; async: pk's, *own = 0) or NULL (*pi: a pack decoding). */
static uint32_t *tex_png(const Nv2aTexture *t, uint64_t h, const uint32_t *argb, uint32_t *w, uint32_t *ht,
                         int *own, int32_t *pi)
{
    char p[1024];
    uint32_t *px = NULL, i, k;
    uint8_t *b;
    FILE *f;
    if (g.dump_dir) {
        snprintf(p, sizeof p, "%s/%016llx_%ux%u_%02x.png", g.dump_dir, (unsigned long long)h,
                 t->width, t->height, t->color);
        if ((f = fopen(p, "rb"))) fclose(f);
        else if ((b = (uint8_t *)malloc((size_t)t->width * t->height * 4))) {
            for (i = 0; i < t->width * t->height; i++)          /* 0xAARRGGBB -> R G B A */
                for (k = 0; k < 4; k++) b[4 * i + k] = (uint8_t)(argb[i] >> (k == 3 ? 24 : 16 - 8 * k));
            if (stbi_write_png(p, (int)t->width, (int)t->height, 4, b, (int)t->width * 4)) g.st.tex_dumped++;
            free(b);
        }
    }
    if (!g.pack_dir || s_classic) return NULL;
    if (pk_on < 0) pk_init();
    if (pk_on) {
        if ((px = pk_take(t, h, w, ht, pi))) { *own = 0; g.st.tex_replaced++; }
        texlog(t, h, argb, px && !pk_hit->bc ? px : NULL, px ? *w : 0, px ? *ht : 0, *pi);
        return px;
    }
    snprintf(p, sizeof p, "%s/%016llx_%ux%u_%02x.png", g.pack_dir, (unsigned long long)h,
             t->width, t->height, t->color);
    uint64_t t0 = xbox_HostNowNs();
    px = png_argb(p, w, ht);
    if (!px) return NULL;
    hz.pack_ns += xbox_HostNowNs() - t0; hz.pack_n++;
    if (++g.st.tex_replaced <= 64) fprintf(stderr, "[VK] pack %s (%ux%u)\n", p, *w, *ht);
    return px;
}

/* The colour target t reads, when that can be sampled instead of guest memory
   (render target as texture: a target drawn above the guest size stays sharp):
   another slot (so written back), scaled, same address, size and pitch, a format
   of its pixel size, and guest memory still what we wrote. *rt: t's address is
   some slot's surface (frames, not assets: never dumped or replaced).
   ponytail: exact size match only; a title sampling a sub-rect of a target, or
   one whose target hashes the same in guest memory after a sub-pixel change,
   reads guest memory / the last copy. */
static uint64_t g_hash_ns, g_hash_bytes;   /* perf diag: frame_tex's guest-byte hashing */
/* NV2A_VK_WT (xboxrecomp xbox_memory_layout.c, default off): a texture whose guest pages
   took no write since its hash is not hashed again; 2 = check mode (hash anyway, count
   skips that would have missed new bytes). Weak: a build without the toolkit has none. */
extern int xbox_WtOn(void) __attribute__((weak));
extern uint32_t xbox_WtProtect(uint32_t va, uint32_t len) __attribute__((weak));
extern uint32_t xbox_WtProtectEdges(uint32_t va, uint32_t len, uint32_t *pre, uint32_t *suf) __attribute__((weak));
extern int xbox_WtClean(uint32_t va, uint32_t len, uint32_t s) __attribute__((weak));
extern uint64_t g_wt_faults __attribute__((weak)), g_wt_protects __attribute__((weak)), g_wt_hotn __attribute__((weak));
static struct { int on; uint32_t giveup; uint64_t skips, chk, stale, ns, dirty, given;
                struct { uint32_t off, w, h, fmt, n; } top[8], hot[8]; } wt = { -1, 0, 0, 0, 0, 0, 0, 0, {{0}}, {{0}} };
static int wt_on(void)
{
    if (wt.on < 0) {
        const char *g = getenv("NV2A_VK_WT_GIVEUP");   /* dirties before a texture is hashed plain (default 0: never;
                                                           hot pages are refused by xbox_WtProtect instead) */
        wt.on = xbox_WtOn ? xbox_WtOn() : 0;
        if (g) wt.giveup = (uint32_t)strtoul(g, NULL, 10);
    }
    return wt.on;
}
static void wt_top(struct { uint32_t off, w, h, fmt, n; } *top, const Nv2aTexture *t)   /* diag: 8 most seen */
{
    int i, m = 0;
    for (i = 0; i < 8; i++) {
        if (top[i].n && top[i].off == t->offset && top[i].fmt == t->color) { top[i].n++; return; }
        if (top[i].n < top[m].n) m = i;
    }
    if (top[m].n <= 1) { top[m].off = t->offset; top[m].w = t->width; top[m].h = t->height; top[m].fmt = t->color; top[m].n = 1; }
}
static void wt_dirty(TexEnt *e, const Nv2aTexture *t)   /* diag: which textures get rewritten ([VK] wt top) */
{
    if (g.serial - e->wdframe > 120) e->wdirty = 0;   /* a new burst (loading, a pool refill): count from 0 */
    e->wdirty++; e->wdframe = g.serial; wt.dirty++;
    wt_top(wt.top, t);
}
static uint64_t wt_edge_hash(const Nv2aTexture *t, uint32_t hb, uint32_t pre, uint32_t suf, uint32_t palhot)
{
    uint64_t x = FNV_SEED;
    if (pre) x = fnv(x, guest(t->offset), pre);
    if (suf) x = fnv(x, guest(t->offset + hb - suf), suf);
    if (palhot) x = fnv(x, guest(t->palette), 256 * 4);
    return x;
}
static int wt_clean(const TexEnt *e, const Nv2aTexture *t, uint32_t hb)
{
    return e->wseq && e->hb == hb && e->pal == t->palette
        && xbox_WtClean(t->offset + e->wpre, hb - e->wpre - e->wsuf, e->wseq)
        && (!t->palette || e->wpalhot || xbox_WtClean(t->palette, 256 * 4, e->wseq))
        && (!(e->wpre | e->wsuf | e->wpalhot) || wt_edge_hash(t, hb, e->wpre, e->wsuf, e->wpalhot) == e->whh);
}
/* NV2A_VK_SYNC_SEG (vk_sync/vk_seg): sync() calls seen, held epochs landed; check mode re-hashes. */
static struct { uint32_t raw, pend, seen; int on, check; uint64_t bumps, rechk, stale; } ss = { 0, 0, 0, -1, -1, 0, 0, 0 };
/* NV2A_VK_SLOT_SPLIT (default on, =0 off): one slot per guest surface (address AND size), not per address.
   Final_Boss rain + turbo draw two scratch targets at 0x80588000 in one frame (droplets 256x128, heat haze
   256x256): one slot per address was remade twice a flip, each time a wait-idle writeback, vkDeviceWaitIdle
   and a 3840x2160 image create (owner log 12-17: [VK] stalls oneshot 300/150 flips, record draw 16 ms). */
static int slot_split(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NV2A_VK_SLOT_SPLIT"); on = !(e && e[0] == '0'); }
    return on;
}
static Slot *rtt_slot(const Nv2aTexture *t, int *rt)
{
    uint32_t bpp = t->color == 0x11 ? 2 : t->color == 0x12 || t->color == 0x1E ? 4 : 0;
    /* Swizzled 0x05/0x06/0x07 read a swizzled target of their size (RE re-blobs.md: the rain droplets pass
       0x17E670 renders the screen into a 256x128 swizzled scratch and samples it as 0x07; PS5 r67: it decoded
       stale guest memory, the round banded blobs in Final_Boss; the boost heat haze 0x8C881 does the same at
       256x256). A swizzled texture has no pitch (t->pitch is stale): the target's pitch must be w * bpp.
       NV2A_VK_SWZ_RTT=0: off. */
    static int swz_on = -1;
    if (swz_on < 0) { const char *e = getenv("NV2A_VK_SWZ_RTT"); swz_on = !(e && e[0] == '0'); }
    uint32_t sbpp = !swz_on ? 0 : t->color == 0x05 ? 2 : t->color == 0x06 || t->color == 0x07 ? 4 : 0;
    int i, sib = 0;
#define RTT_FITS(sl) (sbpp ? (sl)->surf.swizzled && (sl)->surf.width == t->width && (sl)->surf.height == t->height \
                             && (sl)->surf.bytes_per_pixel == sbpp && (sl)->surf.pitch == t->width * sbpp \
                           : (sl)->surf.width == t->width && (sl)->surf.height == t->height && (sl)->surf.pitch == t->pitch \
                             && (sl)->surf.bytes_per_pixel == bpp)
    *rt = 0;
    if (slot_split())                           /* another slot at this address fits: never sync the ones that don't */
        for (i = 0; i < SLOT_CAP; i++)
            if (g.slots[i].col.img && g.slots[i].surf.color_va == t->offset && &g.slots[i] != g.cur && RTT_FITS(&g.slots[i])) sib = 1;
    for (i = 0; i < SLOT_CAP; i++) {
        Slot *sl = &g.slots[i];
        if (!sl->col.img || sl->surf.color_va != t->offset) continue;
        *rt = 1;
#ifdef NV2A_VK_NEG_RTT
        (void)bpp; continue;                    /* test-only: always guest memory */
#endif
        {
            int fits = RTT_FITS(sl);
            int pend = defer_on() && sl->dirty;          /* deferred: guest memory is older than the target */
            if (sl == g.cur || (!fits && (!pend || sib))) continue;
            if (!defer_on() && sl->w == sl->surf.width && sl->h == sl->surf.height) continue;   /* old: scaled only */
            if (!surf_same(sl)) { if (pend) wd.cpuw++; sl->cpw++; continue; }   /* the CPU wrote it */
            if (fits) { sl->rtn++; return sl; }
            wb_sync(sl);                        /* pending, read another way: guest memory now */
        }
    }
    return NULL;
}
#undef RTT_FITS

/* RESWAIT (RECOMP_HLE_RESWAIT=1, cs_hle_hooks.c): D3D_BlockOnResource would wait for
   the fence of the last draw that read a texture before the title rewrites it. The hook
   copies the old bytes here instead and returns at once; draws recorded before the
   title's fence `fence` passes (the semaphore word at guest `semp`) read the snapshot.
   Guest thread registers, the thread owning g looks up; retired lazily once the fence
   passed. ponytail: 64 slots, linear scan, one mutex; a title pinning more waits as before
   (a refused pin is a real wait in the hook). RECOMP_HLE_RESWAIT_LOG=1: the first serves. */
#define PIN_CAP 64   /* PS5 r3: 8.8 pins a flip, the record thread 2 frames behind: 16 refused */
static struct { uint32_t addr, len, fence, semp, cap; uint8_t *bytes; } g_pin[PIN_CAP];
static _Atomic int g_pin_n;
static pthread_mutex_t g_pin_mx = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_pin_regs, g_pin_hits, g_pin_full;
static int pin_passed(int i)
{
    return (int32_t)(*(volatile uint32_t *)guest(g_pin[i].semp) - g_pin[i].fence) >= 0;
}
static void pin_retire_locked(void)   /* drop every pin whose fence the record thread passed */
{
    int i, n = 0;
    for (i = 0; i < PIN_CAP; i++)
        if (g_pin[i].len && pin_passed(i)) g_pin[i].len = 0;
        else if (g_pin[i].len) n++;
    atomic_store(&g_pin_n, n);
}
int nv2a_backend_vk_pin(uint32_t addr, uint32_t len, uint32_t fence, uint32_t semp)
{
    int i, k = -1;
    if (!len || len > (4u << 20)) return 0;
    pthread_mutex_lock(&g_pin_mx);
    pin_retire_locked();
    for (i = 0; i < PIN_CAP; i++) if (!g_pin[i].len) { k = i; break; }
    if (k < 0) { g_pin_full++; pthread_mutex_unlock(&g_pin_mx); return 0; }
    if (g_pin[k].cap < len) { free(g_pin[k].bytes); g_pin[k].bytes = (uint8_t *)malloc(len); g_pin[k].cap = g_pin[k].bytes ? len : 0; }
    if (!g_pin[k].bytes) { pthread_mutex_unlock(&g_pin_mx); return 0; }
    memcpy(g_pin[k].bytes, guest(addr), len);
    g_pin[k].addr = addr; g_pin[k].len = len; g_pin[k].fence = fence; g_pin[k].semp = semp;
    atomic_fetch_add(&g_pin_n, 1); g_pin_regs++;
    pthread_mutex_unlock(&g_pin_mx);
    return 1;
}
/* The snapshot t reads now: the oldest unpassed pin at its address, or NULL (guest memory). */
static const uint8_t *pin_src(const Nv2aTexture *t, size_t n)
{
    int i, best = -1;
    if (!atomic_load(&g_pin_n) || t->cube_stride || t->levels > 1) return NULL;
    pthread_mutex_lock(&g_pin_mx);
    pin_retire_locked();
    for (i = 0; i < PIN_CAP; i++)
        if (g_pin[i].len >= n && g_pin[i].addr == t->offset
            && (best < 0 || (int32_t)(g_pin[i].fence - g_pin[best].fence) < 0)) best = i;
    pthread_mutex_unlock(&g_pin_mx);
    if (best >= 0) {
        static int on = -1; static unsigned nl;
        g_pin_hits++;
        if (on < 0) { const char *e = getenv("RECOMP_HLE_RESWAIT_LOG"); on = e && atoi(e) > 0; }
        if (on && nl++ < 120)
            fprintf(stderr, "[RW] serve %#x %ux%u fmt %#x: pin fence %08X sem %08X epoch %u bytes %016llx\n", t->offset,
                    t->width, t->height, t->color, g_pin[best].fence, *(volatile uint32_t *)guest(g_pin[best].semp),
                    g.epoch, (unsigned long long)fnv(FNV_SEED, g_pin[best].bytes, n));
    }
    return best >= 0 ? g_pin[best].bytes : NULL;   /* slot stays until its fence passes: no reuse under us */
}
static void nv2a_backend_vk_pin_report(void)
{
    if (g_pin_regs || g_pin_full)
        fprintf(stderr, "[VK] pins/150 flips: %llu registered, %llu draws read a snapshot, %llu refused (table full)\n",
                (unsigned long long)g_pin_regs, (unsigned long long)g_pin_hits, (unsigned long long)g_pin_full);
    g_pin_regs = g_pin_hits = g_pin_full = 0;
}

/* t on the GPU, from the cache when its guest bytes still hash the same;
   NULL for no texture, an undecodable format or a full cache (the caller
   then draws untextured, as the CPU path does for a format it cannot read). */
/* frame_tex's direct-mapped index: slot -> g.tc index + 1; tcol: two live keys met in a slot. */
static uint16_t tix[4096];
static uint8_t tcol[4096];
static void tix_set(uint32_t k, const TexEnt *e)
{
    uint32_t j = (uint32_t)(e - g.tc);
    if (tix[k] && tix[k] - 1 != j) {
        const TexEnt *o = &g.tc[tix[k] - 1];
        if (o->t.img && o->off != ~0u) tcol[k] = 1;   /* another live texture keeps this slot's scan */
    }
    tix[k] = (uint16_t)(j + 1);
}

static int ft_kind;                     /* GPUPROF: frame_tex's last path (0 lookup, 1 depth, 2 hashed) */
static const TexEnt *frame_tex_body(const Nv2aTexture *t);
static const TexEnt *frame_tex(const Nv2aTexture *t)
{
    uint64_t t0 = pf_now();
    const TexEnt *e;
    ft_kind = 0;
    e = frame_tex_body(t);
    if (ft_kind) pf_acc(ft_kind == 1 ? PC_TZS : PC_TMISS, t0);
    return e;
}
static const TexEnt *frame_tex_body(const Nv2aTexture *t)
{
    TexEnt *e = NULL;
    Slot *sl;
    uint64_t h, bytes;
    uint32_t *argb = NULL, *px = NULL, iw = t ? t->width : 0, ih = t ? t->height : 0;
    size_t n;
    int i, ok, rt, own = 1, wc = 0;
    int32_t pkw = 0;
    uint32_t ws = 0, whb = 0;           /* NV2A_VK_WT: sequence before this hash, its length */
    uint32_t wpre = 0, wsuf = 0, wph = 0; uint64_t whh = 0;   /* NV2A_VK_WT: hot ends, hot palette, their hash */
    if (t && t->color >= 0x2A && t->color <= 0x31) {   /* a depth texture: a zeta surface's image */
        ft_kind = 1;
        for (i = 0; i < ZS_CAP; i++)
            if (g.zs[i].img && g.zs[i].va == t->offset && i != g.zcur) {
                if (!g.zs[i].ro) zs_layout(i, 1);
                g.zte[i].t.img = g.zs[i].img; g.zte[i].t.view = g.zs[i].dview;
                return &g.zte[i];
            }
        return NULL;                            /* not drawn (yet): the stage reads white */
    }
    if (!t || !t->width || !t->height || !(n = tex_src_bytes(t))) return NULL;
    const uint8_t *pin = pin_src(t, n);   /* RESWAIT: bytes from before the title's rewrite */
    /* A direct-mapped index in front of the 1024-entry scan (the scan was the record thread's top
       self-time, 4 stages x ~1000 draws a flip). Self-checking: a stale slot just misses.
       NV2A_VK_TEXIDX=0: scan only. */
    static int ti = -1;
    if (ti < 0) { const char *x = getenv("NV2A_VK_TEXIDX"); ti = !(x && x[0] == '0'); }
    uint32_t tk = ((t->offset >> 7) ^ (t->offset >> 19) ^ (t->color << 5) ^ t->width) & 4095u;
#define TC_MATCH(j) (g.tc[j].t.img && g.tc[j].off == t->offset && g.tc[j].fmt == t->color && g.tc[j].w == t->width \
            && g.tc[j].h == t->height && g.tc[j].pitch == t->pitch && g.tc[j].levels == t->levels)
    if (ti && tix[tk] && TC_MATCH(tix[tk] - 1)) e = &g.tc[tix[tk] - 1];
    /* every live entry is indexed at frame_tex's exits: an index miss is a cache miss unless two
       keys ever shared this slot (tcol) */
    for (i = 0; i < TEXC_CAP && !e && (!ti || tcol[tk]); i++)
        if (TC_MATCH(i)) e = &g.tc[i];
#undef TC_MATCH
    if (e && e->epoch == g.epoch && !pin) {     /* already verified this epoch (a pinned draw hashes its snapshot) */
        if (ss.check > 0 && !e->rtt && e->raw != ss.raw) {   /* NV2A_VK_SYNC_CHECK: would a per-sync epoch see new bytes? */
            uint64_t hc = fnv(FNV_SEED, guest(t->offset), t->cube_stride ? 5 * (size_t)t->cube_stride + n : n);
            if (t->palette) hc = fnv(hc, guest(t->palette), 256 * 4);
            ss.rechk++; e->raw = ss.raw;
            if (hc != e->hash && ++ss.stale <= 40)
                fprintf(stderr, "[VK] sync-seg stale texture %#x %ux%u fmt %#x (#%llu)\n", t->offset, t->width,
                        t->height, t->color, (unsigned long long)ss.stale);
        }
        goto hit;
    }
    g.st.tex_hashes++;
    ft_kind = 2;
    uint64_t mt = pf_now();
    sl = rtt_slot(t, &rt);
    pf_acc(PC_MRTT, mt);
    g_wb_rt_reads += rt;                        /* perf diag ([WB], finish_frame) */
    if (!sl) {   /* diag (blobs): a texture inside a render target but not taken from it reads guest memory */
        static unsigned ovl;
        int k;
        for (k = 0; k < SLOT_CAP && ovl < 60; k++) {
            const Slot *q = &g.slots[k];
            uint32_t a = q->surf.color_va, e = a + q->surf.pitch * q->surf.height;
            if (q->col.img && t->offset >= a && t->offset < e) {
                ovl++;
                fprintf(stderr, "[RTTX] tex %#x %ux%u fmt %#x pitch %u in target %#x %ux%u pitch %u bpp %u (+%#x)%s\n",
                        t->offset, t->width, t->height, t->color, t->pitch, a, q->surf.width, q->surf.height,
                        q->surf.pitch, q->surf.bytes_per_pixel, t->offset - a, q == g.cur ? " CURRENT" : "");
                break;
            }
        }
    }
    if (sl) { h = sl->ghash ^ (defer_on() ? sl->gen * 0x9E3779B97F4A7C15ull : 0); iw = sl->w; ih = sl->h; }
    else
#ifdef NV2A_VK_NEG_TEXHASH
    h = 0;                                      /* test-only: content ignored */
#else
    {   /* perf diag: texture re-hash cost per 150 flips ([VK] tex line): every sync() starts an epoch */
        uint64_t xbox_HostNowNs(void);
        uint64_t t0;
        size_t hb = t->cube_stride ? 5 * (size_t)t->cube_stride + n : n;
        if (wt_on() && !pin) {
            uint64_t w0 = xbox_HostNowNs();
            whb = (uint32_t)hb;
            wc = e && !e->rtt && wt_clean(e, t, whb);   /* no write since its hash: same bytes */
            if (wc && wt.on == 1) {
                wt.skips++; e->epoch = g.epoch; e->raw = ss.raw; wt.ns += xbox_HostNowNs() - w0; goto hit; }
            if (e && e->wseq && !wc) wt_dirty(e, t);
            if (e && wt.giveup && e->wdirty >= wt.giveup && g.serial - e->wdframe <= 300) wt.given++;   /* rewritten often:
                                                            faults cost more than the hash; tracked again 300 frames after the last write */
            else {
                if (e && wt.giveup && e->wdirty >= wt.giveup) e->wdirty = 0;   /* the burst ended: track again */
                if (xbox_WtProtectEdges) {               /* hot pages at the ends: compared by value (WT_EDGES) */
                    uint32_t pp, ps;
                    ws = xbox_WtProtectEdges(t->offset, whb, &wpre, &wsuf);
                    if (ws && t->palette && !xbox_WtProtectEdges(t->palette, 256 * 4, &pp, &ps)) wph = 1;
                    if (ws && (wpre | wsuf | wph)) whh = wt_edge_hash(t, whb, wpre, wsuf, wph);
                } else {
                ws = xbox_WtProtect(t->offset, whb);   /* before the hash: a later write faults */
                if (ws && t->palette && !xbox_WtProtect(t->palette, 256 * 4)) ws = 0;
                }
                if (!ws) wt_top(wt.hot, t);           /* over a hot page: hashed plain ([VK] wt ... | hot:) */
            }
            wt.ns += xbox_HostNowNs() - w0;
        }
        t0 = xbox_HostNowNs();
        h = fnv(FNV_SEED, pin ? pin : guest(t->offset), hb);   /* a cube: six faces */
        g_hash_ns += xbox_HostNowNs() - t0; g_hash_bytes += hb;
    }
    if (t->palette) h = fnv(h, guest(t->palette), 256 * 4);   /* P8: a new palette is a new texture */
#endif
    if (wc) { wt.chk++; if (h != e->hash && ++wt.stale <= 40)   /* NV2A_VK_WT=2: a skip would have been stale */
        fprintf(stderr, "[VK] wt stale texture %#x %ux%u fmt %#x (#%llu)\n", t->offset, t->width, t->height,
                t->color, (unsigned long long)wt.stale); }
    if (e && e->hash == h && e->rtt == (sl != NULL)) {
        e->epoch = g.epoch; e->raw = ss.raw; e->wseq = ws; e->pal = t->palette; e->hb = whb;
        e->wpre = wpre; e->wsuf = wsuf; e->wpalhot = wph; e->whh = whh; goto hit; }
    mt = pf_now();
    if (!sl)   /* same bytes seen before at this address (menu strings rewrite one texture
                  per string, every frame): take that image, no decode, PNG load or upload */
        for (i = 0; i < TEXC_CAP; i++) {
            TexEnt *r = &g.tc[i];
            if (r != e && r->t.img && !r->rtt && r->hash == h && r->fmt == t->color && r->w == t->width
                && r->h == t->height && r->pitch == t->pitch && r->levels == t->levels) {
                if (e) { e->off = ~0u; s_ret[0]++; }   /* retired; draws already recorded keep it */
                r->off = t->offset; r->epoch = g.epoch; r->raw = ss.raw; e = r;
                r->wseq = ws; r->pal = t->palette; r->hb = whb;
                r->wpre = wpre; r->wsuf = wsuf; r->wpalhot = wph; r->whh = whh;
                goto hit;
            }
        }
#ifndef NV2A_VK_NEG_MIDFRAME
    if (e && tc_busy(e)) { e->off = ~0u; e = NULL; s_ret[1]++; }   /* rewritten while in flight: draws already
                                                recorded keep the old image (retired, never matches; LRU frees it) */
#endif
    if (e && e->rep && !e->rtt && !sl) { e->off = ~0u; e = NULL; s_ret[2]++; }   /* a pack image's address now holds
                                                other bytes: keep the pack cached (retired; the same-bytes
                                                lookup above finds it when they come back) instead of
                                                overwriting it, so a texture pool alternating two packs
                                                does not decode a PNG every frame (hitch log 15001) */
    uint64_t tm0 = xbox_HostNowNs();             /* hitch log: decode + pack + upload */
    int torn_now = 0;                            /* bytes changed under the decode: never cache it */
    int bc = 0;
    uint64_t bcb = 0;
    PackEnt *bcpk = NULL;      /* bc == 2: a .bcx pack image (bcn levels) */
    uint32_t bcn = 0;
    /* A pack image ready: take it before decoding the guest bytes. PS5 r50: the slow windows of the autoplay
       mission are HD pack textures arriving (~110 MB uploads per 150 flips); each was CPU-decoded from guest
       memory first and the decode thrown away (hitch: decode 15.1 ms of 61 ms). NV2A_TEX_PACK_EARLY=0: decode first. */
    static int pkearly = -1;
    if (pkearly < 0) { const char *x = getenv("NV2A_TEX_PACK_EARLY"); pkearly = !(x && x[0] == '0'); }
    if (!sl && !t->cube_stride && !g.dump_dir && (bc_use(t, 0) || (pkearly && !rt && pk_on > 0))) {
        px = tex_png(t, h, NULL, &iw, &ih, &own, &pkw);   /* a pack ready: its pixels; else the blocks as they are */
        if (px && pk_hit && pk_hit->bc) { bc = 2; bcpk = pk_hit; argb = px; bcb = bcx_bytes(bcpk, &bcn); }   /* BC7 pack */
        else if (px) argb = px;
        /* its pack still decoding (pkw): this image lives only until the pack swaps in, so a single-level
           DXT goes up as BC blocks without mips instead of a CPU decode (PS5 r51: decode 21-29 ms of the
           54-94 ms mission-start hitches) */
        else if (bc_use(t, pkw != 0)) { bc = 1; bc_levels(t, &bcb); }
    }
    if (!sl && !bc && !argb) {
        /* A cube map is its six faces stacked (w x 6h, +X -X +Y -Y +Z -Z): the rc
           shader picks the face (nv2a_bk_rc.frag cube()). */
        uint32_t f, nf = t->cube_stride ? 6 : 1;
        size_t fpx = (size_t)t->width * t->height;
        argb = (uint32_t *)malloc(fpx * nf * 4);
        uint64_t td0 = xbox_HostNowNs();
        for (f = 0; argb && f < nf; f++) {
            Nv2aTexture ft = *t;
            ft.offset += f * t->cube_stride;
            nv2a_backend_decode_src(pin);        /* RESWAIT: NULL = guest memory */
            if (!nv2a_backend_decode_texture(&ft, argb + f * fpx)) { free(argb); argb = NULL; }
            nv2a_backend_decode_src(NULL);
        }
        hz.dec_ns += xbox_HostNowNs() - td0;
        if (!argb) return NULL;
        ih *= nf;
        {   /* diag: the guest rewrote it while we decoded (CPU not waiting for the GPU) */
            static unsigned torn;
            uint64_t th = h;
            if (!pin && !t->cube_stride) { th = fnv(FNV_SEED, guest(t->offset), n);
                        if (t->palette) th = fnv(th, guest(t->palette), 256 * 4); }   /* h has the palette too */
            if (th != h) { torn_now = 1; if (++torn <= 40)
                fprintf(stderr, "[VK] torn texture %#x %ux%u fmt %#x (#%u)\n", t->offset, t->width, t->height, t->color, torn); }
            if (t->color == 0x1D) {   /* a string texture with no visible texel */
                static unsigned blank;
                uint32_t k2 = 0;
                while (k2 < t->width * t->height && !(argb[k2] >> 24)) k2++;
                if (k2 == t->width * t->height && ++blank <= 40)
                    fprintf(stderr, "[VK] blank text texture %#x (#%u)\n", t->offset, blank);
            }
        }
        px = rt || t->cube_stride ? NULL : tex_png(t, h, argb, &iw, &ih, &own, &pkw);
        if (t->cube_stride && g.dump_dir) {   /* diag: NV2A_TEX_DUMP writes a cube as its six faces stacked (w x 6h) */
            Nv2aTexture ct = *t; uint32_t cw, chh; int co = 0; int32_t cpi = 0; uint32_t *cp;
            ct.height *= 6;
            cp = tex_png(&ct, h ^ 0xC0BEC0BEull, argb, &cw, &chh, &co, &cpi);
            if (cp && co) free(cp);
        }
        if (px && pk_hit && pk_hit->bc) { px = NULL; iw = t->width; ih = t->height; }   /* a BC7 pack is taken only by the early lookup above; tex_png set iw/ih to the pack's size (PS5 r64: SIGSEGV in tex_upload reading past argb) */
        if (px) { free(argb); argb = px; }
        {   /* NV2A_TEXT_HD (default 1; 0 = off): the game's one text surface (512x64 LIN_A4R4G4B4, XFONT
               glyphs drawn by the CPU) goes up at 4x with re-cut glyph edges (text_hd.h). Same layout, the
               coordinates are normalised by the guest size. Off in the classic look (exact texels). A new
               image only for new bytes: a repeated string is the same-bytes hit above. */
            static int thd = -1; static unsigned thn; static uint64_t thns;
            if (thd < 0) { const char *x = getenv("NV2A_TEXT_HD"); thd = !(x && x[0] == '0'); }
            if (thd && !px && !rt && !s_classic && t->color == 0x1D && t->width == 512 && t->height == 64) {
                uint64_t th0 = xbox_HostNowNs();
                uint32_t *hd = text_hd(argb, (int)t->width, (int)t->height);
                if (hd) {
                    free(argb); argb = px = hd; own = 1; iw = t->width * THD_S; ih = t->height * THD_S;
                    thns += xbox_HostNowNs() - th0;
                    if (++thn % 500 == 0)
                        fprintf(stderr, "[VK] text hd: %u strings, mean %.2f ms\n", thn, thns / 1e6 / thn);
                }
            }
        }
    }
    bytes = bc ? bcb : (uint64_t)iw * ih * 4;
    if (e && bc) { tc_free(e); e = NULL; }      /* BC images are made, never rewritten in place */
    /* rewritten in place: no recorded draw reads the old contents (a texture
       this frame used was retired above). A pack of another size (or none
       now) needs a new image. */
    if (e && (e->iw != iw || e->ih != ih || e->rtt != (sl != NULL))) { tc_free(e); e = NULL; }
    if (e) {
        uint64_t ct = pf_now();
        ok = sl ? rtt_copy(&e->t, sl->col.img, iw, ih) : tex_upload(&e->t, iw, ih, argb);
        pf_acc(PC_MCOPY, ct);
    } else {
        TexEnt *v;
        /* A render target sampled every frame (PS5 r29: the 2572x1446 main target, once a flip) was
           retired while in flight and a new image created each time: ~4.5 ms a flip of image
           creation on the record thread. Reuse a retired copy of the same size whose draws finished.
           NV2A_VK_RTT_REUSE=0: create as before. */
        static int rreuse = -1;
        if (rreuse < 0) { const char *x = getenv("NV2A_VK_RTT_REUSE"); rreuse = !(x && x[0] == '0'); }
        for (i = 0; sl && rreuse && i < TEXC_CAP; i++) {
            TexEnt *r = &g.tc[i];
            if (r->t.img && r->rtt && r->off == ~0u && r->iw == iw && r->ih == ih && r->fmt == t->color
                && !tc_busy(r)) { e = r; break; }
        }
        if (e) {
            if (pf.on > 0) pf.cpu[PC_NREUSE] += 1000000;
            uint64_t ct = pf_now();
            ok = rtt_copy(&e->t, sl->col.img, iw, ih);
            pf_acc(PC_MCOPY, ct);
            if (ok) { e->off = t->offset; e->w = t->width; e->h = t->height; e->pitch = t->pitch; e->levels = t->levels;
                      e->wdirty = 0; e->wdframe = 0; }
            else { tc_free(e); e = NULL; }
        } else {
        if (g.tc_bytes + bytes > g.tc_budget) fq_poll();   /* what finished submits used is free */
        while (g.tc_bytes + bytes > g.tc_budget && (v = tc_victim())) { tc_free(v); s_ret[7]++; }
        for (i = 0; i < TEXC_CAP && !e; i++)
            if (!g.tc[i].t.img) e = &g.tc[i];
        if (!e && (e = tc_victim())) { tc_free(e); s_ret[6]++; }
        uint64_t ct = pf_now();
        if (sl && pf.on > 0) pf.cpu[PC_NRTT] += 1000000;
        uint64_t tu0 = xbox_HostNowNs();
        ok = e && (bc == 2 ? bc_up(&e->t, VK_FORMAT_BC7_UNORM_BLOCK, iw, ih, bcn, 16, (const uint8_t *)argb)
                   : bc ? bc_create(&e->t, t, pin ? pin : guest(t->offset)) : tex_create(iw, ih, argb, &e->t, sl && t->color != 0x12));
        hz.up_ns += xbox_HostNowNs() - tu0;
        ct = pf_acc(PC_MCREATE, ct);
        ok = ok && (!sl || rtt_copy(&e->t, sl->col.img, iw, ih));
        pf_acc(PC_MCOPY, ct);
        if (e && !ok) tex_destroy(&e->t);
        if (ok) {                               /* ponytail: over budget when one frame needs more */
            e->off = t->offset; e->fmt = t->color; e->w = t->width; e->h = t->height;
            e->pitch = t->pitch; e->levels = t->levels; e->wdirty = 0; e->wdframe = 0;
            e->iw = iw; e->ih = ih;
            e->bytes = bc ? bytes : e->t.mips > 1 ? bytes + bytes / 3 : bytes;
            g.tc_bytes += e->bytes;
        } else if (!e && !g.warned_tex++) {
            fprintf(stderr, "[VKBE] texture cache full of this frame's textures; drawing untextured\n");
        }
        }
    }
    if (own) free(argb);
    hz.miss_ns += xbox_HostNowNs() - tm0; hz.miss_n++;
    if (!ok) return NULL;
    e->hash = h; e->epoch = g.epoch; e->raw = ss.raw; e->rep = px != NULL || sl; e->rtt = sl != NULL; e->pk = px ? 0 : pkw; e->pkb = 0;   /* px: the pack came ready during the decode */
    e->wseq = sl ? 0 : ws; e->pal = t->palette; e->hb = whb;
    e->wpre = wpre; e->wsuf = wsuf; e->wpalhot = wph; e->whh = whh;
    if (torn_now) { e->hash = 0; e->wseq = 0; }   /* decoded mid-write: redo it next lookup */
    if (!sl) { g.st.tex_uploads++; g.st.tex_upload_bytes += bytes; }   /* an rtt copy stays on the GPU */
    e->lru = ++g.tick; e->serial = g.serial; e->rsub = fq.nsub;
    if (ti) tix_set(tk, e);
    pf_acc(PC_MTAIL, mt);
    return e;
hit:
    g.st.tex_hits++;
    e->lru = ++g.tick; e->serial = g.serial; e->rsub = fq.nsub;
    if (pin) e->epoch = g.epoch - 1;   /* RESWAIT: a snapshot decode is not this epoch's guest bytes; the next
                                          unpinned draw (the title's rewrite, menu text) hashes again */
    if (ti) tix_set(tk, e);
    return e;
}

/* How a stage samples (BkPush.filt, BkRcUbo.sf) and with which sampler. */
static uint32_t tex_filt(const TexEnt *e) { return !s_classic && (g.filt || e->rep) ? g.aniso : 0; }
static VkSampler tex_samp(const Nv2aTexture *t)
{
    /* SET_TEXTURE_FILTER (header comment): MAG 1 BOX_LOD0 (point), else linear; MIN 1/3/5 box
       (point) at no mip / nearest level / between levels, 2/4/6 tent (linear) likewise, 7 conv. */
    uint32_t mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
    /* min/mag always LINEAR: the game's POINT (HUD gauges, radar, cubes) was 1:1 at 640x480; at 4K
       point magnification turns every texel into a block (owner: HUD looked pixelated on 404b).
       The mip mode still follows the game (NONE for point UI, LINEAR elsewhere). */
    int mg = 1, mn = 1, mp = min == 5 || min == 6 ? 2 : min == 3 || min == 4;
    (void)mag;
    if (g.filt != 2) { mg = mn = (int)g.filt; mp = 0; }   /* forced nearest (packs) / bilinear */
    return g.fsamp[mg][mn][mp][t->addr_u == 1 ? 0 : t->addr_u == 2 ? 1 : 2][t->addr_v == 1 ? 0 : t->addr_v == 2 ? 1 : 2];
}
/* The size coordinates are normalised by: the original's, so any pack lines up. */
static uint32_t norm_w(const Nv2aTexture *t, const TexEnt *e)
{
    (void)t; (void)e;
#ifdef NV2A_VK_NEG_PACKNORM
    return e->iw;                               /* test-only: texel/size_pack */
#else
    return t->width;
#endif
}
static uint32_t norm_h(const Nv2aTexture *t, const TexEnt *e)
{
    (void)t; (void)e;
#ifdef NV2A_VK_NEG_PACKNORM
    return e->ih;
#else
    return t->height;
#endif
}

/* The combiner variant's set: stage textures (NULL -> the white dummy, which
   reads white at any coordinate) and this draw's slot in the UBO arena. */
static VkDescriptorSet rc_set(const Nv2aBatch *b)
{
    const Nv2aTexture *st[4] = { b->texture, b->stage_texture[0], b->stage_texture[1], b->stage_texture[2] };
    VkDescriptorImageInfo ii[4];
    VkDescriptorBufferInfo bi;
    VkWriteDescriptorSet w[2];
    BkRcUbo *u = (BkRcUbo *)(g.umap + ((size_t)asl.cur * RC_CAP + g.nrc) * RC_SLOT);
    VkDescriptorSet s = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo ai; memset(&ai, 0, sizeof ai);
    int i;
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = g.dpool; ai.descriptorSetCount = 1; ai.pSetLayouts = &g.dsl_rc;
    uint64_t qt = pf_now();
    if (vkAllocateDescriptorSets(g.d.dev, &ai, &s) != VK_SUCCESS) return VK_NULL_HANDLE;
    qt = pf_acc(PC_SALLOC, qt);
    memset(u, 0, sizeof *u);
    u->cs = *b->combiner;
    {   /* NV2A_VK_STAGELOG=1 (diag, planes): each new stage program + dot mapping + texture set once,
           with texture hashes (the NV2A_TEX_DUMP / pack names) */
        static int on = -1, n; static uint64_t seen[256]; int on2;
        uint32_t sp = b->combiner->rc.stage_program, pd = b->combiner->pad; int k;
        uint64_t key = ((uint64_t)sp << 32) ^ pd, hh[4]; const TexEnt *ee[4] = {0};
        if (on < 0) on = getenv("NV2A_VK_STAGELOG") != NULL;
        if (on && !((sp >> 5) & 0x7FFF)) on2 = 0; else on2 = on;   /* stage 0 only (RT copies, plain draws): not logged, they filled the table */
        for (k = 0; on2 && k < 4; k++) { const TexEnt *e = st[k] ? frame_tex(st[k]) : NULL; ee[k] = e; hh[k] = e ? e->hash : 0; key = key * 31 + hh[k]; }
        for (k = 0; on2 && k < n && seen[k] != key; k++) ;
        if (on2 && k == n && n < 256) {
            seen[n++] = key;
            fprintf(stderr, "[STAGE] prog %#x (modes %u %u %u %u) map %#x |", sp, sp & 31, (sp >> 5) & 31, (sp >> 10) & 31, (sp >> 15) & 31, pd);
            for (k = 0; k < 4; k++)
                if (st[k]) fprintf(stderr, " t%d %016llx %ux%u fmt %#x%s img %ux%u", k, (unsigned long long)hh[k], st[k]->width, st[k]->height, st[k]->color, st[k]->cube_stride ? " cube" : "", ee[k] ? ee[k]->iw : 0, ee[k] ? ee[k]->ih : 0);
            fprintf(stderr, "\n");
        }
    }
    const TexEnt *tt[4];
    qt = pf_acc(PC_SUBO, qt);
    for (i = 0; i < 4; i++) tt[i] = frame_tex(st[i]);
    qt = pf_acc(PC_STEX, qt);
    for (i = 0; i < 4; i++) {
        const TexEnt *t = tt[i];
        int dz = t && t >= g.zte && t < g.zte + ZS_CAP;   /* a shadow map: compared, nearest */
        ii[i].sampler = t && !dz ? tex_samp(st[i]) : g.samp;
        ii[i].imageLayout = dz ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ii[i].imageView = t ? t->t.view : g.dummy.view;
        u->st[i][0] = t ? norm_w(st[i], t) : 1; u->st[i][1] = t ? norm_h(st[i], t) : 1;
        u->st[i][2] = t ? st[i]->addr_u : 0; u->st[i][3] = t ? st[i]->addr_v : 0;
        u->sf[i] = dz ? 0x80000000u | gfx_nocol_scale() : t ? tex_filt(t) : 0;
        if (st[i]) memcpy(u->bm[i], st[i]->bump, sizeof u->bm[i]);
    }
    bi.buffer = g.ubuf; bi.offset = ((VkDeviceSize)asl.cur * RC_CAP + g.nrc) * RC_SLOT; bi.range = sizeof(BkRcUbo);
    memset(w, 0, sizeof w);
    w[0].sType = w[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[0].dstSet = w[1].dstSet = s;
    w[0].descriptorCount = 4; w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w[0].pImageInfo = ii;
    w[1].dstBinding = 4; w[1].descriptorCount = 1; w[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w[1].pBufferInfo = &bi;
    qt = pf_acc(PC_SUBO, qt);
    vkUpdateDescriptorSets(g.d.dev, 2, w, 0, NULL);
    pf_acc(PC_SUPD, qt);
    g.nrc++;
    return s;
}

/* Window clip (Nv2aRenderState.wclip): one inclusive rect (all 8 slots alike,
   as D3D's single-rect SetScissors leaves them) is a scissor; anything else
   discards in the fragment shader against pc->wr. A split-screen view's scissor
   (view_rect) applies on top of either. */
static void wclip_apply(const Nv2aSurface *s, const Nv2aRenderState *rs, BkPush *pc)
{
    uint32_t mode = rs ? rs->wclip : 0, i, one = 1;
#ifdef NV2A_VK_NEG_WCLIP
    mode = 0;                                   /* test-only: window clip ignored */
#endif
    for (i = 0; mode && i < 8; i++) {
        const int32_t *r = rs->wclip_rect[i];
        pc->wr[i][0] = wc_edge(r[0], s->width, g.d.width) | wc_edge(r[2], s->width, g.d.width) << 16;
        pc->wr[i][1] = wc_edge(r[1], s->height, g.d.height) | wc_edge(r[3], s->height, g.d.height) << 16;
        one &= !memcmp(r, rs->wclip_rect[0], sizeof rs->wclip_rect[0]);
    }
    VkRect2D vr = view_rect(s);
    if (mode == 1 && one) {
        uint32_t x0 = pc->wr[0][0] & 0xFFFF, x1 = pc->wr[0][0] >> 16;
        uint32_t y0 = pc->wr[0][1] & 0xFFFF, y1 = pc->wr[0][1] >> 16;
        uint32_t vx = (uint32_t)vr.offset.x, vy = (uint32_t)vr.offset.y;
        if (x0 < vx) x0 = vx;
        if (y0 < vy) y0 = vy;
        if (x1 > vx + vr.extent.width) x1 = vx + vr.extent.width;
        if (y1 > vy + vr.extent.height) y1 = vy + vr.extent.height;
        VkRect2D sc = { { (int32_t)x0, (int32_t)y0 }, { x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0 } };
        vkCmdSetScissor(g.cmd, 0, 1, &sc);
        g.scissored = 1;
        mode = 0;
    } else if (g.scissored || s->clip_w) {
        vkCmdSetScissor(g.cmd, 0, 1, &vr);
        g.scissored = s->clip_w != 0;
    }
    pc->wmode = mode;
}

/* Record thread (NV2A_VK_RECORD_THREAD): a command runs after the walk moved on, so
   nv2a_vk_gfx.c reads the vertex constants as the walk saw them at that command. */
#include "nv2a_vsh_interp.h"
static const float (*s_csnap)[4];          /* NULL: the live ones (no record thread) */
static const float *bk_vsh_constant(uint32_t i)
{
    return s_csnap ? s_csnap[i < NV2A_VSH_CONSTANTS ? i : 0] : nv2a_vsh_constant(i);
}
/* ... and what it sets in the vertex unit (DRAWDIST's fog scale, the world outputs) the
   walk thread applies at its next segment or flip (rq_apply): the walk owns that state. */
static _Atomic uint64_t s_cs_pend;         /* 1 << 63 | index << 40 | comp << 32 | factor bits */
static _Atomic uint32_t s_cs_raw_bits, s_wo_pend;   /* raw at the last apply; 1 << 31 | world << 16 | light */
static float bk_set_const_scale(uint32_t i, uint32_t c, float f)
{
    uint32_t fb, rb;
    float raw;
    if (!s_csnap) return nv2a_vsh_set_const_scale(i, c, f);
    memcpy(&fb, &f, 4);
    atomic_store(&s_cs_pend, 1ull << 63 | (uint64_t)(i & 0xFFFFu) << 40 | (uint64_t)(c & 0xFFu) << 32 | fb);
    rb = atomic_load(&s_cs_raw_bits); memcpy(&raw, &rb, 4);
    return raw;                                 /* ponytail: one frame late */
}
static void bk_set_world_out(uint32_t light_c, uint32_t world_c)
{
    if (!s_csnap) { nv2a_vsh_set_world_out(light_c, world_c); return; }
    atomic_store(&s_wo_pend, 1u << 31 | (world_c & 0x7FFFu) << 16 | (light_c & 0xFFFFu));
}
static void rq_apply(void)                  /* walk thread */
{
    uint64_t p = atomic_exchange(&s_cs_pend, 0);
    uint32_t w = atomic_exchange(&s_wo_pend, 0), fb, rb;
    float f, raw;
    if (p) {
        fb = (uint32_t)p; memcpy(&f, &fb, 4);
        raw = nv2a_vsh_set_const_scale((uint32_t)(p >> 40) & 0xFFFFu, (uint32_t)(p >> 32) & 0xFFu, f);
        memcpy(&rb, &raw, 4); atomic_store(&s_cs_raw_bits, rb);
    }
    if (w) nv2a_vsh_set_world_out(w & 0xFFFFu, (w >> 16) & 0x7FFFu);
}
#define nv2a_vsh_constant bk_vsh_constant
#define nv2a_vsh_set_const_scale bk_set_const_scale
#define nv2a_vsh_set_world_out bk_set_world_out
#include "nv2a_vk_gfx.c"   /* modern graphics: phase6-render/MODERN-GFX.md */
#undef nv2a_vsh_constant
#undef nv2a_vsh_set_const_scale
#undef nv2a_vsh_set_world_out

/* ---- GPU vertex programs (gv; nv2a_backend.h Nv2aVshBatch) ---------------- */

static uint32_t vsh_bytes(const Nv2aVshBatch *v, uint32_t count)
{
    return 16u * (16u + 192u + v->nprog + (count + 3u) / 4u + v->nverts * v->nin);
}

static int vsh_up(void)
{
    VkPhysicalDeviceFeatures f;
    if (gv.state) return gv.state > 0;
    gv.state = -1;
    vkGetPhysicalDeviceFeatures(g.d.phys, &f);    /* nv2a_vk_device.c enables both when there */
    if (!f.shaderClipDistance || !f.depthClamp) {
        fprintf(stderr, "[VSH] GPU vertex programs off: no %s\n", f.shaderClipDistance ? "depth clamp" : "clip distances");
        return 0;
    }
    VkDescriptorSetLayoutBinding lb; memset(&lb, 0, sizeof lb);
    lb.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; lb.descriptorCount = 1; lb.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    VkDescriptorSetLayoutCreateInfo lci; memset(&lci, 0, sizeof lci);
    lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO; lci.bindingCount = 1; lci.pBindings = &lb;
    if (vkCreateDescriptorSetLayout(g.d.dev, &lci, NULL, &gv.dsl) != VK_SUCCESS) return 0;
    VkDescriptorSetLayout sl[2] = { g.dsl, gv.dsl };
    VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(BkPush) + 4 };
    VkPipelineLayoutCreateInfo plci; memset(&plci, 0, sizeof plci);
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 2; plci.pSetLayouts = sl; plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(g.d.dev, &plci, NULL, &gv.pl) != VK_SUCCESS) return 0;
    sl[0] = g.dsl_rc;
    if (vkCreatePipelineLayout(g.d.dev, &plci, NULL, &gv.pl_rc) != VK_SUCCESS) return 0;
    gv.vs = nv2a_vk_shader(&g.d, nv2a_bk_vsh_vert_spv, sizeof nv2a_bk_vsh_vert_spv);
    gv.vs_rc = nv2a_vk_shader(&g.d, nv2a_bk_vsh_rc_vert_spv, sizeof nv2a_bk_vsh_rc_vert_spv);
    gv.vs_lit = nv2a_vk_shader(&g.d, nv2a_bk_vsh_lit_vert_spv, sizeof nv2a_bk_vsh_lit_vert_spv);
    if (!gv.vs || !gv.vs_rc || !gv.vs_lit) return 0;
    if (nv2a_vk_buffer_create(&g.d, VSH_CAP, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1, &gv.buf, &gv.mem) != VK_SUCCESS
            || vkMapMemory(g.d.dev, gv.mem, 0, VK_WHOLE_SIZE, 0, (void **)&gv.map) != VK_SUCCESS) return 0;
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
    VkDescriptorPoolCreateInfo pi; memset(&pi, 0, sizeof pi);
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO; pi.maxSets = 1; pi.poolSizeCount = 1; pi.pPoolSizes = &ps;
    if (vkCreateDescriptorPool(g.d.dev, &pi, NULL, &gv.pool) != VK_SUCCESS) return 0;
    VkDescriptorSetAllocateInfo ai; memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = gv.pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &gv.dsl;
    if (vkAllocateDescriptorSets(g.d.dev, &ai, &gv.set) != VK_SUCCESS) return 0;
    VkDescriptorBufferInfo bi = { gv.buf, 0, VK_WHOLE_SIZE };
    VkWriteDescriptorSet w; memset(&w, 0, sizeof w);
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w.dstSet = gv.set; w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w.pBufferInfo = &bi;
    vkUpdateDescriptorSets(g.d.dev, 1, &w, 0, NULL);
    gv.state = 1;
    fprintf(stderr, "[VSH] GPU vertex programs on (RECOMP_VSH_GPU=0: off)\n");
    return 1;
}

/* Nv2aBackend.vsh_ok: not for an additive draw while DYNLIGHT is on (a light's
   screen box comes from CPU-made vertices, gfx_scene_due). */
static int vk_vsh_ok(uint32_t bytes, int additive)
{
    if (bytes > VSH_SL || !ensure_up() || !vsh_up()) return 0;
    return !(additive && gfx_on(NV2A_GFX_DYNLIGHT) > 0.0f);
}

/* The lit layout, once gfx_lit_up made the light set's layout: as gfx_pl_lit + set 2. */
static int vsh_lit_up(void)
{
    if (gv.pl_lit) return 1;
    VkDescriptorSetLayout sl[3] = { g.dsl_rc, gx.ldsl, gv.dsl };
    VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(BkPush) + 4 };
    VkPipelineLayoutCreateInfo plci; memset(&plci, 0, sizeof plci);
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 3; plci.pSetLayouts = sl; plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
    return vkCreatePipelineLayout(g.d.dev, &plci, NULL, &gv.pl_lit) == VK_SUCCESS;
}

/* This batch's block at gv.used (nv2a_vsh.glsl's layout).
   drawcost 12-17: flag 32 (NV2A_VK_VSHFAST=0: off) reads c[] without A0 as one scalar load; it was a
   vector load waited on at once for every c[] read (A0 is per vertex), so a one-wave draw paid ~4 us of
   serial load latency. 128 (NV2A_VK_VSHDIAG=1, diagnostic only): the program does not run. */
static void vsh_block(const Nv2aVshBatch *v, uint32_t count, int rc)
{
    uint32_t (*d)[4] = (uint32_t (*)[4])(gv.map + asl.cur * VSH_SL + gv.used);
    uint32_t io = 208u + v->nprog, ino = io + (count + 3u) / 4u;
    static uint32_t vf = ~0u;
    if (vf == ~0u) {
        const char *f = getenv("NV2A_VK_VSHFAST"), *x = getenv("NV2A_VK_VSHDIAG");
        vf = (f && f[0] == '0' ? 0u : 32u) | (x && x[0] == '1' ? 128u : 0u);
        fprintf(stderr, "[VSH] fast c[] reads %s%s\n", vf & 32u ? "on" : "off (NV2A_VK_VSHFAST=0)",
                vf & 128u ? ", DIAG: programs skipped" : "");
    }
    memset(d, 0, 16 * 16);
    d[0][0] = v->nin; d[0][1] = v->nprog; d[0][3] = v->fog_mode;
    d[0][2] = (rc ? 1u : 0u) | (v->near_z ? 2u : 0u) | (v->fog_enable ? 4u : 0u)
            | (v->world == 1 ? 8u : v->world == 2 ? 16u : 0u) | vf;
    d[2][3] = v->world_c;
    memcpy(&d[1][0], v->aa, 8); memcpy(&d[1][2], &v->near_off, 4); memcpy(&d[1][3], &v->fog[0], 4);
    memcpy(&d[2][0], &v->fog[1], 4); d[2][1] = io; d[2][2] = ino;
    memcpy(d[3], v->slot, 16); memcpy(d[4], v->tsc, 32);
    memcpy(&d[6][0], &v->far_z, 4);   /* far clip z, 0 = none (nv2a_vsh.glsl vsh_post) */
    memcpy(d[16], v->c, 192 * 16);
    memcpy(d[208], v->prog, (size_t)v->nprog * 16);
    memcpy(d[io], v->idx, (size_t)count * 4);
    if (v->gather) nv2a_gather_run(v->gather, v->nin, 0, v->nverts, (float *)d[ino]);   /* RECOMP_GATHER_DEFER */
    else memcpy(d[ino], v->in, (size_t)v->nverts * v->nin * 16);
}

static void vk_draw_body(const Nv2aSurface *s, const Nv2aBatch *b)
{
    {   /* diag: NV2A_VK_NO_ZSHADOW=1 skips the game's shadow-receiver redraws (shadow compare on) */
        static int nz = -1;
        if (nz < 0) { const char *e = getenv("NV2A_VK_NO_ZSHADOW"); nz = e && e[0] == '1'; }
        if (nz && b->combiner && (b->combiner->pad >> 24 & 7u)) return;
    }
    BkPush pc;
    VkDescriptorSet set;
    VkDeviceSize off;
    VkPipeline pipe;
    const Nv2aRenderState *rs = b->state;
    const Nv2aVshBatch *v = b->vsh;
    int rc = b->combiner && (b->extra || v);
    uint32_t vbytes = v ? vsh_bytes(v, b->count) : 0;
    /* A GPU batch has no CPU-made vertices: nv2a_vk_gfx.c's per-batch looks
       (gfx_scene_due, gfx_lit: vertex 0's normal and position) see one probe. */
    static const Nv2aVertex zv;
    Nv2aBatch pb;
    const Nv2aBatch *gb = b;
    if (v) { pb = *b; pb.count = 1; pb.vertices = &zv; pb.extra = &v->probe; gb = &pb; }

    uint64_t pt = pf_now();
    if (!b->count || !ensure_up() || !ensure_target(s)) return;
    pt = pf_acc(PC_TARGET, pt);
    if (v && rs && rs->blend_enable && rs->blend_dst == 1u && gfx_on(NV2A_GFX_DYNLIGHT) > 0.0f)
        return;                                 /* turned on since vsh_ok: the light needs vertices */
    if (gfx_scene_due(s, gb)) gfx_scene_post();   /* nv2a_vk_gfx.c: scene effects, before the HUD */
    s_fill_drawn_va = s->color_va;
    /* A full per-frame arena (combiner UBOs, descriptor sets, vertices):
       submit what is recorded and go on in the same target. Was: the rest of
       the frame drew without combiners / untextured / not at all, which in
       Crimson Skies' missions (~850 draws a frame, 512 allowed) lost the sea. */
    if ((rc && g.nrc >= RC_CAP) || g.ndraw >= TEX_CAP
        || (v ? gv.used + vbytes > VSH_SL : g.vused + b->count > VTX_SL))
        asl_next();                             /* the slice is full: the next one (arena slices) */
    if (rc && g.nrc >= RC_CAP) {
        if (!g.warned_rc++) fprintf(stderr, "[VKBE] frame combiner limit reached; drawing without\n");
        rc = 0;
    }
    if (rc && gfx_lit(gb) && (!v || vsh_lit_up())) rc = 2;   /* nv2a_vk_gfx.c: per-pixel lighting */
    pt = pf_now();
    if (!(pipe = pipeline_for(rs, rc + (v ? 4 : 0), b->combiner))) return;
    pt = pf_acc(PC_PIPE, pt);
    if (!bind_zeta(rs)) return;
    begin_frame();
    g.ndraw++;
    pf.draws++;
    if (v) {
        if (gv.used + vbytes > VSH_SL) return;   /* not after asl_next: cannot happen, vsh_ok bounds a block */
        vsh_block(v, b->count, rc);
    }
    else {
    if (g.vused + b->count > VTX_SL) {
        if (!g.warned_vtx++) fprintf(stderr, "[VKBE] frame vertex arena full; batch dropped\n");
        return;
    }
    memcpy(g.vmap + ((size_t)asl.cur * VTX_SL + g.vused) * VTX_STRIDE, b->vertices, (size_t)b->count * VTX_STRIDE);
    if (rc) memcpy(g.xmap + ((size_t)asl.cur * VTX_SL + g.vused) * XTR_STRIDE, b->extra, (size_t)b->count * XTR_STRIDE);
    }

    pt = pf_acc(PC_VTX, pt);
    memset(&pc, 0, sizeof pc);
    pc.surf[0] = (float)s->width; pc.surf[1] = (float)s->height;
    set = g.dummy_set;
    if (rc) {
        if (!(set = rc_set(b))) return;
    } else if (b->texture) {                /* an undecodable format draws untextured, as the CPU path does */
        const TexEnt *bt = frame_tex(b->texture);
        VkDescriptorSet ts = bt ? tex_set(g.dpool, &bt->t, tex_samp(b->texture)) : VK_NULL_HANDLE;
        if (bt && !ts && !g.warned_tex++)
            fprintf(stderr, "[VKBE] frame textured-draw limit reached; drawing untextured\n");
        if (ts) {
            set = ts;
            pc.textured = 1; pc.addr_u = b->texture->addr_u; pc.addr_v = b->texture->addr_v;
            pc.tex_w = norm_w(b->texture, bt); pc.tex_h = norm_h(b->texture, bt);
            pc.filt = tex_filt(bt);
        }
    }
    if (rs && rs->alpha_test_enable) {
        pc.alpha_func = rs->alpha_func ? rs->alpha_func : 0x207u;   /* 0 means "off" to the shader */
#ifdef NV2A_VK_NEG_ALPHA
        if (pc.alpha_func == 0x204u) pc.alpha_func = 0x201u;       /* test-only: GREATER -> LESS */
#endif
        pc.alpha_ref = rs->alpha_ref;
    }
    pt = pf_acc(PC_SET, pt);
    wclip_apply(s, rs, &pc);
    /* drawcost 12-17: blend constants and stencil words are set only when they change (context
       registers: a write each draw can start a new GPU context). Every bind after g.bound was reset
       (new command buffer, gfx pipelines) sets them again. NV2A_VK_DYNSKIP=0: every draw. */
    static int dskip = -1;
    static uint32_t dlast[6];
    if (dskip < 0) { const char *x = getenv("NV2A_VK_DYNSKIP"); dskip = !(x && x[0] == '0'); }
    if (pipe != g.bound) {
        if (!g.bound) dlast[3] = 0;             /* bit 31 of [3]: dlast holds the live values */
        vkCmdBindPipeline(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        g.bound = pipe;
    }
    {
        float pf = rs && rs->poly_fill ? rs->poly_factor : 0.0f, pu = rs && rs->poly_fill ? rs->poly_units : 0.0f;
        int sg = rs && rs->stencil_enable;      /* off: pipe_key's drawn-pixel mark, ref 1 */
        uint32_t dn[6] = { rs ? rs->blend_color : 0, sg ? rs->stencil_func_mask & 0xFFu : 0xFFu,
                           sg ? rs->stencil_write_mask & 0xFFu : 0xFFu, (sg ? rs->stencil_ref & 0xFFu : 1u) | 1u << 31, 0, 0 };
        memcpy(&dn[4], &pf, 4); memcpy(&dn[5], &pu, 4);
        if (!dskip || memcmp(dn, dlast, sizeof dn)) {
            const float bc[4] = { (float)((dn[0] >> 16) & 0xFF) / 255.0f, (float)((dn[0] >> 8) & 0xFF) / 255.0f,
                                  (float)(dn[0] & 0xFF) / 255.0f, (float)(dn[0] >> 24) / 255.0f };
            vkCmdSetBlendConstants(g.cmd, bc);
            vkCmdSetStencilCompareMask(g.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, dn[1]);
            vkCmdSetStencilWriteMask(g.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, dn[2]);
            vkCmdSetStencilReference(g.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, dn[3] & 0xFFu);
            if (zbias_on()) vkCmdSetDepthBias(g.cmd, pu, 0.0f, pf);   /* re-flicker.md: decals z-fought the walls */
            memcpy(dlast, dn, sizeof dn);
        }
    }
    if (v) {                                    /* set 1 + the block's place; no vertex buffers */
        VkPipelineLayout L = rc == 2 ? gv.pl_lit : rc ? gv.pl_rc : gv.pl;
        uint32_t vbase = (asl.cur * VSH_SL + gv.used) / 16u;
        vkCmdBindDescriptorSets(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, L, 0, 1, &set, 0, NULL);
        if (rc == 2) {
            if (gx.u_serial != g.serial + 1) gfx_uput();   /* the slice moved on since gfx_lit */
            vkCmdBindDescriptorSets(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, L, 1, 1, &gx.lset, 1, &gx.ucur);
        }
        vkCmdBindDescriptorSets(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, L, rc == 2 ? 2 : 1, 1, &gv.set, 0, NULL);
        vkCmdPushConstants(g.cmd, L, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
        vkCmdPushConstants(g.cmd, L, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           sizeof(BkPush), 4, &vbase);
        pd_pre(b, rc, 1); vkCmdDraw(g.cmd, b->count, 1, 0, 0); pd_post();   /* GPUPROF=2 */
        gv.used += vbytes;
        return;
    }
    off = ((VkDeviceSize)asl.cur * VTX_SL + g.vused) * VTX_STRIDE;
    vkCmdBindDescriptorSets(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, rc ? g.pl_rc : g.pl, 0, 1, &set, 0, NULL);
    if (rc == 2) gfx_lit_bind();
    vkCmdBindVertexBuffers(g.cmd, 0, 1, &g.vbuf, &off);
    if (rc) {
        VkDeviceSize xoff = ((VkDeviceSize)asl.cur * VTX_SL + g.vused) * XTR_STRIDE;
        vkCmdBindVertexBuffers(g.cmd, 1, 1, &g.xbuf, &xoff);
    }
    vkCmdPushConstants(g.cmd, rc ? g.pl_rc : g.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof pc, &pc);
    pd_pre(b, rc, 0); vkCmdDraw(g.cmd, b->count, 1, 0, 0); pd_post();
    g.vused += b->count;
}
static void vk_draw(const Nv2aSurface *s, const Nv2aBatch *b)   /* GPUPROF: the record thread's CPU per draw */
{
    uint64_t t0 = pf_now();
    vk_draw_body(s, b);
    if (t0) { pf_acc(PC_DRAW, t0); pf.cdraws++; }
}

static _Atomic int s_fit = -1;              /* -1: leave p->fit alone */
static _Atomic uint64_t s_resize;           /* w << 32 | h, 0 = none */

/* NV2A_HI_DUMP=<prefix>: every NV2A_HI_DUMP_EVERY-th flip (default 30), from flip NV2A_HI_DUMP_FROM, the target at the
   internal resolution as <prefix>NNNNN.png (RECOMP_FB_DUMP reads guest memory: guest size).
   ponytail: synchronous readback + PNG on the poll thread, a stall per shot. */
static void hi_shot(void)
{
    static const char *pre; static uint32_t every, from, n, seq; static int init;
    static VkBuffer b; static VkDeviceMemory m; static VkDeviceSize bsz;   /* one readback buffer, kept (bounded) */
    VkBufferImageCopy r; VkBufferMemoryBarrier hb;
    VkCommandBuffer c; uint8_t *p; uint32_t w = g.d.width, h = g.d.height, i;
    char path[1024];
    if (!init) {
        const char *e = getenv("NV2A_HI_DUMP_EVERY");
        init = 1; pre = getenv("NV2A_HI_DUMP"); every = e ? (uint32_t)strtoul(e, NULL, 10) : 30;
        if ((e = getenv("NV2A_HI_DUMP_FROM"))) from = (uint32_t)strtoul(e, NULL, 10);   /* first flip to dump */
        if (!every) every = 1;
    }
    {   /* RECOMP_FRAME_TRACE=eye (diag): the traced frame and the next, whatever EVERY/FROM say */
        extern int g_ftrace_dump __attribute__((weak));
        int force = &g_ftrace_dump && g_ftrace_dump > 0;
        if (force && pre && g.up && g.d.ready && !g.rec) { g_ftrace_dump--; ++n; goto shoot; }
    }
    if (!pre || !g.up || !g.d.ready || g.rec || ++n < from || n % every) return;
shoot:
    if (b && bsz < (VkDeviceSize)w * h * 4) { vkDestroyBuffer(g.d.dev, b, NULL); vkFreeMemory(g.d.dev, m, NULL); b = VK_NULL_HANDLE; }
    if (!b) {
        bsz = (VkDeviceSize)w * h * 4;
        if (nv2a_vk_buffer_create(&g.d, bsz, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &b, &m) != VK_SUCCESS) { b = VK_NULL_HANDLE; return; }
    }
    memset(&r, 0, sizeof r); memset(&hb, 0, sizeof hb);
    r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; r.imageSubresource.layerCount = 1;
    r.imageExtent.width = w; r.imageExtent.height = h; r.imageExtent.depth = 1;
    hb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    hb.srcQueueFamilyIndex = hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; hb.buffer = b; hb.size = VK_WHOLE_SIZE;
    c = oneshot_begin();
    vkCmdCopyImageToBuffer(c, g.d.color_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, 1, &r);
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &hb, 0, NULL);
    oneshot_end(c);
    if (vkMapMemory(g.d.dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&p) == VK_SUCCESS) {
        for (i = 0; i < w * h; i++) {           /* B G R A -> R G B, opaque */
            uint8_t t = p[4 * i]; p[4 * i] = p[4 * i + 2]; p[4 * i + 2] = t; p[4 * i + 3] = 255;
        }
        snprintf(path, sizeof path, "%s%05u.png", pre, seq++);
        stbi_write_png(path, (int)w, (int)h, 4, p, (int)w * 4);
        vkUnmapMemory(g.d.dev, m);
    }
}

#ifdef CS_OVERLAY
#include "overlay/overlay_game.h"
double ov_clock(void);   /* overlay/overlay_ui.c */
static double s_present_t;
#endif

/* NV2A_PRESENT_DUMP=<prefix>: every NV2A_PRESENT_DUMP_EVERY-th present (default 30) the
   presented image, settings menu included, as <prefix>NNNNN.png. Tests: waits for the GPU. */
static VkResult present(VkImage img, uint32_t w, uint32_t h)
{
    static const char *pre; static uint32_t every, n, seq; static int init;
    VkBuffer b; VkDeviceMemory m; VkResult r; uint8_t *px;
    uint32_t pw = g.p->extent.width, ph = g.p->extent.height, i;
    char path[1024];
#ifdef CS_OVERLAY
    s_present_t = ov_clock();
#endif
    if (!init) {
        const char *e = getenv("NV2A_PRESENT_DUMP_EVERY");
        init = 1; pre = getenv("NV2A_PRESENT_DUMP"); every = e ? (uint32_t)strtoul(e, NULL, 10) : 30;
        if (!every) every = 1;
    }
    if (!pre || g.p_rb || ++n % every
        || nv2a_vk_buffer_create(&g.d, (VkDeviceSize)pw * ph * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &b, &m) != VK_SUCCESS)
        return nv2a_vk_present_frame(g.p, img, w, h, g.p_rb);
    r = nv2a_vk_present_frame(g.p, img, w, h, b);
    vkWaitForFences(g.d.dev, 1, &g.p->fence, VK_TRUE, UINT64_MAX);
    if (vkMapMemory(g.d.dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&px) == VK_SUCCESS) {
        int bgra = g.p->format == VK_FORMAT_B8G8R8A8_UNORM || g.p->format == VK_FORMAT_B8G8R8A8_SRGB;
        for (i = 0; i < pw * ph; i++) {
            if (bgra) { uint8_t t = px[4 * i]; px[4 * i] = px[4 * i + 2]; px[4 * i + 2] = t; }
            px[4 * i + 3] = 255;
        }
        snprintf(path, sizeof path, "%s%05u.png", pre, seq++);
        stbi_write_png(path, (int)pw, (int)ph, 4, px, (int)pw * 4);
        vkUnmapMemory(g.d.dev, m);
    }
    vkDestroyBuffer(g.d.dev, b, NULL); vkFreeMemory(g.d.dev, m, NULL);
    return r;
}

/* Once per ack-thread tick (nv2a_pb_exec_flip_poll), outside any walk: the settings
   menu's input, and while it is open the last frame again at ~60 Hz (the guest is
   paused and flips nothing). Same thread as every walk, flip and mid-frame submit, so
   it never shares the queue or the present fence with them. A frame may be open (the
   guest paused mid-frame): its commands are recorded, not submitted, so the image on
   the GPU is still the last flipped frame.
   ponytail: after a mid-frame arena flush it holds part of the next frame; the menu
   sits over that part-frame (blurred) until the guest resumes. */
static void vk_idle(void)
{
#ifdef CS_OVERLAY
    ov_game_tick();
    if (!ov_game_wants_frames() || !g.p || !g.up || !g.d.ready || !g.d.color_img) return;
    if (ov_clock() - s_present_t < 1.0 / 60) return;
    present(g.d.color_img, g.d.width, g.d.height);
#endif
}

/* NV2A_VK_WB_DEFER=3: no writeback and no wait at the flip either (the front
   buffer stays GPU-only too; the frame's arenas reset when one fills, SOFT_CAP
   submits bound how far the CPU runs ahead). Not with the effects that read GPU
   results back at the flip or rewrite a descriptor set every frame. */
static int flip_nowait(void)
{
    return defer_on() == 3 && !gfx_depth_fx() && gfx_on(NV2A_GFX_AMBIENT) <= 0.0f && !gx.shot;
}

static int ft_cmp(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return (x > y) - (x < y); }
/* Hitch log, at each flip: this frame's time (flip to flip) and its causes. */
static uint64_t rq_busy_now(void), rq_depth(void);   /* record thread: busy ns so far, queued bytes */
static void hitch_frame(void)
{
    static int lim = -1;
    static uint64_t last, wait0, up0, upb0, rn0, rns0, rb0, rw0, nfl, wk0, rb_0, s0[ST_N];
    uint64_t wk = &g_nv2a_walk_ns ? g_nv2a_walk_ns : 0;
    static uint32_t ft[150], nft, nh;
    uint64_t now = xbox_HostNowNs(), dt = now - last;
    uint64_t rn = &g_hitch_read_n ? g_hitch_read_n : 0, rns = &g_hitch_read_ns ? g_hitch_read_ns : 0;
    uint64_t rb = &g_hitch_read_b ? g_hitch_read_b : 0, rw = &g_hitch_rewait_n ? g_hitch_rewait_n : 0;
    if (lim < 0) { const char *e = getenv("RECOMP_HITCH_MS"); lim = e ? atoi(e) : 50; }
    if (!lim) return;
    if (last && ++nfl > 3) {
        if (dt >= (uint64_t)lim * 1000000u)
            fprintf(stderr, "[HITCH] flip %llu: %.1f ms | tex miss %llu %.1f ms (decode %.1f, upload %.1f, pack png %llu %.1f ms), up %llu %llu KB,"
                    " freed %llu %llu KB | pipes %llu %.1f ms flush %llu | gpu wait %.1f ms | reads %llu %llu KB %.1f ms,"
                    " fence rewaits %llu | nv2a walk %.1f ms (rest: guest)\n", (unsigned long long)nfl, dt / 1e6,
                    (unsigned long long)hz.miss_n, hz.miss_ns / 1e6, hz.dec_ns / 1e6, hz.up_ns / 1e6, (unsigned long long)hz.pack_n, hz.pack_ns / 1e6,
                    (unsigned long long)(g.st.tex_uploads - up0), (unsigned long long)((g.st.tex_upload_bytes - upb0) >> 10),
                    (unsigned long long)hz.free_n, (unsigned long long)(hz.free_b >> 10),
                    (unsigned long long)hz.pipe_n, hz.pipe_ns / 1e6, (unsigned long long)hz.pipe_flush,
                    (g_vk_wait_ns - wait0) / 1e6, (unsigned long long)(rn - rn0), (unsigned long long)((rb - rb0) >> 10),
                    (rns - rns0) / 1e6, (unsigned long long)(rw - rw0), (wk - wk0) / 1e6);
        if (dt >= (uint64_t)lim * 1000000u) {   /* the record thread's frame: busy, queue left, stalls by kind */
            char sb[256]; int k, o = 0; uint64_t tot = 0;
            for (k = 0; k < ST_N; k++) if (st_ns[k] - s0[k] >= 100000u) {
                tot += st_ns[k] - s0[k];
                o += snprintf(sb + o, sizeof sb - (size_t)o, " %s %.1f", st_name[k], (st_ns[k] - s0[k]) / 1e6);
                if (o >= (int)sizeof sb) { o = (int)sizeof sb - 1; break; }
            }
            sb[o] = 0;
            fprintf(stderr, "[HITCH]   flip %llu record: busy %.1f ms, queued %llu KB at flip | stalls %.1f ms:%s\n",
                    (unsigned long long)nfl, (rq_busy_now() - rb_0) / 1e6, (unsigned long long)(rq_depth() >> 10),
                    tot / 1e6, o ? sb : " none");
        }
        nh += dt >= (uint64_t)lim * 1000000u;
        ft[nft++] = (uint32_t)(dt / 1000u);
        if (nft == 150) {
            uint64_t cb[4] = {0}; unsigned cn[4] = {0}; int i;   /* cache: plain, pack, rtt, retired */
            for (i = 0; i < TEXC_CAP; i++) if (g.tc[i].t.img) {
                int k = g.tc[i].off == ~0u ? 3 : g.tc[i].rtt ? 2 : g.tc[i].rep ? 1 : 0;
                cb[k] += g.tc[i].bytes; cn[k]++;
            }
            qsort(ft, nft, sizeof ft[0], ft_cmp);
            fprintf(stderr, "[FT] 150 flips: p50 %.1f p95 %.1f p99 %.1f max %.1f ms, %u over %d ms | tex cache %llu/%llu MB:"
                    " plain %u %llu, pack %u %llu, rtt %u %llu, retired %u %llu MB\n",
                    ft[74] / 1e3, ft[142] / 1e3, ft[148] / 1e3, ft[149] / 1e3, nh, lim,
                    (unsigned long long)(g.tc_bytes >> 20), (unsigned long long)(g.tc_budget >> 20),
                    cn[0], (unsigned long long)(cb[0] >> 20), cn[1], (unsigned long long)(cb[1] >> 20),
                    cn[2], (unsigned long long)(cb[2] >> 20), cn[3], (unsigned long long)(cb[3] >> 20));
            {   unsigned dn = 0; uint64_t dbb = 0;   /* dead: retired with hash 0 (pk_flip busy), never matched again */
                for (i = 0; i < TEXC_CAP; i++) if (g.tc[i].t.img && g.tc[i].off == ~0u && !g.tc[i].hash) { dn++; dbb += g.tc[i].bytes; }
                fprintf(stderr, "[FT] retires: same-bytes %u, busy rewrite %u, pack rewrite %u, pk busy %u, pk free %u; pack decodes queued %u; evicted slot-full %u over-budget %u; dead %u %llu MB\n",
                        s_ret[0], s_ret[1], s_ret[2], s_ret[3], s_ret[4], s_ret[5], s_ret[6], s_ret[7], dn, (unsigned long long)(dbb >> 20));
                memset(s_ret, 0, sizeof s_ret); }
            nft = nh = 0;
        }
    }
    memset(&hz, 0, sizeof hz);
    last = now; wait0 = g_vk_wait_ns; up0 = g.st.tex_uploads; upb0 = g.st.tex_upload_bytes;
    rn0 = rn; rns0 = rns; rb0 = rb; rw0 = rw; wk0 = wk;
    rb_0 = rq_busy_now(); memcpy(s0, st_ns, sizeof s0);
}

static void rq_report(void);   /* record thread stats, with the [VK] tex line */
static void vk_flip(void)
{
    hitch_frame();
    uint32_t w, h;
    uint64_t rs;
    VkImage img;
    int fit;
    if (flip_nowait()) {
        /* NV2A_VK_D3_WAIT=1 (diag, wb-20261207): mode 3 with the GPU caught up at every
           flip (no writeback, no epoch change): tells a cross-submit GPU hazard from a
           CPU-side stale state when the console shows what the Mac does not. */
        static int d3w = -1;
        if (d3w < 0) { const char *e = getenv("NV2A_VK_D3_WAIT"); d3w = e && e[0] == '1'; }
        soft_finish();
        if (d3w && fq.sseq > fq.sdone) fq_wait(fq.sseq, ST_FINISH);
    } else finish_frame(0);   /* present_sync, when registered, already wrote the frame back */
    pk_flip();
    gfx_flip();
    if (g.d.dev) classic_apply();
    g.epoch++;          /* a new frame: textures are re-hashed on first use */
    fq_poll();          /* which submits finished: their textures update in place / evict (frame_tex) */
    static int reap = -1;   /* NV2A_VK_RTT_REAP=0: the old way (freed only when over the texture budget) */
    if (reap < 0) reap = !(getenv("NV2A_VK_RTT_REAP") && getenv("NV2A_VK_RTT_REAP")[0] == '0');
    static uint64_t s_rttfree;   /* [WB] 150 flips: rtt copies reaped */
    for (int i = 0; reap && i < TEXC_CAP; i++)   /* a retired rtt copy (frame_tex: rewritten while in flight) or an
                                            original pk_flip swapped out while busy (hash 0) never matches again: free it
                                            once its submit is done (pkfix 2026-12-22: ~350 of these held the 1024 slots) */
        if (g.tc[i].t.img && (g.tc[i].rtt || !g.tc[i].hash) && g.tc[i].off == ~0u && !tc_busy(&g.tc[i])) { tc_free(&g.tc[i]); s_rttfree++; }
    pf_flip();
    hi_shot();
    static unsigned s_fl;   /* first flips, then every 600: is a frame reaching the screen? */
    int say = ++s_fl <= 3 || s_fl % 600 == 0;
    if (s_fl % 150 == 0) {   /* texture traffic per 150 flips (menus re-upload their strings) */
        static uint64_t u0, b0;
        static uint64_t hh0;
        fprintf(stderr, "[VK] tex/150 flips: %llu uploads, %llu KB; %llu hashes, %llu KB hashed, %.2f ms/flip hashing;"
                " sync-seg %d: %llu epochs, check %llu re-hashed %llu stale\n",
                (unsigned long long)(g.st.tex_uploads - u0), (unsigned long long)((g.st.tex_upload_bytes - b0) >> 10),
                (unsigned long long)(g.st.tex_hashes - hh0), (unsigned long long)(g_hash_bytes >> 10), g_hash_ns / 150e6,
                ss.on > 0 && ss.seen, (unsigned long long)ss.bumps, (unsigned long long)ss.rechk, (unsigned long long)ss.stale);
        ss.bumps = 0;
        if (wt_on()) {
            static uint64_t f0, p0, h0;
            uint64_t f = &g_wt_faults ? g_wt_faults : 0, pr = &g_wt_protects ? g_wt_protects : 0, ho = &g_wt_hotn ? g_wt_hotn : 0;
            int k;
            fprintf(stderr, "[VK] wt/150 flips: %llu skips, %.2f ms/flip tracking, %llu faults, %llu protects, %llu dirty,"
                    " %llu plain (giveup %u), %llu hot; check %llu stale %llu |", (unsigned long long)wt.skips, wt.ns / 150e6,
                    (unsigned long long)(f - f0), (unsigned long long)(pr - p0), (unsigned long long)wt.dirty,
                    (unsigned long long)wt.given, wt.giveup, (unsigned long long)(ho - h0), (unsigned long long)wt.chk,
                    (unsigned long long)wt.stale);
            for (k = 0; k < 8; k++) if (wt.top[k].n > 1)
                fprintf(stderr, " %#x %ux%u f%#x x%u", wt.top[k].off, wt.top[k].w, wt.top[k].h, wt.top[k].fmt, wt.top[k].n);
            fprintf(stderr, " | hot:");
            for (k = 0; k < 8; k++) if (wt.hot[k].n > 1)
                fprintf(stderr, " %#x %ux%u f%#x x%u", wt.hot[k].off, wt.hot[k].w, wt.hot[k].h, wt.hot[k].fmt, wt.hot[k].n);
            fprintf(stderr, "\n");
            wt.skips = 0; wt.ns = 0; wt.dirty = 0; wt.given = 0; f0 = f; p0 = pr; h0 = ho;
            memset(wt.top, 0, sizeof wt.top); memset(wt.hot, 0, sizeof wt.hot);
        }
        rq_report();
        {   /* writeback diag (wb-20261207): mode 3 never reaches the 600-writeback [WB] line */
            static uint64_t s0, o0, c0, r0, y0; uint64_t fails, vb; uint32_t vn; int k, o = 0; char sb[768]; sb[0] = 0;
#define WBD(cur, prev) ((cur) >= (prev) ? (cur) - (prev) : (cur))   /* the 600-writeback line zeroes these */
            nv2a_vk_mem_stats(&vb, &vn, &fails, NULL);
            for (k = 0; k < SLOT_CAP; k++) {
                Slot *sl = &g.slots[k];
                if (!sl->col.img) continue;
                o += snprintf(sb + o, sizeof sb - (size_t)o, " %#x %ux%u@%ux%u bpp%u%s%s gen %llu wb %u rt %u cpw %u |",
                              sl->surf.color_va, sl->surf.width, sl->surf.height, sl->w, sl->h, sl->surf.bytes_per_pixel,
                              sl->surf.swizzled ? " swz" : "", sl->dirty ? " pend" : "", (unsigned long long)sl->gen,
                              sl->wbn, sl->rtn, sl->cpw);
                if (o >= (int)sizeof sb) { o = (int)sizeof sb - 1; break; }
                sl->wbn = sl->rtn = sl->cpw = 0;
            }
            fprintf(stderr, "[WB] 150 flips: defer %d soft %llu ondemand %llu cpuw %llu rtreads %llu syncs %llu backlog max %llu"
                    " inflight %d rttfree %llu | vk mem %llu MB in %u allocs, %llu failed | slots:%s\n", defer_on(),
                    (unsigned long long)WBD(wd.soft, s0), (unsigned long long)WBD(wd.ondemand, o0), (unsigned long long)WBD(wd.cpuw, c0),
                    (unsigned long long)WBD(g_wb_rt_reads, r0), (unsigned long long)WBD(g_wb_syncs, y0), (unsigned long long)wd.maxq,
                    wd.inflight, (unsigned long long)s_rttfree, (unsigned long long)(vb >> 20), vn, (unsigned long long)fails, sb);
            s0 = wd.soft; o0 = wd.ondemand; c0 = wd.cpuw; r0 = g_wb_rt_reads; y0 = g_wb_syncs; wd.maxq = 0;
        }
        rcs_report();
        nv2a_backend_vk_pin_report();
        {   /* stalls of the thread that owns g (the record thread when on), by kind */
            static uint64_t n0[ST_N], t0s[ST_N], r0;
            char sb[512]; int k, o = 0;
            for (k = 0; k < ST_N; k++) {
                o += snprintf(sb + o, sizeof sb - (size_t)o, "%s %llu %.1f ms%s", st_name[k],
                              (unsigned long long)(st_n[k] - n0[k]), (st_ns[k] - t0s[k]) / 1e6, k + 1 < ST_N ? ", " : "");
                if (o >= (int)sizeof sb) { o = (int)sizeof sb - 1; break; }
                n0[k] = st_n[k]; t0s[k] = st_ns[k];
            }
            fprintf(stderr, "[VK] stalls/150 flips: %s | arena slices %llu rotations\n", sb, (unsigned long long)(asl.rot - r0));
            r0 = asl.rot;
        }
        u0 = g.st.tex_uploads; b0 = g.st.tex_upload_bytes; hh0 = g.st.tex_hashes; g_hash_ns = g_hash_bytes = 0;
    }
    if (!g.p || !(img = nv2a_backend_vk_frame_image(&w, &h))) {
        if (say) fprintf(stderr, "[VK] flip %u: no present (p %d up %d ready %d rec %d)\n",
                         s_fl, g.p != NULL, g.up, g.d.ready, g.rec);
        return;
    }
    if ((rs = atomic_exchange(&s_resize, 0)) != 0)
        nv2a_vk_present_resize(g.p, (uint32_t)(rs >> 32), (uint32_t)rs);
    if ((fit = atomic_load(&s_fit)) >= 0) g.p->fit = (Nv2aFit)fit;
    uint64_t tp = xbox_HostNowNs();
    nv2a_vk_present_prof = pf.on > 0 ? pf_present_hook : NULL;
    VkResult pr = present(img, w, h);           /* its fence (one frame in flight) and acquire wait here */
    st_add(ST_PRESENT, tp);
#ifdef __PROSPERO__
    /* The shell's launch picture (sce_sys/pic1) covers the title's frames until the
       title hides it (ref-ps5 platform.c, JSRF). After the first frame is up. */
    static int s_splash;
    if (!s_splash && pr == VK_SUCCESS) {
        int sceSystemServiceHideSplashScreen(void);
        s_splash = 1;
        fprintf(stderr, "[VK] launch picture hidden (%#x)\n", (unsigned)sceSystemServiceHideSplashScreen());
    }
#endif
    static unsigned s_bad;   /* a failing present (DEVICE_LOST on the console): first 8, then every 1000th */
    if (say || (pr != VK_SUCCESS && (++s_bad <= 8 || s_bad % 1000 == 0))) {
        fprintf(stderr, "[VK] flip %u: present %ux%u -> %ux%u, VkResult %d%s\n",
                s_fl, w, h, g.p->extent.width, g.p->extent.height, pr, pr == VK_ERROR_DEVICE_LOST ? " DEVICE_LOST" : "");
        if (pr != VK_SUCCESS) fflush(stderr);
    }
}

static void present_sync_now(void)
{
    if (flip_nowait()) { soft_finish(); return; }   /* deferred 3: nothing back, no wait */
    finish_frame(defer_on() == 1 ? 2 : 1);      /* deferred: every pending target, once a frame */
}

/* A guest sync point: textures are re-hashed on their next use.
   NV2A_VK_SYNC_SEG (default off; 1 = opt in, perf): held until the next segment (vk_seg), since what the title
   writes after a sync is drawn only by commands behind a later PUT; ~60 syncs a
   frame each re-hashed every texture used again (3-6 ms/flip, hash_3063).
   NV2A_VK_SYNC_CHECK=1 re-hashes what a per-sync epoch would have and logs any
   texture whose bytes changed ([VK] sync-seg stale). */
static void vk_sync(void)
{
    g_wb_syncs++;                               /* perf diag ([WB], finish_frame) */
    if (ss.on < 0) {
        const char *e = getenv("NV2A_VK_SYNC_SEG"), *c = getenv("NV2A_VK_SYNC_CHECK");
        ss.on = e && e[0] == '1';               /* default off (regress-20261206): on, textures the CPU rewrites mid-segment
                                                   (HUD strings, terrain) drew stale: black shards, dark rects, wrong boxes */
        ss.check = c && c[0] == '1';
    }
    ss.raw++;
#ifndef NV2A_VK_NEG_MIDFRAME
    if (ss.on && ss.seen) { ss.pend = 1; return; }
    g.epoch++;
#endif
}

static void vk_seg(void)
{
    ss.seen = 1;                                /* the segment walk runs: held syncs land here */
    if (ss.pend) { ss.pend = 0; g.epoch++; ss.bumps++; }
}

/* ---- record thread (NV2A_VK_RECORD_THREAD) --------------------------------
   0 (default): every Nv2aBackend call runs on the walk (ack) thread, as before.
   1: the walk thread copies each call (surface, state, textures' descriptors,
   vertices, extras, the vertex program block, the vertex constants) into an SPSC
   ring and goes on; one record thread owns g and runs them in order. What lets the
   title reuse memory (DMA_GET, the semaphore release, the kick's fence latch) is
   written by the record thread in order with the draws before it (q_get_write,
   q_guest_write), so the walk does not wait at syncs. It waits (drain) before a
   software method reaches the title's interrupt handler (q_fence), at present_sync
   (writes the frame back), for vsh_ok's first answer and for a command too big
   for the ring. 2: as 1, but present_sync is queued too
   (the guest copy lands later; nothing reads it before the next sync's drain).
   ponytail: one ring, spin-then-condvar waits; per-frame copy ~ the walk's own
   output (vertices / vsh blocks) + 3 KB constants a draw. */
#ifndef RQ_CAP
#define RQ_CAP (64u << 20)
#endif
enum { RQ_WRAP = 1, RQ_CLEAR, RQ_DRAW, RQ_FLIP, RQ_SYNC, RQ_SEG, RQ_IDLE, RQ_PSYNC, RQ_WRITE, RQ_SWM };
typedef struct { uint32_t type, size, a, b, c, pad[3]; } RqHdr;   /* 32 bytes; clear: a flags, b argb, c zstencil */
static struct {
    int on;                                 /* -1 not read yet */
    uint8_t *ring;
    uint64_t wpos;                          /* walk thread: next write position */
    int reads;                              /* walk thread: a queued command may read guest memory since the last drain */
    volatile uint32_t *get_reg;             /* DMA_GET: the record thread publishes it while commands are queued */
    _Atomic uint32_t get_latest;            /* what the walk would have published by now */
    pthread_mutex_t gmu;                    /* the walk's direct GET writes vs the record thread's caught-up one */
    _Atomic uint64_t head, tail;            /* published / consumed, monotonic */
    _Atomic int csleep, psleep;
    pthread_mutex_t mu; pthread_cond_t cv_work, cv_done;
    _Atomic uint64_t drain_ns, drains, busy_ns, cmds;
} rq = { .on = -1, .mu = PTHREAD_MUTEX_INITIALIZER, .gmu = PTHREAD_MUTEX_INITIALIZER, .cv_work = PTHREAD_COND_INITIALIZER, .cv_done = PTHREAD_COND_INITIALIZER };

#define RQ_A(n) (((size_t)(n) + 31u) & ~(size_t)31u)   /* 32: a wrap marker always fits before the end */

static void rq_spin(void) { for (volatile int i = 0; i < 64; i++) { } }

/* diag: record-thread time per command type, and how long a semaphore release /
   D3D interrupt sat in the queue (the title's BlockOnTime waits for these) */
static uint64_t rq_tns[RQ_SWM + 1], rq_tn[RQ_SWM + 1], rq_lat_ns, rq_lat_n, rq_lat_max;
static void rq_exec_body(RqHdr *h);
static void rq_exec(RqHdr *h)
{
    uint64_t t0 = xbox_HostNowNs(), t1;
    uint32_t ty = h->type <= RQ_SWM ? h->type : 0;
    if (ty == RQ_WRITE || ty == RQ_SWM) {
        uint64_t l = (uint64_t)(uint32_t)((uint32_t)(t0 >> 10) - h->pad[0]) << 10;
        rq_lat_ns += l; rq_lat_n++; if (l > rq_lat_max) rq_lat_max = l;
    }
    rq_exec_body(h);
    t1 = xbox_HostNowNs();
    rq_tns[ty] += t1 - t0; rq_tn[ty]++;
}
static void rq_exec_body(RqHdr *h)
{
    uint8_t *p = (uint8_t *)h + sizeof *h;
    switch (h->type) {
    case RQ_CLEAR: {
        const Nv2aSurface *sf = (const Nv2aSurface *)p; p += RQ_A(sizeof *sf);
        s_csnap = (const float (*)[4])p; p += NV2A_VSH_CONSTANTS * 16;
        vk_clear(sf, h->pad[0] ? (const Nv2aRenderState *)p : NULL, h->a, h->b, h->c);
        break; }
    case RQ_DRAW: {
        const Nv2aSurface *sf = (const Nv2aSurface *)p; p += RQ_A(sizeof *sf);
        const Nv2aBatch *b = (const Nv2aBatch *)p; p += RQ_A(sizeof *b);
        s_csnap = (const float (*)[4])p;
        vk_draw(sf, b);
        break; }
    case RQ_FLIP: s_csnap = (const float (*)[4])p; vk_flip(); break;
    case RQ_SYNC: vk_sync(); break;
    case RQ_SEG: vk_seg(); break;
    case RQ_IDLE: vk_idle(); break;
    case RQ_PSYNC: present_sync_now(); break;
    case RQ_WRITE: { volatile uint32_t *w; memcpy(&w, p, sizeof w); *w = h->a; break; }
    case RQ_SWM: { int (*isr)(uint32_t, uint32_t, uint32_t); memcpy(&isr, p, sizeof isr); isr(h->a, h->b, h->c); break; }
    }
    s_csnap = NULL;
}

pthread_t g_nv2a_rq_thread;                 /* cs_qol.c CS_PROF_THREAD=record samples it */
volatile int g_nv2a_rq_thread_ok;
static void *rq_main(void *arg)
{
    uint64_t t = 0;
    (void)arg;
    g_nv2a_rq_thread = pthread_self(); g_nv2a_rq_thread_ok = 1;
    for (;;) {
        int n = 0;
        while (atomic_load_explicit(&rq.head, memory_order_acquire) == t) {
            if (++n < 4000) { rq_spin(); continue; }
            pthread_mutex_lock(&rq.mu);
            atomic_store(&rq.csleep, 1);
            while (atomic_load(&rq.head) == t) pthread_cond_wait(&rq.cv_work, &rq.mu);
            atomic_store(&rq.csleep, 0);
            pthread_mutex_unlock(&rq.mu);
        }
        RqHdr *h = (RqHdr *)(rq.ring + t % RQ_CAP);
        if (h->type < RQ_WRAP || h->type > RQ_SWM || !h->size || h->size % 32 || t % RQ_CAP + h->size > RQ_CAP) {
            fprintf(stderr, "[VKBE] record ring corrupt at %llu: type %u size %u\n", (unsigned long long)t, h->type, h->size);
            abort();
        }
        if (h->type != RQ_WRAP) {
            uint64_t t0 = xbox_HostNowNs();
            if (h->pad[2]) *rq.get_reg = h->pad[1];   /* everything before this command is done */
            rq_exec(h);
            atomic_fetch_add_explicit(&rq.busy_ns, xbox_HostNowNs() - t0, memory_order_relaxed);
            atomic_fetch_add_explicit(&rq.cmds, 1, memory_order_relaxed);
        }
        t += h->size;
        atomic_store(&rq.tail, t);
        if (rq.get_reg && atomic_load(&rq.head) == t) {   /* caught up: the walk's latest (gmu: never an older one after it) */
            pthread_mutex_lock(&rq.gmu); *rq.get_reg = atomic_load(&rq.get_latest); pthread_mutex_unlock(&rq.gmu);
        }
        if (atomic_load(&rq.psleep)) {
            pthread_mutex_lock(&rq.mu); pthread_cond_signal(&rq.cv_done); pthread_mutex_unlock(&rq.mu);
        }
    }
    return NULL;
}

static int rq_mode(void)
{
    if (rq.on < 0) {
        const char *e = getenv("NV2A_VK_RECORD_THREAD");
        pthread_attr_t at; pthread_t th;
        rq.on = e && *e ? atoi(e) : 0;
        if ((e = getenv("RECOMP_PB_WALK")) && !strcmp(e, "dma")) rq.on = 0;   /* the DMA walk resyncs on GET: not lagged */
        if (rq.on && !(rq.ring = (uint8_t *)malloc(RQ_CAP))) rq.on = 0;
        if (rq.on) {
            pthread_attr_init(&at);
            pthread_attr_setstacksize(&at, 8u << 20);
            pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&th, &at, rq_main, NULL)) rq.on = 0;
        }
        fprintf(stderr, "[VK] record thread %d (NV2A_VK_RECORD_THREAD=0: off)\n", rq.on);
    }
    return rq.on;
}

/* Walk thread: wait until the record thread consumed everything up to `upto`. */
static void rq_wait(uint64_t upto)
{
    int n = 0;
    while (atomic_load_explicit(&rq.tail, memory_order_acquire) < upto) {
        if (++n < 4000) { rq_spin(); continue; }
        pthread_mutex_lock(&rq.mu);
        atomic_store(&rq.psleep, 1);
        while (atomic_load(&rq.tail) < upto) pthread_cond_wait(&rq.cv_done, &rq.mu);
        atomic_store(&rq.psleep, 0);
        pthread_mutex_unlock(&rq.mu);
    }
}

static void rq_report(void)
{
    if (rq.on > 0) {                        /* record thread: its busy share and the walk's drain waits */
        static uint64_t w0, b0r, d0, n0;
        uint64_t now = xbox_HostNowNs(), bz = atomic_load(&rq.busy_ns), dn = atomic_load(&rq.drain_ns),
                 nd = atomic_load(&rq.drains);
        if (w0) fprintf(stderr, "[VK] record thread: busy %.1f%% of wall, walk drain wait %.1f%% (%.1f drains/flip)\n",
                        100.0 * (double)(bz - b0r) / (double)(now - w0), 100.0 * (double)(dn - d0) / (double)(now - w0),
                        (double)(nd - n0) / 150.0);
        w0 = now; b0r = bz; d0 = dn; n0 = nd;
        fprintf(stderr, "[VK] record ms/flip: draw %.2f flip %.2f psync %.2f sync %.2f seg %.2f idle %.2f write %.2f swm %.2f"
                " | release queue latency mean %.2f max %.2f ms (%llu)\n",
                rq_tns[RQ_DRAW] / 1.5e8, rq_tns[RQ_FLIP] / 1.5e8, rq_tns[RQ_PSYNC] / 1.5e8, rq_tns[RQ_SYNC] / 1.5e8,
                rq_tns[RQ_SEG] / 1.5e8, rq_tns[RQ_IDLE] / 1.5e8, rq_tns[RQ_WRITE] / 1.5e8, rq_tns[RQ_SWM] / 1.5e8,
                rq_lat_n ? rq_lat_ns / 1e6 / rq_lat_n : 0.0, rq_lat_max / 1e6, (unsigned long long)rq_lat_n);
        memset(rq_tns, 0, sizeof rq_tns); memset(rq_tn, 0, sizeof rq_tn);
        rq_lat_ns = rq_lat_n = rq_lat_max = 0;   /* ponytail: read here on the walk side, racy by a command or two */
    }
}

static uint64_t rq_busy_now(void) { return rq.on > 0 ? atomic_load(&rq.busy_ns) : 0; }
static uint64_t rq_depth(void) { return rq.on > 0 ? atomic_load(&rq.head) - atomic_load(&rq.tail) : 0; }
uint64_t nv2a_backend_vk_rq_backlog(void) { return rq_depth(); }   /* RECOMP_GATHER_DEFER: who gathers */

static void rq_drain(void)
{
    uint64_t t0 = xbox_HostNowNs();
    rq.reads = 0;
    rq_wait(rq.wpos);
    atomic_fetch_add_explicit(&rq.drain_ns, xbox_HostNowNs() - t0, memory_order_relaxed);
    atomic_fetch_add_explicit(&rq.drains, 1, memory_order_relaxed);
}

/* n bytes (header included, RQ_A-aligned) at the write position; NULL: too big (drained: run it here). */
static RqHdr *rq_get(size_t n)
{
    uint64_t p = rq.wpos, off = p % RQ_CAP;
    if (n > RQ_CAP / 2) { rq_drain(); return NULL; }
    if (off + n > RQ_CAP) {                 /* no room before the end: a wrap marker, from the start */
        rq_wait(p - off + n);               /* room: end - tail <= RQ_CAP, end = p + (RQ_CAP - off) + n */
        RqHdr *w = (RqHdr *)(rq.ring + off);
        w->type = RQ_WRAP; w->size = (uint32_t)(RQ_CAP - off);
        p += RQ_CAP - off;
    } else if (p + n > RQ_CAP) rq_wait(p + n - RQ_CAP);
    rq.wpos = p;
    RqHdr *h = (RqHdr *)(rq.ring + p % RQ_CAP);
    memset(h, 0, sizeof *h);
    h->size = (uint32_t)n;
    return h;
}

static void rq_put(RqHdr *h, uint32_t type)
{
    h->type = type;
    if (rq.get_reg) { h->pad[1] = atomic_load(&rq.get_latest); h->pad[2] = 1; }   /* GET the walk had published before it */
    rq.wpos += h->size;
    atomic_store(&rq.head, rq.wpos);
    if (atomic_load(&rq.csleep)) {
        pthread_mutex_lock(&rq.mu); pthread_cond_signal(&rq.cv_work); pthread_mutex_unlock(&rq.mu);
    }
}

static uint8_t *rq_cp(uint8_t *w, const void *src, size_t n) { memcpy(w, src, n); return w + RQ_A(n); }
static uint8_t *rq_csnap(uint8_t *w) { return rq_cp(w, nv2a_vsh_constant(0), NV2A_VSH_CONSTANTS * 16); }

static void rq_simple(uint32_t type)
{
    RqHdr *h = rq_get(sizeof(RqHdr));
    rq_put(h, type);
}

static void q_clear(const Nv2aSurface *s, const Nv2aRenderState *rs, uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    RqHdr *h;
    uint8_t *w;
    if (!rq_mode()) { vk_clear(s, rs, flags, argb, zstencil); return; }
    if (!(h = rq_get(sizeof *h + RQ_A(sizeof *s) + NV2A_VSH_CONSTANTS * 16 + RQ_A(sizeof *rs)))) {
        vk_clear(s, rs, flags, argb, zstencil); return;
    }
    h->a = flags; h->b = argb; h->c = zstencil; h->pad[0] = rs != NULL;
    w = rq_cp((uint8_t *)h + sizeof *h, s, sizeof *s);
    w = rq_csnap(w);
    if (rs) rq_cp(w, rs, sizeof *rs);
    rq_put(h, RQ_CLEAR);
    rq.reads = 1;
}

static void q_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aVshBatch *v = b->vsh;
    size_t n = sizeof(RqHdr) + RQ_A(sizeof *s) + RQ_A(sizeof *b) + NV2A_VSH_CONSTANTS * 16;
    int i;
    RqHdr *h;
    uint8_t *w;
    Nv2aBatch *nb;
    if (!rq_mode()) { vk_draw(s, b); return; }
    if (b->state) n += RQ_A(sizeof *b->state);
    if (b->texture) n += RQ_A(sizeof *b->texture);
    if (b->combiner) n += RQ_A(sizeof *b->combiner);
    for (i = 0; i < 3; i++) if (b->stage_texture[i]) n += RQ_A(sizeof *b->stage_texture[i]);
    if (b->vertices) n += RQ_A((size_t)b->count * sizeof *b->vertices);
    if (b->extra) n += RQ_A((size_t)b->count * sizeof *b->extra);
    if (v) n += RQ_A(sizeof *v) + RQ_A((size_t)v->nprog * 16) + RQ_A((size_t)b->count * 4)
              + (v->gather ? RQ_A(sizeof *v->gather) + RQ_A((size_t)v->nverts * 4) + RQ_A(v->gather->inl_bytes)
                 : v->in_keep ? 0 : RQ_A((size_t)v->nverts * v->nin * 16));
    if (!(h = rq_get(n))) { vk_draw(s, b); return; }   /* drained: the record thread is idle */
    w = rq_cp((uint8_t *)h + sizeof *h, s, sizeof *s);
    nb = (Nv2aBatch *)w; *nb = *b; w += RQ_A(sizeof *b);
    /* the constants first (rq_exec finds them right after the batch); v->c is the same array */
    w = rq_csnap(w);
    if (b->state) { nb->state = (const Nv2aRenderState *)w; w = rq_cp(w, b->state, sizeof *b->state); }
    if (b->texture) { nb->texture = (const Nv2aTexture *)w; w = rq_cp(w, b->texture, sizeof *b->texture); }
    if (b->combiner) { nb->combiner = (const Nv2aCombinerState *)w; w = rq_cp(w, b->combiner, sizeof *b->combiner); }
    for (i = 0; i < 3; i++)
        if (b->stage_texture[i]) {
            nb->stage_texture[i] = (const Nv2aTexture *)w; w = rq_cp(w, b->stage_texture[i], sizeof *b->stage_texture[i]);
        }
    if (b->vertices) { nb->vertices = (const Nv2aVertex *)w; w = rq_cp(w, b->vertices, (size_t)b->count * sizeof *b->vertices); }
    if (b->extra) { nb->extra = (const Nv2aVertexExtra *)w; w = rq_cp(w, b->extra, (size_t)b->count * sizeof *b->extra); }
    if (v) {
        Nv2aVshBatch *nv = (Nv2aVshBatch *)w;
        *nv = *v; w += RQ_A(sizeof *v);
        nv->c = (const float (*)[4])((uint8_t *)nb + RQ_A(sizeof *b));   /* the snapshot */
        if (v->c != (const float (*)[4])nv2a_vsh_constant(0))
            memcpy((void *)nv->c, v->c, NV2A_VSH_CONSTANTS * 16);   /* not the live array: its own */
        nv->prog = (const uint32_t (*)[4])w; w = rq_cp(w, v->prog, (size_t)v->nprog * 16);
        nv->idx = (const uint32_t *)w; w = rq_cp(w, v->idx, (size_t)b->count * 4);
        if (v->gather) {   /* RECOMP_GATHER_DEFER: the indices (and an inline payload) travel, the gather runs here later */
            Nv2aGather *ng = (Nv2aGather *)w; int k;
            *ng = *v->gather; w += RQ_A(sizeof *ng);
            ng->ix = (const uint32_t *)w; w = rq_cp(w, v->gather->ix, (size_t)v->nverts * 4);
            if (v->gather->inl_bytes) {
                ng->inl = w; w = rq_cp(w, v->gather->inl, v->gather->inl_bytes);
                for (k = 0; k < (int)v->nin; k++)
                    if (ng->mode[k] && ng->in_inl[k]) ng->base[k] = ng->inl + (v->gather->base[k] - v->gather->inl);
            }
            nv->gather = ng; nv->in = NULL;
        } else if (!v->in_keep) {   /* in_keep: a vertex-cache block, kept until this draw ran (NV2A_VCACHE) */
        nv->in = (const float *)w; w = rq_cp(w, v->in, (size_t)v->nverts * v->nin * 16);
        }
        nb->vsh = nv;
    }
    rq_put(h, RQ_DRAW);
    rq.reads = 1;
}

static void q_flip(void)
{
    RqHdr *h;
    if (!rq_mode()) { vk_flip(); return; }
    rq_apply();
    h = rq_get(sizeof *h + NV2A_VSH_CONSTANTS * 16);
    rq_csnap((uint8_t *)h + sizeof *h);
    rq_put(h, RQ_FLIP);
    rq.reads = 1;
}

static void q_sync(void)
{
    if (!rq_mode()) { vk_sync(); return; }
    rq_simple(RQ_SYNC);                         /* no wait: the semaphore and GET that let the title reuse
                                                   memory land from the record thread (q_guest_write, q_get_write) */
}

static void q_seg(void) { if (!rq_mode()) vk_seg(); else { rq_apply(); rq_simple(RQ_SEG); } }
static void q_idle(void) { if (!rq_mode()) vk_idle(); else rq_simple(RQ_IDLE); }

static int q_vsh_ok(uint32_t bytes, int additive)
{
    if (!rq_mode()) return vk_vsh_ok(bytes, additive);
    if (!gv.state || !g.up) { rq_drain(); return vk_vsh_ok(bytes, additive); }   /* first answer: makes the device */
    if (bytes > VSH_SL || gv.state < 0 || g.failed) return 0;
    return !(additive && gfx_on(NV2A_GFX_DYNLIGHT) > 0.0f);
}

void nv2a_backend_vk_present_sync(void)
{
    if (rq_mode() == 2) { rq_simple(RQ_PSYNC); return; }
    if (rq_mode()) rq_drain();                  /* the walk writes the frame back itself: the record thread is idle */
    present_sync_now();
}

/* DMA_GET: D3D rewrites a texture once GET has passed the draws that used it, so while
   draws are queued GET is published by the record thread (stamped per command, rq_main),
   not by the walk; with nothing queued the walk writes it. */
static void q_get_write(volatile uint32_t *reg, uint32_t v)
{
    if (!rq_mode()) { *reg = v; return; }
    rq.get_reg = reg;
    pthread_mutex_lock(&rq.gmu);
    atomic_store(&rq.get_latest, v);
    if (atomic_load(&rq.tail) == rq.wpos) *reg = v;   /* record thread idle: the walk's own */
    pthread_mutex_unlock(&rq.gmu);
}

/* The semaphore release / fence latch: written by the record thread after the commands
   before it, unless nothing is queued. */
static int q_guest_write(volatile uint32_t *p, uint32_t v)
{
    RqHdr *h;
    if (!rq_mode() || atomic_load(&rq.tail) == rq.wpos) return 0;
    h = rq_get(sizeof *h + RQ_A(sizeof p));
    h->a = v;
    h->pad[0] = (uint32_t)(xbox_HostNowNs() >> 10);   /* diag: queued at (~us); pad[1..2] carry GET */
    memcpy((uint8_t *)h + sizeof *h, &p, sizeof p);
    rq_put(h, RQ_WRITE);
    return 1;
}

/* A software method reaches the title's interrupt handler (D3D wakes and looks at its
   fences): everything queued lands first. */
static void q_fence(void)
{
    if (rq_mode() && atomic_load(&rq.tail) != rq.wpos) rq_drain();
}

/* A software method (D3D's interrupt): raised by the record thread when it gets there,
   not by the walk after a drain. NV2A_VK_RQ_SWM=0: drain (q_fence) instead. */
static int q_swm(int (*isr)(uint32_t, uint32_t, uint32_t), uint32_t subch, uint32_t method, uint32_t param)
{
    static int on = -1;
    RqHdr *h;
    if (on < 0) { const char *e = getenv("NV2A_VK_RQ_SWM"); on = !(e && e[0] == '0'); }
    if (!on || !rq_mode() || atomic_load(&rq.tail) == rq.wpos) return 0;
    h = rq_get(sizeof *h + RQ_A(sizeof isr));
    h->a = subch; h->b = method; h->c = param;
    h->pad[0] = (uint32_t)(xbox_HostNowNs() >> 10);   /* diag: queued at (~us); pad[1..2] carry GET */
    memcpy((uint8_t *)h + sizeof *h, &isr, sizeof isr);
    rq_put(h, RQ_SWM);
    return 1;
}

static const Nv2aBackend k_vk_backend = { q_clear, q_draw, q_flip, q_sync, q_idle, q_vsh_ok, q_seg, q_get_write,
                                          q_guest_write, q_fence, q_swm };

const Nv2aBackend *nv2a_backend_vk(void) { return &k_vk_backend; }

void nv2a_backend_vk_set_render_size(uint32_t w, uint32_t h)
{
    g.req_w = w; g.req_h = h; g.req_read = 1;   /* applied at the next clear/draw */
}

VkImage nv2a_backend_vk_frame_image(uint32_t *w, uint32_t *h)
{
    if (!g.up || !g.d.ready || g.rec) { if (w) *w = 0; if (h) *h = 0; return VK_NULL_HANDLE; }
    if (w) *w = g.d.width;
    if (h) *h = g.d.height;
    return g.d.color_img;
}

Nv2aVkDevice *nv2a_backend_vk_device(void) { return g.up ? &g.d : NULL; }

void nv2a_backend_vk_use(Nv2aVkDevice *d, Nv2aVkPresent *p)
{
    if (g.up || g.failed) return;               /* too late: the device is made */
    if (d) {
        memset(&g.d, 0, sizeof g.d);            /* its device, never its target */
        g.d.instance = d->instance; g.d.phys = d->phys; g.d.dev = d->dev;
        g.d.gfx_family = d->gfx_family; g.d.gfx_queue = d->gfx_queue; g.d.cmd_pool = d->cmd_pool;
        g.use_dev = 1;
    }
    g.p = p;
}

void nv2a_backend_vk_set_fit(int fit) { atomic_store(&s_fit, fit); }

void nv2a_backend_vk_request_resize(uint32_t w, uint32_t h)
{
    if (w && h) atomic_store(&s_resize, (uint64_t)w << 32 | h);
}

void nv2a_backend_vk_present_readback(VkBuffer rb) { g.p_rb = rb; }

void nv2a_backend_vk_stats(Nv2aVkStats *out) { *out = g.st; }

/* main.c's [HB] heartbeat (wb-20261207): the renderer's Vulkan allocations and cache. */
void nv2a_backend_vk_heartbeat(char *buf, size_t n)
{
    uint64_t vb, fails, peak; uint32_t vn;
    nv2a_vk_mem_stats(&vb, &vn, &fails, &peak);
    snprintf(buf, n, " | vk %llu MB in %u allocs (peak %llu MB, %llu failed), tex cache %llu/%llu MB, retired %d one %d buf %d fb, submits %llu/%llu done",
             (unsigned long long)(vb >> 20), vn, (unsigned long long)(peak >> 20), (unsigned long long)fails,
             (unsigned long long)(g.tc_bytes >> 20), (unsigned long long)(g.tc_budget >> 20), wd.none, wd.nbuf, wd.nfb,
             (unsigned long long)fq.sdone, (unsigned long long)fq.sseq);
}
