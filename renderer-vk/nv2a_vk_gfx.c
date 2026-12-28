/* nv2a_vk_gfx.c - the modern graphics upgrades (phase6-render/MODERN-GFX.md).
 *
 * Included by nv2a_backend_vk.c right before vk_draw: it uses the back end's
 * statics (g, begin_frame, finish_frame, tex_set, tex_mips, s_classic).
 * ponytail: #included instead of its own translation unit, so neither build
 * (src/game/CMakeLists.txt, ps5-vk.cmake's ps5-vk.h list) changes; split it
 * out if it outgrows that.
 *
 * Scene hook: the first depth-test-off draw on a surface that took depth-tested
 * draws this frame is the HUD (Crimson Skies: batch 483 of 544, ftrace-4308).
 * There the scene is complete and the HUD not yet drawn, so the scene effects
 * run there: finish_frame(0), the effect's passes, begin_frame, and the HUD
 * goes on in the same target. Menus and movies have no depth-tested draws and
 * never reach it.
 *
 * Test env (Mac runs):
 *   CS_GFX_SHOT=<prefix>  every CS_GFX_SHOT_EVERY-th scene post (default 30)
 *                         write the target before (<prefix>NNNNNa.png) and after
 *                         (...b.png) the effects: the same frame, no HUD.
 *   CS_GFX_BLOOM_T        bloom threshold, 0..1 of the 8-bit scene (default 0.72)
 *   CS_GFX_SHINE          specular exponent (default 16)
 *   CS_GFX_AO_R           AO radius in world units (default 8)
 *   CS_GFX_MBLUR_V0/_V1   motion blur ramps in between these camera speeds, world units
 *                         per frame (default 6..12, about 2x cruise; the [GFX] line prints the speed)
 *   CS_GFX_AB=1           lighting (PPL, SPECULAR, AMBIENT), SHADOWS, DRAWDIST on every other frame; with
 *                         CS_GFX_SHOT each pair is <prefix>NNNNNon.png / NNNNNoff.png,
 *                         two consecutive frames, before bloom and HUD.
 *   Every 150 posts: "[GFX] post X ms" = GPU time of the scene effects
 *   (timestamps around them; all of it rides in the frame's own submit).
 */
#include "nv2a_vk_gfx.h"
#include "gfx_bloom.frag.spv.h"
#include "fullscreen.vert.spv.h"
#include "nv2a_bk_rc_lit.vert.spv.h"
#include "nv2a_bk_rc_lit.frag.spv.h"
#include "gfx_post.frag.spv.h"
#include "nv2a_vsh_interp.h"   /* nv2a_vsh_set_world_out */
#include <math.h>

static _Atomic float s_gfx[NV2A_GFX_COUNT];
static const char *const k_gfx_name[NV2A_GFX_COUNT] = { "BLOOM", "PPL", "SPECULAR", "AMBIENT", "AO", "SUNRAYS",
                                                        "DYNLIGHT", "MBLUR", "SHADOWS", "WATER", "DRAWDIST" };
/* Defaults (Remastered; Classic is all off). An upgrade goes on by default once
   the developer approves its stills: bloom 0.6 (2026-12-03). */
static const float k_gfx_def[NV2A_GFX_COUNT] = { 0.6f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };

static void gfx_shots_init(void);

static void gfx_init(void)
{
    static _Atomic int done;
    int i;
    if (atomic_exchange(&done, 1)) return;
    gfx_shots_init();
    for (i = 0; i < NV2A_GFX_COUNT; i++) {
        char n[40];
        const char *e;
        snprintf(n, sizeof n, "CS_GFX_%s", k_gfx_name[i]);
        e = getenv(n);
        atomic_store(&s_gfx[i], e && *e ? (float)strtod(e, NULL) : k_gfx_def[i]);
    }
}

void nv2a_vk_gfx_set(Nv2aGfx f, float amount)
{
    gfx_init();
    if ((unsigned)f < NV2A_GFX_COUNT) atomic_store(&s_gfx[f], amount > 0.0f ? amount : 0.0f);
}
float nv2a_vk_gfx_get(Nv2aGfx f)
{
    gfx_init();
    return (unsigned)f < NV2A_GFX_COUNT ? atomic_load(&s_gfx[f]) : 0.0f;
}
const char *nv2a_vk_gfx_name(Nv2aGfx f) { return (unsigned)f < NV2A_GFX_COUNT ? k_gfx_name[f] : ""; }

static float gfx_on(Nv2aGfx f) { return s_classic ? 0.0f : nv2a_vk_gfx_get(f); }

typedef struct { float sun_dir[4], sun[4], amb[4], eye[4], sky[4]; } GfxUbo;   /* gfx_lit.glsl's GFX */
#define GFX_USLOTS 4096u                      /* light states per recording */
#define GFX_USTRIDE 256u                      /* >= any minUniformBufferOffsetAlignment (spec max 256) */

static struct {
    uint32_t z_va; int done;            /* this frame: surface with depth-tested draws; post ran */
    BkTex bl; uint32_t bw, bh;          /* bloom chain: half the target, RGBA16F, 6 levels */
    VkSampler samp; VkPipeline pipe; int failed;
    VkPipeline fill; uint32_t fogc;     /* undrawn-pixel fill (fog colour 0xAARRGGBB, this frame's scene) */
    float thresh;
    double ms; uint32_t n;              /* GPU time of the effects, for the cost line */
    VkQueryPool qp; float tsp; int qpending;   /* 2 timestamps (Mac); tsp: ns per tick */
    uint64_t lit, verts; double nlen;   /* PPL data check: lit vertices, sum of |nrm| */
    uint32_t flips;
    const char *shot; uint32_t every, posts, seq;
    /* per-pixel lighting: set 1 = one UBO (gfx_lit.glsl), filled from the game's constants */
    VkDescriptorSetLayout ldsl; VkDescriptorPool lpool; VkDescriptorSet lset; int lit_failed;
    VkBuffer ubuf; VkDeviceMemory umem; uint8_t *umap; GfxUbo u;
    uint64_t u_serial; uint32_t uslot, ucur;   /* arena: recording (serial + 1), next slot, bound offset */
    float shine; uint32_t ldraws, flushes;
    VkBuffer skyb; VkDeviceMemory skym; uint32_t sw, sh; int sky_pending; float sky[3];
    int ab, ab_off;                     /* CS_GFX_AB: lighting every other frame */
    /* depth effects (gfx_post.frag): own colour-only pass, layout, one set, one UBO */
    VkRenderPass rpp; VkFramebuffer fbp; VkImageView fbp_view; uint32_t fbp_w, fbp_h;
    VkDescriptorSetLayout pdsl; VkPipelineLayout ppl; VkPipeline pp[4]; VkDescriptorPool ppool;
    VkDescriptorSet pset; VkBuffer pbuf; VkDeviceMemory pmem; uint8_t *pmap; VkSampler nsamp; int post_failed;
    VkPipeline pw;                      /* mode 4, water: premultiplied over */
    float sea_y, sea_sum, sea_min, sea_max; uint32_t sea_n, frame; int have_sea;   /* sea level: water batches */
    float far, fog_end; int dd_on;      /* the camera's far plane; DRAWDIST's fog end (world units) */
    float aor, mbv0, mbv1;              /* AO radius (world), motion-blur speed ramp (world units / frame) */
    /* the camera, from a depth-tested batch with an identity world matrix (terrain) */
    float vp[16], v[12], prev_vp[16], eye[3], prev_eye[3], speed; int have_vp, have_prev;
    float lt[16][8]; int nl; uint32_t cam_rej; float wdbg;            /* this frame's additive effect draws as lights */
} gx;

