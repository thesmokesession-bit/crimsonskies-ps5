/*
 * ps5-emutls.c - a faster __emutls_get_address (linked with --wrap).
 *
 * The SDK's clang emulates thread-locals: every lifted function reaches the
 * guest registers (g_eax .. g_fs_base, __thread) through
 * __emutls_get_address, which calls libkernel's pthread_getspecific each time
 * (73,322 call sites, ~5 per lifted function). This keeps the original for
 * allocation and caches each thread's object addresses, found by the thread's
 * TCB self pointer (%fs:0), so the common case is a few loads and no call.
 * Objects never move once emutls allocates them, so a cached address stays
 * valid for the thread's life.
 *
 * Off until ps5_fast_tls_enable() (ps5-support.c) has checked that %fs:0 is a
 * per-thread self pointer; RECOMP_FAST_TLS=0 keeps it off.
 * ponytail: 256 threads and 128 variables in the table; past that, the
 * original path. Freed at thread exit by a key destructor.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct { size_t size, align; uintptr_t index; void *value; } EmuCtl;
void *__real___emutls_get_address(EmuCtl *c);

#define NTHR 256
#define NOBJ 128
typedef struct { void *obj[NOBJ]; unsigned slot; } Thr;
static struct { volatile uintptr_t tp; Thr *volatile t; } s_tab[NTHR];
static int s_on;
static pthread_key_t s_key;

static inline uintptr_t tp_self(void)
{
	uintptr_t tp;
	__asm__ volatile("movq %%fs:0, %0" : "=r"(tp));
	return tp;
}

static inline unsigned tp_hash(uintptr_t tp) { return (unsigned)((tp >> 4) ^ (tp >> 14)) & (NTHR - 1); }

static void thr_gone(void *p)
{
	Thr *t = (Thr *)p;
	s_tab[t->slot].t = NULL;
	__atomic_store_n(&s_tab[t->slot].tp, (uintptr_t)1, __ATOMIC_RELEASE);   /* tombstone */
	free(t);
}

static Thr *thr_find(uintptr_t tp)
{
	unsigned h = tp_hash(tp), i;
	for (i = 0; i < NTHR; i++) {
		unsigned s = (h + i) & (NTHR - 1);
		uintptr_t v = __atomic_load_n(&s_tab[s].tp, __ATOMIC_ACQUIRE);
		if (v == tp) return s_tab[s].t;
		if (v == 0) return NULL;
	}
	return NULL;
}

static Thr *thr_add(uintptr_t tp)
{
	unsigned h = tp_hash(tp), i;
	Thr *t = (Thr *)calloc(1, sizeof *t);
	if (!t) return NULL;
	for (i = 0; i < NTHR; i++) {
		unsigned s = (h + i) & (NTHR - 1);
		uintptr_t v = __atomic_load_n(&s_tab[s].tp, __ATOMIC_ACQUIRE);
		if ((v == 0 || v == 1) && __atomic_compare_exchange_n(&s_tab[s].tp, &v, tp, 0,
		                                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			t->slot = s;
			s_tab[s].t = t;          /* a reader that sees tp before t takes the slow path */
			pthread_setspecific(s_key, t);
			return t;
		}
	}
	free(t);
	return NULL;
}

void *__wrap___emutls_get_address(EmuCtl *c)
{
	if (s_on) {
		uintptr_t ix = __atomic_load_n(&c->index, __ATOMIC_ACQUIRE);
		Thr *t = thr_find(tp_self());
		if (t && ix && ix < NOBJ && t->obj[ix]) return t->obj[ix];
		void *p = __real___emutls_get_address(c);
		ix = __atomic_load_n(&c->index, __ATOMIC_ACQUIRE);
		if (!t) t = thr_add(tp_self());
		if (t && ix && ix < NOBJ) t->obj[ix] = p;
		return p;
	}
	return __real___emutls_get_address(c);
}

/* 1 when on: %fs:0 must be the TCB's self pointer (the x86-64 TLS ABI gives
   each thread its own TCB, so the key is per thread). */
uintptr_t ps5_tls_diag[3];   /* %fs:0, the word there, pthread_key_create's result (logged) */
int ps5_fast_tls_enable(void)
{
	uintptr_t a = tp_self();
	ps5_tls_diag[0] = a;
	if (!a) return 0;
	ps5_tls_diag[1] = *(volatile uintptr_t *)a;
	if (ps5_tls_diag[1] != a) return 0;
	ps5_tls_diag[2] = (uintptr_t)pthread_key_create(&s_key, thr_gone);
	if (ps5_tls_diag[2] != 0) return 0;
	s_on = 1;
	return 1;
}
