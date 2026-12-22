/* Crimson Skies System Link / online hooks (phase5-online/README.md).
 *
 * The XNet library is linked into the XBE. Its exported winsock/XNet calls are
 * stdcall thunks in .XNET that load the CXn singleton [0x0032DBB0] and jump to
 * a method; every caller (game .text and the in-image XOnline lib) goes through
 * them. The ones the game's System Link path uses are wrapped here and served
 * by xnet_host.c (virtual sockets over one room-keyed UDP socket), so the real
 * stack and the NIC are never touched. Names are inferred, not symbolised:
 * arg count from each body's `ret N`, plus the call-site arguments (see table
 * in README.md). The game's own socket class (0x1AFA20-0x1AFB80) calls
 * socket(2, 1|2, 6|0xFE), bind, ioctlsocket(FIONBIO), setsockopt(SOL_SOCKET),
 * recv, sendto, closesocket.
 *
 * RECOMP_NET=0: every hook just runs the generated body (stock).
 * Each hook is a _gen wrapper: regen.sh hands this file to the recompiler with
 * --exclude-manual, which emits the lifted body as sub_X_gen and routes callers
 * here. At entry g_esp points at the return address, args at g_esp + 4; a hook
 * that answers itself pops them as the stdcall `ret 4*n` would. */
#include <stdio.h>
#include <stdlib.h>
#include "recomp_types.h"
#include "xnet_host.h"

#define ARG(n)      MEM32(g_esp + 4 + 4 * (n))
#define RET(v, n)   do { g_eax = (uint32_t)(v); g_esp += 4 + 4 * (n); return; } while (0)
#define SOCKET_ERROR 0xFFFFFFFFu
#define WSAEINVAL           10022
#define WSAEWOULDBLOCK      10035
#define WSAEMSGSIZE         10040
#define WSAEPROTONOSUPPORT  10043
#define WSAEADDRINUSE       10048
#define WSAENOTCONN         10057
#define WSAENOTSOCK         10038
#define WSAEMFILE           10024
#define WSAENOBUFS          10055
#define FIONBIO   0x8004667Eu
#define FIONREAD  0x4004667Fu

static int xn_state;            /* 0 = not started, 1 = on, -1 = stock */
static int nb[17];              /* FIONBIO per virtual socket */
static int xn_on(void)
{
    if (!xn_state)
        xn_state = xh_start_env() == 0 ? 1 : -1;
    return xn_state > 0;
}
static int xn_log(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RECOMP_NET_LOG"); on = e && *e == '1'; }
    return on;
}
#define LOGN(...) do { static unsigned n_; if (xn_log() && n_++ < 20) { fprintf(stderr, "[NET] " __VA_ARGS__); fflush(stderr); } } while (0)

/* SetLastError (XAPI, stdcall 1 arg, at 0x001C57F6): the game reads the error back
 * with GetLastError (0x001C57CE) / WSAGetLastError (0x00273AA5 jumps there), so set
 * it through the guest's own TEB slot rather than shadowing it. */
extern void sub_001C57F6(void);
static void wsa_err(uint32_t e)
{
    g_esp -= 8;
    MEM32(g_esp + 4) = e;
    MEM32(g_esp) = 0;           /* return address slot; the body pops it and the arg */
    sub_001C57F6();
}
static int sock_ok(uint32_t s) { return s >= 1 && s <= 16; }
static void guest_read(uint32_t va, uint8_t *p, int n) { for (int i = 0; i < n; i++) p[i] = MEM8(va + (uint32_t)i); }
static void guest_write(uint32_t va, const uint8_t *p, int n) { for (int i = 0; i < n; i++) MEM8(va + (uint32_t)i) = p[i]; }

/* socket(af, type, protocol) -> SOCKET. Datagram (UDP, or VDP 0xFE) only. */
extern void sub_00273595_gen(void);
void sub_00273595(void)
{
    if (!xn_on()) { sub_00273595_gen(); return; }
    uint32_t af = ARG(0), type = ARG(1), proto = ARG(2);
    int s = af == 2 && type == 2 ? xh_socket() : -1;
    LOGN("socket(%u, %u, %u) = %d\n", af, type, proto, s);
    if (s < 0) {
        /* ponytail: no TCP (type 1). System Link game traffic is datagrams; a stream
         * socket here would need connect/listen/accept over the link. */
        wsa_err(type == 2 ? WSAEMFILE : WSAEPROTONOSUPPORT);
        RET(SOCKET_ERROR, 3);
    }
    nb[s] = 0;
    RET(s, 3);
}

