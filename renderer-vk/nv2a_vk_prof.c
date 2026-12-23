/* nv2a_vk_prof.c - GPU time by kind of work (NV2A_VK_GPUPROF=1; off: one branch
   per hook). #included by nv2a_backend_vk.c (rcspec-20261207).

   Every recorded command buffer gets a segment of one timestamp pool: a stamp
   where it starts, then one after each piece of work, each naming the work since
   the stamp before it. All stamps sit outside render passes (tile GPUs time
   passes, not draws). Finished segments are read without waiting at the flip;
   '[GPUPROF]' every 150 flips: GPU ms per flip by kind and the costliest targets. */
enum { PK_MAIN, PK_RTT, PK_DEPTH, PK_WB, PK_POST, PK_PRESENT, PK_ONESHOT, PK_N };
static const char *const pk_name[PK_N] = { "main", "rtt", "depth", "writeback", "post", "present", "oneshot" };
/* CPU on the thread that owns g (the record thread when on), per draw in vk_draw:
   target switch (incl. submits), pipeline lookup, vertices, descriptor sets (rc_set:
   textures + UBO), and the whole draw (the rest is binds, push constants, the draw). */
enum { PC_DRAW, PC_TARGET, PC_PIPE, PC_VTX, PC_SET, PC_SALLOC, PC_STEX, PC_SUBO, PC_SUPD, PC_TZS, PC_TMISS, PC_MRTT, PC_MTAIL, PC_MCOPY, PC_MCREATE, PC_NREUSE, PC_NRTT, PC_N };   /* S*: parts of set */
static const char *const pc_name[PC_N] = { "draw", "target", "pipe", "vtx", "set", "s.alloc", "s.tex", "s.ubo", "s.update", "tex.zs", "tex.miss", "m.rtt", "m.tail", "m.copy", "m.create", "n.reuse(per flip)", "n.rttnew(per flip)" };
#define PF_SEG 1024                     /* segments in flight (a ring) */
#define PF_Q 16                         /* stamps per segment */
#ifndef PF_EVERY
#define PF_EVERY 150                    /* flips per report (tests: -DPF_EVERY=1) */
#endif
#define PF_T 12                         /* targets listed; the last collects the rest */
typedef struct { VkCommandBuffer c; uint32_t n, closed; uint8_t kind[PF_Q]; uint8_t tgt[PF_Q]; uint32_t draws[PF_Q]; uint32_t pdb, pdn; } PfSeg;
static struct {
    int on; VkQueryPool qp; double tsp;
    uint32_t head, tail;
    PfSeg seg[PF_SEG];
    double ms[PK_N]; uint64_t npass[PK_N], drop, flips;
    struct { uint32_t va, sw, sh, w, h; uint64_t n, draws; double ms; } t[PF_T];
    uint32_t nt, draws;                 /* draws: in g.cmd's current pass */
    uint64_t last; int cbmode;          /* pf_flip's per-command-buffer timing */
    uint64_t cpu[PC_N], cdraws;         /* PC_*: ns */
} pf;

/* NV2A_VK_GPUPROF=2 (mode 1 stays on): GPU time and pixels of every draw in the main target
   (>= 640x480), by draw key. Each frame command buffer (begin_frame) gets a block of queries,
   reset before its render pass; each main draw writes a timestamp before and after it and an
   occlusion query around it (samples that passed: its screen pixels after depth/alpha test).
   after - before = the draw's own GPU time on an immediate GPU (RADV); tile GPUs: meaningless.
   Off: one branch per draw (pd.on, pd_cur). '[GPUPROF2]' every PF_EVERY flips: top 10 keys. */
#define PD_Q 2048                       /* timestamps per block: 1024 draws */
#define PD_NB 48                        /* blocks in flight (a ring) */
#define PD_K 1024                       /* key table */
static struct {
    int on; VkQueryPool ts, oc;
    uint32_t head, tail;                /* blocks handed out / released */
    uint32_t key[PD_NB * PD_Q / 2];
    struct { uint32_t k; uint64_t n, pix; double ms; } t[PD_K];
    uint64_t ndraw, nost, lost; double ms, other;
} pd;
static int pd_cur = -1;                 /* query of the draw being recorded */

