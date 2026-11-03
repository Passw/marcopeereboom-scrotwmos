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
 * test_mon_netfw -- the trunk's firmware archive (mon_netfw.h): a tree's
 * files laid as the stub lays the machine's, in a sealed read-only memfd
 * whose digest is the config's; an empty or absent tree gives none, and
 * a tree with anything but files and directories none, said.
 */

#define _GNU_SOURCE

#include "lib/libsession/mon_netfw.h"
#include "lib/libsession/session.h"
#include "lib/libdigest/sha256.h"
#include "tally.h"

#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char	root[64];

static void
put(const char *rel, const char *data)
{
	char	p[512];
	FILE	*f;

	(void)snprintf(p, sizeof(p), "%s/%s", root, rel);
	if ((f = fopen(p, "w")) == NULL || fputs(data, f) == EOF ||
	    fclose(f) != 0)
		err(1, "%s", p);
}

static void
dir(const char *rel)
{
	char	p[512];

	(void)snprintf(p, sizeof(p), "%s/%s", root, rel);
	if (mkdir(p, 0755) != 0)
		err(1, "%s", p);
}

/* The whole of fd, read from its start, into a malloc'd buffer. */
static uint8_t *
slurp(int fd, size_t *n)
{
	uint8_t	*b = NULL;
	size_t	 cap = 0;
	ssize_t	 r;

	*n = 0;
	for (;;) {
		if (*n == cap && (b = realloc(b, cap += 65536)) == NULL)
			err(1, "realloc");
		if ((r = pread(fd, b + *n, cap - *n, (off_t)*n)) <= 0)
			break;
		*n += (size_t)r;
	}
	return (b);
}

static int
has(const uint8_t *b, size_t n, const char *s)
{
	return (memmem(b, n, s, strlen(s)) != NULL);
}

int
main(void)
{
	struct session_config	 cfg;
	uint8_t			*b;
	char			 line[256], hex[SHA256_HEX], p[512];
	size_t			 n;
	int			 fl;

	tally_plan(7);
	(void)snprintf(root, sizeof(root), "/tmp/test_mon_netfw.XXXXXX");
	if (mkdtemp(root) == NULL)
		err(1, "mkdtemp");

	memset(&cfg, 0, sizeof(cfg));
	tally_check(mon_netfw_open(root, &cfg, line, sizeof(line)) == 0 &&
	    line[0] == '\0' && cfg.initrd_fd == 0,
	    "an empty tree: no archive, nothing said");
	tally_check(mon_netfw_open("/nonexistent/fw", &cfg, line,
	    sizeof(line)) == 0 && line[0] == '\0' && cfg.initrd_fd == 0,
	    "no tree: no archive, nothing said");

	dir("rtl_nic");
	put("rtl_nic/rtl8168h-2.fw", "realtek-firmware");
	put("e100.bin", "intel-firmware");
	tally_check(mon_netfw_open(root, &cfg, line, sizeof(line)) == 1 &&
	    cfg.initrd_fd > 2, "a tree: its archive");
	b = slurp(cfg.initrd_fd, &n);
	sha256_hex(b, n, hex);
	tally_check(strcmp(hex, cfg.initrd_hash) == 0 &&
	    has(b, n, "070701") && has(b, n, "TRAILER!!!") &&
	    has(b, n, "lib/firmware/rtl_nic/rtl8168h-2.fw") &&
	    has(b, n, "realtek-firmware") && has(b, n, "lib/firmware/e100.bin"),
	    "the archive: newc, each file under lib/firmware, its digest the "
	    "config's");
	fl = fcntl(cfg.initrd_fd, F_GETFL);
	tally_check(fl != -1 && (fl & O_ACCMODE) == O_RDONLY &&
	    (fcntl(cfg.initrd_fd, F_GET_SEALS) & F_SEAL_WRITE) != 0,
	    "read-only, sealed against writes");
	free(b);
	(void)close(cfg.initrd_fd);

	memset(&cfg, 0, sizeof(cfg));
	(void)snprintf(p, sizeof(p), "%s/link.fw", root);
	if (symlink("e100.bin", p) != 0)
		err(1, "symlink");
	tally_check(mon_netfw_open(root, &cfg, line, sizeof(line)) == 0 &&
	    strstr(line, "link.fw") != NULL && cfg.initrd_fd == 0,
	    "a symlink: no archive, said by name");
	(void)unlink(p);

	(void)snprintf(p, sizeof(p), "%s/%0250d", root, 0);
	put(p + strlen(root) + 1, "x");
	tally_check(mon_netfw_open(root, &cfg, line, sizeof(line)) == 0 &&
	    strstr(line, "a name past") != NULL && cfg.initrd_fd == 0,
	    "a name past the record's bound: no archive, said");
	(void)unlink(p);

	(void)snprintf(p, sizeof(p), "rm -rf %s", root);
	(void)system(p);
	return (tally_done());
}
