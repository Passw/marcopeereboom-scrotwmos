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
 * vm_wire_test — the host end of the wire, and the
 * launcher of it.
 *
 *   vm_wire_test <socket>   connect to qemu's virtconsole chardev
 *                           (the oracle where swm-vmm cannot
 *                           run) and speak the bus: HELLO, PING.
 *   vm_wire_test -s         a VM is a session: launch swm-vmm through
 *                           the none driver exactly as the compositor
 *                           would — socketpair, -f <fd> — speak the
 *                           bus, SHUTDOWN, destroy.
 *   vm_wire_test -s -k      the same, but kill -9 the VMM after the
 *                           handshake: the bus must read EOF, nothing
 *                           else.  Death is contained, not fatal.
 *   vm_wire_test -s -K kernel [-I initrd]
 *                           the same under a kernel file and its
 *                           initramfs, which the none driver opens
 *                           and hashes as the launcher of a VM
 *                           session does; its record lands on stderr
 *                           and the VMM holds the bytes to it.
 *   vm_wire_test -s -V addr [-D disk]
 *                           the same with the whole GPU at addr, on
 *                           vfio-pci, as the monitor will give it:
 *                           /dev/vfio and its group opened here, so
 *                           as root (regress/vfio_start.sh, WIRE=);
 *                           -D the guest's disk, its root.
 *   vm_wire_test -s -W      the same with no GPU device: the guest's
 *                           compositor maps the pixel window.
 *   vm_wire_test -s -C path the same with no VM: the compositor at path
 *                           (scrotwmd) run on the host through the none
 *                           driver, its bus spoken to as a container's:
 *                           HELLO, then its SHM_CREATE, the window it
 *                           made (regress/vfio_start.sh).
 *   vm_wire_test -s -G path -R fd
 *                           the same on a 3D path, its socket to
 *                           vmm-gfx on fd: the fake vmm-gfx runs this
 *                           with the other end (test_vm_gpu.sh).
 *   vm_wire_test -s -G nctx -R fd -S node -K screen-blob
 *                           the same on the screen VM's image, its
 *                           vmm-gfx the real one with its frame and
 *                           import channels (vgfx_fake -g -s), spoken
 *                           to as dom0 speaks to the screen
 *                           (screen_d0.c): an import of node's GPU
 *                           drawn, its frames read back.
 *   vm_wire_test -s -H      the same, holding after the handshake —
 *                           "WIRE HOLDING", the VMM alive and served
 *                           — until an empty line on stdin lets it go:
 *                           the harness inspects a running VMM.  A
 *                           line "WxH" meanwhile is sent as the
 *                           session's OUTPUT_SIZE, a frame for the
 *                           guest's compositor to draw, and a line
 *                           "spawn cmd" as a SPAWN; the bus is read
 *                           as dom0 reads it, and the frames in the
 *                           pixel window said (hold_session).
 *                           With -k, let go, the VMM is killed as
 *                           -k says: its mappings live (test_vm_gpu.sh
 *                           leg 13).
 *   vm_wire_test -B n       swm-vmm -T on the netvm blob, spoken to
 *                           as its compositor: n rounds of NET_PORT_ADD
 *                           and NET_PORT_DEL of tag 1, the DEL timed to
 *                           its NET_PORT_DROPPED; min, p50, p99, max.
 *   vm_wire_test -0 fds cmd ...
 *                           run cmd with a socket, one end of a
 *                           socketpair that takes descriptors, on each
 *                           fd named in fds, one digit each ("1",
 *                           "012", "9"), what it writes there relayed
 *                           to our stdout, and exit with its status:
 *                           swm-vmm -T must refuse to start with one
 *                           for stdio, as its filter lets sendmsg
 *                           through, or for its bus; and a monitor
 *                           under it must start its trunk with no
 *                           socket there.
 *   vm_wire_test -P vmm-args ...
 *                           swm-vmm with vmm-args and -f <our bus>: the
 *                           pixel window taken, nothing said to a guest
 *                           that runs no agent, and when the VMM has
 *                           exited its status and the window's first
 *                           640x480 pixels (test_vm_gpu.sh).
 *
 * Exit 0 is the verdict.  The VMM inherits our stdout, so its serial
 * console lands in whatever log the harness gave us.
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"
#include "lib/libsession/driver.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/net_tap.h"
#include "lib/libsession/session_uid.h"

#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "lib/libcompat/strl.h"
#include <unistd.h>

#ifdef VM_D0
#include "vm_d0.h"
#else
/* vm_wire_test alone shows nothing: the stand-in is vm_d0's (vm_d0.c). */
static int d0_open(void) { return (-1); }
static void d0_frame(void) { }
static void d0_tick(const uint8_t *win, size_t winlen, uint64_t w,
    uint64_t h, uint64_t stride) { }
static int d0_line(const char *line) { return (0); }
#endif
#ifdef SCREEN_D0
#include "screen_d0.h"
#else
/* The screen's dom0 is screen_d0's (screen_d0.c); this build has none. */
static int screen_d0(struct bus_conn *conn, const char *node) { return (1); }
#endif

