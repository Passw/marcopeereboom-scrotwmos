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

#include "lib/libbus/bus_msg.h"

#include <limits.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

struct msg_info {
	uint64_t	type;
	uint64_t	payload_len;
	const char	*name;
	int		direction;	/* BUS_DIR_* */
};

static const struct msg_info msg_table[] = {
	{ BUS_MSG_HELLO,		sizeof(struct bus_hello),
	    "HELLO",		BUS_DIR_BIDIR },
	{ BUS_MSG_HELLO_ACK,		sizeof(struct bus_hello_ack),
	    "HELLO_ACK",	BUS_DIR_BIDIR },
	{ BUS_MSG_PING,			0,
	    "PING",		BUS_DIR_BIDIR },
	{ BUS_MSG_PONG,			0,
	    "PONG",		BUS_DIR_BIDIR },
	{ BUS_MSG_SHUTDOWN,		0,
	    "SHUTDOWN",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_SURFACE_CREATE,	sizeof(struct bus_surface_create),
	    "SURFACE_CREATE",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_SURFACE_DAMAGE,	sizeof(struct bus_surface_damage),
	    "SURFACE_DAMAGE",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_SURFACE_RESIZE,	sizeof(struct bus_surface_resize),
	    "SURFACE_RESIZE",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_SURFACE_CONFIGURE,	sizeof(struct bus_surface_configure),
	    "SURFACE_CONFIGURE", BUS_DIR_TO_SESSION },
	{ BUS_MSG_SURFACE_DESTROY,	sizeof(struct bus_surface_destroy),
	    "SURFACE_DESTROY",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_SURFACE_CLOSE,	sizeof(struct bus_surface_close),
	    "SURFACE_CLOSE",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_FRAME_DAMAGE,		sizeof(struct bus_frame_damage),
	    "FRAME_DAMAGE",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_SURFACE_META,		sizeof(struct bus_surface_meta),
	    "SURFACE_META",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_SURFACE_REQUEST,	sizeof(struct bus_surface_request),
	    "SURFACE_REQUEST",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_MENU,			sizeof(struct bus_menu),
	    "MENU",		BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_OUTPUT_SIZE,		sizeof(struct bus_output_size),
	    "OUTPUT_SIZE",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_KEYMAP,		sizeof(struct bus_keymap),
	    "KEYMAP",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_KEY,			sizeof(struct bus_key),
	    "KEY",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_POINTER,		sizeof(struct bus_pointer),
	    "POINTER",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_ENTER,		sizeof(struct bus_enter_leave),
	    "ENTER",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_LEAVE,		sizeof(struct bus_enter_leave),
	    "LEAVE",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_SCROLL,		sizeof(struct bus_scroll),
	    "SCROLL",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_CLIP_SYNC,		sizeof(struct bus_clip_sync),
	    "CLIP_SYNC",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_SHM_CREATE,		sizeof(struct bus_shm_create),
	    "SHM_CREATE",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_SHM_DESTROY,		sizeof(struct bus_shm_destroy),
	    "SHM_DESTROY",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_BUF_FORMATS,		sizeof(struct bus_buf_formats),
	    "BUF_FORMATS",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_BUF_ADD,		sizeof(struct bus_buf_add),
	    "BUF_ADD",		BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_BUF_FRAME,		sizeof(struct bus_buf_frame),
	    "BUF_FRAME",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_BUF_REMOVE,		sizeof(struct bus_buf_remove),
	    "BUF_REMOVE",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_BUF_RELEASE,		sizeof(struct bus_buf_release),
	    "BUF_RELEASE",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_BUF_PICK,		sizeof(struct bus_buf_pick),
	    "BUF_PICK",		BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_BUF_GIVE,		sizeof(struct bus_buf_add),
	    "BUF_GIVE",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_SCREEN_OUTPUT,	sizeof(struct bus_screen_output),
	    "SCREEN_OUTPUT",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_SRC_ADD,		sizeof(struct bus_src_add),
	    "SRC_ADD",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_SRC_DROP,		sizeof(struct bus_src_drop),
	    "SRC_DROP",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_SCENE_ITEMS,		sizeof(struct bus_scene_items),
	    "SCENE_ITEMS",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_SCENE,		sizeof(struct bus_scene),
	    "SCENE",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_SPAWN,		sizeof(struct bus_spawn),
	    "SPAWN",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_SPAWN_IN,		sizeof(struct bus_spawn_data),
	    "SPAWN_IN",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_SPAWN_STOP,		sizeof(struct bus_spawn_id),
	    "SPAWN_STOP",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_SPAWN_OUT,		sizeof(struct bus_spawn_data),
	    "SPAWN_OUT",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_SPAWN_EXIT,		sizeof(struct bus_spawn_exit),
	    "SPAWN_EXIT",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_SPAWN_JOB,		sizeof(struct bus_spawn_job),
	    "SPAWN_JOB",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_SPAWN_ARG,		sizeof(struct bus_spawn_data),
	    "SPAWN_ARG",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_SPAWN_IN_TAKEN,	sizeof(struct bus_spawn_taken),
	    "SPAWN_IN_TAKEN",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_SPAWN_OUT_TAKEN,	sizeof(struct bus_spawn_taken),
	    "SPAWN_OUT_TAKEN",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_SPAWN_DONE,		sizeof(struct bus_spawn_done),
	    "SPAWN_DONE",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_OPEN,			sizeof(struct bus_open),
	    "OPEN",		BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_OPEN_DATA,		sizeof(struct bus_spawn_data),
	    "OPEN_DATA",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_OPEN_TAKEN,		sizeof(struct bus_spawn_taken),
	    "OPEN_TAKEN",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_OPEN_DONE,		sizeof(struct bus_spawn_exit),
	    "OPEN_DONE",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_FILE_IN,		sizeof(struct bus_spawn_data),
	    "FILE_IN",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_FILE_TAKEN,		sizeof(struct bus_spawn_taken),
	    "FILE_TAKEN",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_FILE_FAILED,		sizeof(struct bus_spawn_id),
	    "FILE_FAILED",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_OPEN_HERE,		sizeof(struct bus_spawn_id),
	    "OPEN_HERE",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_OPEN_OWN,		sizeof(struct bus_open),
	    "OPEN_OWN",		BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_SPAWN_OWN,		sizeof(struct bus_spawn_own),
	    "SPAWN_OWN",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_CTL_SESSIONS,		0,
	    "CTL_SESSIONS",	BUS_DIR_CTL_TO_SERVER },
	{ BUS_MSG_CTL_SESSION,		sizeof(struct bus_ctl_session),
	    "CTL_SESSION",	BUS_DIR_CTL_TO_CLIENT },
	{ BUS_MSG_CTL_SPAWN,		sizeof(struct bus_ctl_spawn),
	    "CTL_SPAWN",	BUS_DIR_CTL_TO_SERVER },
	{ BUS_MSG_CTL_IN,		sizeof(struct bus_spawn_data),
	    "CTL_IN",		BUS_DIR_CTL_TO_SERVER },
	{ BUS_MSG_CTL_STOP,		sizeof(struct bus_spawn_id),
	    "CTL_STOP",		BUS_DIR_CTL_TO_SERVER },
	{ BUS_MSG_CTL_JOB,		sizeof(struct bus_spawn_id),
	    "CTL_JOB",		BUS_DIR_CTL_TO_CLIENT },
	{ BUS_MSG_CTL_OUT,		sizeof(struct bus_spawn_data),
	    "CTL_OUT",		BUS_DIR_CTL_TO_CLIENT },
	{ BUS_MSG_CTL_EXIT,		sizeof(struct bus_spawn_exit),
	    "CTL_EXIT",		BUS_DIR_CTL_TO_CLIENT },
	{ BUS_MSG_CTL_DONE,		sizeof(struct bus_ctl_done),
	    "CTL_DONE",		BUS_DIR_CTL_TO_CLIENT },
	{ BUS_MSG_CTL_WAITS,		0,
	    "CTL_WAITS",	BUS_DIR_CTL_TO_SERVER },
	{ BUS_MSG_CTL_WAIT,		sizeof(struct bus_ctl_wait),
	    "CTL_WAIT",		BUS_DIR_CTL_TO_CLIENT },
	{ BUS_MSG_CTL_APPROVE,		sizeof(struct bus_spawn_id),
	    "CTL_APPROVE",	BUS_DIR_CTL_TO_SERVER },
	{ BUS_MSG_CTL_REFUSE,		sizeof(struct bus_spawn_id),
	    "CTL_REFUSE",	BUS_DIR_CTL_TO_SERVER },
	{ BUS_MSG_CTL_ARG,		sizeof(struct bus_spawn_data),
	    "CTL_ARG",		BUS_DIR_CTL_TO_SERVER },
	{ BUS_MSG_CTL_READ,		sizeof(struct bus_ctl_read),
	    "CTL_READ",		BUS_DIR_CTL_TO_SERVER },
	{ BUS_MSG_NET_PORT_ADD,		sizeof(struct bus_net_port_add),
	    "NET_PORT_ADD",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_NET_PORT_DEL,		sizeof(struct bus_net_port_del),
	    "NET_PORT_DEL",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_NET_PORT_DROPPED,	sizeof(struct bus_net_port_dropped),
	    "NET_PORT_DROPPED",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_NET_TIME,		sizeof(struct bus_net_time),
	    "NET_TIME",		BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_NET_WIFI_SCAN,	sizeof(struct bus_net_wifi_scan),
	    "NET_WIFI_SCAN",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_NET_WIFI_LINK,	sizeof(struct bus_net_wifi_link),
	    "NET_WIFI_LINK",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_NET_WIFI_JOIN,	sizeof(struct bus_net_wifi_join),
	    "NET_WIFI_JOIN",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_NET_UPLINK,		sizeof(struct bus_net_uplink),
	    "NET_UPLINK",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_NET_UPLINK_MODE,	sizeof(struct bus_net_uplink_mode),
	    "NET_UPLINK_MODE",	BUS_DIR_TO_SESSION },
	{ BUS_MSG_NET_STATS,		sizeof(struct bus_net_stats),
	    "NET_STATS",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_DEV_USB,		sizeof(struct bus_dev_usb),
	    "DEV_USB",		BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_DEV_GONE,		sizeof(struct bus_dev_gone),
	    "DEV_GONE",		BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_DEV_AUTH,		sizeof(struct bus_dev_auth),
	    "DEV_AUTH",		BUS_DIR_TO_SESSION },
	{ BUS_MSG_DEV_INPUT,		sizeof(struct bus_dev_input),
	    "DEV_INPUT",	BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_DEV_LINK,		sizeof(struct bus_dev_link),
	    "DEV_LINK",		BUS_DIR_TO_COMPOSITOR },
	{ BUS_MSG_NET_DEVVM_LINK,	sizeof(struct bus_dev_link),
	    "NET_DEVVM_LINK",	BUS_DIR_TO_SESSION },
};

