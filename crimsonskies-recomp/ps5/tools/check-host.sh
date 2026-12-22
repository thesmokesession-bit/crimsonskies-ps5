#!/usr/bin/env bash
# What can be checked on a machine with no PS5 SDK.
#
#   ps5/tools/check-host.sh
#
# It checks, in this order:
#   1. `bash -n` on every script in ps5/, and that each is executable;
#   2. `clang -fsyntax-only -Wall -Wextra -Werror` on ps5-*.c, with the compile
#      definitions ps5-vk.cmake gives them and the host-only scaffolding header
#      (include/host-only/ps5-host-stubs.h) for the two spots macOS cannot parse;
#   3. every `--wrap=name` in ps5-vk.cmake has a `__wrap_name` definition, every
#      `__wrap_` definition has a wrap entry (two known exceptions), and every
#      `__real_name` used is either wrapped or one of those two;
#   4. every literal title id in the tree is the one in sce_sys/param.json;
#   5. the scaffolding header refuses to compile unless PS5_HOST_SYNTAX_CHECK is
#      defined, and ps5-vk.cmake never defines it.
#
# It does not compile for the console, link, or run anything on one. Passing proves
# the C and shell are well formed against a host's headers, and nothing more.
set -euo pipefail
cd "$(dirname "$0")/.."

cc=${CC:-clang}
fail=0
scratch=$(mktemp -d "${TMPDIR:-/tmp}/ps5-check.XXXXXX")
trap 'rm -rf "$scratch"' EXIT

say() { printf 'check-host: %s\n' "$*"; }
bad() { printf 'check-host: FAIL: %s\n' "$*" >&2; fail=1; }

# --- 1. shell ---------------------------------------------------------------
scripts=(build-ps5.sh link-vk.sh ps5-pkg-config tools/package.sh
         tools/setup-pacbrew.sh tools/make-dirs-txt.sh)
for f in "${scripts[@]}"; do
    if bash -n "$f" 2>"$scratch/err"; then :; else bad "bash -n $f: $(cat "$scratch/err")"; fi
    [ -x "$f" ] || bad "$f is not executable (build-ps5.sh and CMake invoke it by path)"
done

# --- 2. C -------------------------------------------------------------------
# The two definitions ps5-vk.cmake adds for every source, plus the host switch.
cflags=(-fsyntax-only -std=gnu11 -Wall -Wextra -Werror -fno-omit-frame-pointer
        -Dpthread_create=ps5_pthread_create -Dfflush=ps5_fflush
        -DPS5_HOST_SYNTAX_CHECK -include include/ps5-compat.h)
for f in ps5-libc.c ps5-support.c ps5-posix.c; do
    if "$cc" "${cflags[@]}" "$f" 2>"$scratch/err"; then
        say "$f: clean under $cc -Wall -Wextra"
    else
        bad "$f: $cc diagnostics below"; sed 's/^/    /' "$scratch/err" >&2
    fi
done

# --- 3. --wrap list vs definitions -----------------------------------------
grep -o -- '-Wl,--wrap=[A-Za-z0-9_]*' ps5-vk.cmake | sed 's/-Wl,--wrap=//' | sort -u > "$scratch/wraps" || true
grep -ho '__wrap_[A-Za-z0-9_]*' ps5-*.c | sed 's/^__wrap_//' | sort -u > "$scratch/defs" || true

missing=$(comm -23 "$scratch/wraps" "$scratch/defs" || true)
[ -z "$missing" ] || bad "wrapped with no __wrap_ definition: $(printf '%s ' $missing)"

# ps5-vk.cmake renames every source's pthread_create/fflush calls to ps5_pthread_create/
# ps5_fflush (ps5-posix.c defines those), and the SDK fork's platform layer is what wraps
# the libc names. Those two are the only definitions without a --wrap= entry here.
extra=$(comm -13 "$scratch/wraps" "$scratch/defs" || true)
if [ -n "$extra" ]; then
    unexpected=$(printf '%s\n' "$extra" | grep -vE '^(fflush|pthread_create)$' || true)
    [ -z "$unexpected" ] || bad "__wrap_ definitions with no --wrap= entry: $(printf '%s ' $unexpected)"
fi

grep -ho '__real_[A-Za-z0-9_]*' ps5-*.c | sed -n 's/^__real_\([A-Za-z0-9_]*\)$/\1/p' | sort -u > "$scratch/reals" || true
real_unwrapped=$(comm -23 "$scratch/reals" "$scratch/wraps" || true)
if [ -n "$real_unwrapped" ]; then
    unexpected=$(printf '%s\n' "$real_unwrapped" | grep -vE '^(fflush|pthread_create)$' || true)
    [ -z "$unexpected" ] || bad "__real_ names that no --wrap= resolves: $(printf '%s ' $unexpected)"
fi
say "wrap list: $(wc -l < "$scratch/wraps" | tr -d ' ') entries, all defined; 2 platform-layer exceptions"

# --- 4. the title id --------------------------------------------------------
want=$(sed -n 's/.*"titleId"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' sce_sys/param.json | head -1 || true)
if [ -z "$want" ]; then
    bad "no titleId in sce_sys/param.json"
else
    ids=$(grep -RhoE 'PPSA[0-9]{5}' --exclude-dir=.git \
              --include='*.sh' --include='*.cmake' --include='*.c' --include='*.h' \
              --include='*.json' --include='*.md' --include='*.ld' --include='*.map' . \
          | sort -u || true)
    for id in $ids; do
        [ "$id" = "$want" ] || bad "title id $id in the tree, but param.json says $want"
    done
    cid=$(sed -n 's/.*"contentId"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' sce_sys/param.json | head -1 || true)
    case $cid in
        *"$want"*) ;;
        *) bad "contentId '$cid' does not contain titleId $want" ;;
    esac
    if [ -n "$ids" ]; then say "title id: $want (the only literal id in ps5/; contentId agrees)"; fi
fi

# --- 5. the host-only scaffolding stays out of the console build -----------
if printf '#include "include/host-only/ps5-host-stubs.h"\n' |
       "$cc" -fsyntax-only -std=gnu11 -x c - 2>/dev/null; then
    bad "include/host-only/ps5-host-stubs.h compiled without PS5_HOST_SYNTAX_CHECK"
fi
if grep -q 'PS5_HOST_SYNTAX_CHECK' ps5-vk.cmake build-ps5.sh; then
    bad "the console build defines PS5_HOST_SYNTAX_CHECK"
fi
say "host-only scaffolding: used by ps5-posix.c under PS5_HOST_SYNTAX_CHECK only"

echo
if [ "$fail" -ne 0 ]; then
    echo "check-host: FAILED (see above)" >&2
    exit 1
fi
echo "check-host: OK. This is a host syntax/consistency check, not a console build."
