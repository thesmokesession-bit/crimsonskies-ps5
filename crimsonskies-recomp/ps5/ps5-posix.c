/* POSIX calls a PS5 title does not survive, replaced at link time.
 *
 * A native title has no environment, no working directory and no argv, and the C
 * library's own versions of these do not fail politely: they take the process down.
 * The toolkit calls getenv 178 times and getcwd once (src/kernel/kernel_path.c), the
 * game's own code calls them everywhere, so wrapping them once is the only way through.
 * Linked with --wrap (ps5/ps5-vk.cmake), so every call reaches these instead, including
 * the calls made from inside the toolkit and the C++ runtime.
 *
 * Adapted from ref-jsrf-ps5/ps5/ps5-posix.c (github.com/Marice/jsrf-ps5, MIT,
 * Copyright (c) 2026 Marice Lamain). The environment, working-directory, access,
 * realpath, directory-manifest, crash-report, thread-stack, fflush and device sections
 * are his, close to his text where the reasoning still holds (it is the same console
 * and, in places, the same failure).
 *
 * Removed, because they served JSRF's engine and not this one:
 *   - the thread profiler (SIGUSR2 sampling, his D45) and the per-thread core logging
 *     (D12): ours has no frame loop to profile yet, and both are large;
 *   - recomp_regfile_stack(), which belongs to his engine's register-file layout;
 *   - the diagnostics for pipes and sockets: our runtime opens neither (0 call sites in
 *     xboxrecomp), so wrapping them would only add failure modes;
 *   - the printf/puts/putchar filter: it existed because his OpenGL SDK printed a
 *     profiling report every 10,000 draws. Our diagnostics are the boot log, and
 *     ps5-support.c already points fd 1 at the log. Wrap printf as he does if the
 *     console ever shows that report in the frame time.
 * Added:
 *   - memfd_create: the toolkit's guest-memory mapping is a file mapping (see there);
 *   - a null check on every __real_* the RADV link recipe may bind elsewhere. JSRF's
 *     own comment records the case: under that recipe the recipe's --wrap names left
 *     __real_opendir at address 0, and the first call jumped there. Guarding costs one
 *     branch and turns that crash into the fallback below;
 *   - ps5_fault() is not static, so the fault reporter src/game/main.c installs can
 *     hand a report here (README, "follow-ups": it currently installs its own handler
 *     over these two and a SIGSEGV on the console then reports without this file).
 *
 * UNVERIFIED: never compiled, never run.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <signal.h>
#include <time.h>
#include <pthread.h>
#include <stdio.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* The console's signal context and its x86 TSC have no host equivalent, so a host
   syntax check (`clang -fsyntax-only`, no PS5 SDK) is given a stand-in for the two
   spots that read them. PS5_HOST_SYNTAX_CHECK is never defined by the console build
   (ps5/ps5-vk.cmake); include/host-only/ps5-host-stubs.h is not part of it. */
#if defined(PS5_HOST_SYNTAX_CHECK)
#  include "include/host-only/ps5-host-stubs.h"
#  define ps5_rdtsc() ps5_host_rdtsc()
#else
#  include <ucontext.h>
#  define ps5_rdtsc() __builtin_ia32_rdtsc()
#endif

/* This is the Vulkan build: the platform layer of the SDK fork already wraps
   pthread_create (thread stacks out of direct memory) and fflush, and a name is
   wrapped once. Ours run first under their own names, which the rest of the build
   calls (ps5-vk.cmake renames the two for every source it compiles), and hand on to
   the platform's: pthread_create here is the platform's wrap, __real_fflush still
   libc's (the linker's --wrap). */
#undef pthread_create
#undef fflush
int fflush(FILE* stream); /* stdio.h declared it under the other name */
#define __wrap_pthread_create ps5_pthread_create
#define __real_pthread_create pthread_create
#define __wrap_fflush ps5_fflush

/* The title folder. It is writable when the title runs from ShadowMountPlus, which is
   where the log and the saves fall back to, and it is the only folder a title can count
   on being able to reach. */
static const char kAppRoot[] = "/app0";

/* --- The environment ------------------------------------------------------
 *
 * A title has no environment of its own (the C library's ends with nothing in it), but
 * this build is configured through one: src/game/main.c reads CRIMSONSKIES_DIR,
 * CRIMSONSKIES_SAVE and RECOMP_*, and several toolkit switches are environment
 * variables. So the environment is kept here, in the process: setenv and putenv store,
 * getenv finds, unsetenv removes. A value handed out by getenv is never freed, so a
 * pointer a thread holds stays valid. HOME is the title folder unless set.
 */
#define ENV_MAX 128
static struct { char* name; char* value; } g_env[ENV_MAX];
static int g_env_count = 0;
static pthread_mutex_t g_env_lock = PTHREAD_MUTEX_INITIALIZER;

static int env_find(const char* name, size_t n)
{
	for (int i = 0; i < g_env_count; i++)
		if (strlen(g_env[i].name) == n && strncmp(g_env[i].name, name, n) == 0) return i;
	return -1;
}

