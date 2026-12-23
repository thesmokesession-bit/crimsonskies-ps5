/* movie_hd.h - prototype frame source for HD cutscenes (renderer-vk/MOVIES-HD.md).
 * Reads what tools/upscale-movies.sh --frames writes: <root>/<name>/meta.txt +
 * NNNNNN.jpg (1-based), decoded with the stb_image the back end already links.
 * No new runtime dependency. Not wired into the game yet (design step 2-4). */
#ifndef MOVIE_HD_H
#define MOVIE_HD_H
#include <stdint.h>

typedef struct {
    char     dir[1024];          /* <root>/<name> */
    uint32_t num, den;           /* frame rate num/den (the .bik's) */
    uint32_t n;                  /* frames */
    uint32_t sw, sh, w, h;       /* source (guest texture) size, HD size */
} MovieHd;

/* bik: the guest path as opened (d:\bink1\AttractMode.bik) or any path; the
   name is its lowercased base name. 1 = HD frames exist for it. */
int movie_hd_open(MovieHd *m, const char *root, const char *bik);

/* Frame index shown t seconds after the movie's first frame: floor(t*num/den),
   clamped to the last frame. */
uint32_t movie_hd_index(const MovieHd *m, double t);

/* Frame idx decoded to 0xAARRGGBB (malloc'd, caller frees; the NV2A_TEX_PACK
   contract), *w x *h. NULL when unreadable. */
uint32_t *movie_hd_frame(const MovieHd *m, uint32_t idx, uint32_t *w, uint32_t *h);

#endif
