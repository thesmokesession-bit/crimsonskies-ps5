/*
 * Read-only survey of the pushbuffer a title submits.
 *
 * The title builds NV2A commands in guest RAM and advances DMA_PUT; nothing
 * here executes them, so the framebuffer stays black however far the game
 * gets. Before any of that can be made to draw, the question is what it
 * actually asks for -- which methods, on which object classes, how many of
 * them -- because that is the difference between "the existing PGRAPH
 * translator nearly covers this" and "this needs a real one".
 *
 * Purely a reader: it walks the buffer and counts, and never writes to guest
 * memory or to the GPU state. Enabled with RECOMP_PB_SCAN.
 *
 * Pushbuffer encoding (NV20/NV2A), one dword per command header:
 *   (w & 0xE0030003) == 0x00000000  increasing methods
 *   (w & 0xE0030003) == 0x40000000  non-increasing (same method, count params)
 *   (w & 0x00000003) == 0x00000001  jump
 *   (w & 0x00000003) == 0x00000002  call
 *   (w & 0xFFFF0003) == 0x00020000  return
 * For a method header: count = (w >> 18) & 0x7FF, subchannel = (w >> 13) & 7,
 * method = w & 0x1FFC.
 */
#include "platform/host_time.h"   /* xbox_HostNowNs */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>   /* ptrdiff_t */
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

extern ptrdiff_t xbox_GetMemoryOffset(void);

#define PB_MAX_METHODS 4096

static struct { uint32_t method, subch, count; } s_seen[PB_MAX_METHODS];
static int s_seen_count;

/* Parse health. An inventory is only worth reading if the walk stayed in step
 * with the command stream: a decoder that desynchronises produces plausible
 * looking method numbers out of parameter data, and the counts then describe
 * nothing. Unrecognised words are the tell. */
static uint32_t s_tot_words, s_tot_unknown, s_tot_jumps, s_tot_segments;
static uint32_t s_tot_calls;

/* Executing is opt-in separately from surveying: a survey is read-only, while
 * the executor writes to guest memory. */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern int nv2a_pb_exec_constant_word(uint32_t method, uint32_t param);
extern void nv2a_pb_exec_report(void);

/* One word to the executor. SET_TRANSFORM_CONSTANT words, the bulk of a
 * skinning title's stream, take the executor's short path (see
 * nv2a_pb_exec_constant_word). */
static void exec_word(uint32_t subch, uint32_t method, uint32_t param)
{
    if (subch == 0 && method >= 0x0B80u && method < 0x0C00u
            && nv2a_pb_exec_constant_word(method, param))
        return;
    nv2a_pb_exec_method(subch, method, param);
}
static int s_exec_enabled = -1;
static int s_scan_enabled = -1;
extern int nv2a_walk_fast(void) __attribute__((weak));
/* NV2A_WALK_FAST (walkcost.md): the inventory is only reported under RECOMP_PB_SCAN, so it is not
   kept otherwise (=0: always kept, as before). */
static int s_note_on = -1;

/* Clears the NV2A request bits (xbox_memory_layout.c); called every 256
 * words while executing, so kickoffs are answered mid-walk. */
extern void xbox_Nv2aAckBusyBits(void);
extern void xbox_Nv2aKickPoll(void);
static uint32_t s_ack_tick;

/* Either switch, read once. The answer "not set" has to be cached as well as
 * "set": this runs on every pass of the NV2A poll loop, and on the default
 * path -- neither switch set -- a cache that only remembered "set" called
 * getenv on every pass, which walks the whole environment. */
static int pb_walk_enabled(void)
{
    if (s_exec_enabled < 0)
        s_exec_enabled = getenv("RECOMP_PB_EXEC") != NULL;
    if (s_scan_enabled < 0)
        s_scan_enabled = getenv("RECOMP_PB_SCAN") != NULL;
    if (s_note_on < 0) {
        s_note_on = s_scan_enabled || !nv2a_walk_fast || !nv2a_walk_fast();
    }
    return s_exec_enabled || s_scan_enabled;
}

/* Slot + 1 of each (subchannel, method) in s_seen. note() runs for every
 * pushbuffer word, so a linear search here was the executor's largest cost
 * (about 40% of its thread in X-Men Legends' levels). */
static uint16_t s_seen_slot[8][0x2000 / 4];

static void note_slow(uint32_t subch, uint32_t method);
static inline void note(uint32_t subch, uint32_t method) { if (s_note_on) note_slow(subch, method); }
static void note_slow(uint32_t subch, uint32_t method)
{
    uint16_t *slot = &s_seen_slot[subch & 7][(method & 0x1FFC) / 4];

    if (*slot) {
        s_seen[*slot - 1].count++;
        return;
    }
    if (s_seen_count >= PB_MAX_METHODS) {
        /* Silently dropping past the cap is how a truncated inventory reads as
         * "the title never does that" -- exactly the wrong conclusion when the
         * inventory is being used to decide what to implement. */
        static int warned;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "[PB] method table full at %d -- inventory is"
                            " truncated\n", PB_MAX_METHODS);
        }
    }
    if (s_seen_count < PB_MAX_METHODS) {
        s_seen[s_seen_count].method = method;
        s_seen[s_seen_count].subch  = subch;
        s_seen[s_seen_count].count  = 1;
        s_seen_count++;
        *slot = (uint16_t)s_seen_count;
    }
}

/* NV097 (Kelvin 3D class) methods worth naming. The point of the survey is to
 * decide what a translator has to implement, and a bare method number does not
 * answer that -- "0x1818 x412" only means something once it reads
 * INLINE_ARRAY. Unnamed ones still get counted. */