static int env_set(const char* name, size_t n, const char* value, int overwrite)
{
	if (name == NULL || n == 0 || memchr(name, '=', n) != NULL || value == NULL) {
		errno = EINVAL;
		return -1;
	}
	pthread_mutex_lock(&g_env_lock);
	int i = env_find(name, n);
	if (i >= 0 && !overwrite) {
		pthread_mutex_unlock(&g_env_lock);
		return 0;
	}
	char* copy = strdup(value);
	if (copy == NULL) {
		pthread_mutex_unlock(&g_env_lock);
		errno = ENOMEM;
		return -1;
	}
	if (i < 0) {
		/* The name is allocated before the slot is claimed: an entry with a NULL
		   name would make every later env_find() call strlen(NULL). */
		char* name_copy;
		if (g_env_count == ENV_MAX ||
		    (name_copy = strndup(name, n)) == NULL) {
			pthread_mutex_unlock(&g_env_lock);
			free(copy);
			errno = ENOMEM;
			return -1;
		}
		i = g_env_count++;
		g_env[i].name = name_copy;
	}
	g_env[i].value = copy;   /* the old value is left: a reader may hold it */
	pthread_mutex_unlock(&g_env_lock);
	return 0;
}

char* __wrap_getenv(const char* name)
{
	if (name == NULL) return NULL;
	pthread_mutex_lock(&g_env_lock);
	int i = env_find(name, strlen(name));
	char* value = i >= 0 ? g_env[i].value : NULL;
	pthread_mutex_unlock(&g_env_lock);
	if (value == NULL && strcmp(name, "HOME") == 0) return (char*)kAppRoot;
	return value;
}

int __wrap_setenv(const char* name, const char* value, int overwrite)
{
	return env_set(name, name ? strlen(name) : 0, value, overwrite);
}

int __wrap_putenv(char* string)
{
	const char* eq = string ? strchr(string, '=') : NULL;
	if (eq == NULL) {
		errno = EINVAL;
		return -1;
	}
	return env_set(string, (size_t)(eq - string), eq + 1, 1);
}

int __wrap_unsetenv(const char* name)
{
	if (name == NULL) {
		errno = EINVAL;
		return -1;
	}
	pthread_mutex_lock(&g_env_lock);
	int i = env_find(name, strlen(name));
	if (i >= 0) g_env[i] = g_env[--g_env_count];   /* name and value left for readers */
	pthread_mutex_unlock(&g_env_lock);
	return 0;
}

/* --- The working directory ------------------------------------------------
 *
 * A title has no working directory of its own, and the C library's getcwd ends the
 * process. The toolkit needs one: kernel_path.c asks getcwd, and resolve_case() lists
 * the folder it gets back to find a file the title named in another case. So the
 * working directory is kept here, starting at the title folder; chdir moves it when the
 * folder exists, and relative paths in this file resolve against it.
 */
static char g_cwd[PATH_MAX] = "/app0";

static int normalise_path(const char* path, char* out, size_t size);

char* __wrap_getcwd(char* buf, size_t size)
{
	size_t len = strlen(g_cwd) + 1;
	if (buf == NULL) {
		buf = malloc(size > len ? size : len);
		if (buf == NULL) {
			errno = ENOMEM;
			return NULL;
		}
	} else if (size < len) {
		errno = ERANGE;
		return NULL;
	}
	memcpy(buf, g_cwd, len);
	return buf;
}

int __wrap_chdir(const char* path)
{
	if (path == NULL || path[0] == '\0') {
		errno = ENOENT;
		return -1;
	}
	char target[PATH_MAX];
	if (normalise_path(path, target, sizeof(target)) != 0) return -1;
	struct stat info;
	if (stat(target, &info) != 0) return -1;
	if (!S_ISDIR(info.st_mode)) {
		errno = ENOTDIR;
		return -1;
	}
	strcpy(g_cwd, target);
	return 0;
}

/* access() is where JSRF's engine stopped: it is the first thing its file system asks,
   and the title process ended inside it. stat() is known to work in a title (the log
   above relies on it), so existence is answered with that. The permission bits are not
   checked: the sandbox, not the mode, decides what a title may do, and an open or a
   write reports that itself. */
int __wrap_access(const char* path, int mode)
{
	(void)mode;
	struct stat info;
	if (path == NULL || path[0] == '\0') {
		errno = ENOENT;
		return -1;
	}
	return stat(path, &info) == 0 ? 0 : -1;
}

/* Copies path into out, resolving "." and ".." by text alone. A relative path is taken
   against the working directory kept above. */
static int normalise_path(const char* path, char* out, size_t size)
{
	size_t len = 0;
	if (path[0] != '/') {
		len = strlen(g_cwd);
		if (len + 1 > size) {
			errno = ENAMETOOLONG;
			return -1;
		}
		memcpy(out, g_cwd, len);
		if (len == 1) len = 0;   /* "/" itself: the parts add their own slash */
	}
	out[len] = '\0';

	const char* p = path;
	while (*p) {
		while (*p == '/') p++;
		const char* end = p;
		while (*end && *end != '/') end++;
		size_t part = (size_t)(end - p);

		if (part == 0 || (part == 1 && p[0] == '.')) {
			/* nothing to add */
		} else if (part == 2 && p[0] == '.' && p[1] == '.') {
			while (len > 0 && out[len - 1] != '/') len--;
			if (len > 0) len--;      /* the slash before it */
			out[len] = '\0';
		} else {
			if (len + 1 + part + 1 > size) {
				errno = ENAMETOOLONG;
				return -1;
			}
			out[len++] = '/';
			memcpy(out + len, p, part);
			len += part;
			out[len] = '\0';
		}
		p = end;
	}
	if (len == 0) {
		out[0] = '/';
		out[1] = '\0';
	}
	return 0;
}

