# Report — PS5 layer for Crimson Skies, adapted from jsrf-ps5

**Nothing in this directory has been compiled for the console or run on one.** There is
no PS5 payload SDK, no `PS5_Vulkan` checkout and no Docker image on the machine this was
written on. The build was not run; `eboot.bin` does not exist. Everything below is
therefore either "this is what the JSRF port does" (cited) or "unverified" (unsaid).

## 1. Files delivered

| Path | Provenance |
|---|---|
| `ps5/build-ps5.sh` | adapted from `ref-jsrf-ps5/build-vk.sh` (MIT) |
| `ps5/ps5-vk.cmake` | adapted from `ref-jsrf-ps5/ps5/ps5-vk.cmake` (MIT) |
| `ps5/link-vk.sh` | adapted from `ref-jsrf-ps5/ps5/link-vk.sh` (MIT); null-import *idea* from `griches/PS5_Burnout3` (GPL) |
| `ps5/ps5-vk-extra.ld` | copied nearly verbatim from `ref-jsrf-ps5/ps5/ps5-vk-extra.ld` (MIT) |
| `ps5/ps5-support.c` | adapted from `ref-jsrf-ps5/ps5/ps5-support.c` (MIT) |
| `ps5/ps5-posix.c` | adapted from `ref-jsrf-ps5/ps5/ps5-posix.c` (MIT) |
| `ps5/ps5-libc.c` | `fnmatch`/`timegm` adapted from `ref-jsrf-ps5/ps5/jsrf_ps5_vk.c` (MIT); `explicit_bzero` written here |
| `ps5/ps5-symbols.map` | written here; policy from `ps5-native-app-boilerplate` (GPL-3.0-or-later) |
| `ps5/ps5-pkg-config` | copied nearly verbatim from `ref-jsrf-ps5/ps5/ps5-pkg-config` (MIT) |
| `ps5/include/ps5-compat.h` | written here |
| `ps5/tools/setup-pacbrew.sh` | adapted from `ref-jsrf-ps5/tools/setup-pacbrew.sh` (MIT) |
| `ps5/tools/make-dirs-txt.sh` | written here |
| `ps5/tools/check-host.sh` | written here; runs the checks in section 4 |
| `ps5/include/host-only/ps5-host-stubs.h` | written here; host-only scaffolding, never in the console build |
| `ps5/README.md` | rewritten |
| `ps5/cmake/ps5-game.cmake` | **deleted** (superseded by `ps5/ps5-vk.cmake`) |
| `ps5/sce_sys/param.json`, `ps5/tools/package.sh` | pre-existing and verified earlier; package.sh's logic unchanged, its comment no longer names other titles' ids |

Each adapted file states its source and licence in its first comment, and lists what was
kept, removed and added.

## 2. Deltas from JSRF

1. **Build shape.** No `src-upstream`, no patch, no separate generator step: the title's
   host entry is this repository's `src/game/main.c` and the generated C comes from
   `./regen.sh`. No glslang (nothing here compiles shaders for the console). No curl
   group; OpenSSL alone. Title id read from `param.json`, and packaging handed to the
   pre-existing `package.sh` rather than to the signing step.
2. **Support sources attached without touching the game's `CMakeLists.txt`.** JSRF lists
   `ps5/*.c` in its top-level `CMakeLists.txt`; here a `cmake_language(DEFER …)` function
   in `ps5-vk.cmake` attaches them to the `crimsonskies` target when it exists. The
   desktop and console builds differ in `ps5/ps5-vk.cmake` alone.
