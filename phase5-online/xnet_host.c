/* xnet_host.c - see xnet_host.h. C11, POSIX sockets or Winsock (netcompat.h). */
#define _DEFAULT_SOURCE
#include "xnet_host.h"
#include "netlink.h"
#include "netcompat.h"
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <stdint.h>

#define XH_NSOCK   16
#define XH_QLEN    256         /* ponytail: per-socket queue (~300 KB, 16 sockets = 4.8 MB bss); full = drop, as UDP does */
#define XH_MTU     1164        /* netlink max payload (1168) minus our 4-byte port header */
#define XH_MAXCAND 16
#define XH_ITERS   50000       /* PBKDF2 rounds: the topic is public, the code is short */
#define XH_PUNCH_MS 30000

typedef struct { uint16_t len, sport; uint32_t svip; uint8_t d[XH_MTU]; } Dgram;
typedef struct { int used, port; unsigned head, tail, ndel, nrecv, nsend, nfail; Dgram q[XH_QLEN]; } VSock;   /* ndel/nrecv/nsend/nfail: diag counters */
typedef struct { uint32_t id, ip[2]; uint16_t port[2]; uint64_t since, until; } Cand;

static nc_lock L = NC_LOCK_INIT;
static VSock S[XH_NSOCK];
static int last_err; static uint32_t last_err_ip;   /* diag: errno + peer of the last failed link send */
static struct {
    int on, room, log, poll_ms, punch_ttl, ttl;
    volatile int stop;
    NetLink *nl;
    uint16_t base, eph;
    uint8_t sigkey[32];
    char topic[48], ntfy[128], stun[128];
    uint32_t pub_ip, lan_ip;
    uint16_t pub_port;
    Cand cand[XH_MAXCAND];
    int ncand;
    uint64_t t_hello, t_punch, t_keep, t_stat;
} X;

#define LOG(...) do { if (X.log) { fprintf(stderr, "[NET] " __VA_ARGS__); fflush(stderr); } } while (0)

/* ---------- small helpers ---------- */
static void hex(const uint8_t *b, size_t n, char *out) { for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]); out[2 * n] = 0; }
static void ipstr(uint32_t ip, char out[16]) { const uint8_t *b = (const uint8_t *)&ip; snprintf(out, 16, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]); }
static uint32_t ipparse(const char *s) { unsigned a, b, c, d; uint8_t v[4]; uint32_t r = 0;
    if (sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 && a < 256 && b < 256 && c < 256 && d < 256) { v[0] = (uint8_t)a; v[1] = (uint8_t)b; v[2] = (uint8_t)c; v[3] = (uint8_t)d; memcpy(&r, v, 4); }
    return r; }
static void hostport(const char *hp, const char *dflt_host, uint16_t dflt_port, char *host, uint16_t *port) {
    const char *c; snprintf(host, 128, "%s", hp && *hp ? hp : dflt_host); *port = dflt_port;
    if ((c = strrchr(host, ':')) != NULL) { *port = (uint16_t)atoi(c + 1); host[c - host] = 0; } }
static int resolve(const char *hp, const char *dh, uint16_t dp, int type, struct sockaddr_in *sa) {
    char host[128], ps[8]; uint16_t port; struct addrinfo h, *ai;
    hostport(hp, dh, dp, host, &port); snprintf(ps, sizeof ps, "%u", port);
    memset(&h, 0, sizeof h); h.ai_family = AF_INET; h.ai_socktype = type;
    if (getaddrinfo(host, ps, &h, &ai) != 0) return -1;
    memcpy(sa, ai->ai_addr, sizeof *sa); freeaddrinfo(ai); return 0; }

static uint32_t vip_of(uint32_t id) { uint8_t b[4] = { 10, (uint8_t)(id >> 16), (uint8_t)(id >> 8), (uint8_t)(1 + (id & 0xff) % 254) }; uint32_t v; memcpy(&v, b, 4); return v; }
static const NetPeer *peer_by_vip(uint32_t vip) { int n; const NetPeer *p = netlink_peers(X.nl, &n);
    for (int i = 0; i < n; i++) if (vip_of(p[i].id) == vip) return &p[i];
    return NULL; }
static int id_known(uint32_t id) { int n; const NetPeer *p = netlink_peers(X.nl, &n);
    for (int i = 0; i < n; i++) if (p[i].id == id) return 1;
    return 0; }
static void ann(uint32_t ip, uint16_t port) { char s[16]; if (!ip || !port) return; ipstr(ip, s); netlink_announce(X.nl, s, port); }
static VSock *vs(int s) { return s >= 1 && s <= XH_NSOCK && S[s - 1].used ? &S[s - 1] : NULL; }

