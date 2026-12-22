# xemu NV2A cull / stencil / depth / blend state: reference notes

Source: xemu-project/xemu master, commit 8593a61ae73e61d432b29b18961310023e94185c (2026-12-01),
files under hw/xbox/nv2a/. Paths below are relative to hw/xbox/nv2a/.

## 1. Cull and front face

Method handlers (pgraph/pgraph.c):
- `SET_CULL_FACE_ENABLE` (0x308): sets `NV_PGRAPH_SETUPRASTER_CULLENABLE` (bit 28) from the parameter.
- `SET_CULL_FACE` (0x39C): switch on GL enum: 0x404 FRONT -> CULLCTRL 1, 0x405 BACK -> 2,
  0x408 FRONT_AND_BACK -> 3; anything else hits `assert(!"Invalid cull face parameter")`.
- `SET_FRONT_FACE` (0x3A0): 0x900 CW -> `ccw = false`, 0x901 CCW -> `ccw = true`,
  stored in `NV_PGRAPH_SETUPRASTER_FRONTFACE` (bit 23).

Vulkan (pgraph/vk/draw.c, `create_pipeline`, approx lines 792-813; map in pgraph/vk/constants.h):
- `.frontFace = (SETUPRASTER & FRONTFACE) ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE`
  i.e. NV2A CW -> VK CW, NV2A CCW -> VK CCW. No flip.
- cull enabled -> `pgraph_cull_face_vk_map[CULLCTRL]` = {0, FRONT_BIT, BACK_BIT, FRONT_AND_BACK};
  disabled -> `VK_CULL_MODE_NONE`.

OpenGL (pgraph/gl/draw.c, draw state setup, approx lines 193-209):
- Same cull map (`pgraph_cull_face_gl_map` = {0, GL_FRONT, GL_BACK, GL_FRONT_AND_BACK}).
- Front face is inverted, with comment "Winding is reverse here because clip-space
  y-coordinates are inverted": `glFrontFace(FRONTFACE ? GL_CW : GL_CCW)` (NV2A CCW bit set -> GL_CW).

Why: the vertex shaders (pgraph/glsl/vsh-ff.c ~line 673, vsh-prog.c ~line 782) convert NV2A
screen-space pixels to NDC with no y negation: `oPos.xy = (2.0f * oPos.xy - surfaceSize) / surfaceSize`.
Final output (pgraph/glsl/vsh.c ~line 459): Vulkan `gl_Position = oPos;` unchanged; GL only remaps z.
So pixel y=0 -> NDC y=-1. In Vulkan NDC y=-1 is the top row (framebuffer y down), so the Vulkan
image has the same orientation as the NV2A surface and winding is preserved. In GL NDC y=-1 is the
bottom row, so the image is stored y-flipped relative to GL's convention and winding inverts, hence
the GL-only swap.

Answer to the concrete question: winding is evaluated in NV2A surface pixel space with y down.
GL_CW front face means a triangle whose vertices go clockwise as seen on screen (y down) is
front-facing. Vulkan's CW/CCW is also defined in y-down framebuffer space, so it matches 1:1.
xemu flips front face only in the GL backend, because its GL render target is y-flipped.

Verdict: map NV2A CW->VK_FRONT_FACE_CLOCKWISE, CCW->COUNTER_CLOCKWISE, cull 0x404/0x405/0x408 ->
FRONT/BACK/FRONT_AND_BACK, as long as our pixel->NDC transform does not negate y (viewport height
positive). If we negate y anywhere (negative viewport height or -y in the shader), swap front face.

## 2. Stencil

Method handlers (pgraph/pgraph.c ~lines 1311, 1493-1562), all stored into PGRAPH registers
(pgraph regs in nv2a_regs.h lines ~452-482):
- `SET_STENCIL_TEST_ENABLE` (0x32C) -> CONTROL_1 bit 0.
- `SET_STENCIL_FUNC` (0x364): stores `parameter & 0xF` into CONTROL_1[7:4]. So GL enums
  0x200..0x207 (NEVER..ALWAYS) become 0..7, mapped by `pgraph_stencil_func_vk_map`
  = NEVER, LESS, EQUAL, LEQUAL, GREATER, NOTEQUAL, GEQUAL, ALWAYS (standard GL order).
