#!/bin/sh
# hd-pack.sh - turn an NV2A_TEX_DUMP folder into an NV2A_TEX_PACK folder: menu/UI textures
# upscaled 4x with Real-ESRGAN (realesrgan-ncnn-vulkan; Vulkan, Metal via MoltenVK on macOS).
#
#   tools/hd-pack.sh <dump_dir> <pack_dir>
#
# Keeps dumps named <hash16>_<w>x<h>_<fmt>.png (the back end's names) whose format is in
# HDPACK_FMTS and whose sides are within HDPACK_MIN..HDPACK_MAX, upscales RGB and alpha
# separately (alpha as a grey image, so glyph edges in menu text get the model too, not a
# plain resize) and writes <pack_dir>/<same name>. A name already in the pack is left alone,
# so a re-run after a new dump only does the new textures, and hand-made replacements stay.
#
# Env (defaults from the Crimson Skies menu logs, TEXUSE): HDPACK_FMTS="06 0c 0f 1d 1e"
# (A8R8G8B8 swizzled, DXT1, DXT5, A4R4G4B4 linear = the menu text, X8R8G8B8 linear),
# HDPACK_MIN=32 (256x32 button legends), HDPACK_MAX=1024, HDPACK_MODEL=realesrgan-x4plus-anime (line art, text),
# HDPACK_UPSCALER=<binary> (default: PATH, then the cache, else the pinned download),
# HDPACK_MODELS=<dir> (default: models/ beside the binary), HDPACK_CACHE=<dir>
# (default ${XDG_CACHE_HOME:-$HOME/.cache}/hd-pack: outside the repo, nothing here is committed).
#
# Local only: textures never leave this machine. The one network use is the first-run
# download of the upscaler release zip from GitHub, checked against a pinned sha256.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
[ $# = 2 ] || { echo "usage: $0 <dump_dir> <pack_dir>" >&2; exit 1; }
DUMP=$1; PACK=$2
[ -d "$DUMP" ] || { echo "hd-pack: no dump dir $DUMP" >&2; exit 1; }
# a prepared dump folder may carry its own settings (the runner's hdpack line passes no env)
[ -f "$DUMP/.hdpack" ] && . "$DUMP/.hdpack"
FMTS=${HDPACK_FMTS:-06 0c 0f 1d 1e}; MIN=${HDPACK_MIN:-32}; MAX=${HDPACK_MAX:-1024}
MODEL=${HDPACK_MODEL:-realesrgan-x4plus-anime}
CACHE=${HDPACK_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/hd-pack}
mkdir -p "$PACK" "$CACHE"

# ---- the upscaler: given, on PATH, cached, or downloaded once (pinned) ----------------
UP=${HDPACK_UPSCALER:-$(command -v realesrgan-ncnn-vulkan || true)}
if [ -z "$UP" ]; then
  UP=$CACHE/realesrgan/realesrgan-ncnn-vulkan
  if [ ! -x "$UP" ]; then
    case $(uname -s) in
      Darwin) Z=realesrgan-ncnn-vulkan-20220424-macos.zip
              SUM=e0ad05580abfeb25f8d8fb55aaf7bedf552c375b5b4d9bd3c8d59764d2cc333a ;;
      Linux)  Z=realesrgan-ncnn-vulkan-20220424-ubuntu.zip
              SUM=e5aa6eb131234b87c0c51f82b89390f5e3e642b7b70f2b9bbe95b6a285a40c96 ;;
      *) echo "hd-pack: no upscaler build for $(uname -s); set HDPACK_UPSCALER" >&2; exit 1 ;;
    esac
    echo "hd-pack: downloading $Z (Real-ESRGAN v0.2.5.0, once) into $CACHE"
    curl -fsSL -o "$CACHE/$Z" "https://github.com/xinntao/Real-ESRGAN/releases/download/v0.2.5.0/$Z"
    GOT=$( (sha256sum "$CACHE/$Z" 2>/dev/null || shasum -a 256 "$CACHE/$Z") | cut -d' ' -f1)
    [ "$GOT" = "$SUM" ] || { rm -f "$CACHE/$Z"; echo "hd-pack: $Z sha256 $GOT, expected $SUM: refused" >&2; exit 1; }
    rm -rf "$CACHE/realesrgan"; mkdir -p "$CACHE/realesrgan"
    unzip -q -o "$CACHE/$Z" -d "$CACHE/realesrgan"
    chmod +x "$UP"
    if [ "$(uname -s)" = Darwin ]; then   # unsigned universal binary: arm64 needs at least an ad-hoc signature
      xattr -d com.apple.quarantine "$UP" 2>/dev/null || true
      codesign -v "$UP" 2>/dev/null || codesign --force -s - "$UP"
    fi
  fi
