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
 * test_osrelease — the os-release the guest's root carries, handed
 * every shape a userland or a hostile disk could put at the path:
 * quoted and bare, a decoy ID_LIKE before it, names with characters
 * a name does not have, a first ID line that is wrong before one
 * that is right, a fifo that would block PID 1 for ever, a link, a
 * directory, a file cut at the cap in the middle of its ID line.
 * The whole run sits under a watchdog.
 */

#include "kernel/osrelease.h"

#include <sys/stat.h>
#include <sys/wait.h>

#include <fcntl.h>

#include <err.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WATCHDOG_S	20

static int	failures;
static int	tests;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond) {
		printf("  PASS: %s\n", what);
	} else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

static void
fatal_handler(int sig)
{
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

static void
put(const char *path, const char *text)
{
	FILE	*f;

	f = fopen(path, "w");
	if (f == NULL)
		err(1, "fopen %s", path);
	if (fputs(text, f) == EOF || fclose(f) != 0)
		err(1, "write %s", path);
}

/* osrelease_id says what want says, and leaves id as it should. */
static int
reads(const char *path, const char *want)
{
	char	id[OSRELEASE_ID_MAX + 1];
	int	rv;

	memset(id, 'x', sizeof(id));
	rv = osrelease_id(path, id, sizeof(id));
	if (want == NULL)
		return (rv == -1 && id[0] == '\0');
	return (rv == 0 && strcmp(id, want) == 0);
}

int
main(void)
{
	static const struct {
		const char	*text;
		const char	*want;
		const char	*what;
	} texts[] = {
		{ "NAME=\"Void\"\nID=\"void\"\nPRETTY_NAME=\"Void Linux\"\n",
		    "void", "a quoted ID between other keys" },
		{ "ID=void\n", "void", "a bare ID" },
		{ "ID='alpine'\n", "alpine", "a single-quoted ID" },
		{ "ID_LIKE=debian\nID=ubuntu\n", "ubuntu",
		    "ID_LIKE before ID is not ID" },
		{ "ID=alpine", "alpine", "an ID on a last line without a newline" },
		{ "ID=a.b_c-9\n", "a.b_c-9", "dots, underscores, dashes and digits" },
		{ "ID=abcdefghijklmnopqrstuvwxyz012345\n",
		    "abcdefghijklmnopqrstuvwxyz012345", "thirty-two characters" },
		{ "ID=abcdefghijklmnopqrstuvwxyz0123456\n", NULL,
		    "thirty-three characters are nothing" },
		{ "NAME=Fake\nVERSION=1\n", NULL, "no ID line is nothing" },
		{ "", NULL, "an empty file is nothing" },
		{ "ID=\n", NULL, "an empty ID is nothing" },
		{ "ID=\"\"\n", NULL, "an empty quoted ID is nothing" },
		{ "ID=Fo o\n", NULL, "a space or a capital is nothing" },
		{ "ID=void\r\n", NULL, "a carriage return is nothing" },
		{ "ID=\"void\n", NULL, "an unbalanced quote is nothing" },
		{ "ID=/etc/passwd\n", NULL, "a slash is nothing" },
		{ "ID=Bad!\nID=good\n", NULL,
		    "the first ID line decides, a good second one does not" },
		{ "ID=\"void\" \n", NULL, "trailing space is nothing" },
		/*
		 * The two shapes the shared charset admits and an ID's
		 * does not.  Without them osrelease_id's narrowing loop
		 * could be deleted whole and every case here would
		 * still pass: "ID=Fo o" is refused by the space, in
		 * conf_value, and never reaches the loop at all.
		 */
		{ "ID=VOID\n", NULL, "an upper-case ID is not an ID" },
		{ "ID=en@euro\n", NULL, "a locale modifier is not an ID" },
		{ "ID=vOid\n", NULL, "one upper-case letter is enough" },
	};
	char	dir[] = "/tmp/osrelease-XXXXXX";
	char	path[PATH_MAX], other[PATH_MAX];
	size_t	i;

	signal(SIGALRM, fatal_handler);
	alarm(WATCHDOG_S);
	if (mkdtemp(dir) == NULL)
		err(1, "mkdtemp");
	snprintf(path, sizeof(path), "%s/os-release", dir);
	snprintf(other, sizeof(other), "%s/other", dir);

	printf("--- test_osrelease ---\n");
	check(reads(path, NULL), "a missing file is nothing");
	for (i = 0; i < sizeof(texts) / sizeof(texts[0]); i++) {
		put(path, texts[i].text);
		check(reads(path, texts[i].want), texts[i].what);
	}
	unlink(path);

	/* The shapes a hostile disk can put at the path. */
	if (mkfifo(path, 0644) != 0)
		err(1, "mkfifo");
	check(reads(path, NULL), "a fifo is nothing, and does not block");
	unlink(path);

	/* /etc/os-release is a link on Void, as os-release(5) has it. */
	put(other, "ID=void\n");
	if (symlink(other, path) != 0)
		err(1, "symlink");
	check(reads(path, "void"), "a link to a plain file is that file");
	unlink(path);
	unlink(other);

	/*
	 * Past the cap: an ID line that starts before the cut and ends
	 * after it is not read; one wholly before it is.
	 */
	{
		FILE	*f;
		size_t	 n;

		f = fopen(path, "w");
		if (f == NULL)
			err(1, "fopen %s", path);
		for (n = 0; n < 65532; n += 2)
			fputs("x\n", f);
		fputs("ID=void\n", f);	/* bytes 65532..65539: cut at 65536 */
		if (fclose(f) != 0)
			err(1, "write %s", path);
		check(reads(path, NULL),
		    "an ID line cut by the cap is nothing");
		f = fopen(path, "w");
		if (f == NULL)
			err(1, "fopen %s", path);
		fputs("ID=void\n", f);
		for (n = 0; n < 65536; n += 7)
			fputs("NAME=x\n", f);
		if (fclose(f) != 0)
			err(1, "write %s", path);
		check(reads(path, "void"),
		    "an ID line before the cap is read whatever follows");
		unlink(path);
	}

	if (mkdir(path, 0755) != 0)
		err(1, "mkdir");
	check(reads(path, NULL), "a directory is nothing");
	rmdir(path);

	{
		char	small[4];

		put(path, "ID=void\n");
		check(osrelease_id(path, small, sizeof(small)) == -1 &&
		    small[0] == '\0', "a name that does not fit is nothing");
		unlink(path);
	}

	/*
	 * The same reader serves the guest's locale.conf, which is the
	 * same format read off the same untrusted disk.  Any key, and
	 * the two shapes a hand-rolled parser gets wrong.
	 */
	{
		char	v[65];

		put(path, "LC_ALL=C\nLANG=en_US.UTF-8\n");
		check(conf_value(path, "LANG=", v, sizeof(v)) == 0 &&
		    strcmp(v, "en_US.UTF-8") == 0,
		    "a locale name, with its case and its territory");
		check(conf_value(path, "LC_ALL=", v, sizeof(v)) == 0 &&
		    strcmp(v, "C") == 0, "any key, not just ID");
		unlink(path);

		/*
		 * A line longer than a reader's buffer must not be cut
		 * into pieces each taken as a line of its own: one that
		 * visibly sets LC_ALL would then set LANG.
		 */
		{
			FILE	*f = fopen(path, "w");
			int	 k;

			if (f == NULL)
				err(1, "fopen");
			fputs("LC_ALL=", f);
			/*
			 * Long enough to cross the reader's own cap.  A
			 * few hundred bytes proved nothing: the reader
			 * slurps the whole file and splits it on
			 * newlines, so any buffer bigger than the line
			 * passes — a reintroduced fgets with a 1 KiB
			 * buffer among them.  The property is that a
			 * line running past the cap is refused, and only
			 * a line that runs past the cap can test it.
			 */
			for (k = 0; k < 70000; k++)
				fputc('A', f);
			fputs("LANG=smuggled\n", f);
			fclose(f);
		}
		check(conf_value(path, "LANG=", v, sizeof(v)) == -1,
		    "a long line is one line, and cannot smuggle a key");
		unlink(path);

		/*
		 * And a line the cap cuts is not read as the part that
		 * fit.  Filler to byte 65530, then "LANG=en\n": the
		 * buffer ends inside it, holding "LANG=e".  Without the
		 * refusal that reads as the locale "e" — a value the
		 * file never contained, taken from a line nobody
		 * finished reading.  The os-release half of this file
		 * checks the same boundary for ID=.
		 */
		{
			FILE	*f = fopen(path, "w");
			size_t	 n;

			if (f == NULL)
				err(1, "fopen");
			for (n = 0; n < 65530; n += 2)
				fputs("x\n", f);
			fputs("LANG=en\n", f);
			if (fclose(f) != 0)
				err(1, "write %s", path);
		}
		check(conf_value(path, "LANG=", v, sizeof(v)) == -1,
		    "a locale line the cap cuts is nothing, not its first half");
		unlink(path);

		/* A fifo is not a file, and is not waited on. */
		if (mkfifo(path, 0644) != 0)
			err(1, "mkfifo");
		check(conf_value(path, "LANG=", v, sizeof(v)) == -1,
		    "a fifo where the locale should be does not block");
		unlink(path);

		put(path, "LANG=en_US.UTF-8; rm -rf /\n");
		check(conf_value(path, "LANG=", v, sizeof(v)) == -1,
		    "a locale that is not a name is nothing");
		unlink(path);

		/*
		 * The buffer the guest actually passes is
		 * CONF_LOCALE_MAX + 1, and the contract is that a
		 * value too long is refused, never shortened.  Both
		 * sides of that boundary, because "refused" and
		 * "truncated to the same length" are indistinguishable
		 * one byte in.
		 */
		{
			char	line[CONF_LOCALE_MAX + 32];
			int	 k;

			memcpy(line, "LANG=", 5);
			for (k = 0; k < CONF_LOCALE_MAX; k++)
				line[5 + k] = 'a';
			line[5 + CONF_LOCALE_MAX] = '\n';
			line[6 + CONF_LOCALE_MAX] = '\0';
			put(path, line);
			check(conf_value(path, "LANG=", v, sizeof(v)) == 0 &&
			    strlen(v) == CONF_LOCALE_MAX,
			    "a locale of exactly the longest length is read");
			line[5 + CONF_LOCALE_MAX] = 'a';
			line[6 + CONF_LOCALE_MAX] = '\n';
			line[7 + CONF_LOCALE_MAX] = '\0';
			put(path, line);
			check(conf_value(path, "LANG=", v, sizeof(v)) == -1,
			    "one character longer is refused, not shortened");
			unlink(path);
		}

		/*
		 * The branch a volume built before there was a locale
		 * to write takes on every boot: no file at all, and the
		 * caller runs with no LANG rather than with something
		 * made up.
		 */
		check(conf_value(path, "LANG=", v, sizeof(v)) == -1,
		    "no locale file at all is nothing, not a default");

		/*
		 * And a device is not a file.  A fifo the never-waiting
		 * open already handles; a device it does not — opening
		 * one runs that driver, and on a guest's own disk the
		 * name can be a link into /dev.  Nothing may be opened
		 * for reading until it is known to be a regular file.
		 */
		check(conf_value("/dev/zero", "LANG=", v, sizeof(v)) == -1,
		    "a device where the locale should be is nothing");
		check(conf_value("/dev/null", "LANG=", v, sizeof(v)) == -1,
		    "an empty device is nothing either");

		/*
		 * And nothing is opened before that is known.  Refusing
		 * the contents is not the same as never opening: an
		 * open runs the driver's own open, and a guest's disk
		 * can name a device through a link, so the open itself
		 * is the thing with the consequence.
		 *
		 * A fifo is the one shape where "was it opened?" can be
		 * seen from outside: a writer blocks in open(2) until a
		 * reader arrives, and an O_RDONLY|O_NONBLOCK open —
		 * which is what this reader used to do — is a reader
		 * and releases it.  Resolving the name with O_PATH is
		 * not.  So a writer still blocked afterwards is the
		 * proof that nothing was opened.
		 */
		{
			pid_t	p;
			int	st;

			if (mkfifo(path, 0644) != 0)
				err(1, "mkfifo");
			p = fork();
			if (p < 0)
				err(1, "fork");
			if (p == 0) {
				_exit(open(path, O_WRONLY) >= 0 ? 0 : 1);
			}
			usleep(200000);	/* let it reach the open */
			(void)conf_value(path, "LANG=", v, sizeof(v));
			usleep(200000);	/* and let it return if it did */
			check(waitpid(p, &st, WNOHANG) == 0,
			    "the name is resolved without opening it");
			(void)kill(p, SIGKILL);
			(void)waitpid(p, &st, 0);
			unlink(path);
		}
	}

	rmdir(dir);
	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