static int pf_cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static void pf_init(void)
{
    const char *e = getenv("NV2A_VK_GPUPROF");
    pf.on = -1;
    if (!e || (e[0] != '1' && e[0] != '2') || !g.d.dev) return;
    VkPhysicalDeviceProperties pr;
    vkGetPhysicalDeviceProperties(g.d.phys, &pr);
    VkQueryPoolCreateInfo qi; memset(&qi, 0, sizeof qi);
    qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = PF_SEG * PF_Q;
    if (!pr.limits.timestampComputeAndGraphics || vkCreateQueryPool(g.d.dev, &qi, NULL, &pf.qp) != VK_SUCCESS) {
        fprintf(stderr, "[GPUPROF] no timestamps on this device\n");
        return;
    }
    pf.tsp = pr.limits.timestampPeriod;
    pf.on = 1;
    fprintf(stderr, "[GPUPROF] on (period %.3f ns)\n", pf.tsp);
    if (e[0] == '2') {
        qi.queryCount = PD_NB * PD_Q;
        if (vkCreateQueryPool(g.d.dev, &qi, NULL, &pd.ts) == VK_SUCCESS) {
            qi.queryType = VK_QUERY_TYPE_OCCLUSION; qi.queryCount = PD_NB * PD_Q / 2;
            pd.on = vkCreateQueryPool(g.d.dev, &qi, NULL, &pd.oc) == VK_SUCCESS;
        }
        fprintf(stderr, "[GPUPROF2] per-draw %s\n", pd.on ? "on" : "failed");
    }
}
static uint64_t pf_now(void) { return pf.on > 0 ? xbox_HostNowNs() | 1 : 0; }   /* 0: off */
static uint64_t pf_acc(int k, uint64_t t0)   /* -> now */
{
    if (!t0) return 0;
    uint64_t t = xbox_HostNowNs() | 1;
    pf.cpu[k] += t - t0;
    return t;
}
static int pf_ok(void) { if (!pf.on) pf_init(); return pf.on > 0; }

