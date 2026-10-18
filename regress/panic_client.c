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
 * panic_client -- test_vm_panic.sh's /init, static and alone in its
 * initramfs.  A child writes to the console, hvc0, without pause, so
 * another CPU of the guest is nearly always in the console driver's
 * send, its lock held, when PID 1 ends and the kernel panics
 * ("Attempted to kill init").  The panic prints while that CPU sends,
 * stops it, and must still end the guest the way panic=-1 says, a
 * reset (kernel/patches/0004).
 */

#include <string.h>
#include <time.h>
#include <unistd.h>

/*
 * The writer's head start, ms.  It writes NULs: the guest sends them as
 * any bytes, and the VMM's log drops them, so the panic's lines are not
 * broken up by the writer's in the log the test reads.
 */
#define WRITE_MS	20

static void
say(const char *s)
{
	(void)write(STDOUT_FILENO, s, strlen(s));
}

int
main(void)
{
	static const char	nuls[64];
	struct timespec		ts = { 0, WRITE_MS * 1000 * 1000 };
	pid_t			pid;

	say("panic_client: writer starting\n");
	if ((pid = fork()) == -1) {
		say("panic_client: FAIL fork\n");
		return (1);
	}
	if (pid == 0)
		for (;;)
			(void)write(STDOUT_FILENO, nuls, sizeof(nuls));
	(void)nanosleep(&ts, NULL);
	return (0);
}
