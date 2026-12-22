/**
 * Crimson Skies: High Road to Revenge - recompiled host entry point
 *
 * Disc:  Crimson Skies - High Road to Revenge (USA) (En,Fr,De,Zh,Ko)
 * Title: Crimson Skies: High Road to Revenge
 * Title ID: 0x4D530021
 * XBE:   3,219,456 bytes, base 0x00010000
 * Entry: 0x001C7CA9  -> generated symbol xbe_entry_point
 * Code:  0x00011000 (.text, 1978 KB), 32 sections, 147 kernel imports
 *
 * Boot order (see xboxrecomp docs/pipeline/05-runtime.md):
 *   1. load default.xbe
 *   2. xbox_MemoryLayoutInit   (maps Xbox RAM/sections at their original VAs)
 *   3. xbox_kernel_init
 *   4. xbox_path_init          (guest path -> host path)
 *   5. xbox_kernel_bridge_init (build the kernel thunk table in guest memory)
 *   6. g_esp = XBOX_STACK_TOP
 *   7. recomp_dispatch_init
 *   8. xbe_entry_point()
 *
 * Environment:
 *   CRIMSONSKIES_DIR   directory holding default.xbe (default "game")
 *   CRIMSONSKIES_SAVE  save directory (default NULL -> toolkit default)
 *
 * This file is the bring-up harness: when the guest faults, the report below
 * names the guest function and the call chain, which is how the kernel/HLE
 * gaps get found one at a time.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stddef.h>

#ifdef _WIN32
#  include <windows.h>
#  include <dbghelp.h>
   /* The diagnostic threads below only start on POSIX (see run()); these two
    * keep their bodies compiling under MinGW and MSVC alike. */
#  define usleep(us)     Sleep((DWORD)((us) / 1000))
#  define pthread_self() ((void *)(uintptr_t)GetCurrentThreadId())
#else
#  define _XOPEN_SOURCE 700
#  include <signal.h>
#  include <sys/mman.h>
#  include <errno.h>
#  include <execinfo.h>
#  include <ucontext.h>
#  include <unistd.h>
#  include <pthread.h>
   /* ucontext.h is deliberately not included: the toolkit's POSIX trap entry
    * takes a void*, so this file never needs the host's ucontext_t. */
#endif

#include <xbox/xboxrecomp.h>
#include <keyboard.h>   /* xbox_InputKeySet, XBOX_VK_* */
#ifdef CS_RENDERER_VK
#  include "cs_vk.h"    /* renderer-vk/integration: RECOMP_RENDERER=vk */
#endif

/* ── Guest register file (defined by the runtime) ─────────────────────────
 *
 * Declared, not defined: these live in xbox_memory_layout.c and are
 * thread-local, because one guest routine can lift to several C functions.
 * A plain extern here would resolve to the image's TLS template instead of
 * this thread's copy, so the same storage class must be spelled out.
 */
#if defined(_MSC_VER)
#  define RC_TLS __declspec(thread)
#elif defined(__APPLE__)
#  define RC_TLS __thread
#else
#  define RC_TLS __thread
#endif

#ifndef RECOMP_REGFILE /* PS5: platform/recomp_regfile.h */
extern RC_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RC_TLS uint32_t g_ebx, g_esi, g_edi;
extern RC_TLS uint32_t g_seh_ebp;
#endif
extern ptrdiff_t g_xbox_mem_offset;
#ifndef RECOMP_REGFILE /* PS5: platform/recomp_regfile.h */
extern RC_TLS uint32_t g_fs_base;
#endif

/* Written by the RECOMP_ICALL macro; dump the ring on a fault. */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

/* Generated entry point for VA 0x001C7CA9. */
extern void xbe_entry_point(void);
extern int xbox_HostWindowMain(int (*guest_main)(void));
static int run_guest(void);

/* The GPU semaphore handshake (see xboxrecomp docs/technical/
 * d3d8ltcg-device-context.md). The statically linked D3D8 keeps its ring
 * read pointer in a semaphore word; the title's make-space loop spins until
 * that word advances, and only the pushbuffer executor can advance it. The
 * executor does so on every BACK_END_WRITE_SEMAPHORE_RELEASE (0x1D70), but it
 * has to be told which guest VA that word lives at: for XDK D3D it is
 * *(uint32_t *)(device + 0x30). The device pointer itself is the title's
 * global at 0x00210BE8 (observed in the lifted make-space code, which reads
 * [0x210BE8], then [dev+0x2C] and [dev+0x30]).
 *
 * The device does not exist until the guest creates it, so this waits for it
 * on its own thread rather than guessing an address. */
extern void nv2a_pb_set_semaphore_target(uint32_t guest_va);
extern int  xbox_DebugSetEventByToken(uint32_t token);
extern int  xbox_DebugWakeAllEvents(void);

/* The emulated MCPX APU.
 *
 * DirectSound hands the audio DSP a command block in guest RAM and waits for
 * the DSP to clear it. With no DSP there is nothing to clear it, so audio init
 * stalls -- the toolkit documents exactly this ("a stall in audio init"). Two
 * halves are needed and useless apart: the APU model (this) and its registers
 * unmapped to be trapped (RECOMP_AC97_READY), which xbox_MemoryLayoutInit
 * already does when that variable is set. */
typedef struct MCPXAPUState MCPXAPUState;
extern MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);
extern MCPXAPUState *g_apu_state;
#define CS_D3D_DEVICE_PTR_VA 0x00210BE8u

static volatile int g_sem_done;

/* Detach the TIB's page from the VRAM window.
 *
 * xboxrecomp backs the NV2A's 64 MB VRAM aperture at guest 0x80000000 with the
 * guest's own RAM: the same physical bytes are reachable at both 0x00004000
 * and 0x80004000. That is a unified-memory shortcut, and it is invisible until
 * a title allocates VRAM from offset 0 and writes there -- which this one does
 * (its D3D8 device writes a surface at 0x8000400C on the first frames).
 *
 * The write lands on the fake TIB at 0x4000, zeroes fs:[4], and the CRT's next
 * set_errno computes 0xFFFFFFEC and faults -- thousands of calls later, in code
 * that has nothing to do with graphics.
 *
 * The fix is to give the window's copy of that page its own zero backing, so a
 * VRAM write there no longer reaches the TIB. Guest code reading the aperture
 * still sees what it wrote, because it reads the same private page.
 */
