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
 * test_tpm2 -- lib/libtpm, the TPM 2.0 commands byol's TPM boot uses.
 *
 * Without a TPM: extend's and PolicyPCR's known answers (computed apart,
 * from the spec's formulas, with Python's hashlib), and the sealed
 * file's round trip and its refusals.
 *
 * With one, named by TPM2_DEV (a resource-managed device, /dev/tpmrm0,
 * whose handles are this process's alone, or the unix socket of an
 * swtpm of the test's own, tpm2_swtpm.sh): every PCR read, in the TPM's
 * chunks of 8; a secret sealed to PCR 7 and 8 as they are now, through
 * its file, unsealed, and its bytes on no command or response; a file
 * from before the salt, unpinned, unsealed; sealed to a PCR 8 it does
 * not hold, refused; a sealed object with a byte changed, refused; a
 * pinned storage key not the TPM's, refused; no random bytes, nothing
 * sealed or unsealed; and after each, no transient object and no
 * session left.  It extends no PCR and writes no NV: nothing it does
 * outlives the process.
 */

#include "lib/libkeys/keys.h"
#include "lib/libtpm/tpm2.h"
#include "tally.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include <err.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WATCHDOG_S	60
#define PCR_SET		((1U << 7) | (1U << 8))
#define TPM_ASSERTS	23	/* with_tpm()'s, skipped with no TPM */

static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

static void
hex(const char *s, uint8_t *out, size_t n)
{
	size_t		i;
	unsigned int	v;

	for (i = 0; i < n; i++) {
		if (sscanf(s + 2 * i, "%2x", &v) != 1)
			errx(1, "hex");
		out[i] = (uint8_t)v;
	}
}

/* What the bus must never carry: the secret's bytes, set by the test. */
static const uint8_t	*watch;
static size_t		 watchlen;
static int		 seen;
/* An Unseal's response with a byte of its outData changed, when set. */
static int		 tamper;

static int
has(const uint8_t *b, size_t n)
{
	size_t	i;

	for (i = 0; watch != NULL && i + watchlen <= n; i++)
		if (memcmp(b + i, watch, watchlen) == 0)
			return (1);
	return (0);
}

static int
xfer_fd(void *arg, const uint8_t *cmd, size_t clen, uint8_t *rsp,
    size_t *rlen)
{
	int	fd = *(int *)arg;
	ssize_t	n;

	if (has(cmd, clen))
		seen = 1;
	if (write(fd, cmd, clen) != (ssize_t)clen)
		return (-1);
	if ((n = read(fd, rsp, *rlen)) <= 0)
		return (-1);
	*rlen = (size_t)n;
	if (has(rsp, *rlen))
		seen = 1;
	/* Unseal (0x15e), answered: header, parameterSize, then outData. */
	if (tamper && clen >= 10 && cmd[8] == 0x01 && cmd[9] == 0x5e &&
	    *rlen > 16 && rsp[9] == 0)
		rsp[16] ^= 1;
	return (0);
}

/* An rng with nothing to give. */
static int
rng_none(void *b, size_t n)
{
	(void)b;
	(void)n;
	return (-1);
}

static void
offline(void)
{
	static uint8_t		vals[TPM2_PCRS][TPM2_DIGEST_LEN];
	struct tpm2_sealed	s, d;
	uint8_t			pcr[TPM2_DIGEST_LEN], want[TPM2_DIGEST_LEN];
	uint8_t			want2[40];
	uint8_t			buf[TPM2_SEALED_MAX + 1];
	size_t			len;

	/* SHA-256 of 64 zero bytes. */
	memset(pcr, 0, sizeof(pcr));
	tpm2_extend(pcr, pcr);
	hex("f5a5fd42d16a20302798ef6ed309979b43003d2320d9f0e8ea9831a92759fb4b",
	    want, sizeof(want));
	tally_check(memcmp(pcr, want, sizeof(want)) == 0,
	    "extend: zero by zero is SHA-256 of 64 zero bytes");

	/*
	 * KDFa and KDFe, Part 1's formulas, computed apart with Python's
	 * hmac and hashlib: two blocks cut to 40 bytes; a key longer than
	 * HMAC's block, hashed first; KDFe's one block.
	 */
	{
		uint8_t	key[70], u[32], v[32], z[32], out[40];
		size_t	i;

		for (i = 0; i < 32; i++)
			key[i] = (uint8_t)i;
		memset(u, 0xaa, 16);
		memset(v, 0xbb, 16);
		tpm2_kdfa(key, 32, "ATH", u, 16, v, 16, out, 40);
		hex("f1f1d2068e2995307dc66156fb1419533c160f789d07d4bfa4c2ed"
		    "78362b3e42b7e0bf4f53cee46e", want2, 40);
		tally_check(memcmp(out, want2, 40) == 0,
		    "kdfa: two blocks, 40 bytes, as computed apart");
		memset(key, 0x0b, sizeof(key));
		memset(u, 0xcc, sizeof(u));
		tpm2_kdfa(key, sizeof(key), "XOR", u, sizeof(u), v, 0, out, 5);
		hex("2632fa1b66", want2, 5);
		tally_check(memcmp(out, want2, 5) == 0,
		    "kdfa: a 70-byte key, hashed first, as computed apart");
		memset(z, 0x11, sizeof(z));
		memset(u, 0x22, sizeof(u));
		memset(v, 0x33, sizeof(v));
		tpm2_kdfe(z, "SECRET", u, v, out);
		hex("99a86499d6542b6d5aaece21270df5f68372917b988146068ee79d"
		    "aeebe28427", want2, 32);
		tally_check(memcmp(out, want2, 32) == 0,
		    "kdfe: the ECC salt's, as computed apart");
	}

	/* PolicyPCR over PCR 8 holding zero. */
	tpm2_policy_pcr(1U << 8, vals, pcr);
	hex("2a90ac03196573f129e70a9e04485bff581d2890fe5882d3c2667290d84b497b",
	    want, sizeof(want));
	tally_check(memcmp(pcr, want, sizeof(want)) == 0,
	    "policy: PolicyPCR(8 = 0) as computed apart");

	memset(&s, 0, sizeof(s));
	s.mask = PCR_SET;
	s.publen = 3;
	s.privlen = 5;
	memcpy(s.pub, "pub", 3);
	memcpy(s.priv, "priv!", 5);
	tally_check(tpm2_sealed_encode(&s, buf, sizeof(buf), &len) != 0,
	    "file: no storage key's name, not written");
	s.pinned = 1;
	memset(s.srk, 0x5a, sizeof(s.srk));
	tally_check(tpm2_sealed_encode(&s, buf, sizeof(buf), &len) == 0 &&
	    len == 1 + 4 + TPM2_NAME_LEN + 2 + 3 + 2 + 5, "file: encoded");
	tally_check(tpm2_sealed_decode(&d, buf, len) == 0 &&
	    memcmp(&s, &d, sizeof(s)) == 0, "file: decoded as it was");
	tally_check(tpm2_sealed_decode(&d, buf, len - 1) != 0,
	    "file: short, refused");
	buf[len] = 0;
	tally_check(tpm2_sealed_decode(&d, buf, len + 1) != 0,
	    "file: a byte after, refused");
	buf[0] = TPM2_SEALED_VERSION + 1;
	tally_check(tpm2_sealed_decode(&d, buf, len) != 0,
	    "file: another version, refused");
	/* Version 1: no name. */
	buf[0] = 1;
	memmove(buf + 5, buf + 5 + TPM2_NAME_LEN, len - 5 - TPM2_NAME_LEN);
	tally_check(tpm2_sealed_decode(&d, buf, len - TPM2_NAME_LEN) == 0 &&
	    !d.pinned && d.publen == 3 && d.privlen == 5 &&
	    memcmp(d.priv, "priv!", 5) == 0,
	    "file: version 1, from before the salt, read, unpinned");
	buf[0] = TPM2_SEALED_VERSION;
	buf[1] = buf[2] = buf[3] = buf[4] = 0;
	tally_check(tpm2_sealed_decode(&d, buf, len) != 0,
	    "file: no PCR, refused");
	s.publen = 0;
	tally_check(tpm2_sealed_encode(&s, buf, sizeof(buf), &len) != 0,
	    "file: an empty public, refused");
}

/*
 * The handles this connection holds in the range at first: transient
 * objects (0x80) or loaded sessions (0x02).  -1 when it cannot say.
 */
static int
handles(int fd, uint32_t first)
{
	uint8_t	cmd[22] = {
		0x80, 0x01, 0, 0, 0, 22, 0, 0, 0x01, 0x7a,	/* GetCapability */
		0, 0, 0, 1,					/* TPM_CAP_HANDLES */
		(uint8_t)(first >> 24), (uint8_t)(first >> 16),
		(uint8_t)(first >> 8), (uint8_t)first,
		0, 0, 0, 64 };
	uint8_t	rsp[1024];
	size_t	rlen = sizeof(rsp);

	if (xfer_fd(&fd, cmd, sizeof(cmd), rsp, &rlen) != 0 || rlen < 19 ||
	    rsp[6] | rsp[7] | rsp[8] | rsp[9])
		return (-1);
	/* more, capability, count */
	return ((int)((uint32_t)rsp[15] << 24 | (uint32_t)rsp[16] << 16 |
	    (uint32_t)rsp[17] << 8 | rsp[18]));
}

static void
none_left(int fd, const char *after)
{
	tally_check(handles(fd, 0x80000000) == 0 &&
	    handles(fd, 0x02000000) == 0,
	    "%s: no object and no session left", after);
}

/* dev opened: a device, or an swtpm's unix socket.  The fd, or -1. */
static int
tpm_open(const char *dev)
{
	struct sockaddr_un	sun;
	struct stat		sb;
	int			fd;

	if (stat(dev, &sb) == -1)
		return (-1);
	if (!S_ISSOCK(sb.st_mode))
		return (open(dev, O_RDWR | O_CLOEXEC));
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	if (strlcpy(sun.sun_path, dev, sizeof(sun.sun_path)) >=
	    sizeof(sun.sun_path) || (fd = socket(AF_UNIX, SOCK_STREAM |
	    SOCK_CLOEXEC, 0)) == -1)
		return (-1);
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) == -1) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

