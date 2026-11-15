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

#ifndef LIBSESSION_SEAT_H
#define LIBSESSION_SEAT_H

#include <sys/types.h>

/*
 * The monitor as seat provider.  The compositor drops privileges and
 * then cannot open a GPU or an input device; it asks here instead,
 * and gets a file descriptor or nothing.
 */

/* The socket the compositor's libseat is pointed at via SEATD_SOCK. */
#define SEAT_SOCK_DIR	"/run/scrotwmos"
#define SEAT_SOCK_PATH	SEAT_SOCK_DIR "/seat.sock"

/*
 * Open a device on behalf of an unprivileged client.
 *
 * The policy is deliberately a rule applied at open time and never a
 * list built at startup: a hotplugged keyboard is an event node that
 * did not exist when we started, and a snapshot would refuse it
 * forever.  The path is matched against the permitted patterns,
 * opened, and then the FD is interrogated — a character device whose
 * major is DRM or input, or it is closed and refused.
 *
 * Judging the fd rather than the path is the whole point.  A path
 * check races anyone who can move a symlink and answers a question
 * about a name; fstat(2) on the open descriptor answers a question
 * about the object, and a link pointing at /etc/shadow fails on its
 * major regardless of what it is called.
 *
 * Returns an open fd on success, -1 on refusal.
 */
int	seat_open_device(const char *path);

/*
 * The seat server.  The monitor listens; the compositor's libseat
 * connects and asks.  One client: our own compositor child, which is
 * also the only process that should ever know the socket exists.
 */

/*
 * Create the listening socket and hand it to the user who will
 * connect — the compositor has already dropped to them by the time
 * it asks.  Returns a listening fd, or -1.
 */
int	seat_server_listen(uid_t uid, gid_t gid);

/*
 * Accept the compositor: the client whose SO_PEERCRED pid is peer, the
 * compositor's (the monitor's child; -1 once reaped).  Any other client,
 * a program of the same uid among them, is closed at accept: the seat
 * hands out the display's master file, which sets the screen's modes
 * (doc/design-dom0-priority.md, Rule 4).  Returns a connected fd, or -1.
 */
int	seat_server_accept(int listen_fd, pid_t peer);

/*
 * Serve one message.  Returns 0 when the client is still there, -1
 * when it has gone or spoken nonsense; the caller closes.
 */
int	seat_server_dispatch(int client_fd);

/*
 * VT management, which exists only under BYOL.  Switching arbitrates
 * between sessions; as the OS there is no getty and nowhere to
 * switch to, so none of this runs there.
 *
 * The VT is named explicitly by the launcher (SWM_VT) and never
 * guessed.  Asking /dev/tty0 which console is in the foreground
 * would answer honestly and disastrously: run the monitor over ssh
 * and it would take the console somebody is sitting at.  A number we
 * were handed is a number somebody meant.
 *
 * Returns the VT taken, or -1 when there is none to take, which is
 * the normal answer everywhere except a console.
 */
int	seat_vt_setup(void);

/* The signals the kernel will use to ask for the VT and give it back. */
int	seat_vt_relsig(void);
int	seat_vt_acqsig(void);

/*
 * The kernel is asking us to leave.  Tell the client, drop DRM
 * master, and let the switch proceed.
 */
void	seat_vt_release(int client_fd);

/* We have the VT again: take master back and tell the client. */
void	seat_vt_acquire(int client_fd);

/* Ask the kernel to switch; the release path then runs as usual. */
int	seat_vt_switch(int vt);

/* Put the console back the way we found it. */
void	seat_vt_teardown(void);

/* Release every device this seat opened.  Idempotent. */
void	seat_server_reset(void);

#endif /* LIBSESSION_SEAT_H */