#define MSG_TABLE_LEN	(sizeof(msg_table) / sizeof(msg_table[0]))

static const struct msg_info *
msg_lookup(uint64_t type)
{
	size_t	i;

	for (i = 0; i < MSG_TABLE_LEN; i++) {
		if (msg_table[i].type == type)
			return (&msg_table[i]);
	}
	return (NULL);
}

uint64_t
bus_msg_payload_len(uint64_t type, int *valid)
{
	const struct msg_info	*mi;

	mi = msg_lookup(type);
	if (mi == NULL) {
		if (valid != NULL)
			*valid = 0;
		return (0);
	}
	if (valid != NULL)
		*valid = 1;
	return (mi->payload_len);
}

const char *
bus_msg_type_name(uint64_t type)
{
	const struct msg_info	*mi;

	mi = msg_lookup(type);
	if (mi == NULL)
		return ("UNKNOWN");
	return (mi->name);
}

int
bus_msg_validate(const struct bus_hdr *hdr, uint64_t max_len)
{
	const struct msg_info	*mi;

	if (hdr == NULL)
		return (-1);

	mi = msg_lookup(hdr->type);
	if (mi == NULL)
		return (-1);

	/* Payload length must match exactly. */
	if (hdr->len != mi->payload_len)
		return (-1);

	/* Reject oversized messages. */
	if (hdr->len > max_len)
		return (-1);

	return (0);
}