#define EOF_WAIT_MS	10000	/* a dead VMM's socket closes at once */
#define DESTROY_MS	10000	/* TERM, then this, then KILL */
#define SHUTDOWN_GRACE_MS 2000	/* the contract: SHUTDOWN, a deadline, TERM */
#define VGPU_PX_W	640	/* vgpu_client's frame (-P) */
#define VGPU_PX_H	480
#define PROLOGUE_MS	10000	/* -P: the VMM's pixel window, sent at once */
#define PIXELS_WAIT_MS	120000	/* -P: the VMM's run, then TERM */
#define WIRE_ARGV_MAX	40	/* -P: swm-vmm's argv */
#define BUS_PAUSE_MS	1000	/* -P: the bus unread from its first byte */
#define HOLD_SURFACES	8	/* -H: the windows a guest makes, configured */
#define HOLD_OUT_W	1920	/* -H: the output until an OUTPUT_SIZE, */
#define HOLD_OUT_H	1080	/* scrotwmd's DEFAULT_WIDTH x DEFAULT_HEIGHT */

/*
 * The grace is a contract constant, not a truth: a loaded box can
 * stall the guest past it, and the signals harness wants it at zero
 * to land TERM mid-SHUTDOWN on purpose.  SWM_SHUTDOWN_GRACE_MS
 * overrides; absent or unparsable means the default.
 */
static int
shutdown_grace(void)
{
	const char	*s;
	char		*end;
	long		 v;

	s = getenv("SWM_SHUTDOWN_GRACE_MS");
	if (s == NULL || *s == '\0')
		return (SHUTDOWN_GRACE_MS);
	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v < 0 || v > 60000)
		return (SHUTDOWN_GRACE_MS);
	return ((int)v);
}

/* build/regress/vm_wire_test -> build/vmm/swm-vmm, no PATH search. */
static void
find_vmm(char *buf, size_t len)
{
	ssize_t	n;
	char	*p;
	int	 i;

	n = readlink("/proc/self/exe", buf, len - 1);
	if (n <= 0)
		errx(1, "cannot resolve own path");
	buf[n] = '\0';
	for (i = 0; i < 3; i++) {
		p = strrchr(buf, '/');
		if (p == NULL)
			errx(1, "unexpected binary location");
		*p = '\0';
	}
	if (strlcat(buf, "/build/vmm/swm-vmm", len) >= len)
		errx(1, "vmm path too long");
}

/*
 * A VM session opens with a prologue the guest knows nothing about:
 * the VMM hands over the pixel window before the guest exists.  A
 * throwaway connection reads it, so the real one starts fresh on the
 * guest's own sequence numbering.  Returns the descriptor, or -1.
 */
static int
take_fb_prologue(int fd)
{
	struct bus_conn	pro;
	struct bus_msg	msg;
	int		fbfd;

	bus_conn_init(&pro, fd, BUS_ROLE_COMPOSITOR);
	if (bus_conn_recv_fd(&pro, &msg, &fbfd) != 0)
		return (-1);
	if (msg.hdr.type != BUS_MSG_SHM_CREATE) {
		if (fbfd >= 0)
			(void)close(fbfd);
		return (-1);
	}
	return (fbfd);
}

/*
 * The n windows in sid tiled as a tiling dom0 tiles them: side by side,
 * each the output's height and an n-th of its width, tiled and active as
 * swm-wl says (wl_session.c); one window, the whole output at 0,0.
 */
static void
hold_configure(struct bus_conn *conn, const uint64_t *sid, int n,
    uint32_t ow, uint32_t oh)
{
	struct bus_msg	msg;
	int		i;

	for (i = 0; i < n; i++) {
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_SURFACE_CONFIGURE;
		msg.hdr.len = sizeof(msg.u.surface_configure);
		msg.u.surface_configure.surface_id = sid[i];
		msg.u.surface_configure.x = (uint64_t)ow * i / n;
		msg.u.surface_configure.width = (uint64_t)ow * (i + 1) / n -
		    (uint64_t)ow * i / n;
		msg.u.surface_configure.height = oh;
		msg.u.surface_configure.states = BUS_STATE_TILED |
		    BUS_STATE_ACTIVATED;
		if (bus_conn_send(conn, &msg) != 0)
			errx(1, "send SURFACE_CONFIGURE failed");
	}
}

/* A SPAWN of cmd, said. */
static void
hold_spawn(struct bus_conn *conn, const char *cmd)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SPAWN;
	msg.hdr.len = sizeof(msg.u.spawn);
	if (strlcpy((char *)msg.u.spawn.cmd, cmd, BUS_SPAWN_CMD_MAX) >=
	    BUS_SPAWN_CMD_MAX)
		errx(1, "hold: spawn: the command is too long");
	if (bus_conn_send(conn, &msg) != 0)
		errx(1, "send SPAWN failed");
	printf("WIRE SPAWN %s\n", cmd);
	(void)fflush(stdout);
}

/*
 * The center pixel of a w x h frame at stride in the window, its color
 * alone in *px: 0 when the frame does not fit the window.
 */
static int
hold_center(const uint8_t *win, size_t winlen, uint64_t w, uint64_t h,
    uint64_t stride, uint32_t *px)
{
	uint64_t	off;

	if (w == 0 || h == 0 || w > UINT32_MAX / 4 || stride < w * 4 ||
	    h > winlen / stride)
		return (0);
	off = h / 2 * stride + w / 2 * 4;
	memcpy(px, win + off, sizeof(*px));
	*px &= 0xffffff;
	return (1);
}

