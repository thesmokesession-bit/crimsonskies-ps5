/* libc functions the console's C library does not carry, which the toolkit calls.
 *
 * Three, and each was found by reading the toolkit's call sites rather than guessed:
 *
 *   fnmatch        src/kernel/kernel_file.c uses it for NtQueryDirectoryFile's search
 *                  pattern (with FNM_CASEFOLD, which is why it builds itself with
 *                  _GNU_SOURCE). A title loads neither libkernel_sys's exports nor
 *                  libScePosixForWebKit's, so an import only their stubs define is null
 *                  at run time: the first folder search would jump to address 0. JSRF
 *                  hit exactly this with fnmatch (ps5/link-vk.sh now refuses the class).
 *   timegm         src/platform/win32_compat.c converts Win32 SYSTEMTIME to a file time
 *                  through it. The console is a UTC clock with no zone database.
 *   explicit_bzero src/platform/win32_compat.c wipes a buffer with it.
 *
 * fnmatch, timegm and their helpers are adapted from ref-jsrf-ps5/ps5/jsrf_ps5_vk.c
 * (github.com/Marice/jsrf-ps5, MIT, Copyright (c) 2026 Marice Lamain), which carries
 * them because its OpenGL SDK lacked them too. days_from_civil is Howard Hinnant's.
 *
 * A definition here is not a redefinition at link time: the console's C library is a
 * module the title imports, so a function the title defines simply wins. That is also
 * why ps5-symbols.map keeps it local -- nothing should bind these from outside.
 *
 * UNVERIFIED: which of these the PS5 SDK fork's libc actually lacks is not known here.
 * If any is already there, this file's copy replaces it, which is why each one is a
 * plain, unsurprising implementation of the POSIX behaviour.
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* --- fnmatch -------------------------------------------------------------- */

#ifndef FNM_CASEFOLD
#  define FNM_CASEFOLD 0x10   /* FreeBSD's value; kernel_file.c relies on the flag */
#endif

static int fold(int c, int flags)
{
	return (flags & FNM_CASEFOLD) ? tolower((unsigned char)c) : (unsigned char)c;
}

/* POSIX character classes, [[:alpha:]] and the rest. Collating symbols ([[.ch.]]) and
   equivalence classes ([[=a=]]) are not implemented: the toolkit's folder search does
   not use them, and a file name that did would match literally rather than wrongly. */
static int is_class(int c, const char* name, size_t length)
{
	const unsigned char u = (unsigned char)c;
	if (length == 5 && memcmp(name, "alnum", 5) == 0) return isalnum(u);
	if (length == 5 && memcmp(name, "alpha", 5) == 0) return isalpha(u);
	if (length == 5 && memcmp(name, "blank", 5) == 0) return isblank(u);
	if (length == 5 && memcmp(name, "cntrl", 5) == 0) return iscntrl(u);
	if (length == 5 && memcmp(name, "digit", 5) == 0) return isdigit(u);
	if (length == 5 && memcmp(name, "graph", 5) == 0) return isgraph(u);
	if (length == 5 && memcmp(name, "lower", 5) == 0) return islower(u);
	if (length == 5 && memcmp(name, "print", 5) == 0) return isprint(u);
	if (length == 5 && memcmp(name, "punct", 5) == 0) return ispunct(u);
	if (length == 5 && memcmp(name, "space", 5) == 0) return isspace(u);
	if (length == 5 && memcmp(name, "upper", 5) == 0) return isupper(u);
	if (length == 6 && memcmp(name, "xdigit", 6) == 0) return isxdigit(u);
	return 0;   /* an unknown class matches nothing */
}

/* The character is folded first, which is what the BSD and GNU fnmatch do: with
   FNM_CASEFOLD, [[:lower:]] matches 'A' and [[:upper:]] matches neither case (the
   folded character is never upper). */
static int match_class(int c, const char* name, size_t length, int flags)
{
	return is_class(fold(c, flags), name, length);
}

/* One bracket expression at *p against c; *p moves past it. -1 when the bracket is not
   closed (then '[' is literal). */
static int match_bracket(const char** p, int c, int flags)
{
	const char* s = *p + 1;
	int negate = 0, hit = 0;
	if (*s == '!' || *s == '^') { negate = 1; s++; }
	const char* first = s;
	while (*s && (*s != ']' || s == first)) {
		if (s[0] == '[' && s[1] == ':') {
			const char* close = s + 2;
			while (*close && !(close[0] == ':' && close[1] == ']')) close++;
			if (close[0] == ':' && close[1] == ']') {
				if (match_class(c, s + 2, (size_t)(close - (s + 2)), flags)) hit = 1;
				s = close + 2;
				continue;
			}
		}
		int lo = *s, hi;
		if (lo == '\\' && !(flags & FNM_NOESCAPE) && s[1]) lo = *++s;
		s++;
		hi = lo;
		if (*s == '-' && s[1] && s[1] != ']') {
			s++;
			hi = *s;
			if (hi == '\\' && !(flags & FNM_NOESCAPE) && s[1]) hi = *++s;
			s++;
		}
		if (fold(lo, flags) <= fold(c, flags) && fold(c, flags) <= fold(hi, flags)) hit = 1;
	}
	if (*s != ']') return -1;
	*p = s + 1;
	return hit != negate;
}