/* realpath() needs the working directory for a relative path and readlink for every
   component, and a title has neither. Paths on the console have no symbolic links a
   game needs to follow, so the path is normalised as text and checked for existence,
   which is what callers rely on it for. */
char* __wrap_realpath(const char* path, char* resolved)
{
	if (path == NULL) {
		errno = EINVAL;
		return NULL;
	}
	if (path[0] == '\0') {
		errno = ENOENT;
		return NULL;
	}

	char buf[PATH_MAX];
	if (normalise_path(path, buf, sizeof(buf)) != 0) return NULL;

	struct stat info;
	if (stat(buf, &info) != 0) return NULL;

	if (resolved == NULL) {
		resolved = malloc(strlen(buf) + 1);
		if (resolved == NULL) {
			errno = ENOMEM;
			return NULL;
		}
	}
	strcpy(resolved, buf);
	return resolved;
}

/* The C library's readlink goes straight to the kernel, the way its mmap did, and a
   title is not allowed that: the console ends the process with an illegal function call.
   Answering "not a link" is what these files are anyway. */
ssize_t __wrap_readlink(const char* path, char* buf, size_t size)
{
	(void)path; (void)buf; (void)size;
	errno = EINVAL;
	return -1;
}

/* Same story: a direct kernel call in the C library. libc++ asks it for the longest
   path before reading the working directory. */
long __wrap_pathconf(const char* path, int name)
{
	(void)path;
	switch (name) {
	case _PC_PATH_MAX: return PATH_MAX;
	case _PC_NAME_MAX: return NAME_MAX;
	default:
		errno = EINVAL;
		return -1;
	}
}

/* There is no shell to run a command in. */
int __wrap_system(const char* command)
{
	if (command == NULL) return 0;   /* "is there a shell": no */
	errno = ENOSYS;
	return -1;
}

/* --- Directory listings ---------------------------------------------------
 *
 * A title may open and stat a file but may not be able to read a directory: opendir is
 * refused with EPERM. The toolkit finds files two ways and both need a listing:
 * kernel_path.c's resolve_case() lists a folder to find a file the title named in
 * another case than the disc has it, and NtQueryDirectoryFile is a folder listing by
 * definition. So build-ps5.sh writes dirs.txt into the title folder, one line per
 * entry: the folder relative to the title root, the name, and d or f. When the real
 * opendir is refused, the listing comes from there instead.
 *
 * The platform layer of the SDK fork is believed to list folders itself (JSRF's source
 * says so for this recipe), and the real call is tried first: this file is the fallback,
 * not the mechanism. Folders created while running are not in the manifest; they try
 * the real opendir first and otherwise list as empty.
 *
 * The real functions are declared weak and null-checked: under RADV's recipe the
 * recipe's own --wrap names are recorded (by JSRF) to leave __real_opendir at address 0,
 * and a call there was a jump to 0.
 */
extern DIR* __real_opendir(const char* path) __attribute__((weak));
extern struct dirent* __real_readdir(DIR* dir) __attribute__((weak));
extern int __real_closedir(DIR* dir) __attribute__((weak));

/* The places the title folder shows up under, longest first so a prefix of another
   does not match early. */
static const char* const kTitleRoots[] = {
	"/mnt/sandbox/PPSA53021_000/app0",
	"/system_ex/app/PPSA53021",
	"/app0",
};

static char* g_manifest = NULL;      /* the whole file, lines split in place */
static size_t g_manifest_size = 0;
static int g_manifest_tried = 0;

static void load_manifest(void)
{
	if (g_manifest_tried) return;
	g_manifest_tried = 1;
	for (size_t i = 0; i < sizeof(kTitleRoots) / sizeof(kTitleRoots[0]); i++) {
		char path[PATH_MAX];
		snprintf(path, sizeof(path), "%s/dirs.txt", kTitleRoots[i]);
		FILE* f = fopen(path, "rb");
		if (f == NULL) continue;
		fseek(f, 0, SEEK_END);
		long size = ftell(f);
		fseek(f, 0, SEEK_SET);
		if (size > 0) {
			g_manifest = malloc((size_t)size + 1);
			if (g_manifest != NULL &&
			    fread(g_manifest, 1, (size_t)size, f) == (size_t)size) {
				g_manifest[size] = '\0';
				g_manifest_size = (size_t)size;
			} else {
				free(g_manifest);
				g_manifest = NULL;
			}
		}
		fclose(f);
		fprintf(stderr, "crimsonskies: directory manifest %s: %ld bytes\n", path, size);
		return;
	}
	fprintf(stderr, "crimsonskies: no dirs.txt, a refused folder listing answers empty\n");
}

/* The folder relative to the title root ("" for the root itself), or NULL when the path
   lies outside the title folder. */
static const char* relative_to_title(const char* normalised)
{
	for (size_t i = 0; i < sizeof(kTitleRoots) / sizeof(kTitleRoots[0]); i++) {
		size_t n = strlen(kTitleRoots[i]);
		if (strncmp(normalised, kTitleRoots[i], n) != 0) continue;
		if (normalised[n] == '\0') return normalised + n;
		if (normalised[n] == '/') return normalised + n + 1;
	}
	return NULL;
}

/* A listing built from the manifest. Cast to DIR* and recognised again by address: the
   console's DIR is opaque to us, and every one of these is in g_open_dirs. */
