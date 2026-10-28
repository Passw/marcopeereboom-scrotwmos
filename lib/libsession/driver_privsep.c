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
 * driver_privsep — session driver using the privsep monitor.
 *
 * Single-binary privsep model: the compositor (unprivileged child)
 * sends CREATE/DESTROY requests to the session monitor (root parent)
 * over a socketpair established by privsep_init().  The monitor does
 * all privileged operations and sends the bus fd back via SCM_RIGHTS.
 *
 * This is the compositor side.  See privsep.c for the monitor side.
 */

#include "lib/libsession/driver.h"
#include "lib/libsession/helper.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/net_switch.h"	/* net_sock_ok */
#include "lib/libsession/privsep.h"

#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/strl.h"
#include <unistd.h>

#include <sys/socket.h>

/* Maximum sessions the compositor tracks. */
#define MAX_PRIVSEP_SESSIONS	32

struct privsep_entry {
	char	name[SESSION_NAME_MAX];
	pid_t	session_pid;	/* container child PID (from monitor) */
	int	active;
};

static struct privsep_entry	sessions[MAX_PRIVSEP_SESSIONS];

static struct privsep_entry *
find_entry(const char *name)
{
	int	i;

	for (i = 0; i < MAX_PRIVSEP_SESSIONS; i++) {
		if (sessions[i].active &&
		    strcmp(sessions[i].name, name) == 0)
			return (&sessions[i]);
	}
	return (NULL);
}

static struct privsep_entry *
alloc_entry(void)
{
	int	i;

	for (i = 0; i < MAX_PRIVSEP_SESSIONS; i++) {
		if (!sessions[i].active)
			return (&sessions[i]);
	}
	return (NULL);
}

/* ------------------------------------------------------------------ */
/* I/O helpers (compositor side)                                      */
/* ------------------------------------------------------------------ */

