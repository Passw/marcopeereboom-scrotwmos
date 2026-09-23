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
 * The answer-file parser.  It rides lib/libswm's conf_lex for the
 * grammar and owns only the schema: which keys exist, that each is set
 * once, that a cleartext password is refused, and that nothing required
 * is missing.  The lexer never brings the compositor with it, so this
 * tool stays small.
 */

#include "installer/install.h"
#include "lib/libswm/conflex.h"

#include <err.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/*
 * Value validators.  Every answer value flows into a root command or a
 * generated root-owned script, so nothing is trusted: each field is
 * checked against a strict allowlist at parse time.  A validator returns
 * 0 for an acceptable value, -1 otherwise.  This is the wall in front of
 * argument injection into useradd/mkfs/chroot and shell injection into
 * the bits-generated service script.
 */
typedef int (*validate_fn)(const char *value);

/* Non-empty, at most max bytes, every byte in the allowed set. */
static int
charset(const char *s, const char *ok, size_t max)
{
	size_t	n = 0;

	if (*s == '\0')
		return (-1);
	for (; *s != '\0'; s++, n++) {
		if (n >= max)
			return (-1);
		if (strchr(ok, (unsigned char)*s) == NULL)
			return (-1);
	}
	return (0);
}

#define LOWER	"abcdefghijklmnopqrstuvwxyz"
#define UPPER	"ABCDEFGHIJKLMNOPQRSTUVWXYZ"
#define DIGIT	"0123456789"

/* An xkb layout: "us", "de", "us,de", "fr-latin1". */
static int
v_keyboard(const char *s)
{
	return (charset(s, LOWER DIGIT ",_-+", 32));
}

/* A login name: starts with a lowercase letter or _, then the usual set. */
static int
v_user(const char *s)
{
	if (strchr(LOWER "_", (unsigned char)s[0]) == NULL)
		return (-1);
	return (charset(s, LOWER DIGIT "_-", 32));
}

/* A hostname label set: alnum, dot, hyphen; must start alnum. */
static int
v_hostname(const char *s)
{
	if (strchr(LOWER UPPER DIGIT, (unsigned char)s[0]) == NULL)
		return (-1);
	return (charset(s, LOWER UPPER DIGIT ".-", 63));
}

/* A crypt(3) hash: starts with '$', the crypt charset, no whitespace. */
static int
v_hash(const char *s)
{
	if (s[0] != '$')
		return (-1);
	return (charset(s, LOWER UPPER DIGIT "./$=,_+-", 256));
}

/*
 * A real timezone.  Format first: alnum and /_+-, no '..' traversal, starts
 * alnum.  Then, when the tz database is present, the value must name an ACTUAL
 * zone file under /usr/share/zoneinfo -- the install makes /etc/localtime point
 * there, so a merely-well-formed name like "Foo/Bar" would give a dangling
 * symlink and a wrong clock.  On a host with no tzdata the format check stands
 * alone (the charset above already forbids '..' and shell metachars, so the
 * stat path is safe to build).
 */
static int
v_timezone(const char *s)
{
	struct stat	st;
	char		path[512];

	if (strstr(s, "..") != NULL)
		return (-1);
	if (strchr(LOWER UPPER DIGIT, (unsigned char)s[0]) == NULL)
		return (-1);
	if (charset(s, LOWER UPPER DIGIT "/_+-", 64) != 0)
		return (-1);
	if (stat("/usr/share/zoneinfo", &st) == 0 && S_ISDIR(st.st_mode)) {
		if (snprintf(path, sizeof(path), "/usr/share/zoneinfo/%s", s) >=
		    (int)sizeof(path))
			return (-1);
		if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
			return (-1);	/* not a real zone (or a directory) */
	}
	return (0);
}

/* Public wrapper so the interactive planner can re-prompt on a bad zone
 * without duplicating the rule (one source of truth). */
int
answer_valid_timezone(const char *s)
{
	return (v_timezone(s) == 0);
}

