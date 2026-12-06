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
 * Unit tests for libswm.
 *
 * Tests the platform-agnostic library code: config parsing, keybind
 * management, window predicates, layout geometry, quirk matching,
 * and workspace operations.
 *
 * Build: cc -Wall -Wextra -Werror -I../libswm -o test_libswm \
 *            test_libswm.c ../libswm/libswm.a
 * Run:   ./test_libswm
 */

#include <sys/stat.h>
#include <sys/wait.h>

#include "lib/libswm/swm.h"
#include "lib/libswm/swm_internal.h"
#include "tally.h"
#include "lib/libsession/net_dhcp.h"	/* NET_DHCP_NTP_MAX */

#include <arpa/inet.h>

#include <assert.h>
#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <poll.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

/* --- Minimal test framework ----------------------------------------------- */

/* A case: its test run, and passed when no assert in it failed. */
#define TEST(name)							\
	static void test_##name(void);					\
	static void run_##name(void) {					\
		int	fails0 = tally_failed();			\
		test_##name();						\
		if (tally_failed() == fails0)				\
			tally_pass("%s", #name);			\
	}								\
	static void test_##name(void)

#define ASSERT(cond) do {						\
	if (!(cond)) {							\
		tally_fail("%s:%d: %s", __FILE__, __LINE__, #cond);	\
		return;							\
	}								\
} while (0)

#define ASSERT_EQ(a, b) do {						\
	long _a = (long)(a), _b = (long)(b);				\
	if (_a != _b) {							\
		tally_fail("%s:%d: %s == %ld, expected %ld", __FILE__,	\
		    __LINE__, #a, _a, _b);				\
		return;							\
	}								\
} while (0)

#define ASSERT_STR_EQ(a, b) do {					\
	const char *_a = (a), *_b = (b);				\
	if (_a == NULL || _b == NULL || strcmp(_a, _b) != 0) {		\
		tally_fail("%s:%d: \"%s\" != \"%s\"", __FILE__,	\
		    __LINE__, _a ? _a : "(null)", _b ? _b : "(null)");	\
		return;							\
	}								\
} while (0)

/* --- Extern declarations for config globals (defined in libswm/swm.c) ----- */




/* --- Test scaffolding ----------------------------------------------------- */

/*
 * Many win predicates dereference ws->cur_layout, ws->s->r, etc.
 * Set up a minimal environment that won't segfault.
 */

static struct swm_screen	test_screen;
static struct swm_region	test_region;
static struct swm_workspace	test_ws;
static struct swm_layout	test_layout;

static void
init_test_env(void)
{
	memset(&test_screen, 0, sizeof(test_screen));
	memset(&test_region, 0, sizeof(test_region));
	memset(&test_ws, 0, sizeof(test_ws));
	memset(&test_layout, 0, sizeof(test_layout));

	/* Wire up: screen -> region -> workspace. */
	test_region.s = &test_screen;
	test_region.ws = &test_ws;
	test_region.g = (struct swm_geometry){0, 0, 1920, 1080, 0};
	test_region.g_usable = test_region.g;

	test_ws.s = &test_screen;
	test_ws.r = &test_region;
	test_ws.cur_layout = &test_layout;
	TAILQ_INIT(&test_ws.winlist);

	test_screen.r = &test_region;
	test_screen.r_focus = &test_region;
	test_screen.focus = NULL;
	TAILQ_INIT(&test_screen.rl);
	TAILQ_INIT(&test_screen.orl);
	TAILQ_INIT(&test_screen.fl);
	TAILQ_INIT(&test_screen.managed);
	TAILQ_INIT(&test_screen.iconified);
	TAILQ_INIT(&test_screen.priority);
	RB_INIT(&test_screen.workspaces);
	TAILQ_INIT(&test_screen.sessions);
}

static void
init_test_win(struct swm_win *w)
{
	memset(w, 0, sizeof(*w));
	w->ws = &test_ws;
	w->s = &test_screen;
	w->main = w;	/* self-referential: group leader */
	w->mapped = true;
}

/* --- swm_init / swm_shutdown tests ---------------------------------------- */

TEST(swm_init_returns_context)
{
	struct swm_ctx	*c;

	c = swm_init();
	ASSERT(c != NULL);
	swm_shutdown(c);
}

TEST(swm_init_installs_default_keybindings)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;
	int			 count = 0;

	c = swm_init();
	RB_FOREACH(bp, swm_binding_tree, &bindings)
		count++;
	ASSERT(count > 0);
	swm_shutdown(c);
}

/*
 * scrotwmctl's clients and their revocation have keys of their own, the
 * compositor's: a session never has them.
 */
TEST(ctl_keys_bound)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;

	c = swm_init();
	bp = binding_lookup(SWM_MOD_1 | SWM_MOD_SHIFT, KEYBIND, SWM_XK_u);
	ASSERT(bp != NULL && bp->action == FN_CTL_CLIENTS);
	bp = binding_lookup(SWM_MOD_1 | SWM_MOD_SHIFT, KEYBIND, SWM_XK_f);
	ASSERT(bp != NULL && bp->action == FN_CTL_REVOKE);
	ASSERT(binding_action_is_structural(FN_CTL_CLIENTS) == 1);
	ASSERT(binding_action_is_structural(FN_CTL_REVOKE) == 1);
	swm_shutdown(c);
}

/*
 * Every action has its line: F1's and scrotwmos.conf(5)'s, at most
 * SWM_ACTION_DESC_MAX, a sentence ending in a full stop, no "--".
 */
TEST(every_action_has_its_line)
{
	int	i;

	for (i = 0; i < FN_INVALID; i++) {
		if (actions[i].name[0] == '\0')
			continue;	/* an id the table leaves unnamed */
		ASSERT(actions[i].desc != NULL);
		ASSERT(strlen(actions[i].desc) <= SWM_ACTION_DESC_MAX);
		ASSERT(actions[i].desc[strlen(actions[i].desc) - 1] == '.');
		ASSERT(strstr(actions[i].desc, "--") == NULL);
	}
}

/*
 * Each default binding's chord (binding_chord, F1's) parses back to the
 * same binding: its modifiers, its kind and its key or button.
 */
TEST(every_default_chord_parses_back)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;
	enum swm_binding_type	 type;
	uint32_t		 val, flags;
	uint16_t		 mod;
	char			 chord[128], *emsg = NULL;
	int			 n = 0;

	c = swm_init();
	RB_FOREACH(bp, swm_binding_tree, &bindings) {
		ASSERT(binding_chord(bp, chord, sizeof(chord)) == 0);
		ASSERT(parsebinding(chord, &mod, &type, &val, &flags,
		    &emsg) == 0);
		ASSERT_EQ(mod, bp->mod);
		ASSERT_EQ(type, bp->type);
		ASSERT_EQ(val, bp->value);
		n++;
	}
	ASSERT(n > 0);
	swm_shutdown(c);
}

TEST(swm_init_installs_default_quirks)
{
	struct swm_ctx		*c;
	struct swm_quirk	*qp;
	int			 count = 0;

	c = swm_init();
	TAILQ_FOREACH(qp, &quirks, entry)
		count++;
	ASSERT(count > 0);
	swm_shutdown(c);
}

TEST(swm_shutdown_frees_cleanly)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;
	struct swm_quirk	*qp;

	c = swm_init();
	swm_shutdown(c);

	bp = RB_ROOT(&bindings);
	ASSERT(bp == NULL);
	qp = TAILQ_FIRST(&quirks);
	ASSERT(qp == NULL);
}

TEST(swm_init_double_init_shutdown)
{
	struct swm_ctx	*c1, *c2;

	c1 = swm_init();
	ASSERT(c1 != NULL);
	swm_shutdown(c1);

	/* Second init after shutdown must work. */
	c2 = swm_init();
	ASSERT(c2 != NULL);
	swm_shutdown(c2);
}

/* --- swm_reload_config tests ---------------------------------------------- */

TEST(reload_clears_and_reinstalls_defaults)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;
	int			 before = 0, after = 0;

	c = swm_init();

	RB_FOREACH(bp, swm_binding_tree, &bindings)
		before++;

	swm_reload_config(c, NULL);

	RB_FOREACH(bp, swm_binding_tree, &bindings)
		after++;

	ASSERT_EQ(before, after);
	swm_shutdown(c);
}

TEST(reload_restores_default_quirks)
{
	struct swm_ctx		*c;
	struct swm_quirk	*qp;
	int			 before = 0, after = 0;

	c = swm_init();

	TAILQ_FOREACH(qp, &quirks, entry)
		before++;

	swm_reload_config(c, NULL);

	TAILQ_FOREACH(qp, &quirks, entry)
		after++;

	ASSERT_EQ(before, after);
	swm_shutdown(c);
}

/* --- Config parse errors --------------------------------------------------- */

/*
 * A configuration that did not parse must be distinguishable from one
 * that did, and from one that is not there at all: the compositor
 * refuses to start on the first, starts on defaults for the last.  The
 * parse stops at the first bad line — this is a configuration, not a
 * program being compiled, and the operator fixes the line the message
 * names and runs it again.
 */
static char *
conf_tmp(char *path, size_t len, const char *body)
{
	int	 fd;
	FILE	*f;

	(void)snprintf(path, len, "/tmp/swmconf.XXXXXX");
	fd = mkstemp(path);
	if (fd < 0)
		err(1, "mkstemp");
	f = fdopen(fd, "w");
	if (f == NULL)
		err(1, "fdopen");
	fputs(body, f);
	if (fclose(f) != 0)
		err(1, "write %s", path);
	return (path);
}

static int
conf_parse(const char *body)
{
	char	 path[64];
	FILE	*f;
	int	 rv;

	conf_tmp(path, sizeof(path), body);
	f = fopen(path, "r");
	if (f == NULL)
		err(1, "fopen %s", path);
	rv = conf_load_fp(f, path);	/* closes f */
	unlink(path);
	return (rv);
}

TEST(conf_clean_file_parses)
{
	struct swm_ctx	*c = swm_init();

	ASSERT_EQ(conf_parse("bar_enabled = 0\nborder_width = 2\n"), 0);
	swm_shutdown(c);
}

TEST(conf_unknown_option_stops_the_parse)
{
	struct swm_ctx	*c = swm_init();

	ASSERT_EQ(conf_parse("bogus_key = 1\n"), -1);
	swm_shutdown(c);
}

TEST(conf_missing_equals_stops_the_parse)
{
	struct swm_ctx	*c = swm_init();

	ASSERT_EQ(conf_parse("bar_enabled 0\n"), -1);
	swm_shutdown(c);
}

TEST(conf_unterminated_selector_stops_the_parse)
{
	struct swm_ctx	*c = swm_init();

	ASSERT_EQ(conf_parse("program[term = foot\n"), -1);
	swm_shutdown(c);
}

TEST(conf_leading_equals_stops_the_parse)
{
	struct swm_ctx	*c = swm_init();

	/* The empty-first-token branch: a line with no option name. */
	ASSERT_EQ(conf_parse("= 1\n"), -1);
	swm_shutdown(c);
}

TEST(conf_refused_value_stops_the_parse)
{
	struct swm_ctx	*c = swm_init();

	/*
	 * A known option whose handler refuses the value.  Not every
	 * handler can: the numeric ones clamp through conf_atoi and
	 * never fail, so this uses one that reports — focus_mode takes
	 * a name from a fixed set.
	 */
	ASSERT_EQ(conf_parse("focus_mode = sideways\n"), -1);
	swm_shutdown(c);
}

TEST(conf_clipboard)
{
	struct swm_ctx	*c = swm_init();


	/* The two selections one by default; a line keeps them apart. */
	ASSERT_EQ(wayland_clipboard_sync, 1);
	ASSERT_EQ(conf_parse("wayland_clipboard_sync = 0\n"), 0);
	ASSERT_EQ(wayland_clipboard_sync, 0);
	swm_shutdown(c);
	c = swm_init();
	ASSERT_EQ(wayland_clipboard_sync, 1);
	/* The clipboard never leaves its session: the old policy is gone. */
	ASSERT_EQ(conf_parse("session_clipboard[work] = allow\n"), -1);
	ASSERT_EQ(conf_parse("session_clipboard = deny\n"), -1);
	swm_shutdown(c);
}

/*
 * wayland_setenv: kept for the children, never put in this process's
 * environment; a child puts it in its own; a reload takes the file anew.
 */
TEST(conf_wayland_setenv)
{
	struct swm_ctx	*c = swm_init();
	pid_t		 pid;
	int		 st;

	(void)unsetenv("SWM_TEST_SCALE");
	ASSERT_EQ(conf_parse("wayland_setenv = SWM_TEST_SCALE=1.5\n"), 0);
	ASSERT_EQ(nspawn_env, 1);
	ASSERT(getenv("SWM_TEST_SCALE") == NULL);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		const char	*v;

		spawn_env_apply();
		v = getenv("SWM_TEST_SCALE");
		_exit(v != NULL && strcmp(v, "1.5") == 0 ? 0 : 1);
	}
	ASSERT_EQ(waitpid(pid, &st, 0), pid);
	ASSERT(WIFEXITED(st) && WEXITSTATUS(st) == 0);
	/* No cap of its own: swm-x11 ignores the keyword, never refuses it. */
	for (st = 0; st < 40; st++)
		ASSERT_EQ(conf_parse("wayland_setenv = SWM_TEST_MANY=1\n"), 0);
	ASSERT_EQ(nspawn_env, 41);
	ASSERT_EQ(conf_parse("wayland_setenv = =1\n"), -1);
	ASSERT_EQ(conf_parse("wayland_setenv = NOEQUALS\n"), -1);
	swm_reload_config(c, NULL);
	ASSERT_EQ(nspawn_env, 0);
	swm_shutdown(c);
}

TEST(conf_stops_at_the_first_bad_line)
{
	struct swm_ctx	*c = swm_init();


	/*
	 * What "stops" means, observed rather than asserted about a
	 * return value: a good line after a bad one does not take
	 * effect, because the parse never reached it.
	 */
	border_width = 7;
	ASSERT_EQ(conf_parse("bogus_key = 1\nborder_width = 3\n"), -1);
	ASSERT_EQ(border_width, 7);

	/* And the same line on its own does take effect. */
	ASSERT_EQ(conf_parse("border_width = 3\n"), 0);
	ASSERT_EQ(border_width, 3);
	swm_shutdown(c);
}

TEST(conf_blank_and_comment_lines_are_not_errors)
{
	struct swm_ctx	*c = swm_init();

	ASSERT_EQ(conf_parse("\n# a comment\n\n   \nbar_enabled = 0\n"), 0);
	swm_shutdown(c);
}

TEST(conf_absent_file_is_not_a_broken_file)
{
	struct swm_ctx	*c = swm_init();

	/*
	 * 1 for could not open, -1 for opened and did not parse.  A
	 * missing configuration is not a broken one — the defaults are
	 * correct — and only the second stops a start.
	 */
	ASSERT_EQ(conf_load("/nonexistent/swm/conf"), 1);
	swm_shutdown(c);
}

/* --- The keys the root monitor reads before the fork ------------------ */

TEST(conf_dom0_net_values)
{
	struct swm_ctx	*c = swm_init();

	ASSERT_EQ(dom0_net, DOM0_NET_NONE);	/* the default */
	ASSERT_EQ(conf_parse("dom0_net = dhcp\n"), 0);
	ASSERT_EQ(dom0_net, DOM0_NET_DHCP);
	ASSERT_EQ(conf_parse("dom0_net = none\n"), 0);
	ASSERT_EQ(dom0_net, DOM0_NET_NONE);
	/* The installer's own line (installer/appliance.c). */
	ASSERT_EQ(conf_parse("dom0_net\t\t= dhcp\n"), 0);
	ASSERT_EQ(dom0_net, DOM0_NET_DHCP);
	ASSERT_EQ(conf_parse("dom0_net = static\n"), -1);
	ASSERT_EQ(conf_parse("dom0_net[x] = dhcp\n"), -1);
	/* The monitor's net_dns: taken by the full parse, no selector. */
	ASSERT_EQ(conf_parse("net_dns = 9.9.9.9\n"), 0);
	ASSERT_EQ(conf_parse("net_dns[x] = 9.9.9.9\n"), -1);
	/* net_ntp too; its list is the monitor's to judge. */
	ASSERT_EQ(conf_parse("net_ntp = 192.0.2.1,192.0.2.2\n"), 0);
	ASSERT_EQ(conf_parse("net_ntp[x] = 192.0.2.1\n"), -1);
	ASSERT_EQ(conf_parse("net_uplink[x] = eth0\n"), -1);
	/* The key it replaced is an error, not ignored. */
	ASSERT_EQ(conf_parse("dhcp = 1\n"), -1);
	ASSERT_EQ(conf_parse("dhcp = 0\n"), -1);
	swm_shutdown(c);
}

