/* cs_qol.h - player conveniences (cs_qol.c).
 *
 * settings.ini: read before main(); every value becomes the RECOMP_* / NV2A_*
 *   variable it names unless the environment already has it (env wins).
 *   RECOMP_SETTINGS=path, else ./settings.ini (dev), else the user folder
 *   (release builds, which also write a commented template there):
 *   macOS ~/Library/Application Support/CrimsonSkiesRecomp, Windows
 *   %APPDATA%\CrimsonSkiesRecomp, Linux $XDG_CONFIG_HOME (~/.config)/CrimsonSkiesRecomp,
 *   PS5 /data/homebrew/PPSA53021. A controls.ini next to it is used.
 * RECOMP_SKIP_INTROS=1 (release default): the logo movies and the first
 *   attract movie are skipped; story cutscenes are not.
 * RECOMP_DISCORD=1 + RECOMP_DISCORD_APP_ID: Discord status over local IPC. */
#ifndef CS_QOL_H
#define CS_QOL_H

#include <stdint.h>

/* recomp_lookup_manual: this VA's hook, or NULL. */
void (*cs_qol_hook(uint32_t xbox_va))(void);

/* For tests and the hooks. */
int  cs_qol_settings_apply(const char *ini_text);
void cs_qol_settings_load(void);   /* once; ps5-support.c calls it before its defaults */
int  cs_qol_is_intro(const char *bik_name);
void cs_qol_status(const char *details, const char *state);
void cs_qol_mission_status(const char *mission_path);
void cs_qol_discord_start(void);

#endif /* CS_QOL_H */
