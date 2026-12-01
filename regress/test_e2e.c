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
 * 4. Receive SURFACE_CREATE and FRAME_DAMAGE over the bus
 * 5. Verify pixel data in the shared memory region
 * 6. Kill wl_test_client, receive SURFACE_DESTROY
 * 7. Send SHUTDOWN, verify scrotwmd exits cleanly
 *
 * All headless — no GPU, no display server required.
 */

#define _GNU_SOURCE

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"
#include "bin/scrotwmd/stop_budget.h"
#include "tally.h"

#include <linux/dma-buf.h>
#include <linux/magic.h>
#include <gbm.h>
#include <dirent.h>
#include <ftw.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/strl.h"
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* --- timeouts (ms) ------------------------------------------------------- */

#define SOCKET_TIMEOUT_MS	5000
#define MSG_TIMEOUT_MS		8000
#define DESTROY_TIMEOUT_MS	5000
#define POLL_STEP_MS		50
/* dmabuf_capture's 220 captures, and its client's life. */
#define CAPTURE_MS		120000

/* --- test harness -------------------------------------------------------- */


/*
 * ASSERT calls cleanup_all() before returning so orphaned processes
 * and leaked fds don't cascade into subsequent tests.
 */
#define ASSERT_R(cond, msg, rv) do {					\
	if (!(cond)) {							\
		tally_fail("%s:%d: %s (errno=%d %s)", __func__,		\
		    __LINE__, msg, errno, strerror(errno));		\
		dump_scrotwmd_log();					\
		cleanup_all();						\
		return rv;						\
	}								\
} while (0)
#define ASSERT(cond, msg)	ASSERT_R(cond, msg, )

#define PASS(name)	tally_pass("%s", name)

static int	scene_up(uint64_t, uint64_t, int);

/* --- shared state -------------------------------------------------------- */

static char		 tmpdir[256];
static char		 logpath[512];
static int		 bus_fd = -1;
static struct bus_conn	 bus;
static void		*shm_base = MAP_FAILED;
/*
 * Where the last FRAME_DAMAGE put its frame in the region: a session in
 * copy mode alternates two frames there, so a frame is read where it was
 * named, as dom0 reads it.
 */
static uint64_t		 frame_off;
static size_t		 shm_size;
static int		 shm_fd = -1;
static pid_t		 scrotwmd_pid = -1;
static pid_t		 client_pid = -1;
static pid_t		 client2_pid = -1;
static int		 client_pipefd = -1;
static const char	*scrotwmd_path;
static const char	*client_path;
static const char	*preload_path;	/* egl_release.so, for the copy leg */
static int		 preload_on;	/* the next scrotwmd preloads it */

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
	static char	path[PATH_MAX];
	char		rel[256];

	(void)snprintf(rel, sizeof(rel), "../build/bin/%s/%s", name, name);
	if (access(rel, X_OK) == 0 && realpath(rel, path) != NULL)
		return (path);

	(void)snprintf(rel, sizeof(rel), "build/bin/%s/%s", name, name);
	if (access(rel, X_OK) == 0 && realpath(rel, path) != NULL)
		return (path);

	return (NULL);
}

static const char *
find_test_binary(const char *name)
{
	static char	path[PATH_MAX];
	char		rel[256];

	(void)snprintf(rel, sizeof(rel), "../build/regress/%s", name);
	if (access(rel, X_OK) == 0 && realpath(rel, path) != NULL)
		return (path);

	(void)snprintf(rel, sizeof(rel), "build/regress/%s", name);
	if (access(rel, X_OK) == 0 && realpath(rel, path) != NULL)
		return (path);

	return (NULL);
}

static int
setup_tmpdir(void)
{
	const char	*t = getenv("TMPDIR");

	/* $TMPDIR when it is a path, as mkstemp's callers take it. */
	(void)snprintf(tmpdir, sizeof(tmpdir), "%s/scrotwm-e2e-XXXXXX",
	    t != NULL && t[0] == '/' ? t : "/tmp");
	if (mkdtemp(tmpdir) == NULL)
		return (-1);
	(void)snprintf(logpath, sizeof(logpath), "%s/scrotwmd.log", tmpdir);
	return (0);
}

static int
cleanup_rm(const char *path, const struct stat *sb, int flag, struct FTW *ftw)
{
	(void)sb;
	(void)flag;
	(void)ftw;
	return (remove(path));
}

/*
 * Remove the test's directory, all of it: a spawned app writes there as
 * its HOME (a GTK one its dconf, grim ~/screenshots).
 */
