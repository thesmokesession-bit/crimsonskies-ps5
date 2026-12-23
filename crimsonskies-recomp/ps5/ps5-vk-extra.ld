/* The PS5 build's addition to RADV's linker script (ps5/link-vk.sh): the end of the
 * code, which the fault handler's stack scan bounds the title's own code by
 * (ps5-posix.c is_game_code). Copied from ref-jsrf-ps5/ps5/ps5-vk-extra.ld
 * (github.com/Marice/jsrf-ps5, MIT, Copyright (c) 2026 Marice Lamain), where the same
 * two lines do the same job.
 *
 * No change: without it etext is undefined and is_game_code falls back to a guessed
 * range, which is how JSRF's first reports named addresses in the runtime as if they
 * were the game's.
 */
PROVIDE(etext = ADDR(.text) + SIZEOF(.text));
