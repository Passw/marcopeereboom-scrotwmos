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
 * swmtool plan -- interactively answer the install questions and write the
 * plan (answer) file that `swmtool install` consumes.  It asks, defaults
 * sensibly, validates through the SAME parser the install uses (answer_parse,
 * one source of truth), and writes a flat key = value file.
 *
 * The LUKS passphrase never lands in the plan: it is entered at install time
 * (--passphrase-file), and a world's password at install time.  A dom0
 * plan carries no secret, but a plan that names a decoy tells there is one:
 * keep it private.  A byol plan DOES carry an offline-crackable login hash in
 * password_hash -- the file is written 0600 and the tool warns that such a
 * plan is a secret, not a shareable artifact.
 */

#include "installer/appliance.h"
#include "installer/install.h"
#include "installer/provision.h"	/* provision_pass_ok */
#include "lib/libsession/gpu.h"

#include <sys/stat.h>		/* fchmod on the plan file */
#include <sys/utsname.h>	/* the repodata's arch */
#include <sys/wait.h>

#include <dirent.h>		/* suggest zones in a region */
#include <limits.h>		/* PATH_MAX */
#include <err.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

/* crypt(3) prototype lives in <unistd.h> on musl, <crypt.h> on glibc. */
#if defined(__GLIBC__)
#include <crypt.h>
#endif

/* The worlds a wizard's dom0 always has: ask_worlds asks an A/B first. */
#define WIZARD_DOM0_WORLDS_MIN	1
/*
 * The longest secret asked for: what musl's crypt(3) takes for a $6$
 * (SHA-512) hash, every secret held to it; a longer line is refused.
 */
#define ASK_SECRET_MAX	256
/* A prompt built of a list, the package sets' (ask_sets). */
#define ASK_PROMPT_MAX	512

/* Read a line from stdin into a malloc'd string (newline stripped).  Returns
 * NULL on EOF.  On empty input returns a copy of def (which may be NULL). */
static char *
ask(const char *prompt, const char *def)
{
	char	*line = NULL;
	size_t	 cap = 0;
	ssize_t	 n;

	if (def != NULL && *def != '\0')
		printf("%s [%s]: ", prompt, def);
	else
		printf("%s: ", prompt);
	fflush(stdout);

	n = getline(&line, &cap, stdin);
	if (n < 0) {			/* EOF */
		free(line);
		return (NULL);
	}
	if (n > 0 && line[n - 1] == '\n')
		line[n - 1] = '\0';
	if (line[0] == '\0') {		/* empty -> the default */
		char	*d;

		free(line);
		d = strdup(def != NULL ? def : "");
		if (d == NULL)
			err(1, "strdup");
		return (d);
	}
	return (line);
}

/*
 * A line to whoever answers, on stderr: the wizard's refusals and notes,
 * with no program name before them -- the media's text names no tool.
 */
static void __attribute__((format(printf, 1, 2)))
say(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	(void)vfprintf(stderr, fmt, ap);
	va_end(ap);
	(void)fputc('\n', stderr);
}

/* ask, for rescue's questions as the wizard's. */
char *
ask_line(const char *prompt, const char *def)
{
	return (ask(prompt, def));
}

/* Ask until the answer is one of a NULL-terminated choice list. */
char *
ask_choice(const char *prompt, const char *const *choices, const char *def)
{
	char		*ans;
	int		 i, ok;
	size_t		 off = 0;
	char		 buf[256];

	buf[0] = '\0';
	for (i = 0; choices[i] != NULL; i++) {
		int	w = snprintf(buf + off, sizeof(buf) - off, "%s%s",
		    choices[i], choices[i + 1] != NULL ? "/" : "");

		if (w < 0 || (size_t)w >= sizeof(buf) - off)
			break;			/* truncate, never overflow */
		off += (size_t)w;
	}
	for (;;) {
		char	 p[300];

		(void)snprintf(p, sizeof(p), "%s (%s)", prompt, buf);
		ans = ask(p, def);
		if (ans == NULL)
			errx(1, "aborted");
		for (i = 0, ok = 0; choices[i] != NULL; i++)
			if (strcmp(ans, choices[i]) == 0) { ok = 1; break; }
		if (ok)
			return (ans);
		say("please answer one of: %s", buf);
		free(ans);
	}
}

/* The disk step: always show every disk, default the biggest blank one,
 * require a pick.  Returns a /dev path. */
static char *
ask_disk(const char *sysroot, const char *devroot)
{
	struct blockdev	 devs[INSTALL_DISKS_MAX];
	int		 n, i, big = -1;
	char		*path;

	n = block_scan(sysroot, devroot, devs, sizeof(devs) / sizeof(devs[0]));
	if (n <= 0)
		errx(1, "no block devices found under %s", sysroot);

	/*
	 * Each disk by its bus, its model and what is on it: names move
	 * between boots, these do not, and they tell the stick this runs
	 * from and an install from the target disk.
	 */
	printf("\nDisks (name, size, bus, model, what is on it):\n");
	for (i = 0; i < n; i++) {
		double	gib = (double)devs[i].size / (1024.0 * 1024.0 * 1024.0);

		printf("  %-8s %7.1f GiB  %-6s %-24s%s%s\n", devs[i].name, gib,
		    devs[i].bus[0] != '\0' ? devs[i].bus : "-",
		    devs[i].model[0] != '\0' ? devs[i].model : "-",
		    devs[i].removable ? "  removable" : "",
		    devs[i].media ? "  THIS STICK: the install media, "
		    "not a target" : devs[i].install ? "  scrotwmos install "
		    "[has data]" : devs[i].has_parts ? "  [has data]" :
		    "  blank");
		/*
		 * The default must never preselect a disk that already holds
		 * data -- one Enter would target it for a wipe.  Default to the
		 * largest BLANK fixed disk only; if every disk has data, offer
		 * no default and make the operator type the name to be wiped.
		 * A removable disk (a USB stick) is listed, and taken only
		 * when typed by name; the stick this runs from never.
		 */
		if (!devs[i].has_parts && !devs[i].removable &&
		    (big < 0 || devs[i].size > devs[big].size))
			big = i;
	}
	for (;;) {
		char	*pick = ask("\nSelect a disk that will be wiped",
		    big >= 0 ? devs[big].name : NULL);
		char	*name;

		if (pick == NULL)
			errx(1, "aborted");
		if (*pick == '\0') {		/* empty with no default */
			free(pick);
			continue;
		}
		/* sdb or /dev/sdb: the same disk. */
		name = strncmp(pick, "/dev/", 5) == 0 ? pick + 5 : pick;
		for (i = 0; i < n; i++)
			if (strcmp(name, devs[i].name) == 0)
				break;
		if (i == n)
			say("'%s' is not one of the listed disks", pick);
		else if (devs[i].media)
			say("%s: the install media, the stick this runs "
			    "from: never a target", devs[i].name);
		else {
			if (asprintf(&path, "/dev/%s", devs[i].name) < 0)
				err(1, "asprintf");
			free(pick);
			return (path);
		}
		free(pick);
	}
}

