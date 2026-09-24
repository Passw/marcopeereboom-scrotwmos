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
 * Backend config handlers for the Wayland backend.
 *
 * These implement the extern symbols that libswm's configopt[] dispatch
 * table references.  Some are fully functional (keysym resolution,
 * cancel key, autorun, layout, keymapping), others are parse-and-store
 * stubs that will be completed when their dependent subsystems exist
 * (color, region).
 */

#include "wl.h"
#include "lib/libsession/session_uid.h"	/* SESSION_UID_FLOOR */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <paths.h>
#include <xkbcommon/xkbcommon.h>

extern int			workspace_limit;
extern struct swm_layout	layouts[];

/* --- Cancel key ---------------------------------------------------------- */

uint32_t		cancel_key = 0xff1b;	/* XKB_KEY_Escape */
uint32_t		cancel_keycode = 0;

/*
 * Deferred autorun queue: commands are queued during config load (before
 * WAYLAND_DISPLAY is set) and executed later via run_deferred_autoruns().
 */
struct autorun_cmd {
	TAILQ_ENTRY(autorun_cmd)	entry;
	char				*cmdline;
	int				 ws;
};
TAILQ_HEAD(autorun_list, autorun_cmd);

static struct autorun_list	autorun_queue =
				    TAILQ_HEAD_INITIALIZER(autorun_queue);

/* --- Keysym resolution --------------------------------------------------- */

/*
 * Keysym resolution for the Wayland backend.
 *
 * Uses xkb_keysym_from_name() which handles all standard X11 keysym
 * names (Return, Tab, F1, j, space, etc.) — the same namespace as
 * XStringToKeysym() but without Xlib.
 */
uint32_t
get_string_keysym(const char *name)
{
	xkb_keysym_t	sym;

	if (name == NULL || name[0] == '\0')
		return (SWM_NO_SYMBOL);

	sym = xkb_keysym_from_name(name, XKB_KEYSYM_NO_FLAGS);
	if (sym == XKB_KEY_NoSymbol) {
		/* Try case-insensitive as fallback. */
		sym = xkb_keysym_from_name(name,
		    XKB_KEYSYM_CASE_INSENSITIVE);
	}

	if (sym == XKB_KEY_NoSymbol)
		return (SWM_NO_SYMBOL);

	return ((uint32_t)sym);
}

/* --- setconfcancelkey ---------------------------------------------------- */

int
setconfcancelkey(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	uint32_t	ks;
	char		*name, *cp;

	(void)selector;
	(void)flags;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if ((cp = name = strdup(value)) == NULL)
		err(1, "setconfcancelkey: strdup");

	cp += strcspn(cp, SWM_CONF_WHITESPACE);
	*cp = '\0';

	if ((ks = get_string_keysym(name)) == SWM_NO_SYMBOL) {
		ALLOCSTR(emsg, "invalid key");
		free(name);
		return (1);
	}
	free(name);

	cancel_key = ks;
	DNPRINTF(SWM_D_KEY, "cancel_key = %u\n", cancel_key);

	return (0);
}

/* --- setautorun ---------------------------------------------------------- */

int
setautorun(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	struct autorun_cmd	*cmd;
	int			 ws_id, n;
	char			*str;

	(void)selector;
	(void)flags;

	if (swm_started())
		return (0);

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	n = 0;
	if (sscanf(value, "ws[%d]:%n", &ws_id, &n) != 1 || n == 0 ||
	    value[n] == '\0') {
		ALLOCSTR(emsg, "invalid syntax: %s", value);
		return (1);
	}
	value += n;
	if (ws_id > 0)
		ws_id--;
	if (ws_id < -1 || ws_id >= workspace_limit) {
		ALLOCSTR(emsg, "invalid workspace: %d", ws_id + 1);
		return (1);
	}

	if ((str = expand_tilde(value)) == NULL)
		err(1, "setautorun: expand_tilde");

	/*
	 * Queue the command for deferred execution.  During config load,
	 * WAYLAND_DISPLAY is not yet set; forking now would produce
	 * children that cannot connect to the compositor.
	 */
	cmd = calloc(1, sizeof(*cmd));
	if (cmd == NULL)
		err(1, "setautorun: calloc");
	cmd->cmdline = str;
	cmd->ws = ws_id;
	TAILQ_INSERT_TAIL(&autorun_queue, cmd, entry);

	return (0);
}

/*
 * Live spawn process groups, for shutdown cleanup only.  Every
 * spawned child setsid()s, so its process group id equals its pid
 * and kill(-pid) reaches every group member — shell wrappers and
 * their children included, for as long as any member stays in the
 * group.  A registered group is dropped only once it is empty, so a
 * wrapper that forks and exits does not orphan its tree from the
 * sweep.  Unlike spectrwm on X11, compositor exit kills the display,
 * so orphaned clients are useless — terminate them with us.
 */
#define SPAWN_PIDS_MAX	128
static pid_t	spawn_pids[SPAWN_PIDS_MAX];
static int	spawn_npids;

void
spawn_pid_register(pid_t pid)
{
	if (pid <= 0)
		return;
	if (spawn_npids >= SPAWN_PIDS_MAX) {
		warnx("spawn: pid table full, %d not tracked for shutdown",
		    (int)pid);
		return;
	}
	spawn_pids[spawn_npids++] = pid;
}