/*
 * -H: the harness looks at the running VMM.  From stdin, a line at a
 * time: "WxH" is the session's OUTPUT_SIZE, sent, and each window the
 * guest made configured to it; "spawn cmd" is a SPAWN of cmd in the
 * session; an empty line, or stdin's end, lets go.  Meanwhile the bus is
 * read as dom0 reads it: the windows the guest makes are tiled across
 * the output (hold_configure), one window the whole output at 0,0, and
 * each FRAME_DAMAGE's frame is in the pixel window; its size and center
 * pixel are said when either changes,
 *
 *	WIRE FRAME WxH center 0xRRGGBB
 *
 * and as we let go, what the window holds then: the last frame's size
 * and center pixel, read again, and how many frames came,
 *
 *	WIRE LAST FRAME WxH center 0xRRGGBB, N frames
 *
 * A bus that ends is said once, WIRE BUS EOF, and not read again.  Built
 * as vm_d0, the stand-in for dom0 (vm_d0.c) also shows the window at its
 * own output frames, and takes its own lines from stdin ("mark",
 * "count ...").
 */
static void
hold_session(struct bus_conn *conn, int fbfd)
{
	struct bus_msg	 msg;
	struct pollfd	 pfd[3];
	struct stat	 st;
	uint64_t	 sid[HOLD_SURFACES], frames = 0;
	uint64_t	 w = 0, h = 0, stride = 0;
	uint32_t	 ow = HOLD_OUT_W, oh = HOLD_OUT_H, px, last = ~0U;
	uint8_t		*win = NULL;
	const uint8_t	*fr = NULL;	/* the frame FRAME_DAMAGE named */
	size_t		 winlen = 0, frlen = 0, n = 0;
	char		 line[BUS_SPAWN_CMD_MAX + 8], b;
	int		 i, nsid = 0, bus = 1, rc, d0;

	if (fbfd >= 0 && fstat(fbfd, &st) == 0 && st.st_size > 0) {
		winlen = (size_t)st.st_size;
		if ((win = mmap(NULL, winlen, PROT_READ, MAP_SHARED, fbfd,
		    0)) == MAP_FAILED)
			win = NULL;
	}
	if (bus_conn_set_nonblock(conn) != 0)
		err(1, "hold: the bus nonblocking");
	d0 = d0_open();
	printf("WIRE HOLDING\n");
	(void)fflush(stdout);
	for (;;) {
		pfd[0].fd = STDIN_FILENO;
		pfd[0].events = POLLIN;
		pfd[1].fd = bus ? conn->fd : -1;
		pfd[1].events = POLLIN;
		pfd[2].fd = d0;
		pfd[2].events = POLLIN;
		if (poll(pfd, 3, -1) == -1) {
			if (errno == EINTR)
				continue;
			err(1, "hold: poll");
		}
		while (bus && (pfd[1].revents & (POLLIN | POLLHUP))) {
			if ((rc = bus_conn_recv_nb(conn, &msg)) == 1)
				break;
			if (rc == -1) {
				printf("WIRE BUS EOF\n");
				(void)fflush(stdout);
				bus = 0;
				break;
			}
			if (msg.hdr.type == BUS_MSG_SURFACE_CREATE &&
			    nsid < HOLD_SURFACES) {
				sid[nsid++] = msg.u.surface_create.surface_id;
				hold_configure(conn, sid, nsid, ow, oh);
			} else if (msg.hdr.type == BUS_MSG_SURFACE_DESTROY) {
				for (i = 0; i < nsid; i++)
					if (sid[i] ==
					    msg.u.surface_destroy.surface_id)
						sid[i] = sid[--nsid];
				hold_configure(conn, sid, nsid, ow, oh);
			} else if (msg.hdr.type == BUS_MSG_FRAME_DAMAGE &&
			    win != NULL) {
				/* Where it says, as dom0 reads it. */
				if (bus_msg_validate_frame_damage(
				    &msg.u.frame_damage, winlen) != 0)
					errx(1, "hold: a FRAME_DAMAGE outside "
					    "the window");
				fr = win + msg.u.frame_damage.buf_offset;
				frlen = winlen - msg.u.frame_damage.buf_offset;
				w = msg.u.frame_damage.width;
				h = msg.u.frame_damage.height;
				stride = msg.u.frame_damage.stride;
				frames++;
				d0_frame();
				if (!hold_center(fr, frlen, w, h, stride,
				    &px) || px == last)
					continue;
				last = px;
				printf("WIRE FRAME %llux%llu center 0x%06x\n",
				    (unsigned long long)w,
				    (unsigned long long)h, px);
				(void)fflush(stdout);
			}
		}
		/* After the bus: a frame in the window has its FRAME_DAMAGE read. */
		if (pfd[2].revents & POLLIN)
			d0_tick(fr, frlen, w, h, stride);
		if (!(pfd[0].revents & (POLLIN | POLLHUP)))
			continue;
		if (read(STDIN_FILENO, &b, 1) != 1 || (b == '\n' && n == 0))
			break;
		if (b != '\n') {
			if (n < sizeof(line) - 1)
				line[n++] = b;
			continue;
		}
		line[n] = '\0';
		n = 0;
		if (d0_line(line))
			continue;
		if (strncmp(line, "spawn ", 6) == 0) {
			hold_spawn(conn, line + 6);
			continue;
		}
		if (sscanf(line, "%ux%u", &ow, &oh) != 2)
			errx(1, "hold: not WxH or spawn: %s", line);
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = BUS_MSG_OUTPUT_SIZE;
		msg.hdr.len = sizeof(msg.u.output_size);
		msg.u.output_size.width = ow;
		msg.u.output_size.height = oh;
		if (bus_conn_send(conn, &msg) != 0)
			errx(1, "send OUTPUT_SIZE failed");
		printf("WIRE OUTPUT_SIZE %ux%u\n", ow, oh);
		(void)fflush(stdout);
		hold_configure(conn, sid, nsid, ow, oh);
	}
	if (fr != NULL && hold_center(fr, frlen, w, h, stride, &px)) {
		printf("WIRE LAST FRAME %llux%llu center 0x%06x, %llu frames\n",
		    (unsigned long long)w, (unsigned long long)h, px,
		    (unsigned long long)frames);
		(void)fflush(stdout);
	}
	if (win != NULL)
		(void)munmap(win, winlen);
}

