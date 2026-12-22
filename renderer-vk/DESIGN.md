# NV2A Vulkan backend: file-level design

Re-scope of the original Task 3. The console renderer is not a D3D8->Vulkan
backend for `xboxrecomp/src/d3d/d3d8_gl.c`: Crimson Skies does not import the
D3D8 ordinals. Its D3D8 is in the game image and drives the NV2A pushbuffer, and
the toolkit executes that pushbuffer in software in
`xboxrecomp/src/kernel/nv2a_pb_exec.c`. The Vulkan backend takes the primitives
that executor already decodes and draws them on the GPU, the same
emulated-GPU-in-Vulkan shape Frequency used for the PS2 GS. The software path is
the exact behavioural reference to match.

## The two seams (where the backend attaches)

Measured in `nv2a_pb_exec.c`:

- **Draw.** `raster_triangle(a,b,c,argb,uv)` (def at line 1682) is the one fill
  primitive. `raster_indexed(i0,i1,i2,argb)` (2233) resolves indices to vertices
  and calls it. All geometry funnels through these at lines 1033, 2270, and
  3519-3556 (tri lists, strips, fans, quads). The backend's `triangle()` mirrors
  `raster_triangle` exactly, so the swap is 1:1.
- **Present.** `xbox_FramebufferWindowSet(fb_va, pitch)` is called at the flip
  (lines 1051, 4555). The backend's `present()` mirrors it and shows the GPU
  target instead of copying the guest surface (`src/video/fb_present_sdl.c`
  `present_copy`).

The seam is `renderer-vk/nv2a_vk.h`: a small function-pointer backend
(`frame_begin`, `clear`, `triangle`, `present`, `scale`) with three
implementations (null, sw, vk) chosen by `RECOMP_RENDER`. With it unset the
software path is unchanged, so integration is safe and A/B-able.

## State mapping: s_gpu -> Vulkan

Every group below is already decoded into `s_gpu`; the backend reads it, it does
not re-parse the pushbuffer.

| Decoded NV2A state (s_gpu field) | Vulkan equivalent |
|---|---|
| surface `color_offset/drawn_w/drawn_h/pitch/drawn_bpp/format` | a color `VkImage` render target, sized `scale*w x scale*h` (resolution independence); format from the NV2A surface format |
| `zeta_offset`, `depth_test/depth_func/depth_mask`, `zstencil_clear` | depth `VkImage`; `VkPipelineDepthStencilStateCreateInfo` (compare op from `depth_func`, write from `depth_mask`) |
| `clip_x/clip_w/clip_y/clip_h` | `VkViewport` + `VkRect2D` scissor (scaled) |
| `composite[16]` (world*view*proj*viewport) + `xf_mode` | FFP path: push-constant MVP, fixed vertex shader. Program path (`xf_mode==2`): translated vertex program (see hard part) |
| vertex `attr[]` / `idx[]` / `inline_buf[]` / `imm_attr[]` | one streaming `VkBuffer` per batch; attributes -> `VkVertexInputAttributeDescription` from `xf_fmt[]` |
| `texs[0..3]` (offset/width/height/pitch/color/addr_u/addr_v/palette/levels/filter/border/cube) | up to 4 `VkImage`+`VkSampler`; format + swizzle decode reuses `src/d3d/d3d8_swizzle.h` and the format helpers (`d3d8_format_is_swizzled`, `d3d8_format_dxt_block_bytes`) already called here |
| `rc` (`Nv2aCombiner`) + `rc_seen`, `alpha_test/alpha_func/alpha_ref`, `fog_*` | fragment shader (see hard part); alpha test + fog folded into it |
| `blend_enable/blend_sfactor/blend_dfactor/blend_equation/blend_color`, `color_mask` | `VkPipelineColorBlendAttachmentState` (factors, op, write mask) |
| `prim` (SET_BEGIN_END) | `VkPrimitiveTopology`; the executor already expands strips/fans/quads to tris, so TRIANGLE_LIST is enough |
| `clear_color`, `clear_rect_h/v` | `vkCmdClearAttachments` over the scaled clear rect |
| `zpass_enable/zpass_count` (visibility test) | occlusion `VkQueryPool` (only if a title needs GET_REPORT; defer) |

## The hard part, and why it is already mostly written

Register combiners -> a fragment shader is the hard, open-ended piece. It is not
from scratch here:

- `src/d3d/d3d8_combiners.c` (41 KB) already translates NV2A register combiners
  (8 general stages + final combiner, the register file in `d3d8_combiners.h`)
  to shader source. `src/d3d/d3d8_gl.c` emits the GLSL variant for the OpenGL
  backend.
- `src/kernel/nv2a_combiner.h` holds the same `Nv2aCombiner` struct the
  pushbuffer path fills, plus `nv2a_rc_eval()`, the software evaluator that is
  the exact reference for the shader's output.
- Vertex programs: `src/d3d/d3d8_vsh.c` (50 KB) already translates Xbox vertex
  shaders; `nv2a_vsh_interp.c` is the software reference.

Plan: translate `Nv2aCombiner` -> GLSL (reusing the d3d8_combiners mapping),
compile GLSL -> SPIR-V at pipeline-build time, cache by a hash of the combiner +
blend + alpha + fog state. Keep the software `nv2a_rc_eval` as the per-pixel
oracle for the diff gate. Start with the fixed-function fallback shader
(`rc_seen==0`: stage-0 texel * diffuse) so textured and vertex-coloured geometry
draws before any combiner is translated.