/* Write exactly n bytes. */
static int
writen(int fd, const void *buf, size_t n)
{
	const uint8_t	*p;
	ssize_t		 nw;

	p = buf;
	while (n > 0) {
		nw = write(fd, p, n);
		if (nw < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		p += nw;
		n -= (size_t)nw;
	}
	return (0);
}

/* Read exactly n bytes. */
static int
readn(int fd, void *buf, size_t n)
{
	uint8_t	*p;
	ssize_t	 nr;

	p = buf;
	while (n > 0) {
		nr = read(fd, p, n);
		if (nr < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		if (nr == 0)
			return (-1);
		p += nr;
		n -= (size_t)nr;
	}
	return (0);
}

/*
 * Receive a helper_resp, optionally with SCM_RIGHTS fds: the bus's
 * into *bus_fd, and a second, a VM's frame channel
 * (doc/design-vm-frames.md, decision 3), into *frame_fd, or closed when
 * frame_fd is NULL; -1 for each that did not come.  The buffer holds
 * two; an answer with more comes with MSG_CTRUNC, and is refused.
 * Returns 0 on success, -1 on error, with nothing open.
 */
static int
recv_resp(int ctl_fd, struct helper_resp *resp, int *bus_fd, int *frame_fd)
{
	struct iovec	iov;
	struct msghdr	mh;
	union {
		struct cmsghdr	align;
		uint8_t		buf[CMSG_SPACE(2 * sizeof(int))];
	} cmsg_buf;
	struct cmsghdr	*cp;
	size_t		 i, nfd = 0;
	ssize_t		 n;
	int		 fds[2] = { -1, -1 };

	*bus_fd = -1;
	if (frame_fd != NULL)
		*frame_fd = -1;

	iov.iov_base = resp;
	iov.iov_len = sizeof(*resp);

	memset(&cmsg_buf, 0, sizeof(cmsg_buf));
	memset(&mh, 0, sizeof(mh));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cmsg_buf.buf;
	mh.msg_controllen = sizeof(cmsg_buf.buf);

	for (;;) {
		n = recvmsg(ctl_fd, &mh, MSG_CMSG_CLOEXEC);
		if (n >= 0)
			break;
		if (errno == EINTR)
			continue;
		return (-1);
	}

	/*
	 * Extract ancillary fds BEFORE checking message size.
	 * The kernel may install the SCM_RIGHTS fds with the first
	 * byte of data.  If we checked size first and returned -1,
	 * the fds would leak.  The buffer holds two: the kernel drops
	 * any further ones itself and sets MSG_CTRUNC.
	 */
	for (cp = CMSG_FIRSTHDR(&mh); cp != NULL;
	    cp = CMSG_NXTHDR(&mh, cp)) {
		if (cp->cmsg_level == SOL_SOCKET &&
		    cp->cmsg_type == SCM_RIGHTS) {
			nfd = (cp->cmsg_len - CMSG_LEN(0)) / sizeof(int);
			if (nfd > 2)
				nfd = 2;
			memcpy(fds, CMSG_DATA(cp), nfd * sizeof(int));
			break;
		}
	}

	/*
	 * A short read, or descriptors dropped for want of room (more
	 * than two): close what came, to prevent a leak.
	 */
	if (n != (ssize_t)sizeof(*resp) || (mh.msg_flags & MSG_CTRUNC) != 0) {
		for (i = 0; i < nfd; i++)
			(void)close(fds[i]);
		return (-1);
	}

	*bus_fd = fds[0];
	if (frame_fd != NULL)
		*frame_fd = fds[1];
	else if (fds[1] >= 0)
		(void)close(fds[1]);
	return (0);
}

/* ------------------------------------------------------------------ */
/* Driver vtable implementation                                       */
/* ------------------------------------------------------------------ */

static int
privsep_driver_init(void)
{
	if (privsep_monitor_fd < 0) {
		warnx("driver-privsep: not available "
		    "(compositor not started as root)");
		return (-1);
	}
	return (0);
}

static pid_t
privsep_create(struct session_config *cfg)
{
	struct privsep_entry	*entry;
	struct helper_cmd	 cmd;
	struct helper_req	 hdr;
	struct helper_resp	 resp;
	uint8_t			*strtab;
	size_t			 strtab_len;
	char			 errbuf[HELPER_ERR_MAX + 1];
	int			 bus_fd, frame_fd;

	if (cfg->name == NULL || cfg->name[0] == '\0') {
		warnx("driver-privsep: session name required");
		return (-1);
	}

	if (privsep_monitor_fd < 0) {
		warnx("driver-privsep: no monitor connection");
		return (-1);
	}

	entry = alloc_entry();
	if (entry == NULL) {
		warnx("driver-privsep: max sessions reached");
		return (-1);
	}

	/* Serialize config for the wire. */
	if (helper_req_serialize(cfg, &hdr, &strtab, &strtab_len) != 0) {
		warnx("driver-privsep: serialize failed");
		return (-1);
	}

	/* Send command header + request + string table. */
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_CREATE;

	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0 ||
	    writen(privsep_monitor_fd, &hdr, sizeof(hdr)) != 0 ||
	    (strtab_len > 0 &&
	     writen(privsep_monitor_fd, strtab, strtab_len) != 0)) {
		warnx("driver-privsep: failed to send create request");
		free(strtab);
		return (-1);
	}
	free(strtab);

	/* Receive response with bus_fd via SCM_RIGHTS. */
	if (recv_resp(privsep_monitor_fd, &resp, &bus_fd, &frame_fd) != 0) {
		warnx("driver-privsep: failed to receive response");
		return (-1);
	}

	/*
	 * The second, a VM's frame channel (doc/design-vm-frames.md,
	 * its design): kept only for a VM, and only when it is a connected
	 * SOCK_SEQPACKET end that takes descriptors; otherwise closed.  The
	 * monitor sends one only for a VM on a 3D path, the path its own
	 * choice (gpu_vmm_path), which reaches this side no other way.
	 */
	if (frame_fd >= 0 && (cfg->kind != SESSION_KIND_VM ||
	    !net_sock_ok(frame_fd, 1))) {
		(void)close(frame_fd);
		frame_fd = -1;
	}

	if (resp.magic != HELPER_MAGIC_RESP) {
		warnx("driver-privsep: bad response magic");
		if (bus_fd >= 0)
			(void)close(bus_fd);
		if (frame_fd >= 0)
			(void)close(frame_fd);
		return (-1);
	}

	if (resp.status != 0) {
		/* Close any spurious fds. */
		if (bus_fd >= 0)
			(void)close(bus_fd);
		if (frame_fd >= 0)
			(void)close(frame_fd);
		/* errlen > HELPER_ERR_MAX would desync the stream. */
		if (resp.errlen > HELPER_ERR_MAX) {
			warnx("driver-privsep: error response too large: %u",
			    resp.errlen);
			return (-1);
		}
		errbuf[0] = '\0';
		if (resp.errlen > 0)
			(void)readn(privsep_monitor_fd, errbuf, resp.errlen);
		errbuf[resp.errlen] = '\0';
		warnx("driver-privsep: monitor error: %s", errbuf);
		return (-1);
	}

	if (bus_fd < 0) {
		warnx("driver-privsep: no bus fd in response");
		return (-1);
	}

	/*
	 * Validate pid — kill(0) signals the process group,
	 * kill(-1) signals all processes.  Both are catastrophic
	 * if they leak through to a later destroy path.
	 */
	if (resp.pid <= 0) {
		warnx("driver-privsep: invalid pid in response: %d",
		    (int)resp.pid);
		(void)close(bus_fd);
		if (frame_fd >= 0)
			(void)close(frame_fd);
		return (-1);
	}

	(void)strlcpy(entry->name, cfg->name, sizeof(entry->name));
	entry->session_pid = (pid_t)resp.pid;
	entry->active = 1;

	cfg->bus_fd = bus_fd;
	cfg->gfx_frame = frame_fd >= 0 ? frame_fd : 0;

	return ((pid_t)resp.pid);
}

static int
privsep_destroy(pid_t pid, const char *name, int timeout_ms)
{
	struct privsep_entry	*entry;
	struct helper_cmd	 cmd;
	struct helper_destroy	 dreq;
	struct helper_resp	 resp;
	int			 bus_fd;

	(void)pid;

	entry = find_entry(name);
	if (entry == NULL) {
		warnx("driver-privsep: unknown session: %s", name);
		return (-1);
	}

	if (privsep_monitor_fd < 0) {
		warnx("driver-privsep: no monitor connection");
		entry->active = 0;
		return (-1);
	}

	/* Send destroy command. */
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_DESTROY;

	memset(&dreq, 0, sizeof(dreq));
	dreq.pid = entry->session_pid;
	dreq.timeout_ms = timeout_ms;
	(void)strlcpy(dreq.name, name, sizeof(dreq.name));

	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0 ||
	    writen(privsep_monitor_fd, &dreq, sizeof(dreq)) != 0) {
		warnx("driver-privsep: failed to send destroy request");
		entry->active = 0;
		return (-1);
	}

	/* Receive response. */
	if (recv_resp(privsep_monitor_fd, &resp, &bus_fd, NULL) != 0) {
		warnx("driver-privsep: failed to receive destroy response");
		entry->active = 0;
		return (-1);
	}

	/* Destroy response should not carry an fd. */
	if (bus_fd >= 0)
		(void)close(bus_fd);

	if (resp.status != 0) {
		char	errmsg[HELPER_ERR_MAX + 1];

		if (resp.errlen > HELPER_ERR_MAX) {
			warnx("driver-privsep: destroy error too large: %u",
			    resp.errlen);
			entry->active = 0;
			return (-1);
		}
		errmsg[0] = '\0';
		if (resp.errlen > 0)
			(void)readn(privsep_monitor_fd, errmsg, resp.errlen);
		errmsg[resp.errlen] = '\0';
		warnx("driver-privsep: destroy error: %s", errmsg);
		entry->active = 0;
		return (-1);
	}

	entry->active = 0;
	return (0);
}

