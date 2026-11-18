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
 * test_vm_range -- the build range, a build's ids (VM_RANGE in
 * /etc/subuid and /etc/subgid), with no privilege:
 *
 *   scan      vm_range_scan (vm_deps.c) on fixture words: the range's
 *	       start, the lowest free start below the sessions' and their
 *	       services' uids, comments, blank lines and CRLF skipped, and
 *	       each refusal: short, below the floor, into those uids,
 *	       meeting another line, twice, a line not name:start:count,
 *	       a start and count that wrap, no start free.
 *   fill      swmtool fill byol-vm-range on a sandbox root: no user made,
 *	       its passwd and group as they were; the range laid in each
 *	       file when absent, at the lowest free start, the file's lines
 *	       kept;
 *	       again, nothing; a file it cannot read, or with no start
 *	       free, said and kept, the fill not failed.
 *   build     swmtool vm image build void as root of a user and mount
 *	       namespace of its own, the fixture files bound over
 *	       /etc/subuid, /etc/subgid, /etc/passwd and /etc/group: no
 *	       range, one meeting another line, one holding a user's uid
 *	       or a group's gid, refused before anything is made.
 */

#include "installer/vm.h"
#include "tally.h"

#include <sys/stat.h>
#include <sys/wait.h>

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char	W[] = "/tmp/test_vm_range.XXXXXX";

/* vm_range_scan of buf: its return, *start and *next, err in why. */
static int
scan(const char *buf, unsigned long *start, unsigned long *next,
    char *why, size_t n)
{
	*start = *next = 1;
	why[0] = '\0';
	return (vm_range_scan(buf, strlen(buf), start, next, why, n));
}

/* words to W/file. */
static int
put(const char *file, const char *words)
{
	char	p[PATH_MAX];
	FILE	*f;
	int	rc;

	(void)snprintf(p, sizeof(p), "%s/%s", W, file);
	if ((f = fopen(p, "w")) == NULL)
		return (-1);
	rc = fputs(words, f) < 0 ? -1 : 0;
	if (fclose(f) != 0)
		rc = -1;
	return (rc);
}

/* W/file whole into b (n bytes); "" when it is not there. */
static const char *
get(const char *file, char *b, size_t n)
{
	char	p[PATH_MAX];
	FILE	*f;
	size_t	k = 0;

	(void)snprintf(p, sizeof(p), "%s/%s", W, file);
	if ((f = fopen(p, "r")) != NULL) {
		k = fread(b, 1, n - 1, f);
		(void)fclose(f);
	}
	b[k] = '\0';
	return (b);
}

static mode_t
mode_of(const char *file)
{
	char		p[PATH_MAX];
	struct stat	sb;

	(void)snprintf(p, sizeof(p), "%s/%s", W, file);
	return (stat(p, &sb) == 0 ? sb.st_mode & 07777 : (mode_t)-1);
}

