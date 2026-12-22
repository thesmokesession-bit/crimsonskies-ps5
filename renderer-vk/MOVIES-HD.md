# HD cutscenes (AI-upscaled Bink movies): design

Status: offline tool done and tested (cloud, lanczos fallback). In-game playback: design + a
tested frame-source prototype (`tools/movie_hd.[ch]`); the three hook diffs below are not
applied (one is in `nv2a_backend_vk.c`, another agent's file; one is in the toolkit). Nothing
is uploaded or shipped: the player runs the tool on their own extracted disc.

## 1. How the game plays movies today (MEASURED)

- Files: `d:\bink1\*.bik` opened through NtCreateFile from guest `0x001C576B`
  (`[FILE] d:\bink1\attractmode.bik (disp 1 opts 0x64 from 0x001C576B) -> 0x00000000`, Mac logs
  a1_base.log etc.). The disc has 22 of them in `disc/bink1/` (mixed case: `AttractMode.bik`;
  the game asks lower case).
- Decode: the guest decodes Bink itself (`sub_00072420` -> Bink `sub_00244CE0`, copy to texture
  `sub_00246180`) into one linear texture and draws it with the quad in `sub_00071E00`
  (DrawVerticesUP, return address `0x00071F4D`), phase6-render/WIDESCREEN.md section 5.
- That texture: `[TEXUSE] 0x81000080 640x480 fmt 0x1E lin` (0x1E = LIN_X8R8G8B8,
  nv2a_pb_exec.c:1198), rewritten every movie frame.
- MoviePlayer lifetime: create `0x00073250` / deleting dtor `0x00072B20`, already wrapped by
  `cs_vk_movie_hook` in `integration/cs_vk.c` (`[MOVIE] start/stop`).
- The Vulkan back end hashes each texture once per epoch; a rewritten movie texture re-hashes,
  is decoded and uploaded (`frame_tex`). A replacement of any size already works there:
  `NV2A_TEX_PACK` returns other pixels, and sampling stays `texel / size_original`
  (`norm_w`), so a 2880x2160 frame lines up with the 640x480 guest quad.

## 2. The smallest way in: substitute the movie texture's pixels

Same mechanism as texture packs, with frames picked by time instead of by hash. No change to
the guest, the movie quad, the widescreen pillarbox or the present fit.

### Hook A: which movie (toolkit, 4 lines)
`xboxrecomp/src/kernel/kernel_bridge.c`, NtCreateFile success path (the `[FILE] %s (disp %u
opts ...)` fprintf, :4797 on the Mac):
```c
void (*xbox_on_file_open)(const char *path);            /* NULL: no-op; file scope */
...
    if (status == 0 && xbox_on_file_open) xbox_on_file_open(path);
```
`cs_vk.c` sets it when `RECOMP_MOVIES_HD=1` and keeps the last path ending in `.bik`
(case-insensitive).

### Hook B: when (exists)
`movie_create` / `movie_delete` in `cs_vk.c` set / clear an atomic `s_movie_on` and reset the
frame source (`t0` unset).

### Hook C: the pixels (back end, 3 lines; owner of nv2a_backend_vk.c applies)
```c
/* nv2a_backend_vk.h */
typedef uint32_t *(*Nv2aVkTexOverride)(const Nv2aTexture *t, uint32_t *w, uint32_t *h);
void nv2a_backend_vk_set_tex_override(Nv2aVkTexOverride fn);   /* malloc'd ARGB or NULL */
/* nv2a_backend_vk.c, frame_tex, right after  px = tex_png(t, h, argb, &iw, &ih);  */
    if (!px && g_tex_override) px = g_tex_override(t, &iw, &ih);
```
Everything after that line already handles a replacement (new image when the size changes,
in-place upload after, `rep` = filtered sampling, stats).

### The override (cs_vk.c, ~15 lines, poll thread)
```c
static uint32_t *movie_tex(const Nv2aTexture *t, uint32_t *w, uint32_t *h)
{
    if (!atomic_load(&s_movie_on) || t->color != 0x1E) return NULL;
    if (!s_mhd_state) {                         /* first movie frame: open, start the clock */
        s_mhd_state = movie_hd_open(&s_mhd, hd_root, s_last_bik) ? 1 : -1;
        s_t0 = now_seconds();
    }
    if (s_mhd_state < 0 || t->width != s_mhd.sw || t->height != s_mhd.sh) return NULL;
    return movie_hd_frame(&s_mhd, movie_hd_index(&s_mhd, now_seconds() - s_t0), w, h);
}
```
`hd_root` = `$MOVIES_HD_DIR` or `$CRIMSONSKIES_DIR/movies-hd`. No HD file for a movie: the
guest frame shows, as today.

### Sync
Phase 1 (prototype): wall clock from the first uploaded movie frame, index =
`floor(t * fps)` from `meta.txt` (the .bik's own rate; the tool keeps frame count and rate,
checked). Bink paces to its audio clock and drops frames when slow, so wall time tracks what
the guest shows. Ceiling: a guest hitch at the start shifts every frame by the hitch.

Phase 2 (exact): wrap the Bink copy-to-texture `sub_00246180` (`_gen` wrapper + regen, like
cs_widescreen.c) and read the BINK handle's current frame (Bink 1 `BINK.FrameNum`, INFERRED at
+0x0C: needs one logged run to confirm) and use it as the index.

