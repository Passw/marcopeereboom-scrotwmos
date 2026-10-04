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

#ifndef _SESSION_DRIVER_H_
#define _SESSION_DRIVER_H_

/*
 * session_driver — pluggable session isolation backend.
 *
 * Two orthogonal axes: display backends handle rendering (x11, wayland,
 * macOS), session drivers handle isolation (none, container, vm).
 *
 * The compositor calls create() to launch a session, gets the bus fd
 * via get_bus_fd(), speaks the bus protocol.  What changes between
 * drivers is how the session process is started and isolated — the
 * bus protocol is the same regardless.
 *
 * driver-none:      fork+exec, no namespaces, no isolation.
 * driver-container: Linux namespaces (mount/PID/UTS/IPC/net/cgroup).
 * driver-vm:        KVM ioctls, in-process VMM.
 */

#include "lib/libsession/session.h"

#include <sys/types.h>

/*
 * Session driver interface.  Each driver implements these five
 * function pointers.  The compositor holds a pointer to the
 * driver struct and calls through it.
 */
struct session_driver {
	const char	*name;

	/*
	 * One-time driver initialization.  Called once at compositor
	 * startup.  Returns 0 on success, -1 on error.
	 *
	 * container: verifies CAP_SYS_ADMIN, creates cgroup root.
	 * none: no-op, always succeeds.
	 */
	int		(*init)(void);

	/*
	 * Launch a session.  Populates cfg->bus_fd with the
	 * compositor's end of the bus socketpair.  Returns the
	 * session PID on success, -1 on error.
	 *
	 * container: calls session_launch() (namespaces, seccomp,
	 *            cgroups, pivot_root).
	 * none: fork+exec with a socketpair, no isolation.
	 */
	pid_t		(*create)(struct session_config *cfg);

	/*
	 * Tear down a session told to end by its SHUTDOWN: waits up
	 * to timeout_ms for its own end, then sends SIGTERM, waits up
	 * to timeout_ms again, then SIGKILL.  Cleans up cgroup if any.
	 * Returns 0 on success, -1 on error.
	 */
	int		(*destroy)(pid_t pid, const char *name,
			    int timeout_ms);

	/*
	 * Get the bus fd for a session.  Only valid after create()
	 * succeeds.  Returns the fd, or -1 on error.
	 *
	 * This is a convenience — create() already sets cfg->bus_fd.
	 * Exists so callers can get the fd without keeping a pointer
	 * to the config.
	 */
	int		(*get_bus_fd)(struct session_config *cfg);
};

/* Built-in drivers. */
extern const struct session_driver	session_driver_none;
extern const struct session_driver	session_driver_container;
extern const struct session_driver	session_driver_privsep;

/*
 * Look up a driver by name.  Returns NULL for unknown names.
 */
const struct session_driver	*session_driver_lookup(const char *name);

#endif /* _SESSION_DRIVER_H_ */