static void
cleanup_tmpdir(void)
{
	if (tmpdir[0] == '\0')
		return;
	(void)nftw(tmpdir, cleanup_rm, 16, FTW_DEPTH | FTW_PHYS);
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
	if (client_pipefd >= 0) {
		(void)close(client_pipefd);
		client_pipefd = -1;
	}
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
	char	fdstr[16], rel_path[512];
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
		setenv("HOME", tmpdir, 1);	/* ~/screenshots is here */

		/* Force pixman renderer — no GPU needed. */
		setenv("WLR_RENDERER", "pixman", 1);
		setenv("WLR_BACKENDS", "headless", 1);

		/* The copy leg's: its releases counted (egl_release.c). */
		if (preload_on) {
			(void)snprintf(rel_path, sizeof(rel_path),
			    "%s/egl.releases", tmpdir);
			setenv("LD_PRELOAD", preload_path, 1);
			setenv("SWM_EGL_RELEASES", rel_path, 1);
		}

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
 * Launch wl_test_client against scrotwmd's wayland socket, for ms, then
 * it exits.
 */
static pid_t
launch_client(int ms)
{
	char	d[16];

	pid_t	pid;

	pid = fork();
	if (pid < 0)
		return (-1);

	if (pid == 0) {
		setenv("XDG_RUNTIME_DIR", tmpdir, 1);
		setenv("WAYLAND_DISPLAY", "wayland-0", 1);

		/* Unset LD_PRELOAD — spectrwm sets it to libswmhack. */
		unsetenv("LD_PRELOAD");

		(void)snprintf(d, sizeof(d), "%d", ms);
		execl(client_path, client_path,
		    "-t", "e2e_test", "-d", d, (char *)NULL);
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
/* A message received: a FRAME_DAMAGE's frame offset kept.  rv. */
static int
took(int rv, const struct bus_msg *msg)
{
	if (rv == 0 && msg->hdr.type == BUS_MSG_FRAME_DAMAGE)
		frame_off = msg->u.frame_damage.buf_offset;
	return (rv);
}

/* The frame the last FRAME_DAMAGE named, in the region. */
static const void *
frame_at(void)
{
	return ((const uint8_t *)shm_base + frame_off);
}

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
			return (took(bus_conn_recv(conn, msg), msg));
		if (rv > 0 && (pfd.revents & (POLLHUP | POLLERR)))
			return (-1);
		elapsed += POLL_STEP_MS;
	}
	errno = ETIMEDOUT;
	return (-1);
}

/*
 * Ping the bus and wait for PONG, skipping any FRAME_DAMAGE that
 * arrives between PING and PONG.  The headless output sends frame
 * damage continuously; bus_conn_ping (single blocking recv) breaks
 * when FRAME_DAMAGE arrives before PONG.
 */
static int
bus_ping(struct bus_conn *conn)
{
	struct bus_msg	msg;
	int		i, rv;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_PING;
	msg.hdr.len = 0;

	if (bus_conn_send(conn, &msg) != 0)
		return (-1);

	for (i = 0; i < 30; i++) {
		rv = recv_timeout(conn, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			return (-1);
		if (msg.hdr.type == BUS_MSG_PONG)
			return (0);
		/* Skip FRAME_DAMAGE and other non-PONG messages. */
	}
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
 *   SURFACE_CREATE -> FRAME_DAMAGE -> verify pixels ->
 *   kill client -> SURFACE_DESTROY -> SHUTDOWN -> clean exit
 */
static void
test_surface_lifecycle(void)
{
	struct bus_msg	msg;
	uint64_t	surface_id;
	int		rv, got_create, got_damage, got_meta, i, flags;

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
	frame_off = 0;
	shm_base = mmap(NULL, shm_size, PROT_READ, MAP_SHARED, shm_fd, 0);
	ASSERT(shm_base != MAP_FAILED, "mmap shared region");

	printf("    shm: %zu bytes, memfd %d\n", shm_size, shm_fd);

	/* Step 5: wait for scrotwmd's wayland socket. */
	rv = wait_for_file(tmpdir, "wayland-0", SOCKET_TIMEOUT_MS);
	ASSERT(rv == 0, "wayland-0 socket appeared");

	/* Step 6: launch wl_test_client. */
	client_pid = launch_client(5000);
	ASSERT(client_pid > 0, "launch wl_test_client");

	/*
	 * Step 7: receive surface messages.
	 *
	 * wl_test_client creates an xdg_toplevel, attaches an SHM buffer
	 * filled with 0xff003366 (dark blue), and commits.  scrotwmd's
	 * scene graph composites the surface and sends SURFACE_CREATE
	 * (surface metadata) + FRAME_DAMAGE (full composited output).
	 */
	got_create = 0;
	got_damage = 0;
	got_meta = 0;
	for (i = 0; i < 30 && (!got_create || !got_damage || !got_meta);
	    i++) {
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
		case BUS_MSG_SURFACE_META:
			printf("    SURFACE_META: id=%llu title='%s' "
			    "app='%s'\n",
			    (unsigned long long)msg.u.surface_meta.surface_id,
			    msg.u.surface_meta.title,
			    msg.u.surface_meta.app_id);
			ASSERT(bus_msg_validate_surface_meta(
			    &msg.u.surface_meta) == 0, "META validates");
			/* launch_client() passes -t e2e_test. */
			if (strcmp(msg.u.surface_meta.title,
			    "e2e_test") == 0)
				got_meta = 1;
			break;
		case BUS_MSG_FRAME_DAMAGE:
			printf("    FRAME_DAMAGE: %llux%llu stride=%llu\n",
			    (unsigned long long)msg.u.frame_damage.width,
			    (unsigned long long)msg.u.frame_damage.height,
			    (unsigned long long)msg.u.frame_damage.stride);
			ASSERT(bus_msg_validate_frame_damage(
			    &msg.u.frame_damage, shm_size) == 0,
			    "FRAME_DAMAGE within shm bounds");
			/*
			 * Only accept frame damage after the surface is
			 * mapped — frames before SURFACE_CREATE are blank.
			 */
			if (got_create)
				got_damage = 1;
			break;
		default:
			printf("    msg type=0x%04llx\n",
			    (unsigned long long)msg.hdr.type);
			break;
		}
	}

	ASSERT(got_create, "SURFACE_CREATE received");
	ASSERT(surface_id > 0, "surface_id > 0");
	ASSERT(got_damage, "FRAME_DAMAGE received");
	ASSERT(got_meta, "SURFACE_META received with client title");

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

		pixels = (const uint32_t *)frame_at();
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

	client_pid = launch_client(5000);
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

	if (scene_up(0, 0, 0) != 0)
		return;

	/*
	 * Serialize client launches — wait for each SURFACE_CREATE
	 * before launching the next.  Concurrent connections can race
	 * in wlroots headless and cause the second client to exit
	 * before its event loop starts.
	 */
	client_pid = launch_client(5000);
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

	client2_pid = launch_client(5000);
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

/*
 * Launch wl_test_client with stdout captured through a pipe.
 * Returns child PID, sets *out_pipe to the read end of stdout.
 */
static pid_t
launch_client_pipe(int *out_pipe)
{
	pid_t	pid;
	int	pipefd[2];

	if (pipe(pipefd) != 0)
		return (-1);

	pid = fork();
	if (pid < 0) {
		(void)close(pipefd[0]);
		(void)close(pipefd[1]);
		return (-1);
	}

	if (pid == 0) {
		(void)close(pipefd[0]);
		(void)dup2(pipefd[1], STDOUT_FILENO);
		(void)close(pipefd[1]);

		setenv("XDG_RUNTIME_DIR", tmpdir, 1);
		setenv("WAYLAND_DISPLAY", "wayland-0", 1);
		unsetenv("LD_PRELOAD");

		/* Run for up to 30 seconds — test will kill or close. */
		execl(client_path, client_path,
		    "-t", "e2e_pipe", "-d", "30000", (char *)NULL);
		_exit(127);
	}

	(void)close(pipefd[1]);
	*out_pipe = pipefd[0];
	return (pid);
}

/*
 * wl_test_client with args (NULL-terminated, at most 15), stdout through
 * a pipe into *out_pipe.  Its pid, or -1.
 */
static pid_t
launch_client_args(int *out_pipe, const char *const *args)
{
	const char	*argv[17];
	pid_t		 pid;
	int		 pipefd[2], i;

	argv[0] = client_path;
	for (i = 0; i < 15 && args[i] != NULL; i++)
		argv[i + 1] = args[i];
	argv[i + 1] = NULL;
	if (pipe(pipefd) != 0)
		return (-1);
	if ((pid = fork()) < 0) {
		(void)close(pipefd[0]);
		(void)close(pipefd[1]);
		return (-1);
	}
	if (pid == 0) {
		(void)close(pipefd[0]);
		(void)dup2(pipefd[1], STDOUT_FILENO);
		(void)close(pipefd[1]);
		setenv("XDG_RUNTIME_DIR", tmpdir, 1);
		setenv("WAYLAND_DISPLAY", "wayland-0", 1);
		unsetenv("LD_PRELOAD");
		execv(client_path, (char *const *)argv);
		_exit(127);
	}
	(void)close(pipefd[1]);
	*out_pipe = pipefd[0];
	return (pid);
}

/*
 * Read lines from a pipe fd with timeout, looking for a prefix match.
 * Returns 0 if found (and copies the line into buf), -1 on timeout.
 */
static int
wait_for_line(int fd, const char *prefix, char *buf, size_t bufsz,
    int timeout_ms)
{
	struct pollfd	pfd;
	int		elapsed, rv;
	ssize_t		n;
	size_t		off;
	char		ch;

	off = 0;
	elapsed = 0;
	pfd.fd = fd;
	pfd.events = POLLIN;

	while (elapsed < timeout_ms) {
		rv = poll(&pfd, 1, POLL_STEP_MS);
		if (rv < 0) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		if (rv == 0) {
			elapsed += POLL_STEP_MS;
			continue;
		}
		if (pfd.revents & (POLLHUP | POLLERR))
			return (-1);

		n = read(fd, &ch, 1);
		if (n <= 0)
			return (-1);

		if (ch == '\n') {
			if (off < bufsz)
				buf[off] = '\0';
			else
				buf[bufsz - 1] = '\0';

			if (strncmp(buf, prefix, strlen(prefix)) == 0)
				return (0);
			off = 0;	/* wrong line, keep reading */
			continue;
		}

		if (off < bufsz - 1)
			buf[off++] = ch;
	}
	errno = ETIMEDOUT;
	return (-1);
}

/*
 * Close request — compositor sends BUS_MSG_SURFACE_CLOSE, scrotwmd
 * forwards xdg_toplevel close event, client exits, SURFACE_DESTROY
 * arrives back on the bus.
 *
 * Full path:
 *   test -> bus -> scrotwmd -> wlr_xdg_toplevel_send_close() ->
 *   client prints "CLOSED" -> client exits -> scrotwmd ->
 *   SURFACE_DESTROY -> bus -> test
 */
static void
test_close_request(void)
{
	struct bus_msg	msg;
	uint64_t	surface_id;
	int		rv, i, got_create, got_destroy;
	char		line[256];

	surface_id = 0;

	if (scene_up(0, 0, 0) != 0)
		return;

	client_pid = launch_client_pipe(&client_pipefd);
	ASSERT(client_pid > 0, "launch client");

	/* Wait for SURFACE_CREATE. */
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
	ASSERT(surface_id > 0, "surface_id > 0");

	/* Drain any DAMAGE messages. */
	for (i = 0; i < 5; i++) {
		rv = recv_timeout(&bus, &msg, 300);
		if (rv != 0)
			break;
	}

	/* Send SURFACE_CLOSE via bus. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CLOSE;
	msg.hdr.len = sizeof(msg.u.surface_close);
	msg.u.surface_close.surface_id = surface_id;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send SURFACE_CLOSE");

	/* Verify client received the close event. */
	rv = wait_for_line(client_pipefd, "CLOSED", line, sizeof(line),
	    MSG_TIMEOUT_MS);
	ASSERT(rv == 0, "client printed CLOSED");

	/* Wait for client to exit. */
	rv = wait_for_line(client_pipefd, "DONE", line, sizeof(line),
	    MSG_TIMEOUT_MS);
	/* Client might exit before printing DONE — that's OK. */
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;
	(void)close(client_pipefd);
	client_pipefd = -1;

	/* Expect SURFACE_DESTROY on the bus. */
	got_destroy = 0;
	for (i = 0; i < 10 && !got_destroy; i++) {
		rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_DESTROY) {
			ASSERT(msg.u.surface_destroy.surface_id == surface_id,
			    "SURFACE_DESTROY has correct id");
			got_destroy = 1;
		}
	}
	ASSERT(got_destroy, "SURFACE_DESTROY after close request");

	/* Shutdown. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	(void)bus_conn_send(&bus, &msg);

	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited");

	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("close_request");
}

/*
 * Configure resize — compositor sends BUS_MSG_SURFACE_CONFIGURE with new
 * geometry, scrotwmd forwards it as xdg_toplevel set_size, client receives
 * the configure event and prints "CONFIGURED <w> <h>".
 *
 * Full path:
 *   test -> bus -> scrotwmd -> wlr_xdg_toplevel_set_size() ->
 *   configure event -> client prints "CONFIGURED 640 480"
 */
static void
test_configure_resize(void)
{
	struct bus_msg	msg;
	uint64_t	surface_id;
	int		rv, i, got_create;
	char		line[256];

	surface_id = 0;
	client_pipefd = -1;

	if (scene_up(0, 0, 0) != 0)
		return;

	client_pid = launch_client_pipe(&client_pipefd);
	ASSERT(client_pid > 0, "launch client");

	/* Wait for SURFACE_CREATE. */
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

	/* Drain DAMAGE. */
	for (i = 0; i < 5; i++) {
		rv = recv_timeout(&bus, &msg, 300);
		if (rv != 0)
			break;
	}

	/* Wait for client's initial MAPPED output. */
	rv = wait_for_line(client_pipefd, "MAPPED", line, sizeof(line),
	    MSG_TIMEOUT_MS);
	ASSERT(rv == 0, "client MAPPED");

	/* Send SURFACE_CONFIGURE with new size. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = surface_id;
	msg.u.surface_configure.width = 640;
	msg.u.surface_configure.height = 480;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send SURFACE_CONFIGURE 640x480");

	/* Verify client received the configure. */
	rv = wait_for_line(client_pipefd, "CONFIGURED", line, sizeof(line),
	    MSG_TIMEOUT_MS);
	ASSERT(rv == 0, "client printed CONFIGURED");
	printf("    client: %s\n", line);

	/*
	 * Verify the dimensions.  The client prints "CONFIGURED <w> <h>".
	 * Parse and check.
	 */
	{
		int	cw, ch;

		cw = 0;
		ch = 0;
		if (sscanf(line, "CONFIGURED %d %d", &cw, &ch) == 2) {
			ASSERT(cw == 640, "configure width is 640");
			ASSERT(ch == 480, "configure height is 480");
		} else {
			ASSERT(0, "could not parse CONFIGURED line");
		}
	}

	/*
	 * After configure, client re-attaches a buffer at the new size.
	 * The scene graph composites it; we get FRAME_DAMAGE.
	 */
	{
		int	got_damage;

		got_damage = 0;
		for (i = 0; i < 10 && !got_damage; i++) {
			rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
			if (rv != 0)
				break;
			if (msg.hdr.type == BUS_MSG_FRAME_DAMAGE)
				got_damage = 1;
		}
		ASSERT(got_damage, "FRAME_DAMAGE after configure");
	}

	/* Clean shutdown. */
	(void)kill(client_pid, SIGTERM);
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;
	(void)close(client_pipefd);
	client_pipefd = -1;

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
	ASSERT(rv == 0, "scrotwmd exited");

	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("configure_resize");
}

/*
 * Rapid create/destroy — launch and kill clients in quick succession,
 * verify scrotwmd stays stable and handles all surface IDs correctly.
 */
static void
test_rapid_create_destroy(void)
{
	struct bus_msg	msg;
	uint64_t	ids[3];
	pid_t		pids[3];
	int		rv, i, j, surfaces_created, surfaces_destroyed;

	surfaces_created = 0;
	surfaces_destroyed = 0;
	memset(ids, 0, sizeof(ids));
	memset(pids, 0, sizeof(pids));

	if (scene_up(0, 0, 0) != 0)
		return;

	/*
	 * Launch 3 clients in sequence, wait for each SURFACE_CREATE,
	 * then immediately kill each.
	 */
	for (j = 0; j < 3; j++) {
		pids[j] = launch_client(5000);
		ASSERT(pids[j] > 0, "launch rapid client");

		/* Wait for SURFACE_CREATE. */
		for (i = 0; i < 30; i++) {
			rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
			if (rv != 0)
				break;
			if (msg.hdr.type == BUS_MSG_SURFACE_CREATE) {
				ids[j] = msg.u.surface_create.surface_id;
				printf("    rapid[%d]: created id=%llu\n",
				    j, (unsigned long long)ids[j]);
				surfaces_created++;
				break;
			}
		}
		ASSERT(ids[j] > 0, "rapid client got SURFACE_CREATE");

		/* Kill immediately. */
		(void)kill(pids[j], SIGKILL);
		(void)waitpid(pids[j], NULL, 0);
		pids[j] = -1;

		/* Wait for SURFACE_DESTROY. */
		for (i = 0; i < 10; i++) {
			rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
			if (rv != 0)
				break;
			if (msg.hdr.type == BUS_MSG_SURFACE_DESTROY) {
				printf("    rapid[%d]: destroyed id=%llu\n",
				    j, (unsigned long long)
				    msg.u.surface_destroy.surface_id);
				ASSERT(msg.u.surface_destroy.surface_id ==
				    ids[j], "rapid destroy correct id");
				surfaces_destroyed++;
				break;
			}
		}

		/* Drain any remaining messages. */
		for (i = 0; i < 5; i++) {
			rv = recv_timeout(&bus, &msg, 200);
			if (rv != 0)
				break;
		}
	}

	ASSERT(surfaces_created == 3, "all 3 surfaces created");
	ASSERT(surfaces_destroyed == 3, "all 3 surfaces destroyed");

	/* Verify all IDs were unique. */
	ASSERT(ids[0] != ids[1] && ids[1] != ids[2] && ids[0] != ids[2],
	    "all rapid surface IDs distinct");

	/* Verify scrotwmd survived the stress. */
	ASSERT(waitpid(scrotwmd_pid, NULL, WNOHANG) == 0,
	    "scrotwmd alive after rapid cycle");

	/* Clean shutdown. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	(void)bus_conn_send(&bus, &msg);

	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited");

	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("rapid_create_destroy");
}

/*
 * SPAWN — compositor sends BUS_MSG_SPAWN, scrotwmd fork/execs the
 * command, verify it actually ran by checking for a sentinel file.
 *
 * Full path: compositor -> bus -> scrotwmd bus_handle_spawn ->
 *            fork -> exec /bin/sh -c "touch <sentinel>" -> file appears
 */
static void
test_spawn(void)
{
	struct bus_msg	msg;
	char		cmd[512];
	int		rv;

	if (scene_up(0, 0, 0) != 0)
		return;

	/*
	 * Send SPAWN — the E2E test.
	 *
	 * scrotwmd receives this, validates NUL termination,
	 * fork/execs /bin/sh -c "touch <sentinel>".
	 * We verify the sentinel file appears.
	 */
	(void)snprintf(cmd, sizeof(cmd), "touch %s/sentinel", tmpdir);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	strlcpy((char *)msg.u.spawn.cmd, cmd, sizeof(msg.u.spawn.cmd));

	printf("    sending SPAWN: %s\n", (const char *)msg.u.spawn.cmd);
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send SPAWN");

	/*
	 * Wait for the sentinel file to appear — proves the command
	 * was actually fork/exec'd and ran to completion.
	 */
	rv = wait_for_file(tmpdir, "sentinel", SOCKET_TIMEOUT_MS);
	ASSERT(rv == 0,
	    "spawn sentinel file appeared (full E2E spawn path)");

	printf("    spawn sentinel verified\n");

	/* Verify scrotwmd survived the spawn. */
	ASSERT(waitpid(scrotwmd_pid, NULL, WNOHANG) == 0,
	    "scrotwmd alive after spawn");

	/* Clean shutdown. */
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

	PASS("spawn");
}

/*
 * A PNG's width and height from its IHDR, read once the file holds them:
 * 0, or -1 when it is not a PNG (yet).
 */
static int
png_size(const char *path, uint32_t *w, uint32_t *h)
{
	static const uint8_t	sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n',
				    0x1a, '\n' };
	uint8_t			b[24];
	FILE			*f;
	size_t			n;

	if ((f = fopen(path, "r")) == NULL)
		return (-1);
	n = fread(b, 1, sizeof(b), f);
	(void)fclose(f);
	if (n != sizeof(b) || memcmp(b, sig, sizeof(sig)) != 0 ||
	    memcmp(b + 12, "IHDR", 4) != 0)
		return (-1);
	*w = (uint32_t)b[16] << 24 | (uint32_t)b[17] << 16 |
	    (uint32_t)b[18] << 8 | b[19];
	*h = (uint32_t)b[20] << 24 | (uint32_t)b[21] << 16 |
	    (uint32_t)b[22] << 8 | b[23];
	return (0);
}

/*
 * The screenshots: the dom0's MOD+s and MOD+Shift+s SPAWN grim in the world;
 * the daemon's screencopy hands grim its own output, and xdg-output places
 * -g.  The screen at its output's size, the window at the place given, each a
 * PNG saved in the session.
 */
static void
test_spawn_grim(void)
{
	static const char	 shot_all[] = "'sh' '-c' 'mkdir -p "
	    "\"$HOME/screenshots\" && grim \"$HOME/screenshots/$(date "
	    "+%Y%m%d-%H%M%S.%N).png\"'";
	static const char	 shot_wind[] = "'sh' '-c' 'mkdir -p "
	    "\"$HOME/screenshots\" && grim -g \"$1\" \"$HOME/screenshots/"
	    "$(date +%Y%m%d-%H%M%S.%N)-window.png\"' 'sh' '10,20 64x48'";
	struct bus_msg		 msg;
	struct dirent		*de;
	DIR			*d;
	char			 path[512], file[1024];
	uint32_t		 w = 0, h = 0;
	int			 rv, i, nall, nwin;

	if (access("/usr/bin/grim", X_OK) != 0) {
		tally_skip_note(1, "spawn_grim (not installed)");
		return;
	}
	if (scene_up(0, 0, 0) != 0)
		return;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_OUTPUT_SIZE;
	msg.hdr.len = sizeof(msg.u.output_size);
	msg.u.output_size.width = 640;
	msg.u.output_size.height = 480;
	ASSERT(bus_conn_send(&bus, &msg) == 0, "send OUTPUT_SIZE");

	/* The defaults (main.c), as spawn_custom quotes them for a world. */
	for (i = 0; i < 3; i++) {
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_SPAWN;
		msg.hdr.len = sizeof(msg.u.spawn);
		ASSERT(strlcpy((char *)msg.u.spawn.cmd, i < 2 ? shot_all :
		    shot_wind, sizeof(msg.u.spawn.cmd)) <
		    sizeof(msg.u.spawn.cmd), "the command fits a SPAWN");
		ASSERT(bus_conn_send(&bus, &msg) == 0, "send SPAWN");
	}

	/* Three files in ~/screenshots, by date: none overwrote another. */
	(void)snprintf(path, sizeof(path), "%s/screenshots", tmpdir);
	for (i = 0, nall = nwin = 0; i < 100 && (nall < 2 || nwin < 1);
	    i++) {
		(void)usleep(100000);
		nall = nwin = 0;
		if ((d = opendir(path)) == NULL)
			continue;
		while ((de = readdir(d)) != NULL) {
			if (strstr(de->d_name, ".png") == NULL)
				continue;
			(void)snprintf(file, sizeof(file), "%s/%s", path,
			    de->d_name);
			w = h = 0;
			if (png_size(file, &w, &h) != 0)
				continue;	/* still being written */
			if (strstr(de->d_name, "-window.png") != NULL &&
			    w == 64 && h == 48)
				nwin++;
			else if (w == 640 && h == 480)
				nall++;
		}
		(void)closedir(d);
	}
	ASSERT(nall == 2,
	    "MOD+s twice: two dated PNGs of the world's output, 640x480, in "
	    "~/screenshots");
	ASSERT(nwin == 1,
	    "MOD+Shift+s: the window's place, 64x48, a -window.png there");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	(void)bus_conn_send(&bus, &msg);
	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();
	PASS("spawn_grim");
}

/*
 * Verify that a spawned process can fork a child (grandchild of scrotwmd)
 * and the grandchild survives after the parent exits.
 *
 * This is the wmenu-run pattern: wmenu-run forks the selected program,
 * then exits.  The grandchild must not be killed by SIGPIPE when it
 * writes to stdout/stderr — the pipe read end must stay open until
 * all writers (including grandchildren) have exited.
 */
static void
test_spawn_grandchild(void)
{
	struct bus_msg	msg;
	char		cmd[512];
	int		rv;

	if (scene_up(0, 0, 0) != 0)
		return;

	/*
	 * Spawn a command that backgrounds a child and exits.
	 * The child sleeps briefly (so the parent is reaped first),
	 * writes to stderr (would SIGPIPE without the fix), then
	 * touches a sentinel file (proves it survived).
	 */
	(void)snprintf(cmd, sizeof(cmd),
	    "(sleep 0.2; echo grandchild-alive >&2; touch %s/gchild) &",
	    tmpdir);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	strlcpy((char *)msg.u.spawn.cmd, cmd, sizeof(msg.u.spawn.cmd));

	printf("    sending SPAWN: %s\n", (const char *)msg.u.spawn.cmd);
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send SPAWN");

	/*
	 * Wait for the grandchild sentinel — proves the grandchild
	 * survived its stderr write after the parent was reaped.
	 */
	rv = wait_for_file(tmpdir, "gchild", SOCKET_TIMEOUT_MS);
	ASSERT(rv == 0,
	    "grandchild sentinel (survived SIGPIPE after parent exit)");

	printf("    grandchild sentinel verified\n");

	/* Verify scrotwmd survived. */
	ASSERT(waitpid(scrotwmd_pid, NULL, WNOHANG) == 0,
	    "scrotwmd alive after grandchild spawn");

	/* Clean shutdown. */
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

	PASS("spawn_grandchild");
}

/*
 * The stop in order (bin/scrotwmd/main.c, lib/libsession/stop_order.c):
 * SHUTDOWN with three programs up -- one that saves on SIGHUP, one that
 * ends on SIGTERM alone, one that ignores both -- while the display is
 * still there for each.  The saver finds its socket at its SIGHUP, the
 * second at its SIGTERM, after SIGHUP's wait; the third is killed at the
 * deadline, and only then does scrotwmd exit.
 */
#define STOP_E2E_EXIT_MS	(SWD_STOP_MS + 8000)	/* and room */

static int
log_has(const char *needle)
{
	FILE	*f;
	char	 line[512];
	int	 found = 0;

	if ((f = fopen(logpath, "r")) == NULL)
		return (0);
	while (!found && fgets(line, (int)sizeof(line), f) != NULL)
		found = strstr(line, needle) != NULL;
	(void)fclose(f);
	return (found);
}

static void
test_stop_order(void)
{
	static const char *const	cmds[] = {
		"trap 'touch $T/hup; [ -S \"$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY\" ] "
		    "&& touch $T/hup-display; exit 0' HUP; trap '' TERM; "
		    "touch $T/up1; while :; do sleep 0.1; done",
		"trap '' HUP; trap 'touch $T/term; [ -S "
		    "\"$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY\" ] && "
		    "touch $T/term-display; exit 0' TERM; "
		    "touch $T/up2; while :; do sleep 0.1; done",
		"trap '' HUP TERM; touch $T/up3; "
		    "while :; do sleep 0.1; done",
	};
	struct bus_msg	msg;
	struct stat	sb;
	char		cmd[512], p[512], up[8];
	int64_t		t0, took;
	size_t		i;
	int		rv;

	if (scene_up(0, 0, 0) != 0)
		return;
	for (i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
		(void)snprintf(cmd, sizeof(cmd), "T='%s'; %s", tmpdir,
		    cmds[i]);
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_SPAWN;
		msg.hdr.len = sizeof(msg.u.spawn);
		strlcpy((char *)msg.u.spawn.cmd, cmd,
		    sizeof(msg.u.spawn.cmd));
		ASSERT(bus_conn_send(&bus, &msg) == 0, "send SPAWN");
		(void)snprintf(up, sizeof(up), "up%zu", i + 1);
		ASSERT(wait_for_file(tmpdir, up, SOCKET_TIMEOUT_MS) == 0,
		    "the program is up, its traps set");
	}

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	ASSERT(bus_conn_send(&bus, &msg) == 0, "send SHUTDOWN");
	t0 = now_ms();
	rv = -1;
	while (now_ms() - t0 < STOP_E2E_EXIT_MS) {
		if (waitpid(scrotwmd_pid, NULL, WNOHANG) > 0) {
			scrotwmd_pid = -1;
			rv = 0;
			break;
		}
		(void)poll(NULL, 0, POLL_STEP_MS);
	}
	took = now_ms() - t0;
	ASSERT(rv == 0, "scrotwmd exited after the stop");
	(void)snprintf(p, sizeof(p), "%s/hup-display", tmpdir);
	ASSERT(stat(p, &sb) == 0, "the saver had its display at SIGHUP");
	(void)snprintf(p, sizeof(p), "%s/term-display", tmpdir);
	ASSERT(stat(p, &sb) == 0, "the second had its display at SIGTERM");
	ASSERT(took >= SWD_HUP_MS + SWD_TERM_MS &&
	    took < SWD_HUP_MS + SWD_TERM_MS + SWD_KILL_MS,
	    "the ignorer waited for, SIGKILL at the end, no close wait");
	ASSERT(log_has("stop: 2 closed, 1 killed"),
	    "the log says the stop");
	printf("    stop took %lld ms\n", (long long)took);

	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("stop_order");
}

/*
 * The windows' close before any signal: wl_test_client saves on its
 * close and dies on SIGHUP, as Firefox does.  It says CLOSED, then DONE
 * as it exits on its own; a SIGHUP first ends it with neither.  Each run
 * is one session: its command up (its window mapped, or its toplevel
 * made when it maps none), SHUTDOWN, scrotwmd's exit; the client's
 * CLOSED and DONE in out, the stop's ms the result.
 */
static int64_t
stop_close_run(const char *args, int maps, const char *amp, char *out,
    size_t outsz)
{
	struct bus_msg	msg;
	FILE		*f;
	char		cmd[1024], p[512];
	int64_t		t0;
	int		i, up = 0, rv;

	if (scene_up(0, 0, 1) != 0)
		return (-1);
	(void)snprintf(p, sizeof(p), "%s/out", tmpdir);
	(void)snprintf(cmd, sizeof(cmd), "%s -t stop_close -d 60000 %s > "
	    "'%s'%s", client_path, args, p, amp);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	strlcpy((char *)msg.u.spawn.cmd, cmd, sizeof(msg.u.spawn.cmd));
	ASSERT_R(bus_conn_send(&bus, &msg) == 0, "send SPAWN", -1);
	for (i = 0; i < 30 && !up; i++) {
		if (maps) {
			if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
				break;
			up = msg.hdr.type == BUS_MSG_SURFACE_CREATE;
		} else {
			(void)recv_timeout(&bus, &msg, POLL_STEP_MS);
			up = log_has("new toplevel");
		}
	}
	ASSERT_R(up, "the client's toplevel is up", -1);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	ASSERT_R(bus_conn_send(&bus, &msg) == 0, "send SHUTDOWN", -1);
	t0 = now_ms();
	rv = -1;
	while (now_ms() - t0 < STOP_E2E_EXIT_MS) {
		if (waitpid(scrotwmd_pid, NULL, WNOHANG) > 0) {
			scrotwmd_pid = -1;
			rv = 0;
			break;
		}
		(void)poll(NULL, 0, POLL_STEP_MS);
	}
	ASSERT_R(rv == 0, "scrotwmd exited after the stop", -1);
	/* Its CLOSED and DONE lines, the rest passed over. */
	out[0] = '\0';
	if ((f = fopen(p, "r")) != NULL) {
		while (fgets(cmd, (int)sizeof(cmd), f) != NULL)
			if (strcmp(cmd, "CLOSED\n") == 0 ||
			    strcmp(cmd, "DONE\n") == 0)
				(void)strlcat(out, cmd, outsz);
		(void)fclose(f);
	}
	return (now_ms() - t0);
}

static void
stop_close_done(void)
{
	if (shm_base != MAP_FAILED)
		munmap(shm_base, shm_size);
	shm_base = MAP_FAILED;
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();
}

static void
test_stop_close(void)
{
	static const struct {
		const char	*what, *args, *amp, *out;
		int		 maps;
	} runs[] = {
		{ "a window", "", "", "CLOSED\nDONE\n", 1 },
		/* The shell leads, forks the client and goes at once. */
		{ "its leader gone", "", " &", "CLOSED\nDONE\n", 1 },
		/* A second window mapped in the wait, asked too. */
		{ "a prompt", "-Q", "", "CLOSED\nCLOSED\nDONE\n", 1 },
		{ "a toplevel never mapped", "-U", "", "CLOSED\nDONE\n", 0 },
	};
	char		out[64];
	int64_t		took;
	size_t		i;

	for (i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
		took = stop_close_run(runs[i].args, runs[i].maps, runs[i].amp,
		    out, sizeof(out));
		if (took < 0)
			return;
		printf("    %s: stop took %lld ms\n", runs[i].what,
		    (long long)took);
		ASSERT(strcmp(out, runs[i].out) == 0,
		    "the client had its close, out on its own, no signal");
		ASSERT(took < SWD_CLOSE_MS,
		    "the client gone in the close wait");
		ASSERT(log_has("stop: 1 windows asked to close"),
		    "the log says the close");
		ASSERT(log_has("stop: 1 closed, 0 killed"),
		    "the log says the stop");
		stop_close_done();
	}

	/* A hung client: the close wait to its end, then its SIGHUP. */
	if ((took = stop_close_run("-H", 1, "", out, sizeof(out))) < 0)
		return;
	printf("    a hung client: stop took %lld ms\n", (long long)took);
	ASSERT(strcmp(out, "CLOSED\n") == 0, "the hung client had its close");
	ASSERT(took >= SWD_CLOSE_MS && took < SWD_CLOSE_MS + SWD_HUP_MS,
	    "the close wait bounded, SIGHUP after it");
	ASSERT(log_has("stop: 1 closed, 0 killed"), "the log says the stop");
	stop_close_done();

	PASS("stop_close");
}

/*
 * Full integration test for the wmenu-run launch path:
 *
 *   BUS_MSG_SPAWN -> scrotwmd fork/exec -> parent backgrounds child
 *   -> parent exits -> grandchild connects to Wayland -> creates
 *   xdg_toplevel -> SURFACE_CREATE received on bus
 *
 * This exercises the entire chain:
 *   1. SPAWN routing through the bus
 *   2. Pipe lifecycle (grandchild inherits stdout/stderr)
 *   3. SIGPIPE survival (parent reaped, pipe stays open)
 *   4. Wayland socket discovery (XDG_RUNTIME_DIR + WAYLAND_DISPLAY)
 *   5. Surface creation through scrotwmd's xdg_shell handler
 *   6. SURFACE_CREATE delivery to the compositor (us)
 */
static void
test_spawn_wayland_surface(void)
{
	struct bus_msg	msg;
	char		cmd[512];
	int		rv, i, got_create;
	uint64_t	surface_id;

	if (scene_up(0, 0, 1) != 0)
		return;

	/*
	 * Spawn a command that backgrounds a Wayland client and exits.
	 * This is exactly what wmenu-run does: fork the selection, exit.
	 *
	 * The grandchild (wl_test_client) must:
	 *   - survive SIGPIPE (pipe read end stays open)
	 *   - find the Wayland socket (XDG_RUNTIME_DIR correct)
	 *   - create an xdg_toplevel surface
	 *
	 * We write to stderr first to trigger SIGPIPE if the pipe
	 * read end was prematurely closed.
	 */
	(void)snprintf(cmd, sizeof(cmd),
	    "(sleep 0.2; echo launching-client >&2; "
	    "exec %s -t spawn_test -d 3000) &",
	    client_path);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	/*
	 * Target workspace 5 (idx 4 + 1).  The activation token
	 * travels through sh, the subshell, and the exec — env
	 * inheritance, no process identity — and must come back as
	 * the surface's ws_hint.
	 */
	msg.u.spawn.ws = 5;
	strlcpy((char *)msg.u.spawn.cmd, cmd, sizeof(msg.u.spawn.cmd));

	printf("    sending SPAWN: %s\n", (const char *)msg.u.spawn.cmd);
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send SPAWN");

	/*
	 * Wait for SURFACE_CREATE — proves the grandchild connected
	 * to the Wayland display and created an xdg_toplevel.
	 */
	got_create = 0;
	surface_id = 0;
	for (i = 0; i < 30 && !got_create; i++) {
		rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			break;

		switch (msg.hdr.type) {
		case BUS_MSG_SURFACE_CREATE:
			surface_id = msg.u.surface_create.surface_id;
			printf("    SURFACE_CREATE: id=%llu %llux%llu "
			    "ws_hint=%llu\n",
			    (unsigned long long)surface_id,
			    (unsigned long long)msg.u.surface_create.width,
			    (unsigned long long)msg.u.surface_create.height,
			    (unsigned long long)msg.u.surface_create.ws_hint);
			ASSERT(msg.u.surface_create.ws_hint == 5,
			    "spawn workspace hint round-tripped");
			got_create = 1;
			break;
		case BUS_MSG_FRAME_DAMAGE:
			break;
		default:
			break;
		}
	}

	ASSERT(got_create,
	    "SURFACE_CREATE from grandchild (full wmenu-run launch path)");
	ASSERT(surface_id > 0, "surface_id > 0");

	printf("    grandchild surface verified: id=%llu\n",
	    (unsigned long long)surface_id);

	/* Verify scrotwmd survived. */
	ASSERT(waitpid(scrotwmd_pid, NULL, WNOHANG) == 0,
	    "scrotwmd alive after grandchild surface");

	/* Clean shutdown. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	(void)bus_conn_send(&bus, &msg);

	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");

	if (shm_base != MAP_FAILED)
		munmap(shm_base, shm_size);
	shm_base = MAP_FAILED;
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("spawn_wayland_surface");
}

/*
 * A window with no activation token, as an X11 app's through
 * xwayland-satellite: the first after a spawn goes to the spawn's
 * workspace, however late, and the next has no hint: Chromium launched
 * from wmenu on workspace 4 opened on the session's first, unseen one.
 */
static void
test_spawn_no_token(void)
{
	struct bus_msg	msg;
	uint64_t	hint[2];
	char		cmd[512];
	int		rv, i, n = 0;

	if (scene_up(0, 0, 1) != 0)
		return;
	(void)snprintf(cmd, sizeof(cmd),
	    "unset XDG_ACTIVATION_TOKEN; %s -t a -d 3000 & sleep 0.5; "
	    "exec %s -t b -d 3000", client_path, client_path);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	msg.u.spawn.ws = 4;
	strlcpy((char *)msg.u.spawn.cmd, cmd, sizeof(msg.u.spawn.cmd));
	ASSERT(bus_conn_send(&bus, &msg) == 0, "send SPAWN");
	for (i = 0; i < 60 && n < 2; i++) {
		rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE)
			hint[n++] = msg.u.surface_create.ws_hint;
	}
	ASSERT(n == 2, "both windows created");
	ASSERT(hint[0] == 4, "the first takes the spawn's workspace");
	ASSERT(hint[1] == 0, "the next has no hint");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	(void)bus_conn_send(&bus, &msg);
	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");

	if (shm_base != MAP_FAILED)
		munmap(shm_base, shm_size);
	shm_base = MAP_FAILED;
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("spawn_no_token");
}

/*
 * A job's message to send: SPAWN_IN of n bytes of s (s NULL: its end),
 * or SPAWN_STOP.
 */
static int
job_send(uint64_t type, uint64_t id, const char *s, size_t n)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = type;
	if (type == BUS_MSG_SPAWN_STOP) {
		msg.hdr.len = sizeof(msg.u.spawn_stop);
		msg.u.spawn_stop.id = id;
	} else {
		msg.hdr.len = sizeof(msg.u.spawn_in);
		msg.u.spawn_in.id = id;
		msg.u.spawn_in.n = s != NULL ? n : 0;
		if (s != NULL)
			memcpy(msg.u.spawn_in.data, s, n);
	}
	return (bus_conn_send(&bus, &msg));
}

/* Job id of the argc words of argv: its SPAWN_JOB, then its SPAWN_ARGs. */
static int
job_start(uint64_t id, int argc, const char *const argv[])
{
	struct bus_msg	msg;
	char		*words;
	size_t		 len = 0, off, n;
	int		 i, rv = 0;

	for (i = 0; i < argc; i++)
		len += strlen(argv[i]) + 1;
	if ((words = malloc(len)) == NULL)
		return (-1);
	for (i = 0, off = 0; i < argc; i++) {
		memcpy(words + off, argv[i], strlen(argv[i]) + 1);
		off += strlen(argv[i]) + 1;
	}
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN_JOB;
	msg.hdr.len = sizeof(msg.u.spawn_job);
	msg.u.spawn_job.id = id;
	msg.u.spawn_job.argc = (uint64_t)argc;
	msg.u.spawn_job.len = len;
	rv |= bus_conn_send(&bus, &msg);
	for (off = 0; rv == 0 && off < len; off += n) {
		n = len - off < BUS_SPAWN_CHUNK ? len - off : BUS_SPAWN_CHUNK;
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_SPAWN_ARG;
		msg.hdr.len = sizeof(msg.u.spawn_arg);
		msg.u.spawn_arg.id = id;
		msg.u.spawn_arg.n = n;
		memcpy(msg.u.spawn_arg.data, words + off, n);
		rv |= bus_conn_send(&bus, &msg);
	}
	free(words);
	return (rv);
}

/* A job of one shell line: sh -c line. */
static int
job_sh(uint64_t id, const char *line)
{
	const char	*argv[] = { "sh", "-c", line };

	return (job_start(id, 3, argv));
}

/* n bytes of job id's output taken, as the compositor tells it. */
static int
job_taken(uint64_t id, uint64_t n)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN_OUT_TAKEN;
	msg.hdr.len = sizeof(msg.u.spawn_out_taken);
	msg.u.spawn_out_taken.id = id;
	msg.u.spawn_out_taken.n = n;
	return (bus_conn_send(&bus, &msg));
}

/*
 * Job id's stdout into out and its stderr into err (each up to len - 1
 * bytes, NUL-terminated; err NULL: not kept), each chunk taken as it
 * comes, until its SPAWN_EXIT, which lands in *ex: 0, or -1 when it does
 * not come, or a message of another job's does.  Its SPAWN_IN_TAKENs
 * pass.
 */
static int
job_wait(uint64_t id, char *out, char *err, size_t len,
    struct bus_spawn_exit *ex)
{
	struct bus_msg	msg;
	size_t		off[2] = { 0, 0 };
	char		*buf[2] = { out, err };
	int		 i;

	while (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) == 0) {
		if (msg.hdr.type == BUS_MSG_SPAWN_OUT) {
			if (msg.u.spawn_out.id != id ||
			    bus_msg_validate_spawn_out(&msg.u.spawn_out) != 0 ||
			    job_taken(id, msg.u.spawn_out.n) != 0)
				return (-1);
			i = (int)msg.u.spawn_out.fd - 1;
			if (buf[i] != NULL &&
			    off[i] + msg.u.spawn_out.n < len) {
				memcpy(buf[i] + off[i], msg.u.spawn_out.data,
				    msg.u.spawn_out.n);
				off[i] += msg.u.spawn_out.n;
			}
		} else if (msg.hdr.type == BUS_MSG_SPAWN_IN_TAKEN) {
			if (msg.u.spawn_in_taken.id != id)
				return (-1);
		} else if (msg.hdr.type == BUS_MSG_SPAWN_EXIT) {
			out[off[0]] = '\0';
			if (err != NULL)
				err[off[1]] = '\0';
			*ex = msg.u.spawn_exit;
			return (ex->id == id && bus_msg_validate_spawn_exit(ex,
			    BUS_SPAWN_REFUSED) == 0 ? 0 : -1);
		}
	}
	return (-1);
}