static int
privsep_get_bus_fd(struct session_config *cfg)
{
	return (cfg->bus_fd);
}

/* ------------------------------------------------------------------ */
/* Screen-verify RPC (compositor → monitor)                           */
/* ------------------------------------------------------------------ */

/*
 * Ship the lock-screen password to the root monitor and return its
 * verdict.  The compositor holds no unlock secret; the monitor owns the
 * screen hash and answers 0 = match, nonzero = deny.  The password is a
 * secret in transit: wipe every buffer that holds it before returning,
 * on every path.
 */
int
privsep_screen_verify(const char *pass)
{
	struct helper_cmd		cmd;
	struct helper_screen_verify	body;
	struct helper_resp		resp;
	static int			warned_noverif;
	int				bus_fd, rv = -1;

	if (pass == NULL)
		return (-1);
	if (privsep_monitor_fd < 0) {
		/* Fail closed, but say why once: no monitor, no verifier. */
		if (!warned_noverif) {
			warnx("driver-privsep: no screen verifier "
			    "(no monitor)");
			warned_noverif = 1;
		}
		return (-1);
	}

	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_SCREEN_VERIFY;

	memset(&body, 0, sizeof(body));
	if (strlcpy(body.pass, pass, sizeof(body.pass)) >= sizeof(body.pass)) {
		/* Longer than the hash's input cap: it can never match. */
		explicit_bzero(&body, sizeof(body));
		return (-1);
	}

	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0 ||
	    writen(privsep_monitor_fd, &body, sizeof(body)) != 0) {
		explicit_bzero(&body, sizeof(body));
		warnx("driver-privsep: failed to send screen-verify request");
		return (-1);
	}
	explicit_bzero(&body, sizeof(body));

	/* Reply carries no fd and no error string, just the status. */
	if (recv_resp(privsep_monitor_fd, &resp, &bus_fd, NULL) != 0) {
		warnx("driver-privsep: failed to receive screen-verify response");
		return (-1);
	}
	if (bus_fd >= 0)
		(void)close(bus_fd);
	if (resp.magic != HELPER_MAGIC_RESP) {
		warnx("driver-privsep: bad screen-verify response magic");
		return (-1);
	}
	/* The reply carries no error text; any is a desynced stream. */
	if (resp.errlen != 0) {
		warnx("driver-privsep: screen-verify response has errlen %u",
		    resp.errlen);
		return (-1);
	}

	rv = (resp.status == 0) ? 0 : -1;
	return (rv);
}

