#!/usr/bin/env bash
# Builds the PS5 title of Crimson Skies: High Road to Revenge into dist/<TITLE_ID>/.
#
#   ./ps5/build-ps5.sh                       build, link, sign, package
#   DISC_DIR=../disc ./ps5/build-ps5.sh      ... and copy the disc tree into dump/
#   JOBS=4 ./ps5/build-ps5.sh                fewer parallel compiles (the generated C is
#                                          1.3M lines; a small machine swaps at -j$(nproc))
#
# UNVERIFIED: nothing here has been run. There is no PS5 SDK, no RADV checkout and no
# Docker build image on the machine this was written on, so every path below is a
# starting point to confirm, not a report of a working build. See README.md.
#
# Adapted from ref-jsrf-ps5/build-vk.sh (github.com/Marice/jsrf-ps5, MIT,
# Copyright (c) 2026 Marice Lamain). The shape is his: the game's own CMakeLists with
# the SDK fork's toolchain, ps5/ps5-vk.cmake switched in through
# CMAKE_PROJECT_INCLUDE_BEFORE, the link by ps5/link-vk.sh (RADV's recipe), then
# ps5-native-tool converts and signs the ELF.
#
# What differs from his script, and why:
#   * This is a build of THIS repository: no src-upstream checkout, no patch, no
#     glslang (our runtime has no Vulkan device yet -- see README, "the renderer gap").
#   * The title id is read from ps5/sce_sys/param.json, the one place it lives.
#   * The title folder is assembled by ps5/tools/package.sh, which was already
#     verified on a desktop machine, instead of the signing step also laying it out.
#   * dirs.txt, the folder listing ps5-posix.c answers a refused opendir from, is
#     written here (JSRF writes it during its first-run disc import; we have no import).
#
# Environment:
#   RADV_ROOT   the PS5_Vulkan checkout (default ../rush2-ps5/radv/mihawk-vulkan-review)
#   PACBREW     the PacBrew sysroot        (default: ps5/tools/setup-pacbrew.sh fetches it)
#   DISC_DIR    a folder holding default.xbe to copy into the title's dump/
#   JOBS        parallel compiles          (default: the machine's CPU count)
#   PS5_BUILD_DIR  the build tree          (default: build-ps5)
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
ps5="$root/ps5"
workspace=$(cd -- "$root/.." && pwd)
: "${RADV_ROOT:=$workspace/rush2-ps5/radv/mihawk-vulkan-review}"
sdk_root="$RADV_ROOT/.deps/native/ps5-payload-sdk"