/* closesocket(s) */
extern void sub_002735A0_gen(void);
void sub_002735A0(void)
{
    if (!xn_on()) { sub_002735A0_gen(); return; }
    uint32_t s = ARG(0);
    if (!sock_ok(s) || xh_close((int)s)) { wsa_err(WSAENOTSOCK); RET(SOCKET_ERROR, 1); }
    LOGN("closesocket(%u)\n", s);
    RET(0, 1);
}

/* bind(s, const sockaddr_in *name, namelen) */
extern void sub_002735D0_gen(void);
void sub_002735D0(void)
{
    if (!xn_on()) { sub_002735D0_gen(); return; }
    uint32_t s = ARG(0), name = ARG(1);
    uint16_t port = name ? (uint16_t)(MEM8(name + 2) << 8 | MEM8(name + 3)) : 0;
    int r = sock_ok(s) ? xh_bind((int)s, port) : -1;
    LOGN("bind(%u, port %u) = %d\n", s, port, r);
    if (r) { wsa_err(sock_ok(s) ? WSAEADDRINUSE : WSAENOTSOCK); RET(SOCKET_ERROR, 3); }
    RET(0, 3);
}

/* ioctlsocket(s, cmd, u_long *argp): FIONBIO, FIONREAD */
extern void sub_002735B6_gen(void);
void sub_002735B6(void)
{
    if (!xn_on()) { sub_002735B6_gen(); return; }
    uint32_t s = ARG(0), cmd = ARG(1), argp = ARG(2);
    if (!sock_ok(s)) { wsa_err(WSAENOTSOCK); RET(SOCKET_ERROR, 3); }
    if (cmd == FIONBIO) nb[s] = MEM32(argp) != 0;
    else if (cmd == FIONREAD) MEM32(argp) = (uint32_t)xh_pending((int)s);
    else { wsa_err(WSAEINVAL); RET(SOCKET_ERROR, 3); }
    RET(0, 3);
}

/* setsockopt(s, level, optname, optval, optlen): accepted and ignored. Broadcast is
 * always allowed on the link; buffer sizes do not apply to the virtual queues. */
extern void sub_002735C1_gen(void);
void sub_002735C1(void)
{
    if (!xn_on()) { sub_002735C1_gen(); return; }
    LOGN("setsockopt(%u, 0x%X, 0x%X) ignored\n", ARG(0), ARG(1), ARG(2));
    if (!sock_ok(ARG(0))) { wsa_err(WSAENOTSOCK); RET(SOCKET_ERROR, 5); }
    RET(0, 5);
}

/* recv(s, buf, len, flags): next datagram on the socket's port */
extern void sub_0027360F_gen(void);
void sub_0027360F(void)
{
    if (!xn_on()) { sub_0027360F_gen(); return; }
    uint32_t s = ARG(0), buf = ARG(1), len = ARG(2);
    uint8_t tmp[1200];
    if (!sock_ok(s)) { wsa_err(WSAENOTSOCK); RET(SOCKET_ERROR, 4); }
    int n = xh_recvfrom((int)s, tmp, len < sizeof tmp ? (int)len : (int)sizeof tmp, NULL, NULL, nb[s] ? 0 : -1);
    if (n < 0) { wsa_err(WSAEWOULDBLOCK); RET(SOCKET_ERROR, 4); }
    guest_write(buf, tmp, n);
    LOGN("recv(%u) = %d bytes\n", s, n);
    RET(n, 4);
}

/* sendto(s, buf, len, flags, const sockaddr_in *to, tolen) */
extern void sub_00273638_gen(void);
void sub_00273638(void)
{
    if (!xn_on()) { sub_00273638_gen(); return; }
    uint32_t s = ARG(0), buf = ARG(1), len = ARG(2), to = ARG(4);
    uint8_t tmp[1200];
    if (!sock_ok(s)) { wsa_err(WSAENOTSOCK); RET(SOCKET_ERROR, 6); }
    if (!to) { wsa_err(WSAENOTCONN); RET(SOCKET_ERROR, 6); }
    if (len > 1164) { wsa_err(WSAEMSGSIZE); RET(SOCKET_ERROR, 6); }
    uint32_t vip = MEM32(to + 4);
    uint16_t port = (uint16_t)(MEM8(to + 2) << 8 | MEM8(to + 3));
    guest_read(buf, tmp, (int)len);
    int r = xh_sendto((int)s, vip, port, tmp, (int)len);
    LOGN("sendto(%u, %u bytes, %u.%u.%u.%u:%u) = %d\n", s, len, MEM8(to + 4), MEM8(to + 5), MEM8(to + 6), MEM8(to + 7), port, r);
    if (MEM8(to + 4) != 255) LOGN("unicast sendto(%u, %u bytes, %u.%u.%u.%u:%u) = %d\n", s, len, MEM8(to + 4), MEM8(to + 5), MEM8(to + 6), MEM8(to + 7), port, r);
    /* an unknown peer is UDP's problem, not the caller's: report sent, like a real stack */
    if (r == -1) { wsa_err(WSAEINVAL); RET(SOCKET_ERROR, 6); }
    RET(len, 6);
}

