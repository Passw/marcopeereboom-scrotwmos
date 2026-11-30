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
 * A file of the initramfs held across the root switch (guest.h): PID 1
 * keeps the descriptor, never the name, so nothing on the volume is run
 * in its place.
 */

#include "bin/scrotwmd/guest.h"

#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#define TAKE_LINE_MAX	256

int
guest_take_file(int oldroot, const char *path, const char *what)
{
	struct stat	st;
	char		line[TAKE_LINE_MAX];
	int		fd;

	if ((fd = openat(oldroot, path, O_RDONLY | O_NOFOLLOW |
	    O_CLOEXEC)) == -1) {
		if (errno != ENOENT) {
			(void)snprintf(line, sizeof(line), "%s: %s: errno %d\n",
			    what, path, errno);
			guest_say(line);
		}
		return (-1);
	}
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		(void)snprintf(line, sizeof(line), "%s: %s is not a file\n",
		    what, path);
		guest_say(line);
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