static const struct { uint32_t m; const char *name; } NV097_NAMES[] = {
    { 0x0000, "SET_OBJECT" },
    { 0x0100, "NO_OPERATION" },
    { 0x0104, "SET_WARNING_ENABLE" },
    { 0x0130, "SET_FLIP_READ" },
    { 0x0200, "SET_SURFACE_CLIP_HORIZONTAL" },
    { 0x0204, "SET_SURFACE_CLIP_VERTICAL" },
    { 0x0208, "SET_SURFACE_FORMAT" },
    { 0x020C, "SET_SURFACE_PITCH" },
    { 0x0210, "SET_SURFACE_COLOR_OFFSET" },
    { 0x0214, "SET_SURFACE_ZETA_OFFSET" },
    { 0x0300, "SET_ALPHA_TEST_ENABLE" },
    { 0x0304, "SET_BLEND_ENABLE" },
    { 0x030C, "SET_DEPTH_TEST_ENABLE" },
    { 0x0310, "SET_DITHER_ENABLE" },
    { 0x0314, "SET_LIGHTING_ENABLE" },
    { 0x033C, "SET_CULL_FACE_ENABLE" },
    { 0x0340, "SET_DEPTH_MASK" },
    { 0x0350, "SET_CLEAR_DEPTH_VALUE" },
    { 0x1D8C, "SET_CLEAR_DEPTH" },
    { 0x1D90, "SET_COLOR_CLEAR_VALUE" },
    { 0x1D94, "CLEAR_SURFACE" },
    { 0x1D6C, "SET_ZSTENCIL_CLEAR" },
    { 0x0B80, "SET_TRANSFORM_PROGRAM" },
    { 0x0B00, "SET_TRANSFORM_CONSTANT" },
    { 0x1720, "SET_VERTEX_DATA_ARRAY_OFFSET" },
    { 0x1760, "SET_VERTEX_DATA_ARRAY_FORMAT" },
    { 0x17FC, "SET_BEGIN_END" },
    { 0x1800, "ARRAY_ELEMENT16" },
    { 0x1808, "ARRAY_ELEMENT32" },
    { 0x1810, "DRAW_ARRAYS" },
    { 0x1818, "INLINE_ARRAY" },
    { 0x1B00, "SET_TEXTURE_OFFSET" },
    { 0x1B04, "SET_TEXTURE_FORMAT" },
    { 0x1B08, "SET_TEXTURE_ADDRESS" },
    { 0x1B0C, "SET_TEXTURE_CONTROL0" },
    { 0x1B14, "SET_TEXTURE_IMAGE_RECT" },
    { 0x0FD8, "SET_COMBINER_*" },
    { 0x0000, NULL },
};

static const char *nv097_name(uint32_t m)
{
    int i;
    for (i = 0; NV097_NAMES[i].name; i++)
        if (NV097_NAMES[i].m == m)
            return NV097_NAMES[i].name;
    return "";
}

void nv2a_pb_scan_report(void)
{
    int i;

    if (s_exec_enabled > 0) {
        nv2a_pb_exec_report();
        fprintf(stderr, "[PB] %u pushbuffer calls followed\n", s_tot_calls);
    }
    if (!s_seen_count || !getenv("RECOMP_PB_SCAN"))
        return;
    fprintf(stderr, "[PB] %u segments, %u words, %u jumps, %u calls,"
                    " %u unrecognised -- %d distinct (subchannel, method)"
                    " pairs\n",
            s_tot_segments, s_tot_words, s_tot_jumps, s_tot_calls,
            s_tot_unknown, s_seen_count);
    for (i = 0; i < s_seen_count; i++)
        fprintf(stderr, "  [PB]   subch %u  method 0x%04X  x%-6u %s\n",
                s_seen[i].subch, s_seen[i].method, s_seen[i].count,
                nv097_name(s_seen[i].method));
    fflush(stderr);
}

/* Walk the pushbuffer the way the GPU's DMA engine does, from our own read
 * position up to the title's DMA_PUT.
 *
 * This used to scan only the bytes between the previous PUT and this one,
 * stop at the first jump, skip subroutine calls, and skip the whole segment
 * whenever PUT wrapped back to the start of the ring. Each of those drops
 * commands: XDK D3D sends state and vertex-program uploads through CALLs into
 * pre-built pushbuffers, and every wrap lost a segment. What survived drew
 * with stale state -- untransformed meshes run through the pre-transformed
 * pass-through program, garbled text.
 *
 * So: keep a GET of our own (physical, like the register), follow JUMP and
 * CALL/RETURN (NV2A has one level of subroutine), and stop when GET reaches
 * PUT. Addresses are physical; the contiguous window at XBOX_CONTIG_BASE is
 * the physical view.
 *
 * ponytail: if the walk desynchronises (a run of words that decode as
 * nothing), GET snaps to PUT rather than wandering through guest RAM. */
#define PB_PHYS_MASK 0x0FFFFFFCu
#define PB_RAM_BYTES (64u * 1024u * 1024u)   /* XBOX_CONTIG_SIZE */

/* A jump or call outside RAM means the walk is reading data as commands. */
/* The last command headers decoded, so a desync can be traced back to the
 * command that caused it. */
#define PB_HIST 8
static struct { uint32_t at, w; } s_hist[PB_HIST];
static unsigned s_hist_n;
/* The last jumps/calls/returns taken, and resyncs (w = 0xFFFFFFFF). */
static struct { uint32_t at, w, to; } s_flow[PB_HIST];
static unsigned s_flow_n;
static void pb_flow(uint32_t at, uint32_t w, uint32_t to)
{
    s_flow[s_flow_n % PB_HIST].at = at;
    s_flow[s_flow_n % PB_HIST].w = w;
    s_flow[s_flow_n % PB_HIST].to = to;
    s_flow_n++;
}

