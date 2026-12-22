/* apu_audio_test.c -- drives the VP + DSP mixdown with synthetic voices, no
 * game data. Built against either apu tree (orig or new); see run.sh.
 *   apu_audio_test scene <out.raw>            fixed mixed scene, 2 s
 *   apu_audio_test bench <nvoices>            ns per 32-sample frame
 *   apu_audio_test tone <src_hz> <f_hz> <out.raw>   one 2D mono PCM sine
 *   apu_audio_test pan <fl> <fr> <bl> <br> <out.raw>  3D noise voice, null
 *                                             HRTF, bins 6-9 at these
 *                                             attenuations (0 loud, 4095 off)
 *   apu_audio_test ghrtf <out.raw>            3D voice with a guest HRTF entry
 *   apu_audio_test cat <out.raw>              music 1 kHz / voice 2.31 kHz /
  *                                             effects 3.47 kHz, one voice each
 * Settings come from RECOMP_AUDIO_* as in the game. Output: int16 stereo. */
#include "apu_state.h"
#include "apu.h"
#include <time.h>
#include <math.h>

void mcpx_apu_vp_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size);

#define RAM_SIZE (64u << 20)
static uint8_t *g_ram;
uint8_t *mcpx_apu_phys(uint64_t a) { return g_ram + (a & (RAM_SIZE - 1)); }
const char *mcpx_apu_phys_class(uint64_t a) { (void)a; return "ram"; }
struct McpxApuDebug g_dbg, g_dbg_cache;
int g_dbg_voice_monitor = -1;
ApuIrqStats apu_irq_stats;
int apu_env_on(const char *n) { const char *e = getenv(n); return e && *e && *e != '0'; }
LONG InterlockedCompareExchange(volatile LONG *p, LONG x, LONG c) { return __sync_val_compare_and_swap(p, c, x); }
LONG InterlockedExchange(volatile LONG *p, LONG x) { return __sync_lock_test_and_set(p, x); }
VOID SwitchToThread(void) {}
VOID WakeConditionVariable(PCONDITION_VARIABLE cv) { (void)cv; }
BOOL QueryPerformanceCounter(PLARGE_INTEGER c) { c->QuadPart = 0; return 1; }
BOOL QueryPerformanceFrequency(PLARGE_INTEGER f) { f->QuadPart = 1; return 1; }

#define VADDR   0x00100000u
#define SGEADDR 0x00200000u
#define NOTIFY  0x00300000u
#define DATA    0x01000000u   /* SGE linear 0 maps here, page for page */
static uint32_t s_data_used;  /* bytes of linear buffer space handed out */

static MCPXAPUState *d;
static void m(uint32_t method, uint32_t arg) { mcpx_apu_vp_write(d, method, arg, 4); }

static uint32_t alloc_buf(const void *src, uint32_t bytes)
{
    uint32_t ba = s_data_used;
    memcpy(g_ram + DATA + ba, src, bytes);
    s_data_used = (s_data_used + bytes + 4095) & ~4095u;
    return ba;
}

/* IMA ADPCM, Xbox layout: per channel a 4-byte header then 32 bytes of
 * nibbles, channels interleaved every 4 bytes; 65 samples per block. */
static int encode_adpcm(const int16_t *in, int frames, int ch, uint8_t *out)
{
    static const uint16_t st[89] = {7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767};
    static const int it[8] = {-1,-1,-1,-1,2,4,6,8};
    /* the VP plays 64 samples a block (ADPCM_SAMPLES_PER_BLOCK); the 65th
     * repeats the next block's first */
    int blocks = (frames - 1) / 64, o = 0;
    for (int b = 0; b < blocks; b++) {
        const int16_t *s = in + b * 64 * ch;
        int pred[2], idx[2] = {0, 0};
        for (int c = 0; c < ch; c++) {
            pred[c] = s[c];
            out[o++] = (uint8_t)(s[c] & 0xff); out[o++] = (uint8_t)((uint16_t)s[c] >> 8);
            out[o++] = 0; out[o++] = 0;
        }
        for (int chunk = 0; chunk < 8; chunk++)
            for (int c = 0; c < ch; c++)
                for (int k = 0; k < 4; k++) {
                    uint8_t byte = 0;
                    for (int h = 0; h < 2; h++) {
                        int x = s[(1 + chunk * 8 + k * 2 + h) * ch + c];
                        int step = st[idx[c]], diff = x - pred[c], code = 0;
                        if (diff < 0) { code = 8; diff = -diff; }
                        int delta = step >> 3;
                        if (diff >= step) { code |= 4; diff -= step; delta += step; }
                        if (diff >= step >> 1) { code |= 2; diff -= step >> 1; delta += step >> 1; }
                        if (diff >= step >> 2) { code |= 1; delta += step >> 2; }
                        pred[c] += (code & 8) ? -delta : delta;
                        if (pred[c] > 32767) pred[c] = 32767;
                        if (pred[c] < -32768) pred[c] = -32768;
                        idx[c] += it[code & 7];
                        if (idx[c] < 0) idx[c] = 0;
                        if (idx[c] > 88) idx[c] = 88;
                        byte |= (uint8_t)(code << (4 * h));
                    }
                    out[o++] = byte;
                }
    }
    return blocks * 64;
}