static int detach_tib_from_vram_window(void)
{
#ifdef _WIN32
    /* ponytail: no per-page MAP_FIXED over a section view on Windows; the TIB
     * already sits at RECOMP_TIB_MAIN_VA (0x03F00000), past the 0x8000400C
     * surface write this guards. Port with VirtualFree/MapViewOfFileEx if a
     * Windows run ever shows [TIB] fs:[4] -> 0. */
    return 0;
#else
    long ps = sysconf(_SC_PAGESIZE);
    uintptr_t off;
    const uint32_t RAM = 0x04000000u;   /* 64 MB: the ramp the mirrors stride by */
    int m, done = 0;

    if (!g_xbox_mem_offset || ps <= 0)
        return 0;
    off = (uint32_t)g_fs_base & ~(uint32_t)(ps - 1);

    /* Every alias of that physical page. The title's own D3D8 code writes
     * VRAM through the 0x80000000 window (a surface fill at 0x8000400C), and
     * the runtime backs that window with guest RAM, so the write reaches the
     * fake TIB at 0x4000 and zeroes fs:[4]. Detaching one alias is not enough:
     * the same bytes are also reachable through the 28 wrap mirrors
     * ((m+1) * RAM), the tiled aperture at 0xF0000000, and the contiguous
     * window at 0x80000000. Give every one of them its own zero page. */
    {
        uint32_t vas[32];
        int n = 0, i;
        for (m = 1; m <= 28; m++)
            vas[n++] = (uint32_t)((uint64_t)m * RAM) + (uint32_t)off;
        vas[n++] = 0x80000000u + (uint32_t)off;
        vas[n++] = 0xF0000000u + (uint32_t)off;

        for (i = 0; i < n; i++) {
            uintptr_t host = ((uintptr_t)g_xbox_mem_offset + vas[i])
                             & ~((uintptr_t)ps - 1);
            void *p = mmap((void *)host, (size_t)ps, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if (p != MAP_FAILED)
                done++;
        }
    }
    fprintf(stderr, "[VRAM] TIB page (guest 0x%08X) detached from %d aliases\n",
            (uint32_t)off, done);
    fflush(stderr);
    return done > 0;
#endif
}

/* Page guard for the thread's TIB.
 *
 * The title faults on [fs:[4] - 20] with fs:[4] == 0, and both TLS layouts the
 * runtime can build fault the same way, so the word is being zeroed after it
 * is set. Rather than infer who does it, make the page read-only once start-up
 * is over and let the fault name the writer: the host backtrace says whether
 * it was guest code (a recomp_*.c frame) or the pushbuffer executor
 * (nv2a_pb_exec.c). The guard is one-shot -- the permission is restored and
 * the store retried -- so the run continues afterwards. */
#define GUARD_MAX 32
static uintptr_t g_guard_page[GUARD_MAX];
static uint32_t  g_guard_va[GUARD_MAX];
static int       g_guard_n;
static int       g_guard_size;
static volatile int g_guard_on;
static int       g_guard_fallbacks;
static uintptr_t g_main_thread_token;
static int       g_spawn_mode;

static void guard_tib_page(void);
static void guard_unprotect(void);
static void guard_protect(void);
static int  guard_page_index(uintptr_t fault);
#if defined(__APPLE__) && defined(__arm64__)
static int  emulate_store(ucontext_t *uc, uintptr_t fault);
#endif

static uint32_t guest_read32(uint32_t va)
{
    return *(volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + va);
}

/* recomp_types.h declares this; main.c does not include that header (it
 * redefines eax/esp as macros), so it is declared here instead. */
int recomp_dispatch_init(void);

/* ── XBE constants ─────────────────────────────────────────────────────── */

#define CS_ENTRY_POINT   0x001C7CA9u
#define CS_CODE_LO       0x00011000u
#define CS_CODE_HI       0x00349C60u   /* end of image (base + image size) */
#define CS_XBE_NAME      "default.xbe"
#define CS_DEFAULT_DIR   "game"

static char g_game_dir[1024];

/* ── Fault reporting ───────────────────────────────────────────────────── */

static void dump_guest_context(void)
{
    int i, shown = 0;

    /* The CRT reaches its TLS through fs:[4], and the runtime keeps that in
     * g_fs_base, which is thread-local: a thread that runs guest code without
     * one set faults on an address near 0xFFFFFFEC (index -5 * 4) instead of
     * anywhere meaningful. Naming it here separates "wrong pointer" from
     * "no thread context". */
    {
        uint32_t tib4 = 0, tib8 = 0;
        if (g_xbox_mem_offset) {
            tib4 = *(volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + 0x4004);
            tib8 = *(volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + 0x4008);
        }
        fprintf(stderr, "  g_fs_base=0x%08X  TIB+4=0x%08X  TIB+8=0x%08X\n",
                g_fs_base, tib4, tib8);
        fprintf(stderr, "  host thread=(main? %s)  pthread_self=%p  main=%p\n",
                (uintptr_t)pthread_self() == g_main_thread_token ? "yes" : "NO",
                (void *)pthread_self(), (void *)g_main_thread_token);
        /* The CRT reaches its per-thread data as [fs:[4] + index*4], index
         * being the negative image TLS index, so the dword it trusts is the
         * one at fs:[4] - 20 for this title. Show the block. */
        if (g_xbox_mem_offset) {
            /* Is it one word that changed, or the whole page? A wiped page
             * means the mapping was replaced; a single zeroed word means a
             * store we never trapped. */
            const uint32_t *t = (const uint32_t *)
                ((uintptr_t)g_xbox_mem_offset + 0x4000);
            fprintf(stderr, "  TIB words 4000..401C: %08X %08X %08X %08X "
                            "%08X %08X %08X %08X\n",
                    t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7]);
            /* Same physical offset through other aliases. All zero means the
             * bytes were written; primary zero but a mirror holding the TIB
             * means the primary mapping was replaced. */
            {
                const uint32_t *m1 = (const uint32_t *)
                    ((uintptr_t)g_xbox_mem_offset + 0x04004000u);
                const uint32_t *w  = (const uint32_t *)
                    ((uintptr_t)g_xbox_mem_offset + 0x80004000u);
                fprintf(stderr, "  alias +0x4000: mirror1=%08X window=%08X "
                                "(primary above)\n", m1[0], w[0]);
            }
        }
        if (g_xbox_mem_offset && tib4) {
            const uint32_t *b = (const uint32_t *)
                ((uintptr_t)g_xbox_mem_offset + (tib4 - 32));
            fprintf(stderr, "  TLS block [0x%08X-32..]: "
                    "%08X %08X %08X %08X %08X %08X %08X %08X\n", tib4,
                    b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
        }
    }

    fprintf(stderr, "  Xbox regs: eax=%08X ecx=%08X edx=%08X ebx=%08X\n",
            g_eax, g_ecx, g_edx, g_ebx);
    fprintf(stderr, "             esi=%08X edi=%08X esp=%08X ebp=%08X\n",
            g_esi, g_edi, g_esp, g_seh_ebp);

    /* Guest call chain. The lifted code pushes real guest return addresses,
     * so the chain is still on the guest stack even when the host frame is
     * unusable. These are FPO frames: there is nothing to walk. */
    if (g_xbox_mem_offset && g_esp) {
        const uint32_t *sp =
            (const uint32_t *)((uintptr_t)g_xbox_mem_offset + g_esp);
        fprintf(stderr, "  guest stack (return addresses, innermost first):\n");
        for (i = 0; i < 256 && shown < 24; i++) {
            uint32_t v = sp[i];
            if (v > CS_CODE_LO && v < CS_CODE_HI) {
                fprintf(stderr, "    [esp+%-4d] %08X\n", i * 4, v);
                shown++;
            }
        }
        if (!shown) {
            fprintf(stderr, "    (no return addresses in range)\n");
            for (i = 0; i < 20; i++)
                fprintf(stderr, "    raw[esp+%-4d] %08X\n", i * 4, sp[i]);
        }
    }

    fprintf(stderr, "  recent ICALL targets (call #%llu):",
            (unsigned long long)g_icall_count);
    for (i = 0; i < 16; i++)
        fprintf(stderr, " %08X", g_icall_trace[(g_icall_trace_idx + i) & 15]);
    fprintf(stderr, "\n");
    fflush(stderr);
}

/* Watch the main thread's TIB. fs:[4] is the CRT's TLS array pointer and the
 * runtime fills it during layout init; if it goes back to zero the guest CRT
 * faults on an address near 0xFFFFFFEC, so the transition is the interesting
 * event, not the fault. */
/* Press Start/A a few times, a while after the title is up.
 *
 * If the title is idle at a menu rather than wedged, this is what tells them
 * apart: the guest state either moves or it does not. Space is the pad's A and
 * Return is START in the keyboard map (src/input/mkb_input.c), and
 * xbox_InputKeySet feeds the same path a real keyboard would. */
/* Wake the streaming threads' events from the host.
 *
 * Diagnostic only. The title's DirectSound stream threads wait, WAIT_ALL, on a
 * pair of events that only a buffer-position notification would set, and the
 * emulated APU never delivers one (its voices sit at segment-list position 1).
 * Setting the events here answers "is that wait the only thing in the way?" --
 * if the title moves, the rest of the port can be exercised while the APU
 * question is open. It is not a fix: it fabricates the notify. */
static void *stream_waker(void *arg)
{
    int i, k;
    (void)arg;
    usleep(1500 * 1000);
    (void)k;
    {
        int last = -1;
        for (i = 0; i < 4000; i++) {
            int ok = xbox_DebugWakeAllEvents();
            if (ok != last) {
                fprintf(stderr, "[WAKE] woke %d guest events (iter %d)\n", ok, i);
                fflush(stderr);
                last = ok;
            }
            usleep(5 * 1000);
        }
    }
    return NULL;
}

static void *input_poke(void *arg)
{
    static const int keys[] = { XBOX_VK_RETURN, XBOX_VK_SPACE };
    int i, k;
    (void)arg;
    {
        const char *n = getenv("CRIMSONSKIES_INPUT_POKE_COUNT");
        usleep(4 * 1000 * 1000);
        if (n && *n) { /* count comes from the caller below */ }
    }
    for (i = 0; i < (getenv("CRIMSONSKIES_INPUT_POKE_COUNT")
                     ? atoi(getenv("CRIMSONSKIES_INPUT_POKE_COUNT")) : 10); i++) {
        for (k = 0; k < 2; k++)
            xbox_InputKeySet(keys[k], 1);
        usleep(150 * 1000);
        for (k = 0; k < 2; k++)
            xbox_InputKeySet(keys[k], 0);
        fprintf(stderr, "[INPUT] pulse %d (start+A)\n", i + 1);
        fflush(stderr);
        usleep(700 * 1000);
    }
    return NULL;
}

/* One-shot dump of the APU's scatter-gather table and the scratch page it maps.
 *
 * The voice trace says the stream voices loop a silent list; the question is
 * whether the list the title built is readable at all. Dump what is actually in
 * guest memory where the APU looks, so the answer is a hexdump rather than an
 * inference. */
/* Dump the DirectSound object's notification-list neighbourhood.
 *
 * The ISR is connected with the device object as its context, so the object's
 * address is in the log. sub_0023C1C8 walks a list at [object + 0xb8] and calls
 * the notifier for each node; dumping that region says whether the list is
 * empty (the title never registered a position notify) or populated (the walk
 * never happens). */
/* Force the stream objects to look "done".
 *
 * The wait loop exits when the state word at [object + 0x44] is <= 0. The
 * objects are found without knowing where the allocator put them: each holds
 * its two event tokens at +0x3c and +0x40, so a scan of the guest heap for two
 * consecutive dwords in the handle-token range locates them. Writing 0 to the
 * state word then answers a question that no amount of modelling does: if these
 * threads are the only thing holding the title, it moves.
 *
 * Bring-up only, and no claim about correctness: it fakes the "stream finished"
 * condition. */
static void *list_dump(void *arg)
{
    const char *spec = getenv("CRIMSONSKIES_DUMP_LIST");
    FILE *f;
    uint32_t va;
    (void)arg;
    usleep(6000 * 1000);
    if (!spec || !*spec || !g_xbox_mem_offset)
        return NULL;
    va = (uint32_t)strtoul(spec, NULL, 0);
    f = fopen("build/diag/ds_list.bin", "wb");
    if (!f) return NULL;
    fwrite((const void *)((uintptr_t)g_xbox_mem_offset + va), 1, 1024, f);
    fclose(f);
    fprintf(stderr, "[DUMP] DSound object 0x%08X (+0xb8 = 0x%08X) written\n",
            va, va + 0xb8);
    fflush(stderr);
    return NULL;
}

static void *sge_dump(void *arg)
{
    const char *path = getenv("CRIMSONSKIES_DUMP_SGE");
    FILE *f;
    int i;
    (void)arg;
    usleep(6000 * 1000);
    if (!path || !*path || !g_xbox_mem_offset)
        return NULL;
    f = fopen(path, "wb");
    if (!f) return NULL;
    for (i = 0; i < 2; i++) {
        uint32_t va = i == 0 ? 0x007E0000u : 0x007D4000u;
        fwrite((const void *)((uintptr_t)g_xbox_mem_offset + va), 1, 4096, f);
    }
    fclose(f);
    fprintf(stderr, "[DUMP] SGE table + scratch page written to %s\n", path);
    fflush(stderr);
    return NULL;
}

/* xemu's model: the DSP's scratch is scattered through the GPSADDR table, one
 * entry per 4 KB of the APU aperture, so aperture offset 0x20010 is SGE[32]
 * plus 0x10 -- not SGE[0] plus 0x10, which is what the toolkit's doorbell
 * acknowledgement assumes and what I poked in rounds 26-27 (that page holds a
 * code pointer, which is why writing it corrupted the FIFO header).
 *
 * This prints the entries either side of that conclusion every second, so the
 * question "where is the word the title spins on" is answered by a measurement
 * rather than an assumption. */
static void *watch_fifo(void *arg)
{
    const uint32_t SGE = 0x007E0000u;   /* GPSADDR, from the toolkit's own log */
    (void)arg;
    if (!g_xbox_mem_offset) return NULL;
    for (int t = 0; t < 20; t++) {
        usleep(1000 * 1000);
        uint32_t *tab = (uint32_t *)((uintptr_t)g_xbox_mem_offset + SGE);
        uint32_t p0 = tab[0], p1 = tab[1];
        uint32_t p32 = tab[32 * 2], p33 = tab[32 * 2 + 1];
        fprintf(stderr, "[FIFO] sge[0]=0x%08X (word+0x10=0x%08X)  sge[32]=0x%08X "
                        "(word+0x10=0x%08X)  sge[33]=0x%08X\n",
                p0, p0 ? *(uint32_t *)((uintptr_t)g_xbox_mem_offset + p0 + 0x10) : 0,
                p32, p32 ? *(uint32_t *)((uintptr_t)g_xbox_mem_offset + p32 + 0x10) : 0,
                p33);
        fflush(stderr);
    }
    return NULL;
}

/* The title's fatal-error handler, made ignorable so a non-essential failure
 * (a missing control class, a missing movie) does not stop the boot. The
 * generated code calls this; see the note in recomp_0001.c's sub_00040390. */
/* Count control-class registrations, and name each one (see the patch in
 * recomp_0005.c). The name is a pointer into the image's read-only data that
 * the control object carries; probing for it is cheaper and safer than calling
 * the object's name method from a host thread. */
static unsigned g_reg_total;
unsigned cs_reg_total(void) { return g_reg_total; }

unsigned cs_reg_total(void);

void cs_note_registration(unsigned control)
{
    static int on = -1;
    static unsigned n;
#ifndef RECOMP_REGFILE
    extern RECOMP_TLS uint32_t g_esp;
#endif
    if (on < 0) {
        const char *e = getenv("CRIMSONSKIES_REG_LOG");
        on = (e && *e && *e != '0') ? 1 : 0;
    }
    if (!on || !g_xbox_mem_offset)
        return;
    n++;
    g_reg_total = n;
    if (getenv("CRIMSONSKIES_REG_CALLER")) {
        uint32_t ret = 0, arg = 0;
        if (g_xbox_mem_offset) {
            ret = *(volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + g_esp);
            arg = *(volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + g_esp + 4);
        }
        fprintf(stderr, "[REGC] #%u from=0x%08X arg=0x%08X\n", n, ret, arg);
        if (n == 1) {
            fprintf(stderr, "        stack:");
            for (int k = 0; k < 14; k++)
                fprintf(stderr, " %08X", *(volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + g_esp + (uint32_t)(k * 4)));
            fprintf(stderr, "\n");
        }
        if ((n % 32) == 0) fflush(stderr);
    }
    {
        const char *name = NULL;
        for (int off = 0; off < 0x40 && !name; off += 4) {
            uint32_t v = *(volatile uint32_t *)((uintptr_t)g_xbox_mem_offset
                                               + control + (uint32_t)off);
            if (v >= 0x00280000u && v < 0x002D0000u) {
                const char *c = (const char *)((uintptr_t)g_xbox_mem_offset + v);
                if (c[0] && c[0] >= 0x20 && c[0] < 0x7F)
                    name = c;
            }
        }
        fprintf(stderr, "[REG] #%u 0x%08X  %s\n", n, control,
                name ? name : "?");
    }
    if ((n % 64) == 0 || n <= 3)
        fflush(stderr);
}

/* Report when "MoviePlayer" is present in the control registry: the lookup
 * only compares 14 names before it fails, so this tells us whether the class
 * ever registers at all (see the patch in recomp_0005.c's sub_0012FA90). */
void cs_note_name_cmp(unsigned search, unsigned candidate)
{
    static int on = -1;
    static int n;
    if (on < 0) {
        const char *e = getenv("CRIMSONSKIES_NAME_LOG");
        on = (e && *e && *e != '0') ? 1 : 0;
    }
    if (!on || !g_xbox_mem_offset)
        return;
    if (search < 0x00280000u || search >= 0x002D0000u)
        return;
    if (candidate < 0x00280000u || candidate >= 0x002D0000u)
        return;
    {
        const char *s = (const char *)((uintptr_t)g_xbox_mem_offset + search);
        const char *c = (const char *)((uintptr_t)g_xbox_mem_offset + candidate);
        if (strncmp(c, "MoviePlayer", 12) != 0)
            return;                    /* only report when it IS registered */
        if (n++ < 40) {
            fprintf(stderr, "[CMP] search '%.24s' (len %zu) vs candidate '%.24s' (len %zu)\n",
                    s, strlen(s), c, strlen(c));
            fflush(stderr);
        }
    }
}

/* Which class object is found, and which Create() it calls (see the patch at
 * the match path in recomp_0005.c). Only reports after a name we care about
 * has been seen, so it is quiet for everything else. */
void cs_note_create(unsigned control, unsigned create_fn)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("CRIMSONSKIES_CREATE_LOG");
        on = (e && *e && *e != '0') ? 1 : 0;
    }
    if (!on)
        return;
    {
        /* name = the class object's own vtable+8 result is not available here;
         * print the object's first field (its vtable) too, which identifies it */
        unsigned vt = g_xbox_mem_offset
            ? *(volatile unsigned *)((uintptr_t)g_xbox_mem_offset + control) : 0;
        fprintf(stderr, "[CREATE] class=0x%08X vtable=0x%08X create=0x%08X\n",
                control, vt, create_fn);
        fflush(stderr);
    }
}