/* ---------- PBKDF2-HMAC-SHA256 (RFC 8018) ---------- */
void pbkdf2_sha256(const char *pw, const char *salt, uint32_t iters, uint8_t *out, size_t n) {
    size_t pl = strlen(pw), sl = strlen(salt);
    uint8_t *m = malloc(sl + 4), u[32], t[32];
    memcpy(m, salt, sl);
    for (uint32_t blk = 1; n; blk++) {
        m[sl] = (uint8_t)(blk >> 24); m[sl + 1] = (uint8_t)(blk >> 16); m[sl + 2] = (uint8_t)(blk >> 8); m[sl + 3] = (uint8_t)blk;
        nl_hmac_sha256((const uint8_t *)pw, pl, m, sl + 4, u); memcpy(t, u, 32);
        for (uint32_t i = 1; i < iters; i++) { nl_hmac_sha256((const uint8_t *)pw, pl, u, 32, u); for (int k = 0; k < 32; k++) t[k] ^= u[k]; }
        size_t c = n < 32 ? n : 32; memcpy(out, t, c); out += c; n -= c;
    }
    free(m);
}

/* ---------- signed endpoint: "CSKY1 <id> <pub>:<port> <lan>:<port> <unix ts> <hmac hex>" ---------- */
int xh_sign_endpoint(const uint8_t key[32], uint32_t id, uint32_t pub_ip, uint16_t pub_port,
                     uint32_t lan_ip, uint16_t lan_port, long long ts, char *out, size_t cap) {
    char a[16], b[16]; uint8_t mac[32];
    ipstr(pub_ip, a); ipstr(lan_ip, b);
    int n = snprintf(out, cap, "CSKY1 %08x %s:%u %s:%u %lld ", (unsigned)id, a, pub_port, b, lan_port, ts);
    if (n <= 0 || (size_t)n + 65 > cap) return -1;
    nl_hmac_sha256(key, 32, (const uint8_t *)out, (size_t)n, mac); hex(mac, 32, out + n);
    return n + 64;
}
int xh_verify_endpoint(const uint8_t key[32], const char *msg, long long now, uint32_t *id,
                       uint32_t *pub_ip, uint16_t *pub_port, uint32_t *lan_ip, uint16_t *lan_port) {
    char a[16], b[16], sig[65], want[65]; unsigned i, pp, lp; long long ts; uint8_t mac[32]; uint8_t d = 0;
    const char *sp = strrchr(msg, ' ');
    if (!sp || sscanf(msg, "CSKY1 %8x %15[0-9.]:%u %15[0-9.]:%u %lld %64s", &i, a, &pp, b, &lp, &ts, sig) != 7) return -1;
    if (strlen(sig) != 64 || pp > 65535 || lp > 65535) return -1;
    nl_hmac_sha256(key, 32, (const uint8_t *)msg, (size_t)(sp + 1 - msg), mac); hex(mac, 32, want);
    for (int k = 0; k < 64; k++) d |= (uint8_t)(sig[k] ^ want[k]);      /* constant time */
    if (d) return -1;                                                  /* wrong room or tampered */
    if (ts < now - 600 || ts > now + 600) return -1;                   /* stale: replayed old endpoint */
    *id = i; *pub_ip = ipparse(a); *pub_port = (uint16_t)pp; *lan_ip = ipparse(b); *lan_port = (uint16_t)lp;
    return 0;
}

/* ---------- STUN binding request (RFC 5389) on the link socket, so the mapping is the link's ---------- */
static int stun(uint32_t *ip, uint16_t *port) {
    struct sockaddr_in sa; uint8_t rq[20] = { 0, 1, 0, 0, 0x21, 0x12, 0xA4, 0x42 }, r[512];
    int fd = netlink_fd(X.nl);
    if (resolve(X.stun, "stun.l.google.com", 19302, SOCK_DGRAM, &sa)) return -1;
    nc_random(rq + 8, 12);
    for (int t = 0; t < 3; t++) {
        sendto(fd, (const char *)rq, 20, 0, (struct sockaddr *)&sa, sizeof sa);
        for (uint64_t end = nc_now_ms() + 700; nc_now_ms() < end;) {
            nc_ssize n = recvfrom(fd, (char *)r, sizeof r, 0, NULL, NULL);
            if (n < 20) { nc_sleep_ms(5); continue; }
            if (r[0] != 1 || r[1] != 1 || memcmp(r + 4, rq + 4, 16)) continue;   /* not our answer */
            for (int o = 20; o + 12 <= n; ) {
                int ty = r[o] << 8 | r[o + 1], l = r[o + 2] << 8 | r[o + 3];
                if ((ty == 0x20 || ty == 1) && l >= 8 && r[o + 5] == 1) {
                    int x = ty == 0x20;   /* XOR-MAPPED-ADDRESS: xor with the magic cookie */
                    *port = (uint16_t)((r[o + 6] << 8 | r[o + 7]) ^ (x ? 0x2112 : 0));
                    uint8_t b[4]; for (int k = 0; k < 4; k++) b[k] = (uint8_t)(r[o + 8 + k] ^ (x ? rq[4 + k] : 0));
                    memcpy(ip, b, 4); return 0;
                }
                o += 4 + ((l + 3) & ~3);
            }
        }
    }
    return -1;
}
static uint32_t local_ip_toward(const char *hp, const char *dh, uint16_t dp) {
    struct sockaddr_in sa, me; socklen_t ml = sizeof me; uint32_t r = 0;
    if (resolve(hp, dh, dp, SOCK_DGRAM, &sa)) return 0;
    int fd = (int)socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0 && getsockname(fd, (struct sockaddr *)&me, &ml) == 0) r = me.sin_addr.s_addr;
    nc_close(fd); return r;
}

