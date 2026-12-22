/* mmio_decode_x86_64 - the x86-64 POSIX decoder's register file mapping.
 *
 * The decoder names registers in x86 encoding order (0 rax, 1 rcx, ... 15 r15)
 * and finds them in the signal context. Linux keeps them in gregs[REG_*];
 * FreeBSD amd64 (the PS5) in named mc_* fields of mcontext_t. A wrong slot is
 * silent: a store writes another register's value to the device, a load
 * lands in the wrong register. Each register is stored and loaded through
 * MOV with and without REX, checked against the context field by name, and
 * RIP must land past each instruction. MOVD xmm checks the FXSAVE offset.
 *
 * Linux:   cc -I../../src/platform test_main.c
 * FreeBSD: cc -U__linux__ -D__PROSPERO__ -Ifbsd_inc -I../../src/platform test_main.c
 *          (fbsd_inc/x86/ucontext.h is FreeBSD's amd64 layout, from the PS5 SDK)
 */
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "mmio_decode_x86_64.h"

#if !defined(MMIO_DECODE_X86_64_H) || !defined(MMIO_CTX_PC)
int main(void) { puts("SKIP: not an x86-64 Linux/FreeBSD build"); return 77; }
#else

static int failures;
#define CHECK(name, cond) do { if (!(cond)) { printf("FAIL: %s\n", name); failures++; } } while (0)

static struct { uint32_t off; uint64_t val; int size, reads, writes; uint64_t next; } dev;
static uint64_t rd(void *d, uint32_t off, int size)
{ (void)d; dev.off = off; dev.size = size; dev.reads++; return dev.next; }
static void wr(void *d, uint32_t off, uint64_t v, int size)
{ (void)d; dev.off = off; dev.val = v; dev.size = size; dev.writes++; }

/* The context field for encoding-order register r, by name. */
static int64_t *field(ucontext_t *uc, int r)
{
#if defined(__linux__)
    static const int g[16] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP,
        REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13,
        REG_R14, REG_R15 };
    return (int64_t *)&uc->uc_mcontext.gregs[g[r]];
#else
    mcontext_t *m = &uc->uc_mcontext;
    int64_t *f[16] = { &m->mc_rax, &m->mc_rcx, &m->mc_rdx, &m->mc_rbx, &m->mc_rsp,
        &m->mc_rbp, &m->mc_rsi, &m->mc_rdi, &m->mc_r8, &m->mc_r9, &m->mc_r10,
        &m->mc_r11, &m->mc_r12, &m->mc_r13, &m->mc_r14, &m->mc_r15 };
    return f[r];
#endif
}

static uint64_t pc(ucontext_t *uc) { return (uint64_t)MMIO_CTX_PC(uc); }

static int run(ucontext_t *uc, const uint8_t *code, size_t len, uint64_t next)
{
    int ok;
    memset(&dev, 0, sizeof dev);
    dev.next = next;
    MMIO_CTX_SET_PC(uc, (uintptr_t)code);
    ok = mmio_emulate_x86_64(uc, 0x100, NULL, rd, wr);
    if (ok && pc(uc) - (uintptr_t)code != len) {
        printf("FAIL: RIP advanced %llu, insn is %zu\n",
               (unsigned long long)(pc(uc) - (uintptr_t)code), len);
        failures++;
    }
    return ok;
}

