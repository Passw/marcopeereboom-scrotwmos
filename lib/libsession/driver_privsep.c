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
#include "lib/libsession/net_rec.h"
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
	ssize_t	n;
	int	fds[NET_REC_FDS], nfd, i;

	*bus_fd = -1;
	if (frame_fd != NULL)
		*frame_fd = -1;
	do {
		n = net_fds_recv(ctl_fd, resp, sizeof(*resp), fds, &nfd,
		    MSG_CMSG_CLOEXEC);
	} while (n == -1 && errno == EINTR);
	/* A short read: what came closed, to prevent a leak. */
	if (n != (ssize_t)sizeof(*resp)) {
		for (i = 0; i < nfd; i++)
			(void)close(fds[i]);
		return (-1);
	}
	*bus_fd = nfd > 0 ? fds[0] : -1;
	if (frame_fd != NULL)
		*frame_fd = nfd > 1 ? fds[1] : -1;
	else if (nfd > 1)
		(void)close(fds[1]);
	return (0);
}

/* The command op and its body (blen 0 for none) sent: 0, or -1. */
static int
privsep_send(uint32_t op, const void *body, size_t blen)
{
	struct helper_cmd	cmd;

	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = op;
	if (write_exact(privsep_monitor_fd, &cmd, sizeof(cmd), NULL) != 0 ||
	    (blen > 0 &&
	    write_exact(privsep_monitor_fd, body, blen, NULL) != 0))
		return (-1);
	return (0);
}

/*
 * The answer to the command sent before, read whole so the stream stays
 * in step -- a descriptor it carries closed, an error's words into err --
 * and its record into reply (rlen 0 for none) when it answered 0.  The
 * monitor's status: 0, or its refusal, said in err; -1 when it did not
 * answer, or answered badly, with why in err: the stream is lost then.
 */
static int
privsep_answer(void *reply, size_t rlen, char *err, size_t errlen)
{
	struct helper_resp	resp;
	char			msg[HELPER_ERR_MAX + 1];
	int			fd;

	if (recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0) {
		(void)snprintf(err, errlen, "monitor not answering");
		return (-1);
	}
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.errlen > HELPER_ERR_MAX) {
		(void)snprintf(err, errlen, "bad monitor answer");
		return (-1);
	}
	/* Its words or its record cut short: it went away mid-answer. */
	if ((resp.errlen > 0 &&
	    read_exact(privsep_monitor_fd, msg, resp.errlen, NULL) != 0) ||
	    (resp.status == 0 && resp.errlen == 0 && rlen > 0 &&
	    read_exact(privsep_monitor_fd, reply, rlen, NULL) != 0)) {
		(void)snprintf(err, errlen, "monitor not answering");
		return (-1);
	}
	if (resp.status == 0 && resp.errlen == 0)
		return (0);
	msg[resp.errlen] = '\0';
	(void)snprintf(err, errlen, "%s", msg[0] != '\0' ? msg :
	    "monitor refused");
	return (resp.status != 0 ? (int)resp.status : -1);
}

/*
 * One call to the monitor: op with its body (blen 0 for none), every
 * reply still to come for a call not waited on taken first
 * (privsep_async_drain), then its answer (privsep_answer).  Returns the
 * monitor's status: 0, or its refusal, said in err; -1 when it could not
 * be asked, did not answer, or answered badly, with why in err.
 */
static int
privsep_call(uint32_t op, const void *body, size_t blen, void *reply,
    size_t rlen, char *err, size_t errlen)
{

	if (privsep_monitor_fd < 0) {
		(void)snprintf(err, errlen, "no monitor");
		return (-1);
	}
	privsep_async_drain();
	if (privsep_send(op, body, blen) != 0) {
		(void)snprintf(err, errlen, "monitor not answering");
		return (-1);
	}
	return (privsep_answer(reply, rlen, err, errlen));
}

/*
 * GPU_TOP's reply after its head, in t: the engines, the owners and the
 * processes, as many as the head says, each bound first; the names made
 * NUL-terminated.  0, or -1 with *t zeroed.
 */