/*
 * The bus, client side: the fb prologue, then HELLO, then PING.  A
 * session that is no VM (daemon) has no prologue: its compositor makes
 * the pixel window and sends its SHM_CREATE after HELLO.  The pixel
 * window, or -1: the caller's to close.
 */
static int
speak(struct bus_conn *conn, int daemon)
{
	struct bus_msg	msg;
	int		fbfd = -1;

	if (!daemon && (fbfd = take_fb_prologue(conn->fd)) >= 0)
		printf("WIRE FB-WINDOW-OK\n");
	if (bus_conn_handshake_client(conn) != 0)
		errx(1, "handshake failed");
	if (daemon && bus_conn_recv_fd(conn, &msg, &fbfd) == 0) {
		if (msg.hdr.type == BUS_MSG_SHM_CREATE && fbfd >= 0)
			printf("WIRE FB-WINDOW-OK\n");
		else if (fbfd >= 0) {
			(void)close(fbfd);
			fbfd = -1;
		}
	}
	printf("WIRE HANDSHAKE-OK (peer v%u.%u)\n",
	    (unsigned)conn->peer_major, (unsigned)conn->peer_minor);
	if (bus_conn_ping(conn) != 0)
		errx(1, "ping failed");
	printf("WIRE PONG-OK\n");
	(void)fflush(stdout);
	return (fbfd);
}

/*
 * The peer is gone when its socket reads EOF; bounded, never assumed.
 * With drain, what it sent before it went is read and dropped first, as
 * dom0 reads a session's bus to its end: a guest that drew on after a
 * hold was let go has frames still in the socket.
 */
static int
wait_eof(int fd, int drain)
{
	struct pollfd	pfd;
	char		b[4096];
	ssize_t		n;
	int		i;

	for (i = 0; i < EOF_WAIT_MS / 100; i++) {
		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, 100) == 0)
			continue;
		n = read(fd, b, drain ? sizeof(b) : 1);
		if (n == 0)
			return (1);
		if (!drain || (n == -1 && errno != EAGAIN && errno != EINTR))
			return (0);
	}
	return (0);
}

static int
run_socket(const char *path)
{
	struct sockaddr_un	 sun;
	struct bus_conn		 conn;
	int			 fd, fbfd;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd == -1)
		err(1, "socket");
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	if (strlcpy(sun.sun_path, path, sizeof(sun.sun_path)) >=
	    sizeof(sun.sun_path))
		errx(1, "socket path too long");
	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0)
		err(1, "connect %s", path);
	bus_conn_init(&conn, fd, BUS_ROLE_COMPOSITOR);
	if ((fbfd = speak(&conn, 0)) >= 0)
		(void)close(fbfd);
	(void)close(fd);
	return (0);
}

/* The IOMMU group of the PCI function addr, opened as /dev/vfio/<n>. */
static int
vfio_group_open(const char *addr)
{
	char	path[PATH_MAX], link[PATH_MAX], *p;
	ssize_t	n;

	(void)snprintf(path, sizeof(path),
	    "/sys/bus/pci/devices/%s/iommu_group", addr);
	if ((n = readlink(path, link, sizeof(link) - 1)) <= 0)
		return (-1);
	link[n] = '\0';
	if ((p = strrchr(link, '/')) == NULL)
		return (-1);
	(void)snprintf(path, sizeof(path), "/dev/vfio/%s", p + 1);
	return (open(path, O_RDWR | O_CLOEXEC));
}

/*
 * A VM is a session.  The none driver does what the monitor's recipe
 * will do without the cgroup and identity: socketpair, fork, exec
 * swm-vmm -f <fd>.  Then the compositor's side of the contract:
 * SHUTDOWN over the bus, destroy (TERM, deadline, KILL), EOF.
 */
