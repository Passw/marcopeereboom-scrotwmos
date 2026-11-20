/*
 * Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * Forced into every file of ours ahead of its own lines (mk/cc.mk): a call
 * to a function OpenBSD's libc warns of at link (__warn_references) is
 * an error here, with OpenBSD's words; gets, which OpenBSD dropped, too.
 * Each name is a macro for a function of its own that is not a builtin,
 * so the compiler cannot turn the call into a memcpy before the error is
 * seen, and libc's declarations, which come later, declare that function.
 * No header is included, so a file's own _GNU_SOURCE still counts.  With
 * _FORTIFY_SOURCE, which the tree does not set, libc's own inline copies
 * of strcpy, strcat, sprintf and vsprintf hide those four calls.
 */
#ifndef BANNED_H
#define BANNED_H

#define WARN(why)	__attribute__((__error__(why)))

char	*strcpy_banned(char *, const char *)
	    WARN("strcpy() is almost always misused, please use strlcpy()");
char	*strcat_banned(char *, const char *)
	    WARN("strcat() is almost always misused, please use strlcat()");
char	*stpcpy_banned(char *, const char *)
	    WARN("stpcpy() is dangerous; do not use it");
__WCHAR_TYPE__	*wcscpy_banned(__WCHAR_TYPE__ *, const __WCHAR_TYPE__ *)
	    WARN("wcscpy() is almost always misused, please use wcslcpy()");
__WCHAR_TYPE__	*wcscat_banned(__WCHAR_TYPE__ *, const __WCHAR_TYPE__ *)
	    WARN("wcscat() is almost always misused, please use wcslcat()");
int	 sprintf_banned(char *, const char *, ...)
	    WARN("sprintf() is often misused, please use snprintf()");
int	 vsprintf_banned(char *, const char *, __builtin_va_list)
	    WARN("vsprintf() is often misused, please use vsnprintf()");
char	*gets_banned(char *)
	    WARN("gets() is gone from OpenBSD's libc, please use fgets()");
int	 rand_banned(void)
	    WARN("rand() may return deterministic values, "
	    "is that what you want?");
int	 rand_r_banned(unsigned int *)
	    WARN("rand_r() is not random, it is deterministic.");
long	 random_banned(void)
	    WARN("random() may return deterministic values, "
	    "is that what you want?");
char	*mktemp_banned(char *)
	    WARN("mktemp() possibly used unsafely; consider using mkstemp()");
char	*tempnam_banned(const char *, const char *)
	    WARN("tempnam() possibly used unsafely; consider using mkstemp()");
char	*tmpnam_banned(char *)
	    WARN("tmpnam() possibly used unsafely; consider using mkstemp()");
char	*getwd_banned(char *)
	    WARN("getwd() possibly used unsafely; consider using getcwd()");

#undef WARN

#define strcpy(...)	strcpy_banned(__VA_ARGS__)
#define strcat(...)	strcat_banned(__VA_ARGS__)
#define stpcpy(...)	stpcpy_banned(__VA_ARGS__)
#define wcscpy(...)	wcscpy_banned(__VA_ARGS__)
#define wcscat(...)	wcscat_banned(__VA_ARGS__)
#define sprintf(...)	sprintf_banned(__VA_ARGS__)
#define vsprintf(...)	vsprintf_banned(__VA_ARGS__)
#define gets(...)	gets_banned(__VA_ARGS__)
#define rand(...)	rand_banned(__VA_ARGS__)
#define rand_r(...)	rand_r_banned(__VA_ARGS__)
#define random(...)	random_banned(__VA_ARGS__)
#define mktemp(...)	mktemp_banned(__VA_ARGS__)
#define tempnam(...)	tempnam_banned(__VA_ARGS__)
#define tmpnam(...)	tmpnam_banned(__VA_ARGS__)
#define getwd(...)	getwd_banned(__VA_ARGS__)

#endif
