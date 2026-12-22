#!/usr/bin/env bash
# Links the PS5 build of Crimson Skies with Mihawk's RADV link recipe, the way
# rush2-ps5's link-title.sh does it: the RADV archive whole, the SDK fork's platform
# layer, libc++ and CRT, the AGC link stubs. CMake calls this as the executable link
# rule (ps5/ps5-vk.cmake):
#
#   link-vk.sh <output> <link flags, objects and libraries as CMake passes them>
#
# It writes <output>, the unsigned ELF; build-ps5.sh converts and signs it.
#
# Adapted from ref-jsrf-ps5/ps5/link-vk.sh (github.com/Marice/jsrf-ps5, MIT,
# Copyright (c) 2026 Marice Lamain). The recipe is his, as rush2-ps5 has it. Removed:
# glslang (his Vulkan renderer compiles shaders; our runtime has no Vulkan device yet,
# so nothing here links glslang -- see README) and curl's group (our toolkit needs
# OpenSSL alone). Added: PS5_LINK_WORK, so build-ps5.sh knows where the stubs landed,
# a portable size report, and a refusal to hand the converter an ELF that still imports
# a symbol no module a title loads exports (that import is null at run time).
#
# UNVERIFIED: never run. RADV_ROOT was not on the machine this was written on, so
# tools/radv-link.sh and tooling/native/app_crt.cpp were read about, not read.
set -euo pipefail
: "${RADV_ROOT:?set RADV_ROOT to the PS5_Vulkan checkout}"
: "${PACBREW:?set PACBREW to the PacBrew sysroot (user/homebrew)}"
out=$1
shift
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$RADV_ROOT
sdk_root="$root/.deps/native/ps5-payload-sdk"
archive="$root/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a"
native="$root/tooling/native"
work="${PS5_LINK_WORK:-$(dirname "$out")/ps5-link-vk}"
mkdir -p "$work/obj" "$work/stubs"
cc() { PS5_PAYLOAD_SDK="$sdk_root" sh "$root/tooling/prospero-clang18" "$@"; }

# CMake's flags and inputs: our --wrap names kept, PacBrew -l names as archives, system
# modules from the SDK's stubs.
inputs=()
wraps=()
for arg in "$@"; do
    case $arg in
        -Wl,--wrap=*) wraps+=("${arg#-Wl,}") ;;
        -lm|-latomic|-pthread|-ldl|-lpthread|-lrt|-Wl,*) ;;
        -l*)
            lib="$PACBREW/lib/lib${arg#-l}.a"
            [[ -f $lib ]] || { echo "link-vk.sh: no archive for $arg" >&2; exit 2; }
            inputs+=("$lib") ;;
        -*) ;;
        *.so) ;;
        *) inputs+=("$arg") ;;
    esac
done
# OpenSSL, which xbox_kernel links for its crypto; added whether or not CMake already
# named them, since the group below links each archive whole anyway.
# curl, minizip, psl and zstd: the updater (ps5_update.c), linked as the SMW PS5 port does.
for lib in libcrypto libssl libcurl libminizip libpsl libzstd; do
    [[ -f "$PACBREW/lib/$lib.a" ]] && inputs+=("$PACBREW/lib/$lib.a")
done