static int
run_session(int kill9, int hold, int window, const char *kpath,
    const char *ipath, const char *gpu, int gfx, const char *vfio,
    const char *disk, const char *daemon, const char *screen)
{
	static char			 vmm[PATH_MAX];
	const struct session_driver	*d = &session_driver_none;
	struct session_config		 cfg;
	struct rlimit			 memlock;
	struct bus_conn			 conn;
	struct bus_msg			 msg;
	struct timespec			 t0, t1;
	long long			 ms;
	pid_t				 pid;
	int				 fbfd, src = 0;

	find_vmm(vmm, sizeof(vmm));
	memset(&cfg, 0, sizeof(cfg));
	cfg.name = "wire";
	cfg.rootfs = "/";
	cfg.daemon_path = vmm;
	cfg.net = SESSION_NET_HOST;
	cfg.kind = SESSION_KIND_VM;
	cfg.session_uid = SESSION_UID_FLOOR;	/* said, not folded */
	cfg.kernel_path = kpath;
	cfg.initrd_path = ipath;
	cfg.disk_path = disk;
	if (daemon != NULL) {
		/* No VM: the session's compositor itself, on the host. */
		cfg.kind = SESSION_KIND_DAEMON;
		cfg.daemon_path = daemon;
	}
	if (vfio != NULL) {
		cfg.vfio_container = open("/dev/vfio/vfio", O_RDWR | O_CLOEXEC);
		cfg.vfio_group[0] = vfio_group_open(vfio);
		cfg.vfio_fns = vfio;
		/*
		 * The pin of guest RAM for the device's DMA, as the
		 * launcher's child sets it (session.c): the none driver
		 * runs no such child, so this process, still root, does.
		 */
		memlock.rlim_cur = memlock.rlim_max = SESSION_VM_RAM_DEFAULT;
		if (setrlimit(RLIMIT_MEMLOCK, &memlock) != 0)
			err(1, "-V %s: RLIMIT_MEMLOCK", vfio);
		if (cfg.vfio_container < 0 || cfg.vfio_group[0] < 0)
			err(1, "-V %s: /dev/vfio", vfio);
	}
	if (window)
		cfg.vm_gpu = "";	/* no GPU device: the window */
	else if (gpu != NULL) {
		/* A 3D path, its peer the fake vmm-gfx (test_vm_gpu.sh). */
		cfg.vm_gpu = gpu;
		cfg.gfx_fd = gfx;
	}
	if (d->init() != 0)
		errx(1, "driver init failed");
	pid = d->create(&cfg);
	if (pid <= 0)
		err(1, "create failed");
	/* The VMM holds the socket now: its hang-up is the peer's end. */
	if (cfg.gfx_fd > 0)
		(void)close(cfg.gfx_fd);
	printf("WIRE SESSION pid %d bus fd %d\n", (int)pid, cfg.bus_fd);
	/* The uid the launcher handed the VMM: what the guest must be. */
	printf("WIRE UID %u\n", (unsigned)cfg.session_uid);
	(void)fflush(stdout);

	bus_conn_init(&conn, cfg.bus_fd, BUS_ROLE_COMPOSITOR);
	fbfd = speak(&conn, daemon != NULL);
	if (hold)
		hold_session(&conn, fbfd);
	if (screen != NULL && (src = screen_d0(&conn, screen)) != 0)
		printf("WIRE SCREEN FAILED\n");
	if (fbfd >= 0)
		(void)close(fbfd);

	if (kill9) {
		if (kill(pid, SIGKILL) != 0)
			err(1, "kill");
		if (!wait_eof(cfg.bus_fd, 0))
			errx(1, "no EOF after SIGKILL");
		printf("WIRE EOF-OK after kill\n");
		if (waitpid(pid, NULL, 0) != pid)
			err(1, "waitpid");
		printf("WIRE REAPED-OK\n");
		/*
		 * Destroy after the reap: the compositor's SIGCHLD
		 * sweep wins this race in production, so the driver
		 * must treat an already-reaped pid as gone — ESRCH on
		 * the kill, ECHILD on the wait — quickly, not by
		 * polling out its timeout and SIGKILLing a recycled
		 * pid.  The deadline check is the regression's teeth.
		 */
		if (clock_gettime(CLOCK_MONOTONIC, &t0) != 0)
			err(1, "clock_gettime");
		if (d->destroy(pid, cfg.name, DESTROY_MS) != 0)
			errx(1, "destroy after reap failed");
		if (clock_gettime(CLOCK_MONOTONIC, &t1) != 0)
			err(1, "clock_gettime");
		ms = (t1.tv_sec - t0.tv_sec) * 1000 +
		    (t1.tv_nsec - t0.tv_nsec) / 1000000;
		if (ms > 1000)
			errx(1, "destroy of a reaped pid took %lld ms",
			    (long long)ms);
		printf("WIRE DESTROY-REAPED-OK\n");
		(void)close(cfg.bus_fd);
		return (0);
	}

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;
	if (bus_conn_send(&conn, &msg) != 0)
		errx(1, "send SHUTDOWN failed");
	printf("WIRE SHUTDOWN-SENT\n");
	(void)fflush(stdout);
	/*
	 * The contract gives the guest a deadline to act on SHUTDOWN
	 * before TERM: the agent needs vcpu time to read it, say so on
	 * serial, and power off.
	 */
	(void)poll(NULL, 0, shutdown_grace());
	if (d->destroy(pid, cfg.name, DESTROY_MS) != 0)
		errx(1, "destroy failed");
	printf("WIRE DESTROY-OK\n");
	if (!wait_eof(cfg.bus_fd, 1))
		errx(1, "no EOF after destroy");
	printf("WIRE EOF-OK\n");
	(void)close(cfg.bus_fd);
	return (src);
}

/*
 * cmd with a socket on each stdio fd in fds, the others ours; what comes
 * out of the other end is copied to our stdout until every holder has
 * closed it, cmd and whatever it lent the socket to.  Its exit status,
 * or 128 + the signal that ended it.
 */
static int
run_sock_stdio(const char *fds, char **cmd)
{
	char		 buf[4096];
	const char	*f;
	ssize_t		 n;
	pid_t		 pid;
	int		 sv[2], st;

	if (fds[0] == '\0' || strspn(fds, "0123456789") != strlen(fds))
		errx(1, "-0 %s: one digit a descriptor", fds);
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		err(1, "socketpair");
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		/* dup2 clears close-on-exec on the copies it makes. */
		for (f = fds; *f != '\0'; f++)
			if (dup2(sv[0], *f - '0') == -1)
				_exit(127);
		execv(cmd[0], cmd);
		_exit(127);
	}
	(void)close(sv[0]);
	while ((n = read(sv[1], buf, sizeof(buf))) != 0) {
		if (n == -1) {
			if (errno == EINTR)
				continue;
			err(1, "read");
		}
		if (fwrite(buf, 1, (size_t)n, stdout) != (size_t)n ||
		    fflush(stdout) != 0)
			err(1, "relay");
	}
	if (waitpid(pid, &st, 0) != pid)
		err(1, "waitpid");
	(void)close(sv[1]);
	return (WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
}

