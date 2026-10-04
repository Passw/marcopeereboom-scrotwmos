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
 * conf_check <file>...: load each file through libswm's parser (conf_load),
 * each into a fresh context.  Exit 0 when every one parses; 1, with the
 * parser's reason on stderr, at the first that does not.  What it proves:
 * every key is one the compositor knows, every line has the grammar's
 * shape, a key name in a bind[] resolves as swm-wl resolves it, and PID
 * 1's early read of the dom0's network (dom0_net_early) is not fatal.
 * What it does not: the backend's session_* handler is the test stub, so the
 * values of those lines are not checked (the qemu proof boots them).
 */

#include "lib/libswm/swm.h"
#include "lib/libswm/swm_internal.h"

#include <stdio.h>

int
main(int argc, char **argv)
{
	struct dom0_net_early	 d;
	struct swm_ctx		*c;
	int			 i, rv;

	if (argc < 2) {
		fprintf(stderr, "usage: conf_check <file>...\n");
		return (2);
	}
	for (i = 1; i < argc; i++) {
		c = swm_init(NULL, NULL, NULL);
		rv = conf_load(argv[i]);
		swm_shutdown(c);
		if (rv != 0) {
			fprintf(stderr, "conf_check: %s: refused\n", argv[i]);
			return (1);
		}
		dom0_net_early(argv[i], &d);
		if (d.fatal != NULL) {
			fprintf(stderr, "conf_check: %s: %s\n", argv[i],
			    d.fatal);
			return (1);
		}
	}
	return (0);
}