/*
 * Called from the SIGCHLD reaper for every reaped child.  Drop every
 * group that no longer has members — a dead group id can be recycled
 * by the kernel, and killing a recycled group would hit an unrelated
 * process.  Groups whose leader died but whose members live on stay
 * registered so the shutdown sweep still reaches them.  A group
 * emptied by grandchildren raises no SIGCHLD here and lingers until
 * the next direct-child reap or shutdown — known, narrow window.
 */
void
spawn_pid_reaped(pid_t pid)
{
	int	i;

	(void)pid;

	for (i = 0; i < spawn_npids; ) {
		if (kill(-spawn_pids[i], 0) != 0)
			spawn_pids[i] = spawn_pids[--spawn_npids];
		else
			i++;
	}
}

void
spawn_pid_killall(void)
{
	int	i;

	for (i = 0; i < spawn_npids; i++)
		(void)kill(-spawn_pids[i], SIGTERM);
	spawn_npids = 0;
}

/*
 * spawn: set up child environment and exec.
 * Called in the child after fork — does not return.
 * Mirrors spectrwm spawn() exactly.  token is the spawn-workspace
 * activation token minted in the parent (NULL/empty = none).
 */
static void
spawn(int ws_idx, char **argv, unsigned int flags, const char *token)
{
	int	fd;
	char	*ret = NULL;

	if (argv == NULL || argv[0] == NULL)
		_exit(1);

	if (flags & SWM_SPAWN_WS) {
		if (asprintf(&ret, "%d", ws_idx) == -1) {
			warn("spawn: asprintf SWM_WS");
			_exit(1);
		}
		setenv("_SWM_WS", ret, 1);
		free(ret);
		ret = NULL;
	}

	/* Spawn-workspace token (spectrwm _SWM_WS, Wayland-native). */
	if (token != NULL && token[0] != '\0')
		setenv("XDG_ACTIVATION_TOKEN", token, 1);

	if (setsid() == -1) {
		warn("spawn: setsid");
		_exit(1);
	}

	if (flags & SWM_SPAWN_CLOSE_FD) {
		/*
		 * close stdin and stdout to prevent interaction between apps
		 * and the baraction script
		 * leave stderr open to record errors
		 */
		if ((fd = open(_PATH_DEVNULL, O_RDWR, 0)) == -1) {
			warn("spawn: open");
			_exit(1);
		}
		dup2(fd, STDIN_FILENO);
		dup2(fd, STDOUT_FILENO);
		if (fd > 2)
			close(fd);
	}

	if (signal(SIGPIPE, SIG_DFL) == SIG_ERR)
		err(1, "could not reset SIGPIPE");

	/*
	 * The display sockets are the child's, not the compositor's env
	 * as set below; without them an autorun client connects to whatever
	 * wayland-0 is, the outer compositor when this one is nested.
	 */
	spawn_export_display();
	execvp(argv[0], argv);

	warn("spawn: execvp");
	_exit(1);
}

/*
 * run_deferred_autoruns: execute queued autorun commands.  Must be called
 * after XWayland is ready so children can connect to the X server.
 * Mirrors spectrwm setautorun() fork+spawn path exactly.
 */
void
run_deferred_autoruns(void)
{
	struct autorun_cmd	*cmd, *nxt;
	pid_t			 pid;
	unsigned int		 sf;
	char			*ap, *sp;
	char			**argv;
	char			 tokbuf[128];
	int			 argc;

	for (cmd = TAILQ_FIRST(&autorun_queue); cmd != NULL; cmd = nxt) {
		nxt = TAILQ_NEXT(cmd, entry);
		TAILQ_REMOVE(&autorun_queue, cmd, entry);

		sp = cmd->cmdline;
		argv = NULL;
		argc = 0;

		while ((ap = strsep(&sp, " \t")) != NULL) {
			if (*ap == '\0')
				continue;
			argc++;
			if ((argv = realloc(argv, argc *
			    sizeof(char *))) == NULL)
				err(1, "setautorun: realloc");
			argv[argc - 1] = ap;
		}

		if (argc == 0) {
			free(argv);
			free(cmd->cmdline);
			free(cmd);
			continue;
		}

		if ((argv = realloc(argv, (argc + 1) *
		    sizeof(char *))) == NULL)
			err(1, "setautorun: realloc");
		argv[argc] = NULL;

		sf = spawn_flags | SWM_SPAWN_CLOSE_FD;
		if (!(sf & SWM_SPAWN_NOSPAWNWS))
			sf |= SWM_SPAWN_WS;

		/* Token minted in the parent; child exports it. */
		tokbuf[0] = '\0';
		if (cmd->ws >= 0)
			(void)spawn_ws_token(cmd->ws, tokbuf,
			    sizeof(tokbuf));

		if ((pid = fork()) == 0) {
			spawn(cmd->ws, argv, sf, tokbuf);
			/* NOTREACHED */
			_exit(1);
		}
		free(argv);

		if (pid < 0)
			warn("autorun: fork");
		else
			spawn_pid_register(pid);

		free(cmd->cmdline);
		free(cmd);
	}
}

/* --- setlayout ----------------------------------------------------------- */

