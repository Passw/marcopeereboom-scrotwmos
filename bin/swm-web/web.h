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

#ifndef _WEB_H_
#define _WEB_H_

#include "lib/libswm/swm_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <pty.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <libwebsockets.h>

/* --- Defaults ------------------------------------------------------------ */

#define WEB_DEFAULT_PORT	8080
#define WEB_DEFAULT_WIDTH	1920
#define WEB_DEFAULT_HEIGHT	1080
#define WEB_OUTBUF_SIZE		65536
#define WEB_CTRLBUF_SIZE	16384

/* --- Backend structs (embed swm_* as first member) ----------------------- */

/*
 * web_win: one managed window = one PTY + one terminal WebSocket.
 */
struct web_win {
	struct swm_win		w;		/* MUST be first */
	int			id;		/* unique window id */
	int			pty_fd;		/* master side of PTY */
	pid_t			pid;		/* child shell PID */
	struct lws		*term_wsi;	/* terminal WebSocket (may be NULL) */
	struct term_pss		*term_pss;	/* back-pointer to WebSocket pss */
	struct lws		*pty_wsi;	/* raw fd wsi for PTY (event-driven) */
	unsigned char		*outbuf;	/* LWS_PRE + data */
	size_t			 outlen;	/* bytes of data after LWS_PRE */
	size_t			 outsize;	/* allocated size (incl LWS_PRE) */
	bool			 dead;		/* pending destruction */
	TAILQ_ENTRY(web_win)	 destroy_entry;	/* pending destroy queue */
};

struct web_screen {
	struct swm_screen	base;		/* MUST be first */
};

struct web_region {
	struct swm_region	base;		/* MUST be first */
};

/* --- Cast macros --------------------------------------------------------- */

#define WEB_WIN(w)	((struct web_win *)(w))
#define WEB_SCREEN(s)	((struct web_screen *)(s))
#define WEB_REGION(r)	((struct web_region *)(r))

/* --- Per-connection user data for terminal WebSocket --------------------- */

struct term_pss {
	struct web_win		*ww;		/* associated window */
};

/* --- Per-connection user data for control WebSocket ---------------------- */

struct ctrl_pss {
	int			dummy;
};

/* --- Globals ------------------------------------------------------------- */

extern struct swm_ctx		*ctx;
extern struct web_screen	wscr;
extern struct lws		*ctrl_wsi;
extern struct lws_vhost		*ws_vhost;
extern int			layout_dirty;
extern int			next_win_id;
extern volatile sig_atomic_t	running;

/* --- Prototypes ---------------------------------------------------------- */

/* web_term.c */
struct web_win	*term_spawn(const char *);
void		 term_destroy(struct web_win *);
void		 term_adopt_pty(struct web_win *);
void		 term_reap_children(void);
void		 term_resize(struct web_win *, int, int);

/* main.c */
void		 send_layout(void);
void		 send_spawn(int);
void		 send_destroy(int);
void		 send_hide(int);
void		 send_show(int);
void		 do_stack(void);
struct web_win	*find_web_win(int);

#endif /* _WEB_H_ */