static int pb_bad_target(uint32_t w, uint32_t at, uint32_t target, uint32_t put)
{
    static unsigned total;
    unsigned k;
    if (target < PB_RAM_BYTES)
        return 0;
    if (++total <= 16 || total % 100 == 0) {
        fprintf(stderr, "  [PB] bad target #%u 0x%08X from word 0x%08X at 0x%08X"
                        " (PUT 0x%08X); resync\n", total, target, w, at, put);
        if (total <= 4)
            for (k = 0; k < PB_HIST && k < s_hist_n; k++) {
                unsigned i = (s_hist_n - 1 - k) % PB_HIST;
                fprintf(stderr, "  [PB]   earlier header 0x%08X at 0x%08X\n",
                        s_hist[i].w, s_hist[i].at);
            }
        if (total <= 4)
            for (k = 0; k < PB_HIST && k < s_flow_n; k++) {
                unsigned i = (s_flow_n - 1 - k) % PB_HIST;
                fprintf(stderr, "  [PB]   earlier flow 0x%08X at 0x%08X -> 0x%08X\n",
                        s_flow[i].w, s_flow[i].at, s_flow[i].to);
            }
    }
    return 1;
}
static uint32_t s_get = 0xFFFFFFFFu, s_ret;
static int      s_in_call;

/* A method whose parameters the walk has not all reached: the header said
 * `count` words and PUT came first. The DMA engine stalls at PUT and carries
 * on with the same method when PUT moves; reading the next word as a new
 * header instead would decode vertex data as commands. (D3D streams large
 * inline arrays across several kicks, so this is routine, not a desync.) */
static uint32_t s_pend_left, s_pend_i, s_pend_method, s_pend_subch;
static int      s_pend_noninc;

/* DMA_GET is the GPU's fetch pointer: nothing at or past it has been read, and
 * XDK D3D relies on exactly that. Its fence wait reads GET and, when the fence
 * is far enough on, patches a "wake me" software method into the pushbuffer at
 * the fence and sleeps on an event. If GET lagged the executor -- it used to
 * move only when the walk reached PUT -- D3D patched commands the executor had
 * already passed and slept for good. So under RECOMP_PB_EXEC the walk publishes
 * its position before every command (s_pub is the last value it wrote); a GET
 * that is not what it last wrote means the title moved it, and the walk
 * follows. */
extern volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset);
#define NV2A_USER_DMA_GET 0x800044u
static uint32_t s_pub = 0xFFFFFFFFu;

/* The title moved GET itself: XDK D3D resets the ring by writing DMA_PUT and
 * DMA_GET together (CDevice::KickOff's restart path). Walking on from the old
 * position would read whatever lies between as commands. */
void nv2a_pb_resync(uint32_t get_phys)
{
    if (!pb_walk_enabled())
        return;
    pb_flow(s_get, 0xFFFFFFFFu, get_phys & PB_PHYS_MASK);
    s_get = get_phys & PB_PHYS_MASK;
    s_in_call = 0;
    s_pend_left = 0;
    s_pub = s_get;
}

/* Feed the parameters of the method in progress to the survey and the
 * executor, up to PUT. */
static void pb_consume(const uint8_t *mem, uint32_t put, uint32_t *words)
{
    while (s_pend_left && s_get < PB_RAM_BYTES && s_get != put) {
        uint32_t m = s_pend_noninc ? s_pend_method : s_pend_method + s_pend_i * 4;
        uint32_t param = *(const uint32_t *)(mem + (0x80000000u | s_get));

        note(s_pend_subch, m);
        /* Same walk, two consumers: the survey counts, the executor
         * acts. Keeping them on one decode means they can never
         * disagree about what the stream said. */
        if (s_exec_enabled)
            exec_word(s_pend_subch, m, param);
        s_get = (s_get + 4) & PB_PHYS_MASK;
        s_pend_i++;
        s_pend_left--;
        (*words)++;
    }
}

void nv2a_pb_scan(uint32_t put_phys)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t put = put_phys & PB_PHYS_MASK;
    volatile uint32_t *get_reg = NULL;
    uint32_t words = 0, jumps = 0, unknown = 0;

    if (!pb_walk_enabled())
        return;
    if (s_get == 0xFFFFFFFFu) {               /* never resynced: start at PUT */
        s_get = put, s_pend_left = 0;
        return;
    }
    if (s_exec_enabled)
        get_reg = xbox_Nv2aRegPtr(NV2A_USER_DMA_GET);

    pb_consume(mem, put, &words);             /* the method PUT stalled inside */

    while (s_get != put) {
        uint32_t at, target;
        uint32_t w;

        if (get_reg) {
            uint32_t g = *get_reg;

            if (g != s_pub) {                 /* the title moved GET mid-walk */
                pb_flow(s_get, 0xFFFFFFFFu, g & PB_PHYS_MASK);
                s_get = g & PB_PHYS_MASK;
                s_in_call = 0;
                s_pend_left = 0;
                s_pub = s_get;
                continue;
            }
            *get_reg = s_get;
            s_pub = s_get;
        }
        at = s_get;

        /* Keep answering kickoffs while executing; see xbox_Nv2aAckBusyBits. */
        if (s_exec_enabled && (++s_ack_tick & 0xFFu) == 0)
            xbox_Nv2aAckBusyBits();

        if (s_get >= PB_RAM_BYTES) {
            s_get = put, s_pend_left = 0;
            break;
        }
        w = *(const uint32_t *)(mem + (0x80000000u | s_get));
        s_hist[s_hist_n % PB_HIST].at = at;
        s_hist[s_hist_n % PB_HIST].w = w;
        s_hist_n++;

        if (++words > 0x400000u || unknown > 64) {
            s_get = put, s_pend_left = 0;                      /* lost sync, or runaway */
            break;
        }
        s_get = (s_get + 4) & PB_PHYS_MASK;

        if ((w & 0xE0000003u) == 0x20000000u) {         /* old-style jump */
            target = w & 0x1FFFFFFCu;
            if (pb_bad_target(w, at, target, put)) { s_get = put, s_pend_left = 0; break; }
            pb_flow(at, w, target);
            s_get = target;
            jumps++;
            continue;
        }
        if ((w & 3u) == 1u) {                            /* jump */
            target = w & 0xFFFFFFFCu;
            if (pb_bad_target(w, at, target, put)) { s_get = put, s_pend_left = 0; break; }
            pb_flow(at, w, target);
            s_get = target;
            jumps++;
            continue;
        }
        if ((w & 3u) == 2u) {                            /* call */
            target = w & 0xFFFFFFFCu;
            if (pb_bad_target(w, at, target, put)) { s_get = put, s_pend_left = 0; break; }
            if (s_in_call) {
                /* One level only: the hardware raises a CALL error and stops
                 * the pusher. Taking it would overwrite the return address
                 * and send the first RETURN to the wrong place. */
                s_in_call = 0;
                s_get = put, s_pend_left = 0;
                break;
            }
            s_ret = s_get;
            s_in_call = 1;
            s_tot_calls++;
            pb_flow(at, w, target);
            s_get = target;
            continue;
        }
        if ((w & 0xFFFF0003u) == 0x00020000u) {          /* return */
            if (s_in_call) {
                pb_flow(at, w, s_ret);
                s_get = s_ret;
                s_in_call = 0;
            }
            continue;
        }
        /* A method header has bits 31:29 = 000 (increasing) or 010 (non-
         * increasing); 001 is the old jump above. Bit 31 set is no command:
         * a CALL into a fill of FF000000 decoded it as count 1984 from
         * method 0, reached 0x1D70 and released sem 0x656D -> 0xFF000000
         * (2107 m2tb4, also 2011/7019/611/499), then a 65280-wide surface. */
        if ((w & 0xA0030003u) == 0u) {
            uint32_t count  = (w >> 18) & 0x7FFu;
            uint32_t subch  = (w >> 13) & 7u;
            uint32_t method =  w & 0x1FFCu;
            int noninc = (w & 0xE0000000u) == 0x40000000u;

            /* PUT bounds the parameters too. A count that runs past it must
             * not carry s_get beyond PUT (the outer loop would then replay a
             * lap of stale ring contents), nor be forgotten (the leftover
             * parameters would be read as headers): the method stays pending
             * and the next walk finishes it. */
            s_pend_left = count;
            s_pend_i = 0;
            s_pend_method = method;
            s_pend_subch = subch;
            s_pend_noninc = noninc;
            pb_consume(mem, put, &words);
            unknown = 0;
            continue;
        }
        unknown++;
    }

    if (get_reg) {                            /* what the poll thread writes too */
        *get_reg = s_get;
        s_pub = s_get;
    }
    s_tot_words += words;
    s_tot_unknown += unknown;
    s_tot_jumps += jumps;
    s_tot_segments++;
}