/* The bytes of buf not vgpu_client's console pattern, at *got on. */
static uint64_t
in_order(const uint8_t *buf, size_t n, uint64_t *got)
{
	uint64_t	bad = 0;
	size_t		i;

	for (i = 0; i < n; i++)
		bad += buf[i] != (uint8_t)((*got + i) * 7 + 1);
	*got += n;
	return (bad);
}

/*
 * pid's end within ms: its status in *ws, or TERM, DESTROY_MS, KILL and
 * the reap.  0 when it ended by itself, -1 when it had to be ended.
 */
static int
reap_bounded(pid_t pid, int ms, int *ws)
{
	int	i;

	for (i = 0; i < ms / 100; i++) {
		if (waitpid(pid, ws, WNOHANG) == pid)
			return (0);
		(void)poll(NULL, 0, 100);
	}
	(void)kill(pid, SIGTERM);
	for (i = 0; i < DESTROY_MS / 100; i++) {
		if (waitpid(pid, ws, WNOHANG) == pid)
			return (-1);
		(void)poll(NULL, 0, 100);
	}
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, ws, 0);
	return (-1);
}

/*
 * swm-vmm with args and a bus of ours, made as the monitor makes a
 * client's, the VMM's end taking no descriptor: a guest's GPU seen from
 * dom0, the pixel window taken from the prologue, nothing said back --
 * the guest runs no agent -- and, when the VMM has exited, what the
 * window holds of a w x h frame at stride w * 4: its first pixel, how
 * many of its pixels are that one, and the word just after it.  The
 * VMM's exit status, then the pixels; 0, or 1 when there is no window or
 * the VMM had to be ended.  Every wait is bounded and the VMM is reaped
 * on every way out.  The bus is read as dom0 reads a VM's while an
 * EXPORT is out (doc/design-vm-frames.md): not at all for BUS_PAUSE_MS
 * from its first byte, then to the VMM's exit; what came is said, and
 * how many of its bytes are not vgpu_client's console pattern.
 */
static int
run_pixels(char **args)
{
	static char	 fopt[] = "-f";
	char		 vmm[PATH_MAX], busarg[16], *argv[WIRE_ARGV_MAX];
	const uint32_t	*px;
	struct pollfd	 pfd;
	struct stat	 st;
	struct timespec	 t0, t1;
	uint8_t		 buf[4096];
	uint64_t	 same, i, n, got = 0, bad = 0;
	ssize_t		 r;
	size_t		 ac;
	pid_t		 pid;
	int		 sv[2], fbfd, ws, eof = 0, paused = 0;

	find_vmm(vmm, sizeof(vmm));
	if (net_rights_pair(SOCK_STREAM, NET_RIGHTS_OFF_1, sv) != 0)
		err(1, "the bus (SO_PASSRIGHTS: Linux 6.16)");
	(void)snprintf(busarg, sizeof(busarg), "%d", sv[1]);
	ac = 0;
	argv[ac++] = vmm;
	for (; *args != NULL; args++) {
		if (ac >= WIRE_ARGV_MAX - 3)
			errx(1, "-P: too many arguments");
		argv[ac++] = *args;
	}
	argv[ac++] = fopt;
	argv[ac++] = busarg;
	argv[ac] = NULL;
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		if (fcntl(sv[1], F_SETFD, 0) != 0)
			_exit(127);
		execv(vmm, argv);
		_exit(127);
	}
	(void)close(sv[1]);
	/* The prologue goes before the guest exists: at once, or never. */
	pfd.fd = sv[0];
	pfd.events = POLLIN;
	pfd.revents = 0;
	fbfd = -1;
	if (poll(&pfd, 1, PROLOGUE_MS) == 1)
		fbfd = take_fb_prologue(sv[0]);
	if (fbfd < 0 || fstat(fbfd, &st) != 0 ||
	    (uint64_t)st.st_size < (uint64_t)VGPU_PX_W * VGPU_PX_H * 4 + 4 ||
	    (px = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fbfd,
	    0)) == MAP_FAILED) {
		(void)reap_bounded(pid, 0, &ws);
		errx(1, "no pixel window");
	}
	printf("WIRE FB-WINDOW-OK\n");
	(void)fflush(stdout);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		if (waitpid(pid, &ws, WNOHANG) == pid)
			break;
		clock_gettime(CLOCK_MONOTONIC, &t1);
		if ((t1.tv_sec - t0.tv_sec) * 1000 > PIXELS_WAIT_MS) {
			(void)reap_bounded(pid, 0, &ws);
			errx(1, "the VMM did not exit within %d ms",
			    PIXELS_WAIT_MS);
		}
		pfd.fd = eof ? -1 : sv[0];
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, 100) != 1)
			continue;
		if (got == 0 && !paused) {
			paused = 1;
			(void)poll(NULL, 0, BUS_PAUSE_MS);
		}
		if ((r = read(sv[0], buf, sizeof(buf))) <= 0)
			eof = 1;
		else
			bad += in_order(buf, (size_t)r, &got);
	}
	while (!eof && (r = recv(sv[0], buf, sizeof(buf), MSG_DONTWAIT)) > 0)
		bad += in_order(buf, (size_t)r, &got);
	printf("WIRE VMM EXIT %d\n", WIFEXITED(ws) ? WEXITSTATUS(ws) :
	    128 + WTERMSIG(ws));
	n = (uint64_t)VGPU_PX_W * VGPU_PX_H;
	for (same = 0, i = 0; i < n; i++)
		same += px[i] == px[0];
	printf("WIRE PIXELS first 0x%08x same %llu of %llu after 0x%08x\n",
	    px[0], (unsigned long long)same, (unsigned long long)n, px[n]);
	printf("WIRE BUS %llu bytes, %llu not in order\n",
	    (unsigned long long)got, (unsigned long long)bad);
	(void)close(fbfd);
	(void)close(sv[0]);
	return (0);
}