static int16_t *sine(int frames, int ch, double sr, double f, double amp)
{
    int16_t *p = malloc(sizeof(int16_t) * frames * ch);
    for (int i = 0; i < frames; i++)
        for (int c = 0; c < ch; c++)
            p[i * ch + c] = (int16_t)lrint(amp * 32767.0 * sin(2 * M_PI * f * (i + 0.25 * c) / sr));
    return p;
}

static int16_t *noise(int frames)
{
    int16_t *p = malloc(sizeof(int16_t) * frames);
    uint32_t x = 12345;
    for (int i = 0; i < frames; i++) {
        x = x * 1664525u + 1013904223u;
        p[i] = (int16_t)((int32_t)(x >> 16) - 32768) / 4;
    }
    return p;
}

static int16_t pitch_for(double src_hz)
{
    return (int16_t)lrint(4096.0 * log2(src_hz / 48000.0));
}

/* One looping voice. adpcm: data already encoded; frames = sample frames. */
static void voice(int v, int list, const void *data, uint32_t bytes, int frames,
                  int stereo, int adpcm, double src_hz, uint32_t vbin,
                  int v6, int v7, const uint16_t vol[8])
{
    uint32_t ba = alloc_buf(data, bytes);
    uint32_t fmt = ((uint32_t)v6 << 0) | ((uint32_t)v7 << 5)
                 | NV_PAVS_VOICE_CFG_FMT_LOOP
                 | (stereo ? NV_PAVS_VOICE_CFG_FMT_STEREO : 0)
                 | ((uint32_t)(adpcm ? 0 : (stereo ? 1 : 0)) << 16)
                 | ((uint32_t)NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28)
                 | ((uint32_t)(adpcm ? NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM
                                     : NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16) << 30);
    if (adpcm) fmt |= (uint32_t)(stereo ? 1 : 0) << 16;   /* samples per block - 1 = channels - 1 */
    m(NV1BA0_PIO_SET_CURRENT_VOICE, v);
    m(NV1BA0_PIO_SET_VOICE_CFG_VBIN, vbin);
    m(NV1BA0_PIO_SET_VOICE_CFG_FMT, fmt);
    m(NV1BA0_PIO_SET_VOICE_CFG_ENV0, 0);
    m(NV1BA0_PIO_SET_VOICE_CFG_ENVA, 0);
    m(NV1BA0_PIO_SET_VOICE_CFG_ENV1, 0);
    m(NV1BA0_PIO_SET_VOICE_CFG_ENVF, 0);
    m(NV1BA0_PIO_SET_VOICE_CFG_MISC, 0);
    m(NV1BA0_PIO_SET_VOICE_TAR_HRTF, HRTF_NULL_HANDLE);
    m(NV1BA0_PIO_SET_VOICE_TAR_VOLA, ((uint32_t)vol[1] << 20) | ((uint32_t)vol[0] << 4)
                                   | ((vol[7] & 0xF) << 16) | (vol[6] & 0xF));
    m(NV1BA0_PIO_SET_VOICE_TAR_VOLB, ((uint32_t)vol[3] << 20) | ((uint32_t)vol[2] << 4)
                                   | (((vol[7] >> 4) & 0xF) << 16) | ((vol[6] >> 4) & 0xF));
    m(NV1BA0_PIO_SET_VOICE_TAR_VOLC, ((uint32_t)vol[5] << 20) | ((uint32_t)vol[4] << 4)
                                   | (((vol[7] >> 8) & 0xF) << 16) | ((vol[6] >> 8) & 0xF));
    m(NV1BA0_PIO_SET_VOICE_TAR_PITCH, (uint32_t)(uint16_t)pitch_for(src_hz) << 16);
    m(NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE, ba);
    m(NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO, 0);
    m(NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO, (uint32_t)frames - 1);
    m(NV1BA0_PIO_SET_ANTECEDENT_VOICE, (uint32_t)list << 16);
    m(NV1BA0_PIO_VOICE_ON, (uint32_t)v);
}

