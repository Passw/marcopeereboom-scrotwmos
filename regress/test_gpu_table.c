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
 * test_gpu_table -- the GPU table against the scrub (doc/design-gpu-scrub.md):
 * every allowed VFIO row has a backend in swm-scrub's table for
 * each device id it takes, and its scrub_regs is that backend's list; a
 * row the scrub never takes has none of the scrub's fields; each allowed
 * VFIO row's line in doc/gpu.md says its three fields.
 *
 * usage: test_gpu_table [path/to/gpu.md]
 */

#include "lib/libsession/gpu.h"
#include "bin/swm-scrub/scrub.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static int	tests, failures;

static void
check(int ok, const char *what)
{
	tests++;
	if (!ok)
		failures++;
	printf("  %s: %s\n", ok ? "PASS" : "FAIL", what);
}

/* The backend for vendor:device, or NULL. */
static const struct scrub_backend *
backend(uint16_t vendor, uint16_t device)
{
	size_t	i;

	for (i = 0; i < scrub_nbackends; i++)
		if (scrub_backends[i].vendor == vendor &&
		    scrub_backends[i].device == device)
			return (&scrub_backends[i]);
	return (NULL);
}

/* The words doc/gpu.md's Measured column ends with, from r's fields. */
static void
scrub_words(const struct gpu_row *r, char *buf, size_t len)
{
	if (r->scrub_size == 0)
		(void)snprintf(buf, len, "scrub: not measured");
	else
		(void)snprintf(buf, len, "scrub: %" PRIu64 " MiB, at most %"
		    PRIu64 " bytes kept, %u scratch registers",
		    r->scrub_size >> 20, r->scrub_left, r->scrub_regs);
}

/* Whether doc/gpu.md has a table line for r that ends with words. */
static int
doc_says(const char *doc, const struct gpu_row *r, const char *words)
{
	char	 line[1024], head[256], tail[256];
	FILE	*f;
	int	 found = 0;

	(void)snprintf(head, sizeof(head), "| %s |", r->gpu);
	(void)snprintf(tail, sizeof(tail), "%s |", words);
	if ((f = fopen(doc, "r")) == NULL)
		return (0);
	while (!found && fgets(line, sizeof(line), f) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		found = strncmp(line, head, strlen(head)) == 0 &&
		    strlen(line) >= strlen(tail) &&
		    strcmp(line + strlen(line) - strlen(tail), tail) == 0 &&
		    strstr(line, "| VFIO |") != NULL;
	}
	(void)fclose(f);
	return (found);
}

int
main(int argc, char *argv[])
{
	const struct gpu_row		*r;
	const struct scrub_backend	*b;
	const char			*doc = argc > 1 ? argv[1] :
					    "../doc/gpu.md";
	char				 w[256], what[512];
	size_t				 i, k;
	int				 ok, rows = 0, bare = 1;

	printf("the GPU table and the scrub:\n");
	for (i = 0; i < gpu_nrows; i++) {
		r = &gpu_rows[i];
		if (!(r->paths & GPU_VFIO) || r->state != GPU_ALLOWED) {
			if (r->scrub_size != 0 || r->scrub_left != 0 ||
			    r->scrub_regs != 0) {
				fprintf(stderr, "    '%s': no scrub, and scrub "
				    "fields\n", r->gpu);
				bare = 0;
			}
			continue;
		}
		rows++;
		/* Exact ids only: a range would take cards not measured. */
		(void)snprintf(what, sizeof(what), "'%s': its ids listed, "
		    "each with a backend whose list is scrub_regs and whose "
		    "window is scrub_win", r->gpu);
		ok = r->ids != NULL && r->nids > 0;
		for (k = 0; ok && k < r->nids; k++)
			ok = (b = backend(r->vendor, r->ids[k])) != NULL &&
			    b->nregs == r->scrub_regs &&
			    b->win_bar == r->scrub_win;
		check(ok, what);
		scrub_words(r, w, sizeof(w));
		(void)snprintf(what, sizeof(what), "'%s': the doc's line ends "
		    "\"%s\"", r->gpu, w);
		check(doc_says(doc, r, w) && strlen(r->why) >= strlen(w) &&
		    strcmp(r->why + strlen(r->why) - strlen(w), w) == 0, what);
		check(r->scrub_size != 0 || r->scrub_left == 0, "a size not "
		    "measured: nothing may be kept");
	}
	check(rows > 0, "the table has an allowed VFIO row");
	check(bare, "no row the scrub never takes has a scrub field");
	printf("--- %d/%d passed ---\n", tests - failures, tests);
	return (failures > 0);
}