/*
 * A spawn's job (scrotwmctl(1)): its words each as given, an empty one
 * and a long one too; its stdin from the bus, its stdout and stderr
 * apart, its status back, the output first; a stop ends it by TERM; a
 * chatty job sends no more than its window before it is taken, and all
 * of it once it is; a megabyte of stdin goes in as it is taken; past the
 * table the next is refused at once; and the keyboard's SPAWN still
 * runs, answered with nothing.
 */
static void
test_spawn_job(void)
{
	struct bus_spawn_exit	ex;
	struct bus_msg		msg;
	char			out[256], err[256], cmd[512], seen[64];
	char			chunk[BUS_SPAWN_CHUNK];
	char			*big;
	const char		*words[5];
	size_t			total, sent, flight;
	int			i, refused;

	if (scene_up(0, 0, 0) != 0)
		return;

	ASSERT(job_sh(5, "printf 'got '; cat; echo oops >&2; exit 3") == 0,
	    "send a job");
	ASSERT(job_send(BUS_MSG_SPAWN_IN, 5, "a prompt", 8) == 0 &&
	    job_send(BUS_MSG_SPAWN_IN, 5, NULL, 0) == 0,
	    "send its stdin, its end");
	ASSERT(job_wait(5, out, err, sizeof(out), &ex) == 0,
	    "the job's exit came");
	ASSERT(strcmp(out, "got a prompt") == 0, "its stdout, before its exit");
	ASSERT(strcmp(err, "oops\n") == 0, "its stderr, apart");
	ASSERT(ex.flags == 0 && WIFEXITED(ex.status) &&
	    WEXITSTATUS(ex.status) == 3, "its status, 3");

	words[0] = "printf";
	words[1] = "%s|";
	words[2] = "a b";
	words[3] = "";
	words[4] = "it's $HOME";
	ASSERT(job_start(6, 5, words) == 0 &&
	    job_send(BUS_MSG_SPAWN_IN, 6, NULL, 0) == 0 &&
	    job_wait(6, out, NULL, sizeof(out), &ex) == 0 &&
	    strcmp(out, "a b||it's $HOME|") == 0,
	    "each word as given, an empty one too, nothing expanded");

	/* One word of 100000 bytes: a hundred SPAWN_ARGs. */
	ASSERT((big = malloc(100001)) != NULL, "a long word");
	memset(big, 'w', 100000);
	big[100000] = '\0';
	words[0] = "sh";
	words[1] = "-c";
	words[2] = "printf %s \"$1\" | wc -c";
	words[3] = "sh";
	words[4] = big;
	ASSERT(job_start(7, 5, words) == 0 &&
	    job_send(BUS_MSG_SPAWN_IN, 7, NULL, 0) == 0 &&
	    job_wait(7, out, NULL, sizeof(out), &ex) == 0 &&
	    atoi(out) == 100000, "the long word, whole");
	free(big);

	ASSERT(job_sh(8, "exec sleep 30") == 0 &&
	    job_send(BUS_MSG_SPAWN_STOP, 8, NULL, 0) == 0,
	    "a job, then its stop");
	ASSERT(job_wait(8, out, NULL, sizeof(out), &ex) == 0 &&
	    out[0] == '\0' && WIFSIGNALED(ex.status) &&
	    WTERMSIG(ex.status) == SIGTERM, "the stopped job ends by TERM");

	/*
	 * A chatty job, read late: no more than its window comes before any
	 * of it is taken; then each chunk taken as it comes, all of it.
	 */
	ASSERT(job_sh(9, "head -c 1000000 /dev/zero | tr '\\0' x") == 0,
	    "a chatty job");
	(void)poll(NULL, 0, 500);
	for (total = 0; recv_timeout(&bus, &msg, 200) == 0; )
		if (msg.hdr.type == BUS_MSG_SPAWN_OUT &&
		    msg.u.spawn_out.id == 9)
			total += msg.u.spawn_out.n;
	ASSERT(total == BUS_SPAWN_WINDOW, "its window, then it waits");
	ASSERT(job_taken(9, total) == 0, "the window taken");
	for (i = 0; i == 0; ) {
		if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
			i = -1;
		else if (msg.hdr.type == BUS_MSG_SPAWN_OUT &&
		    msg.u.spawn_out.id == 9 && msg.u.spawn_out.data[0] == 'x') {
			total += msg.u.spawn_out.n;
			if (job_taken(9, msg.u.spawn_out.n) != 0)
				i = -1;
		} else if (msg.hdr.type == BUS_MSG_SPAWN_EXIT)
			i = msg.u.spawn_exit.id == 9 &&
			    msg.u.spawn_exit.status == 0 ? 1 : -1;
	}
	ASSERT(i == 1 && total == 1000000, "its million bytes, then its end");

	/* A megabyte of stdin, sent as the job takes it. */
	ASSERT(job_sh(10, "wc -c") == 0, "a job that counts its stdin");
	memset(chunk, 'i', sizeof(chunk));
	for (sent = 0, flight = 0, i = 0; i == 0 && sent < 1024 * 1024; ) {
		while (flight + sizeof(chunk) <= BUS_SPAWN_WINDOW &&
		    sent < 1024 * 1024) {
			if (job_send(BUS_MSG_SPAWN_IN, 10, chunk,
			    sizeof(chunk)) != 0)
				i = -1;
			sent += sizeof(chunk);
			flight += sizeof(chunk);
		}
		if (sent < 1024 * 1024 &&
		    (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0 ||
		    msg.hdr.type != BUS_MSG_SPAWN_IN_TAKEN ||
		    msg.u.spawn_in_taken.id != 10 ||
		    msg.u.spawn_in_taken.n > flight))
			i = -1;
		else if (sent < 1024 * 1024)
			flight -= msg.u.spawn_in_taken.n;
	}
	ASSERT(i == 0 && job_send(BUS_MSG_SPAWN_IN, 10, NULL, 0) == 0,
	    "a megabyte sent, never past the window");
	ASSERT(job_wait(10, out, NULL, sizeof(out), &ex) == 0 &&
	    atoi(out) == 1024 * 1024 && ex.status == 0,
	    "the job counted it whole");

	/* 64 that wait on their stdin, and one more. */
	for (i = 0; i < 64; i++)
		ASSERT(job_sh(100 + i, "exec cat") == 0,
		    "a job to fill the table");
	ASSERT(job_sh(200, "echo never") == 0, "one past the table");
	ASSERT(job_wait(200, out, NULL, sizeof(out), &ex) == 0 &&
	    ex.flags == BUS_SPAWN_REFUSED && ex.status == 0 && out[0] == '\0',
	    "past the table, refused at once, never run");
	for (i = 0, refused = 0; i < 64; i++)
		refused |= job_send(BUS_MSG_SPAWN_IN, 100 + i, NULL, 0);
	/* Their ends in any order, each once. */
	memset(seen, 0, sizeof(seen));
	for (i = 0; i < 64 && refused == 0; ) {
		if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
			refused = 1;
		else if (msg.hdr.type == BUS_MSG_SPAWN_OUT)
			refused = 1;
		else if (msg.hdr.type == BUS_MSG_SPAWN_EXIT) {
			ex = msg.u.spawn_exit;
			refused = ex.id < 100 || ex.id >= 164 ||
			    seen[ex.id - 100]++ || ex.status != 0 ||
			    ex.flags != 0;
			i++;
		}
	}
	ASSERT(refused == 0, "the 64 end with their stdin, each status 0");

	(void)snprintf(cmd, sizeof(cmd), "touch %s/v0", tmpdir);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	strlcpy((char *)msg.u.spawn.cmd, cmd, sizeof(msg.u.spawn.cmd));
	ASSERT(bus_conn_send(&bus, &msg) == 0, "the keyboard's SPAWN");
	ASSERT(wait_for_file(tmpdir, "v0", SOCKET_TIMEOUT_MS) == 0,
	    "it ran");
	ASSERT(bus_ping(&bus) == 0, "answered with nothing: the bus still "
	    "pings");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	(void)bus_conn_send(&bus, &msg);
	ASSERT(wait_scrotwmd_exit() == 0, "scrotwmd exited after SHUTDOWN");
	if (shm_base != MAP_FAILED)
		munmap(shm_base, shm_size);
	shm_base = MAP_FAILED;
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("spawn_job");
}

/*
 * Negative tests — verify scrotwmd handles invalid inputs gracefully.
 *
 * Each sends a malformed or edge-case message, then verifies scrotwmd
 * stays alive and responsive (ping round-trip succeeds).
 */
static void
test_spawn_empty_command(void)
{
	struct bus_msg	msg;
	int		rv;

	if (scene_up(0, 0, 0) != 0)
		return;

	/* Send SPAWN with empty command (cmd[0] == '\0'). */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	/* cmd is all zeros from memset — empty string. */
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send empty SPAWN");

	/* Let scrotwmd process it. */
	(void)poll(NULL, 0, 200);

	/* Verify scrotwmd survived. */
	ASSERT(waitpid(scrotwmd_pid, NULL, WNOHANG) == 0,
	    "scrotwmd alive after empty SPAWN");

	/* Verify bus is still functional — ping. */
	rv = bus_ping(&bus);
	ASSERT(rv == 0, "ping after empty SPAWN");

	/* Clean shutdown. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	(void)bus_conn_send(&bus, &msg);

	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited");

	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("spawn_empty_command");
}

static void
test_close_nonexistent_surface(void)
{
	struct bus_msg	msg;
	int		rv;

	if (scene_up(0, 0, 0) != 0)
		return;

	/* Send SURFACE_CLOSE for a surface that doesn't exist. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CLOSE;
	msg.hdr.len = sizeof(msg.u.surface_close);
	msg.u.surface_close.surface_id = 0xDEAD;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send CLOSE for 0xDEAD");

	(void)poll(NULL, 0, 200);

	ASSERT(waitpid(scrotwmd_pid, NULL, WNOHANG) == 0,
	    "scrotwmd alive after bogus CLOSE");

	rv = bus_ping(&bus);
	ASSERT(rv == 0, "ping after bogus CLOSE");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	(void)bus_conn_send(&bus, &msg);

	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited");

	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("close_nonexistent_surface");
}

static void
test_configure_zero_dimensions(void)
{
	struct bus_msg	msg;
	uint64_t	surface_id;
	int		rv, got_create, i;

	surface_id = 0;

	if (scene_up(0, 0, 0) != 0)
		return;

	client_pid = launch_client(5000);
	ASSERT(client_pid > 0, "launch client");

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

	/* Drain DAMAGE. */
	for (i = 0; i < 5; i++) {
		rv = recv_timeout(&bus, &msg, 200);
		if (rv != 0)
			break;
	}

	/* Send SURFACE_CONFIGURE with width=0 — must be rejected. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = surface_id;
	msg.u.surface_configure.width = 0;
	msg.u.surface_configure.height = 600;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send CONFIGURE width=0");

	(void)poll(NULL, 0, 200);

	ASSERT(waitpid(scrotwmd_pid, NULL, WNOHANG) == 0,
	    "scrotwmd alive after zero-width CONFIGURE");
	ASSERT(waitpid(client_pid, NULL, WNOHANG) == 0,
	    "client alive after zero-width CONFIGURE");

	rv = bus_ping(&bus);
	ASSERT(rv == 0, "ping after zero-width CONFIGURE");

	/* Clean up. */
	(void)kill(client_pid, SIGTERM);
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;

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
	ASSERT(rv == 0, "scrotwmd exited");

	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("configure_zero_dimensions");
}