static uint32_t VB(int b0, int b1, int b2, int b3, int b4, int b5)
{
    return (uint32_t)b0 | (uint32_t)b1 << 5 | (uint32_t)b2 << 10
         | (uint32_t)b3 << 16 | (uint32_t)b4 << 21 | (uint32_t)b5 << 26;
}

static void init(void)
{
    g_ram = calloc(1, RAM_SIZE);
    d = calloc(1, sizeof(*d));
    d->ram_ptr = g_ram;
    for (uint32_t i = 0; i < 4096; i++)          /* SGE: linear page i -> DATA + i pages */
        *(uint32_t *)(g_ram + SGEADDR + i * 8) = DATA + i * 4096;
    d->regs[NV_PAPU_VPVADDR] = VADDR;
    d->regs[NV_PAPU_VPSGEADDR] = SGEADDR;
    d->regs[NV_PAPU_FENADDR] = NOTIFY;
    d->regs[NV_PAPU_TVL2D] = d->regs[NV_PAPU_TVL3D] = d->regs[NV_PAPU_TVLMP] = 0xFFFF;
    mcpx_apu_vp_reset(d);
    mcpx_apu_dsp_init(d);
    m(NV1BA0_PIO_SET_HRTF_SUBMIXES, 6 | 7 << 8 | 8 << 16 | 9 << 24);
    m(NV1BA0_PIO_SET_HRTF_HEADROOM, 0);
}

static void render(int frames, FILE *out)
{
    for (int f = 0; f < frames; f++) {
        float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
        memset(mixbins, 0, sizeof(mixbins));
        mcpx_apu_vp_frame(d, mixbins);
        mcpx_apu_dsp_frame(d, mixbins);
        int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;
        if (out) fwrite(d->monitor.frame_buf[off], 4, NUM_SAMPLES_PER_FRAME, out);
        d->ep_frame_div++;
    }
}

static const uint16_t VOL_FRONT[8] = {0, 0, 4095, 4095, 4095, 4095, 4095, 4095};
static const uint16_t VOL_SCENE[8] = {640, 640, 4095, 4095, 4095, 4095, 4095, 4095};

