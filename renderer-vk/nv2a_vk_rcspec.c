/* nv2a_vk_rcspec.c - combiner pipelines specialized per program (rcspec-20261207).
   #included by nv2a_backend_vk.c after make_pipeline.

   nv2a_bk_rc.frag interprets the combiner words per pixel: a loop over up to 8
   stages indexing a 16-register file, which drivers keep in scratch memory. The
   same SPIR-V takes the words as specialization constants (RC_SPEC), so a
   pipeline made with them folds into straight-line code for that program, with
   no runtime GLSL (the PS5 has none). Pipelines are made on a worker thread; a
   draw uses the generic (interpreting) pipeline until its own is ready, so a new
   program never stalls a frame. Never evicted (RCS_CAP keys; past 3/4 full the
   generic one). The VkPipelineCache all pipelines use is saved to disk when the
   worker goes idle and loaded at start (NV2A_VK_PIPECACHE=<file>, 0 none).
   NV2A_VK_RC_SPEC: 0 off (the old path), 1 on (default), 2 made on
   the render thread at first use (tests: identical frames from the first draw). */
#define RCS_N   37                      /* the words, as nv2a_bk_rc.frag's constant ids 1-37 */
#define RCS_CAP 4096u
#define RCS_Q   1024u
typedef struct { PipeKey k; uint32_t w[RCS_N]; } RcsKey;
typedef struct { RcsKey key; uint64_t h; VkPipeline p; _Atomic int st; } RcsEnt;   /* st 0 free, 1 queued, 2 ready, 3 failed */
static struct {
    int on;                             /* 0 not read yet, -1 off, 1 worker, 2 sync */
    RcsEnt *t; uint32_t n;
    pthread_mutex_t mu; pthread_cond_t cv;
    uint32_t q[RCS_Q], qh, qt;          /* entry indices, under mu */
    uint64_t hits, gen;                 /* draws: specialized, generic (render thread) */
    _Atomic uint64_t built, fails, ns, maxns;
    int dirty;                          /* worker: built since the last save */
    char path[512];
} rcs;

static void rcs_save(void)              /* worker thread, idle after new pipelines */
{
    size_t n = 0; void *b; FILE *f; char tmp[530];
    VkResult r = VK_SUCCESS;
    if (!g.pcache || !rcs.path[0]) return;
    if ((r = vkGetPipelineCacheData(g.d.dev, g.pcache, &n, NULL)) != VK_SUCCESS || !n || !(b = malloc(n))) {
        fprintf(stderr, "[RCSPEC] pipeline cache not saved: size %zu, VkResult %d\n", n, r);
        return;
    }
    snprintf(tmp, sizeof tmp, "%s.tmp", rcs.path);
    if ((r = vkGetPipelineCacheData(g.d.dev, g.pcache, &n, b)) != VK_SUCCESS || !(f = fopen(tmp, "wb")))
        fprintf(stderr, "[RCSPEC] pipeline cache not saved: VkResult %d, open %s failed\n", r, tmp);
    else {
        int ok = fwrite(b, 1, n, f) == n;
        ok = fclose(f) == 0 && ok;
        if (ok && rename(tmp, rcs.path) == 0)
            fprintf(stderr, "[RCSPEC] pipeline cache saved: %zu KB, %s\n", n >> 10, rcs.path);
        else fprintf(stderr, "[RCSPEC] pipeline cache not saved: write/rename of %s failed\n", tmp);
    }
    free(b);
}

/* The VkPipelineCache for every pipeline, loaded from disk once (render thread,
   before the worker starts). */
static VkPipelineCache pcache(void)
{
    static int done;
    if (done) return g.pcache;
    done = 1;
    const char *e = getenv("NV2A_VK_PIPECACHE"), *home = getenv("HOME");
    if (e && e[0] == '0' && !e[1]) rcs.path[0] = 0;
    else if (e && e[0]) snprintf(rcs.path, sizeof rcs.path, "%s", e);
    else {
#if defined(__PROSPERO__)
        snprintf(rcs.path, sizeof rcs.path, "/data/crimsonskies-ps5/vkpipe.bin");
#elif defined(__APPLE__)
        snprintf(rcs.path, sizeof rcs.path, "%s/Library/Caches/crimsonskies-vkpipe.bin", home ? home : ".");
#else
        snprintf(rcs.path, sizeof rcs.path, "vkpipe.bin");
#endif
    }
    (void)home;
    void *data = NULL; size_t n = 0; FILE *f;
    if (rcs.path[0] && (f = fopen(rcs.path, "rb"))) {
        if (fseek(f, 0, SEEK_END) == 0 && (long)(n = (size_t)ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0
                && (data = malloc(n)) && fread(data, 1, n, f) != n) { free(data); data = NULL; }
        fclose(f);
    }
    VkPipelineCacheCreateInfo ci; memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    ci.initialDataSize = data ? n : 0; ci.pInitialData = data;
    if (vkCreatePipelineCache(g.d.dev, &ci, NULL, &g.pcache) != VK_SUCCESS) {
        ci.initialDataSize = 0; ci.pInitialData = NULL;   /* a bad file: start empty */
        if (vkCreatePipelineCache(g.d.dev, &ci, NULL, &g.pcache) != VK_SUCCESS) g.pcache = VK_NULL_HANDLE;
    }
    fprintf(stderr, "[RCSPEC] pipeline cache %s: %zu KB loaded\n", rcs.path[0] ? rcs.path : "(not saved)", data ? n >> 10 : 0);
    free(data);
    return g.pcache;
}

static void rcs_build(RcsEnt *e)
{
    uint64_t t0 = xbox_HostNowNs(), dt, m;
    VkPipeline p = make_pipeline(&e->key.k, e->key.w);
    dt = xbox_HostNowNs() - t0;
    atomic_fetch_add(&rcs.ns, dt);
    for (m = atomic_load(&rcs.maxns); dt > m && !atomic_compare_exchange_weak(&rcs.maxns, &m, dt); ) ;
    e->p = p;
    uint64_t nb = atomic_fetch_add(p ? &rcs.built : &rcs.fails, 1) + 1;
    if (nb <= 3 || !p) fprintf(stderr, "[RCSPEC] %s #%llu: %u stages, stage program %#x, %.1f ms\n", p ? "built" : "FAILED",
                               (unsigned long long)nb, e->key.w[34] & 0xFFu, e->key.w[35], dt / 1e6);
    atomic_store_explicit(&e->st, p ? 2 : 3, memory_order_release);
}

static void *rcs_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&rcs.mu);
    for (;;) {
        while (rcs.qh == rcs.qt) {
            if (rcs.dirty) { rcs.dirty = 0; pthread_mutex_unlock(&rcs.mu); rcs_save(); pthread_mutex_lock(&rcs.mu); continue; }
            pthread_cond_wait(&rcs.cv, &rcs.mu);
        }
        RcsEnt *e = &rcs.t[rcs.q[rcs.qt++ % RCS_Q]];
        pthread_mutex_unlock(&rcs.mu);
        rcs_build(e);
        pthread_mutex_lock(&rcs.mu);
        rcs.dirty = 1;
    }
    return NULL;
}

