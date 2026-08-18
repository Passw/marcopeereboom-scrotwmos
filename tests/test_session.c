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
 * test_session — unit and integration tests for session isolation.
 *
 * Validation tests run unprivileged.
 * Launch tests require CAP_SYS_ADMIN and are skipped without it.
 */

#define _GNU_SOURCE	/* unshare(2) */

#include "session/session.h"

#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

static int	tests_run;
static int	tests_passed;
static int	tests_skipped;

#define TEST(name)							\
	do {								\
		printf("  %-50s ", #name);				\
		tests_run++;						\
	} while (0)

#define PASS()								\
	do {								\
		tests_passed++;						\
		printf("PASS\n");					\
		return;							\
	} while (0)

#define FAIL(msg)							\
	do {								\
		printf("FAIL: %s\n", msg);				\
		return;							\
	} while (0)

#define SKIP(msg)							\
	do {								\
		tests_skipped++;					\
		tests_run--;						\
		printf("SKIP: %s\n", msg);				\
		return;							\
	} while (0)

#define ASSERT(cond, msg)						\
	do {								\
		if (!(cond))						\
			FAIL(msg);					\
	} while (0)

/* Helper: fill a valid default config. */
static void
default_config(struct session_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->name = "test";
	cfg->rootfs = "/tmp/scrotwm-test-rootfs";
	cfg->socket_path = "/tmp/scrotwm-test.sock";
	cfg->daemon_path = "/bin/true";
	cfg->gpu = 0;
	cfg->net = SESSION_NET_NONE;
	cfg->nmounts = 0;
	/* No mounts — memset zeroed the array. */
}

/* --- Validation tests (unprivileged) --- */

static void
test_validate_null_config(void)
{
	TEST(validate_null_config);
	ASSERT(session_config_validate(NULL, NULL, 0) == -1,
	    "NULL config should fail");
	PASS();
}

static void
test_validate_empty_name(void)
{
	struct session_config	cfg;
	char			errbuf[128];

	TEST(validate_empty_name);
	default_config(&cfg);
	cfg.name = "";
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "empty name should fail");
	ASSERT(strstr(errbuf, "name") != NULL,
	    "error should mention name");
	PASS();
}

static void
test_validate_null_name(void)
{
	struct session_config	cfg;

	TEST(validate_null_name);
	default_config(&cfg);
	cfg.name = NULL;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "NULL name should fail");
	PASS();
}

static void
test_validate_long_name(void)
{
	struct session_config	cfg;
	char			longname[SESSION_NAME_MAX + 1];

	TEST(validate_long_name);
	default_config(&cfg);
	memset(longname, 'a', sizeof(longname) - 1);
	longname[sizeof(longname) - 1] = '\0';
	cfg.name = longname;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "name >= SESSION_NAME_MAX should fail");
	PASS();
}

static void
test_validate_empty_rootfs(void)
{
	struct session_config	cfg;

	TEST(validate_empty_rootfs);
	default_config(&cfg);
	cfg.rootfs = "";
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "empty rootfs should fail");
	PASS();
}

static void
test_validate_null_rootfs(void)
{
	struct session_config	cfg;

	TEST(validate_null_rootfs);
	default_config(&cfg);
	cfg.rootfs = NULL;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "NULL rootfs should fail");
	PASS();
}

static void
test_validate_empty_socket(void)
{
	struct session_config	cfg;

	TEST(validate_empty_socket);
	default_config(&cfg);
	cfg.socket_path = "";
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "empty socket_path should fail");
	PASS();
}

static void
test_validate_null_socket(void)
{
	struct session_config	cfg;

	TEST(validate_null_socket);
	default_config(&cfg);
	cfg.socket_path = NULL;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "NULL socket_path should fail");
	PASS();
}

static void
test_validate_empty_daemon(void)
{
	struct session_config	cfg;

	TEST(validate_empty_daemon);
	default_config(&cfg);
	cfg.daemon_path = "";
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "empty daemon_path should fail");
	PASS();
}

static void
test_validate_null_daemon(void)
{
	struct session_config	cfg;

	TEST(validate_null_daemon);
	default_config(&cfg);
	cfg.daemon_path = NULL;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "NULL daemon_path should fail");
	PASS();
}

static void
test_validate_bad_net(void)
{
	struct session_config	cfg;

	TEST(validate_bad_net);
	default_config(&cfg);
	cfg.net = 99;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "invalid net policy should fail");
	PASS();
}

static void
test_validate_zero_net(void)
{
	struct session_config	cfg;

	TEST(validate_zero_net);
	default_config(&cfg);
	cfg.net = 0;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "zero net policy should fail");
	PASS();
}

static void
test_validate_negative_nmounts(void)
{
	struct session_config	cfg;

	TEST(validate_negative_nmounts);
	default_config(&cfg);
	cfg.nmounts = -1;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "negative nmounts should fail");
	PASS();
}

static void
test_validate_too_many_mounts(void)
{
	struct session_config	cfg;

	TEST(validate_too_many_mounts);
	default_config(&cfg);
	cfg.nmounts = SESSION_MOUNTS_MAX + 1;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "nmounts > max should fail");
	PASS();
}

