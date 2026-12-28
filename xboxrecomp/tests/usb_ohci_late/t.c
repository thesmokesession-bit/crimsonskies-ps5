/* Late-driver regression for the OHCI controller thread: the guest starts the
 * controller DELAY ms after the model comes up (a slow boot / relaunch). The
 * device must still arrive. Then the pads of RECOMP_USB_PADS=auto: the second
 * arrives when the host has it and not before, and the third never does.
 * Build: cc -I<src> t.c stubs.c -lpthread; run: ./t <ms> */
#include "usb/ohci.c"
#include <pthread.h>
#include <unistd.h>
__thread uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_fs_base;
uint32_t g_xbox_image_lo, g_xbox_image_hi;
recomp_func_t recomp_lookup(uint32_t a) { (void)a; return 0; }
extern volatile int stub_connected;
static volatile int s_exited;
#define CONNECTED(port) (hc->reg[(HcRhPortStatus1 + (port) * 4) / 4] & PORT_CCS)
/* Time passes with a driver that acknowledges its interrupts; without one the
 * controller thread gives up. */
static void serve(OhciController *hc, int ms)
{
    for (; ms > 0; ms -= 10) {
        usleep(10000);
        hc->reg[HcInterruptStatus / 4] = 0;
        hc->ack_seq++;
    }
}
static int auto_pads(OhciController *hc)
{
    int early, late;
    serve(hc, 1000);
    early = !!CONNECTED(3);
    stub_connected = 1;
    serve(hc, 1000);
    late = !!CONNECTED(3);
    serve(hc, 1000);
    if (early || !late || CONNECTED(0) || CONNECTED(1) || s_exited) {
        printf("FAIL: auto pads: early %d late %d exited %d\n", early, late, s_exited);
        return 1;
    }
    printf("PASS: pad 2 arrived on port 4 only once the host had it\n");
    return 0;
}
static void *run(void *u) { ohci_thread(u); s_exited = 1; fprintf(stderr, "THREAD EXITED\n"); return 0; }
int main(int argc, char **argv)
{
    unsigned delay = argc > 1 ? (unsigned)atoi(argv[1]) : 0, i;
    OhciController *hc = &s_hc[0];
    pthread_t th;
    s_enabled = 1;
    s_pads_auto = 1; s_npads = 4;
    ohci_reset(&s_hc[0], XBOX_OHCI0_BASE, 0);
    ohci_reset(&s_hc[1], XBOX_OHCI1_BASE, 1);
    pthread_create(&th, NULL, run, NULL);
    usleep(delay * 1000u);
    hc->reg[HcInterruptEnable / 4] = INTR_MIE | INTR_RHSC;
    hc->reg[HcControl / 4] = 0x80u;                 /* HCFS = operational */
    for (i = 0; i < 100; i++) {
        usleep(10000);
        if (hc->reg[(HcRhPortStatus1 + 2 * 4) / 4] & PORT_CCS) {
            printf("PASS: driver started at %u ms, device arrived on port 3\n", delay);
            return auto_pads(hc);
        }
    }
    printf("FAIL: driver started at %u ms, device never arrived\n", delay);
    return 1;
}
