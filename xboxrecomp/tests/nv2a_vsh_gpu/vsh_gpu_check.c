/* renderer-vk/shaders/nv2a_vsh.glsl (the GPU vertex-program interpreter) against the
 * CPU interpreter nv2a_vsh_run and the CPU path's post-program steps (xf_post,
 * backend_from_xf, fog_factor, raster_xf_clipped's plane distances), over random
 * programs, constants, inputs and batch state. Runs on any Vulkan device with a
 * compute queue (lavapipe will do): sh run.sh. Prints GATE_G1_OK when every value
 * matches within tolerance; run.sh neg builds a planted fault, which must fail. */
#include "../../src/kernel/nv2a_vsh_interp.c"
#include <vulkan/vulkan.h>
#include <assert.h>

#define NPROG 600
#define NV    64
#define NOUT  20                         /* vec4s per vertex, as vsh_gpu_test.comp */
#define BLK   (16 + 192 + 136 + NV * 16) /* uvec4s per program block, upper bound */

static uint32_t seed = 7;
static uint32_t rnd(void) { return seed = seed * 1664525u + 1013904223u; }
static float rf(float scale) { return (float)((int)(rnd() >> 16) % 2000 - 1000) / scale; }

typedef struct {                           /* one program's batch state (the header) */
    uint32_t flags, fog_mode, wc; float aa[2], near_off, fog[2], tsc[4][2];
} St;

/* ---- CPU reference: copies of nv2a_pb_exec.c's post-program steps ---- */
static float ref_fog(const St *s, float d)
{
    float f, px = s->fog[0], py = s->fog[1];
    if (!(s->flags & 4)) return 1.0f;
    if (isinf(d)) return s->fog_mode == 0x801 || s->fog_mode == 0x802 || s->fog_mode == 0x803 ? 0.0f : 1.0f;
    switch (s->fog_mode) {
    case 0x800: case 0x802: f = px + exp2f(d * py * 16.0f) - 1.5f; break;
    case 0x801: case 0x803: f = px + exp2f(-d * d * py * py * 32.0f) - 1.5f; break;
    default: f = px + d * py - 1.0f; break;
    }
    if (s->fog_mode == 0x802 || s->fog_mode == 0x803 || s->fog_mode == 0x804) f = fabsf(f);
    if (f != f) f = 1.0f;
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}
static float ref_byte(float c) { float f = c < 0 ? 0 : (c > 1 ? 1 : c); return (float)(uint32_t)(f * 255.0f + 0.5f) / 255.0f; }
static float nv_snap(float c) { return truncf(c * 16.0f) * 0.0625f; }

static void ref_vertex(const St *s, const Nv2aVshOutput *o, const float in[NV2A_VSH_INPUTS][4], float r[NOUT][4])
{
    Nv2aVshOutput v = *o;
    int k, st;
    memset(r, 0, NOUT * 16);
    memcpy(r[0], o->pos, 16); memcpy(r[1], o->d0, 16); memcpy(r[2], o->d1, 16); memcpy(r[3], o->fog, 16);
    for (k = 0; k < 4; k++) memcpy(r[4 + k], o->tex[k], 16);
    if ((v.pos[3] == 0.0f || isinf(v.pos[3])) && !signbit(v.pos[3])) v.pos[3] = 1.0f;   /* xf_post */
    v.pos[0] *= s->aa[0]; v.pos[1] *= s->aa[1];
    r[8][0] = nv_snap(v.pos[0]); r[8][1] = nv_snap(v.pos[1]); r[8][2] = v.pos[2]; r[8][3] = v.pos[3];
    for (k = 0; k < 4; k++) { r[9][k] = ref_byte(v.d0[k]); r[10][k] = ref_byte(v.d1[k]); }
    r[11][0] = ref_fog(s, v.fog[0]); r[11][1] = v.tex[0][2];
    r[11][2] = v.pos[3] - 1e-3f;                                  /* xf_clip_dist, in clip form */
    r[11][3] = (s->flags & 2) ? v.pos[2] * v.pos[3] - s->near_off * v.pos[3] : 1.0f;
    if (!isfinite(r[11][2]) || !isfinite(r[11][3])) r[11][2] = r[11][3] = -1.0f;
    for (st = 0; st < 4; st++) {
        r[12 + st / 2][(st & 1) * 2] = v.tex[st][0] * s->tsc[st][0];
        r[12 + st / 2][(st & 1) * 2 + 1] = v.tex[st][1] * s->tsc[st][1];
        r[14][st] = v.tex[st][3];
    }
    for (st = 1; st < 4; st++) memcpy(r[14 + st], v.tex[st], 12);
    for (k = 0; (s->flags & 24) && k < 3; k++) {      /* nv2a_vsh_run_n's world outputs */
        const float *m = nv2a_vsh_constant(s->wc + (uint32_t)k);
        if (s->flags & 8) r[18][k] = m[0] * in[1][0] + m[1] * in[1][1] + m[2] * in[1][2];
        r[19][k] = m[0] * in[0][0] + m[1] * in[0][1] + m[2] * in[0][2] + m[3] * in[0][3];
    }
}