struct ps5_dir {
	struct ps5_dir* next;      /* every open listing, to tell them from real ones */
	struct dirent entry;
	char* entries;             /* "name\0type" pairs, type 'd' or 'f' */
	size_t length;
	size_t pos;
};

static struct ps5_dir* g_open_dirs = NULL;

static struct ps5_dir* find_listing(DIR* dir)
{
	for (struct ps5_dir* d = g_open_dirs; d != NULL; d = d->next)
		if ((DIR*)d == dir) return d;
	return NULL;
}

/* Collects the manifest lines for one folder. NULL when the folder is not in the
   manifest, so the caller can report that it does not exist. */
static struct ps5_dir* listing_from_manifest(const char* folder)
{
	load_manifest();
	if (g_manifest == NULL) return NULL;

	size_t folder_len = strlen(folder);
	struct ps5_dir* d = calloc(1, sizeof(*d));
	if (d == NULL) return NULL;
	size_t capacity = 0;
	int found = 0;

	const char* line = g_manifest;
	const char* end = g_manifest + g_manifest_size;
	while (line < end) {
		const char* eol = memchr(line, '\n', (size_t)(end - line));
		if (eol == NULL) eol = end;
		const char* tab1 = memchr(line, '\t', (size_t)(eol - line));
		const char* tab2 = tab1 ? memchr(tab1 + 1, '\t', (size_t)(eol - tab1 - 1)) : NULL;
		if (tab2 != NULL && (size_t)(tab1 - line) == folder_len &&
		    strncmp(line, folder, folder_len) == 0) {
			size_t name_len = (size_t)(tab2 - tab1 - 1);
			size_t need = d->length + name_len + 2;
			if (need > capacity) {
				size_t grown = capacity ? capacity * 2 : 1024;
				while (grown < need) grown *= 2;
				char* bigger = realloc(d->entries, grown);
				if (bigger == NULL) break;
				d->entries = bigger;
				capacity = grown;
			}
			memcpy(d->entries + d->length, tab1 + 1, name_len);
			d->entries[d->length + name_len] = '\0';
			d->entries[d->length + name_len + 1] = tab2[1];
			d->length += name_len + 2;
			found = 1;
		}
		/* A folder with no entries still has a line naming it as a child of its
		   parent; an empty listing is right for it. */
		line = eol + 1;
	}
	if (!found) {
		/* Not listed as anyone's folder either: it is not there. */
		const char* slash = strrchr(folder, '/');
		char parent[PATH_MAX];
		const char* name = folder;
		parent[0] = '\0';
		if (slash != NULL) {
			size_t n = (size_t)(slash - folder);
			memcpy(parent, folder, n);
			parent[n] = '\0';
			name = slash + 1;
		}
		char needle[PATH_MAX + 8];
		int len = snprintf(needle, sizeof(needle), "%s\t%s\td", parent, name);
		int exists = folder[0] == '\0';
		for (const char* p = g_manifest; !exists && p < end; ) {
			const char* e = memchr(p, '\n', (size_t)(end - p));
			if (e == NULL) e = end;
			if (e - p == len && strncmp(p, needle, (size_t)len) == 0) exists = 1;
			p = e + 1;
		}
		if (!exists) {
			free(d->entries);
			free(d);
			return NULL;
		}
	}
	return d;
}

DIR* __wrap_opendir(const char* path)
{
	/* Before the real call: a NULL path is not something to hand the C library's
	   opendir, which would be asked to walk it. An empty path is not a folder either;
	   "." is, and normalises to the title root. */
	if (path == NULL || path[0] == '\0') {
		errno = path == NULL ? EINVAL : ENOENT;
		return NULL;
	}
	DIR* real = __real_opendir ? __real_opendir(path) : NULL;
	if (real != NULL) return real;
	int refused = errno;

	char normalised[PATH_MAX];
	if (normalise_path(path, normalised, sizeof(normalised)) != 0) {
		errno = refused;
		return NULL;
	}
	const char* folder = relative_to_title(normalised);
	if (folder == NULL) {
		errno = refused;
		return NULL;
	}
	struct ps5_dir* d = listing_from_manifest(folder);
	if (d == NULL) {
		errno = ENOENT;
		return NULL;
	}
	d->next = g_open_dirs;
	g_open_dirs = d;
	return (DIR*)d;
}

struct dirent* __wrap_readdir(DIR* dir)
{
	struct ps5_dir* d = find_listing(dir);
	if (d == NULL) return __real_readdir ? __real_readdir(dir) : NULL;
	if (d->pos >= d->length) return NULL;

	const char* name = d->entries + d->pos;
	size_t name_len = strlen(name);
	char type = name[name_len + 1];
	d->pos += name_len + 2;

	memset(&d->entry, 0, sizeof(d->entry));
	if (name_len > MAXNAMLEN) name_len = MAXNAMLEN;
	memcpy(d->entry.d_name, name, name_len);
	d->entry.d_name[name_len] = '\0';
	d->entry.d_namlen = (__uint8_t)name_len;
	d->entry.d_reclen = (__uint16_t)sizeof(d->entry);
	d->entry.d_type = type == 'd' ? DT_DIR : DT_REG;
	d->entry.d_fileno = 1;   /* zero would mean a deleted entry */
	return &d->entry;
}

