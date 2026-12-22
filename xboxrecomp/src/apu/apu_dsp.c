/*
 * MCPX APU DSP (GP/EP) - Stub implementation
 *
 * The DSP Global Processor (GP) and Encode Processor (EP) handle effects
 * processing (reverb, chorus, etc.) and final output encoding. The full
 * DSP is ~3000 lines of DSP56300 emulation code.
 *
 * For initial audio, we bypass the DSP entirely:
 * - VP mixbins are passed directly to the EP output
 * - GP effects processing is skipped
 * - The EP just copies mixbin 0/1 (front L/R) to the monitor buffer
 *
 * This gives us basic voice playback without effects. The DSP can be
 * connected later for reverb, EQ, and other processing.
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "apu_state.h"
#include "fpconv.h"

#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "apu_hrir_kemar.h"

/* ── Audio settings (apu.h: apu_audio_set) ──────────────────────────────── */

volatile float g_apu_vol[APU_VOL_COUNT] = { 1.0f, 1.0f, 1.0f, 1.0f };
volatile int g_apu_headphones, g_apu_sinc;

static const char *const s_vol_keys[APU_VOL_COUNT] = {
    "volume_master", "volume_music", "volume_effects", "volume_voice"
};

int apu_audio_set(const char *key, const char *value)
{
    char *end;
    long n;

    if (!key || !value)
        return -1;
    if (!strcmp(key, "resampler")) {
        if (!strcmp(value, "sinc"))   { g_apu_sinc = 1; return 0; }
        if (!strcmp(value, "linear")) { g_apu_sinc = 0; return 0; }
        return -1;
    }
    n = strtol(value, &end, 10);
    if (end == value || *end)
        return -1;
    if (!strcmp(key, "headphones")) {
        g_apu_headphones = n != 0;
        return 0;
    }
    for (int i = 0; i < APU_VOL_COUNT; i++)
        if (!strcmp(key, s_vol_keys[i])) {
            g_apu_vol[i] = (float)(n < 0 ? 0 : n > 100 ? 100 : n) / 100.0f;
            return 0;
        }
    return -1;
}

int apu_audio_get(const char *key)
{
    if (!key) return -1;
    if (!strcmp(key, "headphones")) return g_apu_headphones;
    if (!strcmp(key, "resampler"))  return g_apu_sinc;
    for (int i = 0; i < APU_VOL_COUNT; i++)
        if (!strcmp(key, s_vol_keys[i]))
            return (int)(g_apu_vol[i] * 100.0f + 0.5f);
    return -1;
}

/* RECOMP_AUDIO_<KEY>, once at init; a bad value is reported and ignored. */
static void apu_audio_env(void)
{
    static const char *const keys[] = {
        "headphones", "resampler", "volume_master", "volume_music",
        "volume_effects", "volume_voice"
    };
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        char name[48] = "RECOMP_AUDIO_";
        size_t n = strlen(name);
        for (const char *k = keys[i]; *k && n < sizeof name - 1; k++)
            name[n++] = (char)(*k >= 'a' && *k <= 'z' ? *k - 32 : *k);   /* ASCII: no locale (PS5's ctype goes through stand-ins) */
        name[n] = 0;
        const char *e = getenv(name);
        if (e && *e) {
            if (apu_audio_set(keys[i], e))
                fprintf(stderr, "[APU] %s=%s: not a valid value, ignored\n", name, e);
            else
                fprintf(stderr, "[APU] %s=%s\n", name, e);
        }
    }
}

