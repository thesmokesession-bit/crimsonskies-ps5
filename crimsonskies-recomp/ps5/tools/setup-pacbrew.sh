#!/usr/bin/env bash
# Puts the PacBrew ports (SDL2, OpenSSL and the rest the build links) at a pinned
# release into .deps/pacbrew and prints the sysroot build-ps5.sh uses as PACBREW.
# Does nothing if the release is already extracted.
#
# Adapted from ref-jsrf-ps5/tools/setup-pacbrew.sh (github.com/Marice/jsrf-ps5, MIT,
# Copyright (c) 2026 Marice Lamain): same pinned release and hash, same layout. The
# local-copy shortcuts look at the sibling checkouts that are on this machine.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
version=v0.40.2
hash=a85f65de418a8e6a898c6c3e3c870d50fff7618a200e4dd59ea9692af6ecec4d
url="https://github.com/ps5-payload-dev/pacbrew-repo/releases/download/$version/ps5-payload-dev.tar.gz"
cache="$root/.deps/pacbrew"
release="$cache/$version"
archive="$cache/ps5-payload-dev-$version.tar.gz"
sysroot="$release/sysroot/user/homebrew"

# macOS's /sbin/sha256sum is Darwin's tool, not GNU: it has no --check. shasum (Perl)
# is always there and reads the same "hash  file" line, so it is tried first; GNU
# sha256sum is the fallback on a Linux build host.
hash_ok() {
    if command -v shasum >/dev/null 2>&1; then
        printf '%s  %s\n' "$hash" "$1" | shasum -a 256 -c - >/dev/null 2>&1
    elif command -v sha256sum >/dev/null 2>&1; then
        printf '%s  %s\n' "$hash" "$1" | sha256sum --check --strict >/dev/null 2>&1
    else
        echo "setup-pacbrew.sh: neither shasum nor sha256sum is on PATH" >&2
        return 1
    fi
}

if [[ ! -f $release/.complete ]]; then
    mkdir -p "$cache"
    for local_copy in "$root/../ref-jsrf-ps5/.deps/pacbrew/ps5-payload-dev-$version.tar.gz" \
                      "$root/../rush2-ps5/.deps/pacbrew/ps5-payload-dev-$version.tar.gz" \
                      "$root/../olise-player/.deps/pacbrew/ps5-payload-dev-$version.tar.gz"; do
        if [[ ! -f $archive && -f $local_copy ]] && hash_ok "$local_copy"; then
            cp "$local_copy" "$archive"
        fi
    done
    if [[ ! -f $archive ]] || ! hash_ok "$archive"; then
        echo "setup-pacbrew.sh: downloading PacBrew $version (about 346 MB)" >&2
        curl -sfL "$url" -o "$archive.download"
        if ! hash_ok "$archive.download"; then
            echo "setup-pacbrew.sh: $url failed its checksum; not installing it" >&2
            rm -f "$archive.download"
            exit 2
        fi
        mv "$archive.download" "$archive"
    fi
    rm -rf "$release"
    mkdir -p "$release/sysroot"
    tar -xzf "$archive" -C "$release/sysroot" --strip-components=3 opt/ps5-payload-sdk/target/user/homebrew
    [[ -d $sysroot/include && -d $sysroot/lib ]] || { echo "setup-pacbrew.sh: unexpected archive layout" >&2; exit 2; }
    touch "$release/.complete"
fi
echo "$sysroot"
