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
 * test_monitor_keys -- the monitor's held-master module (M7 Design A).  The
 * efivar read path (monitor_keys_load) needs root + efivarfs and is exercised
 * in the qemu boot test; here we drive the pure ingest/derive/verify core with
 * a hand-built handoff blob, and confirm it fails closed before ingest.
 */

#include "lib/libsession/monitor_keys.h"
#include "lib/libkeys/keys.h"

#include <sys/wait.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int	tests, passed;

static void
check(int cond, const char *what)
{
	tests++;
	if (cond) {
		passed++;
		printf("  PASS: %s\n", what);
	} else {
		printf("  FAIL: %s\n", what);
	}
}

static int
eq(const uint8_t *a, const uint8_t *b, size_t n)
{
	return (memcmp(a, b, n) == 0);
}

int
main(void)
{
	uint8_t	master[KEYS_MASTER_LEN], screen[KEYS_SCREEN_HASH_LEN];
	uint8_t	disk[KEYS_DISK_KEY_LEN], dgot[KEYS_DISK_KEY_LEN];
	uint8_t	zero[KEYS_DISK_KEY_LEN];
	uint8_t	blob[KEYS_HANDOFF_LEN];
	uint8_t	got[KEYS_DATA_KEY_LEN], want[KEYS_DATA_KEY_LEN];

	printf("=== monitor_keys ===\n");

	memset(master, 0x33, sizeof(master));
	/* The screen hash the stub would travel: a real bcrypt over "hunter2". */
	check(keys_screen_hash(master, "hunter2", screen) == 0,
	    "build screen hash");
	memset(disk, 0x5a, sizeof(disk));
	memset(zero, 0, sizeof(zero));
	check(keys_handoff_build(master, screen, disk, blob) == 0,
	    "build handoff");

	/* Fail closed before ingest. */
	check(monitor_keys_have() == 0, "no master before ingest");
	check(monitor_keys_session_key("work", got, sizeof(got)) == -1,
	    "session_key fails with no master");
	check(monitor_keys_screen_verify("hunter2") == -1,
	    "screen_verify fails with no master");
	check(monitor_keys_take_disk_key(dgot, sizeof(dgot)) == -1,
	    "take_disk_key fails with no handoff");

	/* Ingest the handoff. */
	check(monitor_keys_ingest(blob, sizeof(blob)) == 0, "ingest handoff");
	check(monitor_keys_have() == 1, "master held after ingest");

	/* Derived session key equals keys_data_key(master, id). */
	check(keys_data_key(master, "work", want) == 0, "reference data_key");
	check(monitor_keys_session_key("work", got, sizeof(got)) == 0 &&
	    eq(got, want, sizeof(got)), "session_key matches keys_data_key");
	/* Per-session separation. */
	check(monitor_keys_session_key("browser", got, sizeof(got)) == 0 &&
	    !eq(got, want, sizeof(got)), "session_key differs per session");
	/* Wrong outlen refused. */
	check(monitor_keys_session_key("work", got, sizeof(got) - 1) == -1,
	    "session_key refuses wrong outlen");

	/* Screen verify: right vs wrong password. */
	check(monitor_keys_screen_verify("hunter2") == 0,
	    "screen_verify accepts the right password");
	check(monitor_keys_screen_verify("hunter3") != 0,
	    "screen_verify rejects a wrong password");

	/* The disk key: handed out exactly once, then gone. */
	check(monitor_keys_take_disk_key(dgot, sizeof(dgot) - 1) == -1,
	    "take_disk_key refuses wrong outlen (and keeps the key)");
	check(monitor_keys_take_disk_key(dgot, sizeof(dgot)) == 0 &&
	    eq(dgot, disk, sizeof(dgot)), "take_disk_key returns the disk key");
	memset(dgot, 0, sizeof(dgot));
	check(monitor_keys_take_disk_key(dgot, sizeof(dgot)) == -1 &&
	    eq(dgot, zero, sizeof(dgot)), "take_disk_key is one-shot");
	check(monitor_keys_have() == 1,
	    "taking the disk key keeps the master");

	/*
	 * MADV_WIPEONFORK: a forked child (every session the monitor starts)
	 * must see no master at all -- not a zeroed one it would derive keys
	 * from.
	 */
	{
		pid_t	pid;
		int	st;

		fflush(stdout);
		if ((pid = fork()) == 0)
			_exit(monitor_keys_have() == 0 &&
			    monitor_keys_session_key("work", got,
			    sizeof(got)) == -1 &&
			    monitor_keys_screen_verify("hunter2") == -1 ? 0 : 1);
		check(pid > 0 && waitpid(pid, &st, 0) == pid &&
		    WIFEXITED(st) && WEXITSTATUS(st) == 0,
		    "a forked child holds no master (WIPEONFORK)");
		check(monitor_keys_have() == 1,
		    "the parent still holds the master after fork");
	}

	/* A malformed handoff is refused and leaves the current master intact. */
	check(monitor_keys_ingest(blob, sizeof(blob) - 1) == -1,
	    "short handoff refused");
	check(monitor_keys_have() == 1, "held master survives a bad ingest");

	/* Clear wipes it; back to fail-closed. */
	monitor_keys_clear();
	check(monitor_keys_have() == 0, "cleared");
	check(monitor_keys_session_key("work", got, sizeof(got)) == -1,
	    "session_key fails after clear");

	printf("\n%d tests, %d passed, %d failed\n", tests, passed,
	    tests - passed);
	return (tests == passed ? 0 : 1);
}
