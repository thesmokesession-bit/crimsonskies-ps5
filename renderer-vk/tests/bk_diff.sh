#!/bin/sh
# Run scenario $1 through the CPU rasteriser and through the Vulkan back end, then compare.
# $1 = scaled: untex/tex/rc at 4x (384x256) and non-uniform 6x4.5 (576x288), high-res
# image vs the CPU drawing the same size (and both box-downsampled), plus `persist` at 4x. Prints BK_SCALED_OK, BK_PERSIST_OK.
# $1 = flip2: two surfaces alternating over 4 frames at 4x, per-surface persistence and no
# round trip through guest memory (perf step). Prints BK_FLIP2_OK. texcache goes the plain way.
cd "$(dirname "$0")/.."
B=${BK_BIN:-tests/bk_diff}
# tex step (bk_diff.c "tex step"): texdump, texpack, bilinear, aniso. Prints BK_<NAME>_OK.
if [ "$1" = texdump ]; then     # one PNG per unique texture; a re-run writes none
  d=$(mktemp -d /tmp/bk_dump.XXXXXX); f=0
  for s in texcache rc3; do NV2A_TEX_DUMP=$d $B $s vk /tmp/bk_td_$s.bin | grep texstats; done
  n1=$(ls $d | wc -l)
  for s in texcache rc3; do NV2A_TEX_DUMP=$d $B $s vk /tmp/bk_td_$s.bin | grep texstats | tee /tmp/bk_td.out; grep -q 'dumped 0,' /tmp/bk_td.out || f=1; done
  n2=$(ls $d | wc -l)
  ls $d | sed 's/^/  /'
  echo "texdump: $n1 PNGs after first runs (tex, tex rewritten, rc3 stage 0, stages 1-2 share one), $n2 after re-runs"
  [ $f = 0 ] && [ "$n1" = 4 ] && [ "$n2" = 4 ] && echo BK_TEXDUMP_OK && exit 0
  exit 1
fi
if [ "$1" = texpack ]; then     # a 4x nearest pack renders identically (stages 0-3, wrap/mirror/clamp); recoloured changes the textured region
  d=$(mktemp -d /tmp/bk_dump.XXXXXX); p=$(mktemp -d /tmp/bk_pack.XXXXXX); q=$(mktemp -d /tmp/bk_recol.XXXXXX); f=0
  NV2A_TEX_DUMP=$d $B tex vk /tmp/bk_tp_tex.bin >/dev/null || exit 1
  BK_TEX_ADDR=0x303 NV2A_TEX_DUMP=$d $B tex vk /tmp/bk_tp_clamp.bin >/dev/null || exit 1
  BK_RC_ST3=1 NV2A_TEX_DUMP=$d $B rc3 vk /tmp/bk_tp_rc3.bin >/dev/null || exit 1
  for n in $(ls $d); do $B png4x $d/$n $p/$n && $B png4x $d/$n $q/$n recolour || exit 1; done
  NV2A_TEX_PACK=$p $B tex vk /tmp/bk_tpp_tex.bin | grep texstats
  BK_TEX_ADDR=0x303 NV2A_TEX_PACK=$p $B tex vk /tmp/bk_tpp_clamp.bin | grep texstats
  BK_RC_ST3=1 NV2A_TEX_PACK=$p $B rc3 vk /tmp/bk_tpp_rc3.bin | grep texstats
  for s in tex clamp rc3; do
    if cmp -s /tmp/bk_tp_$s.bin /tmp/bk_tpp_$s.bin; then echo "texpack $s: 4x pack bit-identical"
    else echo "texpack $s: 4x pack DIFFERS"; tests/bk_diff cmp $s /tmp/bk_tp_$s.bin /tmp/bk_tpp_$s.bin | head -1; f=1; fi
  done
  NV2A_TEX_PACK=$q $B tex vk /tmp/bk_tpq_tex.bin | grep texstats
  $B regcmp /tmp/bk_tp_tex.bin /tmp/bk_tpq_tex.bin || f=1
  [ $f = 0 ] && echo BK_TEXPACK_OK
  exit $f
fi
if [ "$1" = bilinear ]; then    # bilinear (wrap U, mirror V) vs a CPU reference; nearest must not pass it
  NV2A_TEX_FILTER=bilinear NV2A_TEX_ANISO=1 $B bilin vk /tmp/bk_bil.bin >/dev/null || exit 1
  $B bilin vk /tmp/bk_bilnear.bin >/dev/null || exit 1
  $B bilcmp /tmp/bk_bilnear.bin | sed 's/^/  nearest (control): /'
  $B bilcmp /tmp/bk_bil.bin || exit 1
  echo BK_BILINEAR_OK; exit 0
