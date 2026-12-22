/* text_hd self-check: cc -O2 -I.. text_hd_test.c -lm && ./a.out <512x64 text dump png>... [-o outdir]
 * Asserts: blank -> NULL; the 4x image's alpha, box-averaged back to 1x, matches the source (layout,
 * colour and alpha kept: mean |dA| < 0.04, bbox within 1 texel). Writes <outdir>/<name> (4x) if -o. */
#define STB_IMAGE_IMPLEMENTATION
#include "../third_party/stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../third_party/stb_image_write.h"
#include <assert.h>
#include <stdio.h>
#include "../text_hd.h"
int main(int argc, char **argv)
{
    static uint32_t z[512 * 64];
    const char *od = NULL;
    int i, f, x, y, bad = 0;
    assert(text_hd(z, 512, 64) == NULL);
    for (i = 1; i < argc; i++) if (!strcmp(argv[i], "-o") && i + 1 < argc) od = argv[i + 1];
    for (f = 1; f < argc; f++) {
        if (!strcmp(argv[f], "-o")) { f++; continue; }
        int w, h, c; uint8_t *b = stbi_load(argv[f], &w, &h, &c, 4);
        assert(b && w == 512 && h == 64);
        uint32_t *s = malloc((size_t)w * h * 4);
        for (i = 0; i < w * h; i++) s[i] = (uint32_t)b[4*i+3] << 24 | b[4*i] << 16 | b[4*i+1] << 8 | b[4*i+2];
        uint32_t *o = text_hd(s, w, h);
        for (i = 0; i < w * h && !(s[i] >> 24); i++) ;
        if (i == w * h) { printf("ok   %s blank -> %s\n", argv[f], o ? "IMAGE" : "NULL"); bad += o != NULL; free(o); free(s); stbi_image_free(b); continue; }
        double da = 0; int sx0 = 999, sx1 = -1, ox0 = 9999, ox1 = -1;
        for (y = 0; y < h; y++) for (x = 0; x < w; x++) {
            double m = 0; int k;
            for (k = 0; k < 16; k++) { uint32_t v = o ? o[(size_t)(y*4 + k/4) * w*4 + x*4 + k%4] : 0; m += (v >> 24) / 255.0;
                if (v >> 24 > 8) { if (x*4+k%4 < ox0) ox0 = x*4+k%4; if (x*4+k%4 > ox1) ox1 = x*4+k%4; } }
            da += fabs(m / 16 - (s[y*w+x] >> 24) / 255.0);
            if (s[y*w+x] >> 24 > 8) { if (x < sx0) sx0 = x; if (x > sx1) sx1 = x; }
        }
        da /= w * h;
        int ok = o && da < 0.04 && abs(ox0 / 4 - sx0) <= 1 && abs(ox1 / 4 - sx1) <= 1;
        printf("%s %s mean|dA| %.4f  x %d..%d -> %d..%d\n", ok ? "ok  " : "FAIL", argv[f], da, sx0, sx1, ox0/4, ox1/4);
        bad += !ok;
        if (od && o) {
            char p[1024]; const char *nm = strrchr(argv[f], '/'); nm = nm ? nm + 1 : argv[f];
            uint8_t *q = malloc((size_t)w * h * 64);
            for (i = 0; i < w * h * 16; i++) { q[4*i] = o[i] >> 16; q[4*i+1] = o[i] >> 8; q[4*i+2] = o[i]; q[4*i+3] = o[i] >> 24; }
            snprintf(p, sizeof p, "%s/%s", od, nm); stbi_write_png(p, w*4, h*4, 4, q, w*16); free(q);
        }
        free(o); free(s); stbi_image_free(b);
    }
    printf("%d failed\n", bad);
    return bad != 0;
}
