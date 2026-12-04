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

/* privsep_answer's, and a check's: the stream lost, nothing after it whole. */
#define PRIVSEP_LOST	(-2)

/* Maximum sessions the compositor tracks. */
#define MAX_PRIVSEP_SESSIONS	MONITOR_MAX_SESSIONS

struct privsep_entry {
	char	name[SESSION_NAME_MAX];
	pid_t	session_pid;	/* container child PID (from monitor) */
	int	active;
};

/* privsep.h's: privsep_init sets it in the compositor; this driver uses it. */
int				privsep_monitor_fd = -1;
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
 * into *bus_fd, and a second, a VM's frame channel, into *frame_fd, or
 * closed when frame_fd is NULL; -1 for each that did not come.  The
 * buffer holds two; an answer with more comes with MSG_CTRUNC, and is
 * refused.  Returns 0 on success, -1 on error, with nothing open.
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

static void	privsep_mark_dead(const char *);

/*
 * The command op and its body (blen 0 for none) sent: 0, or -1 with the
 * stream dead -- a command half written puts it out of step.
 */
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
	    write_exact(privsep_monitor_fd, body, blen, NULL) != 0)) {
		privsep_mark_dead("a command not sent whole");
		return (-1);
	}
	return (0);
}

/*
 * The answer to the command sent before, read whole so the stream stays
 * in step -- a descriptor it carries closed, an error's words into err --
 * and its record into reply (rlen 0 for none) when it answered 0.  The
 * monitor's status: 0, or its refusal, said in err (-1 a refusal with
 * words alone); PRIVSEP_LOST when it did not answer, or answered badly,
 * with why in err: the stream is lost then.
 */
static int
privsep_answer(void *reply, size_t rlen, char *err, size_t errlen)
{
	struct helper_resp	resp;
	char			msg[HELPER_ERR_MAX + 1];
	int			fd;

	if (recv_resp(privsep_monitor_fd, &resp, &fd, NULL) != 0) {
		(void)snprintf(err, errlen, "monitor not answering");
		return (PRIVSEP_LOST);
	}
	if (fd >= 0)
		(void)close(fd);
	if (resp.magic != HELPER_MAGIC_RESP || resp.errlen > HELPER_ERR_MAX) {
		(void)snprintf(err, errlen, "bad monitor answer");
		return (PRIVSEP_LOST);
	}
	/* Its words or its record cut short: it went away mid-answer. */
	if ((resp.errlen > 0 &&
	    read_exact(privsep_monitor_fd, msg, resp.errlen, NULL) != 0) ||
	    (resp.status == 0 && resp.errlen == 0 && rlen > 0 &&
	    read_exact(privsep_monitor_fd, reply, rlen, NULL) != 0)) {
		(void)snprintf(err, errlen, "monitor not answering");
		return (PRIVSEP_LOST);
	}
	if (resp.status == 0 && resp.errlen == 0)
		return (0);
	msg[resp.errlen] = '\0';
	(void)snprintf(err, errlen, "%s", msg[0] != '\0' ? msg :
	    "monitor refused");
	return (resp.status != 0 ? (int)resp.status : -1);
}

/*
 * The stream to the monitor dead (privsep.h): a reply lost or out of
 * step, a command half written.  Nothing after it comes whole, so it is
 * used no more: every call queued fails, every call after is refused,
 * and the compositor is told once (privsep_async_dead).
 */
static int	privsep_dead;
void		(*privsep_async_dead)(void);
static void	privsep_fail_queued(const char *);

static void
privsep_mark_dead(const char *why)
{
	if (privsep_dead)
		return;
	privsep_dead = 1;
	warnx("driver-privsep: the stream to the monitor is out of step "
	    "(%s): used no more", why);
	privsep_fail_queued("the stream to the monitor is dead");
	if (privsep_async_dead != NULL)
		privsep_async_dead();
}

int
privsep_stream_dead(void)
{
	return (privsep_dead);
}

/*
 * A sync call from the compositor's loop (privsep.h): refused once
 * privsep_sync_refused is set, with no exception.  Each op refused said
 * once.
 */
int		privsep_sync_refused;

static int
privsep_sync_ok(uint32_t op, char *err, size_t errlen)
{
	static uint64_t	said;

	if (privsep_dead) {
		(void)snprintf(err, errlen, "the stream to the monitor is "
		    "dead");
		return (0);
	}
	if (!privsep_sync_refused)
		return (1);
	if (op < 64 && (said & (1ULL << op)) == 0) {
		said |= 1ULL << op;
		warnx("driver-privsep: op %u: a call that waits, from the loop: "
		    "refused", op);
	}
	(void)snprintf(err, errlen, "a call that waits, refused in the loop");
	return (0);
}

/*
 * One call to the monitor, waited on (out of the loop alone): op with
 * its body (blen 0 for none), every reply still to come for a call not
 * waited on taken first (privsep_async_drain), then its answer
 * (privsep_answer).  Returns the monitor's status: 0, or its refusal,
 * said in err; -1 when it could not be asked (refused in the loop, the
 * stream dead), did not answer, or answered badly, with why in err.
 */
static int
privsep_call(uint32_t op, const void *body, size_t blen, void *reply,
    size_t rlen, char *err, size_t errlen)
{
	int	rc;

	if (privsep_monitor_fd < 0) {
		(void)snprintf(err, errlen, "no monitor");
		return (-1);
	}
	if (!privsep_sync_ok(op, err, errlen))
		return (-1);
	privsep_async_drain();
	if (privsep_dead || privsep_send(op, body, blen) != 0) {
		(void)snprintf(err, errlen, "monitor not answering");
		return (-1);
	}
	rc = privsep_answer(reply, rlen, err, errlen);
	if (rc == PRIVSEP_LOST)
		privsep_mark_dead(err);
	return (rc == PRIVSEP_LOST ? -1 : rc);
}

/*
 * GPU_TOP's reply after its head, in t: the engines, the owners and the
 * processes, as many as the head says, each bound first; the names made
 * NUL-terminated.  0, -1 refused, or PRIVSEP_LOST its rest not read or a
 * count past its bound (so not read: out of step); *t
 * zeroed but for 0.
 */