/* ---------- ntfy over plain HTTP/1.0 (PS5 has no libcurl). ponytail: no TLS; the topic
 * is a PBKDF2 hash and endpoints are HMAC-signed, so the channel only carries public
 * IP:port pairs. Switch to HTTPS if that ever matters. ---------- */
static int http(const char *method, const char *path, const char *body, char *out, int cap) {
    struct sockaddr_in sa; char host[128], req[640]; uint16_t port; int got = 0, fd;
    hostport(X.ntfy, "ntfy.sh", 80, host, &port);
    if (resolve(X.ntfy, "ntfy.sh", 80, SOCK_STREAM, &sa)) return -1;
    if ((fd = (int)socket(AF_INET, SOCK_STREAM, 0)) < 0) return -1;
    nc_timeout(fd, 4000);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) { nc_close(fd); return -1; }
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: csky-recomp\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s",
                     method, path, host, body ? (int)strlen(body) : 0, body ? body : "");
    send(fd, req, n, 0);
    for (int r; got < cap - 1 && (r = (int)recv(fd, out + got, cap - 1 - got, 0)) > 0; ) got += r;
    nc_close(fd); out[got] = 0;
    char *b = strstr(out, "\r\n\r\n");
    if (got < 12 || strncmp(out + 9, "200", 3) || !b) return -1;
    got -= (int)(b + 4 - out); memmove(out, b + 4, (size_t)got + 1);
    return got;
}

static void rdv_thread(void *arg) {
    char msg[200], path[96], *resp = malloc(65536); uint64_t t_pub = 0, t_poll = 0;
    (void)arg;
    while (resp && !X.stop) {
        uint64_t now = nc_now_ms();
        if (now >= t_pub) {
            xh_sign_endpoint(X.sigkey, netlink_self_id(X.nl), X.pub_ip, X.pub_port, X.lan_ip, netlink_bound_port(X.nl), (long long)time(NULL), msg, sizeof msg);
            snprintf(path, sizeof path, "/%s", X.topic);
            int ok = http("POST", path, msg, resp, 65536) >= 0;
            LOG("publish %s\n", ok ? "ok" : "FAILED");
            t_pub = now + (ok ? (xh_peer_count() ? 60000 : 20000) : 5000);   /* late joiners still see us */
        }
        if (now >= t_poll) {
            snprintf(path, sizeof path, "/%s/json?poll=1&since=10m", X.topic);
            if (http("GET", path, NULL, resp, 65536) >= 0)
                for (char *p = resp; (p = strstr(p, "\"message\":\"")) != NULL; ) {
                    char m[200]; size_t k = 0; uint32_t id, ip[2]; uint16_t pt[2];
                    for (p += 11; *p && *p != '"' && k < sizeof m - 1; ) m[k++] = *p++;
                    m[k] = 0;
                    if (xh_verify_endpoint(X.sigkey, m, (long long)time(NULL), &id, &ip[0], &pt[0], &ip[1], &pt[1])) {
                        static unsigned rej;
                        if (rej++ == 0) LOG("rejected an endpoint (bad signature, other room, or stale)\n");
                        continue;
                    }
                    if (id == netlink_self_id(X.nl)) continue;
                    nc_lock_take(&L);
                    int c = 0;
                    while (c < X.ncand && X.cand[c].id != id) c++;
                    if (c < XH_MAXCAND) {
                        if (c == X.ncand) { X.ncand++; X.cand[c].since = nc_now_ms(); LOG("candidate %08x\n", (unsigned)id); }
                        X.cand[c].id = id; memcpy(X.cand[c].ip, ip, sizeof ip); memcpy(X.cand[c].port, pt, sizeof pt);
                        X.cand[c].until = nc_now_ms() + XH_PUNCH_MS;
                    }
                    nc_lock_give(&L);
                }
            t_poll = now + (uint64_t)X.poll_ms;
        }
        nc_sleep_ms(20);
    }
    free(resp);
}

