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
 * wl_guru.c -- the dom0's alerts, drawn (doc/open-questions.html
 * the band).  They wait in the guru's set (guru_set.h),
 * raised by the monitor's two channels' readers and by the compositor
 * itself, never by a client.  The first is drawn as the Amiga's band
 * across the top of every output, over black: amber for recoverable,
 * red for a dead end.  The black covers the output, so the band is
 * dom0's frame there and no pixel of the desktop is beside it
 * at all; a click anywhere on the
 * output is the band's.  Either takes the keyboard until it is
 * continued: a real keyboard's Esc, a dead end's Enter too, or a click
 * on the band.  The band's border blinks between its color and black; its lines are rendered once per draw, never per blink, and a
 * burst of alerts draws once (guru_refresh).  Under the lock the band is
 * hidden and the alerts wait; the dom0 lock shows how many.
 */

#include "wl.h"
#include "bin/swm-wl/guru_set.h"
#include "lib/libsession/alert.h"
#include "lib/libswm/safe_text.h"

#include <linux/input-event-codes.h>	/* BTN_LEFT */

#include <err.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

extern bool	guru_grab;	/* lib/libswm/swm.c: the band grabs the seat */

#define GURU_BLINK_MS	500
#define GURU_BORDER	6
#define GURU_LINES	5
#define GURU_LINE_H	16	/* a line's height when no font is up */
#define GURU_EAT_MAX	8	/* buttons held down on the band at once */
#define GURU_DONE_MAX	8	/* continued alerts F4 remembers */
#define GURU_EAT_VIRTUAL 0x80000000U	/* a client's press (BTN_* < 0x300) */
#define GURU_RAW	256	/* a line's words */
/* safe_text makes a byte at most \xNN, four; "+@stp;" goes before. */
#define GURU_ESC	(4 * GURU_RAW)
#define GURU_TEXT	(sizeof("+@stp;") - 1 + GURU_ESC)

#define GURU_AMBER	0xffffb000U
#define GURU_RED	0xffff3326U
#define GURU_BLACK	0xff000000U

struct guru_output {
	struct wl_list			 link;
	struct wlr_output		*output;
	struct wlr_scene_tree		*tree;
	struct wlr_scene_rect		*cover;	/* the output, black */
	struct wlr_scene_rect		*frame;	/* the color, blinking */
	struct wlr_scene_rect		*inner;	/* black, inside the border */
	struct wlr_scene_buffer		*line[GURU_LINES];
	bool				 drawn;	/* this refresh */
	struct wl_listener		 destroy;
};

static struct wlr_scene_tree	*guru_tree;
static struct guru_set		 alerts;
/* The alerts continued this boot, newest first: F4's, in RAM only. */
static struct guru_alert	 done[GURU_DONE_MAX];
static int			 done_n;
static struct wl_list		 guru_outputs;
static struct wl_event_source	*blink;
static bool			 frame_on = true, shown, dead_shown;
static uint32_t			 eat[GURU_EAT_MAX];	/* presses it took */
static int			 eat_n;
static int			 locked_waiting;

static const float	black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

static void
argb_to_float(uint32_t argb, float c[4])
{
	c[0] = (float)((argb >> 16) & 0xff) / 255.0f;
	c[1] = (float)((argb >> 8) & 0xff) / 255.0f;
	c[2] = (float)(argb & 0xff) / 255.0f;
	c[3] = 1.0f;
}

/*
 * The one line an alert's life is said by, as the log greps it:
 * "alert #DSCCEEEE.OOOOOOOO name: what (count) verb", "." for no name.
 */
static void
guru_log(uint32_t code, uint32_t object, const char *name, uint32_t count,
    const char *verb)
{
	char	id[ALERT_ID_LEN];

	alert_id(id, code, object);
	warnx("alert %s %s: %s (%" PRIu32 ") %s", id,
	    name != NULL && name[0] != '\0' ? name : ".",
	    alert_words(code)->what, count, verb);
}

void
guru_raise(uint32_t code, uint32_t object, const char *name, uint32_t count)
{
	struct guru_alert	gone;

	switch (guru_set_raise(&alerts, code, object, name, count, &gone)) {
	case GURU_SET_RAISED:
		guru_log(code, object, name, count, "raised");
		break;
	case GURU_SET_MERGED:
		guru_log(code, object, name, count, "merged");
		break;
	case GURU_SET_EVICTED:
		guru_log(code, object, name, count, "raised");
		guru_log(gone.code, gone.object, gone.name, gone.count,
		    "lost: the set is full");
		break;
	default:	/* GURU_SET_LOST */
		guru_log(code, object, name, count, code == ALERT_LOST ?
		    "counted" : "lost: the set is full");
		break;
	}
}

/*
 * One line of the band into buf: our words and a session's name,
 * escaped, drawn with markup off.
 */
