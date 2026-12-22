# Crimson Skies PS5 build image (tag: rush2-ps5-build, the name ps5/build-ps5.sh and the
# runner's `build ps5` job use).
#
#   docker build --build-arg JOBS=3 -t rush2-ps5-build phase4-ps5/toolchain
#
# The same stack as Perfect Eye, Frequency and Virtua Tennis 3: Mihawk's PS5_Vulkan
# (RADV from his Mesa fork, release archive), his payload SDK fork, PacBrew SDL2/OpenSSL,
# prospero-clang and ps5-native-tool (ELF -> signed eboot.bin). Package list and build
# steps are Perfect Eye's (github.com/thesmokesession-bit/perfect-eye, docker/ and
# build.sh `radv`), with the paths build-ps5.sh expects:
#
#   RADV_ROOT=/opt/ps5/PS5_Vulkan
#     .deps/native/ps5-payload-sdk/          SDK v0.42 + fork platform layer
#     .deps/native/radv-release/{lib,include} libvulkan_radeon.ps5.a + Vulkan headers
#     build/host/ps5-native-tool             converter and signer
#     runtime/libc.prx                       clean-room libc, checked against its hash
#     tools/radv-link.sh, tooling/           the link recipe and prospero-clang18
#   PACBREW=/opt/pacbrew/user/homebrew       PacBrew sysroot (SDL2, OpenSSL, ...)
#
# Native arch: arm64 on Apple Silicon (no emulation). Every package exists for arm64 on
# Ubuntu 26.04, and ps5-native-tool and libc.prx come out byte-identical on aarch64. The
# one x86_64-only input is compiler-rt's x86_64 builtins archive (radv-link.sh links it),
# taken from the matching amd64 package below.

FROM mirror.gcr.io/library/ubuntu:26.04
ENV DEBIAN_FRONTEND=noninteractive

# 1. Host packages (Perfect Eye's docker/packages.txt). LLVM 18 for prospero-clang18 and
#    the host tools, LLVM 21 for the SDK wrappers and Mesa's mesa_clc.
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates git curl wget unzip zip xz-utils file make build-essential pkgconf \
        bsdextrautils patch cmake ninja-build ccache nasm meson rsync bison flex \
        glslang-tools spirv-tools python3 python3-venv python3-pip python3-mako python3-yaml \
        python3-packaging python3-ply \
        clang-18 lld-18 llvm-18 libclang-rt-18-dev \
        clang-21 lld-21 llvm-21 libclang-rt-21-dev llvm-21-dev libclang-21-dev libclang-cpp21-dev \
        libclc-21 libclc-21-dev libllvmspirvlib-21-dev spirv-tools-dev spirv-headers \
        libexpat1-dev zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*