/* ---------- XNetQos (lock held unless noted) ----------
 * probe: 'P' kid[8] gen[4] host probe        reply: 'R' gen[4] host probe on cb[2] data */
#define QOS_PROBES  8
#define QOS_WAIT_MS 1000        /* after the last probe; unanswered hosts then complete uncontacted */
#define QF_COMPLETE 0x01        /* XNET_XNQOSINFO_* */
#define QF_CONTACTED 0x02
#define QF_DISABLED 0x04
#define QF_DATA     0x08
typedef struct { int used, on, cb; uint8_t kid[8], d[XH_QOS_DATA]; } QosListen;
typedef struct {
    int used, n, probes; uint32_t gen, data_va; uint8_t *q, *data;
    uint32_t vip[XH_QOS_MAXHOST]; uint8_t kid[XH_QOS_MAXHOST][8], fl[XH_QOS_MAXHOST], nrecv[XH_QOS_MAXHOST], done[XH_QOS_MAXHOST];
    uint64_t sent[XH_QOS_MAXHOST][QOS_PROBES]; uint16_t rtt[XH_QOS_MAXHOST][QOS_PROBES];
} QosJob;
static QosListen QL[8];
static QosJob QJ[XH_QOS_JOBS];
static uint32_t qgen;
static void deliver(uint32_t svip, const uint8_t *pl, int n);
static void pump(void);
static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v & 0xffff); put16(p + 2, v >> 16); }
static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void ctl_send(uint32_t vip, const uint8_t *b, int n) {
    uint8_t pl[4 + XH_MTU] = { 0 };            /* virtual ports 0 -> 0 = control */
    const NetPeer *p;
    memcpy(pl + 4, b, (size_t)n);
    if (vip == vip_of(netlink_self_id(X.nl))) deliver(vip, pl, n + 4);
    else if ((p = peer_by_vip(vip)) != NULL) netlink_send_to(X.nl, p, pl, (size_t)n + 4);
}
static void qos_finish(QosJob *j, int h) {
    uint8_t *i = j->q + 8 + 24 * h; uint16_t r[QOS_PROBES]; int k = j->nrecv[h];
    if (j->done[h]) return;
    memcpy(r, j->rtt[h], sizeof r);
    for (int a = 1; a < k; a++) for (int b = a; b > 0 && r[b] < r[b - 1]; b--) { uint16_t t = r[b]; r[b] = r[b - 1]; r[b - 1] = t; }
    put16(i + 2, (unsigned)j->probes); put16(i + 4, (unsigned)k);
    put16(i + 12, k ? r[0] : 0); put16(i + 14, k ? r[k / 2] : 0);
    /* ponytail: bandwidth is not measured; a LAN-ish constant for any contacted host */
    put32(i + 16, k ? 10000000u : 0); put32(i + 20, k ? 10000000u : 0);
    i[0] = (uint8_t)(j->fl[h] | QF_COMPLETE);   /* last: the title counts COMPLETE flags */
    j->done[h] = 1;
    put32(j->q + 4, get32(j->q + 4) - 1);       /* cxnqosPending */
}
static void qos_ctl(uint32_t svip, const uint8_t *b, int n) {
    if (n >= 15 && b[0] == 'P') {                                   /* answer only a listened XNKID */
        for (int e = 0; e < 8; e++) {
            QosListen *l = &QL[e];
            if (!l->used || memcmp(l->kid, b + 1, 8)) continue;
            uint8_t r[10 + XH_QOS_DATA]; int cb = l->on ? l->cb : 0;
            r[0] = 'R'; memcpy(r + 1, b + 9, 6); r[7] = (uint8_t)l->on; put16(r + 8, (unsigned)cb); memcpy(r + 10, l->d, (size_t)cb);
            ctl_send(svip, r, 10 + cb);
            return;
        }
    } else if (n >= 10 && b[0] == 'R') {
        uint32_t g = get32(b + 1); int h = b[5], p = b[6], cb = b[8] | b[9] << 8;
        for (int k = 0; k < XH_QOS_JOBS; k++) {
            QosJob *j = &QJ[k];
            if (!j->used || j->gen != g || h >= j->n || p >= j->probes || j->done[h] || j->vip[h] != svip) continue;
            uint64_t t = nc_now_ms() - j->sent[h][p];
            j->rtt[h][j->nrecv[h]++] = (uint16_t)(t ? t : 1);            /* 1 ms floor: a LAN ping reads 0 */
            j->fl[h] |= QF_CONTACTED | (b[7] ? 0 : QF_DISABLED);
            if (cb && cb <= XH_QOS_DATA && n >= 10 + cb && !(j->fl[h] & QF_DATA)) {
                uint8_t *i = j->q + 8 + 24 * h;
                memcpy(j->data + h * XH_QOS_DATA, b + 10, (size_t)cb);
                put16(i + 6, (unsigned)cb); put32(i + 8, j->data_va + (uint32_t)(h * XH_QOS_DATA));
                j->fl[h] |= QF_DATA;
            }
            if (!b[7] || j->nrecv[h] >= j->probes) qos_finish(j, h);
        }
    }
}
/* worker, lock not held: a probe round every 10 ms, pumping every 1 ms, then waits for the rest.
 * ponytail: the host answers when its game pumps (any socket call, about once a frame),
 * so the RTT includes up to a frame of host latency; a real Xbox answered in the stack. */
