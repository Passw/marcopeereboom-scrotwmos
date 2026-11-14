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
 * test_web_listen -- swm-web's shells are the user's: it listens on
 * loopback alone, and opens a WebSocket only for a page it served, never
 * for another site the browser has open or for one that rebinds its name
 * to 127.0.0.1.
 *
 * usage: test_web_listen swm-web
 */

#include "tally.h"

#include <sys/socket.h>
#include <sys/wait.h>

#include <netinet/in.h>
#include <arpa/inet.h>

#include <err.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct sockaddr_in	sa;

static int
dial(void)
{
	int	s;

	if ((s = socket(AF_INET, SOCK_STREAM, 0)) == -1)
		err(1, "socket");
	if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) == -1) {
		close(s);
		return (-1);
	}
	return (s);
}

/* The status of an upgrade to the config protocol, 0 when hung up. */
static int
upgrade(const char *host, const char *origin)
{
	char	req[512], rsp[64];
	ssize_t	n;
	int	s, code = 0;

	if ((s = dial()) == -1)
		err(1, "connect");
	snprintf(req, sizeof(req),
	    "GET / HTTP/1.1\r\n"
	    "Host: %s\r\n"
	    "%s%s%s"
	    "Connection: Upgrade\r\n"
	    "Upgrade: websocket\r\n"
	    "Sec-WebSocket-Version: 13\r\n"
	    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
	    "Sec-WebSocket-Protocol: config\r\n"
	    "\r\n", host, origin ? "Origin: " : "", origin ? origin : "",
	    origin ? "\r\n" : "");
	if (write(s, req, strlen(req)) != (ssize_t)strlen(req))
		err(1, "write");
	n = read(s, rsp, sizeof(rsp) - 1);
	if (n > 0) {
		rsp[n] = '\0';
		if (sscanf(rsp, "HTTP/1.1 %d", &code) != 1)
			code = -1;
	}
	close(s);
	return (code);
}

/*
 * Every address the port listens on, from /proc/net/tcp{,6}: the
 * number of listen sockets, and how many of them are not loopback.
 */
static void
listeners(int port, int *all, int *wide)
{
	static const char	*tab[] = { "/proc/net/tcp", "/proc/net/tcp6" };
	char			 line[256], addr[40];
	unsigned int		 lport, st;
	size_t			 i;
	FILE			*fp;

	*all = *wide = 0;
	for (i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
		if ((fp = fopen(tab[i], "r")) == NULL)
			continue;
		while (fgets(line, sizeof(line), fp) != NULL) {
			if (sscanf(line, " %*d: %39[0-9A-F]:%x %*[0-9A-F]:%*x %x",
			    addr, &lport, &st) != 3 ||
			    (int)lport != port || st != 0x0a)
				continue;
			(*all)++;
			if (strcmp(addr, "0100007F") != 0 &&
			    strcmp(addr, "00000000000000000000000001000000") != 0)
				(*wide)++;
		}
		fclose(fp);
	}
}

int
main(int argc, char **argv)
{
	char		 home[] = "/tmp/test_web_listen.XXXXXX";
	char		 port[8], host[32], own[48];
	char		 rebound[32], rebound_own[48];
	char		 prefix[32], prefix_own[48];
	char		 v4[32], v4_own[48], v6[32], v6_own[48];
	socklen_t	 slen = sizeof(sa);
	int64_t		 end;
	pid_t		 pid;
	int		 s, all, wide, status;

	if (argc != 2)
		errx(1, "usage: test_web_listen swm-web");
	tally_plan(9);

	/* A free port: the kernel's pick, given back for swm-web to take. */
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if ((s = socket(AF_INET, SOCK_STREAM, 0)) == -1 ||
	    bind(s, (struct sockaddr *)&sa, sizeof(sa)) == -1 ||
	    getsockname(s, (struct sockaddr *)&sa, &slen) == -1)
		err(1, "a free port");
	close(s);
	snprintf(port, sizeof(port), "%d", ntohs(sa.sin_port));
	snprintf(host, sizeof(host), "localhost:%s", port);
	snprintf(own, sizeof(own), "http://%s", host);
	snprintf(rebound, sizeof(rebound), "evil.example:%s", port);
	snprintf(rebound_own, sizeof(rebound_own), "http://%s", rebound);
	snprintf(prefix, sizeof(prefix), "loc:%s", port);
	snprintf(prefix_own, sizeof(prefix_own), "http://%s", prefix);
	snprintf(v4, sizeof(v4), "127.0.0.1:%s", port);
	snprintf(v4_own, sizeof(v4_own), "http://%s", v4);
	snprintf(v6, sizeof(v6), "[::1]:%s", port);
	snprintf(v6_own, sizeof(v6_own), "http://%s", v6);

	if (mkdtemp(home) == NULL)
		err(1, "mkdtemp");
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		int	null = open("/dev/null", O_RDWR);

		dup2(null, STDOUT_FILENO);
		dup2(null, STDERR_FILENO);
		setenv("HOME", home, 1);
		setenv("SHELL", "/bin/true", 1);
		execl(argv[1], argv[1], "-p", port, (char *)NULL);
		_exit(127);
	}

	for (end = now_ms() + 5000; (s = dial()) == -1 && now_ms() < end;)
		usleep(20000);
	if (s == -1) {
		kill(pid, SIGTERM);
		waitpid(pid, NULL, 0);
		rmdir(home);
		tally_fail("swm-web listens on 127.0.0.1:%s", port);
		return (tally_done());
	}
	close(s);

	listeners(ntohs(sa.sin_port), &all, &wide);
	tally_check(all > 0 && wide == 0,
	    "the port is on loopback alone (%d sockets, %d wider)", all, wide);
	tally_check(upgrade(host, own) == 101,
	    "a page it served opens a WebSocket");
	tally_check(upgrade(host, "http://evil.example") == 0,
	    "another site's page is refused");
	tally_check(upgrade(host, NULL) == 0,
	    "an upgrade that names no origin is refused");
	tally_check(upgrade(rebound, rebound_own) == 0,
	    "a site whose name is rebound to 127.0.0.1 is refused");
	tally_check(upgrade(prefix, prefix_own) == 0,
	    "a rebound name that is a prefix of localhost is refused");
	tally_check(upgrade(v4, v4_own) == 101,
	    "a page it served as 127.0.0.1 opens a WebSocket");
	tally_check(upgrade(v6, v6_own) == 101,
	    "a page it served as [::1] opens a WebSocket");

	kill(pid, SIGTERM);
	waitpid(pid, &status, 0);
	rmdir(home);
	tally_check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "swm-web exits 0 on SIGTERM");
	return (tally_done());
}