static int close_enough(float a, float b)
{
    if (a != a || b != b) return a != a && b != b;
    if (a == b) return 1;
    if (isinf(a) || isinf(b)) return 0;
    float d = fabsf(a - b), m = fmaxf(fabsf(a), fabsf(b));
    return d <= 2e-4f * m || d <= 1e-6f;
}

/* ---- Vulkan ---- */
#define CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s: %d\n", #x, r_); exit(2); } } while (0)
static VkDevice dev; static VkPhysicalDevice phys;
static uint32_t memtype(uint32_t bits)
{
    VkPhysicalDeviceMemoryProperties mp; uint32_t i;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
                                   == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) return i;
    exit(3);
}
static void *mkbuf(VkDeviceSize size, VkBuffer *b)
{
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO }; VkMemoryRequirements mr; VkDeviceMemory m; void *p;
    bi.size = size; bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    CK(vkCreateBuffer(dev, &bi, NULL, b));
    vkGetBufferMemoryRequirements(dev, *b, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO }; ai.allocationSize = mr.size; ai.memoryTypeIndex = memtype(mr.memoryTypeBits);
    CK(vkAllocateMemory(dev, &ai, NULL, &m)); CK(vkBindBufferMemory(dev, *b, m, 0)); CK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, &p));
    return p;
}

