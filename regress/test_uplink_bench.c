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
 * test_uplink_bench -- uplink_bench beside it in the build: serve on
 * loopback and a run against it, a line each leg; judge on runs written
 * here, its bars held and missed.
 */

#include "lib/libcompat/strl.h"
#include "regress/tally.h"

#include <sys/socket.h>
#include <sys/wait.h>

#include <netinet/in.h>

#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PLAN	11

static char	bench[PATH_MAX], dir[] = "/tmp/test_uplink_bench.XXXXXX";

/* bench with av (NULL ended), its stdout to out (NULL: /dev/null). */
static int
bench_run(const char *const *av, const char *out)
{
	pid_t	pid;
	int	st;

	if ((pid = fork()) == -1)
		return (-1);
	if (pid == 0) {
		if (freopen(out != NULL ? out : "/dev/null", "w",
		    stdout) == NULL)
			_exit(127);
		execv(bench, (char *const *)av);
		_exit(127);
	}
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (-1);
	return (WEXITSTATUS(st));
}

static int
has(const char *f, const char *s)
{
	FILE	*fp;
	char	 line[256];
	int	 found = 0;

	if ((fp = fopen(f, "r")) == NULL)
		return (0);
	while (!found && fgets(line, sizeof(line), fp) != NULL)
		found = strstr(line, s) != NULL;
	(void)fclose(fp);
	return (found);
}

static void
put(const char *f, const char *text)
{
	FILE	*fp;

	if ((fp = fopen(f, "w")) == NULL || fputs(text, fp) == EOF ||
	    fclose(fp) != 0)
		tally_fail("write %s", f);
}

/* A port free on loopback now for TCP and UDP both, the kernel's TCP one. */
static int
free_port(void)
{
	struct sockaddr_in	sin;
	socklen_t		len = sizeof(sin);
	int			t, u, port = -1;

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if ((t = socket(AF_INET, SOCK_STREAM, 0)) < 0)
		return (-1);
	if ((u = socket(AF_INET, SOCK_DGRAM, 0)) >= 0 &&
	    bind(t, (struct sockaddr *)&sin, sizeof(sin)) == 0 &&
	    getsockname(t, (struct sockaddr *)&sin, &len) == 0 &&
	    bind(u, (struct sockaddr *)&sin, sizeof(sin)) == 0)
		port = ntohs(sin.sin_port);
	(void)close(t);
	if (u >= 0)
		(void)close(u);
	return (port);
}