/* XNetRandom(BYTE *pb, UINT cb) */
extern void sub_002734EF_gen(void);
void sub_002734EF(void)
{
    if (!xn_on()) { sub_002734EF_gen(); return; }
    uint32_t pb = ARG(0), cb = ARG(1);
    for (uint32_t i = 0; i < cb; i++) { uint8_t b; xh_random(&b, 1); MEM8(pb + i) = b; }
    RET(0, 2);
}

/* XNetCreateKey(XNKID *pxnkid, XNKEY *pxnkey): 8 + 16 random bytes, marked System Link */
extern void sub_002734FA_gen(void);
void sub_002734FA(void)
{
    if (!xn_on()) { sub_002734FA_gen(); return; }
    uint8_t k[24];
    xh_random(k, sizeof k);
    k[0] &= 0x1F;               /* XNKID high bits 000 = system link */
    guest_write(ARG(0), k, 8);
    guest_write(ARG(1), k + 8, 16);
    RET(0, 2);
}

/* XNetRegisterKey(pxnkid, pxnkey) / XNetUnregisterKey(pxnkid): the link is keyed by
 * the room code (or the LAN key), so the title's per-session key has nothing to do. */
extern void sub_00273505_gen(void);
void sub_00273505(void) { if (!xn_on()) { sub_00273505_gen(); return; } RET(0, 2); }
extern void sub_00273510_gen(void);
void sub_00273510(void) { if (!xn_on()) { sub_00273510_gen(); return; } RET(0, 1); }

/* XNetXnAddrToInAddr(const XNADDR *pxna, const XNKID *pxnkid, IN_ADDR *pina):
 * our XNADDR.ina already is the virtual address the link routes on. */
extern void sub_0027351B_gen(void);
void sub_0027351B(void)
{
    if (!xn_on()) { sub_0027351B_gen(); return; }
    uint32_t ina = MEM32(ARG(0));
    LOGN("XnAddrToInAddr -> %u.%u.%u.%u\n", ina & 0xff, ina >> 8 & 0xff, ina >> 16 & 0xff, ina >> 24);
    if (!ina) RET(WSAEINVAL, 3);
    MEM32(ARG(2)) = ina;
    RET(0, 3);
}

/* XNetGetTitleXnAddr(XNADDR *pxna) -> XNET_GET_XNADDR_* flags */
extern void sub_0027358A_gen(void);
void sub_0027358A(void)
{
    if (!xn_on()) { sub_0027358A_gen(); return; }
    uint8_t x[36];
    xh_xnaddr(x);
    guest_write(ARG(0), x, 36);
    RET(0x2 | 0x8 | 0x20 | 0x40, 1);   /* ETHERNET | DHCP | GATEWAY | DNS: never PENDING */
}

/* XNetConnect(IN_ADDR) / XNetGetConnectStatus(IN_ADDR) -> 1 PENDING, 2 CONNECTED */
extern void sub_00273700_gen(void);
void sub_00273700(void) { if (!xn_on()) { sub_00273700_gen(); return; } RET(0, 1); }
extern void sub_0027370B_gen(void);
void sub_0027370B(void)
{
    if (!xn_on()) { sub_0027370B_gen(); return; }
    xh_pump();
    RET(xh_vip_known(ARG(0)) ? 2 : 1, 1);
}

/* XNetQos*: System Link lobby ping. Discovery itself is the game's broadcast socket
 * (hooked above); for each session found it then calls XNetQosLookup with the hosts'
 * XNADDR/XNKID/XNKEY (game 0x5592A) and, per XNQOSINFO with COMPLETE, marks the session
 * reachable when CONTACTED and not DISABLED (0x537A0, copies the 24 bytes). Hosts call
 * XNetQosListen(kid, 0, 0, 0, ENABLE|DISABLE|RELEASE) (0x52172, 0x54D80, 0x572CF). */

/* XNetQosListen(const XNKID *pxnkid, const BYTE *pb, UINT cb, DWORD bps, DWORD dwFlags) -> 0 / WSA error; ret 0x14 */
extern void sub_00273554_gen(void);
void sub_00273554(void)
{
    if (!xn_on()) { sub_00273554_gen(); return; }
    uint8_t kid[8], d[XH_QOS_DATA];
    uint32_t cb = ARG(2), fl = ARG(4);
    if ((fl & 4) && cb > sizeof d) RET(WSAEMSGSIZE, 5);
    guest_read(ARG(0), kid, 8);
    if (fl & 4) guest_read(ARG(1), d, (int)cb);
    LOGN("XNetQosListen(flags 0x%X, %u bytes)\n", fl, fl & 4 ? cb : 0);
    RET(xh_qos_listen(kid, d, fl & 4 ? (int)cb : 0, fl) ? WSAENOBUFS : 0, 5);
}