int
bus_msg_direction(uint64_t type)
{
	const struct msg_info	*mi;

	mi = msg_lookup(type);
	if (mi == NULL)
		return (0);
	return (mi->direction);
}

int
bus_msg_validate_surface_create(const struct bus_surface_create *sc)
{
	if (sc == NULL)
		return (-1);
	if (sc->surface_id == 0)
		return (-1);
	if (sc->width == 0 || sc->width > BUS_SURFACE_MAX_DIM)
		return (-1);
	if (sc->height == 0 || sc->height > BUS_SURFACE_MAX_DIM)
		return (-1);
	if (sc->format != BUS_FMT_ARGB8888 && sc->format != BUS_FMT_XRGB8888)
		return (-1);
	if (sc->flags & ~(BUS_CREATE_LAYER | BUS_CREATE_LAYER_MASK |
	    BUS_CREATE_KBD_MASK))
		return (-1);
	/* Three interactivity values are defined; the fourth is not. */
	if (BUS_CREATE_KBD_OF(sc->flags) > BUS_CREATE_KBD_ONDEMAND)
		return (-1);
	/* Layer bits without the flag name a layer nothing asked for. */
	if (!(sc->flags & BUS_CREATE_LAYER) &&
	    (sc->flags & BUS_CREATE_LAYER_MASK))
		return (-1);
	return (0);
}

int
bus_msg_validate_surface_meta(const struct bus_surface_meta *sm)
{
	if (sm == NULL)
		return (-1);
	if (sm->surface_id == 0)
		return (-1);
	if (memchr(sm->title, '\0', sizeof(sm->title)) == NULL)
		return (-1);
	if (memchr(sm->app_id, '\0', sizeof(sm->app_id)) == NULL)
		return (-1);
	return (0);
}

int
bus_msg_validate_surface_request(const struct bus_surface_request *sr)
{
	if (sr == NULL)
		return (-1);
	if (sr->surface_id == 0)
		return (-1);
	if (sr->request > BUS_REQ_MINIMIZE)
		return (-1);
	if (sr->value > 1)
		return (-1);
	return (0);
}

int
bus_msg_validate_menu(const struct bus_menu *m)
{
	if (m == NULL || m->open > 1)
		return (-1);
	return (0);
}

int
bus_msg_validate_output_size(const struct bus_output_size *os)
{
	if (os == NULL)
		return (-1);
	if (os->width == 0 || os->width > BUS_SURFACE_MAX_DIM)
		return (-1);
	if (os->height == 0 || os->height > BUS_SURFACE_MAX_DIM)
		return (-1);
	return (0);
}

int
bus_msg_validate_keymap(const struct bus_keymap *km)
{
	if (km == NULL)
		return (-1);
	if (km->size == 0 || km->size > BUS_KEYMAP_MAX)
		return (-1);
	return (0);
}

int
bus_msg_validate_clip_sync(const struct bus_clip_sync *cs)
{
	if (cs == NULL || cs->on > 1)
		return (-1);
	return (0);
}

int
bus_msg_validate_shm_create(const struct bus_shm_create *sc)
{
	if (sc == NULL)
		return (-1);
	if (sc->shm_id == 0)
		return (-1);
	if (sc->size == 0 || sc->size > BUS_SHM_MAX_SIZE)
		return (-1);
	return (0);
}

int
bus_msg_validate_spawn(const struct bus_spawn *sp)
{
	const char	*cmd;

	if (sp == NULL)
		return (-1);
	cmd = (const char *)sp->cmd;
	if (memchr(cmd, '\0', BUS_SPAWN_CMD_MAX) == NULL || cmd[0] == '\0')
		return (-1);
	return (0);
}

int
bus_msg_validate_spawn_job(const struct bus_spawn_job *sj)
{
	if (sj == NULL || sj->id == 0 || sj->len < 1 ||
	    sj->len > BUS_SPAWN_ARGV_MAX || sj->argc < 1 || sj->argc > sj->len)
		return (-1);
	return (0);
}

/*
 * A chunk: its id 0 or not as wanted, an fd of fd_lo..fd_hi, at least
 * min of n bytes, and zeros past them.
 */
static int
spawn_data(const struct bus_spawn_data *d, int id0, uint64_t fd_lo,
    uint64_t fd_hi, uint64_t min)
{
	uint64_t	i;

	if (d == NULL || (d->id == 0) != id0 || d->fd < fd_lo ||
	    d->fd > fd_hi || d->n < min || d->n > BUS_SPAWN_CHUNK)
		return (-1);
	for (i = d->n; i < BUS_SPAWN_CHUNK; i++)
		if (d->data[i] != 0)
			return (-1);
	return (0);
}

int
bus_msg_validate_spawn_arg(const struct bus_spawn_data *d)
{
	return (spawn_data(d, 0, 0, 0, 1));
}

int
bus_msg_validate_ctl_arg(const struct bus_spawn_data *d)
{
	return (spawn_data(d, 1, 0, 0, 1));
}

int
bus_msg_validate_spawn_in(const struct bus_spawn_data *d)
{
	return (spawn_data(d, 0, 0, 0, 0));
}

int
bus_msg_validate_spawn_out(const struct bus_spawn_data *d)
{
	return (spawn_data(d, 0, STDOUT_FILENO, STDERR_FILENO, 1));
}

int
bus_msg_validate_spawn_taken(const struct bus_spawn_taken *t)
{
	if (t == NULL || t->id == 0 || t->n < 1 || t->n > BUS_SPAWN_WINDOW)
		return (-1);
	return (0);
}

int
bus_msg_validate_spawn_id(const struct bus_spawn_id *si)
{
	if (si == NULL || si->id == 0)
		return (-1);
	return (0);
}