int
setlayout(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	struct swm_workspace	*ws;
	int			ws_id, x, mg, ma, si, ar, n;
	int			st = SWM_V_STACK;
	bool			c = false, f = false;

	(void)selector;
	(void)flags;

	if (swm_started())
		return (0);

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	n = 0;
	if (sscanf(value, "ws[%d]:%d:%d:%d:%d:%n",
	    &ws_id, &mg, &ma, &si, &ar, &n) != 5 || n == 0 ||
	    value[n] == '\0') {
		ALLOCSTR(emsg, "invalid syntax: %s", value);
		return (1);
	}
	value += n;
	ws_id--;
	if (ws_id < 0 || ws_id >= workspace_limit) {
		ALLOCSTR(emsg, "invalid workspace: %d", ws_id + 1);
		return (1);
	}

	if (strcasecmp(value, "vertical") == 0)
		st = SWM_V_STACK;
	else if (strcasecmp(value, "vertical_flip") == 0) {
		st = SWM_V_STACK;
		f = true;
	} else if (strcasecmp(value, "vertical_center") == 0) {
		st = SWM_V_STACK;
		c = true;
	} else if (strcasecmp(value, "vertical_center_flip") == 0) {
		st = SWM_V_STACK;
		c = true;
		f = true;
	} else if (strcasecmp(value, "horizontal") == 0)
		st = SWM_H_STACK;
	else if (strcasecmp(value, "horizontal_flip") == 0) {
		st = SWM_H_STACK;
		f = true;
	} else if (strcasecmp(value, "horizontal_center") == 0) {
		st = SWM_H_STACK;
		c = true;
	} else if (strcasecmp(value, "horizontal_center_flip") == 0) {
		st = SWM_H_STACK;
		c = true;
		f = true;
	} else if (strcasecmp(value, "max") == 0 ||
	    strcasecmp(value, "fullscreen") == 0)
		st = SWM_MAX_STACK;
	else if (strcasecmp(value, "floating") == 0)
		st = SWM_FLOATING_STACK;
	else {
		ALLOCSTR(emsg, "invalid layout: %s", value);
		return (1);
	}

	/* Wayland backend: single screen via ctx. */
	ws = get_workspace(ctx->screens, ws_id);
	if (ws == NULL)
		return (0);

	ws->cur_layout = &layouts[st];
	ws->always_raise = (ar != 0);

	if (ws->cur_layout->l_config == NULL ||
	    st == SWM_MAX_STACK)
		return (0);

	ws->cur_layout->l_config(ws, SWM_ARG_ID_STACKINIT);

	/* master grow */
	for (x = 0; x < abs(mg); x++) {
		ws->cur_layout->l_config(ws, mg >= 0 ?
		    SWM_ARG_ID_MASTERGROW : SWM_ARG_ID_MASTERSHRINK);
	}
	/* master add */
	for (x = 0; x < abs(ma); x++) {
		ws->cur_layout->l_config(ws, ma >= 0 ?
		    SWM_ARG_ID_MASTERADD : SWM_ARG_ID_MASTERDEL);
	}
	/* stack inc */
	for (x = 0; x < abs(si); x++) {
		ws->cur_layout->l_config(ws, si >= 0 ?
		    SWM_ARG_ID_STACKINC : SWM_ARG_ID_STACKDEC);
	}
	/* Apply flip */
	if (f)
		ws->cur_layout->l_config(ws, SWM_ARG_ID_FLIPLAYOUT);
	/* Apply center */
	if (c)
		ws->cur_layout->l_config(ws, SWM_ARG_ID_CENTERLAYOUT);

	return (0);
}

/* --- setkeymapping ------------------------------------------------------- */

int
setkeymapping(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	char	*keymapping_file;

	(void)selector;
	(void)flags;

	DNPRINTF(SWM_D_KEY, "enter\n");

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if ((keymapping_file = expand_tilde(value)) == NULL)
		err(1, "setkeymapping: expand_tilde");

	clear_keybindings();
	/* load new key bindings; if it fails, revert to default bindings */
	if (conf_load(keymapping_file)) {
		ALLOCSTR(emsg, "failed to load '%s'", keymapping_file);
		free(keymapping_file);
		clear_keybindings();
		setup_keybindings();
		return (1);
	}

	free(keymapping_file);

	DNPRINTF(SWM_D_KEY, "leave\n");
	return (0);
}

/* --- Color ----------------------------------------------------------------
 *
 * Border and bar colors live as globals in main.c (border_focus_*,
 * border_unfocus_*) and wl_bar.c (bar_bg_*, bar_fg_*) so the rendering
 * code can use them directly without an indirection layer.  setconfcolor()
 * and setconfcolorlist() below parse config values and write into them.
 */

extern struct border_rgb	border_colors[];
extern uint8_t	bar_bg_r, bar_bg_g, bar_bg_b;
extern uint8_t	bar_fg_r, bar_fg_g, bar_fg_b;
extern uint8_t	bar_border_r, bar_border_g, bar_border_b;
extern uint8_t	bar_bg_sel_r, bar_bg_sel_g, bar_bg_sel_b;
extern uint8_t	bar_fg_sel_r, bar_fg_sel_g, bar_fg_sel_b;
extern uint8_t	bar_border_unfocus_r, bar_border_unfocus_g, bar_border_unfocus_b;
extern uint8_t	bar_bg_unfocus_r, bar_bg_unfocus_g, bar_bg_unfocus_b;
extern uint8_t	bar_fg_unfocus_r, bar_fg_unfocus_g, bar_fg_unfocus_b;
extern uint8_t	bar_bg_free_r, bar_bg_free_g, bar_bg_free_b;
extern uint8_t	bar_fg_free_r, bar_fg_free_g, bar_fg_free_b;
extern uint8_t	bar_border_free_r, bar_border_free_g, bar_border_free_b;