/* Saved terminal state while echo is off, so a terminating signal during the
 * read can restore it before dying instead of leaving the operator's terminal
 * echo-disabled.  Ctrl-C is no terminating signal here: it ends the read
 * (no SA_RESTART), and the prompt gives nothing, as at EOF -- the install
 * then refuses before the disk, and says it wrote nothing. */
static struct termios		secret_tio;
static volatile sig_atomic_t	secret_tio_off, secret_intr;

static void
secret_onsig(int sig)
{
	if (sig == SIGINT) {
		secret_intr = 1;
		return;
	}
	if (secret_tio_off)
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &secret_tio);
	(void)signal(sig, SIG_DFL);	/* default action, right exit status */
	(void)raise(sig);
}

/*
 * Read a passphrase with echo off; caller wipes and frees.  Read into one
 * buffer of ASK_SECRET_MAX, never grown -- a buffer realloc'd would leave
 * the secret in the heap it freed -- and a longer line is wiped and
 * refused.  A NUL typed is refused too: past it strlen would not reach
 * what was stored, so a caller's wipe of strlen bytes would leave it (and
 * crypt would take the secret cut short).  NULL on EOF, or on a line too
 * long or holding a NUL (said).
 */
char *
ask_secret(const char *prompt)
{
	struct sigaction old_int, old_term, old_quit, sa;
	struct termios	 raw;
	char		*line;
	size_t		 n = 0;
	int		 c = EOF, tty = isatty(STDIN_FILENO), over = 0, nul = 0;

	if ((line = malloc(ASK_SECRET_MAX + 1)) == NULL)
		err(1, "malloc");
	printf("%s: ", prompt);
	fflush(stdout);
	secret_intr = 0;
	if (tty && tcgetattr(STDIN_FILENO, &secret_tio) == 0) {
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = secret_onsig;
		(void)sigaction(SIGINT, &sa, &old_int);
		(void)sigaction(SIGTERM, &sa, &old_term);
		(void)sigaction(SIGQUIT, &sa, &old_quit);
		raw = secret_tio;
		raw.c_lflag &= ~(tcflag_t)ECHO;
		secret_tio_off = 1;
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
	}
	while (!secret_intr && (c = getchar()) != EOF && c != '\n') {
		if (c == '\0')
			nul = 1;	/* read to its end, refuse it */
		else if (n == ASK_SECRET_MAX)
			over = 1;	/* read to its end, keep no more */
		else
			line[n++] = (char)c;
	}
	line[n] = '\0';
	if (tty && secret_tio_off) {
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &secret_tio);
		secret_tio_off = 0;
		(void)sigaction(SIGINT, &old_int, NULL);
		(void)sigaction(SIGTERM, &old_term, NULL);
		(void)sigaction(SIGQUIT, &old_quit, NULL);
	}
	printf("\n");
	fflush(stdout);		/* before any refusal on stderr */
	if (secret_intr) {
		clearerr(stdin);	/* the read's EINTR, not the end */
		say("interrupted: nothing taken");
	} else if (over)
		say("longer than %d characters: refused", ASK_SECRET_MAX);
	else if (nul)
		say("a NUL character: refused");
	if ((c == EOF && n == 0) || over || nul || secret_intr) {
		explicit_bzero(line, ASK_SECRET_MAX + 1);
		free(line);
		return (NULL);
	}
	return (line);
}

/*
 * byol's one password, the login's, the boot's and the disk's, as its
 * crypt(3) hash: SHA512crypt at INSTALL_HASH_ROUNDS, salt from
 * /dev/urandom.  Prompts twice; refuses a mismatch, and a password the
 * boot prompt cannot type (provision_pass_ok), which install would
 * refuse.  Caller frees.
 */
static char *
ask_password_hash(void)
{
	static const char	 set[] =
	    "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
	static const char	 pre[] = "$6$rounds=" INSTALL_HASH_ROUNDS_S "$";
	unsigned char		 rnd[16];
	char			 salt[sizeof(pre) - 1 + 16 + 1];
	char			*p1, *p2, *hash, *out;
	FILE			*u;
	size_t			 i;

	for (;;) {
		p1 = ask_secret("Password");
		if (p1 == NULL)			/* EOF: abort, do not spin */
			errx(1, "aborted");
		if (!provision_pass_ok(p1)) {
			explicit_bzero(p1, strlen(p1));
			free(p1);
			say("%d to %d characters of printable ASCII: the boot "
			    "prompt types no other", INSTALL_PASSPHRASE_MIN,
			    KEYS_WORLD_PASS_MAX);
			continue;
		}
		p2 = ask_secret("Confirm password");
		if (p2 == NULL) {		/* EOF: abort, do not spin */
			explicit_bzero(p1, strlen(p1));
			free(p1);
			errx(1, "aborted");
		}
		if (strcmp(p1, p2) != 0) {
			explicit_bzero(p1, strlen(p1));
			explicit_bzero(p2, strlen(p2));
			free(p1); free(p2);
			say("passwords did not match");
			continue;
		}
		explicit_bzero(p2, strlen(p2));
		free(p2);
		break;
	}

	u = fopen("/dev/urandom", "rb");
	if (u == NULL || fread(rnd, 1, sizeof(rnd), u) != sizeof(rnd))
		err(1, "read /dev/urandom");
	(void)fclose(u);
	(void)memcpy(salt, pre, sizeof(pre) - 1);
	for (i = 0; i < sizeof(rnd); i++)
		salt[sizeof(pre) - 1 + i] = set[rnd[i] % (sizeof(set) - 1)];
	salt[sizeof(pre) - 1 + sizeof(rnd)] = '\0';

	hash = crypt(p1, salt);
	explicit_bzero(p1, strlen(p1));
	free(p1);
	if (hash == NULL || hash[0] != '$')
		errx(1, "crypt failed");
	out = strdup(hash);
	if (out == NULL)
		err(1, "strdup");
	return (out);
}