/* A row of the table below that does not hold: said, and the test fails. */
#define ROW_FAILS(what, i, body) do {					\
	tally_fail("%s, row %zu: %s", (what), (i), (body));		\
	return;								\
} while (0)

/*
 * PID 1's early decision (dom0_net_early) beside the full parse, on one
 * table.  Both read the file with one lexer (conf_lex), so they split it
 * into the same lines.  Where the full parse takes the file, the early
 * read decides the same network.  Where the full parse refuses it for
 * dom0_net or dhcp, the early read is fatal: PID 1 powers off before the
 * fork.  Where the full parse alone refuses it -- another key, or a bad
 * value before a good one, which the full parse stops at -- the
 * compositor exits PRIVSEP_EXIT_CONFIG and PID 1 powers off then (early
 * 0 here, marked).
 */
TEST(conf_early_agrees_with_the_full_parse)
{
	static const struct {
		const char	*body;
		int		 fatal, dhcp, full;
	} t[] = {
		{ "", 0, 0, 0 },
		{ "dom0_net = dhcp\n", 0, 1, 0 },
		{ "dom0_net\t\t= dhcp\n", 0, 1, 0 },
		{ "dom0_net=dhcp\n", 0, 1, 0 },
		{ "DOM0_NET = dhcp\n", 0, 1, 0 },
		{ "  dom0_net\t=\tdhcp   \n", 0, 1, 0 },
		{ "dom0_net = none\n", 0, 0, 0 },
		{ "dom0_net = dhcp\ndom0_net = none\n", 0, 0, 0 },
		{ "dom0_net = none\ndom0_net = dhcp\n", 0, 1, 0 },
		{ "# dom0_net = dhcp\n", 0, 0, 0 },
		{ "dom0_net = \\\ndhcp\n", 0, 1, 0 },
		/* spectrwm's comments: the '\' is the comment's, no join. */
		{ "# a note \\\ndom0_net = dhcp\n", 0, 1, 0 },
		{ "bar_enabled = 0 \\\n dom0_net = dhcp\n", 0, 0, 0 },
		{ "dom0_net = DHCP\n", 1, 0, -1 },
		{ "dom0_net = dhcp # x\n", 0, 1, 0 },
		{ "dom0_net = dh\\#cp\n", 1, 0, -1 },
		{ "dom0_net = abcdefghijklmno\n", 1, 0, -1 },	/* 16: bad */
		{ "dom0_net = abcdefghijklmnop\n", 1, 0, -1 },	/* 17: long */
		{ "dom0_net = abcdefghijklmnop\ndom0_net = dhcp\n", 1, 0, -1 },
		{ "dom0_net = dhcp\ndom0_net = abcdefghijklmnop\n", 1, 0, -1 },
		{ "dom0_net = \n", 1, 0, -1 },
		{ "dom0_net += dhcp\n", 1, 0, -1 },
		{ "dom0_net[x] = dhcp\n", 1, 0, -1 },
		{ "dom0_net dhcp\n", 1, 0, -1 },
		{ "dhcp = 1\n", 1, 0, -1 },
		{ "DHCP = 1\n", 1, 0, -1 },
		{ "dhcp = 0\n", 1, 0, -1 },
		{ "dhcp += 1\n", 1, 0, -1 },
		{ "dhcp[x] = 1\n", 1, 0, -1 },
		{ "dhcp 1\n", 1, 0, -1 },
		{ "dhcp = abcdefghijklmnopqrstuvwxyz\n", 1, 0, -1 },
		{ "dhcp = 1\ndom0_net = none\n", 1, 0, -1 },
		{ "# dhcp = 1\n", 0, 0, 0 },
		/* The full parse alone refuses these (PRIVSEP_EXIT_CONFIG). */
		{ "dom0_net = static\ndom0_net = dhcp\n", 0, 1, -1 },
		{ "dhcpx = 1\n", 0, 0, -1 },
		{ "dom0_netx = dhcp\n", 0, 0, -1 },
	};
	struct swm_ctx		*c = swm_init();
	struct dom0_net_early	 d;
	char			 path[64];
	size_t			 i;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		conf_tmp(path, sizeof(path), t[i].body);
		dom0_net_early(path, &d);
		unlink(path);
		if ((d.fatal != NULL) != t[i].fatal || d.dhcp != t[i].dhcp)
			ROW_FAILS("early", i, t[i].body);
		dom0_net = -1;
		if (conf_parse(t[i].body) != t[i].full)
			ROW_FAILS("full", i, t[i].body);
		/* Parsed: the network the early read decided, or none. */
		if (t[i].full == 0 && (dom0_net == DOM0_NET_DHCP) != t[i].dhcp)
			ROW_FAILS("network", i, t[i].body);
	}
	swm_shutdown(c);
}

/*
 * A boolean key early (conf_early_bool) beside the full parse, which
 * turns allow_hotplug on only for conf_atoi's non-zero: the same value is
 * on in both, or off in both; a line both refuse (full -1) is off early.
 */
TEST(conf_early_bool_agrees_with_the_full_parse)
{
	static const struct {
		const char	*body;
		int		 on, full;
	} t[] = {
		{ "allow_hotplug = 1\n", 1, 0 },
		{ "allow_hotplug = 2\n", 1, 0 },
		{ "allow_hotplug = -1\n", 1, 0 },
		{ "ALLOW_HOTPLUG = 1\n", 1, 0 },
		{ "allow_hotplug = 0\n", 0, 0 },
		{ "allow_hotplug = 1 # on\n", 1, 0 },
		{ "allow_hotplug = 1x\n", 0, 0 },
		{ "allow_hotplug = yes\n", 0, 0 },
		{ "allow_hotplug = 99999999999\n", 0, 0 },
		{ "allow_hotplug[x] = 1\n", 0, -1 },
		{ "allow_hotplug += 1\n", 0, -1 },
		{ "", 0, 0 },
	};
	struct swm_ctx	*c = swm_init();
	char		 path[64];
	size_t		 i;
	int		 on;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		conf_tmp(path, sizeof(path), t[i].body);
		on = conf_early_bool(path, "allow_hotplug");
		unlink(path);
		if (on != t[i].on)
			ROW_FAILS("early", i, t[i].body);
		allow_hotplug = !t[i].on;
		if (conf_parse(t[i].body) != t[i].full)
			ROW_FAILS("full", i, t[i].body);
		if (t[i].full == 0 && t[i].body[0] != '\0' &&
		    allow_hotplug != t[i].on)
			ROW_FAILS("full's value", i, t[i].body);
	}
	swm_shutdown(c);
}

/*
 * The early reader for every key the monitor takes: matched without
 * case, as the full parse matches; a longer key is another; a value too
 * long, or a file that does not lex, is -1 with the value empty; no file
 * is 0; the file read is the one stat'ed.
 */
TEST(conf_early_reads_a_key)
{
	struct stat	st, want;
	char		path[64], v[16];

	conf_tmp(path, sizeof(path), "ALLOW_HOTPLUG = 1\nBoot_Log = 1\n"
	    "NET_UPLINK = eth9\nnet_uplinkx = eth8\n");
	ASSERT_EQ(conf_early(path, "allow_hotplug", v, sizeof(v), NULL), 1);
	ASSERT_STR_EQ(v, "1");
	ASSERT_EQ(conf_early(path, "boot_log", v, sizeof(v), NULL), 1);
	ASSERT_STR_EQ(v, "1");
	memset(&st, 0, sizeof(st));
	ASSERT_EQ(conf_early(path, "net_uplink", v, sizeof(v), &st), 1);
	ASSERT_STR_EQ(v, "eth9");
	ASSERT_EQ(stat(path, &want), 0);
	ASSERT(st.st_dev == want.st_dev && st.st_ino == want.st_ino);
	ASSERT_EQ(conf_early(path, "absent", v, sizeof(v), NULL), 0);
	unlink(path);
	conf_tmp(path, sizeof(path), "net_uplink = abcdefghijklmnopqrstu\n");
	ASSERT_EQ(conf_early(path, "net_uplink", v, sizeof(v), NULL), -1);
	ASSERT_STR_EQ(v, "");
	unlink(path);
	conf_tmp(path, sizeof(path), "net_uplink = eth9\nbar_enabled 0\n");
	ASSERT_EQ(conf_early(path, "net_uplink", v, sizeof(v), NULL), -1);
	ASSERT_STR_EQ(v, "");
	unlink(path);
	ASSERT_EQ(conf_early(path, "net_uplink", v, sizeof(v), NULL), 0);
	ASSERT_EQ(conf_early(NULL, "net_uplink", v, sizeof(v), NULL), 0);
}

/* conf_early_each's callback: each line into buf, "key[sel]=val;". */
static int
early_line(const char *key, const char *sel, const char *val, void *arg)
{
	char	*buf = arg;
	size_t	 n = strlen(buf);

	(void)snprintf(buf + n, 512 - n, "%s[%s]=%s;", key, sel != NULL ? sel :
	    "", val);
	return (strcmp(val, "stop") == 0);
}

/*
 * Every '=' line early (conf_early_each, the sessions' pins): each key
 * with its selector and value, in order, a '+=' not; the callback's
 * nonzero, a file that does not lex or is not there, -1.
 */
TEST(conf_early_each_reads_every_line)
{
	char	path[64], buf[512];

	conf_tmp(path, sizeof(path), "session_image[ab] = /swmdata/images/a\n"
	    "session_uid[vm1] = 500002\nbar_enabled = 1\n"
	    "session_env[ab] += X=1\n");
	buf[0] = '\0';
	ASSERT_EQ(conf_early_each(path, early_line, buf), 0);
	ASSERT_STR_EQ(buf, "session_image[ab]=/swmdata/images/a;"
	    "session_uid[vm1]=500002;bar_enabled[]=1;");
	unlink(path);
	conf_tmp(path, sizeof(path), "a = stop\nb = 1\n");
	buf[0] = '\0';
	ASSERT_EQ(conf_early_each(path, early_line, buf), -1);
	ASSERT_STR_EQ(buf, "a[]=stop;");
	unlink(path);
	conf_tmp(path, sizeof(path), "a = 1\nbar_enabled 0\n");
	ASSERT_EQ(conf_early_each(path, early_line, buf), -1);
	unlink(path);
	ASSERT_EQ(conf_early_each(path, early_line, buf), -1);
	ASSERT_EQ(conf_early_each(NULL, early_line, buf), -1);
}

/*
 * net_ntp early, in the buffer swm-wl gives it (net_ntp_early): the
 * longest list, four 15-byte addresses and three commas, 63 bytes, taken
 * whole; a byte more, refused -- which the monitor takes as no trunk.
 */
TEST(conf_early_takes_the_longest_net_ntp)
{
	char	path[64], v[NET_DHCP_NTP_MAX * INET_ADDRSTRLEN];
	const char *l = "223.255.255.251,223.255.255.252,223.255.255.253,"
	    "223.255.255.254";

	ASSERT_EQ(strlen(l), sizeof(v) - 1);
	conf_tmp(path, sizeof(path), "net_ntp = 223.255.255.251,"
	    "223.255.255.252,223.255.255.253,223.255.255.254\n");
	ASSERT_EQ(conf_early(path, "net_ntp", v, sizeof(v), NULL), 1);
	ASSERT_STR_EQ(v, l);
	unlink(path);
	conf_tmp(path, sizeof(path), "net_ntp = 223.255.255.251,"
	    "223.255.255.252,223.255.255.253,223.255.255.254x\n");
	ASSERT_EQ(conf_early(path, "net_ntp", v, sizeof(v), NULL), -1);
	unlink(path);
}

/* --- Two screens --------------------------------------------------------- */

/*
 * libswm reaches a backend's screens through ctx->screens: two, as
 * swm-x11 has on a two-screen X display, so a key for every screen and
 * a key that names one are both exercised.  The backend op counts what
 * libswm asks it to publish.
 */

static struct swm_screen	 two_screen[2];
static struct swm_screen	*two_screens[2];
static int			 two_published[2];

static void
two_publish(struct swm_screen *s)
{
	two_published[s->idx]++;
}

extern void	(*stub_workspaces)(struct swm_screen *);
extern void	(*stub_win_layer)(struct swm_win *);

static struct swm_ctx *
two_ctx(void)
{
	struct swm_ctx	*c = swm_init();
	int		 i;

	memset(two_screen, 0, sizeof(two_screen));
	memset(two_published, 0, sizeof(two_published));
	for (i = 0; i < 2; i++) {
		two_screen[i].idx = i;
		RB_INIT(&two_screen[i].workspaces);
		session_cfg_init(&two_screen[i]);
		two_screens[i] = &two_screen[i];
	}
	c->screens = two_screens;
	c->num_screens = 2;
	ctx = c;
	stub_workspaces = two_publish;
	return (c);
}

static void
two_done(struct swm_ctx *c)
{
	struct swm_workspace	*ws;
	int			 i;

	for (i = 0; i < 2; i++) {
		while ((ws = RB_ROOT(&two_screen[i].workspaces)) != NULL)
			workspace_remove(ws);
		session_cfg_cleanup(&two_screen[i]);
	}
	c->screens = NULL;
	c->num_screens = 0;
	ctx = NULL;
	stub_workspaces = NULL;
	swm_shutdown(c);
}

/*
 * viewer[type] = shape: on every screen; a type's own line before its
 * major type's, before the star's; none with no line; the type's grammar
 * and one line a type held at parse, a reload clears them.
 */
TEST(viewer_lines)
{
	struct swm_ctx	*c = two_ctx();
	int		 i;

	ASSERT_EQ(conf_parse("viewer[application/pdf] = pdf\n"
	    "viewer[text/*] = gvim\n"), 0);
	for (i = 0; i < 2; i++) {
		ASSERT_STR_EQ(viewer_pick(&two_screen[i], "application/pdf"),
		    "pdf");
		ASSERT_STR_EQ(viewer_pick(&two_screen[i], "APPLICATION/PDF"),
		    "pdf");
		ASSERT_STR_EQ(viewer_pick(&two_screen[i], "text/plain"),
		    "gvim");
		ASSERT(viewer_pick(&two_screen[i], "image/png") == NULL);
		ASSERT(viewer_pick(&two_screen[i], "text") == NULL);
		ASSERT(viewer_pick(&two_screen[i], "textual/plain") == NULL);
	}
	ASSERT_EQ(conf_parse("viewer[*] = gvim\n"
	    "viewer[text/plain] = pdf\n"), 0);
	ASSERT_STR_EQ(viewer_pick(&two_screen[0], "image/png"), "gvim");
	ASSERT_STR_EQ(viewer_pick(&two_screen[0], "text/plain"), "pdf");
	ASSERT_STR_EQ(viewer_pick(&two_screen[0], "text/html"), "gvim");
	/* The grammar, and one line a type. */
	ASSERT_EQ(conf_parse("viewer[text/*] = pdf\n"), -1);
	ASSERT_EQ(conf_parse("viewer = pdf\n"), -1);
	ASSERT_EQ(conf_parse("viewer[text] = pdf\n"), -1);
	ASSERT_EQ(conf_parse("viewer[*/plain] = pdf\n"), -1);
	ASSERT_EQ(conf_parse("viewer[text/p*] = pdf\n"), -1);
	ASSERT_EQ(conf_parse("viewer[/plain] = pdf\n"), -1);
	ASSERT_EQ(conf_parse("viewer[image/png] =\n"), -1);
	/* A reload's parse sets them again. */
	for (i = 0; i < 2; i++)
		session_cfg_reload_reset(&two_screen[i]);
	ASSERT(viewer_pick(&two_screen[0], "application/pdf") == NULL);
	ASSERT_EQ(two_screen[1].nviewers, 0);
	two_done(c);
}

/*
 * A workspace's keys reach every screen, whatever the backend's screen
 * is, and the backend is asked to publish the names and the count
 * (swm-x11: EWMH).  swm-x11 never handed libswm its screens: these
 * keys did nothing there.
 */