static void
guru_line(char *buf, size_t len, int idx, const struct guru_alert *a,
    int waiting)
{
	const struct alert_words	*w = alert_words(a->code);
	char				 raw[GURU_RAW], esc[GURU_ESC];
	char				 id[ALERT_ID_LEN];
	char				 obj[32];

	alert_id(id, a->code, a->object);
	switch (idx) {
	case 0:
		(void)snprintf(raw, sizeof(raw), alert_dead(a->code) ?
		    "Software Failure.    Press left mouse button, Enter or "
		    "Esc to continue." :
		    "Recoverable Alert.    Press left mouse button or Esc to "
		    "continue.");
		break;
	case 1:
		if (waiting > 1)
			(void)snprintf(raw, sizeof(raw), "Guru Meditation %s"
			    "    (%d waiting)", id, waiting - 1);
		else
			(void)snprintf(raw, sizeof(raw), "Guru Meditation %s",
			    id);
		break;
	case 2:
		/* A GPU's alert names the GPU, as F9 lists it. */
		obj[0] = '\0';
		if (alert_obj_is_gpu(a->code))
			alert_object(obj, sizeof(obj), a->code, a->object);
		(void)snprintf(raw, sizeof(raw), "%s%s%s%s%s%s%s%s", w->what,
		    a->name[0] != '\0' ? "  " : "",
		    a->name[0] != '\0' ? alert_name_kind(a->code) : "",
		    a->name[0] != '\0' ? ": " : "", a->name,
		    obj[0] != '\0' ? "  " : "", obj,
		    a->count > 1 ? "  (more than once)" : "");
		break;
	case 3:
		(void)snprintf(raw, sizeof(raw), "%s", w->todo);
		break;
	default:
		(void)snprintf(raw, sizeof(raw), "%s", w->log);
		break;
	}
	(void)safe_text(esc, sizeof(esc), raw);
	(void)snprintf(buf, len, "+@stp;%s", esc);
}

static void
guru_output_destroy(struct guru_output *go)
{
	wl_list_remove(&go->destroy.link);
	wl_list_remove(&go->link);
	wlr_scene_node_destroy(&go->tree->node);
	free(go);
}

static void
guru_output_destroy_handler(struct wl_listener *listener, void *data)
{
	struct guru_output	*go = wl_container_of(listener, go, destroy);

	(void)data;
	guru_output_destroy(go);
}

/* An output's band, made on first use, gone with the output. */
static struct guru_output *
guru_output_get(struct wlr_output *output)
{
	struct guru_output	*go;
	float			 c[4];

	wl_list_for_each(go, &guru_outputs, link)
		if (go->output == output)
			return (go);
	if ((go = calloc(1, sizeof(*go))) == NULL)
		return (NULL);
	go->output = output;
	argb_to_float(GURU_AMBER, c);
	if ((go->tree = wlr_scene_tree_create(guru_tree)) == NULL ||
	    (go->cover = wlr_scene_rect_create(go->tree, 0, 0, black)) ==
	    NULL ||
	    (go->frame = wlr_scene_rect_create(go->tree, 0, 0, c)) == NULL ||
	    (go->inner = wlr_scene_rect_create(go->tree, 0, 0, black)) ==
	    NULL) {
		if (go->tree != NULL)
			wlr_scene_node_destroy(&go->tree->node);
		free(go);
		return (NULL);
	}
	go->destroy.notify = guru_output_destroy_handler;
	wl_signal_add(&output->events.destroy, &go->destroy);
	wl_list_insert(&guru_outputs, &go->link);
	return (go);
}

