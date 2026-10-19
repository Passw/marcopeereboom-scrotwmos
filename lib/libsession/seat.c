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
 * The monitor as seat provider: device opening.
 *
 * open_device takes a path chosen by the client.  The client is our
 * own compositor, but it is also the process that parses every byte
 * a Wayland client sends, so it is the one we assume compromised.
 * A monitor that opens whatever path it is handed is a root open(2)
 * oracle with extra steps.
 */

#define _GNU_SOURCE		/* struct ucred, SO_PEERCRED */

#include "lib/libsession/seat.h"
#include "lib/libsession/seat_proto.h"

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>

#include <linux/kd.h>
#include <linux/vt.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/libcompat/strl.h"

/*
 * Linux device majors.  DRM is 226 (drivers/gpu/drm), input is 13
 * (drivers/input).  These are fixed by Documentation/admin-guide/
 * devices.txt and have not moved in the lifetime of either
 * subsystem.
 */
#define SEAT_MAJOR_DRM		226
#define SEAT_MAJOR_INPUT	13

/* How long root will wait on a client that has stopped talking. */
#define SEAT_CLIENT_TIMEOUT_S	10

/*
 * Permitted name shapes.  This is the cheap half of the check: it
 * keeps the obvious nonsense out before we open anything.  The
 * expensive half — what the descriptor actually turned out to be —
 * is the half that decides.
 */
static const char *const seat_prefixes[] = {
	"/dev/dri/",
	"/dev/input/",
};

/*
 * No directory traversal, no relative paths, no games with "..".
 * The path must sit directly in a permitted directory: one segment,
 * no separators of its own.
 */
static int
seat_path_permitted(const char *path)
{
	const char	*rest;
	size_t		 i, len;

	if (path == NULL || path[0] != '/')
		return (0);
	if (strstr(path, "/..") != NULL || strstr(path, "//") != NULL)
		return (0);

	for (i = 0; i < sizeof(seat_prefixes) / sizeof(seat_prefixes[0]);
	    i++) {
		len = strlen(seat_prefixes[i]);
		if (strncmp(path, seat_prefixes[i], len) != 0)
			continue;
		rest = path + len;
		if (rest[0] == '\0')
			return (0);
		/* One segment only: the node itself, nothing below it. */
		if (strchr(rest, '/') != NULL)
			return (0);
		return (1);
	}
	return (0);
}

int
seat_open_device(const char *path)
{
	struct stat	sb;
	int		fd, major_ok;

	if (!seat_path_permitted(path)) {
		errno = EACCES;
		return (-1);
	}

	/*
	 * O_NOFOLLOW on the final component and O_NOCTTY so a tty
	 * node can never become our controlling terminal.  The open
	 * itself is not the authorisation — the fstat below is.
	 */
	fd = open(path, O_RDWR | O_CLOEXEC | O_NOCTTY | O_NOFOLLOW |
	    O_NONBLOCK);
	if (fd == -1)
		return (-1);

	if (fstat(fd, &sb) != 0) {
		(void)close(fd);
		errno = EACCES;
		return (-1);
	}

	/*
	 * The descriptor decides.  A symlink dodge, a bind mount, or a
	 * device node someone dropped into /dev/input all answer the
	 * same question here: what is this object, really.
	 */
	major_ok = (major(sb.st_rdev) == SEAT_MAJOR_DRM ||
	    major(sb.st_rdev) == SEAT_MAJOR_INPUT);
	if (!S_ISCHR(sb.st_mode) || !major_ok) {
		(void)close(fd);
		errno = EACCES;
		return (-1);
	}

	return (fd);
}

/* ------------------------------------------------------------------ */
/* The seat server                                                     */
/* ------------------------------------------------------------------ */

/*
 * libseat closes devices by the id we hand out, so the ids have to
 * mean something to us for as long as the client holds them.  A flat
 * table bounded by the protocol's own limit: the client cannot ask
 * for more than it is allowed to have, and a leak is bounded by the
 * table rather than by the client's imagination.
 */
static struct {
	int	fd;
	int	id;
} seat_devices[SEAT_MAX_SEAT_DEVICES];

static int	seat_next_id = 1;
static int	seat_table_ready;