fi
MODELS=${HDPACK_MODELS:-$(dirname "$UP")/models}

# ---- the alpha split/merge helper (vendored stb), built once into the cache -----------
HA=$CACHE/hd_alpha
if [ ! -x "$HA" ] || [ "$HERE/hd_alpha.c" -nt "$HA" ]; then
  cc -O2 -o "$HA" "$HERE/hd_alpha.c" -lm
fi

# ---- select ----------------------------------------------------------------------------
T=$(mktemp -d "${TMPDIR:-/tmp}/hdpack.XXXXXX"); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/rgb" "$T/a" "$T/rgbu" "$T/au"
sel=0; have=0; skip=0
for f in "$DUMP"/*.png; do
  [ -e "$f" ] || continue
  n=$(basename "$f")
  set -- $(echo "$n" | sed -n 's/^[0-9a-f]\{16\}_\([0-9]\{1,5\}\)x\([0-9]\{1,5\}\)_\([0-9a-f][0-9a-f]\)\.png$/\1 \2 \3/p')
  [ $# = 3 ] || { skip=$((skip + 1)); continue; }
  case " $FMTS " in *" $3 "*) ;; *) skip=$((skip + 1)); continue ;; esac
  if [ "$1" -lt "$MIN" ] || [ "$2" -lt "$MIN" ] || [ "$1" -gt "$MAX" ] || [ "$2" -gt "$MAX" ]; then skip=$((skip + 1)); continue; fi
  if [ -e "$PACK/$n" ]; then have=$((have + 1)); continue; fi
  rc=0; "$HA" split "$f" "$T/rgb/$n" "$T/a/$n" || rc=$?
  [ $rc = 0 ] || [ $rc = 3 ] || { echo "hd-pack: cannot split $n" >&2; exit 1; }
  sel=$((sel + 1))
done
echo "hd-pack: $sel to upscale, $have already in $PACK, $skip skipped (format/size/name)"
[ $sel -gt 0 ] || exit 0

# ---- upscale (one model load per folder), merge ---------------------------------------
"$UP" -i "$T/rgb" -o "$T/rgbu" -n "$MODEL" -s 4 -m "$MODELS" -f png >"$T/log" 2>&1 || { cat "$T/log" >&2; exit 1; }
if [ -n "$(ls "$T/a")" ]; then
  "$UP" -i "$T/a" -o "$T/au" -n "$MODEL" -s 4 -m "$MODELS" -f png >"$T/log" 2>&1 || { cat "$T/log" >&2; exit 1; }
fi
done_n=0; bad=0
for f in "$T"/rgb/*.png; do
  n=$(basename "$f")
  if [ ! -e "$T/rgbu/$n" ]; then echo "hd-pack: no output for $n" >&2; bad=$((bad + 1)); continue; fi
  if [ -e "$T/a/$n" ]; then
    "$HA" merge "$T/rgbu/$n" "$T/au/$n" "$PACK/$n" || { bad=$((bad + 1)); continue; }
  else
    cp "$T/rgbu/$n" "$PACK/$n"            # opaque: RGB only (the back end reads alpha 255)
  fi
  done_n=$((done_n + 1))
done
echo "hd-pack: wrote $done_n to $PACK ($bad failed), model $MODEL x4"
[ $bad = 0 ]
