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
#include <unistd.h>

#define TTD_CLIENT_MS	2000	/* a client's message, whole; its answer */
/* A message: its command, a place's password and an SMB account's. */
#define TTD_MSG		(TTD_LINE + 2 * KEYS_PLACE_PASS_MAX + 3)
#define TTD_CLIENTS	4	/* read at once; the listen's backlog too */

static volatile sig_atomic_t	quit;

/*
 * A client, in the loop's one wait: its message read as its bytes come,
 * its answer written as the socket takes it, each within TTD_CLIENT_MS,
 * so one that trickles holds no other and no point.  msg, a place's
 * passwords, in a secret's page (tt_byol_secret): no child has a copy.
 */
struct ttd_client {
	int		 fd;		/* -1 none */
	uint64_t	 by_ms;		/* the message's end, the answer's */
	size_t		 got;
	char		*msg;		/* TTD_MSG */
	char		*ans;		/* the answer, NULL until whole */
	size_t		 len, sent;
};
static struct ttd_client	clients[TTD_CLIENTS];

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
	    chmod(TTD_SOCKET, 0600) != 0 || listen(s, TTD_CLIENTS) != 0)
		err(1, "ttd: %s", TTD_SOCKET);
	return (s);
}

/*
 * A whole message's lines split: the command, then a place's password and
 * an SMB account's (NULL none).  0, or -1 (none, or a command too long).
 */