/* ── Headphone downmix ─────────────────────────────────────────────────────
 *
 * DirectSound's bins (XDK DSMIXBIN_*): 0/1 front L/R, 2 centre, 3 LFE, 4/5
 * back L/R, 6-9 the 3D ("XTLK") front L/R and back L/R, 10 the I3DL2 reverb
 * send, 11 up the effect sends. 0-5 are Cxbx-Reloaded's XbDSoundTypes.h;
 * 6-10 are from the XDK header from memory, and match what Jet Set Radio
 * Future's 3D voices route to (apu_dsp.c's note below: bins 6 to 10).
 *
 * The 3D bins and the back pair are four virtual speakers at +-30 and +-110
 * degrees, each convolved with the KEMAR head response for its direction, so
 * a 3D voice DirectSound pans gets the interaural time and level difference
 * and the pinna colouring of where it was panned. Front L/R (2D music and UI)
 * go to the ears unchanged, centre and LFE to both at -3 dB, the reverb send
 * (no reverb here) to both at -6 dB, the effect sends even/odd as before.
 * A 3D voice the guest gave its own HRTF already left the VP binaural and on
 * bins 0/1 (voice_process). Cost: 2 ears x 4 speakers x 64 taps a sample. */
static float s_hp_hist[4][APU_HRIR_TAPS - 1 + NUM_SAMPLES_PER_FRAME];

static void hp_downmix(float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                       float out[NUM_SAMPLES_PER_FRAME][2])
{
    enum { H = APU_HRIR_TAPS - 1 };
    /* virtual speakers FL, FR, BL, BR */
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        s_hp_hist[0][H + i] = mixbins[6][i];
        s_hp_hist[1][H + i] = mixbins[7][i];
        s_hp_hist[2][H + i] = mixbins[4][i] + mixbins[8][i];
        s_hp_hist[3][H + i] = mixbins[5][i] + mixbins[9][i];
    }
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        float l = mixbins[0][i] + 0.7071f * (mixbins[2][i] + mixbins[3][i])
                + 0.5f * mixbins[10][i];
        float r = mixbins[1][i] + 0.7071f * (mixbins[2][i] + mixbins[3][i])
                + 0.5f * mixbins[10][i];
        for (int b = 11; b < NUM_MIXBINS; b++) {
            if (b & 1) r += mixbins[b][i];
            else       l += mixbins[b][i];
        }
        const float *fl = &s_hp_hist[0][H + i], *fr = &s_hp_hist[1][H + i];
        const float *bl = &s_hp_hist[2][H + i], *br = &s_hp_hist[3][H + i];
        for (int k = 0; k < APU_HRIR_TAPS; k++) {
            l += apu_hrir[0][k] * fl[-k] + apu_hrir[1][k] * fr[-k]
               + apu_hrir[2][k] * bl[-k] + apu_hrir[3][k] * br[-k];
            r += apu_hrir[0][k] * fr[-k] + apu_hrir[1][k] * fl[-k]
               + apu_hrir[2][k] * br[-k] + apu_hrir[3][k] * bl[-k];
        }
        out[i][0] = l;
        out[i][1] = r;
    }
    for (int s = 0; s < 4; s++)
        memmove(s_hp_hist[s], s_hp_hist[s] + NUM_SAMPLES_PER_FRAME, H * sizeof(float));
}

