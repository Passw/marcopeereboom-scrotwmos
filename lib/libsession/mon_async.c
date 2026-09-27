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

/* A drop is logged at most once in this many milliseconds. */
#define SAY_MS		1000

int
mon_async_pair(int sv[2])
{
	int	saved;

	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_BOTH, sv) != 0)
		return (-1);
	if (shutdown(sv[0], SHUT_RD) != 0) {
		saved = errno;
		(void)close(sv[0]);
		(void)close(sv[1]);
		sv[0] = sv[1] = -1;
		errno = saved;
		return (-1);
	}
	return (0);
}

int
mon_async_check(const struct mon_async_rec *r, char *why, size_t whylen)
{
	const char	*bad = NULL;
	size_t		 len, i;

	len = strnlen(r->name, sizeof(r->name));
	if (alert_words(r->code) == NULL)
		bad = "code";
	else if (alert_dead(r->code))
		bad = "code a dead end";
	else if (r->code == ALERT_LOST && (alert_words(r->object) == NULL ||
	    alert_dead(r->object)))
		bad = "object";
	else if (r->code != ALERT_LOST && r->object != ALERT_OBJ_NONE &&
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
	(void)snprintf(why, whylen, "%s (#%08X object %08X count %u)",
	    bad, (unsigned)r->code, (unsigned)r->object, (unsigned)r->count);
	return (-1);
}

int
mon_async_pack(struct mon_async_rec *r, uint32_t code, uint32_t object,
    uint32_t count, const char *name, char *why, size_t whylen)
{
	size_t	len;

	memset(r, 0, sizeof(*r));
	r->code = code;
	r->object = object;
	r->count = count;
	if (name == NULL)
		name = MON_ASYNC_NAME_NONE;
	len = strnlen(name, sizeof(r->name));
	if (len == sizeof(r->name)) {
		(void)snprintf(why, whylen, "name too long (#%08X)",
		    (unsigned)code);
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

/* The compositor is gone: close the end, and say so once. */
static void
end_close(struct mon_async *m, int err)
{
	warnx("monitor: alerts: the compositor's end is gone (%s)",
	    strerror(err));
	(void)close(m->fd);
	m->fd = -1;
}

/* Count code as lost, and log it unless a line went out in SAY_MS. */
static void
drop(struct mon_async *m, uint32_t code, int err, uint64_t now)
{
	if (m->lost < UINT32_MAX)
		m->lost++;
	if (alert_rank(code) > alert_rank(m->worst))
		m->worst = code;
	if (m->unsaid < UINT32_MAX)
		m->unsaid++;
	if (now < m->said_ms + SAY_MS)
		return;
	warnx("monitor: alert #%08X dropped (%s); %u dropped since the "
	    "last line", (unsigned)code, strerror(err), (unsigned)m->unsaid);
	m->said_ms = now;
	m->unsaid = 0;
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
		drop(m, code, EPIPE, now);
		return;
	}
	if (net_rec_send(m->fd, &r, sizeof(r), -1) == 0)
		return;
	err = errno;
	if (gone(err))
		end_close(m, err);
	drop(m, code, err, now);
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
			m->worst = 0;
		} else if (net_rec_send(m->fd, &r, sizeof(r), -1) == 0) {
			m->lost = 0;
			m->worst = 0;
		} else {
			err = errno;
			if (gone(err))
				end_close(m, err);
		}
	}
	if (m->unsaid > 0 && now >= m->said_ms + SAY_MS) {
		warnx("monitor: %u alerts dropped since the last line",
		    (unsigned)m->unsaid);
		m->said_ms = now;
		m->unsaid = 0;
	}
}

size_t
mon_async_read(int fd, struct mon_async_rec *out, size_t max,
    size_t *refused, char *why, size_t whylen, int *ended)
{
	size_t	n = 0, i;
	int	rfd;

	for (i = 0; i < max; i++) {
		if (net_rec_recv(fd, &out[n], sizeof(out[n]), &rfd) != 0) {
			if (errno == EPROTO) {
				(void)snprintf(why, whylen,
				    "not one alert: its length or a control "
				    "message");
				(*refused)++;
				continue;
			}
			if (errno != EAGAIN)
				*ended = 1;
			break;
		}
		/* No alert carries a descriptor: close one, refuse it. */
		if (rfd != -1) {
			(void)close(rfd);
			(void)snprintf(why, whylen, "a descriptor");
			(*refused)++;
			continue;
		}
		if (mon_async_check(&out[n], why, whylen) != 0) {
			(*refused)++;
			continue;
		}
		n++;
	}
	return (n);
}
