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

#ifndef STOP_ORDER_H
#define STOP_ORDER_H

#include <sys/types.h>

/*
 * A session's programs stopped in order: SIGHUP to each leader alone (a
 * terminal, a shell, Chromium's browser, which saves its profile and
 * closes its own children), half the wait for them, SIGHUP to the rest,
 * the other half, SIGTERM, a wait, SIGKILL, a wait for the reap.  Only
 * then may a caller cut the display, halt the VM or end the namespace.
 * Each wait ends early once every target is gone.
 *
 * A target is a process group, its leader the process of its id, or
 * STOP_ALL: kill(-1, ...), every process the caller may signal but
 * itself, for a caller that is PID 1 (a VM's, a namespace's), its
 * leaders the caller's children in /proc (none without the namespace's
 * own /proc): it is done once the caller has no child left, and it
 * reaps them.
 */
#define STOP_ALL	((pid_t)1)
#define STOP_STEP_MS	100

struct stop_plan {
	int	hup_ms;		/* wait after SIGHUP, the leaders' half first */
	int	term_ms;	/* wait after SIGTERM */
	int	kill_ms;	/* wait after SIGKILL */
};

struct stop_res {
	int	hup;		/* targets gone after SIGHUP */
	int	term;		/* gone after SIGTERM */
	int	killed;		/* SIGKILLed */
};

/* Runs the caller's loop for at most ms, reaping children that ended. */
typedef void	(*stop_wait_fn)(void *, int);

/*
 * Stops the n targets in pg (a value <= 0 is none).  An entry is set to
 * -1 once its group is empty, so a group id the kernel recycles is not
 * signalled.
 */
void	stop_order(pid_t *pg, int n, const struct stop_plan *, stop_wait_fn,
	    void *, struct stop_res *);

/* A stop_wait_fn with no loop: reaps every ended child, sleeps ms. */
void	stop_reap_wait(void *, int);

#endif /* STOP_ORDER_H */
