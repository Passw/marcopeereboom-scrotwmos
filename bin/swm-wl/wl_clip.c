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

/* A seat's clipboard: see wl_clip.h. */

#include "wl_clip.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <wayland-server-core.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_seat.h>

static struct wl_display	*clip_dpy;
static struct wlr_seat		*clip_seat;
static bool			(*clip_refuse)(void);
static const int		*clip_sync;
static bool			 syncing_selection;

static struct wl_listener	request_set_selection_listener;
static struct wl_listener	request_set_primary_selection_listener;
static struct wl_listener	set_selection_listener;
static struct wl_listener	set_primary_selection_listener;

/*
 * Selection requests.  wlroots requires the compositor to approve
 * selection changes by calling the corresponding set function.
 * Without these, clipboard and primary selection are never stored on
 * the seat, and paste (Ctrl+V, middle-click, Mod-V) silently does
 * nothing.
 *
 * refuse() is swm-wl's lock: a pre-lock client could overwrite the
 * selection with attacker-controlled content that the user pastes
 * after unlocking.  The data-control protocol bypasses serial
 * validation, so the guard is required.
 */
enum clip_which { CLIP_NONE, CLIP_PRIMARY, CLIP_CLIPBOARD };

/*
 * The client whose request set each selection, for the sync below: the
 * one the request's serial was sent to; NULL when none was (the xwm's
 * own sets, the sync's copies, a data-control client's).  pending is
 * the request's, taken by the set that follows it.
 */
static struct wl_client	*clip_owner[3], *clip_pending[3];

static struct wl_client *
requester(uint32_t serial)
{
	struct wlr_seat_client	*sc;

	wl_list_for_each(sc, &clip_seat->clients, link)
		if (wlr_seat_client_validate_event_serial(sc, serial))
			return (sc->client);
	return (NULL);
}

static void
request_set_selection(struct wl_listener *listener, void *data)
{
	struct wlr_seat_request_set_selection_event *event = data;

	(void)listener;
	if (clip_refuse != NULL && clip_refuse())
		return;
	clip_pending[CLIP_CLIPBOARD] = requester(event->serial);
	wlr_seat_set_selection(clip_seat, event->source, event->serial);
}

static void
request_set_primary_selection(struct wl_listener *listener, void *data)
{
	struct wlr_seat_request_set_primary_selection_event *event = data;

	(void)listener;
	if (clip_refuse != NULL && clip_refuse())
		return;
	clip_pending[CLIP_PRIMARY] = requester(event->serial);
	wlr_seat_set_primary_selection(clip_seat, event->source,
	    event->serial);
}

/*
 * The sync (*clip_sync nonzero): PRIMARY (select, middle click) and
 * CLIPBOARD (Ctrl-C, Ctrl-V) are one.
 *
 * Once the two have settled (CLIP_SETTLE_MS after the last change),
 * the text of the one that changed last is read into the compositor and
 * set as the other, served from that copy.  Never a proxy that reads
 * the other source at paste time: an X11 bridge (wlroots' xwm,
 * xwayland-satellite) relays both X11 selections, and a proxy between
 * them makes it serve one X11 selection by reading the other through
 * itself -- a paste that hangs, or pipes until none are left.  And not
 * at once: an X11 client sets CLIPBOARD and PRIMARY back to back, and
 * the X11 bridge, told the other changed, would claim it at CurrentTime
 * just after the client did.  Text alone is carried, at most
 * CLIP_COPY_MAX bytes, in the first text type the source offers; a
 * selection that offers none, or more, leaves the other as it was.
 */
/*
 * The settle is short: a paste follows a copy within it, in a test and
 * at a desk.  An X11 bridge sets its client's second selection some
 * hundred milliseconds after the first, at times past the settle; then
 * the first's copy has taken the second's place before it lands, and
 * the client's own second is lost, not the clipboard.
 */
