/* Crimson Skies PS5: the guest RAM map (xbox_memory_layout.c) on direct memory.
 *
 * win32_compat.c backs CreateFileMapping with memfd + mmap. On the console every view
 * of a POSIX shared-memory object is charged to the title's small flexible budget
 * (ps5platform/shm.h), and the layout maps 64 MiB of RAM 1 + 28 times (the mirrors),
 * then the contiguous window and its tiled alias. One direct-memory allocation
 * (ps5_shm_create) can be mapped any number of times for nothing, which is what
 * ref-ps5's xboxrecomp.patch does inside win32_compat.c (__PROSPERO__ branches).
 *
 * Here instead, so xboxrecomp stays a plain checkout: link-time --wrap (ps5-vk.cmake)
 * of the calls xbox_memory_layout.c makes. Every other caller falls through to
 * __real_*. Only xbox_memory_layout.c creates mappings (grep, 2026-12-02).
 *   VirtualAlloc(NULL, n, MEM_RESERVE, PAGE_NOACCESS)  the layout's span (base + mirrors):
 *       a platform reserved range. Nothing else reserves at NULL with NOACCESS on POSIX.
 *   VirtualFree(MEM_RELEASE) inside that span  a slice about to get a view: kept reserved
 *       (the view replaces it with PS5_SHM_FIXED). The whole span: released.
 *   CreateFileMapping{A,W}(INVALID_HANDLE_VALUE)  ps5_shm_create, zeroed at first map.
 *   MapViewOfFile{,Ex}, UnmapViewOfFile, CloseHandle  on those handles.
 *
 * ponytail: fixed tables, no lock (the layout maps from one thread at start-up), and a
 * closed mapping's memory is never returned (the layout closes it only at shutdown).
 * RECOMP_EXT_VMA (guest_vmem inside the span) is not handled: it is off by default.
 * UNVERIFIED on the console: whether ps5_shm_map honours a non-FIXED address hint
 * (the contiguous window and tiled aperture sit outside the span). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ps5platform/shm.h>
#include "win32_compat.h"

#define MAX_MAPS  8
#define MAX_VIEWS 64

static struct cs_map { struct ps5_shm shm; size_t size; int used, zeroed; } maps[MAX_MAPS];
static struct { void *base; size_t len; } views[MAX_VIEWS];
static uintptr_t span_lo, span_hi;

LPVOID __real_VirtualAlloc(LPVOID, SIZE_T, DWORD, DWORD);
BOOL   __real_VirtualFree(LPVOID, SIZE_T, DWORD);
HANDLE __real_CreateFileMappingA(HANDLE, LPSECURITY_ATTRIBUTES, DWORD, DWORD, DWORD, LPCSTR);
HANDLE __real_CreateFileMappingW(HANDLE, LPSECURITY_ATTRIBUTES, DWORD, DWORD, DWORD, LPCWSTR);
LPVOID __real_MapViewOfFileEx(HANDLE, DWORD, DWORD, DWORD, SIZE_T, LPVOID);
LPVOID __real_MapViewOfFile(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
BOOL   __real_UnmapViewOfFile(LPCVOID);
BOOL   __real_CloseHandle(HANDLE);

static struct cs_map *ours(HANDLE h)
{
    struct cs_map *m = (struct cs_map *)h;
    return (m >= maps && m < maps + MAX_MAPS && m->used) ? m : NULL;
}

static int in_span(uintptr_t a, size_t n) { return span_hi && a >= span_lo && a + n <= span_hi; }

LPVOID __wrap_VirtualAlloc(LPVOID addr, SIZE_T size, DWORD type, DWORD protect)
{
    void *base;
    if (addr || type != MEM_RESERVE || protect != PAGE_NOACCESS || span_hi)
        return __real_VirtualAlloc(addr, size, type, protect);
    if (ps5_vrange_reserve(size, NULL, 0x10000, &base) != 0) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    span_lo = (uintptr_t)base;
    span_hi = span_lo + size;
    return base;
}

BOOL __wrap_VirtualFree(LPVOID addr, SIZE_T size, DWORD type)
{
    uintptr_t a = (uintptr_t)addr;
    if (!(type & MEM_RELEASE) || !in_span(a, size ? size : 1))
        return __real_VirtualFree(addr, size, type);
    if (a == span_lo && (size == 0 || a + size == span_hi)) {
        size_t whole = span_hi - span_lo;
        span_lo = span_hi = 0;
        return ps5_vrange_release(addr, whole) == 0;
    }
    return TRUE;   /* a slice: stays reserved until a view replaces it */
}

static HANDLE create(DWORD hi, DWORD lo)
{
    size_t size = ((size_t)hi << 32) | lo;
    for (int i = 0; i < MAX_MAPS; i++) {
        if (maps[i].used) continue;
        if (!size || ps5_shm_create(size, &maps[i].shm) != 0) {
            SetLastError(size ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_PARAMETER);
            return NULL;
        }
        maps[i].size = size;
        maps[i].used = 1;
        maps[i].zeroed = 0;
        return (HANDLE)&maps[i];
    }
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
}