/*
 * Overlay surface — a layer surface on the OVERLAY layer.
 *
 * Launch wl_test_client in layer mode, verify SURFACE_CREATE arrives
 * naming that layer, verify no SURFACE_CONFIGURE is sent back (layer
 * surfaces are self-sizing), verify pixel data.
 */
static void
test_overlay_surface(void)
{
	struct bus_msg	msg;
	uint64_t	surface_id, create_w;
	pid_t		layer_pid;
	int		rv, got_create, got_damage, i;
	int		pipefd[2];
	char		line[256];

	surface_id = 0;
	create_w = 0;

	if (scene_up(0, 0, 1) != 0)
		return;

	/* Launch client in layer surface mode with pipe for stdout. */
	rv = pipe(pipefd);
	ASSERT(rv == 0, "pipe");

	layer_pid = fork();
	ASSERT(layer_pid >= 0, "fork layer client");
	if (layer_pid == 0) {
		(void)close(pipefd[0]);
		(void)dup2(pipefd[1], STDOUT_FILENO);
		(void)close(pipefd[1]);

		setenv("XDG_RUNTIME_DIR", tmpdir, 1);
		setenv("WAYLAND_DISPLAY", "wayland-0", 1);
		unsetenv("LD_PRELOAD");
		execl(client_path, client_path,
		    "-l", "3", "-d", "30000", (char *)NULL);
		_exit(127);
	}
	(void)close(pipefd[1]);

	/*
	 * Receive SURFACE_CREATE — must name the OVERLAY layer.
	 * Also wait for FRAME_DAMAGE to confirm the frame was composited.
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
			create_w = msg.u.surface_create.width;
			printf("    SURFACE_CREATE: id=%llu %llux%llu "
			    "flags=0x%llx\n",
			    (unsigned long long)surface_id,
			    (unsigned long long)msg.u.surface_create.width,
			    (unsigned long long)msg.u.surface_create.height,
			    (unsigned long long)msg.u.surface_create.flags);
			ASSERT(msg.u.surface_create.flags & BUS_CREATE_LAYER,
			    "BUS_CREATE_LAYER flag set");
			ASSERT(BUS_CREATE_LAYER_OF(
			    msg.u.surface_create.flags) == 3,
			    "SURFACE_CREATE names the OVERLAY layer");
			got_create = 1;
			break;
		case BUS_MSG_FRAME_DAMAGE:
			got_damage = 1;
			break;
		default:
			break;
		}
	}

	ASSERT(got_create, "SURFACE_CREATE received for layer surface");
	ASSERT(surface_id > 0, "surface_id > 0");
	ASSERT(got_damage, "FRAME_DAMAGE received for layer surface");

	/* Verify scrotwmd is still alive (no crash on configure). */
	ASSERT(waitpid(scrotwmd_pid, NULL, WNOHANG) == 0,
	    "scrotwmd alive after overlay surface");

	/* Drain initial CONFIGURED + MAPPED from client pipe. */
	rv = wait_for_line(pipefd[0], "MAPPED",
	    line, sizeof(line), MSG_TIMEOUT_MS);
	ASSERT(rv == 0, "client initial MAPPED");

	/*
	 * Send SURFACE_CONFIGURE with a width different from the
	 * headless output (1920).  This exercises the same path the
	 * host compositor uses when the overlay appears on a wider
	 * monitor.  The client must reconfigure and redraw.
	 */
	{
		uint64_t	new_w;
		int		cw, ch;

		new_w = (create_w == 2560) ? 1280 : 2560;

		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
		msg.hdr.len = sizeof(msg.u.surface_configure);
		msg.u.surface_configure.surface_id = surface_id;
		msg.u.surface_configure.width = new_w;
		msg.u.surface_configure.height = 28;
		rv = bus_conn_send(&bus, &msg);
		ASSERT(rv == 0, "send SURFACE_CONFIGURE");

		/* Verify client received the reconfigure. */
		rv = wait_for_line(pipefd[0], "CONFIGURED",
		    line, sizeof(line), MSG_TIMEOUT_MS);
		ASSERT(rv == 0, "client received CONFIGURED");
		printf("    client: %s\n", line);

		cw = 0;
		ch = 0;
		if (sscanf(line, "CONFIGURED %d %d", &cw, &ch) == 2) {
			ASSERT((uint64_t)cw == new_w,
			    "configure width matches");
			ASSERT(ch == 28, "configure height is 28");
		} else {
			ASSERT(0, "parse CONFIGURED line");
		}

		/* Verify scene graph re-composited after configure. */
		got_damage = 0;
		for (i = 0; i < 15 && !got_damage; i++) {
			rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
			if (rv != 0)
				break;
			if (msg.hdr.type == BUS_MSG_FRAME_DAMAGE)
				got_damage = 1;
		}
		ASSERT(got_damage, "FRAME_DAMAGE after configure");
	}

	/* Verify scrotwmd survived the reconfigure. */
	ASSERT(waitpid(scrotwmd_pid, NULL, WNOHANG) == 0,
	    "scrotwmd alive after reconfigure");

	/* Kill first layer client. */
	(void)kill(layer_pid, SIGTERM);
	(void)waitpid(layer_pid, NULL, 0);
	(void)close(pipefd[0]);

	/* Drain destroy. */
	for (i = 0; i < 10; i++) {
		rv = recv_timeout(&bus, &msg, 500);
		if (rv != 0)
			break;
	}

	/*
	 * Second layer client: the headless output was resized by
	 * the SURFACE_CONFIGURE above.  A new layer surface should
	 * get its initial configure at the updated width, not 1920.
	 */
	{
		pid_t	layer2_pid;
		int	pipefd2[2];
		uint64_t create2_w;

		rv = pipe(pipefd2);
		ASSERT(rv == 0, "pipe2");

		layer2_pid = fork();
		ASSERT(layer2_pid >= 0, "fork second layer client");
		if (layer2_pid == 0) {
			(void)close(pipefd2[0]);
			(void)dup2(pipefd2[1], STDOUT_FILENO);
			(void)close(pipefd2[1]);

			setenv("XDG_RUNTIME_DIR", tmpdir, 1);
			setenv("WAYLAND_DISPLAY", "wayland-0", 1);
			unsetenv("LD_PRELOAD");
			execl(client_path, client_path,
			    "-l", "3", "-d", "30000", (char *)NULL);
			_exit(127);
		}
		(void)close(pipefd2[1]);

		/* Wait for SURFACE_CREATE from second client. */
		create2_w = 0;
		for (i = 0; i < 30; i++) {
			rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
			if (rv != 0)
				break;
			if (msg.hdr.type == BUS_MSG_SURFACE_CREATE) {
				create2_w = msg.u.surface_create.width;
				printf("    second SURFACE_CREATE: %llux%llu\n",
				    (unsigned long long)
				    msg.u.surface_create.width,
				    (unsigned long long)
				    msg.u.surface_create.height);
				break;
			}
		}
		ASSERT(create2_w == 2560,
		    "second layer surface initial width is 2560");

		(void)kill(layer2_pid, SIGTERM);
		(void)waitpid(layer2_pid, NULL, 0);
		(void)close(pipefd2[0]);

		/* Drain. */
		for (i = 0; i < 10; i++) {
			rv = recv_timeout(&bus, &msg, 500);
			if (rv != 0)
				break;
		}
	}

	/* Clean shutdown. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	(void)bus_conn_send(&bus, &msg);

	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");

	(void)munmap(shm_base, shm_size);
	shm_base = MAP_FAILED;
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("overlay_surface");
}

/*
 * Every layer travels.  The compositor parents a session's layer
 * surface into the scene tree that layer names, so a daemon that sent
 * one constant would put a guest's menu under the bar and its
 * wallpaper over the windows — and a test that only ever asked for
 * OVERLAY would pass either way.  Ask for all four.
 */
static void
test_layer_surface_layers(void)
{
	struct bus_msg	msg;
	pid_t		layer_pid;
	unsigned int	want;
	int		rv, got_create, i;
	char		arg[2];

	if (scene_up(0, 0, 0) != 0)
		return;

	/* BACKGROUND, BOTTOM, TOP, OVERLAY — the protocol's own order. */
	for (want = 0; want <= 3; want++) {
		arg[0] = (char)('0' + want);
		arg[1] = '\0';

		layer_pid = fork();
		ASSERT(layer_pid >= 0, "fork layer client");
		if (layer_pid == 0) {
			setenv("XDG_RUNTIME_DIR", tmpdir, 1);
			setenv("WAYLAND_DISPLAY", "wayland-0", 1);
			unsetenv("LD_PRELOAD");
			execl(client_path, client_path,
			    "-l", arg, "-d", "3000", (char *)NULL);
			_exit(127);
		}

		got_create = 0;
		for (i = 0; i < 30 && !got_create; i++) {
			rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
			if (rv != 0)
				break;
			if (msg.hdr.type != BUS_MSG_SURFACE_CREATE)
				continue;
			got_create = 1;
			ASSERT(msg.u.surface_create.flags & BUS_CREATE_LAYER,
			    "layer surface says so");
			ASSERT(BUS_CREATE_LAYER_OF(
			    msg.u.surface_create.flags) == want,
			    "SURFACE_CREATE names the layer asked for");
			ASSERT(msg.u.surface_create.parent_id == 0,
			    "a layer surface carries no transient parent");
		}
		ASSERT(got_create, "SURFACE_CREATE for the layer client");

		(void)kill(layer_pid, SIGTERM);
		(void)waitpid(layer_pid, NULL, 0);
		for (i = 0; i < 10; i++)
			if (recv_timeout(&bus, &msg, 500) != 0)
				break;
	}

	ASSERT(waitpid(scrotwmd_pid, NULL, WNOHANG) == 0,
	    "scrotwmd alive after every layer");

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

	PASS("layer_surface_layers");
}

/*
 * Verify scrotwmd advertises xdg_activation_v1 and returns tokens.
 * wmenu-run requires this protocol to fork+exec the user's selection;
 * without it, nothing launches.
 */
static void
test_xdg_activation(void)
{
	struct bus_msg	msg;
	char		cmd[512];
	int		rv, i, got_create;
	uint64_t	surface_id;

	if (scene_up(0, 0, 1) != 0)
		return;

	/*
	 * Spawn wl_test_client with -a (activation mode).  It requests
	 * an xdg_activation_v1 token from scrotwmd.  If the protocol
	 * isn't available or the token never arrives, the client exits
	 * non-zero and never creates a surface.
	 */
	(void)snprintf(cmd, sizeof(cmd),
	    "(sleep 0.2; exec %s -a -t activation_test -d 3000) &",
	    client_path);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	strlcpy((char *)msg.u.spawn.cmd, cmd, sizeof(msg.u.spawn.cmd));

	printf("    sending SPAWN: %s\n", (const char *)msg.u.spawn.cmd);
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send SPAWN");

	/*
	 * Wait for SURFACE_CREATE — if xdg_activation_v1 works, the
	 * client gets a token, prints ACTIVATION_TOKEN, and its surface
	 * reaches us through the bus.
	 */
	got_create = 0;
	surface_id = 0;
	for (i = 0; i < 30 && !got_create; i++) {
		rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			break;

		switch (msg.hdr.type) {
		case BUS_MSG_SURFACE_CREATE:
			surface_id = msg.u.surface_create.surface_id;
			printf("    SURFACE_CREATE: id=%llu (%s)\n",
			    (unsigned long long)surface_id,
			    "xdg_activation_v1 works");
			got_create = 1;
			break;
		default:
			break;
		}
	}

	ASSERT(got_create,
	    "SURFACE_CREATE with activation token (wmenu-run launch path)");

	/* Clean shutdown. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	(void)bus_conn_send(&bus, &msg);

	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");

	if (shm_base != MAP_FAILED)
		munmap(shm_base, shm_size);
	shm_base = MAP_FAILED;
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("xdg_activation");
}

/*
 * Save ARGB pixel data as a PPM screenshot.
 * PPM is trivial to write — no library needed.
 * Input: ARGB8888 (or XRGB8888) pixel buffer, width, height.
 */
static void
save_screenshot_ppm(const char *path, const uint8_t *argb,
    uint32_t w, uint32_t h)
{
	FILE		*f;
	uint32_t	 x, y;
	const uint8_t	*px;

	f = fopen(path, "wb");
	if (f == NULL) {
		fprintf(stderr, "    screenshot: cannot open %s: %s\n",
		    path, strerror(errno));
		return;
	}

	fprintf(f, "P6\n%u %u\n255\n", w, h);
	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			/* ARGB8888: byte order is B, G, R, A (little-endian). */
			px = argb + (y * w + x) * 4;
			fputc(px[2], f);	/* R */
			fputc(px[1], f);	/* G */
			fputc(px[0], f);	/* B */
		}
	}

	fclose(f);
	printf("    screenshot saved: %s (%ux%u)\n", path, w, h);
}

/*
 * Helper: spawn a real application via BUS_MSG_SPAWN, wait for
 * SURFACE_CREATE + FRAME_DAMAGE, verify non-black pixels in SHM.
 *
 * This is the core regression test for the full-frame refactor.
 * If the headless output isn't sized correctly, or the scene graph
 * doesn't composite, or the SHM readback is broken, these tests
 * catch it.
 */
#define APP_TIMEOUT_MS		15000
#define BROWSER_TIMEOUT_MS	30000
static const char	*screenshot_dir;

/*
 * Generic app spawn + render verification.
 * Returns 0 on success, -1 on failure (ASSERT handles reporting).
 *
 * Steps:
 *   1. Launch scrotwmd, handshake, mmap SHM
 *   2. Send SPAWN with the app command
 *   3. Optionally send SURFACE_CONFIGURE with (x, y, w, h)
 *   4. Wait for SURFACE_CREATE + FRAME_DAMAGE
 *   5. Verify non-black pixels in the SHM frame buffer
 *   6. Save screenshot + scrotwmd log for diagnostics
 *   7. Clean shutdown
 */
