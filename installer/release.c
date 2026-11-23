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
#include "lib/libsession/session.h"	/* write_exact */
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
	    "       swmtool release verify {-r | -b | -i} -v version -d date "
	    "-m kernel signed\n"
	    "       -d is date in UTC seconds; out must not exist\n");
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
		if (asprintf(&prompt, "Passphrase for %s? (will not echo)",
		    path) < 0) {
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
	if (fchmod(fd, 0644) != 0 || write_exact(fd, buf, len, NULL) != 0 ||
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

/* One release sign or release verify, as its options give it. */
struct release_req {
	int			 kind;		/* r, b or i */
	const char		*sec, *pub, *dst, *kernel, *v, *d;
	const char		*arg;		/* the operand */
	uint32_t		 ver;
	unsigned long long	 date;
	uint32_t		 handoff;	/* the kind's */
	const uint8_t		*pinned;	/* the kind's key, as pinned */
};

/*
 * argv into r: a kind (-r, -b or -i) and each option of opts once, every
 * one of them given, and one operand; the version and the date read, the
 * kind's handoff and the key this swmtool pins for it.  0; 2 a misuse,
 * said; 1 no key pinned.
 */
static int
release_req(int argc, char **argv, const char *opts, struct release_req *r)
{
	const char	**slot;
	const char	 *o;
	int		  ch, test;

	memset(r, 0, sizeof(*r));
	optind = 1;
	while ((ch = getopt(argc, argv, opts)) != -1) {
		switch (ch) {
		case 'r':
		case 'b':
		case 'i':
			if (r->kind != 0)
				goto usage;
			r->kind = ch;
			continue;
		case 's':
			slot = &r->sec;
			break;
		case 'p':
			slot = &r->pub;
			break;
		case 'o':
			slot = &r->dst;
			break;
		case 'm':
			slot = &r->kernel;
			break;
		case 'v':
			slot = &r->v;
			break;
		case 'd':
			slot = &r->d;
			break;
		default:
			goto usage;
		}
		if (*slot != NULL)
			goto usage;
		*slot = optarg;
	}
	if (optind != argc - 1 || r->kind == 0)
		goto usage;
	for (o = opts; *o != '\0'; o++)
		if (o[1] == ':' && ((*o == 's' && r->sec == NULL) ||
		    (*o == 'p' && r->pub == NULL) ||
		    (*o == 'o' && r->dst == NULL) ||
		    (*o == 'm' && r->kernel == NULL) ||
		    (*o == 'v' && r->v == NULL) || (*o == 'd' && r->d == NULL)))
			goto usage;
	r->arg = argv[optind];
	if (keys_image_version(r->v, &r->ver) != 0 ||
	    release_num(r->d, UINT64_MAX, &r->date) != 0) {
		warnx("-v: whole number or.b.c (release/VERSION); -d: "
		    "whole number, date in UTC seconds");
		return (2);
	}
	r->handoff = r->kind == 'r' ? KEYS_HANDOFF_VERSION :
	    KEYS_IMAGE_NO_HANDOFF;
	r->pinned = r->kind != 'i' ? appliance_release_key(&test) :
	    appliance_installer_key();
	return (r->pinned != NULL ? 0 : 1);
usage:
	release_usage();
	return (2);
}

/* A stub (-b) trusting another key would boot none of the release's. */
static int
release_pins(const struct release_req *r, const uint8_t *img, size_t len,
    const char *what)
{
	if (r->kind == 'b' &&
	    memmem(img, len, r->pinned, KEYS_SIGN_PK_LEN) == NULL) {
		warnx("%s does not pin the release key", what);
		return (-1);
	}
	return (0);
}

/*
 * The signed image (len bytes) as the loader holds it: the pinned key's
 * signature, the kind's handoff, the version and the date asked for.
 * 0, or -1 said.
 */
static int
release_accept(const struct release_req *r, const uint8_t *img, size_t len,
    const char *what)
{
	struct keys_image_hdr	h;

	if (keys_image_accept(r->pinned, img, len, r->handoff, &h) != 0 ||
	    h.version != r->ver || h.date != r->date) {
		warnx("%s: does not verify under the pinned %s key, version "
		    "%s, date %s", what, r->kind != 'i' ? "release" :
		    "installer", r->v, r->d);
		return (-1);
	}
	return (0);
}

static int
release_sign(int argc, char **argv)
{
	struct release_req	 r;
	struct keys_image_hdr	 m;
	uint8_t			 sk[KEYS_SIGN_SK_LEN];
	uint8_t			 pk[KEYS_SIGN_PK_LEN];
	uint8_t			*img = NULL, *out = NULL;
	size_t			 imglen, outlen;
	char			 why[RELEASE_WHY_MAX];
	int			 rc;

	if ((rc = release_req(argc, argv, "rbis:p:v:d:o:", &r)) != 0)
		return (rc);
	rc = 1;
	memset(sk, 0, sizeof(sk));
	if (keys_signify_pubkey(r.pub, pk, why, sizeof(why)) != 0) {
		warnx("%s", why);
		return (1);
	}
	if (memcmp(pk, r.pinned, KEYS_SIGN_PK_LEN) != 0) {
		warnx("%s: not pinned %s key (RELEASE_KEY)",
		    r.pub, r.kind != 'i' ? "release" : "installer");
		return (1);
	}
	if (release_seckey(r.sec, sk) != 0)
		goto out;
	if (memcmp(sk + KEYS_SIGN_SK_LEN - KEYS_SIGN_PK_LEN, pk,
	    KEYS_SIGN_PK_LEN) != 0) {
		warnx("%s is not secret key of %s", r.sec, r.pub);
		goto out;
	}
	if ((img = provision_read(AT_FDCWD, r.arg, r.arg, 1,
	    RELEASE_PAYLOAD_MAX, &imglen)) == NULL ||
	    release_pins(&r, img, imglen, r.arg) != 0)
		goto out;
	if ((out = malloc(imglen + KEYS_IMAGE_PREFIX_LEN)) == NULL) {
		warn("malloc");
		goto out;
	}
	memset(&m, 0, sizeof(m));
	m.arch = KEYS_IMAGE_ARCH;
	m.handoff = r.handoff;
	m.version = r.ver;
	m.date = r.date;
	if ((outlen = keys_image_sign(sk, &m, img, imglen, out,
	    imglen + KEYS_IMAGE_PREFIX_LEN)) == 0) {
		warnx("%s: could not sign", r.arg);
		goto out;
	}
	/* What the loader will hold it to, before anything is written. */
	if (release_accept(&r, out, outlen, r.arg) != 0 ||
	    release_write(r.dst, out, outlen) != 0)
		goto out;
	printf("%s: %s, version " KEYS_IMAGE_VERSION_FMT ", signed by %s\n",
	    r.dst, r.kind == 'r' ? "dom0 kernel" : r.kind == 'b' ?
	    "boot stub" : "installer kernel", KEYS_IMAGE_VERSION_ARGS(r.ver),
	    r.pub);
	if (appliance_not_release())
		printf("%s: key is not release's (not-a-release)\n", r.dst);
	rc = 0;
out:
	explicit_bzero(sk, sizeof(sk));
	free(img);
	free(out);
	return (rc);
}

/*
 * swmtool release verify: the image a signer sent back, held to what
 * release sign makes of the kernel (-m): the kernel after the header byte
 * for byte, then release sign's own checks.  0, or 1 said.
 */
static int
release_verify(int argc, char **argv)
{
	struct release_req	 r;
	uint8_t			*img = NULL, *sig = NULL;
	size_t			 imglen, siglen;
	int			 rc;

	if ((rc = release_req(argc, argv, "rbiv:d:m:", &r)) != 0)
		return (rc);
	rc = 1;
	if ((img = provision_read(AT_FDCWD, r.kernel, r.kernel, 1,
	    RELEASE_PAYLOAD_MAX, &imglen)) == NULL ||
	    (sig = provision_read(AT_FDCWD, r.arg, r.arg,
	    KEYS_IMAGE_PREFIX_LEN + 1, RELEASE_PAYLOAD_MAX +
	    KEYS_IMAGE_PREFIX_LEN, &siglen)) == NULL)
		goto out;
	if (siglen != imglen + KEYS_IMAGE_PREFIX_LEN ||
	    memcmp(sig + KEYS_IMAGE_PREFIX_LEN, img, imglen) != 0) {
		warnx("%s: not %s signed: another image", r.arg, r.kernel);
		goto out;
	}
	if (release_pins(&r, img, imglen, r.kernel) != 0 ||
	    release_accept(&r, sig, siglen, r.arg) != 0)
		goto out;
	rc = 0;
out:
	free(img);
	free(sig);
	return (rc);
}

int
cmd_release(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "sign") == 0)
		return (release_sign(argc - 1, argv + 1));
	if (argc >= 2 && strcmp(argv[1], "verify") == 0)
		return (release_verify(argc - 1, argv + 1));
	release_usage();
	return (2);
}