static int
privsep_gpu_top_rest(struct helper_gpu_top *t)
{
	uint32_t	i;

	if (t->neng > HELPER_GPU_ENGINES || t->n > HELPER_GPU_OWNERS ||
	    t->nc > HELPER_GPU_PROCS)
		goto bad;
	if (read_exact(privsep_monitor_fd, t->eng, t->neng * sizeof(t->eng[0]),
	    NULL) != 0 || read_exact(privsep_monitor_fd, t->o, t->n *
	    sizeof(t->o[0]), NULL) != 0 || read_exact(privsep_monitor_fd, t->p,
	    t->nc * sizeof(t->p[0]), NULL) != 0) {
		warnx("driver-privsep: GPU_TOP: monitor not answering");
		memset(t, 0, sizeof(*t));
		return (-1);
	}
	for (i = 0; i < t->neng; i++)
		t->eng[i].name[HELPER_GPU_ENGINE_NAME - 1] = '\0';
	for (i = 0; i < t->n; i++) {
		t->o[i].name[SESSION_NAME_MAX - 1] = '\0';
		if (t->o[i].name[0] != '\0' &&
		    !session_name_valid(t->o[i].name))
			goto bad;
	}
	for (i = 0; i < t->nc; i++) {
		t->p[i].owner[SESSION_NAME_MAX - 1] = '\0';
		t->p[i].comm[HELPER_GPU_COMM - 1] = '\0';
		if (t->p[i].owner[0] != '\0' &&
		    !session_name_valid(t->p[i].owner))
			goto bad;
	}
	return (0);
bad:
	warnx("driver-privsep: bad gpu-top response");
	memset(t, 0, sizeof(*t));
	return (-1);
}

/*
 * The calls not waited on (privsep.h): each one sent, then queued, its
 * reply taken in order -- the monitor answers one command at a time --
 * as the monitor's end turns readable (privsep_async_take, from the
 * compositor's loop), its done called then.  privsep_async_watch, set by
 * the compositor, is told when the queue fills from empty (1) and when it
 * empties (0).  A sync call takes every reply still queued first, as its
 * own answer comes after them.
 */
#define PRIVSEP_ASYNC_MAX	4
static struct privsep_async {
	uint32_t	 op;
	void		*out;
	privsep_done_fn	 done;
} privsep_q[PRIVSEP_ASYNC_MAX];
static int		 privsep_qn;
void			(*privsep_async_watch)(int);

static int
privsep_async_call(uint32_t op, const void *body, size_t blen, void *out,
    privsep_done_fn done)
{
	if (privsep_monitor_fd < 0 || privsep_qn == PRIVSEP_ASYNC_MAX ||
	    privsep_send(op, body, blen) != 0)
		return (-1);
	privsep_q[privsep_qn].op = op;
	privsep_q[privsep_qn].out = out;
	privsep_q[privsep_qn].done = done;
	if (privsep_qn++ == 0 && privsep_async_watch != NULL)
		privsep_async_watch(1);
	return (0);
}

int
privsep_async_gpu_top(struct helper_gpu_top *t, uint32_t what,
    privsep_done_fn done)
{
	struct helper_gpu_top_req	req;

	memset(&req, 0, sizeof(req));
	req.what = what;
	return (privsep_async_call(HELPER_OP_GPU_TOP, &req, sizeof(req), t,
	    done));
}

int
privsep_async_sensor_status(struct helper_sensor_status *s, uint32_t f8,
    privsep_done_fn done)
{
	struct helper_sensor_req	req;

	memset(&req, 0, sizeof(req));
	req.f8 = f8 != 0;
	return (privsep_async_call(HELPER_OP_SENSOR_STATUS, &req, sizeof(req),
	    s, done));
}

int
privsep_async_pending(privsep_done_fn done)
{
	int	i;

	for (i = 0; i < privsep_qn; i++)
		if (privsep_q[i].done == done)
			return (1);
	return (0);
}

