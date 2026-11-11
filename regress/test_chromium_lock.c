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
 * The profile's stale lock (bin/scrotwmd/chromium_flags.c), on a fake
 * home: the singleton files of an earlier boot go, the links among
 * them removed and not followed; the profile's other files stay, and a
 * ~/.config that is a link out of the home is not walked.
 */

#include "bin/scrotwmd/chromium_flags.h"
#include "tally.h"

#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char	top[] = "/var/tmp/test_chromium_lock.XXXXXX";

static int
there(const char *rel)
{
	char		p[512];
	struct stat	st;

	(void)snprintf(p, sizeof(p), "%s/%s", top, rel);
	return (lstat(p, &st) == 0);
}

static void
mk(const char *rel, int dir)
{
	char	p[512];
	int	fd;

	(void)snprintf(p, sizeof(p), "%s/%s", top, rel);
	if (dir)
		(void)mkdir(p, 0700);
	else if ((fd = open(p, O_WRONLY | O_CREAT, 0600)) >= 0)
		(void)close(fd);
}

static void
ln(const char *to, const char *rel)
{
	char	p[512];

	(void)snprintf(p, sizeof(p), "%s/%s", top, rel);
	(void)symlink(to, p);
}

static void
sock(const char *rel)
{
	struct sockaddr_un	sun;
	int			s;

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	(void)snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/%s", top, rel);
	if ((s = socket(AF_UNIX, SOCK_STREAM, 0)) >= 0) {
		(void)bind(s, (struct sockaddr *)&sun, sizeof(sun));
		(void)close(s);
	}
}

static int
home(const char *rel)
{
	char	p[512];

	(void)snprintf(p, sizeof(p), "%s/%s", top, rel);
	return (open(p, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
}

int
main(void)
{
	char	cmd[sizeof(top) + 16], victim[sizeof(top) + 16];
	int	fd;

	tally_plan(15);
	if (mkdtemp(top) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	/* A home, its target the lock names, and a place outside it. */
	mk("h", 1);
	mk("h/.config", 1);
	mk("h/.config/chromium", 1);
	mk("h/.config/chromium/Default", 1);
	mk("h/.config/chromium/Local State", 0);
	mk("h/.config/chromium/(none)-129", 0);
	ln("(none)-129", "h/.config/chromium/SingletonLock");
	(void)snprintf(victim, sizeof(victim), "%s/victim", top);
	ln(victim, "h/.config/chromium/SingletonCookie");
	sock("h/.config/chromium/SingletonSocket");
	mk("h/.config/google-chrome", 1);
	ln("(none)-77", "h/.config/google-chrome/SingletonLock");
	mk("victim", 0);
	mk("out", 1);
	mk("out/chromium", 1);
	mk("out/chromium/SingletonLock", 0);
	mk("o", 1);
	ln("../out", "o/.config");

	fd = home("h");
	tally_check(chromium_unlock(fd) == 4, "four removed");
	tally_check(!there("h/.config/chromium/SingletonLock"), "lock gone");
	tally_check(!there("h/.config/chromium/SingletonCookie"),
	    "cookie gone");
	tally_check(!there("h/.config/chromium/SingletonSocket"),
	    "socket gone");
	tally_check(!there("h/.config/google-chrome/SingletonLock"),
	    "chrome's lock gone");
	tally_check(there("h/.config/chromium/Default"), "profile kept");
	tally_check(there("h/.config/chromium/Local State"), "state kept");
	tally_check(there("h/.config/chromium/(none)-129"),
	    "the lock's target kept");
	tally_check(there("victim"), "the cookie's target kept");
	tally_check(chromium_unlock(fd) == 0, "none the second time");
	(void)close(fd);

	fd = home("o");
	tally_check(chromium_unlock(fd) == 0, "a linked .config: none");
	tally_check(there("out/chromium/SingletonLock"),
	    "a linked .config: not followed");
	(void)close(fd);

	/* A linked profile directory is not walked either. */
	mk("p", 1);
	mk("p/.config", 1);
	ln("../../out/chromium", "p/.config/chromium");
	fd = home("p");
	tally_check(chromium_unlock(fd) == 0, "a linked profile: none");
	tally_check(there("out/chromium/SingletonLock"),
	    "a linked profile: not followed");
	(void)close(fd);

	tally_check(chromium_unlock(-1) == 0, "no home: none");

	(void)snprintf(cmd, sizeof(cmd), "rm -rf %s", top);
	(void)system(cmd);
	return (tally_done());
}