static int
privsep_gpu_top_rest(void *out, uint32_t arg, char *err, size_t errlen)
{
	struct helper_gpu_top	*t = out;
	uint32_t		 i;

	(void)arg;
	if (t->neng > HELPER_GPU_ENGINES || t->n > HELPER_GPU_OWNERS ||
	    t->nc > HELPER_GPU_PROCS)
		goto lost;	/* its rest not read: out of step */
	if (read_exact(privsep_monitor_fd, t->eng, t->neng * sizeof(t->eng[0]),
	    NULL) != 0 || read_exact(privsep_monitor_fd, t->o, t->n *
	    sizeof(t->o[0]), NULL) != 0 || read_exact(privsep_monitor_fd, t->p,
	    t->nc * sizeof(t->p[0]), NULL) != 0) {
		(void)snprintf(err, errlen, "monitor not answering");
		memset(t, 0, sizeof(*t));
		return (PRIVSEP_LOST);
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
	(void)snprintf(err, errlen, "bad gpu-top response");
	memset(t, 0, sizeof(*t));
	return (-1);
lost:
	(void)snprintf(err, errlen, "a gpu-top count past its bound");
	memset(t, 0, sizeof(*t));
	return (PRIVSEP_LOST);
}

/*
 * The calls not waited on (privsep.h): each one sent, then queued, its
 * reply taken in order -- the monitor answers one command at a time --
 * as the monitor's end turns readable (privsep_async_take, from the
 * compositor's loop): read into out (rlen of it; osize zeroed first) and
 * checked (check, with carg), or read whole by reader (CREATE's, which
 * carries descriptors); then done called with darg.  One that could not
 * be sent -- no monitor, the stream dead, the queue full, its request
 * refused here -- fails all the same, later: put on privsep_failq, its
 * done called from privsep_async_flush, which privsep_async_defer, the
 * compositor's, runs from an idle source; so a done never runs inside
 * the handler that asked.  privsep_async_watch, set by the compositor,
 * is told when the queue fills from empty (1) and when it empties (0).
 */
#define PRIVSEP_ASYNC_MAX	16
typedef int	(*privsep_check_fn)(void *, uint32_t, char *, size_t);
struct privsep_async {
	uint32_t	 op;
	void		*out;
	size_t		 osize;
	size_t		 rlen;
	privsep_check_fn check;
	privsep_check_fn reader;
	uint32_t	 carg;
	privsep_done_fn	 done;
	void		*darg;
	char		 why[64];	/* a failed one's */
};
static struct privsep_async	privsep_q[PRIVSEP_ASYNC_MAX];
static int			privsep_qn;
/*
 * The calls failed before they were sent, till the next flush: room for
 * the queue moved over when the stream dies, and one each for the
 * callers that may fail in one loop iteration (PRIVSEP_FAIL_CALLERS:
 * the compositor's are some thirty); past it, grown, never flushed
 * inline -- a done never runs inside its asker.  No memory to grow it:
 * the call is lost, said, and the stream dead, failing closed.
 */
#define PRIVSEP_FAIL_CALLERS	64
#define PRIVSEP_FAIL_ROOM	(PRIVSEP_ASYNC_MAX + PRIVSEP_FAIL_CALLERS)
static struct privsep_async	privsep_failq0[PRIVSEP_FAIL_ROOM];
static struct privsep_async	*privsep_failq = privsep_failq0;
static int			privsep_failroom = PRIVSEP_FAIL_ROOM;
static int			privsep_failn;
void				(*privsep_async_watch)(int);
void				(*privsep_async_defer)(void);

/* a, not sent, failed later with why; its out zeroed then. */
static void
privsep_async_fail(const struct privsep_async *a, const char *why)
{
	struct privsep_async	*f, *g;

	if (privsep_failn == privsep_failroom) {
		if ((g = calloc((size_t)privsep_failroom * 2, sizeof(*g))) ==
		    NULL) {
			/*
			 * No memory to put it by: its done never runs
			 * inside its asker, so it is lost, said, and the
			 * stream dead -- nothing more is asked or acted
			 * on, failing closed.
			 */
			warnx("driver-privsep: op %u failed (%s); no room to "
			    "put it by: lost", a->op, why);
			privsep_mark_dead("no room to put a failed call by");
			return;
		}
		memcpy(g, privsep_failq, (size_t)privsep_failn * sizeof(*g));
		if (privsep_failq != privsep_failq0)
			free(privsep_failq);
		privsep_failq = g;
		privsep_failroom *= 2;
	}
	f = &privsep_failq[privsep_failn++];
	*f = *a;
	(void)strlcpy(f->why, why, sizeof(f->why));
	if (privsep_failn == 1 && privsep_async_defer != NULL)
		privsep_async_defer();
}

/* Every call queued, failed later: the stream is dead. */
static void
privsep_fail_queued(const char *why)
{
	while (privsep_qn > 0) {
		privsep_async_fail(&privsep_q[0], why);
		memmove(&privsep_q[0], &privsep_q[1], (size_t)(privsep_qn -
		    1) * sizeof(privsep_q[0]));
		privsep_qn--;
	}
	if (privsep_async_watch != NULL)
		privsep_async_watch(0);
}

void
privsep_async_flush(void)
{
	struct privsep_async	a;

	while (privsep_failn > 0) {
		a = privsep_failq[0];
		memmove(&privsep_failq[0], &privsep_failq[1],
		    (size_t)(privsep_failn - 1) * sizeof(privsep_failq[0]));
		privsep_failn--;
		if (a.osize > 0)
			memset(a.out, 0, a.osize);
		a.done(-1, a.why, a.darg);
	}
}

/* a's op with its body sent and a queued; else failed later with why. */
static void
privsep_async_queue(const struct privsep_async *a, const void *body,
    size_t blen)
{
	if (privsep_monitor_fd < 0) {
		privsep_async_fail(a, "no monitor");
		return;
	}
	if (privsep_dead) {
		privsep_async_fail(a, "the stream to the monitor is dead");
		return;
	}
	if (privsep_qn == PRIVSEP_ASYNC_MAX) {
		privsep_async_fail(a, "busy: too many calls out");
		return;
	}
	if (privsep_send(a->op, body, blen) != 0) {
		privsep_async_fail(a, "monitor not answering");
		return;
	}
	privsep_q[privsep_qn] = *a;
	if (privsep_qn++ == 0 && privsep_async_watch != NULL)
		privsep_async_watch(1);
}

static void
privsep_async_call(uint32_t op, const void *body, size_t blen, void *out,
    size_t osize, size_t rlen, privsep_check_fn check, uint32_t carg,
    privsep_done_fn done, void *darg)
{
	struct privsep_async	a;

	memset(&a, 0, sizeof(a));
	a.op = op;
	a.out = out;
	a.osize = osize;
	a.rlen = rlen;
	a.check = check;
	a.carg = carg;
	a.done = done;
	a.darg = darg;
	privsep_async_queue(&a, body, blen);
}

/* A call refused before it was sent: failed later with why. */
static void
privsep_async_refuse(privsep_done_fn done, void *darg, void *out,
    size_t osize, const char *why)
{
	struct privsep_async	a;

	memset(&a, 0, sizeof(a));
	a.out = out;
	a.osize = osize;
	a.done = done;
	a.darg = darg;
	privsep_async_fail(&a, why);
}

int
privsep_async_pending(privsep_done_fn done)
{
	int	i;

	for (i = 0; i < privsep_qn; i++)
		if (privsep_q[i].done == done)
			return (1);
	for (i = 0; i < privsep_failn; i++)
		if (privsep_failq[i].done == done)
			return (1);
	return (0);
}

/*
 * The head's reply: its answer, then its check (or its reader).  A
 * stream lost -- no answer, a bad one, a reply's rest not read or out of
 * its bounds -- kills the stream (privsep_mark_dead): this call and every
 * one queued after it fail with -1.
 */
int
privsep_async_take(void)
{
	struct privsep_async	a;
	char			err[HELPER_ERR_MAX + 1];
	int			rc;

	privsep_async_flush();
	if (privsep_qn == 0 || privsep_dead) {
		if (privsep_async_watch != NULL)
			privsep_async_watch(0);
		return (privsep_dead ? -1 : 0);
	}
	a = privsep_q[0];
	memmove(&privsep_q[0], &privsep_q[1], (size_t)(privsep_qn - 1) *
	    sizeof(privsep_q[0]));
	if (--privsep_qn == 0 && privsep_async_watch != NULL)
		privsep_async_watch(0);
	err[0] = '\0';
	if (a.osize > 0)
		memset(a.out, 0, a.osize);
	if (a.reader != NULL)
		rc = a.reader(a.out, a.carg, err, sizeof(err));
	else {
		rc = privsep_answer(a.out, a.rlen, err, sizeof(err));
		if (rc == 0 && a.check != NULL)
			rc = a.check(a.out, a.carg, err, sizeof(err));
	}
	if (rc < 0 && a.osize > 0)
		memset(a.out, 0, a.osize);
	if (rc < 0 && err[0] != '\0')
		warnx("driver-privsep: op %u: %s", a.op, err);
	if (rc == PRIVSEP_LOST)
		privsep_mark_dead(err[0] != '\0' ? err : "a reply lost");
	a.done(rc == PRIVSEP_LOST ? -1 : rc, err, a.darg);
	if (rc != PRIVSEP_LOST)
		return (1);
	privsep_async_flush();
	return (-1);
}

/* Out of the loop alone (a sync call): every reply taken, every fail. */
void
privsep_async_drain(void)
{
	while (privsep_qn > 0 && !privsep_dead)
		(void)privsep_async_take();
	privsep_async_flush();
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

/*
 * CREATE's answer, read whole (a privsep_check_fn as a reader): its
 * status, its words, and with 0 the session's pid and its descriptors --
 * the bus's, and a VM's frame channel, kept only for a VM (kind), and
 * only when it is a connected SOCK_SEQPACKET end that takes descriptors.
 * The session recorded by c->name.  0, -1 refused (why in err, nothing
 * open), or PRIVSEP_LOST.
 */
static int
create_reader(void *out, uint32_t kind, char *err, size_t errlen)
{
	struct privsep_create_answer	*c = out;
	struct privsep_entry		*entry;
	struct helper_resp		 resp;
	char				 msg[HELPER_ERR_MAX + 1];
	int				 bus_fd, frame_fd, rv = -1;

	c->pid = -1;
	c->bus_fd = c->frame_fd = -1;
	if (recv_resp(privsep_monitor_fd, &resp, &bus_fd, &frame_fd) != 0) {
		(void)snprintf(err, errlen, "monitor not answering");
		return (PRIVSEP_LOST);
	}
	if (frame_fd >= 0 && (kind != SESSION_KIND_VM ||
	    !net_sock_ok(frame_fd, 1))) {
		(void)close(frame_fd);
		frame_fd = -1;
	}
	if (resp.magic != HELPER_MAGIC_RESP || resp.errlen > HELPER_ERR_MAX) {
		(void)snprintf(err, errlen, "bad monitor answer");
		rv = PRIVSEP_LOST;
		goto out;
	}
	msg[0] = '\0';
	if (resp.errlen > 0 &&
	    read_exact(privsep_monitor_fd, msg, resp.errlen, NULL) != 0) {
		(void)snprintf(err, errlen, "monitor not answering");
		rv = PRIVSEP_LOST;
		goto out;
	}
	msg[resp.errlen] = '\0';
	if (resp.status != 0) {
		(void)snprintf(err, errlen, "monitor error: %s", msg);
		goto out;
	}
	if (bus_fd < 0) {
		(void)snprintf(err, errlen, "no bus fd in response");
		goto out;
	}
	/*
	 * Validate pid -- kill(0) signals the process group, kill(-1)
	 * signals all processes.  Both are catastrophic if they leak
	 * through to a later destroy path.
	 */
	if (resp.pid <= 0) {
		(void)snprintf(err, errlen, "invalid pid in response: %d",
		    (int)resp.pid);
		goto out;
	}
	if ((entry = alloc_entry()) == NULL) {
		(void)snprintf(err, errlen, "max sessions reached");
		goto out;
	}
	(void)strlcpy(entry->name, c->name, sizeof(entry->name));
	entry->session_pid = (pid_t)resp.pid;
	entry->active = 1;
	c->pid = (pid_t)resp.pid;
	c->bus_fd = bus_fd;
	c->frame_fd = frame_fd;
	return (0);
out:
	if (bus_fd >= 0)
		(void)close(bus_fd);
	if (frame_fd >= 0)
		(void)close(frame_fd);
	return (rv);
}

/* CREATE's body for cfg: its header and string table, one buffer. */
static uint8_t *
create_body(struct session_config *cfg, size_t *len, char *err,
    size_t errlen)
{
	struct helper_req	 hdr;
	uint8_t			*strtab, *b;
	size_t			 strtab_len;

	if (cfg->name == NULL || cfg->name[0] == '\0') {
		(void)snprintf(err, errlen, "session name required");
		return (NULL);
	}
	if (helper_req_serialize(cfg, &hdr, &strtab, &strtab_len) != 0) {
		(void)snprintf(err, errlen, "serialize failed");
		return (NULL);
	}
	if ((b = malloc(sizeof(hdr) + strtab_len)) == NULL) {
		free(strtab);
		(void)snprintf(err, errlen, "out of memory");
		return (NULL);
	}
	memcpy(b, &hdr, sizeof(hdr));
	if (strtab_len > 0)
		memcpy(b + sizeof(hdr), strtab, strtab_len);
	free(strtab);
	*len = sizeof(hdr) + strtab_len;
	return (b);
}

/* The driver's create, waited on: out of the loop alone (privsep_call's). */
static pid_t
privsep_create(struct session_config *cfg)
{
	struct privsep_create_answer	 c;
	uint8_t				*b;
	size_t				 len;
	char				 err[HELPER_ERR_MAX + 1];
	int				 rc;

	if (privsep_monitor_fd < 0) {
		warnx("driver-privsep: no monitor connection");
		return (-1);
	}
	if (!privsep_sync_ok(HELPER_OP_CREATE, err, sizeof(err)) ||
	    (b = create_body(cfg, &len, err, sizeof(err))) == NULL) {
		warnx("driver-privsep: create: %s", err);
		return (-1);
	}
	privsep_async_drain();	/* their replies come first */
	rc = privsep_dead ? -1 : privsep_send(HELPER_OP_CREATE, b, len);
	free(b);
	if (rc != 0) {
		warnx("driver-privsep: failed to send create request");
		return (-1);
	}
	memset(&c, 0, sizeof(c));
	(void)strlcpy(c.name, cfg->name, sizeof(c.name));
	rc = create_reader(&c, (uint32_t)cfg->kind, err, sizeof(err));
	if (rc == PRIVSEP_LOST)
		privsep_mark_dead(err);
	if (rc != 0) {
		warnx("driver-privsep: create: %s", err);
		return (-1);
	}
	cfg->bus_fd = c.bus_fd;
	cfg->gfx_frame = c.frame_fd >= 0 ? c.frame_fd : 0;
	return (c.pid);
}

void
privsep_async_create(struct session_config *cfg,
    struct privsep_create_answer *c, privsep_done_fn done, void *arg)
{
	struct privsep_async	 a;
	uint8_t			*b;
	size_t			 len;
	char			 err[HELPER_ERR_MAX + 1];

	memset(c, 0, sizeof(*c));
	c->pid = -1;
	c->bus_fd = c->frame_fd = -1;
	if (cfg->name != NULL)
		(void)strlcpy(c->name, cfg->name, sizeof(c->name));
	if ((b = create_body(cfg, &len, err, sizeof(err))) == NULL) {
		privsep_async_refuse(done, arg, NULL, 0, err);
		return;
	}
	memset(&a, 0, sizeof(a));
	a.op = HELPER_OP_CREATE;
	a.out = c;
	a.reader = create_reader;
	a.carg = (uint32_t)cfg->kind;
	a.done = done;
	a.darg = arg;
	privsep_async_queue(&a, b, len);
	free(b);
}

/* DESTROY's body for name: 0, or -1 (no such session). */
static int
destroy_body(struct helper_destroy *d, const char *name, int timeout_ms)
{
	struct privsep_entry	*entry;

	if ((entry = find_entry(name)) == NULL) {
		warnx("driver-privsep: unknown session: %s", name);
		return (-1);
	}
	memset(d, 0, sizeof(*d));
	d->pid = entry->session_pid;
	d->timeout_ms = timeout_ms;
	(void)strlcpy(d->name, name, sizeof(d->name));
	entry->active = 0;
	return (0);
}

/* The driver's destroy, waited on: out of the loop alone. */
static int
privsep_destroy(pid_t pid, const char *name, int timeout_ms)
{
	struct helper_destroy	 dreq;
	char			 err[HELPER_ERR_MAX + 1];

	(void)pid;
	if (destroy_body(&dreq, name, timeout_ms) != 0)
		return (-1);
	if (privsep_call(HELPER_OP_DESTROY, &dreq, sizeof(dreq), NULL, 0, err,
	    sizeof(err)) != 0) {
		warnx("driver-privsep: destroy: %s", err);
		return (-1);
	}
	return (0);
}

/* DESTROY's answer, not waited on: a failure said, by its name (arg). */
static void
destroy_done(int rc, const char *err, void *arg)
{
	char	*name = arg;

	if (rc != 0)
		warnx("driver-privsep: destroy %s: %s", name, err);
	free(name);
}

void
privsep_async_destroy(const char *name, int timeout_ms)
{
	struct helper_destroy	 dreq;
	char			*n;

	if (destroy_body(&dreq, name, timeout_ms) != 0)
		return;
	if ((n = strdup(name)) == NULL) {
		warn("driver-privsep: destroy %s", name);
		return;
	}
	privsep_async_call(HELPER_OP_DESTROY, &dreq, sizeof(dreq), NULL, 0, 0,
	    NULL, 0, destroy_done, n);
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
	char				why[64];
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

	if (!privsep_sync_ok(HELPER_OP_SCREEN_VERIFY, why, sizeof(why)))
		return (-1);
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
		privsep_mark_dead("a screen-verify not sent whole");
		warnx("driver-privsep: failed to send screen-verify request");
		return (-1);
	}
	explicit_bzero(&body, sizeof(body));

	/* Reply carries no fd and no error string, just the status. */
	if (recv_resp(privsep_monitor_fd, &resp, &bus_fd, NULL) != 0) {
		warnx("driver-privsep: failed to receive screen-verify response");
		privsep_mark_dead("no screen-verify answer");
		return (-1);
	}
	if (bus_fd >= 0)
		(void)close(bus_fd);
	if (resp.magic != HELPER_MAGIC_RESP) {
		warnx("driver-privsep: bad screen-verify response magic");
		privsep_mark_dead("a bad screen-verify answer");
		return (-1);
	}
	/* The reply carries no error text; any is a desynced stream. */
	if (resp.errlen != 0) {
		warnx("driver-privsep: screen-verify response has errlen %u",
		    resp.errlen);
		privsep_mark_dead("a screen-verify answer with words");
		return (-1);
	}

	rv = (resp.status == 0) ? 0 : -1;
	return (rv);
}

static int	tm_session(char out[SESSION_NAME_MAX], const char *);

/*
 * Each reply's check, the sync call's and the one not waited on
 * (privsep_check_fn): out as it came, carg what its request said; its
 * strings ended; 0, or -1 with out zeroed and why in err.
 */
static int
log_tail_req(struct helper_log_req *req, uint32_t boot, uint64_t end,
    uint32_t back, const char *match)
{
	if (boot >= HELPER_LOG_BOOTS)
		return (-1);
	memset(req, 0, sizeof(*req));
	req->end = end;
	req->back = back;
	req->boot = boot;
	if (match != NULL)
		(void)strlcpy(req->match, match, sizeof(req->match));
	return (0);
}

static int
log_tail_check(void *out, uint32_t back, char *err, size_t errlen)
{
	struct helper_log_tail	*t = out;
	uint32_t		 i, max;

	(void)err;
	(void)errlen;
	if (t->n > HELPER_LOG_LINES)
		t->n = HELPER_LOG_LINES;
	max = t->total > back ? t->total - back : 0;
	if (t->n > max)
		t->n = max;
	for (i = 0; i < HELPER_LOG_LINES; i++)
		t->line[i][HELPER_LOG_LINE - 1] = '\0';
	return (0);
}

static int
net_status_check(void *out, uint32_t arg, char *err, size_t errlen)
{
	struct helper_net_status	*s = out;
	int				 i, j;

	(void)arg;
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
	    (s->measure_ends != 0 && s->measure_step != HELPER_NICM_STEP_OK))
		goto bad;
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
		    j < i : s->nic_at[i] != 0)
			goto bad;
	}
	for (i = 0; i < HELPER_NET_PORTS; i++)
		s->port_name[i][SESSION_NAME_MAX - 1] = '\0';
	if (s->ndns > HELPER_NET_DNS)
		s->ndns = HELPER_NET_DNS;
	return (0);