/*
 * The F3 panel's lines: LOG_TAIL, of boot (0 this one, 1 the one before,
 * up to HELPER_LOG_BOOTS - 1; one past, -1 and nothing sent), the page
 * of user records before end (0: all) that hold match (NULL is ""; cut
 * to fit) and end back before the last, oldest first, into *t.  0, or
 * -1 with *t zeroed (no monitor, a broken reply).  n is capped at
 * HELPER_LOG_LINES and at total - back, and each line is made
 * NUL-terminated here whatever came.
 */
int
privsep_log_tail(uint32_t boot, uint64_t end, uint32_t back,
    const char *match, struct helper_log_tail *t)
{
	struct helper_cmd	cmd;
	struct helper_log_req	req;
	struct helper_resp	resp;
	uint32_t		i, max;
	int			fd;

	memset(t, 0, sizeof(*t));
	if (privsep_monitor_fd < 0 || boot >= HELPER_LOG_BOOTS)
		return (-1);
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_LOG_TAIL;
	memset(&req, 0, sizeof(req));
	req.end = end;
	req.back = back;
	req.boot = boot;
	if (match != NULL)
		(void)strlcpy(req.match, match, sizeof(req.match));
	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0 ||
	    writen(privsep_monitor_fd, &req, sizeof(req)) != 0) {
		warnx("driver-privsep: failed to send log-tail request");
		return (-1);
	}
	if (recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0) {
		warnx("driver-privsep: failed to receive log-tail response");
		return (-1);
	}
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.status != 0 ||
	    resp.errlen != 0 ||
	    readn(privsep_monitor_fd, t, sizeof(*t)) != 0) {
		warnx("driver-privsep: bad log-tail response");
		memset(t, 0, sizeof(*t));
		return (-1);
	}
	if (t->n > HELPER_LOG_LINES)
		t->n = HELPER_LOG_LINES;
	max = t->total > back ? t->total - back : 0;
	if (t->n > max)
		t->n = max;
	for (i = 0; i < HELPER_LOG_LINES; i++)
		t->line[i][HELPER_LOG_LINE - 1] = '\0';
	return (0);
}

/*
 * The F5 panel's network: NET_STATUS, into *s.  0, or -1 with *s zeroed
 * (no monitor, a broken reply, a state out of range).  The names are made
 * NUL-terminated and ndns capped here whatever came.
 */