/*
 * A zeroed table would say every slot holds descriptor 0, and 0 is a
 * descriptor like any other — it is only ever stdin by convention.
 * Say what empty means once, explicitly, instead of relying on the
 * monitor happening to hold its stdin open.
 */
static void
seat_table_init(void)
{
	size_t	i;

	if (seat_table_ready)
		return;
	for (i = 0; i < SEAT_MAX_SEAT_DEVICES; i++) {
		seat_devices[i].fd = -1;
		seat_devices[i].id = 0;
	}
	seat_table_ready = 1;
}

/* Is this id live?  Used to keep the counter from reissuing one. */
static int
seat_id_in_use(int id)
{
	size_t	i;

	for (i = 0; i < SEAT_MAX_SEAT_DEVICES; i++) {
		if (seat_devices[i].fd != -1 && seat_devices[i].id == id)
			return (1);
	}
	return (0);
}

static int
seat_device_add(int fd)
{
	size_t	i;
	int	tries;

	seat_table_init();
	for (i = 0; i < SEAT_MAX_SEAT_DEVICES; i++) {
		if (seat_devices[i].fd != -1)
			continue;
		/*
		 * The counter wraps eventually; handing back an id the
		 * client still holds would make its next close free
		 * somebody else's device.  Skip the live ones.
		 */
		for (tries = 0; tries <= SEAT_MAX_SEAT_DEVICES; tries++) {
			if (seat_next_id < 1)
				seat_next_id = 1;
			if (!seat_id_in_use(seat_next_id))
				break;
			seat_next_id++;
		}
		if (tries > SEAT_MAX_SEAT_DEVICES)
			return (-1);
		seat_devices[i].fd = fd;
		seat_devices[i].id = seat_next_id++;
		return (seat_devices[i].id);
	}
	return (-1);
}

static int
seat_device_del(int id)
{
	size_t	i;

	seat_table_init();
	for (i = 0; i < SEAT_MAX_SEAT_DEVICES; i++) {
		if (seat_devices[i].id != id || seat_devices[i].fd == -1)
			continue;
		(void)close(seat_devices[i].fd);
		seat_devices[i].fd = -1;
		seat_devices[i].id = 0;
		return (0);
	}
	return (-1);
}

void
seat_server_reset(void)
{
	size_t	i;

	seat_table_init();
	for (i = 0; i < SEAT_MAX_SEAT_DEVICES; i++) {
		if (seat_devices[i].fd != -1)
			(void)close(seat_devices[i].fd);
		seat_devices[i].fd = -1;
		seat_devices[i].id = 0;
	}
}

/* Read exactly n bytes or fail; a short read here is a dead client. */
static int
seat_readn(int fd, void *buf, size_t n)
{
	uint8_t	*p = buf;
	ssize_t	 r;

	while (n > 0) {
		r = read(fd, p, n);
		if (r == -1 && errno == EINTR)
			continue;
		/*
		 * EAGAIN here is the receive timeout expiring, not a
		 * non-blocking socket: it means the client announced
		 * more than it sent.  Treat it as the hangup it is.
		 */
		if (r <= 0)
			return (-1);
		p += r;
		n -= (size_t)r;
	}
	return (0);
}

static int
seat_writen(int fd, const void *buf, size_t n)
{
	const uint8_t	*p = buf;
	ssize_t		 w;

	while (n > 0) {
		w = write(fd, p, n);
		if (w == -1 && errno == EINTR)
			continue;
		if (w <= 0)
			return (-1);
		p += w;
		n -= (size_t)w;
	}
	return (0);
}

/* A bare header with no body: PONG, SEAT_CLOSED, ENABLE_SEAT. */
static int
seat_send_bare(int fd, uint16_t opcode)
{
	struct seat_proto_header	hdr;

	hdr.opcode = opcode;
	hdr.size = 0;
	return (seat_writen(fd, &hdr, sizeof(hdr)));
}

static int
seat_send_error(int fd, int code)
{
	struct seat_proto_header	hdr;
	struct seat_proto_error		body;

	hdr.opcode = SEAT_SERVER_ERROR;
	hdr.size = sizeof(body);
	body.error_code = code;
	if (seat_writen(fd, &hdr, sizeof(hdr)) != 0)
		return (-1);
	return (seat_writen(fd, &body, sizeof(body)));
}

