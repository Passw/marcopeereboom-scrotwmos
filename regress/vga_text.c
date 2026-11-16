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
 * vga_text <qmp> <dump> -- the VGA text screen of a running qemu, its
 * QMP socket qmp: pmemsave of the text buffer (0xb8000, 80x25, a char
 * and an attribute each) to dump, a path qemu's user can write, then
 * its chars printed, a line a row, trailing blanks gone.  What SeaBIOS
 * and GRUB say before a kernel takes the console: test_vmnat_live's
 * look at a guest with no login prompt.  0, or 1 said.
 */

#include <sys/socket.h>
#include <sys/un.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define VGA_TEXT	0xb8000
#define VGA_COLS	80
#define VGA_ROWS	25
#define VGA_SIZE	(VGA_COLS * VGA_ROWS * 2)
#define QMP_WAIT_MS	5000

/*
 * QMP's answer on fd: lines read till one holds "return" (0) or "error"
 * (-1); events skipped.  -1 at 5 s with none.
 */
static int
qmp_answer(int fd)
{
	char		b[8192];
	struct pollfd	p;
	size_t		n = 0;
	ssize_t		r;
	char		*nl;

	p.fd = fd;
	p.events = POLLIN;
	for (;;) {
		if (poll(&p, 1, QMP_WAIT_MS) != 1 ||
		    (r = read(fd, b + n, sizeof(b) - 1 - n)) <= 0)
			return (-1);
		n += (size_t)r;
		b[n] = '\0';
		while ((nl = strchr(b, '\n')) != NULL) {
			*nl = '\0';
			if (strstr(b, "\"return\"") != NULL)
				return (0);
			if (strstr(b, "\"error\"") != NULL) {
				warnx("qmp: %s", b);
				return (-1);
			}
			n -= (size_t)(nl + 1 - b);
			memmove(b, nl + 1, n + 1);
		}
		if (n == sizeof(b) - 1)
			n = 0;	/* a line too long: dropped */
	}
}

/* QMP's greeting, then cmd sent and answered on fd.  0, or -1. */
static int
qmp_cmd(int fd, const char *cmd)
{
	size_t	len = strlen(cmd);

	if (write(fd, cmd, len) != (ssize_t)len)
		return (-1);
	return (qmp_answer(fd));
}

int
main(int argc, char **argv)
{
	struct sockaddr_un	sa;
	unsigned char		v[VGA_SIZE];
	char			cmd[1024], row[VGA_COLS + 1];
	int			fd, d, i, c, end;

	if (argc != 3) {
		fprintf(stderr, "usage: vga_text <qmp> <dump>\n");
		return (2);
	}
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	if (strlen(argv[1]) >= sizeof(sa.sun_path))
		errx(1, "%s: too long", argv[1]);
	memcpy(sa.sun_path, argv[1], strlen(argv[1]) + 1);
	if ((size_t)snprintf(cmd, sizeof(cmd), "{\"execute\":\"pmemsave\","
	    "\"arguments\":{\"val\":%d,\"size\":%d,\"filename\":\"%s\"}}\n",
	    VGA_TEXT, VGA_SIZE, argv[2]) >= sizeof(cmd) ||
	    strpbrk(argv[2], "\"\\") != NULL)
		errx(1, "%s: not a plain path", argv[2]);
	if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) == -1 ||
	    connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0)
		err(1, "%s", argv[1]);
	/* The greeting is a line with no "return": its capabilities. */
	if (qmp_cmd(fd, "{\"execute\":\"qmp_capabilities\"}\n") != 0 ||
	    qmp_cmd(fd, cmd) != 0)
		errx(1, "%s: no pmemsave", argv[1]);
	(void)close(fd);
	if ((d = open(argv[2], O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) == -1)
		err(1, "%s", argv[2]);
	if (read(d, v, sizeof(v)) != (ssize_t)sizeof(v))
		errx(1, "%s: short", argv[2]);
	(void)close(d);
	for (i = 0; i < VGA_ROWS; i++) {
		end = 0;
		for (c = 0; c < VGA_COLS; c++) {
			unsigned char ch = v[(i * VGA_COLS + c) * 2];

			row[c] = ch >= 0x20 && ch < 0x7f ? (char)ch : ' ';
			if (row[c] != ' ')
				end = c + 1;
		}
		row[end] = '\0';
		printf("%s\n", row);
	}
	return (0);
}