TEST(workspace_keys_reach_every_screen)
{
	struct swm_ctx		*c = two_ctx();
	struct swm_workspace	*ws;
	int			 i;

	ASSERT_EQ(conf_parse("name = ws[2]:mail\n"
	    "bar_enabled_ws[3] = 0\n"
	    "workspace_limit = 6\n"
	    "session_default = host\n"), 0);
	for (i = 0; i < 2; i++) {
		ws = workspace_lookup(&two_screen[i], 1);
		ASSERT(ws != NULL && ws->name != NULL);
		ASSERT_STR_EQ(ws->name, "mail");
		ws = workspace_lookup(&two_screen[i], 2);
		ASSERT(ws != NULL && !ws->bar_enabled);
		ASSERT(two_screen[i].session_default != NULL);
		/* Once for the name, once for the limit. */
		ASSERT_EQ(two_published[i], 2);
	}
	two_done(c);
}

/* --- Colors -------------------------------------------------------------- */

/*
 * One color model for every backend, in libswm: what the config says,
 * per screen, with spectrwm's defaults and fallbacks.
 */
static struct swm_ctx *
color_ctx(void)
{
	struct swm_ctx	*c = two_ctx();

	setup_colors(&two_screen[0]);
	setup_colors(&two_screen[1]);
	return (c);
}

static void
color_done(struct swm_ctx *c)
{
	clear_colors(&two_screen[0]);
	clear_colors(&two_screen[1]);
	two_done(c);
}

/* Slot c, entry i of screen n is r/g/b, 8 bits a channel. */
static int
color_is(int n, int c, int i, unsigned int r, unsigned int g, unsigned int b)
{
	struct swm_color	*color;

	color = getcolor(&two_screen[n], c, i);
	return (color != NULL && color->r == (r << 8 | r) &&
	    color->g == (g << 8 | g) && color->b == (b << 8 | b));
}

TEST(color_parse_forms)
{
	struct swm_color	c;

	ASSERT_EQ(color_parse(NULL, "rgb:f/0/8", &c), 0);
	ASSERT(c.r == 0xffff && c.g == 0 && c.b == 0x8888 && c.a == 0xffff);
	ASSERT_EQ(color_parse(NULL, "rgb:12/ab/CD", &c), 0);
	ASSERT(c.r == 0x1212 && c.g == 0xabab && c.b == 0xcdcd);
	ASSERT_EQ(color_parse(NULL, "rgb:123/4567/0", &c), 0);
	ASSERT(c.r == 0x1231 && c.g == 0x4567 && c.b == 0);
	ASSERT_EQ(color_parse(NULL, "rgba:ff/00/00/80", &c), 0);
	ASSERT(c.r == 0xffff && c.a == 0x8080);
	ASSERT_EQ(color_parse(NULL, "#0a0b0c", &c), 0);
	ASSERT(c.r == 0x0a0a && c.g == 0x0b0b && c.b == 0x0c0c);
	/* X's green, not the web's 008000. */
	ASSERT_EQ(color_parse(NULL, "Green", &c), 0);
	ASSERT(c.r == 0 && c.g == 0xffff && c.b == 0);

	ASSERT(color_parse(NULL, "rgb:ff/ff", &c) != 0);
	ASSERT(color_parse(NULL, "rgb:ff/ff/ffz", &c) != 0);
	ASSERT(color_parse(NULL, "rgb:/00/00", &c) != 0);
	ASSERT(color_parse(NULL, "rgb:12345/0/0", &c) != 0);
	ASSERT(color_parse(NULL, "rgba:1/2/3", &c) != 0);
	ASSERT(color_parse(NULL, "#12345", &c) != 0);
	ASSERT(color_parse(NULL, "#1234567", &c) != 0);
	ASSERT(color_parse(NULL, "#12345g", &c) != 0);
	ASSERT(color_parse(NULL, "nosuchcolor", &c) != 0);
}

TEST(color_defaults_are_spectrwms)
{
	struct swm_ctx	*c = color_ctx();

	ASSERT(color_is(0, SWM_S_COLOR_FOCUS, 0, 0xff, 0, 0));
	ASSERT(color_is(0, SWM_S_COLOR_UNFOCUS, 0, 0x88, 0x88, 0x88));
	ASSERT(color_is(0, SWM_S_COLOR_FOCUS_FREE, 0, 0xff, 0xff, 0));
	ASSERT(color_is(0, SWM_S_COLOR_UNFOCUS_FREE, 0, 0x88, 0x88, 0));
	ASSERT(color_is(0, SWM_S_COLOR_BAR, 0, 0, 0, 0));
	ASSERT(color_is(0, SWM_S_COLOR_BAR_FREE, 0, 0x40, 0x40, 0));
	ASSERT(color_is(0, SWM_S_COLOR_BAR_FONT, 0, 0xa0, 0xa0, 0xa0));
	ASSERT(color_is(0, SWM_S_COLOR_BAR_FONT_FREE, 0, 0xff, 0xff, 0xff));
	ASSERT(color_is(0, SWM_S_COLOR_BAR_BORDER, 0, 0, 0x80, 0x80));
	ASSERT(color_is(0, SWM_S_COLOR_BAR_BORDER_FREE, 0, 0x80, 0x80, 0));
	ASSERT(color_is(0, SWM_S_COLOR_BAR_BORDER_UNFOCUS, 0, 0, 0x40, 0x40));

	/* The rest fall back. */
	ASSERT(color_is(0, SWM_S_COLOR_FOCUS_MAXIMIZED, 0, 0xff, 0, 0));
	ASSERT(color_is(0, SWM_S_COLOR_URGENT, 0, 0x88, 0x88, 0x88));
	ASSERT(color_is(0, SWM_S_COLOR_URGENT_MAXIMIZED, 0, 0x88, 0x88, 0x88));
	ASSERT(color_is(0, SWM_S_COLOR_URGENT_FREE, 0, 0x88, 0x88, 0));
	ASSERT(color_is(0, SWM_S_COLOR_BAR_UNFOCUS, 0, 0, 0, 0));
	ASSERT(color_is(0, SWM_S_COLOR_BAR_SELECTED, 0, 0, 0x80, 0x80));
	ASSERT(color_is(0, SWM_S_COLOR_BAR_FONT_SELECTED, 0, 0, 0, 0));
	ASSERT(color_is(0, SWM_S_COLOR_BAR_FONT_UNFOCUS, 0, 0xa0, 0xa0, 0xa0));
	color_done(c);
}

TEST(color_fallback_follows_the_config)
{
	struct swm_ctx	*c = color_ctx();

	ASSERT_EQ(conf_parse("color_focus = rgb:00/00/ff\n"
	    "bar_color = rgb:11/22/33\n"
	    "color_unfocus = rgb:44/55/66\n"), 0);
	ASSERT(color_is(0, SWM_S_COLOR_FOCUS_MAXIMIZED, 0, 0, 0, 0xff));
	ASSERT(color_is(0, SWM_S_COLOR_BAR_UNFOCUS, 0, 0x11, 0x22, 0x33));
	ASSERT(color_is(0, SWM_S_COLOR_BAR_FONT_SELECTED, 0, 0x11, 0x22,
	    0x33));
	ASSERT(color_is(0, SWM_S_COLOR_URGENT, 0, 0x44, 0x55, 0x66));
	color_done(c);
}

TEST(color_selector_is_a_screen)
{
	struct swm_ctx	*c = color_ctx();

	ASSERT_EQ(conf_parse("color_focus = rgb:00/00/ff\n"
	    "color_unfocus[2] = rgb:00/ff/00\n"), 0);
	ASSERT(color_is(0, SWM_S_COLOR_FOCUS, 0, 0, 0, 0xff));
	ASSERT(color_is(1, SWM_S_COLOR_FOCUS, 0, 0, 0, 0xff));
	ASSERT(color_is(0, SWM_S_COLOR_UNFOCUS, 0, 0x88, 0x88, 0x88));
	ASSERT(color_is(1, SWM_S_COLOR_UNFOCUS, 0, 0, 0xff, 0));
	ASSERT(conf_parse("color_focus[3] = red\n") != 0);
	color_done(c);
}

TEST(color_list_and_add)
{
	struct swm_ctx	*c = color_ctx();

	ASSERT_EQ(conf_parse("bar_color = red, rgb:00/ff/00\n"
	    "bar_color += blue\n"), 0);
	ASSERT_EQ(two_screen[0].c[SWM_S_COLOR_BAR].count, 3);
	ASSERT(color_is(0, SWM_S_COLOR_BAR, 1, 0, 0xff, 0));
	ASSERT(color_is(1, SWM_S_COLOR_BAR, 2, 0, 0, 0xff));
	/* Unfocused bars fall back entry by entry. */
	ASSERT(color_is(0, SWM_S_COLOR_BAR_UNFOCUS, 2, 0, 0, 0xff));

	ASSERT_EQ(conf_parse("bar_color = black\n"), 0);
	ASSERT_EQ(two_screen[0].c[SWM_S_COLOR_BAR].count, 1);
	ASSERT(getcolor(&two_screen[0], SWM_S_COLOR_BAR, 1) == NULL);

	/* One color where one is taken. */
	ASSERT(conf_parse("color_focus = red, blue\n") != 0);
	ASSERT(conf_parse("color_focus += red\n") != 0);
	color_done(c);
}

TEST(color_bad_changes_nothing)
{
	struct swm_ctx	*c = color_ctx();

	ASSERT(conf_parse("bar_color = rgb:00/ff/00, nosuchcolor\n") != 0);
	ASSERT_EQ(two_screen[0].c[SWM_S_COLOR_BAR].count, 1);
	ASSERT(color_is(0, SWM_S_COLOR_BAR, 0, 0, 0, 0));

	/*
	 * No color empties nothing: an empty list would leave the bar,
	 * and $bar_color in a menu's arguments, with no color at all.
	 * A bare #rrggbb is a comment, so the value is empty too.
	 */
	ASSERT(conf_parse("bar_color =\n") != 0);
	ASSERT(conf_parse("bar_color = , ,\n") != 0);
	ASSERT(conf_parse("bar_color += \n") != 0);
	ASSERT(conf_parse("color_focus = #0000ff\n") != 0);
	ASSERT_EQ(two_screen[0].c[SWM_S_COLOR_BAR].count, 1);
	ASSERT(color_is(0, SWM_S_COLOR_FOCUS, 0, 0xff, 0, 0));
	color_done(c);
}

TEST(color_list_entries_trimmed)
{
	struct swm_ctx	*c = color_ctx();

	ASSERT_EQ(conf_parse("bar_color = red , rgb:00/ff/00\t,blue\n"
	    "color_focus = \\#0000ff\n"), 0);
	ASSERT_EQ(two_screen[0].c[SWM_S_COLOR_BAR].count, 3);
	ASSERT(color_is(0, SWM_S_COLOR_BAR, 0, 0xff, 0, 0));
	ASSERT(color_is(0, SWM_S_COLOR_BAR, 1, 0, 0xff, 0));
	ASSERT(color_is(0, SWM_S_COLOR_FOCUS, 0, 0, 0, 0xff));
	color_done(c);
}

TEST(color_reload_restores_defaults)
{
	struct swm_ctx	*c = color_ctx();

	ASSERT_EQ(conf_parse("color_focus = rgb:00/00/ff\n"
	    "color_urgent = rgb:00/ff/00\n"
	    "bar_color = red, green, blue\n"), 0);
	swm_reload_config(c, NULL);
	ASSERT(color_is(0, SWM_S_COLOR_FOCUS, 0, 0xff, 0, 0));
	ASSERT(color_is(1, SWM_S_COLOR_URGENT, 0, 0x88, 0x88, 0x88));
	ASSERT_EQ(two_screen[1].c[SWM_S_COLOR_BAR].count, 1);
	color_done(c);
}

TEST(color_rgb_for_a_program)
{
	struct swm_ctx	*c = color_ctx();
	char		*rgb;

	ASSERT_EQ(conf_parse("bar_border = rgb:1/23/456\n"), 0);
	rgb = getcolorrgb(&two_screen[0], SWM_S_COLOR_BAR_SELECTED, 0);
	ASSERT_STR_EQ(rgb, "rgb:1111/2323/4564");
	free(rgb);
	color_done(c);
}

/* A check of the file has no screen: colors are checked, not set. */
TEST(color_without_a_screen)
{
	struct swm_ctx	*c = swm_init();

	ASSERT_EQ(conf_parse("color_focus[5] = red\n"
	    "bar_color = black, rgb:00/ff/00\n"), 0);
	ASSERT(conf_parse("color_focus = nosuchcolor\n") != 0);
	swm_shutdown(c);
}

/* --- Window predicate tests ----------------------------------------------- */

TEST(win_floating_default_is_false)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	/* No float flags, no transient, layout is not floating. */
	ASSERT(!win_floating(&w));
}

TEST(win_floating_with_ewmh_untiled)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.ewmh_flags |= SWM_F_UNTILED;
	ASSERT(win_floating(&w));
}

TEST(win_floating_with_ewmh_fullscreen)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.ewmh_flags |= SWM_F_FULLSCREEN;
	ASSERT(win_floating(&w));
}

TEST(win_floating_with_ewmh_maximized)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.ewmh_flags |= SWM_F_MAXIMIZED;
	ASSERT(win_floating(&w));
}

TEST(win_floating_with_ewmh_above)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.ewmh_flags |= SWM_F_ABOVE;
	ASSERT(win_floating(&w));
}

TEST(win_floating_transient)
{
	struct swm_win	w, parent;

	init_test_env();
	init_test_win(&w);
	init_test_win(&parent);
	w.parent = &parent;
	ASSERT(win_floating(&w));
}

TEST(win_floating_notile_quirk)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.quirks |= SWM_Q_NOTILE;
	ASSERT(win_floating(&w));
}

TEST(win_floating_dock_type)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.type |= SWM_WT_DOCK;
	ASSERT(win_floating(&w));
}

TEST(win_floating_ws_floating_layout)
{
	struct swm_win		w;
	struct swm_layout	fl;

	init_test_env();
	init_test_win(&w);
	memset(&fl, 0, sizeof(fl));
	fl.flags = SWM_L_NOTILE;
	test_ws.cur_layout = &fl;
	ASSERT(win_floating(&w));
}

TEST(win_tiled_default)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(win_tiled(&w));
}

TEST(win_tiled_hidden_is_false)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.ewmh_flags |= SWM_F_HIDDEN;
	ASSERT(!win_tiled(&w));
}

TEST(win_tiled_floating_is_false)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.ewmh_flags |= SWM_F_ABOVE;
	ASSERT(!win_tiled(&w));
}

TEST(win_tiled_desktop_is_false)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.type |= SWM_WT_DESKTOP;
	ASSERT(!win_tiled(&w));
}

TEST(win_focused_no_screen_focus)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	test_screen.focus = NULL;
	ASSERT(!win_focused(&w));
}

TEST(win_focused_is_focus)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	test_screen.focus = &w;
	ASSERT(win_focused(&w));
}

TEST(win_focused_different_win)
{
	struct swm_win	w, other;

	init_test_env();
	init_test_win(&w);
	init_test_win(&other);
	test_screen.focus = &other;
	ASSERT(!win_focused(&w));
}

TEST(win_transient_null_parent)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.parent = NULL;
	ASSERT(!win_transient(&w));
}

TEST(win_transient_with_parent)
{
	struct swm_win	w, parent;

	init_test_env();
	init_test_win(&w);
	init_test_win(&parent);
	w.parent = &parent;
	ASSERT(win_transient(&w));
}

TEST(win_notile_transient)
{
	struct swm_win	w, parent;

	init_test_env();
	init_test_win(&w);
	init_test_win(&parent);
	w.parent = &parent;
	ASSERT(win_notile(&w));
}

/*
 * Focus-follows-pointer with a modal (pointer_focus_win): the pointer
 * on the modal's parent or another window of its workspace gives the
 * focus to the modal; once it closes the pointer focuses again; a
 * modal on another workspace does not count.
 */