int __wrap_closedir(DIR* dir)
{
	struct ps5_dir** link = &g_open_dirs;
	while (*link != NULL && (DIR*)*link != dir) link = &(*link)->next;
	if (*link == NULL) return __real_closedir ? __real_closedir(dir) : 0;

	struct ps5_dir* d = *link;
	*link = d->next;
	free(d->entries);
	free(d);
	return 0;
}

/* --- Seeing why the process ended -------------------------------------------
 *
 * A GPU error ends the process with _Exit and writes the reason to the kernel log,
 * which nothing here can read; Mesa's shader compiler uses abort and assert. None of
 * these run exit handlers after the point of failure, so the log just stops. These copy
 * the message into the log and add the return addresses found on the stack.
 *
 * The signal context is read the BSD way (uc_mcontext.mc_rip / mc_rsp), which is how
 * the console passes it -- a console port that reads the glibc layout gets garbage and
 * reports a fault that never happened.
 *
 * NOTE for whoever wires this up: src/game/main.c installs its own SIGSEGV/SIGBUS
 * handler at the start of run(), and that replaces these two. It has to, because it
 * decodes the toolkit's trapped MMIO. Until it calls ps5_fault() from there, a SIGSEGV
 * on the console is reported by the toolkit's reporter alone (README, "follow-ups").
 */

int __real_sceKernelDebugOutText(int channel, const char* text);
void __real__Exit(int status) __attribute__((noreturn));
void __real_abort(void) __attribute__((noreturn));
void __real___assert(const char* func, const char* file, int line,
                     const char* expression) __attribute__((noreturn));

int __wrap_sceKernelDebugOutText(int channel, const char* text)
{
	if (text != NULL) fprintf(stderr, "klog: %s", text);
	return __real_sceKernelDebugOutText(channel, text);
}

/* True when an address lies in the title's own code. The bounds come from the linker
   (ps5-vk-extra.ld provides etext); the fallback is wide on purpose. */
extern const char __executable_start[] __attribute__((weak));
extern const char etext[] __attribute__((weak));
static int is_game_code(const char* value)
{
	const char* low = __executable_start ? __executable_start : (const char*)0x400000;
	const char* high = etext ? etext : low + 0x8000000;
	return value >= low && value < high;
}

/* Prints the code addresses found in the caller's stack. Without frame pointers a real
   backtrace is not available (the build keeps them, but the runtime's libraries are not
   built with them); a word that points into the executable is very likely a return
   address, and the first few are the chain of callers. */
static void log_stack(const char* why) __attribute__((noinline));
static void log_stack(const char* why)
{
	const char* reference = (const char*)(void*)&log_stack;
	fprintf(stderr, "crimsonskies: %s; reference log_stack=%p\n", why, (void*)reference);
	void** sp = (void**)__builtin_frame_address(0);
	int printed = 0;
	for (int i = 0; i < 2048 && printed < 24; i++) {
		const char* value = (const char*)sp[i];
		if (is_game_code(value)) {
			fprintf(stderr, "crimsonskies:   stack[%d] %p\n", i, (void*)value);
			printed++;
		}
	}
}

int __real_fflush(FILE* stream);

void __wrap__Exit(int status)
{
	char why[64];
	snprintf(why, sizeof(why), "_Exit(%d)", status);
	log_stack(why);
	__real_fflush(stderr); /* a crash or an exit: the log out now */
	__real__Exit(status);
}

void __wrap_abort(void)
{
	log_stack("abort()");
	__real_fflush(stderr); /* a crash or an exit: the log out now */
	__real_abort();
}

void __wrap___assert(const char* func, const char* file, int line,
                     const char* expression)
{
	fprintf(stderr, "crimsonskies: assertion %s failed in %s (%s:%d)\n",
	        expression ? expression : "?", func ? func : "?",
	        file ? file : "?", line);
	log_stack("assert");
	__real_fflush(stderr); /* a crash or an exit: the log out now */
	__real___assert(func, file, line, expression);
}

/* The highest stack address a thread's fault report may read: a little above the first
   frame we own on that thread (the trampoline below, or the constructor that installs
   the handlers on the main thread). Reading on past the top of a stack faulted inside
   the handler, before the report was written. */
static __thread uintptr_t t_stack_top;

/* Not static: src/game/main.c's fault reporter can hand its context here (see above). */
void ps5_fault(int signal_number, siginfo_t* info, void* context)
{
	const char* rip;
	void** rsp;
#if defined(PS5_HOST_SYNTAX_CHECK)
	/* Host-only scaffolding; the console reads its BSD context instead. */
	rip = ps5_host_context_rip(context);
	rsp = ps5_host_context_rsp(context);
#else
	{
		const ucontext_t* uc = (const ucontext_t*)context;
		rip = (const char*)uc->uc_mcontext.mc_rip;
		rsp = (void**)uc->uc_mcontext.mc_rsp;
	}
#endif
	const char* reference = (const char*)(void*)&log_stack;

	fprintf(stderr, "crimsonskies: signal %d at rip %p, address %p, rsp %p\n",
	        signal_number, (void*)rip, info ? info->si_addr : NULL, (void*)rsp);
	fprintf(stderr, "crimsonskies: fault; reference log_stack=%p\n", (void*)reference);
	fprintf(stderr, "crimsonskies:   stack[-1] %p\n", (void*)rip);
	__real_fflush(stderr); /* the lines above reach the file even if the scan below faults */
	/* The context layout is not proven (JSRF saw a stall sample report rsp 0, and
	   reading from there faulted inside its handler). The stack is only read when the
	   pointer is plausible. */
	if ((uintptr_t)rsp < 0x10000 || ((uintptr_t)rsp & 7) != 0) {
		fprintf(stderr, "crimsonskies:   no usable stack pointer\n");
		__real_fflush(stderr); /* a crash or an exit: the log out now */
		signal(signal_number, SIG_DFL);
		raise(signal_number);
		return;
	}
	/* Up to the stack's top when it is known, else only to the end of the page rsp is
	   on. */
	const uintptr_t limit = t_stack_top > (uintptr_t)rsp
		? t_stack_top : ((uintptr_t)rsp | 0x3fff) + 1;
	int printed = 0;
	for (int i = 0; i < 4096 && printed < 32 && (uintptr_t)&rsp[i + 1] <= limit; i++) {
		const char* value = (const char*)rsp[i];
		if (is_game_code(value)) {
			fprintf(stderr, "crimsonskies:   stack[%d] %p\n", i, (void*)value);
			printed++;
		}
	}
	__real_fflush(stderr); /* a crash or an exit: the log out now */
	signal(signal_number, SIG_DFL);
	raise(signal_number);
}

