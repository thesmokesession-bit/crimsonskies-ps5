# PS5 layer — adapted from the JSRF port, **unverified**

Status: **nothing in this directory has been compiled or run for the console.** The
machine this was written on has no PS5 payload SDK, no `PS5_Vulkan` checkout and no
Docker image, so no console build was configured and no `eboot.bin` exists. What is here is an
adaptation of a stack that *does* run titles on the console —
[Marice/jsrf-ps5](https://github.com/Marice/jsrf-ps5), JSRF Unleashed (its own title,
with its own id), built on the same xboxrecomp toolkit — retargeted at this title. Every claim below that
is not "this is what the JSRF port does" is marked **unverified**, and the three places
most likely to break first are in [REPORT.md](REPORT.md).

Read this first, because it sets the expectation for everything else:

> **The renderer gap.** This toolkit has no Vulkan device. Its POSIX D3D8 is OpenGL 3.3
> through SDL2 + libepoxy (`xboxrecomp/src/d3d/d3d8_gl.c`), and its present path is an
> SDL window (`src/video/fb_present_sdl.c`); `grep -ril vulkan xboxrecomp` finds nothing.
> JSRF had to *write* a Vulkan renderer (`src/nv2a_vk/nv2a_vk.c`, in its patch) before
> its PS5 build could draw. Linking RADV here — which `ps5/link-vk.sh` does, because the
> SDK fork's C library, platform layer and CRT come with it — gives the title a working
> C runtime on the console, not a picture. Until `xbox_d3d8` gains a RADV-backed device
> (or the toolkit's pushbuffer executor is pointed at one), the console build should be
> expected to boot, run guest code, and draw nothing.

## Files

| File | What it is | Provenance |
|---|---|---|
| `build-ps5.sh` | Build driver: toolchain + include + Docker engine tool, then link, sign, package | adapted from `build-vk.sh` |
| `ps5-vk.cmake` | The project include that switches the build to PS5 (PACBREW, SDL2, wraps, link rule, support sources) | adapted from `ps5/ps5-vk.cmake` |
| `link-vk.sh` | The link recipe: RADV archive, SDK platform layer, CRT, AGC stubs | adapted from `ps5/link-vk.sh` |
| `ps5-vk-extra.ld` | `etext` for the fault reporter's stack scan | copied nearly verbatim |
| `ps5-support.c` | The log file, the console's environment, direct-memory report, the process's end | adapted from `ps5/ps5-support.c` |
| `ps5-posix.c` | Wrapped libc: environment, working directory, folder listings, fault reports, thread stacks, fflush, memfd | adapted from `ps5/ps5-posix.c` |
| `ps5-libc.c` | `fnmatch`, `timegm`, `explicit_bzero` for a libc that may lack them | adapted from `jsrf_ps5_vk.c` |
| `ps5-symbols.map` | Version script: everything local | written here; policy from the boilerplate |
| `ps5-pkg-config` | pkg-config that finds PacBrew's packages | copied nearly verbatim |
| `include/ps5-compat.h` | `memfd_create`, `FNM_CASEFOLD` for headers that may lack them; force-included | written here |
| `include/host-only/ps5-host-stubs.h` | Stand-ins for the console's signal context and x86 TSC so the C can be syntax-checked here; **never** in the console build | written here |
| `tools/setup-pacbrew.sh` | Fetches the pinned PacBrew sysroot | adapted from `tools/setup-pacbrew.sh` |
| `tools/make-dirs-txt.sh` | Writes `dirs.txt`, the folder listing the opendir fallback reads | written here (JSRF writes its own during disc import) |
| `tools/check-host.sh` | Runs the host-only checks in REPORT.md §4 | written here |
| `tools/package.sh` | Assembles the title folder (title id from `param.json`, layout checks) | **pre-existing, verified on a desktop** |
| `sce_sys/param.json` | Title metadata, `PPSA53021` | **pre-existing, verified** |

Where a file is a close copy it says so in its first comment and credits
`github.com/Marice/jsrf-ps5` (MIT, Copyright (c) 2026 Marice Lamain). `ps5-symbols.map`
is written fresh (a version script with `local: *;` is the whole idea) and credits the
boilerplate that states the policy. `link-vk.sh` took the idea of its null-import check
from `griches/PS5_Burnout3` (GPL-3.0 as built); no text from it is used.

`ps5/cmake/ps5-game.cmake` is **deleted**. It was written against Burnout3's integration
(`CMAKE_PROJECT_<name>_INCLUDE`, a `ps5_platform` archive, SDL2 and glslang built as
subprojects) and the JSRF approach does not use any of that. The equivalent is
`ps5-vk.cmake`, which `build-ps5.sh` passes as `CMAKE_PROJECT_INCLUDE_BEFORE`.

## What changed from JSRF

The short version; the reasoning for each is in the file's own header.

Build shape:

- **No `src-upstream`, no patch, no generator step.** This repository *is* the game
  source: `src/game/main.c` plus `src/game/recomp/gen/`, which `./regen.sh` produces from
  the user's own `default.xbe`. `build-ps5.sh` refuses to run without it.
- **The title id is read from `ps5/sce_sys/param.json`**, not hard-coded in four places.
  `package.sh` already did that; the driver does too.
- **Packaging goes through the existing `ps5/tools/package.sh`** instead of the signing
  step also laying out `sce_sys/`, `sce_module/` and `dump/`. That script was verified on
  a desktop machine (layout, ELF check, metadata check, disc copy) and is unchanged.
- **No glslang.** JSRF builds glslang for the console because its Vulkan renderer
  compiles shaders at run time. Nothing in this build does — see the renderer gap. When
  a Vulkan device lands, glslang belongs in `link-vk.sh` where JSRF has it.
- **No curl group.** JSRF links `libcurl`, `libpsl`, `libzstd`, `libssl`, `libcrypto`;
  this toolkit needs OpenSSL alone (`xbox_kernel` → `OpenSSL::Crypto`).

Platform layer:

- **`ps5-posix.c` is one file, and smaller**: the thread profiler (SIGUSR2 sampling), the
  per-thread core-affinity logging, `recomp_regfile_stack()` (JSRF's engine layout), the
  pipe/socket diagnostics and the `printf` filter are gone. The toolkit opens no socket
  (0 call sites), its boot log is worth keeping, and its diagnostics go to the log
  through the dup2 in `ps5-support.c`.
- **Every `__real_*` is null-checked.** JSRF records that under RADV's recipe the
  recipe's own `--wrap` names left `__real_opendir` at address 0 and a call jumped there.
  Guarding costs a branch and turns that into the manifest fallback.
- **Smaller hardening in `ps5-posix.c`.** The caller's `pthread_attr_t` is copied
  rather than written through a cast-away `const`; an environment entry is never stored
  with a NULL name (a failed `strndup` used to leave one, and the next `getenv` would
  `strlen(NULL)`); `opendir(NULL)` and `opendir("")` are refused before the real call;
  and `shm_open`/`shm_unlink` are weak, like `memfd_create`, so a console libc without
  them falls through to the unlinked-file path instead of failing the link.
- **`memfd_create` is wrapped** (`ps5-posix.c`). The toolkit's Xbox memory mapping is a
  file mapping — `CreateFileMappingA` → `memfd_create` + `ftruncate` + `mmap` — so one
  call decides whether the title maps its 64 MiB Xbox at all. The console's memfd is
  reported to be shared memory that `read`/`pwrite` do not reach; this use only maps it,
  so the real call is tried first and POSIX `shm`, then an unlinked file, are fallbacks.
- **`dirs.txt` is written at build time** by `tools/make-dirs-txt.sh`, because we have no
  first-run disc import to write it during (JSRF unpacks an ISO on first start; we copy
  the disc tree in, or the user FPTs it).
- **The console's environment and folders are set here**, in `ps5-support.c`
  (`CRIMSONSKIES_DIR`, `CRIMSONSKIES_SAVE`, `TMPDIR`), because this title's host entry is
  `src/game/main.c` and `main.c` reads those variables but cannot be edited from this
  directory. JSRF does the same job in its own title main. When `main.c` is next touched,
  that block belongs there.
- **The process ends with SIGKILL from the last `atexit` handler**, which skips the
  teardown that ends a title in SIGSYS. `PS5_NO_HARD_EXIT=1` turns it off. JSRF gets the
  same effect by `_exit()`ing from its own main.
- **`ps5-libc.c` is new**: `fnmatch` (the toolkit's folder-pattern search — a null import
  at run time was JSRF's first console crash of that kind), `timegm` and `explicit_bzero`
  (both called from `win32_compat.c`).
- **`include/ps5-compat.h` is new**: a force-include, the mechanism JSRF uses for its
  register-file header, so `xboxrecomp` stays a plain checkout.
- **`ps5-vk.cmake` attaches the support sources with a deferred function** instead of
  asking the top-level `CMakeLists.txt` to list them. That keeps `CMakeLists.txt` and
  `src/game/CMakeLists.txt` untouched by the console build: the two platforms differ in
  `ps5/ps5-vk.cmake` alone.

## Building

The build needs **Linux x86-64** (WSL2 is what the reference uses): the SDK's compiler
is a Linux binary, and the engine tool runs in a Docker image. It is not turnkey.

What must exist before `build-ps5.sh` is useful:

1. A `PS5_Vulkan` / rush2-ps5 checkout with Mihawk's RADV port, built as that project
   describes. `RADV_ROOT` points at it. These four things come out of it:
   `.deps/native/ps5-payload-sdk/toolchain/prospero.cmake`,
   `.deps/native/ps5-payload-sdk/bin/prospero-lld`,
   `build/host/ps5-native-tool`, `runtime/libc.prx` and `tools/radv-link.sh`.
2. Docker with the image `rush2-ps5-build` (that checkout's build image), for the
   converter. The compile runs on the host, the conversion in the image.
3. PacBrew. `tools/setup-pacbrew.sh` fetches the pinned release (`v0.40.2`, checked by
   hash) into `.deps/pacbrew` on first use, or reuses a copy from a sibling checkout.
   The RADV link recipe needs the SDK's platform layer, and the toolkit needs OpenSSL,
   SDL2 and — see below — libepoxy from that sysroot.
4. The recompiled C: `./regen.sh` (from this repository's root), with the user's own
   `game/default.xbe` in place.
5. `ps5/sce_sys/icon0.png`. It is **not in the tree**; every title folder on the console
   has one, and the build warns when it is missing rather than inventing artwork.

Then:

```sh
cd crimsonskies-recomp
./regen.sh                                    # once, and after toolkit/codegen changes
./ps5/build-ps5.sh                            # build, link, sign, package
```

Useful knobs:

```sh
RADV_ROOT=/path/to/PS5_Vulkan ./ps5/build-ps5.sh   # where the RADV checkout is
DISC_DIR=../disc ./ps5/build-ps5.sh                # copy the disc tree into dump/
JOBS=4 ./ps5/build-ps5.sh                          # generated C is 1.3M lines; -j$(nproc)
                                                   # swaps on a small machine
PS5_BUILD_DIR=/tmp/cs-ps5 ./ps5/build-ps5.sh       # build tree elsewhere
```

What runs, in order:

1. `cmake` configures this repository with the SDK's `prospero.cmake` toolchain and
   `ps5/ps5-vk.cmake` as `CMAKE_PROJECT_INCLUDE_BEFORE` (it runs inside `project()`,
   before any target), plus `ps5/ps5-pkg-config` and PacBrew on the prefix path.
2. `cmake --build` compiles the title with the SDK compiler. `ps5-vk.cmake` attaches
   `ps5-posix.c`, `ps5-support.c` and `ps5-libc.c`, and replaces CMake's link command
   with `ps5/link-vk.sh`.
3. `ps5/link-vk.sh` compiles the SDK fork's CRT, builds the two AGC stubs, sources
   RADV's `tools/radv-link.sh` and links. Output: `build-ps5/crimsonskies` (unsigned ELF).
4. `ps5-native-tool link` converts the ELF against the SDK's module stubs; `self --sign`
   signs it into `build-ps5/eboot.bin` (`--magic 0x1D3D154F`, `--module-sdk 0x02000009`,
   `--companion-sdk 0x08050001` — the values JSRF's title uses).
5. `ps5/tools/package.sh` assembles `dist/PPSA53021/`: `eboot.bin`, `sce_sys/param.json`,
   `sce_sys/icon0.png` (if present), `sce_module/libc.prx` (from RADV's `runtime/`),
   `dump/` (the user's disc tree, if `DISC_DIR` was given), and then
   `tools/make-dirs-txt.sh` writes `dirs.txt` from `dump/`.

**Expected first failure in this step, on a fresh checkout:** configure stops at
`xbox_d3d8`'s `pkg_check_modules(EPOXY REQUIRED epoxy)` if PacBrew's sysroot has no
libepoxy. That is the toolkit's OpenGL path asking for its GL loader, not something this
layer can supply. Two ways out: a PacBrew port of epoxy, or a toolkit change
(`xbox_d3d8`'s POSIX branch is the file, and it needs a RADV device eventually anyway).

## Deploying

The title folder is `dist/PPSA53021`. Copy it to `/data/homebrew/` on the console
(ShadowMountPlus registers it, the way it does for Frequency, Rush 2 and JSRF) and start
it from the home screen.

| Path on the console | What it holds |
|---|---|
| `/data/homebrew/PPSA53021/` | The title folder, as built |
| `/data/homebrew/PPSA53021/dump/` | The game's files (the user's own disc tree) |
| `/data/homebrew/PPSA53021/crimsonskies.log` | The log of the last start |
| `/data/homebrew/PPSA53021/dirs.txt` | The folder listing the opendir fallback reads |
| `/data/crimsonskies-ps5/save/` | Saves, if `/data` is writable (they then survive a title update) |

Two things about that layout:

- `dirs.txt` is a snapshot. If files are added to or removed from `dump/` on the console,
  either re-run `tools/make-dirs-txt.sh` on it or delete `dirs.txt`: a stale listing
  answers a listing, and a wrong answer is worse than the empty one you get without it.
- The game's files are read from `/app0/dump` first and `/data/crimsonskies-ps5/game`
  second (see `choose_game_dir` in `ps5-support.c`), so a player who moves the 4 GB tree
  out of the title folder keeps it across a title update. `PS5_GAME_DIR` overrides both.

The log is the first place to look when nothing happens: `crimsonskies.log` in the title
folder, `stderr` and `stdout` both pointed at it, plus `klog:` lines echoed from the
system. `ps5upload`'s kernel log (`/api/ps5/klog`) is the other half.

## What cannot be verified here, and what to check in what order

Nothing below was run. In the order that costs least to check first:

1. **Configure against the SDK.** One `cmake` run flushes out every path assumption:
   PacBrew's layout, epoxy, `find_package(OpenSSL)`, `find_package(Threads)`, and whether
   `ps5-vk.cmake`'s `add_compile_options` / deferred wiring are legal where they run.
2. **`link-vk.sh`'s assumptions about RADV's recipe.** It sources
   `$RADV_ROOT/tools/radv-link.sh` and uses `radv_link_recipe`, `radv_link_flags`,
   `radv_linker_script` and `radv_link_inputs` — JSRF's names. If that script differs in
   this RADV checkout, the link fails with "command not found" or a missing array, which
   is cheap to see. The same run answers whether `__real_fflush`, `__real_pthread_create`
   and `__real_memfd_create` exist (RADV's own wraps) or are null.
3. **Whether the wrapped names collide with RADV's own.** JSRF's note says a name is
   wrapped once and lists the symbols its recipe binds. `ps5-vk.cmake`'s `PS5_WRAPS` is
   JSRF's list for this recipe, minus what is not used here; a "multiply defined" or an
   unresolved `__real_*` is the signal to drop that name.
4. **Whether `fnmatch`, `timegm` and `explicit_bzero` were needed at all.** They are
   defined here either way; `ps5-libc.c`'s definitions win over the console's. If the
   title behaves oddly in a folder search, this file is the first suspect.
5. **Whether the guest's 64 MiB mapping is made.** `crimsonskies.log` says which
   `memfd_create` path was used on the first mapping; `xbox_MemoryLayoutInit: failed to
   map base view` is the failure to look for. See REPORT.md, risk 2.
6. **Nothing about the picture.** There is no renderer for this console in this toolkit —
   see the note at the top. That is not a bug in this directory and it is not something
   this directory can fix.

## Checked here, on this machine

Everything runnable without a PS5 SDK is now in one place:

```sh
ps5/tools/check-host.sh
```

It runs `bash -n` on every script under macOS's bash 3.2, `clang -fsyntax-only
-Wall -Wextra -Werror` on the three C files with the exact definitions `ps5-vk.cmake`
gives them, the `--wrap` / `__wrap_` / `__real_` cross-check, and the title-id check. It
exits 0 here; what that does and does not prove is spelled out in
[REPORT.md](REPORT.md) §4. In particular, the console's `ucontext` and TSC lines are
behind `PS5_HOST_SYNTAX_CHECK` and answered by `include/host-only/ps5-host-stubs.h`; only
the console toolchain compiles them.

Also run here, with no SDK:

- `tools/make-dirs-txt.sh` on a synthetic `dump/` tree (nested folders, a space in a
  name, an empty folder) and on an empty one; its lines match the reader in
  `ps5-posix.c` (`listing_from_manifest`).
- `tools/package.sh` with a fake ELF eboot, a fake `libc.prx` and a disc tree, through
  the same arguments `build-ps5.sh` passes: it wrote only `out/PPSA53021/` and copied
  `eboot.bin` byte-identically. `build-ps5.sh` now also asserts that `eboot.bin` exists
  after signing and in the title folder after packaging.
- `ps5-pkg-config` with a fake `pkg-config` on PATH, to check the environment it builds.
- the real `ps5-vk.cmake` as `CMAKE_PROJECT_INCLUDE_BEFORE` in a scratch project with the
  host's CMake 4.4.4 and clang: `flags.make` shows the `-D` renames,
  `-fno-omit-frame-pointer` and the `SHELL:-include`, and `link.txt` shows the custom
  link rule, the three support sources and the wrap flags. The configure needed
  `CMAKE_C_COMPILER_WORKS=1`, because CMake's compiler check links and macOS's `ld`
  rejects `-Wl,--wrap=`. The same configure proved `find_package(Threads REQUIRED)`
  succeeds with every try_compile broken: ps5-vk.cmake presets
  `CMAKE_HAVE_LIBC_PTHREAD` (the switch FindThreads actually reads; the older
  `CMAKE_HAVE_THREADS_LIBRARY` is ignored by current CMake).
- `ps5-libc.c`'s `fnmatch`/`timegm` against the host libc: the curated matrix is 0
  mismatches after fixing character classes and escaped leading periods, and `timegm`
  matched for every day 1969-2101 plus out-of-range fields. 300,000 random
  pattern/string pairs leave 3 mismatches, all malformed-bracket or
  bracket-containing-slash cases, listed in REPORT.md §4.

`ps5/tools/package.sh` and `ps5/sce_sys/param.json` were verified earlier, as their own
notes say. package.sh's logic is unchanged here; only its comment lost other titles' ids.

## Follow-ups outside this directory

These are needed and are not in `ps5/`, so they are listed rather than done:

1. **`src/game/main.c` calls `setvbuf(stdout, NULL, _IONBF, 0)` and
   `setvbuf(stderr, NULL, _IONBF, 0)`** at the top of `run()`. That undoes the platform
   log's buffering: every `fprintf` becomes its own small write into the title folder,
   which on this console is the paid-for "stderr write holds the GPU submit lock" stall.
   Gate both on `#ifndef __PROSPERO__`, or drop them and let the log buffer.
2. **`src/game/main.c` installs its own `SIGSEGV`/`SIGBUS` handler**, which replaces
   `ps5-posix.c`'s. It has to, because it decodes the toolkit's trapped MMIO — but it
   should call `ps5_fault(sig, si, uc)` when `xbox_PosixMmioFault()` declines, so the
   console's crash report is the one JSRF tuned (rip, faulting address, code addresses in
   the title's range, log flushed).
3. **`src/game/main.c` uses `backtrace()`** (from `<execinfo.h>`) in both fault paths. If
   the console's libc has no `backtrace`, that is a link error, and the fix is a
   frame-pointer walk (the build keeps frame pointers) rather than a new dependency.
4. **`.gitignore`** ignores `*.map` (that file is `ps5/ps5-symbols.map`) and does not
   ignore `.deps/`, `build-ps5/` or `dist/`. Needs `!ps5/ps5-symbols.map`, `.deps/`,
   `build-ps5*/`, `dist/`.
5. **`sce_sys/icon0.png`** — see "Building", item 5.

## Gotchas this layer is written against

Paid for by the developer's working titles; each one has a place in the code above.

| Symptom | Cause and where it is handled here |
|---|---|
| crash before `main` | emulated thread-locals allocate through malloc; use a pthread key. **Not handled** — the toolkit's whole register file is `__thread`. `ps5-vk.cmake` says where to try `-ftls-model=initial-exec` |
| log empty | stdio writes nowhere until `freopen`; `ps5-support.c` opens it in a constructor |
| buffer above 16 MiB fails | map low; the toolkit maps its own windows, `ps5-posix.c`'s memfd shim is where the mapping is *made* |
| no controller | the game's `scePad*` clash with libScePad and must be renamed; nothing here uses `scePad*` yet |
| 95 ms stall every 10 s | stderr into the title folder holds the GPU submit lock; `ps5-posix.c` rate-limits `fflush` to five a second, `ps5-support.c` buffers the log |
| crash report never written | the console passes signal details the BSD way; `ps5_fault` reads `uc_mcontext.mc_rip`/`mc_rsp` |
| SIGSYS on exit | `ps5-support.c` ends the process with SIGKILL from the last `atexit` handler |
| launch refused `0x80940033` | transient; clear it by closing another title |

## Legal

No game code, no disc image, no assets. `regen.sh` translates the user's own
`default.xbe` at build time; the disc tree stays on the user's console and in the user's
own `dump/`. The PS5 layer is adapted from MIT-licensed work, credited file by file.