/* Count what the control lookup actually scans, for the name that fails.
 * (The first version capped its own log at 12 lines, which looked like the
 * loop exiting early. It does not.) */
void cs_note_cmp_result2(unsigned search, unsigned candidate, int result)
{
    static int on = -1;
    static unsigned n;
    static int reported;
    if (on < 0) {
        const char *e = getenv("CRIMSONSKIES_NAME_LOG");
        on = (e && *e && *e != '0') ? 1 : 0;
    }
    if (!on || !g_xbox_mem_offset)
        return;
    if (search < 0x00280000u || search >= 0x002D0000u)
        return;
    {
        const char *s = (const char *)((uintptr_t)g_xbox_mem_offset + search);
        if (strncmp(s, "MoviePlayer", 12) != 0)
            return;
        n++;
        if (candidate >= 0x00280000u && candidate < 0x002D0000u) {
            const char *c = (const char *)((uintptr_t)g_xbox_mem_offset + candidate);
            if (strcmp(c, "MoviePlayer") == 0 && !reported) {
                reported = 1;
                fprintf(stderr, "[CMPRES] candidate #%u IS MoviePlayer (result %d)\n",
                        n, result);
                fflush(stderr);
            }
        }
        if (result == 0) {
            fprintf(stderr, "[CMPRES] MATCH at candidate #%u\n", n);
            fflush(stderr);
        }
    }
}

