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
 * gpu_prio -- the kernel's rule for a raised GPU context, on hardware
 * (doc/design-dom0-priority.md, Tests): a raise above normal passes for
 * CAP_SYS_NICE, or for the caller whose file table holds the open file
 * of the device's current master, no lessee's.  i915 only; static.
 *
 *   gpu_prio [render-node]
 *	One raise to 512 on a new context of the node, said "raised" or
 *	"refused <errno>"; 0 either way, 1 when no context.  The leg of a
 *	container session, whose program it is: refused.
 *   gpu_prio -a [-n] card-node render-node
 *	As root on a BYOL root, on the tree's kernel, with no compositor:
 *	every capability dropped (-n: CAP_SYS_NICE alone), CapEff checked,
 *	then each leg of the rule, said with what it must be.  1 when one
 *	is not.
 *   gpu_prio -w render-node
 *	The walk's time: refused raises with 4096 and with 262144 slots in
 *	the caller's table, ns a call.
 */

#define _GNU_SOURCE

#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <linux/capability.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/i915_drm.h>

#define RAISE	512

static int	fails;

/* A new context on fd, 0 when none. */
static uint32_t
ctx_new(int fd)
{
	struct drm_i915_gem_context_create	c;

	memset(&c, 0, sizeof(c));
	if (ioctl(fd, DRM_IOCTL_I915_GEM_CONTEXT_CREATE, &c) != 0)
		return (0);
	return (c.ctx_id);
}

/* Set ctx's priority to v: 0, or the errno. */
static int
ctx_set(int fd, uint32_t ctx, int64_t v)
{
	struct drm_i915_gem_context_param	p;

	memset(&p, 0, sizeof(p));
	p.ctx_id = ctx;
	p.param = I915_CONTEXT_PARAM_PRIORITY;
	p.value = (uint64_t)v;
	return (ioctl(fd, DRM_IOCTL_I915_GEM_CONTEXT_SETPARAM, &p) == 0 ? 0 :
	    errno);
}

/* ctx's priority read back, or INT64_MIN. */
static int64_t
ctx_get(int fd, uint32_t ctx)
{
	struct drm_i915_gem_context_param	p;

	memset(&p, 0, sizeof(p));
	p.ctx_id = ctx;
	p.param = I915_CONTEXT_PARAM_PRIORITY;
	if (ioctl(fd, DRM_IOCTL_I915_GEM_CONTEXT_GETPARAM, &p) != 0)
		return (INT64_MIN);
	return ((int64_t)p.value);
}

/* A raise to v on a new context of fd: 0 raised, else the errno. */
static int
raise_to(int fd, int64_t v)
{
	uint32_t	ctx;
	int		e;

	if ((ctx = ctx_new(fd)) == 0)
		return (errno != 0 ? errno : EIO);
	e = ctx_set(fd, ctx, v);
	if (e == 0 && ctx_get(fd, ctx) != v)
		e = EIO;
	return (e);
}

/* A leg said: what it got against what it must be. */
static void
leg(const char *what, int got, int want)
{
	int	ok = got == want;

	if (!ok)
		fails++;
	printf("  %s: %s: %s%s%s\n", ok ? "ok" : "FAIL", what,
	    got == 0 ? "raised" : "refused ", got == 0 ? "" : strerror(got),
	    ok ? "" : want == 0 ? " (must be raised)" : " (must be refused)");
	(void)fflush(stdout);
}

/* Run fn(arg) in a child; its exit status is its errno. */
static int
in_child(int (*fn)(void *), void *arg)
{
	pid_t	pid;
	int	st;

	(void)fflush(stdout);
	if ((pid = fork()) == -1)
		return (errno);
	if (pid == 0)
		_exit(fn(arg) & 0xff);
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (EIO);
	return (WEXITSTATUS(st));
}