static int
cmp_u64(const void *a, const void *b)
{
	uint64_t	x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x < y ? -1 : x > y);
}

static uint64_t
now_us(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000);
}

/* One port message of tag, sent; a DEL's DROPPED, taken.  0 or -1. */
static int
bench_port(struct bus_conn *c, uint16_t type, uint64_t tag, uint64_t addr)
{
	struct bus_msg	m, r;

	memset(&m, 0, sizeof(m));
	m.hdr.type = type;
	if (type == BUS_MSG_NET_PORT_ADD) {
		m.hdr.len = sizeof(m.u.net_port_add);
		m.u.net_port_add.tag = tag;
		m.u.net_port_add.addr = addr;
		return (bus_conn_send(c, &m));
	}
	m.hdr.len = sizeof(m.u.net_port_del);
	m.u.net_port_del.tag = tag;
	if (bus_conn_send(c, &m) != 0 || bus_conn_recv(c, &r) != 0 ||
	    r.hdr.type != BUS_MSG_NET_PORT_DROPPED ||
	    r.u.net_port_dropped.tag != tag)
		return (-1);
	return (0);
}

/*
 * The net VM's agent timed, as the compositor sees it: swm-vmm -T on the
 * netvm blob, its bus a pair that takes no descriptor either way and its
 * control socket one the monitor's end of which takes none, then n
 * rounds of: NET_PORT_ADD of tag 1 at its plan; a DEL of tag 2, never
 * up, whose DROPPED says the agent -- serial -- is done with the ADD;
 * then the DEL of tag 1, timed from its send to its NET_PORT_DROPPED:
 * the agent's net_port_down -- the VLAN device's removal, its RCU grace
 * period among it -- and the relay over virtio-console both ways.  The
 * guest's console goes to a file, unlinked, and n lines "net: eth0.1 up"
 * in it say each ADD took; the VMM must exit clean on the hang-up.  Says
 * min, p50, p99 and max in microseconds.  0, or 1 on any failure.
 */
static int
run_bench(const char *arg)
{
	struct bus_conn	 c;
	struct net_tap	 p;
	struct timeval	 tv = { 60, 0 };
	char		 vmm[PATH_MAX], ctlarg[16], busarg[16], *end, *line;
	char		 con[] = "/tmp/swmbench.XXXXXX";
	uint64_t	*us, t0;
	size_t		 cap;
	FILE		*f;
	pid_t		 pid;
	long		 n;
	int		 ctl[2], bus[2], i, st, fd, ups;

	errno = 0;
	n = strtol(arg, &end, 10);
	if (errno != 0 || end == arg || *end != '\0' || n < 1 ||
	    n > 1000000 || (us = calloc((size_t)n, sizeof(*us))) == NULL)
		errx(1, "-B %s: 1..1000000 rounds", arg);
	if (net_tap_plan(1, &p) != 0)
		errx(1, "no plan for tag 1");
	find_vmm(vmm, sizeof(vmm));
	if ((fd = mkstemp(con)) == -1)
		err(1, "%s", con);
	(void)unlink(con);	/* the two descriptors hold it */
	if (net_rights_pair(SOCK_SEQPACKET, NET_RIGHTS_OFF_0, ctl) != 0 ||
	    net_rights_pair(SOCK_STREAM, NET_RIGHTS_OFF_BOTH, bus) != 0)
		err(1, "the pairs (SO_PASSRIGHTS: Linux 6.16)");
	(void)shutdown(ctl[0], SHUT_RD);
	(void)snprintf(ctlarg, sizeof(ctlarg), "%d", ctl[1]);
	(void)snprintf(busarg, sizeof(busarg), "%d", bus[1]);
	if ((pid = fork()) == -1)
		err(1, "fork");
	if (pid == 0) {
		/* The two ends across the exec; the guest's console, the
		 * file. */
		if (fcntl(ctl[1], F_SETFD, 0) != 0 ||
		    fcntl(bus[1], F_SETFD, 0) != 0 ||
		    freopen("/dev/null", "r", stdin) == NULL ||
		    dup2(fd, STDOUT_FILENO) == -1)
			_exit(127);
		execl(vmm, vmm, "-T", ctlarg, "-f", busarg, "-t", "600",
		    (char *)NULL);
		_exit(127);
	}
	(void)close(ctl[1]);
	(void)close(bus[1]);
	(void)setsockopt(bus[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	bus_conn_init(&c, bus[0], BUS_ROLE_COMPOSITOR);
	if (bus_conn_handshake_client(&c) != 0 ||
	    c.peer_minor < BUS_MINOR_NET_PORT)
		errx(1, "no handshake with the trunk's agent");
	for (i = 0; i < n; i++) {
		if (bench_port(&c, BUS_MSG_NET_PORT_ADD, 1, p.guest_addr) != 0)
			errx(1, "round %d: ADD", i);
		if (bench_port(&c, BUS_MSG_NET_PORT_DEL, 2, 0) != 0)
			errx(1, "round %d: no DROPPED for tag 2", i);
		t0 = now_us();
		if (bench_port(&c, BUS_MSG_NET_PORT_DEL, 1, 0) != 0)
			errx(1, "round %d: no DROPPED for tag 1", i);
		us[i] = now_us() - t0;
	}
	(void)close(bus[0]);		/* the hang-up ends the trunk */
	(void)close(ctl[0]);
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) ||
	    WEXITSTATUS(st) != 0)
		errx(1, "the trunk's VMM did not exit clean");
	if ((f = fdopen(fd, "r")) == NULL || fseek(f, 0, SEEK_SET) != 0)
		err(1, "%s", con);
	for (ups = 0, line = NULL, cap = 0; getline(&line, &cap, f) != -1;)
		ups += strstr(line, "net: eth0.1 up") != NULL;
	free(line);
	(void)fclose(f);
	if (ups != n)
		errx(1, "%d of %ld ADDs came up", ups, n);
	qsort(us, (size_t)n, sizeof(*us), cmp_u64);
	printf("BENCH DEL to DROPPED, %ld rounds, us: min %llu p50 %llu "
	    "p99 %llu max %llu\n", n, (unsigned long long)us[0],
	    (unsigned long long)us[n / 2],
	    (unsigned long long)us[(size_t)n * 99 / 100],
	    (unsigned long long)us[n - 1]);
	free(us);
	return (0);
}