int
privsep_net_status(struct helper_net_status *s)
{
	struct helper_cmd	cmd;
	struct helper_resp	resp;
	int			fd;

	memset(s, 0, sizeof(*s));
	if (privsep_monitor_fd < 0)
		return (-1);
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_NET_STATUS;
	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0) {
		warnx("driver-privsep: failed to send net-status request");
		return (-1);
	}
	if (recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0) {
		warnx("driver-privsep: failed to receive net-status response");
		return (-1);
	}
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.status != 0 ||
	    resp.errlen != 0 ||
	    readn(privsep_monitor_fd, s, sizeof(*s)) != 0 ||
	    s->uplink < HELPER_NET_UPLINK_NONE ||
	    s->uplink > HELPER_NET_UPLINK_NOT ||
	    s->trunk < HELPER_NET_TRUNK_OFF ||
	    s->trunk > HELPER_NET_TRUNK_STOP ||
	    s->dom0 < HELPER_NET_DOM0_HOST ||
	    s->dom0 > HELPER_NET_DOM0_BOUND) {
		warnx("driver-privsep: bad net-status response");
		memset(s, 0, sizeof(*s));
		return (-1);
	}
	s->uplink_name[HELPER_NET_NAME - 1] = '\0';
	s->dom0_if[HELPER_NET_NAME - 1] = '\0';
	if (s->ndns > HELPER_NET_DNS)
		s->ndns = HELPER_NET_DNS;
	return (0);
}

/*
 * The F6 panel's sessions' images: DISK_STATUS, into *s.  0, or -1 with
 * *s zeroed (no monitor, a broken reply, an n or an nimg past its bound
 * or the counts apart, a kind out of range).  The names are made
 * NUL-terminated here whatever came.
 */
int
privsep_disk_status(struct helper_disk_status *s)
{
	struct helper_cmd	cmd;
	struct helper_resp	resp;
	uint32_t		i, nimg = 0;
	int			fd;

	memset(s, 0, sizeof(*s));
	if (privsep_monitor_fd < 0)
		return (-1);
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_DISK_STATUS;
	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0) {
		warnx("driver-privsep: failed to send disk-status request");
		return (-1);
	}
	if (recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0) {
		warnx("driver-privsep: failed to receive disk-status "
		    "response");
		return (-1);
	}
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.status != 0 ||
	    resp.errlen != 0 ||
	    readn(privsep_monitor_fd, s, sizeof(*s)) != 0 ||
	    s->n > HELPER_DISK_SESSIONS)
		goto bad;
	for (i = 0; i < s->n; i++) {
		if (s->s[i].kind < HELPER_DISK_DAEMON ||
		    s->s[i].kind > HELPER_DISK_CONTAINER ||
		    s->s[i].nimg > HELPER_DISK_IMAGES)
			goto bad;
		nimg += s->s[i].nimg;
		s->s[i].name[SESSION_NAME_MAX - 1] = '\0';
	}
	if (nimg != s->nimg)
		goto bad;
	return (0);
bad:
	warnx("driver-privsep: bad disk-status response");
	memset(s, 0, sizeof(*s));
	return (-1);
}

/*
 * The F8 panel's fans: FAN_STATUS, into *s.  0, or -1 with *s zeroed (no
 * monitor, a broken reply, an n past HELPER_FANS, a chan of 0).  The
 * names are made NUL-terminated here whatever came.
 */
int
privsep_fan_status(struct helper_fan_status *s)
{
	struct helper_cmd	cmd;
	struct helper_resp	resp;
	uint32_t		i;
	int			fd;

	memset(s, 0, sizeof(*s));
	if (privsep_monitor_fd < 0)
		return (-1);
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_FAN_STATUS;
	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0) {
		warnx("driver-privsep: failed to send fan-status request");
		return (-1);
	}
	if (recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0) {
		warnx("driver-privsep: failed to receive fan-status "
		    "response");
		return (-1);
	}
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.status != 0 ||
	    resp.errlen != 0 ||
	    readn(privsep_monitor_fd, s, sizeof(*s)) != 0 ||
	    s->n > HELPER_FANS)
		goto bad;
	for (i = 0; i < s->n; i++) {
		if (s->f[i].chan == 0)
			goto bad;
		s->f[i].name[HELPER_FAN_NAME - 1] = '\0';
	}
	return (0);
bad:
	warnx("driver-privsep: bad fan-status response");
	memset(s, 0, sizeof(*s));
	return (-1);
}

/*
 * The GPUs for F9: GPU_STATUS, into *s.  0, or -1 with *s zeroed (no
 * monitor, a broken reply, a code out of range: gpu_status_check).
 */