/* Every capability set cleared (keep: CAP_SYS_NICE kept), CapEff read. */
static int
caps_drop(int keep)
{
	struct __user_cap_header_struct	h;
	struct __user_cap_data_struct	d[2];
	char				line[256];
	FILE				*fp;
	int				ok = 0;

	memset(&h, 0, sizeof(h));
	memset(d, 0, sizeof(d));
	h.version = _LINUX_CAPABILITY_VERSION_3;
	if (keep)
		d[0].effective = d[0].permitted = 1U << CAP_SYS_NICE;
	if (syscall(SYS_capset, &h, d) != 0)
		return (-1);
	if ((fp = fopen("/proc/self/status", "r")) == NULL)
		return (-1);
	while (fgets(line, sizeof(line), fp) != NULL)
		if (strncmp(line, "CapEff:", 7) == 0)
			ok = strtoull(line + 7, NULL, 16) ==
			    (keep ? 1ULL << CAP_SYS_NICE : 0);
	(void)fclose(fp);
	return (ok ? 0 : -1);
}

static int	rnode = -1, card = -1;

static int
child_close_master(void *arg)
{
	(void)arg;
	(void)close(card);
	return (raise_to(rnode, RAISE));
}

static void *
thread_raise(void *arg)
{
	*(int *)arg = raise_to(rnode, RAISE);
	return (NULL);
}

static int
clone_raise(void *arg)
{
	*(int *)arg = raise_to(rnode, RAISE);
	return (0);
}

/* Send fd over s by SCM_RIGHTS. */
static int
fd_send(int s, int fd)
{
	struct msghdr	 m;
	struct cmsghdr	*c;
	struct iovec	 iov;
	char		 b = 0, cbuf[CMSG_SPACE(sizeof(int))];

	memset(&m, 0, sizeof(m));
	memset(cbuf, 0, sizeof(cbuf));
	iov.iov_base = &b;
	iov.iov_len = 1;
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = cbuf;
	m.msg_controllen = sizeof(cbuf);
	c = CMSG_FIRSTHDR(&m);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &fd, sizeof(int));
	return (sendmsg(s, &m, 0) == 1 ? 0 : -1);
}

/* An fd from s, or -1. */
static int
fd_recv(int s)
{
	struct msghdr	 m;
	struct cmsghdr	*c;
	struct iovec	 iov;
	char		 b, cbuf[CMSG_SPACE(sizeof(int))];
	int		 fd = -1;

	memset(&m, 0, sizeof(m));
	iov.iov_base = &b;
	iov.iov_len = 1;
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = cbuf;
	m.msg_controllen = sizeof(cbuf);
	if (recvmsg(s, &m, MSG_CMSG_CLOEXEC) != 1 ||
	    (c = CMSG_FIRSTHDR(&m)) == NULL || c->cmsg_type != SCM_RIGHTS)
		return (-1);
	memcpy(&fd, CMSG_DATA(c), sizeof(int));
	return (fd);
}

/*
 * The compositor's shape: the master's file received by SCM_RIGHTS, in
 * a child of an unprivileged uid with no capability.  Its three answers,
 * before the receive (in flight), with it, and after its close, each
 * a byte to the parent.
 */
static int	cs[2];

static int
child_compositor(void *arg)
{
	unsigned char	r[3];
	int		fd;

	(void)arg;
	(void)close(card);
	(void)close(cs[0]);
	if (setresgid(65534, 65534, 65534) != 0 ||
	    setresuid(65534, 65534, 65534) != 0 || caps_drop(0) != 0)
		return (EIO);
	r[0] = (unsigned char)raise_to(rnode, RAISE);
	if (write(cs[1], "g", 1) != 1)
		return (EIO);
	if ((fd = fd_recv(cs[1])) < 0)
		return (EIO);
	r[1] = (unsigned char)raise_to(rnode, RAISE);
	(void)close(fd);
	r[2] = (unsigned char)raise_to(rnode, RAISE);
	return (write(cs[1], r, 3) == 3 ? 0 : EIO);
}

/*
 * A child that holds the render node and, when hold is set, alone_fd
 * (a second open of the primary node, a lessee's file), never the
 * master's: its raise, on the render node, as dom0 draws.
 */
static int	alone_fd = -1;

static int
child_alone(void *arg)
{
	int	hold = *(int *)arg;

	(void)close(card);
	if (!hold && alone_fd >= 0)
		(void)close(alone_fd);
	return (raise_to(rnode, RAISE));
}

/* The leg after execve: re-run as -x on the inherited render node. */
static int
child_exec(void *arg)
{
	char	n[16], *av[4];

	av[0] = (char *)arg;
	av[1] = (char *)"-x";
	(void)snprintf(n, sizeof(n), "%d", rnode);
	av[2] = n;
	av[3] = NULL;
	execv("/proc/self/exe", av);
	return (errno);
}

