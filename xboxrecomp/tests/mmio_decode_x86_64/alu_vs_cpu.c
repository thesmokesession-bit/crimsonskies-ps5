/* mmio_x86_alu against the host CPU: random operands, every width, ADD/OR/AND/SUB/XOR;
 * result and CF PF AF ZF SF OF must match (AF only for ADD/SUB). x86-64 hosts only.
 *   cc -O1 -w -I../../src/platform alu_vs_cpu.c && ./a.out
 *   cc -O1 -w -U__linux__ -D__PROSPERO__ -Ifbsd_inc -I../../src/platform alu_vs_cpu.c */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include "mmio_decode_x86_64.h"
#define MASK 0x8D5ULL
static uint64_t cpu(int op, int size, uint64_t a, uint64_t b, uint64_t *res)
{
    uint64_t f, r = a;
#define DO(insn, sfx, reg) __asm__ volatile(insn sfx " %2, %0\n pushfq\n popq %1" : "+r"(r), "=r"(f) : reg(b) : "cc")
    switch (size * 10 + op) {
    case 80: { DO("add","q","r"); break; } case 81: { DO("or","q","r"); break; } case 84: { DO("and","q","r"); break; } case 85: { DO("sub","q","r"); break; } case 86: { DO("xor","q","r"); break; }
    default: {
        uint32_t r32 = (uint32_t)a, b32 = (uint32_t)b;
        if (size == 4) {
            switch (op) { case 0: __asm__ volatile("addl %2,%0; pushfq; popq %1":"+r"(r32),"=r"(f):"r"(b32):"cc"); break;
            case 1: __asm__ volatile("orl %2,%0; pushfq; popq %1":"+r"(r32),"=r"(f):"r"(b32):"cc"); break;
            case 4: __asm__ volatile("andl %2,%0; pushfq; popq %1":"+r"(r32),"=r"(f):"r"(b32):"cc"); break;
            case 5: __asm__ volatile("subl %2,%0; pushfq; popq %1":"+r"(r32),"=r"(f):"r"(b32):"cc"); break;
            default: __asm__ volatile("xorl %2,%0; pushfq; popq %1":"+r"(r32),"=r"(f):"r"(b32):"cc"); }
            r = r32;
        } else if (size == 2) {
            uint16_t r16 = (uint16_t)a, b16 = (uint16_t)b;
            switch (op) { case 0: __asm__ volatile("addw %2,%0; pushfq; popq %1":"+r"(r16),"=r"(f):"r"(b16):"cc"); break;
            case 1: __asm__ volatile("orw %2,%0; pushfq; popq %1":"+r"(r16),"=r"(f):"r"(b16):"cc"); break;
            case 4: __asm__ volatile("andw %2,%0; pushfq; popq %1":"+r"(r16),"=r"(f):"r"(b16):"cc"); break;
            case 5: __asm__ volatile("subw %2,%0; pushfq; popq %1":"+r"(r16),"=r"(f):"r"(b16):"cc"); break;
            default: __asm__ volatile("xorw %2,%0; pushfq; popq %1":"+r"(r16),"=r"(f):"r"(b16):"cc"); }
            r = r16;
        } else {
            uint8_t r8 = (uint8_t)a, b8 = (uint8_t)b;
            switch (op) { case 0: __asm__ volatile("addb %2,%0; pushfq; popq %1":"+q"(r8),"=r"(f):"q"(b8):"cc"); break;
            case 1: __asm__ volatile("orb %2,%0; pushfq; popq %1":"+q"(r8),"=r"(f):"q"(b8):"cc"); break;
            case 4: __asm__ volatile("andb %2,%0; pushfq; popq %1":"+q"(r8),"=r"(f):"q"(b8):"cc"); break;
            case 5: __asm__ volatile("subb %2,%0; pushfq; popq %1":"+q"(r8),"=r"(f):"q"(b8):"cc"); break;
            default: __asm__ volatile("xorb %2,%0; pushfq; popq %1":"+q"(r8),"=r"(f):"q"(b8):"cc"); }
            r = r8;
        }
    } }
    *res = r;
    return f;
}
int main(void)
{
    static ucontext_t uc;
    int ops[5] = {0,1,4,5,6}, sizes[4] = {1,2,4,8}, bad = 0;
    long n = 0;
    srand(7);
    for (int it = 0; it < 200000; it++) {
        uint64_t a = ((uint64_t)rand() << 33) ^ ((uint64_t)rand() << 11) ^ rand();
        uint64_t b = ((uint64_t)rand() << 33) ^ ((uint64_t)rand() << 11) ^ rand();
        if (it % 7 == 0) b = a; if (it % 11 == 0) b = -a; if (it % 13 == 0) a = 0x80ULL << (8 * (it % 8));
        for (int i = 0; i < 5; i++) for (int j = 0; j < 4; j++) {
            uint64_t rc, rm, m = sizes[j] == 8 ? ~0ULL : (1ULL << (sizes[j] * 8)) - 1;
            uint64_t fc = cpu(ops[i], sizes[j], a & m, b & m, &rc);
            MMIO_CTX_FLAGS(&uc) = 0;
            rm = mmio_x86_alu(&uc, ops[i], a, b, sizes[j]);
            uint64_t fm = (uint64_t)MMIO_CTX_FLAGS(&uc);
            /* AF is undefined for logic ops on hardware */
            uint64_t cmpmask = (ops[i] == 0 || ops[i] == 5) ? MASK : (MASK & ~0x10ULL);
            n++;
            if ((rc & m) != rm || ((fc ^ fm) & cmpmask)) {
                if (bad++ < 5) printf("MISMATCH op %d size %d a %llx b %llx: cpu r %llx f %llx, model r %llx f %llx\n",
                    ops[i], sizes[j], (unsigned long long)a, (unsigned long long)b, (unsigned long long)rc,
                    (unsigned long long)(fc & MASK), (unsigned long long)rm, (unsigned long long)(fm & MASK));
            }
        }
    }
    printf("alu vs cpu: %ld cases, %d mismatches\n", n, bad);
    return bad != 0;
}
