/*
 * rc_test.c - the GPU register-combiner shader against the CPU reference.
 *
 * Renders one row per combiner program (rows 0-2: the realistic programs from
 * xboxrecomp/tests/nv2a_combiner; the rest random), one pixel per input set,
 * into an RGBA32F target on a real Vulkan driver, reads it back, and compares
 * every pixel with nv2a_rc_eval(). Prints RC_GPU_MATCH_OK only if all agree.
 */
#define _POSIX_C_SOURCE 200112L
#include "nv2a_vk_device.h"
#include "nv2a_combiner.h"
#include "fullscreen.vert.spv.h"
#include "rc_test.frag.spv.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64             /* input sets per program */
#define H 512            /* programs */
#define TOL 1e-4f

typedef struct { uint32_t w[56]; } RCState;         /* 54 used + 2 pad */
typedef struct { float v[8][4]; } RCIn;             /* v0 v1 fog t0-t3 pad */

static uint32_t g_seed = 0x1234567u;
static uint32_t rnd(void)
{
    g_seed ^= g_seed << 13; g_seed ^= g_seed >> 17; g_seed ^= g_seed << 5;
    return g_seed;
}
static float rnd01(void) { return (float)(rnd() % 256u) / 255.0f; }  /* 8-bit sources */

/* the realistic programs, encoded exactly as the toolkit's unit test does */
enum { ZERO = 0, C0 = 1, V0 = 4, T0 = 8, T1 = 9, R0 = 12 };
#define ALPHA 0x10
#define INVERT 0x20
#define EXPAND 0x40
#define ICW(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static void real_program(int k, Nv2aCombiner *rc)
{
    memset(rc, 0, sizeof *rc);
    if (k == 0) {                       /* D3D MODULATE: r0 = t0 * v0 */
        rc->control = 1; rc->stage_program = 1;
        rc->color_icw[0] = ICW(T0, V0, ZERO, ZERO);
        rc->alpha_icw[0] = ICW(T0 | ALPHA, V0 | ALPHA, ZERO, ZERO);
        rc->color_ocw[0] = R0 << 8; rc->alpha_ocw[0] = R0 << 8;
        rc->final0 = ICW(ZERO, ZERO, ZERO, R0);
        rc->final1 = ICW(ZERO, ZERO, R0 | ALPHA, 0);
    } else if (k == 1) {                /* scene + glow: lerp(t1, t0, c0.a) */
        rc->final0 = ICW(C0 | ALPHA, T0, T1, ZERO);
        rc->final1 = ICW(ZERO, ZERO, ZERO | INVERT, 0);
        rc->final_c0 = 0x40000000u;
    } else {                            /* dot3 bump: dot(2t0-1, 2v0-1) -> r0 */
        rc->control = 1;
        rc->color_icw[0] = ICW(T0 | EXPAND, V0 | EXPAND, ZERO, ZERO);
        rc->color_ocw[0] = (R0 << 4) | (2u << 12);
    }
}

static void random_program(Nv2aCombiner *rc)
{
    memset(rc, 0, sizeof *rc);
    /* stage count 0-8 plus the three flags the evaluator reads
       (bit 8 mux MSB, bit 12 per-stage c0, bit 16 per-stage c1) */
    rc->control = (rnd() % 9u) | ((rnd() & 0x111u) << 8);
    rc->stage_program = rnd() & 0x1Fu;
    for (int s = 0; s < 8; s++) {
        rc->color_icw[s] = rnd(); rc->alpha_icw[s] = rnd();
        rc->color_ocw[s] = rnd(); rc->alpha_ocw[s] = rnd();
        rc->factor0[s] = rnd();   rc->factor1[s] = rnd();
    }
    if (rnd() % 5u) { rc->final0 = rnd(); rc->final1 = rnd(); }  /* 1 in 5: no final */
    rc->final_c0 = rnd(); rc->final_c1 = rnd();
}