/* Draw alert a on one output: placed at the output, sized to it. */
static void
guru_render_output(struct guru_output *go, const struct guru_alert *a,
    int waiting)
{
	struct wlr_box		 box;
	struct wlr_buffer	*buf;
	char			 text[GURU_TEXT];
	float			 c[4];
	uint32_t		 fg;
	int			 i, lh, bh, bw, x, dead;

	dead = alert_dead(a->code);
	wlr_output_layout_get_box(output_layout, go->output, &box);
	lh = bar_font_ready() ? bar_font_height() : GURU_LINE_H;
	if (lh < 1)
		lh = GURU_LINE_H;
	fg = dead ? GURU_RED : GURU_AMBER;
	argb_to_float(frame_on ? fg : GURU_BLACK, c);

	bh = (2 * GURU_LINES + 1) * lh;
	wlr_scene_node_set_position(&go->tree->node, box.x, box.y);
	wlr_scene_rect_set_size(go->cover, box.width, box.height);
	wlr_scene_rect_set_color(go->frame, c);
	wlr_scene_rect_set_size(go->frame, box.width, bh);
	wlr_scene_node_set_position(&go->inner->node, GURU_BORDER,
	    GURU_BORDER);
	/* An output narrower than the border gets no inside, not a negative. */
	wlr_scene_rect_set_size(go->inner, box.width > 2 * GURU_BORDER ?
	    box.width - 2 * GURU_BORDER : 0, bh - 2 * GURU_BORDER);

	/*
	 * Every line off first, on only when drawn: a font gone or an
	 * output too narrow shows no words, never the last alert's.
	 */
	for (i = 0; i < GURU_LINES; i++)
		if (go->line[i] != NULL)
			wlr_scene_node_set_enabled(&go->line[i]->node, false);
	bw = box.width - 4 * GURU_BORDER;
	for (i = 0; i < GURU_LINES && bw > 0 && bar_font_ready(); i++) {
		guru_line(text, sizeof(text), i, a, waiting);
		x = (bw - bar_text_width(text)) / 2;
		buf = bar_text_buffer(text, bw, lh, x > 0 ? x : 0, fg,
		    GURU_BLACK);
		if (buf == NULL)
			continue;
		if (go->line[i] == NULL)
			go->line[i] = wlr_scene_buffer_create(go->tree, buf);
		else
			wlr_scene_buffer_set_buffer(go->line[i], buf);
		wlr_buffer_drop(buf);
		if (go->line[i] != NULL) {
			wlr_scene_node_set_enabled(&go->line[i]->node, true);
			wlr_scene_node_set_position(&go->line[i]->node,
			    2 * GURU_BORDER, lh + i * 2 * lh);
		}
	}
}

static int
guru_blink(void *data)
{
	struct guru_output	*go;
	float			 c[4];

	(void)data;
	frame_on = !frame_on;
	argb_to_float(!frame_on ? GURU_BLACK : dead_shown ? GURU_RED :
	    GURU_AMBER, c);
	wl_list_for_each(go, &guru_outputs, link)
		wlr_scene_rect_set_color(go->frame, c);
	wl_event_source_timer_update(blink, GURU_BLINK_MS);
	return (0);
}

/*
 * Show the first alert, or nothing: hidden under the lock, and when none
 * waits.  Either band takes the keyboard and the pointer's focus, as the
 * lock does; its end gives the keyboard back to the focused window.
 */
void
guru_refresh(void)
{
	struct swm_region	*r;
	struct guru_output	*go;
	struct guru_alert	 head;
	bool			 was_shown = shown;
	int			 waiting;

	if (guru_tree == NULL)
		return;
	waiting = guru_set_waiting(&alerts);
	shown = guru_set_head(&alerts, &head) && !session_locked();
	dead_shown = shown && alert_dead(head.code);
	wlr_scene_node_set_enabled(&guru_tree->node, shown);
	if (session_locked()) {
		/* Said, and typed, once per count: how many, never what. */
		if (waiting != locked_waiting) {
			if (waiting > 0)
				warnx("guru: %d alert%s under the lock",
				    waiting, waiting > 1 ? "s wait" : " waits");
			locked_waiting = waiting;
			dom0_lock_alerts_changed();
		}
	} else
		locked_waiting = 0;
	if (!shown) {
		if (blink != NULL)
			wl_event_source_timer_update(blink, 0);
		frame_on = true;	/* the next band: its border first */
		eat_n = 0;
		/* Only a band that took the seat (guru_grab) gives it back. */
		if (was_shown && !session_locked() && guru_grab) {
			seat_give_back();
			/* The window under a still pointer has it back. */
			recheck_pointer_focus();
		}
		return;
	}
	/* Every output in the layout drawn; one that left it, hidden. */
	wl_list_for_each(go, &guru_outputs, link)
		go->drawn = false;
	TAILQ_FOREACH(r, &wscr.base.rl, entry) {
		if (WL_REGION(r)->output == NULL ||
		    (go = guru_output_get(WL_REGION(r)->output)) == NULL ||
		    go->drawn)
			continue;
		guru_render_output(go, &head, waiting);
		go->drawn = true;
	}
	wl_list_for_each(go, &guru_outputs, link)
		wlr_scene_node_set_enabled(&go->tree->node, go->drawn);
	if (blink == NULL)
		blink = wl_event_loop_add_timer(
		    wl_display_get_event_loop(wl_dpy), guru_blink, NULL);
	if (blink != NULL)
		wl_event_source_timer_update(blink, GURU_BLINK_MS);
	/*
	 * Either band takes the keyboard from its first draw to its last,
	 * unless guru_grab is off: then it shows but grabs nothing.
	 */
	if (!was_shown && guru_grab) {
		seat_take("under a band");
		/* A band come under a still pointer takes it from the window. */
		recheck_pointer_focus();
	}
}

