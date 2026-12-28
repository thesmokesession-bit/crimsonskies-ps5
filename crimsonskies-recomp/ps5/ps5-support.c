/* PS5 support for the Crimson Skies build: a log that can be read back off the
 * console, the environment a title does not have, a heap that fits a game, and an end
 * that does not take the process down on the way out.
 *
 * A native title has nowhere for stderr to go, so the first thing this does is point
 * stdout and stderr at a file in the title folder. Without that, a crash before the
 * first frame tells you nothing at all.
 *
 * Adapted from ref-jsrf-ps5/ps5/ps5-support.c (github.com/Marice/jsrf-ps5, MIT,
 * Copyright (c) 2026 Marice Lamain). His file, and therefore this one:
 *   - opens stderr on a log in the title folder, buffered, with descriptors 1 and 2
 *     pointed at the same file, because libc's printf writes to fd 1 and not to the
 *     stdout variable;
 *   - keeps the log's buffer to 64 KiB, because every unbuffered line became its own
 *     small write into the title folder, and a write there is slow;
 *   - declares ps5_opengl_heap_size / ps5_opengl_heap_zero_fill, which the PS5 OpenGL
 *     SDK's allocator reads at start-up;
 *   - reports direct memory, for tying a failure to a size.
 * Added here (and honest about it): the console's environment and where the game's
 * files and saves live (JSRF does that in its title main; our title main is
 * src/game/main.c, which this layer may not edit -- see README, "follow-ups"), and the
 * SIGKILL at the end of the process.
 *
 * UNVERIFIED: never compiled, never run.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <dirent.h>
#include <time.h>
#include <strings.h>
#include <stdint.h>

/* The SDK allocator reads this at startup. 1 GiB leaves room for the guest's 64 MiB of
   Xbox RAM, the runtime's own buffers and the title's assets, and stays well under what
   the console hands out; the allocator halves its request until a mapping succeeds, so
   asking high is safe. The RADV platform layer may take its own figure instead -- this
   is what the OpenGL SDK's app_heap.c reads, and it is harmless if nothing reads it. */
const size_t ps5_opengl_heap_size = 1024u * 1024u * 1024u;

/* Zero-filled allocations cost a memset on every one. Off: calloc still returns zeroes.
   Worth turning on for a first bring-up if memory nobody wrote behaves differently
   between runs. */
const int ps5_opengl_heap_zero_fill = 0;

/* Set once the log file is open, so the markers below know they will be seen. */
int ps5_log_ready = 0;

/* The folders a title can turn up in. /app0 first: it is the title folder, writable
   when the title runs from ShadowMountPlus, and the only folder a title can count on
   reaching. (ps5-posix.c keeps its own, longest-first copy of these for prefix
   matching; the order here is the order the log's home is tried in.) */
static const char* const LOG_DIRS[] = {
	"/app0",
	"/mnt/sandbox/PPSA53021_000/app0",
	"/system_ex/app/PPSA53021",
};

/* Where the game's files were found, for the log line the log itself cannot write
   before it exists. */
static const char* g_game_dir = "";
static const char* g_save_dir = "";

static void ps5_end_process(void);
/* The flush ps5-posix.c's rate limit stands in front of; the log out now. */
int __real_fflush(FILE* stream);

static int file_exists(const char* path)
{
	struct stat info;
	return stat(path, &info) == 0;
}

/* --- First boot: the game from the player's ROM folder -----------------------
 *
 * Nothing from the game ships with this title. The player puts their own disc in ROM/
 * (next to eboot.bin): an Xbox disc image (.iso / .xiso, redump or xiso layout) or the
 * extracted disc folder (default.xbe in ROM/ or in one folder inside it). The first boot
 * with no dump/default.xbe unpacks it into dump.part/, checks every file against
 * rom-manifest.h (names, sizes, default.xbe's hash), writes dirs.txt, then renames
 * dump.part to dump. Later boots find dump/default.xbe and skip all of this.
 * Progress and errors go to a console notification and to <title>/rom-import.log. */
#include "rom-manifest.h"

typedef struct {   /* the system notification request (the layout PS4/PS5 homebrew uses) */
	int type, req_id, priority, msg_id, target_id, user_id, unk1, unk2, app_id, error_num, unk3;
	unsigned char use_icon_uri;
	char message[1024], icon_uri[1024], unk[1024];
} ps5_notify_t;
extern int sceKernelSendNotificationRequest(int, ps5_notify_t*, size_t, int) __attribute__((weak));

static FILE* g_rom_log;
static char g_rom_note[300];   /* one line for crimsonskies.log, which opens later */