/* Test env, read at the first gfx call: a run with every effect off still shoots. */
static void gfx_shots_init(void)
{
    const char *e;
    gx.shot = getenv("CS_GFX_SHOT");
    gx.ab = (e = getenv("CS_GFX_AB")) && *e == '1';
    e = getenv("CS_GFX_SHOT_EVERY");
    gx.every = e && *e ? (uint32_t)strtoul(e, NULL, 10) : 30;
    if (!gx.every) gx.every = 1;
}

/* A full-screen pass (fullscreen.vert + fs), RGB written with src/dst blending. */
static VkPipeline gfx_make_pipe(VkShaderModule vs, VkShaderModule fs, VkBlendFactor src, VkBlendFactor dst,
                                VkRenderPass rp, VkPipelineLayout pl)
{
    VkPipelineShaderStageCreateInfo st[2]; memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;   st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi; memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia; memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps; memset(&vps, 0, sizeof vps);
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1; vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs; memset(&rs, 0, sizeof rs);
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1; rs.cullMode = VK_CULL_MODE_NONE;
    VkPipelineMultisampleStateCreateInfo ms; memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo dss; memset(&dss, 0, sizeof dss);   /* no depth */
    dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    if (rp == g.rp) {   /* the bloom: only where this frame drew (stencil 1, nv2a_backend_vk.c pipe_key) */
        dss.stencilTestEnable = VK_TRUE;
        dss.front.compareOp = VK_COMPARE_OP_EQUAL; dss.front.compareMask = 1;
        dss.front.reference = src == VK_BLEND_FACTOR_CONSTANT_COLOR ? 0 : 1;   /* the fill: where nothing drew */
        dss.back = dss.front;
    }
    VkPipelineColorBlendAttachmentState ba; memset(&ba, 0, sizeof ba);        /* RGB only */
    ba.blendEnable = VK_TRUE;
    ba.srcColorBlendFactor = src; ba.dstColorBlendFactor = dst;
    ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO; ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.colorBlendOp = ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    VkPipelineColorBlendStateCreateInfo cb; memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dyn[3] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS };
    VkPipelineDynamicStateCreateInfo ds; memset(&ds, 0, sizeof ds);
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    ds.dynamicStateCount = src == VK_BLEND_FACTOR_CONSTANT_COLOR ? 3 : 2; ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gp; memset(&gp, 0, sizeof gp);
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vps; gp.pRasterizationState = &rs; gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &dss; gp.pColorBlendState = &cb; gp.pDynamicState = &ds;
    gp.layout = pl; gp.renderPass = rp;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g.d.dev, VK_NULL_HANDLE, 1, &gp, NULL, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    return p;
}

static int gfx_up(void)
{
    VkShaderModule vs, fs;
    const char *e;
    if (gx.pipe) return 1;
    if (gx.failed) return 0;
    gx.failed = 1;
    e = getenv("CS_GFX_BLOOM_T");
    gx.thresh = e && *e ? (float)strtod(e, NULL) : 0.72f;
    if (gx.thresh > 0.98f) gx.thresh = 0.98f;
    e = getenv("CS_GFX_WATER_DBG");  gx.wdbg = e && *e == '1' ? 1.0f : 0.0f;
    e = getenv("CS_GFX_AO_R");       gx.aor = e && *e ? (float)strtod(e, NULL) : 8.0f;
    e = getenv("CS_GFX_MBLUR_V0");   gx.mbv0 = e && *e ? (float)strtod(e, NULL) : 6.0f;    /* cruise: 1.3-3.8 (run 7024) */
    e = getenv("CS_GFX_MBLUR_V1");   gx.mbv1 = e && *e ? (float)strtod(e, NULL) : gx.mbv0 * 2.0f;

    VkSamplerCreateInfo si; memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = si.minFilter = VK_FILTER_LINEAR; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 16.0f;
    if (vkCreateSampler(g.d.dev, &si, NULL, &gx.samp) != VK_SUCCESS) return 0;
    vs = nv2a_vk_shader(&g.d, fullscreen_vert_spv, sizeof fullscreen_vert_spv);
    fs = nv2a_vk_shader(&g.d, gfx_bloom_frag_spv, sizeof gfx_bloom_frag_spv);
    if (!vs || !fs) return 0;
    {
        VkPhysicalDeviceProperties pr;
        vkGetPhysicalDeviceProperties(g.d.phys, &pr);
        gx.tsp = pr.limits.timestampPeriod;
        VkQueryPoolCreateInfo qi; memset(&qi, 0, sizeof qi);
        qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = 2;
        if (!pr.limits.timestampComputeAndGraphics || vkCreateQueryPool(g.d.dev, &qi, NULL, &gx.qp) != VK_SUCCESS)
            gx.qp = VK_NULL_HANDLE;
    }

    gx.pipe = gfx_make_pipe(vs, fs, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, g.rp, g.pl);   /* add, the back end's pass */
    gx.fill = gfx_make_pipe(vs, fs, VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ZERO, g.rp, g.pl);
    vkDestroyShaderModule(g.d.dev, vs, NULL);
    vkDestroyShaderModule(g.d.dev, fs, NULL);
    if (!gx.pipe) return 0;
    gx.failed = 0;
    fprintf(stderr, "[GFX] up: bloom threshold %.2f%s\n", gx.thresh, gx.shot ? ", shots on" : "");
    return 1;
}

/* The bloom chain: w x h RGBA16F, 6 levels. */
static int gfx_chain(uint32_t w, uint32_t h)
{
    if (gx.bl.img && gx.bw == w && gx.bh == h) return 1;
    if (gx.bl.img) { vkDeviceWaitIdle(g.d.dev); tex_destroy(&gx.bl); }
    memset(&gx.bl, 0, sizeof gx.bl);
    gx.bl.mips = 6;
    VkImageCreateInfo ii; memset(&ii, 0, sizeof ii);
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    ii.extent.width = w; ii.extent.height = h; ii.extent.depth = 1;
    ii.mipLevels = gx.bl.mips; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (vkCreateImage(g.d.dev, &ii, NULL, &gx.bl.img) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(g.d.dev, gx.bl.img, &mr);
    VkMemoryAllocateInfo ai; memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO; ai.allocationSize = mr.size;
    if (!nv2a_vk_memtype(g.d.phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &ai.memoryTypeIndex)
        || vkAllocateMemory(g.d.dev, &ai, NULL, &gx.bl.mem) != VK_SUCCESS) return 0;
    vkBindImageMemory(g.d.dev, gx.bl.img, gx.bl.mem, 0);
    VkImageViewCreateInfo vi; memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = gx.bl.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = ii.format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = gx.bl.mips; vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(g.d.dev, &vi, NULL, &gx.bl.view) != VK_SUCCESS) return 0;
    if (gx.skyb) { vkDestroyBuffer(g.d.dev, gx.skyb, NULL); vkFreeMemory(g.d.dev, gx.skym, NULL); gx.skyb = VK_NULL_HANDLE; }
    gx.sw = w >> 5 ? w >> 5 : 1; gx.sh = h >> 5 ? h >> 5 : 1;   /* level 5, read back for the sky colour */
    if (nv2a_vk_buffer_create(&g.d, (VkDeviceSize)gx.sw * gx.sh * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1,
                              &gx.skyb, &gx.skym) != VK_SUCCESS) gx.skyb = VK_NULL_HANDLE;
    gx.sky_pending = 0;
    gx.bw = w; gx.bh = h;
    return 1;
}