int
bus_msg_validate_spawn_exit(const struct bus_spawn_exit *e,
    uint64_t flags_ok)
{
	if (e == NULL || e->id == 0 || (e->flags & ~(flags_ok &
	    BUS_SPAWN_FLAGS)) != 0 || e->status > 0xffff)
		return (-1);
	if ((e->flags & (BUS_SPAWN_REFUSED | BUS_SPAWN_LOST)) && e->status != 0)
		return (-1);
	return (0);
}

int
bus_msg_validate_spawn_done(const struct bus_spawn_done *d)
{
	return (d == NULL || d->status > 0xffff ? -1 : 0);
}

/* A type: printable, no space, NUL-terminated, zeros after it. */
static int
open_type_ok(const struct bus_open *o)
{
	size_t	i, n;

	n = strnlen(o->type, sizeof(o->type));
	if (n == 0 || n == sizeof(o->type))
		return (-1);
	for (i = 0; i < n; i++)
		if (o->type[i] <= ' ' || o->type[i] > '~')
			return (-1);
	for (; i < sizeof(o->type); i++)
		if (o->type[i] != '\0')
			return (-1);
	return (0);
}

int
bus_msg_validate_open(const struct bus_open *o)
{
	if (o == NULL || o->id == 0 || o->len > BUS_OPEN_MAX)
		return (-1);
	return (open_type_ok(o));
}

int
bus_msg_validate_open_own(const struct bus_open *o)
{
	if (o == NULL || o->id != 0 || o->len != 0)
		return (-1);
	return (open_type_ok(o));
}

int
bus_msg_validate_spawn_own(const struct bus_spawn_own *o)
{
	size_t	i, n;

	if (o == NULL || o->id == 0 || o->what < BUS_OWN_FILE_OUT ||
	    o->what > BUS_OWN_CLIP_IN)
		return (-1);
	n = strnlen(o->name, sizeof(o->name));
	if (n == sizeof(o->name) || (o->what == BUS_OWN_FILE_IN) != (n > 0) ||
	    o->name[0] == '.')
		return (-1);
	for (i = 0; i < n; i++)
		if (!((o->name[i] >= 'a' && o->name[i] <= 'z') ||
		    (o->name[i] >= 'A' && o->name[i] <= 'Z') ||
		    (o->name[i] >= '0' && o->name[i] <= '9') ||
		    o->name[i] == '.' || o->name[i] == '_' ||
		    o->name[i] == '-'))
			return (-1);
	for (; i < sizeof(o->name); i++)
		if (o->name[i] != '\0')
			return (-1);
	return (0);
}

int
bus_msg_validate_open_done(const struct bus_spawn_exit *e)
{
	if (e == NULL || e->id == 0 || e->status != 0 || (e->flags != 0 &&
	    e->flags != BUS_SPAWN_REFUSED &&
	    e->flags != (BUS_SPAWN_REFUSED | BUS_OPEN_NO_VIEWER)))
		return (-1);
	return (0);
}

/* A NUL-terminated string of 1 to len - 1 bytes, zeros after it. */
static int
ctl_string(const char *s, size_t len)
{
	const char	*nul;

	if ((nul = memchr(s, '\0', len)) == NULL || nul == s)
		return (-1);
	for (; nul < s + len; nul++)
		if (*nul != '\0')
			return (-1);
	return (0);
}

int
bus_msg_validate_ctl_session(const struct bus_ctl_session *cs)
{
	if (cs == NULL || ctl_string(cs->name, sizeof(cs->name)) != 0)
		return (-1);
	if (cs->kind > BUS_CTL_KIND_SHAPE)
		return (-1);
	if (cs->up > 1)
		return (-1);
	return (0);
}

int
bus_msg_validate_ctl_spawn(const struct bus_ctl_spawn *cs)
{
	size_t	i;

	if (cs == NULL)
		return (-1);
	if (cs->job == 0 && ctl_string(cs->session, sizeof(cs->session)) != 0)
		return (-1);
	for (i = 0; cs->job != 0 && i < sizeof(cs->session); i++)
		if (cs->session[i] != '\0')
			return (-1);
	if (cs->len < 1 || cs->len > BUS_SPAWN_ARGV_MAX || cs->argc < 1 ||
	    cs->argc > cs->len || cs->in > 1)
		return (-1);
	return (0);
}

int
bus_msg_validate_ctl_read(const struct bus_ctl_read *cr)
{
	if (cr == NULL || cr->job == 0 ||
	    ctl_string(cr->kind, sizeof(cr->kind)) != 0)
		return (-1);
	return (0);
}

int
bus_msg_validate_ctl_done(const struct bus_ctl_done *cd)
{
	if (cd == NULL || cd->code > BUS_CTL_CODE_MAX ||
	    memchr(cd->why, '\0', sizeof(cd->why)) == NULL)
		return (-1);
	return (0);
}

int
bus_msg_validate_ctl_wait(const struct bus_ctl_wait *cw)
{
	if (cw == NULL || cw->id == 0 || cw->pid < 1 || cw->pid > INT_MAX ||
	    ctl_string(cw->exe, sizeof(cw->exe)) != 0)
		return (-1);
	return (0);
}

int
bus_spawn_words(const char *words, size_t len, uint64_t argc)
{
	uint64_t	n = 0;
	size_t		i;

	if (words == NULL || len == 0 || words[len - 1] != '\0')
		return (-1);
	for (i = 0; i < len; i++)
		if (words[i] == '\0')
			n++;
	return (n == argc ? 0 : -1);
}

/* c into cmd at *off, with room left for the NUL: 0, or -1 when full. */
static int
cmd_put(char *cmd, size_t *off, const char *c)
{
	size_t	len = strlen(c);

	if (*off + len >= BUS_SPAWN_CMD_MAX)
		return (-1);
	memcpy(cmd + *off, c, len);
	*off += len;
	return (0);
}