/*
 * Complain, loudly, about the problems this appliance does NOT solve yet --
 * so an operator plans around them and nobody mistakes "the install ran" for
 * "the security/ops story is done".  These are gaps still open:
 * complain about the gaps, never about what already works.
 */
static void
warn_deferred(void)
{
	fprintf(stderr, "\nNot done yet:\n");
	fprintf(stderr,
	    "  * TPM sealing: none.  The password is asked at each boot.\n"
	    "  * Recovery key: none.  A forgotten password loses the "
	    "data.\n");
	fprintf(stderr, "  * Backups: none.\n");
}

/*
 * A rejected timezone that names a real region (the part before the last '/'):
 * list that region's actual zones, so "US/CST" answers itself with US/Central,
 * US/Eastern, ....  Best-effort; silent when it cannot help.
 */
static void
suggest_timezones(const char *bad)
{
	char		 region[256], path[512];
	const char	*slash;
	DIR		*d;
	struct dirent	*e;
	int		 shown = 0;

	slash = strrchr(bad, '/');
	if (slash == NULL || (size_t)(slash - bad) >= sizeof(region))
		return;
	memcpy(region, bad, (size_t)(slash - bad));
	region[slash - bad] = '\0';
	if (snprintf(path, sizeof(path), "/usr/share/zoneinfo/%s", region) >=
	    (int)sizeof(path) || (d = opendir(path)) == NULL)
		return;
	while ((e = readdir(d)) != NULL && shown < 24) {
		/* skip '.'/'..' and the non-zone tab/zi files (they have a dot) */
		if (e->d_name[0] == '.' || strchr(e->d_name, '.') != NULL)
			continue;
		printf("%s %s/%s", shown == 0 ? "  try:" : ",", region,
		    e->d_name);
		shown++;
	}
	if (shown > 0)
		printf("\n");
	(void)closedir(d);
}

/*
 * Ask until the answer passes the parser's own check for key, or, when
 * empty_ok, is empty.  Caller frees.
 */
static char *
ask_valid(const char *prompt, const char *def, const char *key,
    int empty_ok, const char *hint)
{
	char	*ans;

	for (;;) {
		if ((ans = ask(prompt, def)) == NULL)
			errx(1, "aborted");
		if ((empty_ok && ans[0] == '\0') || answer_valid(key, ans))
			return (ans);
		say("'%s' will not do: %s", ans, hint);
		free(ans);
	}
}

/* The usernames already given, so no username picks two worlds. */
static char	*taken[INSTALL_WORLDS_MAX * 2];
static size_t	 ntaken;

static int
user_taken(const char *s)
{
	size_t	i;

	for (i = 0; i < ntaken; i++)
		if (strcmp(taken[i], s) == 0)
			return (1);
	return (0);
}

static char *
ask_user(const char *prompt)
{
	char	*u;

	for (;;) {
		u = ask_valid(prompt, NULL, "user", 0, "a lowercase name, "
		    "[a-z][a-z0-9_-], not root or nobody");
		if (!user_taken(u))
			break;
		say("'%s' will not do: it is taken; a username picks one "
		    "world", u);
		free(u);
	}
	if ((taken[ntaken++] = strdup(u)) == NULL)
		err(1, "strdup");
	return (u);
}

/* The worlds' names, so no name is given twice. */
static char	*names[INSTALL_WORLDS_MAX];
static size_t	 nnames;
static char	*vnames[INSTALL_WORLDS_MAX * INSTALL_SESSIONS_MAX];
static size_t	 nvnames;

static int
name_taken(const char *s)
{
	size_t	i;

	for (i = 0; i < nnames; i++)
		if (strcmp(names[i], s) == 0)
			return (1);
	for (i = 0; i < nvnames; i++)
		if (strcmp(vnames[i], s) == 0)
			return (1);
	return (0);
}

/* A new world name, or vm's (empty: NULL); def offered while it is free. */
static char *
ask_world_name(const char *prompt, const char *def, int vm)
{
	char	*name;

	if (def != NULL && name_taken(def))
		def = NULL;
	for (;;) {
		if ((name = ask(prompt, def)) == NULL)
			errx(1, "aborted");
		if (vm && name[0] == '\0') {
			free(name);
			return (NULL);
		}
		if (answer_valid_world_name(name) && !name_taken(name))
			break;
		say("'%s' will not do: a new short name, [a-z][a-z0-9-], "
		    "up to 16, not host", name);
		free(name);
	}
	if (vm)
		vnames[nvnames++] = name;
	else if ((names[nnames++] = strdup(name)) == NULL)
		err(1, "strdup");
	return (name);
}

/*
 * The package sets, a comma list of the parser's one list, which the
 * prompt shows; def the default, key the parser's.  Caller frees.
 */
static char *
ask_sets(const char *def, const char *key)
{
	char		 p[ASK_PROMPT_MAX];
	const char	*s;
	size_t		 i, off;
	int		 w;

	(void)snprintf(p, sizeof(p), "Package sets (");
	for (i = 0, off = strlen(p); (s = answer_pkgset(i)) != NULL; i++) {
		w = snprintf(p + off, sizeof(p) - off, "%s%s)", i > 0 ? "/" :
		    "", s);
		if (w < 0 || (size_t)w >= sizeof(p) - off)
			errx(1, "the package sets: longer than a prompt");
		off += (size_t)w - 1;	/* the ")" is the next one's */
	}
	return (ask_valid(p, def, key, 0, "known sets, each once, comma "
	    "separated"));
}

static int	repo_has(const char *, const char *, const char *, char *,
		    size_t, char *, char **);
static void	repo_done(void);

/*
 * The package sets and other packages of a world or a session, pdef the
 * sets' default.  The other packages one a line until an empty one, each
 * asked again until the list takes it (world_apps: a name, once, 32 at
 * most) and the repo has it (repo_has): never at the end.  Caller frees.
 */