## Resolution independence (the 4K lever)

The backend renders into a target of `scale * guest_w x scale * guest_h`
(`RECOMP_RENDER_SCALE`, 1..8; 6 ~= 3840x2160 from a 640-wide surface). Triangle
coordinates arrive in guest pixel space and are multiplied by `scale` in the
vertex stage; textures sample at full resolution; line/point sizes and any
pixel-sized effect scale with it (the lesson from Frequency's 4K pass). 2D/HUD
surfaces can be left at `scale=1` and composited, so text stays crisp. Present
downsamples (or on 120 fps Performance mode, renders at a lower internal scale
and upscales with FSR, as Perfect Eye and Frequency do).

## Present path

- Desktop: render target -> blit into the existing SDL present
  (`fb_present_sdl.c`), replacing `present_copy`'s guest-surface copy.
- PS5: output through `VK_KHR_display` (Perfect Eye / Frequency method), 4K
  pillarboxed or 16:9; frame tick from the display flip event for 120 fps.

## Validation (how each Phase 1 gate is proven)

- Gate 1.1 (done, this scaffold): the seam + null device compile and link; the
  self-test drives a frame through every backend. See renderer-vk/GATES.md.
- Gate 1.2: for a set of attract-movie frames, the Vulkan output matches the
  software rasteriser within ~3/255 mean abs diff. The software path and
  `nv2a_rc_eval` are the reference; this is the same bar Frequency used.
- Gate 1.3: the attract movie presents > 30 fps (up from ~1.3).

## Build integration (next step, a toolkit patch)

Add `nv2a_vk.c/.h` to the toolkit, gate the Vulkan device behind a CMake option
and `RECOMP_RENDER=vk`, and replace the direct `raster_triangle()` /
`xbox_FramebufferWindowSet()` calls with `g_nv2a->triangle()` /
`g_nv2a->present()`. Default (software) behaviour is unchanged. This is kept as a
patch in `patches/` alongside 0001-0004, per the project's convention, and is not
applied to the live tree here.

## Decision (step 3, 2026-12-01): combiners are an interpreting shader, ported from the CPU evaluator
Supersedes "translate per program, compile at pipeline-build time, cache by hash"
above. `shaders/nv2a_rc.glsl` is a line-for-line port of `nv2a_rc_eval()`
(`xboxrecomp/src/kernel/nv2a_combiner.c`), not of `d3d8_combiners.c`: the
pushbuffer path holds raw ICW/OCW registers, and the CPU evaluator already decodes
exactly those, so it is both the source to port and the test oracle. One shader
interprets the 224-byte register block (same layout as `Nv2aCombiner`, copied in
as-is), compiled offline to SPIR-V and embedded as a C array, so no shader compiler
ships in the game (the PS5 toolchain has none).
Verified on Mesa lavapipe: bit-exact against `nv2a_rc_eval` on 512 programs x 64
pixels, with a negative control. Upgrade path if profiling demands it: specialize
one shader per unique program (xemu psh.c style) and cache by hash.

## Step 4 (2026-12-01): Vulkan implementation of the toolkit's Nv2aBackend

- `nv2a_backend_vk.c` implements `Nv2aBackend` from `xboxrecomp/src/kernel/nv2a_backend.h`. The game turns it on with one call: `nv2a_backend_register_with_present_sync(nv2a_backend_vk(), nv2a_backend_vk_present_sync)`. The executor keeps doing vertex programs, transform and clipping on the CPU and hands over screen-space vertices.
- `_superseded/nv2a_vk.[ch]` was my own seam from step 1. Its names collide with the toolkit's, so it is retired.
- Oracle: `tests/bk_diff.c` runs the real executor twice on one method stream (CPU rasteriser, then Vulkan) and diffs guest memory. `sh tests/bk_diff.sh untex|tex`, negative control `sh tests/bk_negative.sh`.
- Measured: untextured 4/6144 px differ (all on edges), textured 1/6144. Breaking channel order gives 3065 bad; turning off perspective-correct texcoords gives 3377 bad.
- Not yet: blend, depth, alpha test, colour mask, cull, stencil (4c); resolution scale and direct present (4d); combiners and texture stages 1-3 through `Nv2aBatch` (4e). Each draw uploads its texture and a surface switch round-trips guest memory. Both are fine for correctness and get a cache once frames are measured in the real game.

## Steps 4c-4g (2026-12-02)
- 4c blend/depth/alpha/mask/cull/stencil, 4e combiners + stages 1-3 (toolkit Nv2aBatch extended), 4d/4f present (fills the screen, aspect mode for movies), 4g internal render size (NV2A_RENDER_W/H or nv2a_backend_vk_set_render_size; nv2a_backend_vk_use for a caller-owned device + present). Ledgers: GATES-step4c/4d/4e/4e2/4f/4g.md. Encodings checked against xemu: XEMU-STATE-NOTES.md.
- Known limits: depth assumes Z24 (Z16/float Z not passed by the interface); stage modes 3+ sampled like 2D; filtering nearest only (CPU tent filter when asked); border colour ignored.
