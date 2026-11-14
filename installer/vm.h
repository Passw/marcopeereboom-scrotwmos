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

#ifndef SWMTOOL_VM_H
#define SWMTOOL_VM_H

#include <stddef.h>

/*
 * byol's VMs (swmtool vm): Void's qemu, one runit service each.  A VM is
 * its qemu command line as YAML, VM_DIR/<name>.yaml; vm_conf.c reads it,
 * vm_qmp.c reads QMP's replies, vm.c is the command.
 */
#define VM_DIR		"/var/lib/scrotwmos/vm"
#define VM_RUN		"/run/vm"		/* <name>/qmp, <name>/console */
#define VM_USER		"vm"			/* qemu runs as it */
#define VM_NAME_MAX	32
#define VM_CONF_MAX	65536			/* a YAML's bytes */
#define VM_ARGV_MAX	1024			/* qemu's words */

/*
 * A stop: QMP's system_powerdown, then this long for the guest to power
 * off before a kill (vm.c's stop, its control/t; fill.c's 06-vm.sh).
 */
#define VM_STOP_WAIT_S	60

/* qemu's argv: n words in v, v[n] NULL. */
struct vm_argv {
	char	**v;
	size_t	  n;
	size_t	  cap;
};

void	vm_argv_free(struct vm_argv *a);

/* A VM's name: [A-Za-z0-9][A-Za-z0-9_-]*, VM_NAME_MAX at most.  1 or 0. */
int	vm_name_ok(const char *name);

/*
 * The YAML in buf (len bytes, read from file): each key -key, each value
 * one word after it as written, a list's items the option repeated, an
 * empty value a bare flag.  Appended to a; *snapshot set when it has
 * snapshot.  0, or -1 with "file:line: why" in err.
 */
int	vm_conf_parse(const char *file, const void *buf, size_t len,
	    struct vm_argv *a, int *snapshot, char *err, size_t errlen);

/*
 * The whole command line: qemu, then what the tool adds (the name, QMP,
 * the console), then the YAML's, and -snapshot for a temporary VM (temp,
 * or the YAML's own).  0, or -1 with why in err.
 */
int	vm_argv_make(const char *qemu, const char *name, int temp,
	    const char *file, const void *buf, size_t len, struct vm_argv *a,
	    int *snapshot, char *err, size_t errlen);

/* What a QMP message is (vm_qmp.c). */
enum qmp_kind {
	QMP_BAD = 0,
	QMP_GREETING,		/* {"QMP": ...} */
	QMP_RETURN,		/* {"return": ...} */
	QMP_ERROR,		/* {"error": {"desc": ...}} */
	QMP_EVENT		/* {"event": ...} */
};

/*
 * One message, len bytes: its kind, and an error's desc in desc (cap
 * bytes, NUL ended, printable ASCII alone; "" when it has none).
 */
enum qmp_kind	qmp_msg(const char *buf, size_t len, char *desc, size_t cap);

int	cmd_vm(int argc, char **argv);

#endif /* SWMTOOL_VM_H */
