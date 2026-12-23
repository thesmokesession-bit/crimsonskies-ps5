# Crimson Skies on renderer-vk: integration patch set

Switches the recompiled game from the CPU NV2A rasteriser to the Vulkan back end
in `renderer-vk/`, per `../INTEGRATION-PLAN.md`. Compiled in by
`-DCS_RENDERER_VK=ON` (default OFF), turned on at run time by
`RECOMP_RENDERER=vk`. Without both, the build and every run are as before.

| File | Applies to | What |
|---|---|---|
| `cs_vk.c`, `cs_vk.h` | built from here (CMake points at this folder) | game glue: env, window/display present, movie fit hooks |
| `main.diff` | `crimsonskies-recomp/` | `cs_vk_init_from_env()` before `xbox_HostWindowMain` |
| `manual.diff` | `crimsonskies-recomp/` | `recomp_lookup_manual` asks `cs_vk_movie_hook` first |
| `cmake.diff` | `crimsonskies-recomp/` | `CS_RENDERER_VK` option, sources, includes, Vulkan; PS5 forces it ON |
| `ps5-support.diff` | `crimsonskies-recomp/` | console env: `RECOMP_PB_EXEC=1`, `RECOMP_RENDERER=vk` (overwrite 0) |
| `0005-sdl-vulkan-window.patch` | `xboxrecomp/` (37b61d5) | SDL window with `SDL_WINDOW_VULKAN` + hook; Windows `xbox_HostWindowMain` |
| `cs_vk_smoke.c` | test only | cs_vk.c + patched fb_present_sdl.c on lavapipe/Xvfb, no game |

## Apply (order matters only for the build)

```sh
cd ~/…/crimsonskies-ps5          # the folder holding crimsonskies-recomp/, xboxrecomp/, renderer-vk/
I=renderer-vk/integration
(cd xboxrecomp && git apply ../$I/0005-sdl-vulkan-window.patch && cp ../$I/0005-sdl-vulkan-window.patch ../patches/)
(cd crimsonskies-recomp && for d in main manual cmake ps5-support; do patch -p1 < ../$I/$d.diff; done)
```

No regen is needed: the movie hooks go through `recomp_lookup_manual`, which
every `RECOMP_ICALL` consults first, and both hooked functions are reached only
through a vtable (no direct caller and no guarded ICALL arm names them in the
current gen/, grep). The wrappers call the generated bodies through
`recomp_lookup(va)` and name no `sub_` symbol, so `--exclude-manual` (being added
to regen.sh for widescreen) neither skips nor pins anything for them. If a later
regen adds a direct call to 0x00073250 or 0x00072B20, rung 4 shows `start`
without `stop`; then list both in `--manual-functions` so direct calls route
through the override too.

## Build on the Mac

```sh
brew install vulkan-loader molten-vk vulkan-headers
cmake -S crimsonskies-recomp -B crimsonskies-recomp/build-mac \
      -DCS_RENDERER_VK=ON -DCMAKE_PREFIX_PATH=/opt/homebrew
cmake --build crimsonskies-recomp/build-mac -j
```

If a run prints `VkResult -9` (no driver), point the loader at MoltenVK:
`export VK_ICD_FILENAMES=$(find $(brew --prefix molten-vk) -name '*icd.json' | head -1)`.
Windowed runs: `cs_vk.c` sets `SDL_VULKAN_LIBRARY=/opt/homebrew/lib/libvulkan.1.dylib`
unless already set, so SDL loads the same loader the game links.

PS5: `crimsonskies-recomp/ps5/build-ps5.sh` as before; `ps5-vk.cmake` now forces
`CS_RENDERER_VK=ON`, the Vulkan headers come from `$RADV_ROOT/include` (INFERRED
path) and the symbols from the RADV archive link-vk.sh already takes.

## Run-time switches

| Env | Default | Effect |
|---|---|---|
| `RECOMP_RENDERER=vk` | off | use the Vulkan back end (needs `RECOMP_PB_EXEC=1`; a `[VK] … needs RECOMP_PB_EXEC=1` line says it is missing) |
| `RECOMP_RENDER_W`, `RECOMP_RENDER_H` | window/display size; headless: guest size | internal render size, e.g. 3840 2160 |
| `RECOMP_MOVIE_FIT=aspect\|fill` | aspect | fit while a MoviePlayer exists; `fill` if the widescreen hooks pillarbox movies themselves |
| `NV2A_PRESENT_FIT=fill\|aspect` | fill | fit outside movies (renderer-vk) |
| `NV2A_PRESENT_MODE=mailbox\|immediate` | FIFO | present mode (renderer-vk) |
| `RECOMP_ASPECT=W:H\|auto` | 4:3 | widescreen hooks; `auto` takes the screen's ratio (display mode in fullscreen), stock 4:3 with no Vulkan window |
| `RECOMP_HDR=1\|pq\|scrgb` | off | HDR output when the surface offers it, else SDR plus one log line of the formats offered |
| `RECOMP_HDR_PAPER_WHITE`, `RECOMP_HDR_PEAK`, `RECOMP_HDR_HIGHLIGHTS` | 203, 1000, 1 | HDR nits and highlight lift (0 keeps menu white at paper white) |
| `RECOMP_PULP=0..1`, `RECOMP_PULP_GRAIN` | 0 | 1930s pulp look: bloom, light shafts, warm grade, vignette, grain; 0 is bit-identical to off |
| `RECOMP_CLASSIC=1` | 0 | start in classic: 640x480, nearest, 4:3, no packs, no pulp; live switch `cs_vk_set_classic()` |

## Verification ladder (one change per rung; stop at the first failure)