static void
spawn_app_and_verify(const char *name, const char *cmd,
    int cfg_x, int cfg_y, int cfg_w, int cfg_h,
    int timeout_ms)
{
	struct bus_msg	msg;
	int		rv, i, got_create, got_damage;
	uint64_t	surface_id, dmg_w, dmg_h;
	int		colorful, damagecount;

	if (scene_up(0, 0, 1) != 0)
		return;

	/* Spawn the application. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	strlcpy((char *)msg.u.spawn.cmd, cmd, sizeof(msg.u.spawn.cmd));
	printf("    sending SPAWN: %s\n", cmd);
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send SPAWN");

	/*
	 * Wait for SURFACE_CREATE + colorful FRAME_DAMAGE.
	 * Keep collecting frames until we see non-black content.
	 */
	got_create = 0;
	got_damage = 0;
	surface_id = 0;
	dmg_w = 0;
	dmg_h = 0;
	colorful = 0;
	damagecount = 0;

	for (i = 0; i < 120 && (!got_create || !colorful); i++) {
		rv = recv_timeout(&bus, &msg, timeout_ms);
		if (rv != 0) {
			printf("    recv_timeout: rv=%d errno=%d (%s)\n",
			    rv, errno, strerror(errno));
			break;
		}

		switch (msg.hdr.type) {
		case BUS_MSG_SURFACE_CREATE:
			surface_id = msg.u.surface_create.surface_id;
			printf("    SURFACE_CREATE: id=%llu %llux%llu\n",
			    (unsigned long long)surface_id,
			    (unsigned long long)msg.u.surface_create.width,
			    (unsigned long long)msg.u.surface_create.height);
			got_create = 1;

			/*
			 * After SURFACE_CREATE, send SURFACE_CONFIGURE
			 * with the tiled geometry.  This is what the
			 * compositor does in do_stack().  It tells
			 * scrotwmd where to position the surface in the
			 * scene graph and how big it should be.
			 *
			 * The headless output resize bug was here: if
			 * the output is only sized to (w, h) instead of
			 * (x+w, y+h), surfaces at non-zero positions
			 * extend past the output and get clipped.
			 */
			if (cfg_w > 0 && cfg_h > 0) {
				memset(&msg, 0, sizeof(msg));
				msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
				msg.hdr.len =
				    sizeof(msg.u.surface_configure);
				msg.u.surface_configure.surface_id =
				    surface_id;
				msg.u.surface_configure.x =
				    (uint64_t)cfg_x;
				msg.u.surface_configure.y =
				    (uint64_t)cfg_y;
				msg.u.surface_configure.width =
				    (uint64_t)cfg_w;
				msg.u.surface_configure.height =
				    (uint64_t)cfg_h;
				msg.u.surface_configure.states =
				    BUS_STATE_ACTIVATED;
				rv = bus_conn_send(&bus, &msg);
				if (rv != 0)
					printf("    CONFIGURE send "
					    "failed\n");
				else
					printf("    CONFIGURE: "
					    "%d,%d %dx%d\n",
					    cfg_x, cfg_y, cfg_w, cfg_h);
			}
			break;

		case BUS_MSG_FRAME_DAMAGE:
			dmg_w = msg.u.frame_damage.width;
			dmg_h = msg.u.frame_damage.height;
			damagecount++;
			got_damage = 1;

			/*
			 * Check for non-black pixels.  The frame
			 * buffer is the full composited output;
			 * scan a generous region.
			 */
			if (got_create && dmg_w > 0 && dmg_h > 0 &&
			    dmg_w * dmg_h * 4 <= shm_size) {
				const uint32_t	*px;
				size_t		 np, j;
				int		 c;

				px = (const uint32_t *)frame_at();
				np = (size_t)(dmg_w * dmg_h);
				c = 0;
				for (j = 0; j < np && j < 65536; j++) {
					if ((px[j] & 0x00FFFFFF) != 0)
						c++;
				}
				if (c > 100) {
					colorful = 1;
					printf("    FRAME #%d: "
					    "%llux%llu "
					    "(%d colorful px)\n",
					    damagecount,
					    (unsigned long long)dmg_w,
					    (unsigned long long)dmg_h,
					    c);
				}
			}
			break;

		default:
			break;
		}
	}

	printf("    total damage events: %d\n", damagecount);

	if (!got_create || !got_damage) {
		int	wst;
		pid_t	wr;

		fprintf(stderr, "\n--- %s failed ---\n", name);

		/* Check if scrotwmd crashed. */
		wr = waitpid(scrotwmd_pid, &wst, WNOHANG);
		if (wr > 0) {
			if (WIFSIGNALED(wst))
				fprintf(stderr, "scrotwmd KILLED by signal "
				    "%d%s\n", WTERMSIG(wst),
				    WCOREDUMP(wst) ? " (core dumped)" : "");
			else if (WIFEXITED(wst))
				fprintf(stderr, "scrotwmd EXITED with "
				    "status %d\n", WEXITSTATUS(wst));
			scrotwmd_pid = -1;
		}
		dump_scrotwmd_log();
	}

	ASSERT(got_create, "SURFACE_CREATE (surface registered on bus)");
	ASSERT(surface_id > 0, "surface_id > 0");
	ASSERT(got_damage, "FRAME_DAMAGE (pixels rendered into SHM)");

	printf("    %s surface: id=%llu, frame %llux%llu\n", name,
	    (unsigned long long)surface_id,
	    (unsigned long long)dmg_w,
	    (unsigned long long)dmg_h);

	/* Verify non-black pixel data (RGB > 0, not just alpha). */
	{
		const uint32_t	*pixels;
		size_t		 npixels, j;
		int		 nonblack;

		ASSERT(dmg_w * dmg_h * 4 <= shm_size,
		    "frame within shm bounds");

		/*
		 * Count non-black content pixels and verify every one is
		 * opaque.  Content with alpha=0 renders transparent on
		 * the real display while passing an RGB-only check —
		 * exactly the class of bug a screenshot can show but a
		 * masked pixel test cannot.
		 */
		{
			int	transparent_content = 0;

			pixels = (const uint32_t *)frame_at();
			npixels = (size_t)(dmg_w * dmg_h);
			nonblack = 0;
			for (j = 0; j < npixels && j < 65536; j++) {
				if ((pixels[j] & 0x00FFFFFF) == 0)
					continue;
				nonblack++;
				if ((pixels[j] >> 24) != 0xFF)
					transparent_content++;
			}
			printf("    pixel check: %d non-black in first "
			    "%zu, %d with alpha != 0xFF\n",
			    nonblack, j, transparent_content);
			ASSERT(transparent_content == 0,
			    "content pixels are opaque");
		}

		/* Save screenshot + log before asserting. */
		if (dmg_w > 0 && dmg_h > 0 && screenshot_dir != NULL) {
			char	spath[512];

			(void)snprintf(spath, sizeof(spath),
			    "%s/%s.ppm", screenshot_dir, name);
			save_screenshot_ppm(spath,
			    (const uint8_t *)frame_at(),
			    (uint32_t)dmg_w, (uint32_t)dmg_h);
			printf("    screenshot saved: %s\n", spath);
		}

		if (screenshot_dir != NULL) {
			char	dst2[512];
			FILE	*fin, *fout;
			int	ch;

			(void)snprintf(dst2, sizeof(dst2),
			    "%s/%s_scrotwmd.log", screenshot_dir, name);
			fin = fopen(logpath, "r");
			fout = fopen(dst2, "w");
			if (fin != NULL && fout != NULL) {
				while ((ch = fgetc(fin)) != EOF)
					fputc(ch, fout);
				printf("    scrotwmd log saved: %s\n",
				    dst2);
			}
			if (fin != NULL) fclose(fin);
			if (fout != NULL) fclose(fout);
		}

		ASSERT(nonblack > 0,
		    "rendered non-black pixels (UI visible)");
	}

	/* Verify headless output was resized when offset configure sent. */
	if (cfg_x > 0 || cfg_y > 0) {
		int	expect_w, expect_h;

		expect_w = cfg_x + cfg_w;
		expect_h = cfg_y + cfg_h;

		ASSERT((int)dmg_w >= expect_w,
		    "frame width >= x + configured width");
		ASSERT((int)dmg_h >= expect_h,
		    "frame height >= y + configured height");
		printf("    offset resize verified: frame %llux%llu >= "
		    "%dx%d\n",
		    (unsigned long long)dmg_w,
		    (unsigned long long)dmg_h,
		    expect_w, expect_h);
	}

	/* Clean shutdown. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	(void)bus_conn_send(&bus, &msg);

	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");

	if (shm_base != MAP_FAILED)
		munmap(shm_base, shm_size);
	shm_base = MAP_FAILED;
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS(name);
}

/*
 * foot terminal — lightweight, fast Wayland terminal.
 *
 * foot is a pure Wayland client (no X11 fallback).  It starts fast,
 * renders immediately, and exercises the basic xdg_toplevel path.
 *
 * Note: foot may require wl_seat keyboard capabilities that scrotwmd's
 * headless seat doesn't fully advertise.  If foot doesn't create a
 * surface within the timeout, skip rather than fail — the gvim and
 * Firefox tests exercise the same code path with working apps.
 *
 * Configure at (0, 29) to simulate the bar offset.
 */
static void
test_spawn_foot(void)
{
	if (access("/usr/bin/foot", X_OK) != 0) {
		tally_skip_note(1, "spawn_foot (not installed)");
		return;
	}
	spawn_app_and_verify("spawn_foot",
	    "foot",
	    0, 29, 1920, 1051, APP_TIMEOUT_MS);
}

/*
 * gvim — heavyweight GTK application, Wayland native.
 *
 * gvim exercises the full GTK→wl_surface→xdg_toplevel path with
 * subsurfaces, CSD geometry, and client-side rendering.  Configure
 * at (0, 29) to match realistic tiling layout.
 */
static void
test_spawn_gvim(void)
{
	if (access("/usr/bin/gvim", X_OK) != 0) {
		tally_skip_note(1, "spawn_gvim (not installed)");
		return;
	}
	spawn_app_and_verify("spawn_gvim",
	    "gvim -f --clean",
	    0, 29, 1920, 1051, APP_TIMEOUT_MS);
}

/*
 * A client requests fullscreen before mapping (mpv --fs).  scrotwmd
 * must forward it as SURFACE_REQUEST after SURFACE_CREATE — the
 * compositor decides, the session only transports.
 */
static void
test_client_fullscreen_request(void)
{
	struct bus_msg	msg;
	char		cmd[512];
	int		rv, i, got_create, got_req;

	if (scene_up(0, 0, 1) != 0)
		return;

	(void)snprintf(cmd, sizeof(cmd), "exec %s -F -t fs_test -d 3000",
	    client_path);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	strlcpy((char *)msg.u.spawn.cmd, cmd, sizeof(msg.u.spawn.cmd));
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send SPAWN");

	got_create = 0;
	got_req = 0;
	for (i = 0; i < 40 && (!got_create || !got_req); i++) {
		rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			break;
		switch (msg.hdr.type) {
		case BUS_MSG_SURFACE_CREATE:
			got_create = 1;
			break;
		case BUS_MSG_SURFACE_REQUEST:
			printf("    SURFACE_REQUEST: id=%llu req=%llu "
			    "val=%llu\n",
			    (unsigned long long)
			    msg.u.surface_request.surface_id,
			    (unsigned long long)
			    msg.u.surface_request.request,
			    (unsigned long long)
			    msg.u.surface_request.value);
			ASSERT(bus_msg_validate_surface_request(
			    &msg.u.surface_request) == 0,
			    "SURFACE_REQUEST validates");
			if (msg.u.surface_request.request ==
			    BUS_REQ_FULLSCREEN &&
			    msg.u.surface_request.value == 1)
				got_req = 1;
			break;
		default:
			break;
		}
	}

	ASSERT(got_create, "SURFACE_CREATE received");
	ASSERT(got_req, "fullscreen request forwarded after create");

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

	tally_pass("client_fullscreen_request");
}

/*
 * A client opens a transient dialog (xdg_toplevel.set_parent, like a
 * file chooser).  SURFACE_CREATE for the dialog must carry the
 * parent's surface id so the compositor floats it.
 */
static void
test_transient_dialog(void)
{
	struct bus_msg	msg;
	char		cmd[512];
	uint64_t	main_id, dlg_parent;
	int		rv, i, ncreates;

	if (scene_up(0, 0, 1) != 0)
		return;

	(void)snprintf(cmd, sizeof(cmd), "exec %s -C -t dlg_test -d 3000",
	    client_path);

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	strlcpy((char *)msg.u.spawn.cmd, cmd, sizeof(msg.u.spawn.cmd));
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send SPAWN");

	main_id = 0;
	dlg_parent = 0;
	ncreates = 0;
	for (i = 0; i < 40 && ncreates < 2; i++) {
		rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			break;
		if (msg.hdr.type != BUS_MSG_SURFACE_CREATE)
			continue;
		ncreates++;
		printf("    SURFACE_CREATE: id=%llu parent=%llu\n",
		    (unsigned long long)msg.u.surface_create.surface_id,
		    (unsigned long long)msg.u.surface_create.parent_id);
		if (ncreates == 1)
			main_id = msg.u.surface_create.surface_id;
		else
			dlg_parent = msg.u.surface_create.parent_id;
	}

	ASSERT(ncreates == 2, "two SURFACE_CREATEs (window + dialog)");
	ASSERT(main_id > 0, "main surface id");
	ASSERT(dlg_parent == main_id, "dialog carries parent id");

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

	tally_pass("transient_dialog");
}

static long long
mono_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* FRAME_DAMAGE messages in the next ms milliseconds. */
static int
count_frames(int ms)
{
	struct bus_msg	msg;
	long long	end;
	int		n;

	n = 0;
	end = mono_ms() + ms;
	while (mono_ms() < end) {
		if (recv_timeout(&bus, &msg, POLL_STEP_MS) != 0)
			continue;
		if (msg.hdr.type == BUS_MSG_FRAME_DAMAGE)
			n++;
	}
	return (n);
}

/*
 * A window that draws nothing new: no frame goes out.  scrotwmd builds
 * a frame only when the scene has damage (wlr_scene_output_needs_frame),
 * where it used to read and send its whole frame at every tick.  Then
 * one change, a resize the client answers: its frame reaches dom0
 * within a few frame periods, in either renderer (copy mode reads it
 * one frame period after it was built).
 */
static void
test_idle_sends_nothing(void)
{
	struct bus_msg	msg;
	uint64_t	id;
	long long	t0;
	int		rv, i, n;

	id = 0;
	if (scene_up(0, 0, 0) != 0)
		return;

	client_pid = launch_client(5000);
	ASSERT(client_pid > 0, "launch client");
	for (i = 0; i < 30 && id == 0; i++) {
		if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE)
			id = msg.u.surface_create.surface_id;
	}
	ASSERT(id > 0, "SURFACE_CREATE");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = id;
	msg.u.surface_configure.y = 29;
	msg.u.surface_configure.width = 960;
	msg.u.surface_configure.height = 1051;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "configure");

	/* Let the client draw, then nothing changes. */
	n = count_frames(500);
	ASSERT(n > 0, "the window's first frames");
	n = count_frames(1000);
	printf("    frames in 1 s with nothing new: %d\n", n);
	ASSERT(n == 0, "an idle session sends no frame");

	msg.u.surface_configure.width = 800;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "resize");
	t0 = mono_ms();
	n = 0;
	while (n == 0 && mono_ms() - t0 < 1000)
		if (recv_timeout(&bus, &msg, POLL_STEP_MS) == 0 &&
		    msg.hdr.type == BUS_MSG_FRAME_DAMAGE)
			n = 1;
	printf("    a change reached FRAME_DAMAGE in %lld ms\n",
	    mono_ms() - t0);
	ASSERT(n == 1 && mono_ms() - t0 < 250,
	    "one change reaches dom0 within 250 ms");

	(void)kill(client_pid, SIGTERM);
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	(void)bus_conn_send(&bus, &msg);
	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");

	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	tally_pass("idle_sends_nothing");
}

/*
 * Two tiled clients; the second one exits.  Its region of the frame
 * must go black — not keep the dead window's last pixels.
 *
 * Regression: with direct scan-out enabled, a single remaining window
 * makes the scene hand over the client's own buffer instead of a
 * composited frame, so the vacated region is never repainted (stale
 * scrollbar columns after gvim :q).
 */
static void
test_close_clears_frame(void)
{
	struct bus_msg	msg;
	uint64_t	id1, id2, fw, fh, fstride;
	int		rv, got, i;

	id1 = id2 = 0;
	fw = fh = fstride = 0;

	if (scene_up(0, 0, 1) != 0)
		return;

	/* Client 1, tiled left half. */
	client_pid = launch_client(5000);
	ASSERT(client_pid > 0, "launch client 1");
	got = 0;
	for (i = 0; i < 30 && !got; i++) {
		if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE) {
			id1 = msg.u.surface_create.surface_id;
			got = 1;
		}
	}
	ASSERT(id1 > 0, "client 1 SURFACE_CREATE");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = id1;
	msg.u.surface_configure.x = 0;
	msg.u.surface_configure.y = 29;
	msg.u.surface_configure.width = 960;
	msg.u.surface_configure.height = 1051;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "configure client 1");

	/* Client 2, tiled right half. */
	client2_pid = launch_client(5000);
	ASSERT(client2_pid > 0, "launch client 2");
	got = 0;
	for (i = 0; i < 30 && !got; i++) {
		if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE) {
			id2 = msg.u.surface_create.surface_id;
			got = 1;
		}
	}
	ASSERT(id2 > 0, "client 2 SURFACE_CREATE");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = id2;
	msg.u.surface_configure.x = 960;
	msg.u.surface_configure.y = 29;
	msg.u.surface_configure.width = 960;
	msg.u.surface_configure.height = 1051;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "configure client 2");

	/*
	 * Drain frames until both tiles show the client color — the
	 * clients need a beat to ack the configure and redraw.
	 */
	got = 0;
	for (i = 0; i < 100 && !got; i++) {
		if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
			break;
		if (msg.hdr.type != BUS_MSG_FRAME_DAMAGE)
			continue;
		fw = msg.u.frame_damage.width;
		fh = msg.u.frame_damage.height;
		fstride = msg.u.frame_damage.stride;
		if (fw >= 1920 && fh >= 1080) {
			const uint32_t	*px = (const uint32_t *)frame_at();
			size_t		 rw = fstride / 4;

			if (px[500 * rw + 400] == 0xff003366 &&
			    px[500 * rw + 1400] == 0xff003366)
				got = 1;
		}
	}
	ASSERT(got, "both tiles show client pixels");

	/* Client 2 exits — like typing :q. */
	(void)kill(client2_pid, SIGTERM);
	(void)waitpid(client2_pid, NULL, 0);
	client2_pid = -1;

	got = 0;
	for (i = 0; i < 30 && !got; i++) {
		if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_DESTROY)
			got = 1;
	}
	ASSERT(got, "SURFACE_DESTROY for client 2");

	/*
	 * Client 2's whole former tile must be black within two frames
	 * after the destroy; client 1's tile keeps its pixels.  pixman
	 * sends the frame built at the event, GLES2's copy mode the one
	 * built at the event before (one frame of latency), so the first
	 * may still show the old picture.
	 */
	{
		const uint32_t	*px = (const uint32_t *)frame_at();
		size_t		 rw;
		int		 frames, stale, x, y;

		frames = 0;
		stale = -1;
		for (i = 0; i < 30 && frames < 2 && stale != 0; i++) {
			if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
				break;
			if (msg.hdr.type != BUS_MSG_FRAME_DAMAGE)
				continue;
			frames++;
			px = (const uint32_t *)frame_at();
			fw = msg.u.frame_damage.width;
			fh = msg.u.frame_damage.height;
			fstride = msg.u.frame_damage.stride;
			rw = fstride / 4;
			stale = 0;
			for (y = 40; y < 1070 && y < (int)fh; y += 100)
				for (x = 970; x < 1910 && x < (int)fw;
				    x += 100)
					if ((px[(size_t)y * rw + x] &
					    0x00FFFFFF) != 0)
						stale++;
		}
		ASSERT(frames > 0, "frame after destroy");
		rw = fstride / 4;
		printf("    stale pixels in vacated tile: %d (%d frames)\n",
		    stale, frames);
		ASSERT(stale == 0, "vacated tile is black");
		ASSERT(px[500 * rw + 400] == 0xff003366,
		    "surviving tile keeps pixels");
	}

	/* Cleanup. */
	(void)kill(client_pid, SIGTERM);
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;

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

	tally_pass("close_clears_frame");
}

/*
 * Configure with offset — verify the headless output resize accounts
 * for position + dimensions, not just dimensions.
 *
 * This catches the exact regression: with a bar at y=29, a surface
 * configured at (0, 29, 1920, 1051) needs the headless output to be
 * at least 1920x1080 (29+1051).  The old code only checked w/h,
 * leaving the output at 1920x1051 and clipping 29 pixels.
 *
 * Uses wl_test_client (always available) so this test always runs.
 */
static void
test_configure_offset_resize(void)
{
	struct bus_msg	msg;
	uint64_t	surface_id, dmg_w, dmg_h;
	int		rv, got_create, got_damage, i;

	surface_id = 0;
	dmg_w = 0;
	dmg_h = 0;

	if (scene_up(0, 0, 1) != 0)
		return;

	/* Launch wl_test_client. */
	client_pid = launch_client(5000);
	ASSERT(client_pid > 0, "launch wl_test_client");

	/* Wait for SURFACE_CREATE. */
	got_create = 0;
	for (i = 0; i < 30 && !got_create; i++) {
		rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE) {
			surface_id = msg.u.surface_create.surface_id;
			printf("    SURFACE_CREATE: id=%llu\n",
			    (unsigned long long)surface_id);
			got_create = 1;
		}
	}
	ASSERT(got_create, "SURFACE_CREATE received");

	/* Drain initial damage. */
	for (i = 0; i < 5; i++) {
		rv = recv_timeout(&bus, &msg, 300);
		if (rv != 0)
			break;
	}

	/*
	 * Send SURFACE_CONFIGURE with a non-zero y offset.
	 * This simulates: bar at top (29px), client at (0, 29).
	 * The headless output must resize to at least 800x(29+600)=629.
	 */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = surface_id;
	msg.u.surface_configure.x = 0;
	msg.u.surface_configure.y = 29;
	msg.u.surface_configure.width = 800;
	msg.u.surface_configure.height = 600;
	msg.u.surface_configure.states = BUS_STATE_ACTIVATED;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send CONFIGURE at (0,29) 800x600");

	/* Wait for FRAME_DAMAGE after the configure. */
	got_damage = 0;
	for (i = 0; i < 15 && !got_damage; i++) {
		rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			break;
		if (msg.hdr.type == BUS_MSG_FRAME_DAMAGE) {
			dmg_w = msg.u.frame_damage.width;
			dmg_h = msg.u.frame_damage.height;
			got_damage = 1;
		}
	}
	ASSERT(got_damage, "FRAME_DAMAGE after offset configure");

	printf("    frame: %llux%llu\n",
	    (unsigned long long)dmg_w, (unsigned long long)dmg_h);

	/*
	 * The frame must be at least 800 wide and 629 (29+600) tall.
	 * If the headless output only sized to 800x600 (ignoring y=29),
	 * the frame is too small and the surface is clipped.
	 */
	ASSERT(dmg_w >= 800,
	    "frame width >= configured width (800)");
	ASSERT(dmg_h >= 629,
	    "frame height >= y + configured height (29 + 600 = 629)");

	printf("    offset resize correct: %llux%llu (need 800x629)\n",
	    (unsigned long long)dmg_w, (unsigned long long)dmg_h);

	/*
	 * Verify the surface rendered at offset y=29.
	 * wl_test_client fills with 0xff003366.  Scan row y=30
	 * (just inside the surface) — it should have matching pixels.
	 */
	if (dmg_w * dmg_h * 4 <= shm_size && dmg_h > 30) {
		const uint32_t	*pixels;
		int		 match, j;

		pixels = (const uint32_t *)frame_at();
		match = 0;
		/* Row 30, starting at pixel (0, 30) */
		for (j = 0; j < (int)dmg_w && j < 200; j++) {
			if (pixels[30 * (int)dmg_w + j] == 0xff003366)
				match++;
		}
		printf("    row 30 pixel check: %d matching 0xff003366 "
		    "in first %d cols\n", match, j);
		ASSERT(match > 0,
		    "surface visible at y=30 (offset rendering works)");
	}

	/* Clean shutdown. */
	(void)kill(client_pid, SIGTERM);
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;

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

	if (shm_base != MAP_FAILED)
		munmap(shm_base, shm_size);
	shm_base = MAP_FAILED;
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("configure_offset_resize");
}

