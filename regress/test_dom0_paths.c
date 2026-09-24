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
 * The dom0's two path rules for what a world's config and its sessions
 * name, positive and negative:
 *   - dom0_fstab_next (lib/libsession/dom0_fstab.c): a disk mounts only at
 *     /swmdata or /srv/<name>; every other line is skipped, the options
 *     map to their flags, comments and short lines are skipped;
 *   - session_image_label_valid (session.h): an image's label, the id the
 *     monitor keys it by and the installer makes it by.
 */

#include "lib/libsession/dom0_fstab.h"
#include "lib/libsession/session.h"

#include <sys/mount.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int	failures, tests;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		printf("  PASS: %s\n", what);
	else {
		printf("  FAIL: %s\n", what);
		failures++;
	}
}

int
main(void)
{
	struct dom0_fstab_ent	 e;
	char			 path[] = "/tmp/fstab.XXXXXX";
	char			 label[SESSION_IMAGE_LABEL_MAX + 2];
	FILE			*f;
	int			 fd, n = 0, got_swm = 0, got_srv = 0, got_dot = 0;
	int			 bad = 0;

	printf("dom0 path rules (fstab mount points, image labels):\n");
	if ((fd = mkstemp(path)) < 0 || (f = fdopen(fd, "w+")) == NULL) {
		perror("mkstemp");
		return (1);
	}
	fputs("# a comment\n"
	    "\n"
	    "LABEL=swmdata /swmdata xfs rw,noexec,crypt\n"
	    "/dev/vdb /srv/session-root xfs ro\n"
	    "/dev/vdl /srv/a.b_c-d xfs rw\n"
	    "/dev/vdm /srv/. xfs rw\n"
	    "/dev/vdn /srv/ xfs rw\n"
	    "/dev/vdc /etc xfs rw\n"
	    "/dev/vdd /srv xfs rw\n"
	    "/dev/vde /srv/.. xfs rw\n"
	    "/dev/vdf /srv/a/b xfs rw\n"
	    "/dev/vdg /usr/lib xfs rw\n"
	    "/dev/vdh /swmdata2 xfs rw\n"
	    "/dev/vdi relative xfs rw\n"
	    "/dev/vdj /srv/work\n"
	    "/dev/vdk /srv/w\x1b[m xfs rw\n", f);
	rewind(f);
	while (dom0_fstab_next(f, &e)) {
		n++;
		if (strcmp(e.mnt, "/swmdata") == 0 && e.crypt &&
		    (e.flags & MS_NOEXEC) && !(e.flags & MS_RDONLY) &&
		    (e.flags & (MS_NOSUID | MS_NODEV)) == (MS_NOSUID | MS_NODEV))
			got_swm = 1;
		else if (strcmp(e.mnt, "/srv/session-root") == 0 &&
		    (e.flags & MS_RDONLY) && !e.crypt)
			got_srv = 1;
		else if (strcmp(e.mnt, "/srv/a.b_c-d") == 0)
			got_dot = 1;
		else
			bad = 1;
	}
	(void)fclose(f);
	(void)unlink(path);
	check(got_swm, "/swmdata is mounted, crypt and noexec, nosuid+nodev");
	check(got_srv, "/srv/<name> is mounted, read-only as asked");
	check(got_dot, "/srv/<name> takes '.', '_' and '-' in the name");
	check(n == 3 && !bad, "every other mount point (/srv itself, /srv/., "
	    "/srv/.., a path, /etc...), and a short line, is skipped");

	check(session_image_label_valid("ab.a") &&
	    session_image_label_valid("world/ab.home") &&
	    session_image_label_valid(".x/y"),
	    "labels: a name, a path, a dotted part");
	memset(label, 'l', SESSION_IMAGE_LABEL_MAX);
	label[SESSION_IMAGE_LABEL_MAX] = '\0';
	check(session_image_label_valid(label),
	    "labels: SESSION_IMAGE_LABEL_MAX bytes");
	label[SESSION_IMAGE_LABEL_MAX] = 'l';
	label[SESSION_IMAGE_LABEL_MAX + 1] = '\0';
	check(!session_image_label_valid(label), "labels: one byte more");
	check(!session_image_label_valid(NULL) &&
	    !session_image_label_valid("") &&
	    !session_image_label_valid("/abs") &&
	    !session_image_label_valid("a/") &&
	    !session_image_label_valid("a//b") &&
	    !session_image_label_valid(".") &&
	    !session_image_label_valid("..") &&
	    !session_image_label_valid("a/./b") &&
	    !session_image_label_valid("a/../b"),
	    "labels: empty, absolute, an empty, '.' or '..' part");
	check(!session_image_label_valid("a b") &&
	    !session_image_label_valid("a\nb") &&
	    !session_image_label_valid("a\x1b[m") &&
	    !session_image_label_valid("caf\xc3\xa9"),
	    "labels: a space, a newline, an escape, a high byte");

	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0 ? 1 : 0);
}