int
bus_spawn_cmd(char cmd[BUS_SPAWN_CMD_MAX], int argc, char *const argv[])
{
	const char	*p;
	char		 c[2] = { 0, 0 };
	size_t		 off = 0;
	int		 i, rc = argc < 1 ? -1 : 0;

	for (i = 0; rc == 0 && i < argc; i++) {
		if (i > 0)
			rc |= cmd_put(cmd, &off, " ");
		rc |= cmd_put(cmd, &off, "'");
		for (p = argv[i]; rc == 0 && *p != '\0'; p++) {
			c[0] = *p;
			/* '\'': the quote ends, a quote escaped, it resumes. */
			rc |= cmd_put(cmd, &off, *p == '\'' ? "'\\''" : c);
		}
		rc |= cmd_put(cmd, &off, "'");
	}
	cmd[rc == 0 ? off : 0] = '\0';
	return (rc);
}

static int
net_tag(uint64_t tag, uint64_t maxtag)
{
	return (maxtag <= BUS_NET_TAG_MAX && tag >= BUS_NET_TAG_MIN &&
	    tag <= maxtag);
}

int
bus_msg_validate_net_port_add(const struct bus_net_port_add *pa,
    uint64_t maxtag)
{
	if (pa == NULL || !net_tag(pa->tag, maxtag))
		return (-1);
	/* The block's prefix, which no address past 32 bits matches. */
	if (pa->addr >> (32 - BUS_NET_BLOCK_BITS) !=
	    BUS_NET_BLOCK >> (32 - BUS_NET_BLOCK_BITS))
		return (-1);
	if ((pa->addr & 3) != 2)
		return (-1);
	if (pa->reach != BUS_NET_REACH_GUEST &&
	    pa->reach != BUS_NET_REACH_LAN && pa->reach != BUS_NET_REACH_FULL)
		return (-1);
	return (0);
}

int
bus_msg_validate_net_port_del(const struct bus_net_port_del *pd,
    uint64_t maxtag)
{
	if (pd == NULL || !net_tag(pd->tag, maxtag))
		return (-1);
	return (0);
}

int
bus_msg_validate_net_port_dropped(const struct bus_net_port_dropped *pd,
    uint64_t maxtag)
{
	if (pd == NULL || !net_tag(pd->tag, maxtag))
		return (-1);
	return (0);
}

int
bus_msg_validate_net_time(const struct bus_net_time *nt)
{
	if (nt == NULL || (nt->op != BUS_NET_TIME_OFFSET &&
	    nt->op != BUS_NET_TIME_STEP))
		return (-1);
	return (0);
}

/* Whether n is all zeros, or a network as a scan saw it. */
static int
wifi_net(const struct bus_wifi_net *n)
{
	static const struct bus_wifi_net	zero;
	size_t					i;

	if (memcmp(n, &zero, sizeof(zero)) == 0)
		return (1);
	if (n->ssid_len > BUS_WIFI_SSID_MAX || n->sec == 0 ||
	    (n->sec & ~BUS_WIFI_SEC_ALL) != 0 || n->signal > 0 ||
	    n->signal < -127)
		return (0);
	for (i = n->ssid_len; i < BUS_WIFI_SSID_MAX; i++)
		if (n->ssid[i] != 0)
			return (0);
	for (i = 0; i < sizeof(n->pad); i++)
		if (n->pad[i] != 0)
			return (0);
	return (1);
}

int
bus_msg_validate_net_wifi_scan(const struct bus_net_wifi_scan *ws)
{
	static const struct bus_wifi_net	zero;
	uint64_t				i;

	if (ws == NULL || ws->n > BUS_WIFI_SCAN_MAX)
		return (-1);
	for (i = 0; i < BUS_WIFI_SCAN_MAX; i++)
		if (i < ws->n ? memcmp(&ws->net[i], &zero, sizeof(zero)) ==
		    0 || !wifi_net(&ws->net[i]) : memcmp(&ws->net[i], &zero,
		    sizeof(zero)) != 0)
			return (-1);
	return (0);
}

int
bus_msg_validate_net_wifi_link(const struct bus_net_wifi_link *wl)
{
	static const struct bus_wifi_net	zero;

	if (wl == NULL || wl->state < BUS_WIFI_LINK_OFF ||
	    wl->state > BUS_WIFI_LINK_DOWN || !wifi_net(&wl->net) ||
	    (wl->state == BUS_WIFI_LINK_OFF ||
	    wl->state == BUS_WIFI_LINK_DOWN) !=
	    (memcmp(&wl->net, &zero, sizeof(zero)) == 0))
		return (-1);
	return (0);
}

int
bus_msg_validate_net_uplink(const struct bus_net_uplink *u)
{
	static const struct bus_net_uplink	none = {
		.state = BUS_NET_UPLINK_NONE };
	uint32_t				i;

	if (u == NULL)
		return (-1);
	if (u->state == BUS_NET_UPLINK_NONE)
		return (memcmp(u, &none, sizeof(none)) == 0 ? 0 : -1);
	if (u->state != BUS_NET_UPLINK_LEASE || u->addr == 0 ||
	    u->ndns > BUS_NET_UPLINK_DNS || u->pad != 0 ||
	    (u->kind != BUS_NET_UPLINK_WIRED && u->kind != BUS_NET_UPLINK_WIFI))
		return (-1);
	/*
	 * Multihome's standby: the other kind, an address, another NIC (or
	 * one not known); none, zeros.
	 */
	if (u->sb_kind == 0 ? u->sb_addr != 0 || u->sb_mask != 0 ||
	    u->sb_router != 0 || u->sb_at != 0 :
	    (u->sb_kind != BUS_NET_UPLINK_WIRED &&
	    u->sb_kind != BUS_NET_UPLINK_WIFI) || u->sb_kind == u->kind ||
	    u->sb_addr == 0 || (u->sb_at != 0 && u->sb_at == u->at))
		return (-1);
	for (i = u->ndns; i < BUS_NET_UPLINK_DNS; i++)
		if (u->dns[i] != 0)
			return (-1);
	return (0);
}

