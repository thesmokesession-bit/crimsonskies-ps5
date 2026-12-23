# PS5 build image: rush2-ps5-build

The Docker image `ps5/build-ps5.sh` runs in (`build ps5` runner job). Same stack as
Perfect Eye, Frequency and Virtua Tennis 3; recipe taken from Perfect Eye's public repo
(`docker/` and `build.sh radv`, github.com/thesmokesession-bit/perfect-eye at e9adb02).

MEASURED = run or read on 2026-12-02. INFERRED = follows from the scripts, not run.

## Build it

From the repo root, with OrbStack running:

```sh
docker build --build-arg JOBS=3 -t rush2-ps5-build phase4-ps5/toolchain
```

Or through the runner (after `runner-toolchain.diff`): a `toolchain ps5` job starts it
detached (log `jobs/done/toolchain-ps5.log`), a `toolchain status` job reports on it.
Then `build ps5` uses the image; the runner no longer needs `RADV_ROOT`.

## What is in it

| Layer | What | Where |
|---|---|---|
| 1 | Ubuntu 26.04, LLVM/Clang 18 and 21, meson, ninja, cmake, Mesa build deps (Perfect Eye's package list) | system |
| 2 | compiler-rt's x86_64 builtins, copied from the amd64 package of the same version (arm64 hosts only) | `/usr/lib/llvm-{18,21}/lib/clang/*/lib/linux/` |
| 3 | PacBrew v0.40.2 (SDL2, OpenSSL, ...), sha256-checked | `PACBREW=/opt/pacbrew/user/homebrew` |
| 4 | PS5_Vulkan at the pin; payload SDK v0.42 + Mihawk's fork; static zlib | `RADV_ROOT=/opt/ps5/PS5_Vulkan` |
| 5 | RADV release archive from Mihawk's Mesa fork (the long step) | `$RADV_ROOT/.deps/native/radv-release/` |
| 6 | `ps5-native-tool` (ELF to signed eboot.bin) and `runtime/libc.prx` (hash-checked) | `$RADV_ROOT/build/host/`, `$RADV_ROOT/runtime/` |
| 7 | check: every file build-ps5.sh and link-vk.sh open, plus a prospero-clang18 compile | |

Pins (MEASURED: each commit exists upstream, fetched 2026-12-02):

- PS5_Vulkan `5b5e4fc2d80f` (2026-10-06). Its scripts pin the rest:
  - PS5_Mesa `7b59ef27c1b0` (tools/build-radv.sh refuses any other revision)
  - PS5_PayloadSDK `b83202be73e9` (tools/setup-native-dependencies.sh), over SDK release v0.42 (zip sha256 8cfbc7cd…, matches)
- PacBrew v0.40.2, sha256 a85f65de… (downloaded and matched)

## Architecture: native arm64

No `--platform`: on Apple Silicon the image is arm64 and nothing runs under emulation
(amd64 under Rosetta would also slow every `build ps5` compile of the 1.3M lines).
Why arm64 works:

- MEASURED: all 48 packages exist for arm64 in Ubuntu 26.04 (ports index), and resolve
  with apt on amd64.
- MEASURED: the SDK's tools are shell wrappers around the system clang/lld. The only
  binary in it, `prospero-nid` (x86-64), is not used by this build.
- MEASURED on an aarch64 Linux machine: `libc_builder` and `ps5-native-tool` built from
  PS5_Vulkan 5b5e4fc give byte-identical output (raw libc 8ee6e124…, signed libc.prx
  e6ff45d1…, 1284674 bytes), the hashes rebuild-libc.sh requires.
- MEASURED: the arm64 libclang-rt packages have no x86_64 builtins; radv-link.sh links
  `libclang_rt.builtins-x86_64.a`. Layer 2 adds it from the amd64 .deb.
- INFERRED: RADV cross-builds for x86_64 the same on either host (meson cross file; the
  only native host tools are mesa_clc/vtn_bindgen2, built from source).

If arm64 fails somewhere, `docker build --platform linux/amd64 ...` builds the same
Dockerfile under Rosetta (slower; layer 2 is then a no-op).

## Size and time (INFERRED)

- Image: about 5 to 6 GB (packages about 3.5 GB, PacBrew 0.9 GB, SDK + RADV about 0.5 GB;
  the Mesa source and build trees are removed in their layer).
- Time with JOBS=3: about 45 to 75 minutes the first time. Downloads (about 1.5 GB of
  packages, 346 MB PacBrew) a few minutes each; RADV most of the rest (Frequency's note:
  11 minutes on a full-core build host). Rebuilds reuse every layer before the change.
- More cores: `--build-arg JOBS=6` (changing JOBS rebuilds layers 5 to 7 only).

## Updating pins

- PS5_Vulkan: change `ARG PS5_VULKAN_REV` (full commit id). Mesa and SDK revisions
  follow from its scripts. Rebuilds layers 4 to 7.
- PacBrew: change `PACBREW_VERSION` and `PACBREW_SHA256` (keep them equal to
  `crimsonskies-recomp/ps5/tools/setup-pacbrew.sh`). Rebuilds layers 3 to 7.
- `docker build --build-arg PS5_VULKAN_REV=<sha> ...` overrides without editing.
- Check: `docker run --rm rush2-ps5-build cat /opt/ps5/PS5_Vulkan/.deps/native/radv-release/PROVENANCE.txt`