/*
 * parse_hex_color: parse "rgb:rr/gg/bb" or "#rrggbb" into 8-bit RGB
 * components.  Returns 0 on success, 1 on failure.
 */
/*
 * Named X11 color table: maps common color names to RGB values.
 * This allows users to use named colors (e.g. "red", "SteelBlue") in their
 * config, matching spectrwm's X11 backend which resolves them via xcb_lookup_color.
 */
static const struct {
	const char	*name;
	uint8_t		 r, g, b;
} named_colors[] = {
	{ "black",		0x00, 0x00, 0x00 },
	{ "white",		0xff, 0xff, 0xff },
	{ "red",		0xff, 0x00, 0x00 },
	{ "green",		0x00, 0x80, 0x00 },
	{ "blue",		0x00, 0x00, 0xff },
	{ "cyan",		0x00, 0xff, 0xff },
	{ "magenta",		0xff, 0x00, 0xff },
	{ "yellow",		0xff, 0xff, 0x00 },
	{ "gray",		0xbe, 0xbe, 0xbe },
	{ "grey",		0xbe, 0xbe, 0xbe },
	{ "darkgray",		0xa9, 0xa9, 0xa9 },
	{ "darkgrey",		0xa9, 0xa9, 0xa9 },
	{ "lightgray",		0xd3, 0xd3, 0xd3 },
	{ "lightgrey",		0xd3, 0xd3, 0xd3 },
	{ "darkred",		0x8b, 0x00, 0x00 },
	{ "darkgreen",		0x00, 0x64, 0x00 },
	{ "darkblue",		0x00, 0x00, 0x8b },
	{ "darkcyan",		0x00, 0x8b, 0x8b },
	{ "darkmagenta",	0x8b, 0x00, 0x8b },
	{ "orange",		0xff, 0xa5, 0x00 },
	{ "darkorange",		0xff, 0x8c, 0x00 },
	{ "teal",		0x00, 0x80, 0x80 },
	{ "steelblue",		0x46, 0x82, 0xb4 },
	{ "slategray",		0x70, 0x80, 0x90 },
	{ "slategrey",		0x70, 0x80, 0x90 },
	{ "navy",		0x00, 0x00, 0x80 },
	{ "maroon",		0xb0, 0x30, 0x60 },
	{ "olive",		0x80, 0x80, 0x00 },
	{ "purple",		0xa0, 0x20, 0xf0 },
	{ "brown",		0xa5, 0x2a, 0x2a },
	{ "coral",		0xff, 0x7f, 0x50 },
	{ "gold",		0xff, 0xd7, 0x00 },
	{ "tomato",		0xff, 0x63, 0x47 },
	{ "wheat",		0xf5, 0xde, 0xb3 },
	{ NULL, 0, 0, 0 }
};

static int
parse_hex_color(const char *val, uint8_t *r, uint8_t *g, uint8_t *b)
{
	unsigned int	rr, gg, bb;
	int		i;

	/*
	 * "rgb:r/g/b" — X11 rgb: format.
	 * Each component can be 1-4 hex digits; scale to 8 bits:
	 *   1 digit: replicate (f → 0xff)
	 *   2 digits: literal
	 *   3 digits: shift right 4
	 *   4 digits: shift right 8
	 */
	if (strncmp(val, "rgb:", 4) == 0) {
		const char	*p = val + 4;
		uint8_t		 comp[3];
		int		 c;

		for (c = 0; c < 3; c++) {
			unsigned int	v = 0;
			int		nd = 0;

			while (isxdigit((unsigned char)*p) && nd < 4) {
				v = (v << 4) | (isdigit((unsigned char)*p) ?
				    *p - '0' :
				    tolower((unsigned char)*p) - 'a' + 10);
				nd++;
				p++;
			}
			if (nd == 0)
				return (1);
			switch (nd) {
			case 1: v = (v << 4) | v; break;
			case 2: break;
			case 3: v >>= 4; break;
			case 4: v >>= 8; break;
			}
			comp[c] = (uint8_t)v;
			if (c < 2) {
				if (*p != '/')
					return (1);
				p++;
			}
		}
		if (*p != '\0')
			return (1);
		*r = comp[0];
		*g = comp[1];
		*b = comp[2];
		return (0);
	}

	if (val[0] == '#' &&
	    sscanf(val + 1, "%2x%2x%2x", &rr, &gg, &bb) == 3) {
		if (val[7] != '\0')
			return (1);
		*r = (uint8_t)rr;
		*g = (uint8_t)gg;
		*b = (uint8_t)bb;
		return (0);
	}

	/* Named color lookup (case-insensitive). */
	for (i = 0; named_colors[i].name != NULL; i++) {
		if (strcasecmp(val, named_colors[i].name) == 0) {
			*r = named_colors[i].r;
			*g = named_colors[i].g;
			*b = named_colors[i].b;
			return (0);
		}
	}

	return (1);
}

/*
 * set_border_color: set a border_colors[] slot from 8-bit RGB.
 * wlroots scene rects take floats; config parses uint8_t.
 */