/* CS_GFX_SHOT: the target as <prefix>NNNNN<tag>.png. Target idle, TRANSFER_SRC. */
static void gfx_shot(const char *tag)
{
    VkBuffer b; VkDeviceMemory m; uint8_t *p; uint32_t w = g.d.width, h = g.d.height, i;
    char path[1024];
    if (nv2a_vk_buffer_create(&g.d, (VkDeviceSize)w * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &b, &m) != VK_SUCCESS)
        return;
    VkBufferImageCopy r; memset(&r, 0, sizeof r);
    r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; r.imageSubresource.layerCount = 1;
    r.imageExtent.width = w; r.imageExtent.height = h; r.imageExtent.depth = 1;
    VkCommandBuffer c = oneshot_begin();
    vkCmdCopyImageToBuffer(c, g.d.color_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b, 1, &r);
    oneshot_end(c);                                    /* waits idle: host may read */
    if (vkMapMemory(g.d.dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&p) == VK_SUCCESS) {
        for (i = 0; i < w * h; i++) {                  /* B G R A -> R G B, opaque */
            uint8_t t = p[4 * i]; p[4 * i] = p[4 * i + 2]; p[4 * i + 2] = t; p[4 * i + 3] = 255;
        }
        snprintf(path, sizeof path, "%s%05u%s.png", gx.shot, gx.seq, tag);
        stbi_write_png(path, (int)w, (int)h, 4, p, (int)w * 4);
        vkUnmapMemory(g.d.dev, m);
    }
    vkDestroyBuffer(g.d.dev, b, NULL); vkFreeMemory(g.d.dev, m, NULL);
}

/* An IEEE half (the chain is RGBA16F) to float. */
static float gfx_half(uint16_t h)
{
    int e = (h >> 10) & 31, m = h & 1023;
    float f = e ? ldexpf((float)(m | 1024), e - 25) : ldexpf((float)m, -24);
    return (h & 0x8000) ? -f : f;
}

/* ---- per-pixel lighting, specular, sky-matched ambient (gfx_lit.glsl) ----- */

static int gfx_lit_up(void)
{
    VkPipelineLayout pl;
    const char *e;
    if (gfx_pl_lit) return 1;
    if (gx.lit_failed) return 0;
    gx.lit_failed = 1;
    e = getenv("CS_GFX_SHINE");
    gx.shine = e && *e ? (float)strtod(e, NULL) : 16.0f;   /* 48 rarely met the chase view */
    gfx_vs_lit = nv2a_vk_shader(&g.d, nv2a_bk_rc_lit_vert_spv, sizeof nv2a_bk_rc_lit_vert_spv);
    gfx_fs_lit = nv2a_vk_shader(&g.d, nv2a_bk_rc_lit_frag_spv, sizeof nv2a_bk_rc_lit_frag_spv);
    if (!gfx_vs_lit || !gfx_fs_lit) return 0;
    VkDescriptorSetLayoutBinding lb; memset(&lb, 0, sizeof lb);
    lb.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; lb.descriptorCount = 1;
    lb.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo lci; memset(&lci, 0, sizeof lci);
    lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO; lci.bindingCount = 1; lci.pBindings = &lb;
    if (vkCreateDescriptorSetLayout(g.d.dev, &lci, NULL, &gx.ldsl) != VK_SUCCESS) return 0;
    /* set 0 and the push range exactly as pl_rc: vk_draw's binds and pushes with
       pl_rc stay valid for the lit pipelines (layout compatibility) */
    VkDescriptorSetLayout sl[2] = { g.dsl_rc, gx.ldsl };
    VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(BkPush) };
    VkPipelineLayoutCreateInfo plci; memset(&plci, 0, sizeof plci);
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 2; plci.pSetLayouts = sl; plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(g.d.dev, &plci, NULL, &pl) != VK_SUCCESS) return 0;
    if (nv2a_vk_buffer_create(&g.d, (VkDeviceSize)GFX_USLOTS * NSL * GFX_USTRIDE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 1,
                              &gx.ubuf, &gx.umem) != VK_SUCCESS
            || vkMapMemory(g.d.dev, gx.umem, 0, VK_WHOLE_SIZE, 0, (void **)&gx.umap) != VK_SUCCESS) return 0;
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1 };
    VkDescriptorPoolCreateInfo pi; memset(&pi, 0, sizeof pi);
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO; pi.maxSets = 1; pi.poolSizeCount = 1; pi.pPoolSizes = &ps;
    if (vkCreateDescriptorPool(g.d.dev, &pi, NULL, &gx.lpool) != VK_SUCCESS) return 0;
    VkDescriptorSetAllocateInfo ai; memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = gx.lpool; ai.descriptorSetCount = 1; ai.pSetLayouts = &gx.ldsl;
    if (vkAllocateDescriptorSets(g.d.dev, &ai, &gx.lset) != VK_SUCCESS) return 0;
    VkDescriptorBufferInfo bi = { gx.ubuf, 0, sizeof(GfxUbo) };
    VkWriteDescriptorSet w; memset(&w, 0, sizeof w);
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w.dstSet = gx.lset; w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; w.pBufferInfo = &bi;
    vkUpdateDescriptorSets(g.d.dev, 1, &w, 0, NULL);
    gfx_pl_lit = pl;                                   /* make_pipeline may now build rc == 2 */
    gx.lit_failed = 0;
    fprintf(stderr, "[GFX] lit up: shine %.0f%s\n", gx.shine, gx.ab ? ", A/B every other frame" : "");
    return 1;
}

/* gx.u into a slot of the current arena slice (a new recording, serial, starts the slice's slots). */
static void gfx_uput(void)
{
    if (gx.u_serial != g.serial + 1) gx.uslot = 0;   /* a new recording */
    if (gx.uslot == GFX_USLOTS) { finish_frame(0); gx.flushes++; gx.uslot = 0; }   /* full */
    gx.u_serial = g.serial + 1;
    gx.ucur = ((uint32_t)asl.cur * GFX_USLOTS + gx.uslot++) * GFX_USTRIDE;
    memcpy(gx.umap + gx.ucur, &gx.u, sizeof gx.u);
}

/* vk_draw: draw this combiner batch with the lit shaders? Yes when a lighting
   upgrade is on and the batch's program lit with the sun (world normals set). */