static void
with_tpm(const char *dev)
{
	static uint8_t		vals[TPM2_PCRS][TPM2_DIGEST_LEN];
	static uint8_t		bad[TPM2_PCRS][TPM2_DIGEST_LEN];
	static struct tpm2	t;
	struct tpm2_sealed	s, d, v1;
	const uint8_t		secret[32] = "a test secret, not a disk's key";
	uint8_t			out[TPM2_SECRET_MAX], buf[TPM2_SEALED_MAX];
	size_t			len, flen = 0;
	int			fd, rc;

	if ((fd = tpm_open(dev)) == -1)
		err(1, "%s", dev);
	tpm2_init(&t, xfer_fd, &fd, keys_random);

	rc = tpm2_pcr_read(&t, (1U << TPM2_PCRS) - 1, vals);
	tally_check(rc == 0, "pcr: all 24 read, rc 0x%x", t.rc);
	none_left(fd, "pcr");

	watch = secret;
	watchlen = 8;
	rc = tpm2_seal(&t, PCR_SET, vals, secret, sizeof(secret), &s);
	tally_check(rc == 0, "seal: to PCR 7, 8 now, rc 0x%x", t.rc);
	none_left(fd, "seal");
	rc = tpm2_sealed_encode(&s, buf, sizeof(buf), &flen);
	if (rc == 0)
		rc = tpm2_sealed_decode(&d, buf, flen);
	tally_check(rc == 0, "seal: through its file, %zu bytes", flen);
	rc = tpm2_unseal(&t, &d, out, sizeof(out), &len);
	tally_check(rc == 0 && len == sizeof(secret) &&
	    memcmp(out, secret, len) == 0, "unseal: the secret back, rc 0x%x",
	    t.rc);
	none_left(fd, "unseal");
	watch = NULL;
	tally_check(!seen, "seal, unseal: the secret on no command or "
	    "response");

	/* A file from before the salt: no name, unsealed all the same. */
	v1 = d;
	v1.pinned = 0;
	rc = tpm2_unseal(&t, &v1, out, sizeof(out), &len);
	tally_check(rc == 0 && len == sizeof(secret) &&
	    memcmp(out, secret, len) == 0, "unseal: unpinned, the secret "
	    "back, rc 0x%x", t.rc);
	none_left(fd, "an unpinned unseal");

	/* A storage key not the one pinned: refused before any load. */
	v1 = d;
	v1.srk[TPM2_NAME_LEN - 1] ^= 1;
	memset(out, 0xa5, sizeof(out));
	rc = tpm2_unseal(&t, &v1, out, sizeof(out), &len);
	tally_check(rc != 0 && t.rc == 0 && t.cc == 0x131 && len == 0 &&
	    out[0] == 0, "unseal: another storage key than the pinned, "
	    "refused after CreatePrimary");
	none_left(fd, "a refused key");

	/* A response not the TPM's: its HMAC does not hold, refused. */
	tamper = 1;
	memset(out, 0xa5, sizeof(out));
	rc = tpm2_unseal(&t, &d, out, sizeof(out), &len);
	tamper = 0;
	tally_check(rc != 0 && t.rc == 0 && t.cc == 0x15e && len == 0 &&
	    out[0] == 0, "unseal: a response byte changed, its HMAC refused "
	    "after Unseal");
	none_left(fd, "a refused response");

	/* No random bytes: no salt, nothing sealed or unsealed. */
	t.rng = rng_none;
	rc = tpm2_seal(&t, PCR_SET, vals, secret, sizeof(secret), &v1);
	tally_check(rc != 0, "seal: no random bytes, refused");
	none_left(fd, "a seal with no random bytes");
	rc = tpm2_unseal(&t, &d, out, sizeof(out), &len);
	tally_check(rc != 0 && len == 0, "unseal: no random bytes, refused");
	none_left(fd, "an unseal with no random bytes");
	t.rng = keys_random;

	memcpy(bad, vals, sizeof(bad));
	bad[8][0] ^= 1;
	rc = tpm2_seal(&t, PCR_SET, bad, secret, sizeof(secret), &s);
	tally_check(rc == 0, "seal: to a PCR 8 it does not hold, rc 0x%x",
	    t.rc);
	memset(out, 0xa5, sizeof(out));
	rc = tpm2_unseal(&t, &s, out, sizeof(out), &len);
	tally_check(rc != 0 && TPM2_RC_POLICY_FAIL(t.rc) && t.cc == 0x15e &&
	    len == 0 && out[0] == 0, "unseal: another PCR 8, refused, a "
	    "policy fail at Unseal, rc 0x%x", t.rc);
	none_left(fd, "a refused unseal");

	d.priv[d.privlen - 1] ^= 1;
	rc = tpm2_unseal(&t, &d, out, sizeof(out), &len);
	tally_check(rc != 0 && t.rc != 0 && !TPM2_RC_POLICY_FAIL(t.rc) &&
	    t.cc == 0x157, "unseal: a changed object, refused at Load, no "
	    "policy fail, rc 0x%x", t.rc);
	none_left(fd, "a refused load");

	explicit_bzero(out, sizeof(out));
	(void)close(fd);
}

int
main(void)
{
	const char	*dev = getenv("TPM2_DEV");

	(void)signal(SIGALRM, fatal_handler);
	(void)alarm(WATCHDOG_S);
	tally_plan(14 + TPM_ASSERTS);
	offline();
	if (dev == NULL || *dev == '\0')
		tally_skip_note(TPM_ASSERTS, "no TPM2_DEV: no TPM to test against");
	else
		with_tpm(dev);
	return (tally_done());
}
