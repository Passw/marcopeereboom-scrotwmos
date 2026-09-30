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
 * The roots' store for a test that launches a tree it was given
 * (doc/open-questions.html #open-rootfs-store): a container's rootfs is
 * SESSION_ROOTS_ROOT "/" <label>, root's.  In a mount namespace of the
 * caller's own, propagation private first, a tmpfs 0755 at
 * SESSION_ROOTS_ROOT, and the tree bound at <label> there, with its own
 * submounts: nothing of the host's store is touched, and the tree is not
 * written.  SESSION_ROOTS_ROOT is made on the host once if absent, root's,
 * empty, and never removed (an rmdir would detach another run's store on
 * that dentry).  The tree's top must be root's, with its mount points
 * (.old_root and the fixed names; session_rootfs_ok says what is missing).
 * The session's path into out.  0, or -1 said on stderr.
 */
#ifndef ROOT_STORE_H
#define ROOT_STORE_H

#include <sys/mount.h>
#include <sys/stat.h>

#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>

#include "lib/libsession/session.h"

static int
root_store_bind(const char *tree, const char *label, char *out, size_t len)
{
	struct stat	st;

	if (stat(SESSION_ROOTS_ROOT, &st) != 0 &&
	    mkdir(SESSION_ROOTS_ROOT, 0755) != 0) {
		fprintf(stderr, "root store: %s: %s\n", SESSION_ROOTS_ROOT,
		    strerror(errno));
		return (-1);
	}
	if (snprintf(out, len, SESSION_ROOTS_ROOT "/%s", label) >= (int)len ||
	    unshare(CLONE_NEWNS) != 0 ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
	    mount("tmpfs", SESSION_ROOTS_ROOT, "tmpfs", MS_NOSUID | MS_NODEV,
	    "mode=0755") != 0 || mkdir(out, 0755) != 0 ||
	    mount(tree, out, NULL, MS_BIND | MS_REC, NULL) != 0) {
		fprintf(stderr, "root store: %s at %s: %s\n", tree, out,
		    strerror(errno));
		return (-1);
	}
	return (0);
}

#endif /* ROOT_STORE_H */