static void rom_say(const char* msg)
{
	if (g_rom_log) { fprintf(g_rom_log, "%s\n", msg); fflush(g_rom_log); }
	if (sceKernelSendNotificationRequest) {
		static ps5_notify_t n;
		memset(&n, 0, sizeof n);
		snprintf(n.message, sizeof n.message, "Crimson Skies\n%s", msg);
		sceKernelSendNotificationRequest(0, &n, sizeof n, 0);
	}
}

/* every path written under dump/, for dirs.txt */
static char** g_rom_paths;
static size_t g_rom_npaths, g_rom_cap;
static void rom_note_path(const char* rel, int dir)
{
	if (g_rom_npaths == g_rom_cap &&
	    !(g_rom_paths = realloc(g_rom_paths, (g_rom_cap = g_rom_cap ? 2 * g_rom_cap : 512) * sizeof *g_rom_paths)))
		{ g_rom_npaths = g_rom_cap = 0; return; }
	size_t n = strlen(rel);
	char* s = malloc(n + 3);
	if (!s) return;
	memcpy(s, rel, n + 1); s[n + 1] = dir ? 'd' : 'f'; s[n + 2] = 0;   /* kind after the NUL */
	g_rom_paths[g_rom_npaths++] = s;
}
static int rom_cmp(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }

static unsigned char g_rom_buf[1 << 20];
static double g_rom_rd_s, g_rom_wr_s, g_rom_mb;   /* time in read() and write(), for rom-import.log */
static double rom_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int rom_copy(const char* from, off_t at, unsigned long long size, const char* to)
{
	/* open()/pread()/write() in 1 MiB blocks: PS5 stdio to the title folder ran at
	   2.4 MB/s on the base console (cp: 16 MB/s) */
	/* open() both ends: fileno() of a PS5 stdio FILE is not a kernel fd (-32767) */
	int fd = open(from, O_RDONLY);
	int out = fd < 0 ? -1 : open(to, O_WRONLY | O_CREAT | O_TRUNC, 0777);
	const char* step = "open";
	if (out < 0) goto fail;
	while (size > 0) {
		size_t want = size > sizeof g_rom_buf ? sizeof g_rom_buf : (size_t)size;
		double t0 = rom_now();
		ssize_t n = pread(fd, g_rom_buf, want, at);
		g_rom_rd_s += rom_now() - t0;
		step = "read";
		if (n <= 0) goto fail;
		t0 = rom_now();
		for (ssize_t w = 0, k; w < n; w += k) {   /* write() may take less than asked */
			k = write(out, g_rom_buf + w, (size_t)(n - w));
			step = "write";
			if (k <= 0) goto fail;
		}
		g_rom_wr_s += rom_now() - t0;
		g_rom_mb += n / 1048576.0;
		at += n;
		size -= (unsigned long long)n;
	}
	close(fd);
	return close(out);
fail:
	if (g_rom_log) { fprintf(g_rom_log, "  %s failed for %s (fd %d): %s\n", step, to, fd, strerror(errno)); fflush(g_rom_log); }
	if (out >= 0) close(out);
	if (fd >= 0) close(fd);
	return -1;
}

/* --- XDVDFS: the Xbox disc file system ------------------------------------- */
static off_t g_xiso_base;
static const char* g_xiso_path;
static int g_rom_files;
/* One directory's entries. They form a binary tree but also lie packed in each 2048-byte
   sector, so a linear walk per sector reads all of them (as xboxrecomp tools/xiso does):
   a bad tree link cannot drop a subtree. */