TEST(pointer_focus_modal_keeps_focus)
{
	struct swm_win	parent, other, dlg;

	init_test_env();
	init_test_win(&parent);
	init_test_win(&other);
	init_test_win(&dlg);
	dlg.parent = &parent;
	TAILQ_INSERT_TAIL(&test_screen.fl, &dlg, focus_entry);
	TAILQ_INSERT_TAIL(&test_screen.fl, &parent, focus_entry);
	TAILQ_INSERT_TAIL(&test_screen.fl, &other, focus_entry);
	test_screen.focus = &dlg;

	ASSERT(win_modal(&dlg));
	ASSERT(!win_modal(&parent));
	ASSERT(ws_modal(&test_ws) == &dlg);
	ASSERT(pointer_focus_win(&parent) == &dlg);
	ASSERT(pointer_focus_win(&other) == &dlg);
	ASSERT(pointer_focus_win(&dlg) == &dlg);
}

TEST(pointer_focus_modal_closed)
{
	struct swm_win	parent, other, dlg;

	init_test_env();
	init_test_win(&parent);
	init_test_win(&other);
	init_test_win(&dlg);
	dlg.parent = &parent;
	TAILQ_INSERT_TAIL(&test_screen.fl, &dlg, focus_entry);
	TAILQ_INSERT_TAIL(&test_screen.fl, &parent, focus_entry);
	TAILQ_INSERT_TAIL(&test_screen.fl, &other, focus_entry);

	/* Unmapped: no modal. */
	dlg.mapped = false;
	ASSERT(ws_modal(&test_ws) == NULL);
	ASSERT(pointer_focus_win(&parent) == &parent);
	ASSERT(pointer_focus_win(&other) == &other);

	/* Closed: gone from the focus list. */
	dlg.mapped = true;
	TAILQ_REMOVE(&test_screen.fl, &dlg, focus_entry);
	ASSERT(pointer_focus_win(&parent) == &parent);
	ASSERT(pointer_focus_win(&other) == &other);
}

TEST(pointer_focus_modal_other_ws)
{
	struct swm_workspace	ws2;
	struct swm_win		parent, dlg, other;

	init_test_env();
	memset(&ws2, 0, sizeof(ws2));
	ws2.s = &test_screen;
	ws2.cur_layout = &test_layout;
	TAILQ_INIT(&ws2.winlist);
	init_test_win(&parent);
	init_test_win(&dlg);
	init_test_win(&other);
	parent.ws = dlg.ws = &ws2;
	dlg.parent = &parent;
	TAILQ_INSERT_TAIL(&test_screen.fl, &dlg, focus_entry);
	TAILQ_INSERT_TAIL(&test_screen.fl, &parent, focus_entry);
	TAILQ_INSERT_TAIL(&test_screen.fl, &other, focus_entry);

	ASSERT(ws_modal(&test_ws) == NULL);
	ASSERT(pointer_focus_win(&other) == &other);
	ASSERT(pointer_focus_win(&parent) == &dlg);
}

TEST(pointer_focus_x11_modal)
{
	struct swm_win	top, dlg;

	init_test_env();
	init_test_win(&top);
	init_test_win(&dlg);
	dlg.modal = true;	/* _NET_WM_STATE_MODAL, no parent kept */
	TAILQ_INSERT_TAIL(&test_screen.fl, &top, focus_entry);
	TAILQ_INSERT_TAIL(&test_screen.fl, &dlg, focus_entry);

	ASSERT(pointer_focus_win(&top) == &dlg);
	dlg.ewmh_flags |= SWM_F_HIDDEN;	/* iconified */
	ASSERT(pointer_focus_win(&top) == &top);
}

TEST(win_notile_quirk)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.quirks |= SWM_Q_NOTILE;
	ASSERT(win_notile(&w));
}

TEST(win_notile_normal)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!win_notile(&w));
}

TEST(win_main_self)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.main = &w;
	ASSERT(win_main(&w));
}

TEST(win_main_other)
{
	struct swm_win	w, leader;

	init_test_env();
	init_test_win(&w);
	init_test_win(&leader);
	w.main = &leader;
	ASSERT(!win_main(&w));
}

TEST(win_related_same_leader)
{
	struct swm_win	w1, w2, leader;

	init_test_env();
	init_test_win(&w1);
	init_test_win(&w2);
	init_test_win(&leader);
	w1.main = &leader;
	w2.main = &leader;
	ASSERT(win_related(&w1, &w2));
}

TEST(win_related_different_leaders)
{
	struct swm_win	w1, w2;

	init_test_env();
	init_test_win(&w1);
	init_test_win(&w2);
	/* init_test_win sets main = self, so w1.main != w2.main */
	ASSERT(!win_related(&w1, &w2));
}

TEST(win_related_null_args)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!win_related(NULL, &w));
	ASSERT(!win_related(&w, NULL));
	ASSERT(!win_related(NULL, NULL));
}

TEST(win_border_bordered)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.bordered = true;
	ASSERT_EQ(win_border(&w), border_width);
}

TEST(win_border_not_bordered)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.bordered = false;
	ASSERT_EQ(win_border(&w), 0);
}

TEST(win_raised_focus_raise)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	test_ws.focus_raise = &w;
	ASSERT(win_raised(&w));
}

TEST(win_raised_always_raise_focused)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	test_ws.always_raise = true;
	test_ws.focus = &w;
	ASSERT(win_raised(&w));
}

TEST(win_raised_normal)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!win_raised(&w));
}

TEST(ws_floating_default_is_false)
{
	init_test_env();
	ASSERT(!ws_floating(&test_ws));
}

TEST(ws_floating_with_notile_layout)
{
	struct swm_layout	fl;

	init_test_env();
	memset(&fl, 0, sizeof(fl));
	fl.flags = SWM_L_NOTILE;
	test_ws.cur_layout = &fl;
	ASSERT(ws_floating(&test_ws));
}

TEST(ws_focused_is_true)
{
	init_test_env();
	/* test_region is r_focus and test_ws.r == &test_region */
	ASSERT(ws_focused(&test_ws));
}

TEST(ws_focused_no_region)
{
	init_test_env();
	test_ws.r = NULL;
	ASSERT(!ws_focused(&test_ws));
}

TEST(ws_maponfocus_false)
{
	init_test_env();
	ASSERT(!ws_maponfocus(&test_ws));
}

TEST(ws_maponfocus_true)
{
	struct swm_layout	ml;

	init_test_env();
	memset(&ml, 0, sizeof(ml));
	ml.flags = SWM_L_MAPONFOCUS;
	test_ws.cur_layout = &ml;
	ASSERT(ws_maponfocus(&test_ws));
}

TEST(ws_maxstack_true)
{
	init_test_env();
	test_ws.cur_layout = &layouts[SWM_MAX_STACK];
	ASSERT(ws_maxstack(&test_ws));
}

TEST(ws_maxstack_false)
{
	init_test_env();
	test_ws.cur_layout = &layouts[SWM_V_STACK];
	ASSERT(!ws_maxstack(&test_ws));
}

TEST(ws_maxstack_prior_true)
{
	init_test_env();
	test_ws.prev_layout = &layouts[SWM_MAX_STACK];
	ASSERT(ws_maxstack_prior(&test_ws));
}

TEST(ws_maxstack_prior_false)
{
	init_test_env();
	test_ws.prev_layout = &layouts[SWM_V_STACK];
	ASSERT(!ws_maxstack_prior(&test_ws));
}

/* EWMH flag macros */

TEST(ewmh_maximized_vert)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!MAXIMIZED_VERT(&w));
	w.ewmh_flags |= SWM_F_MAXIMIZED_VERT;
	ASSERT(MAXIMIZED_VERT(&w));
}

TEST(ewmh_maximized_horz)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!MAXIMIZED_HORZ(&w));
	w.ewmh_flags |= SWM_F_MAXIMIZED_HORZ;
	ASSERT(MAXIMIZED_HORZ(&w));
}

TEST(ewmh_fullscreen)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!FULLSCREEN(&w));
	w.ewmh_flags |= SWM_F_FULLSCREEN;
	ASSERT(FULLSCREEN(&w));
}

TEST(ewmh_hidden)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!HIDDEN(&w));
	w.ewmh_flags |= SWM_F_HIDDEN;
	ASSERT(HIDDEN(&w));
}

TEST(ewmh_above)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!ABOVE(&w));
	w.ewmh_flags |= SWM_F_ABOVE;
	ASSERT(ABOVE(&w));
}

TEST(ewmh_below)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!BELOW(&w));
	w.ewmh_flags |= SWM_F_BELOW;
	ASSERT(BELOW(&w));
}

TEST(ewmh_focused)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!FOCUSED(&w));
	w.ewmh_flags |= SWM_F_FOCUSED;
	ASSERT(FOCUSED(&w));
}

TEST(ewmh_maximized_combined)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!MAXIMIZED(&w));
	w.ewmh_flags |= SWM_F_MAXIMIZED_VERT;
	ASSERT(MAXIMIZED(&w));
	w.ewmh_flags |= SWM_F_MAXIMIZED_HORZ;
	ASSERT(MAXIMIZED(&w));
}

/* Window type macros */

TEST(window_type_desktop)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!WINDESKTOP(&w));
	w.type |= SWM_WT_DESKTOP;
	ASSERT(WINDESKTOP(&w));
}

TEST(window_type_dock)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!WINDOCK(&w));
	w.type |= SWM_WT_DOCK;
	ASSERT(WINDOCK(&w));
}

TEST(window_type_dialog)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!WINDIALOG(&w));
	w.type |= SWM_WT_DIALOG;
	ASSERT(WINDIALOG(&w));
}

/* Inline predicates from swm_internal.h */

TEST(win_noinput_no_focus_no_take)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.accepts_focus = false;
	w.take_focus = false;
	ASSERT(win_noinput(&w));
}

TEST(win_noinput_accepts_focus)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.accepts_focus = true;
	w.take_focus = false;
	ASSERT(!win_noinput(&w));
}

TEST(win_noinput_take_focus)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.accepts_focus = false;
	w.take_focus = true;
	ASSERT(!win_noinput(&w));
}

TEST(win_urgent_with_urgent_flag)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.urgent = true;
	ASSERT(win_urgent(&w));
}

TEST(win_urgent_with_demands_attention)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.ewmh_flags |= SWM_F_DEMANDS_ATTENTION;
	ASSERT(win_urgent(&w));
}

TEST(win_urgent_suppressed_by_quirk)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.urgent = true;
	w.quirks |= SWM_Q_IGNOREURGENT;
	ASSERT(!win_urgent(&w));
}

TEST(win_urgent_not_urgent)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	ASSERT(!win_urgent(&w));
}

/* --- Keybind tests -------------------------------------------------------- */

TEST(binding_lookup_default_return)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;

	c = swm_init();

	/* Mod+Return = swap_main by default. */
	bp = binding_lookup(SWM_MOD_DEFAULT, KEYBIND, SWM_XK_Return);
	ASSERT(bp != NULL);
	ASSERT_EQ(bp->action, FN_SWAP_MAIN);

	swm_shutdown(c);
}

TEST(binding_lookup_missing)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;

	c = swm_init();

	/* Random keysym that shouldn't be bound. */
	bp = binding_lookup(SWM_MOD_DEFAULT, KEYBIND, 0xdead);
	ASSERT(bp == NULL);

	swm_shutdown(c);
}

TEST(binding_remove_clears_entry)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;

	c = swm_init();

	bp = binding_lookup(SWM_MOD_DEFAULT, KEYBIND, SWM_XK_Return);
	ASSERT(bp != NULL);

	binding_remove(bp);

	bp = binding_lookup(SWM_MOD_DEFAULT, KEYBIND, SWM_XK_Return);
	ASSERT(bp == NULL);

	swm_shutdown(c);
}

TEST(binding_insert_custom)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;

	c = swm_init();

	/* Insert a custom binding: (mod, type, val, flags, action, num, name) */
	binding_insert(SWM_MOD_4, KEYBIND, SWM_XK_F12, 0, FN_QUIT, 0, NULL);
	bp = binding_lookup(SWM_MOD_4, KEYBIND, SWM_XK_F12);
	ASSERT(bp != NULL);
	ASSERT_EQ(bp->action, FN_QUIT);

	swm_shutdown(c);
}

/*
 * open_here is a key's alone: MOD+Shift+o at the start, and bound by
 * name too.
 */
TEST(binding_open_here)
{
	struct swm_ctx		*c = swm_init();
	struct swm_binding	*bp;

	bp = binding_lookup(SWM_MOD_DEFAULT | SWM_MOD_SHIFT, KEYBIND,
	    SWM_XK_o);
	ASSERT(bp != NULL);
	ASSERT_EQ(bp->action, FN_OPEN_HERE);
	ASSERT_EQ(conf_parse("bind[open_here] = MOD+Shift+F9\n"), 0);
	bp = binding_lookup(SWM_MOD_DEFAULT | SWM_MOD_SHIFT, KEYBIND,
	    SWM_XK_F9);
	ASSERT(bp != NULL);
	ASSERT_EQ(bp->action, FN_OPEN_HERE);
	ASSERT_EQ(binding_action_is_structural(FN_OPEN_HERE), 1);
	swm_shutdown(c);
}

/* save_out and copy_out are keys' alone: MOD+Shift+g and MOD+Shift+c. */
TEST(binding_save_copy_out)
{
	struct swm_ctx		*c = swm_init();
	struct swm_binding	*bp;

	bp = binding_lookup(SWM_MOD_DEFAULT | SWM_MOD_SHIFT, KEYBIND,
	    SWM_XK_g);
	ASSERT(bp != NULL);
	ASSERT_EQ(bp->action, FN_SAVE_OUT);
	bp = binding_lookup(SWM_MOD_DEFAULT | SWM_MOD_SHIFT, KEYBIND,
	    SWM_XK_c);
	ASSERT(bp != NULL);
	ASSERT_EQ(bp->action, FN_COPY_OUT);
	ASSERT_EQ(binding_action_is_structural(FN_SAVE_OUT), 1);
	ASSERT_EQ(binding_action_is_structural(FN_COPY_OUT), 1);
	swm_shutdown(c);
}

TEST(binding_count_default_keys)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;
	int			 keys = 0, btns = 0;

	c = swm_init();

	RB_FOREACH(bp, swm_binding_tree, &bindings) {
		if (bp->type == KEYBIND)
			keys++;
		else
			btns++;
	}

	/* spectrwm has ~80 default key bindings and ~3 button bindings. */
	ASSERT(keys > 50);
	ASSERT(btns > 0);

	swm_shutdown(c);
}

TEST(binding_modkey_update)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;

	c = swm_init();

	/* Switch mod key from Mod1 to Mod4. */
	update_modkey(SWM_MOD_4);

	/* Old Mod1 binding should be gone. */
	bp = binding_lookup(SWM_MOD_1, KEYBIND, SWM_XK_Return);
	ASSERT(bp == NULL);

	/* New Mod4 binding should exist. */
	bp = binding_lookup(SWM_MOD_4, KEYBIND, SWM_XK_Return);
	ASSERT(bp != NULL);

	swm_shutdown(c);
}

