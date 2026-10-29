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
 * keys_open_disk: recover the swmdata disk key from an ESP the way the stub
 * does -- unwrap the world's master from keys.wrap with its credential, then
 * open that world's sealed disk-key blob -- and write the 64-byte key to a
 * new 0600 file.  TEST/DEBUG only: it lets a host open a test stick's
 * swmdata (read-boot-log.sh).  With <home.key> it also opens the world's
 * sealed home-key blob and writes that key, so the host can open the home
 * image too.  The password comes from SWM_WPASS (never argv); every secret
 * is wiped before exit.
 *
 * With -c it opens the slot's sealed world config instead and writes its
 * dom0.conf: the names of the images the slot opens, random since
 * they are made, so a verifier learns them here.
 *
 * With -k it writes the key of the world's kernel store, keys_data_key of
 * the name its master gives it (KEYS_BLOB_KERNELS), and that name, a
 * line: the host can then open the store in swmdata's image store.
 * With -C it seals the slot's world config again with its dom0.conf
 * taken from <in.conf>, every other field as it was: a test's setting
 * changed on an installed disk (test_travel's allow_hotplug off).
 *
 * With -s it opens the world's sealed share blob in swmdata's image store
 * (<imagesdir>, swmdata mounted), the monitor's way (monitor_keys_share),
 * and writes the share image's key and its name: the host can then open
 * the share to put a test's files in it.
 *
 * With -p it lists the points of the session <session> in <imagesdir>
 * (doc/design-libtt.md), as swmtool points does: its directory
 * tt/<keys_tt_dir>, points_list there.  A line each, newest first, its
 * hour and its path beneath <imagesdir>, so a verifier can open one with
 * the home key.
 *
 * usage: SWM_WPASS=... keys_open_disk <espdir> <username> <out.key> [home.key]
 *        SWM_WPASS=... keys_open_disk -c <espdir> <username> <out.conf>
 *        SWM_WPASS=... keys_open_disk -k <espdir> <username> <out.key>
 *            <out.name>
 *        SWM_WPASS=... keys_open_disk -C <espdir> <username> <in.conf>
 *        SWM_WPASS=... keys_open_disk -s <espdir> <username> <imagesdir>
 *            <out.key> <out.label>
 *        SWM_WPASS=... keys_open_disk -p <espdir> <username> <imagesdir>
 *            <session>
 */

#include <err.h>
#include <limits.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lib/libkeys/keys.h"
#include "lib/libsession/mon_points.h"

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

/*
 * -c: open the slot's sealed world config under master, the stub's way,
 * and write its dom0.conf to out, a new 0600 file: the names of the images
 * the slot opens, which a verifier cannot know otherwise (they are random).
 * 0, or 1.
 */
static int
conf_out(const uint8_t master[KEYS_MASTER_LEN], const char *esp,
    const char *user, const char *out)
{
	static uint8_t		 blob[KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD];
	struct keys_config	 c;
	uint8_t			*pt;
	size_t			 len;
	char			 name[KEYS_BLOB_NAME_LEN + 1], path[4096];
	ssize_t			 n;
	int			 fd, rc = 1;

	if (keys_blob_name(master, KEYS_BLOB_CONFIG, user, name) != 0) {
		warnx("config blob name");
		return (1);
	}
	(void)snprintf(path, sizeof(path), "%s/%s", esp, name);
	n = slurp(path, blob, sizeof(blob));
	if (n <= 0 || keys_blob_open(master, name, blob, (size_t)n, &pt,
	    &len) != 0 || keys_config_parse(pt, len, &c) != 0) {
		warnx("config blob failed");
		goto out;
	}
	fd = open(out, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
	if (fd < 0 || write(fd, c.f[KEYS_CONFIG_CONF],
	    c.len[KEYS_CONFIG_CONF]) != (ssize_t)c.len[KEYS_CONFIG_CONF]) {
		warn("%s", out);
		if (fd >= 0)
			(void)close(fd);
		goto out;
	}
	(void)close(fd);
	rc = 0;
out:
	explicit_bzero(blob, sizeof(blob));
	return (rc);
}

/*
 * -C: the slot's sealed world config opened under master, its dom0.conf
 * replaced by in's bytes, built and sealed again under the same name, and
 * written over the old by a new file and a rename.  0, or 1.
 */
static int
conf_in(const uint8_t master[KEYS_MASTER_LEN], const char *esp,
    const char *user, const char *in)
{
	static uint8_t		 blob[KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD];
	static uint8_t		 pt2[KEYS_CONFIG_MAX], conf[KEYS_CONFIG_MAX];
	static uint8_t		 env[KEYS_CONFIG_MAX + KEYS_BLOB_OVERHEAD];
	struct keys_config	 c;
	uint8_t			*pt;
	size_t			 len, n2, e;
	char			 name[KEYS_BLOB_NAME_LEN + 1], path[4096];
	char			 tmp[4096 + 8];
	ssize_t			 n, cn;
	int			 fd, rc = 1;

	if (keys_blob_name(master, KEYS_BLOB_CONFIG, user, name) != 0) {
		warnx("config blob name");
		return (1);
	}
	(void)snprintf(path, sizeof(path), "%s/%s", esp, name);
	(void)snprintf(tmp, sizeof(tmp), "%s.new", path);
	n = slurp(path, blob, sizeof(blob));
	if (n <= 0 || keys_blob_open(master, name, blob, (size_t)n, &pt,
	    &len) != 0 || keys_config_parse(pt, len, &c) != 0) {
		warnx("config blob failed");
		goto out;
	}
	if ((cn = slurp(in, conf, sizeof(conf))) <= 0 ||
	    (size_t)cn >= sizeof(conf)) {
		warnx("%s: no dom0.conf", in);
		goto out;
	}
	c.f[KEYS_CONFIG_CONF] = conf;
	c.len[KEYS_CONFIG_CONF] = (size_t)cn;
	if ((n2 = keys_config_build(&c, pt2, sizeof(pt2))) == 0 ||
	    (e = keys_blob_seal(master, name, pt2, n2, env,
	    sizeof(env))) == 0) {
		warnx("the config not built or sealed");
		goto out;
	}
	fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
	if (fd < 0 || write(fd, env, e) != (ssize_t)e || fsync(fd) != 0) {
		warn("%s", tmp);
		if (fd >= 0)
			(void)close(fd);
		(void)unlink(tmp);
		goto out;
	}
	(void)close(fd);
	if (rename(tmp, path) != 0) {
		warn("%s", path);
		(void)unlink(tmp);
		goto out;
	}
	rc = 0;
out:
	explicit_bzero(blob, sizeof(blob));
	explicit_bzero(pt2, sizeof(pt2));
	explicit_bzero(conf, sizeof(conf));
	return (rc);
}

/* Write len bytes of buf to out, a new 0600 file.  0, or 1. */
static int
put(const char *out, const void *buf, size_t len)
{
	int	fd;

	fd = open(out, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
	if (fd < 0 || write(fd, buf, len) != (ssize_t)len) {
		warn("%s", out);
		if (fd >= 0)
			(void)close(fd);
		return (1);
	}
	(void)close(fd);
	return (0);
}

/*
 * -s: open the world's sealed share blob in the image store under master,
 * as monitor_keys_share does, and write the share image's key to key and
 * its name, a line, to label.  0, or 1 (none, or the blob does not open).
 */
static int
share_out(const uint8_t master[KEYS_MASTER_LEN], const char *images,
    const char *keyout, const char *labelout)
{
	uint8_t	 blob[KEYS_BLOB_OVERHEAD + KEYS_SHARE_BLOB_LEN + 1], *pt;
	char	 name[KEYS_BLOB_NAME_LEN + 1], path[4096];
	char	 label[KEYS_SHARE_BLOB_LEN - KEYS_SHARE_KEY_LEN + 2];
	size_t	 len, n;
	ssize_t	 r;
	int	 rc = 1;

	if (keys_blob_name(master, KEYS_BLOB_SHARE, NULL, name) != 0) {
		warnx("share blob name");
		return (1);
	}
	(void)snprintf(path, sizeof(path), "%s/%s", images, name);
	r = slurp(path, blob, sizeof(blob));
	if (r <= 0 || keys_blob_open(master, name, blob, (size_t)r, &pt,
	    &len) != 0 || len != KEYS_SHARE_BLOB_LEN) {
		warnx("share blob failed (no share for this world?)");
		goto out;
	}
	n = strnlen((char *)pt + KEYS_SHARE_KEY_LEN,
	    KEYS_SHARE_BLOB_LEN - KEYS_SHARE_KEY_LEN);
	if (n == 0 || memchr(pt + KEYS_SHARE_KEY_LEN, '/', n) != NULL) {
		warnx("the world shares nothing");
		goto out;
	}
	memcpy(label, pt + KEYS_SHARE_KEY_LEN, n);
	label[n++] = '\n';
	rc = put(keyout, pt, KEYS_SHARE_KEY_LEN) ||
	    put(labelout, label, n);
out:
	explicit_bzero(blob, sizeof(blob));
	return (rc);
}

/*
 * -k: the world's kernel store, named and keyed by master as the
 * provisioner makes it: its key to keyout, its name, a line, to nameout.
 * 0, or 1.
 */
static int
kernels_out(const uint8_t master[KEYS_MASTER_LEN], const char *keyout,
    const char *nameout)
{
	uint8_t	key[KEYS_DATA_KEY_LEN];
	char	name[KEYS_BLOB_NAME_LEN + 2];
	int	rc;

	if (keys_blob_name(master, KEYS_BLOB_KERNELS, NULL, name) != 0 ||
	    keys_data_key(master, name, key) != 0) {
		warnx("kernel store name or key");
		return (1);
	}
	(void)strlcat(name, "\n", sizeof(name));
	rc = put(keyout, key, sizeof(key)) || put(nameout, name, strlen(name));
	explicit_bzero(key, sizeof(key));
	return (rc);
}

/* -p: the points of session in images under master.  0, or 1. */
static int
points_out(const uint8_t master[KEYS_MASTER_LEN], const char *images,
    const char *session)
{
	static struct points_found	 f[POINTS_MAX];
	char				 h[POINTS_HOUR_LEN + 1];
	char				 d[POINTS_DIR_MAX + 1], p[PATH_MAX];
	long				 n, i;
	int				 dfd;

	if (keys_tt_dir(master, session, d) != 0 || snprintf(p, sizeof(p),
	    "%s/%s/%s", images, POINTS_STORE_DIR, d) >= (int)sizeof(p) ||
	    (dfd = open(p, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
		warnx("%s: no directory of session %s", images, session);
		return (1);
	}
	n = points_list(dfd, points_top(time(NULL)), f, POINTS_MAX);
	(void)close(dfd);
	if (n < 0) {
		warnx("%s: its points not listed", p);
		return (1);
	}
	for (i = 0; i < n; i++)
		if (points_hour(f[i].hour, h) == 0)
			printf("%s %s/%s/%s\n", h, POINTS_STORE_DIR, d,
			    f[i].name);
	return (0);
}

static void __attribute__((noreturn))
usage(void)
{
	errx(2, "usage: SWM_WPASS=... keys_open_disk <espdir> <username> "
	    "<out.key> [home.key]\n"
	    "       SWM_WPASS=... keys_open_disk -c <espdir> <username> "
	    "<out.conf>" "\n"
	    "       SWM_WPASS=... keys_open_disk -k <espdir> <username> "
	    "<out.key> <out.name>\n"
	    "       SWM_WPASS=... keys_open_disk -C <espdir> <username> "
	    "<in.conf>" "\n"
	    "       SWM_WPASS=... keys_open_disk -s <espdir> <username> "
	    "<imagesdir> <out.key> <out.label>\n"
	    "       SWM_WPASS=... keys_open_disk -p <espdir> <username> "
	    "<imagesdir> <session>");
}

int
main(int argc, char *argv[])
{
	struct keys_wrap	 kw;
	uint8_t			 wbuf[KEYS_WRAP_WIRE_LEN];
	uint8_t			 master[KEYS_MASTER_LEN];
	uint8_t			 blob[KEYS_DISK_KEY_LEN + KEYS_BLOB_OVERHEAD];
	uint8_t			*key;
	char			 name[KEYS_BLOB_NAME_LEN + 1], path[4096];
	char			*pass;
	size_t			 klen;
	ssize_t			 n;
	int			 fd, rc = 1, conf = 0, share = 0, kern = 0, pts = 0;
	int			 cin = 0, ch;

	while ((ch = getopt(argc, argv, "cCkps")) != -1)
		switch (ch) {
		case 'c':
			conf = 1;
			break;
		case 'k':
			kern = 1;
			break;
		case 'C':
			cin = 1;
			break;
		case 's':
			share = 1;
			break;
		case 'p':
			pts = 1;
			break;
		default:
			usage();
		}
	argc -= optind;
	argv += optind;
	if (conf + cin + share + kern + pts > 1)
		usage();
	if (share ? argc != 5 : kern || pts ? argc != 4 :
	    argc != 3 && (conf || cin || argc != 4))
		usage();
	if ((pass = getenv("SWM_WPASS")) == NULL || pass[0] == '\0')
		errx(2, "SWM_WPASS must be set");

	(void)snprintf(path, sizeof(path), "%s/keys.wrap", argv[0]);
	n = slurp(path, wbuf, sizeof(wbuf));
	if (n <= 0 || keys_deserialize(&kw, wbuf, (size_t)n) != 0)
		errx(1, "%s: not a keys.wrap", path);
	if (keys_unwrap(&kw, argv[1], pass, master) < 0) {
		warnx("unlock failed");
		goto out;
	}
	if (conf) {
		rc = conf_out(master, argv[0], argv[1], argv[2]);
		goto out;
	}
	if (cin) {
		rc = conf_in(master, argv[0], argv[1], argv[2]);
		goto out;
	}
	if (share) {
		rc = share_out(master, argv[2], argv[3], argv[4]);
		goto out;
	}
	if (kern) {
		rc = kernels_out(master, argv[2], argv[3]);
		goto out;
	}
	if (pts) {
		rc = points_out(master, argv[2], argv[3]);
		goto out;
	}
	if (keys_blob_name(master, KEYS_BLOB_DISK, NULL, name) != 0) {
		warnx("disk key blob name");
		goto out;
	}
	(void)snprintf(path, sizeof(path), "%s/%s", argv[0], name);
	n = slurp(path, blob, sizeof(blob));
	if (n <= 0 || keys_blob_open(master, name, blob, (size_t)n, &key,
	    &klen) != 0 || klen != KEYS_DISK_KEY_LEN) {
		warnx("disk key blob failed");
		goto out;
	}
	fd = open(argv[2], O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
	if (fd < 0 || write(fd, key, klen) != (ssize_t)klen) {
		warn("%s", argv[2]);
		if (fd >= 0)
			(void)close(fd);
		goto out;
	}
	(void)close(fd);
	explicit_bzero(blob, sizeof(blob));
	if (argc == 4) {
		if (keys_blob_name(master, KEYS_BLOB_HOME, NULL, name) != 0) {
			warnx("home key blob name");
			goto out;
		}
		(void)snprintf(path, sizeof(path), "%s/%s", argv[0], name);
		n = slurp(path, blob, sizeof(blob));
		if (n <= 0 || keys_blob_open(master, name, blob, (size_t)n,
		    &key, &klen) != 0 || klen != KEYS_HOME_KEY_LEN) {
			warnx("home key blob failed (no home for this world?)");
			goto out;
		}
		fd = open(argv[3], O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
		    0600);
		if (fd < 0 || write(fd, key, klen) != (ssize_t)klen) {
			warn("%s", argv[3]);
			if (fd >= 0)
				(void)close(fd);
			goto out;
		}
		(void)close(fd);
	}
	rc = 0;
out:
	explicit_bzero(master, sizeof(master));
	explicit_bzero(blob, sizeof(blob));
	explicit_bzero(&kw, sizeof(kw));
	explicit_bzero(pass, strlen(pass));
	return (rc);
}
