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
 * wl_f10.c -- F10 power's words (wl_f10.h).
 */

#include "bin/swm-wl/wl_f10.h"

#include <stdio.h>
#include <string.h>

#define F10_LABEL	14	/* the status line's label, indent in */
#define F10_WOKEN	"woken by irq "	/* mon_scrub.c's wake line */

static const struct panel_key	f10_key[] = {
	{ "l", "lock", "lock screen; world password unlocks it",
	    F10_S_UNLOCKED },
	{ "s", "sleep", "lock screen, then sleep; machine wakes to lock",
	    F10_S_POWER },
	{ "r", "reboot", "stop all sessions, start machine again; asks first",
	    F10_S_POWER },
	{ "p", "power off", "stop all sessions, turn machine off; asks first",
	    F10_S_POWER },
};
static const char *const	f10_note[] = {
	"Keys a program sends do nothing here."
};

const struct panel_keys	f10_keys = {
	f10_key, sizeof(f10_key) / sizeof(f10_key[0]),
	f10_note, sizeof(f10_note) / sizeof(f10_note[0]),
	F10_S_UNLOCKED | F10_S_POWER
};

/*
 * A wake's source, by its irq's name in /proc/interrupts (the monitor's
 * "woken by irq 9 (acpi) after 0 s"): what woke the machine, a word.
 */
static const struct {
	const char	*irq;	/* its name's start */
	const char	*what;
} f10_src[] = {
	{ "xhci", "USB" },
	{ "ehci", "USB" },
	{ "ohci", "USB" },
	{ "uhci", "USB" },
	{ "i8042", "keyboard" },
	{ "rtc", "clock" },
	{ "iwlwifi", "Wi-Fi" },
	{ "e1000e", "network" },
	{ "igb", "network" },
	{ "r8169", "network" },
};

/*
 * last's wake source as a word; NULL when not known.  ACPI's own irq with
 * no GPE is a fixed event: the power button.
 */
static const char *
f10_woke(const char *last)
{
	const char	*name;
	size_t		 i, n;

	if (strncmp(last, F10_WOKEN, sizeof(F10_WOKEN) - 1) != 0 ||
	    (name = strchr(last, '(')) == NULL)
		return (NULL);
	name++;
	n = strcspn(name, ",)");
	if (n == 4 && strncmp(name, "acpi", 4) == 0 &&
	    strstr(name, "gpe") == NULL)
		return ("power button");
	for (i = 0; i < sizeof(f10_src) / sizeof(f10_src[0]); i++)
		if (strlen(f10_src[i].irq) <= n && strncmp(name,
		    f10_src[i].irq, strlen(f10_src[i].irq)) == 0)
			return (f10_src[i].what);
	return (NULL);
}

void
f10_status(char *raw, size_t len, const char *last)
{
	const char	*what;
	size_t		 at, start;

	at = (size_t)snprintf(raw, len, "%-*s", F10_LABEL, "  last sleep");
	if (at >= len)
		return;
	if (last[0] == '\0') {
		(void)snprintf(raw + at, len - at, "none since boot");
		return;
	}
	if ((what = f10_woke(last)) != NULL) {
		(void)snprintf(raw + at, len - at, "woke by %s", what);
		return;
	}
	/*
	 * Not known: the monitor's line, and screen text has no parentheses:
	 * "irq 77 (gpe 6D 13) after 1 s" reads "irq 77, gpe 6D 13, after 1 s".
	 */
	for (start = at; *last != '\0' && at < len - 2; last++) {
		if (*last == '(' && at > start && raw[at - 1] == ' ') {
			raw[at - 1] = ',';
			raw[at++] = ' ';
		} else if (*last == ')') {
			if (last[1] != '\0')
				raw[at++] = ',';
		} else if (*last != '(')
			raw[at++] = *last;
	}
	raw[at] = '\0';
}

void
f10_end_confirm(struct f10_end *e, bool reboot, int n)
{
	memset(e, 0, sizeof(*e));
	e->reboot = reboot;
	(void)snprintf(e->ask, sizeof(e->ask), "%s machine?",
	    reboot ? "Reboot" : "Power off");
	e->p.ask = e->ask;
	e->p.body[0] = reboot ? "Machine starts again." :
	    "Machine stays off; power button starts it.";
	e->p.body[1] = "Kept: files on disk";
	if (n > 0) {
		(void)snprintf(e->cost, sizeof(e->cost), "Stops: %d session%s",
		    n, n == 1 ? "" : "s");
		e->p.body[2] = e->cost;
		e->p.caution = "save work first. Unsaved work is lost.";
	}
	e->p.key = "y";
	e->p.label = reboot ? "reboot" : "power off";
}