static void
set_border_color(enum border_color_idx idx, uint8_t r, uint8_t g, uint8_t b)
{
	border_colors[idx].r = (float)r / 255.0f;
	border_colors[idx].g = (float)g / 255.0f;
	border_colors[idx].b = (float)b / 255.0f;
}

/*
 * apply_color: store a parsed color into the backend global(s) for the
 * given SWM_S_COLOR_* slot.  Bar colors are stored as uint8_t for
 * FreeType blending; border colors as float for wlroots scene rects.
 */
static void
apply_color(int flags, uint8_t r, uint8_t g, uint8_t b)
{
	switch (flags) {
	/* Border colors — tiled. */
	case SWM_S_COLOR_FOCUS:
		set_border_color(SWM_BC_FOCUS, r, g, b);
		break;
	case SWM_S_COLOR_FOCUS_MAXIMIZED:
		set_border_color(SWM_BC_FOCUS_MAX, r, g, b);
		break;
	case SWM_S_COLOR_UNFOCUS:
		set_border_color(SWM_BC_UNFOCUS, r, g, b);
		break;
	case SWM_S_COLOR_UNFOCUS_MAXIMIZED:
		set_border_color(SWM_BC_UNFOCUS_MAX, r, g, b);
		break;
	case SWM_S_COLOR_URGENT:
		set_border_color(SWM_BC_URGENT, r, g, b);
		break;
	case SWM_S_COLOR_URGENT_MAXIMIZED:
		set_border_color(SWM_BC_URGENT_MAX, r, g, b);
		break;
	/* Border colors — free (floating). */
	case SWM_S_COLOR_FOCUS_FREE:
		set_border_color(SWM_BC_FOCUS_FREE, r, g, b);
		break;
	case SWM_S_COLOR_FOCUS_MAXIMIZED_FREE:
		set_border_color(SWM_BC_FOCUS_MAX_FREE, r, g, b);
		break;
	case SWM_S_COLOR_UNFOCUS_FREE:
		set_border_color(SWM_BC_UNFOCUS_FREE, r, g, b);
		break;
	case SWM_S_COLOR_UNFOCUS_MAXIMIZED_FREE:
		set_border_color(SWM_BC_UNFOCUS_MAX_FREE, r, g, b);
		break;
	case SWM_S_COLOR_URGENT_FREE:
		set_border_color(SWM_BC_URGENT_FREE, r, g, b);
		break;
	case SWM_S_COLOR_URGENT_MAXIMIZED_FREE:
		set_border_color(SWM_BC_URGENT_MAX_FREE, r, g, b);
		break;
	/* Bar colors — uint8_t, not floats. */
	case SWM_S_COLOR_BAR:
		bar_bg_r = r;
		bar_bg_g = g;
		bar_bg_b = b;
		break;
	case SWM_S_COLOR_BAR_FONT:
		bar_fg_r = r;
		bar_fg_g = g;
		bar_fg_b = b;
		break;
	case SWM_S_COLOR_BAR_BORDER:
		bar_border_r = r;
		bar_border_g = g;
		bar_border_b = b;
		break;
	case SWM_S_COLOR_BAR_BORDER_UNFOCUS:
		bar_border_unfocus_r = r;
		bar_border_unfocus_g = g;
		bar_border_unfocus_b = b;
		break;
	case SWM_S_COLOR_BAR_SELECTED:
		bar_bg_sel_r = r;
		bar_bg_sel_g = g;
		bar_bg_sel_b = b;
		break;
	case SWM_S_COLOR_BAR_FONT_SELECTED:
		bar_fg_sel_r = r;
		bar_fg_sel_g = g;
		bar_fg_sel_b = b;
		break;
	case SWM_S_COLOR_BAR_UNFOCUS:
		bar_bg_unfocus_r = r;
		bar_bg_unfocus_g = g;
		bar_bg_unfocus_b = b;
		break;
	case SWM_S_COLOR_BAR_FREE:
		bar_bg_free_r = r;
		bar_bg_free_g = g;
		bar_bg_free_b = b;
		break;
	case SWM_S_COLOR_BAR_BORDER_FREE:
		bar_border_free_r = r;
		bar_border_free_g = g;
		bar_border_free_b = b;
		break;
	case SWM_S_COLOR_BAR_FONT_UNFOCUS:
		bar_fg_unfocus_r = r;
		bar_fg_unfocus_g = g;
		bar_fg_unfocus_b = b;
		break;
	case SWM_S_COLOR_BAR_FONT_FREE:
		bar_fg_free_r = r;
		bar_fg_free_g = g;
		bar_fg_free_b = b;
		break;
	default:
		break;
	}
}

int
setconfcolor(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	uint8_t	r, g, b;

	(void)selector;	/* single-screen backend; no per-screen colors */

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if (parse_hex_color(value, &r, &g, &b)) {
		ALLOCSTR(emsg, "invalid color: %s", value);
		return (1);
	}

	apply_color(flags, r, g, b);
	return (0);
}

/*
 * setconfcolorlist: config options that accept a comma-separated list of
 * colors (one per workspace, used for the bar's workspace indicator).
 * This backend does not yet render per-workspace bar segments, so only
 * the first color in the list is applied, matching the single-color
 * behavior of setconfcolor() for the slots that are wired up.
 */
