#!/bin/sh
# Cloud test of upscale-movies.sh (lanczos fallback) + the movie_hd prototype, on
# synthetic clips (ffmpeg testsrc, hue turned 40 deg a frame so neighbours differ) named .bik:
# ffmpeg probes content, not the name.
# $1: scratch dir (made fresh). Prints MOVIES_HD_TOOL_OK and MOVIES_HD_PROTO_OK.
set -e
T=${1:?scratch dir}; H=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$T/disc/bink1"
ffmpeg -nostdin -v error -y -f lavfi -i testsrc=size=640x480:rate=15,hue=H=n*0.7 -f lavfi -i sine=frequency=440:sample_rate=22050 \
  -t 2 -c:v mpeg4 -q:v 2 -c:a pcm_s16le -f matroska "$T/disc/bink1/AttractMode.bik"
ffmpeg -nostdin -v error -y -f lavfi -i testsrc2=size=640x480:rate=30000/1001 -t 1 -c:v mpeg4 -q:v 2 -f matroska "$T/disc/bink1/LoadScreen.bik"
CRIMSONSKIES_DIR="$T/disc" XDG_CACHE_HOME="$T/cache" "$H/upscale-movies.sh" --lanczos --frames
O="$T/disc/movies-hd"
ok=1
for n in attractmode loadscreen; do
  s=$(ffprobe -v error -show_entries stream=codec_name,width,height,nb_frames -of csv=p=0 "$O/$n.mp4" | tr '\n' ' ')
  j=$(ls "$O/$n" | grep -c jpg)
  echo "$n.mp4: $s; jpgs $j"
done
case "$(ffprobe -v error -show_entries stream=codec_name,width,height,nb_frames -of csv=p=0 "$O/attractmode.mp4" | tr '\n' ' ')" in
  "hevc,2880,2160,30 alac,"*) ;; *) ok=0 ;; esac
[ "$(ls "$O/attractmode" | grep -c jpg)" = 30 ] || ok=0
# frame-for-frame: HD scaled back vs the source, same index and shifted by one
p0=$(ffmpeg -nostdin -i "$O/attractmode.mp4" -i "$T/disc/bink1/AttractMode.bik" -lavfi "[0:v]scale=640:480:flags=area[a];[a][1:v]psnr" -f null - 2>&1 | grep -o ' y:[0-9.inf]*' | cut -d: -f2)
p1=$(ffmpeg -nostdin -i "$O/attractmode.mp4" -i "$T/disc/bink1/AttractMode.bik" -lavfi "[0:v]scale=640:480:flags=area,trim=start_frame=1,setpts=PTS-STARTPTS[a];[a][1:v]psnr" -f null - 2>&1 | grep -o ' y:[0-9.inf]*' | cut -d: -f2)
echo "luma PSNR HD->src same frame $p0 dB, shifted by one $p1 dB"
awk "BEGIN{exit !($p0 > 35 && $p0 > $p1 + 3)}" || ok=0
[ $ok = 1 ] && echo MOVIES_HD_TOOL_OK
ffmpeg -nostdin -v error -y -i "$T/disc/bink1/AttractMode.bik" -f rawvideo -pix_fmt rgb24 "$T/src.rgb"
cc -O2 -std=c11 -Wall -Wextra -Werror -DMOVIE_HD_STB_IMPL "$H/movie_hd.c" "$H/movie_hd_test.c" -lm -o "$T/movie_hd_test" 2>&1 | grep -v "stb_image.h" || true
"$T/movie_hd_test" "$O" "$T/src.rgb" 640 480