#define CLIP_SETTLE_MS	100
#define CLIP_HOLD_MS	1000	/* the other set within this by the same client */
#define CLIP_READ_MS	2000
#define CLIP_COPY_MAX	(1024 * 1024)

static const char *const clip_mimes[] = { "text/plain;charset=utf-8",
    "UTF8_STRING", "text/plain", "STRING", "TEXT" };
#define N_CLIP_MIMES	(sizeof(clip_mimes) / sizeof(clip_mimes[0]))

/* The first text type in a source's list, or NULL. */
static const char *
clip_text_mime(struct wl_array *types)
{
	char	**t;
	size_t	  i;

	for (i = 0; i < N_CLIP_MIMES; i++)
		wl_array_for_each(t, types)
			if (strcmp(*t, clip_mimes[i]) == 0)
				return (clip_mimes[i]);
	return (NULL);
}

/*
 * A selection's text may be a password: every copy is wiped before it
 * is freed.
 */
void
wl_clip_wipe(void *p, size_t len)
{
	if (p == NULL)
		return;
	explicit_bzero(p, len);
	free(p);
}

/*
 * --- Serving a copy: written as the reader takes it, never blocking. ----
 *
 * A reader that asks and never reads holds a writer: each ends after
 * CLIP_WRITE_MS, and no more than CLIP_WRITERS_MAX are open; past that
 * an ask is closed unanswered.
 */
#define CLIP_WRITE_MS		2000
#define CLIP_WRITERS_MAX	8

struct clip_writer {
	int			 fd;
	char			*buf;
	size_t			 len, off;
	struct wl_event_source	*src, *timer;
};
static int	clip_writers;

static void
writer_end(struct clip_writer *w)
{
	if (w->src != NULL)
		wl_event_source_remove(w->src);
	if (w->timer != NULL)
		wl_event_source_remove(w->timer);
	close(w->fd);
	wl_clip_wipe(w->buf, w->len);
	free(w);
	clip_writers--;
}

static int
writer_late(void *data)
{
	writer_end(data);
	return (0);
}

static int
writer_ready(int fd, uint32_t mask, void *data)
{
	struct clip_writer	*w = data;
	ssize_t			 n;

	(void)fd;
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		writer_end(w);
		return (0);
	}
	n = write(w->fd, w->buf + w->off, w->len - w->off);
	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return (0);
	if (n <= 0 || (w->off += (size_t)n) == w->len)
		writer_end(w);
	return (0);
}

/* Write buf (len) to fd, which is the writer's from here on. */
static void
clip_serve(const char *buf, size_t len, int fd)
{
	struct clip_writer	*w;
	struct wl_event_loop	*loop;

	if (len == 0 || clip_writers >= CLIP_WRITERS_MAX ||
	    (w = calloc(1, sizeof(*w))) == NULL) {
		close(fd);
		return;
	}
	clip_writers++;
	w->fd = fd;
	w->len = len;
	loop = wl_display_get_event_loop(clip_dpy);
	if ((w->buf = malloc(len)) == NULL ||
	    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) == -1 ||
	    (w->src = wl_event_loop_add_fd(loop, fd, WL_EVENT_WRITABLE,
	    writer_ready, w)) == NULL ||
	    (w->timer = wl_event_loop_add_timer(loop, writer_late,
	    w)) == NULL) {
		writer_end(w);
		return;
	}
	memcpy(w->buf, buf, len);
	wl_event_source_timer_update(w->timer, CLIP_WRITE_MS);
}

/* The copies set as a selection: what they hold, offered as text. */
struct clip_copy {
	char	*buf;
	size_t	 len;
};

static int
copy_offer(struct wl_array *types)
{
	char	**t;
	size_t	  i;

	for (i = 0; i < N_CLIP_MIMES; i++) {
		if ((t = wl_array_add(types, sizeof(*t))) == NULL ||
		    (*t = strdup(clip_mimes[i])) == NULL)
			return (-1);
	}
	return (0);
}