/* RECOMP_PB_WALK=dma selects the DMA-engine walk above. The default is the
 * segment scan below, which is what the executor did before the walk existed.
 *
 * The walk is the more faithful of the two: it follows JUMPs and ring wraps,
 * keeps its own GET, publishes it before every command, and answers kickoffs
 * mid-walk. That fidelity changes what XDK D3D does. Told exactly how far the
 * GPU has got, D3D's fence code takes its "GPU far behind" path: it patches a
 * software method (NO_OPERATION with a value) into the pushbuffer and sleeps
 * on an event that the GPU's interrupt for that method signals. A runtime that
 * does not deliver that interrupt leaves the title asleep for good -- a title
 * that ran under the segment scan froze on the first screen whose pushbuffer
 * made the walk long enough. So the walk is opt-in, for projects that deliver
 * the GPU's software-method interrupt. */
int nv2a_pb_dma_walk(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_PB_WALK");
        on = e && !strcmp(e, "dma");
    }
    return on;
}

/* The segment scan: walk commands from va to end_va. Returns the words
 * consumed.
 *
 * A CALL runs a subroutine -- a pushbuffer somewhere else in memory -- up to
 * its RETURN, then carries on after the CALL. RenderWare on the Xbox compiles
 * static geometry into pushbuffers and draws it with a CALL, so skipping CALLs
 * loses whole meshes. The NV2A has one level of subroutine, so a CALL inside a
 * call is not followed. A JUMP outside a call ends the segment: the ring's
 * wrap is handled by the caller, which scans the two pieces separately.
 * Addresses are physical, like PUT's, and reach guest memory through the
 * contiguous window. */
/* Whether the walk is inside a pushbuffer CALL, for the executor: a flip
 * hold is only armed at the top level (nv2a_pb_exec.c). */
int nv2a_pb_scan_in_call(void) { return s_in_call; }

/* A top-level method whose parameters ran past the segment's end (PUT): the
 * next segment starts inside it, and reading those parameters as headers
 * decoded data as commands -- a CALL into nowhere walked 4 MB and wrote a
 * garbage semaphore (Crimson Skies froze in sub_00204FA0's fence spin).
 * Same idea as s_pend_* in the DMA walk above. */
static uint32_t s_seg_pend_va, s_seg_pend_left, s_seg_pend_i, s_seg_pend_method,
                s_seg_pend_subch;
static int s_seg_pend_noninc;
static unsigned s_seg_carried, s_seg_runaway;
/* runaway diagnosis: the CALL the walk was in and the jumps followed inside it */
static uint32_t s_rc_call_site, s_rc_call_target, s_rc_jf[8], s_rc_jt[8];
static unsigned s_rc_nj;

/* NO_OPERATION slots the walk passed with parameter 0. XDK D3D's far-behind
 * wait (Crimson Skies sub_00204FA0 0x0020504A) reads GET, then patches
 * "NO_OPERATION 5" (wake me) into a fence block it believes the GPU has not
 * reached, and sleeps on the event the interrupt for it sets. It assumes the
 * GPU cannot cover the 0x2000-byte margin between that read and the patch;
 * the walk can, so it ran the block's NOP before the patch landed and D3D
 * slept for ever (fx16: block 0x80046F9C holds 00040100 00000005, event 0).
 * The walk notes the last 64 slots D3D can patch (top-level 0x0100/0x1D90,
 * count 1); see nv2a_pb_recheck_nops for what happens to them. */