void cs_cmpres_summary(void)
{
    /* printed from the GPU report so the total is visible without spam */
}

/* Name the control that the "Control %s not registered" path reports (see the
 * patch at loc_0013021C in recomp_0005.c). */
void cs_note_unregistered2(unsigned a, unsigned b)
{
    if (!g_xbox_mem_offset)
        return;
    for (int i = 0; i < 2; i++) {
        unsigned p = i ? b : a;
        if (p >= 0x00280000u && p < 0x002D0000u)
            fprintf(stderr, "[UNREG] arg%d = 0x%08X '%.40s'\n", i, p,
                    (const char *)((uintptr_t)g_xbox_mem_offset + p));
        else
            fprintf(stderr, "[UNREG] arg%d = 0x%08X (not text)\n", i, p);
    }
    fflush(stderr);
}

/* Registry address, requested name and entry count at each lookup entry. */
void cs_note_lookup(unsigned reg, unsigned name, unsigned count)
{
    static int on = -1;
    static int n;
    if (on < 0) {
        const char *e = getenv("CRIMSONSKIES_LOOKUP_LOG");
        on = (e && *e && *e != '0') ? 1 : 0;
    }
    if (!on || !g_xbox_mem_offset || n >= 24)
        return;
    n++;
    fprintf(stderr, "[LOOKUP] reg=0x%08X count=%u name='%.32s'\n", reg, count,
            (name >= 0x00280000u && name < 0x002D0000u)
                ? (const char *)((uintptr_t)g_xbox_mem_offset + name) : "?");
    fflush(stderr);
}

/* What Create() returned at a match, for the name that ends in a fatal. */
void cs_note_create_result(unsigned search, unsigned result)
{
    static int on = -1;
    static int n;
    if (on < 0) {
        const char *e = getenv("CRIMSONSKIES_CREATE_LOG");
        on = (e && *e && *e != '0') ? 1 : 0;
    }
    if (!on || !g_xbox_mem_offset || n >= 16)
        return;
    if (search < 0x00280000u || search >= 0x002D0000u)
        return;
    n++;
    fprintf(stderr, "[CREATE-R] '%.24s' -> 0x%08X\n",
            (const char *)((uintptr_t)g_xbox_mem_offset + search), result);
    fflush(stderr);
}

/* The MoviePlayer constructor's allocation result (see recomp_0007.c). */
void cs_note_movie_alloc(unsigned p)
{
    fprintf(stderr, "[MOVIE] operator new(0x1EC) -> 0x%08X\n", p);
    fflush(stderr);
}

void cs_note_movie_ctor(unsigned self, unsigned ret)
{
    fprintf(stderr, "[MOVIE] ctor this=0x%08X returned 0x%08X\n", self, ret);
    fflush(stderr);
}

int cs_fatal_ignore(void)
{
    {
        static int shown;
#ifndef RECOMP_REGFILE
        extern RECOMP_TLS uint32_t g_esp;
#endif
        if (!shown) {
            shown = 1;
            uint32_t fmt = 0, arg = 0;
            if (g_xbox_mem_offset) {
                fmt = *(volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + g_esp + 4);
                arg = *(volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + g_esp + 8);
            }
            fprintf(stderr, "[FATAL] fmt=0x%08X '%.60s' arg=0x%08X '%.40s'\n",
                    fmt,
                    (fmt >= 0x00280000u && fmt < 0x002D0000u)
                        ? (const char *)((uintptr_t)g_xbox_mem_offset + fmt) : "?",
                    arg,
                    (arg >= 0x00280000u && arg < 0x002D0000u)
                        ? (const char *)((uintptr_t)g_xbox_mem_offset + arg) : "?");
            fflush(stderr);
        }
    }
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("CRIMSONSKIES_IGNORE_FATAL");
        on = (e && *e && *e != '0') ? 1 : 0;
        if (on)
            fprintf(stderr, "[FATAL] ignoring fatal errors "
                            "(CRIMSONSKIES_IGNORE_FATAL)\n");
    }
    if (on) {
        static int n;
        if (n++ < 16)
            fprintf(stderr, "[FATAL] ignored #%d\n", n);
        fflush(stderr);
    }
    return on;
}

/* Heartbeat (silent-exit diag, wb-20261207): every 10 s a line with the process's
   memory and the renderer's Vulkan allocations, so a run that ends with no [CRASH]
   line still shows whether memory was running out. The renderer's part is weak:
   the CPU/CPU-raster builds without it print the process memory alone. */
#if defined(__PROSPERO__)
int32_t sceKernelAvailableFlexibleMemorySize(size_t *size);
int32_t sceKernelConfiguredFlexibleMemorySize(size_t *size);
int sceKernelAvailableDirectMemorySize(long long start, long long end, size_t alignment, long long *start_out, size_t *size_out);
size_t sceKernelGetDirectMemorySize(void);
#elif defined(__APPLE__)
#  include <mach/mach.h>
#endif
void nv2a_backend_vk_heartbeat(char *buf, size_t n) __attribute__((weak));
static void heartbeat(unsigned long secs)
{
    char vk[256] = "";
    uint64_t rss = 0, extra = 0, extra2 = 0;
#if defined(__PROSPERO__)
    {   size_t flex = 0, conf = 0, largest = 0; long long where = 0;
        sceKernelAvailableFlexibleMemorySize(&flex); sceKernelConfiguredFlexibleMemorySize(&conf);
        if (sceKernelAvailableDirectMemorySize(0, (long long)sceKernelGetDirectMemorySize(), 64 * 1024, &where, &largest) != 0) largest = 0;
        rss = conf - flex; extra = conf; extra2 = largest; }
#elif defined(__APPLE__)
    {   task_vm_info_data_t vi; mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &cnt) == KERN_SUCCESS) { rss = vi.phys_footprint; extra = vi.resident_size; } }
#elif defined(__linux__)
    {   FILE *f = fopen("/proc/self/statm", "r"); unsigned long sz = 0, res = 0;
        if (f) { if (fscanf(f, "%lu %lu", &sz, &res) == 2) { rss = (uint64_t)res * 4096; extra = (uint64_t)sz * 4096; } fclose(f); } }
#endif
    if (nv2a_backend_vk_heartbeat) nv2a_backend_vk_heartbeat(vk, sizeof vk);
#if defined(__PROSPERO__)
    fprintf(stderr, "[HB] t=%lus flexible used %llu of %llu MB, direct largest free %llu MB%s\n", secs,
            (unsigned long long)(rss >> 20), (unsigned long long)(extra >> 20), (unsigned long long)(extra2 >> 20), vk);
#else
    fprintf(stderr, "[HB] t=%lus footprint %llu MB resident %llu MB%s\n", secs,
            (unsigned long long)(rss >> 20), (unsigned long long)(extra >> 20), vk);
#endif
    (void)extra2;
    fflush(stderr);
}