static void qos_thread(void *arg) {
    QosJob *j = &QJ[(intptr_t)arg]; uint32_t g = j->gen; uint64_t end = 0;
    for (int t = 0;; t++) {
        int p = t / 10;
        nc_lock_take(&L);
        int alive = j->used && j->gen == g && X.on, left = 0;
        if (alive) {
            if (t % 10 == 0 && p < j->probes)
                for (int h = 0; h < j->n; h++) {
                    if (j->done[h]) continue;
                    uint8_t b[15]; b[0] = 'P'; memcpy(b + 1, j->kid[h], 8); put32(b + 9, g); b[13] = (uint8_t)h; b[14] = (uint8_t)p;
                    j->sent[h][p] = nc_now_ms(); ctl_send(j->vip[h], b, 15);
                }
            if (t == 10 * j->probes) end = nc_now_ms() + QOS_WAIT_MS;
            pump();
            for (int h = 0; h < j->n; h++) left += !j->done[h];
            if (left && end && nc_now_ms() >= end) { for (int h = 0; h < j->n; h++) qos_finish(j, h); left = 0; }
        }
        nc_lock_give(&L);
        if (!alive || !left) return;
        nc_sleep_ms(1);
    }
}
int xh_qos_listen(const uint8_t kid[8], const void *data, int cb, uint32_t flags) {
    QosListen *l = NULL, *fr = NULL;
    if (cb < 0 || cb > XH_QOS_DATA) return -1;
    nc_lock_take(&L);
    for (int e = 0; e < 8; e++) { if (QL[e].used && !memcmp(QL[e].kid, kid, 8)) l = &QL[e]; if (!QL[e].used && !fr) fr = &QL[e]; }
    if (!l && !(flags & 0x10) && fr) { l = fr; memset(l, 0, sizeof *l); l->used = 1; memcpy(l->kid, kid, 8); }
    if (l) {
        if (flags & 0x04) { memcpy(l->d, data, (size_t)cb); l->cb = cb; }
        if (flags & 0x01) l->on = 1;
        if (flags & 0x02) l->on = 0;
        if (flags & 0x10) l->used = 0;
    }
    nc_lock_give(&L);
    return l || (flags & 0x10) ? 0 : -1;
}
int xh_qos_lookup(int job, int n, const uint32_t *vips, const uint8_t *kids, int probes,
                  uint8_t *q, uint8_t *data, uint32_t data_va) {
    if (job < 0 || job >= XH_QOS_JOBS || n < 0 || n > XH_QOS_MAXHOST) return -1;
    nc_lock_take(&L);
    QosJob *j = &QJ[job];
    memset(j, 0, sizeof *j);
    j->used = 1; j->gen = ++qgen; j->n = n; j->q = q; j->data = data; j->data_va = data_va;
    j->probes = probes < 1 ? 1 : probes > QOS_PROBES ? QOS_PROBES : probes;
    memcpy(j->vip, vips, (size_t)n * 4); memcpy(j->kid, kids, (size_t)n * 8);
    memset(q, 0, 8 + 24 * (size_t)n);
    put32(q, (uint32_t)n); put32(q + 4, (uint32_t)n);
    nc_lock_give(&L);
    if (n) nc_thread(qos_thread, (void *)(intptr_t)job);
    return 0;
}
void xh_qos_release(int job) { if (job >= 0 && job < XH_QOS_JOBS) { nc_lock_take(&L); QJ[job].used = 0; nc_lock_give(&L); } }

