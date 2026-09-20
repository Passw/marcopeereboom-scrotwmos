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

#include "lib/libcompat/closefrom.h"

#ifdef SWM_NEED_CLOSEFROM

#include <dirent.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/resource.h>

/*
 * Close every open descriptor at or above lowfd.  Prefer /proc/self/fd so
 * only the descriptors that are actually open are touched; fall back to a
 * getrlimit(RLIMIT_NOFILE) sweep if /proc is not mounted.  Used pre-exec in
 * the spawn paths, so it must not fail loudly -- close errors are ignored.
 */
void
closefrom(int lowfd)
{
	DIR		*d;
	struct dirent	*e;
	struct rlimit	 rl;
	long		 fd, max;

	d = opendir("/proc/self/fd");
	if (d != NULL) {
		int dfd = dirfd(d);

		while ((e = readdir(d)) != NULL) {
			fd = strtol(e->d_name, NULL, 10);
			if (fd >= lowfd && (int)fd != dfd)
				(void)close((int)fd);
		}
		(void)closedir(d);
		return;
	}

	max = 1024;
	if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY)
		max = (long)rl.rlim_cur;
	for (fd = lowfd; fd < max; fd++)
		(void)close((int)fd);
}

#endif /* SWM_NEED_CLOSEFROM */
