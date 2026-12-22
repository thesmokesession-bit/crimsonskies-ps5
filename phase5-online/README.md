# Online play: System Link over LAN, room codes over the internet

The title's XNet library is linked into the XBE (section `.XNET`). Its exported winsock and
XNet calls are stdcall thunks that load the CXn singleton `[0x0032DBB0]` and jump to a method.
Every caller (game `.text` and the in-image XOnline library) goes through those thunks, so the
18 the System Link path uses are wrapped in `cs_xnet.c` and answered by `xnet_host.c`. The real
XNet stack and the NIC are never reached.

- **LAN (default, no code):** fixed link key, HELLO broadcast every second to
  `255.255.255.255` and `127.0.0.1` on ports base..base+7. Two instances on one machine find
  each other: the second one takes base+1.
- **Room (`RECOMP_NET_ROOM=<code>`):** PBKDF2-HMAC-SHA256(code, 50 000 rounds) gives the
  ntfy.sh topic, the link key and the signing key. Each side asks STUN for its public
  mapping and posts a signed endpoint (`CSKY1 id pub:port lan:port time hmac`). Then both
  sides punch UDP holes. No port forwarding and no paid server, the same approach as
  Frequency. On top of Frequency, this adds the hole punching.
- The game sees virtual addresses `10.x.y.z` derived from each peer's id. The game's sockets
  are virtual ports multiplexed over one real UDP socket (Xbox did the same over UDP 3074).
  Every packet carries an HMAC from the link key, so a wrong code or a forged packet is
  dropped (netlink.c).

## Files

| file | goes to |
|---|---|
| `cs_xnet.c` | `crimsonskies-recomp/src/game/` (APPLY_COPY) |
| `xnet_host.c/.h`, `netcompat.h`, `netlink.c/.h` | stay here; built from here by `cmake.diff` |
| `regen.diff` | `crimsonskies-recomp/regen.sh`: adds `cs_xnet.c` to the `--exclude-manual` scan |
| `cmake.diff` | game `CMakeLists.txt`: sources, include dir, `ws2_32` (Windows), `pthread` |
| `netlink.diff` | `netlink.c/.h`: Winsock shim, no `SO_REUSEADDR` (on Linux it let two instances share a port), one DATA per poll (it used to drop the rest), plus `netlink_send_to/fd/peers/bound_port` and `nl_hmac_sha256` |
| `runner.diff` | `scripts/claude-runner.sh`: `apply online` and `run2` (two instances). Apply it by hand while the runner is stopped |
| `online_test.c`, `nat_test.sh`, `xnet_hooks_test.c` | stay here (tests) |

## The hooks (all `_gen` wrappers; `RECOMP_NET=0` = every one runs its stock body)

Names are **inferred**, not taken from symbols. Each argument count comes from the body's
`ret N`, the meaning comes from the call-site arguments, and errors come from WSA codes in the body.

| VA | call | evidence |
|---|---|---|
| `0x273595` | socket(af,type,proto) | game `0x1AFB40` pushes (2,1,6) / (2,2,0xFE) |
| `0x2735A0` | closesocket(s) | socket-class dtor `0x1AFA2D` |
| `0x2735D0` | bind(s,addr,16) | `0x1AFA4A` pushes 0x10 |
| `0x2735B6` | ioctlsocket(s,cmd,argp) | XOnline call passes `0x8004667E` (FIONBIO) |
| `0x2735C1` | setsockopt(s,lvl,opt,val,len) | `ret 0x14`, pushes `0xFFFF` (SOL_SOCKET), 0x4001, 4 |
| `0x27360F` | recv(s,buf,len,flags) | `ret 0x10`, shares the receive core `0x274DB0` with WSARecv |
| `0x273638` | sendto(s,buf,len,0,to,16) | `ret 0x18`, calls WSASendTo core `0x275367` (checks 127.0.0.1 / 0xE0) |
| `0x2734EF` | XNetRandom(pb,cb) | (ptr, 8) / (ptr, 0x60) |
| `0x2734FA` | XNetCreateKey(kid,key) | args `[esi+0xAD]`, `[esi+0xBD]` (8 + 16 bytes) |
| `0x273505` | XNetRegisterKey(kid,key) | same pair |
| `0x273510` | XNetUnregisterKey(kid) | `[esi+0xAD]` |
| `0x27351B` | XNetXnAddrToInAddr(xna,kid,pina) | third arg is a local out pointer; checks the kid's 0x80 bit |
| `0x27358A` | XNetGetTitleXnAddr(xna) | null-object path returns 1 (not PENDING) |
| `0x273700` | XNetConnect(ina) | `0x19A7C6`, looks up by IN_ADDR then starts a connect |
| `0x27370B` | XNetGetConnectStatus(ina) | null-object path returns 3 = LOST |
| `0x273554` | XNetQosListen(kid,pb,cb,bps,flags) | method `0x273490` `ret 0x14`; game pushes ([sess+0xAD], 0,0,0, 1 / 2 / 0x10) at `0x52172`, `0x54D80`, `0x572CF` (never SET_DATA) |
| `0x273563` | XNetQosLookup(12 args) | thunk itself `ret 0x30`, null path 0x276D; game `0x5592A` passes cxna, XNADDR/XNKID/XNKEY arrays from session entries (+0xC/+0x4/+0x30), cProbes, `&[esi+0x89C0]` |
| `0x27357F` | XNetQosRelease(pxnqos) | method `0x2734A6` `ret 4`; game `0x538D8`, `0x559F3`, `0x56D3F`, `0x57D5C`; XOnline `0x25F24A` |

