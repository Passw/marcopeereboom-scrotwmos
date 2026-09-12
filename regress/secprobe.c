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
#include <sys/stat.h>

#include <errno.h>
#include <stdio.h>
#include <unistd.h>

int
main(void)
{
	struct stat	st;
	int		rv;

	/*
	 * The identity the session runs as, so the e2e can prove the
	 * run_uid flip took effect: a container runs as its own
	 * session_uid, not the compositor's.
	 */
	printf("SECPROBE-UID %u %u\n", (unsigned)getuid(), (unsigned)getgid());

	/*
	 * The runtime dir the launcher made for the session: owned by
	 * the session, private (0700).  The e2e checks owner and mode.
	 */
	if (stat("/tmp/xdg", &st) == 0)
		printf("SECPROBE-XDG %u %u %o\n", (unsigned)st.st_uid,
		    (unsigned)st.st_gid, (unsigned)(st.st_mode & 07777));
	else
		printf("SECPROBE-XDG none %d\n", errno);

	errno = 0;
	rv = personality(0xffffffff);
	if (rv == -1 && errno == EPERM)
		printf("SECPROBE-DENIED\n");
	else
		printf("SECPROBE-OPEN (rv %d errno %d)\n", rv, errno);
	(void)fflush(stdout);
	return (0);
}
