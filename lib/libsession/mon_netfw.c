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

#define _GNU_SOURCE	/* memfd_create */

#include "lib/libsession/mon_netfw.h"
#include "lib/libsession/session.h"
#include "lib/libkeys/keys.h"
#include "lib/libdigest/sha256.h"

#include <sys/mman.h>
#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libcompat/strl.h"

#define NETFW_FILES	4096	/* files in the tree, at most */

/* The tree's files, by their record names, and their bytes in all. */
struct netfw {
	char	**name;
	size_t	  n;
	size_t	  bytes;
};

static int
name_cmp(const void *a, const void *b)
{
	return (strcmp(*(char *const *)a, *(char *const *)b));
}

/*
 * Each regular file under the directory dfd into w, named rel and its
 * own name; a directory walked.  dfd is closed.  0, or -1 with why.
 */
static int
walk(int dfd, const char *rel, struct netfw *w, char *why, size_t len)
{
	struct dirent	*de;
	struct stat	 st;
	DIR		*d;
	char		 sub[KEYS_FIRMWARE_NAME_MAX + 2];
	int		 fd, rv = 0;

	if ((d = fdopendir(dfd)) == NULL) {
		(void)close(dfd);
		(void)snprintf(why, len, "%s: %s", rel, strerror(errno));
		return (-1);
	}
	while (rv == 0 && (de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;
		if (snprintf(sub, sizeof(sub), "%s%s", rel, de->d_name) >
		    KEYS_FIRMWARE_NAME_MAX) {
			(void)snprintf(why, len, "%s%.32s...: a name past %d "
			    "bytes", rel, de->d_name, KEYS_FIRMWARE_NAME_MAX);
			rv = -1;
		} else if (fstatat(dirfd(d), de->d_name, &st,
		    AT_SYMLINK_NOFOLLOW) != 0) {
			(void)snprintf(why, len, "%s: %s", sub,
			    strerror(errno));
			rv = -1;
		} else if (S_ISDIR(st.st_mode)) {
			(void)strlcat(sub, "/", sizeof(sub));
			if ((fd = openat(dirfd(d), de->d_name, O_RDONLY |
			    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
				(void)snprintf(why, len, "%s: %s", sub,
				    strerror(errno));
				rv = -1;
			} else
				rv = walk(fd, sub, w, why, len);
		} else if (!S_ISREG(st.st_mode)) {
			(void)snprintf(why, len, "%s: not a file or a "
			    "directory", sub);
			rv = -1;
		} else if (w->n == NETFW_FILES ||
		    (uint64_t)st.st_size > KEYS_FIRMWARE_MAX - w->bytes) {
			(void)snprintf(why, len, "past %u files or %u bytes",
			    NETFW_FILES, KEYS_FIRMWARE_MAX);
			rv = -1;
		} else if ((w->name[w->n] = strdup(sub)) == NULL) {
			(void)snprintf(why, len, "no memory");
			rv = -1;
		} else {
			w->n++;
			w->bytes += (size_t)st.st_size;
		}
	}
	(void)closedir(d);
	return (rv);
}

/*
 * File name under dfd, its record name's tail, read whole and appended
 * (keys_firmware_rec's plen and last): 0, or -1.
 */
static int
rec_add(int dfd, const char *name, uint8_t *pt, size_t cap, size_t *plen,
    size_t *last)
{
	struct stat	 st;
	uint8_t		*data = NULL;
	size_t		 got = 0;
	ssize_t		 n = 1;
	int		 fd, rv = -1;

	if ((fd = openat(dfd, name + strlen(KEYS_FIRMWARE_DIR), O_RDONLY |
	    O_NOFOLLOW | O_CLOEXEC)) < 0)
		return (-1);
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
	    (uint64_t)st.st_size <= KEYS_FIRMWARE_MAX &&
	    (data = malloc(st.st_size > 0 ? (size_t)st.st_size : 1)) != NULL) {
		while (got < (size_t)st.st_size && (n = read(fd, data + got,
		    (size_t)st.st_size - got)) > 0)
			got += (size_t)n;
		if (got == (size_t)st.st_size)
			rv = keys_firmware_rec(pt, cap, plen, last, name, data,
			    (uint32_t)got);
	}
	free(data);
	(void)close(fd);
	return (rv);
}

int
mon_netfw_open(const char *dir, struct session_config *cfg, char *line,
    size_t len)
{
	struct netfw	 w;
	uint8_t		*pt = NULL, *cpio = NULL;
	size_t		 cap, plen = 0, last = 0, clen = 0, off = 0, i;
	ssize_t		 n;
	char		 path[64];
	int		 dfd, fd = -1, rv = 0;

	line[0] = '\0';
	memset(&w, 0, sizeof(w));
	if ((dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		if (errno != ENOENT)
			(void)snprintf(line, len, "%s: %s", dir,
			    strerror(errno));
		return (0);
	}
	if ((w.name = calloc(NETFW_FILES, sizeof(*w.name))) == NULL) {
		(void)snprintf(line, len, "no memory");
		goto out;
	}
	if ((fd = dup(dfd)) < 0 || walk(fd, KEYS_FIRMWARE_DIR, &w, line,
	    len) != 0 || w.n == 0) {
		fd = -1;
		goto out;
	}
	fd = -1;
	/* The records in their order: names strictly increasing. */
	qsort(w.name, w.n, sizeof(*w.name), name_cmp);
	cap = KEYS_FIRMWARE_MAGIC_LEN + w.bytes +
	    w.n * (6 + KEYS_FIRMWARE_NAME_MAX);
	if ((pt = malloc(cap)) == NULL) {
		(void)snprintf(line, len, "no memory");
		goto out;
	}
	for (i = 0; i < w.n; i++)
		if (rec_add(dfd, w.name[i], pt, cap, &plen, &last) != 0) {
			(void)snprintf(line, len, "%s: not read, or refused",
			    w.name[i]);
			goto out;
		}
	if ((clen = keys_firmware_cpio(pt, plen, NULL, 0)) == 0 ||
	    (cpio = malloc(clen)) == NULL ||
	    keys_firmware_cpio(pt, plen, cpio, clen) != clen) {
		(void)snprintf(line, len, "the archive was refused");
		goto out;
	}
	if ((fd = memfd_create("netfw", MFD_CLOEXEC | MFD_ALLOW_SEALING)) <
	    0) {
		(void)snprintf(line, len, "memfd: %s", strerror(errno));
		goto out;
	}
	while (off < clen && (n = write(fd, cpio + off, clen - off)) > 0)
		off += (size_t)n;
	/* Sealed, then opened read-only: the VMM can change nothing. */
	(void)snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	if (off != clen || fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK |
	    F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) != 0 ||
	    (cfg->initrd_fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) {
		cfg->initrd_fd = 0;
		(void)snprintf(line, len, "the archive: %s", strerror(errno));
		goto out;
	}
	sha256_hex(cpio, clen, cfg->initrd_hash);
	rv = 1;
out:
	if (fd >= 0)
		(void)close(fd);
	(void)close(dfd);
	for (i = 0; i < w.n; i++)
		free(w.name[i]);
	free(w.name);
	free(pt);
	free(cpio);
	return (rv);
}