static void
ask_pkgs(const char *pdef, const char *fetch, const char *query,
    const char *repo, char **pk, char **apps)
{
	char	*a, *next, *bad, arch[64];

	*pk = ask_sets(pdef, "world_packages");
	if ((*apps = strdup("")) == NULL)
		err(1, "strdup");
	for (;;) {
		if ((a = ask((*apps)[0] == '\0' ? "Add a package, or Enter for "
		    "none" : "Add another package, or Enter when done",
		    NULL)) == NULL)
			errx(1, "aborted");
		if (a[0] == '\0') {
			free(a);
			return;
		}
		if (asprintf(&next, "%s%s%s", *apps, (*apps)[0] != '\0' ?
		    "," : "", a) < 0)
			err(1, "asprintf");
		if (strchr(a, ',') != NULL || !answer_valid("world_apps",
		    next))
			say("'%s' will not do: a package name not given "
			    "already, 32 at most: letters, digits and ._+-", a);
		else if (!repo_has(fetch, query, repo, arch, sizeof(arch), a,
		    &bad)) {
			/* No name asked: the index itself was not read. */
			if (bad == NULL)
				say("%s: its %s could not be read (the "
				    "network?); Enter asks nothing", repo,
				    arch);
			else
				say("'%s' is not in %s", bad, repo);
		} else {
			free(*apps);
			*apps = next;
			next = NULL;
		}
		free(next);
		free(a);
	}
}

/* The box's GPUs past the display GPU, plan_gpu's word. */
static int	box_gpu;

int
plan_gpu(const char *sys)
{
	struct dev_box	b;
	size_t		g;
	int		r = PLAN_GPU_NONE;

	if (dev_box_read(sys, NULL, &b) == 0 && b.box == GPU_BOX_READ)
		for (g = 0; g < b.ng; g++)
			if ((int)b.g[g].fi != b.disp && r != PLAN_GPU_NVIDIA)
				r = b.fn[b.g[g].fi].vendor == PCI_VENDOR_NVIDIA ?
				    PLAN_GPU_NVIDIA : PLAN_GPU_OTHER;
	dev_box_free(&b);
	return (r);
}

void
plan_ask_gpu(int box, const char *def, char **v, char **pk)
{
	char	*p;

	printf("graphics: the box's held GPU, given whole to this VM for its "
	    "desktop, one VM a boot; compute: that, and CUDA on it; none: "
	    "never.\n");
	if ((*v = ask_choice("Held GPU", answer_gpu_menu, def)) == NULL)
		err(1, "ask_choice");
	if (pk == NULL || box != PLAN_GPU_NVIDIA ||
	    strcmp(*v, "none") == 0 || answer_has_set(*pk, "nvidia"))
		return;
	if (asprintf(&p, "%s%snvidia", *pk, **pk != '\0' ? "," : "") < 0)
		err(1, "asprintf");
	free(*pk);
	*pk = p;
}

/*
 * The sessions beyond the default one, each a VM or a container on
 * workspaces of its own, the default keeping one: an A/B world's
 * sessions, world NULL byol's, whose default is its host.
 * Each its network, its packages (pdef its sets' default), a world
 * session's held GPU (onit: the world's VM has it), and its place in the
 * share when share (byol: always asked; the first join makes it).
 * Written to f as world_session or (byol) session keys.
 */
static void
ask_sessions(FILE *f, const char *world, int share, const char *pdef,
    int onit, const char *fetch, const char *query, const char *repo)
{
	const char *const	 isos[] = { "container", "vm", NULL };
	const char *const	 yesno[] = { "no", "yes", NULL };
	const struct world_menu	*m, *vn = NULL, *cn = NULL;
	const char		*vs, *k = world != NULL ? "world_session" :
				    "session";
	char			*v, *sk, *cp, *spk, *sap, *sh, *g, q[80], sq[80];
	unsigned int		 used;
	size_t			 i, max = world != NULL ? INSTALL_SESSIONS_MAX :
				    INSTALL_BYOL_SESSIONS_MAX;

	for (i = 0; (m = world_menu(i)) != NULL; i++) {
		vn = m->vm && strcmp(m->key, "world_net") == 0 ? m : vn;
		cn = !m->vm && strcmp(m->key, "world_net") == 0 ? m : cn;
	}
	if (world != NULL)
		(void)snprintf(q, sizeof(q), "Add a session to %s, or Enter "
		    "for none", world);
	else {
		printf("\nSessions.  Each is a container or a VM, its own uid "
		    "and root, on workspaces\nof its own; the host keeps the "
		    "rest.\n");
		(void)snprintf(q, sizeof(q), "Add a session, or Enter for "
		    "none");
	}
	for (i = 0, used = 0; i < max &&
	    (vs = ask_world_name(q, NULL, 1)) != NULL; i++, free(v)) {
		for (v = NULL; v == NULL || (answer_ws(v) & used) != 0 ||
		    (answer_ws(v) | used) == (1U << INSTALL_WS_MAX) - 1;) {
			if (v != NULL)
				say("'%s' will not do: another session has "
				    "one, or it leaves %s none", v,
				    world != NULL ? world : "the host");
			free(v);
			v = ask_valid("Its workspaces, e.g. 3-5 or 4,6", NULL,
			    "session_ws", 0, "workspaces 1 to 10, none twice");
		}
		used |= answer_ws(v);
		sk = ask_choice("Isolation", isos, world != NULL ? "vm" :
		    "container");
		m = strcmp(sk, "vm") == 0 ? vn : cn;
		printf("%s\n", m->say);
		cp = ask_choice(m->ask, m->v, m->def);
		ask_pkgs(pdef, fetch, query, repo, &spk, &sap);
		if (world != NULL && box_gpu != PLAN_GPU_NONE &&
		    strcmp(sk, "vm") == 0) {
			plan_ask_gpu(box_gpu, onit ? "none" : "graphics", &g,
			    &spk);
			fprintf(f, "world_session_gpu[%s]\t= %s\n", vs, g);
			onit |= strcmp(g, "none") != 0;
			free(g);
		}
		(void)snprintf(sq, sizeof(sq), "Join %s to the share%s", vs,
		    world != NULL ? "" : " (/share)");
		sh = share ? ask_choice(sq, yesno, "no") : strdup("no");
		if (sh == NULL)
			err(1, NULL);
		if (world != NULL)
			fprintf(f, "world_session[%s]\t= %s\n"
			    "world_session_kind[%s]\t= %s\n", vs, world, vs,
			    sk);
		else
			fprintf(f, "session[%s]\t= %s\n", vs, sk);
		fprintf(f, "%s_ws[%s]\t= %s\n"
		    "%s_net[%s]\t= %s\n"
		    "%s_packages[%s]\t= %s\n"
		    "%s_apps[%s]\t= %s\n"
		    "%s_share[%s]\t= %s\n", k, vs, v, k, vs, cp, k, vs, spk,
		    k, vs, sap, k, vs, sh);
		free(sh);
		free(sk);
		free(cp);
		free(spk);
		free(sap);
	}
}