int
privsep_gpu_status(struct helper_gpu_status *s)
{
	struct helper_cmd	cmd;
	struct helper_resp	resp;
	int			fd;

	memset(s, 0, sizeof(*s));
	if (privsep_monitor_fd < 0)
		return (-1);
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_GPU_STATUS;
	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0) {
		warnx("driver-privsep: failed to send gpu-status request");
		return (-1);
	}
	if (recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0) {
		warnx("driver-privsep: failed to receive gpu-status "
		    "response");
		return (-1);
	}
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.status != 0 ||
	    resp.errlen != 0 ||
	    readn(privsep_monitor_fd, s, sizeof(*s)) != 0 ||
	    gpu_status_check(s) != 0) {
		warnx("driver-privsep: a gpu-status reply refused");
		memset(s, 0, sizeof(*s));
		return (-1);
	}
	return (0);
}

/*
 * The firmware's versions for F8 and F1: FW_STATUS, into *s.  0, or -1
 * with *s zeroed (no monitor, a broken reply, an n past HELPER_FWS, an
 * empty what).  The strings are made NUL-terminated here whatever came.
 */
int
privsep_fw_status(struct helper_fw_status *s)
{
	struct helper_cmd	cmd;
	struct helper_resp	resp;
	uint32_t		i;
	int			fd;

	memset(s, 0, sizeof(*s));
	if (privsep_monitor_fd < 0)
		return (-1);
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_FW_STATUS;
	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0) {
		warnx("driver-privsep: failed to send fw-status request");
		return (-1);
	}
	if (recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0) {
		warnx("driver-privsep: failed to receive fw-status "
		    "response");
		return (-1);
	}
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.status != 0 ||
	    resp.errlen != 0 ||
	    readn(privsep_monitor_fd, s, sizeof(*s)) != 0 ||
	    s->n > HELPER_FWS)
		goto bad;
	for (i = 0; i < s->n; i++) {
		s->f[i].what[HELPER_FW_WHAT - 1] = '\0';
		s->f[i].ver[HELPER_FW_VER - 1] = '\0';
		s->f[i].about[HELPER_FW_ABOUT - 1] = '\0';
		if (s->f[i].what[0] == '\0')
			goto bad;
	}
	return (0);
bad:
	warnx("driver-privsep: bad fw-status response");
	memset(s, 0, sizeof(*s));
	return (-1);
}

/*
 * SLEEP: ask the monitor to sleep the machine; it answers on the wake.
 * 0, or -1 with the monitor's reason, or why it could not be asked, in
 * err.  An error's words are read whole, so the stream stays in step.
 */
int
privsep_sleep(char *err, size_t errlen)
{
	struct helper_cmd	cmd;
	struct helper_resp	resp;
	char			msg[HELPER_ERR_MAX + 1];
	int			fd;

	(void)snprintf(err, errlen, "no monitor to ask");
	if (privsep_monitor_fd < 0)
		return (-1);
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_SLEEP;
	(void)snprintf(err, errlen, "the monitor did not answer");
	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0 ||
	    recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0)
		return (-1);
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.errlen > HELPER_ERR_MAX) {
		(void)snprintf(err, errlen, "a bad answer from the monitor");
		return (-1);
	}
	if (resp.status == 0 && resp.errlen == 0)
		return (0);
	msg[0] = '\0';
	if (resp.errlen > 0 &&
	    readn(privsep_monitor_fd, msg, resp.errlen) != 0) {
		(void)snprintf(err, errlen, "the monitor did not answer");
		return (-1);
	}
	msg[resp.errlen] = '\0';
	(void)snprintf(err, errlen, "%s", msg[0] != '\0' ? msg :
	    "the monitor refused");
	return (-1);
}

/*
 * F11's state: TM_STATUS, into *s.  0, or -1 with *s zeroed (no monitor,
 * a broken reply, a count past its bound, a place state out of range).
 */
int
privsep_tm_status(struct helper_tm_status *s)
{
	struct helper_cmd	cmd;
	struct helper_resp	resp;
	uint32_t		i;
	int			fd;

	memset(s, 0, sizeof(*s));
	if (privsep_monitor_fd < 0)
		return (-1);
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_TM_STATUS;
	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0 ||
	    recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0) {
		warnx("driver-privsep: TM_STATUS: no answer");
		return (-1);
	}
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.status != 0 ||
	    resp.errlen != 0 ||
	    readn(privsep_monitor_fd, s, sizeof(*s)) != 0 ||
	    s->nfree > HELPER_TM_FREES || s->npoints > HELPER_TM_POINTS ||
	    s->src > HELPER_TM_SRC_F11 || s->place.state >
	    HELPER_PLACE_ABSENT || s->make > HELPER_TM_MAKE_REFUSED ||
	    s->ndisks > HELPER_TM_DISKS) {
		warnx("driver-privsep: bad TM_STATUS response");
		memset(s, 0, sizeof(*s));
		return (-1);
	}
	s->place.last[sizeof(s->place.last) - 1] = '\0';
	s->make_why[sizeof(s->make_why) - 1] = '\0';
	for (i = 0; i < s->ndisks; i++)
		s->disks[i].name[sizeof(s->disks[i].name) - 1] = '\0';
	return (0);
}