static void
test_validate_valid_config(void)
{
	struct session_config	cfg;

	TEST(validate_valid_config);
	default_config(&cfg);
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "valid config should pass");
	PASS();
}

static void
test_validate_valid_with_mounts(void)
{
	struct session_config	cfg;

	TEST(validate_valid_with_mounts);
	default_config(&cfg);
	cfg.mounts[0].src = "/home/user/code";
	cfg.mounts[0].dst = "/code";
	cfg.mounts[0].flags = SESSION_MOUNT_RW;	/* 1 */
	cfg.mounts[1].src = "/home/user/docs";
	cfg.mounts[1].dst = "/docs";
	cfg.mounts[1].flags = SESSION_MOUNT_RO;	/* 2 */
	cfg.nmounts = 2;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "valid config with mounts should pass");
	PASS();
}

static void
test_validate_max_mounts(void)
{
	struct session_config	cfg;
	int			i;
	char			dsts[SESSION_MOUNTS_MAX][16];

	TEST(validate_max_mounts);
	default_config(&cfg);
	cfg.nmounts = SESSION_MOUNTS_MAX;
	for (i = 0; i < SESSION_MOUNTS_MAX; i++) {
		cfg.mounts[i].src = "/src";
		snprintf(dsts[i], sizeof(dsts[i]), "/dst%d", i);
		cfg.mounts[i].dst = dsts[i];
		cfg.mounts[i].flags = SESSION_MOUNT_RO;	/* 2 */
	}
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "max mounts should pass");
	PASS();
}

static void
test_validate_all_net_policies(void)
{
	struct session_config	cfg;

	TEST(validate_all_net_policies);
	default_config(&cfg);
	cfg.net = SESSION_NET_NONE;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "NET_NONE should pass");
	cfg.net = SESSION_NET_LOOPBACK;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "NET_LOOPBACK should pass");
	cfg.net = SESSION_NET_HOST;
	ASSERT(session_config_validate(&cfg, NULL, 0) == 0,
	    "NET_HOST should pass");
	PASS();
}

static void
test_validate_errbuf_null_safe(void)
{
	struct session_config	cfg;

	TEST(validate_errbuf_null_safe);
	default_config(&cfg);
	cfg.name = "";
	/* Should not crash with NULL errbuf. */
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "should fail without crash");
	PASS();
}

static void
test_validate_errbuf_zero_len(void)
{
	struct session_config	cfg;
	char			errbuf[1];

	TEST(validate_errbuf_zero_len);
	default_config(&cfg);
	cfg.name = "";
	errbuf[0] = 'X';
	/* Zero-length buffer — should not write. */
	ASSERT(session_config_validate(&cfg, errbuf, 0) == -1,
	    "should fail");
	PASS();
}

static void
test_validate_mount_null_src(void)
{
	struct session_config	cfg;

	TEST(validate_mount_null_src);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = NULL;
	cfg.mounts[0].dst = "/dst";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "NULL mount src should fail");
	PASS();
}

static void
test_validate_mount_empty_src(void)
{
	struct session_config	cfg;

	TEST(validate_mount_empty_src);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "";
	cfg.mounts[0].dst = "/dst";
	cfg.mounts[0].flags = SESSION_MOUNT_RW;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "empty mount src should fail");
	PASS();
}

static void
test_validate_mount_null_dst(void)
{
	struct session_config	cfg;

	TEST(validate_mount_null_dst);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/src";
	cfg.mounts[0].dst = NULL;
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "NULL mount dst should fail");
	PASS();
}

static void
test_validate_mount_empty_dst(void)
{
	struct session_config	cfg;

	TEST(validate_mount_empty_dst);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/src";
	cfg.mounts[0].dst = "";
	cfg.mounts[0].flags = SESSION_MOUNT_RW;
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "empty mount dst should fail");
	PASS();
}

static void
test_validate_mount_zero_flags(void)
{
	struct session_config	cfg;

	TEST(validate_mount_zero_flags);
	default_config(&cfg);
	cfg.nmounts = 1;
	cfg.mounts[0].src = "/src";
	cfg.mounts[0].dst = "/dst";
	cfg.mounts[0].flags = 0;	/* invalid — catches uninitialized */
	ASSERT(session_config_validate(&cfg, NULL, 0) == -1,
	    "zero mount flags should fail");
	PASS();
}

static void
test_validate_mount_errbuf_mentions_index(void)
{
	struct session_config	cfg;
	char			errbuf[128];

	TEST(validate_mount_errbuf_mentions_index);
	default_config(&cfg);
	cfg.nmounts = 3;
	cfg.mounts[0].src = "/a";
	cfg.mounts[0].dst = "/a";
	cfg.mounts[0].flags = SESSION_MOUNT_RO;
	cfg.mounts[1].src = "/b";
	cfg.mounts[1].dst = "/b";
	cfg.mounts[1].flags = SESSION_MOUNT_RO;
	cfg.mounts[2].src = NULL;
	cfg.mounts[2].dst = "/c";
	cfg.mounts[2].flags = SESSION_MOUNT_RO;
	ASSERT(session_config_validate(&cfg, errbuf, sizeof(errbuf)) == -1,
	    "should fail on mount[2]");
	ASSERT(strstr(errbuf, "2") != NULL,
	    "error should mention index 2");
	PASS();
}