/*
 * One world: its name, its users (two for A/B), its isolation (a decoy
 * is a vm, a rescue a container), its session fields (the menus, the
 * reach guest by default; none of a decoy's or rescue's), its packages,
 * and an A/B world's sessions, each with its own, written to f as world
 * keys.
 */
static void
ask_world(FILE *f, const char *kind, const char *fetch, const char *query,
    const char *repo)
{
	const char *const	 isos[] = { "container", "vm", NULL };
	const char *const	 yesno[] = { "no", "yes", NULL };
	const struct world_menu	*m;
	char			*name, *u1, *u2 = NULL, *iso, *pk, *apps, *v, *g;
	char			 sq[80];
	size_t			 i;
	int			 ab = strcmp(kind, "ab") == 0;
	int			 decoy = strcmp(kind, "decoy") == 0;
	int			 rescue = strcmp(kind, "rescue") == 0;
	int			 share = 0, onit = 0;

	printf("\n-- %s world --\n", ab ? "A/B" : kind);
	if (decoy)
		printf("Give it a name that does not say what it is: the plan "
		    "and the disk carry it.\n");
	name = ask_world_name("World name", decoy ? NULL : kind, 0);
	if (ab) {
		printf("Its own session is the default session.\n");
		u1 = ask_user("Slot A username");
		u2 = ask_user("Slot B username");
	} else
		u1 = ask_user("Username");
	if (decoy) {
		printf("A decoy is always a VM.\n");
		if ((iso = strdup("vm")) == NULL)
			err(1, "strdup");
	} else if (rescue) {
		printf("Rescue is root in a container.\n");
		if ((iso = strdup("container")) == NULL)
			err(1, "strdup");
	} else
		iso = ask_choice("Isolation", isos, "container");
	fprintf(f, "world[%s]\t= %s\n", name, kind);
	fprintf(f, "world_users[%s]\t= %s%s%s\n", name, u1,
	    u2 != NULL ? "," : "", u2 != NULL ? u2 : "");
	fprintf(f, "world_isolation[%s]\t= %s\n", name, iso);
	/*
	 * Its session fields, rescue's pinned (the dom0's network), and a
	 * decoy's: it reaches the internet only.
	 */
	if (decoy)
		printf("A decoy reaches the internet only (guest).\n");
	for (i = 0; !rescue && (m = world_menu(i)) != NULL; i++) {
		if (decoy || m->vm != (strcmp(iso, "vm") == 0))
			continue;
		if (m->say != NULL)
			printf("%s\n", m->say);
		v = ask_choice(m->ask, m->v, m->def);
		fprintf(f, "%s[%s]\t= %s\n", m->key, name, v);
		free(v);
	}
	ask_pkgs(rescue ? "shell,rescue" : "shell,firefox", fetch, query,
	    repo, &pk, &apps);
	if (ab && box_gpu != PLAN_GPU_NONE && strcmp(iso, "vm") == 0) {
		plan_ask_gpu(box_gpu, "graphics", &g, &pk);
		fprintf(f, "world_gpu[%s]\t= %s\n", name, g);
		onit = strcmp(g, "none") != 0;
		free(g);
	}
	fprintf(f, "world_packages[%s]\t= %s\n", name, pk);
	fprintf(f, "world_apps[%s]\t= %s\n", name, apps);
	/*
	 * An A/B world's share (/share), its own: enabled or not, then each
	 * session asked to join by its name, the default one (the world's
	 * name) first, none in it by default; no other world's ever sees it.
	 */
	if (ab) {
		v = ask_choice("Enable sharing between sessions", yesno, "no");
		share = strcmp(v, "yes") == 0;
		free(v);
		(void)snprintf(sq, sizeof(sq), "Join %s to the share", name);
		v = share ? ask_choice(sq, yesno, "no") : strdup("no");
		if (v == NULL)
			err(1, NULL);
		fprintf(f, "world_share[%s]\t= %s\n", name, v);
		free(v);
	}
	if (ab)
		ask_sessions(f, name, share, pk, onit, fetch, query, repo);
	free(name);
	free(u1);
	free(u2);
	free(iso);
	free(pk);
	free(apps);
}

/*
 * The worlds (dom0): an A/B world first, then any more -- another A/B,
 * one rescue, one decoy -- until done or INSTALL_WORLDS_MAX.  Returns
 * whether a decoy was given.
 */
static int
ask_worlds(FILE *f, const char *fetch, const char *query, const char *repo)
{
	const char	*kinds[5];
	char		*k;
	int		 rescue = 0, decoy = 0, n;

	printf("\nWorlds.  Each world is its own encrypted desktop; the "
	    "username typed at\nboot picks one.  An A/B world is required; a "
	    "rescue world is\nrecommended; a decoy is optional.  Passwords are "
	    "asked at install time.\n");
	ask_world(f, "ab", fetch, query, repo);
	while (nnames < INSTALL_WORLDS_MAX) {
		n = 0;
		if (!rescue)
			kinds[n++] = "rescue";
		if (!decoy)
			kinds[n++] = "decoy";
		kinds[n++] = "ab";
		kinds[n++] = "done";
		kinds[n] = NULL;
		k = ask_choice("\nAdd a world", kinds, rescue ? "done" :
		    "rescue");
		if (strcmp(k, "done") == 0) {
			free(k);
			break;
		}
		rescue |= strcmp(k, "rescue") == 0;
		decoy |= strcmp(k, "decoy") == 0;
		ask_world(f, k, fetch, query, repo);
		free(k);
	}
	return (decoy);
}

