/* nv2a_vsh_run_n (SoA batch) and nv2a_vsh_run (n = 1) == vsh_run_fields (the
 * field() interpreter) per vertex, bit for bit, over random programs and inputs. cc -I../../src/kernel vsh_batch_check.c -lm */
#include "../../src/kernel/nv2a_vsh_interp.c"
#include <assert.h>

int main(void)
{
    static float in[37][NV2A_VSH_INPUTS][4];
    Nv2aVshOutput a[37], b[37], e[37];
    uint32_t seed = 1, prog, s, k, w[4];
    float c[4];

    for (prog = 0; prog < 500; prog++) {
        uint32_t len = 1 + prog % 40;
        for (s = 0; s < len; s++) {
            for (k = 0; k < 4; k++) w[k] = (seed = seed * 1664525u + 1013904223u);
            w[3] &= ~1u;
            if (s + 1 == len) w[3] |= 1u;          /* FINAL */
            nv2a_vsh_set_instruction(s, w);
        }
        for (s = 0; s < NV2A_VSH_CONSTANTS; s++) {
            for (k = 0; k < 4; k++) c[k] = (float)((int)((seed = seed * 1664525u + 1013904223u) >> 16) % 2000 - 1000) / 97.0f;
            nv2a_vsh_set_constant(s, c);
        }
        for (s = 0; s < 37; s++)
            for (k = 0; k < NV2A_VSH_INPUTS * 4; k++)
                in[s][k / 4][k % 4] = (float)((int)((seed = seed * 1664525u + 1013904223u) >> 16) % 2000 - 1000) / 31.0f;
        nv2a_vsh_set_start_slot(0);
        int ra = 1, rc = 1;
        for (s = 0; s < 37; s++) { ra &= vsh_run_fields(in[s], &a[s]); rc &= nv2a_vsh_run(in[s], &e[s]); }
        assert(ra && rc);
        assert(nv2a_vsh_run_n((const float (*)[NV2A_VSH_INPUTS][4])in, b, 37));
        assert(!memcmp(a, b, sizeof a));
        assert(!memcmp(a, e, sizeof a));
    }
    puts("vsh SoA batch == n=1 == fields: 500 programs x 37 vertices identical");
    return 0;
}