/* ── DSP command doorbell acknowledgement ────────────────────────────────
 *
 * DirectSound does not stop at creating the device. It hands the audio DSP a
 * command block in guest RAM, writes a command word, and spins until the DSP
 * writes zero back. On real hardware the GP runs a DSP56300 program that does
 * that. Here the DSP is a passthrough stub, so the word never changes and the
 * title hangs inside DirectSound initialisation -- which on Wreckless gates the
 * entire engine, not just audio.
 *
 * RECOMP_APU_DSP_ACK=<addr>[,<addr>...] clears those guest dwords once per APU
 * frame, which is what "the command completed" looks like to the title.
 *
 * RECOMP_APU_DSP_ACK=auto, the default when the variable is unset, finds the
 * doorbell from what the title programs; "0" or "off" turns the ack off.
 * The XDK DSOUND GP program takes its commands through the first page of
 * the GP's scratch space: a 2 KB command FIFO, then a header whose dword at
 * +0x810 is the doorbell the host writes and the DSP program clears (the
 * DSOUND submit of every XDK title seen spins on <block>+0x810). The
 * scratch pages are what NV_PAPU_GPSADDR's scatter-gather table maps -- 8
 * bytes an entry, the physical page in the first dword, as xemu's apu.c
 * scratch_rw walks it -- so the doorbell is SGE[0] + 0x810 wherever the
 * contiguous allocator put the block. A fixed address moves with allocation
 * order (reserving physical page 0 moved one title's by a page); this does
 * not. Wreckless fits too: its doorbell 0x014F8810 is the first page of the
 * scratch its GPSADDR table (0x01504000) maps, not the table itself, which
 * is where the earlier note here looked.
 *
 * ponytail: this is a handshake acknowledgement, not a DSP. It says every
 * command succeeded instantly and computes nothing, so anything whose *result*
 * the title reads back will still be wrong. The real fix is DSP56300 emulation
 * in the GP/EP; this exists so audio init stops blocking everything behind it.
 */
#define APU_DSP_ACK_MAX 8
#define GP_DOORBELL_OFFSET 0x810u
static uint32_t s_dsp_ack[APU_DSP_ACK_MAX];
static int s_dsp_ack_count = -1;
static int s_dsp_ack_auto;                /* =auto: derive from GPSADDR */
static uint32_t s_dsp_ack_auto_page;      /* the page last reported */
static volatile int s_gp_in_reset;        /* last GPRST write held the GP */

static void dsp_ack_init(void)
{
    const char *spec = getenv("RECOMP_APU_DSP_ACK");
    char buf[256], *p, *end;

    s_dsp_ack_count = 0;
    if (!spec || !*spec)
        spec = "auto";                    /* default: derive it */
    if (!strcmp(spec, "0") || !strcmp(spec, "off"))
        return;
    if (!strcmp(spec, "auto")) {
        s_dsp_ack_auto = 1;
        fprintf(stderr, "[APU] DSP doorbell ack: auto (GP scratch page 0"
                        " + 0x%X, from GPSADDR)\n", GP_DOORBELL_OFFSET);
        return;
    }
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (p = buf; *p && s_dsp_ack_count < APU_DSP_ACK_MAX; ) {
        unsigned long v = strtoul(p, &end, 0);
        if (end == p)
            break;
        if (v)
            s_dsp_ack[s_dsp_ack_count++] = (uint32_t)v;
        p = (*end == ',') ? end + 1 : end;
    }
    if (s_dsp_ack_count)
        fprintf(stderr, "[APU] DSP doorbell ack: %d address(es), first 0x%08X\n",
                s_dsp_ack_count, s_dsp_ack[0]);
}

/* SUM EVERY MIXBIN THE GUEST ROUTED TO, NOT JUST THE FIRST TWO.
 *
 * Default ON. RECOMP_APU_MIXDOWN_ALL=0 restores the previous two-bin read,
 * because this changes audible output for every title and an escape hatch
 * costs one branch. */
static int mcpx_apu_mixdown_all(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_MIXDOWN_ALL");
        on = (e && *e) ? (atoi(e) != 0) : 1;
    }
    return on;
}

/* GPRST (GP region + 0xFFFC): the GP runs only with both reset bits set, as
 * in xemu's gp_write. Nothing else models the GP, so this is kept for the
 * =auto ack alone. Before the first write the GP counts as running: a title
 * that never touches GPRST keeps its ack. */
void mcpx_apu_dsp_gprst_write(uint32_t val)
{
    const uint32_t run = NV_PAPU_GPRST_GPRST | NV_PAPU_GPRST_GPDSPRST;
    int held = (val & run) != run;

    if (held != s_gp_in_reset && s_dsp_ack_auto)
        fprintf(stderr, "[APU] GPRST 0x%X: GP %s; DSP doorbell ack %s\n",
                val, held ? "held in reset" : "running",
                held ? "paused" : "resumed");
    s_gp_in_reset = held;
}