void
plan_pkgs(const char *pdef, const char *repo, char **pk, char **apps)
{
	ask_pkgs(pdef, "xbps-fetch", "xbps-query", repo, pk, apps);
	repo_done();
}

int
plan_world(FILE *f, const char *repo, int gpu)
{
	const char *const	 kinds[] = { "ab", "decoy", "rescue", NULL };
	char			*k;

	box_gpu = gpu;
	k = ask_choice("Its kind", kinds, "ab");
	ask_world(f, k, "xbps-fetch", "xbps-query", repo);
	free(k);
	free(names[--nnames]);
	while (ntaken > 0) {
		ntaken--;
		explicit_bzero(taken[ntaken], strlen(taken[ntaken]));
		free(taken[ntaken]);
	}
	while (nvnames > 0)
		free(vnames[--nvnames]);
	repo_done();
	return (0);
}

/* av run, its words to /dev/null: did it exit 0?  1 or 0. */
static int
quiet(const char *const av[])
{
	pid_t	pid;
	int	st, fd;

	fflush(stdout);
	if ((pid = fork()) == -1)
		warn("fork");
	else if (pid == 0) {
		if ((fd = open("/dev/null", O_RDWR)) != -1) {
			(void)dup2(fd, 0);
			(void)dup2(fd, 1);
			(void)dup2(fd, 2);
		}
		execvp(av[0], (char *const *)av);
		_exit(127);
	} else if (waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	    WEXITSTATUS(st) == 0)
		return (1);
	return (0);
}

/* name, a mkstemp template, under $TMPDIR, or /tmp.  -1 too long, said. */
int
tmp_path(char *tmp, size_t cap, const char *name)
{
	const char	*d = getenv("TMPDIR");
	int		 r;

	r = snprintf(tmp, cap, "%s/%s", d != NULL && d[0] == '/' ? d : "/tmp",
	    name);
	if (r < 0 || (size_t)r >= cap) {
		say("temp path too long");
		return (-1);
	}
	return (0);
}

/*
 * The URL repo whose index was fetched, and where: kept for the run, so
 * each package typed asks the index already here, not a fetch of its
 * own.  repo_done removes it.
 */
#define RH_TEMPLATE	"swmrepo.XXXXXX"
static char	 rh_dir[PATH_MAX], *rh_repo;

static void
repo_done(void)
{
	char	out[PATH_MAX + 80];
	struct utsname	u;

	if (rh_repo == NULL)
		return;
	if (uname(&u) == 0 && (size_t)snprintf(out, sizeof(out),
	    "%s/%s-repodata", rh_dir, u.machine) < sizeof(out))
		(void)unlink(out);
	(void)rmdir(rh_dir);
	free(rh_repo);
	rh_repo = NULL;
}

/*
 * Does repo hold the packages' index, <arch>-repodata (glibc), as xbps
 * reads it?  A path is looked at; a URL is fetched by fetch (xbps-fetch,
 * or a test's stand-in) into a directory of our own, once a run
 * (repo_done).  And each of pkgs (a comma list, cut up; NULL: none),
 * asked of query (xbps-query, or a stand-in) rooted there: no repo of
 * this host's is asked.  arch is the index's name, *bad the package not
 * there, for the caller to say.
 */
static int
repo_has(const char *fetch, const char *query, const char *repo, char *arch,
    size_t alen, char *pkgs, char **bad)
{
	struct utsname	 u;
	struct stat	 sb;
	char		 dir[PATH_MAX], out[PATH_MAX + 64];
	char		 url[PATH_MAX], at[PATH_MAX + 32];
	const char	*fv[] = { fetch, "-o", out, url, NULL };
	const char	*qv[] = { query, "-r", dir, at, "-R", NULL, NULL };
	int		 ok, fetched = 0;

	*bad = NULL;
	if (uname(&u) != 0 || (size_t)snprintf(arch, alen, "%s-repodata",
	    u.machine) >= alen ||
	    (size_t)snprintf(url, sizeof(url), "%s/%s", repo, arch) >=
	    sizeof(url))
		return (0);
	if (repo[0] != '/' && rh_repo != NULL && strcmp(rh_repo, repo) == 0) {
		(void)snprintf(dir, sizeof(dir), "%s", rh_dir);
		fetched = 1;
	} else if (tmp_path(dir, sizeof(dir), RH_TEMPLATE) != 0 ||
	    mkdtemp(dir) == NULL) {
		warn("mkdtemp");
		return (0);
	}
	(void)snprintf(out, sizeof(out), "%s/%s", dir, arch);
	(void)snprintf(at, sizeof(at), "--repository=%s", repo[0] == '/' ?
	    repo : dir);
	ok = repo[0] == '/' ? stat(url, &sb) == 0 && S_ISREG(sb.st_mode) :
	    fetched || quiet(fv);
	if (ok && repo[0] != '/' && !fetched) {
		static int	reg;

		/* This repo's index from now on; another's goes. */
		repo_done();
		if (!reg++)
			(void)atexit(repo_done);	/* an errx too */
		if ((rh_repo = strdup(repo)) == NULL)
			err(1, "strdup");
		(void)snprintf(rh_dir, sizeof(rh_dir), "%s", dir);
		fetched = 1;
	}
	while (ok && (qv[5] = *bad = strsep(&pkgs, ",")) != NULL)
		ok = quiet(qv);
	if (!fetched) {
		(void)unlink(out);
		(void)rmdir(dir);
	}
	return (ok);
}

/*
 * The advanced questions, each with its default; skipped unless asked.
 * The repo, given or the worlds' default, for their packages; caller frees.
 */