/* TM_SET's body b sent and answered: 0 done, or -1 the reason in err. */
static int
tm_send(const struct helper_tm_set *b, char *err, size_t errlen)
{
	struct helper_cmd	cmd;
	struct helper_resp	resp;
	char			msg[HELPER_ERR_MAX + 1];
	int			fd;

	(void)snprintf(err, errlen, "no monitor to ask");
	if (privsep_monitor_fd < 0)
		return (-1);
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_TM_SET;
	(void)snprintf(err, errlen, "the monitor did not answer");
	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0 ||
	    writen(privsep_monitor_fd, b, sizeof(*b)) != 0 ||
	    recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0)
		return (-1);
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.errlen > HELPER_ERR_MAX) {
		(void)snprintf(err, errlen, "a bad answer from the monitor");
		return (-1);
	}
	if (resp.status == 0 && resp.errlen == 0)
		return (0);
	msg[0] = '\0';
	if (resp.errlen > 0 &&
	    readn(privsep_monitor_fd, msg, resp.errlen) != 0) {
		(void)snprintf(err, errlen, "the monitor did not answer");
		return (-1);
	}
	msg[resp.errlen] = '\0';
	(void)snprintf(err, errlen, "%s", msg[0] != '\0' ? msg :
	    "the monitor refused");
	return (-1);
}

/*
 * TM_SET: mode a HELPER_TM_*, count DELETE's.  0 done, or -1 with the
 * monitor's reason (or why it could not be asked) in err.
 */
int
privsep_tm_set(uint32_t mode, uint32_t count, char *err, size_t errlen)
{
	struct helper_tm_set	b;

	memset(&b, 0, sizeof(b));
	b.mode = mode;
	b.count = count;
	return (tm_send(&b, err, errlen));
}

/*
 * TM_SET's PLACE: the USB disk dev made the place, under the world's
 * password pass, wiped here once sent.  0 the job started (its end in
 * TM_STATUS), or -1 with the reason in err.
 */
int
privsep_tm_place(uint64_t dev, const char *pass, char *err, size_t errlen)
{
	struct helper_tm_set	b;
	size_t			len = strlen(pass);
	int			rv;

	if (len == 0 || len > KEYS_SCREEN_PASS_MAX) {
		(void)snprintf(err, errlen, "no password, or one too long");
		return (-1);
	}
	memset(&b, 0, sizeof(b));
	b.mode = HELPER_TM_PLACE;
	b.dev = dev;
	b.passlen = (uint32_t)len;
	memcpy(b.pass, pass, len);
	rv = tm_send(&b, err, errlen);
	explicit_bzero(&b, sizeof(b));
	return (rv);
}

/*
 * SETTINGS (helper.h): mode HELPER_SETTINGS_GET or _SET; SET sends *s.
 * 0 with *s the record's after it, checked; or -1 with the monitor's
 * reason (or why it could not be asked) in err, *s as it was.
 */
int
privsep_settings(uint32_t mode, struct keys_settings *s, char *err,
    size_t errlen)
{
	struct helper_cmd	cmd;
	struct helper_resp	resp;
	struct helper_settings	b;
	char			msg[HELPER_ERR_MAX + 1];
	int			fd;

	(void)snprintf(err, errlen, "no monitor to ask");
	if (privsep_monitor_fd < 0)
		return (-1);
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_SETTINGS;
	memset(&b, 0, sizeof(b));
	b.mode = mode;
	if (mode == HELPER_SETTINGS_SET)
		b.s = *s;
	(void)snprintf(err, errlen, "the monitor did not answer");
	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0 ||
	    writen(privsep_monitor_fd, &b, sizeof(b)) != 0 ||
	    recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0)
		return (-1);
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.errlen > HELPER_ERR_MAX) {
		(void)snprintf(err, errlen, "a bad answer from the monitor");
		return (-1);
	}
	if (resp.status == 0 && resp.errlen == 0) {
		if (readn(privsep_monitor_fd, &b, sizeof(b)) != 0 ||
		    b.mode != mode || b.zero != 0 || !keys_settings_ok(&b.s)) {
			(void)snprintf(err, errlen,
			    "a bad answer from the monitor");
			return (-1);
		}
		*s = b.s;
		return (0);
	}
	msg[0] = '\0';
	if (resp.errlen > 0 &&
	    readn(privsep_monitor_fd, msg, resp.errlen) != 0) {
		(void)snprintf(err, errlen, "the monitor did not answer");
		return (-1);
	}
	msg[resp.errlen] = '\0';
	(void)snprintf(err, errlen, "%s", msg[0] != '\0' ? msg :
	    "the monitor refused");
	return (-1);
}