struct clip_data_copy {
	struct wlr_data_source	base;
	struct clip_copy	copy;
};

static void
data_copy_send(struct wlr_data_source *source, const char *mime,
    int32_t fd)
{
	struct clip_data_copy	*c = wl_container_of(source, c, base);

	(void)mime;
	clip_serve(c->copy.buf, c->copy.len, fd);
}

static void
data_copy_destroy(struct wlr_data_source *source)
{
	struct clip_data_copy	*c = wl_container_of(source, c, base);

	wl_clip_wipe(c->copy.buf, c->copy.len);
	free(c);
}

static const struct wlr_data_source_impl data_copy_impl = {
	.send = data_copy_send,
	.destroy = data_copy_destroy,
};

struct clip_prim_copy {
	struct wlr_primary_selection_source	base;
	struct clip_copy			copy;
};

static void
prim_copy_send(struct wlr_primary_selection_source *source,
    const char *mime, int fd)
{
	struct clip_prim_copy	*c = wl_container_of(source, c, base);

	(void)mime;
	clip_serve(c->copy.buf, c->copy.len, fd);
}

static void
prim_copy_destroy(struct wlr_primary_selection_source *source)
{
	struct clip_prim_copy	*c = wl_container_of(source, c, base);

	wl_clip_wipe(c->copy.buf, c->copy.len);
	free(c);
}

static const struct wlr_primary_selection_source_impl prim_copy_impl = {
	.send = prim_copy_send,
	.destroy = prim_copy_destroy,
};

/* Set buf (len, the caller's no more) as the selection to. */
static void
clip_publish(enum clip_which to, char *buf, size_t len)
{
	struct clip_data_copy	*d;
	struct clip_prim_copy	*p;

	syncing_selection = true;
	if (to == CLIP_CLIPBOARD) {
		if ((d = calloc(1, sizeof(*d))) == NULL) {
			wl_clip_wipe(buf, len);
			goto out;
		}
		wlr_data_source_init(&d->base, &data_copy_impl);
		d->copy.buf = buf;
		d->copy.len = len;
		if (copy_offer(&d->base.mime_types) == -1) {
			wlr_data_source_destroy(&d->base);
			goto out;
		}
		wlr_seat_set_selection(clip_seat, &d->base,
		    wl_display_next_serial(clip_dpy));
	} else {
		if ((p = calloc(1, sizeof(*p))) == NULL) {
			wl_clip_wipe(buf, len);
			goto out;
		}
		wlr_primary_selection_source_init(&p->base, &prim_copy_impl);
		p->copy.buf = buf;
		p->copy.len = len;
		if (copy_offer(&p->base.mime_types) == -1) {
			wlr_primary_selection_source_destroy(&p->base);
			goto out;
		}
		wlr_seat_set_primary_selection(clip_seat, &p->base,
		    wl_display_next_serial(clip_dpy));
	}
out:
	syncing_selection = false;
}

int
wl_clip_text_out(int fd)
{
	struct wlr_data_source	*ds = clip_seat->selection_source;
	const char		*mime;

	if (ds == NULL || (mime = clip_text_mime(&ds->mime_types)) == NULL) {
		close(fd);
		return (-1);
	}
	wlr_data_source_send(ds, mime, fd);
	return (0);
}

void
wl_clip_text_in(char *buf, size_t len)
{
	clip_publish(CLIP_CLIPBOARD, buf, len);
}

/* --- Reading the one that changed: one read at a time. ----------------- */

static struct {
	enum clip_which		 to;	/* CLIP_NONE: no read */
	int			 fd;
	char			*buf;
	size_t			 len, cap;
	struct wl_event_source	*src, *timer;
} rd = { CLIP_NONE, -1, NULL, 0, 0, NULL, NULL };