#define NOP_SLOTS 1024   /* was 64: a mission kicks hundreds of times a frame (blind wakes, arena-20261207) */
static uint32_t s_nop_slot[NOP_SLOTS];
static unsigned s_nop_n, s_nop_late, s_nop_checks;
static void nop_slot_note(uint32_t param_va)
{
    unsigned i;
    for (i = 0; i < NOP_SLOTS; i++)
        if (s_nop_slot[i] == param_va)
            return;
    s_nop_slot[s_nop_n++ % NOP_SLOTS] = param_va;
}
void nv2a_pb_recheck_nops(unsigned long now)
{
    /* Called while the executor is idle (everything up to PUT has run), so
     * every fence D3D can be waiting on has passed: if a slot the walk ran
     * now holds the wake-up, deliver it. Whether the walk saw the patch or
     * not does not matter -- D3D may have cleared its event and slept again
     * on a block the walk had already run (fx24: 89 wake-ups, then a block
     * walked already patched). ponytail: one wake-up per 50 ms while idle;
     * an extra one only wakes a waiter whose fence has passed. */
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    static unsigned long last_ms, hit_ms;
    static unsigned s_nop_blind;
    static int every = -1;
    unsigned i;
    /* RECOMP_NOP_RECHECK_MS: ms between looks (default 50). D3D sleeps until the
       look finds its patched slot, so this bounds a late wake-up (a make-space
       wait, guest caller 0x002050FF; [GHITCH]). The blind wake stays >= 100 ms apart. */
    if (every < 0) { const char *e = getenv("RECOMP_NOP_RECHECK_MS"); every = e && atoi(e) > 0 ? atoi(e) : 50; }
    if (!s_exec_enabled || now - last_ms < (unsigned long)every)
        return;
    last_ms = now;                      /* one look per `every` ms */
    s_nop_checks++;
    for (i = 0; i < NOP_SLOTS; i++) {
        uint32_t va = s_nop_slot[i];
        if (!va)
            continue;
        if (*(const uint32_t *)(mem + va - 4) == 0x00040100u
                && *(const uint32_t *)(mem + va) == 5u) {
            last_ms = hit_ms = now;
            s_nop_slot[i] = 0;          /* delivered: the walk notes it again when it passes it again */
            if (++s_nop_late <= 8 || s_nop_late % 100 == 0)
                fprintf(stderr, "[FENCE] idle: NO_OPERATION 5 at 0x%08X delivered (%u)\n",
                        va - 4, s_nop_late);
            exec_word(0, 0x0100u, 5u);
            return;
        }
    }
    /* No remembered slot holds it, yet D3D can be asleep on one: the block
     * it patched fell out of the 64 noted (a mission kicks hundreds of
     * times a frame), and the mission froze for good with the main thread
     * in sub_00204FA0's KeWaitForSingleObject (fx67; 3018 sample). Idle
     * means every fence has passed, so wake it anyway after two empty
     * looks (~100 ms); a waiter whose fence has not passed sleeps again.
     * ponytail: blind wake at most every 100 ms while idle; a slot
     * history keyed by kick block would deliver it at once. */
    /* RECOMP_NOP_BLIND_MS (default 100): the gap. PS5 r39: a blind wake every ~17 s in flight, each a
       ~105 ms main-thread stall in sub_00204FA0's wait ([GHITCH] 002050FF ~105 ms). A spurious wake costs
       one interrupt; a waiter whose fence has not passed sleeps again. */
    static int blind = -1;
    if (blind < 0) { const char *e = getenv("RECOMP_NOP_BLIND_MS"); blind = e && atoi(e) > 0 ? atoi(e) : 100; }
    if (now - hit_ms >= (unsigned long)blind) {
        hit_ms = last_ms = now;
        if (++s_nop_blind <= 8 || s_nop_blind % 100 == 0)
            fprintf(stderr, "[FENCE] idle: blind NO_OPERATION 5 (%u)\n", s_nop_blind);
        exec_word(0, 0x0100u, 5u);
    }
}

/* RECOMP_FENCE_DIAG: the last semaphore releases the segment scan ran
 * (parameter address, value, semaphore before), and any that moved it back. */
static struct { uint32_t va, v, before; } s_rel[32];
static unsigned s_rel_n, s_rel_back;
static uint32_t s_cur_a, s_cur_b;   /* the top-level segment being walked */
static uint32_t s_sl_a[64], s_sl_b[64], s_sl_n;   /* the last 64 top-level segments */
static int s_in_call;
static void rel_note(uint32_t param_va, uint32_t v)
{
    extern uint32_t nv2a_pb_semaphore_target(void);
    uint32_t sva = nv2a_pb_semaphore_target(), before;
    if (!sva)
        return;
    before = *(const uint32_t *)((const uint8_t *)xbox_GetMemoryOffset() + sva);
    s_rel[s_rel_n % 32].va = param_va; s_rel[s_rel_n % 32].v = v; s_rel[s_rel_n % 32].before = before;
    s_rel_n++;
    if ((int32_t)(v - before) < 0 && ++s_rel_back <= 6) {
        const uint32_t *p = (const uint32_t *)((const uint8_t *)xbox_GetMemoryOffset() + (param_va & ~0x3Fu) - 0x40);
        fprintf(stderr, "[FENCE]   words from 0x%08X:", (param_va & ~0x3Fu) - 0x40);
        for (int j = 0; j < 32; j++) fprintf(stderr, " %08X", p[j]);
        fprintf(stderr, "\n");
        {   extern uint32_t g_rput_hist[128], g_rput_hist_ms[128], g_rput_hist_n;
            fprintf(stderr, "[FENCE]   raw PUT (newest first):");
            for (uint32_t k = 0; k < 48 && k < g_rput_hist_n; k++)
                fprintf(stderr, " %X@%u", g_rput_hist[(g_rput_hist_n - 1 - k) % 128],
                        g_rput_hist_ms[(g_rput_hist_n - 1 - k) % 128] % 100000u);
            fprintf(stderr, "\n[FENCE]   segments (newest first):");
            for (uint32_t k = 0; k < 40 && k < s_sl_n; k++)
                fprintf(stderr, " %X..%X", s_sl_a[(s_sl_n - 1 - k) % 64] & 0x0FFFFFFFu, s_sl_b[(s_sl_n - 1 - k) % 64] & 0x0FFFFFFFu);
            fprintf(stderr, "\n");
        }
        {
            {   /* D3D's device: ring pointers and the fence records around the release */
                const char *e = getenv("RECOMP_FENCE_DIAG");
                const uint8_t *m = (const uint8_t *)xbox_GetMemoryOffset();
                uint32_t devp = e ? (uint32_t)strtoul(e, NULL, 0) : 0;
                uint32_t dev = devp ? *(const uint32_t *)(m + devp) : 0;
                if (dev && before - v < 0x200u) {
                    fprintf(stderr, "\n[FENCE]   dev 0x%08X +00..+48:", dev);
                    for (int j = 0; j < 19; j++) fprintf(stderr, " %08X", *(const uint32_t *)(m + dev + j * 4));
                    for (uint32_t f = (v - 4) | 1u; f != ((before + 12) | 1u); f += 2) {
                        const uint32_t *r = (const uint32_t *)(m + dev + 0x60 + ((f >> 1) & 0x3F) * 8);
                        fprintf(stderr, "\n[FENCE]   record f 0x%X -> {0x%X, 0x%08X}", f, r[0], r[1]);
                        if (r[1] >= 0x80000000u && r[1] < 0x84000000u)
                            fprintf(stderr, " block+08 %08X %08X %08X %08X", *(const uint32_t *)(m + r[1] + 8),
                                    *(const uint32_t *)(m + r[1] + 12), *(const uint32_t *)(m + r[1] + 16), *(const uint32_t *)(m + r[1] + 20));
                    }
                }
            }
            fprintf(stderr, "\n");
        }
    }
    if ((int32_t)(v - before) < 0 && s_rel_back <= 20)
        fprintf(stderr, "[FENCE] release backwards: sem 0x%08X -> 0x%08X at 0x%08X (segment 0x%08X..0x%08X%s)\n",
                before, v, param_va, s_cur_a, s_cur_b, s_in_call ? ", in CALL" : "");
}