bad:
	(void)snprintf(err, errlen, "bad net-status response");
	memset(s, 0, sizeof(*s));
	return (-1);
}

/* A place as the monitor sent it: each of its strings NUL-terminated. */
static void
place_cut(struct helper_disk_place *p)
{
	p->last[sizeof(p->last) - 1] = '\0';
	p->addr[sizeof(p->addr) - 1] = '\0';
	p->dev[sizeof(p->dev) - 1] = '\0';
}

static int
disk_status_check(void *out, uint32_t arg, char *err, size_t errlen)
{
	struct helper_disk_status	*s = out;
	uint32_t			 i, k, nimg = 0;

	(void)arg;
	if (s->n > HELPER_DISK_SESSIONS)
		goto bad;
	for (i = 0; i < s->n; i++) {
		if (s->s[i].kind < HELPER_DISK_DAEMON ||
		    s->s[i].kind > HELPER_DISK_CONTAINER ||
		    s->s[i].nimg > HELPER_DISK_IMAGES ||
		    s->s[i].stopped > 1 || s->s[i].pad != 0 ||
		    s->s[i].place.state > HELPER_PLACE_ABSENT)
			goto bad;
		/* A stopped session's image is mapped nowhere. */
		for (k = 0; k < s->s[i].nimg && s->s[i].stopped; k++)
			if (s->s[i].img[k].dev != 0)
				goto bad;
		nimg += s->s[i].nimg;
		s->s[i].name[SESSION_NAME_MAX - 1] = '\0';
		place_cut(&s->s[i].place);
		for (k = 0; k < s->s[i].nimg; k++)
			s->s[i].img[k].last[sizeof(s->s[i].img[k].last) - 1] =
			    '\0';
	}
	if (nimg != s->nimg || s->phrase < 0 || s->share > 1 || s->pad != 0 ||
	    s->share_place.state > HELPER_PLACE_ABSENT ||
	    (!s->share && s->share_place.state != HELPER_PLACE_NONE))
		goto bad;
	place_cut(&s->share_place);
	/* F6's disks and its add: each use one the monitor gives, cut. */
	if (s->ndevs > HELPER_DEVS || s->pad2 != 0 ||
	    s->add.state > HELPER_ADD_REFUSED || s->add.kind > HELPER_ADD_HOT)
		goto bad;
	for (i = 0; i < s->ndevs; i++) {
		if (s->devs[i].use < HELPER_DEV_SYSTEM ||
		    s->devs[i].use > HELPER_DEV_NOT ||
		    s->devs[i].hot > HELPER_HOT_BACKUPS)
			goto bad;
		s->devs[i].name[sizeof(s->devs[i].name) - 1] = '\0';
		s->devs[i].why[sizeof(s->devs[i].why) - 1] = '\0';
		s->devs[i].who[sizeof(s->devs[i].who) - 1] = '\0';
	}
	s->add.name[sizeof(s->add.name) - 1] = '\0';
	s->add.why[sizeof(s->add.why) - 1] = '\0';
	return (0);
bad:
	(void)snprintf(err, errlen, "bad disk-status response");
	memset(s, 0, sizeof(*s));
	return (-1);
}