static int match_here(const char* p, const char* s, const char* start, int flags)
{
	for (;;) {
		int c = *p;
		if (c == '\0') return *s == '\0';
		/* A leading period may be matched by a literal period in the pattern only. An
		   escaped period (\.) is literal; an unescaped one is; a bracket ([.]) is not
		   (the BSD fnmatch rejects that too). */
		const int literal_dot = c == '.' ||
		    (c == '\\' && !(flags & FNM_NOESCAPE) && p[1] == '.');
		if (*s == '.' && (flags & FNM_PERIOD) &&
		    (s == start || ((flags & FNM_PATHNAME) && s[-1] == '/')) && !literal_dot)
			return 0;
		if (c == '*') {
			while (*p == '*') p++;
			if (*p == '\0') return !(flags & FNM_PATHNAME) || strchr(s, '/') == NULL;
			for (; *s; s++) {
				if (match_here(p, s, start, flags & ~FNM_PERIOD)) return 1;
				if (*s == '/' && (flags & FNM_PATHNAME)) return 0;
			}
			return match_here(p, s, start, flags);
		}
		if (*s == '\0') return 0;
		if (c == '?') {
			if (*s == '/' && (flags & FNM_PATHNAME)) return 0;
			p++;
			s++;
			continue;
		}
		if (c == '[' && !(*s == '/' && (flags & FNM_PATHNAME))) {
			const char* q = p;
			int r = match_bracket(&q, *s, flags);
			if (r == 0) return 0;
			if (r == 1) { p = q; s++; continue; }
		}
		if (c == '\\' && !(flags & FNM_NOESCAPE) && p[1]) c = *++p;
		if (fold(c, flags) != fold(*s, flags)) return 0;
		p++;
		s++;
	}
}

int fnmatch(const char* pattern, const char* string, int flags)
{
	return match_here(pattern, string, string, flags) ? 0 : FNM_NOMATCH;
}

/* --- timegm --------------------------------------------------------------- */

/* Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's
   days_from_civil). */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
	y -= m <= 2;
	const int64_t era = (y >= 0 ? y : y - 399) / 400;
	const unsigned yoe = (unsigned)(y - era * 400);
	const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + (int64_t)doe - 719468;
}

/* mktime for UTC (win32_compat.c's SystemTimeToFileTime). */
time_t timegm(struct tm* tm)
{
	int64_t year = (int64_t)tm->tm_year + 1900, month = tm->tm_mon;
	year += month / 12;
	month %= 12;
	if (month < 0) {
		month += 12;
		year -= 1;
	}
	int64_t days = days_from_civil(year, (unsigned)month + 1, 1) + (tm->tm_mday - 1);
	return (time_t)(days * 86400 + (int64_t)tm->tm_hour * 3600 + (int64_t)tm->tm_min * 60 + tm->tm_sec);
}

/* --- explicit_bzero ------------------------------------------------------- */

/* The compiler may not drop this the way it may drop a memset through a pointer that
   dies at the end of the function: volatile tells it the store has an observer. */
void explicit_bzero(void* buffer, size_t length)
{
	volatile unsigned char* p = (volatile unsigned char*)buffer;
	while (length--) *p++ = 0;
}

/* --- xbox_GetD3DDevice ---------------------------------------------------- */

/* ps5-vk.cmake builds without the toolkit's OpenGL D3D8 layer (no OpenGL here), and
   nv2a_pgraph_d3d11.c, pulled in by nv2a_core.c, still asks it for a device. No device:
   that file returns early at both call sites, and drawing goes through renderer-vk. */
void* xbox_GetD3DDevice(void)
{
	return 0;
}

/* FreeBSD's inline ctype (<_ctype.h>, <runetype.h>, MB_CUR_MAX) calls these; the SDK's
 * libc exports none to a title (link: undefined ___tolower, ___toupper,
 * __getCurrentRuneLocale from kernel_bridge.c's towlower/towupper, ___mb_cur_max from
 * PacBrew's libiconv). Answered from the platform layer's C rune table, as ref-ps5's
 * shims.c does. Asm labels so the headers' own declarations of these names don't clash. */
int ps5____tolower_l(int c, void *locale);
int ps5____toupper_l(int c, void *locale);
const void *ps5___runes_for_locale(void *locale, int *mb_sb_limit);
int cs_tolower(int c) __asm__("___tolower");
int cs_toupper(int c) __asm__("___toupper");
const void *cs_rune_locale(void) __asm__("__getCurrentRuneLocale");
int cs_mb_cur_max(void) __asm__("___mb_cur_max");
int cs_tolower(int c) { return ps5____tolower_l(c, NULL); }
int cs_toupper(int c) { return ps5____toupper_l(c, NULL); }
const void *cs_rune_locale(void) { return ps5___runes_for_locale(NULL, NULL); }
int cs_mb_cur_max(void) { return 1; }   /* C locale only: one byte per character (JSRF) */

/* Null imports link-vk.sh refused (job 703): no module a title loads exports them.
 * mkstemp: ps5-posix.c's last-resort guest memory file; the platform layer has
 * mkstemps. strcasestr: called from a linked library (JSRF hit the same one). */
int ps5_mkstemps(char *path_template, int suffix_length);
int mkstemp(char *path_template) { return ps5_mkstemps(path_template, 0); }

/* ASCII fold by hand: strncasecmp may itself be a null import (not checked: the SDK's
 * module stubs are not readable outside the image). */
static int ascii_lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
char *strcasestr(const char *haystack, const char *needle)
{
    size_t n = strlen(needle), i;
    for (; *haystack; haystack++) {
        for (i = 0; i < n && ascii_lower((unsigned char)haystack[i]) == ascii_lower((unsigned char)needle[i]); i++) {}
        if (i == n) return (char *)haystack;
    }
    return n == 0 ? (char *)haystack : NULL;
}