int
setconfcolorlist(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	uint8_t	 r, g, b;
	char	*str, *sp, *tok;

	(void)selector;

	if (asopcheck(asop, SWM_ASOP_BASIC | SWM_ASOP_ADD, emsg))
		return (1);

	if ((sp = str = strdup(value)) == NULL)
		err(1, "setconfcolorlist: strdup");

	tok = strsep(&sp, SWM_CONF_DELIMLIST);
	while (tok != NULL) {
		while (isblank((unsigned char)*tok))
			tok++;
		if (*tok != '\0')
			break;
		tok = strsep(&sp, SWM_CONF_DELIMLIST);
	}

	if (tok == NULL || parse_hex_color(tok, &r, &g, &b)) {
		ALLOCSTR(emsg, "invalid color: %s", value);
		free(str);
		return (1);
	}
	free(str);

	apply_color(flags, r, g, b);
	return (0);
}

/* --- Session config ------------------------------------------------------ */

/*
 * Parse a size value: plain bytes or with a binary K/M/G suffix.
 * Returns 0 on success, -1 on malformed input or overflow.
 */
static int
parse_size(const char *s, uint64_t *out)
{
	char		*end;
	uint64_t	 v, mult;

	/*
	 * strtoull negates a leading minus without setting errno;
	 * "-1" would parse as an astronomically large cap — no limit
	 * at all, on the key whose purpose is the limit.
	 */
	if (!isdigit((unsigned char)s[0]))
		return (-1);
	errno = 0;
	v = strtoull(s, &end, 10);
	if (errno != 0 || end == s)
		return (-1);
	mult = 1;
	switch (*end) {
	case '\0':
		break;
	case 'k': case 'K':
		mult = 1024ULL;
		end++;
		break;
	case 'm': case 'M':
		mult = 1024ULL * 1024;
		end++;
		break;
	case 'g': case 'G':
		mult = 1024ULL * 1024 * 1024;
		end++;
		break;
	default:
		return (-1);
	}
	if (*end != '\0')
		return (-1);
	if (v != 0 && v > UINT64_MAX / mult)
		return (-1);
	*out = v * mult;
	return (0);
}

/*
 * Parse a session mount specification: "src dst rw" or "src dst ro".
 * Returns 0 on success, 1 on error.
 */
static int
parse_session_mount(struct swm_session *ss, const char *value, char **emsg)
{
	char	*str, *src, *dst, *mode;

	if (ss->nmounts >= SWM_SESSION_MOUNTS_MAX) {
		ALLOCSTR(emsg, "mount limit reached (%d)",
		    SWM_SESSION_MOUNTS_MAX);
		return (1);
	}

	str = strdup(value);
	if (str == NULL)
		err(1, "parse_session_mount: strdup");

	src = str;
	dst = strchr(src, ' ');
	if (dst == NULL) {
		ALLOCSTR(emsg, "mount requires: src dst [ro|rw]");
		free(str);
		return (1);
	}
	*dst++ = '\0';

	if (*src == '\0') {
		ALLOCSTR(emsg, "mount requires non-empty source path");
		free(str);
		return (1);
	}

	dst += strspn(dst, " \t");

	if (*dst == '\0') {
		ALLOCSTR(emsg, "mount requires: src dst [ro|rw]");
		free(str);
		return (1);
	}

	mode = strchr(dst, ' ');
	if (mode != NULL) {
		*mode++ = '\0';
		mode += strspn(mode, " \t");
	}

	ss->mounts[ss->nmounts].src = expand_tilde(src);
	ss->mounts[ss->nmounts].dst = strdup(dst);
	if (ss->mounts[ss->nmounts].dst == NULL)
		err(1, "parse_session_mount: strdup dst");

	if (mode != NULL && strcasecmp(mode, "rw") == 0)
		ss->mounts[ss->nmounts].flags = SWM_MOUNT_RW;
	else
		ss->mounts[ss->nmounts].flags = SWM_MOUNT_RO;

	ss->nmounts++;
	free(str);
	return (0);
}

/*
 * setconfsession: handler for session_* config directives.
 *
 * Syntax: session_<field>[name] = value
 *
 * The [bracket] selector carries the session name.  The flags arg
 * (from configopt[].flags) identifies which field to set.
 */