All from `crimsonskies-ps5/`. Deciding number for rungs 0-4 is **flips per wall
second** = the flip count in the last `[GPU] … (F flips)` line / the run's seconds
(the printed fps uses `clock()`, CPU time over all threads; ignore it):

```sh
fps() { f=$(grep -o '([0-9]* flips)' crimsonskies-recomp/$1.log | tail -1 | tr -dc 0-9); echo "$1: $f flips / $2 s = $(echo "scale=2; $f/$2" | bc)"; }
```

| # | Command | Deciding number | Pass |
|---|---|---|---|
| 0 | `./scripts/run-headless.sh 120 r0_sw; fps r0_sw 120; grep -c '\[VK\]' crimsonskies-recomp/r0_sw.log` | flips/s; `[VK]` lines | ~1.2-1.6 flips/s (PROGRESS.md:1802); **0** `[VK]` lines |
| 1 | `./scripts/run-headless.sh 120 r1_vk RECOMP_RENDERER=vk; fps r1_vk 120; grep -c '\[VK\] backend registered' crimsonskies-recomp/r1_vk.log` | registered count, flips/s | exactly **1**; flips/s > r0. `[VKBE] Vulkan bring-up failed` = MoltenVK not found (see Build) |
| 2 | `mkdir -p crimsonskies-recomp/d2sw crimsonskies-recomp/d2vk; ./scripts/run-headless.sh 30 r2_sw RECOMP_FB_DUMP_FLIPS=1 RECOMP_FB_DUMP=d2sw/f; ./scripts/run-headless.sh 30 r2_vk RECOMP_FB_DUMP_FLIPS=1 RECOMP_FB_DUMP=d2vk/f RECOMP_RENDERER=vk`, then the snippet below | mean abs diff per channel over matching flip indices | **<= 3/255** (DESIGN.md Gate 1.2) |
| 3 | `./scripts/run-headless.sh 120 r3_s1 RECOMP_RENDERER=vk RECOMP_RENDER_W=640 RECOMP_RENDER_H=480; ./scripts/run-headless.sh 120 r3_s6 RECOMP_RENDERER=vk RECOMP_RENDER_W=3840 RECOMP_RENDER_H=2160; fps r3_s1 120; fps r3_s6 120` | flips/s at 4K / flips/s at 640x480 | ratio **~1** on a GPU; a big drop = readback/upload cost |
| 4 | `./scripts/run-headless.sh 120 r4_mv RECOMP_RENDERER=vk; grep -c '\[MOVIE\] start' crimsonskies-recomp/r4_mv.log; grep -c '\[MOVIE\] stop' crimsonskies-recomp/r4_mv.log` | start, stop counts | start **>= 1** and stop **== start** |
| 5 | windowed, by hand (run-headless.sh unsets the window): `cd crimsonskies-recomp && RECOMP_FB_WINDOW=1 RECOMP_FULLSCREEN=1 RECOMP_PB_EXEC=1 RECOMP_AC97_READY=1 RECOMP_RENDERER=vk CRIMSONSKIES_DIR=../disc CRIMSONSKIES_SAVE=$PWD/saves ./build-mac/src/game/crimsonskies 2>&1 \| tee r5_win.log`; then `grep '\[VK\] present' r5_win.log` | the `[VK] present WxH` line; window-title FPS | **3840x2160** on a 4K display (fullscreen, HiDPI); title FPS **> 30** (GATES.md G6). Movies show bars, gameplay fills |
| 6 | PS5: `crimsonskies-recomp/ps5/build-ps5.sh`, upload + launch with the ps5upload tools (no FTP), read `crimsonskies.log` | `[VK] display 3840x2160`; flips/s; ps5upload `hw_fps` | display line present; flips/s **> 30** |

Rung 2 comparison (24-bit BMPs from `RECOMP_FB_DUMP`, same flip index in both runs):

```sh
python3 - crimsonskies-recomp/d2sw crimsonskies-recomp/d2vk <<'EOF'
import sys, os, struct
a, b = sys.argv[1:3]; tot = n = 0
for f in sorted(set(os.listdir(a)) & set(os.listdir(b))):
    x, y = open(os.path.join(a, f), 'rb').read(), open(os.path.join(b, f), 'rb').read()
    ox, oy = struct.unpack_from('<I', x, 10)[0], struct.unpack_from('<I', y, 10)[0]
    if x[18:26] != y[18:26]: continue          # different size: skip
    p, q = x[ox:], y[oy:]
    tot += sum(abs(i - j) for i, j in zip(p, q)); n += min(len(p), len(q))
print(f"frames compared: {len(set(os.listdir(a)) & set(os.listdir(b)))}  mean abs diff/channel: {tot / max(n, 1):.2f} /255")
EOF
```

Glue test without the game (`cs_vk_smoke.c`; Linux, lavapipe + Xvfb, from
`crimsonskies-ps5/` with 0005 applied). Passed in the cloud (ledger GATES-int G83-G86):

```sh
R=renderer-vk; S=xboxrecomp/src
gcc -std=gnu11 -I$R -I$R/shaders -I$R/integration -I$S/kernel -I$S/video -I$S/input -I$S $(sdl2-config --cflags) \
    $R/integration/cs_vk_smoke.c $R/integration/cs_vk.c $S/video/fb_present_sdl.c \
    $R/nv2a_backend_vk.c $R/nv2a_vk_device.c $R/nv2a_vk_present.c \
    $(sdl2-config --libs) -lvulkan -lm -lpthread -o /tmp/cs_vk_smoke
for m in off headless fallback; do xvfb-run -a /tmp/cs_vk_smoke $m; done
RECOMP_WINDOW_SCALE=1 RECOMP_RENDER_W=640 RECOMP_RENDER_H=240 xvfb-run -a /tmp/cs_vk_smoke window   # CS_VK_SMOKE_OK window
```