static int
sensor_status_check(void *out, uint32_t arg, char *err, size_t errlen)
{
	(void)arg;
	if (helper_sensor_status_ok(out) == 0)
		return (0);
	(void)snprintf(err, errlen, "bad sensor-status response");
	memset(out, 0, sizeof(struct helper_sensor_status));
	return (-1);
}

static int
gpu_status_reply_check(void *out, uint32_t arg, char *err, size_t errlen)
{
	(void)arg;
	if (gpu_status_check(out) == 0)
		return (0);
	(void)snprintf(err, errlen, "a gpu-status reply refused");
	memset(out, 0, sizeof(struct helper_gpu_status));
	return (-1);
}

static int
gpu_roms_reply_check(void *out, uint32_t arg, char *err, size_t errlen)
{
	(void)arg;
	if (gpu_roms_check(out) == 0)
		return (0);
	(void)snprintf(err, errlen, "a gpu-roms reply refused");
	memset(out, 0, sizeof(struct helper_gpu_roms));
	return (-1);
}

static int
fw_status_check(void *out, uint32_t arg, char *err, size_t errlen)
{
	struct helper_fw_status	*s = out;
	uint32_t		 i;

	(void)arg;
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
	(void)snprintf(err, errlen, "bad fw-status response");
	memset(s, 0, sizeof(*s));
	return (-1);
}