/* A disk: a rule word, or a /dev path with a safe charset. */
static int
v_disk(const char *s)
{
	if (strcmp(s, "largest") == 0 || strcmp(s, "largest-nvme") == 0 ||
	    strcmp(s, "only") == 0)
		return (0);
	if (strncmp(s, "/dev/", 5) != 0)
		return (-1);
	return (charset(s, LOWER UPPER DIGIT "/_-", 128));
}

/* A repo: a local absolute path or an http(s) URL, no shell metachars. */
static int
v_repo(const char *s)
{
	if (s[0] != '/' && strncmp(s, "http://", 7) != 0 &&
	    strncmp(s, "https://", 8) != 0)
		return (-1);
	return (charset(s, LOWER UPPER DIGIT "/._~:?#@!$&'()*+,;=%-", 256));
}

/* A serial console: a tty device with an optional speed, e.g. ttyS0,115200. */
static int
v_serial(const char *s)
{
	if (strncmp(s, "tty", 3) != 0)
		return (-1);
	return (charset(s, LOWER UPPER DIGIT ",", 32));
}

/* encrypt: strictly "yes" or "no". */
static int
v_yesno(const char *s)
{
	return (strcmp(s, "yes") == 0 || strcmp(s, "no") == 0 ? 0 : -1);
}

/* session: which default session bits.sh generates -- "host" or "container". */
static int
v_session(const char *s)
{
	return (strcmp(s, "host") == 0 || strcmp(s, "container") == 0 ? 0 : -1);
}

/* base: "dom0" (the desert) or "byol" (Void base-system + a userland). */
static int
v_base(const char *s)
{
	return (strcmp(s, "dom0") == 0 || strcmp(s, "byol") == 0 ? 0 : -1);
}

/*
 * The schema: a key name, the offset of the char* field it fills,
 * whether it is required, and how its value is validated.  A table, not
 * a chain, so adding a key is one line.
 */
struct field {
	const char	*name;
	size_t		 off;
	int		 required;
	validate_fn	 validate;
};

static const struct field fields[] = {
	{ "base",		offsetof(struct install_answer, base),		0, v_base },
	{ "keyboard",		offsetof(struct install_answer, keyboard),	1, v_keyboard },
	{ "disk",		offsetof(struct install_answer, disk),		1, v_disk },
	/* hostname is advanced/defaulted; user+password_hash are byol-only
	 * (dom0 has no login user).  Their conditional requirement is enforced
	 * after the table walk, not here. */
	{ "hostname",		offsetof(struct install_answer, hostname),	0, v_hostname },
	{ "user",		offsetof(struct install_answer, user),		0, v_user },
	{ "password_hash",	offsetof(struct install_answer, password_hash),	0, v_hash },
	{ "timezone",		offsetof(struct install_answer, timezone),	1, v_timezone },
	{ "repo",		offsetof(struct install_answer, repo),		0, v_repo },
	{ "serial_console",	offsetof(struct install_answer, serial_console),0, v_serial },
	{ "encrypt",		offsetof(struct install_answer, encrypt),	0, v_yesno },
	{ "session",		offsetof(struct install_answer, session),	0, v_session },
	{ "gpu",		offsetof(struct install_answer, gpu),		0, v_yesno },
};

#define NFIELDS	(sizeof(fields) / sizeof(fields[0]))

static const struct field *
field_by_name(const char *name)
{
	size_t	i;

	for (i = 0; i < NFIELDS; i++)
		if (strcmp(fields[i].name, name) == 0)
			return (&fields[i]);
	return (NULL);
}

static char **
field_slot(struct install_answer *ans, const struct field *f)
{
	return ((char **)(void *)((char *)ans + f->off));
}

/*
 * Called by conf_lex the moment the key is read.  A cleartext `password'
 * key is refused by name -- the answer file is replayed across a fleet,
 * so a secret in the clear is a footgun and the only password key is the
 * hash.  Any key not in the schema is refused here, ahead of grammar
 * checks, the same ordering the compositor's parser uses.
 */