int
bus_msg_validate_net_uplink_mode(const struct bus_net_uplink_mode *m)
{
	return (m != NULL && m->mode <= BUS_NET_MODE_MAX && m->devvm <= 1 ? 0 :
	    -1);
}

/* A count held has its ifindex; one not held is zeros. */
static int
net_count_ok(const struct bus_net_count *c, int held)
{
	static const struct bus_net_count	zero;

	return (held ? c->ifindex != 0 :
	    memcmp(c, &zero, sizeof(zero)) == 0);
}

int
bus_msg_validate_net_stats(const struct bus_net_stats *s)
{
	int	i, j;

	if (s == NULL || s->uplink > 1 ||
	    !net_count_ok(&s->up, s->uplink == 1))
		return (-1);
	for (i = BUS_NET_STATS_PORTS; i < BUS_NET_STATS_HELD * NBBY; i++)
		if (isset(s->held, i))
			return (-1);
	for (i = 0; i < BUS_NET_STATS_PORTS; i++)
		if (!net_count_ok(&s->port[i], isset(s->held, i)))
			return (-1);
	if (s->nnic > BUS_NET_STATS_NICS)
		return (-1);
	for (i = 0; i < BUS_NET_STATS_NICS; i++) {
		if ((uint64_t)i >= s->nnic) {
			if (s->nic[i].at != 0 || !net_count_ok(&s->nic[i].c, 0))
				return (-1);
			continue;
		}
		if (s->nic[i].at == 0 || s->nic[i].at > 0xff ||
		    !net_count_ok(&s->nic[i].c, s->nic[i].c.ifindex != 0))
			return (-1);
		for (j = 0; j < i; j++)
			if (s->nic[j].at == s->nic[i].at)
				return (-1);
	}
	return (0);
}

const char *
bus_net_mode_name(uint64_t mode)
{
	static const char *const	name[] = { "wired first", "Wi-Fi first",
					    "wired only", "Wi-Fi only",
					    "both" };

	return (mode <= BUS_NET_MODE_MAX ? name[mode] : "?");
}

int
bus_wifi_ssid_cmp(const uint8_t *a, size_t alen, const uint8_t *b,
    size_t blen)
{
	int	c;

	if ((c = memcmp(a, b, alen < blen ? alen : blen)) != 0)
		return (c);
	return (alen < blen ? -1 : alen > blen);
}

int
bus_msg_validate_net_wifi_join(const struct bus_net_wifi_join *wj)
{
	static const struct bus_net_wifi_join	zero;
	uint64_t				i;

	if (wj == NULL)
		return (-1);
	if (wj->kind == BUS_WIFI_JOIN_NONE)
		return ((wj->flags & ~BUS_WIFI_RADIO_OFF) == 0 &&
		    memcmp(&wj->ssid_len, &zero.ssid_len, sizeof(zero) -
		    offsetof(struct bus_net_wifi_join, ssid_len)) == 0 ? 0 : -1);
	if (wj->kind > BUS_WIFI_JOIN_SAE || (wj->flags & ~BUS_WIFI_HIDDEN) ||
	    wj->ssid_len < 1 || wj->ssid_len > BUS_WIFI_SSID_MAX ||
	    (wj->kind == BUS_WIFI_JOIN_PSK ? wj->key_len != BUS_WIFI_PMK_LEN :
	    wj->key_len < BUS_WIFI_KEY_MIN || wj->key_len > BUS_WIFI_KEY_MAX))
		return (-1);
	for (i = wj->ssid_len; i < BUS_WIFI_SSID_MAX; i++)
		if (wj->ssid[i] != 0)
			return (-1);
	for (i = 0; i < BUS_WIFI_KEY_MAX; i++)
		if (i >= wj->key_len ? wj->key[i] != 0 :
		    wj->kind == BUS_WIFI_JOIN_SAE &&
		    (wj->key[i] < 0x20 || wj->key[i] > 0x7e))
			return (-1);
	return (0);
}

int
bus_msg_vm_only(uint64_t type)
{
	if (type == BUS_MSG_NET_PORT_DROPPED || type == BUS_MSG_NET_TIME ||
	    type == BUS_MSG_NET_WIFI_SCAN || type == BUS_MSG_NET_WIFI_LINK ||
	    type == BUS_MSG_NET_UPLINK || type == BUS_MSG_NET_STATS)
		return (BUS_VM_NET);
	return (type == BUS_MSG_DEV_USB || type == BUS_MSG_DEV_GONE ||
	    type == BUS_MSG_DEV_INPUT || type == BUS_MSG_DEV_LINK ?
	    BUS_VM_DEV : 0);
}

/* A string of a device message: NUL-terminated in len, 0 after it. */
static int
dev_str_ok(const char *s, size_t len)
{
	size_t	n, i;

	if ((n = strnlen(s, len)) == len)
		return (0);
	for (i = n; i < len; i++)
		if (s[i] != '\0')
			return (0);
	return (1);
}

int
bus_msg_validate_dev_usb(const struct bus_dev_usb *u)
{
	size_t	i, n;

	if (u == NULL || u->authorized > 1 ||
	    !dev_str_ok(u->port, sizeof(u->port)))
		return (-1);
	for (i = 0; i < BUS_DEV_ATTRS; i++) {
		n = strspn(u->attr[i], "0123456789abcdef");
		if (!dev_str_ok(u->attr[i], sizeof(u->attr[i])) || n < 1 ||
		    n > 4 || u->attr[i][n] != '\0')
			return (-1);
	}
	/* No id, which no AUTH names. */
	if (strspn(u->attr[BUS_DEV_VENDOR], "0") ==
	    strlen(u->attr[BUS_DEV_VENDOR]) &&
	    strspn(u->attr[BUS_DEV_PRODUCT], "0") ==
	    strlen(u->attr[BUS_DEV_PRODUCT]))
		return (-1);
	for (i = 0; i < BUS_DEV_STRS; i++)
		if (!dev_str_ok(u->str[i], sizeof(u->str[i])))
			return (-1);
	return (0);
}