int
privsep_async_take(void)
{
	struct privsep_async	a;
	char			err[HELPER_ERR_MAX + 1];
	int			rc;

	err[0] = '\0';	/* none: said already */
	if (privsep_qn == 0) {
		if (privsep_async_watch != NULL)
			privsep_async_watch(0);
		return (0);
	}
	a = privsep_q[0];
	memmove(&privsep_q[0], &privsep_q[1], (size_t)(privsep_qn - 1) *
	    sizeof(privsep_q[0]));
	if (--privsep_qn == 0 && privsep_async_watch != NULL)
		privsep_async_watch(0);
	if (a.op == HELPER_OP_GPU_TOP) {
		memset(a.out, 0, sizeof(struct helper_gpu_top));
		rc = privsep_answer(a.out, HELPER_GPU_TOP_HEAD, err,
		    sizeof(err));
		if (rc == 0 && privsep_gpu_top_rest(a.out) != 0)
			rc = 1;
	} else {
		memset(a.out, 0, sizeof(struct helper_sensor_status));
		rc = privsep_answer(a.out, sizeof(struct helper_sensor_status),
		    err, sizeof(err));
		if (rc == 0 && helper_sensor_status_ok(a.out) != 0) {
			(void)snprintf(err, sizeof(err), "bad sensor-status "
			    "response");
			rc = 1;
		}
	}
	if (rc != 0) {
		if (err[0] != '\0')
			warnx("driver-privsep: %s: %s", a.op ==
			    HELPER_OP_GPU_TOP ? "GPU_TOP" : "SENSOR_STATUS", err);
		memset(a.out, 0, a.op == HELPER_OP_GPU_TOP ?
		    sizeof(struct helper_gpu_top) :
		    sizeof(struct helper_sensor_status));
	}
	a.done(rc == 0 ? 0 : -1);
	/* The stream lost: no reply queued after it comes whole. */
	if (rc == -1 && privsep_qn > 0) {
		while (privsep_qn > 0) {
			a = privsep_q[--privsep_qn];
			a.done(-1);
		}
		if (privsep_async_watch != NULL)
			privsep_async_watch(0);
	}
	return (rc == 0 ? 1 : -1);
}