static int gfx_lit(const Nv2aBatch *b)
{
    float ppl = gfx_on(NV2A_GFX_PPL), sp = gfx_on(NV2A_GFX_SPECULAR), am = gfx_on(NV2A_GFX_AMBIENT);
    const float *n = b->extra[0].nrm, *c, *m;
    GfxUbo u;
    int i;
    if (ppl + sp + am <= 0.0f || gx.ab_off || (n[0] == 0.0f && n[1] == 0.0f && n[2] == 0.0f) || !gfx_lit_up())
        return 0;
    c = nv2a_vsh_constant(100);                        /* Crimson Skies: c[100] sun direction */
    m = nv2a_vsh_constant(104);                        /* c[104] material, times c[101] sun colour */
    for (i = 0; i < 3; i++) {
        u.sun_dir[i] = c[i];
        u.sun[i] = nv2a_vsh_constant(101)[i] * m[i];
        u.amb[i] = nv2a_vsh_constant(102)[i];          /* c[102] ambient */
        u.eye[i] = nv2a_vsh_constant(114)[i];          /* c[114] eye position */
        u.sky[i] = gx.sky[i];
    }
    u.sun_dir[3] = ppl; u.sun[3] = sp; u.amb[3] = am; u.eye[3] = gx.shine; u.sky[3] = 0.0f;
    /* Each light state of a recording gets its own slot (the game changes c[101..104]
       between objects); per arena slice, reused once the slice's fence passed. */
    if (gx.u_serial != g.serial + 1 || memcmp(&u, &gx.u, sizeof u)) { gx.u = u; gfx_uput(); }
    gx.ldraws++;
    return 1;
}

/* vk_draw, after set 0: the light UBO as set 1. */
static void gfx_lit_bind(void)
{
    if (gx.u_serial != g.serial + 1) gfx_uput();   /* the slice moved on since gfx_lit: re-place it */
    vkCmdBindDescriptorSets(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gfx_pl_lit, 1, 1, &gx.lset, 1, &gx.ucur);
}

/* ---- depth effects: AO, sun rays, dynamic light, motion blur (gfx_post.frag) ---- */

typedef struct { float inv_vp[16], prev_vp[16], px[4], vp[4], zp[4], sun[4], amt[4], sunc[4], nl[4],
                 vpm[16], eye[4], sund[4], sea[4], skyc[4], l[32][4]; } GfxPost;   /* gfx_post.frag's POST */

/* CS_GFX_P8AB=1 with CS_GFX_AB=1 (test): the P8 terrain lightmap left undecoded on the A/B
   "off" frames (tex_src_bytes), for before/after stills of the decode. */
static int gfx_p8_off(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("CS_GFX_P8AB"); on = e && *e == '1'; }
    return on && gx.ab && gx.ab_off;
}

/* Shadows (NOCOL_SCALE in the back end): the game's shadow map at 4x (2x at 0.5). */
static uint32_t gfx_nocol_scale(void)
{
    float a = gx.ab && gx.ab_off ? 0.0f : gfx_on(NV2A_GFX_SHADOWS);   /* CS_GFX_AB: off every other frame */
    return NOCOL_SCALE * (a >= 1.0f ? 4u : a > 0.0f ? 2u : 1u);
}

static int gfx_depth_fx(void)
{
    return gfx_on(NV2A_GFX_AO) > 0.0f || gfx_on(NV2A_GFX_SUNRAYS) > 0.0f || gfx_on(NV2A_GFX_DYNLIGHT) > 0.0f
        || gfx_on(NV2A_GFX_MBLUR) > 0.0f || gfx_on(NV2A_GFX_WATER) > 0.0f;
}

/* Row-major 4x4 inverse (Gauss-Jordan, partial pivot); 0 if singular. */
static int gfx_inv4(const float *m, float *out)
{
    double a[4][8];
    int i, j, k;
    for (i = 0; i < 4; i++) for (j = 0; j < 8; j++) a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i);
    for (i = 0; i < 4; i++) {
        int p = i;
        for (k = i + 1; k < 4; k++) if (fabs(a[k][i]) > fabs(a[p][i])) p = k;
        if (fabs(a[p][i]) < 1e-12) return 0;
        for (j = 0; j < 8; j++) { double t = a[i][j]; a[i][j] = a[p][j]; a[p][j] = t; }
        for (j = 7; j >= i; j--) a[i][j] /= a[i][i];
        for (k = 0; k < 4; k++) if (k != i) for (j = 7; j >= i; j--) a[k][j] -= a[k][i] * a[i][j];
    }
    for (i = 0; i < 4; i++) for (j = 0; j < 4; j++) out[i * 4 + j] = (float)a[i][j + 4];
    return 1;
}

/* Row-major m into a GLSL (column-major) mat4. */
static void gfx_col(const float *m, float *o)
{
    int i, j;
    for (i = 0; i < 4; i++) for (j = 0; j < 4; j++) o[j * 4 + i] = m[i * 4 + j];
}

static int gfx_post_up(void)
{
    int i;
    if (gx.pp[0]) return 1;
    if (gx.post_failed) return 0;
    gx.post_failed = 1;
    VkAttachmentDescription at; memset(&at, 0, sizeof at);   /* the target, as the back end's pass keeps it */
    at.format = VK_FORMAT_B8G8R8A8_UNORM; at.samples = VK_SAMPLE_COUNT_1_BIT;
    at.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at.initialLayout = at.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkAttachmentReference cr = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp; memset(&sp, 0, sizeof sp);
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr;
    VkSubpassDependency dep[2]; memset(dep, 0, sizeof dep);
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL; dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].srcSubpass = 0; dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                         | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo rp; memset(&rp, 0, sizeof rp);
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp.attachmentCount = 1; rp.pAttachments = &at; rp.subpassCount = 1; rp.pSubpasses = &sp;
    rp.dependencyCount = 2; rp.pDependencies = dep;
    if (vkCreateRenderPass(g.d.dev, &rp, NULL, &gx.rpp) != VK_SUCCESS) return 0;
    VkDescriptorSetLayoutBinding lb[3]; memset(lb, 0, sizeof lb);
    for (i = 0; i < 3; i++) {
        lb[i].binding = (uint32_t)i; lb[i].descriptorCount = 1; lb[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        lb[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    }
    VkDescriptorSetLayoutCreateInfo lci; memset(&lci, 0, sizeof lci);
    lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO; lci.bindingCount = 3; lci.pBindings = lb;
    if (vkCreateDescriptorSetLayout(g.d.dev, &lci, NULL, &gx.pdsl) != VK_SUCCESS) return 0;
    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4 };
    VkPipelineLayoutCreateInfo plci; memset(&plci, 0, sizeof plci);
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1; plci.pSetLayouts = &gx.pdsl; plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(g.d.dev, &plci, NULL, &gx.ppl) != VK_SUCCESS) return 0;
    VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 }, { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1 } };
    VkDescriptorPoolCreateInfo pi; memset(&pi, 0, sizeof pi);
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO; pi.maxSets = 1; pi.poolSizeCount = 2; pi.pPoolSizes = ps;
    if (vkCreateDescriptorPool(g.d.dev, &pi, NULL, &gx.ppool) != VK_SUCCESS) return 0;
    VkDescriptorSetAllocateInfo ai; memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = gx.ppool; ai.descriptorSetCount = 1; ai.pSetLayouts = &gx.pdsl;
    if (vkAllocateDescriptorSets(g.d.dev, &ai, &gx.pset) != VK_SUCCESS) return 0;
    if (nv2a_vk_buffer_create(&g.d, sizeof(GfxPost), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 1, &gx.pbuf, &gx.pmem) != VK_SUCCESS
            || vkMapMemory(g.d.dev, gx.pmem, 0, VK_WHOLE_SIZE, 0, (void **)&gx.pmap) != VK_SUCCESS) return 0;
    VkSamplerCreateInfo si; memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = si.minFilter = VK_FILTER_NEAREST; si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(g.d.dev, &si, NULL, &gx.nsamp) != VK_SUCCESS) return 0;
    VkShaderModule vs = nv2a_vk_shader(&g.d, fullscreen_vert_spv, sizeof fullscreen_vert_spv);
    VkShaderModule fs = nv2a_vk_shader(&g.d, gfx_post_frag_spv, sizeof gfx_post_frag_spv);
    if (!vs || !fs) return 0;
    /* modes 0 motion blur (alpha), 1 AO (multiply), 2 sun rays (add), 3 dynamic light (dst * src + dst) */
    gx.pp[1] = gfx_make_pipe(vs, fs, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_SRC_COLOR, gx.rpp, gx.ppl);
    gx.pp[2] = gfx_make_pipe(vs, fs, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, gx.rpp, gx.ppl);
    gx.pp[3] = gfx_make_pipe(vs, fs, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE, gx.rpp, gx.ppl);
    gx.pp[0] = gfx_make_pipe(vs, fs, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, gx.rpp, gx.ppl);
    gx.pw = gfx_make_pipe(vs, fs, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, gx.rpp, gx.ppl);
    vkDestroyShaderModule(g.d.dev, vs, NULL);
    vkDestroyShaderModule(g.d.dev, fs, NULL);
    if (!gx.pp[0] || !gx.pp[1] || !gx.pp[2] || !gx.pp[3] || !gx.pw) { gx.pp[0] = VK_NULL_HANDLE; return 0; }
    gx.post_failed = 0;
    fprintf(stderr, "[GFX] post up: AO radius %.1f, motion blur %.0f..%.0f units/frame\n", gx.aor, gx.mbv0, gx.mbv1);
    return 1;
}

