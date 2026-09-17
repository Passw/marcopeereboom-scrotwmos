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

#ifndef SWMTOOL_INSTALL_H
#define SWMTOOL_INSTALL_H

/*
 * swmtool install -- the disk half of a Void install, packaged as
 * stage 2 of a Void-based install.  It partitions a blank disk,
 * lays a minimal Void base with a kernel and GRUB, then runs
 * installer/bits.sh against the new root.  This header is the seam the
 * unit tests reach through: an answer file parses to a struct, a struct
 * plus a resolved disk computes to an ordered plan, and only the last
 * step -- running the plan -- needs root and a real disk.
 */

/*
 * The answer file: flat key = value, the config idiom (lib/libswm's
 * conf_lex), resolved against the survey.  Every field is required
 * except repo, which defaults to the public Void mirror.  The password
 * is a crypt(3) hash, never a cleartext word -- a cleartext `password'
 * key is refused by name so a fleet file cannot carry a secret in the
 * clear.
 */
struct install_answer {
	char	*keyboard;	/* xkb layout, e.g. "us"			*/
	char	*disk;		/* a rule ("largest-nvme") or a /dev path*/
	char	*hostname;
	char	*user;		/* the dom0 login account		*/
	char	*password_hash;	/* crypt(3) hash for that account	*/
	char	*timezone;	/* e.g. "UTC", "America/Chicago"	*/
	char	*repo;		/* xbps repo URL or local path		*/
};

/* The default repo when the answer file names none. */
#define INSTALL_REPO_DEFAULT	"https://repo-default.voidlinux.org/current"

/*
 * Parse path into ans (zeroed first).  Returns 0 on a complete, valid
 * answer; -1 on a parse error, an unknown or duplicate key, a cleartext
 * password, or a missing required field -- the reason is printed to
 * stderr.  On failure ans is left cleaned up (all fields freed/NULL).
 */
int	answer_parse(const char *path, struct install_answer *ans);

/* Free every field of ans and zero it. */
void	answer_free(struct install_answer *ans);

#endif /* SWMTOOL_INSTALL_H */
