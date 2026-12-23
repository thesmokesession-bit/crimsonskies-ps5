/*
 * recomp_regfile.h - the guest register set as one thread-local block
 * (RECOMP_REGFILE; force-included before every source by the title's CMake).
 *
 * With emulated thread-locals (the PS5 SDK's clang) every distinct __thread
 * variable a function touches costs it a call to __emutls_get_address and a
 * libkernel pthread_getspecific: about five per lifted function, 73,322 call
 * sites. One block behind a const accessor makes it one per function (see
 * recomp_regfile below). Same storage, same initial values; the names stay as macros, so
 * lifted and kernel code compile unchanged. Each old declaration is guarded
 * with #ifndef RECOMP_REGFILE. JSRF PS5 port decision D46.
 * ponytail: XMM/MMX are raw bytes cast at the use site (their unions are
 * declared later, in recomp_types.h).
 */
#ifndef RECOMP_REGFILE_H
#define RECOMP_REGFILE_H
#ifdef RECOMP_REGFILE
/* No system header here: it is force-included ahead of every source's own
 * feature macros (_GNU_SOURCE). */

typedef struct RecompRegFile {
    _Alignas(16) unsigned char r_xmm[8][16];
    _Alignas(8) unsigned char r_mm[8][8];
    double   r_fp_stack[8];
    __UINT32_TYPE__ r_eax, r_ecx, r_edx, r_esp, r_ebx, r_esi, r_edi, r_ebp;
    __UINT32_TYPE__ r_fs_base, r_seh_ebp, r_eflags, r_mxcsr;
    int      r_fp_top, r_df, r_fp_cmp;
    __UINT16_TYPE__ r_fp_control_word, r_fp_cc;
} RecompRegFile;

/* Reached through a const function, not a __thread variable: the PS5 clang
 * calls __emutls_get_address for each access of a thread-local and does not
 * merge them (a __thread g_rf took the title from 73,320 to 138,742 call
 * sites, build 3026), but it merges calls of a const function, so a lifted
 * function asks once and keeps the pointer (JSRF D46). */
RecompRegFile *recomp_regfile(void) __attribute__((const, nothrow));
#define g_rf (*recomp_regfile())

#define g_eax             (g_rf.r_eax)
#define g_ecx             (g_rf.r_ecx)
#define g_edx             (g_rf.r_edx)
#define g_esp             (g_rf.r_esp)
#define g_ebx             (g_rf.r_ebx)
#define g_esi             (g_rf.r_esi)
#define g_edi             (g_rf.r_edi)
#define g_ebp             (g_rf.r_ebp)
#define g_fs_base         (g_rf.r_fs_base)
#define g_seh_ebp         (g_rf.r_seh_ebp)
#define g_eflags          (g_rf.r_eflags)
#define g_mxcsr           (g_rf.r_mxcsr)
#define g_fp_top          (g_rf.r_fp_top)
#define g_df              (g_rf.r_df)
#define g_fp_cmp          (g_rf.r_fp_cmp)
#define g_fp_control_word (g_rf.r_fp_control_word)
#define g_fp_cc           (g_rf.r_fp_cc)
#define g_fp_stack        (g_rf.r_fp_stack)
#define g_xmm0 (*(RecompXmm *)(void *)g_rf.r_xmm[0])
#define g_xmm1 (*(RecompXmm *)(void *)g_rf.r_xmm[1])
#define g_xmm2 (*(RecompXmm *)(void *)g_rf.r_xmm[2])
#define g_xmm3 (*(RecompXmm *)(void *)g_rf.r_xmm[3])
#define g_xmm4 (*(RecompXmm *)(void *)g_rf.r_xmm[4])
#define g_xmm5 (*(RecompXmm *)(void *)g_rf.r_xmm[5])
#define g_xmm6 (*(RecompXmm *)(void *)g_rf.r_xmm[6])
#define g_xmm7 (*(RecompXmm *)(void *)g_rf.r_xmm[7])
#define g_mm0 (*(RecompMmx *)(void *)g_rf.r_mm[0])
#define g_mm1 (*(RecompMmx *)(void *)g_rf.r_mm[1])
#define g_mm2 (*(RecompMmx *)(void *)g_rf.r_mm[2])
#define g_mm3 (*(RecompMmx *)(void *)g_rf.r_mm[3])
#define g_mm4 (*(RecompMmx *)(void *)g_rf.r_mm[4])
#define g_mm5 (*(RecompMmx *)(void *)g_rf.r_mm[5])
#define g_mm6 (*(RecompMmx *)(void *)g_rf.r_mm[6])
#define g_mm7 (*(RecompMmx *)(void *)g_rf.r_mm[7])

#endif /* RECOMP_REGFILE */
#endif
