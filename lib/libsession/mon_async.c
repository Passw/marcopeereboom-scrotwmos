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

/* The monitor's async channel.  See mon_async.h. */

#include "lib/libsession/alert.h"
#include "lib/libsession/mon_async.h"
#include "lib/libsession/net_switch.h"	/* net_rights_pair, net_rec_* */
#include "lib/libsession/privsep.h"	/* MONITOR_MAX_SESSIONS */

#include <sys/socket.h>

#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* A drop or a refusal is said at most once in this many milliseconds. */
#define SAY_MS		1000

int
mon_async_pair(int sv[2])
{
	return (net_rights_pair(SOCK_SEQPACKET,
	    NET_RIGHTS_OFF_BOTH | NET_RIGHTS_SHUT_0, sv));
}

int
mon_async_check(const struct mon_async_rec *r, char *why, size_t whylen)
{
	const char	*bad = NULL;
	char		 id[ALERT_ID_LEN];
	size_t		 len, i;

	len = strnlen(r->name, sizeof(r->name));
	if (alert_words(r->code) == NULL)
		bad = "code";
	else if (alert_dead(r->code))
		bad = "code a dead end";
	else if (r->code == ALERT_LOST && (alert_words(r->object) == NULL ||
	    alert_dead(r->object)))
		bad = "object";
	else if (r->code == ALERT_NET_OOM ? r->object == 0 :
	    alert_obj_is_gpu(r->code) ?
	    !alert_gpu_obj_ok(r->object) : r->code != ALERT_LOST &&
	    r->object != ALERT_OBJ_NONE &&
	    (r->object == 0 || r->object > MONITOR_MAX_SESSIONS))
		bad = "object";
	else if (r->count == 0 || (r->count != 1 && r->code != ALERT_LOST))
		bad = "count";
	else if (len == sizeof(r->name))
		bad = "name unterminated";
	else if (strcmp(r->name, MON_ASYNC_NAME_NONE) != 0 &&
	    !session_name_valid(r->name))
		bad = "name";
	else {
		for (i = len; i < sizeof(r->name); i++)
			if (r->name[i] != '\0')
				bad = "name padding";
	}
	if (bad == NULL)
		return (0);
	alert_id(id, r->code, r->object);
	(void)snprintf(why, whylen, "%s (%s count %u)", bad, id,
	    (unsigned)r->count);
	return (-1);
}

int
mon_async_pack(struct mon_async_rec *r, uint32_t code, uint32_t object,
    uint32_t count, const char *name, char *why, size_t whylen)
{
	char	id[ALERT_ID_LEN];
	size_t	len;

	memset(r, 0, sizeof(*r));
	r->code = code;
	r->object = object;
	r->count = count;
	if (name == NULL)
		name = MON_ASYNC_NAME_NONE;
	len = strnlen(name, sizeof(r->name));
	if (len == sizeof(r->name)) {
		alert_id(id, code, object);
		(void)snprintf(why, whylen, "name too long (%s)", id);
		return (-1);
	}
	memcpy(r->name, name, len);
	return (mon_async_check(r, why, whylen));
}

void
mon_async_init(struct mon_async *m, int fd)
{
	memset(m, 0, sizeof(*m));
	m->fd = fd;
}

/* An end is gone: close ours, and say so once, whose end it was. */
static void
end_close(struct mon_async *m, int err, const char *whose)
{
	warnx("%s is gone (%s)", whose, strerror(err));
	(void)close(m->fd);
	m->fd = -1;
}

/*
 * One more thing to say: said now, with how many there were since the last
 * line, this one among them, unless a line went out in SAY_MS.  What is
 * held is not lost: flush says it.
 */
static void
say(struct mon_async *m, uint64_t now, const char *what)
{
	if (m->unsaid < UINT32_MAX)
		m->unsaid++;
	if (now < m->said_ms + SAY_MS)
		return;
	warnx("%s; %u since the last line", what, (unsigned)m->unsaid);
	m->said_ms = now;
	m->unsaid = 0;
}

