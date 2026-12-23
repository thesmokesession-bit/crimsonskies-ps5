#!/bin/sh
# run.sh [baseline apu dir]: the APU audio checks, synthetic voices only.
# With a baseline (the apu/ tree before the audio change) it also proves the
# default output bit-identical and compares CPU per frame. Needs gcc, python3
# with numpy. Prints AUDIO_OK at the end, or the first failing check.
set -e
T=$(cd "$(dirname "$0")" && pwd); A=$(dirname "$T"); S=$(dirname "$A")
W=${TMPDIR:-/tmp}/apu_audio_test.$$; mkdir -p "$W"
build() {
    gcc -O2 -w -I"$1" -I"$S/nv2a" -I"$S" -I"$S/platform" \
        "$T/apu_audio_test.c" "$1/apu_vp.c" "$1/apu_dsp.c" -o "$2" -lm
}
build "$A" "$W/new"
M="python3 $T/measure.py"
fail() { echo "FAIL: $*"; exit 1; }
q() { "$@" 2>/dev/null; }

if [ -n "$1" ]; then
    build "$1" "$W/base"
    q "$W/base" scene "$W/b.raw"; q "$W/new" scene "$W/n.raw"
    cmp "$W/b.raw" "$W/n.raw" || fail "default output differs from the baseline"
    echo "bit-identical: default scene (3 2D + 2 3D + 1 guest-HRTF voice, 2 s) matches the baseline"
fi
RECOMP_AUDIO_HEADPHONES=0 RECOMP_AUDIO_RESAMPLER=linear RECOMP_AUDIO_VOLUME_MASTER=100 \
RECOMP_AUDIO_VOLUME_MUSIC=100 RECOMP_AUDIO_VOLUME_EFFECTS=100 RECOMP_AUDIO_VOLUME_VOICE=100 \
    q "$W/new" scene "$W/e.raw"
q "$W/new" scene "$W/n.raw"
cmp "$W/n.raw" "$W/e.raw" || fail "explicit defaults differ from unset"

echo "resampler THD+N (dB), linear -> sinc:"
for t in "22050 1000" "22050 5000" "22050 9000" "32000 3000" "32000 10000" "44100 1000" "44100 15000" "48000 1000"; do
    set -- $t
    q "$W/new" tone $1 $2 "$W/l.raw"
    RECOMP_AUDIO_RESAMPLER=sinc q "$W/new" tone $1 $2 "$W/s.raw"
    l=$($M thdn "$W/l.raw" $2); s=$($M thdn "$W/s.raw" $2)
    echo "  src $1 Hz, tone $2 Hz: $l -> $s"
    python3 -c "import sys; sys.exit(not ($s <= $l + 0.5))" || fail "sinc worse than linear at $1/$2"
done
for t in "22050 5000" "32000 10000"; do
    set -- $t
    q "$W/new" tone $1 $2 "$W/l.raw"; RECOMP_AUDIO_RESAMPLER=sinc q "$W/new" tone $1 $2 "$W/s.raw"
    python3 -c "import sys; sys.exit(not ($($M thdn "$W/s.raw" $2) <= $($M thdn "$W/l.raw" $2) - 20))" \
        || fail "sinc not 20 dB better at $1/$2"
done
q "$W/new" tone 44100 1000 "$W/l.raw" 1; RECOMP_AUDIO_RESAMPLER=sinc q "$W/new" tone 44100 1000 "$W/s.raw" 1
echo "  across a loop point (1 s loop, 44.1 kHz, 1 kHz): $($M thdn "$W/l.raw" 1000) -> $($M thdn "$W/s.raw" 1000)"
python3 -c "import sys; sys.exit(not ($($M thdn "$W/s.raw" 1000) < -60))" || fail "sinc clicks at the loop point"

echo "3D voice, null HRTF, panned on bins 6-9 (ILD = R over L dB, ITD = samples L lags):"
for c in "centre 0 0 4095 4095 0 0" "front-R 4095 0 4095 4095 6 9" "side-R 4095 0 4095 0 9 9" "back-R 4095 4095 4095 0 12 25" "front-L 0 4095 4095 4095 -6 -9" "back-L 4095 4095 0 4095 -12 -25"; do
    set -- $c
    RECOMP_AUDIO_HEADPHONES=1 q "$W/new" pan $2 $3 $4 $5 "$W/p.raw"
    r=$($M pan "$W/p.raw"); echo "  headphones $1: $r"
    python3 - "$r" $6 $7 <<'PY' || fail "headphones $1"