/* The scene's depth image: sampled (1) or attached (0), recorded into the frame. */
static void gfx_depth(int ro)
{
    VkImageMemoryBarrier b; memset(&b, 0, sizeof b);
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = ro ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    b.newLayout = ro ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    b.srcAccessMask = ro ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT;
    b.dstAccessMask = ro ? VK_ACCESS_SHADER_READ_BIT
                         : VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = g.ds_img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(g.cmd, ro ? VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         ro ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                         0, 0, NULL, 0, NULL, 1, &b);
}

/* The colour-only pass on the current target. */
static int gfx_post_begin(void)
{
    if (!gx.fbp || gx.fbp_view != g.d.color_view || gx.fbp_w != g.d.width || gx.fbp_h != g.d.height) {
        if (gx.fbp) vkDestroyFramebuffer(g.d.dev, gx.fbp, NULL);   /* earlier frames are done: every submit waits */
        VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, gx.rpp, 1,
                                       &g.d.color_view, g.d.width, g.d.height, 1 };
        gx.fbp = VK_NULL_HANDLE;
        if (vkCreateFramebuffer(g.d.dev, &fi, NULL, &gx.fbp) != VK_SUCCESS) return 0;
        gx.fbp_view = g.d.color_view; gx.fbp_w = g.d.width; gx.fbp_h = g.d.height;
    }
    VkRenderPassBeginInfo rb; memset(&rb, 0, sizeof rb);
    rb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rb.renderPass = gx.rpp; rb.framebuffer = gx.fbp;
    rb.renderArea.extent.width = g.d.width; rb.renderArea.extent.height = g.d.height;
    vkCmdBeginRenderPass(g.cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp = { 0, 0, (float)g.d.width, (float)g.d.height, 0, 1 };
    VkRect2D sc = { { 0, 0 }, { g.d.width, g.d.height } };
    vkCmdSetViewport(g.cmd, 0, 1, &vp);
    vkCmdSetScissor(g.cmd, 0, 1, &sc);
    return 1;
}

static void gfx_pass_begin(void);

/* Test only (CS_GFX_SHOT): the target between two depth effects. */
static void gfx_stage_shot(const char *tag)
{
    vkCmdEndRenderPass(g.cmd);
    gfx_depth(0);
    gfx_pass_begin();
    finish_frame(0);
    gfx_shot(tag);
    begin_frame();
    nv2a_vk_end_pass(g.cmd);
    gfx_depth(1);
    gfx_post_begin();
}

/* zn = a + b / z_eye, from the captured camera: clip z (VP row 2) = a * view z (V row 2) + b. */
static void gfx_zab(float *a, float *b)
{
    const float *v2 = &gx.v[8];
    *a = (gx.vp[8] * v2[0] + gx.vp[9] * v2[1] + gx.vp[10] * v2[2]) / (v2[0] * v2[0] + v2[1] * v2[1] + v2[2] * v2[2]);
    *b = gx.vp[11] - *a * v2[3];
}

