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
 * The session's D-Bus system bus.  Its own file so the guest agent, a
 * static build that links only a handful of libsession objects, can
 * carry it without dragging in the whole launcher.
 */

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libcompat/closefrom.h"
#include "lib/libsession/session.h"
#include "lib/libsession/session_uid.h"

#define DBUS_DAEMON		"/usr/bin/dbus-daemon"
#define DBUS_DIR		"/run/dbus"
#define DBUS_SYSTEM_ADDRESS	"unix:path=" DBUS_DIR "/system_bus_socket"

/*
 * Copy a real /etc file onto the /run tmpfs with one line appended, then
 * bind the copy over the original.  Per session, so nothing in the
 * shared rootfs is touched, and read-only /etc is no obstacle: a bind is
 * a mount-table change, not a write to the file's filesystem.  Once
 * bound, real is the copy (one inode): a later line is appended to it,
 * never truncating it to that line alone.
 */
static void
overlay_append(const char *real, const char *tmp, const char *line)
{
	struct stat	 si, so;
	FILE		*in, *out;
	char		 buf[1024];
	size_t		 n;
	int		 readbad, fd;

	/*
	 * The copy must be complete, or a passwd cut short (or holding only
	 * the one appended line, on an open failure) would be bound live
	 * over the real one -- root or the session uid's own record gone
	 * from the session's view, and with the last no bus: dbus-daemon
	 * cannot start as a uid it cannot name.  Any read failure aborts
	 * the overlay before the bind; the file stays as it was.  Neither
	 * is opened through a link: root reads the root's own passwd, and
	 * writes its own /run.
	 */
	in = (fd = open(real, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) == -1 ? NULL :
	    fdopen(fd, "r");
	if (in == NULL) {
		if (fd != -1)
			(void)close(fd);
		warn("user: %s", real);
		return;
	}
	out = (fd = open(tmp, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
	    0644)) == -1 ? NULL : fdopen(fd, "w");
	if (out == NULL || fstat(fileno(in), &si) != 0 ||
	    fstat(fileno(out), &so) != 0) {
		warn("user: %s", tmp);
		if (out != NULL)
			(void)fclose(out);
		else if (fd != -1)
			(void)close(fd);
		(void)fclose(in);
		return;
	}
	/* Bound already: real is the copy; the line goes on its end. */
	if (si.st_dev == so.st_dev && si.st_ino == so.st_ino) {
		(void)fclose(in);
		if (fseek(out, 0, SEEK_END) != 0 || fputs(line, out) == EOF ||
		    fclose(out) != 0)
			warn("user: append %s", tmp);
		return;
	}
	if (ftruncate(fileno(out), 0) != 0) {
		warn("user: %s", tmp);
		(void)fclose(out);
		(void)fclose(in);
		return;
	}
	/* 0644, not whatever the ambient umask leaves: a passwd bound
	 * group- or world-writable is a rewrite the dropped uid could do. */
	(void)fchmod(fileno(out), 0644);
	while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
		(void)fwrite(buf, 1, n, out);
	readbad = ferror(in);
	(void)fclose(in);
	(void)fputs(line, out);
	if (readbad || ferror(out) || fclose(out) != 0) {
		warn("user: copy %s", real);
		return;
	}
	if (mount(tmp, real, NULL, MS_BIND, NULL) != 0)
		warn("user: bind %s", real);
}

/*
 * Has path a record named name (a line "name:...")?  Read, not asked of
 * NSS: the guest's agent is static.  A file that does not open has none.
 */
static int
record_named(const char *path, const char *name)
{
	FILE	*f;
	char	 l[1024];
	size_t	 n = strlen(name);
	int	 fd, has = 0;

	if ((fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) == -1 ||
	    (f = fdopen(fd, "r")) == NULL) {
		if (fd != -1)
			(void)close(fd);
		return (0);
	}
	while (!has && fgets(l, sizeof(l), f) != NULL)
		has = strncmp(l, name, n) == 0 && l[n] == ':';
	(void)fclose(f);
	return (has);
}

/*
 * Give the session's synthetic uid a passwd and group record.  A
 * container or VM runs its programs as a uid that is not in the rootfs
 * /etc/passwd, and dbus-daemon drops a client whose uid it cannot
 * resolve -- so a browser never reaches the system bus.  getpwuid across
 * the userland wants the same.  home and shell make it a real user (a
 * session with a home: its HOME and its shell); NULL keeps "/" and
 * nologin, a uid that is only a name.  Best-effort; must run as root,
 * after the runtime mounts (/run is where the copies go), before the bus
 * and apps.
 */
void
session_user_ensure(uid_t uid, gid_t gid, const char *name, const char *home,
    const char *shell)
{
	char	line[256 + 2 * SESSION_PATH_MAX];
	int	r;

	if (uid == 0 || name == NULL || name[0] == '\0')
		return;
	/*
	 * A colon or newline would shift the record's fields: then the uid is
	 * only a name, as before -- the record itself must not go missing.
	 */
	if ((home != NULL && strpbrk(home, ":\n") != NULL) ||
	    (shell != NULL && strpbrk(shell, ":\n") != NULL))
		home = shell = NULL;
	r = snprintf(line, sizeof(line), "%s:x:%u:%u:%s:%s:%s\n",
	    name, (unsigned)uid, (unsigned)gid, name,
	    home != NULL ? home : "/", shell != NULL ? shell : "/sbin/nologin");
	if (r > 0 && (size_t)r < sizeof(line))
		overlay_append("/etc/passwd", "/run/.passwd", line);
	r = snprintf(line, sizeof(line), "%s:x:%u:\n", name, (unsigned)gid);
	if (r > 0 && (size_t)r < sizeof(line))
		overlay_append("/etc/group", "/run/.group", line);
}

void
session_share_names(const char *peers, gid_t gid, uid_t self)
{
	char		 buf[SESSION_SHARE_PEERS_MAX];
	char		 grp[SESSION_SHARE_PEERS_MAX];
	char		 line[SESSION_SHARE_PEERS_MAX + 64], *last, *w, *c;
	unsigned long	 u;
	size_t		 off = 0;
	int		 n;

	if (!session_peers_ok(peers) ||
	    strlcpy(buf, peers, sizeof(buf)) >= sizeof(buf))
		return;
	grp[0] = '\0';
	for (w = strtok_r(buf, ",", &last); w != NULL;
	    w = strtok_r(NULL, ",", &last)) {
		/* session_peers_ok took it: a name, ':', a uid. */
		c = strchr(w, ':');
		*c++ = '\0';
		u = strtoul(c, NULL, 10);
		/* A peer is named by no name the root has already. */
		if ((uid_t)u != self && !record_named("/etc/passwd", w) &&
		    strcmp(w, SESSION_SHARE_GROUP) != 0)
			session_user_ensure((uid_t)u, (gid_t)u, w, NULL, NULL);
		n = snprintf(grp + off, sizeof(grp) - off, "%s%s",
		    off ? "," : "", w);
		if (n > 0 && (size_t)n < sizeof(grp) - off)
			off += (size_t)n;
	}
	n = snprintf(line, sizeof(line), SESSION_SHARE_GROUP ":x:%u:%s\n",
	    (unsigned)gid, grp);
	if (gid != 0 && n > 0 && (size_t)n < sizeof(line))
		overlay_append("/etc/group", "/run/.group", line);
}

/*
 * The bus's directory, uid's: root makes it on the /run tmpfs, so a bus
 * that runs as uid can bind its socket there.  Never one already there:
 * a link in its place would aim the socket elsewhere.  0, or -1.
 */
int
session_dbus_dir(uid_t uid, gid_t gid)
{
	if (mkdir(DBUS_DIR, 0755) != 0 ||
	    fchownat(AT_FDCWD, DBUS_DIR, uid, gid, AT_SYMLINK_NOFOLLOW) != 0)
		return (-1);
	return (0);
}

/*
 * Start a D-Bus system bus for the session.  A browser and most desktop
 * programs expect one at /run/dbus/system_bus_socket; without it they
 * spam the log ("Failed to connect to the bus") and lose whatever the
 * bus would carry (power, screensaver inhibit), and a session that is to
 * host system defaults later has nowhere to put them.  --fork returns
 * only once the bus is listening, so a program spawned after this finds
 * it ready; the daemon reparents to the session's reaper (the
 * container's PID 1, the guest's compositor), which reaps it.  It inherits
 * no fd but stdio: fd 3 is the compositor's bus.  It has no environment:
 * its address is on its command line and its user in passwd, and the
 * caller's (the launcher's, LD_PRELOAD and the host's DBUS_* among it;
 * the kernel command line's in the guest) is no business of a daemon
 * the session's programs can read, or of what it activates.
 * Best-effort: a session without a bus still runs.  Must be called
 * after the runtime mounts.
 *
 * The caller's own bus, run as the caller, with what the caller holds:
 * the session uid's, after its drop, so the root's dbus-daemon never
 * runs with more than the session's own programs have, whatever root it
 * comes from.  The root's session.conf: no <user> to switch to (the uid
 * could not), every connection of the uid's allowed, at the system bus's
 * address -- and so no system.d policy and no system-service
 * activation.  Its directory is the uid's already: root made it
 * (session_dbus_dir).  A container's starts in its app (session.c,
 * child_exec), a VM's in its compositor (guest.c, guest_compositor).
 */
void
session_dbus_system_start(void)
{
	static char *const	noenv[] = { NULL };
	pid_t			pid, r;
	int			st;

	pid = fork();
	if (pid < 0) {
		warn("dbus: fork");
		return;
	}
	if (pid == 0) {
		closefrom(3);
		execle(DBUS_DAEMON, "dbus-daemon", "--session",
		    "--address=" DBUS_SYSTEM_ADDRESS, "--fork", (char *)NULL,
		    noenv);
		_exit(127);
	}
	do {
		r = waitpid(pid, &st, 0);
	} while (r < 0 && errno == EINTR);
	/* Only inspect a status we actually received. */
	if (r < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
		warnx("dbus: the system bus did not start");
}