static char *
ask_advanced(FILE *f, int dom0, const char *fetch)
{
	const char *const	 yesno[] = { "no", "yes", NULL };
	char			*adv, *s = NULL, *bad, arch[64];
	int			 fill;

	adv = ask_choice("\nAdvanced questions", yesno, "no");
	if (strcmp(adv, "yes") == 0) {
		/* byol's alone: a dom0 has no use for it. */
		if (!dom0) {
			s = ask_valid("Serial console, e.g. ttyS0,115200, or "
			    "Enter for none", NULL, "serial_console", 1,
			    "a serial port, not a VT: tty<name>[,speed]");
			if (s[0] != '\0')
				fprintf(f, "serial_console = %s\n", s);
			free(s);
		}
		s = ask_choice("Allow hotplug after boot", yesno, "no");
		fprintf(f, "allow_hotplug  = %s\n", s);
		free(s);
		/*
		 * The wizard's dom0 has worlds: its swap is asked, auto by
		 * default (the RAM and a tenth: room for a dump of all of
		 * RAM; a disk too small for it asks a size); none asks no
		 * fill.
		 */
		fill = 0;
		if (dom0) {
			s = ask_valid("Swap (auto/none/8G/4096M)", "auto",
			    "swap", 0,
			    "auto, none, or 1-6 digits and M or G");
			fprintf(f, "swap           = %s\n", s);
			/* none: nothing to fill. */
			fill = strcmp(s, "none") != 0;
			free(s);
		}
		if (fill) {
			s = ask_choice("Fill the swap with random data", yesno,
			    "yes");
			fprintf(f, "swap_fill      = %s\n", s);
			free(s);
		}
		/* Asked again until it holds the packages: never at the end. */
		for (;;) {
			s = ask_valid("Package repository",
			    INSTALL_REPO_DEFAULT, "repo", 0,
			    "an https URL or an absolute path");
			if (repo_has(fetch, NULL, s, arch, sizeof(arch),
			    NULL, &bad))
				break;
			say("'%s' has no %s: not a package repository "
			    "(a Void mirror's is under /current)", s, arch);
			free(s);
		}
		fprintf(f, "repo           = %s\n", s);
	}
	free(adv);
	/* Not asked: the default mirror. */
	if (s == NULL && (s = strdup(INSTALL_REPO_DEFAULT)) == NULL)
		err(1, "strdup");
	return (s);
}

/*
 * Write the plan: to a new temp file beside out (mkstemp: O_EXCL, 0600,
 * never a planted link), checked by the parser, then renamed onto out --
 * so an abort, a failed write or a plan that does not parse leaves out as
 * it was.  With no out, the temp file is in $TMPDIR, and the plan is
 * printed, whole, once it parsed.  0, or -1 with the reason on stderr.
 */
static int
plan_write(const char *out, const char *plan, size_t len)
{
	struct install_answer	 chk;
	char			 tmp[PATH_MAX];
	const char		*slash;
	ssize_t			 w;
	int			 fd, r;

	if (out != NULL) {
		slash = strrchr(out, '/');
		r = slash == NULL ? snprintf(tmp, sizeof(tmp),
		    ".swmplan.XXXXXX") : snprintf(tmp, sizeof(tmp),
		    "%.*s/.swmplan.XXXXXX", (int)(slash - out), out);
	} else {
		r = tmp_path(tmp, sizeof(tmp), "swmplan.XXXXXX") == 0 ? 0 : -1;
	}
	if (r < 0 || (size_t)r >= sizeof(tmp)) {
		say("plan path too long");
		return (-1);
	}
	if ((fd = mkstemp(tmp)) < 0) {
		warn("mkstemp %s", tmp);
		return (-1);
	}
	w = write(fd, plan, len);
	if (w != (ssize_t)len || fsync(fd) != 0 || close(fd) != 0) {
		warn("write %s", tmp);
		(void)unlink(tmp);
		return (-1);
	}
	if (answer_parse(tmp, &chk) != 0) {
		say("the plan did not validate; see above");
		(void)unlink(tmp);
		return (-1);
	}
	answer_free(&chk);
	if (out == NULL) {
		(void)unlink(tmp);
		printf("\n# ---- the plan ----\n%s", plan);
		return (0);
	}
	if (rename(tmp, out) != 0) {
		warn("rename %s to %s", tmp, out);
		(void)unlink(tmp);
		return (-1);
	}
	return (0);
}