/*
 * DEVICE: name (a sysname, a
 * port, or ""), its mode and ACCEPT's id, sent.  The reply carries no fd
 * and no error, just the status: 0 for done, -1 for no or no answer.
 */
int
privsep_device(const char *name, uint32_t mode, uint32_t id)
{
	struct helper_cmd	cmd;
	struct helper_device	body;
	struct helper_resp	resp;
	int			fd;

	if (privsep_monitor_fd < 0)
		return (-1);
	memset(&body, 0, sizeof(body));
	body.mode = mode;
	body.id = id;
	if (strlcpy(body.name, name, sizeof(body.name)) >=
	    sizeof(body.name))
		return (-1);
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_DEVICE;
	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0 ||
	    writen(privsep_monitor_fd, &body, sizeof(body)) != 0 ||
	    recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0) {
		warnx("driver-privsep: DEVICE: no answer");
		return (-1);
	}
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.errlen != 0) {
		warnx("driver-privsep: bad DEVICE response");
		return (-1);
	}
	return (resp.status == 0 ? 0 : -1);
}

/*
 * SCREEN_SCENE: names[n], the sessions whose sources the screen's last
 * SCENEs held, sent; the reply a status.
 */
int
privsep_screen_scene(const char *const *names, size_t n)
{
	struct helper_cmd		 cmd;
	struct helper_screen_scene	*body;
	struct helper_resp		 resp;
	size_t				 i;
	int				 fd, rv = -1;

	if (privsep_monitor_fd < 0 || n > HELPER_SCENE_NAMES ||
	    (body = calloc(1, sizeof(*body))) == NULL)
		return (-1);
	body->n = (uint32_t)n;
	for (i = 0; i < n; i++)
		if (strlcpy(body->name[i], names[i], sizeof(body->name[i])) >=
		    sizeof(body->name[i]))
			goto out;
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_SCREEN_SCENE;
	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0 ||
	    writen(privsep_monitor_fd, body, sizeof(*body)) != 0 ||
	    recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0) {
		warnx("driver-privsep: SCREEN_SCENE: no answer");
		goto out;
	}
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.errlen != 0) {
		warnx("driver-privsep: bad SCREEN_SCENE response");
		goto out;
	}
	rv = resp.status == 0 ? 0 : -1;
out:
	free(body);
	return (rv);
}

int
privsep_gpu_approve(const char *addr)
{
	struct helper_cmd		cmd;
	struct helper_gpu_approve	body;
	struct helper_resp		resp;
	int				fd;

	memset(&body, 0, sizeof(body));
	if (privsep_monitor_fd < 0 ||
	    strlcpy(body.addr, addr, sizeof(body.addr)) >= sizeof(body.addr))
		return (-1);
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_GPU_APPROVE;
	if (writen(privsep_monitor_fd, &cmd, sizeof(cmd)) != 0 ||
	    writen(privsep_monitor_fd, &body, sizeof(body)) != 0 ||
	    recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0) {
		warnx("driver-privsep: GPU_APPROVE: no answer");
		return (-1);
	}
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.errlen != 0 ||
	    resp.status > HELPER_APPROVE_MAX) {
		warnx("driver-privsep: bad GPU_APPROVE response");
		return (-1);
	}
	return ((int)resp.status);
}

const struct session_driver session_driver_privsep = {
	.name		= "privsep",
	.init		= privsep_driver_init,
	.create		= privsep_create,
	.destroy	= privsep_destroy,
	.get_bus_fd	= privsep_get_bus_fd,
};