__attribute__((constructor(102)))
static void install_fault_handlers(void)
{
	static char alternate_stack[256 * 1024];
	stack_t ss;
	memset(&ss, 0, sizeof(ss));
	ss.ss_sp = alternate_stack;
	ss.ss_size = sizeof(alternate_stack);
	if (sigaltstack(&ss, NULL) != 0)
		fprintf(stderr, "crimsonskies: sigaltstack failed (errno %d)\n", errno);

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = ps5_fault;
	action.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&action.sa_mask);
	const int signals[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
	for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); i++)
		if (sigaction(signals[i], &action, NULL) != 0)
			fprintf(stderr, "crimsonskies: sigaction %d failed (errno %d)\n", signals[i], errno);
	char here;
	t_stack_top = (uintptr_t)&here + 64;
	fprintf(stderr, "crimsonskies: fault handlers installed, main stack near %p\n", (void*)&here);
	/* The console maps the eboot's text execute-only, and the toolkit's trapped-MMIO
	   decoder (mmio_decode_x86_64.h) reads the faulting instruction's bytes: without
	   read access that read is a SYSTEM_XO_VIOLATION kill (klog, 2026-12-03). */
	{
		uintptr_t lo = (uintptr_t)(__executable_start ? __executable_start : (const char*)0x400000);
		uintptr_t hi = (uintptr_t)(etext ? etext : (const char*)0x2400000);
		lo &= ~(uintptr_t)0x3fff;
		hi = (hi + 0x3fff) & ~(uintptr_t)0x3fff;
		if (mprotect((void*)lo, hi - lo, PROT_READ | PROT_EXEC) != 0)
			fprintf(stderr, "crimsonskies: text %p..%p not made readable (errno %d); trapped MMIO "
			        "cannot be decoded\n", (void*)lo, (void*)hi, errno);
	}
}

/* --- Thread stacks --------------------------------------------------------
 *
 * Threads created without a stack size get the console's default, which is small. The
 * toolkit asks for 64 KiB when it asks at all (win32_compat.c, CreateThread), and a
 * lifted guest routine on 64 KiB is a stack overflow waiting for its first deep call.
 * Mesa compiles shaders on threads like that, and its compiler recurses deeply on a
 * large shader. Every thread gets at least kMinThreadStack here, plus a signal stack of
 * its own: an alternate stack is per thread, and without one a stack overflow cannot be
 * reported at all.
 */

int __real_pthread_create(pthread_t* thread, const pthread_attr_t* attr,
                          void* (*start)(void*), void* arg);

static const size_t kMinThreadStack = 2u * 1024u * 1024u;
static const size_t kSignalStack = 64u * 1024u;

struct thread_start {
	void* (*start)(void*);
	void* arg;
	size_t stack;
	int number;
};

int32_t sceKernelAvailableFlexibleMemorySize(size_t* size);
int32_t sceKernelConfiguredFlexibleMemorySize(size_t* size);

static void* thread_trampoline(void* opaque)
{
	struct thread_start launch = *(struct thread_start*)opaque;
	free(opaque);

	stack_t ss;
	memset(&ss, 0, sizeof(ss));
	ss.ss_sp = malloc(kSignalStack);
	ss.ss_size = kSignalStack;
	if (ss.ss_sp != NULL) sigaltstack(&ss, NULL);

	char here;
	t_stack_top = (uintptr_t)&here + 64;
	if (getenv("CRIMSONSKIES_THREAD_LOG") != NULL)
		fprintf(stderr, "crimsonskies: thread %d started, stack %zu KiB near %p\n",
		        launch.number, launch.stack / 1024, (void*)&here);
	return launch.start(launch.arg);
}