int
bus_msg_validate_dev_gone(const struct bus_dev_gone *g)
{
	return (g != NULL && dev_str_ok(g->port, sizeof(g->port)) ? 0 : -1);
}

int
bus_msg_validate_dev_auth(const struct bus_dev_auth *a)
{
	return (a != NULL && dev_str_ok(a->port, sizeof(a->port)) &&
	    a->id != 0 && a->id <= UINT32_MAX && a->on <= 1 ? 0 : -1);
}

int
bus_msg_validate_buf_range(uint64_t buf_offset, uint64_t buf_len,
    uint64_t region_size)
{
	if (buf_len == 0)
		return (-1);
	/* Overflow check. */
	if (buf_offset > UINT64_MAX - buf_len)
		return (-1);
	if (buf_offset + buf_len > region_size)
		return (-1);
	return (0);
}

/* A size of a frame: 1..BUS_SURFACE_MAX_DIM each way. */
static int
buf_size_ok(uint64_t w, uint64_t h)
{
	return (w >= 1 && w <= BUS_SURFACE_MAX_DIM && h >= 1 &&
	    h <= BUS_SURFACE_MAX_DIM);
}

int
bus_msg_validate_frame_damage(const struct bus_frame_damage *fd,
    uint64_t region_size)
{
	if (fd == NULL || !buf_size_ok(fd->width, fd->height) ||
	    fd->stride < fd->width * 4 ||
	    fd->stride > (uint64_t)BUS_SURFACE_MAX_DIM * 4 ||
	    fd->buf_offset % 4 != 0)
		return (-1);
	/* The stride's bound keeps stride * height from overflowing. */
	return (bus_msg_validate_buf_range(fd->buf_offset,
	    fd->stride * fd->height, region_size));
}

int
bus_msg_validate_buf_formats(const struct bus_buf_formats *bf)
{
	uint64_t	i;

	if (bf == NULL || bf->epoch == 0 || !buf_size_ok(bf->width,
	    bf->height) || bf->format != BUS_BUF_XRGB8888 ||
	    bf->n > BUS_BUF_MODIFIERS)
		return (-1);
	for (i = bf->n; i < BUS_BUF_MODIFIERS; i++)
		if (bf->modifier[i] != 0)
			return (-1);
	return (0);
}

int
bus_msg_validate_buf_add(const struct bus_buf_add *ba)
{
	uint64_t	i;

	if (ba == NULL || ba->epoch == 0 || ba->serial == 0 ||
	    !buf_size_ok(ba->width, ba->height) ||
	    ba->format != BUS_BUF_XRGB8888 || ba->planes < 1 ||
	    ba->planes > BUS_BUF_PLANES || ba->res > UINT32_MAX)
		return (-1);
	for (i = 0; i < ba->planes; i++)
		if (ba->stride[i] == 0)
			return (-1);
	for (; i < BUS_BUF_PLANES; i++)
		if (ba->offset[i] != 0 || ba->stride[i] != 0)
			return (-1);
	return (0);
}

/* A box w by h at x, y: not empty, and inside a frame fw by fh. */
static int
box_in(uint64_t x, uint64_t y, uint64_t w, uint64_t h, uint64_t fw,
    uint64_t fh)
{
	return (w != 0 && h != 0 && x < fw && y < fh && w <= fw - x &&
	    h <= fh - y);
}

/* max rects: the first n boxes inside a frame w by h, the rest 0. */
static int
damage_ok(const struct bus_buf_rect *d, uint64_t max, uint64_t n, uint64_t w,
    uint64_t h)
{
	uint64_t	i;

	for (i = 0; i < max; i++)
		if (i < n ? !box_in(d[i].x, d[i].y, d[i].w, d[i].h, w, h) :
		    (d[i].x | d[i].y | d[i].w | d[i].h) != 0)
			return (0);
	return (1);
}

int
bus_msg_validate_buf_frame(const struct bus_buf_frame *fr, uint64_t width,
    uint64_t height)
{
	if (fr == NULL || fr->serial == 0 || fr->n > BUS_BUF_DAMAGE ||
	    !buf_size_ok(width, height) ||
	    !damage_ok(fr->damage, BUS_BUF_DAMAGE, fr->n, width, height))
		return (-1);
	return (0);
}

int
bus_msg_validate_buf_remove(const struct bus_buf_remove *br)
{
	if (br == NULL || br->serial == 0)
		return (-1);
	return (0);
}

int
bus_msg_validate_buf_release(const struct bus_buf_release *rl)
{
	uint64_t	i;

	if (rl == NULL || rl->n < 1 || rl->n > BUS_BUF_LIVE)
		return (-1);
	for (i = 0; i < BUS_BUF_LIVE; i++)
		if ((i < rl->n) != (rl->serial[i] != 0))
			return (-1);
	return (0);
}

int
bus_msg_validate_buf_pick(const struct bus_buf_pick *bp)
{
	if (bp == NULL || bp->epoch == 0 || bp->n > 1 ||
	    (bp->n == 0 && bp->modifier != 0))
		return (-1);
	return (0);
}

/* An id of the screen's sources: 1 to 2^32 - 1. */
static int
src_id(uint64_t id)
{
	return (id != 0 && id < BUS_SCENE_SRC_MAX);
}

int
bus_msg_validate_screen_output(const struct bus_screen_output *so)
{
	uint64_t	i;

	if (so == NULL || so->output < 1 || so->output > BUS_SCENE_OUTPUTS ||
	    so->epoch == 0 || !buf_size_ok(so->width, so->height) ||
	    so->transform > 7 || so->scale < 1 ||
	    so->scale > BUS_SCENE_SCALE_MAX ||
	    so->format != BUS_BUF_XRGB8888 || so->n > BUS_BUF_MODIFIERS)
		return (-1);
	for (i = so->n; i < BUS_BUF_MODIFIERS; i++)
		if (so->modifier[i] != 0)
			return (-1);
	return (0);
}