#define VKCHK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
    fprintf(stderr, "%s failed: %d (line %d)\n", #x, (int)r_, __LINE__); exit(2); } } while (0)

int main(void)
{
    static Nv2aCombiner prog[H];
    static RCState cfg[H];
    static RCIn in[W * H];
    static float cpu[W * H][4];

    _Static_assert(sizeof(Nv2aCombiner) == 54 * 4, "Nv2aCombiner layout changed");
    for (int y = 0; y < H; y++) {
        if (y < 3) real_program(y, &prog[y]); else random_program(&prog[y]);
        memset(&cfg[y], 0, sizeof cfg[y]);
        memcpy(&cfg[y], &prog[y], sizeof prog[y]);
    }
    for (int i = 0; i < W * H; i++)
        for (int k = 0; k < 7; k++)
            for (int c = 0; c < 4; c++) in[i].v[k][c] = rnd01();

    /* CPU reference */
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            RCIn *p = &in[y * W + x];
            float t[4][4];
            memcpy(t, p->v[3], sizeof t);
            nv2a_rc_eval(&prog[y], p->v[0], p->v[1], p->v[2], t, cpu[y * W + x]);
        }

    /* GPU */
    Nv2aVkDevice d;
    VKCHK(nv2a_vk_device_create(&d));
    VKCHK(nv2a_vk_target_create(&d, W, H, VK_FORMAT_R32G32B32A32_SFLOAT));

    VkBuffer bcfg, bin, bout; VkDeviceMemory mcfg, min, mout;
    VKCHK(nv2a_vk_buffer_create(&d, sizeof cfg, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1, &bcfg, &mcfg));
    VKCHK(nv2a_vk_buffer_create(&d, sizeof in,  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1, &bin, &min));
    VKCHK(nv2a_vk_buffer_create(&d, (VkDeviceSize)W * H * 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &bout, &mout));
    void *mp;
    VKCHK(vkMapMemory(d.dev, mcfg, 0, sizeof cfg, 0, &mp)); memcpy(mp, cfg, sizeof cfg); vkUnmapMemory(d.dev, mcfg);
    VKCHK(vkMapMemory(d.dev, min, 0, sizeof in, 0, &mp));   memcpy(mp, in, sizeof in);   vkUnmapMemory(d.dev, min);

    VkDescriptorSetLayoutBinding lb[2];
    memset(lb, 0, sizeof lb);
    for (int i = 0; i < 2; i++) {
        lb[i].binding = (uint32_t)i;
        lb[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        lb[i].descriptorCount = 1;
        lb[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci; memset(&lci, 0, sizeof lci);
    lci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    lci.bindingCount = 2; lci.pBindings = lb;
    VkDescriptorSetLayout dsl; VKCHK(vkCreateDescriptorSetLayout(d.dev, &lci, NULL, &dsl));

    VkPushConstantRange pcr; memset(&pcr, 0, sizeof pcr);
    pcr.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT; pcr.size = 4;
    VkPipelineLayoutCreateInfo plci; memset(&plci, 0, sizeof plci);
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1; plci.pSetLayouts = &dsl;
    plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
    VkPipelineLayout pl; VKCHK(vkCreatePipelineLayout(d.dev, &plci, NULL, &pl));

    VkShaderModule vs = nv2a_vk_shader(&d, fullscreen_vert_spv, sizeof fullscreen_vert_spv);
    VkShaderModule fs = nv2a_vk_shader(&d, rc_test_frag_spv, sizeof rc_test_frag_spv);
    if (!vs || !fs) { fprintf(stderr, "shader module failed\n"); return 2; }

    VkPipelineShaderStageCreateInfo st[2]; memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;   st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi; memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia; memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkViewport vp = { 0, 0, (float)W, (float)H, 0, 1 };
    VkRect2D sc = { { 0, 0 }, { W, H } };
    VkPipelineViewportStateCreateInfo vps; memset(&vps, 0, sizeof vps);
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1; vps.pViewports = &vp; vps.scissorCount = 1; vps.pScissors = &sc;
    VkPipelineRasterizationStateCreateInfo rs; memset(&rs, 0, sizeof rs);
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms; memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba; memset(&ba, 0, sizeof ba);
    ba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb; memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkGraphicsPipelineCreateInfo gp; memset(&gp, 0, sizeof gp);
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vps; gp.pRasterizationState = &rs; gp.pMultisampleState = &ms;
    gp.pColorBlendState = &cb; gp.layout = pl; gp.renderPass = d.render_pass;
    VkPipeline pipe; VKCHK(vkCreateGraphicsPipelines(d.dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe));
    /* RC_TEST_SPEC=1: a pipeline per program (row), its words as nv2a_rc.glsl's
       specialization constants, keyed as nv2a_vk_rcspec.c rcs_get does (stages
       past the count left 0). */
    const char *se = getenv("RC_TEST_SPEC");
    int spec = se && se[0] == '1';
    static VkPipeline rowp[H];
    for (int y = 0; spec && y < H; y++) {
        uint32_t sd[38] = { 1 }, n = prog[y].control & 0xFFu;
        VkSpecializationMapEntry me[38];
        if (n > 8) n = 8;
        for (uint32_t j = 0; j < n; j++) {
            sd[1 + j] = prog[y].color_icw[j]; sd[9 + j] = prog[y].alpha_icw[j];
            sd[17 + j] = prog[y].color_ocw[j]; sd[25 + j] = prog[y].alpha_ocw[j];
        }
        sd[33] = prog[y].final0; sd[34] = prog[y].final1; sd[35] = prog[y].control; sd[36] = prog[y].stage_program;
        for (uint32_t j = 0; j < 38; j++) { me[j].constantID = j; me[j].offset = 4 * j; me[j].size = 4; }
        VkSpecializationInfo spi = { 38, me, sizeof sd, sd };
        VkRect2D row = { { 0, y }, { W, 1 } };
        vps.pScissors = &row; st[1].pSpecializationInfo = &spi;
        VKCHK(vkCreateGraphicsPipelines(d.dev, VK_NULL_HANDLE, 1, &gp, NULL, &rowp[y]));
    }

    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 };
    VkDescriptorPoolCreateInfo dpci; memset(&dpci, 0, sizeof dpci);
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 1; dpci.poolSizeCount = 1; dpci.pPoolSizes = &ps;
    VkDescriptorPool dp; VKCHK(vkCreateDescriptorPool(d.dev, &dpci, NULL, &dp));
    VkDescriptorSetAllocateInfo dsai; memset(&dsai, 0, sizeof dsai);
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = dp; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &dsl;
    VkDescriptorSet ds; VKCHK(vkAllocateDescriptorSets(d.dev, &dsai, &ds));
    VkDescriptorBufferInfo dbi[2] = { { bcfg, 0, VK_WHOLE_SIZE }, { bin, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet wr[2]; memset(wr, 0, sizeof wr);
    for (int i = 0; i < 2; i++) {
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstSet = ds; wr[i].dstBinding = (uint32_t)i; wr[i].descriptorCount = 1;
        wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wr[i].pBufferInfo = &dbi[i];
    }
    vkUpdateDescriptorSets(d.dev, 2, wr, 0, NULL);

    VkCommandBufferAllocateInfo cai; memset(&cai, 0, sizeof cai);
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = d.cmd_pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
    VkCommandBuffer cmd; VKCHK(vkAllocateCommandBuffers(d.dev, &cai, &cmd));
    VkCommandBufferBeginInfo cbi; memset(&cbi, 0, sizeof cbi);
    cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    VKCHK(vkBeginCommandBuffer(cmd, &cbi));
    nv2a_vk_begin_pass(&d, cmd, 0);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &ds, 0, NULL);
    uint32_t width = W;
    vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &width);
    if (!spec) vkCmdDraw(cmd, 3, 1, 0, 0);
    for (int y = 0; spec && y < H; y++) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, rowp[y]);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }
    nv2a_vk_end_pass(cmd);
    VkBufferImageCopy rg; memset(&rg, 0, sizeof rg);
    rg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; rg.imageSubresource.layerCount = 1;
    rg.imageExtent.width = W; rg.imageExtent.height = H; rg.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cmd, d.color_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bout, 1, &rg);
    VKCHK(vkEndCommandBuffer(cmd));
    VkSubmitInfo si; memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    VKCHK(vkQueueSubmit(d.gfx_queue, 1, &si, VK_NULL_HANDLE));
    VKCHK(vkQueueWaitIdle(d.gfx_queue));

    VKCHK(vkMapMemory(d.dev, mout, 0, VK_WHOLE_SIZE, 0, &mp));
    const float (*gpu)[4] = (const float (*)[4])mp;
    double maxerr = 0; long outliers = 0, real_bad = 0;
    for (int i = 0; i < W * H; i++) {
        float e = 0;
        for (int c = 0; c < 4; c++) {
            float de = fabsf(gpu[i][c] - cpu[i][c]);
            if (!(de <= e)) e = de;                       /* NaN-safe max */
        }
        if (e > maxerr) maxerr = e;
        if (!(e <= TOL)) {
            if (i / W < 3) real_bad++;
            if (outliers++ < 6)
                fprintf(stderr, "  mismatch prog %d px %d: cpu %.6f %.6f %.6f %.6f  gpu %.6f %.6f %.6f %.6f  (ctl 0x%08X)\n",
                        i / W, i % W, cpu[i][0], cpu[i][1], cpu[i][2], cpu[i][3],
                        gpu[i][0], gpu[i][1], gpu[i][2], gpu[i][3], prog[i / W].control);
        }
    }
    vkUnmapMemory(d.dev, mout);
    printf("%sprograms %d (3 realistic + %d random), pixels %d, max abs err %.3g, outliers %ld (realistic %ld)\n",
           spec ? "specialized pipelines: " : "", H, H - 3, W * H, maxerr, outliers, real_bad);
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(d.phys, &pp);
    printf("driver: %s\n", pp.deviceName);
    if (outliers == 0 && maxerr <= TOL) { printf("RC_GPU_MATCH_OK\n"); return 0; }
    return 1;
}