static int
ttd_split(char *msg, size_t got, char **pass, char **cred)
{
	if (got == 0)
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

/* A free client, or NULL. */
static struct ttd_client *
ttd_slot(void)
{
	size_t	i;

	for (i = 0; i < TTD_CLIENTS; i++)
		if (clients[i].fd == -1)
			return (&clients[i]);
	return (NULL);
}

/* A client taken, root's alone, its message's time begun. */
static void
ttd_accept(int s)
{
	struct ttd_client	*c;
	struct ucred		 cr;
	socklen_t		 len = sizeof(cr);
	int			 fd;

	if ((c = ttd_slot()) == NULL ||
	    (fd = accept4(s, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) < 0)
		return;
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0 ||
	    cr.uid != 0) {
		(void)close(fd);
		return;
	}
	c->fd = fd;
	c->got = 0;
	c->by_ms = tt_byol_now_ms() + TTD_CLIENT_MS;
}

/* The client gone: its answer freed, its message wiped. */
static void
ttd_end(struct ttd_client *c)
{
	(void)close(c->fd);
	c->fd = -1;
	free(c->ans);
	c->ans = NULL;
	explicit_bzero(c->msg, TTD_MSG);	/* a place's passwords */
}

/*
 * The client's answer: its command (ttd.h) done by libtt's byol host
 * (tt_byol_do), whole, or refused, into ans, its time begun.  Every
 * secret in msg, wiped.
 */
static void
ttd_answer(struct ttd_client *c, struct tt *t, int whole)
{
	char	*pass, *cred;
	FILE	*f;

	if ((f = open_memstream(&c->ans, &c->len)) == NULL) {
		warn("ttd: an answer");
		ttd_end(c);
		return;
	}
	if (!whole || ttd_split(c->msg, c->got, &pass, &cred) != 0)
		fprintf(f, "refused: command not whole\n");
	else
		(void)tt_byol_do(t, f, c->msg, pass, cred);
	explicit_bzero(c->msg, TTD_MSG);
	if (fclose(f) != 0) {
		warn("ttd: an answer");
		ttd_end(c);
		return;
	}
	c->sent = 0;
	c->by_ms = tt_byol_now_ms() + TTD_CLIENT_MS;
}

/*
 * What came of the client's message, into msg: at its EOF, answered;
 * a read that failed or a message too long, refused.
 */
static void
ttd_take(struct ttd_client *c, struct tt *t)
{
	ssize_t	n;

	if (c->got == TTD_MSG - 1) {
		ttd_answer(c, t, 0);
		return;
	}
	n = read(c->fd, c->msg + c->got, TTD_MSG - 1 - c->got);
	if (n > 0)
		c->got += (size_t)n;
	else if (n == 0)
		ttd_answer(c, t, 1);
	else if (errno != EAGAIN && errno != EINTR)
		ttd_answer(c, t, 0);
}

/* As much of the answer as the socket takes; all of it, the client's end. */
static void
ttd_send(struct ttd_client *c)
{
	ssize_t	n;

	n = send(c->fd, c->ans + c->sent, c->len - c->sent,
	    MSG_DONTWAIT | MSG_NOSIGNAL);
	if (n > 0)
		c->sent += (size_t)n;
	if (c->sent == c->len || (n < 0 && errno != EAGAIN && errno != EINTR))
		ttd_end(c);
}

/*
 * The wait's set: the socket while a client is free, each client while
 * its message comes or its answer goes.  The nearest client's end, 0
 * none.
 */
static uint64_t
ttd_pollset(int s, struct pollfd *pfd)
{
	struct ttd_client	*c;
	uint64_t		 by = 0;
	size_t			 i;

	pfd[0].fd = ttd_slot() != NULL ? s : -1;
	pfd[0].events = POLLIN;
	for (i = 0; i < TTD_CLIENTS; i++) {
		c = &clients[i];
		pfd[i + 1].fd = c->fd;
		pfd[i + 1].events = c->ans != NULL ? POLLOUT : POLLIN;
		if (c->fd >= 0 && (by == 0 || c->by_ms < by))
			by = c->by_ms;
	}
	for (i = 0; i <= TTD_CLIENTS; i++)
		pfd[i].revents = 0;
	return (by);
}

/*
 * The clients after the wait: each read or written to as its socket
 * says; one past its time refused, or its answer cut, said.
 */
static void
ttd_clients(int s, struct pollfd *pfd, struct tt *t)
{
	struct ttd_client	*c;
	size_t			 i;

	if (pfd[0].revents & POLLIN)
		ttd_accept(s);
	for (i = 0; i < TTD_CLIENTS; i++) {
		c = &clients[i];
		if (c->fd >= 0 && c->ans == NULL && pfd[i + 1].revents != 0)
			ttd_take(c, t);
		if (c->fd >= 0 && c->ans == NULL &&
		    tt_byol_now_ms() >= c->by_ms)
			ttd_answer(c, t, 0);
		if (c->fd >= 0 && c->ans != NULL)
			ttd_send(c);
		if (c->fd >= 0 && c->ans != NULL &&
		    tt_byol_now_ms() >= c->by_ms) {
			warnx("ttd: a client: its answer not read, cut");
			ttd_end(c);
		}
	}
}

int
main(int argc, char *argv[])
{
	struct tt_byol		b = {
		.place_start = ttd_vm_start,
		.place_end = ttd_vm_end,
		.net_up = ttd_net_up,
		.trim = 1,
		.quit = &quit,
	};
	struct sigaction	sa;
	struct pollfd		pfd[1 + TTD_CLIENTS + TT_FDS];
	struct tt		*t;
	char			*msgs;
	uint64_t		by;
	size_t			i;
	int			s, fd;

	if (argc != 1) {
		fprintf(stderr, "usage: ttd\n");
		return (2);
	}
	if (geteuid() != 0)
		errx(1, "ttd: root's");
	/* One writer: a bare tt holds it while it runs (bin/tt). */
	if (tt_byol_lock() != 0)
		errx(1, "ttd: %s held: a tt runs, or a job of an earlier ttd "
		    "still ends", TT_LOCK);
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
	if ((msgs = tt_byol_secret(TTD_CLIENTS * TTD_MSG)) == NULL)
		errx(1, "ttd: no page for the clients' messages");
	for (i = 0; i < TTD_CLIENTS; i++) {
		clients[i].fd = -1;
		clients[i].msg = msgs + i * TTD_MSG;
	}
	while (!quit) {
		by = ttd_pollset(s, pfd);
		(void)tt_byol_wait(t, pfd, 1 + TTD_CLIENTS, by);
		ttd_clients(s, pfd, t);
	}
	for (i = 0; i < TTD_CLIENTS; i++)
		if (clients[i].fd >= 0)
			ttd_end(&clients[i]);
	tt_byol_close(t);
	(void)unlink(TTD_SOCKET);
	warnx("ttd: down");
	return (0);
}