**QoS (the lobby ping).** Sessions are found by the game's broadcast socket (hooked above). For
each session in the list the client then calls XNetQosLookup; `0x537A0` waits until at least
80 % (and min(n,4)) of the XNQOSINFO have COMPLETE, then marks each session reachable when
CONTACTED and not DISABLED and copies the 24 bytes. With the stock body (0x276D) no session was
ever marked. Now: listen = a per-XNKID table that answers probes (blob when SET_DATA; DISABLED
when disabled; silence for an unknown XNKID). Lookup = control datagrams on virtual ports 0->0
over the link, a worker thread per lookup (probe round every 10 ms, then 1 s wait), results
written straight into the guest XNQOS (bFlags last, then cxnqosPending--). Guest memory is one
`xbox_HeapAlloc` arena of 4 slots (header + 32 infos + 32 x 512-byte pbData), reused on release
because the toolkit heap never frees. RTT includes up to a frame of host latency (the host
answers when its game pumps). Bandwidth is a constant 10 Mbit/s, not measured.

Errors go to the game through its own SetLastError (`0x1C57F6`). GetLastError (`0x1C57CE`) and
WSAGetLastError (`0x273AA5`) then read them back unchanged.

## Environment

| var | meaning |
|---|---|
| (none) | LAN System Link; works with no room code |
| `RECOMP_NET_ROOM=<words>` | internet room. Every player uses the same words |
| `RECOMP_NET_LAN=1` | force LAN even if a room is set |
| `RECOMP_NET=0` | off: stock XNet bodies (the old behaviour) |
| `RECOMP_NET_LOG=1` | `[NET]` lines on stderr |
| `RECOMP_NET_PORT=<n>` | base UDP port (default derived from the key; +1..+7 if taken) |
| `RECOMP_NET_BIND=<ip>` | bind address (default 0.0.0.0) |
| `RECOMP_NET_NTFY=host[:port]` | rendezvous server (default `ntfy.sh:80`, plain HTTP; PS5 has no libcurl) |
| `RECOMP_NET_STUN=host[:port]` | STUN server (default `stun.l.google.com:19302`) |
| `RECOMP_NET_POLL_MS=<ms>` | ntfy poll period (default 5000, kept low for ntfy.sh rate limits) |
| `RECOMP_NET_PUNCH_TTL=<n>` | TTL of the first punches (default 2; try 3 behind carrier-grade NAT) |

Why low-TTL first punches: `nat_test.sh` shows that a full-TTL punch which reaches the far
Linux NAT before that side has punched leaves a conntrack entry there. The far side's own
mapping then moves to another port, and the two punches never meet (`PUNCH_TTL=64` fails).
During the first poll period plus 1 s, punches go out with TTL 2. They open our own NAT and
die before reaching the far one.

## Apply (game not running), from `crimsonskies-ps5/`

**online2 (XNetQos, 2026-12-02):** netlink.diff, regen.diff, cmake.diff and runner.diff are already
applied on the Mac, so `APPLY_PATCHES` is now empty and `apply online` only copies the new
`cs_xnet.c` (18 hooks) into `src/game/`. `xnet_host.c/.h` are built from here, so nothing else to
copy. The lead runs, once the runner is back: `apply online`, `regen`, `build`, then the grep below
must print 18. Backup of the replaced phase5-online files: `jobs/backup/online2-*`.

With the runner: stop it, then `patch -p1 < phase5-online/runner.diff`, then start it again.
After that, queue the jobs `apply online`, `regen` and `build`.

