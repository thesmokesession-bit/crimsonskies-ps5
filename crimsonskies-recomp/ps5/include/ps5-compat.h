/* Declarations the console's headers do not carry but the toolkit calls.
 *
 * ps5/ps5-vk.cmake force-includes this file into every translation unit of the build
 * (`-include`). That is the same mechanism ref-jsrf-ps5 uses to put its guest register
 * block in front of every source, and it is here so xboxrecomp stays a plain checkout:
 * src/kernel/kernel_file.c uses FNM_CASEFOLD for NtQueryDirectoryFile's search pattern
 * (it defines _GNU_SOURCE and hopes), and src/platform/win32_compat.c's anon_map_fd()
 * calls memfd_create on every non-Apple host -- that call is what the toolkit's whole
 * Xbox memory mapping is built on (CreateFileMappingA -> ftruncate + mmap).
 *
 * A declaration that repeats the platform's own is legal C as long as the two agree,
 * and the signatures below are the ones Linux and the BSDs use. ps5-posix.c wraps
 * memfd_create (see __wrap_memfd_create there), which is where a console that has no
 * usable memfd is answered from an unlinked file instead.
 *
 * UNVERIFIED: whether the PS5 SDK's headers declare FNM_CASEFOLD or memfd_create, and
 * whether the console's memfd can back a write-through mapping, is not known here.
 */
#ifndef PS5_COMPAT_H
#define PS5_COMPAT_H

#ifdef __cplusplus
extern "C" {
#endif

/* FreeBSD's value, and glibc's: the flag means "ignore case" to both. */
#include <fnmatch.h>
#ifndef FNM_CASEFOLD
#  define FNM_CASEFOLD 0x10
#endif

int memfd_create(const char *name, unsigned int flags);

#ifdef __cplusplus
}
#endif

#endif /* PS5_COMPAT_H */
