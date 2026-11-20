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
 * ttd -- byol's time travel (doc/design-byol-timetravel.md): libtt's
 * byol host (lib/libtt/byol.c) behind a socket for swmtool tt, its
 * hourly jobs, each place job in ttvm.  A runit service, root's.  What
 * time travel does is libtt's; ttd holds the socket, the loop and ttvm.
 */

#include "lib/libtt/byol.h"
#include "lib/libsession/backup_vm.h"	/* backup_vm_start_tree_net */
#include "lib/libsession/net_nat.h"	/* net_nat_tt_nic, _place */
#include "installer/install.h"		/* INSTALL_BYOL_TREE */
#include "bin/ttd/ttd.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>

#include <net/if.h>		/* if_nametoindex */

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TTD_READ_MS	2000	/* a client's message, whole */
/* A message: its command, a place's password and an SMB account's. */
#define TTD_MSG		(TTD_LINE + 2 * KEYS_PLACE_PASS_MAX + 3)

static volatile sig_atomic_t	quit;

/*
 * ttvm (doc/design-byol-timetravel.md, "The tools"): libtt's place
 * half, as dom0's monitor starts it, from the byol tree (its swm-vmm and
 * the signed index's ttvm blob).  /dev/kvm opened at ttd's start;
 * without it no copy runs, and none falls back to one on the box.
 * ttd_tt: the network place in vmnat's set while a job runs (ttd_smb its
 * kind's), 0 none.
 */
#define TTD_TREE	"/" INSTALL_BYOL_TREE
static uint32_t			ttd_tt;
static int			ttd_smb;

/* A place's address out of its set: ttvm reaches it no more. */
static void
ttd_tt_out(void)
{
	if (ttd_tt != 0 && net_nat_tt_place(ttd_tt, ttd_smb, 0) != 0)
		warn("ttd: place: its address not out of ttvm's set");
	ttd_tt = 0;
}

/*
 * ttvm on dfd (the place's disk, -1 none; the VMM's open is this one,
 * so its O_EXCL holds) and pfd (the point, -1 none), a network place's
 * NIC with place (net_nat_tt_nic), its console ttd's log.  Its bus in *bus;
 * its pid, or -1 said.
 */
static pid_t
ttd_vm_start(int dfd, int pfd, int reach, uint32_t kind, uint32_t place,
    int *bus)
{
	struct backup_vm	vm;
	char			err[256], ip[64];
	int			nfd = -1, rc;

	*bus = -1;
	if (place != 0) {
		ttd_smb = kind == KEYS_PLACE_SMB;
		if ((nfd = net_nat_tt_nic(place, ttd_smb, ip, sizeof(ip))) < 0)
			return (-1);
		ttd_tt = place;
	}
	rc = backup_vm_start_tree_net(&vm, TTD_TREE, dfd, pfd, -1, nfd,
	    nfd >= 0 ? ip : NULL, err, sizeof(err));
	if (nfd >= 0)
		(void)close(nfd);
	if (rc != 0) {
		warnx("ttd: place: ttvm: %s", err);
		ttd_tt_out();
		return (-1);
	}
	/* libtt drives its bus with its own; nothing of ours is kept. */
	free(vm.buf);
	*bus = vm.bus;
	return (vm.pid);
}

/* ttvm's way to a network place: vmnat0, its ttvm chains laid. */
static int
ttd_net_up(void)
{
	return (if_nametoindex(VMNAT_BR) != 0 &&
	    net_nat_bridge_tt_laid() == 1);
}

/* ttvm's end, the job's: its place out of its set. */
static void
ttd_vm_end(void)
{
	ttd_tt_out();
}

static void
ttd_signal(int sig)
{
	quit = 1;
}

/* The socket swmtool tt talks to, root's alone. */
static int
ttd_listen(void)
{
	struct sockaddr_un	sun;
	int			s;

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	(void)strlcpy(sun.sun_path, TTD_SOCKET, sizeof(sun.sun_path));
	(void)unlink(TTD_SOCKET);
	if ((s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
	    0)) < 0 || bind(s, (struct sockaddr *)&sun, sizeof(sun)) != 0 ||
	    chmod(TTD_SOCKET, 0600) != 0 || listen(s, 4) != 0)
		err(1, "ttd: %s", TTD_SOCKET);
	return (s);
}

/*
 * A client's message, to its EOF, into msg (cap long), within
 * TTD_READ_MS: a client that trickles keeps no point waiting on the
 * loop.  Its lines split: the command, then a place's password and an
 * SMB account's (NULL none).  0, or -1 (none, short, cut or too long).
 */