/*
 * SLEEP's line into msg: the monitor's why on a sleep, else its refusal
 * (already in msg) with "sleep refused: " or "sleep: " cut.
 */
static void
sleep_msg(char *msg, size_t len, char *why)
{
	size_t	cut;

	if (why != NULL) {
		why[HELPER_SLEEP_WHY - 1] = '\0';
		(void)snprintf(msg, len, "%s", why);
		return;
	}
	cut = strncmp(msg, "sleep refused: ", 15) == 0 ? 6 :
	    strncmp(msg, "sleep: ", 7) == 0 ? 7 : 0;
	memmove(msg, msg + cut, strlen(msg + cut) + 1);
}

static int
tm_status_check(void *out, uint32_t arg, char *err, size_t errlen)
{
	struct helper_tm_status	*s = out;
	uint32_t		 i;

	(void)arg;
	if (s->nfree > HELPER_TM_FREES || s->npoints > HELPER_TM_POINTS ||
	    s->src > HELPER_TM_SRC_F11 || s->place.state >
	    HELPER_PLACE_ABSENT || s->make > HELPER_TM_MAKE_REFUSED ||
	    s->ndisks > HELPER_TM_DISKS || s->open > HELPER_TM_OPEN_REFUSED ||
	    s->look > HELPER_TM_OPEN_REFUSED ||
	    s->now > HELPER_TM_MAKE_REFUSED || (s->now != 0 &&
	    s->now_mode != HELPER_TM_TAKE &&
	    s->now_mode != HELPER_TM_CONSOLIDATE) ||
	    s->nversions > HELPER_TM_POINTS || s->look_done > s->look_of)
		goto bad;
	place_cut(&s->place);
	s->make_why[sizeof(s->make_why) - 1] = '\0';
	s->open_why[sizeof(s->open_why) - 1] = '\0';
	s->look_why[sizeof(s->look_why) - 1] = '\0';
	for (i = 0; i < s->nversions; i++)
		if (s->versions[i].kind > HELPER_TM_KIND_OTHER ||
		    s->versions[i].what < HELPER_TM_WHAT_CHANGED ||
		    s->versions[i].what > HELPER_TM_WHAT_OLDEST)
			goto bad;
	for (i = 0; i < s->ndisks; i++)
		s->disks[i].name[sizeof(s->disks[i].name) - 1] = '\0';
	return (0);
bad:
	(void)snprintf(err, errlen, "bad TM_STATUS response");
	memset(s, 0, sizeof(*s));
	return (-1);
}

static int
tm_list_req(struct helper_tm_list *b, const char *session, int share,
    time_t hour, const char *path, uint32_t off, char *err, size_t errlen)
{
	memset(b, 0, sizeof(*b));
	if (tm_session(b->session, session) != 0 ||
	    strlcpy(b->path, path, sizeof(b->path)) >= sizeof(b->path)) {
		(void)snprintf(err, errlen, "the name or the path is too long");
		return (-1);
	}
	b->off = off;
	b->share = share != 0;
	b->hour = (int64_t)hour;
	return (0);
}