static void
read_end(void)
{
	if (rd.src != NULL)
		wl_event_source_remove(rd.src);
	if (rd.timer != NULL)
		wl_event_source_remove(rd.timer);
	if (rd.fd >= 0)
		close(rd.fd);
	wl_clip_wipe(rd.buf, rd.cap);
	rd.to = CLIP_NONE;
	rd.fd = -1;
	rd.buf = NULL;
	rd.len = rd.cap = 0;
	rd.src = rd.timer = NULL;
}

static int
read_ready(int fd, uint32_t mask, void *data)
{
	char	*nb;
	ssize_t	 n;

	(void)fd;
	(void)mask;
	(void)data;
	/* Grown by a copy, the old wiped: realloc would free it as it is. */
	if (rd.cap - rd.len < 65536) {
		if ((nb = malloc(rd.cap + 65536)) == NULL) {
			read_end();
			return (0);
		}
		if (rd.buf != NULL)
			memcpy(nb, rd.buf, rd.len);
		wl_clip_wipe(rd.buf, rd.cap);
		rd.buf = nb;
		rd.cap += 65536;
	}
	n = read(rd.fd, rd.buf + rd.len, 65536);
	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return (0);
	if (n > 0) {
		if ((rd.len += (size_t)n) > CLIP_COPY_MAX)
			read_end();	/* too much: the other stays */
		return (0);
	}
	/* The end: what came is the other's, if anything came. */
	if (n == 0 && rd.len > 0) {
		enum clip_which	 to = rd.to;
		char		*buf = rd.buf;
		size_t		 len = rd.len;

		rd.buf = NULL;
		read_end();
		clip_publish(to, buf, len);
	} else
		read_end();
	return (0);
}

static int
read_late(void *data)
{
	(void)data;
	read_end();
	return (0);
}

/* The selection from has settled: read its text for the other. */
static void
clip_follow(enum clip_which from)
{
	struct wlr_data_source			*ds = NULL;
	struct wlr_primary_selection_source	*ps = NULL;
	struct wl_event_loop			*loop;
	const char				*mime;
	int					 p[2];

	read_end();
	if (from == CLIP_PRIMARY) {
		ps = clip_seat->primary_selection_source;
		mime = ps != NULL ? clip_text_mime(&ps->mime_types) : NULL;
	} else {
		ds = clip_seat->selection_source;
		mime = ds != NULL ? clip_text_mime(&ds->mime_types) : NULL;
	}
	if (ps == NULL && ds == NULL) {
		/* Cleared: clear the other too. */
		syncing_selection = true;
		if (from == CLIP_PRIMARY)
			wlr_seat_set_selection(clip_seat, NULL,
			    wl_display_next_serial(clip_dpy));
		else
			wlr_seat_set_primary_selection(clip_seat, NULL,
			    wl_display_next_serial(clip_dpy));
		syncing_selection = false;
		return;
	}
	if (mime == NULL || pipe(p) != 0)
		return;
	(void)fcntl(p[0], F_SETFD, FD_CLOEXEC);
	(void)fcntl(p[1], F_SETFD, FD_CLOEXEC);
	(void)fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) | O_NONBLOCK);
	loop = wl_display_get_event_loop(clip_dpy);
	rd.to = from == CLIP_PRIMARY ? CLIP_CLIPBOARD : CLIP_PRIMARY;
	rd.fd = p[0];
	if ((rd.src = wl_event_loop_add_fd(loop, p[0], WL_EVENT_READABLE,
	    read_ready, NULL)) == NULL ||
	    (rd.timer = wl_event_loop_add_timer(loop, read_late,
	    NULL)) == NULL) {
		close(p[1]);
		read_end();
		return;
	}
	wl_event_source_timer_update(rd.timer, CLIP_READ_MS);
	/* The source owns p[1] from here. */
	if (ps != NULL)
		wlr_primary_selection_source_send(ps, mime, p[1]);
	else
		wlr_data_source_send(ds, mime, p[1]);
}

/* --- Settling: the last change, CLIP_SETTLE_MS on. ---------------------- */