# 2. The console is x86_64: radv-link.sh links $(clang --print-resource-dir)/lib/linux/
#    libclang_rt.builtins-x86_64.a. An arm64 host's libclang-rt package only has aarch64's,
#    so copy x86_64's from the amd64 package of the same version. No-op on an amd64 host.
RUN set -eu; for v in 18 21; do \
        d=/usr/lib/llvm-$v/lib/clang/$v/lib/linux; \
        [ -f "$d/libclang_rt.builtins-x86_64.a" ] && continue; \
        ver=$(dpkg-query -W -f='${Version}' "libclang-rt-$v-dev"); ver=${ver#*:}; \
        curl -fsSL --retry 5 -o /tmp/rt.deb \
            "http://archive.ubuntu.com/ubuntu/pool/universe/l/llvm-toolchain-$v/libclang-rt-$v-dev_${ver}_amd64.deb"; \
        dpkg-deb -x /tmp/rt.deb /tmp/rt; \
        cp "/tmp/rt$d/libclang_rt.builtins-x86_64.a" "$d/"; \
        rm -rf /tmp/rt /tmp/rt.deb; \
    done

# 3. PacBrew, pinned by release and hash (same as ps5/tools/setup-pacbrew.sh; with
#    PACBREW set, build-ps5.sh skips that script's download).
ARG PACBREW_VERSION=v0.40.2
ARG PACBREW_SHA256=a85f65de418a8e6a898c6c3e3c870d50fff7618a200e4dd59ea9692af6ecec4d
RUN set -eu; f=/tmp/pacbrew.tar.gz; \
    for i in 1 2 3 4 5; do \
        curl -fsSL -C - -o "$f" "https://github.com/ps5-payload-dev/pacbrew-repo/releases/download/$PACBREW_VERSION/ps5-payload-dev.tar.gz" && break; \
        sleep 5; \
    done; \
    echo "$PACBREW_SHA256  $f" | sha256sum --check --strict; \
    mkdir -p /opt/pacbrew; \
    tar -xzf "$f" -C /opt/pacbrew --strip-components=3 opt/ps5-payload-sdk/target/user/homebrew; \
    rm -f "$f"; \
    test -f /opt/pacbrew/user/homebrew/lib/libSDL2.a
ENV PACBREW=/opt/pacbrew/user/homebrew

# 4. PS5_Vulkan at the pin, and the payload SDK fork at the revision PS5_Vulkan pins
#    (tools/setup-native-dependencies.sh): SDK v0.42 + fork, static zlib.
#    This is the only pin to bump; the Mesa and SDK revisions follow from it.
ARG PS5_VULKAN_REV=5b5e4fc2d80fdb67a4f61ba9e6a8a424026bb8a5
RUN printf '#!/bin/sh\nset -e\ngit init -q "$1"\ngit -C "$1" fetch -q --depth 1 "https://github.com/mihawk-99/$(basename "$1")" "$2"\ngit -C "$1" checkout -q FETCH_HEAD\n' \
        > /usr/local/bin/git-pin && chmod +x /usr/local/bin/git-pin
WORKDIR /opt/ps5/PS5_Vulkan
RUN set -eu; git-pin /opt/ps5/PS5_Vulkan "$PS5_VULKAN_REV"; \
    git-pin /opt/ps5/PS5_PayloadSDK "$(sed -n 's/^sdk_revision=//p' tools/setup-native-dependencies.sh)"; \
    bash tools/setup-native-dependencies.sh; \
    rm -rf /opt/ps5/PS5_PayloadSDK

# 5. RADV release archive (the long step: Mesa's mesa_clc host tool, then RADV for the
#    console). JOBS caps ninja so the Mac stays usable. The Mesa source and the build
#    trees are dropped in the same layer; only .deps/native/radv-release is kept.
ARG JOBS=3
RUN set -eu; \
    git-pin /opt/ps5/PS5_Mesa "$(sed -n 's/^mesa_revision=//p' tools/build-radv.sh)"; \
    printf '#!/bin/sh\nexec ninja -j%s "$@"\n' "$JOBS" > /usr/local/bin/ninja-jobs; \
    chmod +x /usr/local/bin/ninja-jobs; \
    NINJA=/usr/local/bin/ninja-jobs BUILD_JOBS="$JOBS" bash tools/build-radv.sh release \
        || { tail -n 60 .deps/work/*.log; exit 1; }; \
    rm -rf /opt/ps5/PS5_Mesa .deps/work; \
    cat .deps/native/radv-release/PROVENANCE.txt

# 6. ps5-native-tool and runtime/libc.prx (rebuild-libc.sh refuses a libc.prx whose
#    raw or signed hash differs from the recorded release).
RUN set -eu; n=tooling/native; z=.deps/native/zlib/root/usr; mkdir -p build/host; \
    clang++-18 -std=c++20 -O2 -I "$z/include" "$n/native_app_builder.cpp" "$n/self_container.cpp" \
        "$n/elf_object.cpp" "$n/sce_module_writer.cpp" "$z/lib/libz.a" -o build/host/ps5-native-tool; \
    bash tools/rebuild-libc.sh

ENV RADV_ROOT=/opt/ps5/PS5_Vulkan \
    PS5_PAYLOAD_SDK=/opt/ps5/PS5_Vulkan/.deps/native/ps5-payload-sdk

# 7. Everything build-ps5.sh and link-vk.sh look for.
RUN set -eu; cd "$RADV_ROOT"; \
    for f in build/host/ps5-native-tool runtime/libc.prx tools/radv-link.sh tooling/prospero-clang18 \
             tooling/native/app_crt.cpp tooling/native/app_cpp_runtime.cpp \
             vendor/ps5/sdk/stubs/agc_canary_link_stub.c vendor/ps5/sdk/stubs/agc_driver_canary_link_stub.c \
             .deps/native/ps5-payload-sdk/toolchain/prospero.cmake .deps/native/ps5-payload-sdk/bin/prospero-lld \
             .deps/native/radv-release/lib/libvulkan_radeon.ps5.a .deps/native/radv-release/include/vulkan/vulkan.h \
             "$(clang-18 --print-resource-dir)/lib/linux/libclang_rt.builtins-x86_64.a"; do \
        test -e "$f" || { echo "missing: $f" >&2; exit 1; }; \
    done; \
    echo 'int main(void){return 0;}' > /tmp/t.c; \
    PS5_PAYLOAD_SDK="$PS5_PAYLOAD_SDK" sh tooling/prospero-clang18 -c /tmp/t.c -o /tmp/t.o; \
    "$PS5_PAYLOAD_SDK/bin/llvm-nm" /tmp/t.o >/dev/null; rm -f /tmp/t.c /tmp/t.o; \
    echo "rush2-ps5-build ready: PS5_Vulkan $PS5_VULKAN_REV, PacBrew $PACBREW_VERSION, $(uname -m)"