static void scene(int n2d, int n3d)
{
    int16_t *st = sine(48000, 2, 48000, 440, 0.3);
    int16_t *mo = sine(22050, 1, 22050, 1234, 0.3);
    int16_t *nz = noise(32000);
    int16_t *ad = sine(64 * 200 + 1, 2, 48000, 660, 0.3);
    static uint8_t adb[200 * 72];
    int fr = encode_adpcm(ad, 64 * 200 + 1, 2, adb);
    uint16_t v3d[8] = {640, 800, 1000, 1200, 900, 4095, 4095, 4095};
    for (int i = 0; i < n2d; i++) {
        int v = 100 + i;
        switch (i % 3) {
        case 0: voice(v, 1, st, 48000 * 4, 48000, 1, 0, 48000, VB(0, 1, 0, 0, 0, 0), 0, 0, VOL_SCENE); break;
        case 1: voice(v, 1, mo, 22050 * 2, 22050, 0, 0, 22050, VB(0, 1, 0, 0, 0, 0), 0, 0, VOL_SCENE); break;
        case 2: voice(v, 1, adb, (uint32_t)(fr / 64) * 72, fr, 1, 1, 48000, VB(0, 1, 0, 0, 0, 0), 0, 0, VOL_SCENE); break;
        }
    }
    for (int i = 0; i < n3d; i++)   /* 3D: V0-V3 are the HRTF submixes, V4 = I3DL2 send */
        voice(i, 2, nz, 32000 * 2, 32000, 0, 0, 32000 + 100 * i, VB(0, 0, 0, 0, 10, 0), 0, 0, v3d);
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    init();
    const char *mode = argv[1];
    if (!strcmp(mode, "scene")) {
        FILE *o = fopen(argv[2], "wb");
        scene(3, 2);
        /* a 3D voice with a guest HRTF entry too */
        m(NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY, 0);
        for (int s = 0; s < 15; s++)
            m(NV1BA0_PIO_SET_HRIR + 4 * s, (uint32_t)((s == 0 ? 100 : 3) | (s == 1 ? 60 : 2) << 8 | 1 << 16 | 1 << 24));
        m(NV1BA0_PIO_SET_HRIR_X, (uint32_t)(1 | 1 << 8 | (0x0200u << 16)));
        int16_t *nz = noise(32000);
        voice(10, 2, nz, 64000, 32000, 0, 0, 32000, VB(0, 0, 0, 0, 0, 0), 0, 0, VOL_SCENE);
        m(NV1BA0_PIO_SET_CURRENT_VOICE, 10);
        m(NV1BA0_PIO_SET_VOICE_TAR_HRTF, 0);
        render(3000, o);
        fclose(o);
    } else if (!strcmp(mode, "bench")) {
        int n = atoi(argv[2]);
        scene(n - n / 4, n / 4);
        render(200, NULL);
        struct timespec a, b;
        double best = 1e30;
        for (int rep = 0; rep < 7; rep++) {
            clock_gettime(CLOCK_MONOTONIC, &a);
            render(1500, NULL);
            clock_gettime(CLOCK_MONOTONIC, &b);
            double ns = ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / 1500.0;
            if (ns < best) best = ns;
        }
        printf("BENCH voices=%d ns_per_frame=%.0f\n", n, best);
    } else if (!strcmp(mode, "tone")) {
        double sr = atof(argv[2]), f = atof(argv[3]);
        int frames = (int)(argc > 5 ? atof(argv[5]) : 3.0) * (int)sr;   /* default 3 s: the 2 s render never reaches the loop point */
        int16_t *p = sine(frames, 1, sr, f, 0.5);
        voice(100, 1, p, (uint32_t)frames * 2, frames, 0, 0, sr, VB(0, 1, 0, 0, 0, 0), 0, 0, VOL_FRONT);
        FILE *o = fopen(argv[4], "wb");
        render(3000, o);
        fclose(o);
    } else if (!strcmp(mode, "pan")) {
        uint16_t vol[8] = {(uint16_t)atoi(argv[2]), (uint16_t)atoi(argv[3]),
                           (uint16_t)atoi(argv[4]), (uint16_t)atoi(argv[5]),
                           4095, 4095, 4095, 4095};
        int16_t *nz = noise(48000);
        voice(0, 2, nz, 96000, 48000, 0, 0, 48000, VB(0, 0, 0, 0, 0, 0), 0, 0, vol);
        FILE *o = fopen(argv[6], "wb");
        render(3000, o);
        fclose(o);
    } else if (!strcmp(mode, "ghrtf")) {
        m(NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY, 0);
        for (int s = 0; s < 15; s++)
            m(NV1BA0_PIO_SET_HRIR + 4 * s, (uint32_t)((s == 0 ? 100 : 0) | (s == 0 ? 40 : 0) << 8));
        m(NV1BA0_PIO_SET_HRIR_X, (uint32_t)(0x0400u << 16));
        int16_t *nz = noise(48000);
        uint16_t vol[8] = {0, 0, 200, 200, 4095, 4095, 4095, 4095};
        voice(0, 2, nz, 96000, 48000, 0, 0, 48000, 0, 0, 0, vol);
        m(NV1BA0_PIO_SET_CURRENT_VOICE, 0);
        m(NV1BA0_PIO_SET_VOICE_TAR_HRTF, 0);
        FILE *o = fopen(argv[2], "wb");
        render(3000, o);
        fclose(o);
    } else if (!strcmp(mode, "cat")) {
        int16_t *mu = sine(48001, 2, 48000, 1000, 0.25);
        static uint8_t adb[750 * 72];
        int fr = encode_adpcm(mu, 48001, 2, adb);   /* 750 blocks, 1 s */
        voice(100, 1, adb, (uint32_t)(fr / 64) * 72, fr, 1, 1, 48000, VB(0, 1, 0, 0, 0, 0), 0, 0, VOL_FRONT);
        int16_t *vo = sine(22050, 1, 22050, 2310, 0.25);
        voice(101, 1, vo, 22050 * 2, 22050, 0, 0, 22050, VB(0, 1, 0, 0, 0, 0), 0, 0, VOL_FRONT);
        int16_t *fx = sine(32001, 1, 32000, 3470, 0.25);
        static uint8_t fxb[500 * 36];
        int fr2 = encode_adpcm(fx, 32001, 1, fxb);   /* 500 blocks, 1 s */
        uint16_t v3d[8] = {0, 0, 4095, 4095, 4095, 4095, 4095, 4095};
        voice(0, 2, fxb, (uint32_t)(fr2 / 64) * 36, fr2, 0, 1, 32000, VB(0, 0, 0, 0, 0, 0), 0, 0, v3d);
        FILE *o = fopen(argv[2], "wb");
        render(3000, o);
        fclose(o);
    }
    return 0;
}