/* ---------- pump (lock held) ---------- */
static void deliver(uint32_t svip, const uint8_t *pl, int n) {
    if (n < 4) return;
    int sp = pl[0] << 8 | pl[1], dp = pl[2] << 8 | pl[3];
    if (!sp && !dp) { qos_ctl(svip, pl + 4, n - 4); return; }   /* game sockets never use port 0 (bind assigns one) */
    static unsigned dl;   /* diag: first deliveries */
    int hit = -1;
    for (int i = 0; i < XH_NSOCK && hit < 0; i++) if (S[i].used && S[i].port == dp) hit = i + 1;
    if (dl++ < 30) {
        char hx[2 * 200 + 1]; int k = n - 4 < 200 ? n - 4 : 200;
        hex(pl + 4, (size_t)k, hx);
        LOG("deliver %d bytes port %d -> %d: %s %d: %s\n", n - 4, sp, dp, hit > 0 ? "socket" : "NO SOCKET", hit, hx);
    }
    for (int i = 0; i < XH_NSOCK; i++) {
        VSock *v = &S[i];
        if (!v->used || v->port != dp) continue;
        if (v->tail - v->head >= XH_QLEN) return;
        Dgram *d = &v->q[v->tail % XH_QLEN];
        d->len = (uint16_t)(n - 4); d->sport = (uint16_t)sp; d->svip = svip; memcpy(d->d, pl + 4, (size_t)(n - 4));
        v->tail++; v->ndel++; return;
    }
}
static void pump(void) {
    uint64_t now = nc_now_ms(); uint8_t buf[1200]; NetPeer f; int n, np;
    if (!X.room && now >= X.t_hello) {           /* LAN discovery: subnet + same machine */
        X.t_hello = now + 1000;
        for (int k = 0; k < 8; k++) { netlink_announce(X.nl, "255.255.255.255", (uint16_t)(X.base + k)); netlink_announce(X.nl, "127.0.0.1", (uint16_t)(X.base + k)); }
    }
    if (now >= X.t_keep) {                       /* keep NAT mappings open */
        const NetPeer *p = netlink_peers(X.nl, &np);
        X.t_keep = now + 5000;
        for (int i = 0; i < np; i++) ann(p[i].ip_be, ntohs(p[i].port_be));
    }
    if (X.room && now >= X.t_punch) {            /* hole punch: both sides fire at each other's endpoints */
        X.t_punch = now + 100;
        for (int c = 0; c < X.ncand; c++) {
            Cand *k = &X.cand[c];
            if (k->until <= now || id_known(k->id)) continue;
            /* For one poll period (+1 s) after we learn a peer, punch with a low TTL: the packet
             * opens our NAT but dies before theirs. A full-TTL packet reaching their NAT before
             * their own first punch leaves a conntrack entry there that moves their mapping to
             * another port (seen on Linux NATs, nat_test.sh), and the punch never meets. Both
             * sides learn each other within one poll period, so both mappings exist first. */
            int low = now - k->since < (uint64_t)X.poll_ms + 1000;
            int ttl = low ? X.punch_ttl : X.ttl, fd = netlink_fd(X.nl);
            setsockopt(fd, IPPROTO_IP, IP_TTL, (const char *)&ttl, sizeof ttl);
            ann(k->ip[0], k->port[0]); ann(k->ip[1], k->port[1]);
            if (low) setsockopt(fd, IPPROTO_IP, IP_TTL, (const char *)&X.ttl, sizeof X.ttl);
        }
    }
    while ((n = netlink_poll(X.nl, buf, sizeof buf, &f)) >= 0)
        if (n > 0) deliver(vip_of(f.id), buf, n);
    {   /* diag: each new link peer, once */
        static int seen;
        const NetPeer *p = netlink_peers(X.nl, &np);
        for (; seen < np; seen++) LOG("peer %08x at %08x port %u\n", (unsigned)p[seen].id, (unsigned)ntohl(p[seen].ip_be), ntohs(p[seen].port_be));
    }
    if (X.log && now >= X.t_stat) {   /* diag: per virtual socket, every 5 s */
        X.t_stat = now + 5000;
        for (int i = 0; i < XH_NSOCK; i++)
            if (S[i].used) LOG("sock %d port %d: delivered %u, recv calls %u, queued %u, sent %u (failed %u, last errno %d to %08x), peers %d\n", i + 1, S[i].port, S[i].ndel, S[i].nrecv, S[i].tail - S[i].head, S[i].nsend, S[i].nfail, last_err, (unsigned)ntohl(last_err_ip), np);
    }
}

