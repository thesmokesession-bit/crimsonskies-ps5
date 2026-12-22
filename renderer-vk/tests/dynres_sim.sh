#!/bin/sh
# RECOMP_DYNRES controller (integration/cs_vk.c dyn_frame) against a toy frame model:
# frame = max(cpu, gpu x scale^2, lock), GPU wait = gpu - cpu. Settles GPU-bound,
# undoes steps that bring nothing at a 30 fps lock, climbs back with headroom,
# never moves CPU-bound. Prints DYNRES_SIM_OK. The code under test is cut out of cs_vk.c.
set -e
cd "$(dirname "$0")/.."
mkdir -p /tmp/dynsim
cat > /tmp/dynsim/head.c <<'H'
#include <stdio.h>
#include <stdint.h>
#include <math.h>
typedef struct { struct { uint32_t width, height; } extent; } P;
static P s_p = { { 3840, 2160 } };
static int s_classic; static uint32_t s_rw, s_rh;
uint64_t g_vk_wait_ns, NOW;
uint64_t xbox_HostNowNs(void) { return NOW; }
static int changes;
void nv2a_backend_vk_set_render_size(uint32_t w, uint32_t h) { (void)w; (void)h; changes++; }
H
cat > /tmp/dynsim/tail.c <<'T'

static double G, C, LOCK;
static void sim(double secs) {
    for (double t = 0; t < secs * 1000; ) {
        double sc = k_steps[s_dyn_lvl], gpu = G * sc * sc, ft = fmax(fmax(C, gpu), LOCK), gw = fmax(0, gpu - C);
        NOW += (uint64_t)(ft * 1e6); g_vk_wait_ns += (uint64_t)(gw * 1e6); t += ft;
        dyn_frame();
    }
}
int main(void) {
    int fails = 0;
    s_dyn_budget = 16.7; s_dyn_min = 5; NOW = 1;
    G = 40; C = 12; LOCK = 0; changes = 0; sim(60);
    printf("gpu-bound G40 C12: level %.2f, %d changes\n", k_steps[s_dyn_lvl], changes);
    if (k_steps[s_dyn_lvl] != 0.58f || changes > 8) fails++;
    s_dyn_lvl = 0; for (int i = 0; i < N_STEPS; i++) s_bar_up[i] = s_bar_dn[i] = s_len_up[i] = s_len_dn[i] = 0;
    G = 30; C = 12; LOCK = 33.3; changes = 0; sim(120);
    printf("30-locked menu G40: level %.2f, %d changes in 120 s\n", k_steps[s_dyn_lvl], changes);
    if (changes > 10 || k_steps[s_dyn_lvl] != 1.0f) fails++;
    s_dyn_lvl = 5; G = 8; C = 12; LOCK = 0; changes = 0; sim(120);
    printf("light scene G8: level %.2f, %d changes\n", k_steps[s_dyn_lvl], changes);
    if (k_steps[s_dyn_lvl] != 1.0f) fails++;
    G = 10; C = 22; LOCK = 0; changes = 0; sim(60);
    printf("cpu-bound C22 G10: level %.2f, %d changes\n", k_steps[s_dyn_lvl], changes);
    if (k_steps[s_dyn_lvl] != 1.0f || changes) fails++;
    if (!fails) printf("DYNRES_SIM_OK\n");
    return fails;
}
T
sed -n '/^static const float k_steps\[\]/,/^static void dyn_init(void)/p' integration/cs_vk.c | sed '$d' > /tmp/dynsim/body.c
cat /tmp/dynsim/head.c /tmp/dynsim/body.c /tmp/dynsim/tail.c > /tmp/dynsim/dyn_sim.c
gcc -O1 -o /tmp/dynsim/dyn_sim /tmp/dynsim/dyn_sim.c -lm
/tmp/dynsim/dyn_sim | grep -v '^\[DYNRES\]'