/* --- Launch tests (require CAP_SYS_ADMIN) --- */

static int
have_cap_sys_admin(void)
{
	/*
	 * Quick check: try unshare(CLONE_NEWUTS).
	 * If it works, we have the caps.
	 */
	pid_t	pid;
	int	status;

	pid = fork();
	if (pid < 0)
		return (0);
	if (pid == 0) {
		if (unshare(CLONE_NEWUTS) == 0)
			_exit(0);
		_exit(1);
	}
	if (waitpid(pid, &status, 0) < 0)
		return (0);
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void
test_launch_no_rootfs(void)
{
	struct session_config	cfg;
	pid_t			pid;
	int			status;

	TEST(launch_no_rootfs);
	if (!have_cap_sys_admin())
		SKIP("no CAP_SYS_ADMIN");

	default_config(&cfg);
	cfg.rootfs = "/nonexistent-rootfs-path";
	cfg.daemon_path = "/bin/true";

	pid = session_launch(&cfg);
	ASSERT(pid > 0, "fork should succeed");

	/* Child should exit 126 (namespace setup failure). */
	status = session_wait(pid);
	ASSERT(WIFEXITED(status), "child should exit");
	ASSERT(WEXITSTATUS(status) == 126,
	    "child should exit 126 on bad rootfs");
	PASS();
}

static void
test_launch_invalid_config(void)
{
	struct session_config	cfg;
	pid_t			pid;

	TEST(launch_invalid_config);
	default_config(&cfg);
	cfg.name = NULL;

	pid = session_launch(&cfg);
	ASSERT(pid == -1, "invalid config should return -1");
	PASS();
}

static void
test_kill_nonexistent(void)
{
	int	rv;

	TEST(kill_nonexistent);
	/*
	 * session_kill on a PID that doesn't exist should handle
	 * ESRCH gracefully and not crash.
	 */
	rv = session_kill(99999999, 100);
	(void)rv;	/* may return 0 (ESRCH->ECHILD) or -1 */
	PASS();
}

static void
test_kill_exited_child(void)
{
	pid_t	pid;

	TEST(kill_exited_child);

	pid = fork();
	if (pid == 0)
		_exit(0);

	ASSERT(pid > 0, "fork should succeed");

	/* session_kill on an already-exited child should not hang. */
	ASSERT(session_kill(pid, 500) == 0,
	    "kill of exited child should succeed");
	PASS();
}

static void
test_kill_negative_timeout(void)
{
	pid_t	pid;
	int	status;

	TEST(kill_negative_timeout);

	pid = fork();
	if (pid == 0) {
		(void)pause();
		_exit(0);
	}

	ASSERT(pid > 0, "fork should succeed");

	/* Negative timeout should go straight to SIGKILL. */
	ASSERT(session_kill(pid, -1) == 0,
	    "negative timeout should still work");

	/* Ensure no zombie. */
	(void)waitpid(pid, &status, WNOHANG);
	PASS();
}

static void
test_wait_bad_pid(void)
{
	TEST(wait_bad_pid);
	ASSERT(session_wait(-1) == -1, "bad PID should fail");
	PASS();
}

int
main(int argc, char *argv[])
{
	(void)argc;
	(void)argv;

	printf("=== session unit tests ===\n\n");

	/* Validation tests — always run. */
	printf("--- config validation ---\n");
	test_validate_null_config();
	test_validate_empty_name();
	test_validate_null_name();
	test_validate_long_name();
	test_validate_empty_rootfs();
	test_validate_null_rootfs();
	test_validate_empty_socket();
	test_validate_null_socket();
	test_validate_empty_daemon();
	test_validate_null_daemon();
	test_validate_bad_net();
	test_validate_negative_nmounts();
	test_validate_too_many_mounts();
	test_validate_valid_config();
	test_validate_valid_with_mounts();
	test_validate_max_mounts();
	test_validate_all_net_policies();
	test_validate_errbuf_null_safe();
	test_validate_errbuf_zero_len();
	test_validate_zero_net();
	test_validate_mount_null_src();
	test_validate_mount_empty_src();
	test_validate_mount_null_dst();
	test_validate_mount_empty_dst();
	test_validate_mount_zero_flags();
	test_validate_mount_errbuf_mentions_index();

	/* Launch tests — need root. */
	printf("\n--- launch (may skip without CAP_SYS_ADMIN) ---\n");
	test_launch_no_rootfs();
	test_launch_invalid_config();
	test_kill_nonexistent();
	test_kill_exited_child();
	test_kill_negative_timeout();
	test_wait_bad_pid();

	printf("\n%d tests, %d passed, %d skipped, %d failed\n",
	    tests_run, tests_passed, tests_skipped,
	    tests_run - tests_passed);

	return (tests_run == tests_passed ? 0 : 1);
}