static int xiso_dir(FILE* f, uint32_t sector, uint32_t size, const char* dst, const char* rel, int depth)
{
	unsigned char* d = depth < 32 ? malloc(size) : NULL;
	int r = -1;
	if (!d || fseeko(f, g_xiso_base + (off_t)sector * 2048, SEEK_SET) != 0 || fread(d, 1, size, f) != size) goto out;
	for (uint32_t base = 0; base < size; base += 2048) {
		uint32_t end = size - base < 2048 ? size - base : 2048, off = 0;
		while (off + 14 <= end) {
			const unsigned char* e = d + base + off;
			uint16_t left = e[0] | e[1] << 8, right = e[2] | e[3] << 8;
			uint32_t start = e[4] | e[5] << 8 | e[6] << 16 | (uint32_t)e[7] << 24;
			uint32_t len = e[8] | e[9] << 8 | e[10] << 16 | (uint32_t)e[11] << 24;
			unsigned attr = e[12], nlen = e[13];
			if ((left == 0xFFFF && right == 0xFFFF) || nlen == 0 || off + 14 + nlen > end) break;
			char name[256], to[PATH_MAX], r2[PATH_MAX];
			memcpy(name, e + 14, nlen); name[nlen] = 0;
			off += (14 + nlen + 3) & ~3u;
			if (strchr(name, '/') || strchr(name, '\\') || !strcmp(name, ".") || !strcmp(name, "..")) continue;   /* never write outside dump */
			snprintf(to, sizeof to, "%s/%s", dst, name);
			snprintf(r2, sizeof r2, "%s/%s", rel, name);
			if (attr & 0x10) {
				mkdir(to, 0777);
				rom_note_path(r2, 1);
				if (len && xiso_dir(f, start, len, to, r2, depth + 1)) goto out;
			} else {
				if (rom_copy(g_xiso_path, g_xiso_base + (off_t)start * 2048, len, to) != 0) {
					if (g_rom_log) fprintf(g_rom_log, "write failed: %s\n", to);
					goto out;
				}
				rom_note_path(r2, 0);
				if (++g_rom_files % 25 == 0 && g_rom_log) { fprintf(g_rom_log, "  %d files, %.0f MB, read %.1f s, write %.1f s\n", g_rom_files, g_rom_mb, g_rom_rd_s, g_rom_wr_s); fflush(g_rom_log); }
			}
		}
	}
	r = 0;
out:
	free(d);
	return r;
}
static int xiso_extract(const char* iso, const char* dst)
{
	/* the game partition's offset: plain xiso, rebuilt images, then the redump layouts (as tools/xiso, plus XGD3) */
	static const off_t bases[] = { 0, 0xFD90, 0x30600, 0xFD90000, 0x18300000, 0x2080000 };
	FILE* f = fopen(iso, "rb");
	unsigned char vd[0x1C];
	g_xiso_path = iso;
	if (!f) return -2;
	for (size_t i = 0; i < sizeof bases / sizeof bases[0]; i++) {
		if (fseeko(f, bases[i] + 0x10000, SEEK_SET) != 0 || fread(vd, 1, sizeof vd, f) != sizeof vd) continue;
		if (memcmp(vd, "MICROSOFT*XBOX*MEDIA", 20) != 0) continue;
		g_xiso_base = bases[i];
		uint32_t root = vd[20] | vd[21] << 8 | vd[22] << 16 | (uint32_t)vd[23] << 24;
		uint32_t size = vd[24] | vd[25] << 8 | vd[26] << 16 | (uint32_t)vd[27] << 24;
		int r = xiso_dir(f, root, size, dst, "dump", 0);
		fclose(f);
		return r;
	}
	fclose(f);
	return -2;   /* not an Xbox disc image */
}

/* the extracted-folder case */
static int rom_copy_tree(const char* src, const char* dst, const char* rel)
{
	DIR* d = opendir(src);
	struct dirent* de;
	if (!d) return -1;
	while ((de = readdir(d))) {
		char s[PATH_MAX], t[PATH_MAX], r2[PATH_MAX];
		struct stat st;
		if (de->d_name[0] == '.') continue;
		snprintf(s, sizeof s, "%s/%s", src, de->d_name);
		snprintf(t, sizeof t, "%s/%s", dst, de->d_name);
		snprintf(r2, sizeof r2, "%s/%s", rel, de->d_name);
		if (stat(s, &st) != 0) continue;
		if (S_ISDIR(st.st_mode)) {
			mkdir(t, 0777);
			rom_note_path(r2, 1);
			if (rom_copy_tree(s, t, r2)) { closedir(d); return -1; }
			continue;
		}
		int r = rom_copy(s, 0, (unsigned long long)st.st_size, t);
		if (r) { closedir(d); return -1; }
		rom_note_path(r2, 0);
		if (++g_rom_files % 25 == 0 && g_rom_log) { fprintf(g_rom_log, "  %d files, %.0f MB, read %.1f s, write %.1f s\n", g_rom_files, g_rom_mb, g_rom_rd_s, g_rom_wr_s); fflush(g_rom_log); }
	}
	closedir(d);
	return 0;
}