int main(int argc, char **argv)
{
    static St st[NPROG];
    static float ref[NPROG][NV][NOUT][4];
    static float in[NV][NV2A_VSH_INPUTS][4];
    uint32_t (*blk)[4]; float (*out)[4];
    uint32_t base[NPROG], nvs[NPROG], p, v, k, s, w[4], used = 0;
    const char *spv = argc > 1 ? argv[1] : "vsh_gpu_test.spv";

    /* device */
    VkInstance inst; VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO }; app.apiVersion = VK_API_VERSION_1_1; ici.pApplicationInfo = &app;
    CK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t n = 1; CK(vkEnumeratePhysicalDevices(inst, &n, &phys) < 0 ? VK_ERROR_UNKNOWN : VK_SUCCESS);
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(phys, &pp);
    float prio = 1; VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO }; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO }; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    CK(vkCreateDevice(phys, &dci, NULL, &dev));
    VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);
    VkBuffer bb, ob;
    blk = (uint32_t (*)[4])mkbuf((VkDeviceSize)NPROG * BLK * 16, &bb);
    out = (float (*)[4])mkbuf((VkDeviceSize)NPROG * NV * NOUT * 16, &ob);

    /* programs: random words (as tests/nv2a_vsh_batch), random state */
    uint32_t at = 0;
    for (p = 0; p < NPROG; p++) {
        uint32_t len = 1 + p % 40, (*words)[4], nprog, mask, nin = 0;
        uint8_t slot[16];
        float c[4];
        St *t = &st[p];
        for (s = 0; s < len; s++) {
            for (k = 0; k < 4; k++) w[k] = rnd();
            w[3] &= ~1u;
            if (s + 1 == len) w[3] |= 1u;
            nv2a_vsh_set_instruction(s + 3, w);
        }
        nv2a_vsh_set_start_slot(3);
        for (s = 0; s < NV2A_VSH_CONSTANTS; s++) {
            for (k = 0; k < 4; k++) c[k] = rf(97.0f);
            nv2a_vsh_set_constant(s, c);
        }
        for (v = 0; v < NV; v++)
            for (k = 0; k < NV2A_VSH_INPUTS * 4; k++) in[v][k / 4][k % 4] = rf(31.0f);
        t->flags = rnd() & 31; if ((t->flags & 24) == 24) t->flags &= ~16u; t->wc = rnd() % 190; t->fog_mode = 0x800 + rnd() % 6; if (t->fog_mode == 0x805) t->fog_mode = 0x2601;
        t->aa[0] = 1.0f + (float)(rnd() & 1); t->aa[1] = 1.0f + (float)(rnd() & 1);
        t->near_off = rf(1000.0f); t->fog[0] = rf(700.0f); t->fog[1] = rf(30000.0f);
        for (k = 0; k < 4; k++) { t->tsc[k][0] = (float)(1u << (rnd() % 9)); t->tsc[k][1] = (float)(1u << (rnd() % 9)); }
        nprog = nv2a_vsh_program_words((const uint32_t (**)[4])&words, &mask);
        assert(nprog == len);
        if (t->flags & 24) mask |= 3;               /* world outputs read v0, v1 (raster_batch_gpu does the same) */
        used |= mask;
        for (k = 0; k < 16; k++) slot[k] = (mask >> k & 1) ? (uint8_t)nin++ : 0xFF;
        /* block, as nv2a_backend_vk.c vsh_block */
        uint32_t (*b)[4] = blk + at;
        memset(b, 0, (size_t)BLK * 16);
        b[0][0] = nin; b[0][1] = nprog; b[0][2] = t->flags; b[0][3] = t->fog_mode;
        memcpy(&b[1][0], t->aa, 8); memcpy(&b[1][2], &t->near_off, 4); memcpy(&b[1][3], &t->fog[0], 4);
        memcpy(&b[2][0], &t->fog[1], 4); b[2][1] = 0; b[2][2] = 16 + 192 + nprog; b[2][3] = t->wc;
        memcpy(b[3], slot, 16); memcpy(b[4], t->tsc, 32);
        memcpy(b[16], nv2a_vsh_constant(0), 192 * 16);
        memcpy(b[16 + 192], words, nprog * 16);
        for (v = 0; v < NV; v++)
            for (k = 0; k < 16; k++)
                if (slot[k] != 0xFF) memcpy(b[b[2][2] + v * nin + slot[k]], in[v][k], 16);
        base[p] = at; nvs[p] = NV; at += b[2][2] + NV * nin;
        for (v = 0; v < NV; v++) {
            Nv2aVshOutput o;
            assert(nv2a_vsh_run(in[v], &o));
            ref_vertex(t, &o, (const float (*)[4])in[v], ref[p][v]);
        }
    }

    /* pipeline and one dispatch per program */
    FILE *f = fopen(spv, "rb"); if (!f) { perror(spv); return 2; }
    static uint32_t code[1 << 18]; size_t cb = fread(code, 1, sizeof code, f); fclose(f);
    VkShaderModuleCreateInfo smi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO }; smi.codeSize = cb; smi.pCode = code;
    VkShaderModule sm; CK(vkCreateShaderModule(dev, &smi, NULL, &sm));
    VkDescriptorSetLayoutBinding lb[2] = { { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
                                           { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL } };
    VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO }; lci.bindingCount = 2; lci.pBindings = lb;
    VkDescriptorSetLayout dsl; CK(vkCreateDescriptorSetLayout(dev, &lci, NULL, &dsl));
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 12 };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }; plci.setLayoutCount = 1; plci.pSetLayouts = &dsl;
    plci.pushConstantRangeCount = 1; plci.pPushConstantRanges = &pcr;
    VkPipelineLayout pl; CK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));
    VkComputePipelineCreateInfo cpi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpi.stage.module = sm; cpi.stage.pName = "main"; cpi.layout = pl;
    VkPipeline pipe; CK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, NULL, &pipe));
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 };
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO }; dpi.maxSets = 1; dpi.poolSizeCount = 1; dpi.pPoolSizes = &ps;
    VkDescriptorPool dp; CK(vkCreateDescriptorPool(dev, &dpi, NULL, &dp));
    VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO }; dai.descriptorPool = dp; dai.descriptorSetCount = 1; dai.pSetLayouts = &dsl;
    VkDescriptorSet ds; CK(vkAllocateDescriptorSets(dev, &dai, &ds));
    VkDescriptorBufferInfo dbi[2] = { { bb, 0, VK_WHOLE_SIZE }, { ob, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet wd[2] = { { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET }, { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET } };
    for (k = 0; k < 2; k++) { wd[k].dstSet = ds; wd[k].dstBinding = k; wd[k].descriptorCount = 1; wd[k].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wd[k].pBufferInfo = &dbi[k]; }
    vkUpdateDescriptorSets(dev, 2, wd, 0, NULL);
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO }; VkCommandPool cp; CK(vkCreateCommandPool(dev, &cpci, NULL, &cp));
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO }; cai.commandPool = cp; cai.commandBufferCount = 1;
    VkCommandBuffer cmd; CK(vkAllocateCommandBuffers(dev, &cai, &cmd));
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; CK(vkBeginCommandBuffer(cmd, &bi));
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
    for (p = 0; p < NPROG; p++) {
        uint32_t pc[3] = { base[p], nvs[p], p * NV * NOUT };
        vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc);
        vkCmdDispatch(cmd, (NV + 63) / 64, 1, 1);
    }
    CK(vkEndCommandBuffer(cmd));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO }; si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    CK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE)); CK(vkQueueWaitIdle(q));

    /* compare */
    static const char *const name[NOUT] = { "oPos", "d0", "d1", "oFog", "t0", "t1", "t2", "t3", "pos", "col", "spec",
                                            "fog/r0/cd", "uv01", "uv23", "q", "str1", "str2", "str3", "nrm", "wpos" };
    unsigned long vals = 0, exact = 0, bad = 0, badv = 0, per[NOUT] = {0}, shown = 0;
    for (p = 0; p < NPROG; p++)
        for (v = 0; v < NV; v++) {
            const float (*g)[4] = (const float (*)[4])out[(p * NV + v) * NOUT];
            int vb = 0;
            for (k = 0; k < NOUT; k++)
                for (s = 0; s < 4; s++) {
                    float a = ref[p][v][k][s], b = g[k][s];
                    vals++;
                    if (!memcmp(&a, &b, 4)) { exact++; continue; }
                    if (close_enough(a, b)) continue;
                    bad++; per[k]++; vb = 1;
                    if (shown++ < 12) fprintf(stderr, "  prog %u vtx %u %s.%c: cpu %.9g gpu %.9g\n", p, v, name[k], "xyzw"[s], a, b);
                }
            badv += vb;
        }
    printf("device %s: %u programs x %u vertices, inputs read %04X, %lu values: %lu bit-exact, %lu within tolerance, %lu outside (%lu vertices)\n",
           pp.deviceName, NPROG, NV, used, vals, exact, vals - exact - bad, bad, badv);
    for (k = 0; k < NOUT; k++) if (per[k]) printf("  outside in %s: %lu\n", name[k], per[k]);
    if (bad == 0 && used == 0xFFFF) { puts("GATE_G1_OK"); return 0; }
    return 1;
}
