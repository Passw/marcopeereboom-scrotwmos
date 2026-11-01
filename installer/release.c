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
 * swmtool release sign: a kernel signed as a release carries it, [sig ||
 * header || kernel] (lib/libkeys keys_image_sign), with a signify secret
 * key -- the release key for a dom0 kernel (dom0.signed, the handoff the
 * stub holds it to) and for the stub itself (swmstub.signed, no handoff:
 * what swmtool update-boot writes as the loader, never an image the stub
 * runs), the installer key for an installer kernel (installer.signed, no
 * handoff).  The header's version and date are the
 * caller's (release/VERSION, the commit's date in UTC seconds).  The
 * secret key's passphrase, when it has one, is read from stdin, echo off
 * on a terminal.
 *
 * The public key -p names must be the one this swmtool pins (RELEASE_KEY,
 * as the stub and swminstall pin it): the release key for -r, the
 * installer key for -i.  The secret key must be that key's, and the
 * signed image is verified under it before it is written.  The image is
 * written beside -o under a name of its own, then linked to -o, which
 * must not be there: an interrupted run leaves no -o behind, and nothing
 * is ever replaced.
 */

#include "installer/appliance.h"
#include "installer/install.h"
#include "installer/provision.h"
#include "lib/libsession/session.h"	/* session_writen */
#include "lib/libkeys/keys.h"

#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* What a signed kernel may be: the stub's blob holds it. */
#define RELEASE_PAYLOAD_MAX \
	(KEYS_BOOT_BLOB_MAX - KEYS_BLOB_OVERHEAD - KEYS_IMAGE_PREFIX_LEN)
/* Room for libkeys' reason a key file is refused. */
#define RELEASE_WHY_MAX		256

static void
release_usage(void)
{
	fprintf(stderr, "usage: swmtool release sign {-r | -b | -i} -s key.sec "
	    "-p key.pub\n"
	    "                            -v version -d date -o out kernel\n"
	    "       -d is the date in UTC seconds; out must not exist\n");
}

/* A whole number up to max, digits only; -1 if s is not one. */
static int
release_num(const char *s, unsigned long long max, unsigned long long *n)
{
	char	*end;

	if (*s < '0' || *s > '9')
		return (-1);
	errno = 0;
	*n = strtoull(s, &end, 10);
	return (*end != '\0' || errno != 0 || *n > max ? -1 : 0);
}

/* The secret key at path, asking for its passphrase when it has one. */
static int
release_seckey(const char *path, uint8_t sk[KEYS_SIGN_SK_LEN])
{
	char	 why[RELEASE_WHY_MAX];
	char	*prompt, *pass;
	int	 rv;

	rv = keys_signify_seckey(path, NULL, sk, why, sizeof(why));
	if (rv == -2) {
		/* Unbuffered: no copy of the passphrase left in stdio's. */
		(void)setvbuf(stdin, NULL, _IONBF, 0);
		if (asprintf(&prompt, "passphrase for %s", path) < 0) {
			warn("asprintf");
			return (-1);
		}
		pass = ask_secret(prompt);
		free(prompt);
		if (pass == NULL) {
			warnx("%s: no passphrase", path);
			return (-1);
		}
		rv = keys_signify_seckey(path, pass, sk, why, sizeof(why));
		explicit_bzero(pass, strlen(pass));
		free(pass);
	}
	if (rv != 0)
		warnx("%s", why);
	return (rv == 0 ? 0 : -1);
}

/*
 * len bytes of buf to path, which must not be there: written to a name of
 * its own beside it, synced, then linked to path, which never replaces.
 * 0, or -1 said, nothing left behind.
 */
static int
release_write(const char *path, const uint8_t *buf, size_t len)
{
	char	*tmp;
	int	 fd, rc = -1;

	if (asprintf(&tmp, "%s.XXXXXX", path) < 0) {
		warn("asprintf");
		return (-1);
	}
	if ((fd = mkstemp(tmp)) < 0) {
		warn("%s", tmp);
		free(tmp);
		return (-1);
	}
	if (fchmod(fd, 0644) != 0 || session_writen(fd, buf, len, NULL) != 0 ||
	    fsync(fd) != 0)
		warn("%s", tmp);
	else if (link(tmp, path) != 0)
		warn("%s", path);
	else
		rc = 0;
	(void)close(fd);
	(void)unlink(tmp);
	free(tmp);
	return (rc);
}