/* Being read: nothing in it yet, r->reading kept, asked again the next tick. */
static int
tm_list_check(void *out, uint32_t arg, char *err, size_t errlen)
{
	struct helper_tm_rows	*r = out;
	uint32_t		 i;

	(void)arg;
	if (r->reading != 0) {
		memset(r, 0, sizeof(*r));
		r->reading = 1;
		return (0);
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

/* WIFI's reply: its mode the asked one, its join a good one (CHOOSE). */
static int
wifi_check(void *out, uint32_t mode, char *err, size_t errlen)
{
	struct helper_wifi	*b = out;

	if (b->mode != mode || b->zero != 0 || (mode == HELPER_WIFI_CHOOSE &&
	    bus_msg_validate_net_wifi_join(&b->join) != 0)) {
		explicit_bzero(b, sizeof(*b));
		(void)snprintf(err, errlen, "bad monitor answer");
		return (-1);
	}
	return (0);
}

/* SETTINGS' reply: its mode the asked one, its settings good ones. */
static int
settings_check(void *out, uint32_t mode, char *err, size_t errlen)
{
	struct helper_settings	*b = out;

	if (b->mode != mode || b->zero != 0 || !keys_settings_ok(&b->s)) {
		memset(b, 0, sizeof(*b));
		(void)snprintf(err, errlen, "bad monitor answer");
		return (-1);
	}
	return (0);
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
	char			err[HELPER_ERR_MAX + 1];

	memset(t, 0, sizeof(*t));
	if (log_tail_req(&req, boot, end, back, match) != 0)
		return (-1);
	if (privsep_call(HELPER_OP_LOG_TAIL, &req, sizeof(req), t, sizeof(*t),
	    err, sizeof(err)) != 0) {
		warnx("driver-privsep: LOG_TAIL: %s", err);
		memset(t, 0, sizeof(*t));
		return (-1);
	}
	return (log_tail_check(t, back, err, sizeof(err)));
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

	memset(s, 0, sizeof(*s));
	if (privsep_call(HELPER_OP_NET_STATUS, NULL, 0, s, sizeof(*s), err,
	    sizeof(err)) != 0) {
		warnx("driver-privsep: NET_STATUS: %s", err);
		return (-1);
	}
	if (net_status_check(s, 0, err, sizeof(err)) != 0) {
		warnx("driver-privsep: %s", err);
		return (-1);
	}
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
	char		err[HELPER_ERR_MAX + 1];

	memset(s, 0, sizeof(*s));
	if (privsep_call(HELPER_OP_DISK_STATUS, NULL, 0, s, sizeof(*s), err,
	    sizeof(err)) != 0) {
		warnx("driver-privsep: DISK_STATUS: %s", err);
		return (-1);
	}
	if (disk_status_check(s, 0, err, sizeof(err)) != 0) {
		warnx("driver-privsep: %s", err);
		return (-1);
	}
	return (0);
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
	if (privsep_gpu_top_rest(t, 0, err, sizeof(err)) != 0) {
		warnx("driver-privsep: GPU_TOP: %s", err);
		return (-1);
	}
	return (0);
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
	if (sensor_status_check(s, 0, err, sizeof(err)) != 0) {
		warnx("driver-privsep: %s", err);
		return (-1);
	}
	return (0);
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
	if (gpu_status_reply_check(s, 0, err, sizeof(err)) != 0) {
		warnx("driver-privsep: %s", err);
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
	char		err[HELPER_ERR_MAX + 1];

	memset(s, 0, sizeof(*s));
	if (privsep_call(HELPER_OP_FW_STATUS, NULL, 0, s, sizeof(*s), err,
	    sizeof(err)) != 0) {
		warnx("driver-privsep: FW_STATUS: %s", err);
		return (-1);
	}
	if (fw_status_check(s, 0, err, sizeof(err)) != 0) {
		warnx("driver-privsep: %s", err);
		return (-1);
	}
	return (0);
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

	if (privsep_call(HELPER_OP_SLEEP, NULL, 0, why, sizeof(why), msg,
	    len) != 0) {
		sleep_msg(msg, len, NULL);
		return (-1);
	}
	sleep_msg(msg, len, why);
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
	if (tm_status_check(s, 0, err, sizeof(err)) != 0) {
		warnx("driver-privsep: %s", err);
		return (-1);
	}
	return (0);
}

/*
 * TM_LIST: a page of path beneath session's point of hour, mounted, from
 * row off, into *r.  0, or -1 with *r zeroed and the reason in err (no
 * monitor, a path or name too long, a refusal, a page past its bound, a
 * row's kind out of range); each name made NUL-terminated.
 */
int
privsep_tm_list(const char *session, int share, time_t hour,
    const char *path, uint32_t off, struct helper_tm_rows *r, char *err,
    size_t errlen)
{
	static struct helper_tm_list	 b;

	memset(r, 0, sizeof(*r));
	if (tm_list_req(&b, session, share, hour, path, off, err, errlen) != 0)
		return (-1);
	if (privsep_call(HELPER_OP_TM_LIST, &b, sizeof(b), r, sizeof(*r), err,
	    errlen) != 0)
		return (-1);
	if (tm_list_check(r, 0, err, errlen) != 0)
		return (-1);
	return (r->reading != 0 ? 1 : 0);
}

/* TM_SET's body b sent and answered: 0 done, or -1 the reason in err. */
static int
tm_send(const struct helper_tm_set *b, char *err, size_t errlen)
{
	return (privsep_call(HELPER_OP_TM_SET, b, sizeof(*b), NULL, 0, err,
	    errlen) == 0 ? 0 : -1);
}

/*
 * b's password pass when its mode carries one (HELPER_TM_ASKS): 0, or -1
 * for none or one past KEYS_SCREEN_PASS_MAX.
 */
static int
tm_pass(struct helper_tm_set *b, const char *pass)
{
	size_t	len;

	if (!HELPER_TM_ASKS(b->mode))
		return (0);
	if (pass == NULL || (len = strlen(pass)) == 0 ||
	    len > KEYS_SCREEN_PASS_MAX)
		return (-1);
	b->passlen = (uint32_t)len;
	memcpy(b->pass, pass, len);
	return (0);
}

/*
 * TM_SET for session: mode a HELPER_TM_*, count DELETE's, pass the
 * screen's password for an off or a delete (NULL for on), wiped here once
 * sent.  0 done, or -1 with the monitor's reason (or why it could not be
 * asked) in err.
 */
int
privsep_tm_set(const char *session, int share, uint32_t mode,
    uint32_t count, const char *pass, char *err, size_t errlen)
{
	struct helper_tm_set	b;
	int			rv;

	memset(&b, 0, sizeof(b));
	if (tm_session(b.session, session) != 0) {
		(void)snprintf(err, errlen, "the session's name is too long");
		return (-1);
	}
	b.mode = mode;
	b.count = count;
	b.share = share != 0;
	if (tm_pass(&b, pass) != 0) {
		(void)snprintf(err, errlen, "no password, or one too long");
		return (-1);
	}
	rv = tm_send(&b, err, errlen);
	explicit_bzero(&b, sizeof(b));
	return (rv);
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
	b.hour = (int64_t)hour;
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
	int			rv;

	memset(&b, 0, sizeof(b));
	b.mode = HELPER_TM_PLACE;
	if (tm_pass(&b, pass) != 0) {
		(void)snprintf(err, errlen, "no password, or one too long");
		return (-1);
	}
	if (tm_session(b.session, session) != 0) {
		explicit_bzero(&b, sizeof(b));
		(void)snprintf(err, errlen, "the session's name is too long");
		return (-1);
	}
	b.share = share != 0;
	b.dev = dev;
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
	if (settings_check(&b, mode, err, errlen) != 0)
		return (-1);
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
	return (wifi_check(b, mode, err, errlen));
}

/*
 * DEVICE: name (a sysname, a port, or ""), its mode and ACCEPT's id, sent.
 * The reply carries no fd and no error, just the status: 0 for done, -1 for
 * no or no answer.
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

/*
 * GPU_APPROVE's body: addr, the card's ids, the screen's password pass.
 * 0, or -1 for an address past its field, no password or one past
 * KEYS_SCREEN_PASS_MAX, no password in *b.
 */
static int
gpu_approve_body(struct helper_gpu_approve *b, const char *addr,
    uint16_t vendor, uint16_t device, const char *pass)
{
	size_t	len = pass != NULL ? strlen(pass) : 0;

	memset(b, 0, sizeof(*b));
	if (len == 0 || len > KEYS_SCREEN_PASS_MAX ||
	    strlcpy(b->addr, addr, sizeof(b->addr)) >= sizeof(b->addr))
		return (-1);
	b->vendor = vendor;
	b->device = device;
	memcpy(b->pass, pass, len);
	return (0);
}

int
privsep_gpu_approve(const char *addr, uint16_t vendor, uint16_t device,
    const char *pass)
{
	struct helper_gpu_approve	body;
	char				err[HELPER_ERR_MAX + 1];
	int				rc;

	if (gpu_approve_body(&body, addr, vendor, device, pass) != 0)
		return (-1);
	rc = privsep_call(HELPER_OP_GPU_APPROVE, &body, sizeof(body), NULL, 0,
	    err, sizeof(err));
	explicit_bzero(&body, sizeof(body));
	if (rc < 0)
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
	if (gpu_roms_reply_check(r, 0, err, sizeof(err)) != 0) {
		warnx("driver-privsep: %s", err);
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

/* ------------------------------------------------------------------ */
/* The calls not waited on, each the sync one's request (privsep.h)   */
/* ------------------------------------------------------------------ */

/* A request refused here: done told later, -1 and why (privsep_async_refuse). */
#define PRIVSEP_REFUSE(why)	do {					\
	privsep_async_refuse(done, arg, NULL, 0, (why));		\
	return;							\
} while (0)

void
privsep_async_gpu_top(struct helper_gpu_top *t, uint32_t what,
    privsep_done_fn done, void *arg)
{
	struct helper_gpu_top_req	req;

	memset(&req, 0, sizeof(req));
	req.what = what;
	privsep_async_call(HELPER_OP_GPU_TOP, &req, sizeof(req), t,
	    sizeof(*t), HELPER_GPU_TOP_HEAD, privsep_gpu_top_rest, 0, done,
	    arg);
}

void
privsep_async_sensor_status(struct helper_sensor_status *s, uint32_t f8,
    privsep_done_fn done, void *arg)
{
	struct helper_sensor_req	req;

	memset(&req, 0, sizeof(req));
	req.f8 = f8 != 0;
	privsep_async_call(HELPER_OP_SENSOR_STATUS, &req, sizeof(req),
	    s, sizeof(*s), sizeof(*s), sensor_status_check, 0, done, arg);
}

void
privsep_async_disk_status(struct helper_disk_status *s, privsep_done_fn done,
    void *arg)
{
	privsep_async_call(HELPER_OP_DISK_STATUS, NULL, 0, s,
	    sizeof(*s), sizeof(*s), disk_status_check, 0, done, arg);
}

void
privsep_async_fw_status(struct helper_fw_status *s, privsep_done_fn done,
    void *arg)
{
	privsep_async_call(HELPER_OP_FW_STATUS, NULL, 0, s,
	    sizeof(*s), sizeof(*s), fw_status_check, 0, done, arg);
}

void
privsep_async_log_tail(uint32_t boot, uint64_t end, uint32_t back,
    const char *match, struct helper_log_tail *t, privsep_done_fn done,
    void *arg)
{
	struct helper_log_req	req;

	if (log_tail_req(&req, boot, end, back, match) != 0)
		PRIVSEP_REFUSE("a name, a path or a password too long");
	privsep_async_call(HELPER_OP_LOG_TAIL, &req, sizeof(req), t,
	    sizeof(*t), sizeof(*t), log_tail_check, back, done, arg);
}

void
privsep_async_net_status(struct helper_net_status *s, privsep_done_fn done,
    void *arg)
{
	privsep_async_call(HELPER_OP_NET_STATUS, NULL, 0, s,
	    sizeof(*s), sizeof(*s), net_status_check, 0, done, arg);
}

void
privsep_async_gpu_status(struct helper_gpu_status *s, privsep_done_fn done,
    void *arg)
{
	privsep_async_call(HELPER_OP_GPU_STATUS, NULL, 0, s,
	    sizeof(*s), sizeof(*s), gpu_status_reply_check, 0, done, arg);
}

void
privsep_async_gpu_roms(struct helper_gpu_roms *r, privsep_done_fn done,
    void *arg)
{
	privsep_async_call(HELPER_OP_GPU_ROMS, NULL, 0, r,
	    sizeof(*r), sizeof(*r), gpu_roms_reply_check, 0, done, arg);
}

void
privsep_async_tm_status(const char *session, int share,
    struct helper_tm_status *s, privsep_done_fn done, void *arg)
{
	struct helper_tm_ask	ask;

	memset(&ask, 0, sizeof(ask));
	if (tm_session(ask.session, session) != 0)
		PRIVSEP_REFUSE("a name, a path or a password too long");
	ask.share = share != 0;
	privsep_async_call(HELPER_OP_TM_STATUS, &ask, sizeof(ask), s,
	    sizeof(*s), sizeof(*s), tm_status_check, 0, done, arg);
}

/* TM_SET's body b, not waited on; b wiped (a place's password) once sent. */
static void
tm_send_async(struct helper_tm_set *b, privsep_done_fn done, void *arg)
{
	privsep_async_call(HELPER_OP_TM_SET, b, sizeof(*b), NULL, 0, 0, NULL, 0,
	    done, arg);
	explicit_bzero(b, sizeof(*b));
}

void
privsep_async_tm_set(const char *session, int share, uint32_t mode,
    uint32_t count, const char *pass, privsep_done_fn done, void *arg)
{
	struct helper_tm_set	b;

	memset(&b, 0, sizeof(b));
	b.mode = mode;
	if (tm_session(b.session, session) != 0 || tm_pass(&b, pass) != 0) {
		explicit_bzero(&b, sizeof(b));
		PRIVSEP_REFUSE("a name, a path or a password too long");
	}
	b.count = count;
	b.share = share != 0;
	tm_send_async(&b, done, arg);
}

void
privsep_async_tm_point(const char *session, int share, uint32_t mode,
    time_t hour, privsep_done_fn done, void *arg)
{
	struct helper_tm_set	b;

	memset(&b, 0, sizeof(b));
	if (tm_session(b.session, session) != 0)
		PRIVSEP_REFUSE("a name, a path or a password too long");
	b.mode = mode;
	b.hour = (int64_t)hour;
	b.share = share != 0;
	tm_send_async(&b, done, arg);
}

void
privsep_async_tm_list(const char *session, int share, time_t hour,
    const char *path, uint32_t off, struct helper_tm_rows *r,
    privsep_done_fn done, void *arg)
{
	static struct helper_tm_list	b;
	char				err[HELPER_ERR_MAX + 1];

	if (tm_list_req(&b, session, share, hour, path, off, err,
	    sizeof(err)) != 0)
		PRIVSEP_REFUSE("a name or a path too long");
	privsep_async_call(HELPER_OP_TM_LIST, &b, sizeof(b), r,
	    sizeof(*r), sizeof(*r), tm_list_check, 0, done, arg);
}

void
privsep_async_tm_place(const char *session, int share, uint64_t dev,
    const char *pass, privsep_done_fn done, void *arg)
{
	struct helper_tm_set	b;

	memset(&b, 0, sizeof(b));
	b.mode = HELPER_TM_PLACE;
	if (tm_session(b.session, session) != 0 || tm_pass(&b, pass) != 0) {
		explicit_bzero(&b, sizeof(b));
		PRIVSEP_REFUSE("a name, a path or a password too long");
	}
	b.share = share != 0;
	b.dev = dev;
	tm_send_async(&b, done, arg);
}

void
privsep_async_disk_add(const char *name, uint64_t seq, uint32_t kind,
    const char *pass, privsep_done_fn done, void *arg)
{
	struct helper_disk_add	b;
	size_t			len;

	memset(&b, 0, sizeof(b));
	if (pass == NULL || (len = strlen(pass)) == 0 ||
	    len > KEYS_SCREEN_PASS_MAX ||
	    strlcpy(b.name, name, sizeof(b.name)) >= sizeof(b.name)) {
		explicit_bzero(&b, sizeof(b));
		PRIVSEP_REFUSE("a name or a password too long");
	}
	b.seq = seq;
	b.kind = kind;
	b.passlen = (uint32_t)len;
	memcpy(b.pass, pass, len);
	privsep_async_call(HELPER_OP_DISK_ADD, &b, sizeof(b), NULL, 0, 0, NULL,
	    0, done, arg);
	explicit_bzero(&b, sizeof(b));
}

void
privsep_async_disk_give(const char *name, uint64_t seq, const char *session,
    uint32_t op, privsep_done_fn done, void *arg)
{
	struct helper_disk_give	b;

	memset(&b, 0, sizeof(b));
	if (strlcpy(b.name, name, sizeof(b.name)) >= sizeof(b.name) ||
	    strlcpy(b.session, session, sizeof(b.session)) >= sizeof(b.session))
		PRIVSEP_REFUSE("a disk or session name too long");
	b.seq = seq;
	b.op = op;
	privsep_async_call(HELPER_OP_DISK_GIVE, &b, sizeof(b), NULL, 0, 0, NULL,
	    0, done, arg);
}

void
privsep_async_wifi(struct helper_wifi *b, privsep_done_fn done, void *arg)
{
	b->zero = 0;
	privsep_async_call(HELPER_OP_WIFI, b, sizeof(*b), b,
	    sizeof(*b), sizeof(*b), wifi_check, b->mode, done, arg);
}

void
privsep_async_settings(struct helper_settings *b, privsep_done_fn done,
    void *arg)
{
	b->zero = 0;
	privsep_async_call(HELPER_OP_SETTINGS, b, sizeof(*b), b,
	    sizeof(*b), sizeof(*b), settings_check, b->mode, done, arg);
}

/* SLEEP's reply: its line ended. */
static int
sleep_check(void *out, uint32_t arg, char *err, size_t errlen)
{
	(void)arg;
	(void)err;
	(void)errlen;
	((char *)out)[HELPER_SLEEP_WHY - 1] = '\0';
	return (0);
}

void
privsep_async_sleep(char *why, privsep_done_fn done,
    void *arg)
{
	privsep_async_call(HELPER_OP_SLEEP, NULL, 0, why,
	    HELPER_SLEEP_WHY, HELPER_SLEEP_WHY, sleep_check, 0, done, arg);
}

void
privsep_async_end(privsep_done_fn done, void *arg)
{
	privsep_async_call(HELPER_OP_END, NULL, 0, NULL, 0, 0, NULL, 0, done,
	    arg);
}

void
privsep_sleep_line(char *msg, size_t len, const char *err)
{
	(void)snprintf(msg, len, "%s", err);
	sleep_msg(msg, len, NULL);
}

void
privsep_async_device(const char *name, const struct bus_dev_usb *vm,
    uint32_t mode, uint32_t id, privsep_done_fn done, void *arg)
{
	struct helper_device	body;

	memset(&body, 0, sizeof(body));
	body.mode = mode;
	body.id = id;
	if (vm != NULL)
		body.vm = *vm;
	if (strlcpy(body.name, name, sizeof(body.name)) >= sizeof(body.name))
		PRIVSEP_REFUSE("a name, a path or a password too long");
	privsep_async_call(HELPER_OP_DEVICE, &body, sizeof(body), NULL,
	    0, 0, NULL, 0, done, arg);
}

void
privsep_async_screen_scene(const char *const *names, size_t n,
    privsep_done_fn done, void *arg)
{
	struct helper_screen_scene	*body;
	size_t				 i;

	if (n > HELPER_SCENE_NAMES || (body = calloc(1, sizeof(*body))) == NULL)
		PRIVSEP_REFUSE("too many names, or no memory");
	body->n = (uint32_t)n;
	for (i = 0; i < n; i++)
		if (strlcpy(body->name[i], names[i], sizeof(body->name[i])) >=
		    sizeof(body->name[i])) {
			free(body);
			PRIVSEP_REFUSE("a name too long");
		}
	privsep_async_call(HELPER_OP_SCREEN_SCENE, body, sizeof(*body), NULL, 0,
	    0, NULL, 0, done, arg);
	free(body);
}

void
privsep_async_gpu_approve(const char *addr, uint16_t vendor, uint16_t device,
    const char *pass, privsep_done_fn done, void *arg)
{
	struct helper_gpu_approve	body;

	if (gpu_approve_body(&body, addr, vendor, device, pass) != 0)
		PRIVSEP_REFUSE("a name, a path or a password too long");
	privsep_async_call(HELPER_OP_GPU_APPROVE, &body, sizeof(body),
	    NULL, 0, 0, NULL, 0, done, arg);
	explicit_bzero(&body, sizeof(body));
}

/* DEVVM_UPLINK's reply: its mode the asked one, no password, ids ended. */
static int
devvm_uplink_check(void *out, uint32_t mode, char *err, size_t errlen)
{
	struct helper_devvm_uplink	*b = out;
	static const char		 nopass[sizeof(b->pass)];
	size_t				 i;

	if (b->mode != mode || b->consent > 1 || b->open > 1 ||
	    memcmp(b->pass, nopass, sizeof(nopass)) != 0) {
		memset(b, 0, sizeof(*b));
		(void)snprintf(err, errlen, "bad monitor answer");
		return (-1);
	}
	for (i = 0; i < BUS_DEV_ATTRS; i++)
		b->dev.attr[i][BUS_DEV_ATTR - 1] = '\0';
	return (0);
}

void
privsep_async_devvm_uplink(struct helper_devvm_uplink *b, const char *pass,
    privsep_done_fn done, void *arg)
{
	struct helper_devvm_uplink	body;
	size_t				len = pass != NULL ? strlen(pass) : 0;

	body = *b;
	body.consent = body.open = 0;
	memset(body.pass, 0, sizeof(body.pass));
	if (len > KEYS_SCREEN_PASS_MAX)
		PRIVSEP_REFUSE("a name, a path or a password too long");
	if (len > 0)
		memcpy(body.pass, pass, len);
	privsep_async_call(HELPER_OP_DEVVM_UPLINK, &body, sizeof(body), b,
	    sizeof(*b), sizeof(*b), devvm_uplink_check, b->mode, done, arg);
	explicit_bzero(&body, sizeof(body));
}

void
privsep_async_gpu_revoke(const struct helper_gpu_rom *rom,
    privsep_done_fn done, void *arg)
{
	struct helper_gpu_revoke	body;

	memset(&body, 0, sizeof(body));
	if (strlcpy(body.addr, rom->addr, sizeof(body.addr)) >=
	    sizeof(body.addr))
		PRIVSEP_REFUSE("a name, a path or a password too long");
	body.vendor = rom->vendor;
	body.device = rom->device;
	body.subvendor = rom->subvendor;
	body.subdevice = rom->subdevice;
	body.kind = rom->kind;
	privsep_async_call(HELPER_OP_GPU_REVOKE, &body, sizeof(body),
	    NULL, 0, 0, NULL, 0, done, arg);
}

void
privsep_async_nic_measure(uint32_t act, const char *addr, uint16_t vendor,
    uint16_t device, privsep_done_fn done, void *arg)
{
	struct helper_nic_measure	body;

	memset(&body, 0, sizeof(body));
	if (strlcpy(body.addr, addr, sizeof(body.addr)) >= sizeof(body.addr))
		PRIVSEP_REFUSE("a name, a path or a password too long");
	body.act = act;
	body.vendor = vendor;
	body.device = device;
	privsep_async_call(HELPER_OP_NIC_MEASURE, &body, sizeof(body),
	    NULL, 0, 0, NULL, 0, done, arg);
}

static int	privsep_noverif_said;

void
privsep_async_screen_verify(const char *pass, privsep_done_fn done,
    void *arg)
{
	struct helper_screen_verify	body;

	if (privsep_monitor_fd < 0) {
		/* Fail closed, but say why once: no monitor, no verifier. */
		if (!privsep_noverif_said)
			warnx("driver-privsep: no screen verifier "
			    "(no monitor)");
		privsep_noverif_said = 1;
		PRIVSEP_REFUSE("no monitor");
	}
	memset(&body, 0, sizeof(body));
	if (pass == NULL ||
	    strlcpy(body.pass, pass, sizeof(body.pass)) >= sizeof(body.pass)) {
		explicit_bzero(&body, sizeof(body));
		PRIVSEP_REFUSE("no password, or one too long");
	}
	privsep_async_call(HELPER_OP_SCREEN_VERIFY, &body, sizeof(body), NULL,
	    0, 0, NULL, 0, done, arg);
	explicit_bzero(&body, sizeof(body));
}


/*
 * The unit tests' alone, between their cases: a dead stream forgotten,
 * both queues empty.  The compositor never calls it: a dead stream is
 * never used again.
 */
void
privsep_async_test_revive(void)
{
	privsep_dead = 0;
	privsep_qn = 0;
	privsep_failn = 0;
}