static PfSeg *pf_find(VkCommandBuffer c)
{
    uint32_t i;
    for (i = pf.head; i != pf.tail; i--) {     /* newest first: oneshots open and close inside a recording */
        PfSeg *s = &pf.seg[(i - 1) % PF_SEG];
        if (s->c == c && !s->closed) return s;
    }
    return NULL;
}
static void pf_stamp(VkCommandBuffer c, PfSeg *s, int kind, int tgt)
{
    vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pf.qp, (uint32_t)(s - pf.seg) * PF_Q + s->n);
    s->kind[s->n] = (uint8_t)kind; s->tgt[s->n] = (uint8_t)tgt; s->draws[s->n] = pf.draws;
    s->n++;
}
/* c was just begun (outside a render pass). */
static void pf_open(VkCommandBuffer c)
{
    PfSeg *s;
    if (!pf_ok()) return;
    if ((s = pf_find(c))) { s->closed = 1; s->n = 0; }   /* begun again without a submit: drop it */
    if (pf.head - pf.tail == PF_SEG) { pf.drop++; return; }
    s = &pf.seg[pf.head++ % PF_SEG];
    s->c = c; s->n = 0; s->closed = 0;
    vkCmdResetQueryPool(c, pf.qp, (uint32_t)(s - pf.seg) * PF_Q, PF_Q);
    pf_stamp(c, s, PK_N, 0);
}
/* The work since c's last stamp was kind (outside a render pass). */
static void pf_mark(VkCommandBuffer c, int kind)
{
    PfSeg *s;
    if (pf.on <= 0 || !(s = pf_find(c)) || s->n >= PF_Q) return;
    pf_stamp(c, s, kind, 0);
}
/* g.cmd's render pass just ended: its time goes to the pass's target. */
static void pf_pass(void)
{
    PfSeg *s;
    uint32_t i;
    if (pf.on <= 0 || !(s = pf_find(g.cmd)) || s->n >= PF_Q) return;
    int kind = !g.surf.color_va ? PK_DEPTH : g.surf.width * g.surf.height >= 640u * 480u ? PK_MAIN : PK_RTT;
    for (i = 0; i < pf.nt; i++)
        if (pf.t[i].va == g.surf.color_va && pf.t[i].sw == g.surf.width && pf.t[i].w == g.d.width) break;
    if (i == pf.nt && pf.nt < PF_T) {
        i = pf.nt++;
        pf.t[i].va = g.surf.color_va; pf.t[i].sw = g.surf.width; pf.t[i].sh = g.surf.height;
        pf.t[i].w = g.d.width; pf.t[i].h = g.d.height;
    } else if (i == pf.nt) { i = PF_T - 1; pf.t[i].va = 0xFFFFFFFFu; }   /* the rest */
    pf_stamp(g.cmd, s, kind, (int)i);
    pf.draws = 0;
}
/* begin_frame: c was just begun (pf_open done), its render pass not yet. */
static void pd_open(VkCommandBuffer c)
{
    PfSeg *s;
    uint32_t b;
    if (!pd.on || !(s = pf_find(c))) return;
    s->pdb = s->pdn = 0;
    if (pd.head - pd.tail >= PD_NB) return;    /* every block in flight: this buffer's draws go unstamped */
    b = pd.head++ % PD_NB;
    s->pdb = pd.head;                           /* block sequence + 1 */
    vkCmdResetQueryPool(c, pd.ts, b * PD_Q, PD_Q);
    vkCmdResetQueryPool(c, pd.oc, b * PD_Q / 2, PD_Q / 2);
}
/* Just before a vkCmdDraw on g.cmd; rc as vk_draw_body's, vsh: a GPU vertex-program batch. */
static void pd_pre(const Nv2aBatch *b, int rc, int vsh)
{
    PfSeg *s;
    uint32_t i, k, nt, lv;
    if (!pd.on || !g.surf.color_va || g.surf.width * g.surf.height < 640u * 480u) return;
    pd.ndraw++;
    if (!(s = pf_find(g.cmd)) || !s->pdb || s->pdn >= PD_Q / 2) { pd.nost++; return; }
    i = ((s->pdb - 1) % PD_NB) * (PD_Q / 2) + s->pdn++;
    const Nv2aRenderState *rs = b->state;
    nt = !!b->texture;
    if (rc) nt += !!b->stage_texture[0] + !!b->stage_texture[1] + !!b->stage_texture[2];
    for (lv = 0; lv < 31 && (1u << lv) < b->count; lv++) {}
    k = (rs && rs->blend_enable) | (rs && rs->alpha_test_enable) << 1
      | (!vsh && b->vertices && b->vertices[0].rhw == 1.0f) << 2 | vsh << 3
      | (b->combiner && (b->combiner->pad >> 24 & 7u)) << 4 | nt << 5 | lv << 8;
    pd.key[i] = k;
    vkCmdWriteTimestamp(g.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pd.ts, 2 * i);
    vkCmdBeginQuery(g.cmd, pd.oc, i, 0);
    pd_cur = (int)i;
}
static void pd_post(void)
{
    if (pd_cur < 0) return;
    vkCmdEndQuery(g.cmd, pd.oc, (uint32_t)pd_cur);
    vkCmdWriteTimestamp(g.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pd.ts, 2 * (uint32_t)pd_cur + 1);
    pd_cur = -1;
}
/* pf_flip: s's GPU work is done (or s was dropped: n 0); take its draws, free its block. */
static void pd_take(PfSeg *s)
{
    static uint64_t tv[PD_Q][2], ov[PD_Q / 2][2];
    uint32_t base, j, h;
    if (!s->pdb) return;
    base = ((s->pdb - 1) % PD_NB) * (PD_Q / 2);
    if (s->n >= 2 && s->pdn) {
        VkResult r1 = vkGetQueryPoolResults(g.d.dev, pd.ts, 2 * base, 2 * s->pdn, sizeof tv, tv, sizeof tv[0],
                                            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        VkResult r2 = vkGetQueryPoolResults(g.d.dev, pd.oc, base, s->pdn, sizeof ov, ov, sizeof ov[0],
                                            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        double area = (double)g.d.width * g.d.height;
        for (j = 0; j < s->pdn; j++) {
            if ((r1 != VK_SUCCESS && r1 != VK_NOT_READY) || (r2 != VK_SUCCESS && r2 != VK_NOT_READY)
                || !tv[2 * j][1] || !tv[2 * j + 1][1] || !ov[j][1] || tv[2 * j + 1][0] < tv[2 * j][0]) { pd.lost++; continue; }
            double ms = (double)(tv[2 * j + 1][0] - tv[2 * j][0]) * pf.tsp * 1e-6, f = ov[j][0] / area;
            uint32_t a = f < 0.001 ? 0 : f < 0.01 ? 1 : f < 0.1 ? 2 : f < 0.5 ? 3 : f < 1.0 ? 4 : 5;
            uint32_t k = pd.key[base + j] | a << 24;
            pd.ms += ms;
            uint32_t p;
            for (p = 0, h = k * 2654435761u % PD_K; p < PD_K && pd.t[h].n && pd.t[h].k != k; p++) h = (h + 1) % PD_K;
            if (p == PD_K) { pd.other += ms; continue; }   /* table full */
            pd.t[h].k = k; pd.t[h].n++; pd.t[h].pix += ov[j][0]; pd.t[h].ms += ms;
        }
    }
    pd.tail = s->pdb;                           /* blocks are taken in order */
    s->pdb = 0;
}
static int pd_cmp(const void *a, const void *b)
{
    double x = ((const double *)a)[0], y = ((const double *)b)[0];
    return (x < y) - (x > y);                   /* descending ms */
}
static void pd_report(void)
{
    static const char *const an[6] = { "<0.1%", "<1%", "<10%", "<50%", "<100%", ">=100%" };
    static double srt[PD_K][2];
    double by[4][8]; memset(by, 0, sizeof by);
    uint32_t i, n = 0;
    double F = PF_EVERY;
    for (i = 0; i < PD_K; i++) if (pd.t[i].n) {
        uint32_t k = pd.t[i].k;
        srt[n][0] = pd.t[i].ms; srt[n++][1] = i;
        by[0][k & 1] += pd.t[i].ms;                              /* blend */
        by[1][k >> 24 & 7] += pd.t[i].ms;                        /* area */
        by[2][k >> 5 & 7] += pd.t[i].ms;                         /* textures */
        by[3][k & 4 ? 2 : k & 8 ? 0 : 1] += pd.t[i].ms;          /* vsh / cpu3d / 2D */
    }
    qsort(srt, n, sizeof srt[0], pd_cmp);
    fprintf(stderr, "[GPUPROF2] %d flips: main draws %.0f/flip, stamped %.2f ms/flip (unstamped %.1f/flip, lost %.1f/flip, other %.2f ms) keys %u"
            " | blend off %.2f on %.2f | area <0.1%% %.2f <1%% %.2f <10%% %.2f <50%% %.2f <100%% %.2f >=100%% %.2f"
            " | tex0 %.2f tex1 %.2f tex2 %.2f tex3 %.2f tex4 %.2f | vsh %.2f cpu3d %.2f 2D %.2f\n",
            PF_EVERY, pd.ndraw / F, pd.ms / F, pd.nost / F, pd.lost / F, pd.other / F, n,
            by[0][0] / F, by[0][1] / F, by[1][0] / F, by[1][1] / F, by[1][2] / F, by[1][3] / F, by[1][4] / F, by[1][5] / F,
            by[2][0] / F, by[2][1] / F, by[2][2] / F, by[2][3] / F, by[2][4] / F, by[3][0] / F, by[3][1] / F, by[3][2] / F);
    for (i = 0; i < n && i < 10; i++) {
        uint32_t t = (uint32_t)srt[i][1], k = pd.t[t].k;
        fprintf(stderr, "[GPUPROF2] #%u %.3f ms/flip %.1f%% | %.1f draws/flip %.1f us/draw %.2f Mpix/flip | %s%s%s%s tex%u verts<=%u area %s%s\n",
                i + 1, pd.t[t].ms / F, pd.ms > 0 ? 100.0 * pd.t[t].ms / pd.ms : 0.0, pd.t[t].n / F, 1e3 * pd.t[t].ms / pd.t[t].n,
                pd.t[t].pix / F * 1e-6, k & 8 ? "vsh" : k & 4 ? "2D" : "cpu3d", k & 1 ? " blend" : " opaque",
                k & 2 ? " atest" : "", k & 16 ? " shadowrecv" : "", k >> 5 & 7, 1u << (k >> 8 & 31), an[k >> 24 & 7],
                (k & 4) && (k >> 24 & 7) >= 4 ? " (fullscreen)" : "");
    }
    memset(pd.t, 0, sizeof pd.t);
    pd.ndraw = pd.nost = pd.lost = 0; pd.ms = pd.other = 0;
}
static void pf_close(VkCommandBuffer c)
{
    PfSeg *s;
    if (pf.on > 0 && (s = pf_find(c))) s->closed = 1;
}
static void pf_present_hook(VkCommandBuffer c, int op)   /* nv2a_vk_present.c: 0 begun, 1 before its end */
{
    if (op == 0) pf_open(c);
    else { pf_mark(c, PK_PRESENT); pf_close(c); }
}

/* At the flip: take in finished segments (oldest first), report every 150 flips. */
static void pf_flip(void)
{
    uint64_t v[PF_Q][2];
    uint32_t k, ncb = 0;
    /* A driver whose stamps inside one command buffer are all equal (MoltenVK stamps
       at completion): the time between command buffers' completions, in completion
       order, goes to the buffer's first piece of work (the GPU is the bottleneck when
       this matters, so buffers run back to back; gaps over 100 ms are idle). */
    static struct { uint64_t end; uint8_t kind, tgt; uint32_t draws; } cb[PF_SEG];
    if (pf.on <= 0) return;
    while (pf.tail != pf.head) {
        PfSeg *s = &pf.seg[pf.tail % PF_SEG];
        if (!s->closed && pf.head - pf.tail < PF_SEG / 2) break;
        if (!s->closed) { s->closed = 1; s->n = 0; pf.drop++; }   /* never submitted: skip it */
        if (s->n >= 2) {
            VkResult r = vkGetQueryPoolResults(g.d.dev, pf.qp, (uint32_t)(s - pf.seg) * PF_Q, s->n, sizeof v, v,
                                               sizeof v[0], VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            if (r == VK_NOT_READY || (r == VK_SUCCESS && !v[s->n - 1][1])) break;
            if (s->pdb) pd_take(s);
            if (r == VK_SUCCESS && v[s->n - 1][0] == v[0][0] && s->kind[1] < PK_N) {
                cb[ncb].end = v[0][0]; cb[ncb].kind = s->kind[1]; cb[ncb].tgt = s->tgt[1]; cb[ncb++].draws = s->draws[1];
                pf.cbmode = 1;
            }
            for (k = 1; r == VK_SUCCESS && k < s->n; k++) {
                if (v[k][0] < v[k - 1][0] || s->kind[k] >= PK_N) continue;
                double ms = (double)(v[k][0] - v[k - 1][0]) * pf.tsp * 1e-6;
                pf.ms[s->kind[k]] += ms; pf.npass[s->kind[k]]++;
                if (s->kind[k] <= PK_DEPTH) { pf.t[s->tgt[k]].ms += ms; pf.t[s->tgt[k]].n++; pf.t[s->tgt[k]].draws += s->draws[k]; }
            }
        }
        if (s->pdb) pd_take(s);                 /* dropped or too short: free its block */
        pf.tail++;
    }
    qsort(cb, ncb, sizeof cb[0], pf_cmp);
    for (k = 0; k < ncb; k++) {
        double ms = pf.last && cb[k].end > pf.last ? (double)(cb[k].end - pf.last) * pf.tsp * 1e-6 : 0.0;
        if (cb[k].end > pf.last) pf.last = cb[k].end;
        if (ms <= 0.0 || ms > 100.0) continue;
        pf.ms[cb[k].kind] += ms;
        if (cb[k].kind <= PK_DEPTH) pf.t[cb[k].tgt].ms += ms;
    }
    if (++pf.flips % PF_EVERY) return;
    char b[1536]; int o = 0; double tot = 0;
    for (k = 0; k < PK_N; k++) tot += pf.ms[k];
    o += snprintf(b + o, sizeof b - (size_t)o, "[GPUPROF] %d flips: %.2f ms/flip GPU%s |", PF_EVERY, tot / PF_EVERY, pf.cbmode ? " (per command buffer)" : "");
    for (k = 0; k < PK_N; k++)
        o += snprintf(b + o, sizeof b - (size_t)o, " %s %.2f (%.1f/flip)", pk_name[k], pf.ms[k] / PF_EVERY, pf.npass[k] / (double)PF_EVERY);
    o += snprintf(b + o, sizeof b - (size_t)o, " | dropped %llu | targets:", (unsigned long long)pf.drop);
    for (k = 0; k < pf.nt && o < (int)sizeof b - 96; k++)
        o += snprintf(b + o, sizeof b - (size_t)o, " %#x %ux%u@%ux%u %.2f ms %.1f passes %.0f draws;", pf.t[k].va,
                      pf.t[k].sw, pf.t[k].sh, pf.t[k].w, pf.t[k].h, pf.t[k].ms / PF_EVERY, pf.t[k].n / (double)PF_EVERY, pf.t[k].draws / (double)PF_EVERY);
    fprintf(stderr, "%s\n", b);
    o = snprintf(b, sizeof b, "[GPUPROF] record cpu/flip: %.0f draws,", pf.cdraws / (double)PF_EVERY);
    for (k = 0; k < PC_N; k++)
        o += snprintf(b + o, sizeof b - (size_t)o, " %s %.2f ms", pc_name[k], pf.cpu[k] / 1e6 / PF_EVERY);
    fprintf(stderr, "%s (us/draw %.2f)\n", b, pf.cdraws ? pf.cpu[PC_DRAW] / 1e3 / (double)pf.cdraws : 0.0);
    if (pd.on) pd_report();
    memset(pf.cpu, 0, sizeof pf.cpu); pf.cdraws = 0;
    memset(pf.ms, 0, sizeof pf.ms); memset(pf.npass, 0, sizeof pf.npass); memset(pf.t, 0, sizeof pf.t);
    pf.nt = 0; pf.drop = 0;
}
