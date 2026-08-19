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
 * test_e2e — end-to-end integration test.
 *
 * Exercises the full surface lifecycle through the actual pipeline:
 *
 *   this process (compositor) <- bus -> scrotwmd <- wayland -> wl_test_client
 *
 * 1. Fork/exec scrotwmd with a bus fd (driver-none style)
 * 2. Bus handshake, receive SHM_CREATE, mmap shared memory
 * 3. Wait for scrotwmd's wayland socket, launch wl_test_client
 * 4. Receive SURFACE_CREATE and SURFACE_DAMAGE over the bus
 * 5. Verify pixel data in the shared memory region
 * 6. Kill wl_test_client, receive SURFACE_DESTROY
 * 7. Send SHUTDOWN, verify scrotwmd exits cleanly
 *
 * All headless — no GPU, no display server required.
 */

#define _GNU_SOURCE

#include "bus/bus_conn.h"
#include "bus/bus_msg.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* --- timeouts (ms) ------------------------------------------------------- */

#define SOCKET_TIMEOUT_MS	5000
#define MSG_TIMEOUT_MS		8000
#define DESTROY_TIMEOUT_MS	5000
#define POLL_STEP_MS		50

/* --- test harness -------------------------------------------------------- */

static int	pass_count;
static int	fail_count;

/*
 * ASSERT calls cleanup_all() before returning so orphaned processes
 * and leaked fds don't cascade into subsequent tests.
 */
#define ASSERT(cond, msg) do {						\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL %s:%d: %s (errno=%d %s)\n",	\
		    __func__, __LINE__, msg, errno, strerror(errno));	\
		fail_count++;						\
		dump_scrotwmd_log();					\
		cleanup_all();						\
		return;							\
	}								\
} while (0)

#define PASS(name) do {							\
	printf("  PASS  %s\n", name);					\
	pass_count++;							\
} while (0)

/* --- shared state -------------------------------------------------------- */

static char		 tmpdir[256];
static char		 logpath[512];
static int		 bus_fd = -1;
static struct bus_conn	 bus;
static void		*shm_base = MAP_FAILED;
static size_t		 shm_size;
static int		 shm_fd = -1;
static pid_t		 scrotwmd_pid = -1;
static pid_t		 client_pid = -1;
static pid_t		 client2_pid = -1;
static const char	*scrotwmd_path;
static const char	*client_path;

/* --- helpers ------------------------------------------------------------- */

static void
dump_scrotwmd_log(void)
{
	FILE	*f;
	char	 line[512];

	f = fopen(logpath, "r");
	if (f == NULL)
		return;
	fprintf(stderr, "--- scrotwmd log ---\n");
	while (fgets(line, (int)sizeof(line), f) != NULL)
		fputs(line, stderr);
	fprintf(stderr, "--- end log ---\n");
	fclose(f);
}

static const char *
find_binary(const char *name)
{
	static char	path[1024];
	char		rel[256];

	(void)snprintf(rel, sizeof(rel), "../build/%s/%s", name, name);
	if (access(rel, X_OK) == 0 && realpath(rel, path) != NULL)
		return (path);

	(void)snprintf(rel, sizeof(rel), "build/%s/%s", name, name);
	if (access(rel, X_OK) == 0 && realpath(rel, path) != NULL)
		return (path);

	return (NULL);
}

static const char *
find_test_binary(const char *name)
{
	static char	path[1024];
	char		rel[256];

	(void)snprintf(rel, sizeof(rel), "../build/tests/%s", name);
	if (access(rel, X_OK) == 0 && realpath(rel, path) != NULL)
		return (path);

	(void)snprintf(rel, sizeof(rel), "build/tests/%s", name);
	if (access(rel, X_OK) == 0 && realpath(rel, path) != NULL)
		return (path);

	return (NULL);
}

static int
setup_tmpdir(void)
{
	(void)snprintf(tmpdir, sizeof(tmpdir), "/tmp/scrotwm-e2e-XXXXXX");
	if (mkdtemp(tmpdir) == NULL)
		return (-1);
	(void)snprintf(logpath, sizeof(logpath), "%s/scrotwmd.log", tmpdir);
	return (0);
}

/*
 * Remove tmpdir contents manually — no system() shell injection risk.
 */