TEST(binding_modkey_control_exhaustive)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;
	int			 found_ctrl, found_alt, total;

	c = swm_init();

	/*
	 * Replicate the user's scenario: default modkey is Mod1 (Alt),
	 * then .scrotwmos.conf sets modkey = Control.
	 */
	update_modkey(SWM_MOD_CONTROL);

	/* Every MOD+key binding should now use Control, not Alt. */

	/* MOD+q -> FN_RESTART */
	bp = binding_lookup(SWM_MOD_CONTROL, KEYBIND, SWM_XK_q);
	ASSERT(bp != NULL);
	ASSERT(bp->action == FN_RESTART);

	/* MOD+Shift+q -> FN_QUIT */
	bp = binding_lookup(SWM_MOD_CONTROL | SWM_MOD_SHIFT, KEYBIND, SWM_XK_q);
	ASSERT(bp != NULL);
	ASSERT(bp->action == FN_QUIT);

	/* MOD+j -> FN_FOCUS_NEXT */
	bp = binding_lookup(SWM_MOD_CONTROL, KEYBIND, SWM_XK_j);
	ASSERT(bp != NULL);
	ASSERT(bp->action == FN_FOCUS_NEXT);

	/* MOD+k -> FN_FOCUS_PREV */
	bp = binding_lookup(SWM_MOD_CONTROL, KEYBIND, SWM_XK_k);
	ASSERT(bp != NULL);
	ASSERT(bp->action == FN_FOCUS_PREV);

	/* MOD+Return -> FN_SWAP_MAIN */
	bp = binding_lookup(SWM_MOD_CONTROL, KEYBIND, SWM_XK_Return);
	ASSERT(bp != NULL);
	ASSERT(bp->action == FN_SWAP_MAIN);

	/* MOD+Shift+Return -> term spawn */
	bp = binding_lookup(SWM_MOD_CONTROL | SWM_MOD_SHIFT, KEYBIND,
	    SWM_XK_Return);
	ASSERT(bp != NULL);
	ASSERT(bp->action == FN_SPAWN_CUSTOM);

	/* MOD+b -> FN_BAR_TOGGLE */
	bp = binding_lookup(SWM_MOD_CONTROL, KEYBIND, SWM_XK_b);
	ASSERT(bp != NULL);
	ASSERT(bp->action == FN_BAR_TOGGLE);

	/* MOD+e -> FN_MAXIMIZE_TOGGLE */
	bp = binding_lookup(SWM_MOD_CONTROL, KEYBIND, SWM_XK_e);
	ASSERT(bp != NULL);
	ASSERT(bp->action == FN_MAXIMIZE_TOGGLE);

	/* MOD+1 -> FN_WS_N */
	bp = binding_lookup(SWM_MOD_CONTROL, KEYBIND, SWM_XK_1);
	ASSERT(bp != NULL);
	ASSERT(bp->action == FN_WS_N);

	/* Alt versions should all be gone. */
	bp = binding_lookup(SWM_MOD_1, KEYBIND, SWM_XK_q);
	ASSERT(bp == NULL);
	bp = binding_lookup(SWM_MOD_1, KEYBIND, SWM_XK_j);
	ASSERT(bp == NULL);
	bp = binding_lookup(SWM_MOD_1, KEYBIND, SWM_XK_Return);
	ASSERT(bp == NULL);
	bp = binding_lookup(SWM_MOD_1, KEYBIND, SWM_XK_b);
	ASSERT(bp == NULL);
	bp = binding_lookup(SWM_MOD_1, KEYBIND, SWM_XK_1);
	ASSERT(bp == NULL);

	/* Count all bindings: none should have Alt. */
	found_ctrl = found_alt = total = 0;
	RB_FOREACH(bp, swm_binding_tree, &bindings) {
		total++;
		if (bp->mod & SWM_MOD_CONTROL)
			found_ctrl++;
		if (bp->mod & SWM_MOD_1)
			found_alt++;
	}
	ASSERT(total > 0);
	ASSERT(found_ctrl > 0);
	ASSERT(found_alt == 0);

	swm_shutdown(c);
}

/*
 * Workspaces 11..22 on the number row: MOD+Ctrl switches, MOD+Ctrl+Shift
 * moves a window, for every build.  MOD+F1..F12 stay workspaces here; only
 * the dom0 build gives them to its panels.
 */
TEST(binding_number_row_ws)
{
	static const uint32_t	 keys[12] = { SWM_XK_1, SWM_XK_2, SWM_XK_3,
	    SWM_XK_4, SWM_XK_5, SWM_XK_6, SWM_XK_7, SWM_XK_8, SWM_XK_9,
	    SWM_XK_0, SWM_XK_minus, SWM_XK_equal };
	struct swm_ctx		*c;
	struct swm_binding	*bp;
	int			 i, ws = 0, mv = 0;

	c = swm_init();
	for (i = 0; i < 12; i++) {
		bp = binding_lookup(SWM_MOD_1 | SWM_MOD_CONTROL, KEYBIND,
		    keys[i]);
		ws += bp != NULL && bp->action == FN_WS_N && bp->num == 11 + i;
		bp = binding_lookup(SWM_MOD_1 | SWM_MOD_CONTROL |
		    SWM_MOD_SHIFT, KEYBIND, keys[i]);
		mv += bp != NULL && bp->action == FN_MVWS_N &&
		    bp->num == 11 + i;
	}
	ASSERT(ws == 12);
	ASSERT(mv == 12);
	bp = binding_lookup(SWM_MOD_1, KEYBIND, SWM_XK_F1);
	ASSERT(bp != NULL && bp->action == FN_WS_N && bp->num == 11);
	swm_shutdown(c);
}

/*
 * modkey = Control folds MOD+Ctrl+1 into MOD+1: the plain one keeps the
 * key (workspace 1), the other is dropped, and nothing exits.
 */
TEST(binding_modkey_control_folds)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;

	c = swm_init();
	update_modkey(SWM_MOD_CONTROL);
	bp = binding_lookup(SWM_MOD_CONTROL, KEYBIND, SWM_XK_1);
	ASSERT(bp != NULL && bp->action == FN_WS_N && bp->num == 1);
	bp = binding_lookup(SWM_MOD_CONTROL | SWM_MOD_SHIFT, KEYBIND,
	    SWM_XK_1);
	ASSERT(bp != NULL && bp->action == FN_MVWS_N && bp->num == 1);
	swm_shutdown(c);
}

/* panel_N binds like ws_N; panel_0 is refused. */
TEST(binding_panel_parses)
{
	struct swm_ctx		*c;
	struct swm_binding	*bp;
	char			*emsg = NULL;

	c = swm_init();
	ASSERT_EQ(setconfbinding(SWM_ASOP_BASIC, "panel_3", "MOD+F3", 0,
	    &emsg), 0);
	bp = binding_lookup(SWM_MOD_1, KEYBIND, SWM_XK_F3);
	ASSERT(bp != NULL && bp->action == FN_PANEL_N && bp->num == 3);
	ASSERT(binding_action_is_structural(FN_PANEL_N) == 1);
	ASSERT(setconfbinding(SWM_ASOP_BASIC, "panel_0", "MOD+F4", 0,
	    &emsg) != 0);
	free(emsg);
	swm_shutdown(c);
}

/* --- Binding action classification tests ---------------------------------- */

/*
 * binding_action_is_structural() determines which keybindings the
 * compositor handles vs. which get forwarded to bus session apps.
 * Getting this wrong means either M-x kills the compositor (should
 * forward) or Mod-j doesn't move focus (should dispatch).
 */

TEST(structural_focus_actions)
{
	ASSERT(binding_action_is_structural(FN_FOCUS_NEXT) == 1);
	ASSERT(binding_action_is_structural(FN_FOCUS_PREV) == 1);
	ASSERT(binding_action_is_structural(FN_FOCUS_MAIN) == 1);
	ASSERT(binding_action_is_structural(FN_FOCUS_PRIOR) == 1);
	ASSERT(binding_action_is_structural(FN_FOCUS_URGENT) == 1);
	ASSERT(binding_action_is_structural(FN_FOCUS_FREE) == 1);
}

TEST(structural_workspace_actions)
{
	ASSERT(binding_action_is_structural(FN_WS_N) == 1);
	ASSERT(binding_action_is_structural(FN_WS_NEXT) == 1);
	ASSERT(binding_action_is_structural(FN_WS_PREV) == 1);
	ASSERT(binding_action_is_structural(FN_WS_NEXT_ALL) == 1);
	ASSERT(binding_action_is_structural(FN_WS_PREV_ALL) == 1);
	ASSERT(binding_action_is_structural(FN_WS_NEXT_MOVE) == 1);
	ASSERT(binding_action_is_structural(FN_WS_PREV_MOVE) == 1);
	ASSERT(binding_action_is_structural(FN_WS_PRIOR) == 1);
	ASSERT(binding_action_is_structural(FN_WS_EMPTY) == 1);
	ASSERT(binding_action_is_structural(FN_WS_EMPTY_MOVE) == 1);
	ASSERT(binding_action_is_structural(FN_MVWS_N) == 1);
}

TEST(structural_layout_actions)
{
	ASSERT(binding_action_is_structural(FN_CYCLE_LAYOUT) == 1);
	ASSERT(binding_action_is_structural(FN_LAYOUT_VERTICAL) == 1);
	ASSERT(binding_action_is_structural(FN_LAYOUT_HORIZONTAL) == 1);
	ASSERT(binding_action_is_structural(FN_LAYOUT_MAX) == 1);
	ASSERT(binding_action_is_structural(FN_LAYOUT_FLOATING) == 1);
	ASSERT(binding_action_is_structural(FN_PRIOR_LAYOUT) == 1);
	ASSERT(binding_action_is_structural(FN_FLIP_LAYOUT) == 1);
	ASSERT(binding_action_is_structural(FN_CENTER_LAYOUT) == 1);
	ASSERT(binding_action_is_structural(FN_MASTER_GROW) == 1);
	ASSERT(binding_action_is_structural(FN_MASTER_SHRINK) == 1);
	ASSERT(binding_action_is_structural(FN_MASTER_ADD) == 1);
	ASSERT(binding_action_is_structural(FN_MASTER_DEL) == 1);
	ASSERT(binding_action_is_structural(FN_STACK_INC) == 1);
	ASSERT(binding_action_is_structural(FN_STACK_DEC) == 1);
	ASSERT(binding_action_is_structural(FN_STACK_BALANCE) == 1);
	ASSERT(binding_action_is_structural(FN_STACK_RESET) == 1);
}

TEST(structural_lifecycle_actions)
{
	ASSERT(binding_action_is_structural(FN_SPAWN_CUSTOM) == 1);
	ASSERT(binding_action_is_structural(FN_QUIT) == 1);
	ASSERT(binding_action_is_structural(FN_RESTART) == 1);
	ASSERT(binding_action_is_structural(FN_RESTART_OF_DAY) == 1);
	ASSERT(binding_action_is_structural(FN_RELOAD) == 1);
	ASSERT(binding_action_is_structural(FN_BAR_TOGGLE) == 1);
	ASSERT(binding_action_is_structural(FN_BAR_TOGGLE_WS) == 1);
}

TEST(structural_region_actions)
{
	ASSERT(binding_action_is_structural(FN_RG_N) == 1);
	ASSERT(binding_action_is_structural(FN_RG_NEXT) == 1);
	ASSERT(binding_action_is_structural(FN_RG_PREV) == 1);
	ASSERT(binding_action_is_structural(FN_RG_MOVE_NEXT) == 1);
	ASSERT(binding_action_is_structural(FN_RG_MOVE_PREV) == 1);
	ASSERT(binding_action_is_structural(FN_SCREEN_NEXT) == 1);
	ASSERT(binding_action_is_structural(FN_SCREEN_PREV) == 1);
	ASSERT(binding_action_is_structural(FN_MVRG_N) == 1);
	ASSERT(binding_action_is_structural(KF_MVRG_NEXT) == 1);
	ASSERT(binding_action_is_structural(KF_MVRG_PREV) == 1);
}

TEST(structural_misc_actions)
{
	ASSERT(binding_action_is_structural(FN_SEARCH_WIN) == 1);
	ASSERT(binding_action_is_structural(FN_SEARCH_WORKSPACE) == 1);
	ASSERT(binding_action_is_structural(FN_NAME_WORKSPACE) == 1);
	ASSERT(binding_action_is_structural(FN_UNICONIFY) == 1);
	ASSERT(binding_action_is_structural(FN_UNICONIFY_QUICK) == 1);
	ASSERT(binding_action_is_structural(FN_VERSION) == 1);
	ASSERT(binding_action_is_structural(FN_DEBUG_TOGGLE) == 1);
	ASSERT(binding_action_is_structural(FN_DUMPWINS) == 1);
}

/*
 * Window-specific actions — these MUST return 0 (not structural).
 * If any of these returns 1, the compositor eats the key instead
 * of forwarding it to the bus session app.
 */
TEST(window_specific_kill_close)
{
	ASSERT(binding_action_is_structural(FN_WIND_DEL) == 0);
	ASSERT(binding_action_is_structural(FN_WIND_KILL) == 0);
}

TEST(window_specific_geometry)
{
	ASSERT(binding_action_is_structural(FN_FLOAT_TOGGLE) == 0);
	ASSERT(binding_action_is_structural(FN_FULLSCREEN_TOGGLE) == 0);
	ASSERT(binding_action_is_structural(FN_MAXIMIZE_TOGGLE) == 0);
	ASSERT(binding_action_is_structural(FN_ICONIFY) == 0);
	ASSERT(binding_action_is_structural(FN_MOVE) == 0);
	ASSERT(binding_action_is_structural(FN_MOVE_UP) == 0);
	ASSERT(binding_action_is_structural(FN_MOVE_DOWN) == 0);
	ASSERT(binding_action_is_structural(FN_MOVE_LEFT) == 0);
	ASSERT(binding_action_is_structural(FN_MOVE_RIGHT) == 0);
	ASSERT(binding_action_is_structural(FN_RESIZE) == 0);
	ASSERT(binding_action_is_structural(FN_RESIZE_CENTERED) == 0);
	ASSERT(binding_action_is_structural(FN_WIDTH_GROW) == 0);
	ASSERT(binding_action_is_structural(FN_WIDTH_SHRINK) == 0);
	ASSERT(binding_action_is_structural(FN_HEIGHT_GROW) == 0);
	ASSERT(binding_action_is_structural(FN_HEIGHT_SHRINK) == 0);
}

TEST(window_specific_swap_raise)
{
	ASSERT(binding_action_is_structural(FN_SWAP_MAIN) == 0);
	ASSERT(binding_action_is_structural(FN_SWAP_NEXT) == 0);
	ASSERT(binding_action_is_structural(FN_SWAP_PREV) == 0);
	ASSERT(binding_action_is_structural(FN_RAISE) == 0);
	ASSERT(binding_action_is_structural(FN_RAISE_TOGGLE) == 0);
	ASSERT(binding_action_is_structural(FN_BELOW_TOGGLE) == 0);
}

TEST(window_specific_misc)
{
	ASSERT(binding_action_is_structural(FN_FREE_TOGGLE) == 0);
	ASSERT(binding_action_is_structural(FN_FOCUS) == 0);
	ASSERT(binding_action_is_structural(FN_BUTTON2) == 0);
}

TEST(window_specific_invalid)
{
	ASSERT(binding_action_is_structural(FN_INVALID) == 0);
}

/* --- Quirk tests ---------------------------------------------------------- */

TEST(quirk_default_count)
{
	struct swm_ctx		*c;
	struct swm_quirk	*qp;
	int			 count = 0;

	c = swm_init();

	TAILQ_FOREACH(qp, &quirks, entry)
		count++;

	ASSERT(count > 0);
	swm_shutdown(c);
}

TEST(quirk_insert_and_free)
{
	struct swm_ctx		*c;
	struct swm_quirk	*qp;
	int			 before = 0, after = 0;

	c = swm_init();

	TAILQ_FOREACH(qp, &quirks, entry)
		before++;

	quirk_insert("TestClass", "TestInstance", "TestName",
	    SWM_Q_FLOAT, SWM_ASOP_BASIC, 0, -1);

	TAILQ_FOREACH(qp, &quirks, entry)
		after++;

	ASSERT_EQ(after, before + 1);
	swm_shutdown(c);
}

TEST(quirk_clear)
{
	struct swm_ctx		*c;
	struct swm_quirk	*qp;

	c = swm_init();
	clear_quirks();

	qp = TAILQ_FIRST(&quirks);
	ASSERT(qp == NULL);

	swm_shutdown(c);
}

TEST(parsequirks_float)
{
	uint32_t	quirk = 0;
	int		ws = -1;
	char		*emsg = NULL;

	ASSERT_EQ(parsequirks("FLOAT", &quirk, &ws, &emsg), 0);
	ASSERT(quirk & SWM_Q_FLOAT);
	ASSERT(emsg == NULL);
}

TEST(parsequirks_multiple)
{
	uint32_t	quirk = 0;
	int		ws = -1;
	char		*emsg = NULL;

	ASSERT_EQ(parsequirks("FLOAT + ANYWHERE", &quirk, &ws, &emsg), 0);
	ASSERT(quirk & SWM_Q_FLOAT);
	ASSERT(quirk & SWM_Q_ANYWHERE);
}

TEST(parsequirks_none)
{
	uint32_t	quirk = 0;
	int		ws = -1;
	char		*emsg = NULL;

	ASSERT_EQ(parsequirks("NONE", &quirk, &ws, &emsg), 0);
	ASSERT_EQ(quirk, 0);
}

/* --- Layout tests --------------------------------------------------------- */

TEST(layout_order_reset_populates)
{
	struct swm_ctx	*c;

	c = swm_init();

	ASSERT(layout_order_count > 0);
	ASSERT(layout_order[0] != NULL);

	swm_shutdown(c);
}