By hand:
```sh
cp phase5-online/cs_xnet.c crimsonskies-recomp/src/game/
patch -p1 < phase5-online/netlink.diff
patch -p1 < phase5-online/regen.diff
patch -p1 < phase5-online/cmake.diff
(cd crimsonskies-recomp && ./regen.sh)
grep -hE '^void sub_(00273595|002735A0|002735D0|002735B6|002735C1|0027360F|00273638|002734EF|002734FA|00273505|00273510|0027351B|0027358A|00273700|0027370B|00273554|00273563|0027357F)_gen\(void\)' crimsonskies-recomp/src/game/recomp/gen/recomp_*.c | wc -l   # 18
cmake --build crimsonskies-recomp/build-mac
```
Without the regen step, the build fails to link: duplicate `sub_X` definitions and missing `sub_X_gen`.

## Cloud checks (run; see GATES-online.md)
```sh
cc -std=c11 -Wall -Wextra -Werror -DNET_SELFTEST netlink.c -o nl && ./nl              # NETLINK_SELFTEST_OK
cc -std=gnu11 -O1 -Wall -Wextra -Werror online_test.c xnet_host.c netlink.c -lpthread -o online_test
./online_test loopback          # ONLINE_LOOPBACK_OK (discovery, join, 10k datagrams, forgeries, signatures)
./online_test rdv               # ONLINE_RENDEZVOUS_OK (local mock ntfy + STUN, wrong code, forged endpoint)
./online_test rdv tamper        # must FAIL: the mock flips a signature character
sudo ./nat_test.sh ./online_test                 # ONLINE_RENDEZVOUS_NAT_OK (two real kernel NATs, Linux netns)
PUNCH_TTL=64 sudo ./nat_test.sh ./online_test    # must FAIL
I="-I../xboxrecomp/templates/runtime -I../xboxrecomp/src/kernel"
cc -std=gnu11 -Wall -Wextra -Werror -I. $I xnet_hooks_test.c cs_xnet.c xnet_host.c netlink.c -lpthread -o hk
./hk && RECOMP_NET=0 ./hk       # XNET_HOOKS_OK twice (live over loopback incl. QoS round trip, then stock 18/18)
QOS_WRONG_KID=1 ./hk            # must FAIL: the blob only answers the listened XNKID
```
None of these touches a real external server. Run here on Linux; the C tests are plain POSIX and should run on macOS (not tried). `nat_test.sh` needs Linux, root and iproute2.

## In-game test plan (lead)

1. **Builds and stays stock when off.** Run `run 120 net_off RECOMP_NET=0`. It should behave
   exactly like the last good run.
2. **Two instances on one Mac (LAN, no code).** Run `run2 300 sl RECOMP_NET_LOG=1` (window
   off). Look for `[NET] up: LAN mode, port P` in `sl_a` and `port P+1` in `sl_b`. Look for
   `socket(2, 2, ...)`, `bind(...)` and `sendto(... 255.255.255.255:...)` in both. If there
   are no `[NET]` lines, the title never reached its network code in that window. That
   result is inconclusive, not a pass.
3. **Lobby by hand.** Start two windowed instances (`RECOMP_FB_WINDOW=1 RECOMP_NET_LOG=1`,
   the second with `CRIMSONSKIES_SAVE=.../saves_b`). Host a System Link game on one and join
   from the other: Multiplayer > System Link. Pass means the session shows up and a match
   starts (GATES.md G3).
4. **Room code on one Mac.** Same as step 3, with `RECOMP_NET_ROOM=three-word-code` on both.
   Look for `candidate <id>`, then `up: room mode`, then the lobby.
5. **Mac <-> PS5.** Once the PS5 build runs: LAN first (same network, no code), then room
   code with the PS5 on another network or a phone hotspot. If the PS5 logs `STUN failed`,
   only same-LAN play works. Check that getaddrinfo, `IP_TTL` and pthreads behave on the
   payload SDK.

## Risks and what is not done

1. The function names are inferred (table above). XNetQos* is now wrapped (online2, see
   GATES-online2.md); it was the likely cause of an empty lobby. Still untested in game.
2. TCP (type 1) sockets are refused with WSAEPROTONOSUPPORT. The game's socket class
   supports TCP. No System Link path calling connect, listen or accept was found in `.text`
   (only XOnline does).
3. Peers never expire, so a player who quits still shows as CONNECTED. Sockets are
   datagram only, and the payload limit is 1164 bytes.
4. Same as Frequency: plain HTTP to ntfy.sh, so the public IP:port pairs are visible on the
   topic. The topic is a PBKDF2 hash, and every endpoint is HMAC-signed and must be under 10
   minutes old. A symmetric NAT (some mobile carriers) cannot be punched. Such a player
   needs LAN or `RECOMP_NET_PORT` plus a port forward.
5. Windows was only compile-checked (mingw, `-Werror`). PS5 was not compiled at all.
