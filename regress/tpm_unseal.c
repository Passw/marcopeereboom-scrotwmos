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
 * tpm_unseal -- test_boot's, run in a booted byol guest: tpm_unseal
 * <sealed file> asks the TPM (/dev/tpmrm0) to unseal it, as the stub
 * does, and says "unseal=refused" or "unseal=opened"; the secret itself
 * is never printed, and wiped.  After a boot's cap it must be refused.
 * Static: the guest's root has no lib/libtpm.
 */

#include "lib/libkeys/keys.h"
#include "lib/libtpm/tpm2.h"

#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int
xfer_fd(void *arg, const uint8_t *cmd, size_t clen, uint8_t *rsp,
    size_t *rlen)
{
	int	fd = *(int *)arg;
	ssize_t	n;

	if (write(fd, cmd, clen) != (ssize_t)clen)
		return (-1);
	if ((n = read(fd, rsp, *rlen)) <= 0)
		return (-1);
	*rlen = (size_t)n;
	return (0);
}

int
main(int argc, char *argv[])
{
	static struct tpm2	t;
	struct tpm2_sealed	s;
	uint8_t			buf[TPM2_SEALED_MAX], out[TPM2_SECRET_MAX];
	size_t			len;
	ssize_t			n;
	int			fd, tfd, rc;

	if (argc != 2)
		errx(2, "usage: tpm_unseal <sealed file>");
	if ((fd = open(argv[1], O_RDONLY | O_CLOEXEC)) == -1 ||
	    (n = read(fd, buf, sizeof(buf))) <= 0 ||
	    tpm2_sealed_decode(&s, buf, (size_t)n) != 0)
		errx(2, "%s: not a sealed file", argv[1]);
	(void)close(fd);
	if ((tfd = open("/dev/tpmrm0", O_RDWR | O_CLOEXEC)) == -1)
		err(2, "/dev/tpmrm0");
	tpm2_init(&t, xfer_fd, &tfd, keys_random);
	rc = tpm2_unseal(&t, &s, out, sizeof(out), &len);
	explicit_bzero(out, sizeof(out));
	printf("unseal=%s\n", rc == 0 ? "opened" : "refused");
	return (rc == 0);
}