static int
all_legs(const char *cardp, const char *renderp, int keepnice,
    const char *self)
{
	struct drm_mode_create_lease	cl;
	struct rlimit			rl;
	pthread_t			t;
	uint32_t			pre;
	char				*stack;
	unsigned char			r[3];
	int				e, i, top, ce, fd2, pid, st;

	if ((card = open(cardp, O_RDWR | O_CLOEXEC)) < 0 ||
	    (rnode = open(renderp, O_RDWR)) < 0) {
		perror("gpu_prio: open");
		return (1);
	}
	if (ioctl(card, DRM_IOCTL_SET_MASTER, 0) != 0) {
		perror("gpu_prio: the master (a compositor running?)");
		return (1);
	}
	if (caps_drop(keepnice) != 0) {
		fprintf(stderr, "gpu_prio: the capabilities did not drop\n");
		return (1);
	}
	printf("gpu_prio: %s held as master, CapEff %s\n", cardp,
	    keepnice ? "CAP_SYS_NICE alone" : "0");
	leg("the master's holder", raise_to(rnode, RAISE), 0);
	leg("1023", raise_to(rnode, 1023), 0);
	leg("1024", raise_to(rnode, 1024), EINVAL);
	leg("-1023", raise_to(rnode, -1023), 0);

	/* The master's file at nofile-1, every lower slot filled. */
	if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur > 64 &&
	    rl.rlim_cur <= 65536) {
		top = (int)rl.rlim_cur - 1;
		if (dup3(card, top, O_CLOEXEC) == top) {
			for (i = 3; i < top; i++)
				if (fcntl(i, F_GETFD) == -1)
					(void)dup2(rnode, i);
			leg("the master's file at nofile-1, the table full",
			    raise_to(rnode, RAISE), 0);
			for (i = 3; i < top; i++)
				if (i != card && i != rnode)
					(void)close(i);
			(void)close(top);
		}
	}

	if (pthread_create(&t, NULL, thread_raise, &e) == 0 &&
	    pthread_join(t, NULL) == 0)
		leg("a thread", e, 0);
	if ((stack = malloc(65536)) != NULL) {
		ce = EIO;
		pid = clone(clone_raise, stack + 65536,
		    CLONE_FILES | CLONE_VM | SIGCHLD, &ce);
		if (pid > 0 && waitpid(pid, &st, 0) == pid)
			leg("a task of clone(CLONE_FILES)", ce, 0);
		free(stack);
	}
	if (keepnice) {
		leg("a child with its copy closed, CAP_SYS_NICE kept",
		    in_child(child_close_master, NULL), 0);
		return (fails > 0);
	}
	leg("a child with its copy closed", in_child(child_close_master,
	    NULL), EPERM);
	leg("a child after execve (close-on-exec)",
	    in_child(child_exec, (void *)self), EPERM);

	/* The compositor's shape. */
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, cs) == 0) {
		(void)fflush(stdout);
		if ((pid = fork()) == 0)
			_exit(child_compositor(NULL));
		(void)close(cs[1]);
		if (read(cs[0], r, 1) == 1 && fd_send(cs[0], card) == 0 &&
		    read(cs[0], r, 3) == 3) {
			leg("the compositor's shape, in flight", r[0], EPERM);
			leg("the compositor's shape, received", r[1], 0);
			leg("the compositor's shape, closed", r[2], EPERM);
		} else
			leg("the compositor's shape", EIO, 0);
		(void)waitpid(pid, &st, 0);
		(void)close(cs[0]);
	}

	/* A second open of the primary node, alone in a child. */
	if ((alone_fd = open(cardp, O_RDWR | O_CLOEXEC)) >= 0) {
		i = 1;
		leg("a second open of the primary node, alone",
		    in_child(child_alone, &i), EPERM);
		(void)close(alone_fd);
		alone_fd = -1;
	}
	/* An empty lease, its file alone in a child. */
	memset(&cl, 0, sizeof(cl));
	cl.flags = O_CLOEXEC;
	if (ioctl(card, DRM_IOCTL_MODE_CREATE_LEASE, &cl) == 0) {
		alone_fd = (int)cl.fd;
		i = 1;
		leg("an empty lease's file, alone", in_child(child_alone, &i),
		    EPERM);
		(void)close(alone_fd);
		alone_fd = -1;
	} else
		printf("  skip: an empty lease: %s\n", strerror(errno));
	/* The render node alone in a child. */
	i = 0;
	leg("the render node alone", in_child(child_alone, &i), EPERM);

	/* A raised context's render file, alone in a child: still 512. */
	pre = ctx_new(rnode);
	if (pre != 0 && ctx_set(rnode, pre, RAISE) == 0) {
		(void)fflush(stdout);
		if ((pid = fork()) == 0) {
			(void)close(card);
			_exit(ctx_get(rnode, pre) == RAISE ? 0 : EIO);
		}
		e = waitpid(pid, &st, 0) == pid && WIFEXITED(st) ?
		    WEXITSTATUS(st) : EIO;
		leg("a raised context's render file in a child: 512", e, 0);
	}

	/* Master dropped: refused; a context raised before keeps 512. */
	if (ioctl(card, DRM_IOCTL_DROP_MASTER, 0) == 0) {
		leg("master dropped", raise_to(rnode, RAISE), EPERM);
		leg("a context raised before the drop reads 512",
		    pre != 0 && ctx_get(rnode, pre) == RAISE ? 0 : EIO, 0);
		if ((fd2 = open(cardp, O_RDWR | O_CLOEXEC)) >= 0) {
			alone_fd = fd2;
			i = 1;
			leg("master dropped: a second open's child",
			    in_child(child_alone, &i), EPERM);
			(void)close(fd2);
			alone_fd = -1;
		}
		leg("master set again",
		    ioctl(card, DRM_IOCTL_SET_MASTER, 0) == 0 ?
		    raise_to(rnode, RAISE) : errno, 0);
	}
	return (fails > 0);
}

