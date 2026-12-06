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
 * No password lands in the plan: a world's, and byol's one password, are
 * asked at install time (or handed in: --passwords, --passphrase-file).
 * A plan carries no secret, but one that names a decoy tells there is
 * one: keep it private.
 */

#include "installer/appliance.h"
#include "installer/install.h"
#include "lib/libcompat/rw.h"
#include "lib/libsession/gpu.h"
#include "lib/libsession/sysfs.h"

#include <sys/select.h>		/* a prompt waits, SIGINT let in */
#include <sys/stat.h>		/* fchmod on the plan file */
#include <sys/utsname.h>	/* the repodata's arch */
#include <sys/wait.h>

#include <ctype.h>
#include <dirent.h>		/* suggest zones in a region */
#include <limits.h>		/* PATH_MAX */
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <termios.h>
#include <unistd.h>

/* The worlds a wizard's dom0 always has: ask_worlds asks an A/B first. */
#define WIZARD_DOM0_WORLDS_MIN	1
/*
 * The longest secret asked for: what musl's crypt(3) takes for a $6$
 * (SHA-512) hash, every secret held to it; a longer line is refused.
 */
#define ASK_SECRET_MAX	256
/* A prompt built of a list, the package sets' (ask_sets). */
#define ASK_PROMPT_MAX	512
/* A disk's by-id path, as answer.c takes one. */
#define ASK_BYID_MAX	(sizeof(INSTALL_DISK_BYID) + 128)

/*
 * A line to whoever answers, on stderr: the wizard's refusals and notes,
 * the update's too, with no program name before them -- the media's text
 * names no tool.
 */
void
say(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	(void)vfprintf(stderr, fmt, ap);
	va_end(ap);
	(void)fputc('\n', stderr);
}

/*
 * Ctrl-C at a prompt ends it, and the prompt gives nothing, as at EOF:
 * its caller's own way out runs, with what that cleans up.  So it works
 * at every prompt: SIGINT is caught for the prompt whether it was
 * ignored (the stick's update ignores it outside a prompt) or held
 * (provision_hold: a world's or a session's keys open), let in only
 * while the prompt waits for input, and put back as it was after.  A
 * Ctrl-C pressed while held ends the next prompt at once.
 */
struct prompt_sig {
	struct sigaction	old_int;
	sigset_t		omask;		/* as it was */
	sigset_t		open;		/* it, SIGINT let in */
};
static volatile sig_atomic_t	prompt_intr;

static void
prompt_onint(int sig)
{
	(void)sig;
	prompt_intr = 1;
}

/*
 * SIGINT caught, and held but in prompt_wait.  stdin unbuffered, once,
 * before a prompt's first read: no stdio buffer keeps what is typed, and
 * prompt_wait's fd is all there is to read.
 */
static void
prompt_catch(struct prompt_sig *ps)
{
	static int		unbuffered;
	struct sigaction	sa;
	sigset_t		intr;

	if (!unbuffered) {
		(void)setvbuf(stdin, NULL, _IONBF, 0);
		unbuffered = 1;
	}
	prompt_intr = 0;
	(void)sigemptyset(&intr);
	(void)sigaddset(&intr, SIGINT);
	(void)sigprocmask(SIG_BLOCK, &intr, &ps->omask);
	ps->open = ps->omask;
	(void)sigdelset(&ps->open, SIGINT);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = prompt_onint;
	(void)sigemptyset(&sa.sa_mask);
	(void)sigaction(SIGINT, &sa, &ps->old_int);
}

/*
 * Until stdin has something to read, SIGINT let in only for the wait
 * (pselect): a Ctrl-C before the read starts is not lost.  0, or -1
 * when Ctrl-C came.
 */
static int
prompt_wait(const struct prompt_sig *ps)
{
	fd_set	r;

	while (!prompt_intr) {
		FD_ZERO(&r);
		FD_SET(STDIN_FILENO, &r);
		if (pselect(STDIN_FILENO + 1, &r, NULL, NULL, NULL,
		    &ps->open) >= 0 || errno != EINTR)
			break;		/* the read says what is there */
	}
	return (prompt_intr ? -1 : 0);
}

/*
 * SIGINT as before prompt_catch.  One that came in the read is the
 * prompt's, taken here (sigtimedwait), not left pending for a held
 * caller's release to die of; taken, the line was all in (its Enter, or
 * EOF after it): the Ctrl-C after it is no answer's, and the line
 * stands.  1 when Ctrl-C ended the read: said.
 */
static int
prompt_uncatch(struct prompt_sig *ps, int taken)
{
	static const struct timespec	now = { 0, 0 };
	sigset_t			intr;

	(void)sigemptyset(&intr);
	(void)sigaddset(&intr, SIGINT);
	if (sigtimedwait(&intr, NULL, &now) == SIGINT && !taken)
		prompt_intr = 1;
	(void)sigprocmask(SIG_SETMASK, &ps->omask, NULL);
	(void)sigaction(SIGINT, &ps->old_int, NULL);
	if (!prompt_intr)
		return (0);
	printf("\n");
	fflush(stdout);		/* before the word on stderr */
	say("interrupted: nothing taken");
	return (1);
}

/* Read a line from stdin into a malloc'd string (newline stripped).  Returns
 * NULL on EOF or Ctrl-C.  On empty input returns a copy of def (which may be
 * NULL). */