static int
ttd_read(int fd, char *msg, size_t cap, char **pass, char **cred)
{
	struct timespec	 now, end;
	struct timeval	 tv;
	size_t		 got = 0;
	ssize_t		 n = -1;
	long		 ms;

	(void)clock_gettime(CLOCK_MONOTONIC, &end);
	end.tv_sec += TTD_READ_MS / 1000;
	for (;;) {
		(void)clock_gettime(CLOCK_MONOTONIC, &now);
		ms = (end.tv_sec - now.tv_sec) * 1000 +
		    (end.tv_nsec - now.tv_nsec) / 1000000;
		if (ms <= 0 || got == cap - 1)
			return (-1);
		tv.tv_sec = ms / 1000;
		tv.tv_usec = (ms % 1000) * 1000;
		if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv,
		    sizeof(tv)) != 0 || (n = read(fd, msg + got,
		    cap - 1 - got)) <= 0)
			break;
		got += (size_t)n;
	}
	if (n < 0 || got == 0)
		return (-1);
	msg[got] = '\0';
	*pass = *cred = NULL;
	if ((*pass = strchr(msg, '\n')) != NULL) {
		*(*pass)++ = '\0';
		if ((*cred = strchr(*pass, '\n')) != NULL) {
			*(*cred)++ = '\0';
			(*cred)[strcspn(*cred, "\n")] = '\0';
		}
	}
	return (strlen(msg) < TTD_LINE ? 0 : -1);
}

/*
 * One client, one command (ttd.h), done by libtt's byol host
 * (tt_byol_do).  Every secret in msg, wiped.
 */
static void
ttd_client(int s, struct tt *t)
{
	struct ucred	 cr;
	socklen_t	 len = sizeof(cr);
	char		 msg[TTD_MSG];
	char		*pass, *cred;
	FILE		*f;
	int		 fd;

	if ((fd = accept4(s, NULL, NULL, SOCK_CLOEXEC)) < 0)
		return;
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0 ||
	    cr.uid != 0 || (f = fdopen(fd, "w")) == NULL) {
		(void)close(fd);
		return;
	}
	if (ttd_read(fd, msg, sizeof(msg), &pass, &cred) != 0)
		fprintf(f, "refused: the command did not come whole\n");
	else
		(void)tt_byol_do(t, f, msg, pass, cred);
	explicit_bzero(msg, sizeof(msg));	/* a place's passwords */
	(void)fclose(f);
}

int
main(int argc, char *argv[])
{
	struct tt_byol		b = {
		.place_start = ttd_vm_start,
		.place_end = ttd_vm_end,
		.net_up = ttd_net_up,
		.quit = &quit,
	};
	struct sigaction	sa;
	struct pollfd		pfd;
	struct tt		*t;
	int			s, fd;

	if (argc != 1) {
		fprintf(stderr, "usage: ttd\n");
		return (2);
	}
	if (geteuid() != 0)
		errx(1, "ttd: root's");
	/* One writer: a bare tt holds it while it runs (bin/tt). */
	if (tt_byol_lock() != 0)
		errx(1, "ttd: %s: a tt runs", TT_LOCK);
	/* An earlier ttd's places out of ttvm's sets: none reached now. */
	if (if_nametoindex(VMNAT_BR) != 0 && net_nat_tt_flush() != 0)
		warn("ttd: ttvm's place sets not emptied");
	/* No KVM: no copy to a place, ever; the points go on. */
	if ((fd = open("/dev/kvm", O_RDWR | O_CLOEXEC)) >= 0)
		(void)close(fd);
	else {
		b.no_copy = "no KVM";
		warnx("ttd: no KVM: no copy to a place; points go on");
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = ttd_signal;
	sa.sa_flags = SA_RESTART;
	(void)sigemptyset(&sa.sa_mask);
	if (sigaction(SIGTERM, &sa, NULL) != 0 ||
	    sigaction(SIGINT, &sa, NULL) != 0 ||
	    signal(SIGPIPE, SIG_IGN) == SIG_ERR)
		err(1, "ttd: sigaction");
	if ((t = tt_byol_open(&b)) == NULL)
		errx(1, "ttd: no time travel");
	/* /points anew: what a ttd or tt before this one left, detached. */
	tt_byol_points(1);
	/* The record read and the points found before a client asks. */
	tt_tick(t);
	s = ttd_listen();
	warnx("ttd: up, the root %s", SESSION_STORE_ROOTDEV);
	pfd.fd = s;
	pfd.events = POLLIN;
	while (!quit) {
		if (poll(&pfd, 1, 1000) > 0 && (pfd.revents & POLLIN))
			ttd_client(s, t);
		/* Each pass: no SIGCHLD to miss. */
		tt_byol_reap(t);
		tt_byol_trim(t);
		tt_tick(t);
	}
	tt_byol_close(t);
	(void)unlink(TTD_SOCKET);
	warnx("ttd: down");
	return (0);
}