/* The doorbell for =auto: SGE[0] of the GP scratch table + 0x810, re-read on
 * every poll, so the slot always lies in the page the table names now. NULL
 * while GPSADDR is unset, the table's first entry names no page, or the GP
 * is held in reset: a title that tears DirectSound down frees the scratch,
 * and a dword cleared there after that would land in whatever reuses the
 * page. */
static uint32_t *dsp_ack_auto_slot(MCPXAPUState *d)
{
    uint32_t sge = qatomic_read(&d->regs[NV_PAPU_GPSADDR]), page;

    if (!sge || s_gp_in_reset)
        return NULL;
    page = *(const uint32_t *)mcpx_apu_phys(sge);
    if (!page || (page & 0xFFF))
        return NULL;                       /* table not filled in yet */
    if (page != s_dsp_ack_auto_page) {
        s_dsp_ack_auto_page = page;
        fprintf(stderr, "[APU] DSP doorbell: GP scratch SGE table 0x%08X maps"
                        " page 0x%08X (%s); doorbell at physical 0x%08X\n",
                sge, page, mcpx_apu_phys_class(page),
                page + GP_DOORBELL_OFFSET);
    }
    return (uint32_t *)(mcpx_apu_phys(page) + GP_DOORBELL_OFFSET);
}

void mcpx_apu_dsp_ack_poll(MCPXAPUState *d)
{
    int i;

    if (s_dsp_ack_count < 0)
        dsp_ack_init();
    if (!d->ram_ptr)
        return;
    if (s_dsp_ack_auto) {
        uint32_t *slot = dsp_ack_auto_slot(d);
        if (slot && *slot) {
            static int shown;
            if (shown++ < 3)
                fprintf(stderr, "[APU] DSP doorbell (auto): command 0x%08X"
                                " acknowledged\n", *slot);
            *slot = 0;
        }
    }
    for (i = 0; i < s_dsp_ack_count; i++) {
        uint32_t *slot = (uint32_t *)(d->ram_ptr + s_dsp_ack[i]);
        if (*slot) {
            static int shown[APU_DSP_ACK_MAX];
            if (shown[i]++ < 3)
                fprintf(stderr, "[APU] DSP doorbell 0x%08X: command 0x%08X"
                                " acknowledged\n", s_dsp_ack[i], *slot);
            *slot = 0;
        }
    }
}

void mcpx_apu_dsp_init(MCPXAPUState *d)
{
    /* The doorbell ack's state is file-static, so it outlives an instance:
     * a GP the last instance held in reset would leave this one's ack
     * paused, and the RECOMP_APU_DSP_ACK setting would never be read again.
     * Start from what a fresh process has. */
    fprintf(stderr, "[APU] DSP init\n");
    fflush(stderr);
    s_dsp_ack_count = -1;                  /* re-read on the first poll */
    s_dsp_ack_auto = 0;
    s_dsp_ack_auto_page = 0;
    s_gp_in_reset = 0;
    memset(s_hp_hist, 0, sizeof(s_hp_hist));
    apu_audio_env();

    /* Allocate minimal DSP state for GP and EP.
     * We need these to exist so reset doesn't crash,
     * but they won't actually run DSP programs. */
    d->gp.dsp = (DSPState *)calloc(1, sizeof(DSPState));
    d->ep.dsp = (DSPState *)calloc(1, sizeof(DSPState));

    if (d->gp.dsp) d->gp.dsp->is_gp = true;
    if (d->ep.dsp) d->ep.dsp->is_gp = false;

    d->gp.realtime = false;
    d->ep.realtime = false;

    fprintf(stderr, "[APU] DSP GP/EP initialized (STUBBED - passthrough mode)\n");
}

/* Called after the frame thread is joined. Only mcpx_apu_reset_locked
 * (currently uncalled) reads this state, and it would run on that thread.
 * Safe to call twice. */
