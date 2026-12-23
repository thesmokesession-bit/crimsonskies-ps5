/*
 * netlink.h - System Link UDP transport for the Crimson Skies recompilation.
 *
 * The game's XNet/XOnline stack is in the image (two manager singletons at
 * guest 0x32DBA0 / 0x32DBB0, see XNET-INVENTORY.md). This module is the host
 * side those secure sockets bottom out in: a UDP transport where membership is
 * proved by a MAC keyed from a shared room code, not by Xbox Live. A peer with
 * the wrong code cannot forge a packet that verifies, so it never joins.
 *
 * Real LAN use: open() binds a game port derived from the code, announce() to
 * the subnet broadcast; peers hear each other and then unicast. The loopback
 * self-test drives two peers on 127.0.0.1 with explicit ports.
 *
 * ponytail: discovery + authenticated membership only. No reliability, ordering
 * or NAT traversal here - the game's own session layer sequences, and internet
 * play is the room-code/ntfy.sh rendezvous overlay (a later leaf).
 */
#ifndef NETLINK_H
#define NETLINK_H
#include <stdint.h>
#include <stddef.h>

typedef struct NetLink NetLink;

/* A discovered peer. */
typedef struct { uint32_t ip_be; uint16_t port_be; uint32_t id; } NetPeer;

/* Open a link for room_code, bound to bind_ip (e.g. "0.0.0.0" or "127.0.0.1")
 * and bind_port (0 = the port derived from the code). Returns NULL on error. */
NetLink *netlink_open(const char *room_code, const char *bind_ip, uint16_t bind_port);

/* The UDP port derived from a room code (the default LAN game port). */
uint16_t netlink_port_for(const char *room_code);

/* Send a signed HELLO to dest_ip:dest_port (a broadcast address on a LAN, or a
 * specific peer). dest_port 0 uses netlink_port_for(code). */
int netlink_announce(NetLink *nl, const char *dest_ip, uint16_t dest_port);

/* Send a signed DATA payload to every discovered peer. Returns peers sent to. */
int netlink_broadcast(NetLink *nl, const void *buf, size_t len);

/* Non-blocking: process all pending datagrams, verifying the MAC and dropping
 * anything that fails (wrong code or forged). HELLOs update the peer table;
 * the first DATA payload is copied to buf (<=buflen) and its length returned,
 * with *from set. Returns payload length, 0 if only control traffic, -1 none. */
int netlink_poll(NetLink *nl, void *buf, size_t buflen, NetPeer *from);

int      netlink_peer_count(const NetLink *nl);
uint32_t netlink_self_id(const NetLink *nl);
void netlink_set_id(NetLink *nl, uint32_t id);   /* keep one identity across a relaunch */
void     netlink_close(NetLink *nl);

/* exposed for the self-test: build a signed packet into out (returns length). */
size_t netlink_build_test_packet(NetLink *nl, uint8_t type,
                                 const void *payload, size_t len,
                                 uint8_t *out, size_t outcap);
int    netlink_send_raw(NetLink *nl, const char *ip, uint16_t port,
                        const uint8_t *pkt, size_t len);

/* added for the online layer (phase5-online/README.md) */
int      netlink_fd(const NetLink *nl);                 /* raw socket (STUN on the same mapping) */
uint16_t netlink_bound_port(const NetLink *nl);
const NetPeer *netlink_peers(const NetLink *nl, int *n);
int      netlink_send_to(NetLink *nl, const NetPeer *p, const void *buf, size_t len); /* unicast DATA */
void     nl_hmac_sha256(const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen, uint8_t out[32]);

#endif
