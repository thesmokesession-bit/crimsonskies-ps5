#!/usr/bin/env bash
# upscale-movies.sh - Crimson Skies cutscenes (Bink .bik) -> HD video files.
#
# Offline, on the player's own machine, from the player's own extracted disc.
# Nothing is uploaded and nothing here ships with the game. Needs ffmpeg +
# ffprobe (Bink decode is built into ffmpeg). Upscaler: Real-ESRGAN ncnn-vulkan
# (free, uses any Vulkan GPU) found on PATH / $REALESRGAN, or downloaded once
# into a cache dir outside the repo (pinned release, SHA-256 checked); without
# it (or with --lanczos) ffmpeg's lanczos scaler is used.
#
#   CRIMSONSKIES_DIR=/path/to/disc renderer-vk/tools/upscale-movies.sh [options]
#     --height N      output height (default 2160; width keeps the movie's aspect: 640x480 -> 2880x2160)
#     --codec C       hevc (default) | h264
#     --lanczos       skip Real-ESRGAN, ffmpeg lanczos only (fast)
#     --model M       Real-ESRGAN model (default realesrgan-x4plus; realesr-animevideov3-x4 is faster)
#     --frames        also write <name>/NNNNNN.jpg + meta.txt (what the in-game prototype reads,
#                     renderer-vk/MOVIES-HD.md); large: ~0.5-1 MB per frame at 2160p
#     --only NAME     one movie (file name, any case, with or without .bik)
#     --no-download   never download Real-ESRGAN
# Output: $MOVIES_HD_DIR (default $CRIMSONSKIES_DIR/movies-hd)/<name lowercase>.mp4, video frame
# for frame with the .bik (same count, same rate), audio re-encoded lossless (ALAC: MP4 has no
# Bink audio mapping, so it cannot be stream-copied). Colour stays the decoder's SD (BT.601)
# matrix and is tagged so, so players do not shift it. Exit 1 if any movie failed.
set -euo pipefail

H=2160 CODEC=hevc UP=auto MODEL=realesrgan-x4plus FRAMES=0 ONLY="" DL=1
while [ $# -gt 0 ]; do
  case "$1" in
    --height) H=$2; shift ;;
    --codec) CODEC=$2; shift ;;
    --lanczos) UP=lanczos ;;
    --model) MODEL=$2; shift ;;
    --frames) FRAMES=1 ;;
    --only) ONLY=$(printf %s "${2%.[bB][iI][kK]}" | tr 'A-Z' 'a-z'); shift ;;
    --no-download) DL=0 ;;
    -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
    *) echo "unknown option $1 (--help)" >&2; exit 2 ;;
  esac
  shift
done

SRC=${CRIMSONSKIES_DIR:?set CRIMSONSKIES_DIR to the extracted disc folder}
OUT=${MOVIES_HD_DIR:-$SRC/movies-hd}
case "$(uname -s)" in
  Darwin) OS=macos; CACHE=${XDG_CACHE_HOME:-$HOME/Library/Caches}/crimsonskies-hd ;;
  MINGW*|MSYS*|CYGWIN*) OS=windows; CACHE=${XDG_CACHE_HOME:-${LOCALAPPDATA:-$HOME}}/crimsonskies-hd ;;
  *) OS=ubuntu; CACHE=${XDG_CACHE_HOME:-$HOME/.cache}/crimsonskies-hd ;;
esac
for t in ffmpeg ffprobe; do command -v $t >/dev/null || { echo "need $t (brew/apt/winget install ffmpeg)" >&2; exit 2; }; done
mkdir -p "$OUT" "$CACHE"

# Real-ESRGAN ncnn-vulkan v0.2.5.0 (xinntao/Real-ESRGAN release), SHA-256 of each zip.
ESR_URL=https://github.com/xinntao/Real-ESRGAN/releases/download/v0.2.5.0/realesrgan-ncnn-vulkan-20220424-$OS.zip
case $OS in
  macos)   ESR_SHA=e0ad05580abfeb25f8d8fb55aaf7bedf552c375b5b4d9bd3c8d59764d2cc333a ;;
  ubuntu)  ESR_SHA=e5aa6eb131234b87c0c51f82b89390f5e3e642b7b70f2b9bbe95b6a285a40c96 ;;
  windows) ESR_SHA=abc02804e17982a3be33675e4d471e91ea374e65b70167abc09e31acb412802d ;;
esac
sha256() { if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }

find_esrgan() {
  local e=${REALESRGAN:-} c="$CACHE/realesrgan/realesrgan-ncnn-vulkan"
  [ -n "$e" ] && [ -x "$e" ] && { echo "$e"; return; }
  command -v realesrgan-ncnn-vulkan 2>/dev/null && return
  [ $OS = windows ] && c=$c.exe
  [ -x "$c" ] && { echo "$c"; return; }
  [ $DL = 1 ] || return 0
  echo "downloading Real-ESRGAN ncnn-vulkan ($OS) to $CACHE/realesrgan" >&2
  curl -fsSL -o "$CACHE/esrgan.zip" "$ESR_URL" || { echo "download failed" >&2; return 0; }
  if [ "$(sha256 "$CACHE/esrgan.zip")" != "$ESR_SHA" ]; then
    echo "Real-ESRGAN zip checksum mismatch, not used" >&2; rm -f "$CACHE/esrgan.zip"; return 0
  fi
  rm -rf "$CACHE/realesrgan"; mkdir -p "$CACHE/realesrgan"
  unzip -q -o "$CACHE/esrgan.zip" -d "$CACHE/realesrgan" && rm -f "$CACHE/esrgan.zip" && chmod +x "$c" && echo "$c"
}
ESR=""
[ $UP = auto ] && ESR=$(find_esrgan)
[ -n "$ESR" ] && echo "upscaler: Real-ESRGAN $MODEL ($ESR)" || echo "upscaler: ffmpeg lanczos"