3. **`ps5-posix.c` is smaller and more defensive.** Removed: the SIGUSR2 thread profiler,
   per-thread core logging, `recomp_regfile_stack()` (JSRF engine layout), pipe/socket
   diagnostics (0 call sites in this toolkit) and the `printf` filter (its reason was
   JSRF's OpenGL SDK). Added: a null check on every `__real_*`, because JSRF records that
   RADV's recipe leaves `__real_opendir` at address 0; and `memfd_create`, because this
   toolkit's Xbox memory is a file mapping.
4. **`ps5-libc.c`** defines `fnmatch`, `timegm` and `explicit_bzero`, the three this
   toolkit calls that a console libc may not export (a null import of `fnmatch` was
   JSRF's first console crash of that class).
5. **`include/ps5-compat.h`**, force-included, adds `memfd_create` and `FNM_CASEFOLD`
   where the SDK's headers may lack them, so `xboxrecomp` stays an unpatched checkout.
6. **Console paths and environment live in `ps5-support.c`** (`CRIMSONSKIES_DIR`,
   `CRIMSONSKIES_SAVE`, `TMPDIR`, and a `/data` vs title-folder choice), because
   `main.c` reads them and this directory may not edit `main.c`. JSRF does this in its
   own title main.
7. **`dirs.txt` generated at build time** (`tools/make-dirs-txt.sh`), since we have no
   first-run disc import to write it during.
8. **The process is ended with SIGKILL from the last `atexit` handler** (the paid-for
   SIGSYS trap). JSRF gets the same effect by `_exit()`ing from its main.

## 3. The three things most likely to break first on the console

### 1. There is no renderer for this console in this toolkit — expect a black screen, not a crash

`grep -ril vulkan` over `xboxrecomp` returns nothing. Its POSIX D3D8 device is OpenGL 3.3
through SDL2 + libepoxy (`src/d3d/d3d8_gl.c`, `src/d3d/CMakeLists.txt`), and its present
path is an SDL window (`src/video/fb_present_sdl.c`). On the PS5 there is no OpenGL and
no SDL video driver. So the guest will get no D3D device (or one whose window never
appears), and the title will run guest code with nothing on screen. Linking RADV — which
`link-vk.sh` does — buys the SDK fork's C library, platform layer and CRT, not a Vulkan
device. JSRF had to write one (`src/nv2a_vk/nv2a_vk.c`, in its patch); that work is the
prerequisite for a picture here, and it belongs in the toolkit, not in `ps5/`.

**How it will look:** the log shows the boot sequence through `xbox_MemoryLayoutInit`,
then D3D device creation fails or the flip never happens. **Check:** `fb_present_sdl.c`'s
`SDL_CreateWindow`/`SDL_Init` return, and the D3D8 device pointer the guest reads at
`0x00210BE8`.

### 2. The guest's memory mapping: `memfd_create` and 28 fixed-address views

The Xbox memory model is not a plain `malloc`. `xbox_MemoryLayoutInit` makes a file
mapping (`CreateFileMappingA` → `anon_map_fd` → `memfd_create`), `ftruncate`s it to the
guest's RAM, and maps views at computed host addresses with `MAP_FIXED_NOREPLACE` — 64 MiB
of RAM plus its 28 wrap mirrors, the `0x80000000` window and the tiled aperture. Three
paid-for console facts meet here: a memfd's `read`/`pwrite` do not reach it (mapping is
fine, which is all this uses), buffers above 16 MiB fail unless they are mapped low, and
`MAP_FIXED_NOREPLACE` is a Linux spelling that may not exist, leaving plain `MAP_FIXED`,
which silently unmaps whatever was there. If the base view cannot be mapped, the init
returns FALSE and the title stops with `xbox_MemoryLayoutInit: failed to map base view`.
If a *mirror* is mapped over something live, the failure appears a moment later somewhere
unrelated.

`ps5-posix.c` wraps `memfd_create` (real call first, then POSIX `shm`, then an unlinked
file) and logs which one answered. That is the only part of this this layer can control;
the fixed-address mapping is the toolkit's.

**How it will look:** `crimsonskies.log` names the `memfd_create` path on the first
mapping; `failed to map base view` is the hard stop. **Check:** that the chosen path is
the console's own memfd and that the guest's 64 MiB is mapped.

### 3. Thread-locals (crash before `main`) and 64 KiB thread stacks

First on the developer's list: *"crash before main because emulated thread-locals allocate through
malloc (use a pthread key)"*. This toolkit leans on `__thread` harder than most — the
whole Xbox register file is one thread-local block (`src/platform/recomp_regfile.h`,
spelled out again by `main.c` for `g_eax .. g_fs_base`) — and `ps5-posix.c` adds its own
`__thread t_stack_top`. If the SDK's toolchain emulates TLS with an allocating helper,
the title dies before `main` and nothing in `ps5/` can catch it. The first thing to try is
a static TLS model; `ps5-vk.cmake` documents `-ftls-model=initial-exec` in place and
leaves it off, because whether the console's loader reserves a static TLS block for a
title is exactly the unknown that decides it.

The same section of the toolkit is the other half of this risk: `win32_compat.c` asks for
**64 KiB** stacks when it asks at all. A lifted guest routine on 64 KiB is a stack
overflow waiting for its first deep call. `ps5-posix.c` raises every thread to 2 MiB and
gives each its own signal stack, so the overflow (if it comes) is at least reportable.

**How it will look:** for TLS, no `crimsonskies: log opened` line at all, or a fault
before it. For stacks, `signal 11 ... rsp` near a thread's stack limit in the log.

**Next in line, if those three are survived:** before anything on the console can be
observed the title has to link and package. Two assumptions sit there: `ps5-posix.c`
calls `__real_fflush`, which only exists if RADV's recipe passes `--wrap=fflush`; and
`package.sh` refuses an `eboot.bin` that is not ELF, which is only true if
`ps5-native-tool self --sign` leaves the header in place. Then the 200 ms `fflush` rate
limit and the log buffer are undone by `main.c`'s `setvbuf(_IONBF)` (README, follow-ups —
the known GPU submit-lock stall); `backtrace()` may not exist in the console's libc;
`sysconf` and `statvfs` have no shim here and are used by the toolkit; and the build
itself may stop at `pkg_check_modules(EPOXY REQUIRED epoxy)`.

