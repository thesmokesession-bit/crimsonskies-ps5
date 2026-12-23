#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "d3d8_swizzle.h"
/* d3d8_dxt_decode_block vs d3d8_dxt_decode_texel: every texel of 200k random
 * blocks per format, plus forced c0<=c1 and a0<=a1 cases. */
int main(int argc, char **argv)
{
    const uint32_t fmts[3] = {0x0C, 0x0E, 0x0F};
    int neg = argc > 1, f, n, i, bad = 0;
    uint8_t blk[16]; uint32_t out[16], ref;
    srand(1);
    for (f = 0; f < 3; f++)
        for (n = 0; n < 200000; n++) {
            for (i = 0; i < 16; i++) blk[i] = (uint8_t)rand();
            if (n & 1) { uint8_t *cb = blk + (fmts[f] == 0x0C ? 0 : 8); uint8_t t0 = cb[0], t1 = cb[1]; cb[0] = cb[2]; cb[1] = cb[3]; cb[2] = t0; cb[3] = t1; }
            if (n & 2 && fmts[f] == 0x0F) { uint8_t t = blk[0]; blk[0] = blk[1]; blk[1] = t; }
            d3d8_dxt_decode_block(blk, fmts[f], out);
            if (neg) out[5] ^= 1;
            for (i = 0; i < 16; i++) {
                d3d8_dxt_decode_texel(blk, fmts[f], i & 3, i >> 2, 4, &ref);
                if (ref != out[i] && bad++ < 5) printf("FAIL fmt 0x%02X block %d texel %d: block %08X texel %08X\n", fmts[f], n, i, out[i], ref);
            }
        }
    if (bad) { printf("%d mismatches\n", bad); return 1; }
    printf("DXT_BLOCK_OK (3 formats x 200000 blocks x 16 texels)\n");
    return 0;
}