static char *
ask(const char *prompt, const char *def)
{
	struct prompt_sig	 ps;
	char			*line = NULL;
	size_t			 cap = 0;
	ssize_t			 n = -1;
	int			 intr;

	/* Caught before the prompt is up: a Ctrl-C at it is the prompt's. */
	prompt_catch(&ps);
	step_break();		/* a step's open line ends first */
	if (def != NULL && *def != '\0')
		printf("%s [%s] ", prompt, def);
	else
		printf("%s ", prompt);
	fflush(stdout);
	if (prompt_wait(&ps) == 0)
		n = getline(&line, &cap, stdin);
	intr = prompt_uncatch(&ps, n > 0);	/* a line, its Enter or EOF */
	if (intr || n < 0) {		/* Ctrl-C, EOF */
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

/* ask, for rescue's questions as the wizard's. */
char *
ask_line(const char *prompt, const char *def)
{
	return (ask(prompt, def));
}

/*
 * A yes-or-no question, its default shown alone ("Question? [no] "): y,
 * yes, n or no, in any case, Enter the default (def 1 yes, 0 no); any
 * other answer asked again.  1 yes, 0 no; -1 when the question gave
 * nothing (Ctrl-C, Ctrl-D).
 */
int
ask_yes(const char *q, int def)
{
	char	*a;
	int	 y;

	for (;;) {
		if ((a = ask(q, def ? "yes" : "no")) == NULL)
			return (-1);
		y = strcasecmp(a, "y") == 0 || strcasecmp(a, "yes") == 0 ? 1 :
		    strcasecmp(a, "n") == 0 || strcasecmp(a, "no") == 0 ? 0 :
		    -1;
		if (y < 0)
			say("'%s' is not an answer. Type yes or no.", a);
		free(a);
		if (y >= 0)
			return (y);
	}
}

/*
 * A question that gave nothing (Ctrl-C, Ctrl-D) ends the wizard, which
 * writes nothing before its end.
 */
static void __attribute__((noreturn))
wizard_end(void)
{
	errx(1, "aborted");
}

/* The wizard's answer, or its end when the question gave nothing. */
static char *
wizard(char *ans)
{
	if (ans == NULL)
		wizard_end();
	return (ans);
}

/* The wizard's yes or no (ask_yes): 1 or 0, or its end. */
static int
wizard_yes(const char *q, int def)
{
	int	y;

	if ((y = ask_yes(q, def)) < 0)
		wizard_end();
	return (y);
}

/* The most choices a menu shows by their letters: one each. */
#define MENU_LETTERS	26

/* The words a menu shows in capitals, as they are written. */
static const char *const	menu_caps[][2] = {
	{ "ab", "A/B" }, { "lan", "LAN" }, { "vm", "VM" },
};

/* A choice as a menu shows it: its capitals, or the word. */
static const char *
menu_word(const char *c)
{
	size_t	i;

	for (i = 0; i < sizeof(menu_caps) / sizeof(menu_caps[0]); i++)
		if (strcmp(c, menu_caps[i][0]) == 0)
			return (menu_caps[i][1]);
	return (c);
}

/* c, lowercase, when it is a letter; else 0. */
static int
menu_letter(char c)
{
	c = (char)tolower((unsigned char)c);
	return (c >= 'a' && c <= 'z' ? c : 0);
}

/*
 * May the letter at k of a choice's word, w[k], be its letter: a letter
 * no choice holds yet (held), and, past the word's first, none of the
 * choices' first letters, which each first letter keeps for its own.
 */
static int
menu_free(const char *const *choices, int n, const char *held,
    const char *w, size_t k)
{
	int	j, l;

	if ((l = menu_letter(w[k])) == 0 || held[l - 'a'])
		return (0);
	for (j = 0; k > 0 && j < n; j++)
		if (menu_letter(menu_word(choices[j])[0]) == l)
			return (0);
	return (1);
}

/*
 * Each choice's letter, its place in the word shown, into at: its first,
 * or, an earlier choice holding that, the first of its others free
 * (menu_free), as the stick's W(i)-Fi.  0; -1 when a choice has none, or
 * past MENU_LETTERS: the words alone are shown.
 */
static int
menu_letters(const char *const *choices, int n, size_t *at)
{
	const char	*w;
	char		 held[MENU_LETTERS];
	int		 i;

	if (n > MENU_LETTERS)
		return (-1);
	memset(held, 0, sizeof(held));
	for (i = 0; i < n; i++) {
		w = menu_word(choices[i]);
		for (at[i] = 0; w[at[i]] != '\0' &&
		    !menu_free(choices, n, held, w, at[i]); at[i]++)
			;
		if (w[at[i]] == '\0')
			return (-1);
		held[menu_letter(w[at[i]]) - 'a'] = 1;
	}
	return (0);
}

/*
 * The question with its choices, "Isolation? (C)ontainer or (V)M [c] "
 * by their letters (at), or "Language? (C.UTF-8 or ...)" as the words
 * (at NULL), into p; what is typed, "c or v", or the words, into typed.
 * A menu past cap is cut short, never overflowed.
 */
static void
menu_show(const char *prompt, const char *const *choices, int n,
    const size_t *at, char *p, size_t cap, char *typed, size_t tcap)
{
	const char	*w;
	size_t		 off = 0, toff = 0;
	int		 i, u;

	p[0] = typed[0] = '\0';
	(void)list_add(p, cap, &off, 0, 1, "", "%s %s", prompt, at != NULL ?
	    "" : "(");
	for (i = 0; i < n; i++) {
		w = at != NULL ? menu_word(choices[i]) : choices[i];
		u = toupper((unsigned char)w[0]);
		if (at == NULL)
			(void)list_add(p, cap, &off, i, n, " or ", "%s", w);
		else if (at[i] == 0)
			(void)list_add(p, cap, &off, i, n, " or ", "(%c)%s", u,
			    w + 1);
		else
			(void)list_add(p, cap, &off, i, n, " or ",
			    "%c%.*s(%c)%s", u, (int)at[i] - 1, w + 1, w[at[i]],
			    w + at[i] + 1);
		if (at == NULL)
			(void)list_add(typed, tcap, &toff, i, n, " or ", "%s",
			    w);
		else
			(void)list_add(typed, tcap, &toff, i, n, " or ", "%c",
			    menu_letter(w[at[i]]));
	}
	if (at == NULL)
		(void)list_add(p, cap, &off, 0, 1, "", ")");
}

/*
 * Ask until the answer is one of a NULL-terminated choice list (a yes or
 * no is ask_yes's): by letters when letters, and when each choice has
 * one; its letter or its word, in any case; Enter def, shown as its
 * letter.  The word, or NULL when the question gave nothing (Ctrl-C,
 * Ctrl-D).
 */
static char *
ask_menu(const char *prompt, const char *const *choices, const char *def,
    int letters)
{
	char	 p[ASK_PROMPT_MAX], typed[ASK_PROMPT_MAX], d[2], *ans;
	size_t	 at[MENU_LETTERS];
	int	 i, n, by;

	for (n = 0; choices[n] != NULL; n++)
		;
	by = letters && menu_letters(choices, n, at) == 0;
	menu_show(prompt, choices, n, by ? at : NULL, p, sizeof(p), typed,
	    sizeof(typed));
	for (i = 0; by && def != NULL && i < n; i++)
		if (strcmp(def, choices[i]) == 0) {
			d[0] = (char)menu_letter(menu_word(choices[i])[at[i]]);
			d[1] = '\0';
			def = d;
			break;
		}
	for (;;) {
		if ((ans = ask(p, def)) == NULL)
			return (NULL);
		for (i = 0; i < n; i++)
			if (strcasecmp(ans, choices[i]) == 0 ||
			    strcasecmp(ans, menu_word(choices[i])) == 0 ||
			    (by && ans[0] != '\0' && ans[1] == '\0' &&
			    menu_letter(ans[0]) ==
			    menu_letter(menu_word(choices[i])[at[i]])))
				break;
		if (i < n) {
			free(ans);
			if ((ans = strdup(choices[i])) == NULL)
				err(1, "strdup");
			return (ans);
		}
		if (ans[0] == '\0')
			say("Type %s.", typed);
		else
			say("'%s' is not an answer. Type %s.", ans, typed);
		free(ans);
	}
}

char *
ask_choice(const char *prompt, const char *const *choices, const char *def)
{
	return (ask_menu(prompt, choices, def, 1));
}

char *
ask_name(const char *prompt, const char *const *choices, const char *def)
{
	return (ask_menu(prompt, choices, def, 0));
}

/* The disk step: always show every disk, default the biggest blank one,
 * require a pick.  Returns a /dev path. */
static char *
ask_disk(const char *sysroot, const char *devroot)
{
	struct blockdev	 devs[INSTALL_DISKS_MAX];
	int		 n, i, big = -1, one = -1;
	char		*path;

	n = block_scan(sysroot, devroot, devs, sizeof(devs) / sizeof(devs[0]));
	if (n <= 0)
		errx(1, "no block devices found under %s", sysroot);

	/*
	 * Each disk by its bus, its model and what is on it: names move
	 * between boots, these do not, and they tell the stick this runs
	 * from and an install from the target disk.
	 */
	printf("\nDisks: name, size, bus, model, what is on it\n");
	for (i = 0; i < n; i++) {
		double	gib = (double)devs[i].size / (1024.0 * 1024.0 * 1024.0);

		printf("  %-8s %7.1f GiB  %-6s %-24s%s%s\n", devs[i].name, gib,
		    devs[i].bus[0] != '\0' ? devs[i].bus : "-",
		    devs[i].model[0] != '\0' ? devs[i].model : "-",
		    devs[i].removable ? "  removable" : "",
		    devs[i].media ? "  this stick" :
		    devs[i].install ? "  scrotwmos install, "
		    "has data" : devs[i].has_parts ? "  has data" :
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
		/* A disk that can be picked, for the hint: never the stick. */
		if (one < 0 && !devs[i].media)
			one = i;
	}
	if (one < 0)
		errx(1, "no disk to install on but the install stick");
	for (;;) {
		char	*pick = ask("\nWhich disk to install on? "
		    "(all its data is erased)",
		    big >= 0 ? devs[big].name : NULL);
		char	*name;

		if (pick == NULL)
			wizard_end();
		if (*pick == '\0') {		/* empty with no default */
			say("Type the name of a disk, such as %s.",
			    devs[one].name);
			free(pick);
			continue;
		}
		/* sdb or /dev/sdb: the same disk. */
		name = strncmp(pick, "/dev/", 5) == 0 ? pick + 5 : pick;
		for (i = 0; i < n; i++)
			if (strcmp(name, devs[i].name) == 0)
				break;
		if (i == n)
			say("'%s': no such disk.", pick);
		else if (devs[i].media)
			say("'%s': the install stick.", pick);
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
 * echo-disabled.  Ctrl-C is no terminating signal here (prompt_catch). */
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
 * A secret read, echo off when hidden; caller wipes and frees.  Read into
 * one buffer of ASK_SECRET_MAX, never grown -- a buffer realloc'd would
 * leave the secret in the heap it freed -- and a longer line is wiped and
 * refused.  A NUL typed is refused too: past it strlen would not reach
 * what was stored, so a caller's wipe of strlen bytes would leave it (and
 * crypt would take the secret cut short).  NULL on EOF or Ctrl-C, or on a
 * line too long or holding a NUL (said).
 */
static char *
ask_typed(const char *prompt, int hidden)
{
	struct sigaction	 old_term, old_quit, sa;
	struct prompt_sig	 ps;
	struct termios		 raw;
	char			*line;
	size_t			 n = 0;
	int			 c = EOF, over = 0, nul = 0, intr;

	if ((line = malloc(ASK_SECRET_MAX + 1)) == NULL)
		err(1, "malloc");
	/* Caught before the prompt is up: a Ctrl-C at it is the prompt's. */
	prompt_catch(&ps);
	step_break();		/* a step's open line ends first */
	/* The echo off before the prompt: a key typed at it is not shown. */
	if (hidden && isatty(STDIN_FILENO) &&
	    tcgetattr(STDIN_FILENO, &secret_tio) == 0) {
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = secret_onsig;
		(void)sigaction(SIGTERM, &sa, &old_term);
		(void)sigaction(SIGQUIT, &sa, &old_quit);
		raw = secret_tio;
		raw.c_lflag &= ~(tcflag_t)ECHO;
		secret_tio_off = 1;
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
	}
	printf("%s ", prompt);
	fflush(stdout);
	while (prompt_wait(&ps) == 0 && (c = getchar()) != EOF && c != '\n') {
		if (c == '\0')
			nul = 1;	/* read to its end, refuse it */
		else if (n == ASK_SECRET_MAX)
			over = 1;	/* read to its end, keep no more */
		else
			line[n++] = (char)c;
	}
	line[n] = '\0';
	if (secret_tio_off) {
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &secret_tio);
		secret_tio_off = 0;
		(void)sigaction(SIGTERM, &old_term, NULL);
		(void)sigaction(SIGQUIT, &old_quit, NULL);
	}
	if (hidden && !prompt_intr)
		printf("\n");	/* the Enter: not echoed, or no terminal */
	/* Shown, it is off the screen at once, a wrong one too. */
	if (!hidden)
		screen_clear();
	fflush(stdout);		/* before any refusal on stderr */
	intr = prompt_uncatch(&ps, !prompt_intr && (c == '\n' ||
	    (c == EOF && n > 0)));
	if (!intr && over)
		say("longer than %d characters: refused", ASK_SECRET_MAX);
	else if (!intr && nul)
		say("NUL: refused");
	if ((c == EOF && n == 0) || over || nul || intr) {
		explicit_bzero(line, ASK_SECRET_MAX + 1);
		free(line);
		return (NULL);
	}
	return (line);
}

/* A password: echo off (ask_typed). */
char *
ask_secret(const char *prompt)
{
	return (ask_typed(prompt, 1));
}

/*
 * A recovery phrase: shown as typed, twelve words being impossible to
 * type blind, kept as a secret is (ask_typed), and the screen cleared
 * once it is read, right or wrong.
 */
char *
ask_shown(const char *prompt)
{
	return (ask_typed(prompt, 0));
}

/*
 * The terminal of the person at the prompts, open to write: stdout's
 * when it is one, else stdin's (the stick's update: stdout a pipe to its
 * log, tee).  Never a pipe or a file.  The fd, or -1: no terminal.
 */
int
tty_open(void)
{
	const char	*t;

	if (isatty(STDOUT_FILENO))
		return (fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 0));
	if (isatty(STDIN_FILENO) && (t = ttyname(STDIN_FILENO)) != NULL)
		return (open(t, O_WRONLY | O_NOCTTY | O_CLOEXEC));
	return (-1);
}

/*
 * A person at a terminal: stdin one, to type on, and one to write to
 * (tty_open), stdout a pipe to a log or not.  1 or 0.
 */
int
tty_ok(void)
{
	int	fd;

	if (!isatty(STDIN_FILENO) || (fd = tty_open()) < 0)
		return (0);
	(void)close(fd);
	return (1);
}

/*
 * s, n bytes, to that terminal alone, never through stdout or its stdio
 * buffer: what no log may hold (a recovery phrase), or what a log has no
 * use for (screen_clear's escapes).  What stdout was given goes first.
 * 0, or -1: no terminal, or the write failed.
 */
int
tty_write(const char *s, size_t n)
{
	int	fd, rc;

	(void)fflush(stdout);
	step_break();		/* a step's open line ends first */
	if ((fd = tty_open()) < 0)
		return (-1);
	rc = write_exact(fd, s, n, NULL);
	(void)close(fd);
	return (rc);
}

/*
 * The screen and its scrollback cleared (home, erase, erase the saved
 * lines), on the terminal itself (tty_write): after a recovery phrase or
 * a secret was on it, shown or typed.  A secret never goes through
 * stdout (tty_write, a tty's own echo), so what a pipe to a log brings
 * the screen after the clear is no secret.
 */
void
screen_clear(void)
{
	static const char	clear[] = "\033[H\033[2J\033[3J";

	(void)tty_write(clear, sizeof(clear) - 1);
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
 * empty_ok, is empty; one it refuses said with its cause, "'x': why.",
 * an empty one asked for.  Caller frees.  NULL when the question gave
 * nothing (Ctrl-C, Ctrl-D).
 */
char *
ask_valid(const char *prompt, const char *def, const char *key,
    int empty_ok)
{
	const char	*why;
	char		*ans;

	for (;;) {
		if ((ans = ask(prompt, def)) == NULL)
			return (NULL);
		if (empty_ok && ans[0] == '\0')
			return (ans);
		if ((why = answer_why(key, ans)) == NULL)
			return (ans);
		if (ans[0] == '\0')
			say("Type an answer.");
		else
			say("'%s': %s.", ans, why);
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

/* A username no world has; NULL when the question gave nothing. */
static char *
ask_user(const char *prompt)
{
	char	*u;

	for (;;) {
		if ((u = ask_valid(prompt, NULL, "user", 0)) == NULL)
			return (NULL);
		if (!user_taken(u))
			break;
		say("'%s': taken.", u);
		free(u);
	}
	if ((taken[ntaken++] = strdup(u)) == NULL)
		err(1, "strdup");
	return (u);
}

/* The worlds' names, so no name is given twice. */
/* An A/B container world asked: a home the backup disk backs up. */
static int	 ab_home;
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

/*
 * A new world name, or vm's, into *namep (vm's empty: NULL); def offered
 * while it is free.  0, or -1 when the question gave nothing.
 */
static int
ask_world_name(const char *prompt, const char *def, int vm, char **namep)
{
	char	*name;

	*namep = NULL;
	if (def != NULL && name_taken(def))
		def = NULL;
	for (;;) {
		if ((name = ask_valid(prompt, def, "world_session", vm)) ==
		    NULL)
			return (-1);
		if (vm && name[0] == '\0') {
			free(name);
			return (0);
		}
		if (!name_taken(name))
			break;
		say("'%s': taken.", name);
		free(name);
	}
	if (vm)
		vnames[nvnames++] = name;
	else if ((names[nnames++] = strdup(name)) == NULL)
		err(1, "strdup");
	*namep = name;
	return (0);
}

/*
 * The package sets, a comma list of the parser's one list, which the
 * prompt shows; def the default, key the parser's.  Caller frees.  NULL
 * when the question gave nothing (Ctrl-C, Ctrl-D).
 */
static char *
ask_sets(const char *def, const char *key, const char *whose)
{
	char		 p[ASK_PROMPT_MAX];
	size_t		 i, n, off = 0;
	int		 r;

	for (n = 0; answer_pkgset(n) != NULL; n++)
		;
	p[0] = '\0';
	r = list_add(p, sizeof(p), &off, 0, 1, "", "Package sets%s%s? (comma "
	    "list of ", whose != NULL ? " for the " : "", whose != NULL ?
	    whose : "");
	for (i = 0; i < n; i++)
		r |= list_add(p, sizeof(p), &off, i, n, ", ", "%s",
		    answer_pkgset(i));
	if ((r | list_add(p, sizeof(p), &off, 0, 1, "", ")")) != 0)
		errx(1, "package sets: past prompt");
	return (ask_valid(p, def, key, 0));
}

static int	repo_has(const char *, const char *, const char *, char *,
		    size_t, char *, char **);
static void	repo_done(void);

/*
 * The package sets and other packages of a world or a session (whose
 * NULL), or of the disposable whose names, pdef the sets' default.  The
 * other packages one a line until an empty one, each asked again until
 * the list takes it (world_apps: a name, once, 32 at most) and the repo
 * has it (repo_has): never at the end.  A set's name
 * is that set, added to the sets once (world_packages).  Caller frees.
 * 0; -1 when a question gave nothing (Ctrl-C, Ctrl-D), both NULL.
 */
static int
ask_pkgs(const char *pdef, const char *whose, const char *fetch,
    const char *query, const char *repo, char **pk, char **apps)
{
	const char	*why;
	char		*a, *next, *bad, arch[64], q[96];

	*apps = NULL;
	if ((*pk = ask_sets(pdef, "world_packages", whose)) == NULL)
		return (-1);
	if ((*apps = strdup("")) == NULL)
		err(1, "strdup");
	(void)snprintf(q, sizeof(q), "Package to add%s%s? (Enter when done)",
	    whose != NULL ? " to the " : "", whose != NULL ? whose : "");
	for (;;) {
		if ((a = ask(q, NULL)) == NULL) {
			free(*pk);
			free(*apps);
			*pk = *apps = NULL;
			return (-1);
		}
		if (a[0] == '\0') {
			free(a);
			return (0);
		}
		/* A set's name is that set: one more of the sets. */
		if (answer_pkgset_packages(a) != NULL) {
			if (asprintf(&next, "%s,%s", *pk, a) < 0)
				err(1, "asprintf");
			if (!answer_valid("world_packages", next))
				say("'%s': a set given already.", a);
			else {
				free(*pk);
				*pk = next;
				next = NULL;
			}
		} else if (asprintf(&next, "%s%s%s", *apps, (*apps)[0] !=
		    '\0' ? "," : "", a) < 0)
			err(1, "asprintf");
		else if (strchr(a, ',') != NULL)
			say("'%s': one package a line.", a);
		else if ((why = answer_why("world_apps", next)) != NULL)
			say("'%s': %s.", a, why);
		else if (!repo_has(fetch, query, repo, arch, sizeof(arch), a,
		    &bad)) {
			/* No name asked: the index itself was not read. */
			if (bad == NULL)
				say("%s/%s: unreadable.", repo, arch);
			else
				say("'%s': not in %s.", bad, repo);
		} else {
			free(*apps);
			*apps = next;
			next = NULL;
		}
		free(next);
		free(a);
	}
}

/* The box's second GPU, plan_gpu's. */
static struct plan_held	box_gpu;
/* The box has a TPM 2.0: its ACPI table under the sysfs -G names. */
static int	box_tpm;

void
plan_gpu(const char *sys, struct plan_held *h)
{
	struct dev_box		 b;
	const struct gpu_fn	*f;
	size_t			 g;
	int			 k;

	memset(h, 0, sizeof(*h));
	if (dev_box_read(sys, NULL, &b) == 0 && b.box == GPU_BOX_READ) {
		h->shared = b.disp >= 0;
		for (g = 0; g < b.ng && h->kind != PLAN_GPU_NVIDIA; g++) {
			f = &b.fn[b.g[g].fi];
			if ((int)b.g[g].fi == b.disp ||
			    (f->cls >> 16) != GPU_CLASS_DISPLAY)
				continue;
			k = f->vendor == PCI_VENDOR_NVIDIA ? PLAN_GPU_NVIDIA :
			    PLAN_GPU_OTHER;
			if (k > h->kind) {
				h->kind = k;
				(void)snprintf(h->name, sizeof(h->name),
				    "%s %04x:%04x", f->addr, f->vendor,
				    f->device);
			}
		}
	}
	dev_box_free(&b);
}

int
plan_ask_gpu(const struct plan_held *h, const char *def, char **v,
    char **pk)
{
	char	*p, q[80];

	(void)snprintf(q, sizeof(q), "GPU %s for this VM?", h->name);
	if ((*v = ask_choice(q, answer_gpu_menu, def)) == NULL)
		return (-1);
	if (pk == NULL || h->kind != PLAN_GPU_NVIDIA ||
	    strcmp(*v, "none") == 0 || answer_has_set(*pk, "nvidia"))
		return (0);
	if (asprintf(&p, "%s%snvidia", *pk, **pk != '\0' ? "," : "") < 0)
		err(1, "asprintf");
	free(*pk);
	*pk = p;
	return (0);
}

/*
 * Session s's disposables (the install's question) into *list, "none" or
 * a comma list; a disposable that needs a GPU the VMs share (its
 * session_gpu) offered only when the box has one (gpu).  Each listed that
 * have[] has not: its package sets and packages asked as a session's are
 * (ask_pkgs: each package in the repo) and its program, into got[] by its
 * place, have[] then set.  0; -1 when a question gave nothing, *list NULL.
 */
static int
ask_disposables(const char *s, const char *fetch, const char *query,
    const char *repo, int gpu, char **list, int have[INSTALL_SHAPES],
    struct install_shape got[INSTALL_SHAPES])
{
	const struct install_shape_def	*d;
	struct install_shape		*g;
	char				 q[ASK_PROMPT_MAX];
	size_t				 i, k, n, off = 0;
	int				 r, no;

	/* Each one offered, then 'none': "(viewer, browser or 'none')". */
	for (i = 0, n = 1; (d = answer_shape_def(i)) != NULL; i++)
		n += gpu || d->gpu == NULL;
	r = list_add(q, sizeof(q), &off, 0, 1, "", "Disposables for %s? (",
	    s);
	for (i = 0, k = 0; (d = answer_shape_def(i)) != NULL; i++)
		if (gpu || d->gpu == NULL)
			r |= list_add(q, sizeof(q), &off, k++, n, " or ",
			    "%s", d->name);
	r |= list_add(q, sizeof(q), &off, k, n, " or ", "'none'");
	if ((r | list_add(q, sizeof(q), &off, 0, 1, "", ")")) != 0)
		errx(1, "disposables: past prompt");
	for (;;) {
		if ((*list = ask_valid(q, "none", "world_disposables", 0)) ==
		    NULL)
			return (-1);
		for (i = 0, no = 0; !gpu && (d = answer_shape_def(i)) != NULL;
		    i++)
			if (d->gpu != NULL && answer_has_set(*list, d->name) &&
			    !no++)
				say("'%s': no GPU here that VMs share.",
				    d->name);
		if (no == 0)
			break;
		free(*list);
	}
	for (i = 0; (d = answer_shape_def(i)) != NULL; i++) {
		if (have[i] || !answer_has_set(*list, d->name))
			continue;
		g = &got[i];
		if (ask_pkgs(d->packages, d->name, fetch, query, repo,
		    &g->packages, &g->apps) != 0)
			goto none;
		(void)snprintf(q, sizeof(q), "Program the %s runs?", d->name);
		if ((g->program = ask_valid(q, d->program, "shape_program",
		    0)) == NULL || (g->name = strdup(d->name)) == NULL)
			goto none;
		have[i] = 1;
	}
	return (0);
none:
	free(*list);
	*list = NULL;
	plan_shapes_free(got);
	return (-1);
}

void
plan_shapes_free(struct install_shape got[INSTALL_SHAPES])
{
	size_t	i;

	for (i = 0; i < INSTALL_SHAPES; i++) {
		free(got[i].name);
		free(got[i].packages);
		free(got[i].apps);
		free(got[i].program);
		memset(&got[i], 0, sizeof(got[i]));
	}
}

int
plan_disposables(const char *s, const char *repo,
    const struct plan_held *gpu, char **list, int have[INSTALL_SHAPES],
    struct install_shape got[INSTALL_SHAPES])
{
	int	r;

	r = ask_disposables(s, "xbps-fetch", "xbps-query", repo, gpu->shared,
	    list, have, got);
	repo_done();
	return (r);
}

/*
 * Session s's disposables written to f as key[s], and each one asked for
 * it (asked[], the caller's: each once an install) as its shape keys.  0;
 * -1 when a question gave nothing.
 */
static int
plan_gen_disposables(FILE *f, const char *key, const char *s,
    const char *fetch, const char *query, const char *repo,
    int asked[INSTALL_SHAPES])
{
	struct install_shape	 got[INSTALL_SHAPES];
	char			*list;
	size_t			 i;

	memset(got, 0, sizeof(got));
	if (ask_disposables(s, fetch, query, repo, box_gpu.shared, &list,
	    asked, got) != 0)
		return (-1);
	fprintf(f, "%s[%s]\t= %s\n", key, s, list);
	for (i = 0; i < INSTALL_SHAPES; i++)
		if (got[i].name != NULL)
			fprintf(f, "shape_packages[%s]\t= %s\n"
			    "shape_apps[%s]\t= %s\n"
			    "shape_program[%s]\t= %s\n", got[i].name,
			    got[i].packages, got[i].name, got[i].apps,
			    got[i].name, got[i].program);
	free(list);
	plan_shapes_free(got);
	return (0);
}

/*
 * The sessions beyond the default one, each a VM or a container on
 * workspaces of its own, the default keeping one: an A/B world's, world NULL
 * byol's, whose default is its host.  Each its network, its packages (pdef
 * its sets' default), a world session's held GPU (onit: the world's VM has
 * it), and its place in the share when share (byol: always asked; the first
 * join makes it).  Written to f as world_session or (byol) session keys.
 * 0, or -1 when a question gave nothing.
 */
static int
ask_sessions(FILE *f, const char *world, int share, const char *pdef,
    int onit, const char *fetch, const char *query, const char *repo,
    int asked[INSTALL_SHAPES])
{
	const char *const	 isos[] = { "container", "vm", NULL };
	const struct world_menu	*m, *vn = NULL, *cn = NULL;
	const char		*why;
	const char		*k = world != NULL ? "world_session" :
				    "session";
	char			*vs, *v = NULL, *sk = NULL, *cp = NULL;
	char			*spk = NULL, *sap = NULL, *g;
	char			 q[80], sq[80];
	unsigned int		 used;
	size_t			 i, max = world != NULL ? INSTALL_SESSIONS_MAX :
				    INSTALL_BYOL_SESSIONS_MAX;
	int			 sh, rc = -1;

	for (i = 0; (m = world_menu(i)) != NULL; i++) {
		vn = m->vm && strcmp(m->key, "world_net") == 0 ? m : vn;
		cn = !m->vm && strcmp(m->key, "world_net") == 0 ? m : cn;
	}
	if (world != NULL)
		(void)snprintf(q, sizeof(q), "Another session in %s? (name, "
		    "Enter when done)", world);
	else
		(void)snprintf(q, sizeof(q), "\nAnother session? (name, Enter "
		    "when done)");
	for (i = 0, used = 0; i < max; i++, free(v), v = NULL) {
		if (ask_world_name(q, NULL, 1, &vs) != 0)
			goto out;
		if (vs == NULL)
			break;
		for (;;) {
			if ((v = ask_valid("Workspaces? (e.g. 3-5 or 4,6)",
			    NULL, "session_ws", 0)) == NULL)
				goto out;
			if ((why = answer_ws_room(answer_ws(v), used,
			    world != NULL ? world : "host")) == NULL)
				break;
			say("'%s': %s.", v, why);
			free(v);
		}
		used |= answer_ws(v);
		if ((sk = ask_choice("Isolation?", isos, world != NULL ? "vm" :
		    "container")) == NULL)
			goto out;
		m = strcmp(sk, "vm") == 0 ? vn : cn;
		if ((cp = ask_choice(m->ask, m->v, m->def)) == NULL ||
		    ask_pkgs(pdef, NULL, fetch, query, repo, &spk, &sap) != 0)
			goto out;
		if (world != NULL && box_gpu.kind != PLAN_GPU_NONE &&
		    strcmp(sk, "vm") == 0) {
			if (plan_ask_gpu(&box_gpu, onit ? "none" : "graphics",
			    &g, &spk) != 0)
				goto out;
			fprintf(f, "world_session_gpu[%s]\t= %s\n", vs, g);
			onit |= strcmp(g, "none") != 0;
			free(g);
		}
		(void)snprintf(sq, sizeof(sq), "Put %s in the share?", vs);
		if ((sh = share ? ask_yes(sq, 0) : 0) < 0)
			goto out;
		(void)snprintf(sq, sizeof(sq), "%s_disposables", k);
		if (plan_gen_disposables(f, sq, vs, fetch, query, repo,
		    asked) != 0)
			goto out;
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
		    k, vs, sap, k, vs, sh ? "yes" : "no");
		free(sk);
		free(cp);
		free(spk);
		free(sap);
		sk = cp = spk = sap = NULL;
	}
	rc = 0;
out:
	free(v);
	free(sk);
	free(cp);
	free(spk);
	free(sap);
	return (rc);
}

/*
 * One world: its name, its users (two for A/B), its isolation (a decoy
 * is a vm, a rescue a container), its session fields (the menus, the
 * reach guest by default; none of a decoy's or rescue's), its packages,
 * and an A/B world's sessions, each with its own, written to f as world
 * keys.  0, or -1 when a question gave nothing.
 */
static int
ask_world(FILE *f, const char *kind, const char *fetch, const char *query,
    const char *repo, int asked[INSTALL_SHAPES])
{
	const char *const	 isos[] = { "container", "vm", NULL };
	const struct world_menu	*m;
	char			*name, *u1 = NULL, *u2 = NULL, *iso = NULL;
	char			*pk = NULL, *apps = NULL, *v, *g, sq[80];
	size_t			 i;
	int			 ab = strcmp(kind, "ab") == 0;
	int			 decoy = strcmp(kind, "decoy") == 0;
	int			 rescue = strcmp(kind, "rescue") == 0;
	int			 share = 0, onit = 0, y, rc = -1;

	printf("\n-- %s world --\n", ab ? "A/B" : kind);
	if (ask_world_name("World name?", decoy ? NULL : kind, 0,
	    &name) != 0)
		return (-1);
	if (ab ? (u1 = ask_user("Username?")) == NULL ||
	    (u2 = ask_user("Fallback username? (it boots the last "
	    "release)")) == NULL :
	    (u1 = ask_user("Username?")) == NULL)
		goto out;
	if (decoy) {
		if ((iso = strdup("vm")) == NULL)
			err(1, "strdup");
	} else if (rescue) {
		if ((iso = strdup("container")) == NULL)
			err(1, "strdup");
	} else if ((iso = ask_choice("Isolation?", isos, "container")) == NULL)
		goto out;
	fprintf(f, "world[%s]\t= %s\n", name, kind);
	fprintf(f, "world_users[%s]\t= %s%s%s\n", name, u1,
	    u2 != NULL ? "," : "", u2 != NULL ? u2 : "");
	fprintf(f, "world_isolation[%s]\t= %s\n", name, iso);
	ab_home |= ab && strcmp(iso, "container") == 0;
	/*
	 * Its session fields, rescue's pinned (the dom0's network), and a
	 * decoy's: it reaches the internet only.
	 */
	for (i = 0; !rescue && (m = world_menu(i)) != NULL; i++) {
		/* The language the keyboard's (answer_lang), never asked. */
		if (decoy || m->vm != (strcmp(iso, "vm") == 0) ||
		    strcmp(m->key, "world_lang") == 0)
			continue;
		if ((v = ask_choice(m->ask, m->v, m->def)) == NULL)
			goto out;
		fprintf(f, "%s[%s]\t= %s\n", m->key, name, v);
		free(v);
	}
	if (ask_pkgs(rescue ? "shell,rescue" : "shell,firefox", NULL, fetch,
	    query,
	    repo, &pk, &apps) != 0)
		goto out;
	if (ab && box_gpu.kind != PLAN_GPU_NONE && strcmp(iso, "vm") == 0) {
		if (plan_ask_gpu(&box_gpu, "graphics", &g, &pk) != 0)
			goto out;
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
		if ((share = ask_yes("Share /share between sessions?", 0)) <
		    0)
			goto out;
		(void)snprintf(sq, sizeof(sq), "Put %s in the share?", name);
		if ((y = share ? ask_yes(sq, 0) : 0) < 0)
			goto out;
		fprintf(f, "world_share[%s]\t= %s\n", name, y ? "yes" : "no");
		if (plan_gen_disposables(f, "world_disposables", name, fetch,
		    query, repo, asked) != 0)
			goto out;
		if (ask_sessions(f, name, share, pk, onit, fetch, query,
		    repo, asked) != 0)
			goto out;
	}
	rc = 0;
out:
	free(name);
	free(u1);
	free(u2);
	free(iso);
	free(pk);
	free(apps);
	return (rc);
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
	int		 asked[INSTALL_SHAPES] = { 0 };
	int		 rescue = 0, decoy = 0, n;

	if (ask_world(f, "ab", fetch, query, repo, asked) != 0)
		wizard_end();
	while (nnames < INSTALL_WORLDS_MAX) {
		n = 0;
		if (!rescue)
			kinds[n++] = "rescue";
		if (!decoy)
			kinds[n++] = "decoy";
		kinds[n++] = "ab";
		kinds[n++] = "done";
		kinds[n] = NULL;
		k = wizard(ask_choice("\nAdd a world?", kinds, rescue ? "done" :
		    "rescue"));
		if (strcmp(k, "done") == 0) {
			free(k);
			break;
		}
		rescue |= strcmp(k, "rescue") == 0;
		decoy |= strcmp(k, "decoy") == 0;
		if (ask_world(f, k, fetch, query, repo, asked) != 0)
			wizard_end();
		free(k);
	}
	return (decoy);
}

int
plan_pkgs(const char *pdef, const char *repo, char **pk, char **apps)
{
	int	r;

	r = ask_pkgs(pdef, NULL, "xbps-fetch", "xbps-query", repo, pk, apps);
	repo_done();
	return (r);
}

int
plan_world(FILE *f, const char *repo, const struct plan_held *gpu)
{
	const char *const	 kinds[] = { "ab", "decoy", "rescue", NULL };
	char			*k;
	int			 asked[INSTALL_SHAPES] = { 0 };
	int			 rc = -1;

	box_gpu = *gpu;
	if ((k = ask_choice("Kind of world?", kinds, "ab")) != NULL &&
	    ask_world(f, k, "xbps-fetch", "xbps-query", repo, asked) == 0)
		rc = 0;
	free(k);
	while (nnames > 0)
		free(names[--nnames]);
	while (ntaken > 0) {
		ntaken--;
		explicit_bzero(taken[ntaken], strlen(taken[ntaken]));
		free(taken[ntaken]);
	}
	while (nvnames > 0)
		free(vnames[--nvnames]);
	repo_done();
	return (rc);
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

/* The nonfree index fetched into dir, and its directory, removed. */
static void
repo_nonfree_done(const char *dir)
{
	char		out[PATH_MAX + 96];
	struct utsname	u;

	if (uname(&u) == 0 && (size_t)snprintf(out, sizeof(out),
	    "%s/nonfree/%s-repodata", dir, u.machine) < sizeof(out))
		(void)unlink(out);
	if ((size_t)snprintf(out, sizeof(out), "%s/nonfree", dir) <
	    sizeof(out))
		(void)rmdir(out);
}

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
	repo_nonfree_done(rh_dir);
	(void)rmdir(rh_dir);
	free(rh_repo);
	rh_repo = NULL;
}

/*
 * Does repo hold the packages' index, <arch>-repodata (glibc), as xbps
 * reads it?  A path is looked at; a URL is fetched by fetch (xbps-fetch,
 * or a test's stand-in) into a directory of our own, once a run
 * (repo_done).  And each of pkgs (a comma list, cut up; NULL: none),
 * asked of query (xbps-query, or a stand-in) rooted there, then of its
 * nonfree, as the install takes from both: no repo of this host's is
 * asked.  arch is the index's name, *bad the package not there, for the
 * caller to say.
 */
static int
repo_has(const char *fetch, const char *query, const char *repo, char *arch,
    size_t alen, char *pkgs, char **bad)
{
	struct utsname	 u;
	struct stat	 sb;
	char		 dir[PATH_MAX], out[PATH_MAX + 64];
	char		 url[PATH_MAX], at[PATH_MAX + 32];
	char		 nfdir[PATH_MAX + 16], nfout[PATH_MAX + 96];
	char		 nfurl[PATH_MAX + 96], nfat[PATH_MAX + 32];
	const char	*fv[] = { fetch, "-o", out, url, NULL };
	const char	*nfv[] = { fetch, "-o", nfout, nfurl, NULL };
	const char	*qv[] = { query, "-r", dir, at, "-R", NULL, NULL };
	const char	*nqv[] = { query, "-r", dir, nfat, "-R", NULL, NULL };
	int		 ok, nf, fetched = 0;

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
	/*
	 * Its nonfree, which the install takes from too (fill.c): the
	 * path's own, or fetched beside the index once.  None is no fault:
	 * a name only there is not found.
	 */
	(void)snprintf(nfdir, sizeof(nfdir), "%s/nonfree", repo[0] == '/' ?
	    repo : dir);
	(void)snprintf(nfout, sizeof(nfout), "%s/%s", nfdir, arch);
	(void)snprintf(nfat, sizeof(nfat), "--repository=%s", nfdir);
	(void)snprintf(nfurl, sizeof(nfurl), "%s/nonfree/%s", repo, arch);
	if (ok && repo[0] != '/' && mkdir(nfdir, 0700) == 0 && !quiet(nfv))
		(void)unlink(nfout);
	nf = stat(nfout, &sb) == 0 && S_ISREG(sb.st_mode);
	while (ok && (qv[5] = nqv[5] = *bad = strsep(&pkgs, ",")) != NULL)
		ok = quiet(qv) || (nf && quiet(nqv));
	if (!fetched) {
		(void)unlink(out);
		repo_nonfree_done(dir);
		(void)rmdir(dir);
	}
	return (ok);
}

/*
 * A dom0's backup disk, after its worlds, when one is an A/B container (a
 * home to back up): asked only when a USB disk other than the install
 * disk and this stick has a by-id name, as F11's p takes a USB disk and
 * the plan never names sdX (names move between boots).  none writes no
 * key.
 */
static void
ask_backup(FILE *f, const char *sysroot, const char *devroot,
    const char *disk)
{
	struct blockdev	 devs[INSTALL_DISKS_MAX];
	char		 byid[INSTALL_DISKS_MAX][ASK_BYID_MAX];
	char		 list[ASK_PROMPT_MAX], p[ASK_PROMPT_MAX + 32];
	char		*s, *name;
	int		 offer[INSTALL_DISKS_MAX], n, i, k = 0, m;
	size_t		 off;

	if (devroot == NULL || (n = block_scan(sysroot, devroot, devs,
	    INSTALL_DISKS_MAX)) <= 0)
		return;
	off = strlen("none");
	for (i = 0; i < n; i++) {
		offer[i] = 0;
		if (devs[i].media || strcmp(disk + 5, devs[i].name) == 0 ||
		    strcmp(devs[i].bus, "usb") != 0 ||
		    disk_byid_name(devroot, devs[i].name, byid[i],
		    sizeof(byid[i])) != 0 || off + strlen(devs[i].name) + 5 >
		    sizeof(list))
			continue;
		offer[i] = 1;
		off += strlen(devs[i].name) + 4;
		k++;
	}
	if (k == 0)
		return;
	/* The disks offered as "sdb, sdc or none". */
	for (i = 0, m = 0, off = 0, list[0] = '\0'; i < n; i++)
		if (offer[i])
			(void)list_add(list, sizeof(list), &off, (size_t)m++,
			    (size_t)k + 1, " or ", "%s", devs[i].name);
	(void)list_add(list, sizeof(list), &off, (size_t)k, (size_t)k + 1,
	    " or ", "none");
	(void)snprintf(p, sizeof(p), "\nBackup disk? (%s)", list);
	for (;;) {
		if ((s = ask(p, "none")) == NULL)
			wizard_end();
		if (strcmp(s, "none") == 0) {
			free(s);
			return;
		}
		name = strncmp(s, "/dev/", 5) == 0 ? s + 5 : s;
		for (m = 0; m < n && strcmp(name, devs[m].name) != 0; m++)
			;
		if (m < n && offer[m])
			break;
		if (m == n)
			say("'%s' is not an answer. Type %s.", s, list);
		else if (devs[m].media)
			say("'%s': the install stick.", s);
		else if (strcmp(disk + 5, devs[m].name) == 0)
			say("'%s': the install disk.", s);
		else if (strcmp(devs[m].bus, "usb") != 0)
			say("'%s': not USB.", s);
		else
			say("'%s': no by-id name.", s);
		free(s);
	}
	fprintf(f, "backup_disk    = %s\n", byid[m]);
	free(s);
}

/*
 * What a dom0's first boot gives with no F5 or F9 (at
 * install; only a device plugged in later is asked there): the box on
 * the stick (sys) read as the boot reads it; each network card the
 * release has not measured, alone in its IOMMU group, allowed; then each
 * option ROM of a device its release row or this install allows,
 * approved.  yes by default; each yes a key, nic_allow or rom_approve.
 * A box with no identity is asked no card: no record binds one there.
 * Each card shown by its address and make and model (pci.ids at ids),
 * or its ids when the file has no name.
 */
static void
ask_devices(FILE *f, const char *sys, const char *ids)
{
	struct dev_box		 b;
	struct gpu_rom_id	 id;
	struct gpu_rom_rec	 rom;
	uint8_t			 boxid[GPU_ROM_SHA];
	char			 p[ASK_PROMPT_MAX];
	char			 hex[2 * GPU_ROM_SHA + 1];
	char			 name[GPU_ROM_NAME_LEN];
	const char		*addr;
	int			 allow[DEV_MAX], ident;
	size_t			 g, j;

	if (appliance_devs(sys, &b) != 0)
		return;
	ident = gpu_box_ident(sys, boxid) == 0;
	for (g = 0; g < b.ng; g++) {
		allow[g] = 0;
		addr = b.fn[b.g[g].fi].addr;
		if (!ident || !dev_box_installable(&b, g) ||
		    gpu_rom_id_read(sys, addr, &id) != 0)
			continue;
		(void)gpu_rom_id_name(ids, &id, name, sizeof(name));
		(void)snprintf(p, sizeof(p), "Allow network card %s %s?", addr,
		    name);
		if ((allow[g] = wizard_yes(p, 1)))
			fprintf(f, "nic_allow[%s]\t= %04x:%04x:%04x:%04x\n",
			    addr, id.vendor, id.device, id.subvendor,
			    id.subdevice);
	}
	for (g = 0; g < b.ng; g++) {
		addr = b.fn[b.g[g].fi].addr;
		if (!appliance_rom_asked(&b, g, allow[g]) ||
		    appliance_rom_read(sys, addr, &rom) != 0)
			continue;
		for (j = 0; j < GPU_ROM_SHA; j++)
			(void)snprintf(hex + 2 * j, 3, "%02x", rom.sha[j]);
		(void)gpu_rom_id_name(ids, &rom.id, name, sizeof(name));
		(void)snprintf(p, sizeof(p), "Approve ROM %s %.8s %s?", addr,
		    hex, name);
		if (wizard_yes(p, 1))
			fprintf(f, "rom_approve[%s]\t= %s\n", addr, hex);
	}
	dev_box_free(&b);
}

/*
 * The advanced questions, each with its default; skipped unless asked.
 * The repo, given or the worlds' default, for their packages; caller frees.
 */
static char *
ask_advanced(FILE *f, int dom0, const char *fetch, int *advp)
{
	char			*s = NULL, *bad, arch[64];
	int			 fill;

	*advp = wizard_yes("\nAsk the advanced questions?", 0);
	if (*advp) {
		/* byol's alone: a dom0 has no use for it. */
		if (!dom0) {
			s = wizard(ask_valid("Serial console? (e.g. "
			    "ttyS0,115200, Enter for none)", NULL,
			    "serial_console", 1));
			if (s[0] != '\0')
				fprintf(f, "serial_console = %s\n", s);
			free(s);
		}
		/* A dom0's policy; byol's is its own OS's. */
		if (dom0)
			fprintf(f, "allow_hotplug  = %s\n", wizard_yes("Allow "
			    "devices plugged in after boot?", 0) ? "yes" :
			    "no");
		/*
		 * The swap, a dom0's or a byol's, auto by default (the RAM
		 * and a tenth: room for a dump of all of RAM); install
		 * refuses a disk too small for it (appliance_room), asking
		 * a smaller swap; none asks no fill.
		 */
		s = wizard(ask_valid("Swap size? (auto, none, 8G or 4096M)",
		    "auto", "swap", 0));
		fprintf(f, "swap           = %s\n", s);
		/* none: nothing to fill. */
		fill = strcmp(s, "none") != 0;
		free(s);
		if (fill)
			fprintf(f, "swap_fill      = %s\n", wizard_yes("Fill "
			    "the swap with random data?", 1) ? "yes" : "no");
		/* byol's desktop, its user's choice. */
		if (!dom0)
			fprintf(f, "dark           = %s\n",
			    wizard_yes("Dark mode?", 1) ? "yes" : "no");
		/*
		 * byol's boot by the TPM, asked only when the box has one
		 * (its ACPI table: the installer's kernel has no TPM
		 * driver).  yes: the TPM alone, the password the fallback;
		 * password: the TPM and the password, the recovery phrase
		 * the fallback.
		 */
		if (!dom0 && box_tpm) {
			const char *const tpm[] = { "no", "yes", "password",
			    NULL };

			printf("yes: the TPM alone; password: the TPM and the "
			    "password.\n");
			s = wizard(ask_choice("Unlock by the TPM at boot?", tpm,
			    "no"));
			fprintf(f, "tpm            = %s\n", s);
			free(s);
		}
		/* Asked again until it holds the packages: never at the end. */
		for (;;) {
			s = wizard(ask_valid("Package repository?",
			    INSTALL_REPO_DEFAULT, "repo", 0));
			if (repo_has(fetch, NULL, s, arch, sizeof(arch),
			    NULL, &bad))
				break;
			say("'%s': has no %s.", s, arch);
			free(s);
		}
		fprintf(f, "repo           = %s\n", s);
	}
	/* Not asked: the default mirror. */
	if (s == NULL && (s = strdup(INSTALL_REPO_DEFAULT)) == NULL)
		err(1, "strdup");
	return (s);
}

/*
 * Is kbd a layout the boot reads (answer_console) and, a dom0's, one the
 * release rel compiled (its keymaps/)?  1 or 0.
 */
static int
layout_ok(const char *kbd, int dom0, const char *rel)
{
	char	*kp;

	if (answer_console(kbd) == NULL)
		return (0);
	if (!dom0)
		return (1);
	if (rel == NULL || (kp = appliance_keymap_path(rel, kbd)) == NULL)
		return (0);
	free(kp);
	return (1);
}

/*
 * The keyboard, asked as the stick asks it: the layouts it takes listed
 * first, and again for '?'.  Caller frees.
 */
static char *
ask_layout(int dom0, const char *rel)
{
	const char	*l;
	char		*kbd;
	size_t		 i;
	int		 show = 1;

	for (;;) {
		if (show) {
			printf("Keyboard layouts:");
			for (i = 0; (l = answer_layout(i)) != NULL; i++)
				if (layout_ok(l, dom0, rel))
					printf(" %s", l);
			printf("\n");
		}
		kbd = wizard(ask("Keyboard layout? (name, or '?' for the list)",
		    "us"));
		show = strcmp(kbd, "?") == 0;
		if (!show && layout_ok(kbd, dom0, rel))
			return (kbd);
		if (!show)
			say("'%s' is not an answer. Type a layout's name, or "
			    "'?'.", kbd);
		free(kbd);
	}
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
		say("the answers do not parse: nothing written");
		(void)unlink(tmp);
		return (-1);
	}
	answer_free(&chk);
	if (out == NULL) {
		(void)unlink(tmp);
		printf("\n# ---- plan ----\n%s", plan);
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
	const char	*const byol[] = { "byol", NULL };
	const char	*out = NULL, *sysroot = "/sys/block", *release = NULL;
	const char	*devroot = NULL, *gpusys = "/sys";
	const char	*ids = GPU_PCI_IDS;
	const char	*mark = WIZARD_MEDIA_MARK, *fetch = "xbps-fetch";
	const char	*query = "xbps-query", *given = NULL;
	const char	*given_kbd = NULL;
	char		*base, *kbd, *disk, *tz, *host, *pk, *plan = NULL;
	char		*kp = NULL;
	char		*rel, *repo;
	size_t		 plen = 0, i;
	FILE		*f;
	int		 ai, dom0, media, decoy = 0, rc = 0, adv, iommu;
	int		 asked[INSTALL_SHAPES] = { 0 };

	for (ai = 1; ai < argc; ai++) {
		if (strcmp(argv[ai], "-o") == 0 && ai + 1 < argc)
			out = argv[++ai];
		else if (strcmp(argv[ai], "-S") == 0 && ai + 1 < argc)
			sysroot = argv[++ai];	/* a fixture, for the tests */
		else if (strcmp(argv[ai], "-D") == 0 && ai + 1 < argc)
			devroot = argv[++ai];	/* its nodes, the tests' */
		else if (strcmp(argv[ai], "-G") == 0 && ai + 1 < argc)
			gpusys = argv[++ai];	/* the GPUs' and TPM's sysfs */
		else if (strcmp(argv[ai], "-I") == 0 && ai + 1 < argc)
			ids = argv[++ai];	/* the cards' names, the tests' */
		else if (strcmp(argv[ai], "-R") == 0 && ai + 1 < argc)
			release = argv[++ai];	/* the media's, for the tests */
		else if (strcmp(argv[ai], "-M") == 0 && ai + 1 < argc)
			mark = argv[++ai];	/* the media's mark, the tests' */
		else if (strcmp(argv[ai], "-F") == 0 && ai + 1 < argc)
			fetch = argv[++ai];	/* the repo's fetch, the tests' */
		else if (strcmp(argv[ai], "-Q") == 0 && ai + 1 < argc)
			query = argv[++ai];	/* the packages' query, tests' */
		else if (strcmp(argv[ai], "-B") == 0 && ai + 1 < argc &&
		    (strcmp(argv[ai + 1], "dom0") == 0 ||
		    strcmp(argv[ai + 1], "byol") == 0))
			given = argv[++ai];	/* the base, the stick's */
		else if (strcmp(argv[ai], "-K") == 0 && ai + 1 < argc)
			given_kbd = argv[++ai];	/* the stick's, asked first */
		else {
			fprintf(stderr, "usage: swmtool plan [-o <file>] "
			    "[-B dom0|byol] [-K <layout>] "
			    "[-S <sysfs block dir>] [-D <dev dir>] "
			    "[-G <sysfs>] [-I <pci.ids>] "
			    "[-R <release dir>] [-M <media mark>] "
			    "[-F <fetch>] [-Q <query>]\n");
			return (2);
		}
	}
	plan_gpu(gpusys, &box_gpu);
	{
		char	tpm[PATH_MAX];

		box_tpm = (size_t)snprintf(tpm, sizeof(tpm), "%s%s", gpusys,
		    INSTALL_TPM_ACPI + strlen("/sys")) < sizeof(tpm) &&
		    access(tpm, F_OK) == 0;
	}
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
		printf("swmtool plan: %s\n", out != NULL ? out : "stdout");
	/*
	 * The base given (-B: the stick asked it first), or asked.  A box
	 * with no IOMMU is offered byol alone, and a dom0 given is refused:
	 * no device's DMA is kept from its memory.
	 */
	iommu = sys_iommu(gpusys);
	if (!iommu && (given == NULL || strcmp(given, "dom0") == 0))
		printf("This machine has no IOMMU: no dom0 install.\n"
		    "Turn on VT-d or AMD-Vi in the firmware setup for a "
		    "dom0.\n");
	if (given != NULL) {
		if (!iommu && strcmp(given, "dom0") == 0)
			errx(1, "-B dom0: this machine has no IOMMU");
		if ((base = strdup(given)) == NULL)
			err(1, "strdup");
	} else
		base = wizard(ask_choice("Install?", iommu ? bases : byol,
		    iommu ? "dom0" : "byol"));
	dom0 = strcmp(base, "dom0") == 0;
	/*
	 * The keyboard, a dom0's as a byol's, here: one the boot reads its
	 * passwords in (answer_console), and a dom0's one the release
	 * compiled (its keymaps/), which the stub serves.  A release with
	 * none, not even US's, lays no appliance down.  The stick asks it
	 * first and gives it (-K), its console in it from then on: one not
	 * valid is refused, not asked again.
	 */
	if (dom0 && (rel == NULL || (kp = appliance_keymap_path(rel,
	    "us")) == NULL))
		errx(1, "release: no keymaps");
	free(kp);
	kp = NULL;
	if (given_kbd != NULL) {
		if (!layout_ok(given_kbd, dom0, rel))
			errx(1, "-K %s: unknown layout", given_kbd);
		if ((kbd = strdup(given_kbd)) == NULL)
			err(1, "strdup");
	} else
		kbd = ask_layout(dom0, rel);
	disk = ask_disk(sysroot, devroot);
	host = wizard(ask_valid("System hostname?", "scrotwmos", "hostname",
	    0));
	if (dom0) {
		if ((tz = strdup("UTC")) == NULL)
			err(1, "strdup");
	} else {
		for (;;) {	/* a real zone, not just a well-formed one */
			tz = ask("What timezone are you in?", "UTC");
			if (tz == NULL)
				wizard_end();
			if (answer_valid("timezone", tz))
				break;
			say("'%s': unknown timezone.", tz);
			suggest_timezones(tz);
			free(tz);
		}
	}

	fprintf(f, "# scrotwmos install plan -- generated by swmtool plan\n");
	fprintf(f, "base           = %s\n", base);
	fprintf(f, "keyboard       = %s\n", kbd);
	fprintf(f, "disk           = %s\n", disk);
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
	 * always encrypted too; its worlds each name their own sets.
	 */
	if (!dom0) {
		pk = wizard(ask_sets("shell", "packages", NULL));
		fprintf(f, "packages       = %s\n", pk);
		free(pk);
	}
	repo = ask_advanced(f, dom0, fetch, &adv);
	if (dom0) {
		decoy = ask_worlds(f, fetch, query, repo);
		/* Advanced's last, a dom0's: byol has no backup place. */
		if (adv && ab_home)
			ask_backup(f, sysroot, devroot, disk);
		/* The box's own cards: on the stick alone, the box it lays. */
		if (media)
			ask_devices(f, gpusys, ids);
	} else if (ask_sessions(f, NULL, 1, "shell", 0, fetch, query,
	    repo, asked) != 0)
		wizard_end();
	free(repo);

	if (fclose(f) != 0)
		err(1, "plan in memory");
	if (plan_write(out, plan, plen) != 0) {
		rc = 1;
		goto done;		/* still free below */
	}
	if (!media && out != NULL) {
		printf("\nWROTE: %s\n", out);
		printf("INSTALL: swmtool install %s\n", out);
	}

	/* A plan that names a decoy tells that there is one. */
	if (decoy)
		say("\nThese answers name the decoy: keep them private.");

 done:
	repo_done();
	if (plan != NULL) {
		explicit_bzero(plan, plen);
		free(plan);
	}
	free(base);
	free(rel);
	free(kbd);
	free(disk);
	free(host);
	free(tz);
	for (i = 0; i < ntaken; i++)
		free(taken[i]);
	for (i = 0; i < nnames; i++)
		free(names[i]);
	for (i = 0; i < nvnames; i++)
		free(vnames[i]);
	ntaken = nnames = nvnames = 0;
	ab_home = 0;
	return (rc);
}