static int
answer_known(const char *name, void *arg, char **emsg)
{
	(void)arg;

	if (strcmp(name, "password") == 0) {
		if (asprintf(emsg, "plaintext password not allowed; hash it "
		    "into password_hash") == -1)
			*emsg = NULL;
		return (-1);
	}
	if (field_by_name(name) == NULL) {
		if (asprintf(emsg, "unknown key: %s", name) == -1)
			*emsg = NULL;
		return (-1);
	}
	return (0);
}

static int
answer_apply(const char *name, const char *selector, enum conf_asop op,
    const char *value, void *arg, char **emsg)
{
	struct install_answer	*ans = arg;
	const struct field	*f = field_by_name(name);	/* known */
	char			**slot;

	/* The answer grammar is flat: no selectors, only plain '='. */
	if (selector != NULL) {
		if (asprintf(emsg, "%s: no [selector] here", name) == -1)
			*emsg = NULL;
		return (-1);
	}
	if (op != CONF_ASOP_BASIC) {
		if (asprintf(emsg, "%s: only '=' is allowed", name) == -1)
			*emsg = NULL;
		return (-1);
	}

	slot = field_slot(ans, f);
	if (*slot != NULL) {
		if (asprintf(emsg, "duplicate key: %s", name) == -1)
			*emsg = NULL;
		return (-1);
	}

	/* The wall: an out-of-allowlist value never reaches a root command. */
	if (f->validate(value) != 0) {
		if (asprintf(emsg, "%s: invalid value", name) == -1)
			*emsg = NULL;
		return (-1);
	}

	if ((*slot = strdup(value)) == NULL)
		err(1, "strdup");
	return (0);
}

int
answer_parse(const char *path, struct install_answer *ans)
{
	FILE	*fp;
	size_t	 i;

	memset(ans, 0, sizeof(*ans));

	if ((fp = fopen(path, "r")) == NULL) {
		warn("open %s", path);
		return (-1);
	}
	/* conf_lex closes fp either way. */
	if (conf_lex(fp, path, answer_known, answer_apply, ans) != 0) {
		answer_free(ans);
		return (-1);
	}

	/* Every required key must have been set. */
	for (i = 0; i < NFIELDS; i++) {
		if (fields[i].required &&
		    *field_slot(ans, &fields[i]) == NULL) {
			warnx("%s: missing required key: %s", path,
			    fields[i].name);
			answer_free(ans);
			return (-1);
		}
	}

	/* base defaults to the desert (dom0). */
	if (ans->base == NULL &&
	    (ans->base = strdup("dom0")) == NULL)
		err(1, "strdup");

	/*
	 * byol is a normal OS: it needs a login account.  dom0 has none --
	 * the boot username is the world selector, not a unix user -- so
	 * user/password_hash are meaningless there and stay unset.
	 */
	if (strcmp(ans->base, "byol") == 0 &&
	    (ans->user == NULL || ans->password_hash == NULL)) {
		warnx("%s: base=byol requires user and password_hash", path);
		answer_free(ans);
		return (-1);
	}

	/* hostname is advanced; default it when unset. */
	if (ans->hostname == NULL &&
	    (ans->hostname = strdup("scrotwmos")) == NULL)
		err(1, "strdup");

	/* repo defaults to the public mirror for the base's libc. */
	if (ans->repo == NULL &&
	    (ans->repo = strdup(strcmp(ans->base, "dom0") == 0 ?
	    INSTALL_REPO_DEFAULT_MUSL : INSTALL_REPO_DEFAULT)) == NULL)
		err(1, "strdup");

	return (0);
}

void
answer_free(struct install_answer *ans)
{
	free(ans->base);
	free(ans->keyboard);
	free(ans->disk);
	free(ans->hostname);
	free(ans->user);
	/* The password hash is a secret (offline-crackable): wipe, don't just
	 * free.  It is also fed to chpasswd on stdin, never left in argv. */
	if (ans->password_hash != NULL)
		explicit_bzero(ans->password_hash, strlen(ans->password_hash));
	free(ans->password_hash);
	free(ans->timezone);
	free(ans->repo);
	free(ans->serial_console);
	free(ans->encrypt);
	free(ans->session);
	free(ans->gpu);
	memset(ans, 0, sizeof(*ans));
}
