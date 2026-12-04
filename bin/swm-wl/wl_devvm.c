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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bin/swm-wl/wl_devvm.h"
#include "lib/libcompat/strl.h"
#include "lib/libsession/sysfs.h"

bool
devvm_stamp_same(const struct bus_dev_usb *a, const struct bus_dev_usb *b)
{
	return (strcmp(a->port, b->port) == 0 &&
	    memcmp(a->attr, b->attr, sizeof(a->attr)) == 0 &&
	    memcmp(a->str, b->str, sizeof(a->str)) == 0);
}

static size_t
devvm_at(const struct devvm_usbs *t, const char *port)
{
	size_t	i;

	for (i = 0; i < t->n && strcmp(t->d[i].port, port) != 0; i++)
		;
	return (i);
}

int
devvm_take(struct devvm_usbs *t, const struct bus_msg *m, char *line,
    size_t len)
{
	const struct bus_dev_usb	*u = &m->u.dev_usb;
	const char			*port;
	size_t				 i;
	int				 rv = 1;

	line[0] = '\0';
	if (m->hdr.type == BUS_MSG_DEV_GONE) {
		port = m->u.dev_gone.port;
		if (bus_msg_validate_dev_gone(&m->u.dev_gone) != 0 ||
		    !sys_usb_port_ok(port))
			return (-1);
		if ((i = devvm_at(t, port)) == t->n)
			return (0);
		(void)snprintf(line, len, "usb %s %s:%s removed", port,
		    t->d[i].attr[BUS_DEV_VENDOR], t->d[i].attr[BUS_DEV_PRODUCT]);
		t->d[i] = t->d[--t->n];
		t->asked[i] = t->asked[t->n];
		t->granted[i] = t->granted[t->n];
		return (1);
	}
	if (m->hdr.type != BUS_MSG_DEV_USB || bus_msg_validate_dev_usb(u) != 0 ||
	    !sys_usb_port_ok(u->port))
		return (-1);
	if ((i = devvm_at(t, u->port)) == t->n) {
		if (t->n == DEVVM_USBS) {
			(void)snprintf(line, len, "usb %s: %d devices held, "
			    "refused", u->port, DEVVM_USBS);
			return (0);
		}
		t->n++;
		rv = 2;
	} else if (!devvm_stamp_same(&t->d[i], u)) {
		rv = 2;
	} else if (t->d[i].authorized == u->authorized) {
		t->d[i] = *u;
		return (1);
	}
	/* A device come: its port's grant and ask were another's. */
	if (rv == 2)
		t->asked[i] = t->granted[i] = false;
	t->d[i] = *u;
	(void)snprintf(line, len, "usb %s %s:%s class %s, %s", u->port,
	    u->attr[BUS_DEV_VENDOR], u->attr[BUS_DEV_PRODUCT],
	    u->attr[BUS_DEV_CLASS], u->authorized ? "authorized" :
	    "not authorized");
	return (rv);
}

void
devvm_auth(const struct bus_dev_usb *u, int on, struct bus_msg *out)
{
	memset(out, 0, sizeof(*out));
	(void)strlcpy(out->u.dev_auth.port, u->port,
	    sizeof(out->u.dev_auth.port));
	out->u.dev_auth.id = strtoul(u->attr[BUS_DEV_VENDOR], NULL, 16) << 16 |
	    strtoul(u->attr[BUS_DEV_PRODUCT], NULL, 16);
	out->u.dev_auth.on = on != 0;
	out->hdr.type = BUS_MSG_DEV_AUTH;
	out->hdr.len = sizeof(out->u.dev_auth);
}

const struct bus_dev_usb *
devvm_same(const struct devvm_usbs *t, const struct bus_dev_usb *u)
{
	size_t	i = devvm_at(t, u->port);

	if (i == t->n || !devvm_stamp_same(&t->d[i], u))
		return (NULL);
	return (&t->d[i]);
}

/* v added to *acc, held within DEVVM_MOTION_MAX either way. */
static void
devvm_add(int32_t *acc, int32_t v)
{
	int64_t	s = (int64_t)*acc + v;

	*acc = (int32_t)(s > DEVVM_MOTION_MAX ? DEVVM_MOTION_MAX :
	    s < -DEVVM_MOTION_MAX ? -DEVVM_MOTION_MAX : s);
}

int
devvm_input(const struct bus_msg *m, struct devvm_motion *mo,
    const struct devvm_input_ops *ops, void *arg)
{
	const struct bus_dev_event	*e;
	uint64_t			 i;

	if (m->hdr.type != BUS_MSG_DEV_INPUT ||
	    bus_msg_validate_dev_input(&m->u.dev_input) != 0)
		return (-1);
	for (i = 0; i < m->u.dev_input.n; i++) {
		e = &m->u.dev_input.ev[i];
		switch (e->type) {
		case BUS_EV_KEY:
			if (e->code >= DEVVM_BTN_LEFT &&
			    e->code <= DEVVM_BTN_TASK)
				ops->button(arg, e->code, e->value == 1);
			else if (e->code < DEVVM_BTN_MISC ||
			    e->code >= DEVVM_KEY_OK)
				ops->key(arg, e->code, e->value == 1);
			break;
		case BUS_EV_REL:
			if (e->code == BUS_REL_X)
				devvm_add(&mo->dx, e->value);
			else if (e->code == BUS_REL_Y)
				devvm_add(&mo->dy, e->value);
			else
				ops->axis(arg, e->code == BUS_REL_HWHEEL,
				    e->value);
			break;
		default:			/* BUS_EV_SYN: the frame's end */
			if (mo->dx != 0 || mo->dy != 0)
				ops->motion(arg, mo->dx, mo->dy);
			mo->dx = mo->dy = 0;
			ops->frame(arg);
			break;
		}
	}
	return (0);
}

size_t
devvm_let_in(const struct devvm_usbs *t, struct bus_dev_usb *one)
{
	size_t	i, n = 0, at = 0;

	for (i = 0; i < t->n; i++) {
		if (!t->d[i].authorized && !t->granted[i])
			continue;
		if (n++ == 0)
			at = i;
	}
	if (one != NULL) {
		if (n == 1)
			*one = t->d[at];
		else
			memset(one, 0, sizeof(*one));
	}
	return (n);
}

void
devvm_grant(struct devvm_usbs *t, const struct bus_dev_usb *u, bool on)
{
	size_t	i = devvm_at(t, u->port);

	if (i < t->n)
		t->granted[i] = on;
}