/*
 * The reply that carries a descriptor.  The fd rides in ancillary
 * data beside the body, which is the only reason this protocol needs
 * a unix socket at all.
 */
static int
seat_send_device(int fd, int device_id, int payload_fd)
{
	struct seat_proto_header	hdr;
	struct seat_proto_device_opened	body;
	struct msghdr			msg;
	struct cmsghdr			*cmsg;
	struct iovec			iov[2];
	union {
		char			buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr		align;
	} u;
	ssize_t				n;

	hdr.opcode = SEAT_SERVER_DEVICE_OPENED;
	hdr.size = sizeof(body);
	body.device_id = device_id;

	iov[0].iov_base = &hdr;
	iov[0].iov_len = sizeof(hdr);
	iov[1].iov_base = &body;
	iov[1].iov_len = sizeof(body);

	memset(&msg, 0, sizeof(msg));
	memset(&u, 0, sizeof(u));
	msg.msg_iov = iov;
	msg.msg_iovlen = 2;
	msg.msg_control = u.buf;
	msg.msg_controllen = sizeof(u.buf);

	cmsg = CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cmsg), &payload_fd, sizeof(int));

	do {
		n = sendmsg(fd, &msg, 0);
	} while (n == -1 && errno == EINTR);

	return (n == (ssize_t)(sizeof(hdr) + sizeof(body)) ? 0 : -1);
}

/*
 * SEAT_OPENED carries the seat's name, and libseat checks that the
 * declared length matches the rest of the message exactly.  The name
 * includes its NUL: older servers omitted it and the client still
 * carries the workaround, but there is no reason to be the reason
 * that workaround exists.
 */
static int
seat_send_opened(int fd)
{
	static const char		name[] = "seat0";
	struct seat_proto_header	hdr;
	struct seat_proto_seat_opened	body;

	body.seat_name_len = (uint16_t)sizeof(name);
	hdr.opcode = SEAT_SERVER_SEAT_OPENED;
	hdr.size = (uint16_t)(sizeof(body) + sizeof(name));

	if (seat_writen(fd, &hdr, sizeof(hdr)) != 0 ||
	    seat_writen(fd, &body, sizeof(body)) != 0 ||
	    seat_writen(fd, name, sizeof(name)) != 0)
		return (-1);
	return (0);
}

static int
seat_handle_open_device(int fd, uint16_t size)
{
	struct seat_proto_open_device	req;
	char				path[SEAT_MAX_PATH_LEN];
	int				dev, id;

	if (size < sizeof(req) || size - sizeof(req) > sizeof(path))
		return (-1);
	if (seat_readn(fd, &req, sizeof(req)) != 0)
		return (-1);
	if (req.path_len != size - sizeof(req) ||
	    req.path_len == 0 || req.path_len > sizeof(path))
		return (-1);
	if (seat_readn(fd, path, req.path_len) != 0)
		return (-1);

	/* The client declares a length; we insist on the terminator. */
	if (path[req.path_len - 1] != '\0')
		return (seat_send_error(fd, EINVAL));

	dev = seat_open_device(path);
	if (dev == -1)
		return (seat_send_error(fd, errno == 0 ? EACCES : errno));

	id = seat_device_add(dev);
	if (id == -1) {
		(void)close(dev);
		return (seat_send_error(fd, EMFILE));
	}

	if (seat_send_device(fd, id, dev) != 0) {
		(void)seat_device_del(id);
		return (-1);
	}
	return (0);
}

static int
seat_handle_close_device(int fd, uint16_t size)
{
	struct seat_proto_close_device	req;

	if (size != sizeof(req) || seat_readn(fd, &req, sizeof(req)) != 0)
		return (-1);
	if (seat_device_del(req.device_id) != 0)
		return (seat_send_error(fd, ENOENT));
	return (seat_send_bare(fd, SEAT_SERVER_DEVICE_CLOSED));
}

/* Read and throw away a body we have no use for. */
static int
seat_drain(int fd, uint16_t size)
{
	char	buf[64];
	size_t	n;

	while (size > 0) {
		n = size > sizeof(buf) ? sizeof(buf) : size;
		if (seat_readn(fd, buf, n) != 0)
			return (-1);
		size -= (uint16_t)n;
	}
	return (0);
}