/* ---------- public ---------- */
int xh_start(const XhCfg *cfg) {
    char code[65]; const char *room = cfg->room && *cfg->room ? cfg->room : NULL;
    nc_lock_take(&L);
    if (X.on || X.stop) { nc_lock_give(&L); return X.on ? 0 : -1; }
    X.log = cfg->log; X.poll_ms = cfg->poll_ms > 100 ? cfg->poll_ms : 5000; X.eph = 49152;
    snprintf(X.ntfy, sizeof X.ntfy, "%s", cfg->ntfy ? cfg->ntfy : "");
    snprintf(X.stun, sizeof X.stun, "%s", cfg->stun ? cfg->stun : "");
    if (room) {
        uint8_t m[32], t[32];
        pbkdf2_sha256(room, "CSKY-room-v1", XH_ITERS, m, 32);
        nl_hmac_sha256(m, 32, (const uint8_t *)"link", 4, t); hex(t, 32, code);   /* netlink key = HMAC(salt, this) */
        nl_hmac_sha256(m, 32, (const uint8_t *)"sign", 4, X.sigkey);
        nl_hmac_sha256(m, 32, (const uint8_t *)"topic", 5, t); strcpy(X.topic, "csky-"); hex(t, 12, X.topic + 5);
        X.room = 1;
    } else snprintf(code, sizeof code, "CSKY-LAN-v1");
    X.base = cfg->port ? cfg->port : netlink_port_for(code);
    for (int k = 0; k < 8 && !X.nl; k++) X.nl = netlink_open(code, cfg->bind_ip ? cfg->bind_ip : "0.0.0.0", (uint16_t)(X.base + k));
    if (!X.nl) { nc_lock_give(&L); LOG("no free UDP port at %u..%u\n", X.base, X.base + 7); return -1; }
    {   /* A mission/match start re-executes the process (kernel_relaunch). The game carries its
         * peers' XNADDRs over in the reboot data, so the new image must keep our id (= virtual IP). */
        /* RECOMP_NET_ID_FILE: the PS5 relaunch keeps no environment, so the id lives in a file there */
        const char *ie = getenv("RECOMP_NET_ID"), *idf = getenv("RECOMP_NET_ID_FILE");
        char b[12] = { 0 };
        FILE *f;
        if ((!ie || !*ie) && idf && (f = fopen(idf, "r")) != NULL) { if (fgets(b, sizeof b, f)) ie = b; fclose(f); }
        if (ie && *ie) netlink_set_id(X.nl, (uint32_t)strtoul(ie, NULL, 16));
        else {
            snprintf(b, sizeof b, "%08x", (unsigned)netlink_self_id(X.nl));
#ifndef _WIN32
            setenv("RECOMP_NET_ID", b, 1);
#endif
            if (idf && (f = fopen(idf, "w")) != NULL) { fputs(b, f); fclose(f); }
        }
    }
    if (X.room) {
        socklen_t tl = sizeof X.ttl;
        if (getsockopt(netlink_fd(X.nl), IPPROTO_IP, IP_TTL, (char *)&X.ttl, &tl) || X.ttl <= 0) X.ttl = 64;
        X.punch_ttl = cfg->punch_ttl > 0 ? cfg->punch_ttl : 2;
        if (stun(&X.pub_ip, &X.pub_port)) LOG("STUN failed: only same-LAN peers can join\n");
        X.lan_ip = local_ip_toward(X.stun, "stun.l.google.com", 19302);
        nc_thread(rdv_thread, NULL);
    }
    X.on = 1;
    LOG("up: %s mode, port %u, id %08x\n", X.room ? "room" : "LAN", netlink_bound_port(X.nl), (unsigned)netlink_self_id(X.nl));
    nc_lock_give(&L);
    return 0;
}
int xh_start_env(void) {
    const char *e = getenv("RECOMP_NET"), *p = getenv("RECOMP_NET_PORT"), *pm = getenv("RECOMP_NET_POLL_MS");
    XhCfg c;
    if (e && *e == '0') return -1;
    memset(&c, 0, sizeof c);
    c.room = getenv("RECOMP_NET_LAN") && *getenv("RECOMP_NET_LAN") == '1' ? NULL : getenv("RECOMP_NET_ROOM");
    c.port = p ? (uint16_t)atoi(p) : 0;
    c.ntfy = getenv("RECOMP_NET_NTFY"); c.stun = getenv("RECOMP_NET_STUN"); c.bind_ip = getenv("RECOMP_NET_BIND");
    c.log = getenv("RECOMP_NET_LOG") && *getenv("RECOMP_NET_LOG") == '1';
    c.poll_ms = pm ? atoi(pm) : 0;
    c.punch_ttl = getenv("RECOMP_NET_PUNCH_TTL") ? atoi(getenv("RECOMP_NET_PUNCH_TTL")) : 0;
    return xh_start(&c);
}
/* ponytail: for exit and tests. stop stays set, so a stopped layer is not restarted
 * in the same process (the rendezvous thread may still be inside an HTTP call). */
void xh_stop(void) {
    X.stop = 1;
    nc_lock_take(&L);
    X.on = 0;
    nc_lock_give(&L);
}
void xh_pump(void) { nc_lock_take(&L); if (X.on) pump(); nc_lock_give(&L); }