int __wrap_pthread_create(pthread_t* thread, const pthread_attr_t* attr,
                          void* (*start)(void*), void* arg)
{
	static int threads_created = 0;
	struct thread_start* launch = malloc(sizeof(*launch));
	if (launch == NULL) return __real_pthread_create(thread, attr, start, arg);
	launch->start = start;
	launch->arg = arg;
	launch->number = __atomic_add_fetch(&threads_created, 1, __ATOMIC_RELAXED);

	pthread_attr_t own;
	pthread_attr_t* use = &own;
	size_t size = 0;
	/* A copy, always: the caller's pthread_attr_t is const here, and the stack size is
	   about to be changed. Writing through the cast-away const would modify an object
	   whose owner was told not to expect it (and is undefined behaviour if it is
	   readonly). */
	if (attr != NULL)
		own = *attr;
	else if (pthread_attr_init(&own) != 0) {
		/* No attribute object to raise the stack with: create the thread as asked
		   rather than hand pthread_create an uninitialised one. */
		free(launch);
		return __real_pthread_create(thread, attr, start, arg);
	}
	pthread_attr_getstacksize(use, &size);
	if (size < kMinThreadStack) {
		pthread_attr_setstacksize(use, kMinThreadStack);
		size = kMinThreadStack;
	}
	launch->stack = size;

	int result = __real_pthread_create(thread, use, thread_trampoline, launch);
	/* Only the one made here. pthread_attr_t is a pointer on this libc, so `own = *attr`
	   shares the caller's object: destroying it freed the caller's, which the caller then
	   destroyed again (win32_compat CreateThread): a double free, SIGABRT in libc on the
	   first CreateThread (crimsonskies.log 2026-12-03). */
	if (attr == NULL)
		pthread_attr_destroy(&own);
	if (result != 0) {
		free(launch);
		/* Where the stack would have come from: the title's flexible memory. */
		size_t flexible = 0, configured = 0;
		sceKernelAvailableFlexibleMemorySize(&flexible);
		sceKernelConfiguredFlexibleMemorySize(&configured);
		fprintf(stderr, "crimsonskies: pthread_create failed (%d): stack %zu KiB, called from %p "
		        "(this function at %p); flexible memory %zu of %zu MiB free\n",
		        result, size / 1024, __builtin_return_address(0),
		        (void*)&__wrap_pthread_create, flexible >> 20, configured >> 20);
		__real_fflush(stderr);
	}
	return result;
}

/* --- The log: written in blocks ------------------------------------------
 *
 * stderr is the log in the title folder, fully buffered (ps5-support.c): each write to
 * the title folder is slow, and on this console a stream of them holds the GPU submit
 * lock long enough to show as a stall. The toolkit flushes stderr after many of its 643
 * diagnostics, which would turn every line into a write. A flush of stderr or stdout
 * here writes the buffer out at most five times a second; any other stream is flushed
 * as asked. A crash, abort or exit flushes for real (__real_fflush, above): at most
 * 0.2 s of log is lost to a kill.
 */