fi
if [ "$1" = aniso ]; then       # oblique plane: aniso 16 vs 1 (trilinear) against 64-sample CPU supersampling
  for a in 1 16; do NV2A_TEX_FILTER=trilinear NV2A_TEX_ANISO=$a $B aniso vk /tmp/bk_an$a.bin >/dev/null || exit 1; done
  RECOMP_RASTER_THREADS=1 BK_CPU_W=768 BK_CPU_H=512 BK_HI=/tmp/bk_anhi.bin $B aniso cpu /tmp/unused.bin >/dev/null 2>&1 || exit 1
  $B aniso vk /tmp/bk_annear.bin >/dev/null || exit 1
  $B anicmp /tmp/bk_annear.bin /tmp/bk_an16.bin /tmp/bk_anhi.bin | sed 's/aniso 1 /nearest /; s/^aniso: 1 vs/  info: nearest vs/'
  $B anicmp /tmp/bk_an1.bin /tmp/bk_an16.bin /tmp/bk_anhi.bin || exit 1
  echo BK_ANISO_OK; exit 0
fi
if [ "$1" = flip2 ]; then
  RECOMP_RASTER_THREADS=1 BK_CPU_W=384 BK_CPU_H=256 $B flip2 cpu /tmp/bk_f2cpu >/dev/null 2>&1 || exit 1
  NV2A_RENDER_W=384 NV2A_RENDER_H=256 $B flip2 vk /tmp/bk_f2vk >/tmp/bk_f2vk.out 2>&1; r=$?
  grep '^flip2' /tmp/bk_f2vk.out
  [ $r = 0 ] || exit 1
  exec tests/bk_diff f2cmp /tmp/bk_f2cpu /tmp/bk_f2vk