int
setconfsession(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	extern struct swm_ctx	*ctx;
	struct swm_session	*ss;
	uint8_t			 r, g, b;
	int			 i;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if (selector == NULL || selector[0] == '\0') {
		ALLOCSTR(emsg, "session option requires [name] selector");
		return (1);
	}
	/*
	 * The host is a routing target, not a session: it has no daemon,
	 * no isolation, no caps.  A session_* key on the reserved name
	 * would try to make it one, so it is refused where the name is.
	 */
	if (strcasecmp(selector, SWM_SESSION_HOST_NAME) == 0) {
		ALLOCSTR(emsg, "'%s' is reserved for the host and takes "
		    "no session options", SWM_SESSION_HOST_NAME);
		return (1);
	}

	if (value == NULL || value[0] == '\0') {
		ALLOCSTR(emsg, "missing value");
		return (1);
	}

	if (ctx == NULL)
		return (0);

	for (i = 0; i < ctx->num_screens; i++) {
		ss = session_find_or_create(&ctx->screens[i], selector, emsg);
		if (ss == NULL)
			return (1);

		/* Any session_* key makes the session real; a session
		 * named only by workspace_session stays undefined and
		 * is rejected at launch. */
		ss->defined = 1;

		switch (flags) {
		case SWM_S_SESSION_ISOLATION:
			if (strcasecmp(value, "none") == 0)
				ss->isolation = SWM_SESSION_NONE;
			else if (strcasecmp(value, "container") == 0)
				ss->isolation = SWM_SESSION_CONTAINER;
			else if (strcasecmp(value, "vm") == 0)
				ss->isolation = SWM_SESSION_VM;
			else {
				ALLOCSTR(emsg,
				    "invalid isolation: %s "
				    "(none|container|vm)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_COLOR:
			if (parse_hex_color(value, &r, &g, &b)) {
				ALLOCSTR(emsg, "invalid color: %s", value);
				return (1);
			}
			ss->color = 0xff000000 |
			    ((uint32_t)r << 16) |
			    ((uint32_t)g << 8) |
			    (uint32_t)b;
			break;
		case SWM_S_SESSION_CLIPBOARD:
			if (strcasecmp(value, "allow") == 0)
				ss->clipboard = SWM_CLIP_ALLOW;
			else if (strcasecmp(value, "deny") == 0)
				ss->clipboard = SWM_CLIP_DENY;
			else if (strcasecmp(value, "prompt") == 0)
				ss->clipboard = SWM_CLIP_PROMPT;
			else {
				ALLOCSTR(emsg,
				    "invalid clipboard: %s (allow|deny|prompt)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_NET:
			if (strcasecmp(value, "none") == 0)
				ss->net = SWM_SESSION_NET_NONE;
			else if (strcasecmp(value, "loopback") == 0)
				ss->net = SWM_SESSION_NET_LOOPBACK;
			else if (strcasecmp(value, "host") == 0)
				ss->net = SWM_SESSION_NET_HOST;
			else if (strcasecmp(value, "nat") == 0)
				ss->net = SWM_SESSION_NET_NAT;
			else {
				ALLOCSTR(emsg,
				    "invalid net: %s (none|loopback|host|nat)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_ROOTFS:
			free(ss->rootfs);
			ss->rootfs = expand_tilde(value);
			break;
		case SWM_S_SESSION_IMAGE:
			free(ss->image);
			ss->image = expand_tilde(value);
			break;
		case SWM_S_SESSION_HOME:
			free(ss->home);
			ss->home = expand_tilde(value);
			break;
		case SWM_S_SESSION_DAEMON:
			free(ss->daemon_path);
			ss->daemon_path = expand_tilde(value);
			break;
		case SWM_S_SESSION_KERNEL:
			free(ss->kernel);
			ss->kernel = expand_tilde(value);
			break;
		case SWM_S_SESSION_INITRD:
			free(ss->initrd);
			ss->initrd = expand_tilde(value);
			break;
		case SWM_S_SESSION_DISK:
			free(ss->disk);
			ss->disk = expand_tilde(value);
			break;
		case SWM_S_SESSION_GPU:
			ss->gpu = (atoi(value) != 0);
			break;
		case SWM_S_SESSION_SHARE:
			ss->share = (atoi(value) != 0);
			break;
		case SWM_S_SESSION_CLASS:
			if (strcasecmp(value, "none") == 0)
				ss->sclass = SWM_SESSION_CLASS_NONE;
			else if (strcasecmp(value, "template") == 0)
				ss->sclass = SWM_SESSION_CLASS_TEMPLATE;
			else {
				ALLOCSTR(emsg,
				    "invalid class: %s (none|template; "
				    "pet, disposable, native not yet)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_RESUME:
			ss->resume = (atoi(value) != 0);
			break;
		case SWM_S_SESSION_ENV:
			if (ss->nenvp >= SWM_SESSION_ENV_MAX) {
				ALLOCSTR(emsg,
				    "too many env vars (max %d)",
				    SWM_SESSION_ENV_MAX);
				return (1);
			}
			if (strchr(value, '=') == NULL) {
				ALLOCSTR(emsg,
				    "env var must be KEY=VALUE: %s", value);
				return (1);
			}
			/*
			 * Reject loader injection vectors at parse time.
			 * These would load into scrotwmd's own process
			 * via execve() and could bypass isolation.
			 */
			if (strncmp(value, "LD_", 3) == 0) {
				ALLOCSTR(emsg,
				    "LD_* env vars rejected: %s", value);
				return (1);
			}
			ss->envp[ss->nenvp] = strdup(value);
			if (ss->envp[ss->nenvp] == NULL)
				err(1, "setconfsession: strdup env");
			ss->nenvp++;
			break;
		case SWM_S_SESSION_MOUNT:
			if (parse_session_mount(ss, value, emsg))
				return (1);
			break;
		case SWM_S_SESSION_RAM:
			if (parse_size(value, &ss->vm_ram)) {
				ALLOCSTR(emsg,
				    "invalid session_ram: %s (bytes or K/M/G)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_MEM_MAX:
			if (parse_size(value, &ss->cg_mem_max)) {
				ALLOCSTR(emsg,
				    "invalid size: %s (bytes or K/M/G)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_MEM_HIGH:
			if (parse_size(value, &ss->cg_mem_high)) {
				ALLOCSTR(emsg,
				    "invalid size: %s (bytes or K/M/G)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_SWAP_MAX:
			if (parse_size(value, &ss->cg_swap_max)) {
				ALLOCSTR(emsg,
				    "invalid size: %s (bytes or K/M/G)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_PIDS_MAX: {
			char		*end;
			unsigned long	 v;

			errno = 0;
			v = strtoul(value, &end, 10);
			if (!isdigit((unsigned char)value[0]) ||
			    errno != 0 || end == value || *end != '\0' ||
			    v == 0 || v > UINT32_MAX) {
				ALLOCSTR(emsg, "invalid pids limit: %s",
				    value);
				return (1);
			}
			ss->cg_pids_max = (uint32_t)v;
			break;
		}
		case SWM_S_SESSION_CPU_WEIGHT: {
			char		*end;
			unsigned long	 v;

			/*
			 * cgroup v2 cpu.weight range; the authoritative
			 * check re-runs in session_config_validate at
			 * launch.
			 */
			errno = 0;
			v = strtoul(value, &end, 10);
			if (!isdigit((unsigned char)value[0]) ||
			    errno != 0 || end == value || *end != '\0' ||
			    v == 0 || v > 10000) {
				ALLOCSTR(emsg,
				    "invalid cpu weight: %s (1-10000)",
				    value);
				return (1);
			}
			ss->cg_cpu_weight = (uint32_t)v;
			break;
		}
		case SWM_S_SESSION_CPU_MAX: {
			char		*end;
			unsigned long	 v;

			/*
			 * Percent of one CPU: 100 = one full core.
			 * The authoritative check re-runs in
			 * session_config_validate at launch.
			 */
			errno = 0;
			v = strtoul(value, &end, 10);
			if (!isdigit((unsigned char)value[0]) ||
			    errno != 0 || end == value || *end != '\0' ||
			    v == 0 || v > 10000) {
				ALLOCSTR(emsg,
				    "invalid cpu max: %s (1-10000 %%)",
				    value);
				return (1);
			}
			ss->cg_cpu_max = (uint32_t)v;
			break;
		}
		case SWM_S_SESSION_UID: {
			char		*end;
			unsigned long	 v;

			/*
			 * The identity configured for this session, said
			 * not derived; the run_uid flip that makes a
			 * container run as it lands with the share.  Floor
			 * and ceiling here -- (uid_t)-1 is the no-user id
			 * every downstream reader refuses; the monitor
			 * re-checks it authoritatively (unique, absent from
			 * passwd).
			 */
			errno = 0;
			v = strtoul(value, &end, 10);
			if (!isdigit((unsigned char)value[0]) ||
			    errno != 0 || end == value || *end != '\0' ||
			    v < SESSION_UID_FLOOR || v >= UINT32_MAX) {
				ALLOCSTR(emsg, "invalid session_uid: %s "
				    "(a number from %u to %u)", value,
				    SESSION_UID_FLOOR, (unsigned)(UINT32_MAX - 1));
				return (1);
			}
			ss->uid = (uint32_t)v;
			break;
		}
		default:
			ALLOCSTR(emsg, "unknown session field");
			return (1);
		}
	}

	return (0);
}

/* --- Manual regions ------------------------------------------------------ */

/*
 * region = screen[N]:WxH+X+Y — carve an output into tiling regions,
 * spectrwm syntax.  screen[1] is the first output.  Specs are stored
 * at config time and consumed when the output appears.  The optional
 * spectrwm rotation suffix is X11 RandR-only and ignored with a
 * warning.
 */
static struct region_spec	region_specs[REGION_SPEC_MAX];
static int			region_spec_count;

int
region_specs_for_screen(int screen, const struct region_spec **out)
{
	/*
	 * Static result buffer: called once per output from the
	 * single-threaded event loop; the result is consumed before
	 * the next call.
	 */
	static struct region_spec	matches[REGION_SPEC_MAX];
	int				i, n;

	n = 0;
	for (i = 0; i < region_spec_count; i++) {
		if (region_specs[i].screen == screen)
			matches[n++] = region_specs[i];
	}
	*out = matches;
	return (n);
}

int
setconfregion(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	unsigned int	x, y, w, h;
	int		sidx;
	char		rot[9];

	(void)selector;
	(void)flags;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if (sscanf(value, "screen[%d]:%ux%u+%u+%u,%8s",
	    &sidx, &w, &h, &x, &y, rot) == 6) {
		warnx("region: rotation '%s' is X11-only, ignored", rot);
	} else if (sscanf(value, "screen[%d]:%ux%u+%u+%u",
	    &sidx, &w, &h, &x, &y) != 5) {
		ALLOCSTR(emsg, "invalid region spec: %s", value);
		return (1);
	}

	if (sidx < 1 || w == 0 || h == 0) {
		ALLOCSTR(emsg, "invalid region geometry: %s", value);
		return (1);
	}

	if (region_spec_count >= REGION_SPEC_MAX) {
		ALLOCSTR(emsg, "too many regions (max %d)",
		    REGION_SPEC_MAX);
		return (1);
	}

	region_specs[region_spec_count].screen = sidx - 1;
	region_specs[region_spec_count].x = x;
	region_specs[region_spec_count].y = y;
	region_specs[region_spec_count].w = w;
	region_specs[region_spec_count].h = h;
	region_spec_count++;

	return (0);
}