static int
release_sign(int argc, char **argv)
{
	struct keys_image_hdr	 m, h;
	unsigned long long	 date;
	uint32_t		 ver;
	uint8_t			 sk[KEYS_SIGN_SK_LEN];
	uint8_t			 pk[KEYS_SIGN_PK_LEN];
	const uint8_t		*pinned;
	uint8_t			*img = NULL, *out = NULL;
	size_t			 imglen, outlen;
	const char		*sec = NULL, *pub = NULL, *dst = NULL;
	const char		*v = NULL, *d = NULL, **slot;
	char			 why[RELEASE_WHY_MAX];
	int			 ch, kind = 0, test, rc = 1;

	memset(sk, 0, sizeof(sk));
	optind = 1;
	while ((ch = getopt(argc, argv, "rbis:p:v:d:o:")) != -1) {
		switch (ch) {
		case 'r':
		case 'b':
		case 'i':
			if (kind != 0)
				goto usage;
			kind = ch;
			continue;
		case 's':
			slot = &sec;
			break;
		case 'p':
			slot = &pub;
			break;
		case 'v':
			slot = &v;
			break;
		case 'd':
			slot = &d;
			break;
		case 'o':
			slot = &dst;
			break;
		default:
			goto usage;
		}
		/* Each option once. */
		if (*slot != NULL)
			goto usage;
		*slot = optarg;
	}
	if (optind != argc - 1 || kind == 0 || sec == NULL || pub == NULL ||
	    v == NULL || d == NULL || dst == NULL)
		goto usage;
	if (keys_image_version(v, &ver) != 0 ||
	    release_num(d, UINT64_MAX, &date) != 0) {
		warnx("-v: a whole number or a.b.c (release/VERSION); -d: a "
		    "whole number, the date in UTC seconds");
		return (2);
	}

	pinned = kind != 'i' ? appliance_release_key(&test) :
	    appliance_installer_key();
	if (pinned == NULL)
		return (1);
	if (keys_signify_pubkey(pub, pk, why, sizeof(why)) != 0) {
		warnx("%s", why);
		return (1);
	}
	if (memcmp(pk, pinned, KEYS_SIGN_PK_LEN) != 0) {
		warnx("%s is not the %s key this swmtool pins (RELEASE_KEY)",
		    pub, kind != 'i' ? "release" : "installer");
		return (1);
	}
	if (release_seckey(sec, sk) != 0)
		goto out;
	if (memcmp(sk + KEYS_SIGN_SK_LEN - KEYS_SIGN_PK_LEN, pk,
	    KEYS_SIGN_PK_LEN) != 0) {
		warnx("%s is not the secret key of %s", sec, pub);
		goto out;
	}
	if ((img = provision_read(AT_FDCWD, argv[optind], argv[optind],
	    1, RELEASE_PAYLOAD_MAX, &imglen)) == NULL)
		goto out;
	/* A stub trusting another key would boot none of this release's. */
	if (kind == 'b' &&
	    memmem(img, imglen, pinned, KEYS_SIGN_PK_LEN) == NULL) {
		warnx("%s does not pin %s", argv[optind], pub);
		goto out;
	}
	if ((out = malloc(imglen + KEYS_IMAGE_PREFIX_LEN)) == NULL) {
		warn("malloc");
		goto out;
	}
	memset(&m, 0, sizeof(m));
	m.arch = KEYS_IMAGE_ARCH;
	m.handoff = kind == 'r' ? KEYS_HANDOFF_VERSION : KEYS_IMAGE_NO_HANDOFF;
	m.version = ver;
	m.date = date;
	if ((outlen = keys_image_sign(sk, &m, img, imglen, out,
	    imglen + KEYS_IMAGE_PREFIX_LEN)) == 0) {
		warnx("%s: could not sign", argv[optind]);
		goto out;
	}
	/* What the loader will hold it to, before anything is written. */
	if (keys_image_verify(pinned, out, outlen, &h) != 0 ||
	    h.arch != m.arch || h.handoff != m.handoff ||
	    h.version != m.version || h.date != m.date) {
		warnx("%s: the signed image does not verify under the pinned "
		    "key", argv[optind]);
		goto out;
	}
	if (release_write(dst, out, outlen) != 0)
		goto out;
	printf("%s: %s, version " KEYS_IMAGE_VERSION_FMT ", signed by %s\n",
	    dst, kind == 'r' ? "a dom0 kernel" : kind == 'b' ? "the boot stub" :
	    "an installer kernel",
	    KEYS_IMAGE_VERSION_ARGS(ver), pub);
	if (appliance_not_release())
		printf("%s: the key is not a release's (not-a-release)\n",
		    dst);
	rc = 0;
out:
	explicit_bzero(sk, sizeof(sk));
	free(img);
	free(out);
	return (rc);
usage:
	release_usage();
	return (2);
}

int
cmd_release(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "sign") == 0)
		return (release_sign(argc - 1, argv + 1));
	release_usage();
	return (2);
}
