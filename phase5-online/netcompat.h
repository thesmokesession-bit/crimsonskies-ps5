/* netcompat.h - the few socket/time/thread calls that differ between POSIX
 * (macOS, Linux, PS5/FreeBSD) and Windows (Winsock). Header-only. */
#ifndef NETCOMPAT_H
#define NETCOMPAT_H
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#ifdef _WIN32
#  ifndef _WIN32_WINNT
#    define _WIN32_WINNT 0x0600   /* inet_pton, GetTickCount64, SRWLOCK */
#  endif
#  ifndef _CRT_RAND_S
#    define _CRT_RAND_S
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#  include <stdlib.h>
typedef int nc_ssize;
#  define nc_close closesocket
static inline int  nc_wouldblock(void) { return WSAGetLastError() == WSAEWOULDBLOCK; }
static inline void nc_init(void) { static int d; if (!d) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); d = 1; } }
static inline void nc_nonblock(int fd) { u_long on = 1; ioctlsocket((SOCKET)fd, FIONBIO, &on); }
static inline void nc_sleep_ms(int ms) { Sleep((DWORD)ms); }
static inline uint64_t nc_now_ms(void) { return GetTickCount64(); }
static inline void nc_random(void *p, size_t n) { unsigned v; for (size_t i = 0; i < n; i++) { rand_s(&v); ((uint8_t *)p)[i] = (uint8_t)v; } }
static inline void nc_timeout(int fd, int ms) { DWORD t = (DWORD)ms; setsockopt((SOCKET)fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&t, sizeof t); setsockopt((SOCKET)fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&t, sizeof t); }
typedef SRWLOCK nc_lock;
#  define NC_LOCK_INIT SRWLOCK_INIT
static inline void nc_lock_take(nc_lock *l) { AcquireSRWLockExclusive(l); }
static inline void nc_lock_give(nc_lock *l) { ReleaseSRWLockExclusive(l); }
typedef struct { void (*fn)(void *); void *arg; } nc_tramp;
static DWORD WINAPI nc_run(LPVOID p) { nc_tramp t = *(nc_tramp *)p; free(p); t.fn(t.arg); return 0; }
static inline void nc_thread(void (*fn)(void *), void *arg) { nc_tramp *t = malloc(sizeof *t); t->fn = fn; t->arg = arg; CloseHandle(CreateThread(NULL, 0, nc_run, t, 0, NULL)); }
#else
#  include <unistd.h>
#  include <stdlib.h>
#  include <fcntl.h>
#  include <errno.h>
#  include <time.h>
#  include <pthread.h>
#  include <sys/types.h>
#  include <sys/socket.h>
#  include <sys/time.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  include <netdb.h>
typedef ssize_t nc_ssize;
#  define nc_close close
static inline int  nc_wouldblock(void) { return errno == EWOULDBLOCK || errno == EAGAIN; }
static inline void nc_init(void) {}
static inline void nc_nonblock(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK); fcntl(fd, F_SETFD, FD_CLOEXEC); }   /* a relaunch (execv) must free the port */
static inline void nc_sleep_ms(int ms) { struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&t, NULL); }
static inline uint64_t nc_now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u; }
/* ponytail: /dev/urandom, else time^pid. Only ids and XNet key bytes come from
 * here; link security rests on the room-code key, not on these. */
static inline void nc_random(void *p, size_t n) {
    FILE *u = fopen("/dev/urandom", "rb");
    if (!u || fread(p, 1, n, u) != n) { uint64_t s = (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 20) ^ nc_now_ms();
        for (size_t i = 0; i < n; i++) { s = s * 6364136223846793005ull + 1442695040888963407ull; ((uint8_t *)p)[i] = (uint8_t)(s >> 56); } }
    if (u) fclose(u);
}
static inline void nc_timeout(int fd, int ms) { struct timeval t = { ms / 1000, (ms % 1000) * 1000 }; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t); setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof t); }
typedef pthread_mutex_t nc_lock;
#  define NC_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
static inline void nc_lock_take(nc_lock *l) { pthread_mutex_lock(l); }
static inline void nc_lock_give(nc_lock *l) { pthread_mutex_unlock(l); }
typedef struct { void (*fn)(void *); void *arg; } nc_tramp;
static void *nc_run(void *p) { nc_tramp t = *(nc_tramp *)p; free(p); t.fn(t.arg); return NULL; }
static inline void nc_thread(void (*fn)(void *), void *arg) { nc_tramp *t = malloc(sizeof *t); pthread_t th; t->fn = fn; t->arg = arg; if (pthread_create(&th, NULL, nc_run, t) == 0) pthread_detach(th); }
#endif
#endif