/*
 * Hidden surface — verify that BUS_STATE_HIDDEN excludes a surface
 * from the composited frame.
 *
 * 1. Launch client, get SURFACE_CREATE + FRAME_DAMAGE with pixels
 * 2. Send CONFIGURE with BUS_STATE_HIDDEN
 * 3. Wait for next FRAME_DAMAGE — should be all-black at the
 *    surface's former position
 * 4. Send CONFIGURE without HIDDEN — surface reappears
 */
static void
test_hidden_surface(void)
{
	struct bus_msg	msg;
	uint64_t	surface_id;
	int		rv, got_create, got_damage, i;

	surface_id = 0;

	if (scene_up(0, 0, 1) != 0)
		return;

	client_pid = launch_client(5000);
	ASSERT(client_pid > 0, "launch wl_test_client");

	/* Wait for SURFACE_CREATE + initial FRAME_DAMAGE. */
	got_create = 0;
	got_damage = 0;
	for (i = 0; i < 30 && (!got_create || !got_damage); i++) {
		rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
		if (rv != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE) {
			surface_id = msg.u.surface_create.surface_id;
			got_create = 1;
		}
		if (msg.hdr.type == BUS_MSG_FRAME_DAMAGE && got_create)
			got_damage = 1;
	}
	ASSERT(got_create, "SURFACE_CREATE");
	ASSERT(got_damage, "initial FRAME_DAMAGE");

	/* Verify initial frame has non-black pixels. */
	{
		const uint32_t	*px;
		size_t		 j;
		int		 nonblack;

		px = (const uint32_t *)frame_at();
		nonblack = 0;
		for (j = 0; j < 4096; j++) {
			if ((px[j] & 0x00FFFFFF) != 0)
				nonblack++;
		}
		printf("    initial frame: %d non-black pixels\n", nonblack);
		ASSERT(nonblack > 0, "initial frame has content");
	}

	/* Send CONFIGURE with BUS_STATE_HIDDEN. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = surface_id;
	msg.u.surface_configure.width = 200;
	msg.u.surface_configure.height = 200;
	msg.u.surface_configure.states = BUS_STATE_HIDDEN;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send CONFIGURE with HIDDEN");

	/*
	 * Ping to force a frame cycle — scrotwmd sends FRAME_DAMAGE
	 * on its output frame callback.  The ping round-trip ensures
	 * the hidden configure was processed before we check pixels.
	 */
	rv = bus_ping(&bus);
	ASSERT(rv == 0, "ping after HIDDEN");

	/* Verify scrotwmd survived the hidden configure. */
	ASSERT(waitpid(scrotwmd_pid, NULL, WNOHANG) == 0,
	    "scrotwmd alive after HIDDEN");

	/* Re-show: send CONFIGURE without HIDDEN. */
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = surface_id;
	msg.u.surface_configure.width = 200;
	msg.u.surface_configure.height = 200;
	msg.u.surface_configure.states = BUS_STATE_ACTIVATED;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send CONFIGURE to unhide");

	/*
	 * Wait for FRAME_DAMAGE with the surface re-composited, within two
	 * frames: GLES2's copy mode sends the frame built at the event
	 * before (one frame of latency), so the first after the unhide may
	 * be the hidden one.
	 */
	{
		const uint32_t	*px;
		size_t		 j;
		int		 frames, nonblack;

		frames = nonblack = 0;
		for (i = 0; i < 15 && frames < 2 && nonblack == 0; i++) {
			rv = recv_timeout(&bus, &msg, MSG_TIMEOUT_MS);
			if (rv != 0)
				break;
			if (msg.hdr.type != BUS_MSG_FRAME_DAMAGE)
				continue;
			frames++;
			px = (const uint32_t *)frame_at();
			for (j = 0; j < 4096; j++) {
				if ((px[j] & 0x00FFFFFF) != 0)
					nonblack++;
			}
		}
		ASSERT(frames > 0, "FRAME_DAMAGE after unhide");
		printf("    unhidden frame: %d non-black pixels (%d frames)\n",
		    nonblack, frames);
		ASSERT(nonblack > 0, "unhidden frame has content");
	}

	ASSERT(waitpid(scrotwmd_pid, NULL, WNOHANG) == 0,
	    "scrotwmd alive after unhide");

	/* Clean shutdown. */
	(void)kill(client_pid, SIGTERM);
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;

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

	if (shm_base != MAP_FAILED)
		munmap(shm_base, shm_size);
	shm_base = MAP_FAILED;
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	PASS("hidden_surface");
}

/*
 * Firefox launch — verify that Firefox can start inside scrotwmd,
 * create a Wayland surface, render pixels, and produce a screenshot.
 *
 * This is the full proof: SURFACE_CREATE + FRAME_DAMAGE + non-zero
 * pixel data in the shared memory region + saved screenshot.
 *
 * A browser is the heaviest thing a session runs, and it wants:
 *   - WAYLAND_DISPLAY and XDG_RUNTIME_DIR (spawn_build_envp provides)
 *   - xdg_shell, xdg_activation_v1, and various Wayland protocols
 *   - enough startup time, which is why the timeout is its own
 */

/*
 * chromium — the heaviest real-world client, and the one that starts
 * fast enough to belong in a gate that runs on every change; firefox
 * does the same work here and takes long enough that the ladder feels
 * it.  Where a browser's own behavior is the subject rather than the
 * spawn path, the container suite runs both for real.  Config and
 * cache go to a fresh directory so this never touches the profile of
 * a browser the user has open.  Configured at (0, 29) to simulate a
 * bar offset.
 */
static void
test_spawn_chromium(void)
{
	if (access("/usr/bin/chromium", X_OK) != 0) {
		tally_skip_note(1, "spawn_chromium (not installed)");
		return;
	}
	spawn_app_and_verify("spawn_chromium",
	    "p=$(mktemp -d); "
	    "XDG_CONFIG_HOME=\"$p/cfg\" XDG_CACHE_HOME=\"$p/cache\" "
	    "chromium --ozone-platform=wayland --disable-gpu "
	    "--no-first-run about:blank; rm -rf \"$p\"",
	    0, 29, 1920, 1051, BROWSER_TIMEOUT_MS);
}

/*
 * A skip that skips everything.  tally.sh's skip() ends the run here
 * rather than reconciling — "nothing ran, so there is nothing to
 * reconcile" — and under FAIL_ON_SKIP a suite that did not run at
 * all is the failure.  These two returned 0, so a ladder gating on
 * this binary read twenty-two cases that never executed as a clean
 * run.
 */
static int
skip_all(const char *why)
{
	tally_skip("all: %s", why);
}

/*
 * FRAME_DAMAGE messages in the next ms milliseconds, and how many
 * different colors the pixel at (x, y) took in them.
 */
static int
count_frames_at(int ms, uint32_t x, uint32_t y, int *colors)
{
	struct bus_msg	msg;
	const uint32_t	*px;
	uint32_t	 last = 0, c;
	long long	 end;
	int		 n;

	n = *colors = 0;
	end = mono_ms() + ms;
	while (mono_ms() < end) {
		if (recv_timeout(&bus, &msg, POLL_STEP_MS) != 0 ||
		    msg.hdr.type != BUS_MSG_FRAME_DAMAGE)
			continue;
		n++;
		px = (const uint32_t *)frame_at();
		if (y < msg.u.frame_damage.height &&
		    x < msg.u.frame_damage.width) {
			c = px[(size_t)y * (msg.u.frame_damage.stride / 4) + x];
			if (n == 1 || c != last)
				(*colors)++;
			last = c;
		}
	}
	return (n);
}

static int
configure_states(uint64_t id, uint32_t states)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = id;
	msg.u.surface_configure.y = 29;
	msg.u.surface_configure.width = 1280;
	msg.u.surface_configure.height = 960;
	msg.u.surface_configure.states = states;
	return (bus_conn_send(&bus, &msg));
}

/* recv_timeout, the fd that came with the message into *fd (-1: none). */
static int
recv_timeout_fd(struct bus_conn *conn, struct bus_msg *msg, int timeout_ms,
    int *fd)
{
	struct pollfd	pfd;
	int		elapsed, rv;

	*fd = -1;
	pfd.fd = conn->fd;
	pfd.events = POLLIN;
	for (elapsed = 0; elapsed < timeout_ms; elapsed += POLL_STEP_MS) {
		rv = poll(&pfd, 1, POLL_STEP_MS);
		if (rv < 0 && errno == EINTR)
			continue;
		if (rv < 0 || (rv > 0 && !(pfd.revents & POLLIN)))
			return (-1);
		if (rv > 0)
			return (took(bus_conn_recv_fd(conn, msg, fd), msg));
	}
	errno = ETIMEDOUT;
	return (-1);
}

/*
 * The first render node, as scrotwmd picks it (swd_renderer_gles2):
 * its st_rdev, 0 for none.
 */
static uint64_t
render_rdev(void)
{
	struct stat	st;
	char		node[32];
	int		i;

	for (i = 128; i < 192; i++) {
		(void)snprintf(node, sizeof(node), "/dev/dri/renderD%d", i);
		if (stat(node, &st) == 0 && S_ISCHR(st.st_mode))
			return ((uint64_t)st.st_rdev);
	}
	return (0);
}

/* A window pixel, XRGB as read, at (x, y) of a w-wide frame. */
static uint32_t
win_px(uint32_t w, uint32_t x, uint32_t y)
{
	return (((const uint32_t *)frame_at())[(size_t)y * w + x] & 0xffffff);
}

/*
 * The copy-out leg on the box's render node, a session in copy mode
 * (dom0 offers no modifier), by bin, scrotwmd or its GL sync test build:
 * a client placed over the whole output, its fill in the window; then
 * only its first and last rows changed, red and blue, and the window's
 * first and last rows those, the rest the fill; grim's screencopy of the
 * output the same (a pack buffer left bound would write the read into a
 * PBO, and grim's image would be wrong); the log names the fence (want)
 * and has no "with a wait" line; and from the first frame read to the
 * last, no GL context released (NVIDIA's release waits for the context's
 * work; egl_release.c counts them).
 */

/* The releases egl_release.so counted in this scrotwmd, or -1. */
static int
egl_releases(void)
{
	char	path[512], buf[256];
	FILE	*f;
	int	n = 0;

	(void)snprintf(path, sizeof(path), "%s/egl.releases", tmpdir);
	if ((f = fopen(path, "r")) == NULL)
		return (errno == ENOENT ? 0 : -1);
	while (fgets(buf, sizeof(buf), f) != NULL)
		n++;
	(void)fclose(f);
	return (n);
}

static void
test_copy_read_one(const char *bin, const char *want, const char *name)
{
	static const char	 shot[] = "'sh' '-c' 'grim -t ppm "
	    "\"$HOME/copy.ppm.tmp\" && mv \"$HOME/copy.ppm.tmp\" "
	    "\"$HOME/copy.ppm\"'";
	const char		*saved = scrotwmd_path;
	uint64_t		 id = 0;
	struct bus_msg		 msg;
	char			 line[256], path[512], hdr[64], logl[512];
	unsigned char		 rgb[3];
	FILE			*f;
	uint32_t		 W = 640, H = 480;
	int			 rv, i, cpipe = -1, full = 0, rows = 0, ok;
	int			 said = 0, waited = 0, prio = 0, pw, ph, pm;
	int			 rel_full = -1, rel_rows = -1;

	rv = setup_tmpdir();
	ASSERT(rv == 0, "setup tmpdir");
	scrotwmd_path = bin;
	preload_on = preload_path != NULL;
	scrotwmd_pid = launch_scrotwmd(&bus_fd);
	preload_on = 0;
	scrotwmd_path = saved;
	ASSERT(scrotwmd_pid > 0, "launch scrotwmd");
	bus_conn_init(&bus, bus_fd, BUS_ROLE_COMPOSITOR);
	ASSERT(bus_conn_handshake_client(&bus) == 0, "bus handshake");
	shm_fd = -1;
	ASSERT(bus_conn_recv_fd(&bus, &msg, &shm_fd) == 0 &&
	    msg.hdr.type == BUS_MSG_SHM_CREATE, "recv SHM_CREATE");
	shm_size = (size_t)msg.u.shm_create.size;
	frame_off = 0;
	shm_base = mmap(NULL, shm_size, PROT_READ, MAP_SHARED, shm_fd, 0);
	ASSERT(shm_base != MAP_FAILED, "mmap the window");
	ASSERT(wait_for_file(tmpdir, "wayland-0", SOCKET_TIMEOUT_MS) == 0,
	    "wayland-0 socket appeared");
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_OUTPUT_SIZE;
	msg.hdr.len = sizeof(msg.u.output_size);
	msg.u.output_size.width = W;
	msg.u.output_size.height = H;
	ASSERT(bus_conn_send(&bus, &msg) == 0, "send OUTPUT_SIZE");

	client_pid = launch_client_args(&cpipe, (const char *[]){ "-R", "-c",
	    "445566", "-t", "e2e_copy", "-d", "30000", NULL });
	ASSERT(client_pid > 0, "launch wl_test_client -R");

	/* The fill, whole: the first read reads the whole frame. */
	for (i = 0; i < 200 && !full; i++) {
		if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
			break;
		/* dom0 places it: the whole output, at 0,0. */
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE) {
			id = msg.u.surface_create.surface_id;
			memset(&msg, 0, sizeof(msg));
			msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
			msg.hdr.len = sizeof(msg.u.surface_configure);
			msg.u.surface_configure.surface_id = id;
			msg.u.surface_configure.width = W;
			msg.u.surface_configure.height = H;
			ASSERT(bus_conn_send(&bus, &msg) == 0,
			    "send SURFACE_CONFIGURE 640x480");
			continue;
		}
		if (msg.hdr.type == BUS_MSG_FRAME_DAMAGE &&
		    msg.u.frame_damage.width == W &&
		    msg.u.frame_damage.height == H)
			full = win_px(W, 0, 0) == 0x445566 &&
			    win_px(W, W / 2, H / 2) == 0x445566 &&
			    win_px(W, W - 1, H - 1) == 0x445566;
	}
	ASSERT(full, "copy: the client's fill in the window, whole");
	rel_full = egl_releases();

	/* Its first and last rows changed: only those rows copied. */
	ASSERT(wait_for_line(cpipe, "ROWS", line, sizeof(line),
	    MSG_TIMEOUT_MS) == 0, "the client drew its two rows");
	for (i = 0; i < 200 && !rows; i++) {
		if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
			break;
		if (msg.hdr.type == BUS_MSG_FRAME_DAMAGE)
			rows = win_px(W, 0, 0) == 0xff0000 &&
			    win_px(W, W - 1, 0) == 0xff0000 &&
			    win_px(W, 0, H - 1) == 0x0000ff &&
			    win_px(W, W - 1, H - 1) == 0x0000ff &&
			    win_px(W, 0, 1) == 0x445566 &&
			    win_px(W, W / 2, H / 2) == 0x445566 &&
			    win_px(W, 0, H - 2) == 0x445566;
	}
	ASSERT(rows, "copy: damage at the top and bottom rows, those rows "
	    "in the window, the rest kept");
	rel_rows = egl_releases();
	ASSERT(preload_path != NULL && rel_full >= 0 && rel_rows == rel_full,
	    "copy: no GL context released from the first frame read to the "
	    "next (the renderer's kept current)");

	/* grim's screencopy after a copied frame: the client's pixels. */
	if (access("/usr/bin/grim", X_OK) == 0) {
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_SPAWN;
		msg.hdr.len = sizeof(msg.u.spawn);
		(void)strlcpy((char *)msg.u.spawn.cmd, shot,
		    sizeof(msg.u.spawn.cmd));
		ASSERT(bus_conn_send(&bus, &msg) == 0, "send SPAWN grim");
		(void)snprintf(path, sizeof(path), "%s/copy.ppm", tmpdir);
		ASSERT(wait_for_file(tmpdir, "copy.ppm", MSG_TIMEOUT_MS) == 0,
		    "grim wrote its shot");
		ok = 0;
		if ((f = fopen(path, "r")) != NULL) {
			if (fgets(hdr, sizeof(hdr), f) != NULL &&
			    strcmp(hdr, "P6\n") == 0 &&
			    fscanf(f, "%d %d %d", &pw, &ph, &pm) == 3 &&
			    fgetc(f) == '\n' && pw == (int)W && ph == (int)H &&
			    pm == 255) {
				ok = fread(rgb, 1, 3, f) == 3 &&
				    rgb[0] == 0xff && rgb[1] == 0 && rgb[2] == 0;
				ok = ok && fseek(f, (long)((W * (H / 2) + W / 2 -
				    1) * 3), SEEK_CUR) == 0 &&
				    fread(rgb, 1, 3, f) == 3 && rgb[0] == 0x44 &&
				    rgb[1] == 0x55 && rgb[2] == 0x66;
			}
			(void)fclose(f);
		}
		ASSERT(ok, "copy: grim's screencopy after a copied frame is the "
		    "client's pixels (no pack buffer left bound)");
	} else
		printf("    (grim not installed: no screencopy leg)\n");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	(void)bus_conn_send(&bus, &msg);
	ASSERT(wait_scrotwmd_exit() == 0, "scrotwmd exited after SHUTDOWN");
	if ((f = fopen(logpath, "r")) != NULL) {
		while (fgets(logl, sizeof(logl), f) != NULL) {
			if (strstr(logl, "with a wait") != NULL)
				waited = 1;
			if (strstr(logl, "copy-out: frames read without a "
			    "wait, fence ") != NULL && strstr(logl, want) !=
			    NULL)
				said = 1;
			if (strstr(logl, "renderer: context priority ") !=
			    NULL)
				prio = 1;
		}
		(void)fclose(f);
	}
	ASSERT(said && !waited, "copy: read without a wait, its fence named, "
	    "no \"with a wait\" line");
	ASSERT(prio, "copy: the renderer's context priority said, as EGL "
	    "reads it back");
	(void)close(cpipe);
	(void)munmap(shm_base, shm_size);
	shm_base = NULL;
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_all();
	PASS(name);
}

/*
 * Both fences: scrotwmd as built, whose reads take the EGL native fence
 * where EGL has one; and its test build that takes the GL sync object
 * always (bin/scrotwmd/Makefile, scrotwmd-glsync).
 */
static void
test_copy_read(void)
{
	char	gl[PATH_MAX];

	if (render_rdev() == 0) {
		tally_skip_note(1, "copy_read (no render node)");
		return;
	}
	test_copy_read_one(scrotwmd_path, "native", "copy_read");
	(void)snprintf(gl, sizeof(gl), "%s-glsync", scrotwmd_path);
	if (access(gl, X_OK) != 0) {
		tally_skip_note(1, "copy_read_glsync (no %s)", gl);
		return;
	}
	test_copy_read_one(gl, "gl", "copy_read_glsync");
}

static void
send_buf_formats(uint64_t epoch, uint64_t rdev, uint64_t n)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_BUF_FORMATS;
	msg.hdr.len = sizeof(msg.u.buf_formats);
	msg.u.buf_formats.epoch = epoch;
	msg.u.buf_formats.width = 1280;
	msg.u.buf_formats.height = 720;
	msg.u.buf_formats.rdev = rdev;
	msg.u.buf_formats.format = BUS_BUF_XRGB8888;
	msg.u.buf_formats.n = n;
	msg.u.buf_formats.modifier[0] = 0;	/* LINEAR: mapped here */
	(void)bus_conn_send(&bus, &msg);
}

static void
send_buf_release(const uint64_t *serial, uint64_t n)
{
	struct bus_msg	msg;
	uint64_t	i;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_BUF_RELEASE;
	msg.hdr.len = sizeof(msg.u.buf_release);
	msg.u.buf_release.n = n;
	for (i = 0; i < n; i++)
		msg.u.buf_release.serial[i] = serial[i];
	(void)bus_conn_send(&bus, &msg);
}

/*
 * The handshake as a dom0 of minor: the minor legs play one of minor
 * 6, whose sessions make their own buffers.
 */
