/* nv2a_vk_gfx.h - the modern graphics upgrades (phase6-render/MODERN-GFX.md).
 *
 * Each upgrade has its own amount: 0 off, otherwise its strength (bloom: 0.6
 * is the developer's pick, 1 is stronger). Start values come from the environment,
 * CS_GFX_<NAME> (e.g. CS_GFX_BLOOM=0 turns bloom off); unset means the default
 * in nv2a_vk_gfx.c's k_gfx_def (bloom 0.6, the rest off). Classic mode
 * (cs_vk_set_classic) turns every upgrade off and keeps the chosen amounts.
 * Any thread; applied from the next draw.
 */
#ifndef NV2A_VK_GFX_H
#define NV2A_VK_GFX_H

typedef enum {
    NV2A_GFX_BLOOM,         /* bloom and light glow */
    NV2A_GFX_PPL,           /* per-pixel lighting (the game's sun and ambient) */
    NV2A_GFX_SPECULAR,      /* sun highlights on metal (planes, zeppelins) */
    NV2A_GFX_AMBIENT,       /* sky-matched ambient light */
    NV2A_GFX_AO,            /* ambient occlusion (screen space, from depth) */
    NV2A_GFX_SUNRAYS,       /* light shafts toward the game's sun */
    NV2A_GFX_DYNLIGHT,      /* light from explosions, flak, muzzle flashes */
    NV2A_GFX_MBLUR,         /* motion blur at speed (turbo) */
    NV2A_GFX_SHADOWS,       /* the game's sun shadows at 4x resolution */
    NV2A_GFX_WATER,         /* waves, fresnel, reflections, sun glint on the sea */
    NV2A_GFX_DRAWDIST,      /* longer draw distance: fog pushed out toward the far plane */
    NV2A_GFX_COUNT
} Nv2aGfx;

void        nv2a_vk_gfx_set(Nv2aGfx f, float amount);
float       nv2a_vk_gfx_get(Nv2aGfx f);      /* the chosen amount, Classic or not */
const char *nv2a_vk_gfx_name(Nv2aGfx f);     /* "BLOOM" (the env suffix) */

#endif