fi
if [ "$1" = wclip ]; then      # window clip: cpu vs the hand-drawn rects (1 and 4 raster threads), cpu vs vk native, 4x and 6x4.5
  f=0
  for t in 1 4; do RECOMP_RASTER_THREADS=$t $B wclip cpu /tmp/bk_cpu_wclip.bin >/dev/null 2>&1 || exit 1; $B wexp /tmp/bk_cpu_wclip.bin || f=1; done
  $B wclip vk /tmp/bk_vk_wclip.bin >/dev/null 2>&1 || exit 1
  $B wexp /tmp/bk_vk_wclip.bin || f=1
  $B cmp wclip-native /tmp/bk_cpu_wclip.bin /tmp/bk_vk_wclip.bin | grep -v _OK || f=1
  for wh in 384:256 576:288; do
    RECOMP_RASTER_THREADS=1 BK_CPU_W=${wh%:*} BK_CPU_H=${wh#*:} BK_HI=/tmp/bk_cpuhi_wclip.bin $B wclip cpu /tmp/unused.bin >/dev/null 2>&1 || exit 1
    NV2A_RENDER_W=${wh%:*} NV2A_RENDER_H=${wh#*:} BK_HI=/tmp/bk_hi_wclip.bin $B wclip vk /tmp/bk_vks_wclip.bin >/dev/null 2>&1 || exit 1
    $B scmp wclip /tmp/bk_cpu_wclip.bin /tmp/bk_cpuhi_wclip.bin /tmp/bk_hi_wclip.bin /tmp/bk_vk_wclip.bin 2>/dev/null | grep -v info || f=1
  done
  [ $f = 0 ] && echo BK_WCLIP_OK
  exit $f
fi
if [ "$1" = split ]; then      # split screen (two and four views of one surface): cpu vs vk native, 4x and 6x4.5
  f=0
  for s in split split4; do
    RECOMP_RASTER_THREADS=1 $B $s cpu /tmp/bk_cpu_$s.bin >/dev/null 2>&1 || exit 1
    $B $s vk /tmp/bk_vk_$s.bin >/dev/null 2>&1 || exit 1
    $B cmp $s-native /tmp/bk_cpu_$s.bin /tmp/bk_vk_$s.bin >/tmp/bk_split.out || f=1; grep -v _OK /tmp/bk_split.out
    for wh in 384:256 576:288; do
      RECOMP_RASTER_THREADS=1 BK_CPU_W=${wh%:*} BK_CPU_H=${wh#*:} BK_HI=/tmp/bk_cpuhi_$s.bin $B $s cpu /tmp/unused.bin >/dev/null 2>&1 || exit 1
      NV2A_RENDER_W=${wh%:*} NV2A_RENDER_H=${wh#*:} BK_HI=/tmp/bk_hi_$s.bin $B $s vk /tmp/bk_vks_$s.bin >/dev/null 2>&1 || exit 1
      $B scmp $s /tmp/bk_cpu_$s.bin /tmp/bk_cpuhi_$s.bin /tmp/bk_hi_$s.bin /tmp/bk_vk_$s.bin >/tmp/bk_split.out 2>/dev/null || f=1; grep -v info /tmp/bk_split.out
    done
  done
  [ $f = 0 ] && echo BK_SPLIT_OK
  exit $f
fi
if [ "$1" = rtt ]; then        # render target as texture: cpu vs vk native; 4x and 6x4.5 vs the cpu at that size, sharper than guest memory
  f=0
  RECOMP_RASTER_THREADS=1 $B rtt cpu /tmp/bk_cpu_rtt.bin >/dev/null 2>&1 || exit 1
  $B rtt vk /tmp/bk_vk_rtt.bin >/dev/null 2>&1 || exit 1
  $B cmp rtt-native /tmp/bk_cpu_rtt.bin /tmp/bk_vk_rtt.bin >/tmp/bk_rtt.out || f=1; grep -v _OK /tmp/bk_rtt.out
  for wh in 384:256 576:288; do
    RECOMP_RASTER_THREADS=1 BK_CPU_W=${wh%:*} BK_CPU_H=${wh#*:} BK_HI=/tmp/bk_cpuhi_rtt.bin $B rtt cpu /tmp/unused.bin >/dev/null 2>&1 || exit 1
    NV2A_RENDER_W=${wh%:*} NV2A_RENDER_H=${wh#*:} BK_HI=/tmp/bk_hi_rtt.bin $B rtt vk /tmp/bk_vks_rtt.bin >/dev/null 2>&1 || exit 1
    $B scmp rtt /tmp/bk_cpu_rtt.bin /tmp/bk_cpuhi_rtt.bin /tmp/bk_hi_rtt.bin /tmp/bk_vk_rtt.bin >/tmp/bk_rtt.out 2>/dev/null || f=1; grep -v info /tmp/bk_rtt.out
    $B rttcmp /tmp/bk_cpuhi_rtt.bin /tmp/bk_hi_rtt.bin /tmp/bk_vks_rtt.bin.b || f=1
    NV2A_TEX_FILTER=trilinear NV2A_RENDER_W=${wh%:*} NV2A_RENDER_H=${wh#*:} BK_HI=/tmp/bk_hi_rtt.bin $B rtt vk /tmp/bk_vks_rtt.bin >/dev/null 2>&1 || exit 1
    printf '  trilinear (the game default): '; $B rttcmp /tmp/bk_cpuhi_rtt.bin /tmp/bk_hi_rtt.bin /tmp/bk_vks_rtt.bin.b || f=1
  done
  [ $f = 0 ] && echo BK_RTT_OK
  exit $f
fi
if [ "$1" = scaled ]; then
  f=0
  for s in untex tex rc; do
    RECOMP_RASTER_THREADS=1 $B $s cpu /tmp/bk_cpu_$s.bin >/dev/null 2>&1 || exit 1
    $B $s vk /tmp/bk_vk_$s.bin >/dev/null 2>&1 || exit 1
    for wh in 384:256 576:288; do
      RECOMP_RASTER_THREADS=1 BK_CPU_W=${wh%:*} BK_CPU_H=${wh#*:} BK_HI=/tmp/bk_cpuhi_$s.bin $B $s cpu /tmp/unused.bin >/dev/null 2>&1 || exit 1
      NV2A_RENDER_W=${wh%:*} NV2A_RENDER_H=${wh#*:} BK_HI=/tmp/bk_hi_$s.bin $B $s vk /tmp/bk_vks_$s.bin >/dev/null 2>&1 || exit 1
      tests/bk_diff scmp $s /tmp/bk_cpu_$s.bin /tmp/bk_cpuhi_$s.bin /tmp/bk_hi_$s.bin /tmp/bk_vk_$s.bin 2>/dev/null || f=1
      tests/bk_diff wbq $s /tmp/bk_cpu_$s.bin /tmp/bk_cpuhi_$s.bin /tmp/bk_vks_$s.bin 2>/dev/null | sed 's/^/  guest memory: /'
    done
  done
  NV2A_RENDER_W=384 NV2A_RENDER_H=256 $B untex persist /tmp/bk_persist.bin 2>/dev/null || f=1
  [ $f = 0 ] && echo BK_SCALED_OK
  exit $f
fi
RECOMP_RASTER_THREADS=1 $B "$1" cpu "/tmp/bk_cpu_$1.bin" || exit 1
$B "$1" vk "/tmp/bk_vk_$1.bin" || exit 1
tests/bk_diff cmp "$1" "/tmp/bk_cpu_$1.bin" "/tmp/bk_vk_$1.bin"