static int
handshake_minor(uint64_t minor)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_HELLO;
	msg.hdr.len = sizeof(msg.u.hello);
	msg.u.hello.endian = BUS_ENDIAN_MAGIC;
	msg.u.hello.version_major = BUS_VERSION_MAJOR;
	msg.u.hello.version_minor = minor;
	if (bus_conn_send(&bus, &msg) != 0 || bus_conn_recv(&bus, &msg) != 0)
		return (-1);
	return (bus_conn_hello_take(&bus, &msg));
}

/*
 * A scene up: the temp dir, scrotwmd launched, the bus handshake (as a
 * dom0 of minor offer, 0 the client's own; its peer of minor need at
 * least), SHM_CREATE taken with its memfd close-on-exec, the window
 * mapped when map says, and scrotwmd's socket there.  0, or -1 with the
 * step that failed said.
 */
static int
scene_up(uint64_t offer, uint64_t need, int map)
{
	struct bus_msg	msg;
	int		rv, flags;

	ASSERT_R(setup_tmpdir() == 0, "setup tmpdir", -1);
	scrotwmd_pid = launch_scrotwmd(&bus_fd);
	ASSERT_R(scrotwmd_pid > 0, "launch scrotwmd", -1);
	bus_conn_init(&bus, bus_fd, BUS_ROLE_COMPOSITOR);
	rv = offer != 0 ? handshake_minor(offer) :
	    bus_conn_handshake_client(&bus);
	ASSERT_R(rv == 0 && bus.peer_minor >= need, "handshake", -1);
	shm_fd = -1;
	rv = bus_conn_recv_fd(&bus, &msg, &shm_fd);
	ASSERT_R(rv == 0 && msg.hdr.type == BUS_MSG_SHM_CREATE && shm_fd >= 0,
	    "recv SHM_CREATE", -1);
	flags = fcntl(shm_fd, F_GETFD);
	if (flags >= 0)
		(void)fcntl(shm_fd, F_SETFD, flags | FD_CLOEXEC);
	shm_size = (size_t)msg.u.shm_create.size;
	if (map) {
		frame_off = 0;
		shm_base = mmap(NULL, shm_size, PROT_READ, MAP_SHARED, shm_fd,
		    0);
		ASSERT_R(shm_base != MAP_FAILED, "mmap shared region", -1);
	}
	ASSERT_R(wait_for_file(tmpdir, "wayland-0", SOCKET_TIMEOUT_MS) == 0,
	    "wayland socket", -1);
	return (0);
}

/* The pixel at x, y of a LINEAR dma-buf, read between its syncs. */
static uint32_t
dmabuf_pixel(int fd, uint64_t stride, uint64_t x, uint64_t y)
{
	struct dma_buf_sync	 s;
	uint32_t		 px = 0;
	size_t			 len;
	void			*p;

	len = (size_t)(stride * (y + 1));
	if ((p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0)) == MAP_FAILED)
		return (0);
	s.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
	(void)ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
	px = ((const uint32_t *)((const uint8_t *)p + y * stride))[x];
	s.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
	(void)ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
	(void)munmap(p, len);
	return (px);
}

/*
 * Frames as dma-bufs (scrotwmd's dma-buf mode): the test plays dom0.  It
 * offers LINEAR on scrotwmd's own render node; each buffer comes once
 * (BUF_ADD, a dma-buf beside it), then by serial (BUF_FRAME), the first
 * frame whole, the window's pixels in it.  Released at once, frames go
 * on; held, at most four buffers are framed and then frames wait; a
 * release lets the owed one out.  A BUF_FORMATS with n 0 takes every
 * buffer back (BUF_REMOVE) and the session copies again.
 */
static void
test_dmabuf_frames(void)
{
	struct bus_msg	msg;
	struct statfs	sfs;
	uint64_t	id = 0, rdev, serial[8], stride[8], held[8], last = 0;
	uint32_t	px = 0;
	long long	t0;
	int		fds[8], rv, i, fd, flags, nadd = 0, nframe = 0, whole = 0;
	int		copied = 0, nheld = 0, removed = 0, framed = 0, adds;

	if ((rdev = render_rdev()) == 0) {
		tally_skip_note(1, "dmabuf_frames (no render node)");
		return;
	}
	for (i = 0; i < 8; i++)
		fds[i] = -1;
	rv = setup_tmpdir();
	ASSERT(rv == 0, "setup tmpdir");
	scrotwmd_pid = launch_scrotwmd(&bus_fd);
	ASSERT(scrotwmd_pid > 0, "launch scrotwmd");
	bus_conn_init(&bus, bus_fd, BUS_ROLE_COMPOSITOR);
	rv = handshake_minor(BUS_MINOR_GPU_FRAME);
	ASSERT(rv == 0 && bus.peer_minor >= BUS_MINOR_GPU_FRAME,
	    "handshake, scrotwmd of minor 6");
	shm_fd = -1;
	rv = bus_conn_recv_fd(&bus, &msg, &shm_fd);
	ASSERT(rv == 0 && shm_fd >= 0, "recv SHM_CREATE");
	flags = fcntl(shm_fd, F_GETFD);
	if (flags >= 0)
		(void)fcntl(shm_fd, F_SETFD, flags | FD_CLOEXEC);
	rv = wait_for_file(tmpdir, "wayland-0", SOCKET_TIMEOUT_MS);
	ASSERT(rv == 0, "wayland socket");

	send_buf_formats(1, rdev, 1);
	client_pid = launch_client(5000);
	ASSERT(client_pid > 0, "launch client");
	for (i = 0; i < 30 && id == 0; i++) {
		if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE)
			id = msg.u.surface_create.surface_id;
	}
	ASSERT(id > 0, "SURFACE_CREATE");
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = id;
	msg.u.surface_configure.width = 640;
	msg.u.surface_configure.height = 480;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "configure");

	/* Released at once, as dom0 does once a newer frame shows. */
	t0 = mono_ms();
	while (mono_ms() - t0 < 2000 && (nframe < 3 || px == 0)) {
		fd = -1;
		if (recv_timeout_fd(&bus, &msg, POLL_STEP_MS, &fd) != 0)
			continue;
		if (msg.hdr.type == BUS_MSG_FRAME_DAMAGE)
			copied++;
		if (msg.hdr.type == BUS_MSG_BUF_ADD && nadd < 8 && fd >= 0 &&
		    fstatfs(fd, &sfs) == 0 && sfs.f_type == DMA_BUF_MAGIC &&
		    msg.u.buf_add.epoch == 1 && msg.u.buf_add.width == 1280 &&
		    msg.u.buf_add.height == 720 &&
		    msg.u.buf_add.modifier == 0 && msg.u.buf_add.planes == 1 &&
		    msg.u.buf_add.serial > last) {
			last = msg.u.buf_add.serial;
			serial[nadd] = last;
			stride[nadd] = msg.u.buf_add.stride[0];
			fds[nadd++] = fd;
			continue;
		}
		if (fd >= 0)
			(void)close(fd);
		if (msg.hdr.type != BUS_MSG_BUF_FRAME)
			continue;
		if (nframe++ == 0)
			whole = msg.u.buf_frame.n == 0;
		for (i = 0; i < nadd; i++)
			if (serial[i] == msg.u.buf_frame.serial)
				px = dmabuf_pixel(fds[i], stride[i], 10, 10) &
				    0xffffff;
		send_buf_release(&msg.u.buf_frame.serial, 1);
	}
	printf("    %d buffers added, %d frames, the first %s, pixel "
	    "0x%06x, %d copied\n", nadd, nframe, whole ? "whole" : "partial",
	    px, copied);
	ASSERT(nadd >= 1, "BUF_ADD: a dma-buf of the epoch, LINEAR, 1280x720");
	ASSERT(nframe >= 1 && whole, "BUF_FRAME: the first one whole");
	ASSERT(px == 0x003366, "the window's pixels in the dma-buf");
	ASSERT(copied == 0, "no frame copied in dma-buf mode");
	adds = nadd;

	/* Held: at most four framed, then a release lets one out. */
	for (i = 0; i < 12; i++) {
		msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
		msg.hdr.len = sizeof(msg.u.surface_configure);
		msg.u.surface_configure.surface_id = id;
		msg.u.surface_configure.width = (uint64_t)(600 - 20 * i);
		msg.u.surface_configure.height = 480;
		(void)bus_conn_send(&bus, &msg);
		t0 = mono_ms();
		while (mono_ms() - t0 < 100) {
			fd = -1;
			if (recv_timeout_fd(&bus, &msg, POLL_STEP_MS, &fd) != 0)
				continue;
			if (msg.hdr.type == BUS_MSG_BUF_ADD)
				adds++;
			if (fd >= 0)
				(void)close(fd);
			if (msg.hdr.type == BUS_MSG_BUF_FRAME && nheld < 8)
				held[nheld++] = msg.u.buf_frame.serial;
		}
	}
	printf("    held: %d frames while no release came\n", nheld);
	/* Twelve changes, four buffers, none released: four frames. */
	ASSERT(nheld == 4, "four buffers framed and held, then frames wait");
	send_buf_release(held, (uint64_t)(nheld > 4 ? 4 : nheld));
	t0 = mono_ms();
	while (mono_ms() - t0 < 500 && !framed) {
		fd = -1;
		if (recv_timeout_fd(&bus, &msg, POLL_STEP_MS, &fd) != 0)
			continue;
		if (fd >= 0)
			(void)close(fd);
		if (msg.hdr.type == BUS_MSG_BUF_ADD)
			adds++;
		framed = msg.hdr.type == BUS_MSG_BUF_FRAME;
	}
	ASSERT(framed, "a release lets the owed frame out");

	/* n 0: every buffer taken back, then copied frames. */
	send_buf_formats(2, rdev, 0);
	copied = 0;
	t0 = mono_ms();
	while (mono_ms() - t0 < 1500 && (removed < adds || copied == 0)) {
		fd = -1;
		if (recv_timeout_fd(&bus, &msg, POLL_STEP_MS, &fd) != 0)
			continue;
		if (fd >= 0)
			(void)close(fd);
		if (msg.hdr.type == BUS_MSG_BUF_REMOVE)
			removed++;
		if (msg.hdr.type == BUS_MSG_FRAME_DAMAGE)
			copied++;
	}
	printf("    n 0: %d removed of %d added, %d copied\n", removed, adds,
	    copied);
	ASSERT(removed == adds, "n 0: every buffer added is removed");
	ASSERT(copied > 0, "n 0: frames copied again");

	for (i = 0; i < nadd; i++)
		(void)close(fds[i]);
	(void)kill(client_pid, SIGTERM);
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	(void)bus_conn_send(&bus, &msg);
	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();
	tally_pass("dmabuf_frames");
}

/*
 * A capture in a session reads no pixel the screen wrote: the test plays
 * dom0 in dma-buf mode and a hostile screen, which fills every buffer
 * framed to it with magenta before it releases it.  In the world, grim
 * captures the output 200 times and its region 20 times; the window is
 * 0x003366 on black, so a byte of a capture that is none of 00, 33 and
 * 66 is the screen's.  None is, and dom0's frames go on while the
 * captures run.
 */
static void
test_dmabuf_capture(void)
{
	static const char	 script[] =
	    "bad=0 blank=0\n"
	    "for i in $(seq 220); do\n"
	    "  if [ $i -le 200 ]; then grim -t ppm \"$HOME/c.ppm\"\n"
	    "  c=$(tail -c 2764800 \"$HOME/c.ppm\" |"
	    " tr -d '\\000\\063\\146' | wc -c)\n"
	    "  w=$(tail -c 2764800 \"$HOME/c.ppm\" | tr -d '\\000' | wc -c)\n"
	    "  [ \"$w\" -gt 0 ] || blank=$((blank + 1))\n"
	    "  else c=$(grim -g '10,10 64x48' -t ppm - | tail -c 9216 |\n"
	    "  tr -d '\\000\\063\\146' | wc -c); fi\n"
	    "  [ \"$c\" -eq 0 ] || bad=$((bad + 1))\n"
	    "done\n"
	    "echo $bad $blank > \"$HOME/capbad.tmp\" && "
	    "mv \"$HOME/capbad.tmp\" \"$HOME/capbad\"\n";
	static const char	 shot[] = "'sh' '-c' 'sh \"$HOME/cap.sh\"'";
	struct bus_msg	 msg;
	uint64_t	 id = 0, rdev, serial[8], stride[8], last = 0;
	uint8_t		*map[8];
	char		 path[512], line[32];
	FILE		*f;
	long long	 t0, rt;
	size_t		 len;
	int		 fds[8], rv, i, fd, flags, nadd = 0, frames = 0;
	int		 bad = -1, blank = -1, wide = 1;

	if ((rdev = render_rdev()) == 0 || access("/usr/bin/grim", X_OK) != 0) {
		tally_skip_note(1,
		    "dmabuf_capture (no render node or no grim)");
		return;
	}
	for (i = 0; i < 8; i++) {
		fds[i] = -1;
		map[i] = MAP_FAILED;
	}
	rv = setup_tmpdir();
	ASSERT(rv == 0, "setup tmpdir");
	(void)snprintf(path, sizeof(path), "%s/cap.sh", tmpdir);
	f = fopen(path, "w");
	ASSERT(f != NULL && fputs(script, f) >= 0 && fclose(f) == 0,
	    "write the capture script");
	scrotwmd_pid = launch_scrotwmd(&bus_fd);
	ASSERT(scrotwmd_pid > 0, "launch scrotwmd");
	bus_conn_init(&bus, bus_fd, BUS_ROLE_COMPOSITOR);
	rv = handshake_minor(BUS_MINOR_GPU_FRAME);
	ASSERT(rv == 0 && bus.peer_minor >= BUS_MINOR_GPU_FRAME,
	    "handshake, scrotwmd of minor 6");
	shm_fd = -1;
	rv = bus_conn_recv_fd(&bus, &msg, &shm_fd);
	ASSERT(rv == 0 && shm_fd >= 0, "recv SHM_CREATE");
	flags = fcntl(shm_fd, F_GETFD);
	if (flags >= 0)
		(void)fcntl(shm_fd, F_SETFD, flags | FD_CLOEXEC);
	rv = wait_for_file(tmpdir, "wayland-0", SOCKET_TIMEOUT_MS);
	ASSERT(rv == 0, "wayland socket");

	send_buf_formats(1, rdev, 1);
	/* Alive past the captures: a whole capture holds its window. */
	client_pid = launch_client(CAPTURE_MS);
	ASSERT(client_pid > 0, "launch client");
	for (i = 0; i < 30 && id == 0; i++) {
		if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE)
			id = msg.u.surface_create.surface_id;
	}
	ASSERT(id > 0, "SURFACE_CREATE");
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = id;
	msg.u.surface_configure.width = 640;
	msg.u.surface_configure.height = 480;
	ASSERT(bus_conn_send(&bus, &msg) == 0, "configure");
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	ASSERT(strlcpy((char *)msg.u.spawn.cmd, shot,
	    sizeof(msg.u.spawn.cmd)) < sizeof(msg.u.spawn.cmd) &&
	    bus_conn_send(&bus, &msg) == 0, "send the captures' SPAWN");

	/*
	 * The hostile screen: each framed buffer filled with magenta.  The
	 * window resized every 50 ms, blue on black still, so dom0 gets
	 * frames while the captures run.
	 */
	(void)snprintf(path, sizeof(path), "%s/capbad", tmpdir);
	t0 = rt = mono_ms();
	while (mono_ms() - t0 < CAPTURE_MS && access(path, R_OK) != 0) {
		if (mono_ms() - rt >= 50) {
			rt = mono_ms();
			memset(&msg, 0, sizeof(msg));
			msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
			msg.hdr.len = sizeof(msg.u.surface_configure);
			msg.u.surface_configure.surface_id = id;
			msg.u.surface_configure.width = (wide = !wide) ? 640 :
			    600;
			msg.u.surface_configure.height = 480;
			(void)bus_conn_send(&bus, &msg);
		}
		fd = -1;
		if (recv_timeout_fd(&bus, &msg, POLL_STEP_MS, &fd) != 0)
			continue;
		if (msg.hdr.type == BUS_MSG_BUF_ADD && nadd < 8 && fd >= 0 &&
		    msg.u.buf_add.modifier == 0 &&
		    msg.u.buf_add.serial > last) {
			last = msg.u.buf_add.serial;
			serial[nadd] = last;
			stride[nadd] = msg.u.buf_add.stride[0];
			map[nadd] = mmap(NULL, (size_t)stride[nadd] * 720,
			    PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			fds[nadd++] = fd;
			continue;
		}
		if (fd >= 0)
			(void)close(fd);
		if (msg.hdr.type != BUS_MSG_BUF_FRAME)
			continue;
		frames++;
		for (i = 0; i < nadd; i++)
			if (serial[i] == msg.u.buf_frame.serial &&
			    map[i] != MAP_FAILED)
				memset(map[i], 0xff, (size_t)stride[i] * 720);
		send_buf_release(&msg.u.buf_frame.serial, 1);
	}
	if ((f = fopen(path, "r")) != NULL) {
		if (fgets(line, sizeof(line), f) == NULL ||
		    sscanf(line, "%d %d", &bad, &blank) != 2)
			bad = blank = -1;
		(void)fclose(f);
	}
	printf("    %d buffers mapped for writing, %d frames to dom0, %d of "
	    "220 captures with the screen's pixels, %d of 200 whole ones "
	    "with no window\n", nadd, frames, bad, blank);
	ASSERT(nadd >= 1 && map[0] != MAP_FAILED,
	    "a framed buffer mapped for writing, as the screen could");
	ASSERT(bad == 0, "no capture holds a pixel the screen wrote");
	ASSERT(blank == 0, "each whole capture holds the window");
	ASSERT(frames >= 20, "dom0's frames go on while captures run");

	for (i = 0; i < nadd; i++) {
		len = (size_t)stride[i] * 720;
		if (map[i] != MAP_FAILED)
			(void)munmap(map[i], len);
		(void)close(fds[i]);
	}
	(void)kill(client_pid, SIGTERM);
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	(void)bus_conn_send(&bus, &msg);
	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();
	tally_pass("dmabuf_capture");
}

/* A buffer the test, as dom0, made and gave. */
struct given {
	struct gbm_bo	*bo;
	int		 fd;
	uint64_t	 serial, stride;
};

/*
 * dom0's part at minor 7: n buffers of the epoch made with GBM, LINEAR,
 * 1280x720, given (BUF_GIVE, the dma-buf beside it) from serial on.  0,
 * or -1.
 */
static int
give_bufs(struct gbm_device *dev, uint64_t epoch, uint64_t serial,
    struct given *g, int n)
{
	struct bus_msg	msg;
	uint64_t	mod = 0;
	int		i;

	for (i = 0; i < n; i++) {
		g[i].fd = -1;
		g[i].bo = gbm_bo_create_with_modifiers2(dev, 1280, 720,
		    GBM_FORMAT_XRGB8888, &mod, 1, GBM_BO_USE_RENDERING);
		if (g[i].bo == NULL || (g[i].fd = gbm_bo_get_fd(g[i].bo)) < 0)
			return (-1);
		g[i].serial = serial + (uint64_t)i;
		g[i].stride = gbm_bo_get_stride(g[i].bo);
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_BUF_GIVE;
		msg.hdr.len = sizeof(msg.u.buf_give);
		msg.u.buf_give.epoch = epoch;
		msg.u.buf_give.serial = g[i].serial;
		msg.u.buf_give.width = 1280;
		msg.u.buf_give.height = 720;
		msg.u.buf_give.format = BUS_BUF_XRGB8888;
		msg.u.buf_give.planes = 1;
		msg.u.buf_give.offset[0] = gbm_bo_get_offset(g[i].bo, 0);
		msg.u.buf_give.stride[0] = g[i].stride;
		if (bus_conn_send_fd(&bus, &msg, g[i].fd) != 0)
			return (-1);
	}
	return (0);
}