/*
 * The socket lives in a directory we own, mode 0700, so the only
 * process that can even reach the socket inode is the user we are
 * about to become.  The socket itself is 0600 for the same reason:
 * this is not a system service and has exactly one legitimate
 * client.
 */
int
seat_server_listen(uid_t uid, gid_t gid)
{
	struct sockaddr_un	addr;
	int			fd;

	if (mkdir(SEAT_SOCK_DIR, 0700) != 0 && errno != EEXIST)
		return (-1);
	if (chown(SEAT_SOCK_DIR, uid, gid) != 0)
		return (-1);

	/*
	 * A stale socket from a compositor that died is not a reason
	 * to refuse to start; nothing else may hold this name.
	 */
	if (unlink(SEAT_SOCK_PATH) != 0 && errno != ENOENT)
		return (-1);

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd == -1)
		return (-1);

	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	if (strlcpy(addr.sun_path, SEAT_SOCK_PATH, sizeof(addr.sun_path)) >=
	    sizeof(addr.sun_path)) {
		(void)close(fd);
		errno = ENAMETOOLONG;
		return (-1);
	}

	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
	    chmod(SEAT_SOCK_PATH, 0600) != 0 ||
	    chown(SEAT_SOCK_PATH, uid, gid) != 0 ||
	    listen(fd, 1) != 0) {
		(void)close(fd);
		(void)unlink(SEAT_SOCK_PATH);
		return (-1);
	}
	return (fd);
}

int
seat_server_accept(int listen_fd, pid_t peer)
{
	struct ucred	cred;
	struct timeval	tv;
	socklen_t	len = sizeof(cred);
	int		fd;

	do {
		fd = accept(listen_fd, NULL, NULL);
	} while (fd == -1 && errno == EINTR);
	if (fd == -1)
		return (-1);
	/*
	 * The compositor's pid alone: the kernel's record of the peer at
	 * its connect.  The pid cannot be reused while the monitor has not
	 * reaped it, and once reaped peer is -1, so nothing matches.
	 */
	if (peer <= 0 || getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred,
	    &len) != 0 || len != sizeof(cred) || cred.pid != peer) {
		(void)close(fd);
		return (-1);
	}
	if (fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
		(void)close(fd);
		return (-1);
	}

	/*
	 * The monitor is root and the client is not, so the client
	 * does not get to decide how long root waits.  A header
	 * announcing a body that never arrives would otherwise park
	 * the monitor in read(2) forever, and the monitor is also the
	 * thing that answers session create and destroy — one stalled
	 * compositor would take the whole session tree with it.
	 * Bounded instead: a client that goes quiet mid-message is a
	 * client we stop talking to.
	 */
	tv.tv_sec = SEAT_CLIENT_TIMEOUT_S;
	tv.tv_usec = 0;
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
	    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}