# An empty array expanded under `set -u` is an "unbound variable" error in the bash 3.2
# that macOS ships (bash only stopped doing that in 4.4). Both of these must be
# non-empty anyway, so failing here says which half of the build dropped them.
[[ ${#inputs[@]} -gt 0 ]] || { echo "link-vk.sh: no objects or archives to link" >&2; exit 2; }
[[ ${#wraps[@]} -gt 0 ]] || {
    echo "link-vk.sh: no -Wl,--wrap= flags reached the link (ps5-vk.cmake's PS5_WRAPS did not survive)" >&2
    exit 2
}

cc -std=c++20 -O2 -fno-exceptions -fno-rtti -c "$native/app_crt.cpp" -o "$work/obj/app_crt.o"
cc -std=c++20 -O2 -fno-exceptions -fno-rtti -c "$native/app_cpp_runtime.cpp" -o "$work/obj/app_cpp_runtime.o"
stub() {
    cc -std=c11 -O2 -fPIC -c "$root/$2" -o "$work/obj/$1_stub.o"
    "$sdk_root/bin/prospero-lld" --shared -soname "$1.prx" -o "$work/stubs/$1.so" "$work/obj/$1_stub.o"
}
stub libSceAgc vendor/ps5/sdk/stubs/agc_canary_link_stub.c
stub libSceAgcDriver vendor/ps5/sdk/stubs/agc_driver_canary_link_stub.c

# shellcheck source=/dev/null
source "$root/tools/radv-link.sh"
radv_link_recipe "$root" "$sdk_root" "$archive" || exit 2
# The updater resolves names through the console's resolver and works around its
# refusal of close-on-exec on a socket (as the SMW and Frequency PS5 updaters do).
for i in "${!radv_link_flags[@]}"; do
    case ${radv_link_flags[$i]} in
    --defsym=getaddrinfo=*) radv_link_flags[$i]=--defsym=getaddrinfo=cs_ps5_getaddrinfo ;;
    --defsym=freeaddrinfo=*) radv_link_flags[$i]=--defsym=freeaddrinfo=cs_ps5_freeaddrinfo ;;
    esac
done
# Every symbol stays in the title (ps5-symbols.map): the converter publishes no exports.
# The arrays radv-link.sh leaves behind may legitimately be empty; `${a[@]+"${a[@]}"}` is
# the bash-3.2-safe way to expand one (plain "${a[@]}" aborts under `set -u` when empty).
"$sdk_root/bin/prospero-lld" "${radv_linker_script[@]+"${radv_linker_script[@]}"}" --eh-frame-hdr \
    "${radv_link_flags[@]+"${radv_link_flags[@]}"}" "${wraps[@]}" \
    --version-script "$here/ps5-symbols.map" --exclude-libs=ALL -e _start -o "$out" \
    "$work/obj/app_crt.o" "$work/obj/app_cpp_runtime.o" \
    "$here/ps5-vk-extra.ld" --start-group "${inputs[@]}" --end-group \
    "$work/stubs/libSceAgc.so" "$work/stubs/libSceAgcDriver.so" \
    "${radv_link_inputs[@]+"${radv_link_inputs[@]}"}" \
    --as-needed "$sdk_root"/target/lib/*.so

# A title loads neither libkernel_sys's exports nor libScePosixForWebKit's: an import
# only their stubs define links, and is null at run time, so its first call jumps to
# address 0. JSRF found that on the console with fnmatch (ps5-libc.c defines that one);
# this refuses the next one here rather than on the console. The check is the one from
# ref-ps5's link-title.sh (github.com/griches/PS5_Burnout3, GPL-3.0 as built); only the
# idea is used.
if [[ -x $sdk_root/bin/llvm-nm ]]; then
    # No `case` inside the process substitutions below: bash 3.2 (the one on a Mac)
    # mis-parses a case inside <(...) inside $(...).
    null_imports=$(comm -23 \
        <("$sdk_root/bin/llvm-nm" -D --undefined-only "$out" |
            awk '$1 == "U" { sub(/@.*/, "", $2); print $2 }' | sort -u) \
        <(for library in "$sdk_root"/target/lib/*.so "$work/stubs/libSceAgc.so" "$work/stubs/libSceAgcDriver.so"; do
            name=${library##*/}
            [ "$name" = libkernel_sys.so ] && continue
            [ "$name" = libScePosixForWebKit.so ] && continue
            "$sdk_root/bin/llvm-nm" -D --defined-only "$library" 2>/dev/null | awk '{ print $NF }'
        done | sort -u) || true)
    if [[ -n ${null_imports:-} ]]; then
        echo "link-vk.sh: imports no module a title loads exports (null at run time): ${null_imports//$'\n'/ }" >&2
        echo "link-vk.sh: define them in ps5/ps5-libc.c, or bind them in RADV's tools/radv-link.sh" >&2
        exit 3
    fi
else
    echo "link-vk.sh: no $sdk_root/bin/llvm-nm; the null-import check was skipped" >&2
fi

echo "link-vk.sh: $out ($(wc -c < "$out" | tr -d ' ') bytes)"