## 4. What was checked without an SDK / what remains unverifiable

Host: macOS 27.0.0 arm64 (Apple clang 21.0.0), CMake 4.4.4, bash 3.2.57 (`/bin/bash`).
There is no PS5 SDK, no RADV checkout and no Docker image here, so **nothing was
compiled, linked or run for the console, and no `eboot.bin` exists.**
`ps5/tools/check-host.sh` runs items 1-5 below; on this machine it exits 0.

1. **Shell.** `bash -n` under `/bin/bash` 3.2.57 on every script, and the scripts are
   executable. Fixed: `link-vk.sh` expanded possibly-empty arrays
   (`"${radv_linker_script[@]}"`, `"${radv_link_flags[@]}"`,
   `"${radv_link_inputs[@]}"`) under `set -u`, which aborts bash 3.2 with "unbound
   variable" (reproduced in two lines); it now uses `${a[@]+"${a[@]}"}` and fails early
   with a clear message if the `--wrap` flags are missing. `setup-pacbrew.sh` called
   `sha256sum --check`, which macOS's `/sbin/sha256sum` does not support; it now uses
   `shasum -a 256 -c` where available and GNU `sha256sum` otherwise.
2. **C on the host.** `clang -fsyntax-only -std=gnu11 -Wall -Wextra -Werror` with the
   exact `-Dpthread_create=ps5_pthread_create -Dfflush=ps5_fflush` and
   `-include include/ps5-compat.h` ps5-vk.cmake applies: `ps5-libc.c`,
   `ps5-support.c`, `ps5-posix.c` — zero warnings. The two spots macOS cannot parse are
   behind `PS5_HOST_SYNTAX_CHECK` (never defined by ps5-vk.cmake) and answered by
   `include/host-only/ps5-host-stubs.h`: the console's `uc_mcontext.mc_rip`/`mc_rsp`
   and `__builtin_ia32_rdtsc`. Those four console lines are the same text JSRF's port
   compiles; they are **not** re-parsed here. Under a stricter sweep the only warnings
   are `-Wmissing-prototypes` on the `__wrap_*` entry points (they must have external
   linkage; `ps5_fault` is the other one) and one deliberate `const`-drop returning
   `/app0` from `getenv` (whose signature is `char *`). Not fixed.
3. **`--wrap` cross-check.** All 24 `--wrap=` entries in ps5-vk.cmake have a `__wrap_`
   definition, and every `__wrap_` definition has an entry except `__wrap_fflush` and
   `__wrap_pthread_create`: those are defined as `ps5_fflush`/`ps5_pthread_create`, which
   every source calls through ps5-vk.cmake's compile definitions and which hand on to
   the platform layer's wraps. Every `__real_*` used is resolved by a wrap entry except
   `__real_fflush` and `__real_pthread_create`, for that same reason.
4. **CMake, parsed by CMake.** A scratch project configured with the real
   `ps5-vk.cmake` as `CMAKE_PROJECT_INCLUDE_BEFORE`, CMake 4.4.4 and host clang (with
   `CMAKE_C_COMPILER_WORKS=1`, because macOS `ld` rejects the wrap flags):
   `flags.make` carries both `-D` renames, `-fno-omit-frame-pointer` and the
   `SHELL:-include .../include/ps5-compat.h`; `link.txt` invokes `bash link-vk.sh`,
   carries the wraps (once from `CMAKE_EXE_LINKER_FLAGS`, once from the new
   `target_link_options`) and attaches the three support sources. A subdirectory
   target's `<TARGET>` expands to `../crimsonskies` with the link run from
   `build/src/game`, so link-vk.sh writes `build-ps5/crimsonskies` — the path
   build-ps5.sh converts. It also showed `find_package(Threads REQUIRED)` succeeding
   with every try_compile deliberately broken: ps5-vk.cmake now presets
   `CMAKE_HAVE_LIBC_PTHREAD`, which is the variable modern FindThreads consults; the
   older `CMAKE_HAVE_THREADS_LIBRARY` it already set is ignored by CMake 4. The SDK
   toolchain, `prospero-lld` and the RADV recipe were not exercised.