static uint32_t s_lh_at, s_lh_w;   /* RECOMP_FENCE_DIAG: last top-level header walked */
static unsigned s_call_abandoned;
static void call_abandon(const char *why, uint32_t w, uint32_t at)
{
    if (++s_call_abandoned <= 8 || s_call_abandoned % 1000 == 0)
        fprintf(stderr, "[PB] CALL 0x%08X (from 0x%08X) ended: %s, word %08X at 0x%08X (%u)\n",
                s_rc_call_target, s_rc_call_site, why, w, at, s_call_abandoned);
}

static uint32_t pb_walk_segment(uint32_t va, uint32_t end_va, int in_call,
                                uint32_t *jumps, uint32_t *unknown)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t words = 0;

    if (!in_call && s_seg_pend_left) {
        if (va == s_seg_pend_va) {
            s_seg_carried++;
            while (s_seg_pend_left && va < end_va) {
                uint32_t m = s_seg_pend_noninc ? s_seg_pend_method
                                               : s_seg_pend_method + s_seg_pend_i * 4;
                note(s_seg_pend_subch, m);
                if (s_exec_enabled && s_seg_pend_subch == 0 && m == 0x1D70u)
                    rel_note(va, *(const uint32_t *)(mem + va));
                if (s_exec_enabled)
                    exec_word(s_seg_pend_subch, m, *(const uint32_t *)(mem + va));
                va += 4; words++;
                s_seg_pend_i++; s_seg_pend_left--;
            }
            s_seg_pend_va = va;
            if (s_seg_pend_left)
                return words;
        } else {
            s_seg_pend_left = 0;              /* the title moved on elsewhere */
        }
    }

    while (va < end_va && words < 0x100000u) {
        uint32_t w = *(const uint32_t *)(mem + va);
        va += 4;
        words++;
        /* D3D's kickoff mid-walk: timed, or answered under
         * RECOMP_PB_EARLY_ACK (xbox_Nv2aKickPoll, mcore). */
        if (s_exec_enabled && (++s_ack_tick & 0x3Fu) == 0)
            xbox_Nv2aKickPoll();

        if ((w & 3u) == 1u || (w & 0xE0000003u) == 0x20000000u) {
            uint32_t target = (w & 3u) == 1u ? (w & 0xFFFFFFFCu)
                                             : (w & 0x1FFFFFFCu);
            (*jumps)++;
            if (!in_call) {   /* RECOMP_FENCE_DIAG: every top-level JUMP */
                static unsigned n;
                if (getenv("RECOMP_FENCE_DIAG") && (++n <= 400 || n % 1000 == 0))
                    fprintf(stderr, "[FENCE] jump #%u at 0x%08X word %08X (segment 0x%08X..0x%08X)\n",
                            n, va - 4, w, s_cur_a, s_cur_b);
            }
            if (!in_call || (target & 0x0FFFFFFFu) >= PB_RAM_BYTES)
                break;                        /* the ring: a jump ends it */
            if (s_rc_nj >= 64) {              /* a loop in data (tb2: 1209 x 0x80000D88->0x80000000) */
                call_abandon("64 jumps", w, va - 4);
                break;
            }
            s_rc_jf[s_rc_nj % 8] = va - 4; s_rc_jt[s_rc_nj % 8] = 0x80000000u | (target & 0x0FFFFFFFu); s_rc_nj++;
            va = 0x80000000u | (target & 0x0FFFFFFFu);
            end_va = va + 0x400000u;
            if (end_va > (0x80000000u | PB_RAM_BYTES))   /* never past guest RAM (fx54 crash) */
                end_va = 0x80000000u | PB_RAM_BYTES;
            continue;
        }
        if ((w & 0xFFFF0003u) == 0x00020000u) {  /* RETURN */
            if (in_call) {
                /* The longest CALL that ended properly, to size a CALL
                 * length cap (3022: a CALL ran ~930k words of data). */
                static uint32_t longest;
                if (words > longest) {
                    longest = words;
                    fprintf(stderr, "[PB] longest CALL so far: %u words (0x%08X)\n", words, s_rc_call_target);
                }
                break;
            }
            continue;
        }
        if ((w & 3u) == 2u) {                    /* CALL */
            /* A target past RAM is data read as a CALL (wc2 SIGSEGV'd here). */
            if (!in_call && ((w & 0xFFFFFFFCu) & 0x0FFFFFFFu) < PB_RAM_BYTES) {
                uint32_t sub = 0x80000000u | ((w & 0xFFFFFFFCu) & 0x0FFFFFFFu);
                s_tot_calls++;
                s_in_call = 1;
                s_rc_call_site = va - 4; s_rc_call_target = sub; s_rc_nj = 0;
                words += pb_walk_segment(sub, sub + 0x400000u > (0x80000000u | PB_RAM_BYTES)
                                              ? (0x80000000u | PB_RAM_BYTES) : sub + 0x400000u,
                                         1, jumps, unknown);
                s_in_call = 0;
            }
            continue;
        }
        /* A method header has bits 31:29 = 000 (increasing) or 010 (non-
         * increasing); 001 is the old jump above. Bit 31 set is no command:
         * a CALL into a fill of FF000000 decoded it as count 1984 from
         * method 0, reached 0x1D70 and released sem 0x656D -> 0xFF000000
         * (2107 m2tb4, also 2011/7019/611/499), then a 65280-wide surface. */
        if ((w & 0xA0030003u) == 0u) {
            uint32_t count  = (w >> 18) & 0x7FFu;
            uint32_t subch  = (w >> 13) & 7u;
            uint32_t method =  w & 0x1FFCu;
            int noninc = (w & 0xE0000000u) == 0x40000000u;
            if (!in_call) { s_lh_at = va - 4; s_lh_w = w; }

            /* DMA_GET follows the walk, as the DMA walk's does. Set only at
             * the segment's end, D3D's fence code (Crimson Skies
             * sub_00204FA0: kick, wait for the 0x0310 latch, then read GET)
             * saw the latch move but GET still at the segment's start,
             * judged the GPU far behind, patched a wake-up software method
             * into a block the walk had already passed, and slept for ever
             * (fx13 sample: KeWaitForSingleObject under 0x002050E8). */
            if (!in_call && s_exec_enabled) {
                static volatile uint32_t *get;
                if (!get)
                    get = xbox_Nv2aRegPtr(NV2A_USER_DMA_GET);
                if (get) {
                    extern void nv2a_pb_exec_set_get(volatile uint32_t *, uint32_t);
                    nv2a_pb_exec_set_get(get, (va - 4) & PB_PHYS_MASK);
                }
            }
            /* The slots D3D patches: its kick block ends with two
             * 0x1D90 = 0 pairs, which become 0x0110 0 / NO_OPERATION 5. */
            if (!in_call && subch == 0 && (method == 0x0100u || method == 0x1D90u)
                    && count == 1 && va < end_va)
                nop_slot_note(va);
            uint32_t i;
            for (i = 0; i < count && va < end_va; i++) {
                uint32_t m = noninc ? method : method + i * 4;
                note(subch, m);
                if (s_exec_enabled && subch == 0 && m == 0x1D70u)
                    rel_note(va, *(const uint32_t *)(mem + va));
                if (s_exec_enabled)
                    exec_word(subch, m, *(const uint32_t *)(mem + va));
                va += 4;
                words++;
            }
            if (i < count && !in_call) {      /* finish it in the next segment */
                s_seg_pend_va = va; s_seg_pend_left = count - i; s_seg_pend_i = i;
                s_seg_pend_method = method; s_seg_pend_subch = subch;
                s_seg_pend_noninc = noninc;
            }
            continue;
        }
        (*unknown)++;
        /* Not a command: the NV2A stops the pusher here (DMA error). In a
         * CALL it means the target is not a pushbuffer (fx54: CALL
         * 0x803B0038 walked 2.7 MB into the pad's OHCI ED at 0x80661090),
         * so end the call instead of running data as methods. */
        if (in_call) {
            call_abandon("invalid word", w, va - 4);
            break;
        }
    }
    return words;
}