/* Continue: the alert shown is dismissed, the next shown. */
static void
guru_continue(void)
{
	struct guru_alert	h;

	if (!guru_set_head(&alerts, &h))
		return;
	guru_log(h.code, h.object, h.name, h.count, "dismissed");
	(void)guru_set_dismiss(&alerts);
	memmove(&done[1], &done[0], sizeof(done[0]) * (GURU_DONE_MAX - 1));
	done[0] = h;
	if (done_n < GURU_DONE_MAX)
		done_n++;
	guru_refresh();
}

/*
 * F4's alerts (wl_panel.c): i counts those waiting, oldest first, then
 * the lost line, then those continued this boot, newest first.  1 and
 * *out with *waiting set, or 0 past the last.
 */
int
guru_list(int i, struct guru_alert *out, bool *waiting)
{
	if (i < alerts.n) {
		*out = alerts.a[i];
		*waiting = true;
		return (1);
	}
	i -= alerts.n;
	if (alerts.lost > 0) {
		if (i == 0) {
			memset(out, 0, sizeof(*out));
			out->code = ALERT_LOST;
			out->object = alerts.worst;
			out->count = alerts.lost;
			*waiting = true;
			return (1);
		}
		i--;
	}
	if (i < done_n) {
		*out = done[i];
		*waiting = false;
		return (1);
	}
	return (0);
}

/*
 * A band is up, amber or red, and it has the keyboard -- unless guru_grab
 * is off (a headless or keyboardless run), where a grab no real key can
 * dismiss would be a lockout, so the band shows but grabs nothing.
 */
bool
guru_has_keyboard(void)
{
	return (shown && guru_grab);
}

/* A band is up, amber or red, whether it has the keyboard or not. */
bool
guru_shown(void)
{
	return (shown);
}

bool
dom0_owns_input(void)
{
	return (session_locked() || (shown && guru_grab) || panel_shown());
}

int
guru_waiting(void)
{
	return (guru_set_waiting(&alerts));
}

/*
 * A real keyboard's key under a band: Esc continues either, Enter a dead
 * end.
 */
void
guru_key(xkb_keysym_t sym)
{
	if (shown && (sym == XKB_KEY_Escape || (dead_shown &&
	    (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter))))
		guru_continue();
}

/* The node at lx, ly is an output's black cover, not the band on it. */
static bool
guru_on_cover(struct wlr_scene_node *n)
{
	struct guru_output	*go;

	wl_list_for_each(go, &guru_outputs, link)
		if (n == &go->cover->node)
			return (true);
	return (false);
}

/*
 * A button anywhere on an output under a band (its cover is the output),
 * or anywhere while a panel is open, is the dom0's, and so is its
 * release: 1.  Only a real pointer's left button on the band itself
 * continues, never on the cover below it, and never while a panel is
 * open; a client's virtual one does nothing here, and reaches nothing
 * under it.  The hit is the scene's own: the border is always there,
 * its color or black.
 */
bool
guru_button(double lx, double ly, uint32_t button, bool pressed, bool real)
{
	struct wlr_scene_node	*n;
	uint32_t		 key = button | (real ? 0 : GURU_EAT_VIRTUAL);
	int			 i;

	/*
	 * A release is the band's only for a press it took from the same
	 * kind of pointer: a client's held press never eats a real
	 * release, nor a real one a client's.
	 */
	if (!pressed) {
		for (i = 0; i < eat_n; i++)
			if (eat[i] == key)
				break;
		if (i == eat_n)
			return (false);
		eat[i] = eat[--eat_n];
		return (true);
	}
	/* An open panel (wl_panel.c) takes every click, and continues none. */
	if (panel_shown())
		;
	else if (!shown ||
	    (n = wlr_scene_node_at(&guru_tree->node, lx, ly, NULL, NULL)) ==
	    NULL)
		return (false);
	else if (real && button == BTN_LEFT && !guru_on_cover(n))
		guru_continue();
	/* Full: its release goes on, unpaired, as if the band had none. */
	if (eat_n < GURU_EAT_MAX)
		eat[eat_n++] = key;
	return (true);
}

void
guru_setup(struct wlr_scene_tree *root)
{
	wl_list_init(&guru_outputs);
	guru_tree = wlr_scene_tree_create(root);
	if (guru_tree == NULL)
		errx(1, "guru_setup: wlr_scene_tree_create failed");
	wlr_scene_node_set_enabled(&guru_tree->node, false);
}

/*
 * Before the display goes: the timer, the band, and what waited.  The
 * tree goes with the scene, after this: it is not ours to touch again.
 */
void
guru_cleanup(void)
{
	struct guru_output	*go, *tmp;

	if (blink != NULL)
		wl_event_source_remove(blink);
	blink = NULL;
	wl_list_for_each_safe(go, tmp, &guru_outputs, link)
		guru_output_destroy(go);
	guru_tree = NULL;
	memset(&alerts, 0, sizeof(alerts));
	done_n = 0;
	shown = dead_shown = false;
	eat_n = 0;
	frame_on = true;
	locked_waiting = 0;
}
