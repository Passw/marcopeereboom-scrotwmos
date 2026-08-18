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

#ifndef _SESSION_H_
#define _SESSION_H_

/*
 * session — namespace-based session isolation (Linux only).
 *
 * Launches a session daemon (scrotwmd) inside a mount/PID/UTS/net
 * namespace with a minimal rootfs.  The bus socket is the only
 * communication channel back to the compositor.
 *
 * The caller must have CAP_SYS_ADMIN or be running as root.
 */

#include <sys/types.h>

/* Network policy for a session.  0 is invalid (catches uninitialized). */
#define SESSION_NET_NONE	1	/* new net namespace, no connectivity */
#define SESSION_NET_LOOPBACK	2	/* loopback only */
#define SESSION_NET_HOST	3	/* share host network (no CLONE_NEWNET) */

/* Mount flags.  0 is invalid (catches uninitialized). */
#define SESSION_MOUNT_RW	1
#define SESSION_MOUNT_RO	2

/* Limits. */
#define SESSION_NAME_MAX	64
#define SESSION_PATH_MAX	1024
#define SESSION_MOUNTS_MAX	32

struct session_mount {
	const char	*src;		/* host path (caller expands ~) */
	const char	*dst;		/* path inside container */
	int		 flags;		/* SESSION_MOUNT_RO or SESSION_MOUNT_RW */
};

struct session_config {
	const char		*name;		/* "work", "banking", etc. */
	const char		*rootfs;	/* path to rootfs directory */
	const char		*socket_path;	/* unused, kept for validation */
	const char		*daemon_path;	/* path to scrotwmd inside rootfs */
	int			 gpu;		/* bind-mount render nodes? */
	int			 net;		/* SESSION_NET_* */
	struct session_mount	 mounts[SESSION_MOUNTS_MAX];
	int			 nmounts;
	int			 bus_fd;	/* set by session_launch */
};

/*
 * Validate a session config.  Returns 0 if valid, -1 on error
 * with a message written to errbuf (if non-NULL).
 */
int	session_config_validate(const struct session_config *cfg,
	    char *errbuf, size_t errlen);

/*
 * Launch a session.  Creates a socketpair for bus communication,
 * forks, enters namespaces, sets up the rootfs, and execs the
 * daemon with the bus fd.
 *
 * On success, returns the child PID and sets cfg->bus_fd to the
 * compositor's end of the socketpair.  Returns -1 on error.
 *
 * Requires CAP_SYS_ADMIN.
 */
pid_t	session_launch(struct session_config *cfg);

/*
 * Wait for a session to exit.  Returns the exit status (as from
 * waitpid), or -1 on error.
 */
int	session_wait(pid_t pid);

/*
 * Send SIGTERM to a session, wait up to timeout_ms for exit,
 * then SIGKILL if still alive.  Returns 0 if exited, -1 on error.
 */
int	session_kill(pid_t pid, int timeout_ms);

#endif /* _SESSION_H_ */