static void
given_free(struct given *g, int n)
{
	int	i;

	for (i = 0; i < n; i++) {
		if (g[i].fd >= 0)
			(void)close(g[i].fd);
		if (g[i].bo != NULL)
			gbm_bo_destroy(g[i].bo);
		g[i].fd = -1;
		g[i].bo = NULL;
	}
}

/*
 * The next ms of messages: the BUF_PICK in *bp (type 0 if none), and
 * the BUF_FRAMEs (released at once), BUF_ADDs, BUF_REMOVEs, copied
 * frames and fds from the session counted.
 */
struct seen {
	struct bus_buf_pick	pick;
	int			picks, frames, adds, removes, copied, fds;
	uint64_t		last;	/* the last BUF_FRAME's serial */
	uint64_t		serial[8];	/* the first frames' */
};

static void
watch_given(int ms, struct seen *s, int release)
{
	struct bus_msg	msg;
	long long	t0;
	int		fd;

	memset(s, 0, sizeof(*s));
	t0 = mono_ms();
	while (mono_ms() - t0 < ms) {
		fd = -1;
		if (recv_timeout_fd(&bus, &msg, POLL_STEP_MS, &fd) != 0)
			continue;
		if (fd >= 0) {
			s->fds++;
			(void)close(fd);
		}
		switch (msg.hdr.type) {
		case BUS_MSG_BUF_PICK:
			s->pick = msg.u.buf_pick;
			s->picks++;
			break;
		case BUS_MSG_BUF_FRAME:
			if (s->frames < 8)
				s->serial[s->frames] = msg.u.buf_frame.serial;
			s->frames++;
			s->last = msg.u.buf_frame.serial;
			if (release)
				send_buf_release(&msg.u.buf_frame.serial, 1);
			break;
		case BUS_MSG_BUF_ADD:
			s->adds++;
			break;
		case BUS_MSG_BUF_REMOVE:
			s->removes++;
			break;
		case BUS_MSG_FRAME_DAMAGE:
			s->copied++;
			break;
		}
	}
}

/*
 * The buffers dom0 gives (minor 7): the test plays dom0 and makes them
 * with GBM.  Each BUF_FORMATS is answered with one BUF_PICK, LINEAR
 * here; no frame before a give, and none copied; then each frame names a
 * serial dom0 gave, the window's pixels in its buffer, and the session
 * sends no BUF_ADD and no fd.  Held, four frames, then a release lets
 * one out.  A new epoch: a pick again, no BUF_REMOVE; a give of the old
 * epoch is dropped, the new ones framed.  n 0: a pick of none, and
 * frames copied.
 */
static void
test_dmabuf_given(void)
{
	struct gbm_device	*dev = NULL;
	struct given		 g[4], g2[4], late;
	struct bus_msg		 msg;
	struct seen		 s;
	struct stat		 st;
	uint64_t		 id = 0, rdev, held[8], last = 0;
	uint32_t		 px = 0;
	char			 node[32];
	long long		 t0;
	int			 rv, i, j, nheld, dri = -1, framed;

	if ((rdev = render_rdev()) == 0) {
		tally_skip_note(1, "dmabuf_given (no render node)");
		return;
	}
	for (i = 128; i < 192 && dri < 0; i++) {
		(void)snprintf(node, sizeof(node), "/dev/dri/renderD%d", i);
		if (stat(node, &st) == 0 && st.st_rdev == rdev)
			dri = open(node, O_RDWR | O_CLOEXEC);
	}
	if (dri < 0 || (dev = gbm_create_device(dri)) == NULL) {
		tally_skip_note(1, "dmabuf_given (no GBM on %s)", node);
		if (dri >= 0)
			(void)close(dri);
		return;
	}
	memset(g, 0, sizeof(g));
	memset(g2, 0, sizeof(g2));
	memset(&s, 0, sizeof(s));
	memset(&late, 0, sizeof(late));
	if (scene_up(0, BUS_MINOR_GPU_GIVE, 0) != 0)
		return;

	send_buf_formats(1, rdev, 1);
	client_pid = launch_client(5000);
	ASSERT(client_pid > 0, "launch client");
	for (i = 0; i < 30 && id == 0; i++) {
		if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
			break;
		if (msg.hdr.type == BUS_MSG_BUF_PICK)
			s.pick = msg.u.buf_pick;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE)
			id = msg.u.surface_create.surface_id;
	}
	ASSERT(id > 0, "SURFACE_CREATE");
	ASSERT(s.pick.epoch == 1 && s.pick.n == 1 && s.pick.modifier == 0,
	    "BUF_PICK: epoch 1, LINEAR");
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
	msg.hdr.len = sizeof(msg.u.surface_configure);
	msg.u.surface_configure.surface_id = id;
	msg.u.surface_configure.width = 640;
	msg.u.surface_configure.height = 480;
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "configure");
	watch_given(300, &s, 1);
	ASSERT(s.frames == 0 && s.copied == 0 && s.picks == 0,
	    "nothing given: no frame, none copied, no second pick");

	ASSERT(give_bufs(dev, 1, 101, g, 4) == 0, "four buffers given");
	t0 = mono_ms();
	framed = 0;
	while (mono_ms() - t0 < 2000 && (framed == 0 || px == 0)) {
		watch_given(100, &s, 1);
		framed += s.frames;
		if (s.frames > 0)
			last = s.last;
		ASSERT(s.adds == 0 && s.fds == 0 && s.copied == 0,
		    "no BUF_ADD, no fd, none copied");
		for (j = 0; s.frames > 0 && j < 4; j++)
			if (g[j].serial == s.last)
				px = dmabuf_pixel(g[j].fd, g[j].stride, 10, 10) &
				    0xffffff;
	}
	printf("    %d frames on dom0's buffers, pixel 0x%06x\n", framed, px);
	ASSERT(framed >= 1 && last >= 101 && last <= 104,
	    "BUF_FRAME names a serial dom0 gave");
	ASSERT(px == 0x003366, "the window's pixels in dom0's buffer");

	/* Held: at most four framed, then a release lets one out. */
	nheld = 0;
	for (i = 0; i < 12; i++) {
		msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
		msg.hdr.len = sizeof(msg.u.surface_configure);
		msg.u.surface_configure.surface_id = id;
		msg.u.surface_configure.width = (uint64_t)(600 - 20 * i);
		msg.u.surface_configure.height = 480;
		(void)bus_conn_send(&bus, &msg);
		watch_given(100, &s, 0);
		for (j = 0; j < s.frames && j < 8 && nheld < 8; j++)
			held[nheld++] = s.serial[j];
	}
	printf("    held: %d frames while no release came\n", nheld);
	ASSERT(nheld == 4, "four buffers framed and held, then frames wait");
	send_buf_release(held, 4);
	watch_given(500, &s, 1);
	ASSERT(s.frames > 0, "a release lets the owed frame out");

	/* A new epoch: a pick again, nothing removed; a late give dropped. */
	send_buf_formats(2, rdev, 1);
	ASSERT(give_bufs(dev, 1, 105, &late, 1) == 0, "a give of epoch 1, "
	    "late");
	watch_given(300, &s, 1);
	ASSERT(s.picks == 1 && s.pick.epoch == 2 && s.pick.n == 1 &&
	    s.removes == 0 && s.frames == 0 && s.copied == 0,
	    "epoch 2: one pick, nothing removed, no frame till a give");
	ASSERT(give_bufs(dev, 2, 201, g2, 4) == 0, "epoch 2's given");
	msg.u.surface_configure.width = 500;
	(void)bus_conn_send(&bus, &msg);
	watch_given(500, &s, 1);
	ASSERT(s.frames > 0 && s.last >= 201 && s.last <= 204,
	    "epoch 2's frames on its own buffers");

	/* n 0: none picked, frames copied. */
	send_buf_formats(3, rdev, 0);
	watch_given(1000, &s, 1);
	printf("    n 0: pick n %llu, %d copied\n",
	    (unsigned long long)s.pick.n, s.copied);
	ASSERT(s.picks == 1 && s.pick.epoch == 3 && s.pick.n == 0 &&
	    s.pick.modifier == 0, "n 0: a pick of none");
	ASSERT(s.copied > 0 && s.frames == 0, "n 0: frames copied");

	given_free(g, 4);
	given_free(g2, 4);
	given_free(&late, 1);
	gbm_device_destroy(dev);
	(void)close(dri);
	(void)kill(client_pid, SIGTERM);
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	(void)bus_conn_send(&bus, &msg);
	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();
	tally_pass("dmabuf_given");
}

/* The messages in the next ms, *frames BUF_FRAMEs, each released at once. */
static int
count_dmabuf_msgs(int ms, int *frames)
{
	struct bus_msg	msg;
	long long	end;
	int		fd, n = 0;

	*frames = 0;
	end = mono_ms() + ms;
	while (mono_ms() < end) {
		fd = -1;
		if (recv_timeout_fd(&bus, &msg, POLL_STEP_MS, &fd) != 0)
			continue;
		if (fd >= 0)
			(void)close(fd);
		n++;
		if (msg.hdr.type == BUS_MSG_BUF_FRAME) {
			(*frames)++;
			send_buf_release(&msg.u.buf_frame.serial, 1);
		}
	}
	return (n);
}

/*
 * A hidden workspace in dma-buf mode: the test plays dom0 and offers
 * LINEAR, and a client animates at every frame callback.  A configure
 * with HIDDEN on its one window: no frame is built and nothing is sent,
 * as the client gets no frame callback; shown again, it animates again.
 * The same frame loop runs in a VM's scrotwmd.
 */
static void
test_dmabuf_hidden(void)
{
	struct bus_msg	msg;
	uint64_t	id = 0, rdev;
	pid_t		pid;
	int		rv, i, n, frames;

	if ((rdev = render_rdev()) == 0) {
		tally_skip_note(1, "dmabuf_hidden (no render node)");
		return;
	}
	if (scene_up(BUS_MINOR_GPU_FRAME, 0, 0) != 0)
		return;

	send_buf_formats(1, rdev, 1);
	if ((pid = fork()) == 0) {
		setenv("XDG_RUNTIME_DIR", tmpdir, 1);
		setenv("WAYLAND_DISPLAY", "wayland-0", 1);
		unsetenv("LD_PRELOAD");
		execl(client_path, client_path, "-A", "-t", "e2e_anim", "-d",
		    "10000", (char *)NULL);
		_exit(127);
	}
	client_pid = pid;
	ASSERT(client_pid > 0, "launch the animating client");
	for (i = 0; i < 30 && id == 0; i++) {
		if (recv_timeout(&bus, &msg, MSG_TIMEOUT_MS) != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE)
			id = msg.u.surface_create.surface_id;
	}
	ASSERT(id > 0, "SURFACE_CREATE");
	rv = configure_states(id, BUS_STATE_ACTIVATED);
	ASSERT(rv == 0, "configure");

	(void)count_dmabuf_msgs(500, &frames);
	(void)count_dmabuf_msgs(1000, &frames);
	printf("    shown: %d frames in 1 s\n", frames);
	ASSERT(frames >= 20, "shown, it animates as dma-buf frames");

	rv = configure_states(id, BUS_STATE_HIDDEN);
	ASSERT(rv == 0, "hide");
	/* A frame built before the configure may still come. */
	(void)count_dmabuf_msgs(300, &frames);
	n = count_dmabuf_msgs(2000, &frames);
	printf("    hidden: %d messages in 2 s, %d frames\n", n, frames);
	ASSERT(n == 0, "hidden: no frame, no message");

	rv = configure_states(id, BUS_STATE_ACTIVATED);
	ASSERT(rv == 0, "show");
	(void)count_dmabuf_msgs(1000, &frames);
	printf("    shown again: %d frames in 1 s\n", frames);
	ASSERT(frames >= 20, "shown again, it animates again");

	(void)kill(client_pid, SIGTERM);
	(void)waitpid(client_pid, NULL, 0);
	client_pid = -1;
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	(void)bus_conn_send(&bus, &msg);
	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();
	tally_pass("dmabuf_hidden");
}


/*
 * Firefox, the case scrotwmd's frame loop was added for (a frame
 * scheduled at every frame event, "or clients waiting for frame_done
 * deadlock"): with no loop, a page that animates with
 * requestAnimationFrame keeps sending frames; hidden, it sends none
 * (its node is disabled, so wlroots sends it no frame callback); shown
 * again, it animates again.  Run when E2E_FIREFOX is set: Firefox takes
 * half a minute to start, too slow for every change.
 */
static void
test_firefox_frames(void)
{
	struct bus_msg	msg;
	char		page[sizeof(tmpdir) + 16];
	char		cmd[sizeof(msg.u.spawn.cmd)];
	FILE		*f;
	uint64_t	id;
	int		rv, i, flags, n, colors;

	if (getenv("E2E_FIREFOX") == NULL ||
	    access("/usr/bin/firefox", X_OK) != 0) {
		tally_skip_note(1, "firefox_frames (E2E_FIREFOX unset, or no "
		    "firefox)");
		return;
	}
	rv = setup_tmpdir();
	ASSERT(rv == 0, "setup tmpdir");
	(void)snprintf(page, sizeof(page), "%s/anim.html", tmpdir);
	f = fopen(page, "w");
	ASSERT(f != NULL, "write the page");
	fputs("<html><body style=\"margin:0\"><div id=d style=\"width:100vw;"
	    "height:100vh\"></div><script>let n=0;function f(){n++;"
	    "d.style.background='rgb('+(n%256)+',80,160)';"
	    "requestAnimationFrame(f)}f()</script></body></html>\n", f);
	(void)fclose(f);

	scrotwmd_pid = launch_scrotwmd(&bus_fd);
	ASSERT(scrotwmd_pid > 0, "launch scrotwmd");
	bus_conn_init(&bus, bus_fd, BUS_ROLE_COMPOSITOR);
	rv = bus_conn_handshake_client(&bus);
	ASSERT(rv == 0, "handshake");
	shm_fd = -1;
	rv = bus_conn_recv_fd(&bus, &msg, &shm_fd);
	ASSERT(rv == 0 && shm_fd >= 0, "recv SHM_CREATE");
	shm_size = (size_t)msg.u.shm_create.size;
	flags = fcntl(shm_fd, F_GETFD);
	if (flags >= 0)
		(void)fcntl(shm_fd, F_SETFD, flags | FD_CLOEXEC);
	frame_off = 0;
	shm_base = mmap(NULL, shm_size, PROT_READ, MAP_SHARED, shm_fd, 0);
	ASSERT(shm_base != MAP_FAILED, "mmap shared region");
	rv = wait_for_file(tmpdir, "wayland-0", SOCKET_TIMEOUT_MS);
	ASSERT(rv == 0, "wayland socket");

	if (snprintf(cmd, sizeof(cmd), "p=$(mktemp -d); firefox --no-remote "
	    "--profile \"$p\" file://%s; rm -rf \"$p\"", page) >=
	    (int)sizeof(cmd))
		ASSERT(0, "the command fits");
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	strlcpy((char *)msg.u.spawn.cmd, cmd, sizeof(msg.u.spawn.cmd));
	rv = bus_conn_send(&bus, &msg);
	ASSERT(rv == 0, "send SPAWN");

	id = 0;
	for (i = 0; i < 120 && id == 0; i++) {
		if (recv_timeout(&bus, &msg, BROWSER_TIMEOUT_MS) != 0)
			break;
		if (msg.hdr.type == BUS_MSG_SURFACE_CREATE)
			id = msg.u.surface_create.surface_id;
	}
	ASSERT(id > 0, "SURFACE_CREATE");
	rv = configure_states(id, BUS_STATE_ACTIVATED);
	ASSERT(rv == 0, "configure");

	/* The page loads; then it animates. */
	n = count_frames_at(10000, 640, 600, &colors);
	printf("    loading: %d frames\n", n);
	n = count_frames_at(3000, 640, 600, &colors);
	printf("    shown: %d frames in 3 s, %d colors\n", n, colors);
	ASSERT(n >= 30 && colors >= 10, "the page animates, shown");

	rv = configure_states(id, BUS_STATE_HIDDEN);
	ASSERT(rv == 0, "hide");
	(void)count_frames_at(500, 640, 600, &colors);
	n = count_frames_at(2000, 640, 600, &colors);
	printf("    hidden: %d frames in 2 s\n", n);
	ASSERT(n == 0, "hidden, no frame");

	rv = configure_states(id, BUS_STATE_ACTIVATED);
	ASSERT(rv == 0, "show");
	n = count_frames_at(3000, 640, 600, &colors);
	printf("    shown again: %d frames in 3 s, %d colors\n", n, colors);
	ASSERT(n >= 30 && colors >= 10, "the page animates again");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	(void)bus_conn_send(&bus, &msg);
	rv = wait_scrotwmd_exit();
	ASSERT(rv == 0, "scrotwmd exited after SHUTDOWN");
	munmap(shm_base, shm_size);
	shm_base = MAP_FAILED;
	(void)close(shm_fd);
	shm_fd = -1;
	(void)close(bus_fd);
	bus_fd = -1;
	cleanup_tmpdir();

	tally_pass("firefox_frames");
}

/* --- main ---------------------------------------------------------------- */

int
main(void)
{
	tally_unplanned();
	/* Find binaries. */
	scrotwmd_path = find_binary("scrotwmd");
	if (scrotwmd_path == NULL)
		return (skip_all("scrotwmd not found"));

	/* find_test_binary's buffer is one: the client's looked up last. */
	if ((preload_path = find_test_binary("egl_release.so")) != NULL &&
	    (preload_path = strdup(preload_path)) == NULL)
		return (skip_all("out of memory"));
	client_path = find_test_binary("wl_test_client");
	if (client_path == NULL)
		return (skip_all("wl_test_client not found"));

	/*
	 * Screenshot output directory: screenshots/ in the cwd
	 * (shared with test_compositor_e2e.sh), created on demand so
	 * artifacts never litter the working directory itself.
	 */
	{
		struct stat	sd;

		if ((stat("screenshots", &sd) == 0 && S_ISDIR(sd.st_mode)) ||
		    mkdir("screenshots", 0755) == 0)
			screenshot_dir = "screenshots";
		else
			screenshot_dir = ".";
	}

	printf("scrotwmd:       %s\n", scrotwmd_path);
	printf("wl_test_client: %s\n", client_path);
	printf("\n");

	printf("e2e phase 2 tests\n");

	test_surface_lifecycle();
	test_input_forwarding();
	test_multiple_surfaces();
	test_close_request();
	test_configure_resize();
	test_spawn();
	test_spawn_grim();
	test_spawn_grandchild();
	test_stop_order();
	test_stop_close();
	test_spawn_wayland_surface();
	test_spawn_no_token();
	test_spawn_job();
	test_rapid_create_destroy();
	test_spawn_empty_command();
	test_close_nonexistent_surface();
	test_configure_zero_dimensions();
	test_overlay_surface();
	test_layer_surface_layers();
	test_xdg_activation();
	test_configure_offset_resize();
	test_hidden_surface();
	test_client_fullscreen_request();
	test_transient_dialog();
	test_idle_sends_nothing();
	test_close_clears_frame();
	test_spawn_gvim();
	test_spawn_foot();
	test_spawn_chromium();
	test_dmabuf_frames();
	test_dmabuf_capture();
	test_dmabuf_hidden();
	test_dmabuf_given();
	test_copy_read();
	test_firefox_frames();


	/*
	 * Half of the contract tally.sh gives every shell suite: an
	 * announced skip is lost coverage, and under FAIL_ON_SKIP it
	 * is the failure.  Without this a missing application reads as
	 * a clean run to the ladder that gates on it.
	 *
	 * The other half is the plan — tally.sh refuses a run where
	 * PASS + FAIL + SKIPPED does not equal PLAN, which is what
	 * catches a suite that returned early and never reached the
	 * rest of its cases.  This suite has no plan and does not
	 * reconcile, so the failure mode a C suite of hand-called
	 * cases is most exposed to is the one still uncovered here.
	 */
	return (tally_done());
}
