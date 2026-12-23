/* <sys/sysinfo.h> for the PS5 (FreeBSD libc has none). win32_compat.c's
 * GlobalMemoryStatusEx reads it on every non-Apple host; the game only sizes caches
 * from it. Fixed numbers, as ref-ps5's xboxrecomp.patch answers the same call.
 * ponytail: constant 4 GiB total / 2 GiB free; read sceKernelGetDirectMemorySize if a
 * cache ever sizes itself badly. */
#pragma once
struct sysinfo {
    unsigned long totalram, freeram, totalswap, freeswap;
    unsigned int  mem_unit;
};
static inline int sysinfo(struct sysinfo *si)
{
    si->totalram = 4UL << 30; si->freeram = 2UL << 30;
    si->totalswap = si->freeswap = 0; si->mem_unit = 1;
    return 0;
}