- `SET_STENCIL_FUNC_REF` (0x368) -> CONTROL_1[15:8] (8-bit field; PG_SET_MASK truncates).
- `SET_STENCIL_FUNC_MASK` (0x36C) -> CONTROL_1[23:16] (8-bit read/compare mask).
- `SET_STENCIL_MASK` (0x360) -> CONTROL_1[31:24] (8-bit write mask).
- `SET_STENCIL_OP_FAIL/ZFAIL/ZPASS` (0x370/0x374/0x378): method values are GL enums
  (nv2a_regs.h ~1022-1029): KEEP 0x1E00, ZERO 0, REPLACE 0x1E01, INCRSAT 0x1E02, DECRSAT 0x1E03,
  INVERT 0x150A, INCR 0x8507, DECR 0x8508. `kelvin_map_stencil_op` converts them to the internal
  1-8 register encoding (KEEP 1, ZERO 2, REPLACE 3, INCRSAT 4, DECRSAT 5, INVERT 6, INCR 7, DECR 8);
  unknown values assert. Note NV2A naming: "INCRSAT" = GL_INCR (clamp), "INCR" = GL_INCR_WRAP.

Vulkan (pgraph/vk/draw.c ~lines 834-865):
- `pgraph_stencil_op_vk_map` (indexed by 1-8 register encoding, slot 0 unused): KEEP, ZERO, REPLACE,
  INCREMENT_AND_CLAMP, DECREMENT_AND_CLAMP, INVERT, INCREMENT_AND_WRAP, DECREMENT_AND_WRAP.
- failOp=op_fail, depthFailOp=op_zfail, passOp=op_zpass, compareMask=read mask, writeMask=write mask,
  reference=ref; `depth_stencil.back = depth_stencil.front` (one-sided only, same both faces).
- GL path (gl/draw.c ~165, 233-265) is equivalent: glStencilMask(write mask), glStencilFunc(func, ref,
  read mask), glStencilOp with the same order.

Quirks:
- The 1-8 encoding exists only in PGRAPH registers; the pushbuffer methods carry GL enums. If we
  decode methods directly, use GL enums; if we read register state, use 1-8.
- ref, read mask, write mask are 8-bit fields (upper bits dropped).
- `SET_CONTROL0` bit 0 STENCIL_WRITE_ENABLE is stored in CONTROL_0 bit 25 but no xemu draw path reads
  it (grep finds only the setter). xemu does not gate stencil writes on it.
- Stencil is only attached for Z24S8; Z16 has no stencil aspect (vk zeta_d16 is depth-only; the
  clear path checks `host_fmt.aspect & VK_IMAGE_ASPECT_STENCIL_BIT`).

Verdict: GL-enum method values map 1:1 to Vulkan (KEEP/ZERO/REPLACE/INCR->INC_CLAMP/DECR->DEC_CLAMP/
INVERT/INCR_WRAP/DECR_WRAP), func = (param & 0xF) in GL order, ref/masks & 0xFF, same state for front
and back; no stencil on Z16 targets.

## 3. Depth / zeta formats and clear values

Formats (nv2a_regs.h ~890-892): SET_SURFACE_FORMAT ZETA field: Z16 = 1, Z24S8 = 2.
Float Z: `SET_CONTROL0` bit 12 (`NV097_SET_CONTROL0_Z_FORMAT`) is copied to SETUPRASTER bit 29
(pgraph.c `SET_CONTROL0`) and read back into `pg->surface_shape.z_format` (vk/surface.c
`pgraph_vk_surface_update`). So yes, float Z exists: F16 (Z16 float) and F24 (Z24 float, 24-bit
float with 8-bit stencil).

Host formats:
- Vulkan (vk/constants.h ~433-460, vk/surface.c ~1720): Z16 -> D16_UNORM; Z24S8 -> D24_UNORM_S8_UINT,
  fallback D32_SFLOAT_S8_UINT. Comment "FIXME: Actually support stored float format": float Z uses
  the same fixed-point host formats.
- GL (gl/constants.h ~315-331): float Z16 -> GL_DEPTH_COMPONENT32F; float Z24S8 emulated with
  DEPTH24_STENCIL8 (FIXME comment).