/* Say now how many are held, however soon after the last line. */
static void
flush(struct mon_async *m, uint64_t now, const char *whose)
{
	warnx("%s: %u held since the last line", whose, (unsigned)m->unsaid);
	m->said_ms = now;
	m->unsaid = 0;
}

/* Count code about object as lost, and say it. */
static void
drop(struct mon_async *m, uint32_t code, uint32_t object, int err,
    uint64_t now)
{
	char	id[ALERT_ID_LEN], line[128];

	if (m->lost == 0 || alert_rank(code) > alert_rank(m->worst))
		m->worst = code;
	if (m->lost < UINT32_MAX)
		m->lost++;
	alert_id(id, code, object);
	(void)snprintf(line, sizeof(line), "monitor: alert %s dropped (%s)",
	    id, strerror(err));
	say(m, now, line);
}

static int
gone(int err)
{
	return (err == EPIPE || err == ECONNRESET || err == ENOTCONN);
}

void
mon_async_raise(struct mon_async *m, uint32_t code, uint32_t object,
    const char *name, uint64_t now)
{
	struct mon_async_rec	r;
	char			why[MON_ASYNC_WHY];
	int			err;

	if (mon_async_pack(&r, code, object, 1, name, why,
	    sizeof(why)) != 0) {
		warnx("monitor: alert refused: %s", why);
		return;
	}
	if (m->fd == -1) {
		drop(m, code, object, EPIPE, now);
		return;
	}
	if (net_rec_send(m->fd, &r, sizeof(r), -1) == 0)
		return;
	err = errno;
	if (gone(err))
		end_close(m, err, "monitor: alerts: the compositor's end");
	drop(m, code, object, err, now);
}

void
mon_async_pass(struct mon_async *m, uint64_t now)
{
	struct mon_async_rec	r;
	char			why[MON_ASYNC_WHY];
	int			err;

	if (m->lost > 0 && m->fd != -1) {
		/*
		 * worst is a code raise packed.  Were it not, say the count
		 * once, in the reason, and clear it: not a line a pass.
		 */
		if (mon_async_pack(&r, ALERT_LOST, m->worst, m->lost, NULL,
		    why, sizeof(why)) != 0) {
			warnx("monitor: alert refused: %s", why);
			m->lost = 0;
		} else if (net_rec_send(m->fd, &r, sizeof(r), -1) == 0)
			m->lost = 0;
		else {
			err = errno;
			if (gone(err))
				end_close(m, err,
				    "monitor: alerts: the compositor's end");
		}
	}
	if (m->unsaid > 0 && now >= m->said_ms + SAY_MS)
		flush(m, now, "monitor: alerts");
}

/* A record the compositor does not take: counted, and said. */
static void
refuse(struct mon_async *m, uint64_t now, const char *why)
{
	char	line[MON_ASYNC_WHY + 32];

	(void)snprintf(line, sizeof(line), "alerts: a record refused: %s",
	    why);
	say(m, now, line);
}

size_t
mon_async_read(struct mon_async *m, struct mon_async_rec *out, size_t max,
    uint64_t now, int *ended)
{
	char	why[MON_ASYNC_WHY];
	size_t	n = 0, i;
	int	rfd, err;

	*ended = 0;
	for (i = 0; i < max && m->fd != -1; i++) {
		if (net_rec_recv(m->fd, &out[n], sizeof(out[n]), &rfd) != 0) {
			err = errno;
			if (err == EAGAIN)
				break;
			if (err == EPROTO) {
				refuse(m, now, "not one alert: its length or "
				    "a control message");
				continue;
			}
			if (m->unsaid > 0)
				flush(m, now, "alerts");
			end_close(m, err, "alerts: the monitor's end");
			*ended = 1;
			break;
		}
		/* No alert carries a descriptor: close one, refuse it. */
		if (rfd != -1) {
			(void)close(rfd);
			refuse(m, now, "a descriptor");
			continue;
		}
		if (mon_async_check(&out[n], why, sizeof(why)) != 0) {
			refuse(m, now, why);
			continue;
		}
		n++;
	}
	return (n);
}