/* ns a refused raise, the caller's table grown to slots. */
static void
walk_time(int fd, int slots)
{
	struct timespec	a, b;
	uint32_t	ctx;
	int		i, n = 2000, top = slots - 1;

	if (dup2(fd, top) != top) {
		printf("  walk: %d slots: %s\n", slots, strerror(errno));
		return;
	}
	ctx = ctx_new(fd);
	(void)clock_gettime(CLOCK_MONOTONIC, &a);
	for (i = 0; i < n; i++)
		(void)ctx_set(fd, ctx, RAISE);
	(void)clock_gettime(CLOCK_MONOTONIC, &b);
	(void)close(top);
	printf("  walk: %d slots: %lld ns a refused raise\n", slots,
	    ((long long)(b.tv_sec - a.tv_sec) * 1000000000LL +
	    (b.tv_nsec - a.tv_nsec)) / n);
}

int
main(int argc, char *argv[])
{
	struct rlimit	rl;
	uint32_t	ctx;
	int		fd, e;

	if (argc == 3 && strcmp(argv[1], "-x") == 0) {
		/* After execve: the inherited render node, nothing else. */
		return (raise_to(atoi(argv[2]), RAISE));
	}
	if (argc >= 4 && strcmp(argv[1], "-a") == 0) {
		if (strcmp(argv[2], "-n") == 0 && argc == 5)
			return (all_legs(argv[3], argv[4], 1, argv[0]));
		return (all_legs(argv[2], argv[3], 0, argv[0]));
	}
	if (argc == 3 && strcmp(argv[1], "-w") == 0) {
		if ((fd = open(argv[2], O_RDWR)) < 0) {
			perror(argv[2]);
			return (1);
		}
		rl.rlim_cur = rl.rlim_max = 262144;
		if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
			perror("gpu_prio: RLIMIT_NOFILE 262144");
		walk_time(fd, 4096);
		walk_time(fd, 262144);
		return (0);
	}
	if ((fd = open(argc > 1 ? argv[1] : "/dev/dri/renderD128",
	    O_RDWR)) < 0) {
		perror("gpu_prio");
		return (1);
	}
	if ((ctx = ctx_new(fd)) == 0) {
		printf("gpu_prio: no context: %s\n", strerror(errno));
		return (1);
	}
	if ((e = ctx_set(fd, ctx, RAISE)) == 0 && ctx_get(fd, ctx) != RAISE)
		e = EIO;
	printf("gpu_prio: %s%s\n", e == 0 ? "raised" : "refused ",
	    e == 0 ? "" : strerror(e));
	return (0);
}