static void
cleanup_tmpdir(void)
{
	DIR		*d;
	struct dirent	*ent;
	char		 fpath[512];

	if (tmpdir[0] == '\0')
		return;

	d = opendir(tmpdir);
	if (d != NULL) {
		while ((ent = readdir(d)) != NULL) {
			if (strcmp(ent->d_name, ".") == 0 ||
			    strcmp(ent->d_name, "..") == 0)
				continue;
			(void)snprintf(fpath, sizeof(fpath), "%s/%s",
			    tmpdir, ent->d_name);
			(void)unlink(fpath);
		}
		closedir(d);
	}
	(void)rmdir(tmpdir);
	tmpdir[0] = '\0';
}

/*
 * Kill a child by PID and reap it.
 */
static void
kill_child(pid_t pid)
{
	int	elapsed;

	if (pid <= 0)
		return;
	(void)kill(pid, SIGTERM);
	elapsed = 0;
	while (elapsed < DESTROY_TIMEOUT_MS) {
		if (waitpid(pid, NULL, WNOHANG) > 0)
			return;
		(void)poll(NULL, 0, POLL_STEP_MS);
		elapsed += POLL_STEP_MS;
	}
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, NULL, 0);
}

/*
 * Clean up all shared state.  Safe to call multiple times.
 */
static void
cleanup_all(void)
{
	if (client2_pid > 0) {
		kill_child(client2_pid);
		client2_pid = -1;
	}
	if (client_pid > 0) {
		kill_child(client_pid);
		client_pid = -1;
	}
	if (scrotwmd_pid > 0) {
		kill_child(scrotwmd_pid);
		scrotwmd_pid = -1;
	}
	if (shm_base != MAP_FAILED) {
		(void)munmap(shm_base, shm_size);
		shm_base = MAP_FAILED;
	}
	if (shm_fd >= 0) {
		(void)close(shm_fd);
		shm_fd = -1;
	}
	if (bus_fd >= 0) {
		(void)close(bus_fd);
		bus_fd = -1;
	}
	cleanup_tmpdir();
}

/*
 * Fork and exec scrotwmd with a bus socketpair.
 * Mirrors driver_none.c but adds:
 *  - isolated XDG_RUNTIME_DIR (guarantees wayland-0 socket)
 *  - stderr redirected to log file
 *  - WLR_RENDERER=pixman for headless CPU rendering
 */
