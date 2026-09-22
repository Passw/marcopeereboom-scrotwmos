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
 * (--passphrase-file).  A dom0 plan carries no secret and is freely
 * shareable.  A byol plan DOES carry an offline-crackable login hash in
 * password_hash -- the file is written 0600 and the tool warns that such a
 * plan is a secret, not a shareable artifact.
 */

#include "installer/install.h"

#include <sys/stat.h>		/* fchmod on the plan file */

#include <dirent.h>		/* suggest zones in a region */
#include <err.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

/* crypt(3) prototype lives in <unistd.h> on musl, <crypt.h> on glibc. */
#if defined(__GLIBC__)
#include <crypt.h>
#endif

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

/* Ask until the answer is one of a NULL-terminated choice list. */
static char *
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
		warnx("please answer one of: %s", buf);
		free(ans);
	}
}

/* The disk step: always show every disk, default the biggest, require a pick.
 * Returns a /dev path. */
static char *
ask_disk(void)
{
	struct blockdev	 devs[32];
	int		 n, i, big = -1;
	char		*path;

	n = block_scan("/sys/block", devs, sizeof(devs) / sizeof(devs[0]));
	if (n <= 0)
		errx(1, "no block devices found under /sys/block");

	printf("\nDisks:\n");
	for (i = 0; i < n; i++) {
		double	gib = (double)devs[i].size / (1024.0 * 1024.0 * 1024.0);

		printf("  %-12s %8.1f GiB%s%s\n", devs[i].name, gib,
		    devs[i].is_nvme ? "  nvme" : "",
		    devs[i].has_parts ? "  [has data]" : "");
		/*
		 * The default must never preselect a disk that already holds
		 * data -- one Enter would target it for a wipe.  Default to the
		 * largest BLANK disk only; if every disk has data, offer no
		 * default and make the operator type the name to be wiped.
		 */
		if (!devs[i].has_parts &&
		    (big < 0 || devs[i].size > devs[big].size))
			big = i;
	}
	if (big < 0)
		printf("\nEvery disk has data -- there is no safe default. "
		    "Type a disk name to WIPE it.\n");
	for (;;) {
		char	*pick = ask("\nTarget disk (name)",
		    big >= 0 ? devs[big].name : NULL);

		if (pick == NULL)
			errx(1, "aborted");
		if (*pick == '\0') {		/* empty with no default */
			free(pick);
			continue;
		}
		for (i = 0; i < n; i++)
			if (strcmp(pick, devs[i].name) == 0) {
				if (asprintf(&path, "/dev/%s", pick) < 0)
					err(1, "asprintf");
				free(pick);
				return (path);
			}
		warnx("'%s' is not one of the listed disks", pick);
		free(pick);
	}
}

/* Saved terminal state while echo is off, so a terminating signal during the
 * read can restore it before dying instead of leaving the operator's terminal
 * echo-disabled. */
static struct termios		secret_tio;
static volatile sig_atomic_t	secret_tio_off;

static void
secret_onsig(int sig)
{
	if (secret_tio_off)
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &secret_tio);
	(void)signal(sig, SIG_DFL);	/* default action, right exit status */
	(void)raise(sig);
}

/*
 * Read a passphrase with echo off; caller frees.  Returns NULL on EOF.
 * NOTE: getline() may realloc and free() a too-small buffer without wiping
 * it, so a very long secret can leave cleartext fragments in freed heap;
 * acceptable for a password entry, and the returned buffer is wiped by the
 * caller after use.
 */
static char *
ask_secret(const char *prompt)
{
	struct sigaction old_int, old_term, old_quit, sa;
	struct termios	 raw;
	char		*line = NULL;
	size_t		 cap = 0;
	ssize_t		 n;
	int		 tty = isatty(STDIN_FILENO);

	printf("%s: ", prompt);
	fflush(stdout);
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
	n = getline(&line, &cap, stdin);
	if (tty && secret_tio_off) {
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &secret_tio);
		secret_tio_off = 0;
		(void)sigaction(SIGINT, &old_int, NULL);
		(void)sigaction(SIGTERM, &old_term, NULL);
		(void)sigaction(SIGQUIT, &old_quit, NULL);
	}
	printf("\n");
	if (n < 0) { free(line); return (NULL); }
	if (n > 0 && line[n - 1] == '\n')
		line[n - 1] = '\0';
	return (line);
}

/* $6$ (SHA-512) crypt of a typed password, salt from /dev/urandom.  Prompts
 * twice and refuses a mismatch or an empty password.  Caller frees. */