TEST(layout_order_default_count)
{
	struct swm_ctx	*c;

	c = swm_init();

	/* Default: v-stack, h-stack, max, floating = 4 */
	ASSERT_EQ(layout_order_count, SWM_STACK_COUNT);

	swm_shutdown(c);
}

TEST(layouts_names)
{
	ASSERT_STR_EQ(layouts[SWM_V_STACK].name, "vertical");
	ASSERT_STR_EQ(layouts[SWM_H_STACK].name, "horizontal");
	ASSERT_STR_EQ(layouts[SWM_MAX_STACK].name, "max");
	ASSERT_STR_EQ(layouts[SWM_FLOATING_STACK].name, "floating");
}

TEST(layouts_flags)
{
	ASSERT_EQ(layouts[SWM_V_STACK].flags, 0);
	ASSERT_EQ(layouts[SWM_H_STACK].flags, 0);
	ASSERT(layouts[SWM_MAX_STACK].flags & SWM_L_MAPONFOCUS);
	ASSERT(layouts[SWM_MAX_STACK].flags & SWM_L_FOCUSPREV);
	ASSERT(layouts[SWM_FLOATING_STACK].flags & SWM_L_NOTILE);
}

TEST(layouts_have_stack_functions)
{
	int	i;

	for (i = 0; i < SWM_STACK_COUNT; i++)
		ASSERT(layouts[i].l_stack != NULL);
}

TEST(count_win_empty)
{
	init_test_env();
	ASSERT_EQ(count_win(&test_ws, SWM_COUNT_ALL), 0);
}

TEST(count_win_tiled)
{
	struct swm_win	w1, w2;

	init_test_env();
	init_test_win(&w1);
	init_test_win(&w2);
	TAILQ_INSERT_TAIL(&test_ws.winlist, &w1, entry);
	TAILQ_INSERT_TAIL(&test_ws.winlist, &w2, entry);

	ASSERT_EQ(count_win(&test_ws, SWM_COUNT_TILED), 2);
}

TEST(count_win_floating)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.ewmh_flags |= SWM_F_ABOVE;
	TAILQ_INSERT_TAIL(&test_ws.winlist, &w, entry);

	ASSERT_EQ(count_win(&test_ws, SWM_COUNT_FLOATING), 1);
	ASSERT_EQ(count_win(&test_ws, SWM_COUNT_TILED), 0);
}

TEST(count_win_iconic)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.ewmh_flags |= SWM_F_HIDDEN;
	TAILQ_INSERT_TAIL(&test_ws.winlist, &w, entry);

	/*
	 * count_win filters by category flags. A hidden (iconic) non-floating
	 * window needs both ICONIC (to not skip hidden) and TILED (to not
	 * skip non-floating) flags. SWM_COUNT_ALL includes both.
	 */
	ASSERT_EQ(count_win(&test_ws, SWM_COUNT_ALL), 1);
	ASSERT_EQ(count_win(&test_ws, SWM_COUNT_TILED), 0);
	ASSERT_EQ(count_win(&test_ws, SWM_COUNT_NORMAL), 0);
}

/* --- Geometry tests ------------------------------------------------------- */

TEST(geometry_macros)
{
	struct swm_region	r;

	memset(&r, 0, sizeof(r));
	r.g.x = 100;
	r.g.y = 200;
	r.g.w = 1920;
	r.g.h = 1080;

	ASSERT_EQ(X(&r), 100);
	ASSERT_EQ(Y(&r), 200);
	ASSERT_EQ(WIDTH(&r), 1920);
	ASSERT_EQ(HEIGHT(&r), 1080);
	ASSERT_EQ(MAX_X(&r), 2020);
	ASSERT_EQ(MAX_Y(&r), 1280);
}

TEST(swapxy)
{
	struct swm_geometry	g = { 10, 20, 1920, 1080, 0 };

	SWAPXY(&g);
	ASSERT_EQ(g.x, 20);
	ASSERT_EQ(g.y, 10);
	ASSERT_EQ(g.w, 1080);
	ASSERT_EQ(g.h, 1920);
}

TEST(get_boundary_with_region)
{
	struct swm_win		w;
	struct swm_geometry	b;

	init_test_env();
	init_test_win(&w);
	test_region.g = (struct swm_geometry){50, 50, 1920, 1080, 0};

	b = get_boundary(&w);
	ASSERT_EQ(b.x, 50);
	ASSERT_EQ(b.y, 50);
	ASSERT_EQ(b.w, 1920);
	ASSERT_EQ(b.h, 1080);
}

/* --- The bar script -------------------------------------------------------- */

/*
 * A script's lines reach bar_ext one complete line at a time, the last
 * of a read; a tail with no newline waits, and is dropped when the
 * script ends; the end clears the bar.
 */
TEST(bar_script)
{
	struct pollfd	pfd;
	int		rc, saw_two = 0, saw_three = 0, status;

	free(bar_argv[0]);
	bar_argv[0] = strdup("printf 'one\\ntwo\\n'; sleep 0.2; "
	    "printf 'three\\nfour'");
	ASSERT(bar_argv[0] != NULL);
	ASSERT(bar_script_start(NULL) >= 0);
	ASSERT(bar_script_fd >= 0);
	ASSERT(fcntl(bar_script_fd, F_GETFL) & O_NONBLOCK);
	/* Started again while it runs: the one running, as it is. */
	ASSERT_EQ(bar_script_start(NULL), bar_script_fd);
	pfd.fd = bar_script_fd;
	pfd.events = POLLIN;
	for (;;) {
		ASSERT(poll(&pfd, 1, 5000) > 0);
		rc = bar_script_read();
		if (rc < 0)
			break;
		if (rc == 1 && strcmp(bar_ext, "two") == 0)
			saw_two = 1;
		if (rc == 1 && strcmp(bar_ext, "three") == 0)
			saw_three = 1;
	}
	ASSERT(saw_two);
	ASSERT(saw_three);
	ASSERT_STR_EQ(bar_ext, "");
	bar_script_stop();
	ASSERT_EQ(bar_script_fd, -1);
	ASSERT(wait(&status) > 0);
	free(bar_argv[0]);
	bar_argv[0] = NULL;
}

/* --- Config default tests ------------------------------------------------- */

/* The keys that take a word: each word sets its value; a stray is refused. */
TEST(config_words)
{
	static const struct {
		const char		*key;
		const struct conf_word	*words;
		size_t			 n;
		int			*var;
		const char		*dflt;
	} keys[] = {
		{ "bar_justify", CONF_WORDS(conf_bar_justify), &bar_justify,
		    "left" },
		{ "focus_close", CONF_WORDS(conf_focus_close), &focus_close,
		    "previous" },
		{ "focus_default", CONF_WORDS(conf_focus_default),
		    &focus_default, "last" },
		{ "fullscreen_unfocus", CONF_WORDS(conf_fullscreen_unfocus),
		    &fullscreen_unfocus, "none" },
		{ "maximized_unfocus", CONF_WORDS(conf_maximized_unfocus),
		    &maximized_unfocus, "restore" },
		{ "spawn_position", CONF_WORDS(conf_spawn_position),
		    &spawn_position, "last" },
		{ "uniconify_order", CONF_WORDS(conf_uniconify_order),
		    &uniconify_order, "workspace" },
	};
	char	*emsg;
	size_t	 i, j;
	int	 v;

	for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		for (j = 0; j < keys[i].n; j++) {
			emsg = NULL;
			ASSERT_EQ(conf_set(keys[i].key, NULL, SWM_ASOP_BASIC,
			    keys[i].words[j].word, &emsg), 0);
			ASSERT_EQ(*keys[i].var, keys[i].words[j].value);
			/* The value's name is a word of its own. */
			ASSERT_EQ(conf_word_value(keys[i].words, keys[i].n,
			    conf_word_name(keys[i].words, keys[i].n,
			    keys[i].words[j].value), &v, &emsg), 0);
			ASSERT_EQ(v, keys[i].words[j].value);
		}
		emsg = NULL;
		ASSERT_EQ(conf_set(keys[i].key, NULL, SWM_ASOP_BASIC, "stray",
		    &emsg), -1);
		ASSERT(emsg != NULL);
		free(emsg);
		emsg = NULL;
		ASSERT_EQ(conf_set(keys[i].key, NULL, SWM_ASOP_BASIC,
		    keys[i].dflt, &emsg), 0);
	}
}

TEST(config_defaults)
{
	ASSERT_EQ(border_width, 1);
	ASSERT_EQ(region_padding, 0);
	ASSERT_EQ(tile_gap, 0);
	ASSERT(bar_enabled);
	ASSERT(!bar_at_bottom);
	ASSERT_EQ(bar_height, 0);
	ASSERT_EQ(workspace_limit, 10);
	ASSERT_EQ(focus_mode, SWM_FOCUS_MODE_DEFAULT);
	ASSERT_EQ(focus_close, SWM_STACK_BELOW);
	ASSERT(focus_close_wrap);
	ASSERT_EQ(focus_default, SWM_STACK_TOP);
	ASSERT_EQ(spawn_position, SWM_STACK_TOP);
	ASSERT(!disable_border);
	ASSERT(!disable_padding);
	ASSERT(click_to_raise);
	ASSERT_EQ(move_step, SWM_MOVE_STEPS);
	ASSERT_EQ(resize_step, SWM_RESIZE_STEPS);
}

TEST(mark_globals_are_null)
{
	ASSERT(focus_mark_none == NULL);
	ASSERT(focus_mark_normal == NULL);
	ASSERT(focus_mark_floating == NULL);
	ASSERT(focus_mark_free == NULL);
	ASSERT(focus_mark_maximized == NULL);
	ASSERT(stack_mark_floating == NULL);
	ASSERT(stack_mark_max == NULL);
	ASSERT(stack_mark_vertical == NULL);
	ASSERT(stack_mark_horizontal == NULL);
}

TEST(bar_argv_is_array_with_null)
{
	ASSERT(bar_argv[0] == NULL);
	ASSERT(bar_argv[1] == NULL);
}

/* --- Spawn management tests ----------------------------------------------- */

TEST(spawn_find_returns_null_for_unknown)
{
	struct swm_ctx		*c;
	struct spawn_prog	*sp;

	c = swm_init();
	sp = spawn_find("nonexistent_program_xyz");
	ASSERT(sp == NULL);
	swm_shutdown(c);
}

TEST(spawn_find_after_insert)
{
	struct swm_ctx		*c;
	struct spawn_prog	*sp;

	c = swm_init();

	/* swm_init does NOT install default spawns (backend does). */
	sp = spawn_find("term");
	ASSERT(sp == NULL);

	/* Insert one and verify it's found. */
	spawn_insert("term", "xterm", 0);
	sp = spawn_find("term");
	ASSERT(sp != NULL);
	ASSERT_STR_EQ(sp->name, "term");

	swm_shutdown(c);
}

TEST(spawn_insert_and_find)
{
	struct swm_ctx		*c;
	struct spawn_prog	*sp;

	c = swm_init();

	spawn_insert("test_spawn", "echo hello", 0);
	sp = spawn_find("test_spawn");
	ASSERT(sp != NULL);
	ASSERT_STR_EQ(sp->name, "test_spawn");

	swm_shutdown(c);
}

TEST(spawn_clear)
{
	struct swm_ctx		*c;
	struct spawn_prog	*sp;

	c = swm_init();

	spawn_insert("term", "xterm", 0);
	sp = spawn_find("term");
	ASSERT(sp != NULL);

	clear_spawns();

	sp = spawn_find("term");
	ASSERT(sp == NULL);

	swm_shutdown(c);
}

/* --- Workspace tests ------------------------------------------------------ */

TEST(workspace_lookup_exists)
{
	struct swm_ctx		*c;
	struct swm_workspace	*ws;

	c = swm_init();

	/* No screens allocated by swm_init in library-only mode. */
	init_test_env();
	RB_INSERT(swm_workspace_tree, &test_screen.workspaces, &test_ws);
	test_ws.idx = 0;

	ws = workspace_lookup(&test_screen, 0);
	ASSERT(ws == &test_ws);

	RB_REMOVE(swm_workspace_tree, &test_screen.workspaces, &test_ws);
	swm_shutdown(c);
}

TEST(workspace_lookup_missing)
{
	struct swm_ctx		*c;
	struct swm_workspace	*ws;

	c = swm_init();

	init_test_env();
	ws = workspace_lookup(&test_screen, 99);
	ASSERT(ws == NULL);

	swm_shutdown(c);
}

/* --- Focus tests ---------------------------------------------------------- */

TEST(get_ws_focus_returns_focus)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	test_ws.focus = &w;

	ASSERT(get_ws_focus(&test_ws) == &w);
}

TEST(get_ws_focus_null)
{
	init_test_env();
	test_ws.focus = NULL;

	ASSERT(get_ws_focus(&test_ws) == NULL);
}

TEST(set_ws_focus)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);

	set_ws_focus(&test_ws, &w);
	ASSERT(test_ws.focus == &w);
}

/*
 * What set_ws_focus asked of the backend: each window, the workspace's
 * focus then, and whether the window was raised then.
 */
static struct {
	struct swm_win	*w, *focus;
	bool		 raised;
} layer_asked[4];
static int		 nlayer_asked;

static void
layer_cb(struct swm_win *w)
{
	if (nlayer_asked < 4) {
		layer_asked[nlayer_asked].w = w;
		layer_asked[nlayer_asked].focus = w->ws->focus;
		layer_asked[nlayer_asked].raised = win_raised(w);
		nlayer_asked++;
	}
}

/*
 * spectrwm's set_ws_focus: the old focus's layer again, and the new
 * one's when the workspace keeps its focus raised, each once the focus
 * is the new window's (the layer reads it); nothing when the focus does
 * not change.  Through the backend's update_win_layer (swm-x11 caches
 * layers).
 */
TEST(set_ws_focus_layers)
{
	struct swm_win		 a, b;
	int			 n1, n2, n3;
	bool			 ok1, ok2;

	init_test_env();
	init_test_win(&a);
	init_test_win(&b);
	stub_win_layer = layer_cb;

	nlayer_asked = 0;
	test_ws.focus = &a;
	set_ws_focus(&test_ws, &b);
	n1 = nlayer_asked;
	ok1 = layer_asked[0].w == &a && layer_asked[0].focus == &b &&
	    !layer_asked[0].raised;

	nlayer_asked = 0;
	test_ws.always_raise = true;
	set_ws_focus(&test_ws, &a);
	n2 = nlayer_asked;
	ok2 = layer_asked[0].w == &b && layer_asked[0].focus == &a &&
	    !layer_asked[0].raised && layer_asked[1].w == &a &&
	    layer_asked[1].raised;

	nlayer_asked = 0;
	set_ws_focus(&test_ws, &a);
	n3 = nlayer_asked;
	stub_win_layer = NULL;

	ASSERT_EQ(n1, 1);
	ASSERT(ok1);
	ASSERT_EQ(n2, 2);
	ASSERT(ok2);
	ASSERT_EQ(n3, 0);
	ASSERT(test_ws.focus == &a);
}

TEST(set_ws_focus_null)
{
	init_test_env();

	set_ws_focus(&test_ws, NULL);
	ASSERT(test_ws.focus == NULL);
}

/* --- Config utility tests ------------------------------------------------- */

TEST(cleanopt_trims_trailing_whitespace)
{
	char	buf[64];
	char	*result;

	snprintf(buf, sizeof(buf), "hello world   ");
	result = cleanopt(buf);
	ASSERT_STR_EQ(result, "hello world");
}

TEST(cleanopt_trims_leading_whitespace)
{
	char	buf[64];
	char	*result;

	snprintf(buf, sizeof(buf), "   test   ");
	result = cleanopt(buf);
	ASSERT_STR_EQ(result, "test");
}

TEST(cleanopt_empty_string)
{
	char	buf[64];
	char	*result;

	snprintf(buf, sizeof(buf), "   ");
	result = cleanopt(buf);
	ASSERT_STR_EQ(result, "");
}

TEST(expand_tilde_no_tilde)
{
	char	*result;

	result = expand_tilde("/usr/bin/test");
	ASSERT(result != NULL);
	ASSERT_STR_EQ(result, "/usr/bin/test");
	free(result);
}