/* 0 when every manifest file is there at its size and default.xbe hashes right */
static int rom_verify(const char* dir, char* why, size_t cap)
{
	char p[PATH_MAX];
	struct stat st;
	for (size_t i = 0; i < sizeof kRomFiles / sizeof kRomFiles[0]; i++) {
		snprintf(p, sizeof p, "%s/%s", dir, kRomFiles[i].path);
		if (stat(p, &st) != 0) { snprintf(why, cap, "missing %s", kRomFiles[i].path); return -1; }
		if ((unsigned long long)st.st_size != kRomFiles[i].size) {
			snprintf(why, cap, "%s is %lld bytes, expected %llu", kRomFiles[i].path, (long long)st.st_size, kRomFiles[i].size);
			return -1;
		}
	}
	snprintf(p, sizeof p, "%s/default.xbe", dir);
	FILE* f = fopen(p, "rb");
	uint64_t h = 0xcbf29ce484222325ull;
	size_t n;
	while (f && (n = fread(g_rom_buf, 1, sizeof g_rom_buf, f)) > 0)
		for (size_t i = 0; i < n; i++) h = (h ^ g_rom_buf[i]) * 0x100000001b3ull;
	if (f) fclose(f);
	if (h != ROM_XBE_FNV) { snprintf(why, cap, "default.xbe is not the USA release (hash %016llx)", (unsigned long long)h); return -1; }
	return 0;
}

static int rom_write_dirs(const char* title)
{
	char part[PATH_MAX], out[PATH_MAX];
	snprintf(part, sizeof part, "%s/dirs.txt.part", title);
	snprintf(out, sizeof out, "%s/dirs.txt", title);
	FILE* f = fopen(part, "w");
	if (!f) return -1;
	qsort(g_rom_paths, g_rom_npaths, sizeof *g_rom_paths, rom_cmp);
	fprintf(f, "\tdump\td\n");
	for (size_t i = 0; i < g_rom_npaths; i++) {
		const char* s = g_rom_paths[i];
		const char* slash = strrchr(s, '/');
		fprintf(f, "%.*s\t%s\t%c\n", (int)(slash - s), s, slash + 1, s[strlen(s) + 1]);
	}
	if (fclose(f) != 0) return -1;
	return rename(part, out);
}

static int has_ext(const char* n, const char* ext)
{
	size_t a = strlen(n), b = strlen(ext);
	return a > b && strcasecmp(n + a - b, ext) == 0;
}

/* Called before choose_game_dir(). Returns quietly when there is nothing to do. */
static void rom_import(void)
{
	static const char* const titles[] = {   /* the title folder, then the real path behind /app0 */
		"/app0", "/mnt/sandbox/PPSA53021_000/app0", "/data/homebrew/PPSA53021",
	};
	char p[PATH_MAX], rom[PATH_MAX], src[PATH_MAX] = "", dump[PATH_MAX], part[PATH_MAX], why[300] = "";
	const char* title = NULL;
	int iso = 0;
	if (getenv("PS5_GAME_DIR")) return;
	for (size_t i = 0; i < sizeof titles / sizeof titles[0]; i++) {
		snprintf(p, sizeof p, "%s/dump/default.xbe", titles[i]);
		if (file_exists(p)) return;   /* already built: later boots skip the import */
	}
	if (file_exists("/data/crimsonskies-ps5/game/default.xbe")) return;
	for (size_t i = 0; i < sizeof titles / sizeof titles[0] && !title; i++) {
		snprintf(rom, sizeof rom, "%s/ROM", titles[i]);
		DIR* d = opendir(rom);
		struct dirent* de;
		if (!d) continue;
		title = titles[i];
		snprintf(p, sizeof p, "%s/default.xbe", rom);
		if (file_exists(p)) snprintf(src, sizeof src, "%s", rom);
		while (!src[0] && (de = readdir(d))) {
			if (de->d_name[0] == '.') continue;   /* ._ files a Mac copy leaves */
			if (has_ext(de->d_name, ".iso") || has_ext(de->d_name, ".xiso")) {
				snprintf(src, sizeof src, "%s/%s", rom, de->d_name); iso = 1;
			} else {
				snprintf(p, sizeof p, "%s/%s/default.xbe", rom, de->d_name);
				if (file_exists(p)) snprintf(src, sizeof src, "%s/%s", rom, de->d_name);
			}
		}
		closedir(d);
	}
	if (!title) title = "/app0";
	snprintf(p, sizeof p, "%s/rom-import.log", title);
	g_rom_log = fopen(p, "a");
	if (!src[0]) {
		rom_say("Game not found. Put your Crimson Skies disc image (.iso) or extracted disc folder in the ROM folder, then start again.");
		snprintf(g_rom_note, sizeof g_rom_note, "ROM import: no disc image or default.xbe in %s/ROM", title);
		goto fail;
	}
	snprintf(dump, sizeof dump, "%s/dump", title);
	snprintf(part, sizeof part, "%s/dump.part", title);
	if (g_rom_log) fprintf(g_rom_log, "first boot: building %s from %s\n", dump, src);
	rom_say("First boot: building the game from your ROM. This can take up to 20 minutes. Please wait.");
	mkdir(part, 0777);
	int r = iso ? xiso_extract(src, part) : rom_copy_tree(src, part, "dump");
	if (r == -2) {
		rom_say("The file in ROM is not an Xbox disc image. Use your Crimson Skies (USA) .iso.");
		snprintf(g_rom_note, sizeof g_rom_note, "ROM import: %s is not an Xbox disc image", src);
		goto fail;
	}
	if (r != 0) {
		rom_say("Could not unpack the game. Check free space and try again.");
		snprintf(g_rom_note, sizeof g_rom_note, "ROM import: unpacking %s failed after %d files", src, g_rom_files);
		goto fail;
	}
	if (rom_verify(part, why, sizeof why) != 0) {
		rom_say("This is not the Crimson Skies: High Road to Revenge (USA) disc, or it is damaged.");
		snprintf(g_rom_note, sizeof g_rom_note, "ROM import: check failed: %s", why);
		goto fail;
	}
	if (rename(part, dump) != 0 || rom_write_dirs(title) != 0) {
		rom_say("Could not finish setting up the game folder.");
		snprintf(g_rom_note, sizeof g_rom_note, "ROM import: rename/dirs.txt failed (errno %d)", errno);
		goto fail;
	}
	snprintf(g_rom_note, sizeof g_rom_note, "ROM import: %d files from %s verified into %s (%zu dirs.txt entries); the ROM copy can now be deleted",
	         g_rom_files, src, dump, g_rom_npaths + 1);
	rom_say("Game ready. Starting Crimson Skies.");
	if (g_rom_log) { fprintf(g_rom_log, "%s\n", g_rom_note); fclose(g_rom_log); g_rom_log = NULL; }
	return;
fail:
	if (g_rom_log) { fprintf(g_rom_log, "%s\n", g_rom_note); fclose(g_rom_log); }
	sleep(6);   /* let the notification show before the title closes */
	signal(SIGSYS, SIG_DFL);
	raise(SIGKILL);
}