int xh_socket(void) {
    int r = -1;
    nc_lock_take(&L);
    for (int i = 0; i < XH_NSOCK && r < 0; i++) if (!S[i].used) { memset(&S[i], 0, sizeof S[i]); S[i].used = 1; r = i + 1; }
    nc_lock_give(&L);
    return r;
}
int xh_bind(int s, uint16_t port) {
    int r = -1;
    nc_lock_take(&L);
    VSock *v = vs(s);
    if (v) {
        if (!port) port = X.eph++;
        r = 0;
        for (int i = 0; i < XH_NSOCK; i++) if (S[i].used && &S[i] != v && S[i].port == port) r = -1;   /* in use */
        if (!r) v->port = port;
    }
    nc_lock_give(&L);
    return r;
}
int xh_sendto(int s, uint32_t vip, uint16_t port, const void *buf, int len) {
    uint8_t pl[4 + XH_MTU]; int r = len, np;
    nc_lock_take(&L);
    VSock *v = vs(s);
    if (!X.on || !v || len < 0 || len > XH_MTU) { nc_lock_give(&L); return -1; }
    if (!v->port) v->port = X.eph++;                                 /* implicit bind, as winsock does */
    pl[0] = (uint8_t)(v->port >> 8); pl[1] = (uint8_t)v->port; pl[2] = (uint8_t)(port >> 8); pl[3] = (uint8_t)port;
    memcpy(pl + 4, buf, (size_t)len);
    if (vip == vip_of(netlink_self_id(X.nl))) deliver(vip, pl, len + 4);
    else if (vip == XH_BROADCAST) {   /* every discovered peer once (a peer may be listed under two addresses) */
        const NetPeer *p = netlink_peers(X.nl, &np);
        for (int i = 0; i < np; i++) { int dup = 0; for (int j = 0; j < i; j++) dup |= p[j].id == p[i].id; if (!dup) { v->nsend++; if (netlink_send_to(X.nl, &p[i], pl, (size_t)len + 4) < 0) { v->nfail++; last_err = errno; last_err_ip = p[i].ip_be; } } }
    } else {
        const NetPeer *p = peer_by_vip(vip);
        v->nsend++;
        if (!p || netlink_send_to(X.nl, p, pl, (size_t)len + 4) < 0) { r = -2; v->nfail++; last_err = errno; last_err_ip = p ? p->ip_be : 0; }   /* unreachable */
    }
    nc_lock_give(&L);
    return r;
}
int xh_recvfrom(int s, void *buf, int cap, uint32_t *vip, uint16_t *port, int wait_ms) {
    uint64_t end = nc_now_ms() + (uint64_t)(wait_ms > 0 ? wait_ms : 0);
    for (;;) {
        nc_lock_take(&L);
        VSock *v = vs(s);
        if (!X.on || !v) { nc_lock_give(&L); return -1; }
        v->nrecv++;
        pump();
        if (v->head != v->tail) {
            Dgram *d = &v->q[v->head++ % XH_QLEN];
            int n = d->len < cap ? d->len : cap;                        /* truncates, as UDP recv does */
            memcpy(buf, d->d, (size_t)n);
            if (vip) *vip = d->svip;
            if (port) *port = d->sport;
            nc_lock_give(&L);
            return n;
        }
        nc_lock_give(&L);
        if (wait_ms == 0 || (wait_ms > 0 && nc_now_ms() >= end)) return -1;
        nc_sleep_ms(1);
    }
}
int xh_pending(int s) {
    nc_lock_take(&L);
    VSock *v = vs(s); int r = 0;
    if (X.on && v) { pump(); if (v->head != v->tail) r = v->q[v->head % XH_QLEN].len; }
    nc_lock_give(&L);
    return r;
}
int xh_close(int s) { nc_lock_take(&L); VSock *v = vs(s); if (v) v->used = 0; nc_lock_give(&L); return v ? 0 : -1; }

void xh_random(void *p, size_t n) { nc_random(p, n); }
uint32_t xh_self_vip(void) { return X.nl ? vip_of(netlink_self_id(X.nl)) : 0; }
void xh_xnaddr(uint8_t out[36]) {
    uint32_t id = X.nl ? netlink_self_id(X.nl) : 0, v = xh_self_vip();
    memset(out, 0, 36);
    memcpy(out, &v, 4);                                                   /* ina: the virtual address */
    out[10] = 0x00; out[11] = 0x50; out[12] = 0xF2;                       /* abEnet: a stable fake MAC */
    out[13] = (uint8_t)(id >> 16); out[14] = (uint8_t)(id >> 8); out[15] = (uint8_t)id;
    memcpy(out + 16, &id, 4);                                             /* abOnline: the peer id */
}
int xh_peer_count(void) {
    int n, u = 0;
    nc_lock_take(&L);
    if (X.nl) { const NetPeer *p = netlink_peers(X.nl, &n); for (int i = 0; i < n; i++) { int dup = 0; for (int j = 0; j < i; j++) dup |= p[j].id == p[i].id; u += !dup; } }
    nc_lock_give(&L);
    return u;
}
int xh_vip_known(uint32_t vip) { nc_lock_take(&L); int r = X.nl && (vip == xh_self_vip() || peer_by_vip(vip)); nc_lock_give(&L); return r; }