TEST(expand_tilde_with_tilde)
{
	char		*result;
	const char	*home;

	home = getenv("HOME");
	if (home == NULL)
		return;	/* Can't test without HOME */

	result = expand_tilde("~/test");
	ASSERT(result != NULL);
	/* Should start with $HOME */
	ASSERT(strncmp(result, home, strlen(home)) == 0);
	free(result);
}

/* --- Misc / regression tests ---------------------------------------------- */

TEST(length_macro)
{
	int	arr[] = { 1, 2, 3, 4, 5 };

	ASSERT_EQ(LENGTH(arr), 5);
}

TEST(yesno_macro)
{
	ASSERT_STR_EQ(YESNO(1), "yes");
	ASSERT_STR_EQ(YESNO(0), "no");
}

TEST(size_hints_macros)
{
	struct swm_win	w;

	init_test_env();
	init_test_win(&w);
	w.sh.flags = SWM_SH_P_MIN_SIZE | SWM_SH_P_MAX_SIZE | SWM_SH_P_RESIZE_INC;
	w.sh.min_width = 80;
	w.sh.min_height = 24;
	w.sh.max_width = 3840;
	w.sh.max_height = 2160;
	w.sh.width_inc = 8;
	w.sh.height_inc = 16;

	ASSERT(SH_MIN(&w));
	ASSERT(SH_MAX(&w));
	ASSERT(SH_INC(&w));
	ASSERT(!SH_POS(&w));
	ASSERT_EQ(SH_MIN_W(&w), 80);
	ASSERT_EQ(SH_MIN_H(&w), 24);
	ASSERT_EQ(SH_MAX_W(&w), 3840);
	ASSERT_EQ(SH_MAX_H(&w), 2160);
	ASSERT_EQ(SH_INC_W(&w), 8);
	ASSERT_EQ(SH_INC_H(&w), 16);
}

TEST(gravity_constants)
{
	/* Verify gravity constants match XCB values. */
	ASSERT_EQ(SWM_GRAVITY_FORGET, 0);
	ASSERT_EQ(SWM_GRAVITY_NORTH_WEST, 1);
	ASSERT_EQ(SWM_GRAVITY_CENTER, 5);
	ASSERT_EQ(SWM_GRAVITY_STATIC, 10);
}

/* Regression: string literal free() crash. */
TEST(regression_mark_globals_not_literals)
{
	struct swm_ctx	*c;

	/*
	 * After init + shutdown, mark globals must be NULL (freed).
	 * Previously they were string literals, and free() on them
	 * was UB (crash on some implementations).
	 */
	c = swm_init();
	swm_shutdown(c);

	ASSERT(focus_mark_none == NULL);
	ASSERT(stack_mark_floating == NULL);
}

/* Regression: bar_argv must be a static array, not a NULL pointer. */
TEST(regression_bar_argv_addressable)
{
	/* Taking the address of bar_argv must not segfault. */
	char	**p = bar_argv;

	ASSERT(p != NULL);	/* Array address is never NULL. */
	ASSERT(p[0] == NULL);
}

/* --- Session config tests ------------------------------------------------- */

TEST(session_lookup_null_name)
{
	init_test_env();
	ASSERT(session_lookup(&test_screen, NULL) == NULL);
}

TEST(session_lookup_not_found)
{
	init_test_env();
	ASSERT(session_lookup(&test_screen, "nonexistent") == NULL);
}

TEST(session_lookup_found)
{
	struct swm_session	*ss;
	char			*emsg = NULL;

	init_test_env();
	ss = session_find_or_create(&test_screen, "test", &emsg);
	ASSERT(ss != NULL);
	ASSERT(emsg == NULL);
	ASSERT(session_lookup(&test_screen, "test") == ss);
	/* Case-insensitive. */
	ASSERT(session_lookup(&test_screen, "TEST") == ss);
	session_cfg_cleanup(&test_screen);
}

TEST(session_find_or_create_new)
{
	struct swm_session	*ss;
	char			*emsg = NULL;

	init_test_env();
	ss = session_find_or_create(&test_screen, "mysession", &emsg);
	ASSERT(ss != NULL);
	ASSERT(emsg == NULL);
	ASSERT_STR_EQ(ss->name, "mysession");
	ASSERT_EQ(ss->isolation, SWM_SESSION_NONE);
	ASSERT_EQ(ss->net, SWM_SESSION_NET_NONE);
	ASSERT(ss->rootfs == NULL);
	ASSERT(ss->daemon_path == NULL);
	ASSERT_EQ(ss->nmounts, 0);
	session_cfg_cleanup(&test_screen);
}

TEST(session_find_or_create_existing)
{
	struct swm_session	*ss1, *ss2;
	char			*emsg = NULL;

	init_test_env();
	ss1 = session_find_or_create(&test_screen, "dup", &emsg);
	ASSERT(ss1 != NULL);
	ss2 = session_find_or_create(&test_screen, "dup", &emsg);
	ASSERT(ss2 == ss1);
	session_cfg_cleanup(&test_screen);
}

TEST(session_find_or_create_empty_name)
{
	struct swm_session	*ss;
	char			*emsg = NULL;

	init_test_env();
	ss = session_find_or_create(&test_screen, "", &emsg);
	ASSERT(ss == NULL);
	ASSERT(emsg != NULL);
	free(emsg);
}

TEST(session_find_or_create_null_name)
{
	struct swm_session	*ss;
	char			*emsg = NULL;

	init_test_env();
	ss = session_find_or_create(&test_screen, NULL, &emsg);
	ASSERT(ss == NULL);
	ASSERT(emsg != NULL);
	free(emsg);
}

TEST(session_find_or_create_long_name)
{
	struct swm_session	*ss;
	char			*emsg = NULL;
	char			 longname[SWM_SESSION_NAME_MAX + 1];

	init_test_env();
	memset(longname, 'a', sizeof(longname) - 1);
	longname[sizeof(longname) - 1] = '\0';
	ss = session_find_or_create(&test_screen, longname, &emsg);
	ASSERT(ss == NULL);
	ASSERT(emsg != NULL);
	free(emsg);
}

TEST(session_cfg_init_cleanup_lifecycle)
{
	struct swm_session	*ss;
	char			*emsg = NULL;

	init_test_env();
	/* Create a session with allocated fields. */
	ss = session_find_or_create(&test_screen, "lifecycle", &emsg);
	ASSERT(ss != NULL);
	ss->rootfs = strdup("/var/rootfs");
	ss->daemon_path = strdup("/usr/bin/scrotwmd");
	/* Cleanup must free all without crashing. */
	session_cfg_cleanup(&test_screen);
	/* Re-init must leave an empty list. */
	session_cfg_init(&test_screen);
	ASSERT(TAILQ_EMPTY(&test_screen.sessions));
	session_cfg_cleanup(&test_screen);
}

TEST(session_host_name_marked)
{
	struct swm_session	*ss;
	char			*emsg = NULL;

	init_test_env();
	/* The reserved name is marked host, case-insensitively. */
	ss = session_find_or_create(&test_screen, "host", &emsg);
	ASSERT(ss != NULL);
	ASSERT_EQ(ss->host, 1);
	ASSERT(session_find_or_create(&test_screen, "HOST", &emsg) == ss);
	/* A normal session is not host. */
	ss = session_find_or_create(&test_screen, "work", &emsg);
	ASSERT(ss != NULL);
	ASSERT_EQ(ss->host, 0);
	session_cfg_cleanup(&test_screen);
}

TEST(ws_spawn_session_uses_workspace)
{
	struct swm_session	*c;
	char			*emsg = NULL;

	init_test_env();
	c = session_find_or_create(&test_screen, "work", &emsg);
	test_ws.session = c;
	ASSERT(ws_spawn_session(&test_ws) == c);
	session_cfg_cleanup(&test_screen);
}

TEST(ws_spawn_session_falls_to_default)
{
	struct swm_session	*c;
	char			*emsg = NULL;

	init_test_env();
	c = session_find_or_create(&test_screen, "work", &emsg);
	test_ws.session = NULL;			/* unnamed workspace */
	test_screen.session_default = c;	/* takes the default */
	ASSERT(ws_spawn_session(&test_ws) == c);
	session_cfg_cleanup(&test_screen);
}

TEST(ws_spawn_session_none_without_default)
{
	init_test_env();
	test_ws.session = NULL;
	test_screen.session_default = NULL;
	/* No workspace session and no default: nothing to route to. */
	ASSERT(ws_spawn_session(&test_ws) == NULL);
	/* A NULL workspace is safe too. */
	ASSERT(ws_spawn_session(NULL) == NULL);
}

/* +E: the workspace's session, "default" for session_default, else none. */
TEST(bar_session_of_workspace)
{
	struct swm_session	*ab, *dev;
	char			*emsg = NULL, out[SWM_BAR_MAX];
	char			 fmt[] = "marco:+E:+I";

	init_test_env();
	test_ws.idx = 3;
	ab = session_find_or_create(&test_screen, "ab", &emsg);
	dev = session_find_or_create(&test_screen, "development", &emsg);
	test_screen.session_default = ab;
	test_ws.session = NULL;
	memset(out, 0, sizeof(out));
	bar_replace(fmt, out, &test_region, sizeof(out));
	ASSERT_STR_EQ(out, "marco:default:4");
	test_ws.session = dev;
	memset(out, 0, sizeof(out));
	bar_replace(fmt, out, &test_region, sizeof(out));
	ASSERT_STR_EQ(out, "marco:development:4");
	/* Named the default by its workspace: still the default. */
	test_ws.session = ab;
	memset(out, 0, sizeof(out));
	bar_replace(fmt, out, &test_region, sizeof(out));
	ASSERT_STR_EQ(out, "marco:default:4");
	/* A name with the bar's markup in it: escaped, as +D. */
	test_ws.session = session_find_or_create(&test_screen, "a+b", &emsg);
	memset(out, 0, sizeof(out));
	bar_replace(fmt, out, &test_region, sizeof(out));
	ASSERT_STR_EQ(out, "marco:a++b:4");
	test_ws.session = NULL;
	test_screen.session_default = NULL;
	memset(out, 0, sizeof(out));
	bar_replace(fmt, out, &test_region, sizeof(out));
	ASSERT_STR_EQ(out, "marco::4");
	session_cfg_cleanup(&test_screen);
}

TEST(session_default_cleared_on_cleanup)
{
	struct swm_session	*c;
	char			*emsg = NULL;

	init_test_env();
	c = session_find_or_create(&test_screen, "work", &emsg);
	test_screen.session_default = c;
	session_cfg_cleanup(&test_screen);
	/* The default pointed into the freed list. */
	ASSERT(test_screen.session_default == NULL);
}

TEST(session_default_cleared_on_reload_reset)
{
	struct swm_session	*c;
	char			*emsg = NULL;

	init_test_env();
	c = session_find_or_create(&test_screen, "work", &emsg);
	test_screen.session_default = c;
	test_ws.session = c;
	session_cfg_reload_reset(&test_screen);
	/*
	 * A reload starts from nothing named: the re-parse restores the
	 * default, and one that drops it must leave it gone.  The sessions
	 * themselves survive (a launched daemon still references them).
	 */
	ASSERT(test_screen.session_default == NULL);
	ASSERT(session_lookup(&test_screen, "work") == c);
	session_cfg_cleanup(&test_screen);
}

TEST(setconfsessiondefault_selector_rejected)
{
	char	*emsg = NULL;
	int	 rv;

	rv = setconfsessiondefault(SWM_ASOP_BASIC, "1", "work", 0, &emsg);
	ASSERT_EQ(rv, 1);
	ASSERT(emsg != NULL);
	free(emsg);
}

TEST(setconfsessiondefault_missing_value)
{
	char	*emsg = NULL;
	int	 rv;

	rv = setconfsessiondefault(SWM_ASOP_BASIC, NULL, NULL, 0, &emsg);
	ASSERT_EQ(rv, 1);
	ASSERT(emsg != NULL);
	free(emsg);
	emsg = NULL;

	rv = setconfsessiondefault(SWM_ASOP_BASIC, NULL, "", 0, &emsg);
	ASSERT_EQ(rv, 1);
	ASSERT(emsg != NULL);
	free(emsg);
}

TEST(swm_frame_clip_geometry)
{
	int	x, y, w, h;

	/* Fully inside: unchanged, overlap = 1. */
	x = 10; y = 20; w = 100; h = 50;
	ASSERT_EQ(swm_frame_clip(&x, &y, &w, &h, 1280, 800), 1);
	ASSERT_EQ(x, 10); ASSERT_EQ(y, 20); ASSERT_EQ(w, 100); ASSERT_EQ(h, 50);

	/* Overruns right/bottom: clamped to the frame, still shown. */
	x = 1000; y = 700; w = 400; h = 400;
	ASSERT_EQ(swm_frame_clip(&x, &y, &w, &h, 1280, 800), 1);
	ASSERT_EQ(x, 1000); ASSERT_EQ(y, 700);
	ASSERT_EQ(w, 280); ASSERT_EQ(h, 100);

	/* Negative origin: clamped to 0, width/height reduced. */
	x = -30; y = -10; w = 100; h = 100;
	ASSERT_EQ(swm_frame_clip(&x, &y, &w, &h, 1280, 800), 1);
	ASSERT_EQ(x, 0); ASSERT_EQ(y, 0); ASSERT_EQ(w, 70); ASSERT_EQ(h, 90);

	/* A tall window on a shorter (clamped) frame: the black case. */
	x = 0; y = 24; w = 1280; h = 776;
	ASSERT_EQ(swm_frame_clip(&x, &y, &w, &h, 1280, 720), 1);
	ASSERT_EQ(x, 0); ASSERT_EQ(y, 24); ASSERT_EQ(w, 1280); ASSERT_EQ(h, 696);

	/* Fully outside (past the right edge): no overlap. */
	x = 1280; y = 0; w = 100; h = 100;
	ASSERT_EQ(swm_frame_clip(&x, &y, &w, &h, 1280, 800), 0);

	/* Degenerate/empty rect: no overlap. */
	x = 0; y = 0; w = 0; h = 100;
	ASSERT_EQ(swm_frame_clip(&x, &y, &w, &h, 1280, 800), 0);
}

TEST(setconfsessiondefault_null_ctx_succeeds)
{
	struct swm_ctx		*saved_ctx;
	char			*emsg = NULL;
	int			 rv;

	saved_ctx = ctx;
	ctx = NULL;
	rv = setconfsessiondefault(SWM_ASOP_BASIC, NULL, "work", 0, &emsg);
	ctx = saved_ctx;
	ASSERT_EQ(rv, 0);
	ASSERT(emsg == NULL);
}

TEST(setconfwssession_missing_selector)
{
	char	*emsg = NULL;
	int	 rv;

	rv = setconfwssession(SWM_ASOP_BASIC, NULL, "s1", 0, &emsg);
	ASSERT_EQ(rv, 1);
	ASSERT(emsg != NULL);
	free(emsg);
}

TEST(setconfwssession_empty_selector)
{
	char	*emsg = NULL;
	int	 rv;

	rv = setconfwssession(SWM_ASOP_BASIC, "", "s1", 0, &emsg);
	ASSERT_EQ(rv, 1);
	ASSERT(emsg != NULL);
	free(emsg);
}

TEST(setconfwssession_invalid_workspace)
{
	char	*emsg = NULL;
	int	 rv;

	rv = setconfwssession(SWM_ASOP_BASIC, "0", "s1", 0, &emsg);
	ASSERT_EQ(rv, 1);
	ASSERT(emsg != NULL);
	free(emsg);
	emsg = NULL;

	rv = setconfwssession(SWM_ASOP_BASIC, "abc", "s1", 0, &emsg);
	ASSERT_EQ(rv, 1);
	ASSERT(emsg != NULL);
	free(emsg);
	emsg = NULL;

	rv = setconfwssession(SWM_ASOP_BASIC, "999", "s1", 0, &emsg);
	ASSERT_EQ(rv, 1);
	ASSERT(emsg != NULL);
	free(emsg);
}

TEST(setconfwssession_missing_value)
{
	char	*emsg = NULL;
	int	 rv;

	rv = setconfwssession(SWM_ASOP_BASIC, "1", NULL, 0, &emsg);
	ASSERT_EQ(rv, 1);
	ASSERT(emsg != NULL);
	free(emsg);
	emsg = NULL;

	rv = setconfwssession(SWM_ASOP_BASIC, "1", "", 0, &emsg);
	ASSERT_EQ(rv, 1);
	ASSERT(emsg != NULL);
	free(emsg);
}