/* HD textures: the game folder's "HD Textures" (the download dragged in), else the older
   /data/crimsonskies-ps5/texpack, else none. A folder counts when it holds a pack file. */
static const char* g_pack_dir = "";
static const char* choose_pack_dir(void)
{
	static const char* const dirs[] = {
		"/app0/HD Textures", "/mnt/sandbox/PPSA53021_000/app0/HD Textures",
		"/data/homebrew/PPSA53021/HD Textures", "/data/crimsonskies-ps5/texpack",
	};
	for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
		DIR* d = opendir(dirs[i]);
		struct dirent* de;
		int found = 0;
		if (!d) continue;
		while (!found && (de = readdir(d))) {
			unsigned long long h; unsigned w, ht, fmt; char ext[8];
			found = sscanf(de->d_name, "%16llx_%ux%u_%x.%3s", &h, &w, &ht, &fmt, ext) == 5
			        && (!strcmp(ext, "png") || !strcmp(ext, "bcx"));
		}
		closedir(d);
		if (found) return dirs[i];
	}
	return NULL;
}

/* The game's files: the title folder's dump/ (where ps5/tools/package.sh puts the
   user's disc tree), the same folder under the paths a title may also see it by, or
   /data/crimsonskies-ps5/game if the player moved it there so a title update cannot
   replace it (which is what JSRF does for its ~2.5 GB unpack). PS5_GAME_DIR overrides. */
static const char* choose_game_dir(void)
{
	static const char* const roots[] = {
		"/app0/dump",
		"/mnt/sandbox/PPSA53021_000/app0/dump",
		"/system_ex/app/PPSA53021/dump",
		"/data/crimsonskies-ps5/game",
	};
	const char* given = getenv("PS5_GAME_DIR");
	if (given != NULL && given[0] != '\0' && file_exists(given)) return given;
	for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
		char probe[PATH_MAX];
		if (snprintf(probe, sizeof(probe), "%s/default.xbe", roots[i]) >= (int)sizeof(probe)) continue;
		if (file_exists(probe)) return roots[i];
	}
	/* Nothing found: name where it should be, so main.c's "place your disc's
	   default.xbe at ..." line points at the right folder. */
	return "/app0/dump";
}

/* Save import: files under /data/crimsonskies-ps5/save-import/ are copied into the save folder at
   boot (same relative paths), then the folder is renamed save-import.done. The save tree belongs to
   the title, so a file tool on the console cannot write there; the title can. Used to drop in a
   prepared save (UDATA/4d530021/<slot>/CrimsonData.txt + SaveMeta.xbx). */