/* cmd's output (stdout and stderr) into out, n bytes; its exit, or -1. */
static int
run(const char *cmd, char *out, size_t n)
{
	FILE	*f;
	size_t	 k;
	int	 st;

	out[0] = '\0';
	if ((f = popen(cmd, "r")) == NULL)
		return (-1);
	k = fread(out, 1, n - 1, f);
	out[k] = '\0';
	st = pclose(f);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

/* swmtool fill byol-vm-range on W/root. */
static int
fill(char *out, size_t n)
{
	char	cmd[PATH_MAX + 128];

	(void)snprintf(cmd, sizeof(cmd), "%s fill byol-vm-range %s/root 2>&1",
	    SWMTOOL, W);
	return (run(cmd, out, n));
}

/*
 * swmtool vm image build void as root of a user and mount namespace of
 * its own, W's subuid, subgid, passwd and group bound over the host's.
 */
static int
build(char *out, size_t n)
{
	char	cmd[3 * PATH_MAX];

	(void)snprintf(cmd, sizeof(cmd), "unshare --map-root-user --mount "
	    "sh -c 'mount --bind %s/subuid /etc/subuid && "
	    "mount --bind %s/subgid /etc/subgid && "
	    "mount --bind %s/passwd /etc/passwd && "
	    "mount --bind %s/group /etc/group && "
	    "exec %s vm image build void --repo https://repo.invalid "
	    "--dir %s/images' 2>&1", W, W, W, W, SWMTOOL, W);
	return (run(cmd, out, n));
}

int
main(void)
{
	unsigned long	start, next;
	char		why[256], out[1024], b[1024], cmd[PATH_MAX + 32];
	int		rc;

	tally_plan(31);
	if (mkdtemp(W) == NULL) {
		tally_fail("mkdtemp");
		return (tally_done());
	}

	/* scan */
	rc = scan("", &start, &next, why, sizeof(why));
	tally_check(rc == 0 && start == 0 && next == 131072,
	    "empty: no range, the lowest free start the floor's, aligned "
	    "(%d, %lu, %lu)", rc, start, next);
	rc = scan("marco:100000:65536\nroot:1000000:65536\n", &start, &next,
	    why, sizeof(why));
	tally_check(rc == 0 && start == 0 && next == 196608,
	    "no range: the lowest free start, past a line it would meet "
	    "(%d, %lu, %lu)", rc, start, next);
	rc = scan("a:100000:262144\n", &start, &next, why, sizeof(why));
	tally_check(rc == 0 && next == 393216,
	    "the low starts taken: the next free one, the window's last (%d, "
	    "%lu, %s)", rc, next, why);
	rc = scan("a:100000:300000\nb:400000:65536\n", &start, &next, why,
	    sizeof(why));
	tally_check(rc == -1 && strcmp(why, "no 65536 ids free from 100000 "
	    "up, below 499932") == 0,
	    "every start taken: refused (%d, %s)", rc, why);
	rc = scan("a:4294836224:65535\n", &start, &next, why, sizeof(why));
	tally_check(rc == 0 && next == 131072,
	    "a line high up: the range stays low (%d, %lu)", rc, next);
	rc = scan("\nmarco:100000:65536\n\nscrotwmos-build:196608:65536",
	    &start, &next, why, sizeof(why));
	tally_check(rc == 0 && start == 196608,
	    "the range: its start; blank lines, no last newline (%d, %lu, "
	    "%s)", rc, start, why);
	rc = scan("marco:100000:65536\nscrotwmos-build:165536:131072\n",
	    &start, &next, why, sizeof(why));
	tally_check(rc == 0 && start == 165536,
	    "the range right after another, and more than its ids (%d, %lu, "
	    "%s)", rc, start, why);
	rc = scan("scrotwmos-build:131072:65535\n", &start, &next, why,
	    sizeof(why));
	tally_check(rc == -1 && strstr(why, "not 65536 ids") != NULL,
	    "short of 65536 ids: refused (%s)", why);
	rc = scan("scrotwmos-build:0:65536\n", &start, &next, why,
	    sizeof(why));
	tally_check(rc == -1 && strstr(why, "from 100000 up") != NULL,
	    "from id 0, the host's root: refused (%s)", why);
	rc = scan("scrotwmos-build:458752:65536\n", &start, &next, why,
	    sizeof(why));
	tally_check(rc == -1 && strstr(why, "below 499932") != NULL,
	    "into the sessions' uids: refused (%s)", why);
	rc = scan("scrotwmos-build:434396:65536\n", &start, &next, why,
	    sizeof(why)) == 0 && start == 434396;
	rc = rc && scan("scrotwmos-build:434397:65536\n", &start, &next, why,
	    sizeof(why)) == -1;
	tally_check(rc, "up to the services' uids, not one into them (%s)",
	    why);
	rc = scan("marco:100000:65536\nscrotwmos-build:150000:65536\n",
	    &start, &next, why, sizeof(why));
	tally_check(rc == -1 && strstr(why, "meets marco's 100000:65536") !=
	    NULL, "meeting another line: refused (%s)", why);
	rc = scan("scrotwmos-build:196608:65536\nlate:100000:131072\n",
	    &start, &next, why, sizeof(why));
	tally_check(rc == -1 && strstr(why, "meets late's") != NULL,
	    "meeting a line after it: refused (%s)", why);
	rc = scan("scrotwmos-build:131072:65536\nscrotwmos-build:"
	    "262144:65536\n", &start, &next, why, sizeof(why));
	tally_check(rc == -1 && strcmp(why, "scrotwmos-build twice") == 0,
	    "twice: refused (%s)", why);
	rc = scan("marco:100000:65536\nmarco:x:1\n", &start, &next, why,
	    sizeof(why)) == -1 && strcmp(why, "line 2: not name:start:count") ==
	    0;
	rc = rc && scan("marco:100000\n", &start, &next, why,
	    sizeof(why)) == -1;
	rc = rc && scan(":100000:65536\n", &start, &next, why,
	    sizeof(why)) == -1;
	rc = rc && scan("marco:100000:0\n", &start, &next, why,
	    sizeof(why)) == -1;
	rc = rc && scan("marco:-1:65536\n", &start, &next, why,
	    sizeof(why)) == -1;
	rc = rc && scan("marco:100000:65536 \n", &start, &next, why,
	    sizeof(why)) == -1;
	tally_check(rc, "a line not name:start:count, refused: a word, two "
	    "fields, no name, no ids, a sign, a blank");
	rc = scan("a:4294901760:65536\n", &start, &next, why, sizeof(why));
	tally_check(rc == -1 && strcmp(why, "line 1: not name:start:count") ==
	    0, "a line past the last id (uid_t's -1): refused (%s)", why);
	rc = scan("scrotwmos-build:18446744069414584320:4295032832\n", &start,
	    &next, why, sizeof(why));
	tally_check(rc == -1 && strcmp(why, "line 1: not name:start:count") ==
	    0, "a start and count that wrap to id 0: refused (%s)", why);
	rc = scan("# subordinate ids\r\n\r\n \t\nmarco:100000:65536\r\n"
	    "scrotwmos-build:196608:65536\r\n", &start, &next, why,
	    sizeof(why)) == 0 && start == 196608;
	rc = rc && scan("# c\n\nmarco:x:1\n", &start, &next, why,
	    sizeof(why)) == -1 && strcmp(why, "line 3: not name:start:count") ==
	    0;
	tally_check(rc, "comments, blank lines and CRLF skipped, lines "
	    "counted whole (%s)", why);

	/* fill: a root with no vm user; none made. */
	(void)snprintf(b, sizeof(b), "%s/root", W);
	(void)snprintf(cmd, sizeof(cmd), "%s/root/etc", W);
	if (mkdir(b, 0755) != 0 || mkdir(cmd, 0755) != 0 ||
	    put("root/etc/passwd", "root:x:0:0::/root:/bin/sh\n") != 0 ||
	    put("root/etc/group", "kvm:x:24:\n") != 0 ||
	    put("root/etc/subuid", "marco:100000:65536\n"
	    "root:1000000:65536") != 0) {
		tally_fail("the sandbox root");
		return (tally_done());
	}
	rc = fill(out, sizeof(out));
	tally_check(rc == 0 && strcmp(get("root/etc/subuid", b, sizeof(b)),
	    "marco:100000:65536\nroot:1000000:65536\n"
	    "scrotwmos-build:196608:65536\n") == 0,
	    "subuid: laid at the lowest free start, its lines kept, a "
	    "newline for the last (%d, %s, \"%s\")", rc, out, b);
	tally_check(strcmp(get("root/etc/subgid", b, sizeof(b)),
	    "scrotwmos-build:131072:65536\n") == 0 &&
	    mode_of("root/etc/subgid") == 0644,
	    "subgid: none, made 0644, laid at the floor, aligned (\"%s\")", b);
	tally_check(strcmp(get("root/etc/passwd", b, sizeof(b)),
	    "root:x:0:0::/root:/bin/sh\n") == 0 &&
	    strcmp(get("root/etc/group", cmd, sizeof(cmd)), "kvm:x:24:\n") ==
	    0, "no vm user made: passwd and group as they were (\"%s\")", b);
	rc = fill(out, sizeof(out));
	tally_check(rc == 0 && strcmp(get("root/etc/subuid", b, sizeof(b)),
	    "marco:100000:65536\nroot:1000000:65536\n"
	    "scrotwmos-build:196608:65536\n") == 0 &&
	    strcmp(get("root/etc/subgid", b, sizeof(b)),
	    "scrotwmos-build:131072:65536\n") == 0,
	    "again: both unchanged (%d, %s)", rc, out);
	(void)put("root/etc/subuid", "marco:lots\n");
	rc = fill(out, sizeof(out));
	tally_check(rc == 0 && strstr(out, "subuid in the image: line 1: "
	    "not name:start:count; no scrotwmos-build laid") != NULL &&
	    strcmp(get("root/etc/subuid", b, sizeof(b)), "marco:lots\n") == 0,
	    "a line it cannot read: said, nothing laid, the fill goes on (%d, "
	    "%s)", rc, out);
	(void)put("root/etc/subuid", "a:100000:400000\n");
	rc = fill(out, sizeof(out));
	tally_check(rc == 0 && strstr(out, "subuid in the image: no 65536 ids "
	    "free from 100000 up, below 499932; no scrotwmos-build laid") !=
	    NULL &&
	    strcmp(get("root/etc/subuid", b, sizeof(b)),
	    "a:100000:400000\n") == 0,
	    "no start free below the sessions' uids: said, nothing laid "
	    "(%d, %s)", rc, out);
	(void)put("root/etc/subuid", "marco:100000:65536\n");
	(void)put("root/etc/subgid", "marco:lots\n");
	rc = fill(out, sizeof(out));
	tally_check(rc == 0 && strstr(out, "subgid in the image: line 1") !=
	    NULL && strcmp(get("root/etc/subuid", b, sizeof(b)),
	    "marco:100000:65536\n") == 0 &&
	    strcmp(get("root/etc/subgid", b, sizeof(b)), "marco:lots\n") == 0,
	    "a good subuid, a refused subgid: neither laid (%d, %s)", rc, out);
	(void)snprintf(cmd, sizeof(cmd), "%s/root/etc/subuid", W);
	(void)unlink(cmd);
	(void)put("root/etc/subgid", "");
	rc = mkdir(cmd, 0755);
	rc = rc == 0 ? fill(out, sizeof(out)) : -1;
	tally_check(rc == 0 && strstr(out, "subuid in the image: unread; no "
	    "scrotwmos-build laid") != NULL &&
	    strcmp(get("root/etc/subgid", b, sizeof(b)), "") == 0,
	    "a subuid it cannot read (a directory): said, neither laid, the "
	    "fill goes on (%d, %s)", rc, out);
	(void)rmdir(cmd);

	/* build */
	if (geteuid() == 0) {
		tally_skip_note(5, "root: the build would run");
		goto out;
	}
	(void)put("subuid", "marco:100000:65536\n");
	(void)put("subgid", "marco:100000:65536\n");
	(void)put("passwd", "root:x:0:0::/root:/bin/sh\n");
	(void)put("group", "root:x:0:\n");
	rc = build(out, sizeof(out));
	if (rc != 1 && strstr(out, "/etc/sub") == NULL) {
		tally_skip_note(5, "no user and mount namespace (%d, %s)", rc,
		    out);
		goto out;
	}
	if (strncmp(out, "vm: missing ", 12) == 0) {
		tally_skip_note(5, "the build's tools first (%s)", out);
		goto out;
	}
	tally_check(rc == 1 && strcmp(out, "swmtool: /etc/subuid: no "
	    "scrotwmos-build range; swmtool update lays it\n") ==
	    0, "build, no range: refused, its fix said (%d, \"%s\")", rc, out);
	(void)put("subuid", "marco:100000:65536\n"
	    "scrotwmos-build:196608:65536\n");
	(void)put("subgid", "marco:100000:65536\n"
	    "scrotwmos-build:150000:65536\n");
	rc = build(out, sizeof(out));
	tally_check(rc == 1 && strcmp(out, "swmtool: /etc/subgid: "
	    "scrotwmos-build 150000:65536 meets marco's 100000:65536\n") == 0,
	    "build, the range meeting another line: refused (%d, \"%s\")", rc,
	    out);
	(void)snprintf(b, sizeof(b), "%s/images", W);
	(void)put("subgid", "marco:100000:65536\n"
	    "scrotwmos-build:196608:65536\n");
	(void)put("passwd", "root:x:0:0::/root:/bin/sh\n"
	    "odd:x:196610:100::/:/bin/sh\n");
	rc = build(out, sizeof(out));
	tally_check(rc == 1 && strcmp(out, "swmtool: /etc/passwd: odd's id "
	    "196610 in scrotwmos-build 196608:65536\n") == 0,
	    "build, a user's uid in the range: refused (%d, \"%s\")", rc, out);
	(void)put("passwd", "root:x:0:0::/root:/bin/sh\n");
	(void)put("group", "root:x:0:\nodd:x:262143:\n");
	rc = build(out, sizeof(out));
	tally_check(rc == 1 && strcmp(out, "swmtool: /etc/group: odd's id "
	    "262143 in scrotwmos-build 196608:65536\n") == 0,
	    "build, a group's gid in the range: refused (%d, \"%s\")", rc, out);
	tally_check(access(b, F_OK) != 0, "build refused: nothing made");
out:
	(void)snprintf(b, sizeof(b), "rm -rf -- %s", W);
	(void)system(b);
	return (tally_done());
}