void mcpx_apu_dsp_finalize(MCPXAPUState *d)
{
    free(d->gp.dsp);
    free(d->ep.dsp);
    d->gp.dsp = NULL;
    d->ep.dsp = NULL;
}

void mcpx_apu_update_dsp_preference(MCPXAPUState *d)
{
    /* In the real xemu, this reads settings to decide whether
     * GP/EP should run in realtime or cached mode. We ignore it. */
    (void)d;
}

void mcpx_apu_dsp_frame(MCPXAPUState *d,
                         float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    /* Bypass DSP: take mixbin 0 (front-left) and mixbin 1 (front-right)
     * and write them directly to the monitor frame buffer as the final
     * EP output.
     *
     * The Xbox DirectSound typically routes:
     *   Mixbin 0 = Front Left
     *   Mixbin 1 = Front Right
     *   Mixbin 2 = Center (often unused in stereo)
     *   Mixbin 3 = LFE
     *   Mixbin 4-5 = Rear L/R
     *
     * For stereo output, bins 0 and 1 are what we want.
     */

    int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;

    float hp[NUM_SAMPLES_PER_FRAME][2];
    const int headphones = g_apu_headphones;
    const float master = g_apu_vol[APU_VOL_MASTER];

    if (d->monitor.point != MCPX_APU_DEBUG_MON_VP) {
        if (headphones)
            hp_downmix(mixbins, hp);
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            /* Bins 2..31 used to be computed and then dropped on the floor.
             * On hardware the GP and EP mix the submixes down; here they are
             * stubs, so thirty of thirty-two bins were discarded every frame
             * with no counter anywhere to say so.
             *
             * Measured on Jet Set Radio Future, one 200 s gameplay run, with
             * a positive control moving beside it:
             *
             *     [APU-BIN] 2D heard=557466 lost=0
             *               3D heard=0      lost=377768
             *               lost by bin: 6,7,8,9,10
             *
             * 557,466 music voice-frames heard and none lost; 377,768 effect
             * voice-frames produced correctly and thrown away. The title's 3D
             * positional voices -- its sound effects -- are routed to bins 6
             * to 10 by the guest's own V0BIN..V3BIN, and music on 2D voices
             * lands in bins 0 and 1, which is why the music was always
             * audible and no effect ever was. Every instrument upstream of
             * this line read healthy.
             *
             * Gating the HRTF submix override was tried first and did not fix
             * it, so the defect is the width of this mixdown and nothing else.
             *
             * Even bins left, odd bins right, which preserves the stereo
             * pairing the guest set up -- bins 6/7 and 8/9 arrive with matched
             * counts. This is not what a real EP does; it is the cheapest
             * mixdown that stops discarding audio. */
            float left, right;
            if (headphones) {
                left = hp[i][0];
                right = hp[i][1];
            } else if (mcpx_apu_mixdown_all()) {
                left = 0.0f;
                right = 0.0f;
                for (int b = 0; b < NUM_MIXBINS; ++b) {
                    if (b & 1) right += mixbins[b][i];
                    else       left  += mixbins[b][i];
                }
            } else {
                left = mixbins[0][i];
                right = mixbins[1][i];
            }
            left *= master;
            right *= master;
            /* Clamp to [-1, 1] range */
            if (left > 1.0f) left = 1.0f;
            if (left < -1.0f) left = -1.0f;
            if (right > 1.0f) right = 1.0f;
            if (right < -1.0f) right = -1.0f;

            /* Convert to 16-bit and write (not accumulate) into frame buffer.
             * Each of the 8 sub-frames writes its own 32-sample slice. */
            d->monitor.frame_buf[off + i][0] = (int16_t)(left * 32767.0f);
            d->monitor.frame_buf[off + i][1] = (int16_t)(right * 32767.0f);
        }
    }

    g_dbg.gp.cycles = 0;
    g_dbg.ep.cycles = 0;
}