void
privsep_async_drain(void)
{
	while (privsep_qn > 0)
		(void)privsep_async_take();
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

	privsep_async_drain();	/* their replies come first */
	/* Send command header + request + string table. */
	memset(&cmd, 0, sizeof(cmd));
	cmd.magic = HELPER_MAGIC_REQ;
	cmd.version = HELPER_VERSION;
	cmd.op = HELPER_OP_CREATE;

	if (write_exact(privsep_monitor_fd, &cmd, sizeof(cmd), NULL) != 0 ||
	    write_exact(privsep_monitor_fd, &hdr, sizeof(hdr), NULL) != 0 ||
	    (strtab_len > 0 &&
	    write_exact(privsep_monitor_fd, strtab, strtab_len,
	    NULL) != 0)) {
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
			(void)read_exact(privsep_monitor_fd, errbuf,
			    resp.errlen, NULL);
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
	struct helper_destroy	 dreq;
	char			 err[HELPER_ERR_MAX + 1];

	(void)pid;

	entry = find_entry(name);
	if (entry == NULL) {
		warnx("driver-privsep: unknown session: %s", name);
		return (-1);
	}

	memset(&dreq, 0, sizeof(dreq));
	dreq.pid = entry->session_pid;
	dreq.timeout_ms = timeout_ms;
	(void)strlcpy(dreq.name, name, sizeof(dreq.name));
	entry->active = 0;
	if (privsep_call(HELPER_OP_DESTROY, &dreq, sizeof(dreq), NULL, 0, err,
	    sizeof(err)) != 0) {
		warnx("driver-privsep: destroy: %s", err);
		return (-1);
	}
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

	privsep_async_drain();	/* their replies come first */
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

	if (write_exact(privsep_monitor_fd, &cmd, sizeof(cmd), NULL) != 0 ||
	    write_exact(privsep_monitor_fd, &body, sizeof(body),
	    NULL) != 0) {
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
	struct helper_log_req	req;
	uint32_t		i, max;
	char			err[HELPER_ERR_MAX + 1];

	memset(t, 0, sizeof(*t));
	if (boot >= HELPER_LOG_BOOTS)
		return (-1);
	memset(&req, 0, sizeof(req));
	req.end = end;
	req.back = back;
	req.boot = boot;
	if (match != NULL)
		(void)strlcpy(req.match, match, sizeof(req.match));
	if (privsep_call(HELPER_OP_LOG_TAIL, &req, sizeof(req), t, sizeof(*t),
	    err, sizeof(err)) != 0) {
		warnx("driver-privsep: LOG_TAIL: %s", err);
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
 * (no monitor, a broken reply, a state out of range, a pad not 0, a Wi-Fi
 * reason with no card named).  The names, the
 * ports' too, are made NUL-terminated and ndns capped here whatever came.
 */
int
privsep_net_status(struct helper_net_status *s)
{
	char	err[HELPER_ERR_MAX + 1];
	int	i, j;

	memset(s, 0, sizeof(*s));
	if (privsep_call(HELPER_OP_NET_STATUS, NULL, 0, s, sizeof(*s), err,
	    sizeof(err)) != 0) {
		warnx("driver-privsep: NET_STATUS: %s", err);
		return (-1);
	}
	if (s->uplink < HELPER_NET_UPLINK_NONE ||
	    s->uplink > HELPER_NET_UPLINK_MAX ||
	    s->wifi == HELPER_NET_UPLINK_NONE ||
	    s->wifi > HELPER_NET_UPLINK_MAX || s->pad != 0 ||
	    s->nnic > HELPER_NET_NICS || s->pad2 != 0 ||
	    (s->wifi != 0 && s->wifi != HELPER_NET_UPLINK_UNREAD &&
	    s->wifi_card.name[0] == '\0') ||
	    s->trunk < HELPER_NET_TRUNK_OFF ||
	    s->trunk > HELPER_NET_TRUNK_MAX ||
	    s->dom0 < HELPER_NET_DOM0_HOST ||
	    s->dom0 > HELPER_NET_DOM0_BOUND ||
	    s->measure_step > HELPER_NICM_STEP_MAX ||
	    s->measure_fail > HELPER_NICM_STEP_MAX ||
	    (s->measure_step == HELPER_NICM_STEP_FAILED) !=
	    (s->measure_fail != 0) || s->measure_ends > HELPER_DISK_SESSIONS ||
	    (s->measure_ends != 0 && s->measure_step != HELPER_NICM_STEP_OK)) {
		warnx("driver-privsep: bad net-status response");
		memset(s, 0, sizeof(*s));
		return (-1);
	}
	s->up.name[HELPER_NET_NAME - 1] = '\0';
	s->up.with[HELPER_NET_NAME - 1] = '\0';
	s->wifi_card.name[HELPER_NET_NAME - 1] = '\0';
	s->wifi_card.with[HELPER_NET_NAME - 1] = '\0';
	s->dom0_if[HELPER_NET_NAME - 1] = '\0';
	s->measure_addr[HELPER_NET_NAME - 1] = '\0';
	for (i = 0; i < HELPER_NET_NICS; i++) {
		s->nic[i].name[HELPER_NET_NAME - 1] = '\0';
		s->nic[i].with[HELPER_NET_NAME - 1] = '\0';
		for (j = 0; j < i && s->nic_at[j] != s->nic_at[i]; j++)
			;
		if ((uint32_t)i < s->nnic ? !VFIO_PLACE_OK(s->nic_at[i]) ||
		    j < i : s->nic_at[i] != 0) {
			warnx("driver-privsep: bad net-status response");
			memset(s, 0, sizeof(*s));
			return (-1);
		}
	}
	for (i = 0; i < HELPER_NET_PORTS; i++)
		s->port_name[i][SESSION_NAME_MAX - 1] = '\0';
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
	uint32_t	i, nimg = 0;
	char		err[HELPER_ERR_MAX + 1];

	memset(s, 0, sizeof(*s));
	if (privsep_call(HELPER_OP_DISK_STATUS, NULL, 0, s, sizeof(*s), err,
	    sizeof(err)) != 0) {
		warnx("driver-privsep: DISK_STATUS: %s", err);
		return (-1);
	}
	if (s->n > HELPER_DISK_SESSIONS)
		goto bad;
	for (i = 0; i < s->n; i++) {
		if (s->s[i].kind < HELPER_DISK_DAEMON ||
		    s->s[i].kind > HELPER_DISK_CONTAINER ||
		    s->s[i].nimg > HELPER_DISK_IMAGES ||
		    s->s[i].place.state > HELPER_PLACE_ABSENT)
			goto bad;
		nimg += s->s[i].nimg;
		s->s[i].name[SESSION_NAME_MAX - 1] = '\0';
		s->s[i].place.last[sizeof(s->s[i].place.last) - 1] = '\0';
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
 * The F2 panel's GPU: GPU_TOP, into *t.  0, or -1 with *t zeroed (no
 * monitor, a broken reply, an neng, an n or an nc past its bound, an
 * owner no session name).  The names are made
 * NUL-terminated here whatever came.
 */
int
privsep_gpu_top(struct helper_gpu_top *t, uint32_t what)
{
	struct helper_gpu_top_req	req;
	char				err[HELPER_ERR_MAX + 1];

	memset(t, 0, sizeof(*t));
	memset(&req, 0, sizeof(req));
	req.what = what;
	if (privsep_call(HELPER_OP_GPU_TOP, &req, sizeof(req), t,
	    HELPER_GPU_TOP_HEAD, err, sizeof(err)) != 0) {
		warnx("driver-privsep: GPU_TOP: %s", err);
		return (-1);
	}
	return (privsep_gpu_top_rest(t));
}

/*
 * The F8 panel's sensors and batteries: SENSOR_STATUS, into *s.  0, or
 * -1 with *s zeroed (no monitor, a broken reply, one
 * helper_sensor_status_ok refuses).  The strings are made NUL-terminated
 * here whatever came.  f8: F8 is open (helper_sensor_req).
 */
int
privsep_sensor_status(struct helper_sensor_status *s, uint32_t f8)
{
	struct helper_sensor_req	req;
	char				err[HELPER_ERR_MAX + 1];

	memset(s, 0, sizeof(*s));
	memset(&req, 0, sizeof(req));
	req.f8 = f8 != 0;
	if (privsep_call(HELPER_OP_SENSOR_STATUS, &req, sizeof(req), s,
	    sizeof(*s), err, sizeof(err)) != 0) {
		warnx("driver-privsep: SENSOR_STATUS: %s", err);
		return (-1);
	}
	if (helper_sensor_status_ok(s) == 0)
		return (0);
	warnx("driver-privsep: bad sensor-status response");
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
	char	err[HELPER_ERR_MAX + 1];

	memset(s, 0, sizeof(*s));
	if (privsep_call(HELPER_OP_GPU_STATUS, NULL, 0, s, sizeof(*s), err,
	    sizeof(err)) != 0) {
		warnx("driver-privsep: GPU_STATUS: %s", err);
		return (-1);
	}
	if (gpu_status_check(s) != 0) {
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
	uint32_t	i;
	char		err[HELPER_ERR_MAX + 1];

	memset(s, 0, sizeof(*s));
	if (privsep_call(HELPER_OP_FW_STATUS, NULL, 0, s, sizeof(*s), err,
	    sizeof(err)) != 0) {
		warnx("driver-privsep: FW_STATUS: %s", err);
		return (-1);
	}
	if (s->n > HELPER_FWS)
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
 * SLEEP: ask the monitor to sleep the machine; it answers on the wake,
 * with its line of why.  0, or -1 with the monitor's reason, or why it
 * could not be asked, in msg.  An error's words are read whole, so the
 * stream stays in step.  The reason alone: F10 says "last sleep: " before
 * it, so a leading "sleep refused: " is "refused: ", a "sleep: " gone.
 */
int
privsep_sleep(char *msg, size_t len)
{
	char	why[HELPER_SLEEP_WHY];
	size_t	cut;

	if (privsep_call(HELPER_OP_SLEEP, NULL, 0, why, sizeof(why), msg,
	    len) != 0) {
		cut = strncmp(msg, "sleep refused: ", 15) == 0 ? 6 :
		    strncmp(msg, "sleep: ", 7) == 0 ? 7 : 0;
		memmove(msg, msg + cut, strlen(msg + cut) + 1);
		return (-1);
	}
	why[sizeof(why) - 1] = '\0';
	(void)snprintf(msg, len, "%s", why);
	return (0);
}

/* session into a request's field, zero past it; -1 when it does not fit. */
static int
tm_session(char out[SESSION_NAME_MAX], const char *session)
{
	memset(out, 0, SESSION_NAME_MAX);
	return (strlcpy(out, session, SESSION_NAME_MAX) < SESSION_NAME_MAX ?
	    0 : -1);
}

/*
 * F11's state of session's home: TM_STATUS, into *s.  0, or -1 with *s
 * zeroed (no monitor, a name too long, a broken reply, a count past its
 * bound, a place state out of range).
 */
int
privsep_tm_status(const char *session, int share, struct helper_tm_status *s)
{
	struct helper_tm_ask	ask;
	uint32_t		i;
	char			err[HELPER_ERR_MAX + 1];

	memset(s, 0, sizeof(*s));
	memset(&ask, 0, sizeof(ask));
	if (tm_session(ask.session, session) != 0)
		return (-1);
	ask.share = share != 0;
	if (privsep_call(HELPER_OP_TM_STATUS, &ask, sizeof(ask), s, sizeof(*s),
	    err, sizeof(err)) != 0) {
		warnx("driver-privsep: TM_STATUS: %s", err);
		return (-1);
	}
	if (s->nfree > HELPER_TM_FREES || s->npoints > HELPER_TM_POINTS ||
	    s->src > HELPER_TM_SRC_F11 || s->place.state >
	    HELPER_PLACE_ABSENT || s->make > HELPER_TM_MAKE_REFUSED ||
	    s->ndisks > HELPER_TM_DISKS || s->open > HELPER_TM_OPEN_REFUSED ||
	    s->nopened > HELPER_TM_OPENED ||
	    s->look > HELPER_TM_OPEN_REFUSED ||
	    s->nversions > HELPER_TM_POINTS || s->look_done > s->look_of) {
		warnx("driver-privsep: bad TM_STATUS response");
		memset(s, 0, sizeof(*s));
		return (-1);
	}
	s->place.last[sizeof(s->place.last) - 1] = '\0';
	s->make_why[sizeof(s->make_why) - 1] = '\0';
	s->open_why[sizeof(s->open_why) - 1] = '\0';
	s->look_why[sizeof(s->look_why) - 1] = '\0';
	for (i = 0; i < s->nversions; i++)
		if (s->versions[i].kind > HELPER_TM_KIND_OTHER ||
		    s->versions[i].what < HELPER_TM_WHAT_CHANGED ||
		    s->versions[i].what > HELPER_TM_WHAT_OLDEST) {
			warnx("driver-privsep: bad TM_STATUS response");
			memset(s, 0, sizeof(*s));
			return (-1);
		}
	for (i = 0; i < s->ndisks; i++)
		s->disks[i].name[sizeof(s->disks[i].name) - 1] = '\0';
	return (0);
}

/*
 * TM_LIST: a page of path beneath session's open point from row off,
 * into *r.  0, or -1 with *r zeroed and the reason in err (no monitor, a
 * path or name too long, a refusal, a page past its bound, a row's kind
 * out of range); each name made NUL-terminated.
 */
int
privsep_tm_list(const char *session, int share, const char *path, uint32_t off,
    struct helper_tm_rows *r, char *err, size_t errlen)
{
	static struct helper_tm_list	 b;
	uint32_t			 i;

	memset(r, 0, sizeof(*r));
	memset(&b, 0, sizeof(b));
	if (tm_session(b.session, session) != 0 ||
	    strlcpy(b.path, path, sizeof(b.path)) >= sizeof(b.path)) {
		(void)snprintf(err, errlen, "the name or the path is too long");
		return (-1);
	}
	b.off = off;
	b.share = share != 0;
	if (privsep_call(HELPER_OP_TM_LIST, &b, sizeof(b), r, sizeof(*r), err,
	    errlen) != 0)
		return (-1);
	/* Being read: nothing in it yet, asked again the next tick. */
	if (r->reading != 0) {
		memset(r, 0, sizeof(*r));
		r->reading = 1;
		return (1);
	}
	if (r->n > HELPER_TM_ROWS || r->n > r->count) {
		memset(r, 0, sizeof(*r));
		(void)snprintf(err, errlen, "bad monitor answer");
		return (-1);
	}
	for (i = 0; i < r->n; i++) {
		if (r->row[i].kind < HELPER_TM_KIND_FILE ||
		    r->row[i].kind > HELPER_TM_KIND_OTHER) {
			memset(r, 0, sizeof(*r));
			(void)snprintf(err, errlen, "a bad answer from the "
			    "monitor");
			return (-1);
		}
		r->row[i].name[sizeof(r->row[i].name) - 1] = '\0';
	}
	return (0);
}

/* TM_SET's body b sent and answered: 0 done, or -1 the reason in err. */
static int
tm_send(const struct helper_tm_set *b, char *err, size_t errlen)
{
	return (privsep_call(HELPER_OP_TM_SET, b, sizeof(*b), NULL, 0, err,
	    errlen) == 0 ? 0 : -1);
}

/*
 * TM_SET for session: mode a HELPER_TM_*, count DELETE's.  0 done, or -1
 * with the monitor's reason (or why it could not be asked) in err.
 */
int
privsep_tm_set(const char *session, int share, uint32_t mode,
    uint32_t count, char *err, size_t errlen)
{
	struct helper_tm_set	b;

	memset(&b, 0, sizeof(b));
	if (tm_session(b.session, session) != 0) {
		(void)snprintf(err, errlen, "the session's name is too long");
		return (-1);
	}
	b.mode = mode;
	b.count = count;
	b.share = share != 0;
	return (tm_send(&b, err, errlen));
}

/*
 * TM_SET's OPEN of session's point of hour, or its CLOSE: 0 the child
 * started (its end in TM_STATUS), or -1 with the reason in err.
 */
int
privsep_tm_point(const char *session, int share, uint32_t mode,
    time_t hour, char *err, size_t errlen)
{
	struct helper_tm_set	b;

	memset(&b, 0, sizeof(b));
	if (tm_session(b.session, session) != 0) {
		(void)snprintf(err, errlen, "the session's name is too long");
		return (-1);
	}
	b.mode = mode;
	b.hour = mode == HELPER_TM_OPEN ? (int64_t)hour : 0;
	b.share = share != 0;
	return (tm_send(&b, err, errlen));
}

/*
 * TM_SET's LOOK of path's versions in session's points: 0 the child
 * started (its end in TM_STATUS), or -1 with the reason in err.
 */
int
privsep_tm_look(const char *session, int share, const char *path, char *err,
    size_t errlen)
{
	static struct helper_tm_set	b;

	memset(&b, 0, sizeof(b));
	if (tm_session(b.session, session) != 0 ||
	    strlcpy(b.path, path, sizeof(b.path)) >= sizeof(b.path)) {
		(void)snprintf(err, errlen, "the name or the path is too long");
		return (-1);
	}
	b.mode = HELPER_TM_LOOK;
	b.share = share != 0;
	return (tm_send(&b, err, errlen));
}

/*
 * TM_SET's PLACE: the USB disk dev made session's place, under the
 * world's password pass, wiped here once sent.  0 the job started (its
 * end in TM_STATUS), or -1 with the reason in err.
 */
int
privsep_tm_place(const char *session, int share, uint64_t dev, const char *pass,
    char *err, size_t errlen)
{
	struct helper_tm_set	b;
	size_t			len = strlen(pass);
	int			rv;

	if (len == 0 || len > KEYS_SCREEN_PASS_MAX) {
		(void)snprintf(err, errlen, "no password, or one too long");
		return (-1);
	}
	memset(&b, 0, sizeof(b));
	if (tm_session(b.session, session) != 0) {
		(void)snprintf(err, errlen, "the session's name is too long");
		return (-1);
	}
	b.mode = HELPER_TM_PLACE;
	b.share = share != 0;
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
	struct helper_settings	b;

	memset(&b, 0, sizeof(b));
	b.mode = mode;
	if (mode == HELPER_SETTINGS_SET)
		b.s = *s;
	if (privsep_call(HELPER_OP_SETTINGS, &b, sizeof(b), &b, sizeof(b), err,
	    errlen) != 0)
		return (-1);
	if (b.mode != mode || b.zero != 0 || !keys_settings_ok(&b.s)) {
		(void)snprintf(err, errlen, "bad monitor answer");
		return (-1);
	}
	*s = b.s;
	return (0);
}

/*
 * WIFI (helper.h): b's mode, and its scan or net, sent; 0 with *b the
 * answer -- CHOOSE's join checked whole, LIST's names -- or -1 with the
 * monitor's reason (or why it could not be asked) in err, *b wiped.
 */
int
privsep_wifi(struct helper_wifi *b, char *err, size_t errlen)
{
	uint32_t	mode = b->mode;

	b->zero = 0;
	if (privsep_call(HELPER_OP_WIFI, b, sizeof(*b), b, sizeof(*b), err,
	    errlen) != 0) {
		explicit_bzero(b, sizeof(*b));
		return (-1);
	}
	if (b->mode != mode || b->zero != 0 || (mode == HELPER_WIFI_CHOOSE &&
	    bus_msg_validate_net_wifi_join(&b->join) != 0)) {
		explicit_bzero(b, sizeof(*b));
		(void)snprintf(err, errlen, "bad monitor answer");
		return (-1);
	}
	return (0);
}

/*
 * DEVICE: name (a sysname, a
 * port, or ""), its mode and ACCEPT's id, sent.  The reply carries no fd
 * and no error, just the status: 0 for done, -1 for no or no answer.
 */
int
privsep_device(const char *name, uint32_t mode, uint32_t id)
{
	struct helper_device	body;
	char			err[HELPER_ERR_MAX + 1];
	int			rc;

	memset(&body, 0, sizeof(body));
	body.mode = mode;
	body.id = id;
	if (strlcpy(body.name, name, sizeof(body.name)) >=
	    sizeof(body.name))
		return (-1);
	if ((rc = privsep_call(HELPER_OP_DEVICE, &body, sizeof(body), NULL, 0,
	    err, sizeof(err))) < 0)
		warnx("driver-privsep: DEVICE: %s", err);
	return (rc == 0 ? 0 : -1);
}

/*
 * SCREEN_SCENE: names[n], the sessions whose sources the screen's last
 * SCENEs held, sent; the reply a status.
 */
int
privsep_screen_scene(const char *const *names, size_t n)
{
	struct helper_screen_scene	*body;
	size_t				 i;
	char				 err[HELPER_ERR_MAX + 1];
	int				 rc = -1;

	if (n > HELPER_SCENE_NAMES || (body = calloc(1, sizeof(*body))) == NULL)
		return (-1);
	body->n = (uint32_t)n;
	for (i = 0; i < n; i++)
		if (strlcpy(body->name[i], names[i], sizeof(body->name[i])) >=
		    sizeof(body->name[i]))
			goto out;
	if ((rc = privsep_call(HELPER_OP_SCREEN_SCENE, body, sizeof(*body),
	    NULL, 0, err, sizeof(err))) < 0)
		warnx("driver-privsep: SCREEN_SCENE: %s", err);
out:
	free(body);
	return (rc == 0 ? 0 : -1);
}

int
privsep_gpu_approve(const char *addr, uint16_t vendor, uint16_t device)
{
	struct helper_gpu_approve	body;
	char				err[HELPER_ERR_MAX + 1];
	int				rc;

	memset(&body, 0, sizeof(body));
	if (strlcpy(body.addr, addr, sizeof(body.addr)) >= sizeof(body.addr))
		return (-1);
	body.vendor = vendor;
	body.device = device;
	if ((rc = privsep_call(HELPER_OP_GPU_APPROVE, &body, sizeof(body),
	    NULL, 0, err, sizeof(err))) < 0)
		warnx("driver-privsep: GPU_APPROVE: %s", err);
	return (rc < 0 || rc > HELPER_APPROVE_MAX ? -1 : rc);
}

int
privsep_gpu_roms(struct helper_gpu_roms *r)
{
	char	err[HELPER_ERR_MAX + 1];

	memset(r, 0, sizeof(*r));
	if (privsep_call(HELPER_OP_GPU_ROMS, NULL, 0, r, sizeof(*r), err,
	    sizeof(err)) != 0) {
		warnx("driver-privsep: GPU_ROMS: %s", err);
		memset(r, 0, sizeof(*r));
		return (-1);
	}
	if (gpu_roms_check(r) != 0) {
		warnx("driver-privsep: a gpu-roms reply refused");
		memset(r, 0, sizeof(*r));
		return (-1);
	}
	return (0);
}

int
privsep_gpu_revoke(const struct helper_gpu_rom *rom)
{
	struct helper_gpu_revoke	body;
	char				err[HELPER_ERR_MAX + 1];
	int				rc;

	memset(&body, 0, sizeof(body));
	if (strlcpy(body.addr, rom->addr, sizeof(body.addr)) >=
	    sizeof(body.addr))
		return (-1);
	body.vendor = rom->vendor;
	body.device = rom->device;
	body.subvendor = rom->subvendor;
	body.subdevice = rom->subdevice;
	body.kind = rom->kind;
	if ((rc = privsep_call(HELPER_OP_GPU_REVOKE, &body, sizeof(body),
	    NULL, 0, err, sizeof(err))) < 0)
		warnx("driver-privsep: GPU_REVOKE: %s", err);
	return (rc < 0 || rc > HELPER_REVOKE_MAX ? -1 : rc);
}

int
privsep_nic_measure(uint32_t act, const char *addr, uint16_t vendor,
    uint16_t device)
{
	struct helper_nic_measure	body;
	char				err[HELPER_ERR_MAX + 1];
	int				rc;

	memset(&body, 0, sizeof(body));
	if (strlcpy(body.addr, addr, sizeof(body.addr)) >= sizeof(body.addr))
		return (-1);
	body.act = act;
	body.vendor = vendor;
	body.device = device;
	if ((rc = privsep_call(HELPER_OP_NIC_MEASURE, &body, sizeof(body),
	    NULL, 0, err, sizeof(err))) < 0)
		warnx("driver-privsep: NIC_MEASURE: %s", err);
	return (rc < 0 || rc > HELPER_NICM_MAX ? -1 : rc);
}

const struct session_driver session_driver_privsep = {
	.name		= "privsep",
	.init		= privsep_driver_init,
	.create		= privsep_create,
	.destroy	= privsep_destroy,
	.get_bus_fd	= privsep_get_bus_fd,
};
