/* xnet_host.h - host side of the Xbox XNet primitives the game's System Link
 * code uses (XNET-INVENTORY.md), over netlink.c. No game types here: the
 * hooks in cs_xnet.c translate guest structs and calls onto this.
 *
 * Model: every instance has one real UDP socket (netlink, room-keyed HMAC).
 * The game's sockets are virtual (a port + a receive queue) multiplexed over
 * it, like the Xbox multiplexed all secure traffic over UDP 3074. The game
 * talks in virtual IN_ADDRs (10.x.y.z from the peer id), so NAT and real
 * addresses never reach it.
 *
 * Modes (from the environment, see README.md):
 *   LAN  (default, no room code): fixed key, broadcast discovery on the LAN
 *        and 127.0.0.1 (two instances on one machine find each other).
 *   ROOM (RECOMP_NET_ROOM=<code>): PBKDF2(code) -> ntfy topic + link key +
 *        signing key; signed endpoints via ntfy, STUN for the public mapping,
 *        then UDP hole punching. No port forwarding.
 */
#ifndef XNET_HOST_H
#define XNET_HOST_H
#include <stdint.h>
#include <stddef.h>

#define XH_BROADCAST 0xFFFFFFFFu   /* 255.255.255.255 */

typedef struct {
    const char *room;        /* NULL/"" = LAN mode */
    uint16_t    port;        /* 0 = derived from the key, +1..+7 if taken */
    const char *ntfy;        /* "host[:port]" (default ntfy.sh:80) */
    const char *stun;        /* "host[:port]" (default stun.l.google.com:19302) */
    const char *bind_ip;     /* default 0.0.0.0 */
    int         log;
    int         poll_ms;     /* ntfy poll period, default 5000 (ntfy.sh rate limits) */
    int         punch_ttl;   /* TTL of the first punches, default 2 (3 behind carrier-grade NAT) */
} XhCfg;

int  xh_start(const XhCfg *cfg); /* 0 ok, -1 error. Idempotent. */
int  xh_start_env(void);         /* xh_start from RECOMP_NET_* ; -1 if RECOMP_NET=0 */
void xh_stop(void);
void xh_pump(void);              /* non-blocking: discovery, punching, receive */

int  xh_socket(void);            /* virtual datagram socket, >= 1, or -1 */
int  xh_bind(int s, uint16_t port);
int  xh_sendto(int s, uint32_t vip, uint16_t port, const void *buf, int len);
/* -1 = nothing queued (or bad socket); wait_ms < 0 blocks, 0 polls. */
int  xh_recvfrom(int s, void *buf, int cap, uint32_t *vip, uint16_t *port, int wait_ms);
int  xh_pending(int s);          /* bytes of the next queued datagram, 0 if none */
int  xh_close(int s);

uint32_t xh_self_vip(void);      /* network-order bytes as a host uint32 (s_addr style) */
void     xh_xnaddr(uint8_t out[36]);  /* XNADDR: ina, inaOnline, wPortOnline, abEnet[6], abOnline[20] */
int      xh_peer_count(void);
int      xh_vip_known(uint32_t vip);
void     xh_random(void *p, size_t n);

/* XNetQos (session ping + a small host blob, what System Link lobbies use). Rides the
 * link as control datagrams on virtual ports 0 -> 0. Flags are the XNET_QOS_LISTEN_*
 * values: 1 ENABLE, 2 DISABLE, 4 SET_DATA, 0x10 RELEASE. */
#define XH_QOS_MAXHOST 32
#define XH_QOS_DATA    512
#define XH_QOS_JOBS    4
int  xh_qos_listen(const uint8_t kid[8], const void *data, int cb, uint32_t flags);  /* 0 or -1 */
/* Async lookup into job slot 0..XH_QOS_JOBS-1. q is the host view of a guest XNQOS
 * (cxnqos, cxnqosPending, then 24-byte XNQOSINFO per host), data the host view of
 * n * XH_QOS_DATA bytes at guest address data_va (what pbData points at). A worker
 * probes, fills each XNQOSINFO (bFlags last) and decrements cxnqosPending; all are
 * complete within ~1 s. kids = n * 8 bytes. */
int  xh_qos_lookup(int job, int n, const uint32_t *vips, const uint8_t *kids, int probes,
                   uint8_t *q, uint8_t *data, uint32_t data_va);
void xh_qos_release(int job);    /* the worker stops writing before this returns */

/* room-code crypto, exposed for the tests */
void pbkdf2_sha256(const char *pw, const char *salt, uint32_t iters, uint8_t *out, size_t n);
int  xh_sign_endpoint(const uint8_t key[32], uint32_t id, uint32_t pub_ip, uint16_t pub_port,
                      uint32_t lan_ip, uint16_t lan_port, long long ts, char *out, size_t cap);
int  xh_verify_endpoint(const uint8_t key[32], const char *msg, long long now, uint32_t *id,
                        uint32_t *pub_ip, uint16_t *pub_port, uint32_t *lan_ip, uint16_t *lan_port);
#endif