int
seat_server_dispatch(int client_fd)
{
	struct seat_proto_header	hdr;

	if (seat_readn(client_fd, &hdr, sizeof(hdr)) != 0)
		return (-1);

	switch (hdr.opcode) {
	case SEAT_CLIENT_OPEN_SEAT:
		if (seat_drain(client_fd, hdr.size) != 0)
			return (-1);
		if (seat_send_opened(client_fd) != 0)
			return (-1);
		/*
		 * Nothing is active until the seat says so, and wlroots
		 * will not modeset an inactive session.  We hold the
		 * only VT there is, so it is active the moment it opens.
		 */
		return (seat_send_bare(client_fd, SEAT_SERVER_ENABLE_SEAT));
	case SEAT_CLIENT_OPEN_DEVICE:
		return (seat_handle_open_device(client_fd, hdr.size));
	case SEAT_CLIENT_CLOSE_DEVICE:
		return (seat_handle_close_device(client_fd, hdr.size));
	case SEAT_CLIENT_PING:
		if (seat_drain(client_fd, hdr.size) != 0)
			return (-1);
		return (seat_send_bare(client_fd, SEAT_SERVER_PONG));
	case SEAT_CLIENT_CLOSE_SEAT:
		if (seat_drain(client_fd, hdr.size) != 0)
			return (-1);
		seat_server_reset();
		return (seat_send_bare(client_fd, SEAT_SERVER_SEAT_CLOSED));
	case SEAT_CLIENT_DISABLE_SEAT:
		if (seat_drain(client_fd, hdr.size) != 0)
			return (-1);
		return (seat_send_bare(client_fd, SEAT_SERVER_SEAT_DISABLED));
	case SEAT_CLIENT_SWITCH_SESSION: {
		struct seat_proto_switch_session	req;

		if (hdr.size != sizeof(req) ||
		    seat_readn(client_fd, &req, sizeof(req)) != 0)
			return (-1);
		/*
		 * Without a VT there is nothing to switch to, and
		 * saying so beats pretending: a silent success would
		 * leave the client believing it had changed console.
		 */
		if (seat_vt_switch(req.session) != 0)
			return (seat_send_error(client_fd,
			    errno == 0 ? ENOSYS : errno));
		/*
		 * The kernel now raises the release signal, and the
		 * usual path runs.  Answering the switch here reports
		 * that the request was accepted, not that the console
		 * has already changed hands.
		 */
		return (seat_send_bare(client_fd,
		    SEAT_SERVER_SESSION_SWITCHED));
	}
	default:
		return (-1);
	}
}

/* ------------------------------------------------------------------ */
/* VT management (BYOL only)                                           */
/* ------------------------------------------------------------------ */

/*
 * DRM master, by ioctl rather than by linking libdrm.  Two numbers
 * and no dependency; libdrm would arrive in the privileged process
 * for the sake of a pair of _IO()s.
 */
#define SEAT_DRM_IOCTL_BASE	'd'
#define SEAT_DRM_SET_MASTER	_IO(SEAT_DRM_IOCTL_BASE, 0x1e)
#define SEAT_DRM_DROP_MASTER	_IO(SEAT_DRM_IOCTL_BASE, 0x1f)

/* The signals the kernel raises to ask for, and return, the VT. */
#define SEAT_VT_RELSIG		SIGUSR1
#define SEAT_VT_ACQSIG		SIGUSR2

static int	seat_vt_fd = -1;
static int	seat_vt_num;
static int	seat_vt_kd_saved = -1;
static int	seat_vt_kb_saved = -1;	/* its keyboard mode, KDGKBMODE */

int
seat_vt_relsig(void)
{
	return (SEAT_VT_RELSIG);
}

int
seat_vt_acqsig(void)
{
	return (SEAT_VT_ACQSIG);
}

/*
 * Master follows the file description, not the descriptor, so
 * dropping it on our copy drops it for the compositor holding the
 * other one.  That is the whole reason the monitor keeps a copy of
 * every descriptor it hands out.
 */
static void
seat_drm_master(int enable)
{
	struct stat	sb;
	size_t		i;

	seat_table_init();
	for (i = 0; i < SEAT_MAX_SEAT_DEVICES; i++) {
		if (seat_devices[i].fd == -1)
			continue;
		if (fstat(seat_devices[i].fd, &sb) != 0 ||
		    major(sb.st_rdev) != SEAT_MAJOR_DRM)
			continue;
		(void)ioctl(seat_devices[i].fd, enable ?
		    SEAT_DRM_SET_MASTER : SEAT_DRM_DROP_MASTER, 0);
	}
}