static void rcs_init(void)
{
    const char *e = getenv("NV2A_VK_RC_SPEC");
    pthread_attr_t at; pthread_t th;
    rcs.on = e && e[0] == '0' ? -1 : e && e[0] == '2' ? 2 : 1;
    if (rcs.on < 0) return;
    pcache();
    if (!(rcs.t = (RcsEnt *)calloc(RCS_CAP, sizeof *rcs.t))) { rcs.on = -1; return; }
    if (rcs.on == 1) {
        pthread_mutex_init(&rcs.mu, NULL); pthread_cond_init(&rcs.cv, NULL);
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 4u << 20);   /* the driver's shader compiler runs here */
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &at, rcs_main, NULL)) rcs.on = 2;
    }
    fprintf(stderr, "[RCSPEC] on (%s)\n", rcs.on == 1 ? "worker" : "sync");
}

/* The specialized pipeline for k + cs's program when ready, else NULL (queued). */
static VkPipeline rcs_get(const PipeKey *k, const Nv2aCombinerState *cs)
{
    RcsKey r;
    const Nv2aCombiner *c = &cs->rc;
    uint32_t n = c->control & 0xFFu, i, j;
    RcsEnt *e = NULL;
    if (!rcs.on) rcs_init();
    if (rcs.on < 0) return VK_NULL_HANDLE;
    if (n > 8) n = 8;
    memset(&r, 0, sizeof r);            /* stages past n never run: left 0, one key per program */
    r.k = *k;
    for (j = 0; j < n; j++) {
        r.w[j] = c->color_icw[j]; r.w[8 + j] = c->alpha_icw[j];
        r.w[16 + j] = c->color_ocw[j]; r.w[24 + j] = c->alpha_ocw[j];
    }
    r.w[32] = c->final0; r.w[33] = c->final1; r.w[34] = c->control; r.w[35] = c->stage_program; r.w[36] = cs->pad;
    uint64_t h = fnv(1469598103934665603ull, (const uint8_t *)&r, sizeof r);
    for (i = (uint32_t)h & (RCS_CAP - 1), j = 0; j < 32; j++, i = (i + 1) & (RCS_CAP - 1)) {
        e = &rcs.t[i];
        int st = atomic_load_explicit(&e->st, memory_order_acquire);
        if (!st) break;
        if (e->h == h && !memcmp(&e->key, &r, sizeof r)) {
            if (st == 2) { rcs.hits++; return e->p; }
            rcs.gen++; return VK_NULL_HANDLE;
        }
    }
    rcs.gen++;
    if (j == 32 || rcs.n >= RCS_CAP / 4 * 3) return VK_NULL_HANDLE;   /* full: generic from now on */
    e->key = r; e->h = h; rcs.n++;
    if (rcs.on == 2) { rcs_build(e); return e->p; }
    pthread_mutex_lock(&rcs.mu);
    if (rcs.qh - rcs.qt < RCS_Q) {
        atomic_store(&e->st, 1);
        rcs.q[rcs.qh++ % RCS_Q] = (uint32_t)(e - rcs.t);
        pthread_cond_signal(&rcs.cv);
    } else atomic_store(&e->st, 3);     /* queue full: this program stays generic */
    pthread_mutex_unlock(&rcs.mu);
    return VK_NULL_HANDLE;
}

static void rcs_report(void)            /* with the [VK] lines, every 150 flips */
{
    uint64_t b = atomic_load(&rcs.built);
    if (rcs.on <= 0) return;
    fprintf(stderr, "[RCSPEC] 150 flips: %llu combiner draws specialized, %llu generic; programs %u, built %llu,"
            " failed %llu, build %.1f ms mean %.1f max\n", (unsigned long long)rcs.hits, (unsigned long long)rcs.gen,
            rcs.n, (unsigned long long)b, (unsigned long long)atomic_load(&rcs.fails),
            b ? atomic_load(&rcs.ns) / 1e6 / (double)b : 0.0, atomic_load(&rcs.maxns) / 1e6);
    rcs.hits = rcs.gen = 0;
}