Depth range (glsl/common.c `pgraph_glsl_set_clip_range_uniform_value`): zmax = 0xFFFF (Z16),
0xFFFFFF (Z24), f16_max = 511.9375 (F16), f24_max = 1e30 (F24) (util.h). The vertex shader divides
z by zmax (`oPos.z = oPos.z / clipRange.y`), i.e. NV2A screen-space Z is in integer depth units.
Fragment shader (glsl/psh.c ~1523-1550) writes gl_FragDepth explicitly: D16 `floor(z)/65535.0`;
D24 `floor(z)/16777216.0` plus 1 ULP trick to emulate exact /16777215 (hardware floors); float
formats `z / clipRange.y`. Also ZCLIPMIN/ZCLIPMAX clamp or discard (psh.c ~1083).

Clear (pgraph.c `SET_ZSTENCIL_CLEAR_VALUE` just stores the raw word; `pgraph_get_clear_depth_stencil_value`
~line 3076 decodes it):
- Z16: z = value & 0xFFFF; depth = z/65535 (fixed) or convert_f16_to_float(z)/511.9375 (float);
  stencil = 0.
- Z24S8: stencil = value & 0xFF; z = value >> 8; depth = z/16777215 (fixed) or
  convert_f24_to_float(z)/1e30 (float).
- f16 decode: `(f16 << 11) + 0x3C000000` as float bits (0 -> 0). f24 decode: `f24 << 7` as float bits.
Vulkan clear (vk/draw.c ~1739-1755) uses those depth/stencil values with vkCmdClearAttachments;
stencil aspect only if the host format has one.

Verdict: Z16 -> D16_UNORM, Z24S8 -> D24_UNORM_S8_UINT (D32_SFLOAT_S8_UINT fallback); clear word:
Z24S8 depth = (v>>8)/0xFFFFFF, stencil = v&0xFF; Z16 depth = (v&0xFFFF)/0xFFFF; float Z (CONTROL0
bit 12) exists but xemu only approximates it (stores into fixed formats), so treat it as
"normalize by f16_max/f24_max" if a title uses it.

## 4. Blend

Method values are GL enums; PGRAPH registers use small indices.
- `SET_BLEND_EQUATION` (0x350) values (nv2a_regs.h ~1000-1007): FUNC_SUBTRACT 0x800A,
  FUNC_REVERSE_SUBTRACT 0x800B, FUNC_ADD 0x8006, MIN 0x8007, MAX 0x8008, plus NV-only
  FUNC_REVERSE_SUBTRACT_SIGNED 0xF005 and FUNC_ADD_SIGNED 0xF006. pgraph.c handler maps them to
  index 0..6 (SUB 0, REVSUB 1, ADD 2, MIN 3, MAX 4, REVSUB_SIGNED 5, ADD_SIGNED 6); unknown values
  are discarded (state unchanged).
  vk/constants.h `pgraph_blend_equation_vk_map`: SUBTRACT, REVERSE_SUBTRACT, ADD, MIN, MAX,
  REVERSE_SUBTRACT (for signed), ADD (for signed). The signed variants are approximated as unsigned.
- `SET_BLEND_FUNC_SFACTOR/DFACTOR` values (nv2a_regs.h ~968-998) are GL enums: ZERO 0, ONE 1,
  SRC_COLOR 0x300 .. SRC_ALPHA_SATURATE 0x308, CONSTANT_COLOR 0x8001, ONE_MINUS_CONSTANT_COLOR 0x8002,
  CONSTANT_ALPHA 0x8003, ONE_MINUS_CONSTANT_ALPHA 0x8004. Handler maps to register indices 0..10, 12..15
  (11 unused); unknown values discarded. Vulkan map is the standard factor order.
- Vulkan (vk/draw.c ~880-910): same sfactor/dfactor for color and alpha, same op for color and alpha;
  blend constant from NV_PGRAPH_BLENDCOLOR (ARGB packed) via `pgraph_argb_pack32_to_rgba_float`.

Verdict: decode methods as GL enums (0x8006 = ADD etc.; factors 0/1/0x300-0x308/0x8001-0x8004) straight
to VkBlendOp/VkBlendFactor, same for color and alpha; treat 0xF005/0xF006 as REVERSE_SUBTRACT/ADD
(xemu's approximation) and ignore unknown values (keep prior state).
