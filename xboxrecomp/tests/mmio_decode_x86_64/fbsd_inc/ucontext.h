/* Test stand-in for FreeBSD's <ucontext.h> on a Linux build host: the real amd64
 * mcontext_t (x86/ucontext.h, copied from the PS5 SDK sysroot) inside FreeBSD's
 * struct __ucontext (sys/_ucontext.h). Only the test uses this directory. */
#ifndef FBSD_TEST_UCONTEXT_H
#define FBSD_TEST_UCONTEXT_H
#include <stdint.h>
typedef int64_t  __register_t;
typedef uint32_t __uint32_t;
typedef uint16_t __uint16_t;
#ifndef __aligned
#define __aligned(x) __attribute__((aligned(x)))
#endif
#ifndef __amd64__
#define __amd64__ 1
#endif
#include "x86/ucontext.h"
typedef struct __ucontext {
    struct { uint32_t __bits[4]; } uc_sigmask;
    mcontext_t uc_mcontext;
    struct __ucontext *uc_link;
    struct { void *ss_sp; size_t ss_size; int ss_flags; } uc_stack;
    int uc_flags;
    int __spare__[4];
} ucontext_t;
#endif