/* One guest arena of XH_QOS_JOBS result slots: XNQOS header + infos, then pbData blocks.
 * ponytail: xbox_HeapFree is a no-op (bump heap), so slots are reused instead of freed. */
#define QOS_INFO  (8 + 24 * XH_QOS_MAXHOST)
#define QOS_SLOT  (QOS_INFO + XH_QOS_MAXHOST * XH_QOS_DATA)
extern uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);
static uint32_t qos_arena;
static int qos_used[XH_QOS_JOBS];

/* XNetQosLookup(cxna, apxna[], apxnkid[], apxnkey[], cina, aina[], adwServiceId[], cProbes,
 *               bps, dwFlags, hEvent, XNQOS **ppxnqos) -> 0 / WSA error; ret 0x30.
 * Async like the real one: returns at once with cxnqosPending = cxna. */
extern void sub_00273563_gen(void);
void sub_00273563(void)
{
    if (!xn_on()) { sub_00273563_gen(); return; }
    uint32_t n = ARG(0), vips[XH_QOS_MAXHOST];
    uint8_t kids[XH_QOS_MAXHOST * 8];
    int k = 0;
    /* ponytail: cina/aina (Live data-center probes) and hEvent are ignored; the game passes 0 */
    if (n > XH_QOS_MAXHOST) n = XH_QOS_MAXHOST;   /* ponytail: the lobby lists fewer sessions */
    if (!qos_arena && !(qos_arena = xbox_HeapAlloc(XH_QOS_JOBS * QOS_SLOT, 16))) RET(WSAENOBUFS, 12);
    while (k < XH_QOS_JOBS && qos_used[k]) k++;
    if (k == XH_QOS_JOBS) RET(WSAENOBUFS, 12);
    for (uint32_t i = 0; i < n; i++) {
        vips[i] = MEM32(MEM32(ARG(1) + 4 * i));     /* XNADDR.ina: the virtual address */
        guest_read(MEM32(ARG(2) + 4 * i), kids + 8 * i, 8);
    }
    uint32_t q = qos_arena + (uint32_t)k * QOS_SLOT;
    if (xh_qos_lookup(k, (int)n, vips, kids, (int)ARG(7), (uint8_t *)XBOX_PTR(q), (uint8_t *)XBOX_PTR(q + QOS_INFO), q + QOS_INFO))
        RET(WSAEINVAL, 12);
    qos_used[k] = 1;
    MEM32(ARG(11)) = q;
    LOGN("XNetQosLookup(%u hosts, %u probes) -> 0x%X\n", n, ARG(7), q);
    RET(0, 12);
}

/* XNetQosRelease(XNQOS *pxnqos) -> 0; ret 4. Not one of ours: the stock body. */
extern void sub_0027357F_gen(void);
void sub_0027357F(void)
{
    if (!xn_on()) { sub_0027357F_gen(); return; }
    uint32_t q = ARG(0), k = qos_arena && q >= qos_arena ? (q - qos_arena) / QOS_SLOT : XH_QOS_JOBS;
    if (k >= XH_QOS_JOBS || q != qos_arena + k * QOS_SLOT || !qos_used[k]) { sub_0027357F_gen(); return; }
    xh_qos_release((int)k);
    qos_used[k] = 0;
    RET(0, 1);
}

/* XHV engine GetRemoteTalkers(engine, DWORD *pdwCount, XUID *pXuids) -> HRESULT; ret 0xC.
 * Without a voice-chat mode object (engine +0x48; the voice codec runs on the APU DSP,
 * stubbed here) the stock body returns E_FAIL and leaves *pdwCount unwritten. The session
 * teardown (0x1AEFA0, 'kill game' / leaving a lobby) ignores the HRESULT and unregisters
 * that many 12-byte XUIDs from its stack: sl19 walked them to 0x74000000 (SIGSEGV).
 * No mode means no remote talkers: the count is 0. Not a network call, so not gated on xn_on. */
extern void sub_001D31F7_gen(void);
void sub_001D31F7(void)
{
    if (!MEM32(ARG(0) + 0x48) && ARG(1)) {
        MEM32(ARG(1)) = 0;
        LOGN("XHV GetRemoteTalkers: no voice mode, count 0\n");
    }
    sub_001D31F7_gen();
}