/* RECOMP_FENCE_DIAG: the last segments scanned. */
static struct { uint32_t a, b, words, jumps, w[8], lh_at, lh_w; } s_seg[8];
static unsigned s_seg_n;
void nv2a_pb_seg_dump(void)
{
    unsigned k;
    fprintf(stderr, "[FENCE]   carried methods %u, runaway segments %u; nop slots noted %u, rechecks %u, late %u\n",
            s_seg_carried, s_seg_runaway, s_nop_n, s_nop_checks, s_nop_late);
    fprintf(stderr, "[FENCE]   releases %u, backwards %u; newest first:", s_rel_n, s_rel_back);
    for (k = 0; k < 32 && k < s_rel_n; k++) {
        unsigned i = (s_rel_n - 1 - k) % 32;
        fprintf(stderr, " %08X@%08X(was %08X)", s_rel[i].v, s_rel[i].va, s_rel[i].before);
    }
    fprintf(stderr, "\n");
    for (unsigned k = 0; k < 4 && k < s_nop_n; k++)
        fprintf(stderr, "[FENCE]   nop slot -%u at 0x%08X\n", k, s_nop_slot[(s_nop_n - 1 - k) % 64]);
    for (k = 0; k < 8 && k < s_seg_n; k++) {
        unsigned i = (s_seg_n - 1 - k) % 8;
        const uint32_t *now = (const uint32_t *)((const uint8_t *)xbox_GetMemoryOffset() + s_seg[i].a);
        fprintf(stderr, "[FENCE]   seg -%u 0x%08X..0x%08X words %u jumps %u\n", k,
                s_seg[i].a, s_seg[i].b, s_seg[i].words, s_seg[i].jumps);
        if (s_seg[i].lh_at)
            fprintf(stderr, "[FENCE]     last header at 0x%08X read %08X now %08X%s\n", s_seg[i].lh_at, s_seg[i].lh_w,
                    *(const uint32_t *)((const uint8_t *)xbox_GetMemoryOffset() + s_seg[i].lh_at),
                    s_seg[i].lh_w == *(const uint32_t *)((const uint8_t *)xbox_GetMemoryOffset() + s_seg[i].lh_at) ? "" : "  CHANGED");
        if (k < 3)
            for (unsigned j = 0; j < 8 && s_seg[i].a + j * 4 < s_seg[i].b; j++)
                fprintf(stderr, "[FENCE]     +%02X read %08X now %08X%s\n", j * 4, s_seg[i].w[j],
                        now[j], s_seg[i].w[j] == now[j] ? "" : "  CHANGED");
    }
}

