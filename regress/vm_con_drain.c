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
 * vm_con_drain -- test_vm_boot's peer for swmtool vm console's relay
 * read to EOF after a hang up, no qemu.  It listens on SOCKET (a VM's
 * console, /run/vm/<name>/console), runs SWMTOOL vm console NAME, its
 * stdin a pipe that never ends and its stdout a pipe filled first to
 * EAGAIN (the writer's side non-blocking), takes the relay's connect,
 * writes it SEND bytes, more than the relay's 4 KB buffer, and closes:
 * the hang up comes with the relay's buffer full.  Then it reads the
 * stdout pipe to its EOF.  "drain: sent N got M", and 0 when every
 * byte came, in order, and the relay exited 0.
 *
 * usage: vm_con_drain socket swmtool name
 */

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SEND	16384		/* four of the relay's 4 KB buffers */

static char
pat(size_t i)
{
	return ((char)('a' + i % 26));
}

int
main(int argc, char **argv)
{
	struct sockaddr_un	 sun;
	char			 b[SEND];
	size_t			 i, got = 0, pre = 0, bad = 0;
	ssize_t			 r;
	pid_t			 pid;
	int			 lfd, fd, in[2], out[2], st;

	if (argc != 4) {
		fprintf(stderr, "usage: vm_con_drain socket swmtool name\n");
		return (2);
	}
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	if (strlen(argv[1]) >= sizeof(sun.sun_path))
		errx(2, "%s: too long", argv[1]);
	memcpy(sun.sun_path, argv[1], strlen(argv[1]));
	(void)unlink(argv[1]);
	if ((lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    bind(lfd, (struct sockaddr *)&sun, sizeof(sun)) != 0 ||
	    chmod(argv[1], 0666) != 0 || listen(lfd, 1) != 0)
		err(2, "%s", argv[1]);

	/* The relay's stdout full: its out buffer stays full till drained. */
	if (pipe2(in, O_CLOEXEC) != 0 || pipe2(out, O_CLOEXEC) != 0 ||
	    fcntl(out[1], F_SETFL, O_NONBLOCK) != 0)
		err(2, "pipe");
	memset(b, 'p', sizeof(b));
	while ((r = write(out[1], b, sizeof(b))) > 0)
		pre += (size_t)r;
	if (errno != EAGAIN)
		err(2, "fill");

	if ((pid = fork()) < 0)
		err(2, "fork");
	if (pid == 0) {
		if (dup2(in[0], STDIN_FILENO) < 0 ||
		    dup2(out[1], STDOUT_FILENO) < 0)
			_exit(2);
		execl(argv[2], argv[2], "vm", "console", argv[3],
		    (char *)NULL);
		_exit(2);
	}
	(void)close(in[0]);
	(void)close(out[1]);

	if ((fd = accept(lfd, NULL, NULL)) < 0)
		err(2, "accept");
	for (i = 0; i < SEND; i++)
		b[i] = pat(i);
	for (i = 0; i < SEND; i += (size_t)r)
		if ((r = write(fd, b + i, SEND - i)) <= 0)
			err(2, "send");
	(void)close(fd);
	(void)close(lfd);

	/* The hang up made: every byte the relay holds and reads, to EOF. */
	while ((r = read(out[0], b, sizeof(b))) != 0) {
		if (r < 0) {
			if (errno == EINTR)
				continue;
			err(2, "drain");
		}
		for (i = 0; i < (size_t)r; i++, got++)
			if (got < pre ? b[i] != 'p' : b[i] != pat(got - pre))
				bad++;
	}
	(void)close(in[1]);
	if (waitpid(pid, &st, 0) != pid)
		err(2, "waitpid");
	got -= got < pre ? got : pre;
	printf("drain: sent %d got %zu%s, relay %s %d\n", SEND, got,
	    bad ? " out of order" : "", WIFEXITED(st) ? "exit" : "signal",
	    WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
	return (got == SEND && bad == 0 && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0 ? 0 : 1);
}
