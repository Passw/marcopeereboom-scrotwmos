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
 * driver_container — session driver using Linux namespaces.
 *
 * Wraps session_launch() / session_kill() / session_cleanup() behind
 * the session_driver interface.  This is the isolation backend.
 */

#define _GNU_SOURCE	/* unshare(2) */

#include "lib/libsession/driver.h"
#include "lib/libsession/session.h"

#include <err.h>
#include <errno.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * Verify that we can create namespaces.  A real CAP_SYS_ADMIN check
 * via capget(2) is possible but fragile across kernel versions.
 * Instead, try to unshare a UTS namespace — lightweight and definitive.
 */
static int
have_cap_sys_admin(void)
{
	pid_t	pid;
	int	status;

	pid = fork();
	if (pid < 0)
		return (0);
	if (pid == 0) {
		if (unshare(CLONE_NEWUTS) == 0)
			_exit(0);
		_exit(1);
	}
	if (waitpid(pid, &status, 0) < 0)
		return (0);
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * Ensure the cgroup root directory exists.  Non-fatal if it already
 * exists.  Returns 0 on success, -1 on error.
 */
static int
ensure_cgroup_root(void)
{
	struct stat	st;

	if (stat(SESSION_CGROUP_ROOT, &st) == 0) {
		if (S_ISDIR(st.st_mode))
			return (0);
		return (-1);
	}

	if (mkdir(SESSION_CGROUP_ROOT, 0755) != 0 && errno != EEXIST)
		return (-1);

	return (0);
}

static int
container_init(void)
{
	if (!have_cap_sys_admin()) {
		warnx("driver-container: need CAP_SYS_ADMIN");
		return (-1);
	}

	if (ensure_cgroup_root() != 0) {
		warnx("driver-container: cannot create %s",
		    SESSION_CGROUP_ROOT);
		return (-1);
	}

	return (0);
}

static pid_t
container_create(struct session_config *cfg)
{
	/*
	 * A VM is the monitor's to launch: it opens the guest's files and
	 * /dev/kvm (session_vm_files_open), which this driver never does, and
	 * a VMM in its empty root has no other way to them.
	 */
	if (cfg->kind == SESSION_KIND_VM) {
		warnx("driver-container: a vm session is the monitor's to "
		    "launch");
		return (-1);
	}
	return (session_launch(cfg));
}

static int
container_destroy(pid_t pid, const char *name, int timeout_ms)
{
	int	rv;

	/*
	 * pid <= 0 means a SIGCHLD reaper beat us to the host pid.
	 * There is nothing to signal, but the name-keyed cleanup must
	 * still run: the cgroup is the handle on whatever the
	 * namespace still holds.
	 */
	rv = 0;
	if (pid > 0)
		rv = session_kill(pid, timeout_ms, timeout_ms, NULL);
	if (session_cleanup(name) != 0)
		warnx("driver-container: cleanup failed for %s", name);
	return (rv);
}

static int
container_get_bus_fd(struct session_config *cfg)
{
	return (cfg->bus_fd);
}

const struct session_driver session_driver_container = {
	.name		= "container",
	.init		= container_init,
	.create		= container_create,
	.destroy	= container_destroy,
	.get_bus_fd	= container_get_bus_fd,
};
