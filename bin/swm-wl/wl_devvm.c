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
		t->asked[i] = false;
		rv = 2;
	} else if (t->d[i].authorized == u->authorized) {
		t->d[i] = *u;
		return (1);
	}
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

	/* Every field the stamp has: the device the monitor judged. */
	if (i == t->n || memcmp(t->d[i].attr, u->attr, sizeof(u->attr)) != 0 ||
	    memcmp(t->d[i].str, u->str, sizeof(u->str)) != 0)
		return (NULL);
	return (&t->d[i]);
}