ENCS=$(ffmpeg -hide_banner -encoders 2>/dev/null)   # captured: grep -q on a pipe trips pipefail
enc() { case $ENCS in *" $1 "*) return 0 ;; esac; return 1; }
case $CODEC in
  hevc) if enc libx265; then VENC="-c:v libx265 -crf 18 -preset medium -tag:v hvc1 -x265-params log-level=error"
        elif enc hevc_videotoolbox; then VENC="-c:v hevc_videotoolbox -q:v 70 -tag:v hvc1"
        else echo "no HEVC encoder, using H.264"; CODEC=h264; fi ;;
esac
[ $CODEC = h264 ] && VENC="-c:v libx264 -crf 16 -preset medium"
# frame for frame: no duplicated/dropped frames (ffmpeg 5+: -fps_mode, older: -vsync)
case $(ffmpeg -hide_banner -h full 2>/dev/null) in *-fps_mode*) PASS="-fps_mode passthrough" ;; *) PASS="-vsync passthrough" ;; esac

nframes() { ffprobe </dev/null -v error -count_frames -select_streams v:0 -show_entries stream=nb_read_frames -of csv=p=0 "$1"; }

one() {   # $1 = .bik path; prints OK/FAIL line, returns nonzero on failure
  local in=$1 name w h rate n W tmp vin
  name=$(basename "$in"); name=$(printf %s "${name%.*}" | tr 'A-Z' 'a-z')
  IFS=, read -r w h rate < <(ffprobe -v error -select_streams v:0 -show_entries stream=width,height,r_frame_rate -of csv=p=0 "$in") || true
  [ -n "${w:-}" ] && [ -n "${h:-}" ] || { echo "FAIL $name: not a readable video"; return 1; }
  n=$(nframes "$in")
  W=$(( (H * w / h + 1) / 2 * 2 ))
  tmp=$(mktemp -d "$CACHE/work.XXXXXX")
  vin=(-i "$in")
  if [ -n "$ESR" ]; then
    mkdir -p "$tmp/in" "$tmp/up"
    ffmpeg -nostdin -v error -i "$in" -map 0:v:0 $PASS "$tmp/in/%06d.png" &&
      "$ESR" -i "$tmp/in" </dev/null -o "$tmp/up" -n "$MODEL" -s 4 -f jpg >"$tmp/esr.log" 2>&1 &&
      [ "$(ls "$tmp/up" | wc -l | tr -d ' ')" = "$n" ] &&
      vin=(-framerate "$rate" -i "$tmp/up/%06d.jpg") ||
      echo "  $name: Real-ESRGAN failed (see below), lanczos instead"; [ -s "$tmp/esr.log" ] && tail -2 "$tmp/esr.log" | sed 's/^/  /' >&2 || true
  fi
  if ffmpeg -nostdin -v error -y "${vin[@]}" -i "$in" -map 0:v:0 -map "1:a?" $PASS \
       -vf "scale=$W:$H:flags=lanczos,format=yuv420p" $VENC \
       -colorspace smpte170m -color_primaries smpte170m -color_trc smpte170m -color_range tv \
       -c:a alac -movflags +faststart \
       "$OUT/$name.mp4" && [ "$(nframes "$OUT/$name.mp4")" = "$n" ]; then
    if [ $FRAMES = 1 ]; then
      rm -rf "${OUT:?}/$name"; mkdir -p "$OUT/$name"
      ffmpeg -nostdin -v error -i "$OUT/$name.mp4" -map 0:v:0 $PASS -q:v 2 "$OUT/$name/%06d.jpg"
      printf 'fps %s\nsrc %sx%s\nsize %sx%s\nframes %s\n' "$rate" "$w" "$h" "$W" "$H" "$n" >"$OUT/$name/meta.txt"
    fi
    rm -rf "$tmp"
    echo "OK $name: ${w}x${h} -> ${W}x${H}, $n frames @ $rate, $CODEC"
  else
    rm -rf "$tmp"
    echo "FAIL $name: encode failed or frame count differs from the .bik ($n)"; return 1
  fi
}

found=0 bad=0
while IFS= read -r f; do
  b=$(basename "$f"); b=$(printf %s "${b%.*}" | tr 'A-Z' 'a-z')
  [ -n "$ONLY" ] && [ "$b" != "$ONLY" ] && continue
  found=$((found + 1))
  one "$f" || bad=$((bad + 1))
done < <(find "$SRC" -path "$OUT" -prune -o -type f -iname '*.bik' -print | sort)
[ $found -gt 0 ] || { echo "no .bik under $SRC"; exit 1; }
echo "$((found - bad))/$found movies in $OUT"
[ $bad = 0 ]