### Frame source per platform (no new runtime dependency)
- Prototype / PS5: `upscale-movies.sh --frames` JPEG sequence decoded by the stb_image the back
  end already links (`tools/movie_hd.c`). Disk heavy (roughly 0.2-1 MB per 2880x2160 frame).
  ponytail: synchronous decode on the poll thread (~30 ms per 4K-class frame on one core):
  add a one-frame decode-ahead thread if movies stutter.
- macOS / Windows later: decode the `.mp4` with the OS (AVFoundation `AVAssetReader`, Media
  Foundation `IMFSourceReader`), both system frameworks, behind the same
  `movie_hd_frame()` signature. Not built.

## 3. The tool (`tools/upscale-movies.sh`)

Finds every `*.bik` under `$CRIMSONSKIES_DIR` (any case, any depth), decodes with ffmpeg,
upscales with Real-ESRGAN ncnn-vulkan (PATH, `$REALESRGAN`, or downloaded once to
`~/Library/Caches/crimsonskies-hd` / `~/.cache/crimsonskies-hd`, release v0.2.5.0, zip SHA-256
pinned) or ffmpeg lanczos (`--lanczos`, or when Real-ESRGAN is missing/fails), encodes HEVC
(libx265, else VideoToolbox, else H.264) at 2160p keeping 4:3 (2880x2160), audio ALAC (MP4
has no Bink audio mapping, so it is lossless re-encode, not a stream copy), frame for frame
(count checked against the .bik, mismatch = FAIL). Output `<data dir>/movies-hd/<name>.mp4`
(+ `<name>/NNNNNN.jpg` and `meta.txt` with `--frames`).
Cloud test: `tools/test-movies.sh <scratch>` (MOVIES_HD_TOOL_OK, MOVIES_HD_PROTO_OK).

## 4. Runs needed (lead)

1. Mac: `CRIMSONSKIES_DIR=disc renderer-vk/tools/upscale-movies.sh --only attractmode --frames`
   (downloads Real-ESRGAN once; Real-ESRGAN path untested in the cloud) -> `OK attractmode:
   640x480 -> 2880x2160, N frames`; then without `--only` for all 22.
2. After hooks A-C: `RECOMP_RENDERER=vk RECOMP_MOVIES_HD=1` windowed, attract movie: the
   movie is sharp, timing matches audio; `[MOVIE] start` then an `[MOVIE] hd <name> N frames`
   log line to add with the override.
3. Phase 2 probe: log `MEM32(bink + 0x0C)` per copy-to-texture call; it must count 1..Frames.