TEST(setconfwssession_null_ctx_succeeds)
{
	struct swm_ctx		*saved_ctx;
	char			*emsg = NULL;
	int			 rv;

	/* With ctx == NULL (no screens), should return success. */
	saved_ctx = ctx;
	ctx = NULL;
	rv = setconfwssession(SWM_ASOP_BASIC, "1", "s1", 0, &emsg);
	ctx = saved_ctx;
	ASSERT_EQ(rv, 0);
	ASSERT(emsg == NULL);
}

/* --- win_focus_on_map ------------------------------------------------------ */

TEST(focus_on_map_quirks)
{
	struct swm_workspace	ws;
	struct swm_win		a, b;

	memset(&ws, 0, sizeof(ws));
	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	TAILQ_INIT(&ws.winlist);

	/* Default: focus on map. */
	a.ws = &ws;
	ASSERT(win_focus_on_map(&a));

	/* NOFOCUSONMAP wins. */
	a.quirks = SWM_Q_NOFOCUSONMAP;
	ASSERT(!win_focus_on_map(&a));
	a.quirks = 0;

	/* FOCUSONMAP_SINGLE: focus only the first of its class. */
	a.quirks = SWM_Q_FOCUSONMAP_SINGLE;
	a.class_name = (char *)"term";
	TAILQ_INSERT_TAIL(&ws.winlist, &a, entry);
	ASSERT(win_focus_on_map(&a));

	b.ws = &ws;
	b.mapped = true;
	b.class_name = (char *)"term";
	TAILQ_INSERT_TAIL(&ws.winlist, &b, entry);
	ASSERT(!win_focus_on_map(&a));

	/* Different class does not block. */
	b.class_name = (char *)"editor";
	ASSERT(win_focus_on_map(&a));
}

TEST(focus_on_map_other_region)
{
	struct swm_screen	s;
	struct swm_region	r1, r2;
	struct swm_workspace	ws1, ws4, ws3;
	struct swm_win		a;

	memset(&s, 0, sizeof(s));
	memset(&r1, 0, sizeof(r1));
	memset(&r2, 0, sizeof(r2));
	memset(&ws1, 0, sizeof(ws1));
	memset(&ws4, 0, sizeof(ws4));
	memset(&ws3, 0, sizeof(ws3));
	memset(&a, 0, sizeof(a));
	TAILQ_INIT(&ws1.winlist);
	TAILQ_INIT(&ws4.winlist);
	TAILQ_INIT(&ws3.winlist);

	/* Two screens: ws1 on one, ws4 on the other, focused; ws3 unseen. */
	r1.ws = &ws1;
	ws1.r = &r1;
	r2.ws = &ws4;
	ws4.r = &r2;
	s.r_focus = &r2;
	a.s = &s;

	/* On the focused region's workspace: focus. */
	a.ws = &ws4;
	ASSERT(win_focus_on_map(&a));

	/* On the other screen's workspace: none. */
	a.ws = &ws1;
	ASSERT(!win_focus_on_map(&a));

	/* On a workspace no region shows: none. */
	a.ws = &ws3;
	ASSERT(!win_focus_on_map(&a));

	/* No focused region yet: the quirks alone decide. */
	s.r_focus = NULL;
	ASSERT(win_focus_on_map(&a));
}

/* win_iconified_each's collector: the handles, in the order given. */
static void
iconified_put(struct swm_win *w, void *arg)
{
	unsigned long	*h = arg;

	while (*h != 0)
		h++;
	*h = w->handle;
}

TEST(iconified_each_filter_and_order)
{
	struct swm_screen	 s;
	struct swm_region	 root, r;
	struct swm_workspace	 ws0, ws1, ws2;
	struct swm_win		 w[5];
	unsigned long		 h[8], e[8];
	int			 i, n;

	memset(&s, 0, sizeof(s));
	memset(&root, 0, sizeof(root));
	memset(&r, 0, sizeof(r));
	memset(&ws0, 0, sizeof(ws0));
	memset(&ws1, 0, sizeof(ws1));
	memset(&ws2, 0, sizeof(ws2));
	memset(w, 0, sizeof(w));
	TAILQ_INIT(&ws0.winlist);
	TAILQ_INIT(&ws1.winlist);
	TAILQ_INIT(&ws2.winlist);
	TAILQ_INIT(&s.iconified);

	/* ws0 the free windows' (the root region's), ws1 shown, ws2 not. */
	root.s = r.s = &s;
	root.ws = &ws0;
	r.ws = &ws1;
	ws1.r = &r;
	s.r = &root;
	s.r_focus = &r;

	/*
	 * 1 on ws1, 2 on ws2, 3 free, 5 on ws1, all iconified in that
	 * order; 4 on ws1 is not.
	 */
	for (i = 0; i < 5; i++) {
		w[i].s = &s;
		w[i].handle = (unsigned long)i + 1;
		w[i].ws = i == 1 ? &ws2 : i == 2 ? &ws0 : &ws1;
		TAILQ_INSERT_TAIL(&w[i].ws->winlist, &w[i], entry);
		if (i == 3)
			continue;
		ewmh_apply_flags(&w[i], w[i].ewmh_flags | SWM_F_HIDDEN);
	}

	/* By workspace: ws1's in its order, then the free one. */
	uniconify_order = SWM_ORDER_WORKSPACE;
	memset(h, 0, sizeof(h));
	win_iconified_each(&r, iconified_put, h);
	ASSERT(h[0] == 1 && h[1] == 5 && h[2] == 3 && h[3] == 0);

	/* By when: ws1's and the free one, never ws2's nor a shown one. */
	uniconify_order = SWM_ORDER_EARLIEST;
	memset(e, 0, sizeof(e));
	win_iconified_each(&r, iconified_put, e);
	ASSERT(e[0] == 1 && e[1] == 3 && e[2] == 5 && e[3] == 0);
	n = 3;

	/* Earliest and latest: one order, each the other's reverse. */
	uniconify_order = SWM_ORDER_LATEST;
	memset(h, 0, sizeof(h));
	win_iconified_each(&r, iconified_put, h);
	for (i = 0; i < n; i++)
		ASSERT(h[i] == e[n - 1 - i]);
	ASSERT(h[n] == 0);
	uniconify_order = SWM_ORDER_WORKSPACE;
}

/*
 * maximized_unfocus iconify with no apply given: the maximized window
 * hidden and on the iconified list, the focused one left as it was.
 */
TEST(unfocus_iconify_lists)
{
	struct swm_screen	 s;
	struct swm_workspace	 ws;
	struct swm_win		 w[2];
	int			 i, saved, n;

	memset(&s, 0, sizeof(s));
	memset(&ws, 0, sizeof(ws));
	memset(w, 0, sizeof(w));
	TAILQ_INIT(&ws.winlist);
	TAILQ_INIT(&s.iconified);
	for (i = 0; i < 2; i++) {
		w[i].s = &s;
		w[i].ws = &ws;
		w[i].main = &w[i];
		TAILQ_INSERT_TAIL(&ws.winlist, &w[i], entry);
	}
	w[0].ewmh_flags = SWM_F_MAXIMIZED;

	saved = maximized_unfocus;
	maximized_unfocus = SWM_UNFOCUS_ICONIFY;
	n = swm_apply_unfocus(&ws, &w[1], NULL);
	maximized_unfocus = saved;

	ASSERT_EQ(n, 1);
	ASSERT(HIDDEN(&w[0]) && TAILQ_FIRST(&s.iconified) == &w[0]);
	ASSERT(TAILQ_NEXT(&w[0], iconify_entry) == NULL && !HIDDEN(&w[1]));
}

/* --- Main ----------------------------------------------------------------- */

int
main(void)
{
	tally_unplanned();
	printf("libswm unit tests\n");
	printf("==================\n\n");

	printf("swm_init / swm_shutdown:\n");
	run_swm_init_returns_context();
	run_swm_init_installs_default_keybindings();
	run_ctl_keys_bound();
	run_every_action_has_its_line();
	run_every_default_chord_parses_back();
	run_swm_init_installs_default_quirks();
	run_swm_shutdown_frees_cleanly();
	run_swm_init_double_init_shutdown();

	printf("\nswm_reload_config:\n");
	run_reload_clears_and_reinstalls_defaults();
	run_reload_restores_default_quirks();

	printf("\nConfig parse errors:\n");
	run_conf_clean_file_parses();
	run_conf_unknown_option_stops_the_parse();
	run_conf_missing_equals_stops_the_parse();
	run_conf_unterminated_selector_stops_the_parse();
	run_conf_leading_equals_stops_the_parse();
	run_conf_refused_value_stops_the_parse();
	run_conf_clipboard();
	run_conf_wayland_setenv();
	run_conf_stops_at_the_first_bad_line();
	run_conf_blank_and_comment_lines_are_not_errors();
	run_conf_absent_file_is_not_a_broken_file();

	printf("\nThe keys read before the fork:\n");
	run_conf_dom0_net_values();
	run_conf_early_agrees_with_the_full_parse();
	run_conf_early_bool_agrees_with_the_full_parse();
	run_conf_early_reads_a_key();
	run_conf_early_each_reads_every_line();
	run_conf_early_takes_the_longest_net_ntp();

	printf("\nTwo screens:\n");
	run_viewer_lines();
	run_workspace_keys_reach_every_screen();

	printf("\nColors:\n");
	run_color_parse_forms();
	run_color_defaults_are_spectrwms();
	run_color_fallback_follows_the_config();
	run_color_selector_is_a_screen();
	run_color_list_and_add();
	run_color_bad_changes_nothing();
	run_color_list_entries_trimmed();
	run_color_reload_restores_defaults();
	run_color_rgb_for_a_program();
	run_color_without_a_screen();

	printf("\nWindow predicates:\n");
	run_win_floating_default_is_false();
	run_win_floating_with_ewmh_untiled();
	run_win_floating_with_ewmh_fullscreen();
	run_win_floating_with_ewmh_maximized();
	run_win_floating_with_ewmh_above();
	run_win_floating_transient();
	run_win_floating_notile_quirk();
	run_win_floating_dock_type();
	run_win_floating_ws_floating_layout();
	run_win_tiled_default();
	run_win_tiled_hidden_is_false();
	run_win_tiled_floating_is_false();
	run_win_tiled_desktop_is_false();
	run_win_focused_no_screen_focus();
	run_win_focused_is_focus();
	run_win_focused_different_win();
	run_win_transient_null_parent();
	run_win_transient_with_parent();
	run_win_notile_transient();
	run_pointer_focus_modal_keeps_focus();
	run_pointer_focus_modal_closed();
	run_pointer_focus_modal_other_ws();
	run_pointer_focus_x11_modal();
	run_win_notile_quirk();
	run_win_notile_normal();
	run_win_main_self();
	run_win_main_other();
	run_win_related_same_leader();
	run_win_related_different_leaders();
	run_win_related_null_args();
	run_win_border_bordered();
	run_win_border_not_bordered();
	run_win_raised_focus_raise();
	run_win_raised_always_raise_focused();
	run_win_raised_normal();

	printf("\nWorkspace predicates:\n");
	run_ws_floating_default_is_false();
	run_ws_floating_with_notile_layout();
	run_ws_focused_is_true();
	run_ws_focused_no_region();
	run_ws_maponfocus_false();
	run_ws_maponfocus_true();
	run_ws_maxstack_true();
	run_ws_maxstack_false();
	run_ws_maxstack_prior_true();
	run_ws_maxstack_prior_false();

	printf("\nEWMH flag macros:\n");
	run_ewmh_maximized_vert();
	run_ewmh_maximized_horz();
	run_ewmh_fullscreen();
	run_ewmh_hidden();
	run_ewmh_above();
	run_ewmh_below();
	run_ewmh_focused();
	run_ewmh_maximized_combined();

	printf("\nWindow type macros:\n");
	run_window_type_desktop();
	run_window_type_dock();
	run_window_type_dialog();

	printf("\nInline predicates:\n");
	run_win_noinput_no_focus_no_take();
	run_win_noinput_accepts_focus();
	run_win_noinput_take_focus();
	run_win_urgent_with_urgent_flag();
	run_win_urgent_with_demands_attention();
	run_win_urgent_suppressed_by_quirk();
	run_win_urgent_not_urgent();

	printf("\nKeybindings:\n");
	run_binding_lookup_default_return();
	run_binding_lookup_missing();
	run_binding_open_here();
	run_binding_save_copy_out();
	run_binding_remove_clears_entry();
	run_binding_insert_custom();
	run_binding_count_default_keys();
	run_binding_modkey_update();
	run_binding_modkey_control_exhaustive();
	run_binding_number_row_ws();
	run_binding_modkey_control_folds();
	run_binding_panel_parses();

	printf("\nBinding action classification:\n");
	run_structural_focus_actions();
	run_structural_workspace_actions();
	run_structural_layout_actions();
	run_structural_lifecycle_actions();
	run_structural_region_actions();
	run_structural_misc_actions();
	run_window_specific_kill_close();
	run_window_specific_geometry();
	run_window_specific_swap_raise();
	run_window_specific_misc();
	run_window_specific_invalid();

	printf("\nQuirks:\n");
	run_quirk_default_count();
	run_quirk_insert_and_free();
	run_quirk_clear();
	run_parsequirks_float();
	run_parsequirks_multiple();
	run_parsequirks_none();

	printf("\nLayout:\n");
	run_layout_order_reset_populates();
	run_layout_order_default_count();
	run_layouts_names();
	run_layouts_flags();
	run_layouts_have_stack_functions();
	run_count_win_empty();
	run_count_win_tiled();
	run_count_win_floating();
	run_count_win_iconic();

	printf("\nGeometry:\n");
	run_geometry_macros();
	run_swapxy();
	run_get_boundary_with_region();

	printf("\nConfig defaults:\n");
	run_bar_script();
	run_config_defaults();
	run_config_words();
	run_mark_globals_are_null();
	run_bar_argv_is_array_with_null();

	printf("\nSpawns:\n");
	run_spawn_find_returns_null_for_unknown();
	run_spawn_find_after_insert();
	run_spawn_insert_and_find();
	run_spawn_clear();

	printf("\nWorkspace:\n");
	run_workspace_lookup_exists();
	run_workspace_lookup_missing();

	printf("\nFocus:\n");
	run_get_ws_focus_returns_focus();
	run_get_ws_focus_null();
	run_set_ws_focus();
	run_set_ws_focus_layers();
	run_set_ws_focus_null();

	printf("\nConfig utilities:\n");
	run_cleanopt_trims_trailing_whitespace();
	run_cleanopt_trims_leading_whitespace();
	run_cleanopt_empty_string();
	run_expand_tilde_no_tilde();
	run_expand_tilde_with_tilde();

	printf("\nMisc / macros:\n");
	run_length_macro();
	run_yesno_macro();
	run_size_hints_macros();
	run_gravity_constants();

	printf("\nRegressions:\n");
	run_regression_mark_globals_not_literals();
	run_regression_bar_argv_addressable();

	printf("\nSession config:\n");
	run_session_lookup_null_name();
	run_session_lookup_not_found();
	run_session_lookup_found();
	run_session_find_or_create_new();
	run_session_find_or_create_existing();
	run_session_find_or_create_empty_name();
	run_session_find_or_create_null_name();
	run_session_find_or_create_long_name();
	run_session_cfg_init_cleanup_lifecycle();
	run_session_host_name_marked();
	run_ws_spawn_session_uses_workspace();
	run_ws_spawn_session_falls_to_default();
	run_ws_spawn_session_none_without_default();
	run_bar_session_of_workspace();
	run_session_default_cleared_on_cleanup();
	run_session_default_cleared_on_reload_reset();
	run_swm_frame_clip_geometry();
	run_setconfsessiondefault_selector_rejected();
	run_setconfsessiondefault_missing_value();
	run_setconfsessiondefault_null_ctx_succeeds();
	run_setconfwssession_missing_selector();
	run_setconfwssession_empty_selector();
	run_setconfwssession_invalid_workspace();
	run_setconfwssession_missing_value();
	run_setconfwssession_null_ctx_succeeds();

	printf("\nwin_focus_on_map quirks:\n");
	run_focus_on_map_quirks();
	run_focus_on_map_other_region();

	printf("\nwin_iconified_each:\n");
	run_iconified_each_filter_and_order();
	run_unfocus_iconify_lists();

	return (tally_done());
}