HANDLE __wrap_CreateFileMappingA(HANDLE file, LPSECURITY_ATTRIBUTES sa, DWORD protect,
                                 DWORD hi, DWORD lo, LPCSTR name)
{
    if (file != INVALID_HANDLE_VALUE)
        return __real_CreateFileMappingA(file, sa, protect, hi, lo, name);
    return create(hi, lo);
}

HANDLE __wrap_CreateFileMappingW(HANDLE file, LPSECURITY_ATTRIBUTES sa, DWORD protect,
                                 DWORD hi, DWORD lo, LPCWSTR name)
{
    if (file != INVALID_HANDLE_VALUE)
        return __real_CreateFileMappingW(file, sa, protect, hi, lo, name);
    return create(hi, lo);
}

LPVOID __wrap_MapViewOfFileEx(HANDLE h, DWORD access, DWORD off_hi, DWORD off_lo,
                              SIZE_T count, LPVOID addr)
{
    struct cs_map *m = ours(h);
    size_t off = ((size_t)off_hi << 32) | off_lo;
    void *view = NULL;
    int vi;
    if (!m) return __real_MapViewOfFileEx(h, access, off_hi, off_lo, count, addr);
    size_t len = count ? count : m->size - off;
    int fixed = addr && in_span((uintptr_t)addr, len);
    int prot = PS5_SHM_READ | (access != FILE_MAP_READ ? PS5_SHM_WRITE : 0);
    for (vi = 0; vi < MAX_VIEWS && views[vi].base; vi++) {}
    if (vi == MAX_VIEWS ||
        ps5_shm_map(&m->shm, off, len, addr, prot, fixed ? PS5_SHM_FIXED : 0, &view) != 0) {
        SetLastError(addr ? ERROR_INVALID_ADDRESS : ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    if (addr && view != addr) {   /* Win32: a base that cannot be met fails */
        ps5_shm_unmap(view, len, 0);
        SetLastError(ERROR_INVALID_ADDRESS);
        return NULL;
    }
    if (!m->zeroed && off == 0 && len == m->size && (prot & PS5_SHM_WRITE)) {
        memset(view, 0, len);   /* memfd pages were zero; direct memory is not promised to be */
        m->zeroed = 1;
    }
    views[vi].base = view;
    views[vi].len = len;
    return view;
}

LPVOID __wrap_MapViewOfFile(HANDLE h, DWORD access, DWORD off_hi, DWORD off_lo, SIZE_T count)
{
    if (!ours(h)) return __real_MapViewOfFile(h, access, off_hi, off_lo, count);
    return __wrap_MapViewOfFileEx(h, access, off_hi, off_lo, count, NULL);
}

BOOL __wrap_UnmapViewOfFile(LPCVOID base)
{
    for (int i = 0; i < MAX_VIEWS; i++) {
        if (views[i].base != base) continue;
        size_t len = views[i].len;
        views[i].base = NULL;
        return ps5_shm_unmap((void *)base, len,
                             in_span((uintptr_t)base, len) ? PS5_SHM_KEEP_RESERVED : 0) == 0;
    }
    return __real_UnmapViewOfFile(base);
}

BOOL __wrap_CloseHandle(HANDLE h)
{
    struct cs_map *m = ours(h);
    if (!m) return __real_CloseHandle(h);
    return TRUE;   /* ponytail: memory kept (views may outlive the handle, as on Win32) */
}

/* xbox_memory_layout.c's hook for RECOMP_NV2A_W1C: a second, writable view of the NV2A
 * aperture. The aperture is anonymous memory (VirtualAlloc), which cannot be mapped
 * twice, so its contents move into a direct-memory object that is mapped back at base
 * (inside a reservation, where PS5_SHM_FIXED places a view) and once more elsewhere.
 * Called once from the layout's init, before the ack thread exists.
 * ponytail: on failure the aperture is put back as anonymous memory with its contents;
 * a failed step is logged by number. */
void *xbox_PlatformAlias(void *base, size_t size)
{
    struct ps5_shm shm;
    void *alias = NULL, *r = NULL, *view = NULL;
    const int rw = PS5_SHM_READ | PS5_SHM_WRITE;
    int step = 1;

    if (ps5_shm_create(size, &shm) != 0)
        goto out;
    step = 2;
    if (ps5_shm_map(&shm, 0, size, NULL, rw, 0, &alias) != 0) {
        ps5_shm_destroy(&shm);
        goto out;
    }
    memcpy(alias, base, size);
    step = 3;
    if (munmap(base, size) != 0)
        goto undo;
    step = 4;
    if (ps5_vrange_reserve(size, base, 0x10000, &r) != 0 || r != base)
        goto remap;
    step = 5;
    if (ps5_shm_map(&shm, 0, size, base, rw, PS5_SHM_FIXED, &view) == 0 && view == base)
        return alias;
    ps5_vrange_release(base, size);
    r = NULL;
remap:
    if (r)
        ps5_vrange_release(r, size);
    if (mmap(base, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0)
            == base)
        memcpy(base, alias, size);
undo:
    ps5_shm_unmap(alias, size, 0);
    ps5_shm_destroy(&shm);
out:
    fprintf(stderr, "crimsonskies: xbox_PlatformAlias(%p, 0x%zx) failed at step %d\n",
            base, size, step);
    return NULL;
}