int
cmd_plan(int argc, char **argv)
{
	const char	*const bases[] = { "dom0", "byol", NULL };
	const char	*out = NULL, *sysroot = "/sys/block", *release = NULL;
	const char	*devroot = NULL, *gpusys = "/sys";
	const char	*mark = WIZARD_MEDIA_MARK, *fetch = "xbps-fetch";
	const char	*query = "xbps-query";
	char		*base, *kbd, *disk, *tz, *host, *pk, *plan = NULL;
	char		*kp = NULL;
	char		*rel, *repo;
	char		*user = NULL, *pass = NULL;
	size_t		 plen = 0, i;
	FILE		*f;
	int		 ai, dom0, media, decoy = 0, rc = 0;

	for (ai = 1; ai < argc; ai++) {
		if (strcmp(argv[ai], "-o") == 0 && ai + 1 < argc)
			out = argv[++ai];
		else if (strcmp(argv[ai], "-S") == 0 && ai + 1 < argc)
			sysroot = argv[++ai];	/* a fixture, for the tests */
		else if (strcmp(argv[ai], "-D") == 0 && ai + 1 < argc)
			devroot = argv[++ai];	/* its nodes, the tests' */
		else if (strcmp(argv[ai], "-G") == 0 && ai + 1 < argc)
			gpusys = argv[++ai];	/* the GPUs' sysfs, the tests' */
		else if (strcmp(argv[ai], "-R") == 0 && ai + 1 < argc)
			release = argv[++ai];	/* the media's, for the tests */
		else if (strcmp(argv[ai], "-M") == 0 && ai + 1 < argc)
			mark = argv[++ai];	/* the media's mark, the tests' */
		else if (strcmp(argv[ai], "-F") == 0 && ai + 1 < argc)
			fetch = argv[++ai];	/* the repo's fetch, the tests' */
		else if (strcmp(argv[ai], "-Q") == 0 && ai + 1 < argc)
			query = argv[++ai];	/* the packages' query, tests' */
		else {
			fprintf(stderr, "usage: swmtool plan [-o <file>] "
			    "[-S <sysfs block dir>] [-D <dev dir>] "
			    "[-G <sysfs>] "
			    "[-R <release dir>] [-M <media mark>] "
			    "[-F <fetch>] [-Q <query>]\n");
			return (2);
		}
	}
	box_gpu = plan_gpu(gpusys);
	/* The labels from /dev with /sys/block; a fixture's from -D alone. */
	if (devroot == NULL && strcmp(sysroot, "/sys/block") == 0)
		devroot = "/dev";

	/* The plan is built in memory; nothing is written until it parses. */
	if ((f = open_memstream(&plan, &plen)) == NULL)
		err(1, "open_memstream");

	/*
	 * The type of install first, then the required details, on the
	 * install media and off it.  The media -- its mark, not a release
	 * directory, which a build box has beside this binary too -- runs the
	 * install itself, so there the screen never speaks of this tool.  The
	 * release directory gives a dom0 its keymap, on the media or off it.
	 */
	if (release != NULL) {
		if ((rel = strdup(release)) == NULL)
			err(1, "strdup");
	} else
		rel = exe_near("../release");
	media = access(mark, F_OK) == 0;
	if (!media)
		printf("swmtool plan -- answer the install questions; writes "
		    "%s\n", out != NULL ? out : "the plan to stdout");
	base = ask_choice("Install", bases, "dom0");
	dom0 = strcmp(base, "dom0") == 0;
	/*
	 * The keyboard, a dom0's as a byol's, here.  A dom0's is one the
	 * release compiled (its keymaps/): the stub serves it, and its
	 * passwords are typed as US.
	 * A release with none, not even US's, lays no appliance down.
	 */
	if (dom0 && (rel == NULL || (kp = appliance_keymap_path(rel,
	    "us")) == NULL))
		errx(1, "the install media's release directory has no "
		    "keymaps: nothing to lay an appliance down from");
	free(kp);
	kp = NULL;
	for (;;) {
		kbd = ask_valid("Keyboard layout", "us", "keyboard", 0,
		    "an xkb layout, e.g. us or de");
		if (!dom0 || (rel != NULL && (kp = appliance_keymap_path(rel,
		    kbd)) != NULL))
			break;
		say("'%s' will not do: the install media has no such layout",
		    kbd);
		free(kbd);
	}
	free(kp);
	disk = ask_disk(sysroot, devroot);
	if (!dom0) {			/* byol: a real login account */
		user = ask_valid("Login user", "swm", "user", 0,
		    "a lowercase name, [a-z][a-z0-9_-], not root or nobody");
		pass = ask_password_hash();
	}
	host = ask_valid("Hostname", "scrotwmos", "hostname", 0,
	    "letters, digits, dots and hyphens");
	if (dom0) {
		if ((tz = strdup("UTC")) == NULL)
			err(1, "strdup");
	} else {
		for (;;) {	/* a real zone, not just a well-formed one */
			tz = ask("Timezone", "UTC");
			if (tz == NULL)
				errx(1, "aborted");
			if (answer_valid("timezone", tz))
				break;
			say("'%s' is not a real timezone (e.g. UTC, "
			    "Europe/Amsterdam; see /usr/share/zoneinfo)", tz);
			suggest_timezones(tz);
			free(tz);
		}
	}

	fprintf(f, "# scrotwmos install plan -- generated by swmtool plan\n");
	fprintf(f, "base           = %s\n", base);
	fprintf(f, "keyboard       = %s\n", kbd);
	fprintf(f, "disk           = %s\n", disk);
	if (!dom0) {
		fprintf(f, "user           = %s\n", user);
		fprintf(f, "password_hash  = %s\n", pass);
	}
	fprintf(f, "hostname       = %s\n", host);
	fprintf(f, "timezone       = %s\n", tz);
	/*
	 * The network, not asked: the install type gives it.  A dom0 has
	 * none of its own (its worlds' is theirs: the net VM, rescue's
	 * lease); byol's is dhcp.  No install lays a static address yet.
	 */
	if (!dom0)
		fprintf(f, "network        = dhcp\n");

	/*
	 * byol: one OS, its disk encrypted by its login's password, its
	 * package sets on top of the Void base.  dom0: the appliance is
	 * always encrypted too; its worlds
	 * each name their own sets.
	 */
	if (!dom0) {
		pk = ask_sets("shell", "packages");
		fprintf(f, "packages       = %s\n", pk);
		free(pk);
		/* On the media, install asks it at the terminal. */
		if (!media)
			printf("\nNote: the password is entered again at "
			    "install time (swmtool install --passphrase-file), "
			    "never stored here.\n");
	}
	repo = ask_advanced(f, dom0, fetch);
	if (dom0)
		decoy = ask_worlds(f, fetch, query, repo);
	else
		ask_sessions(f, NULL, 1, "shell", 0, fetch, query, repo);
	free(repo);

	if (fclose(f) != 0)
		err(1, "the plan in memory");
	if (plan_write(out, plan, plen) != 0) {
		rc = 1;
		goto done;		/* still wipe pass + free below */
	}
	if (media)
		printf("\nThe plan is valid.\n");
	else if (out != NULL) {
		printf("\nWrote and validated %s.\n", out);
		printf("Install it:  swmtool install%s %s\n",
		    !dom0 ? " --passphrase-file <file>" : "", out);
	}

	/* A byol plan carries an offline-crackable login hash: not shareable. */
	if (!dom0)
		fprintf(stderr, "\nThis plan holds a byol password hash "
		    "(offline-crackable) -- treat it as a secret, do NOT share "
		    "it freely.\n");
	/* A plan that names a decoy tells that there is one. */
	if (decoy)
		fprintf(stderr, "\nThis plan names a decoy world -- keep it "
		    "private: whoever reads it knows the decoy is one.\n");

	warn_deferred();

 done:
	repo_done();
	if (pass != NULL) {
		explicit_bzero(pass, strlen(pass));
		free(pass);
	}
	if (plan != NULL) {		/* a byol plan holds the hash too */
		explicit_bzero(plan, plen);
		free(plan);
	}
	free(base);
	free(rel);
	free(kbd);
	free(disk);
	free(user);
	free(host);
	free(tz);
	for (i = 0; i < ntaken; i++)
		free(taken[i]);
	for (i = 0; i < nnames; i++)
		free(names[i]);
	for (i = 0; i < nvnames; i++)
		free(vnames[i]);
	ntaken = nnames = nvnames = 0;
	return (rc);
}