/* The UBO for this frame's depth effects; 0 without a camera yet. */
static int gfx_post_fill(void)
{
    GfxPost u;
    float inv[16], sx, sy, a, b, c[4], p[4];
    const float *c58 = nv2a_vsh_constant(58), *c59 = nv2a_vsh_constant(59), *L = nv2a_vsh_constant(100);
    int i, k;
    if (!gx.have_vp || !gfx_inv4(gx.vp, inv)) return 0;
    memset(&u, 0, sizeof u);
    sx = (float)g.d.width / (float)g.surf.width; sy = (float)g.d.height / (float)g.surf.height;
    gfx_col(inv, u.inv_vp);
    gfx_col(gx.have_prev ? gx.prev_vp : gx.vp, u.prev_vp);
    u.px[0] = 1.0f / (float)g.d.width; u.px[1] = 1.0f / (float)g.d.height; u.px[2] = sx; u.px[3] = sy;
    u.vp[0] = c58[0]; u.vp[1] = c58[1]; u.vp[2] = c59[0]; u.vp[3] = c59[1];
    gfx_zab(&a, &b);
    u.zp[0] = a; u.zp[1] = b; u.zp[2] = fabsf(1.0f - a) > 1e-9f ? b / (1.0f - a) : 1e9f;
    {   /* focal length in target px: |VP row 1| / |V row 1| * |c58.y| * sy */
        float r = sqrtf(gx.vp[4] * gx.vp[4] + gx.vp[5] * gx.vp[5] + gx.vp[6] * gx.vp[6]);
        float q = sqrtf(gx.v[4] * gx.v[4] + gx.v[5] * gx.v[5] + gx.v[6] * gx.v[6]);
        u.zp[3] = q > 0.0f ? r / q * fabsf(c58[1]) * sy : 1.0f;
    }
    for (k = 0; k < 3; k++) p[k] = gx.eye[k] + L[k] * u.zp[2] * 0.9f;   /* the sun: far along c[100] */
    p[3] = 1.0f;
    for (i = 0; i < 4; i++) c[i] = gx.vp[i * 4] * p[0] + gx.vp[i * 4 + 1] * p[1] + gx.vp[i * 4 + 2] * p[2] + gx.vp[i * 4 + 3];
    if (c[3] > 0.0f) {
        u.sun[0] = (c[0] / c[3] * c58[0] + c59[0]) * sx; u.sun[1] = (c[1] / c[3] * c58[1] + c59[1]) * sy; u.sun[2] = 1.0f;
    }
    u.sun[3] = gfx_on(NV2A_GFX_SUNRAYS);
    u.amt[0] = gfx_on(NV2A_GFX_AO); u.amt[1] = gfx_on(NV2A_GFX_DYNLIGHT); u.amt[3] = gx.aor;
    u.amt[2] = gfx_on(NV2A_GFX_MBLUR) * (gx.mbv1 > gx.mbv0 ? fminf(fmaxf((gx.speed - gx.mbv0) / (gx.mbv1 - gx.mbv0), 0.0f), 1.0f)
                                                            : (gx.speed >= gx.mbv0 ? 1.0f : 0.0f));
    for (k = 0; k < 3; k++) u.sunc[k] = nv2a_vsh_constant(101)[k];
    u.nl[0] = (float)gx.nl;
    gfx_col(gx.vp, u.vpm);
    for (k = 0; k < 3; k++) { u.eye[k] = gx.eye[k]; u.sund[k] = L[k]; u.skyc[k] = gx.sky[k]; }
    u.sea[0] = gx.sea_y; u.sea[1] = (float)gx.frame / 30.0f;
    u.sea[2] = gx.have_sea ? gfx_on(NV2A_GFX_WATER) : 0.0f;
    u.sea[3] = gx.wdbg;                               /* CS_GFX_WATER_DBG: height/depth colours */
    for (i = 0; i < gx.nl; i++) {
        float zl = b / (gx.lt[i][2] - a);              /* the light's eye depth */
        u.l[2 * i][0] = gx.lt[i][0]; u.l[2 * i][1] = gx.lt[i][1]; u.l[2 * i][2] = zl;
        u.l[2 * i][3] = fmaxf(gx.lt[i][3] * zl / u.zp[3], 1.0f) * 3.0f;   /* reach: 3x the sprite's world size */
        for (k = 0; k < 3; k++) u.l[2 * i + 1][k] = gx.lt[i][4 + k];
    }
    memcpy(gx.pmap, &u, sizeof u);
    return 1;
}

/* ---- the scene hook ------------------------------------------------------ */

static int gfx_lighting(void)
{
    return gfx_on(NV2A_GFX_PPL) > 0.0f || gfx_on(NV2A_GFX_SPECULAR) > 0.0f || gfx_on(NV2A_GFX_AMBIENT) > 0.0f;
}

/* > 0: a 3D view covering part of the screen was drawn this frame or the last one. The
   scene effects below know one camera over the whole target, so a split screen has none. */
static int s_split_view;

/* vk_draw, after ensure_target: is this the first draw after the 3D scene? */
static int gfx_scene_due(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *rs = b->state;
    if (s->clip_w && rs && rs->depth_test_enable
        && (s->clip_w == s->width || s->clip_h == s->height
            || (s->clip_w * 2 == s->width && s->clip_h * 2 == s->height)))
        s_split_view = 2;
    if (b->extra && b->count) {                        /* a water batch: position, no normal */
        const float *n = b->extra[0].nrm, *w = b->extra[0].wpos;
        if (n[0] == 0.0f && n[1] == 0.0f && n[2] == 0.0f && (w[0] != 0.0f || w[1] != 0.0f || w[2] != 0.0f)) {
            if (!gx.sea_n || w[1] < gx.sea_min) gx.sea_min = w[1];
            if (!gx.sea_n || w[1] > gx.sea_max) gx.sea_max = w[1];
            gx.sea_sum += w[1]; gx.sea_n++;
        }
    }
    if (b->extra && gfx_lighting()) {                  /* the normals' data path */
        uint32_t i;
        for (i = 0; i < b->count; i++) {
            const float *n = b->extra[i].nrm;
            float l = n[0] * n[0] + n[1] * n[1] + n[2] * n[2];
            if (l > 0.0f) { gx.lit++; gx.nlen += sqrt(l); }
        }
        gx.verts += b->count;
    }
    if (rs && rs->depth_test_enable && !s->swizzled && b->combiner && (!rs->blend_enable || rs->blend_dst == 0x303u))
        gx.fogc = b->combiner->fog_color;    /* opaque/over draws: multiply decals fog to white, additive to black */
    if (rs && rs->depth_test_enable && !s->swizzled) {
        const float *w0 = nv2a_vsh_constant(110), *w1 = nv2a_vsh_constant(111), *w2 = nv2a_vsh_constant(112);
        if (!gx.have_vp && w0[0] == 1.0f && w1[1] == 1.0f && w2[2] == 1.0f && w0[1] == 0.0f && w0[2] == 0.0f
                && w0[3] == 0.0f && w1[0] == 0.0f && w1[2] == 0.0f && w1[3] == 0.0f && w2[0] == 0.0f && w2[1] == 0.0f
                && w2[3] == 0.0f) {                    /* identity world (terrain): c[96..99] = VP, c[106..108] = V */
            int k;
            const float *e = nv2a_vsh_constant(114), *vw = nv2a_vsh_constant(99);
            float ew = vw[0] * e[0] + vw[1] * e[1] + vw[2] * e[2] + vw[3];   /* clip w at the eye: 0 for the camera */
            if (fabsf(ew) > 1e-3f * (1.0f + fabsf(e[0]) + fabsf(e[1]) + fabsf(e[2]))) { gx.cam_rej++; goto cam_done; }
            for (k = 0; k < 4; k++) memcpy(&gx.vp[4 * k], nv2a_vsh_constant(96 + (uint32_t)k), 16);
            for (k = 0; k < 3; k++) memcpy(&gx.v[4 * k], nv2a_vsh_constant(106 + (uint32_t)k), 16);
            memcpy(gx.eye, nv2a_vsh_constant(114), 12);
            gx.have_vp = 1;
        }
cam_done:
        /* an additive effect draw (explosion, flak, muzzle flash, glow): a light */
        if (rs->blend_enable && rs->blend_dst == 1u && gx.nl < 16 && gfx_on(NV2A_GFX_DYNLIGHT) > 0.0f) {
            float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, z = 0, c[3] = { 0, 0, 0 }, sx, sy;
            uint32_t i;
            for (i = 0; i < b->count; i++) {
                const Nv2aVertex *v = &b->vertices[i];
                float al = (float)(v->diffuse >> 24) / 255.0f;
                x0 = fminf(x0, v->x); x1 = fmaxf(x1, v->x); y0 = fminf(y0, v->y); y1 = fmaxf(y1, v->y);
                z += v->z / 16777215.0f;
                c[0] += al * (float)((v->diffuse >> 16) & 255) / 255.0f;
                c[1] += al * (float)((v->diffuse >> 8) & 255) / 255.0f;
                c[2] += al * (float)(v->diffuse & 255) / 255.0f;
            }
            sx = (float)g.d.width / (float)s->width; sy = (float)g.d.height / (float)s->height;
            if (b->count && z / (float)b->count < 0.9999f) {
                float *l = gx.lt[gx.nl++];
                l[0] = 0.5f * (x0 + x1) * sx; l[1] = 0.5f * (y0 + y1) * sy; l[2] = z / (float)b->count;
                l[3] = 0.5f * fmaxf((x1 - x0) * sx, (y1 - y0) * sy);
                l[4] = c[0] / (float)b->count; l[5] = c[1] / (float)b->count; l[6] = c[2] / (float)b->count;
            }
        }
    }
    if (gx.done || s->swizzled || s_split_view) return 0;
    if (rs && rs->depth_test_enable) { gx.z_va = s->color_va; return 0; }
    return gx.z_va && gx.z_va == s->color_va;
}

