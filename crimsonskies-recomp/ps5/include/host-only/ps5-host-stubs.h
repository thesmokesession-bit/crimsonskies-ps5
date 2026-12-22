/* HOST-ONLY SCAFFOLDING: never part of the console build.
 *
 * This header exists so `clang -fsyntax-only` can check the C files in ps5/ on a
 * machine that has no PS5 SDK. It stands in for the two things this host cannot give:
 *
 *   - the console's signal context. The PS5 (like the other BSD-shaped consoles) passes
 *     `ucontext_t` whose `uc_mcontext` is a struct with `mc_rip` / `mc_rsp`. macOS's
 *     `ucontext_t` holds a pointer to a differently shaped register block, and this
 *     host is arm64, so the real member access cannot be parsed here at all.
 *   - the x86 time-stamp-counter builtin, which clang does not define for arm64.
 *
 * ps5-posix.c includes this file only when PS5_HOST_SYNTAX_CHECK is defined (see the
 * guard below and the conditional at the top of ps5-posix.c). The console build never
 * defines that macro: ps5/ps5-vk.cmake compiles with `-include include/ps5-compat.h`
 * and the per-source definitions only, and nothing else in the tree includes this file.
 *
 * Nothing here is a claim about the console's ABI. A host syntax check proves that the
 * C around these two spots is well formed against *some* declaration, and nothing more.
 */
#ifndef PS5_HOST_STUBS_H
#define PS5_HOST_STUBS_H

#ifndef PS5_HOST_SYNTAX_CHECK
#  error "ps5/include/host-only/ps5-host-stubs.h is host-only; do not include it in a console build"
#endif

#include <stdint.h>

/* The two values ps5_fault() reads out of the console's signal context. They return
   zero, which is what the host check needs to keep type-checking the stack scan; the
   host check never runs this code. */
static inline const char* ps5_host_context_rip(const void* context)
{
	(void)context;
	return (const char*)0;
}

static inline void** ps5_host_context_rsp(const void* context)
{
	(void)context;
	return (void**)0;
}

/* `__builtin_ia32_rdtsc()` is x86-only; a host check on arm64 has no equivalent. */
static inline uint64_t ps5_host_rdtsc(void)
{
	return 0;
}

#endif /* PS5_HOST_STUBS_H */