int main(void)
{
    static ucontext_t uc;
    int r;
    char name[64];

#if !defined(__linux__)
    /* FreeBSD amd64 ABI (sigcontext-compatible mcontext_t). */
    CHECK("sizeof(mcontext_t) == 800", sizeof(mcontext_t) == 800);
    CHECK("mc_rdi at 8", offsetof(mcontext_t, mc_rdi) == 8);
    CHECK("mc_rax at 56", offsetof(mcontext_t, mc_rax) == 56);
    CHECK("mc_r15 at 120", offsetof(mcontext_t, mc_r15) == 120);
    CHECK("mc_rip at 160", offsetof(mcontext_t, mc_rip) == 160);
    CHECK("mc_rsp at 184", offsetof(mcontext_t, mc_rsp) == 184);
    CHECK("mc_fpstate at 224", offsetof(mcontext_t, mc_fpstate) == 224);
    puts("mode: FreeBSD amd64 mcontext_t (mc_*)");
#else
    puts("mode: Linux gregs[REG_*]");
#endif

    for (r = 0; r < 16; r++) {
        /* MOV [rbx], r64 (REX.W, REX.R for 8-15): 48/4C 89 /r, modrm 00 reg 011 */
        uint8_t st[3] = { (uint8_t)(0x48 | (r >= 8 ? 4 : 0)), 0x89,
                          (uint8_t)(((r & 7) << 3) | 3) };
        /* MOV r32, [rbx]: (41/44) 8B /r -- 32-bit load zeroes bits 63:32 */
        uint8_t ld[3] = { 0x44, 0x8B, (uint8_t)(((r & 7) << 3) | 3) };
        const uint8_t *ldp = r >= 8 ? ld : ld + 1;
        size_t ldn = r >= 8 ? 3 : 2;
        int q;

        for (q = 0; q < 16; q++)
            *field(&uc, q) = (int64_t)(0x1111111100000000ull * 0 + 0xA0A0000000000000ull + (uint64_t)q);
        *field(&uc, r) = (int64_t)(0x0123456789AB0000ull | (uint64_t)r);

        snprintf(name, sizeof name, "store reg %d decoded", r);
        CHECK(name, run(&uc, st, 3, 0));
        snprintf(name, sizeof name, "store reg %d value", r);
        CHECK(name, dev.writes == 1 && dev.size == 8
                    && dev.val == (0x0123456789AB0000ull | (uint64_t)r));

        snprintf(name, sizeof name, "load reg %d decoded", r);
        CHECK(name, run(&uc, ldp, ldn, 0xFFFFFFFFCAFE0000ull | (uint64_t)r));
        snprintf(name, sizeof name, "load reg %d lands in its field", r);
        CHECK(name, (uint64_t)*field(&uc, r) == (0xCAFE0000ull | (uint64_t)r));
        for (q = 0; q < 16; q++) {
            if (q == r) continue;
            if ((uint64_t)*field(&uc, q) != 0xA0A0000000000000ull + (uint64_t)q) {
                snprintf(name, sizeof name, "load reg %d clobbered reg %d", r, q);
                CHECK(name, 0);
            }
        }
    }

    /* MOV [rbx], ah: 88 23 (no REX: reg 4 = AH = rax bits 15:8) */
    {
        static const uint8_t c[] = { 0x88, 0x23 };
        *field(&uc, 0) = 0x5A00;
        CHECK("store AH", run(&uc, c, 2, 0) && dev.size == 1 && dev.val == 0x5A);
    }
    /* MOV dword [rbx+0x10], imm32: C7 43 10 imm32 */
    {
        static const uint8_t c[] = { 0xC7, 0x43, 0x10, 0x01, 0x10, 0x00, 0x00 };
        CHECK("store imm32", run(&uc, c, 7, 0) && dev.val == 0x1001 && dev.size == 4);
    }
    /* MOVD xmm3, [rbx]: 66 0F 6E 1B ; MOVD [rbx], xmm3: 66 0F 7E 1B */
    {
        static const uint8_t l[] = { 0x66, 0x0F, 0x6E, 0x1B };
        static const uint8_t s[] = { 0x66, 0x0F, 0x7E, 0x1B };
        const uint8_t *x;
        uint32_t v;
        CHECK("movd load", run(&uc, l, 4, 0x89ABCDEF));
#if defined(__linux__)
        x = mmio_x86_xmm(&uc, 3);
#else
        x = (const uint8_t *)uc.uc_mcontext.mc_fpstate + 160 + 3 * 16;  /* FXSAVE XMM3 */
#endif
        memcpy(&v, x, 4);
        CHECK("movd load lands in xmm3", v == 0x89ABCDEF);
        CHECK("movd store", run(&uc, s, 4, 0) && dev.val == 0x89ABCDEF && dev.size == 4);
    }
    /* Load-form ALU, CMP, TEST (the console's USB poll: and r12d,[r15+r14] = 47 23 24 37). */
    {
        static const uint8_t a[] = { 0x47, 0x23, 0x24, 0x37 };
        static const uint8_t c[] = { 0x83, 0x3B, 0x05 };          /* cmp dword [rbx], 5 */
        static const uint8_t t[] = { 0x85, 0x03 };                /* test [rbx], eax */
        *field(&uc, 12) = 0x1234F0F0;
        CHECK("and r12d,[mem]", run(&uc, a, 4, 0x0FF0) && dev.writes == 0 && *field(&uc, 12) == 0x00F0);
        CHECK("cmp [mem],5 no write, ZF", run(&uc, c, 3, 5) && dev.writes == 0 && (MMIO_CTX_FLAGS(&uc) & 0x40));
        CHECK("cmp [mem],5 not equal", run(&uc, c, 3, 6) && !(MMIO_CTX_FLAGS(&uc) & 0x40));
        *field(&uc, 0) = 0x10;
        CHECK("test [mem],eax", run(&uc, t, 2, 0x01) && dev.writes == 0 && (MMIO_CTX_FLAGS(&uc) & 0x40));
    }
    /* Not decoded: ADC [rbx], eax (11 03) must return 0. */
    {
        static const uint8_t c[] = { 0x11, 0x03, 0x90, 0x90 };
        CHECK("adc refused", !run(&uc, c, 2, 0));
    }

    if (failures) { printf("%d failure(s)\n", failures); return 1; }
    puts("mmio_decode_x86_64: all checks passed");
    return 0;
}
#endif