int
bus_msg_validate_src_add(const struct bus_src_add *sa)
{
	uint64_t	i;

	if (sa == NULL || !src_id(sa->id) || (sa->kind != BUS_SRC_DMABUF &&
	    sa->kind != BUS_SRC_SHM && sa->kind != BUS_SRC_IMPORT) ||
	    !buf_size_ok(sa->width, sa->height) ||
	    (sa->format != BUS_BUF_XRGB8888 &&
	    sa->format != BUS_BUF_ARGB8888) || sa->planes < 1 ||
	    sa->planes > BUS_BUF_PLANES)
		return (-1);
	if (sa->kind == BUS_SRC_SHM && (sa->planes != 1 ||
	    sa->modifier != 0 || sa->stride[0] < sa->width * 4))
		return (-1);
	for (i = 0; i < sa->planes; i++)
		if (sa->stride[i] == 0)
			return (-1);
	for (; i < BUS_BUF_PLANES; i++)
		if (sa->offset[i] != 0 || sa->stride[i] != 0)
			return (-1);
	/*
	 * An import's size holds its first plane's rows, a page multiple;
	 * the host holds it to the dma-buf's own (lseek).
	 */
	if (sa->kind != BUS_SRC_IMPORT)
		return (sa->size == 0 ? 0 : -1);
	if (sa->id >= BUS_SRC_IMPORT_MAX || sa->size == 0 ||
	    sa->size % BUS_SRC_PAGE != 0 ||
	    sa->stride[0] > (UINT64_MAX - sa->offset[0]) / sa->height ||
	    sa->offset[0] + sa->stride[0] * sa->height > sa->size)
		return (-1);
	return (0);
}

int
bus_msg_validate_src_drop(const struct bus_src_drop *sd)
{
	if (sd == NULL || !src_id(sd->id))
		return (-1);
	return (0);
}

/* One item, against a frame of fw by fh. */
static int
scene_item_ok(const struct bus_scene_item *it, uint64_t fw, uint64_t fh)
{
	if (!box_in(it->x, it->y, it->w, it->h, fw, fh) ||
	    it->alpha > 0xffff || it->filter > 1 || it->opaque > 1)
		return (0);
	if (it->kind == BUS_ITEM_SRC)
		return (src_id(it->id) && it->sw != 0 && it->sh != 0 &&
		    it->sx <= UINT32_MAX && it->sy <= UINT32_MAX &&
		    it->sw <= UINT32_MAX - it->sx &&
		    it->sh <= UINT32_MAX - it->sy && it->transform <= 7 &&
		    it->color == 0);
	return (it->kind == BUS_ITEM_RECT && it->id == 0 && (it->sx |
	    it->sy | it->sw | it->sh | it->transform | it->filter) == 0);
}

int
bus_msg_validate_scene_items(const struct bus_scene_items *si,
    uint64_t width, uint64_t height)
{
	static const struct bus_scene_item	zero;
	uint64_t				i;

	if (si == NULL || si->output < 1 || si->output > BUS_SCENE_OUTPUTS ||
	    si->seq == 0 || si->n < 1 || si->n > BUS_SCENE_CHUNK ||
	    si->first > BUS_SCENE_ITEMS_MAX - si->n ||
	    !buf_size_ok(width, height))
		return (-1);
	for (i = 0; i < BUS_SCENE_CHUNK; i++)
		if (i < si->n ? !scene_item_ok(&si->item[i], width, height) :
		    memcmp(&si->item[i], &zero, sizeof(zero)) != 0)
			return (-1);
	return (0);
}

int
bus_msg_validate_scene(const struct bus_scene *sc, uint64_t width,
    uint64_t height)
{
	if (sc == NULL || sc->output < 1 || sc->output > BUS_SCENE_OUTPUTS ||
	    sc->seq == 0 || sc->items > BUS_SCENE_ITEMS_MAX ||
	    sc->n > BUS_SCENE_DAMAGE || !buf_size_ok(width, height) ||
	    !damage_ok(sc->damage, BUS_SCENE_DAMAGE, sc->n, width, height))
		return (-1);
	return (0);
}

int
bus_msg_carries_fd(uint64_t type)
{
	return (type == BUS_MSG_SHM_CREATE || type == BUS_MSG_BUF_ADD ||
	    type == BUS_MSG_BUF_GIVE ||
	    type == BUS_MSG_SRC_ADD);
}

int
bus_msg_validate_dev_input(const struct bus_dev_input *in)
{
	const struct bus_dev_event	*e;
	uint64_t			 i;

	if (in == NULL || in->n < 1 || in->n > BUS_DEV_EVENTS)
		return (-1);
	for (i = 0; i < BUS_DEV_EVENTS; i++) {
		e = &in->ev[i];
		if (i >= in->n) {
			if (e->type != 0 || e->code != 0 || e->value != 0)
				return (-1);
			continue;
		}
		if (!bus_msg_dev_event_ok(e->type, e->code, e->value))
			return (-1);
	}
	return (0);
}

int
bus_msg_validate_dev_link(const struct bus_dev_link *l)
{
	static const uint8_t	none[BUS_DEV_LINK_MAC];

	if (l == NULL || l->pad[0] != 0 || l->pad[1] != 0 || l->carrier > 1 ||
	    l->mbps > BUS_DEV_LINK_MBPS)
		return (-1);
	if (memcmp(l->mac, none, sizeof(none)) == 0 &&
	    (l->carrier != 0 || l->mbps != 0))
		return (-1);
	return (0);
}

int
bus_msg_dev_event_ok(uint16_t type, uint16_t code, int32_t value)
{
	switch (type) {
	case BUS_EV_SYN:
		return (code == 0 && value == 0);
	case BUS_EV_KEY:
		return (code <= BUS_DEV_KEY_MAX && (value == 0 || value == 1));
	case BUS_EV_REL:
		return ((code == BUS_REL_X || code == BUS_REL_Y ||
		    code == BUS_REL_WHEEL || code == BUS_REL_HWHEEL) &&
		    value >= -BUS_DEV_REL_MAX && value <= BUS_DEV_REL_MAX);
	default:
		return (0);
	}
}
