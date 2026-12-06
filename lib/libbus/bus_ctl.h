/*
 * Copyright (c) 2026 Marco Peereboom <marco@scrotwmos.org>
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

#ifndef _BUS_CTL_H_
#define _BUS_CTL_H_

/*
 * bus_ctl -- the compositor's control socket, its path and its door
 * (scrotwmctl(1)).  A path socket in $XDG_RUNTIME_DIR,
 * never abstract and never TCP, mode 0600 in a directory the run script
 * made 0700 (installer/fill.c); and every peer checked by SO_PEERCRED,
 * the compositor's own uid alone.  The framing on it is libbus's
 * (bus_conn.h), the roles BUS_ROLE_CTL_SERVER and BUS_ROLE_CTL_CLIENT.
 */

#include <stddef.h>
#include <sys/types.h>
#include <sys/un.h>

/* The socket's name in $XDG_RUNTIME_DIR, and the room for its path. */
#define BUS_CTL_SOCK_NAME	"ctl"
#define BUS_CTL_PATH_MAX	sizeof(((struct sockaddr_un *)0)->sun_path)

/*
 * $XDG_RUNTIME_DIR/ctl into buf: 0, or -1 when the variable is unset,
 * not an absolute path, or the path does not fit a sockaddr_un.
 */
int	bus_ctl_path(char *buf, size_t len);
/* The same for a socket of another name there (scrotwmd's open). */
int	bus_ctl_path_of(const char *name, char *buf, size_t len);

/*
 * Listen on path, nonblocking and close-on-exec, mode 0600: a socket
 * left there by a compositor gone (none answers it) is removed first, one
 * that answers is not.  The fd, or -1 (errno set; EADDRINUSE: one
 * answers).
 */
int	bus_ctl_listen(const char *path);

/* Connect to path, blocking, close-on-exec.  The fd, or -1. */
int	bus_ctl_connect(const char *path);

/*
 * Whether fd's peer runs as uid (SO_PEERCRED): 0, its pid into *pid
 * unless pid is NULL; or -1.
 */
int	bus_ctl_peer(int fd, uid_t uid, pid_t *pid);

#endif /* _BUS_CTL_H_ */