int
seat_vt_setup(void)
{
	struct vt_mode	 mode;
	char		 path[32];
	const char	*env;
	char		*end;
	long		 vt;

	env = getenv("SWM_VT");
	if (env == NULL || *env == '\0')
		return (-1);

	errno = 0;
	vt = strtol(env, &end, 10);
	if (errno != 0 || *end != '\0' || vt < 1 || vt > 63)
		return (-1);

	if (snprintf(path, sizeof(path), "/dev/tty%ld", vt) >=
	    (int)sizeof(path))
		return (-1);

	seat_vt_fd = open(path, O_RDWR | O_CLOEXEC | O_NOCTTY);
	if (seat_vt_fd == -1)
		return (-1);

	/*
	 * Stop the kernel drawing text on a console the compositor is
	 * about to scan out.  Remember what it was, so a crash on the
	 * way back does not leave a console that accepts input and
	 * shows nothing.
	 */
	if (ioctl(seat_vt_fd, KDGETMODE, &seat_vt_kd_saved) != 0)
		seat_vt_kd_saved = -1;
	(void)ioctl(seat_vt_fd, KDSETMODE, KD_GRAPHICS);

	/*
	 * And stop it taking keys: the kernel's own keyboard handler reads
	 * every input device, one the compositor refused too, and its
	 * Alt+Fn would switch the VT behind the compositor's back -- and
	 * open the stamps' window on the return.  The
	 * compositor's own keys switch it from here.
	 */
	if (ioctl(seat_vt_fd, KDGKBMODE, &seat_vt_kb_saved) != 0)
		seat_vt_kb_saved = -1;
	(void)ioctl(seat_vt_fd, KDSKBMODE, K_OFF);

	/*
	 * VT_PROCESS means the kernel asks before switching instead of
	 * switching and telling us afterwards.  Asking is the only
	 * reason any of this works: it is the window in which the
	 * compositor gets to let go of the GPU.
	 */
	memset(&mode, 0, sizeof(mode));
	mode.mode = VT_PROCESS;
	mode.waitv = 0;
	mode.relsig = SEAT_VT_RELSIG;
	mode.acqsig = SEAT_VT_ACQSIG;
	if (ioctl(seat_vt_fd, VT_SETMODE, &mode) != 0) {
		if (seat_vt_kd_saved != -1)
			(void)ioctl(seat_vt_fd, KDSETMODE, seat_vt_kd_saved);
		(void)ioctl(seat_vt_fd, KDSKBMODE, seat_vt_kb_saved != -1 ?
		    seat_vt_kb_saved : K_UNICODE);
		(void)close(seat_vt_fd);
		seat_vt_fd = -1;
		return (-1);
	}

	seat_vt_num = (int)vt;
	return (seat_vt_num);
}

void
seat_vt_release(int client_fd)
{
	if (seat_vt_fd == -1)
		return;

	/*
	 * Order matters and is not negotiable.  The client is told
	 * first so it can stop drawing, master is dropped second, and
	 * only then does the kernel get its answer.  Acknowledging
	 * first would hand the console to the next session while we
	 * still owned the GPU.
	 */
	if (client_fd >= 0)
		(void)seat_send_bare(client_fd, SEAT_SERVER_DISABLE_SEAT);
	seat_drm_master(0);
	(void)ioctl(seat_vt_fd, VT_RELDISP, 1);
}

void
seat_vt_acquire(int client_fd)
{
	if (seat_vt_fd == -1)
		return;

	(void)ioctl(seat_vt_fd, VT_RELDISP, VT_ACKACQ);
	seat_drm_master(1);
	if (client_fd >= 0)
		(void)seat_send_bare(client_fd, SEAT_SERVER_ENABLE_SEAT);
}

int
seat_vt_switch(int vt)
{
	if (seat_vt_fd == -1 || vt < 1 || vt > 63) {
		errno = ENOSYS;
		return (-1);
	}
	if (ioctl(seat_vt_fd, VT_ACTIVATE, vt) != 0)
		return (-1);
	return (0);
}

void
seat_vt_teardown(void)
{
	struct vt_mode	mode;

	if (seat_vt_fd == -1)
		return;

	/*
	 * Hand the console back in the state we found it.  A monitor
	 * that dies owning a KD_GRAPHICS console leaves a machine that
	 * looks off and is not.
	 */
	memset(&mode, 0, sizeof(mode));
	mode.mode = VT_AUTO;
	(void)ioctl(seat_vt_fd, VT_SETMODE, &mode);
	if (seat_vt_kd_saved != -1)
		(void)ioctl(seat_vt_fd, KDSETMODE, seat_vt_kd_saved);
	else
		(void)ioctl(seat_vt_fd, KDSETMODE, KD_TEXT);
	(void)ioctl(seat_vt_fd, KDSKBMODE, seat_vt_kb_saved != -1 ?
	    seat_vt_kb_saved : K_UNICODE);
	(void)close(seat_vt_fd);
	seat_vt_fd = -1;
}
