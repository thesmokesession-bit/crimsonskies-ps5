#!/usr/bin/env bash
# Regenerate the recompiled C from the XBE, in the one order that works.
#
#   disasm         rewrites functions.json from scratch, so every name applied
#                  by a later step is lost and must be re-applied. Only run it
#                  when tools/disasm changed.
#   func_id        library-function identification (CRT, vtable thunks).
#   recomp         emits the C.
#
# Usage: ./regen.sh [--disasm]

set -uo pipefail

CS="$(cd "$(dirname "$0")" && pwd)"
RECOMP="$CS/../xboxrecomp"
XBE="$CS/game/default.xbe"

if [[ ! -f "$XBE" ]]; then
    echo "missing $XBE"
    echo "extract it from your own disc image:"
    echo "  cd $RECOMP && py -3 -m tools.xiso get <game>.iso default.xbe -o $CS/game/"
    exit 1
fi

cd "$RECOMP"

if [[ "${1:-}" == "--disasm" ]]; then
    echo "==> xbe_parser"
    py -3 -m tools.xbe_parser "$XBE" --json "$CS/game/crimsonskies_analysis.json" --quiet

    echo "==> disasm"
    # game/icall_seeds.json holds addresses the title was MEASURED reaching
    # through an indirect call that the detector missed -- vtable-only
    # constructors. Without them the call resolves to nothing, the runtime sets
    # eax = 0, and the title reports "Control <name> not registered" and halts.
    py -3 -m tools.disasm "$XBE" \
        --seed-functions "$CS/game/icall_seeds.json" \
        --analysis-json "$CS/game/crimsonskies_analysis.json" \
        -o "$CS/build/disasm" -v | grep -E "Realigned|Total functions|Reachable"
fi

echo "==> func_id"
py -3 -m tools.func_id "$XBE" \
    --functions "$CS/build/disasm/functions.json" \
    --strings   "$CS/build/disasm/strings.json" \
    --xrefs     "$CS/build/disasm/xrefs.json" \
    -o "$CS/build/func_id" >/dev/null

echo "==> recomp"
# Hand-written hooks: the recompiler scans ONE file for sub_X definitions and
# "extern void sub_X_gen(void);" wrappers, so hand it every hand-written file.
mkdir -p "$CS/build"
cat "$CS/src/game/recomp_manual.c" "$CS/src/game/cs_widescreen.c" "$CS/src/game/cs_hle_hooks.c" "$CS/../phase5-online/cs_xnet.c" > "$CS/build/manual_scan.c"
py -3 -m tools.recomp "$XBE" --all --split 1000 \
    --exclude-manual "$CS/build/manual_scan.c" \
    --disasm-dir  "$CS/build/disasm" \
    --func-id-dir "$CS/build/func_id" \
    --gen-dir     "$CS/src/game/recomp/gen" \
    -o "$CS/build/recomp" | grep -aE "unresolved|functions \(|Complete"

echo "==> done"