5. **Title id.** `sce_sys/param.json` is `PPSA53021`, and every literal `PPSA#####` in
   the directory is that id (README, ps5-posix.c paths, ps5-support.c paths,
   package.sh). The JSRF id was removed from README and the other titles' ids from
   package.sh's comment. `contentId` `UP9000-PPSA53021_00-CRIMSONSKIESPS50` has the
   16-character tail package.sh checks.
6. **Packaging path.** build-ps5.sh signs to `build-ps5/eboot.bin`, passes exactly that
   file to `tools/package.sh`, and now checks both that the file exists after signing
   and that `dist/PPSA53021/eboot.bin` exists after packaging. Run in a scratch tree
   with a fake ELF eboot, a fake libc.prx and a disc tree, package.sh wrote only
   `out/PPSA53021/...` and copied eboot.bin byte-identically. The only write outside
   build/dist is `setup-pacbrew.sh`'s `.deps/` cache (documented).
7. **`dirs.txt`.** make-dirs-txt.sh on a synthetic dump (nested folders, a space in a
   name, an empty folder) and on an empty dump: `parent<TAB>name<TAB>type` lines plus
   the root line, which is what `listing_from_manifest()` parses.
8. **fnmatch/timegm.** Differential test against the host libc. The curated matrix
   (classes, ranges, negation, escapes, FNM_PATHNAME/PERIOD/NOESCAPE/CASEFOLD) is 0
   mismatches after two real fixes — POSIX character classes (`[[:alpha:]]` was not
   implemented at all) and an escaped leading period (`\.` under `FNM_PERIOD` was
   refused). `timegm` matched the host for every day from 1969 to 2101 plus out-of-range
   months and days. 300,000 random pattern/string pairs leave **3** mismatches, all in
   inputs no folder-search pattern uses: two malformed bracket expressions
   (`[[[://-]]`, `[b\]-*]`) and a bracket containing `/` under FNM_PATHNAME
   (`*[*/a/]?`, which Darwin rejects whole). Collating and equivalence symbols
   (`[[.ch.]]`, `[[=a=]]`) are not implemented, and a trailing lone `\` differs
   (Darwin returns its nonstandard 2).
9. **ps5-pkg-config** with a fake `pkg-config` on PATH: PACBREW is required and the
   sysroot/libdir/path are composed as intended.

### What remains unverifiable here

- **The console compile.** No PS5 SDK header was read. Unknown whether its libc has
  `d_namlen`/`d_type`/`__uint8_t`/`__uint16_t`/`MAXNAMLEN` (all BSD, and the console is
  FreeBSD-derived, which is why they are expected), the exact `ucontext_t` layout,
  `SIGSYS`, `sigaltstack`, `shm_open`, and whether the SDK's declarations of
  `sceKernelGetTscFrequency`, `sceKernelAvailableFlexibleMemorySize`,
  `sceKernelConfiguredFlexibleMemorySize`, `sceKernelGetDirectMemorySize`,
  `sceKernelAvailableDirectMemorySize` and `sceKernelDebugOutText` match the local
  prototypes (they are declared here, not included).
- **The platform-layer wraps.** `ps5-posix.c` calls `__real_fflush`; that symbol exists
  only if the link passes `--wrap=fflush`, which link-vk.sh does not add — RADV's
  `radv-link.sh` (not on this machine) is believed to. If it does not: an undefined
  `__real_fflush` at link. `__real_pthread_create` is aliased to the libc name, so
  without the recipe's `--wrap=pthread_create` the title links but loses the platform's
  thread stacks.
- **The link recipe and converter.** `radv-link.sh`'s function/array names, the RADV
  archive, the AGC stub sources, `prospero-lld`'s acceptance of
  `--version-script`/`--exclude-libs`/the extra linker script, and `ps5-native-tool`'s
  `link`/`self --sign` flags are unread or unrun. package.sh requires the signed
  `eboot.bin` to still begin with `\x7fELF`; whether `self --sign --magic 0x1D3D154F`
  leaves it an ELF is unknown.
- **Runtime facts** the comments cite from JSRF: a title's `opendir` is refused while
  `stat` works, `lstat` answers EPERM, the console's `memfd_create` is mapping-only,
  `/dev/crypto` upsets OpenSSL, the console's TLS is emulated through an allocating
  helper, and stderr writes into the title folder hold the GPU submit lock. None was
  re-measured.
- **Whether the title runs.** No eboot, no ELF, no signed binary and no console run
  exist. check-host.sh passing is a syntax/consistency statement about host headers; it
  is not a build, and it says nothing about the console's ABI or behaviour.