static void
loopback(void)
{
	static const char	*lines[] = { "uplink_bench: rtt idle p50 ",
	    "uplink_bench: up1 ", "uplink_bench: up4 ",
	    "uplink_bench: down1 ", "uplink_bench: down4 ",
	    "uplink_bench: rtt load p50 ", "uplink_bench: udp64 " };
	char			 port[16], out[PATH_MAX], line[128];
	FILE			*said;
	size_t			 i;
	pid_t			 srv;
	int			 p[2], rc = -1;

	(void)snprintf(port, sizeof(port), "%d", free_port());
	(void)snprintf(out, sizeof(out), "%s/run", dir);
	if (pipe(p) != 0)
		tally_skip("pipe");
	if ((srv = fork()) == 0) {
		(void)close(p[0]);
		if (dup2(p[1], STDOUT_FILENO) < 0)
			_exit(127);
		execl(bench, bench, "serve", "-p", port, (char *)NULL);
		_exit(127);
	}
	(void)close(p[1]);
	/* serve's line once its ports are bound, then the run. */
	if (srv > 0 && (said = fdopen(p[0], "r")) != NULL) {
		if (fgets(line, sizeof(line), said) != NULL &&
		    strncmp(line, "uplink_bench: serving", 21) == 0)
			rc = bench_run((const char *[]){ bench, "run", "-p",
			    port, "-t", "1", "127.0.0.1", NULL }, out);
		(void)fclose(said);
	} else
		(void)close(p[0]);
	if (srv > 0) {
		(void)kill(srv, SIGTERM);
		(void)waitpid(srv, NULL, 0);
	}
	tally_check(rc == 0, "run: against serve on loopback, exit 0 (%d)",
	    rc);
	for (i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
		tally_check(has(out, lines[i]) && !has(out, " failed"),
		    "run: a line \"%s\"", lines[i]);
}

static void
judge(void)
{
	char	base[PATH_MAX], good[PATH_MAX], bad[PATH_MAX], out[PATH_MAX];
	int	rc;

	(void)snprintf(base, sizeof(base), "%s/base", dir);
	(void)snprintf(good, sizeof(good), "%s/good", dir);
	(void)snprintf(bad, sizeof(bad), "%s/bad", dir);
	(void)snprintf(out, sizeof(out), "%s/judged", dir);
	put(base, "uplink_bench: rtt idle p50 60.0 us p99 90.0 us lost 0\n"
	    "uplink_bench: up1 941.0 Mb/s\nuplink_bench: up4 943.0 Mb/s\n"
	    "uplink_bench: down1 940.0 Mb/s\nuplink_bench: down4 942.0 Mb/s\n"
	    "uplink_bench: rtt load p50 300.0 us p99 900.0 us lost 0\n"
	    "uplink_bench: udp64 800000 frames/s sent 900000\n");
	put(good, "uplink_bench: rtt idle p50 100.0 us p99 180.0 us lost 0\n"
	    "uplink_bench: up1 930.0 Mb/s\nuplink_bench: up4 935.0 Mb/s\n"
	    "uplink_bench: down1 920.0 Mb/s\nuplink_bench: down4 925.0 Mb/s\n"
	    "uplink_bench: rtt load p50 400.0 us p99 1200.0 us lost 0\n"
	    "uplink_bench: udp64 500000 frames/s sent 900000\n");
	put(bad, "uplink_bench: rtt idle p50 100.0 us p99 200.0 us lost 0\n"
	    "uplink_bench: up1 930.0 Mb/s\nuplink_bench: up4 failed\n"
	    "uplink_bench: down1 899.0 Mb/s\nuplink_bench: down4 925.0 Mb/s\n");
	rc = bench_run((const char *[]){ bench, "judge", base, good, NULL },
	    NULL);
	tally_check(rc == 0, "judge: every bar held, exit 0 (%d)", rc);
	rc = bench_run((const char *[]){ bench, "judge", base, bad, NULL },
	    out);
	tally_check(rc == 1, "judge: a bar missed, exit 1 (%d)", rc);
	tally_check(has(out, "up4 0.0 Mb/s, base 943.0, at least 900: FAIL") &&
	    has(out, "down1 899.0 Mb/s, base 940.0, at least 900: FAIL") &&
	    has(out, "up1 930.0 Mb/s, base 941.0, at least 900: PASS") &&
	    has(out, "rtt idle p99 added 110.0 us, at most 100: FAIL"),
	    "judge: a failed leg, one under the bar and the round trip "
	    "added past it each FAIL, one over the bar PASS");
}

int
main(void)
{
	static const char	*files[] = { "run", "base", "good", "bad",
	    "judged" };
	char			 path[PATH_MAX];
	size_t			 i;
	ssize_t			 n;

	tally_plan(PLAN);
	if ((n = readlink("/proc/self/exe", bench, sizeof(bench) - 1)) <= 0)
		tally_skip("no /proc/self/exe");
	bench[n] = '\0';
	*strrchr(bench, '/') = '\0';
	if (strlcat(bench, "/uplink_bench", sizeof(bench)) >= sizeof(bench) ||
	    access(bench, X_OK) != 0)
		tally_skip("no uplink_bench beside this suite");
	if (mkdtemp(dir) == NULL)
		tally_skip("mkdtemp");
	loopback();
	judge();
	for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		(void)snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
		(void)unlink(path);
	}
	(void)rmdir(dir);
	return (tally_done());
}