void cs_qol_stall_check(void);   /* cs_qol.c: [STALL] hang diag */
static void *tib_watch(void *arg)
{
    uint32_t last = 0xFFFFFFFFu;
    (void)arg;
    for (;;) {
        uint32_t v;
        if (!g_xbox_mem_offset) { usleep(20 * 1000); continue; }
        v = *(volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + 0x4004);
        {
            static unsigned long ticks;
            ticks++;
            if ((ticks % 400) == 0) {
                fprintf(stderr, "[TIB] alive: fs:[4]=0x%08X icalls=%llu\n",
                        v, (unsigned long long)g_icall_count);
                fflush(stderr);
            }
            if ((ticks % 2000) == 0) heartbeat(ticks / 200);   /* 5 ms ticks: every 10 s */
            if ((ticks % 200) == 0) cs_qol_stall_check();      /* [STALL]: once a second */
        }
        if (v != last) {
            fprintf(stderr, "[TIB] fs:[4] 0x%08X -> 0x%08X (icalls %llu)\n",
                    last == 0xFFFFFFFFu ? 0 : last, v,
                    (unsigned long long)g_icall_count);
            fflush(stderr);
            last = v;
        }
#ifndef _WIN32   /* the page guard is POSIX-only */
        if (g_guard_page && !g_guard_on && g_guard_fallbacks)
            guard_tib_page();
#endif
        usleep(5 * 1000);
    }
    return NULL;
}

#ifdef _WIN32
static DWORD WINAPI semaphore_watch(LPVOID arg)
{
    (void)arg;
    for (;;) {
        uint32_t dev = g_xbox_mem_offset
            ? guest_read32(CS_D3D_DEVICE_PTR_VA) : 0;
        if (dev) {
            uint32_t sem = guest_read32(dev + 0x30);
            if (sem) {
                nv2a_pb_set_semaphore_target(sem);
                fprintf(stderr, "[D3D] GPU semaphore at 0x%08X (device 0x%08X)\n",
                        sem, dev);
                fflush(stderr);
                return 0;
            }
        }
        Sleep(20);
    }
}
#else
static void *semaphore_watch(void *arg)
{
    (void)arg;
    {   /* CS_SEM_WATCH_DELAY_MS (test): start late, as a slow boot does (the hangar stall) */
        const char *e = getenv("CS_SEM_WATCH_DELAY_MS");
        if (e && atoi(e) > 0) usleep((useconds_t)atoi(e) * 1000);
    }
    for (;;) {
        uint32_t dev = g_xbox_mem_offset
            ? guest_read32(CS_D3D_DEVICE_PTR_VA) : 0;
        if (dev) {
            uint32_t sem = guest_read32(dev + 0x30);
            if (sem) {
                nv2a_pb_set_semaphore_target(sem);
                fprintf(stderr, "[D3D] GPU semaphore at 0x%08X (device 0x%08X)\n",
                        sem, dev);
                fflush(stderr);
                usleep(2000);          /* let start-up finish */
                /* Diagnostic only: the guard traps every SEH prolog write to
                 * the TIB page, so it costs real speed. Enable with
                 * CRIMSONSKIES_GUARD=1 when investigating a TIB fault. */
                if (getenv("CRIMSONSKIES_GUARD"))
                    guard_tib_page();
                return NULL;
            }
        }
        usleep(20 * 1000);
    }
}
#endif

