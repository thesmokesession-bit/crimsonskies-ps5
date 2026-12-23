/*
 * hd_alpha.c - alpha split/merge for tools/hd-pack.sh (vendored stb, no other deps).
 *
 *   hd_alpha split in.png rgb.png a.png   RGB (alpha dropped) and alpha as a grey RGB
 *                                         image, so the upscaler treats alpha as detail
 *                                         (glyph edges live in the alpha of menu text).
 *                                         Exit 3 (a.png not written) when alpha is all 255.
 *   hd_alpha merge rgb.png a.png out.png  RGBA: RGB from rgb.png, A = mean of a.png's RGB.
 * ponytail: no colour bleed under alpha 0; an upscaler can pull that RGB into edge
 * pixels (a dark fringe on art keyed over black). Bleed first if a pack shows fringes.
 */
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "../third_party/stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../third_party/stb_image_write.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    int w, h, c, w2, h2, opaque = 1;
    size_t i, n;
    unsigned char *a, *b, *o;
    if (argc == 5 && !strcmp(argv[1], "split")) {
        if (!(a = stbi_load(argv[2], &w, &h, &c, 4))) { fprintf(stderr, "hd_alpha: cannot read %s\n", argv[2]); return 2; }
        n = (size_t)w * h;
        if (!(o = malloc(n * 3)) || !(b = malloc(n * 3))) return 2;
        for (i = 0; i < n; i++) {
            memcpy(o + 3 * i, a + 4 * i, 3);
            memset(b + 3 * i, a[4 * i + 3], 3);
            opaque &= a[4 * i + 3] == 255;
        }
        if (!stbi_write_png(argv[3], w, h, 3, o, w * 3)) return 2;
        if (!opaque && !stbi_write_png(argv[4], w, h, 3, b, w * 3)) return 2;
        return opaque ? 3 : 0;
    }
    if (argc == 5 && !strcmp(argv[1], "merge")) {
        if (!(a = stbi_load(argv[2], &w, &h, &c, 3)) || !(b = stbi_load(argv[3], &w2, &h2, &c, 3))) {
            fprintf(stderr, "hd_alpha: cannot read %s / %s\n", argv[2], argv[3]); return 2;
        }
        if (w != w2 || h != h2) { fprintf(stderr, "hd_alpha: %dx%d vs %dx%d\n", w, h, w2, h2); return 2; }
        n = (size_t)w * h;
        if (!(o = malloc(n * 4))) return 2;
        for (i = 0; i < n; i++) {
            memcpy(o + 4 * i, a + 3 * i, 3);
            o[4 * i + 3] = (unsigned char)((b[3 * i] + b[3 * i + 1] + b[3 * i + 2] + 1) / 3);
        }
        return stbi_write_png(argv[4], w, h, 4, o, w * 4) ? 0 : 2;
    }
    fprintf(stderr, "usage: hd_alpha split in.png rgb.png a.png | merge rgb.png a.png out.png\n");
    return 1;
}
