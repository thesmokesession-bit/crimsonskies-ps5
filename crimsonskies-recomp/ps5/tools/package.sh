#!/usr/bin/env bash
# Assemble a PS5 title folder from a built eboot.
#
#   ps5/tools/package.sh <eboot.elf> <out-dir> [disc-tree]
#
# The layout is copied from the titles already running on the developer's console
# (the Frequency and Rush 2 titles, not invented):
#
#   PPSA53021/
#     eboot.bin                 the title itself
#     sce_sys/param.json        title metadata (titleId lives only here)
#     sce_sys/icon0.png         home-screen art, ~300 KB
#     sce_module/libc.prx       the free BSD libc module the payload ships
#     <game data>/              for us: dump/ (the user's own disc tree)
#
# A folder missing sce_module/libc.prx or sce_sys/param.json does not launch,
# so both are checked rather than copied hopefully.
set -euo pipefail

EBOOT="${1:?usage: package.sh <eboot.elf> <out-dir> [disc-tree]}"
OUTDIR="${2:?usage: package.sh <eboot.elf> <out-dir> [disc-tree]}"
DISC="${3:-}"

HERE="$(cd "$(dirname "$0")/.." && pwd)"          # .../ps5
PARAM="$HERE/sce_sys/param.json"
LIBC="${PS5_LIBC_PRX:-$HERE/sce_module/libc.prx}"
[ -f "$PARAM" ] || { echo "missing $PARAM"; exit 1; }
[ -f "$EBOOT" ] || { echo "missing eboot: $EBOOT"; exit 1; }

# --- title id, from the metadata only --------------------------------------
TITLE_ID=$(sed -n 's/.*"titleId"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$PARAM" | head -1)
[ -n "$TITLE_ID" ] || { echo "no titleId in $PARAM"; exit 1; }
case "$TITLE_ID" in
    PPSA[0-9][0-9][0-9][0-9][0-9]) ;;
    *) echo "titleId '$TITLE_ID' does not look like PPSA#####"; exit 1 ;;
esac

TITLE="$OUTDIR/$TITLE_ID"
echo "title id: $TITLE_ID"

# --- layout ----------------------------------------------------------------
mkdir -p "$TITLE/sce_sys" "$TITLE/sce_module"
cp -f "$PARAM" "$TITLE/sce_sys/param.json"
for a in icon0.png pic0.png pic1.png; do [ -f "$HERE/sce_sys/$a" ] && cp -f "$HERE/sce_sys/$a" "$TITLE/sce_sys/"; done   # home-screen art
cp -f "$EBOOT" "$TITLE/eboot.bin"
# The updater's CA bundle (ps5_update.c reads /app0/cacert.pem), from PacBrew as SMW's build does.
if [ -n "${PACBREW:-}" ] && [ -f "$PACBREW/etc/ca-bundle.crt" ]; then
    cp -f "$PACBREW/etc/ca-bundle.crt" "$TITLE/cacert.pem"
else
    echo "WARNING: no \$PACBREW/etc/ca-bundle.crt; the title has no cacert.pem and cannot update itself."
fi
chmod +x "$TITLE/eboot.bin"

if [ -f "$LIBC" ]; then
    cp -f "$LIBC" "$TITLE/sce_module/libc.prx"
else
    echo "WARNING: no libc.prx (looked for $LIBC)."
    echo "         Copy it from the payload SDK, or point PS5_LIBC_PRX at it."
    echo "         A title folder without sce_module/libc.prx generally will not launch."
fi

# The player's game goes in ROM/ (first boot builds dump/ from it, ps5-support.c rom_import);
# the optional HD texture download replaces "HD Textures/".
mkdir -p "$TITLE/ROM" "$TITLE/HD Textures"
cat > "$TITLE/ROM/README.txt" <<'TXT'
Put your own copy of Crimson Skies: High Road to Revenge (USA) here:
either the disc image (.iso) or the extracted disc folder (the one with default.xbe).
The first launch builds the game from it (this can take up to 20 minutes). After that you can delete it.
TXT
cat > "$TITLE/HD Textures/README.txt" <<'TXT'
Optional HD textures. Put the HD texture files here, or replace this folder
with the "HD Textures" folder from the HD textures download.
TXT

if [ -n "$DISC" ]; then
    mkdir -p "$TITLE/dump"
    [ -d "$DISC" ] || { echo "disc tree is not a directory: $DISC"; exit 1; }
    [ -f "$DISC/default.xbe" ] || { echo "no default.xbe in $DISC -- is that the extracted disc?"; exit 1; }
    echo "copying disc tree (this is the user's own data; it never leaves their console) ..."
    cp -R "$DISC/." "$TITLE/dump/"
fi

# --- checks -----------------------------------------------------------------
fail=0
elf_magic=$(head -c 4 "$TITLE/eboot.bin" | od -An -tx1 | tr -d ' \n')
# 7f454c46 = plain ELF, 4f153d1d = the signed title binary build-ps5.sh makes
# (ps5-native-tool self --magic 0x1D3D154F)
if [ "$elf_magic" != "7f454c46" ] && [ "$elf_magic" != "4f153d1d" ]; then
    echo "WARNING: eboot.bin is neither an ELF nor a signed PS5 binary (magic $elf_magic);"
    echo "         a Mach-O or PE build will not launch."
    fail=1
fi
python3 -c "import json,sys; json.load(open('$TITLE/sce_sys/param.json'))" 2>/dev/null \
    || { echo "param.json is not valid JSON"; exit 1; }

# The homebrew titles on the console all carry a 16-character contentId tail.
cid=$(sed -n 's/.*"contentId"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$TITLE/sce_sys/param.json" | head -1)
tail=${cid##*-}
if [ "${#tail}" -ne 16 ]; then
    echo "WARNING: contentId tail '$tail' is ${#tail} characters; the working titles use 16"
    fail=1
fi

# The ISO, if copied, is only needed for the first run; warn rather than delete.
if compgen -G "$TITLE/dump/*.iso" >/dev/null; then
    echo "note: an .iso is in dump/ -- the first run sets up game data from it and it can then be removed"
fi

echo
echo "title folder: $TITLE"
find "$TITLE" -maxdepth 2 -mindepth 1 | sed "s|$OUTDIR/||" | sort | sed 's/^/  /'
echo
echo "copy the $TITLE_ID folder to /data/homebrew/ on the console, then start it"
echo "through the payload the way Frequency and Rush 2 are started (see ps5/README.md)."
exit "$fail"