param="$ps5/sce_sys/param.json"
title_id=$(sed -n 's/.*"titleId"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$param" | head -1)
[ -n "$title_id" ] || { echo "build-ps5.sh: no titleId in $param" >&2; exit 1; }

if [ -z "${PACBREW:-}" ]; then
    PACBREW=$(bash "$ps5/tools/setup-pacbrew.sh")
fi
export RADV_ROOT PACBREW PS5_PAYLOAD_SDK="$sdk_root"

# The engine tool runs in rush2-ps5's image: it is a Linux binary built against that
# image's libstdc++, and it is what converts the ELF into a title binary and signs it.
tool() {
    # PS5_IN_IMAGE=1: this script already runs inside rush2-ps5-build (the Mac's
    # claude-runner "build ps5" job), so the tool runs here, not in a nested docker.
    if [ "${PS5_IN_IMAGE:-0}" = 1 ]; then
        (cd "$root" && "$RADV_ROOT/build/host/ps5-native-tool" "$@")
        return
    fi
    # The workspace, the build tree and the RADV checkout are each mounted at their own
    # path: PS5_BUILD_DIR and RADV_ROOT may both point outside the workspace.
    docker run --rm -u "$(id -u):$(id -g)" \
        -v "$workspace:$workspace" -v "$build:$build" -v "$RADV_ROOT:$RADV_ROOT" \
        -w "$root" rush2-ps5-build \
        "$RADV_ROOT/build/host/ps5-native-tool" "$@"
}

# --- what has to be there before anything is attempted ----------------------
[ -f "$root/src/game/recomp/gen/recomp_types.h" ] || {
    echo "build-ps5.sh: the recompiled C is missing -- run ./regen.sh first (README)" >&2
    exit 1
}
for need in "$RADV_ROOT/build/host/ps5-native-tool" \
            "$RADV_ROOT/runtime/libc.prx" \
            "$RADV_ROOT/tools/radv-link.sh" \
            "$sdk_root/toolchain/prospero.cmake" \
            "$sdk_root/bin/prospero-lld"; do
    [ -e "$need" ] || { echo "build-ps5.sh: $need not found (RADV_ROOT=$RADV_ROOT)" >&2; exit 1; }
done
[ "${PS5_IN_IMAGE:-0}" = 1 ] || command -v docker >/dev/null || {
    echo "build-ps5.sh: docker is needed for ps5-native-tool" >&2; exit 1; }

[ -f "$ps5/sce_sys/icon0.png" ] || cat >&2 <<'EOF'
build-ps5.sh: note: ps5/sce_sys/icon0.png is missing. Every working title folder has
one and the home screen shows it; this build will produce a title folder without it.
Add a 512x512 PNG (or a PNG the console accepts) as ps5/sce_sys/icon0.png.
EOF

# --- configure and compile --------------------------------------------------
build="${PS5_BUILD_DIR:-$root/build-ps5}"
# Absolute, because PS5_LINK_WORK is inherited by link-vk.sh, which CMake runs from
# $build/src/game: a relative work path would land there, not under $build, and this
# script would look for the AGC stubs in the wrong place.
case "$build" in
    /*) ;;
    *) build="$PWD/$build" ;;
esac
# Where link-vk.sh keeps its scratch objects and the AGC stubs. Exported rather than
# derived from the output path there, so this script knows where to find them.
export PS5_LINK_WORK="$build/ps5-link"
cmake -B "$build" -S "$root" \
    -DCMAKE_TOOLCHAIN_FILE="$sdk_root/toolchain/prospero.cmake" \
    -DCMAKE_PROJECT_INCLUDE_BEFORE="$ps5/ps5-vk.cmake" \
    -DPKG_CONFIG_EXECUTABLE="$ps5/ps5-pkg-config" \
    -DCMAKE_PREFIX_PATH="$PACBREW" -DCMAKE_FIND_ROOT_PATH="$PACBREW" \
    -DCMAKE_BUILD_TYPE=Release \
    -DPS5_TLS_INITIAL_EXEC="${PS5_TLS_INITIAL_EXEC:-OFF}" \
    "-DCMAKE_C_FLAGS_RELEASE=${PS5_C_FLAGS_RELEASE:--O2 -fno-strict-aliasing -fwrapv}"
# ponytail: headers copied once so the Mac side can grep the console's sysroot; drop when the port is stable.
[ -d "$build/sdk-ref" ] || { mkdir -p "$build/sdk-ref" && cp -R "$sdk_root/target/include" "$build/sdk-ref/include" \
    && cp "$RADV_ROOT/tools/radv-link.sh" "$build/sdk-ref/" && ls -R "$RADV_ROOT" > "$build/sdk-ref/radv-tree.txt" 2>/dev/null || true; }
# -k and the whole log in $build/build.log: one run reports every failing file, not the first.
cmake --build "$build" -j"${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}" -- -k > "$build/build.log" 2>&1 || {
    grep -E 'error:|error [0-9]|undefined symbol|link-vk.sh:' "$build/build.log" | sort | uniq -c | sort -rn | head -60
    echo "build-ps5.sh: build failed; full log $build/build.log" >&2; exit 2; }

# --- ELF -> title binary ----------------------------------------------------
# The converter resolves the SDK's module stubs and RADV's AGC imports; link-vk.sh
# left our two AGC stubs in $build/ps5-link/stubs (PS5_LINK_WORK, exported above).
elf="$build/crimsonskies"
[ -f "$elf" ] || { echo "build-ps5.sh: no $elf after the build" >&2; exit 1; }
stubs="$build/ps5-link/stubs"
for need in "$stubs/libSceAgc.so" "$stubs/libSceAgcDriver.so"; do
    [ -e "$need" ] || { echo "build-ps5.sh: $need not found (link-vk.sh writes it)" >&2; exit 1; }
done

tool link --in "$elf" --out "$build/eboot.elf" --stub-dir "$sdk_root/target/lib" \
    --stub "$stubs/libSceAgc.so" --stub "$stubs/libSceAgcDriver.so" --module-sdk 0x02000009 \
    --companion-sdk 0x08050001 --file-name eboot.elf
tool self --sign --in "$build/eboot.elf" --out "$build/eboot.bin" --magic 0x1D3D154F
# The path package.sh is given below. A tool that exits 0 without writing the file would
# otherwise be reported later as "missing eboot", which reads like the wrong argument.
[ -f "$build/eboot.bin" ] || {
    echo "build-ps5.sh: ps5-native-tool self --sign wrote no $build/eboot.bin" >&2
    exit 1
}

# --- title folder -----------------------------------------------------------
# package.sh is the verified part: it reads the title id from param.json, checks that
# eboot.bin really is an ELF, checks the metadata, and lays out sce_sys/, sce_module/
# and dump/. libc.prx comes from RADV's runtime: the title imports RADV's C library.
PS5_LIBC_PRX="$RADV_ROOT/runtime/libc.prx" \
    "$ps5/tools/package.sh" "$build/eboot.bin" "$root/dist" "${DISC_DIR:-}"

title="$root/dist/$title_id"
# package.sh is the only thing that lays the title folder out; if it did not put the
# signed eboot where a launch reads it, say so here rather than on the console.
[ -f "$title/eboot.bin" ] || {
    echo "build-ps5.sh: package.sh left no $title/eboot.bin" >&2
    exit 1
}
# JSRF writes this listing while unpacking the disc; we copy the disc tree, so the
# listing is made here. It is only what ps5-posix.c falls back to when the console
# refuses opendir; regenerate it if the contents of dump/ change on the console.
if [ -d "$title/dump" ]; then
    bash "$ps5/tools/make-dirs-txt.sh" "$title" dump
fi

echo
echo "title folder: $title"
echo "copy the $title_id folder to /data/homebrew/ on the console, then start it"
echo "through ShadowMountPlus (see ps5/README.md)."
