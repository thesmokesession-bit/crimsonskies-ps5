/* movie_hd_test: the prototype frame source against upscale-movies.sh --frames
 * output. Args: <movies-hd root> <source frames, rgb24 raw> <src w> <src h>.
 * Checks the guest-path name lookup, time -> index math, and that HD frame k
 * (sampled back to source size) matches source frame k, not its neighbours. */
#include "movie_hd.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static double diff(const uint32_t *hd, uint32_t W, uint32_t H, const uint8_t *src, uint32_t sw, uint32_t sh)
{
    double d = 0;
    for (uint32_t y = 0; y < sh; y++)
        for (uint32_t x = 0; x < sw; x++) {
            uint32_t p = hd[(size_t)((y * 2 + 1) * H / (2 * sh)) * W + (x * 2 + 1) * W / (2 * sw)];
            const uint8_t *s = src + ((size_t)y * sw + x) * 3;
            d += abs((int)(p >> 16 & 255) - s[0]) + abs((int)(p >> 8 & 255) - s[1]) + abs((int)(p & 255) - s[2]);
        }
    return d / (sw * sh * 3.0);
}

int main(int argc, char **argv)
{
    MovieHd m;
    if (argc < 5) { printf("usage: %s root raw w h\n", argv[0]); return 2; }
    uint32_t sw = (uint32_t)atoi(argv[3]), sh = (uint32_t)atoi(argv[4]);
    CHECK(!movie_hd_open(&m, argv[1], "d:\\bink1\\NoSuchMovie.bik"), "missing movie opened");
    CHECK(movie_hd_open(&m, argv[1], "d:\\bink1\\AttractMode.bik"), "open attractmode");
    printf("attractmode: %u/%u fps, %u frames, src %ux%u, hd %ux%u\n", m.num, m.den, m.n, m.sw, m.sh, m.w, m.h);
    CHECK(m.sw == sw && m.sh == sh, "src size");
    CHECK(movie_hd_index(&m, 0) == 0 && movie_hd_index(&m, 0.999 / 15) == 0 && movie_hd_index(&m, 1.0) == 15
          && movie_hd_index(&m, 1e6) == m.n - 1 && movie_hd_index(&m, -1) == 0, "index math (15 fps)");

    FILE *f = fopen(argv[2], "rb");
    size_t fb = (size_t)sw * sh * 3;
    uint8_t *raw = malloc(fb * m.n);
    CHECK(f && raw && fread(raw, fb, m.n, f) == m.n, "read source frames");
    if (f) fclose(f);
    uint32_t ks[3] = { 1, m.n / 2, m.n - 2 };
    for (int i = 0; i < 3 && !fails; i++) {
        uint32_t k = ks[i], w, h;
        uint32_t *px = movie_hd_frame(&m, k, &w, &h);
        CHECK(px && w == m.w && h == m.h, "frame %u decode", k);
        if (!px) break;
        double d0 = diff(px, w, h, raw + fb * k, sw, sh), dp = diff(px, w, h, raw + fb * (k - 1), sw, sh),
               dn = diff(px, w, h, raw + fb * (k + 1), sw, sh);
        printf("frame %u: mean abs diff vs src %u = %.2f, vs %u = %.2f, vs %u = %.2f\n", k, k, d0, k - 1, dp, k + 1, dn);
        CHECK(d0 < 12 && d0 * 2 < dp && d0 * 2 < dn, "frame %u is not source frame %u", k, k);
        free(px);
    }
    CHECK(movie_hd_open(&m, argv[1], "LoadScreen.bik") && m.num == 30000 && m.den == 1001
          && movie_hd_index(&m, 1.0) == 29, "29.97 fps index");
    printf("fails=%d\n", fails);
    if (!fails) printf("MOVIES_HD_PROTO_OK\n");
    return fails != 0;
}