static char *
ask_password_hash(void)
{
	static const char	 set[] =
	    "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
	unsigned char		 rnd[16];
	char			 salt[3 + 16 + 1];
	char			*p1, *p2, *hash, *out;
	FILE			*u;
	size_t			 i;

	for (;;) {
		p1 = ask_secret("Password");
		if (p1 == NULL)			/* EOF: abort, do not spin */
			errx(1, "aborted");
		if (p1[0] == '\0') {
			free(p1);
			warnx("password must not be empty");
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
			warnx("passwords did not match");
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
	(void)memcpy(salt, "$6$", 3);
	for (i = 0; i < sizeof(rnd); i++)
		salt[3 + i] = set[rnd[i] % (sizeof(set) - 1)];
	salt[3 + sizeof(rnd)] = '\0';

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
warn_deferred(const char *encrypt)
{
	int	enc = strcmp(encrypt, "yes") == 0;

	fprintf(stderr,
	    "\n"
	    "!!! NOT SOLVED YET -- plan around these !!!\n");
	if (enc) {
		fprintf(stderr,
	    "  * TPM sealing: NONE.  The OS is not measured-boot / TPM-sealed,\n"
	    "    so unlock is a passphrase every boot, not automatic.  DEFERRED.\n"
	    "  * Recovery key: NONE generated.  keys.wrap has no recovery slot,\n"
	    "    so a forgotten password means the data is GONE.  DEFERRED --\n"
	    "    keep the password safe.\n");
	}
	fprintf(stderr,
	    "  * Backups: NONE configured.  There is no backup target and no\n"
	    "    snapshot shipping -- you have no backups.  DEFERRED, and it\n"
	    "    sucks; do not run anything you cannot lose.\n"
	    "  * Timekeeping: NONE.  dom0 has no net and no daemons, so the\n"
	    "    clock does not sync; no NTP runs.\n"
	    "    DEFERRED -- expect clock drift.\n");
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

int
cmd_plan(int argc, char **argv)
{
	struct install_answer	 chk;
	const char		*const bases[] = { "dom0", "byol", NULL };
	const char		*const yesno[] = { "no", "yes", NULL };
	const char		*out = NULL;
	char			*base, *kbd, *disk, *tz;
	char			*encrypt, *user = NULL, *pass = NULL, *host;
	FILE			*f;
	int			 i, dom0, rc = 0;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-o") == 0 && i + 1 < argc)
			out = argv[++i];
		else {
			fprintf(stderr, "usage: swmtool plan [-o <file>]\n");
			return (2);
		}
	}

	printf("swmtool plan -- answer the install questions; writes %s\n",
	    out != NULL ? out : "the plan to stdout");

	base = ask_choice("Base", bases, "dom0");
	dom0 = strcmp(base, "dom0") == 0;
	kbd = ask("Keyboard layout", "us");
	disk = ask_disk();
	if (!dom0) {			/* byol: a real login account */
		user = ask("Login user", "swm");
		pass = ask_password_hash();
	}
	host = ask("Hostname", "scrotwmos");
	for (;;) {			/* a real zone, not just a well-formed one */
		tz = ask("Timezone", "UTC");
		if (tz == NULL)
			errx(1, "aborted");
		if (answer_valid_timezone(tz))
			break;
		warnx("'%s' is not a real timezone "
		    "(e.g. UTC, Europe/Amsterdam; see /usr/share/zoneinfo)", tz);
		suggest_timezones(tz);
		free(tz);
	}
	/*
	 * Sessions -- containers/VMs, their GPU, net, mounts -- are NOT host
	 * install settings; they are composed later, in a separate session
	 * wizard that edits dom0.conf.  The install lays a plain host system;
	 * `session`/`gpu` are deliberately absent here (bits.sh then defaults
	 * to a bare host dom0.conf).
	 */
	encrypt = ask_choice("Encrypt the disk (LUKS)", yesno, "no");
	if (strcmp(encrypt, "yes") == 0)
		printf("\nNote: the LUKS passphrase is entered at install time "
		    "(swmtool install --passphrase-file), never stored here.\n");

	/* Open the destination (or stdout).  A byol plan carries a password
	 * hash, so the file is 0600 -- an offline-crackable secret must not be
	 * group/other readable. */
	if (out != NULL) {
		f = fopen(out, "w");
		if (f == NULL)
			err(1, "open %s", out);
		if (fchmod(fileno(f), 0600) != 0)
			warn("fchmod %s", out);
	} else
		f = stdout;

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
	fprintf(f, "encrypt        = %s\n", encrypt);
	if (f != stdout && fclose(f) != 0)
		err(1, "write %s", out);

	/* Validate through the real parser -- one source of truth. */
	if (out != NULL) {
		if (answer_parse(out, &chk) != 0) {
			warnx("the written plan did not validate; see above");
			rc = 1;
			goto done;		/* still wipe pass + free below */
		}
		answer_free(&chk);
		printf("\nWrote and validated %s.\n", out);
		printf("Install it:  swmtool install%s %s\n",
		    strcmp(encrypt, "yes") == 0 ?
		    " --passphrase-file <file>" : "", out);
	}

	/* A byol plan carries an offline-crackable login hash: not shareable. */
	if (!dom0)
		fprintf(stderr, "\nThis plan holds a byol password hash "
		    "(offline-crackable) -- treat it as a secret, do NOT share "
		    "it freely.\n");

	warn_deferred(encrypt);

 done:
	if (pass != NULL) { explicit_bzero(pass, strlen(pass)); free(pass); }
	free(base); free(kbd); free(disk); free(user); free(host);
	free(tz); free(encrypt);
	return (rc);
}