/* vk_flip: a new frame (vk_flip's finish_frame left the queue idle). */
static void gfx_flip(void)
{
    int lit = gfx_lighting(), k;
    gx.z_va = 0; gx.done = 0; s_fill_ok = 0; s_fill_drawn_va = 0;
    if (s_split_view) s_split_view--;
    if (gx.have_vp) {                                  /* the far plane: zn = 1 */
        float a, b;
        gfx_zab(&a, &b);
        if (fabsf(1.0f - a) > 1e-9f) gx.far = b / (1.0f - a);
    }
    if (gx.ab) gx.ab_off = !gx.ab_off;            /* CS_GFX_AB: the coming frame's state (DRAWDIST below reads it) */
    if (gx.ab && getenv("CS_GFX_AB_PACK")) { static const char *pd; int i; if (!pd) pd = g.pack_dir; g.pack_dir = gx.ab_off ? NULL : pd; vkDeviceWaitIdle(g.d.dev); for (i = 0; i < TEXC_CAP; i++) if (g.tc[i].t.img) tc_free(&g.tc[i]); }   /* CS_GFX_AB_PACK=1 (test, hdworld): NV2A_TEX_PACK off on the off frames, cache dropped so both frames decode afresh */
    {   /* DRAWDIST: the game's linear fog (end = 1 / c[115].y) pushed out, short of the far plane */
        float dd = gx.ab && gx.ab_off ? 0.0f : gfx_on(NV2A_GFX_DRAWDIST);
        if (dd > 0.0f || gx.dd_on) {
            float raw = nv2a_vsh_set_const_scale(115, 1, 1.0f), f = 1.0f;
            gx.fog_end = raw > 0.0f ? 1.0f / raw : 0.0f;
            if (dd > 0.0f && raw > 0.0f && gx.far > 0.0f) {
                float end = fminf(gx.fog_end * (1.0f + 2.0f * dd), 0.95f * gx.far);
                if (end > gx.fog_end) { f = gx.fog_end / end; gx.fog_end = end; }
            }
            nv2a_vsh_set_const_scale(115, 1, f);
            gx.dd_on = dd > 0.0f;
        }
    }
    if (gx.have_vp) {                                  /* this frame's camera becomes "last frame" */
        if (gx.have_prev) {
            float d[3];
            for (k = 0; k < 3; k++) d[k] = gx.eye[k] - gx.prev_eye[k];
            gx.speed = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        }
        memcpy(gx.prev_vp, gx.vp, sizeof gx.vp); memcpy(gx.prev_eye, gx.eye, sizeof gx.eye);
        gx.have_prev = 1;
    } else gx.have_prev = 0;
    gx.have_vp = 0; gx.nl = 0; gx.frame++;
    if (gx.sea_n) { gx.sea_y = gx.sea_min; gx.have_sea = 1; }   /* ponytail: the lowest water batch is the sea */
    if (gx.qpending) {
        uint64_t t[2];
        gx.qpending = 0;
        if (vkGetQueryPoolResults(g.d.dev, gx.qp, 0, 2, sizeof t, t, sizeof t[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS
                && t[1] >= t[0]) {
            gx.ms += (double)(t[1] - t[0]) * gx.tsp * 1e-6;
            if (++gx.n == 150) {
                fprintf(stderr, "[GFX] post %.3f ms GPU (bloom, %ux%u, mean of 150)\n", gx.ms / 150.0,
                        g.d.width, g.d.height);
                gx.ms = 0; gx.n = 0;
            }
        }
    }
    if (gx.sky_pending) {                              /* the sky: top third of the chain's level 5 */
        uint16_t *p;
        gx.sky_pending = 0;
        if (vkMapMemory(g.d.dev, gx.skym, 0, VK_WHOLE_SIZE, 0, (void **)&p) == VK_SUCCESS) {
            float a[3] = { 0, 0, 0 };
            uint32_t x, y, rows = gx.sh / 3 ? gx.sh / 3 : 1, k;
            for (y = 0; y < rows; y++)
                for (x = 0; x < gx.sw; x++)
                    for (k = 0; k < 3; k++) a[k] += gfx_half(p[4 * (y * gx.sw + x) + k]);
            vkUnmapMemory(g.d.dev, gx.skym);
            for (k = 0; k < 3; k++) {
                float v = a[k] / (float)(rows * gx.sw);
                gx.sky[k] = gx.sky[0] + gx.sky[1] + gx.sky[2] > 0.0f ? 0.9f * gx.sky[k] + 0.1f * v : v;
            }
        }
    }
    nv2a_vsh_set_world_out(lit || gfx_on(NV2A_GFX_WATER) > 0.0f ? 100 : 0, 110);   /* sun c[100], world rows c[110..112] */
    if ((lit || gfx_depth_fx() || gx.dd_on) && ++gx.flips % 150 == 0) {
        fprintf(stderr, "[GFX] lit: %llu of %llu combiner vertices, mean |n| %.3f; %u lit draws, %u arena flushes;"
                        " cam rejected %u; sky %.2f %.2f %.2f; speed %.1f; far %.0f fog end %.0f; sea y %.1f (min %.1f avg %.1f max %.1f, %u batches)\n",
                (unsigned long long)gx.lit, (unsigned long long)gx.verts, gx.lit ? gx.nlen / (double)gx.lit : 0.0,
                gx.ldraws, gx.flushes, gx.cam_rej, gx.sky[0], gx.sky[1], gx.sky[2], gx.speed, gx.far, gx.fog_end,
                gx.sea_y, gx.sea_min, gx.sea_n ? gx.sea_sum / (float)gx.sea_n : 0.0f, gx.sea_max, gx.sea_n);
        gx.lit = gx.verts = 0; gx.nlen = 0; gx.ldraws = gx.flushes = 0; gx.cam_rej = 0;
    }
    gx.sea_sum = 0.0f; gx.sea_n = 0;
}

/* The back end's render pass again on the current target, as begin_frame opens it.
   ponytail: a copy of begin_frame's pass lines; share them if a third caller appears. */
static void gfx_pass_begin(void)
{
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
    g.bound = VK_NULL_HANDLE;                          /* the next vk_draw binds its own */
}

/* The scene effects, on the current target, before the HUD: recorded into the
   frame's own command buffer (pass ends, chain, pass resumes), no extra submit. */
static void gfx_scene_post(void)
{
    uint32_t w = g.d.width, h = g.d.height, k;
    int j;
    float bloom = gfx_on(NV2A_GFX_BLOOM);
    int shoot;
    gx.done = 1;
    if (!gfx_up() || !gfx_chain(w / 2 ? w / 2 : 1, h / 2 ? h / 2 : 1)) return;
    k = gx.posts++ % gx.every;
    shoot = gx.shot && (gx.ab ? k < 2 : k == 0);
    if (shoot) {                                       /* test only: the scene alone */
        finish_frame(0);
        gfx_shot(gx.ab ? (gx.ab_off ? "off" : "on") : "a");
        if (gx.ab && k == 1) gx.seq++;
    }
    begin_frame();                                     /* no-op while the frame records */
    nv2a_vk_end_pass(g.cmd);                           /* target -> TRANSFER_SRC (the pass's final layout) */
    pf_pass();
    if (gx.qp) {
        vkCmdResetQueryPool(g.cmd, gx.qp, 0, 2);
        vkCmdWriteTimestamp(g.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gx.qp, 0);   /* after the scene's own work */
    }
    mip_barrier(g.cmd, gx.bl.img, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageBlit r; memset(&r, 0, sizeof r);           /* target -> chain level 0, half size */
    r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1;
    r.srcOffsets[1].x = (int32_t)w; r.srcOffsets[1].y = (int32_t)h; r.srcOffsets[1].z = 1;
    r.dstOffsets[1].x = (int32_t)gx.bw; r.dstOffsets[1].y = (int32_t)gx.bh; r.dstOffsets[1].z = 1;
    vkCmdBlitImage(g.cmd, g.d.color_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   gx.bl.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r, VK_FILTER_LINEAR);
    mip_barrier(g.cmd, gx.bl.img, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    tex_mips_rec(g.cmd, &gx.bl, gx.bw, gx.bh);         /* levels 1-5; all SHADER_READ_ONLY */
    if (gx.skyb && gfx_on(NV2A_GFX_AMBIENT) > 0.0f) { /* level 5 -> host: next frame's sky colour */
        VkBufferImageCopy c; memset(&c, 0, sizeof c);
        c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.imageSubresource.mipLevel = 5;
        c.imageSubresource.layerCount = 1;
        c.imageExtent.width = gx.sw; c.imageExtent.height = gx.sh; c.imageExtent.depth = 1;
        mip_barrier(g.cmd, gx.bl.img, 5, 1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    0, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdCopyImageToBuffer(g.cmd, gx.bl.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, gx.skyb, 1, &c);
        mip_barrier(g.cmd, gx.bl.img, 5, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    0, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        gx.sky_pending = 1;
    }
    if (gfx_depth_fx() && gfx_post_up() && gfx_post_fill()) {   /* AO, sun rays, dynamic light, motion blur */
        static const char *const tag[5] = { "mb", "ao", "sr", "dl", "wa" };
        static const Nv2aGfx fx[5] = { NV2A_GFX_MBLUR, NV2A_GFX_AO, NV2A_GFX_SUNRAYS, NV2A_GFX_DYNLIGHT, NV2A_GFX_WATER };
        static const int order[5] = { 4, 0, 1, 2, 3 };   /* water, motion blur, AO, sun rays, dynamic light */
        VkDescriptorImageInfo ii[2] = { { gx.samp, gx.bl.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                                        { gx.nsamp, g.ds_dview, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL } };
        VkDescriptorBufferInfo bi = { gx.pbuf, 0, sizeof(GfxPost) };
        VkWriteDescriptorSet wd[3]; memset(wd, 0, sizeof wd);
        for (k = 0; k < 3; k++) {
            wd[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wd[k].dstSet = gx.pset; wd[k].dstBinding = k;
            wd[k].descriptorCount = 1;
            wd[k].descriptorType = k < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            if (k < 2) wd[k].pImageInfo = &ii[k]; else wd[k].pBufferInfo = &bi;
        }
        vkUpdateDescriptorSets(g.d.dev, 3, wd, 0, NULL);   /* earlier frames are done: every submit waits */
        gfx_depth(1);
        if (gfx_post_begin()) {
            for (j = 0; j < 5; j++) {
                int32_t mode = order[j];
                k = (uint32_t)mode;
                if (gfx_on(fx[k]) <= 0.0f || (k == 4 && !gx.have_sea)) continue;
                vkCmdBindPipeline(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, k == 4 ? gx.pw : gx.pp[k]);
                vkCmdBindDescriptorSets(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gx.ppl, 0, 1, &gx.pset, 0, NULL);
                vkCmdPushConstants(g.cmd, gx.ppl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &mode);
                vkCmdDraw(g.cmd, 3, 1, 0, 0);
                if (shoot && !gx.ab) gfx_stage_shot(tag[k]);
            }
            vkCmdEndRenderPass(g.cmd);
        }
        gfx_depth(0);
    }
    pf_mark(g.cmd, PK_POST);
    gfx_pass_begin();
    if (gx.fill && gx.fogc && s_fill_ok) {
        /* Pixels no draw wrote this frame (stencil 0 since the game's Z+stencil clear; e.g. CH levels, camera below
           the sky's base disc at y 0: the band between the 1800 far clip and the horizon) get the fog colour. On
           Xbox they keep old pixels, which are the fog colour there (the base disc's colour) as a rule; here they
           kept whatever was last drawn (sunset sky, bloom) and showed as a bright line. ponytail: the bloom shader
           with threshold -1e6 is a constant 1 (bl is never sampled into the result), blend constant = fog colour. */
        VkDescriptorSet set = tex_set(g.dpool, &gx.bl, gx.samp);
        if (!set) return;
        struct { float inv[2], amount, thresh; } pc = { { 1.0f / (float)w, 1.0f / (float)h }, 1.0f, -1e6f };
        float c[4] = { (float)((gx.fogc >> 16) & 255) / 255.0f, (float)((gx.fogc >> 8) & 255) / 255.0f,
                       (float)(gx.fogc & 255) / 255.0f, 1.0f };
        vkCmdBindPipeline(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gx.fill);
        vkCmdBindDescriptorSets(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pl, 0, 1, &set, 0, NULL);
        vkCmdSetBlendConstants(g.cmd, c);
        vkCmdPushConstants(g.cmd, g.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
        vkCmdDraw(g.cmd, 3, 1, 0, 0);
    }
    if (bloom > 0.0f) {
        VkDescriptorSet set = tex_set(g.dpool, &gx.bl, gx.samp);   /* after any stage shot: they reset the pool */
        if (!set) return;
        struct { float inv[2], amount, thresh; } pc = { { 1.0f / (float)w, 1.0f / (float)h }, bloom, gx.thresh };
        vkCmdBindPipeline(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gx.pipe);
        vkCmdBindDescriptorSets(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pl, 0, 1, &set, 0, NULL);
        vkCmdPushConstants(g.cmd, g.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof pc, &pc);
        vkCmdDraw(g.cmd, 3, 1, 0, 0);
    }
    g.bound = VK_NULL_HANDLE;
    if (gx.qp) {
        vkCmdWriteTimestamp(g.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gx.qp, 1);
        gx.qpending = !shoot;                          /* shot frames add readbacks: not counted */
    }
    if (shoot && !gx.ab) { finish_frame(0); gfx_shot("b"); gx.seq++; }
}