int __wrap_fflush(FILE* stream)
{
	if (stream != NULL && stream != stderr && stream != stdout) return __real_fflush(stream);
	static long long last_ms;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	long long ms = (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
	long long before = __atomic_load_n(&last_ms, __ATOMIC_RELAXED);
	if (ms - before < 200) return 0;
	if (!__atomic_compare_exchange_n(&last_ms, &before, ms, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return 0;
	return __real_fflush(stream);
}

/* --- Devices ------------------------------------------------------------
 *
 * OpenSSL, started by the toolkit's crypto code, opens /dev/crypto on a BSD kernel and
 * probes it with ioctl calls. A title is not meant to talk to kernel devices, and a
 * failed probe is where a port disappears without a signal. /dev/crypto is reported
 * missing, so OpenSSL keeps to its own software ciphers, as it does on any machine
 * without the device. Other device opens and every ioctl are logged, so the next
 * refusal has a name.
 */

int __real_open(const char* path, int flags, ...);
int __real__open(const char* path, int flags, ...);
int __real_ioctl(int fd, unsigned long request, ...);

static int refuse_device(const char* path)
{
	if (path == NULL || strncmp(path, "/dev/", 5) != 0) return 0;
	fprintf(stderr, "crimsonskies: open %s\n", path);
	if (strcmp(path, "/dev/crypto") == 0) {
		errno = ENOENT;
		return 1;
	}
	return 0;
}

int __wrap_open(const char* path, int flags, ...)
{
	int mode = 0;
	if (flags & O_CREAT) {
		va_list args;
		va_start(args, flags);
		mode = va_arg(args, int);
		va_end(args);
	}
	if (refuse_device(path)) return -1;
	return __real_open(path, flags, mode);
}

int __wrap__open(const char* path, int flags, ...)
{
	int mode = 0;
	if (flags & O_CREAT) {
		va_list args;
		va_start(args, flags);
		mode = va_arg(args, int);
		va_end(args);
	}
	if (refuse_device(path)) return -1;
	return __real__open(path, flags, mode);
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
	va_list args;
	va_start(args, request);
	void* argument = va_arg(args, void*);
	va_end(args);
	fprintf(stderr, "crimsonskies: ioctl(%d, 0x%lx)\n", fd, request);
	return __real_ioctl(fd, request, argument);
}

/* --- lstat ----------------------------------------------------------------
 *
 * A title's lstat answers EPERM for every path, even /app0/dump, where stat works.
 * The toolkit's case-insensitive file lookup (kernel_path.c resolve_case) starts with
 * lstat and gives up on any error but ENOENT, so a file the title asks for in another
 * case than the disc has it would never be found. A title folder has no symbolic links,
 * so lstat is stat here.
 */
int __wrap_lstat(const char* path, struct stat* info)
{
	return stat(path, info);
}

/* --- memfd_create --------------------------------------------------------
 *
 * The toolkit's Xbox memory mapping is a file mapping: CreateFileMappingA() makes an
 * unnamed file, ftruncate()s it to the guest's RAM size and maps views of it
 * (src/platform/win32_compat.c anon_map_fd -> memfd_create on every non-Apple host).
 * Everything in guest memory goes through those views, so this one call decides whether
 * the title can map its Xbox at all.
 *
 * The console's memfd is documented (by the titles that hit it) to be shared memory: it
 * can be mapped, but read() and pwrite() do not reach it. That is exactly the use here
 * (ftruncate then mmap), so the real call is tried first and this wrapper is only the
 * fallback: a POSIX shared-memory object, unlinked at once, and when that cannot be
 * made, an unlinked file in the title folder. Each failure is logged with its errno;
 * which one was used is logged once.
 */
int __real_memfd_create(const char* name, unsigned int flags) __attribute__((weak));
/* Weak as well: a title's C library may not ship the POSIX shared-memory calls. A hard
   reference would fail the link, which is worse than the unlinked-file fallback below. */
int shm_open(const char* name, int flags, mode_t mode) __attribute__((weak));
int shm_unlink(const char* name) __attribute__((weak));

static int ps5_anon_fd(const char* name)
{
	static int reported = 0;
	static volatile unsigned counter = 0;
	unsigned n = __atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED);
	char path[PATH_MAX];

	if (__real_memfd_create != NULL) {
		int fd = __real_memfd_create(name, 0);
		if (fd >= 0) {
			if (!reported) fprintf(stderr, "crimsonskies: guest memory: the console's memfd\n");
			reported = 1;
			return fd;
		}
		if (!reported)
			fprintf(stderr, "crimsonskies: memfd_create failed (errno %d), trying POSIX shm\n", errno);
	}

	/* A POSIX shared-memory object is a real anonymous object: ftruncate and mmap both
	   work on it, and the name goes away with the unlink. */
	int fd = -1;
	int shm_errno = ENOSYS;
	if (shm_open != NULL) {
		snprintf(path, sizeof(path), "/ps5_xbox_%d_%u", (int)getpid(), n);
		fd = shm_open(path, O_CREAT | O_RDWR | O_EXCL, 0600);
		if (fd >= 0) {
			if (shm_unlink != NULL) shm_unlink(path);
			if (!reported) fprintf(stderr, "crimsonskies: guest memory: POSIX shm\n");
			reported = 1;
			return fd;
		}
		shm_errno = errno;
	}

	/* Last: a real file, unlinked at once, in the writable folder. Sparse, so only what
	   the guest writes costs space -- and it is a file on the console's own disk, which
	   is why it is last. mkstemp wants the six X's to end the template. */
	snprintf(path, sizeof(path), "/app0/.ps5_xbox_XXXXXX");
	fd = mkstemp(path);
	if (fd >= 0) {
		unlink(path);
		if (!reported) fprintf(stderr, "crimsonskies: guest memory: an unlinked file in /app0\n");
		reported = 1;
		return fd;
	}
	fprintf(stderr, "crimsonskies: no way to make the guest's memory file: shm errno %d, "
	        "file errno %d\n", shm_errno, errno);
	return -1;
}

int __wrap_memfd_create(const char* name, unsigned int flags)
{
	(void)flags;   /* MFD_CLOEXEC and MFD_ALLOW_SEALING mean nothing in a title */
	return ps5_anon_fd(name);
}

/* --- A cheap monotonic clock ---------------------------------------------
 *
 * clock_gettime is a system call here, and a costly one: the toolkit's timer thread,
 * its watchdog and the guest's own timing all lean on it. CLOCK_MONOTONIC is answered
 * from the processor's time stamp counter instead, at the rate the system gives for it,
 * from a base taken from the real clock at start-up: a few nanoseconds rather than a
 * call into the kernel. Every other clock goes to the system as before. JSRF measured
 * this as one of its two biggest single spots (its D49); it is here for the same reason.
 */
int __real_clock_gettime(clockid_t clock, struct timespec* ts);
uint64_t sceKernelGetTscFrequency(void);
void ps5_log_memory(void);   /* ps5-support.c */

extern int ps5_log_ready;    /* ps5-support.c */
static uint64_t s_tsc_hz, s_tsc_base;
static uint64_t s_ns_base;

__attribute__((constructor(103)))
static void tsc_clock_init(void)
{
	struct timespec now;
	const uint64_t hz = sceKernelGetTscFrequency();
	if (hz < 1000000u || __real_clock_gettime(CLOCK_MONOTONIC, &now) != 0) return;
	s_tsc_base = ps5_rdtsc();
	s_ns_base = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
	s_tsc_hz = hz;
	if (ps5_log_ready) {
		fprintf(stderr, "crimsonskies: CLOCK_MONOTONIC from the TSC at %llu Hz\n",
		        (unsigned long long)hz);
		ps5_log_memory();
	}
}

int __wrap_clock_gettime(clockid_t clock, struct timespec* ts)
{
	const uint64_t hz = s_tsc_hz;
	if (clock != CLOCK_MONOTONIC || ts == NULL || hz == 0)
		return __real_clock_gettime(clock, ts);
	const uint64_t d = ps5_rdtsc() - s_tsc_base;
	const uint64_t ns = s_ns_base + (d / hz) * 1000000000u + (d % hz) * 1000000000u / hz;
	ts->tv_sec = (time_t)(ns / 1000000000u);
	ts->tv_nsec = (long)(ns % 1000000000u);
	return 0;
}