import sys, re
ild, itd = map(float, re.findall(r'=(-?[\d.]+)', sys.argv[1])); lo_ild, lo_itd = float(sys.argv[2]), float(sys.argv[3])
ok = (abs(ild) < 0.5 and itd == 0) if lo_ild == 0 else (ild * lo_ild > 0 and abs(ild) >= abs(lo_ild) and itd * lo_itd > 0 and abs(itd) >= abs(lo_itd))
sys.exit(not ok)
PY
done
q "$W/new" pan 0 0 4095 4095 "$W/c0.raw"; RECOMP_AUDIO_HEADPHONES=1 q "$W/new" pan 0 0 4095 4095 "$W/c1.raw"
lv=$(python3 -c "
import numpy as np
a=np.fromfile('$W/c0.raw','<i2').astype(float); b=np.fromfile('$W/c1.raw','<i2').astype(float)
print('%.2f' % (10*np.log10((b[32000:]**2).mean()/(a[32000:]**2).mean())))")
echo "  centred 3D voice, headphones vs stereo level: $lv dB"
python3 -c "import sys; sys.exit(not abs($lv) < 0.5)" || fail "headphone level"
q "$W/new" ghrtf "$W/g0.raw"; RECOMP_AUDIO_HEADPHONES=1 q "$W/new" ghrtf "$W/g1.raw"
gd=$(python3 -c "
import numpy as np
a=np.fromfile('$W/g0.raw','<i2').astype(int); b=np.fromfile('$W/g1.raw','<i2').astype(int); print(np.abs(a-b).max())")
echo "  guest-HRTF voice, headphones on vs off: max diff $gd LSB (not filtered twice; float sum order only)"
[ "$gd" -le 1 ] || fail "guest-HRTF voice changed under headphones"

echo "volume categories (music 1 kHz stereo ADPCM 48k, voice 2.31 kHz mono PCM 22.05k, effects 3.47 kHz 3D ADPCM 32k):"
q "$W/new" cat "$W/k0.raw"; base=$($M cat "$W/k0.raw")
for e in "RECOMP_AUDIO_VOLUME_MUSIC=50 music 0.5" "RECOMP_AUDIO_VOLUME_VOICE=25 voice 0.25" \
         "RECOMP_AUDIO_VOLUME_EFFECTS=0 effects 0" "RECOMP_AUDIO_VOLUME_MASTER=50 master 0.5"; do
    set -- $e
    env $1 "$W/new" cat "$W/k.raw" 2>/dev/null; r=$($M cat "$W/k.raw"); echo "  $1: $r"
    python3 - "$base" "$r" $2 $3 <<'PY' || fail "category gain $1"
import sys, math
b = dict(x.split('=') for x in sys.argv[1].split()); r = dict(x.split('=') for x in sys.argv[2].split())
cat, g = sys.argv[3], float(sys.argv[4])
for k in b:
    want = g if (k == cat or cat == 'master') else 1.0
    got = float(r[k]) / float(b[k])
    ok = got < 0.01 if want == 0 else abs(20 * math.log10(got / want)) < 0.5
    if not ok: sys.exit('%s: gain %.3f, want %.3f' % (k, got, want))
PY
done

echo "CPU, best of 5 x 1500 frames, ns per 32-sample frame (real time: 666667):"
for n in 16 64; do
    for mode in default headphones sinc all; do
        case $mode in
        default) e=X=1;; headphones) e=RECOMP_AUDIO_HEADPHONES=1;; sinc) e=RECOMP_AUDIO_RESAMPLER=sinc;;
        all) e="RECOMP_AUDIO_HEADPHONES=1 RECOMP_AUDIO_RESAMPLER=sinc RECOMP_AUDIO_VOLUME_MUSIC=80";;
        esac
        best=999999999
        for i in 1 2 3 4 5; do v=$(env $e "$W/new" bench $n 2>/dev/null | sed 's/.*=//'); [ "$v" -lt "$best" ] && best=$v; done
        line="  voices $n $mode: $best"
        if [ -n "$1" ] && [ $mode = default ]; then
            bb=999999999
            for i in 1 2 3 4 5; do v=$("$W/base" bench $n 2>/dev/null | sed 's/.*=//'); [ "$v" -lt "$bb" ] && bb=$v; done
            line="$line (baseline $bb)"
        fi
        echo "$line"
    done
done
rm -rf "$W"
echo AUDIO_OK
