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
 * secprobe — is the seccomp filter actually installed?
 *
 * personality(0xffffffff) only queries the current personality: it
 * succeeds for any unprivileged process, has no side effect, and is
 * not on the session allowlist.  So the answer separates cleanly:
 * EPERM means the filter is there; success means it is not.  A claim
 * in a doc is not a filter — this is the only observer.
 */

#include <sys/personality.h>

#include <errno.h>
#include <stdio.h>

int
main(void)
{
	int	rv;

	errno = 0;
	rv = personality(0xffffffff);
	if (rv == -1 && errno == EPERM)
		printf("SECPROBE-DENIED\n");
	else
		printf("SECPROBE-OPEN (rv %d errno %d)\n", rv, errno);
	(void)fflush(stdout);
	return (0);
}
