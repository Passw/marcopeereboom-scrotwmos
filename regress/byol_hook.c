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
 * byol_hook -- test_byol_hook's hook: prints byol's kernel hook as
 * swmtool update writes it (plan_byol_update's step).
 */

#include <stdio.h>
#include <string.h>

#include "installer/install.h"

static int
sessions_none(void *arg)
{
	(void)arg;
	return (0);
}

int
main(void)
{
	struct plan	p;
	const char	*name = "/post-install/60-scrotwmos-efi";
	size_t		k, n;

	if (plan_byol_update("/dev/null", "", "t", "r", sessions_none, NULL,
	    &p) != 0)
		return (1);
	for (k = 0; k < p.n; k++) {
		if (p.step[k].kind != STEP_WRITE ||
		    (n = strlen(p.step[k].path)) < strlen(name) ||
		    strcmp(p.step[k].path + n - strlen(name), name) != 0)
			continue;
		fputs(p.step[k].content, stdout);
		return (fflush(stdout) != 0);
	}
	fprintf(stderr, "byol_hook: no hook in the plan\n");
	return (1);
}