int
main(int argc, char **argv)
{
	const char	*kpath = NULL, *ipath = NULL, *gpu = NULL;
	const char	*vfio = NULL, *disk = NULL, *daemon = NULL;
	const char	*screen = NULL;
	char		*end;
	long		 n;
	int		 ch, spawn = 0, kill9 = 0, hold = 0, window = 0;
	int		 gfx = 0;

	/*
	 * The VMM can die between our handshake and our next send;
	 * that must surface as an errx with a reason, not death by
	 * SIGPIPE with no diagnostic.  libbus sends MSG_NOSIGNAL,
	 * this is the belt to that suspenders.
	 */
	(void)signal(SIGPIPE, SIG_IGN);

	/* Before getopt, which would take cmd's options for ours. */
	if (argc > 3 && strcmp(argv[1], "-0") == 0)
		return (run_sock_stdio(argv[2], argv + 3));
	if (argc == 3 && strcmp(argv[1], "-B") == 0)
		return (run_bench(argv[2]));
	if (argc > 2 && strcmp(argv[1], "-P") == 0)
		return (run_pixels(argv + 2));
	while ((ch = getopt(argc, argv, "C:D:G:HI:K:R:S:V:Wks")) != -1) {
		switch (ch) {
		case 'C':
			daemon = optarg;
			break;
		case 'D':
			disk = optarg;
			break;
		case 'V':
			vfio = optarg;
			break;
		case 'G':
			gpu = optarg;
			break;
		case 'H':
			hold = 1;
			break;
		case 'I':
			ipath = optarg;
			break;
		case 'K':
			kpath = optarg;
			break;
		case 'R':
			errno = 0;
			n = strtol(optarg, &end, 10);
			if (errno != 0 || end == optarg || *end != '\0' ||
			    n <= STDERR_FILENO || n > INT_MAX)
				errx(1, "-R %s: a descriptor past stderr",
				    optarg);
			gfx = (int)n;
			break;
		case 'S':
			screen = optarg;
			break;
		case 'W':
			window = 1;
			break;
		case 'k':
			kill9 = 1;
			break;
		case 's':
			spawn = 1;
			break;
		default:
			errx(1, "usage: vm_wire_test <socket> | "
			    "-s [-W | -G path -R fd | -V addr [-D disk] | -C path] [-k] [-H] "
			    "[-K kernel [-I initrd]] | "
			    "-B n | -0 fds cmd ... | -P vmm-args ...");
		}
	}
	argc -= optind;
	argv += optind;
	if (ipath != NULL && kpath == NULL)
		errx(1, "-I needs -K: an initramfs rides on a kernel");
	if ((gpu == NULL) != (gfx == 0) || (gpu != NULL && window))
		errx(1, "-G and -R go together, and not with -W");
	if (screen != NULL && (gpu == NULL || kpath == NULL || hold || kill9))
		errx(1, "-S needs -G, -R and -K, and no -H or -k");
	if (daemon != NULL && (kpath != NULL || gpu != NULL || window ||
	    vfio != NULL || disk != NULL))
		errx(1, "-C is no VM: no -K, -G, -W, -V or -D");
	if (spawn && argc == 0)
		return (run_session(kill9, hold, window, kpath, ipath, gpu,
		    gfx, vfio, disk, daemon, screen));
	if (!spawn && !kill9 && !hold && kpath == NULL && argc == 1)
		return (run_socket(argv[0]));
	errx(1, "usage: vm_wire_test <socket> | "
	    "-s [-W | -G path -R fd] [-k] [-H] [-K kernel [-I initrd]] | "
	    "-B n | -0 fds cmd ... | -P vmm-args ...");
}