static struct wl_event_source	*settle_timer;
static enum clip_which		 settle;
/* When each last changed, not by the sync; 0 never. */
static int64_t			 changed_at[3];

static int64_t
now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/*
 * The last change settled: followed into the other, unless the same
 * client set the other within CLIP_HOLD_MS.  Then it set both -- an
 * X11 client at a copy with a selection, through a bridge that carries
 * the two some hundred milliseconds apart as one wayland client -- and
 * they are one already, or apart as it chose.  Followed, the copy
 * would replace the one the bridge had just set from its client; the
 * bridge, told it lost it, takes the X11 selection back from that
 * client to serve the copy, and xwayland-satellite (0.8.3), two of
 * those back to back, then served neither: the client lost both and
 * every paste got nothing.  Two clients within the window are two
 * users' acts, followed as ever; so is the xwm's own set, which has
 * no client.
 */
static int
settled(void *data)
{
	enum clip_which	from = settle, to;

	(void)data;
	settle = CLIP_NONE;
	if (clip_seat == NULL || clip_sync == NULL || *clip_sync == 0 ||
	    from == CLIP_NONE)
		return (0);
	to = from == CLIP_PRIMARY ? CLIP_CLIPBOARD : CLIP_PRIMARY;
	if (clip_owner[from] != NULL && clip_owner[from] == clip_owner[to] &&
	    changed_at[to] != 0 && now_ms() - changed_at[to] < CLIP_HOLD_MS)
		return (0);
	clip_follow(from);
	return (0);
}

/* A selection changed, not by the sync: follow it once settled. */
static void
changed(enum clip_which which)
{
	if (clip_sync == NULL || *clip_sync == 0 || syncing_selection) {
		/* Ours, or no sync: no client's. */
		clip_owner[which] = NULL;
		clip_pending[which] = NULL;
		return;
	}
	changed_at[which] = now_ms();
	clip_owner[which] = clip_pending[which];
	clip_pending[which] = NULL;
	read_end();		/* a read of the older change is stale */
	if (settle_timer == NULL) {
		settle_timer = wl_event_loop_add_timer(
		    wl_display_get_event_loop(clip_dpy), settled, NULL);
		if (settle_timer == NULL)
			return;
	}
	settle = which;
	wl_event_source_timer_update(settle_timer, CLIP_SETTLE_MS);
}

static void
primary_changed(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;
	changed(CLIP_PRIMARY);
}

static void
selection_changed(struct wl_listener *listener, void *data)
{
	(void)listener;
	(void)data;
	changed(CLIP_CLIPBOARD);
}

void
wl_clip_init(struct wl_display *dpy, struct wlr_seat *seat,
    bool (*refuse)(void), const int *sync)
{
	clip_dpy = dpy;
	clip_seat = seat;
	clip_refuse = refuse;
	clip_sync = sync;

	request_set_selection_listener.notify = request_set_selection;
	wl_signal_add(&seat->events.request_set_selection,
	    &request_set_selection_listener);
	request_set_primary_selection_listener.notify =
	    request_set_primary_selection;
	wl_signal_add(&seat->events.request_set_primary_selection,
	    &request_set_primary_selection_listener);

	/* The sync. */
	set_selection_listener.notify = selection_changed;
	wl_signal_add(&seat->events.set_selection, &set_selection_listener);
	set_primary_selection_listener.notify = primary_changed;
	wl_signal_add(&seat->events.set_primary_selection,
	    &set_primary_selection_listener);
}

void
wl_clip_fini(void)
{
	if (clip_seat == NULL)
		return;
	wl_list_remove(&request_set_selection_listener.link);
	wl_list_remove(&request_set_primary_selection_listener.link);
	wl_list_remove(&set_selection_listener.link);
	wl_list_remove(&set_primary_selection_listener.link);
	read_end();
	if (settle_timer != NULL) {
		wl_event_source_remove(settle_timer);
		settle_timer = NULL;
	}
	settle = CLIP_NONE;
	clip_seat = NULL;
}
