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
 * handoff_scan: count the boot handoff's secrets in a dump of guest RAM.
 * TEST only.  It rebuilds the handoff the stub built, the way the stub
 * builds it: unwrap the world's master from the ESP's keys.wrap with the
 * credential, open that world's sealed disk key and, when the world has
 * one, its sealed home key, compute the screen hash from the password
 * (keys_screen_hash), and lay the KEYS_HANDOFF_LEN payload
 * (keys_handoff_build).  Then it counts, in the dump (qemu
 * dump-guest-memory, every byte of guest RAM):
 *
 *   payload        the whole handoff payload
 *   master+screen  the master, then the screen hash (the payload's order,
 *                  and the monitor's own struct)
 *   screen+disk    the screen hash, then the disk key (the payload's order)
 *   master         the 32-byte world master
 *   screen         the 32-byte screen hash
 *   disk           the 64-byte swmdata disk key
 *   home           the 64-byte home-image key (0 when the world has none)
 *
 * It prints one "<name> <count>" line each, never a secret byte.  The
 * password comes from SWM_WPASS (never argv); every secret is wiped before
 * exit.
 *
 * usage: SWM_WPASS=... handoff_scan <espdir> <username> <dump>
 */

#include <sys/mman.h>
#include <sys/stat.h>

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libkeys/keys.h"

#define OFF_MASTER	KEYS_HANDOFF_OFF_MASTER
#define OFF_SCREEN	KEYS_HANDOFF_OFF_SCREEN
#define OFF_DISK	KEYS_HANDOFF_OFF_DISK
#define OFF_HOME	KEYS_HANDOFF_OFF_HOME

struct counts {
	size_t	payload, master_screen, screen_disk, disk_home;
	size_t	master, screen, disk, home;
};

/* Read the whole of a small file into buf; its length, or -1. */
static ssize_t
slurp(const char *path, uint8_t *buf, size_t cap)
{
	ssize_t	n, off = 0;
	int	fd;

	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return (-1);
	while ((size_t)off < cap && (n = read(fd, buf + off, cap - off)) > 0)
		off += n;
	(void)close(fd);
	return (off);
}

/* Rebuild the stub's handoff payload for this ESP and credential. */
static int
rebuild(const char *esp, const char *user, const char *pass,
    uint8_t payload[KEYS_HANDOFF_LEN], int *have_home)
{
	struct keys_wrap	 kw;
	uint8_t			 wbuf[KEYS_WRAP_WIRE_LEN];
	uint8_t			 master[KEYS_MASTER_LEN];
	uint8_t			 screen[KEYS_SCREEN_HASH_LEN];
	uint8_t			 blob[KEYS_DISK_KEY_LEN + KEYS_BLOB_OVERHEAD];
	uint8_t			 hblob[KEYS_HOME_KEY_LEN + KEYS_BLOB_OVERHEAD];
	uint8_t			*disk, *home = NULL;
	char			 name[KEYS_BLOB_NAME_LEN + 1], path[4096];
	char			 hname[KEYS_BLOB_NAME_LEN + 1];
	size_t			 dlen, hlen;
	ssize_t			 n, hn;
	int			 rv = -1;

	*have_home = 0;

	(void)snprintf(path, sizeof(path), "%s/keys.wrap", esp);
	n = slurp(path, wbuf, sizeof(wbuf));
	if (n <= 0 || keys_deserialize(&kw, wbuf, (size_t)n) != 0)
		warnx("%s: not a keys.wrap", path);
	else if (keys_unwrap(&kw, user, pass, master) < 0)
		warnx("unlock failed");
	else if (keys_blob_name(master, KEYS_BLOB_DISK, NULL, name) != 0)
		warnx("disk key blob name");
	else if (snprintf(path, sizeof(path), "%s/%s", esp, name) < 0 ||
	    (n = slurp(path, blob, sizeof(blob))) <= 0 ||
	    keys_blob_open(master, name, blob, (size_t)n, &disk, &dlen) != 0 ||
	    dlen != KEYS_DISK_KEY_LEN)
		warnx("disk key blob failed");
	else if (keys_blob_name(master, KEYS_BLOB_HOME, NULL, hname) != 0)
		warnx("home key blob name");
	else {
		/*
		 * The home blob, when the world has one: missing is "no home";
		 * there and not opening is a failure, not "no home".
		 */
		hn = -1;
		if (snprintf(path, sizeof(path), "%s/%s", esp, hname) <
		    (int)sizeof(path))
			hn = slurp(path, hblob, sizeof(hblob));
		if (hn > 0 && (keys_blob_open(master, hname, hblob,
		    (size_t)hn, &home, &hlen) != 0 ||
		    hlen != KEYS_HOME_KEY_LEN))
			warnx("home key blob failed");
		else if (keys_screen_hash(master, pass, screen) != 0 ||
		    keys_handoff_build(master, screen, disk, home,
		    payload) != 0)
			warnx("screen hash or payload failed");
		else {
			*have_home = home != NULL;
			rv = 0;
		}
	}
	explicit_bzero(master, sizeof(master));
	explicit_bzero(screen, sizeof(screen));
	explicit_bzero(blob, sizeof(blob));
	explicit_bzero(hblob, sizeof(hblob));
	explicit_bzero(&kw, sizeof(kw));
	return (rv);
}

/* Every occurrence of the n bytes at needle in the len bytes at hay. */
static size_t
count(const uint8_t *hay, size_t len, const uint8_t *needle, size_t n,
    void (*hit)(const uint8_t *, size_t, size_t, const uint8_t *,
    struct counts *), const uint8_t *payload, struct counts *c)
{
	const uint8_t	*p = hay, *q;
	size_t		 k = 0;

	while ((size_t)(p - hay) + n <= len &&
	    (q = memmem(p, len - (size_t)(p - hay), needle, n)) != NULL) {
		k++;
		if (hit != NULL)
			hit(hay, len, (size_t)(q - hay), payload, c);
		p = q + 1;
	}
	return (k);
}

/* A master at off: is the screen hash next, and is it the whole payload? */
static void
master_hit(const uint8_t *hay, size_t len, size_t off, const uint8_t *pl,
    struct counts *c)
{
	if (off + KEYS_MASTER_LEN + KEYS_SCREEN_HASH_LEN <= len &&
	    memcmp(hay + off + KEYS_MASTER_LEN, pl + OFF_SCREEN,
	    KEYS_SCREEN_HASH_LEN) == 0)
		c->master_screen++;
	if (off >= OFF_MASTER && off - OFF_MASTER + KEYS_HANDOFF_LEN <= len &&
	    memcmp(hay + off - OFF_MASTER, pl, KEYS_HANDOFF_LEN) == 0)
		c->payload++;
}

/* A screen hash at off: is the disk key next? */
static void
screen_hit(const uint8_t *hay, size_t len, size_t off, const uint8_t *pl,
    struct counts *c)
{
	if (off + KEYS_SCREEN_HASH_LEN + KEYS_DISK_KEY_LEN <= len &&
	    memcmp(hay + off + KEYS_SCREEN_HASH_LEN, pl + OFF_DISK,
	    KEYS_DISK_KEY_LEN) == 0)
		c->screen_disk++;
}

/* A disk key at off: is the home key next (the payload's tail)? */
static void
disk_hit(const uint8_t *hay, size_t len, size_t off, const uint8_t *pl,
    struct counts *c)
{
	if (off + KEYS_DISK_KEY_LEN + KEYS_HOME_KEY_LEN <= len &&
	    memcmp(hay + off + KEYS_DISK_KEY_LEN, pl + OFF_HOME,
	    KEYS_HOME_KEY_LEN) == 0)
		c->disk_home++;
}

int
main(int argc, char *argv[])
{
	uint8_t		 payload[KEYS_HANDOFF_LEN];
	struct counts	 c;
	struct stat	 sb;
	const uint8_t	*dump;
	char		*pass;
	int		 fd, rv, have_home;

	if (argc != 4)
		errx(2, "usage: SWM_WPASS=... %s <espdir> <username> <dump>",
		    argv[0]);
	if ((pass = getenv("SWM_WPASS")) == NULL || pass[0] == '\0')
		errx(2, "SWM_WPASS must be set");
	rv = rebuild(argv[1], argv[2], pass, payload, &have_home);
	explicit_bzero(pass, strlen(pass));
	if (rv != 0) {
		explicit_bzero(payload, sizeof(payload));
		return (1);
	}
	if ((fd = open(argv[3], O_RDONLY | O_CLOEXEC)) < 0 ||
	    fstat(fd, &sb) != 0 || sb.st_size <= 0 ||
	    (dump = mmap(NULL, (size_t)sb.st_size, PROT_READ, MAP_PRIVATE,
	    fd, 0)) == MAP_FAILED) {
		warn("%s", argv[3]);
		explicit_bzero(payload, sizeof(payload));
		return (1);
	}
	(void)madvise((void *)dump, (size_t)sb.st_size, MADV_SEQUENTIAL);
	memset(&c, 0, sizeof(c));
	c.master = count(dump, (size_t)sb.st_size, payload + OFF_MASTER,
	    KEYS_MASTER_LEN, master_hit, payload, &c);
	c.screen = count(dump, (size_t)sb.st_size, payload + OFF_SCREEN,
	    KEYS_SCREEN_HASH_LEN, screen_hit, payload, &c);
	c.disk = count(dump, (size_t)sb.st_size, payload + OFF_DISK,
	    KEYS_DISK_KEY_LEN, have_home ? disk_hit : NULL, payload, &c);
	if (have_home)
		c.home = count(dump, (size_t)sb.st_size, payload + OFF_HOME,
		    KEYS_HOME_KEY_LEN, NULL, payload, &c);
	explicit_bzero(payload, sizeof(payload));
	(void)munmap((void *)dump, (size_t)sb.st_size);
	(void)close(fd);
	printf("payload %zu\nmaster+screen %zu\nscreen+disk %zu\n"
	    "disk+home %zu\nmaster %zu\nscreen %zu\ndisk %zu\n", c.payload,
	    c.master_screen, c.screen_disk, c.disk_home, c.master, c.screen,
	    c.disk);
	/* No home blob: nothing to count, and "-" is not a count of 0. */
	if (have_home)
		printf("home %zu\n", c.home);
	else
		printf("home -\n");
	return (0);
}
