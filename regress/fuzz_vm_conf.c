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
 * fuzz_vm_conf -- a VM's YAML (installer/vm_conf.c) under libFuzzer: the
 * input is the file, read into a buffer of its exact length.  The reader
 * must never read out of bounds, never crash or leak, and keep its
 * promises: words NULL ended and under VM_ARGV_MAX, none naming the
 * tool's ids, the first an option, a snapshot said only with -snapshot
 * among them; a refusal says its file and line.  Its corpus is VMs as a
 * user writes them, and one of what is refused.
 */

#include "installer/vm.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct vm_argv	 a;
	char		 why[256], *b;
	size_t		 i;
	int		 snap, rc, said = 0;

	/* Exactly size bytes, so a read past the file is caught. */
	if ((b = malloc(size != 0 ? size : 1)) == NULL)
		abort();
	memcpy(b, data, size);
	memset(&a, 0, sizeof(a));
	why[0] = '\0';
	rc = vm_conf_parse("f.yaml", b, size, &a, &snap, why, sizeof(why));
	free(b);
	if (rc == 0) {
		if (a.n >= VM_ARGV_MAX || (a.n > 0 && a.v[a.n] != NULL) ||
		    (a.n > 0 && a.v[0][0] != '-'))
			abort();
		for (i = 0; i < a.n; i++) {
			if (strncmp(a.v[i], "id=swm", 6) == 0 ||
			    strstr(a.v[i], ",id=swm") != NULL)
				abort();
			said |= strcmp(a.v[i], "-snapshot") == 0;
		}
		if (snap && !said)
			abort();
	} else if (rc != -1 || strncmp(why, "f.yaml:", 7) != 0)
		abort();
	vm_argv_free(&a);
	return (0);
}