static void pb_scan_segment_body(uint32_t start_va, uint32_t end_va);
/* Wall time the ack thread spends walking (perf report, nv2a_pb_exec.c). */
uint64_t g_nv2a_walk_ns;
/* The thread that walks (cs_qol.c CS_PROF_THREAD=walk samples it). */
pthread_t g_nv2a_walk_thread;
volatile int g_nv2a_walk_thread_ok;
void nv2a_pb_scan_segment(uint32_t start_va, uint32_t end_va)
{
    static int depth;
    uint64_t t0 = depth++ ? 0 : xbox_HostNowNs();
    if (t0) { g_nv2a_walk_thread = pthread_self(); g_nv2a_walk_thread_ok = 1; }   /* the latest walker */
    pb_scan_segment_body(start_va, end_va);
    if (!--depth) g_nv2a_walk_ns += xbox_HostNowNs() - t0;
}

static void pb_scan_segment_body(uint32_t start_va, uint32_t end_va)
{
    uint32_t words, jumps = 0, unknown = 0;

    if (!pb_walk_enabled() || end_va <= start_va)
        return;
    if (end_va - start_va > 0x400000u)        /* a sane single-frame bound */
        end_va = start_va + 0x400000u;
    /* Never past the contiguous window: every caller builds its bounds
     * as 0x80000000 | (x & 0x0FFFFFFF), which reaches 0x8FFFFFFF, and the
     * walk read guest 0x84000000 (SIGSEGV fault 0x7084000000: menus 1016,
     * online 6003, fx54). The snapshot below reads 8 words at start_va. */
    if (start_va < 0x80000000u || start_va + 32u > (0x80000000u | PB_RAM_BYTES))
        return;
    if (end_va > (0x80000000u | PB_RAM_BYTES))
        end_va = 0x80000000u | PB_RAM_BYTES;

    if (s_exec_enabled) {
        extern void nv2a_pb_exec_walk_begin(void);
        nv2a_pb_exec_walk_begin();      /* the flip hold's vblank */
    }
    {   /* what the walk is about to read (diagnostic snapshot) */
        const uint32_t *p = (const uint32_t *)((const uint8_t *)xbox_GetMemoryOffset() + start_va);
        for (unsigned j = 0; j < 8; j++) s_seg[s_seg_n % 8].w[j] = p[j];
    }
    s_lh_at = 0; s_cur_a = start_va; s_cur_b = end_va;
    s_sl_a[s_sl_n % 64] = start_va; s_sl_b[s_sl_n % 64] = end_va; s_sl_n++;
    words = pb_walk_segment(start_va, end_va, 0, &jumps, &unknown);
    s_seg[s_seg_n % 8].lh_at = s_lh_at; s_seg[s_seg_n % 8].lh_w = s_lh_w;
    s_seg[s_seg_n % 8].a = start_va; s_seg[s_seg_n % 8].b = end_va;
    s_seg[s_seg_n % 8].words = words; s_seg[s_seg_n % 8].jumps = jumps;
    s_seg_n++;
    if (words >= 0x100000u && ++s_seg_runaway <= 8)
{
        fprintf(stderr, "[FENCE] runaway segment 0x%08X..0x%08X: %u words (carried %u)\n",
                start_va, end_va, words, s_seg_carried);
        fprintf(stderr, "[FENCE]   last CALL at 0x%08X -> 0x%08X, %u jumps inside:", s_rc_call_site, s_rc_call_target, s_rc_nj);
        for (unsigned k = 0; k < 8 && k < s_rc_nj; k++)
            fprintf(stderr, " 0x%08X->0x%08X", s_rc_jf[(s_rc_nj - 1 - k) % 8], s_rc_jt[(s_rc_nj - 1 - k) % 8]);
        fprintf(stderr, "\n");
        {   /* what the segment's first words were when walked, and now; the segments before it */
            const uint32_t *now = (const uint32_t *)((const uint8_t *)xbox_GetMemoryOffset() + start_va);
            unsigned i = (s_seg_n - 1) % 8;
            fprintf(stderr, "[FENCE]   start read:");
            for (unsigned j = 0; j < 8; j++) fprintf(stderr, " %08X", s_seg[i].w[j]);
            fprintf(stderr, "  now:");
            for (unsigned j = 0; j < 8; j++) fprintf(stderr, " %08X", now[j]);
            fprintf(stderr, "\n[FENCE]   segments (newest first):");
            for (uint32_t k = 0; k < 12 && k < s_sl_n; k++)
                fprintf(stderr, " %X..%X", s_sl_a[(s_sl_n - 1 - k) % 64] & 0x0FFFFFFFu, s_sl_b[(s_sl_n - 1 - k) % 64] & 0x0FFFFFFFu);
            {   extern uint32_t g_rput_hist[128], g_rput_hist_ms[128], g_rput_hist_n;
                fprintf(stderr, "\n[FENCE]   raw PUT (newest first):");
                for (uint32_t k = 0; k < 24 && k < g_rput_hist_n; k++)
                    fprintf(stderr, " %X@%u", g_rput_hist[(g_rput_hist_n - 1 - k) % 128],
                            g_rput_hist_ms[(g_rput_hist_n - 1 - k) % 128] % 100000u);
            }
            fprintf(stderr, "\n");
        }
    }

    s_tot_words += words;
    s_tot_unknown += unknown;
    s_tot_jumps += jumps;
    s_tot_segments++;
}