static pid_t
launch_scrotwmd(int *out_bus_fd)
{
	pid_t	pid;
	char	fdstr[16];
	int	sv[2], flags, logfd;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		return (-1);

	pid = fork();
	if (pid < 0) {
		(void)close(sv[0]);
		(void)close(sv[1]);
		return (-1);
	}

	if (pid == 0) {
		/* Child: scrotwmd. */
		(void)close(sv[0]);

		/* Clear CLOEXEC so bus fd survives exec. */
		flags = fcntl(sv[1], F_GETFD);
		if (flags >= 0)
			(void)fcntl(sv[1], F_SETFD, flags & ~FD_CLOEXEC);

		/* Isolated wayland socket directory. */
		setenv("XDG_RUNTIME_DIR", tmpdir, 1);

		/* Force pixman renderer — no GPU needed. */
		setenv("WLR_RENDERER", "pixman", 1);
		setenv("WLR_BACKENDS", "headless", 1);

		/* Redirect stderr to log file. */
		logfd = open(logpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (logfd >= 0) {
			(void)dup2(logfd, STDERR_FILENO);
			(void)close(logfd);
		}

		(void)snprintf(fdstr, sizeof(fdstr), "%d", sv[1]);
		execl(scrotwmd_path, scrotwmd_path,
		    "-f", fdstr, (char *)NULL);
		_exit(127);
	}

	/* Parent: keep compositor's end. */
	(void)close(sv[1]);
	*out_bus_fd = sv[0];
	return (pid);
}

/*
 * Wait for a file to appear in a directory.
 */
static int
wait_for_file(const char *dir, const char *name, int timeout_ms)
{
	char		path[512];
	struct stat	st;
	int		elapsed;

	(void)snprintf(path, sizeof(path), "%s/%s", dir, name);
	elapsed = 0;
	while (elapsed < timeout_ms) {
		if (stat(path, &st) == 0)
			return (0);
		(void)poll(NULL, 0, POLL_STEP_MS);
		elapsed += POLL_STEP_MS;
	}
	return (-1);
}

/*
 * Launch wl_test_client against scrotwmd's wayland socket.
 */
static pid_t
launch_client(void)
{
	pid_t	pid;

	pid = fork();
	if (pid < 0)
		return (-1);

	if (pid == 0) {
		setenv("XDG_RUNTIME_DIR", tmpdir, 1);
		setenv("WAYLAND_DISPLAY", "wayland-0", 1);

		/* Unset LD_PRELOAD — spectrwm sets it to libswmhack. */
		unsetenv("LD_PRELOAD");

		/* Run for 5 seconds, then exit. */
		execl(client_path, client_path,
		    "-t", "e2e_test", "-d", "5000", (char *)NULL);
		_exit(127);
	}
	return (pid);
}

/*
 * Receive a bus message with timeout.  Blocking fd + poll.
 * Returns 0 on success, -1 on error/timeout.
 *
 * POLLIN is checked before POLLHUP so the final message before
 * EOF is not lost (the kernel can set both simultaneously).
 */
static int
recv_timeout(struct bus_conn *conn, struct bus_msg *msg, int timeout_ms)
{
	struct pollfd	pfd;
	int		elapsed, rv;

	pfd.fd = conn->fd;
	pfd.events = POLLIN;

	elapsed = 0;
	while (elapsed < timeout_ms) {
		rv = poll(&pfd, 1, POLL_STEP_MS);
		if (rv < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		if (rv > 0 && (pfd.revents & POLLIN))
			return (bus_conn_recv(conn, msg));
		if (rv > 0 && (pfd.revents & (POLLHUP | POLLERR)))
			return (-1);
		elapsed += POLL_STEP_MS;
	}
	errno = ETIMEDOUT;
	return (-1);
}

/*
 * Wait for scrotwmd to exit after SHUTDOWN.  Returns 0 if it exited
 * on its own, -1 if we had to SIGKILL it (test failure).
 */
static int
wait_scrotwmd_exit(void)
{
	int	elapsed;

	elapsed = 0;
	while (elapsed < DESTROY_TIMEOUT_MS) {
		if (waitpid(scrotwmd_pid, NULL, WNOHANG) > 0) {
			scrotwmd_pid = -1;
			return (0);
		}
		(void)poll(NULL, 0, POLL_STEP_MS);
		elapsed += POLL_STEP_MS;
	}

	/* Timed out — scrotwmd hung. */
	dump_scrotwmd_log();
	kill_child(scrotwmd_pid);
	scrotwmd_pid = -1;
	return (-1);
}

/* --- tests --------------------------------------------------------------- */

/*
 * Full surface lifecycle:
 *   launch scrotwmd -> handshake -> SHM -> launch client ->
 *   SURFACE_CREATE -> SURFACE_DAMAGE -> verify pixels ->
 *   kill client -> SURFACE_DESTROY -> SHUTDOWN -> clean exit
 */
static void
test_surface_lifecycle(void)
{
	struct bus_msg	msg;
	uint64_t	surface_id;
	int		rv, got_create, got_damage, i, flags;

	surface_id = 0;

	/* Step 1: temp dir. */
	rv = setup_tmpdir();
	ASSERT(rv == 0, "setup tmpdir");

	/* Step 2: launch scrotwmd. */
	scrotwmd_pid = launch_scrotwmd(&bus_fd);
	ASSERT(scrotwmd_pid > 0, "launch scrotwmd");

	/* Step 3: bus handshake. */
	bus_conn_init(&bus, bus_fd, BUS_ROLE_COMPOSITOR);
	rv = bus_conn_handshake_client(&bus);
	ASSERT(rv == 0, "bus handshake");

	/* Step 4: receive SHM_CREATE with memfd. */
	shm_fd = -1;
	rv = bus_conn_recv_fd(&bus, &msg, &shm_fd);
	ASSERT(rv == 0, "recv SHM_CREATE");
	ASSERT(msg.hdr.type == BUS_MSG_SHM_CREATE, "expected SHM_CREATE");
	ASSERT(shm_fd >= 0, "memfd received via SCM_RIGHTS");

	/* Set CLOEXEC on received fd. */
	flags = fcntl(shm_fd, F_GETFD);
	if (flags >= 0)
		(void)fcntl(shm_fd, F_SETFD, flags | FD_CLOEXEC);

	shm_size = (size_t)msg.u.shm_create.size;
	ASSERT(shm_size > 0, "shm size > 0");
	ASSERT(shm_size <= (size_t)256 * 1024 * 1024,
	    "shm size within sane limit");
	ASSERT(msg.u.shm_create.shm_id == 1, "shm_id == 1");

	/* mmap the shared region — read-only on compositor side. */
	shm_base = mmap(NULL, shm_size, PROT_READ, MAP_SHARED, shm_fd, 0);
	ASSERT(shm_base != MAP_FAILED, "mmap shared region");

	printf("    shm: %zu bytes, memfd %d\n", shm_size, shm_fd);

	/* Step 5: wait for scrotwmd's wayland socket. */
	rv = wait_for_file(tmpdir, "wayland-0", SOCKET_TIMEOUT_MS);
	ASSERT(rv == 0, "wayland-0 socket appeared");

	/* Step 6: launch wl_test_client. */
	client_pid = launch_client();
	ASSERT(client_pid > 0, "launch wl_test_client");

	/*
	 * Step 7: receive surface messages.
	 *
	 * wl_test_client creates an xdg_toplevel, attaches an SHM buffer
	 * filled with 0xff003366 (dark blue), and commits.  scrotwmd
	 * captures the surface and sends SURFACE_CREATE + SURFACE_DAMAGE
	 * over the bus.  We may also see SURFACE_RESIZE.
	 */
	got_create = 0;
	got_damage = 0;
	for (i = 0; i < 30 && (!got_create || !got_damage); i++) {
		rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			break;

		switch (msg.hdr.type) {
		case BUS_MSG_SURFACE_CREATE:
			surface_id = msg.u.surface_create.surface_id;
			printf("    SURFACE_CREATE: id=%llu %llux%llu fmt=%llu\n",
			    (unsigned long long)surface_id,
			    (unsigned long long)msg.u.surface_create.width,
			    (unsigned long long)msg.u.surface_create.height,
			    (unsigned long long)msg.u.surface_create.format);
			ASSERT(msg.u.surface_create.format == BUS_FMT_ARGB8888,
			    "format is ARGB8888");
			got_create = 1;
			break;
		case BUS_MSG_SURFACE_DAMAGE:
			printf("    SURFACE_DAMAGE: id=%llu off=%llu len=%llu\n",
			    (unsigned long long)msg.u.surface_damage.surface_id,
			    (unsigned long long)msg.u.surface_damage.buf_offset,
			    (unsigned long long)msg.u.surface_damage.buf_len);
			/* Validate buffer range against shm region. */
			ASSERT(msg.u.surface_damage.buf_offset +
			    msg.u.surface_damage.buf_len <= shm_size,
			    "SURFACE_DAMAGE buf_offset+buf_len within shm");
			got_damage = 1;
			break;
		case BUS_MSG_SURFACE_RESIZE:
			printf("    SURFACE_RESIZE: id=%llu %llux%llu\n",
			    (unsigned long long)msg.u.surface_resize.surface_id,
			    (unsigned long long)msg.u.surface_resize.width,
			    (unsigned long long)msg.u.surface_resize.height);
			break;
		default:
			printf("    msg type=0x%04llx\n",
			    (unsigned long long)msg.hdr.type);
			break;
		}
	}

	ASSERT(got_create, "SURFACE_CREATE received");
	ASSERT(surface_id > 0, "surface_id > 0");
	ASSERT(got_damage, "SURFACE_DAMAGE received");

	/*
	 * Step 8: verify pixel data in shared memory region.
	 *
	 * wl_test_client fills its buffer with 0xff003366 (dark blue ARGB).
	 * Verify the expected value, not just non-zero.
	 */
	{
		const uint32_t	*pixels;
		size_t		 npixels, j;
		int		 match;

		pixels = (const uint32_t *)shm_base;
		npixels = shm_size / 4;
		match = 0;

		for (j = 0; j < npixels && j < 4096; j++) {
			if (pixels[j] == 0xff003366)
				match++;
		}
		printf("    shm pixel check: %d matching 0xff003366"
		    " in first %zu\n", match, j);
		ASSERT(match > 0, "shm contains expected pixel data");
	}

	/* Step 9: kill client, expect SURFACE_DESTROY. */
	(void)kill(client_pid, SIGTERM);
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;

	{
		int	got_destroy;

		got_destroy = 0;
		for (i = 0; i < 10 && !got_destroy; i++) {
			rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
			if (rv != 0)
				break;
			if (msg.hdr.type == BUS_MSG_SURFACE_DESTROY) {
				printf("    SURFACE_DESTROY: id=%llu\n",
				    (unsigned long long)
				    msg.u.surface_destroy.surface_id);
				ASSERT(msg.u.surface_destroy.surface_id
				    == surface_id,
				    "SURFACE_DESTROY has correct id");
				got_destroy = 1;
			}
		}
		ASSERT(got_destroy, "SURFACE_DESTROY after client exit");
	}

	/* Step 10: send SHUTDOWN. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send SHUTDOWN");

	/* Step 11: wait for scrotwmd to exit cleanly. */
	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");

	/* Cleanup. */
	(void)munmap(shm_base, shm_size);
	shm_base = MAP_FAILED;
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("surface_lifecycle");
}

/*
 * Input forwarding — send KEY over bus, verify scrotwmd doesn't crash
 * and the client stays alive.
 */
static void
test_input_forwarding(void)
{
	struct bus_msg	msg;
	uint64_t	surface_id;
	int		rv, got_create, i;

	surface_id = 0;

	rv = setup_tmpdir();
	ASSERT(rv == 0, "setup tmpdir");

	scrotwmd_pid = launch_scrotwmd(&bus_fd);
	ASSERT(scrotwmd_pid > 0, "launch scrotwmd");

	bus_conn_init(&bus, bus_fd, BUS_ROLE_COMPOSITOR);
	rv = bus_conn_handshake_client(&bus);
	ASSERT(rv == 0, "handshake");

	shm_fd = -1;
	rv = bus_conn_recv_fd(&bus, &msg, &shm_fd);
	ASSERT(rv == 0, "recv SHM_CREATE");
	ASSERT(shm_fd >= 0, "memfd");
	shm_size = (size_t)msg.u.shm_create.size;

	rv = wait_for_file(tmpdir, "wayland-0", SOCKET_TIMEOUT_MS);
	ASSERT(rv == 0, "wayland socket");

	client_pid = launch_client();
	ASSERT(client_pid > 0, "launch client");

	/* Wait for surface. */
	got_create = 0;
	for (i = 0; i < 30 && !got_create; i++) {
		rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE) {
			surface_id = msg.u.surface_create.surface_id;
			got_create = 1;
		}
	}
	ASSERT(got_create, "SURFACE_CREATE");

	/* Send ENTER so scrotwmd gives keyboard focus. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_ENTER;
	msg.hdr.len = sizeof(msg.u.enter_leave);
	msg.u.enter_leave.surface_id = surface_id;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send ENTER");

	/* Send KEY press + release (keycode 30 = 'a' on evdev). */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_KEY;
	msg.hdr.len = sizeof(msg.u.key);
	msg.u.key.surface_id = surface_id;
	msg.u.key.keycode = 30;
	msg.u.key.state = 1;	/* pressed */
	msg.u.key.mods = 0;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send KEY press");

	msg.u.key.state = 0;	/* released */
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send KEY release");

	/* Send POINTER motion. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_POINTER;
	msg.hdr.len = sizeof(msg.u.pointer);
	msg.u.pointer.surface_id = surface_id;
	msg.u.pointer.x = 100;
	msg.u.pointer.y = 50;
	msg.u.pointer.button = 0;
	msg.u.pointer.state = 0;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send POINTER motion");

	/* Send SCROLL. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SCROLL;
	msg.hdr.len = sizeof(msg.u.scroll);
	msg.u.scroll.surface_id = surface_id;
	msg.u.scroll.orientation = 0;	/* vertical */
	msg.u.scroll.delta = 256;	/* 1.0 x 256 */
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send SCROLL");

	/* Let scrotwmd process the input. */
	(void)poll(NULL, 0, 200);

	/* Verify scrotwmd is still running. */
	ASSERT(waitpid(scrotwmd_pid, NULL, WNOHANG) == 0,
	    "scrotwmd alive after input");

	/* Clean shutdown. */
	(void)kill(client_pid, SIGTERM);
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;

	/* Drain any remaining surface messages. */
	for (i = 0; i < 10; i++) {
		rv = recv_timeout(&bus, &msg, 500);
		if (rv != 0)
			break;
	}

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	(void)bus_conn_send(&bus, &msg);

	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");

	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("input_forwarding");
}

/*
 * Multiple surfaces — launch two clients, verify separate surface IDs.
 */
static void
test_multiple_surfaces(void)
{
	struct bus_msg	msg;
	uint64_t	id1, id2;
	int		rv, i;

	id1 = 0;
	id2 = 0;

	rv = setup_tmpdir();
	ASSERT(rv == 0, "setup tmpdir");

	scrotwmd_pid = launch_scrotwmd(&bus_fd);
	ASSERT(scrotwmd_pid > 0, "launch scrotwmd");

	bus_conn_init(&bus, bus_fd, BUS_ROLE_COMPOSITOR);
	rv = bus_conn_handshake_client(&bus);
	ASSERT(rv == 0, "handshake");

	shm_fd = -1;
	rv = bus_conn_recv_fd(&bus, &msg, &shm_fd);
	ASSERT(rv == 0, "recv SHM_CREATE");
	shm_size = (size_t)msg.u.shm_create.size;

	rv = wait_for_file(tmpdir, "wayland-0", SOCKET_TIMEOUT_MS);
	ASSERT(rv == 0, "wayland socket");

	/*
	 * Serialize client launches — wait for each SURFACE_CREATE
	 * before launching the next.  Concurrent connections can race
	 * in wlroots headless and cause the second client to exit
	 * before its event loop starts.
	 */
	client_pid = launch_client();
	ASSERT(client_pid > 0, "launch client 1");

	/* Wait for client 1's SURFACE_CREATE. */
	for (i = 0; i < 30; i++) {
		rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE) {
			id1 = msg.u.surface_create.surface_id;
			printf("    surface 1: id=%llu\n",
			    (unsigned long long)id1);
			break;
		}
	}
	ASSERT(id1 > 0, "client 1 SURFACE_CREATE");

	/* Drain any DAMAGE messages from client 1 before launching 2. */
	for (i = 0; i < 5; i++) {
		rv = recv_timeout(&bus, &msg, 200);
		if (rv != 0)
			break;
	}

	client2_pid = launch_client();
	ASSERT(client2_pid > 0, "launch client 2");

	/* Wait for client 2's SURFACE_CREATE. */
	for (i = 0; i < 30; i++) {
		rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE) {
			id2 = msg.u.surface_create.surface_id;
			printf("    surface 2: id=%llu\n",
			    (unsigned long long)id2);
			break;
		}
	}
	ASSERT(id2 > 0, "client 2 SURFACE_CREATE");
	ASSERT(id1 != id2, "surface IDs are distinct");

	/* Kill first client. */
	(void)kill(client_pid, SIGTERM);
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;

	/* Expect SURFACE_DESTROY for client 1's surface. */
	{
		int		got_destroy;
		uint64_t	destroyed_id;

		got_destroy = 0;
		destroyed_id = 0;
		for (i = 0; i < 10; i++) {
			rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
			if (rv != 0)
				break;
			if (msg.hdr.type == BUS_MSG_SURFACE_DESTROY) {
				destroyed_id =
				    msg.u.surface_destroy.surface_id;
				got_destroy = 1;
				break;
			}
		}
		ASSERT(got_destroy, "SURFACE_DESTROY after killing client 1");
		ASSERT(destroyed_id == id1, "destroyed correct surface");
	}

	/* Second client should still be alive. */
	ASSERT(waitpid(client2_pid, NULL, WNOHANG) == 0,
	    "client 2 still alive");

	/* Clean up second client. */
	(void)kill(client2_pid, SIGTERM);
	(void)waitpid(client2_pid, NULL, 0);
	client2_pid = -1;

	/* Drain messages. */
	for (i = 0; i < 10; i++) {
		rv = recv_timeout(&bus, &msg, 500);
		if (rv != 0)
			break;
	}

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	(void)bus_conn_send(&bus, &msg);

	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");

	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("multiple_surfaces");
}

/* --- main ---------------------------------------------------------------- */

int
main(void)
{
	/* Find binaries. */
	scrotwmd_path = find_binary("scrotwmd");
	if (scrotwmd_path == NULL) {
		fprintf(stderr, "SKIP all: scrotwmd not found\n");
		return (0);
	}

	client_path = find_test_binary("wl_test_client");
	if (client_path == NULL) {
		fprintf(stderr, "SKIP all: wl_test_client not found\n");
		return (0);
	}

	printf("scrotwmd:       %s\n", scrotwmd_path);
	printf("wl_test_client: %s\n", client_path);
	printf("\n");

	printf("e2e phase 2 tests\n");

	test_surface_lifecycle();
	test_input_forwarding();
	test_multiple_surfaces();

	printf("\n%d passed, %d failed\n", pass_count, fail_count);

	return (fail_count > 0 ? 1 : 0);
}