#ifdef _WIN32
static LONG CALLBACK veh_handler(PEXCEPTION_POINTERS ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        uintptr_t fault_addr = ep->ExceptionRecord->ExceptionInformation[1];

        /* Trapped hardware registers (APU, AC'97, USB OHCI). */
        if (xbox_VehMmioFault(ep))
            return EXCEPTION_CONTINUE_EXECUTION;

        fprintf(stderr, "[CRASH] access violation at RIP=0x%llX fault=0x%llX (%s)\n",
                (unsigned long long)ep->ContextRecord->Rip,
                (unsigned long long)fault_addr,
                ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read");
        dump_guest_context();

        {
            char buf[sizeof(SYMBOL_INFO) + 256];
            SYMBOL_INFO *sym = (SYMBOL_INFO *)buf;
            DWORD64 disp = 0;
            memset(buf, 0, sizeof(buf));
            sym->SizeOfStruct = sizeof(SYMBOL_INFO);
            sym->MaxNameLen = 255;
            if (SymFromAddr(GetCurrentProcess(),
                            (DWORD64)(uintptr_t)ep->ContextRecord->Rip,
                            &disp, sym))
                fprintf(stderr, "  in %s+0x%llX\n", sym->Name,
                        (unsigned long long)disp);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#else
static void guard_tib_page(void)
{
    long ps = sysconf(_SC_PAGESIZE);
    uint32_t off;
    int i;

    if (!g_xbox_mem_offset || ps <= 0)
        return;
    g_guard_size = (int)ps;

    /* Every alias of the TIB's physical page. The title's D3D8 writes VRAM
     * through the 0x80000000 window and the 0xF0000000 tiled aperture, and the
     * runtime backs those with guest RAM, so any of these can land on the TIB
     * at 0x4000. Guarding only the primary page misses the write; guarding all
     * of them says which aperture the writer used. */
    if (!g_guard_n) {
        int m, n = 0;
        uint32_t base[GUARD_MAX];
        off = (uint32_t)g_fs_base & ~(uint32_t)(ps - 1);
        base[n++] = 0;                                       /* primary   */
        for (m = 1; m <= 28 && n < GUARD_MAX - 2; m++)       /* wrap mirrors */
            base[n++] = (uint32_t)((uint64_t)m * 0x04000000u);
        base[n++] = 0x80000000u;                             /* contiguous window */
        base[n++] = 0xF0000000u;                             /* tiled aperture    */
        for (i = 0; i < n; i++) {
            g_guard_va[i] = base[i] + off;
            g_guard_page[i] = ((uintptr_t)g_xbox_mem_offset + g_guard_va[i])
                              & ~((uintptr_t)ps - 1);
        }
        g_guard_n = n;
    }
    for (i = 0; i < g_guard_n; i++)
        mprotect((void *)g_guard_page[i], (size_t)ps, PROT_READ);
    g_guard_on = 1;
}

static void guard_unprotect(void)
{
    int i;
    for (i = 0; i < g_guard_n; i++)
        mprotect((void *)g_guard_page[i], (size_t)g_guard_size,
                 PROT_READ | PROT_WRITE);
}

static int guard_page_index(uintptr_t fault)
{
    int i;
    for (i = 0; i < g_guard_n; i++)
        if ((fault & ~(uintptr_t)(g_guard_size - 1)) == g_guard_page[i])
            return i;
    return -1;
}


#if defined(__APPLE__) && defined(__arm64__)
/* Complete one trapped store and step over it.
 *
 * The guard has to stay armed or a write can slip through between the handler
 * disarming it and the watcher re-arming it -- which is how the wipe of the TIB
 * page hid on earlier runs. Keeping every alias read-only and finishing each
 * trapped store by hand removes that window.
 *
 * Only the forms clang emits for a lifted MEM32/MEM8 store at -O0 are covered,
 * plus the vector pair store a memset compiles to and the register-offset store
 * a copy loop compiles to. Anything else logs and falls back to unprotecting.
 */
static int emulate_store(ucontext_t *uc, uintptr_t fault)
{
    uint32_t insn = *(const uint32_t *)uc->uc_mcontext->__ss.__pc;
    uint32_t rt, rn, rm, rt2, imm = 0;
    uint64_t *x = uc->uc_mcontext->__ss.__x;
    int ok = 1;

    guard_unprotect();

    if ((insn & 0xFFC00000u) == 0xB9000000u) {        /* STR  Wt,[Xn,#imm12<<2] */
        rt = insn & 31u; rn = (insn >> 5) & 31u; imm = ((insn >> 10) & 0xFFFu) << 2;
        *(volatile uint32_t *)(x[rn] + imm) = (uint32_t)x[rt];
    } else if ((insn & 0xFFE00000u) == 0xB8000000u) { /* STUR Wt,[Xn,#simm9] */
        rt = insn & 31u; rn = (insn >> 5) & 31u;
        imm = (uint32_t)((int32_t)((int32_t)(insn >> 12) << 23) >> 23);
        *(volatile uint32_t *)(x[rn] + imm) = (uint32_t)x[rt];
    } else if ((insn & 0xFFC00000u) == 0x39000000u) { /* STRB Wt,[Xn,#imm12] */
        rt = insn & 31u; rn = (insn >> 5) & 31u; imm = (insn >> 10) & 0xFFFu;
        *(volatile uint8_t *)(x[rn] + imm) = (uint8_t)x[rt];
    } else if ((insn & 0xFFC00000u) == 0x79000000u) { /* STRH Wt,[Xn,#imm12<<1] */
        rt = insn & 31u; rn = (insn >> 5) & 31u; imm = ((insn >> 10) & 0xFFFu) << 1;
        *(volatile uint16_t *)(x[rn] + imm) = (uint16_t)x[rt];
    } else if ((insn & 0xFFC00000u) == 0xA9000000u) { /* STP  Xt,Xt2,[Xn,#imm] */
        rt2 = (insn >> 10) & 31u; rt = insn & 31u; rn = (insn >> 5) & 31u;
        imm = (uint32_t)((int32_t)((insn >> 15) & 0x7Fu) << 25 >> 25) << 3;
        *(volatile uint64_t *)(x[rn] + imm) = x[rt];
        *(volatile uint64_t *)(x[rn] + imm + 8) = x[rt2];
    } else if ((insn & 0xFFC00000u) == 0x29000000u) { /* STP  Wt,Wt2,[Xn,#imm] */
        rt2 = (insn >> 10) & 31u; rt = insn & 31u; rn = (insn >> 5) & 31u;
        imm = (uint32_t)((int32_t)((insn >> 15) & 0x7Fu) << 25 >> 25) << 2;
        *(volatile uint32_t *)(x[rn] + imm) = (uint32_t)x[rt];
        *(volatile uint32_t *)(x[rn] + imm + 4) = (uint32_t)x[rt2];
    } else if ((insn & 0xFFC00000u) == 0xAD000000u) { /* STP  Qt,Qt2,[Xn,#imm] (memset) */
        __uint128_t q0, q1;
        rt2 = (insn >> 10) & 31u; rt = insn & 31u; rn = (insn >> 5) & 31u;
        imm = (uint32_t)((int32_t)((insn >> 15) & 0x7Fu) << 25 >> 25) << 4;
        q0 = uc->uc_mcontext->__ns.__v[rt];
        q1 = uc->uc_mcontext->__ns.__v[rt2];
        memcpy((void *)(x[rn] + imm), &q0, 16);
        memcpy((void *)(x[rn] + imm + 16), &q1, 16);
    } else if ((insn & 0xFFE00C00u) == 0xB8200800u) { /* STR  Wt,[Xn,Xm] (copy loop) */
        rm = (insn >> 16) & 31u; rt = insn & 31u; rn = (insn >> 5) & 31u;
        *(volatile uint32_t *)(x[rn] + ((insn >> 12) & 1u ? x[rm] << 2 : x[rm])) =
            (uint32_t)x[rt];
    } else if ((insn & 0xFFE00C00u) == 0xF8200800u) { /* STR  Xt,[Xn,Xm] */
        rm = (insn >> 16) & 31u; rt = insn & 31u; rn = (insn >> 5) & 31u;
        *(volatile uint64_t *)(x[rn] + ((insn >> 12) & 1u ? x[rm] << 3 : x[rm])) =
            x[rt];
    } else if ((insn & 0xFFE00C00u) == 0x38200800u) { /* STRB Wt,[Xn,Xm] */
        rm = (insn >> 16) & 31u; rt = insn & 31u; rn = (insn >> 5) & 31u;
        *(volatile uint8_t *)(x[rn] + x[rm]) = (uint8_t)x[rt];
    } else {
        ok = 0;
        fprintf(stderr, "[TIB] unhandled store pc=%p insn=%08X -- unprotecting\n",
                (void *)uc->uc_mcontext->__ss.__pc, insn);
        fflush(stderr);
    }

    guard_protect();
    if (!ok)
        return 0;
    if (getenv("CRIMSONSKIES_GUARD_TRACE"))
        fprintf(stderr, "[EMU] insn=%08X va=%08X pc=%p\n", insn,
                (uint32_t)(fault - (uintptr_t)g_xbox_mem_offset),
                (void *)uc->uc_mcontext->__ss.__pc);
    uc->uc_mcontext->__ss.__pc += 4;
    return 1;
}
#endif

static void guard_protect(void)
{
    int i;
    for (i = 0; i < g_guard_n; i++)
        mprotect((void *)g_guard_page[i], (size_t)g_guard_size, PROT_READ);
}

/* POSIX: the toolkit decodes MMIO traps in xbox_PosixMmioFault. Returning 1
 * means the access was serviced and the faulting instruction must be
 * resumed; 0 means it is a real crash. */
static void posix_fault(int sig, siginfo_t *si, void *ucv)
{
    uintptr_t fault = (uintptr_t)si->si_addr;

    if (g_guard_size && guard_page_index(fault) >= 0) {
        uint32_t off = (uint32_t)(fault - (uintptr_t)g_xbox_mem_offset);
        int alias = guard_page_index(fault);
        static uint32_t seen[24];
        static uintptr_t seen_top[24];
        static int nseen;
        uintptr_t top = 0;
        int i, known = 0;

        {
            void *probe[2];
            if (backtrace(probe, 2) == 2)
                top = (uintptr_t)probe[1];   /* the faulting frame's caller */
        }
        for (i = 0; i < nseen; i++)
            if (seen[i] == off && seen_top[i] == top) { known = 1; break; }
        if (!known && nseen < 24) {
            void *frames[24];
            int n = backtrace(frames, 24);
            seen[nseen] = off; seen_top[nseen] = top; nseen++;
            fprintf(stderr, "\n[TIB] TIB page write: guest VA 0x%08X "
                            "(alias #%d, base 0x%08X, %u past fs base)\n",
                    off, alias, g_guard_va[alias],
                    off - g_guard_va[alias]);
            fprintf(stderr, "  guest regs: eax=%08X ecx=%08X edx=%08X ebx=%08X "
                            "esi=%08X edi=%08X esp=%08X ebp=%08X\n",
                    g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi, g_esp, g_seh_ebp);
            for (i = 0; i < n && i < 16; i++)
                fprintf(stderr, "  writer frame[%2d] %p\n", i, frames[i]);
            fflush(stderr);
        }
        /* Complete the store here and step over it, so the page stays
         * read-only and no write can slip through a re-arm window. */
#if defined(__APPLE__) && defined(__arm64__)
        if (getenv("CRIMSONSKIES_GUARD_EMULATE")
                && emulate_store((ucontext_t *)ucv, fault))
            return;
#endif
        g_guard_on = 0;
        guard_unprotect();
        return;   /* retry the store */
    }

    if (xbox_PosixMmioFault(ucv, fault))
        return;

    fprintf(stderr, "\n[CRASH] signal %d (%s) fault=0x%llX\n",
            sig, sig == SIGBUS ? "SIGBUS" : "SIGSEGV",
            (unsigned long long)fault);
#if defined(__PROSPERO__)
    {   /* ps5/ps5-posix.c: flushes the buffered log (_exit would drop it), adds rip; before
         * backtrace(), which dies in libkernel inside this handler on the console
         * (klog: "FPU device not available") */
        extern void ps5_fault(int, siginfo_t *, void *);
        ps5_fault(sig, si, ucv);
    }
#endif
    /* The host program counter of the fault, and the host frames that led
     * there. The stack scan below reports guest return addresses, which say
     * which guest functions were called; this says which *lifted instruction*
     * did the load or store. The title is built -no_pie, so these are file
     * offsets: `atos -o crimsonskies <pc>` names the function. */
    {
        ucontext_t *uc = (ucontext_t *)ucv;
        void *frames[48];
        int n;
#if defined(__APPLE__) && defined(__arm64__)
        fprintf(stderr, "  host pc=0x%llX\n",
                (unsigned long long)uc->uc_mcontext->__ss.__pc);
#elif defined(__APPLE__) && defined(__x86_64__)
        fprintf(stderr, "  host pc=0x%llX\n",
                (unsigned long long)uc->uc_mcontext->__ss.__rip);
#endif
        n = backtrace(frames, 48);
        for (int fi = 0; fi < n && fi < 24; fi++)
            fprintf(stderr, "  host frame[%2d] %p\n", fi, frames[fi]);
    }
    dump_guest_context();
    _exit(3);
}

/* A plain exit() (the title's own, or a library's) and the signals the fault
   handler above does not take: a line and a flush, so the log says how the
   process ended (wb-20261207). The PS5 wraps abort/_Exit/assert and installs
   SIGABRT/SIGILL/SIGFPE itself (ps5/ps5-posix.c); these add the exit() line
   there and the signals on the desktop. */
static void exit_note(void)
{
    fprintf(stderr, "[EXIT] exit() called\n");
#if !defined(__PROSPERO__)   /* backtrace() dies in libkernel on the console (ps5-posix.c) */
    {   void *frames[24];
        int n = backtrace(frames, 24), i;
        for (i = 0; i < n; i++) fprintf(stderr, "  exit frame[%2d] %p\n", i, frames[i]); }
#endif
    fflush(stderr);
}
static void other_signal(int sig)
{
    void *frames[24];
    int n = backtrace(frames, 24), i;
    fprintf(stderr, "\n[CRASH] signal %d (%s)\n", sig, sig == SIGABRT ? "SIGABRT" : sig == SIGILL ? "SIGILL" : sig == SIGFPE ? "SIGFPE" : "?");
    for (i = 0; i < n; i++) fprintf(stderr, "  host frame[%2d] %p\n", i, frames[i]);
    dump_guest_context();
    fflush(stderr);
    signal(sig, SIG_DFL);
    raise(sig);
}

static int install_fault_handler(void)
{
    struct sigaction sa;

    atexit(exit_note);
#if !defined(__PROSPERO__)
    signal(SIGABRT, other_signal); signal(SIGILL, other_signal); signal(SIGFPE, other_signal);
#endif

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = posix_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, NULL) != 0)
        return 0;
    if (sigaction(SIGBUS, &sa, NULL) != 0)
        return 0;
    return 1;
}
#endif

/* ── XBE loading ───────────────────────────────────────────────────────── */

static int load_xbe(const char *path, void **out_data, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    long size;
    void *data;

    if (!f) {
        fprintf(stderr, "cannot open XBE: %s\n", path);
        return 0;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0) {
        fclose(f);
        return 0;
    }
    data = malloc((size_t)size);
    if (!data) {
        fclose(f);
        return 0;
    }
    if (fread(data, 1, (size_t)size, f) != (size_t)size) {
        free(data);
        fclose(f);
        return 0;
    }
    fclose(f);
    *out_data = data;
    *out_size = (size_t)size;
    return 1;
}

static int xbe_sanity(const uint8_t *d, size_t n)
{
    if (n < 0x1000 || memcmp(d, "XBEH", 4) != 0) {
        fprintf(stderr, "not an XBE (magic %.4s)\n", (const char *)d);
        return 0;
    }
    return 1;
}

/* ── main ──────────────────────────────────────────────────────────────── */

/* Title defaults the runtime needs for this game (phase0-boot/IRQ.md): D3D
 * builds its own KEVENTs (the GPU "far behind" wait blocks on one, set by the
 * software-method interrupt), and those waits need a running vblank clock.
 * A value set by hand still wins. */
static void cs_title_defaults(void)
{
    static const char *const kv[][2] = {
        { "RECOMP_TITLE_KEVENTS", "1" },
        { "RECOMP_VBLANK", "paced" },
        { "RECOMP_GUEST_LOCK", "1" },   /* phase0-boot/FENCE.md fx8: fewer menu stalls */
        { "RECOMP_NV2A_W1C", "1" },     /* FENCE.md fx64/fx65: no duplicate presents in the mission */
        { "RECOMP_DISPATCH_GATE", "1" }, /* DPCs wait while a guest thread holds DISPATCH (XAPI USB needs it: lost/garbled pad reports, +30% mission fps) */
        /* NV2A_TEX_CACHE_MB: unset = sized from the Vulkan heap in nv2a_backend_vk.c (768..3072; 768 thrashed the HD pack, hitch log 2026-12-06) */
        { "RECOMP_PB_EARLY_ACK", "1" }, /* PFB flush ack mid-walk: PS5 27.9 vs 22.9 fps, 0 crash with the fence re-wait fix (lead A/B 2026-12-06) */
    };
    for (unsigned i = 0; i < sizeof kv / sizeof kv[0]; i++)
        if (!getenv(kv[i][0])) {
#ifdef _WIN32
            _putenv_s(kv[i][0], kv[i][1]);
#else
            setenv(kv[i][0], kv[i][1], 0);
#endif
        }
}

/* D3D's BlockOnFence (sub_00204FA0) sleeps at 0x002050FD on the wake-up
 * event and returns at 0x002050FF as if its fence had passed. The fence is
 * its first argument (guest esp + 44 at the call, args + 40 here); the
 * semaphore is at [[CS_D3D_DEVICE_PTR_VA] + 0x30]. kernel_bridge.c waits again
 * while this says no. */
static int cs_wait_done(uint32_t caller, uint32_t args)
{
    uint32_t dev, fence, sem;
    if (caller != 0x002050FFu)
        return 1;
    dev = guest_read32(CS_D3D_DEVICE_PTR_VA);
    fence = guest_read32(args + 40);
    sem = guest_read32(guest_read32(dev + 0x30));
    return (int32_t)(sem - fence) >= 0;
}

/* nv2a_pb_exec.c asks at a semaphore release walked before semaphore_watch bound it. */
static uint32_t cs_sem_resolve(void)
{
    uint32_t dev = g_xbox_mem_offset ? guest_read32(CS_D3D_DEVICE_PTR_VA) : 0;
    return dev ? guest_read32(dev + 0x30) : 0;
}

static int cs_wait_fence(uint32_t caller, uint32_t args)
{
    return caller != 0x002050FFu ? -1 : cs_wait_done(caller, args);
}

static int run(void)
{
    extern int (*g_xbox_wait_done)(uint32_t, uint32_t);
    extern int (*g_xbox_wait_fence)(uint32_t, uint32_t);
    g_xbox_wait_done = cs_wait_done;
    g_xbox_wait_fence = cs_wait_fence;   /* RECOMP_FENCE_POLL_US */
    {   extern uint32_t (*g_nv2a_sem_resolve)(void);   /* RECOMP_SEM_RESOLVE=0: off (watcher only) */
        const char *e = getenv("RECOMP_SEM_RESOLVE");
        if (!(e && e[0] == '0')) g_nv2a_sem_resolve = cs_sem_resolve; }
    cs_title_defaults();
#ifdef CS_RELEASE
    extern int cs_firstrun(void);   /* phase7-pc: the player's own disc, release env */
    if (!cs_firstrun())
        return 1;
#endif
    g_main_thread_token = (uintptr_t)pthread_self();
    void *xbe_data = NULL;
    size_t xbe_size = 0;
    char xbe_path[1200];
    const char *dir = getenv("CRIMSONSKIES_DIR");
    const char *save = getenv("CRIMSONSKIES_SAVE");

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    if (!dir || !*dir)
        dir = CS_DEFAULT_DIR;
    snprintf(g_game_dir, sizeof g_game_dir, "%s", dir);

    printf("=== Crimson Skies: High Road to Revenge - static recompilation ===\n");
    printf("entry 0x%08X  game dir \"%s\"\n", CS_ENTRY_POINT, g_game_dir);
#if defined(__PROSPERO__)
    {   extern void ps5_update_start(void);   /* ps5/ps5_update.c: signed GitHub updater, one check per start */
        ps5_update_start(); }
#endif

#ifndef _WIN32
    if (!install_fault_handler())
        fprintf(stderr, "[BOOT] could not install the SIGSEGV handler\n");
#else
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
    SymInitialize(GetCurrentProcess(), NULL, TRUE);
    AddVectoredExceptionHandler(1, veh_handler);
#endif

    snprintf(xbe_path, sizeof xbe_path, "%s/%s", g_game_dir, CS_XBE_NAME);
    if (!load_xbe(xbe_path, &xbe_data, &xbe_size)) {
        fprintf(stderr, "place your disc's default.xbe at %s\n", xbe_path);
        return 1;
    }
    if (!xbe_sanity(xbe_data, xbe_size)) {
        /* xbe_data belongs to run()'s frame; the process is ending, so it is
     * left to the OS rather than plumbed through the window handoff. */
        return 1;
    }
    printf("XBE loaded: %zu bytes\n", xbe_size);

    printf("mapping Xbox memory...\n");
    if (!xbox_MemoryLayoutInit(xbe_data, xbe_size)) {
        fprintf(stderr, "[BOOT] xbox_MemoryLayoutInit failed\n");
        free(xbe_data);
        return 1;
    }
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    fprintf(stderr, "[BOOT] step: memory layout done\n"); fflush(stderr);
    printf("Xbox memory mapped, offset 0x%llX\n",
           (unsigned long long)g_xbox_mem_offset);

    if (getenv("RECOMP_AC97_READY")) {
    fprintf(stderr, "[BOOT] step: APU init begins\n"); fflush(stderr);
        g_apu_state = mcpx_apu_init_standalone((uint8_t *)xbox_GetMemoryBase());
        fprintf(stderr, "[BOOT] emulated APU %s\n",
                g_apu_state ? "up" : "FAILED to initialise");
    }

    /* The title's XAPI drives the USB host controllers directly at
     * 0xFED00000/0xFED08000, so a controller has to be there or it enumerates
     * nothing and never polls a pad. Opt-in in the toolkit (RECOMP_USB); the
     * model is registers-only for now, which is enough to see whether this
     * title actually talks to it. */
    fprintf(stderr, "[BOOT] step: APU done, USB next\n"); fflush(stderr);
    if (getenv("RECOMP_USB")) {
        extern void xbox_OhciInit(void);
        xbox_OhciInit();
        fprintf(stderr, "[BOOT] OHCI models brought up\n");
    }

    if (!getenv("CRIMSONSKIES_NO_VRAM_FIX"))
        detach_tib_from_vram_window();

    /* Spawn mode gives every guest thread its own TIB, and the runtime puts the
     * first ones at 0x4000. On this host that page faults on thread exit
     * (CRASH fault=0x7000004004). Put a real page there so a thread can have a
     * TIB at the address the runtime hands it. */
#ifndef _WIN32  /* spawn-mode TIB pages: a POSIX-only experiment */
    if (getenv("CRIMSONSKIES_MAP_TIB_PAGE") && g_xbox_mem_offset) {
        /* One page per guest thread: the runtime hands thread N a TIB at
         * 0x4000 + N*0x1000. Mapping only 0x4000 left the rest unmapped, which
         * is why the exit faults survived the first attempt. 256 pages covers
         * every thread this title creates. */
        long ps = sysconf(_SC_PAGESIZE);
        uintptr_t base = ((uintptr_t)g_xbox_mem_offset + 0x4000) & ~((uintptr_t)ps - 1);
        void *p = mmap((void *)base, (size_t)ps, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        fprintf(stderr, "[TIB] page 0x4000 mapped: %s\n",
                p == MAP_FAILED ? "failed" : "ok");
    }
#endif

printf("initializing kernel...\n");
    fprintf(stderr, "[BOOT] step: kernel init begins\n"); fflush(stderr);
    xbox_kernel_init();

    xbox_path_init(g_game_dir, (save && *save) ? save : NULL);

    printf("initializing kernel bridge...\n");
    xbox_kernel_bridge_init();

    g_esp = XBOX_STACK_TOP;
    printf("ESP: 0x%08X\n", g_esp);

    if (!recomp_dispatch_init())
        fprintf(stderr, "[BOOT] flat dispatch unavailable; using binary search\n");

    xbox_WatchdogStart();

    /* How the first PsCreateSystemThreadEx is treated.
     *
     * In the default inline mode the runtime runs the routine of the first
     * create call on the calling thread, on the assumption that this *is* the
     * game starting. That holds for a title whose entry point creates its main
     * thread and returns, and it is wrong for this one: Crimson Skies' entry
     * point creates a *worker* early and keeps running, so inline mode parks
     * the game's main flow inside the create call while the worker waits for
     * work that will never be posted -- both threads in the same wait loop,
     * 25 ms apart, forever.
     *
     * SPAWN mode makes every create call a real thread, so the entry point
     * keeps its own context. */
    {
        /* INLINE is the toolkit's documented mode for this title (see the note
         * above bridge_spawn_thread): the first PsCreateSystemThreadEx call is
         * the game starting, and it drives its own main loop forever. SPAWN is
         * kept as an experiment -- it gives a different thread layout but the
         * same stall, so the wait is not a threading-model problem. */
        const char *mode = getenv("CRIMSONSKIES_THREAD_MODE");
        if (mode && strcmp(mode, "spawn") == 0) {
            xbox_SetThreadMode(XBOX_THREAD_MODE_SPAWN);
            g_spawn_mode = 1;
            printf("[THREADS] spawn mode (every create is a real thread)\n");
        } else {
            xbox_SetThreadMode(XBOX_THREAD_MODE_INLINE);
            printf("[THREADS] inline mode (first create runs on the caller)\n");
        }
    }

    /* Start the semaphore watcher: it binds the executor's 0x1D70 releases to
     * the word the title's make-space loop reads, which unblocks ring reuse. */
    {
        const char *sem = getenv("CRIMSONSKIES_SEM_VA");
        if (sem && *sem) {
            uint32_t va = (uint32_t)strtoul(sem, NULL, 0);
            nv2a_pb_set_semaphore_target(va);
            printf("[D3D] GPU semaphore fixed at 0x%08X (from env)\n", va);
        } else {
#ifdef _WIN32
            CloseHandle(CreateThread(NULL, 0, semaphore_watch, NULL, 0, NULL));
#else
            pthread_t th, th2;
            if (pthread_create(&th, NULL, semaphore_watch, NULL) == 0)
                pthread_detach(th);
            if (pthread_create(&th2, NULL, tib_watch, NULL) == 0)
                pthread_detach(th2);
            if (getenv("CRIMSONSKIES_DUMP_LIST")) {
                pthread_t th6;
                if (pthread_create(&th6, NULL, list_dump, NULL) == 0)
                    pthread_detach(th6);
            }
            if (getenv("CRIMSONSKIES_WATCH_FIFO")) {
                pthread_t th9;
                if (pthread_create(&th9, NULL, watch_fifo, NULL) == 0)
                    pthread_detach(th9);
            }
            if (getenv("CRIMSONSKIES_DUMP_SGE")) {
                pthread_t th5;
                if (pthread_create(&th5, NULL, sge_dump, NULL) == 0)
                    pthread_detach(th5);
            }
            if (getenv("CRIMSONSKIES_STREAM_WAKE")) {
                pthread_t th4;
                if (pthread_create(&th4, NULL, stream_waker, NULL) == 0)
                    pthread_detach(th4);
            }
            if (getenv("CRIMSONSKIES_INPUT_POKE")) {
                pthread_t th3;
                if (pthread_create(&th3, NULL, input_poke, NULL) == 0)
                    pthread_detach(th3);
            }
#endif
        }
    }
    (void)g_sem_done;

    /* The image is position-independent, so every address the fault handlers
     * print carries the run's slide. Pinning one known symbol makes the slide
     * recoverable offline: static = printed - slide. */
    fprintf(stderr, "[BOOT] image slide base: &xbe_entry_point = %p\n",
            (void *)xbe_entry_point);

    /* Hand the guest to the window when asked (RECOMP_FB_WINDOW); headless
     * otherwise, which is how every measurement so far was taken. */
#ifdef CS_RENDERER_VK
    fprintf(stderr, "[BOOT] step: Vulkan init begins\n"); fflush(stderr);
    cs_vk_init_from_env();
#endif
    return xbox_HostWindowMain(run_guest);
}

/* The guest boot, on whichever thread is running the game. g_esp is
 * thread-local, so the guest's stack pointer has to be set here rather than in
 * run(): with RECOMP_FB_WINDOW the toolkit runs this on its own thread while the
 * main thread opens and pumps the window. */
static int run_guest(void)
{
#ifndef RECOMP_REGFILE
    extern RECOMP_TLS uint32_t g_esp;
#endif
    g_esp = XBOX_STACK_TOP;

    printf("\nstarting guest...\n");
    fflush(stdout);

    /* d:\startup.cmd runs console commands at Game::Init (phase8-mods/
     * GAME-INTERNALS.md). A `mission x.sdb` there makes the title relaunch
     * itself into the mission, and the relaunched process would run it again,
     * forever. A relaunch (RECOMP_LAUNCH_DATA, kernel_bridge.c Fix G) renames the
     * title's "startup.cmd" literal so that process finds no file. */
    if (getenv("RECOMP_LAUNCH_DATA") && g_xbox_mem_offset) {
        char *lit = (char *)((uintptr_t)g_xbox_mem_offset + 0x00292DD0u);
        if (memcmp(lit, "startup.cmd", 12) == 0) {
            lit[0] = 'X';
            fprintf(stderr, "[BOOT] relaunch: startup.cmd skipped\n");
        }
    }

    xbe_entry_point();

    if (g_spawn_mode) {
        /* The entry point spawned the title's threads and returned; they are
         * still running. Tearing the runtime down here is what produced a
         * burst of faults in the workers on the first SPAWN-mode run, so the
         * host stays up and lets the title drive. HalReturnToFirmware ends the
         * process when the title asks to exit. */
        const char *secs = getenv("CRIMSONSKIES_RUN_SECS");
        long limit = (secs && *secs) ? strtol(secs, NULL, 10) : 3600;
        printf("\nentry returned; %ld s of guest time.\n", limit);
        fflush(stdout);
        for (long i = 0; i < limit * 10; i++)
            usleep(100 * 1000);
        printf("guest time limit reached\n");
    }

    printf("\nguest returned\n");
    xbox_kernel_shutdown();
    xbox_MemoryLayoutShutdown();
    return 0;
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return run();
}

#ifdef _WIN32
int WINAPI WinMain(HINSTANCE h, HINSTANCE p, LPSTR c, int n)
{
    (void)h; (void)p; (void)c; (void)n;
    return run();
}
#endif
