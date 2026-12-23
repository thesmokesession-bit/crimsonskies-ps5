/* movie_hd.c - see movie_hd.h. Build with -DMOVIE_HD_STB_IMPL when nothing else
   in the link defines stb_image (the back end does). */
#include "movie_hd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#ifdef MOVIE_HD_STB_IMPL
#  define STB_IMAGE_IMPLEMENTATION
#  define STBI_ONLY_JPEG
#endif
#include "../third_party/stb_image.h"

int movie_hd_open(MovieHd *m, const char *root, const char *bik)
{
    const char *b = bik, *p;
    char name[256], line[128], path[1100];
    size_t k = 0;
    FILE *f;
    memset(m, 0, sizeof(*m));
    for (p = bik; *p; p++) if (*p == '/' || *p == '\\') b = p + 1;   /* guest paths use '\' */
    while (b[k] && b[k] != '.' && k < sizeof name - 1) { name[k] = (char)tolower((unsigned char)b[k]); k++; }
    name[k] = 0;
    snprintf(m->dir, sizeof m->dir, "%s/%s", root, name);
    snprintf(path, sizeof path, "%s/meta.txt", m->dir);
    if (!k || !(f = fopen(path, "r"))) return 0;
    m->den = 1;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "fps %u/%u", &m->num, &m->den) >= 1) continue;
        if (sscanf(line, "src %ux%u", &m->sw, &m->sh) == 2) continue;
        if (sscanf(line, "size %ux%u", &m->w, &m->h) == 2) continue;
        sscanf(line, "frames %u", &m->n);
    }
    fclose(f);
    return m->num && m->den && m->n && m->sw && m->sh;
}

uint32_t movie_hd_index(const MovieHd *m, double t)
{
    double i = t > 0 ? t * m->num / m->den : 0;
    return i >= m->n - 1 ? m->n - 1 : (uint32_t)i;
}

uint32_t *movie_hd_frame(const MovieHd *m, uint32_t idx, uint32_t *w, uint32_t *h)
{
    char path[1100];
    int x, y, c;
    uint8_t *b;
    uint32_t *px, i;
    snprintf(path, sizeof path, "%s/%06u.jpg", m->dir, idx + 1);   /* ffmpeg numbers from 1 */
#ifdef MOVIE_HD_NEG_OFF1   /* negative control: one frame late */
    snprintf(path, sizeof path, "%s/%06u.jpg", m->dir, idx + 2);
#endif
    /* ponytail: synchronous decode (~30 ms at 2880x2160 on one core); a
       decode-ahead thread if the movie stutters */
    if (!(b = stbi_load(path, &x, &y, &c, 4))) return NULL;
    if ((px = (uint32_t *)malloc((size_t)x * y * 4)))
        for (i = 0; i < (uint32_t)(x * y); i++)
            px[i] = 0xFF000000u | (uint32_t)b[4 * i] << 16 | (uint32_t)b[4 * i + 1] << 8 | b[4 * i + 2];
    stbi_image_free(b);
    *w = (uint32_t)x; *h = (uint32_t)y;
    return px;
}