static void import_tree(const char* src, const char* dst)
{
	DIR* d = opendir(src);
	struct dirent* de;
	if (!d) return;
	mkdir(dst, 0777);
	while ((de = readdir(d))) {
		char s[PATH_MAX], t[PATH_MAX];
		struct stat st;
		if (de->d_name[0] == '.' || !strcmp(de->d_name, "remove.txt")) continue;
		snprintf(s, sizeof s, "%s/%s", src, de->d_name);
		snprintf(t, sizeof t, "%s/%s", dst, de->d_name);
		if (stat(s, &st) != 0) continue;
		if (S_ISDIR(st.st_mode)) { import_tree(s, t); continue; }
		FILE *in = fopen(s, "rb"), *out = in ? fopen(t, "wb") : NULL;
		char buf[8192]; size_t n;
		while (out && (n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
		if (out) fclose(out);
		if (in) fclose(in);
		fprintf(stderr, "[SAVE] import %s -> %s%s\n", s, t, out ? "" : " FAILED");
	}
	closedir(d);
}
static void save_import(const char* save)
{
	const char* imp = "/data/crimsonskies-ps5/save-import";
	struct stat st;
	char done[PATH_MAX];
	if (stat(imp, &st) != 0 || !S_ISDIR(st.st_mode)) return;
	{	/* remove.txt: one path per line, relative to the save folder (e.g. UDATA/4d530021/A100A100A100);
		   each is renamed to <save>/removed-<last part>.<time>, out of the title's save list */
		char rp[PATH_MAX], l[PATH_MAX];
		FILE* f;
		snprintf(rp, sizeof rp, "%s/remove.txt", imp);
		if ((f = fopen(rp, "r"))) {
			while (fgets(l, sizeof l, f)) {
				char from[PATH_MAX], to[PATH_MAX];
				const char* last;
				l[strcspn(l, "\r\n")] = 0;
				if (!l[0] || strstr(l, "..")) continue;
				last = strrchr(l, '/'); last = last ? last + 1 : l;
				snprintf(from, sizeof from, "%s/%s", save, l);
				snprintf(to, sizeof to, "%s/removed-%s.%ld", save, last, (long)time(NULL));
				rename(from, to);
			}
			fclose(f);
		}
	}
	import_tree(imp, save);
	snprintf(done, sizeof done, "%s.done.%ld", imp, (long)time(NULL));
	rename(imp, done);
}

/* Saves. /data survives a title update (the update replaces the title folder whole),
   so it is tried first; the title folder is the fallback for a console where /data
   cannot be written. */
static const char* choose_save_dir(void)
{
	const char* given = getenv("PS5_SAVE_DIR");
	if (given != NULL && given[0] != '\0') return given;
	if ((mkdir("/data/crimsonskies-ps5", 0777) == 0 || errno == EEXIST)) {
		if (mkdir("/data/crimsonskies-ps5/save", 0777) == 0 || errno == EEXIST) {
			/* EEXIST is not proof of writability; the runtime's own mkdir of a
			   save folder is. A failure there is logged by the runtime. */
			return "/data/crimsonskies-ps5/save";
		}
	}
	mkdir("/app0/save", 0777);
	return "/app0/save";
}

/* A title has no environment, and this title is configured through one: src/game/main.c
   reads CRIMSONSKIES_DIR and CRIMSONSKIES_SAVE, and the toolkit reads RECOMP_*. The
   values are set through ps5-posix.c's own environment, before anything reads it.
   Whatever is already set wins, so a launcher can still override them. */
static int g_fast_tls;   /* ps5-emutls.c, said in the log below */
__attribute__((constructor(100)))
static void ps5_console_environment(void)
{
	{	/* /data/crimsonskies-ps5/env.txt: KEY=VALUE lines, set before the defaults below */
		FILE* e = fopen("/data/crimsonskies-ps5/env.txt", "r");
		char l[256];
		while (e && fgets(l, sizeof l, e)) {
			char* q = strchr(l, '=');
			l[strcspn(l, "\r\n")] = 0;
			if (l[0] != '#' && q) { *q = 0; setenv(l, q + 1, 1); }
		}
		if (e) fclose(e);
	}
	rom_import();
	g_game_dir = choose_game_dir();
	g_save_dir = choose_save_dir();
	save_import(g_save_dir);
	setenv("CRIMSONSKIES_DIR", g_game_dir, 0);
	setenv("CRIMSONSKIES_SAVE", g_save_dir, 0);
	{	/* settings.ini in the save folder (a relative path does not resolve against /app0);
		   read now, so the player's settings win over the defaults below */
		extern void cs_qol_settings_load(void);
		static char sf[600];
		snprintf(sf, sizeof sf, "%s/settings.ini", g_save_dir);
		setenv("RECOMP_SETTINGS", sf, 0);
		cs_qol_settings_load();
	}
	setenv("TMPDIR", "/app0", 0);
	setenv("RECOMP_PB_EXEC", "1", 0);      /* the executor feeds the Vulkan back end */
	setenv("RECOMP_RENDERER", "vk", 0);
	setenv("RECOMP_AC97_READY", "1", 0);   /* every Mac run sets it (run-headless.sh) */
	setenv("RECOMP_SKIP_INTROS", "1", 0);  /* instant start, as a PC release (cs_qol.c); settings.ini skip_intros = 0 wins */
	{	/* the tuned console settings every RC sweep ran with (21 missions at ~60 fps on the Pro);
		   they lived only in the test env.txt, so a player without one got 30 fps (base PS5 1.0.0 test) */
		static const char* const kv[][2] = {
			{ "NV2A_TEX_CACHE_MB", "1024" }, { "CS_FPS_CAP", "0" }, { "RECOMP_RENDER_SCALE", "1.0" },
			{ "RECOMP_NOP_RECHECK_MS", "5" }, { "RECOMP_NOP_BLIND_MS", "10" }, { "NV2A_VK_RECORD_THREAD", "2" },
			{ "NV2A_VK_WB_DEFER", "3" }, { "NV2A_VK_SYNC_SEG", "0" }, { "NV2A_VK_WT", "1" },
			{ "RECOMP_GUEST_IDLE_WORKER", "1" }, { "RECOMP_WAIT_IDLE_STRETCH", "4" }, { "NV2A_VK_MIP_MIN", "64" },
			{ "NV2A_VK_GPU_MIPS", "1" }, { "RECOMP_HLE", "1" }, { "RECOMP_HLE_TEXTRING", "1" },
			{ "CS_PB_SIZE", "0x200000" }, { "RECOMP_IRQ_SAFE_FORCE", "1" },
		};
		for (size_t i = 0; i < sizeof kv / sizeof kv[0]; i++) setenv(kv[i][0], kv[i][1], 0);
	}
	{	/* a mission start relaunches the title (kernel_bridge.c kernel_relaunch) */
		static char rf[600];
		FILE *f;
		snprintf(rf, sizeof rf, "%s/relaunch_data.bin", g_save_dir);
		setenv("RECOMP_RELAUNCH_FILE", rf, 0);
		static char nf[600];   /* online peer id survives the relaunch (phase5-online/xnet_host.c) */
		snprintf(nf, sizeof nf, "%s/net_id.txt", g_save_dir);
		setenv("RECOMP_NET_ID_FILE", nf, 0);
		if ((f = fopen(rf, "rb")) != NULL) {
			fclose(f);
			setenv("RECOMP_LAUNCH_DATA", rf, 0);
		}
	}
	setenv("RECOMP_USB", "1", 0);          /* the title polls its pad through the USB model */
	setenv("RECOMP_USB_PADS", "auto", 0);  /* split screen: pads 2..4 arrive when their controllers do (ps5-pad.c) */
	setenv("RECOMP_ASPECT", "auto", 0);    /* full-screen widescreen (the TV's shape), movies pillarboxed */
	if (!getenv("NV2A_TEX_PACK")) {   /* HD textures (choose_pack_dir); missing files keep the original */
		const char* pk = choose_pack_dir();
		if (pk) { setenv("NV2A_TEX_PACK", pk, 1); g_pack_dir = pk; }
	} else g_pack_dir = getenv("NV2A_TEX_PACK");
	{	/* ps5-emutls.c: guest registers without a pthread_getspecific per access */
		extern int ps5_fast_tls_enable(void);
		const char* v = getenv("RECOMP_FAST_TLS");
		g_fast_tls = (v && v[0] == '0') ? 0 : ps5_fast_tls_enable();
	}
	/* Registered first, so it runs last: every handler registered later (by the
	   runtime, by a library, by main) has run by the time this one does. */
	atexit(ps5_end_process);
}

/* --- The log ------------------------------------------------------------- */

__attribute__((constructor(101)))
static void ps5_open_log(void)
{
	char path[256];
	for (size_t i = 0; i < sizeof(LOG_DIRS) / sizeof(LOG_DIRS[0]); i++) {
		struct stat info;
		snprintf(path, sizeof(path), "%s/eboot.bin", LOG_DIRS[i]);
		if (stat(path, &info) != 0) continue;

		snprintf(path, sizeof(path), "%s/crimsonskies.log", LOG_DIRS[i]);
		/* Append: a mission start relaunches the title (a new process), and "w" cut the log of the menus
		   and earlier missions every time (the developer's 12-16 play log kept only the last process). */
		if (!freopen(path, "a", stderr)) continue;
		/* Buffered: every unbuffered line became its own small write to the title
		   folder, which is slow there (and, on this console, holds the GPU submit
		   lock long enough to show in the frame time). The buffer is flushed by
		   ps5-posix.c's rate-limited fflush and by its crash handlers, so the lines
		   that say where a crash happened still reach the file.
		   NOTE: src/game/main.c calls setvbuf(stdout, NULL, _IONBF, 0) at the top of
		   run(), which undoes this. See README, "follow-ups". */
		static char log_buffer[64 * 1024];
		setvbuf(stderr, log_buffer, _IOFBF, sizeof(log_buffer));
		stdout = stderr;
		/* The system C library's printf ignores the stdout variable and writes to
		   descriptor 1 directly, which in a title goes to the console's own output.
		   Descriptors 1 and 2 now point at this file too. */
		if (fileno(stderr) != 1) dup2(fileno(stderr), 1);
		if (fileno(stderr) != 2) dup2(fileno(stderr), 2);
		fprintf(stderr, "crimsonskies: log opened at %s\n", path);
		fprintf(stderr, "crimsonskies: game %s, saves %s, heap %zu MiB\n",
		        g_game_dir, g_save_dir, ps5_opengl_heap_size / (1024u * 1024u));
		{ extern uintptr_t ps5_tls_diag[3];
		  fprintf(stderr, "crimsonskies: fast thread-locals %s (fs:0 %#lx -> %#lx, key %lu)\n", g_fast_tls ? "on" : "off",
		          (unsigned long)ps5_tls_diag[0], (unsigned long)ps5_tls_diag[1], (unsigned long)ps5_tls_diag[2]); }
		if (g_rom_note[0]) fprintf(stderr, "crimsonskies: %s\n", g_rom_note);
		fprintf(stderr, "crimsonskies: HD textures: %s\n", g_pack_dir[0] ? g_pack_dir : "none");
		ps5_log_ready = 1;
		return;
	}
}

/* Runs after every other constructor at this priority level: reaching this means the
   static initialisers of the title and its libraries all completed. */
__attribute__((constructor(65535)))
static void ps5_note_constructors_done(void)
{
	if (ps5_log_ready) fprintf(stderr, "crimsonskies: static constructors finished\n");
}

__attribute__((destructor(101)))
static void ps5_note_exit(void)
{
	if (ps5_log_ready) fprintf(stderr, "crimsonskies: process is shutting down\n");
}

/* --- The end of the process ----------------------------------------------
 *
 * A title's teardown ends in SIGSYS: after libc starts closing the process's modules,
 * the next call through one of their stubs is an illegal function call, and the whole
 * report is a signal with no context. Ending the process with SIGKILL from the last
 * atexit handler skips that teardown -- the console treats the process as gone either
 * way, and the log has been flushed first. This is a paid-for trap of the developer's titles
 * (see README, "gotchas"); PS5_NO_HARD_EXIT=1 turns it off so a real crash and a
 * deliberate end can be told apart while bringing the title up.
 */
static void ps5_end_process(void)
{
	if (getenv("PS5_NO_HARD_EXIT") != NULL) return;
	if (ps5_log_ready) {
		/* The real flush, not the rate-limited one: this is the last write. */
		__real_fflush(NULL);
	}
	signal(SIGSYS, SIG_DFL);
	raise(SIGKILL);
}

/* --- Direct memory -------------------------------------------------------
 *
 * Reported with the frame rate: the size the title was given and the largest block
 * still free. A largest block rather than a total, because that is what the kernel
 * reports; a falling figure still shows the memory filling up. ps5-posix.c's clock
 * init calls this once, and a title that allocates heavily can call it per second.
 */
int sceKernelAvailableDirectMemorySize(off_t start, off_t end, size_t alignment,
                                       off_t* start_out, size_t* size_out);
size_t sceKernelGetDirectMemorySize(void);

void ps5_log_memory(void)
{
	const size_t total = sceKernelGetDirectMemorySize();
	off_t where = 0;
	size_t largest = 0;
	if (sceKernelAvailableDirectMemorySize(0, (off_t)total, 64 * 1024,
	                                      &where, &largest) != 0)
		largest = 0;
	fprintf(stderr, "crimsonskies: direct memory %zu MiB, largest free block %zu MiB\n",
	        total / (1024u * 1024u), largest / (1024u * 1024u));
	__real_fflush(stderr);
}
