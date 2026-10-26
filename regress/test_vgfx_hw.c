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
 * test_vgfx_hw -- vmm-gfx on the box's Intel display GPU, on i915
 * (doc/design-vmm-gfx.md, the tests that need the GPU).  Static in the
 * musl root, as vmm-gfx is, beside it (bin/vmm-gfx/Makefile), and linked
 * with the same virglrenderer:
 *
 *	test_vgfx_hw path/to/vmm-gfx
 *
 * The real vmm-gfx, as the VMM and the guest would drive it: run with the
 * GPU's render node alone in its /dev/dri and the monitor's sysfs subset
 * at its /sys (a user and mount namespace of its own, as the monitor's
 * jail gives it one), its end of the socket taking no descriptor.  HELLO
 * gets CAPSET within the VMM's 5 seconds, native context's capset of this
 * GPU, and by then its seccomp list is in.  Then a context, its shared
 * page made and mapped (MAP: a sealed memfd, its pages already faulted
 * in), and the guest's requests on it, where virglrenderer.patch
 * refuses: the 17th i915 context and VM in all of vmm-gfx's files
 * (ENOSPC), each file's default context among the contexts and a file
 * whose default would be the 17th refused, a second file's given back
 * at its end, PERSISTENCE 1,
 * PROTECTED_CONTENT, an ENGINES param with extensions, each execbuffer
 * flag outside the mask, the BSD select among them.  A buffer of the GPU
 * mapped too (a dma-buf), an empty batch in it run on the render ring,
 * whose fence its ring's fence thread signals, and a shareable buffer
 * of one context attached to another, and exported on the frame channel,
 * -F (doc/design-vm-frames.md), as i915's dma-buf.  Its fences
 * signal, and it ends 0 when the VMM hangs up: no call of all that met
 * the list.  A root with two render nodes it refuses, and an end of
 * either socket that takes descriptors.  The screen's vmm-gfx (-I) takes
 * i915's native context alone: a Venus context refused, and on -G venus
 * it will not start.
 *
 * In this process, with the same virglrenderer: every i915 context the
 * guest makes is non-persistent, its DRM file's default one too; and
 * the screen role's import (doc/design-gfx-all-vm.md), a buffer
 * of i915's own taken as a blob, its refusals, and a priority above
 * normal passed to i915.  The
 * guest cannot read that (the backend refuses a GETPARAM of it), so this
 * process gives virglrenderer a DRM file it holds itself, and asks i915.
 *
 * The one batch run on the GPU is that empty one: every other execbuffer
 * sent is refused before i915 sees it.  A box with no Intel GPU on i915,
 * or no user namespaces, says so and skips.
 */

#include "bin/vmm-gfx/gfx.h"
#include "regress/gfx_hw.h"
#include "regress/vn_cs.h"
#include "vmm/vgpu_frame.h"
#include "vmm/vgpu_wire.h"
#include "vmm/virtio_mmio.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include <drm/drm.h>
#include <drm/i915_drm.h>
#include <linux/dma-buf.h>
#include <linux/magic.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>
#include <unistd.h>

#include <virglrenderer.h>
#include <vulkan/vulkan_core.h>
#include <vulkan/vk_icd.h>

#ifndef SO_PASSRIGHTS
#define SO_PASSRIGHTS	83
#endif

/* vkr_ring_thread names its thread this and the context's id. */
#define RING_PREFIX	"vkr-ring-"
/* The longest path read: an int's 11 characters, a name's NAME_MAX. */
#define TASK_PATH_MAX	(sizeof("/proc//task//comm") + 11 + NAME_MAX)
/* A line read: a u64's 20 digits, its newline and NUL; a comm is less. */
#define TASK_LINE_MAX	sizeof("18446744073709551615\n")

/*
 * Native context's protocol, as virglrenderer 1.3.0's src/drm_hw.h and
 * src/drm/i915/i915_proto.h have it (neither is installed).
 */
#define CTX_I915		3	/* VIRTGPU_DRM_CONTEXT_I915 */
#define CCMD_IOCTL_SIMPLE	1
#define CCMD_GETPARAM		2
#define CCMD_GEM_CREATE		4
#define CCMD_GEM_CONTEXT_CREATE	6
#define CCMD_GEM_EXECBUFFER2	7

struct ccmd_req {
	uint32_t	cmd;
	uint32_t	len;
	uint32_t	seqno;
	uint32_t	rsp_off;
};

struct ccmd_shmem {
	uint32_t	seqno;
	uint32_t	rsp_mem_offset;
	uint64_t	banned_ctx_mask;
};

struct capset_drm {
	uint32_t	wire_format_version;
	uint32_t	version_major;
	uint32_t	version_minor;
	uint32_t	version_patchlevel;
	uint32_t	context_type;
	uint32_t	pad;
	uint32_t	pci_bus;
	uint32_t	pci_dev;
	uint32_t	pci_func;
	uint32_t	pci_revision_id;
	uint32_t	pci_domain;
	uint32_t	pci_device_id;
};

/* The execbuffer flags Mesa's guest driver sends (virglrenderer.patch). */
#define EXEC_ALLOWED	((uint64_t)(I915_EXEC_RING_MASK |		\
			 I915_EXEC_CONSTANTS_MASK | I915_EXEC_GEN7_SOL_RESET | \
			 I915_EXEC_NO_RELOC | I915_EXEC_HANDLE_LUT |	\
			 I915_EXEC_BATCH_FIRST))

#define SHMEM_SIZE	(64 * 1024)
#define GEM_SIZE	(64 * 1024)
#define HANDLE		256		/* the VMM's first context handle */
#define SETUP_MS	5000		/* VGPU_SETUP_MS */
#define BATCH_END	(0x0aU << 23)	/* MI_BATCH_BUFFER_END */

static int	tests_run, tests_passed;

#define CHECK(cond, name) do {						\
	tests_run++;							\
	if (cond) {							\
		tests_passed++;						\
		printf("  ok: %s\n", (name));				\
	} else {							\
		printf("  FAIL: %s\n", (name));				\
	}								\
} while (0)

static char	node[sizeof("/dev/dri/") + 256];	/* i915's render node */
static uint32_t	device_id;		/* its PCI device id */

static int	vmm = -1;		/* the VMM's end */
static int	chan = -1;		/* the compositor's end of -F */
static int	ichan = -1;		/* swm-wl's end of -I */
static const char *gpath = "nctx";	/* vmm-gfx's -G */
static uint64_t	seq;
static uint8_t	*shm;			/* the shared page, mapped */
static uint32_t	ccmd_seqno;
static uint32_t	ccmd_ctx = HANDLE;	/* the requests' context */

void
gfx_log(const char *fmt, ...)
{
	va_list	ap;

	va_start(ap, fmt);
	(void)fputs("test_vgfx_hw: ", stdout);
	(void)vprintf(fmt, ap);
	(void)putchar('\n');
	va_end(ap);
}

/*
 * anv's entry point, as vmm-gfx's shim gives it to vkr: this test links
 * anv too, for Venus's list run in a process of its own (test_anv).
 */
PFN_vkVoidFunction
vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
	return (vk_icdGetInstanceProcAddr(instance, name));
}

static uint64_t
now_ms(void)
{
	struct timespec	ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

/*
 * vmm-gfx on a fresh pair, its log into the memfd *log; the VMM's end in
 * vmm, and with SP_FRAMES the compositor's end of the frame channel, -F
 * 4, in chan; with SP_IMPORT the screen's import channel too, -I 5, its
 * end taking descriptors, swm-wl's in ichan.  Its pid, or -1 when this
 * box gives no user namespace.
 */
#define SP_ALL		1	/* every render node of the host's */
#define SP_RIGHTS	2	/* its end taking descriptors */
#define SP_FRAMES	4	/* a frame channel */
#define SP_FRAMES_RIGHTS 8	/* its end of that taking descriptors */
#define SP_FRAMES_WIRE	16	/* -F 4 a copy of the wire's end */
#define SP_IMPORT	32	/* -I 5, the screen's import channel */

static pid_t
spawn(const char *bin, int flags, int *log)
{
	char	*argv[] = { (char *)bin, (char *)"-G", (char *)gpath,
		    (char *)"-R", (char *)"3", (char *)"-n", (char *)"hwtest",
		    NULL, NULL, NULL, NULL, NULL };
	char	*envp[] = { NULL };
	int	 sv[2], fv[2] = { -1, -1 }, iv[2] = { -1, -1 }, off = 0, ok[2];
	int	 a, f, i;
	pid_t	 pid;
	char	 b;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0 ||
	    (!(flags & SP_RIGHTS) && setsockopt(sv[1], SOL_SOCKET,
	    SO_PASSRIGHTS, &off, sizeof(off)) != 0) ||
	    pipe2(ok, O_CLOEXEC) != 0 ||
	    (*log = memfd_create("vmm-gfx.log", MFD_CLOEXEC)) == -1)
		return (-1);
	if ((flags & (SP_FRAMES | SP_FRAMES_RIGHTS)) &&
	    (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fv) != 0 ||
	    (!(flags & SP_FRAMES_RIGHTS) && setsockopt(fv[1], SOL_SOCKET,
	    SO_PASSRIGHTS, &off, sizeof(off)) != 0)))
		return (-1);
	if ((flags & SP_IMPORT) && socketpair(AF_UNIX, SOCK_SEQPACKET |
	    SOCK_CLOEXEC, 0, iv) != 0)
		return (-1);
	if (fv[1] != -1 || (flags & SP_FRAMES_WIRE)) {
		argv[7] = (char *)"-F";
		argv[8] = (char *)"4";
	}
	if (iv[1] != -1) {
		argv[9] = (char *)"-I";
		argv[10] = (char *)"5";
	}
	if ((pid = fork()) == -1)
		return (-1);
	if (pid == 0) {
		if (gfx_hw_root(node, flags & SP_ALL, 0) != 0)
			_exit(125);
		b = 1;
		(void)write(ok[1], &b, 1);
		/*
		 * The log and both ends moved first: one may be 3 or 4.  The
		 * copies close at the exec; only 3 and 4 cross it.
		 */
		if (dup2(*log, 2) != 2 ||
		    (a = fcntl(sv[1], F_DUPFD_CLOEXEC, 10)) == -1 ||
		    (fv[1] != -1 && ((f = fcntl(fv[1], F_DUPFD_CLOEXEC,
		    10)) == -1)) ||
		    (iv[1] != -1 && ((i = fcntl(iv[1], F_DUPFD_CLOEXEC,
		    10)) == -1 || dup2(i, 5) != 5)) ||
		    (fv[1] != -1 && dup2(f, 4) != 4) || dup2(a, 3) != 3 ||
		    ((flags & SP_FRAMES_WIRE) && dup2(a, 4) != 4))
			_exit(126);
		execve(bin, argv, envp);
		_exit(127);
	}
	(void)close(ok[1]);
	(void)close(sv[1]);
	if (fv[1] != -1)
		(void)close(fv[1]);
	if (iv[1] != -1)
		(void)close(iv[1]);
	vmm = sv[0];
	chan = fv[0];
	ichan = iv[0];
	if (read(ok[0], &b, 1) != 1) {
		(void)close(ok[0]);
		(void)waitpid(pid, NULL, 0);
		(void)close(vmm);
		vmm = -1;
		return (-1);
	}
	(void)close(ok[0]);
	return (pid);
}

/* vmm-gfx's exit, within ms: its status, -1 still running (killed). */
static int
reap(pid_t pid, int ms)
{
	uint64_t	end = now_ms() + (uint64_t)ms;
	int		ws;

	while (now_ms() < end) {
		if (waitpid(pid, &ws, WNOHANG) == pid)
			return (ws);
		(void)usleep(10000);
	}
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, &ws, 0);
	return (-1);
}

/* The log so far, as a string. */
static char *
log_read(int log)
{
	static char	b[65536];
	ssize_t		n;

	n = pread(log, b, sizeof(b) - 1, 0);
	b[n > 0 ? n : 0] = '\0';
	return (b);
}

static int
send_msg(uint32_t type, void *m, size_t len)
{
	struct vgw_hdr	*h = m;

	h->type = type;
	h->len = (uint32_t)len;
	h->seq = ++seq;
	return (write(vmm, m, len) == (ssize_t)len ? 0 : -1);
}

/*
 * One message from vmm-gfx on sock within ms into buf: its length, 0 at
 * a hang-up, -1 none; a descriptor beside it in *fd (else -1).
 */
static ssize_t
recv_on(int sock, uint8_t *buf, size_t size, int ms, int *fd)
{
	struct pollfd	 pfd;
	struct msghdr	 mh;
	struct iovec	 iov;
	struct cmsghdr	*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(4 * sizeof(int))];
	} cm;
	ssize_t		 n;

	*fd = -1;
	pfd.fd = sock;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, ms) <= 0)
		return (-1);
	iov.iov_base = buf;
	iov.iov_len = size;
	memset(&mh, 0, sizeof(mh));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	mh.msg_control = cm.b;
	mh.msg_controllen = sizeof(cm.b);
	if ((n = recvmsg(sock, &mh, MSG_CMSG_CLOEXEC)) < 0)
		return (0);
	for (cp = CMSG_FIRSTHDR(&mh); cp != NULL; cp = CMSG_NXTHDR(&mh, cp))
		if (cp->cmsg_level == SOL_SOCKET &&
		    cp->cmsg_type == SCM_RIGHTS &&
		    cp->cmsg_len == CMSG_LEN(sizeof(int)))
			memcpy(fd, CMSG_DATA(cp), sizeof(int));
	return (n);
}

/* The same on the VMM's end. */
static ssize_t
recv_msg(uint8_t *buf, size_t size, int ms, int *fd)
{
	return (recv_on(vmm, buf, size, ms, fd));
}

/*
 * EXPORT of res on the frame channel: its reply's code, 0 not one whole
 * of its sequence number and res; the dma-buf in *fd with OK, else -1.
 */
static uint32_t
export(uint32_t res, int *fd)
{
	static uint64_t		fseq;
	struct vgf_export	m;
	struct vgf_export_reply	r;
	uint8_t			b[VGF_READ];
	ssize_t			n;

	memset(&m, 0, sizeof(m));
	m.hdr.type = VGF_EXPORT;
	m.hdr.len = sizeof(m);
	m.hdr.seq = ++fseq;
	m.res = res;
	*fd = -1;
	if (write(chan, &m, sizeof(m)) != (ssize_t)sizeof(m))
		return (0);
	n = recv_on(chan, b, sizeof(b), 2000, fd);
	memset(&r, 0, sizeof(r));
	if (n == (ssize_t)sizeof(r))
		memcpy(&r, b, sizeof(r));
	if (n != (ssize_t)sizeof(r) || vgf_check(b, (size_t)n) !=
	    VGF_EXPORT_REPLY || r.hdr.seq != fseq || r.res != res ||
	    (r.code == VGF_OK) != (*fd != -1)) {
		if (*fd != -1)
			(void)close(*fd);
		*fd = -1;
		return (0);
	}
	return (r.code);
}

/* fd's dma-buf exporter, as /proc's fdinfo names it: "i915", or "". */
static const char *
exporter(int fd)
{
	static char	 name[64];
	char		 path[64], line[128];
	FILE		*f;

	name[0] = '\0';
	(void)snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
	if ((f = fopen(path, "r")) == NULL)
		return (name);
	while (fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "exp_name: %63s", name) == 1)
			break;
	(void)fclose(f);
	return (name);
}

/* The next message, of type, within 2 s; its length or -1. */
static ssize_t
expect(uint32_t type, void *buf, size_t size, int *fd)
{
	struct vgw_hdr	h;
	ssize_t		n;

	if ((n = recv_msg(buf, size, 2000, fd)) < (ssize_t)sizeof(h))
		return (-1);
	memcpy(&h, buf, sizeof(h));
	return (h.type == type && vgw_check(buf, (size_t)n) == type ? n : -1);
}

static uint32_t
reply_code(void)
{
	struct vgw_reply	r;
	int			fd;

	if (expect(VGW_REPLY, &r, sizeof(r), &fd) != sizeof(r))
		return (0);
	return (r.hdr.seq == seq ? r.code : 0);
}

/*
 * A run of requests, in one SUBMIT on the context; each request's
 * response area set to its length first, as Mesa's driver does.  1 when
 * the shared page's seqno reached the last request's.
 */
static uint8_t	cbuf[VGW_PIECE_MAX];
static size_t	clen;

static void *
ccmd(uint32_t cmd, size_t len, uint32_t rsp_off, uint32_t rsp_len)
{
	struct ccmd_req	*r = (struct ccmd_req *)(cbuf + clen);
	uint32_t	 off = ((struct ccmd_shmem *)shm)->rsp_mem_offset;

	memset(r, 0, len);
	r->cmd = cmd;
	r->len = (uint32_t)len;
	r->seqno = ++ccmd_seqno;
	r->rsp_off = rsp_off;
	clen += len;
	if (rsp_len != 0) {
		memset(shm + off + rsp_off, 0xa5, rsp_len);
		memcpy(shm + off + rsp_off, &rsp_len, sizeof(rsp_len));
	}
	return (r);
}

static void *
rsp(uint32_t rsp_off)
{
	return (shm + ((struct ccmd_shmem *)shm)->rsp_mem_offset + rsp_off);
}

static int
ccmd_send(void)
{
	struct {
		struct vgw_submit	s;
		uint8_t			b[VGW_PIECE_MAX];
	} m;
	struct vgw_fence	f;
	uint64_t		end;
	int			fd;
	static uint64_t		fence;

	memset(&m.s, 0, sizeof(m.s));
	m.s.ctx = ccmd_ctx;
	m.s.total = (uint32_t)clen;
	m.s.size = (uint32_t)clen;
	memcpy(m.b, cbuf, clen);
	clen = 0;
	if (send_msg(VGW_SUBMIT, &m, sizeof(m.s) + m.s.total) != 0)
		return (0);
	/* A fence behind it: the work is read when it signals. */
	memset(&f, 0, sizeof(f));
	f.ctx = ccmd_ctx;
	f.ring = 0;
	f.fence = ++fence;
	if (send_msg(VGW_FENCE, &f, sizeof(f)) != 0 ||
	    expect(VGW_FENCE_SIGNALED, &f, sizeof(f), &fd) != sizeof(f) ||
	    f.fence != fence)
		return (0);
	for (end = now_ms() + 2000; now_ms() < end; )
		if (__atomic_load_n(&((struct ccmd_shmem *)shm)->seqno,
		    __ATOMIC_ACQUIRE) == ccmd_seqno)
			return (1);
	return (0);
}

/* An ioctl through IOCTL_SIMPLE: the response's ret, payload after. */
struct simple_rsp {
	uint32_t	len;
	int32_t		ret;
	uint8_t		payload[64];
};

static struct simple_rsp *
simple(unsigned long req, const void *arg, uint32_t rsp_off)
{
	struct {
		struct ccmd_req	hdr;
		uint32_t	cmd;
		uint32_t	pad;
		uint8_t		payload[64];
	} *r;
	size_t	 n = _IOC_SIZE(req);

	r = ccmd(CCMD_IOCTL_SIMPLE, 24 + n, rsp_off, (uint32_t)(8 +
	    ((req & IOC_OUT) ? n : 0)));
	r->cmd = (uint32_t)req;
	memcpy(r->payload, arg, n);
	return (rsp(rsp_off));
}

/*
 * GEM_CONTEXT_CREATE with one SETPARAM of param and value, data after
 * it when size is not 0; ret in the response, the id in *id.
 */
struct ctx_rsp {
	uint32_t	len;
	uint32_t	pad;
	int32_t		ret;
	uint32_t	ctx_id;
};

static struct ctx_rsp *
ctx_create(uint64_t param, uint64_t value, uint32_t size,
    const void *data, uint32_t rsp_off)
{
	struct {
		struct ccmd_req	hdr;
		uint32_t	flags;
		uint32_t	params_size;
		struct drm_i915_gem_context_create_ext_setparam p;
		uint8_t		data[16];
	} *r;

	r = ccmd(CCMD_GEM_CONTEXT_CREATE, 24 + sizeof(r->p) + size, rsp_off,
	    sizeof(struct ctx_rsp));
	r->flags = I915_CONTEXT_CREATE_FLAGS_USE_EXTENSIONS;
	r->params_size = (uint32_t)sizeof(r->p) + size;
	r->p.base.name = I915_CONTEXT_CREATE_EXT_SETPARAM;
	r->p.param.param = param;
	r->p.param.value = value;
	r->p.param.size = size;
	if (size != 0)
		memcpy(r->data, data, size);
	return (rsp(rsp_off));
}

/*
 * A second DRM file in vmm-gfx: guest context handle, its shared page
 * blob res made and mapped.  The mapping, or MAP_FAILED.
 */
static uint8_t *
file_open(uint32_t handle, uint32_t res)
{
	struct vgw_ctx_create	cc;
	struct vgw_blob_create	bc;
	struct vgw_map		m;
	struct vgw_map_reply	mr;
	void			*p;
	int			fd;

	memset(&cc, 0, sizeof(cc));
	cc.ctx = handle;
	cc.capset = VGPU_CAPSET_DRM;
	(void)send_msg(VGW_CTX_CREATE, &cc, sizeof(cc));
	if (reply_code() != VGPU_RESP_OK_NODATA)
		return (MAP_FAILED);
	memset(&bc, 0, sizeof(bc));
	bc.ctx = handle;
	bc.res = res;
	bc.size = SHMEM_SIZE;
	bc.flags = VGPU_BLOB_FLAG_MAPPABLE;
	(void)send_msg(VGW_BLOB_CREATE, &bc, sizeof(bc));
	if (reply_code() != VGPU_RESP_OK_NODATA)
		return (MAP_FAILED);
	memset(&m, 0, sizeof(m));
	m.res = res;
	m.size = SHMEM_SIZE;
	(void)send_msg(VGW_MAP, &m, sizeof(m));
	if (expect(VGW_MAP_REPLY, &mr, sizeof(mr), &fd) != sizeof(mr) ||
	    fd == -1)
		return (MAP_FAILED);
	p = mmap(NULL, SHMEM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	(void)close(fd);
	return (p);
}

/*
 * n GEM_CONTEXT_CREATEs in one SUBMIT on the current file: how many were
 * made and refused (ENOSPC), the id of the last made in *last, and
 * whether the one after the made ones was refused.  0 when the SUBMIT
 * did not run.
 */
static int
ctx_creates(int n, uint32_t *made, uint32_t *refused, uint32_t *last)
{
	struct drm_i915_gem_context_create	cc;
	struct simple_rsp			*sr[32];
	int					i, ok;

	memset(&cc, 0, sizeof(cc));
	for (i = 0; i < n; i++)
		sr[i] = simple(DRM_IOCTL_I915_GEM_CONTEXT_CREATE, &cc,
		    (uint32_t)i * 32);
	ok = ccmd_send();
	*made = *refused = 0;
	for (i = 0; i < n; i++) {
		if (sr[i]->ret == 0) {
			(*made)++;
			memcpy(last, sr[i]->payload, sizeof(*last));
		} else if (sr[i]->ret == ENOSPC)
			(*refused)++;
	}
	return (ok);
}

static void
test_refusals(void)
{
	struct drm_i915_gem_context_create	cc;
	struct vgw_ctx_destroy			xd;
	struct vgw_ctx_create			xc;
	struct drm_i915_gem_vm_control		vc;
	struct drm_i915_gem_context_destroy	cd;
	struct {
		struct ccmd_req	hdr;
		uint32_t	param;
		uint32_t	value;
	} *gp;
	struct {
		struct ccmd_req	hdr;
		uint64_t	flags;
		uint64_t	context_id;
		uint32_t	buffer_count;
		uint32_t	batch_start_offset;
		uint32_t	batch_len;
		uint32_t	relocs_count;
	} *ex;
	struct simple_rsp	*sr[70];
	struct ctx_rsp		*cr;
	uint64_t		 engines = 1;
	uint32_t		 made = 0, last = 0, refused = 0, bit, n;
	uint32_t		 a_seqno;
	uint8_t			*a_shm, *p;
	int			 i, ok;

	/* The path: the guest's GETPARAM of the chipset. */
	gp = ccmd(CCMD_GETPARAM, sizeof(*gp), 0, 16);
	gp->param = I915_PARAM_CHIPSET_ID;
	CHECK(ccmd_send() && ((int32_t *)rsp(0))[2] == 0 &&
	    ((uint32_t *)rsp(0))[3] == device_id,
	    "the guest's GETPARAM: the GPU's own chipset id");

	/*
	 * 16 contexts in all of vmm-gfx's files, each file's default one
	 * among them, then ENOSPC: this file's default and 10 more, a
	 * second file's default and 4, whose 17th is refused; its end gives
	 * its 5 back, and this file takes 5 more, then its 17th refused
	 * too.  A third file, whose default would be the 17th, is refused
	 * whole.
	 */
	ok = ctx_creates(10, &made, &refused, &last);
	CHECK(ok && made == 10 && refused == 0,
	    "10 i915 contexts on one file, after its default");
	if ((p = file_open(HANDLE + 2, 9)) == MAP_FAILED) {
		CHECK(0, "a second file, its shared page mapped");
		return;
	}
	a_shm = shm;
	a_seqno = ccmd_seqno;
	shm = p;
	ccmd_seqno = 0;
	ccmd_ctx = HANDLE + 2;
	ok = ctx_creates(8, &made, &refused, &n);
	CHECK(ok && made == 4 && refused == 4,
	    "4 more on a second file, after its default: the 17th in all "
	    "refused (ENOSPC)");
	memset(&xd, 0, sizeof(xd));
	xd.ctx = HANDLE + 2;
	(void)send_msg(VGW_CTX_DESTROY, &xd, sizeof(xd));
	(void)munmap(shm, SHMEM_SIZE);
	shm = a_shm;
	ccmd_seqno = a_seqno;
	ccmd_ctx = HANDLE;
	ok = ctx_creates(7, &made, &refused, &last);
	CHECK(ok && made == 5 && refused == 2,
	    "the second file's end gives its 5 back, its default among "
	    "them: 5 more here, the 17th refused");
	CHECK(last != 0 && last < 64,
	    "every context id below 64: the ban mask holds it");
	memset(&xc, 0, sizeof(xc));
	xc.ctx = HANDLE + 3;
	xc.capset = VGPU_CAPSET_DRM;
	(void)send_msg(VGW_CTX_CREATE, &xc, sizeof(xc));
	CHECK(reply_code() != VGPU_RESP_OK_NODATA,
	    "a third file at 16 live: refused, its default the 17th");
	memset(&cc, 0, sizeof(cc));
	memset(&cd, 0, sizeof(cd));
	cd.ctx_id = last;
	sr[0] = simple(DRM_IOCTL_I915_GEM_CONTEXT_DESTROY, &cd, 0);
	sr[1] = simple(DRM_IOCTL_I915_GEM_CONTEXT_CREATE, &cc, 32);
	CHECK(ccmd_send() && sr[0]->ret == 0 && sr[1]->ret == 0,
	    "one destroyed, one more made");

	/* 16 VMs, then ENOSPC; extensions refused. */
	memset(&vc, 0, sizeof(vc));
	for (i = 0; i < 17; i++)
		sr[i] = simple(DRM_IOCTL_I915_GEM_VM_CREATE, &vc,
		    (uint32_t)i * 32);
	ok = ccmd_send();
	for (i = 0, made = refused = 0; i < 17; i++) {
		if (sr[i]->ret == 0)
			made++;
		else if (sr[i]->ret == ENOSPC)
			refused++;
	}
	CHECK(ok && made == 16 && refused == 1 && sr[16]->ret == ENOSPC,
	    "16 i915 VMs, the 17th refused (ENOSPC)");
	vc.extensions = 0x1000;
	sr[0] = simple(DRM_IOCTL_I915_GEM_VM_CREATE, &vc, 0);
	n = ccmd_seqno;
	CHECK(!ccmd_send() && ((struct ccmd_shmem *)shm)->seqno == n - 1,
	    "GEM_VM_CREATE with extensions: refused, nothing done");
	ccmd_seqno = ((struct ccmd_shmem *)shm)->seqno;

	/* The context params (the patch's, with the backports'). */
	sr[0] = simple(DRM_IOCTL_I915_GEM_CONTEXT_DESTROY, &cd, 0);
	(void)ccmd_send();
	cr = ctx_create(I915_CONTEXT_PARAM_PERSISTENCE, 1, 0, NULL, 0);
	CHECK(ccmd_send() && cr->ret == EPERM,
	    "a context asking PERSISTENCE 1: refused (EPERM)");
	cr = ctx_create(I915_CONTEXT_PARAM_PROTECTED_CONTENT, 0, 0, NULL, 0);
	CHECK(ccmd_send() && cr->ret == EPERM,
	    "a context asking PROTECTED_CONTENT: refused (EPERM)");
	cr = ctx_create(I915_CONTEXT_PARAM_PERSISTENCE, 0, 0, NULL, 0);
	CHECK(ccmd_send() && cr->ret == 0 && cr->ctx_id != 0,
	    "a context asking PERSISTENCE 0: made");
	cd.ctx_id = cr->ctx_id;
	(void)ctx_create(I915_CONTEXT_PARAM_ENGINES, 0, sizeof(engines),
	    &engines, 0);
	n = ccmd_seqno;
	CHECK(!ccmd_send() && ((struct ccmd_shmem *)shm)->seqno == n - 1,
	    "an ENGINES param with extensions set: refused, nothing done");
	ccmd_seqno = ((struct ccmd_shmem *)shm)->seqno;
	/*
	 * The PERSISTENCE 0 one destroyed: 15 live, so the second file
	 * below, the shareable buffer's, is made.
	 */
	sr[0] = simple(DRM_IOCTL_I915_GEM_CONTEXT_DESTROY, &cd, 0);
	CHECK(ccmd_send() && sr[0]->ret == 0,
	    "the PERSISTENCE 0 context destroyed");

	/* Every execbuffer flag outside Mesa's: refused before i915. */
	for (bit = 0, made = refused = 0; bit < 64; bit++) {
		if (EXEC_ALLOWED & (1ULL << bit))
			continue;
		ex = ccmd(CCMD_GEM_EXECBUFFER2, sizeof(*ex), bit * 16, 8);
		ex->flags = 1ULL << bit;
		made++;
	}
	ok = ccmd_send();
	for (bit = 0; bit < 64; bit++)
		if (!(EXEC_ALLOWED & (1ULL << bit)) &&
		    ((int32_t *)rsp(bit * 16))[1] == EINVAL)
			refused++;
	CHECK(ok && made == refused &&
	    made == 64 - (uint32_t)__builtin_popcountll(EXEC_ALLOWED),
	    "each execbuffer flag outside the mask: refused (EINVAL)");
	ex = ccmd(CCMD_GEM_EXECBUFFER2, sizeof(*ex), 0, 8);
	ex->flags = I915_EXEC_BSD | I915_EXEC_BSD_RING2;
	CHECK(ccmd_send() && ((int32_t *)rsp(0))[1] == EINVAL,
	    "the BSD ring select: refused (EINVAL)");
}

/* The real vmm-gfx, served as the VMM and the guest would. */
static void
test_wire(const char *bin)
{
	struct {
		struct vgw_capset	c;
		uint8_t			b[VGW_CAPSET_MAX];
	} cap;
	struct capset_drm	 cd;
	struct vgw_hello	 h;
	struct vgw_ctx_create	 cc;
	struct vgw_blob_create	 bc;
	struct vgw_map		 m;
	struct vgw_map_reply	 mr;
	struct vgw_fence	 f;
	struct vgw_ctx_destroy	 xd;
	struct {
		struct ccmd_req	hdr;
		uint64_t	size;
		uint32_t	blob_id;
		uint32_t	pad;
	} *gc;
	struct {
		struct ccmd_req	hdr;
		uint64_t	flags;
		uint64_t	context_id;
		uint32_t	buffer_count;
		uint32_t	batch_start_offset;
		uint32_t	batch_len;
		uint32_t	relocs_count;
		struct drm_i915_gem_exec_object2 obj;
	} *eb;
	struct dma_buf_sync	 ds;
	struct vgw_ctx_res	 cr;
	uint32_t		 batch[2] = { BATCH_END, 0 };
	struct statfs		 sfs;
	struct stat		 st;
	char			 path[64], line[256];
	FILE			*sf;
	uint64_t		 t0;
	ssize_t			 n;
	pid_t			 pid;
	int			 log, fd, ws, seals, secc = -1;
	void			*p;

	printf("--- the real vmm-gfx, %s alone in its /dev/dri, the sysfs "
	    "subset at /sys ---\n", node);
	if ((pid = spawn(bin, SP_FRAMES, &log)) == -1) {
		printf("SKIP: no user namespace for vmm-gfx's root\n");
		return;
	}
	memset(&h, 0, sizeof(h));
	h.version = VGW_VERSION;
	h.capset = VGPU_CAPSET_DRM;
	t0 = now_ms();
	(void)send_msg(VGW_HELLO, &h, sizeof(h));
	n = recv_msg((uint8_t *)&cap, sizeof(cap), SETUP_MS, &fd);
	t0 = now_ms() - t0;
	/* The list, read the moment CAPSET is here. */
	(void)snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
	if ((sf = fopen(path, "r")) != NULL) {
		while (fgets(line, sizeof(line), sf) != NULL)
			if (sscanf(line, "Seccomp: %d", &secc) == 1)
				break;
		(void)fclose(sf);
	}
	memset(&cd, 0, sizeof(cd));
	if (n > (ssize_t)sizeof(cap.c))
		memcpy(&cd, cap.b, sizeof(cd) < (size_t)n - sizeof(cap.c) ?
		    sizeof(cd) : (size_t)n - sizeof(cap.c));
	CHECK(n > 0 && vgw_check((uint8_t *)&cap, (size_t)n) == VGW_CAPSET &&
	    cap.c.id == VGPU_CAPSET_DRM && t0 < SETUP_MS,
	    "HELLO: CAPSET of native context, within the VMM's 5 seconds");
	printf("  (CAPSET after %llu ms)\n", (unsigned long long)t0);
	CHECK(cd.context_type == CTX_I915 && cd.pci_device_id == device_id,
	    "the capset: i915's context type, this GPU's device id");
	CHECK(secc == 2, "its seccomp list is in when CAPSET comes");
	CHECK(fd == -1, "CAPSET carries no descriptor");

	memset(&cc, 0, sizeof(cc));
	cc.ctx = HANDLE;
	cc.capset = VGPU_CAPSET_DRM;
	cc.nlen = 2;
	memcpy(cc.name, "hw", 2);
	(void)send_msg(VGW_CTX_CREATE, &cc, sizeof(cc));
	CHECK(reply_code() == VGPU_RESP_OK_NODATA, "CTX_CREATE: OK");

	memset(&bc, 0, sizeof(bc));
	bc.ctx = HANDLE;
	bc.res = 1;
	bc.blob_id = 0;
	bc.size = SHMEM_SIZE;
	bc.flags = VGPU_BLOB_FLAG_MAPPABLE;
	(void)send_msg(VGW_BLOB_CREATE, &bc, sizeof(bc));
	CHECK(reply_code() == VGPU_RESP_OK_NODATA,
	    "BLOB_CREATE of the shared page: OK");

	memset(&m, 0, sizeof(m));
	m.res = 1;
	m.size = SHMEM_SIZE;
	(void)send_msg(VGW_MAP, &m, sizeof(m));
	n = expect(VGW_MAP_REPLY, &mr, sizeof(mr), &fd);
	seals = fd != -1 ? fcntl(fd, F_GET_SEALS) : 0;
	CHECK(n == sizeof(mr) && mr.code == VGPU_RESP_OK_NODATA &&
	    mr.hdr.seq == seq && mr.cache == VGW_CACHE_CACHED &&
	    mr.size == SHMEM_SIZE && fd != -1,
	    "MAP of the shared page: OK, cached, its size, one descriptor");
	CHECK(fd != -1 && fstatfs(fd, &sfs) == 0 &&
	    sfs.f_type == TMPFS_MAGIC && fstat(fd, &st) == 0 &&
	    S_ISREG(st.st_mode) && st.st_size == SHMEM_SIZE &&
	    (seals & (F_SEAL_SHRINK | F_SEAL_GROW)) ==
	    (F_SEAL_SHRINK | F_SEAL_GROW),
	    "the descriptor: a sealed memfd of the blob's size");
	CHECK(fd != -1 && (uint64_t)st.st_blocks * 512 >= SHMEM_SIZE,
	    "its pages faulted in by vmm-gfx before the reply");
	shm = fd == -1 ? MAP_FAILED : mmap(NULL, SHMEM_SIZE, PROT_READ |
	    PROT_WRITE, MAP_SHARED, fd, 0);
	if (fd != -1)
		(void)close(fd);
	if (shm == MAP_FAILED) {
		printf("  FAIL: the shared page could not be mapped\n");
		tests_run++;
		goto end;
	}
	CHECK(((struct ccmd_shmem *)shm)->rsp_mem_offset ==
	    sizeof(struct ccmd_shmem),
	    "the shared page: its responses after i915's header");

	test_refusals();

	/* A buffer of the GPU, made by the guest, mapped: a dma-buf. */
	gc = ccmd(CCMD_GEM_CREATE, sizeof(*gc), 0, 0);
	gc->size = GEM_SIZE;
	gc->blob_id = 5;
	CHECK(ccmd_send(), "the guest's GEM_CREATE of a buffer");
	memset(&bc, 0, sizeof(bc));
	bc.ctx = HANDLE;
	bc.res = 2;
	bc.blob_id = 5;
	bc.size = GEM_SIZE;
	bc.flags = VGPU_BLOB_FLAG_MAPPABLE;
	(void)send_msg(VGW_BLOB_CREATE, &bc, sizeof(bc));
	CHECK(reply_code() == VGPU_RESP_OK_NODATA,
	    "BLOB_CREATE of that buffer: OK");
	m.res = 2;
	m.size = GEM_SIZE;
	(void)send_msg(VGW_MAP, &m, sizeof(m));
	n = expect(VGW_MAP_REPLY, &mr, sizeof(mr), &fd);
	CHECK(n == sizeof(mr) && mr.code == VGPU_RESP_OK_NODATA &&
	    mr.size == GEM_SIZE && mr.cache >= VGW_CACHE_CACHED &&
	    mr.cache <= VGW_CACHE_WC && fd != -1 && fstatfs(fd, &sfs) == 0 &&
	    sfs.f_type == DMA_BUF_MAGIC && fstat(fd, &st) == 0 &&
	    st.st_size >= GEM_SIZE,
	    "MAP of the buffer: a dma-buf of at least its size");
	printf("  (the buffer's cache type %u)\n", mr.cache);
	p = fd == -1 ? MAP_FAILED : mmap(NULL, GEM_SIZE, PROT_READ |
	    PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(p != MAP_FAILED, "the dma-buf maps, as the VMM will map it");
	if (p != MAP_FAILED) {
		/* The batch: its end, written as a CPU writes a dma-buf. */
		memset(&ds, 0, sizeof(ds));
		ds.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE;
		(void)ioctl(fd, DMA_BUF_IOCTL_SYNC, &ds);
		memset(p, 0, GEM_SIZE);
		memcpy(p, batch, sizeof(batch));
		ds.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
		(void)ioctl(fd, DMA_BUF_IOCTL_SYNC, &ds);
		(void)munmap(p, GEM_SIZE);
	}
	if (fd != -1)
		(void)close(fd);

	/*
	 * That batch run on the render ring, the guest's default context:
	 * the ring's timeline and its fence thread made, under the list, and
	 * a FENCE on the ring signaled from that thread.
	 */
	eb = ccmd(CCMD_GEM_EXECBUFFER2, sizeof(*eb), 0, 8);
	eb->flags = I915_EXEC_RENDER;
	eb->buffer_count = 1;
	eb->batch_len = sizeof(batch);
	eb->obj.handle = 2;		/* the guest names it by its resource */
	CHECK(ccmd_send() && ((int32_t *)rsp(0))[1] == 0,
	    "an empty batch on the render ring: run");
	memset(&f, 0, sizeof(f));
	f.ctx = HANDLE;
	f.ring = 1 + I915_EXEC_RENDER;	/* virglrenderer's ring of it */
	f.fence = 1;
	(void)send_msg(VGW_FENCE, &f, sizeof(f));
	CHECK(expect(VGW_FENCE_SIGNALED, &f, sizeof(f), &fd) == sizeof(f) &&
	    f.ctx == HANDLE && f.ring == 1 + I915_EXEC_RENDER && f.fence == 1,
	    "its FENCE: signaled by the ring's fence thread");

	/*
	 * A shareable buffer of this context attached to a second: its
	 * dma-buf imported on the second's DRM file, its size read.
	 */
	gc = ccmd(CCMD_GEM_CREATE, sizeof(*gc), 0, 0);
	gc->size = GEM_SIZE;
	gc->blob_id = 6;
	CHECK(ccmd_send(), "the guest's GEM_CREATE of a shareable buffer");
	bc.res = 3;
	bc.blob_id = 6;
	bc.flags = VGPU_BLOB_FLAG_MAPPABLE | VGPU_BLOB_FLAG_SHAREABLE;
	(void)send_msg(VGW_BLOB_CREATE, &bc, sizeof(bc));
	CHECK(reply_code() == VGPU_RESP_OK_NODATA,
	    "BLOB_CREATE of it, shareable: OK");
	cc.ctx = HANDLE + 1;
	(void)send_msg(VGW_CTX_CREATE, &cc, sizeof(cc));
	CHECK(reply_code() == VGPU_RESP_OK_NODATA, "a second CTX_CREATE: OK");
	memset(&cr, 0, sizeof(cr));
	cr.ctx = HANDLE + 1;
	cr.res = 3;
	cr.attach = 1;
	(void)send_msg(VGW_CTX_RES, &cr, sizeof(cr));
	memset(&f, 0, sizeof(f));
	f.ring = VGW_RING_DEVICE;
	f.fence = 2;
	(void)send_msg(VGW_FENCE, &f, sizeof(f));
	CHECK(expect(VGW_FENCE_SIGNALED, &f, sizeof(f), &fd) == sizeof(f) &&
	    f.fence == 2 && strstr(log_read(log), "Could not import") == NULL &&
	    strstr(log_read(log), "lseek failed") == NULL,
	    "it attached to the second context: imported, its size read");

	/*
	 * The frame channel (doc/design-vm-frames.md), under the list
	 * that kills: the shareable buffer exported as i915's dma-buf, the
	 * others refused.  Both refusals are the flag's: virglrenderer
	 * takes the shared page MAPPABLE alone (src/drm/drm_context.c:355),
	 * so a descriptor not a dma-buf is the fake's to prove.
	 */
	CHECK(export(3, &fd) == VGF_OK && fd != -1 &&
	    fstatfs(fd, &sfs) == 0 && sfs.f_type == DMA_BUF_MAGIC &&
	    strcmp(exporter(fd), "i915") == 0 && lseek(fd, 0, SEEK_END) >=
	    GEM_SIZE, "EXPORT of the shareable buffer: OK, i915's dma-buf of "
	    "at least its size");
	if (fd != -1)
		(void)close(fd);
	CHECK(export(2, &fd) == VGF_KIND && export(1, &fd) == VGF_KIND &&
	    export(99, &fd) == VGF_UNKNOWN,
	    "EXPORT of the buffer and of the shared page, neither "
	    "SHAREABLE: KIND; of an id never named: UNKNOWN");
	memset(&xd, 0, sizeof(xd));
	xd.ctx = HANDLE + 1;
	(void)send_msg(VGW_CTX_DESTROY, &xd, sizeof(xd));

	/* The device's fence; then the context's end. */
	memset(&f, 0, sizeof(f));
	f.ring = VGW_RING_DEVICE;
	f.fence = 3;
	(void)send_msg(VGW_FENCE, &f, sizeof(f));
	CHECK(expect(VGW_FENCE_SIGNALED, &f, sizeof(f), &fd) == sizeof(f) &&
	    f.ctx == 0 && f.fence == 3, "the device's FENCE: signaled");
	memset(&xd, 0, sizeof(xd));
	xd.ctx = HANDLE;
	(void)send_msg(VGW_CTX_DESTROY, &xd, sizeof(xd));
	(void)munmap(shm, SHMEM_SIZE);
end:
	(void)close(vmm);
	vmm = -1;
	(void)close(chan);
	chan = -1;
	ws = reap(pid, 5000);
	CHECK(ws != -1 && WIFEXITED(ws) && WEXITSTATUS(ws) == 0,
	    "the VMM hangs up: vmm-gfx ends 0, no call refused by its list");
	if (ws == -1 || !WIFEXITED(ws) || WEXITSTATUS(ws) != 0)
		printf("%s", log_read(log));
	CHECK(strstr(log_read(log), "ended: the VMM hung up") != NULL,
	    "its last line: the VMM hung up");
	CHECK(strstr(log_read(log), "vmm-gfx hwtest: virglrenderer: ") !=
	    NULL &&
	    strstr(log_read(log), "i915 context refused: 16 live") !=
	    NULL, "virglrenderer's lines under vmm-gfx's prefix, the "
	    "refusal among them");
	if (strstr(log_read(log), "i915 context refused: 16 live") == NULL)
		printf("%s", log_read(log));
	CHECK(strstr(log_read(log), "default context refused or left "
	    "persistent") != NULL,
	    "the third file refused at its default context, in the log");
	(void)close(log);
}

/* A root holding two render nodes is not vmm-gfx's. */
static void
test_two_nodes(const char *bin)
{
	struct dirent	*de;
	struct vgw_hello h;
	DIR		*d;
	uint8_t		 b[64];
	pid_t		 pid;
	int		 log, nodes = 0, fd, ws;

	if ((d = opendir("/dev/dri")) != NULL) {
		while ((de = readdir(d)) != NULL)
			nodes += strncmp(de->d_name, "renderD", 7) == 0;
		(void)closedir(d);
	}
	if (nodes < 2) {
		printf("SKIP: one render node on this box: no root of two\n");
		return;
	}
	if ((pid = spawn(bin, SP_ALL, &log)) == -1) {
		printf("SKIP: no user namespace for vmm-gfx's root\n");
		return;
	}
	memset(&h, 0, sizeof(h));
	h.version = VGW_VERSION;
	h.capset = VGPU_CAPSET_DRM;
	(void)send_msg(VGW_HELLO, &h, sizeof(h));
	CHECK(recv_msg(b, sizeof(b), SETUP_MS, &fd) == 0,
	    "a root of two render nodes: vmm-gfx hangs up, no CAPSET");
	ws = reap(pid, 5000);
	CHECK(ws != -1 && WIFEXITED(ws) && WEXITSTATUS(ws) == 1 &&
	    strstr(log_read(log), "render nodes, not the one") != NULL,
	    "it ends 1, and says why");
	(void)close(vmm);
	vmm = -1;
	(void)close(log);
}

/*
 * An end that takes descriptors is not vmm-gfx's, nor a frame channel
 * that is the wire: it will not start.
 */
static void
test_end_rights(const char *bin)
{
	pid_t	pid;
	int	log, ws;

	if ((pid = spawn(bin, SP_RIGHTS, &log)) == -1) {
		printf("SKIP: no user namespace for vmm-gfx's root\n");
		return;
	}
	ws = reap(pid, 5000);
	CHECK(ws != -1 && WIFEXITED(ws) && WEXITSTATUS(ws) == 1 &&
	    strstr(log_read(log), "takes no descriptor") != NULL,
	    "its end taking descriptors: vmm-gfx will not start");
	(void)close(vmm);
	vmm = -1;
	(void)close(log);
	if ((pid = spawn(bin, SP_FRAMES_RIGHTS, &log)) == -1) {
		printf("SKIP: no user namespace for vmm-gfx's root\n");
		return;
	}
	ws = reap(pid, 5000);
	CHECK(ws != -1 && WIFEXITED(ws) && WEXITSTATUS(ws) == 1 &&
	    strstr(log_read(log), "-F 4: not a connected") != NULL,
	    "its frame channel's end taking descriptors: vmm-gfx will not "
	    "start");
	(void)close(vmm);
	vmm = -1;
	(void)close(chan);
	chan = -1;
	(void)close(log);
	if ((pid = spawn(bin, SP_FRAMES_WIRE, &log)) == -1) {
		printf("SKIP: no user namespace for vmm-gfx's root\n");
		return;
	}
	ws = reap(pid, 5000);
	CHECK(ws != -1 && WIFEXITED(ws) && WEXITSTATUS(ws) == 1 &&
	    strstr(log_read(log), "-F 4: the socket of -R 3") != NULL,
	    "its frame channel a copy of the wire's end: vmm-gfx will not "
	    "start");
	(void)close(vmm);
	vmm = -1;
	(void)close(log);
}

/*
 * The screen's vmm-gfx (-I) on this GPU takes i915's native context
 * alone (doc/design-gfx-all-vm.md, decision 19): this vmm-gfx carries
 * Venus until Mesa leaves it, and the screen's role never reaches it.  A
 * Venus context is refused, the native one then taken; started on Venus
 * it will not start.
 */
static void
test_screen_role(const char *bin)
{
	struct {
		struct vgw_capset	c;
		uint8_t			b[VGW_CAPSET_MAX];
	} cap;
	struct vgw_hello	 h;
	struct vgw_ctx_create	 cc;
	ssize_t			 n;
	pid_t			 pid;
	int			 log, fd, ws;

	printf("--- the screen's vmm-gfx: native context alone ---\n");
	if ((pid = spawn(bin, SP_FRAMES | SP_IMPORT, &log)) == -1) {
		printf("SKIP: no user namespace for vmm-gfx's root\n");
		return;
	}
	memset(&h, 0, sizeof(h));
	h.version = VGW_VERSION;
	h.capset = VGPU_CAPSET_DRM;
	(void)send_msg(VGW_HELLO, &h, sizeof(h));
	n = recv_msg((uint8_t *)&cap, sizeof(cap), SETUP_MS, &fd);
	CHECK(n > 0 && vgw_check((uint8_t *)&cap, (size_t)n) == VGW_CAPSET &&
	    cap.c.id == VGPU_CAPSET_DRM, "-I: HELLO, native context's capset");
	memset(&cc, 0, sizeof(cc));
	cc.ctx = HANDLE;
	cc.capset = VGPU_CAPSET_VENUS;
	cc.nlen = 5;
	memcpy(cc.name, "venus", 5);
	(void)send_msg(VGW_CTX_CREATE, &cc, sizeof(cc));
	CHECK(reply_code() == VGPU_RESP_ERR_INVALID_PARAMETER &&
	    strstr(log_read(log), "native context's alone") != NULL,
	    "a Venus context: refused, and said");
	cc.ctx = HANDLE + 1;
	cc.capset = VGPU_CAPSET_DRM;
	cc.nlen = 6;
	memcpy(cc.name, "screen", 6);
	(void)send_msg(VGW_CTX_CREATE, &cc, sizeof(cc));
	CHECK(reply_code() == VGPU_RESP_OK_NODATA,
	    "then i915's native context: taken");
	(void)close(vmm);
	vmm = -1;
	ws = reap(pid, 5000);
	CHECK(ws != -1 && WIFEXITED(ws) && WEXITSTATUS(ws) == 0,
	    "it ends 0 when the VMM hangs up");
	(void)close(chan);
	chan = -1;
	(void)close(ichan);
	ichan = -1;
	(void)close(log);

	gpath = "venus";
	pid = spawn(bin, SP_FRAMES | SP_IMPORT, &log);
	gpath = "nctx";
	if (pid == -1) {
		printf("SKIP: no user namespace for vmm-gfx's root\n");
		return;
	}
	ws = reap(pid, 5000);
	CHECK(ws != -1 && WIFEXITED(ws) && WEXITSTATUS(ws) == 1 &&
	    strstr(log_read(log), "-I needs -G nctx") != NULL,
	    "-I with -G venus: vmm-gfx will not start");
	(void)close(vmm);
	vmm = -1;
	(void)close(chan);
	chan = -1;
	(void)close(ichan);
	ichan = -1;
	(void)close(log);
}

/* Venus's commands to vkr (vn_cs.h), put together here. */
static struct vn_cs	vn;

/*
 * A compute shader whose compile asks Mesa's CPU caps, as a guest's first
 * pipeline does: the caps are detected once a process, at the first
 * util_get_cpu_caps (src/util/u_cpu_detect.c:795 in Mesa 26.2.3), with
 * getpid and sched_getaffinity.  A zink guest's first comes from a
 * fragment shader's compile in anv on Intel Rocket Lake (brw_compile_fs,
 * brw_opt_combine_constants: a float immediate tried as a half float,
 * _mesa_float_to_half, util/half_float.h:65), which Gfx 12.5 never
 * tries; this one is a spec constant of QuantizeToF16 on 1.0, which
 * spirv_to_nir folds with the same _mesa_float_to_half on every Intel
 * GPU (src/compiler/spirv/spirv_to_nir.c:3090, nir_opcodes.py's
 * fquantize2f16).  SPIR-V 1.0:
 *
 *	OpCapability Shader
 *	OpMemoryModel Logical GLSL450
 *	OpEntryPoint GLCompute %6 "main"
 *	OpExecutionMode %6 LocalSize 1 1 1
 *	%1 = OpTypeVoid
 *	%2 = OpTypeFunction %1
 *	%3 = OpTypeFloat 32
 *	%4 = OpConstant %3 1.0
 *	%5 = OpSpecConstantOp %3 QuantizeToF16 %4
 *	%6 = OpFunction %1 None %2
 *	%7 = OpLabel
 *	OpReturn
 *	OpFunctionEnd
 */
static const uint32_t	vn_cs_spirv[] = {
	0x07230203, 0x00010000, 0, 8, 0,
	0x00020011, 1,
	0x0003000e, 0, 1,
	0x0005000f, 5, 6, 0x6e69616d, 0,
	0x00060010, 6, 17, 1, 1, 1,
	0x00020013, 1,
	0x00030021, 2, 1,
	0x00030016, 3, 32,
	0x0004002b, 3, 4, 0x3f800000,
	0x00050034, 3, 5, 116, 4,
	0x00050036, 1, 6, 0, 2,
	0x000200f8, 7,
	0x000100fd,
	0x00010038,
};

/* What was built, one SUBMIT on ctx; vn emptied. */
static void
vn_submit(uint32_t ctx)
{
	struct {
		struct vgw_submit	s;
		uint8_t			b[sizeof(vn.b)];
	} m;

	memset(&m.s, 0, sizeof(m.s));
	m.s.ctx = ctx;
	m.s.total = (uint32_t)vn.len;
	m.s.size = (uint32_t)vn.len;
	memcpy(m.b, vn.b, vn.len);
	(void)send_msg(VGW_SUBMIT, &m, sizeof(m.s) + vn.len);
	vn.len = 0;
}

/* The device's FENCE, and its signal: every message before it done. */
static int
device_fence(uint64_t id)
{
	struct vgw_fence	f;
	int			fd;

	memset(&f, 0, sizeof(f));
	f.ring = VGW_RING_DEVICE;
	f.fence = id;
	(void)send_msg(VGW_FENCE, &f, sizeof(f));
	return (expect(VGW_FENCE_SIGNALED, &f, sizeof(f), &fd) == sizeof(f) &&
	    f.ctx == 0 && f.fence == id);
}

/*
 * vmm-gfx's threads, read from here, outside its jail: how many there
 * are, how many have a timer slack of 1 ns, and whether one is vkr's
 * ring thread (vkr_ring_thread names it RING_PREFIX "<ctx>").  -1 when
 * a thread's file cannot be read; a thread that ended between the
 * directory's read and its file's open is not counted.  A thread's
 * slack is at /proc/<tid>: /proc/<pid>/task/<tid> has no timerslack_ns.
 */
static int
slack_threads(pid_t pid, int *one, int *ring)
{
	struct dirent	*de;
	DIR		*d;
	FILE		*f;
	char		 path[TASK_PATH_MAX], v[TASK_LINE_MAX];
	int		 n = 0, got;

	*one = *ring = 0;
	(void)snprintf(path, sizeof(path), "/proc/%d/task", (int)pid);
	if ((d = opendir(path)) == NULL) {
		printf("  (%s: %s)\n", path, strerror(errno));
		return (-1);
	}
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		(void)snprintf(path, sizeof(path), "/proc/%d/task/%s/comm",
		    (int)pid, de->d_name);
		if ((f = fopen(path, "r")) != NULL) {
			if (fgets(v, sizeof(v), f) != NULL &&
			    strncmp(v, RING_PREFIX,
			    sizeof(RING_PREFIX) - 1) == 0)
				*ring = 1;
			(void)fclose(f);
		}
		(void)snprintf(path, sizeof(path),
		    "/proc/%s/timerslack_ns", de->d_name);
		if ((f = fopen(path, "r")) == NULL) {
			if (errno == ENOENT)
				continue;	/* the thread ended */
			printf("  (%s: %s)\n", path, strerror(errno));
			(void)closedir(d);
			return (-1);
		}
		errno = 0;
		got = fgets(v, sizeof(v), f) != NULL;
		if (!got)
			printf("  (%s: %s)\n", path,
			    errno != 0 ? strerror(errno) : "empty");
		(void)fclose(f);
		if (!got) {
			(void)closedir(d);
			return (-1);
		}
		n++;
		if (strcmp(v, "1\n") == 0)
			(*one)++;
		else
			printf("  (thread %s: timer slack %.*s ns)\n",
			    de->d_name, (int)strcspn(v, "\n"), v);
	}
	(void)closedir(d);
	return (n);
}

/*
 * The real vmm-gfx on Venus: anv probed on the node before CAPSET, vkr's
 * capset, its list in by then.  Then what the guest's Venus driver does
 * first, under the list: a context, its ring blob (a memfd vkr makes,
 * sealed by vmm-gfx), a reply stream and a ring on it -- the ring's own
 * thread made, named, spinning, sleeping and idle, and every thread's
 * timer slack 1 ns, read from outside the jail -- the blob imported
 * into a second context and used there, a fence on the CPU ring, and
 * MAP of the blob.  Then anv as vkr drives it for the guest: an
 * instance, its device enumerated, a device made with its queue, a
 * compute pipeline of vn_cs_spirv (its compile asks Mesa's CPU caps,
 * as a guest's first pipeline does), each destroyed, their replies in
 * a second blob, read through its MAP.  A
 * command naming a blob the context lacks fails in vkr and is counted,
 * which proves vkr decoded the ones before it.
 */
static void
test_venus(const char *bin)
{
	struct {
		struct vgw_capset	c;
		uint8_t			b[VGW_CAPSET_MAX];
	} cap;
	struct vgw_hello	 h;
	struct vgw_ctx_create	 cc;
	struct vgw_blob_create	 bc;
	struct vgw_ctx_res	 cr;
	struct vgw_res_unref	 ru;
	struct vgw_ctx_destroy	 xd;
	struct vgw_map		 m;
	struct vgw_map_reply	 mr;
	struct vgw_fence	 f;
	struct timespec		 ts = { 0, 100 * 1000 * 1000 };
	struct statfs		 sfs;
	struct stat		 st;
	char			 path[64], line[256];
	FILE			*sf;
	uint8_t			*rp;
	uint32_t		 vram = 1, rv[5];
	uint64_t		 rid[4];
	uint64_t		 t0;
	ssize_t			 n;
	pid_t			 pid;
	int			 log, fd, ws, seals, secc = -1;
	int			 nthr, one, ring;

	printf("--- the real vmm-gfx on Venus, %s alone in its /dev/dri, "
	    "the sysfs subset at /sys ---\n", node);
	gpath = "venus";
	pid = spawn(bin, 0, &log);
	gpath = "nctx";
	if (pid == -1) {
		printf("SKIP: no user namespace for vmm-gfx's root\n");
		return;
	}
	memset(&h, 0, sizeof(h));
	h.version = VGW_VERSION;
	h.capset = VGPU_CAPSET_VENUS;
	t0 = now_ms();
	(void)send_msg(VGW_HELLO, &h, sizeof(h));
	n = recv_msg((uint8_t *)&cap, sizeof(cap), SETUP_MS, &fd);
	t0 = now_ms() - t0;
	(void)snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
	if ((sf = fopen(path, "r")) != NULL) {
		while (fgets(line, sizeof(line), sf) != NULL)
			if (sscanf(line, "Seccomp: %d", &secc) == 1)
				break;
		(void)fclose(sf);
	}
	CHECK(n > 0 && vgw_check((uint8_t *)&cap, (size_t)n) == VGW_CAPSET &&
	    cap.c.id == VGPU_CAPSET_VENUS && t0 < SETUP_MS,
	    "HELLO: CAPSET of Venus, the probe in it, within the VMM's 5 "
	    "seconds");
	printf("  (CAPSET after %llu ms)\n", (unsigned long long)t0);
	if (n > 0 && cap.c.size >= 160)
		memcpy(&vram, cap.b + 156, sizeof(vram));
	CHECK(n > 0 && cap.c.size >= 160 && ((uint32_t *)cap.b)[0] != 0 &&
	    vram == 0, "vkr's capset: its wire format, no guest VRAM asked");
	CHECK(secc == 2, "Venus's seccomp list is in when CAPSET comes");
	CHECK(fd == -1, "CAPSET carries no descriptor");
	if (n <= 0) {
		printf("%s", log_read(log));
		goto end;
	}

	memset(&cc, 0, sizeof(cc));
	cc.ctx = HANDLE;
	cc.capset = VGPU_CAPSET_VENUS;
	cc.nlen = 2;
	memcpy(cc.name, "vn", 2);
	(void)send_msg(VGW_CTX_CREATE, &cc, sizeof(cc));
	CHECK(reply_code() == VGPU_RESP_OK_NODATA, "CTX_CREATE: OK");
	cc.ctx = HANDLE + 1;
	(void)send_msg(VGW_CTX_CREATE, &cc, sizeof(cc));
	CHECK(reply_code() == VGPU_RESP_OK_NODATA, "a second CTX_CREATE: OK");

	memset(&bc, 0, sizeof(bc));
	bc.ctx = HANDLE;
	bc.res = 1;
	bc.blob_id = 0;
	bc.size = SHMEM_SIZE;
	bc.flags = VGPU_BLOB_FLAG_MAPPABLE;
	(void)send_msg(VGW_BLOB_CREATE, &bc, sizeof(bc));
	CHECK(reply_code() == VGPU_RESP_OK_NODATA,
	    "BLOB_CREATE of a ring blob: OK");
	bc.res = 2;
	(void)send_msg(VGW_BLOB_CREATE, &bc, sizeof(bc));
	CHECK(reply_code() == VGPU_RESP_OK_NODATA,
	    "BLOB_CREATE of a reply blob: OK");
	memset(&cr, 0, sizeof(cr));
	cr.ctx = HANDLE;
	cr.res = 1;
	cr.attach = 1;
	(void)send_msg(VGW_CTX_RES, &cr, sizeof(cr));
	cr.ctx = HANDLE + 1;
	(void)send_msg(VGW_CTX_RES, &cr, sizeof(cr));

	vn_set_reply(&vn, 1, SHMEM_SIZE);
	vn_create_ring(&vn, 1, SHMEM_SIZE);
	vn_submit(HANDLE);
	vn_set_reply(&vn, 1, SHMEM_SIZE);
	vn_submit(HANDLE + 1);
	CHECK(device_fence(1), "a reply stream and a ring on the blob, and "
	    "the blob a reply stream in the second context");
	/* The ring's thread spins, sleeps and goes idle under the list. */
	(void)nanosleep(&ts, NULL);
	/*
	 * Every thread's timer slack 1 ns, the ring's among them: its
	 * sleeps (vkr_ring_relax, 10 us and up) on time, as QEMU's are.
	 */
	nthr = slack_threads(pid, &one, &ring);
	printf("  (%d threads, %d at 1 ns, vkr's ring thread %s)\n", nthr,
	    one, ring ? "among them" : "not among them");
	CHECK(nthr > 0 && ring && one == nthr,
	    "every thread of vmm-gfx's, vkr's ring thread among them: a "
	    "timer slack of 1 ns");
	vn_destroy_ring(&vn);
	vn_submit(HANDLE);
	vn_set_reply(&vn, 2, SHMEM_SIZE);
	vn_create_instance(&vn, 0x100);
	vn_enum_devices(&vn, 0x100, 0x101);
	vn_create_device(&vn, 0x101, 0x102);
	vn_submit(HANDLE);
	vn_create_shader_module(&vn, 0x102, 0x103, vn_cs_spirv,
	    sizeof(vn_cs_spirv) / sizeof(vn_cs_spirv[0]));
	vn_create_pipeline_layout(&vn, 0x102, 0x104);
	vn_create_compute_pipeline(&vn, 0x102, 0x104, 0x103, 0x105);
	vn_destroy_object(&vn, VN_DESTROY_PIPELINE, 0x102, 0x105);
	vn_destroy_object(&vn, VN_DESTROY_PIPELINE_LAYOUT, 0x102, 0x104);
	vn_destroy_object(&vn, VN_DESTROY_SHADER_MODULE, 0x102, 0x103);
	vn_destroy_device(&vn, 0x102);
	vn_destroy_instance(&vn, 0x100);
	vn_submit(HANDLE);
	vn_set_reply(&vn, 99, SHMEM_SIZE);
	vn_submit(HANDLE);

	memset(&f, 0, sizeof(f));
	f.ctx = HANDLE;
	f.ring = 0;
	f.fence = 7;
	(void)send_msg(VGW_FENCE, &f, sizeof(f));
	CHECK(expect(VGW_FENCE_SIGNALED, &f, sizeof(f), &fd) == sizeof(f) &&
	    f.ctx == HANDLE && f.ring == 0 && f.fence == 7,
	    "a FENCE on the context's CPU ring: signaled by vkr");

	memset(&m, 0, sizeof(m));
	m.res = 1;
	m.size = SHMEM_SIZE;
	(void)send_msg(VGW_MAP, &m, sizeof(m));
	n = expect(VGW_MAP_REPLY, &mr, sizeof(mr), &fd);
	seals = fd != -1 ? fcntl(fd, F_GET_SEALS) : 0;
	CHECK(n == sizeof(mr) && mr.code == VGPU_RESP_OK_NODATA &&
	    mr.cache == VGW_CACHE_CACHED && mr.size == SHMEM_SIZE && fd != -1,
	    "MAP of the ring blob: OK, cached, its size, one descriptor");
	CHECK(fd != -1 && fstatfs(fd, &sfs) == 0 &&
	    sfs.f_type == TMPFS_MAGIC && fstat(fd, &st) == 0 &&
	    S_ISREG(st.st_mode) && st.st_size == SHMEM_SIZE &&
	    (seals & (F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW)) ==
	    (F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW) &&
	    (uint64_t)st.st_blocks * 512 >= SHMEM_SIZE,
	    "vkr's memfd, sealed by vmm-gfx, its pages faulted in");
	if (fd != -1)
		(void)close(fd);

	/*
	 * The replies: vkCreateInstance's (its type, result, the id behind a
	 * pointer), vkEnumeratePhysicalDevices's (with the count and the
	 * array of one), vkCreateDevice's and vkCreateComputePipelines's (an
	 * array of one), one after another.
	 */
	m.res = 2;
	(void)send_msg(VGW_MAP, &m, sizeof(m));
	n = expect(VGW_MAP_REPLY, &mr, sizeof(mr), &fd);
	rp = MAP_FAILED;
	if (n == sizeof(mr) && mr.code == VGPU_RESP_OK_NODATA && fd != -1)
		rp = mmap(NULL, SHMEM_SIZE, PROT_READ, MAP_SHARED, fd, 0);
	memset(rv, 0xff, sizeof(rv));
	memset(rid, 0, sizeof(rid));
	if (rp != MAP_FAILED) {
		memcpy(&rv[0], rp + 4, 4);
		memcpy(&rid[0], rp + 16, 8);
		memcpy(&rv[1], rp + 24 + 4, 4);
		memcpy(&rv[3], rp + 24 + 16, 4);
		memcpy(&rid[1], rp + 24 + 28, 8);
		memcpy(&rv[2], rp + 60 + 4, 4);
		memcpy(&rid[2], rp + 60 + 16, 8);
		memcpy(&rv[4], rp + 84 + 4, 4);
		memcpy(&rid[3], rp + 84 + 16, 8);
		(void)munmap(rp, SHMEM_SIZE);
	}
	if (fd != -1)
		(void)close(fd);
	CHECK(rv[0] == 0 && rid[0] == 0x100,
	    "vkCreateInstance through vkr, anv under the list: VK_SUCCESS");
	CHECK(rv[1] == 0 && rv[3] == 1 && rid[1] == 0x101,
	    "vkEnumeratePhysicalDevices: VK_SUCCESS, one device, the node's");
	CHECK(rv[2] == 0 && rid[2] == 0x102,
	    "vkCreateDevice with a queue: VK_SUCCESS");
	CHECK(rv[4] == 0 && rid[3] == 0x105,
	    "vkCreateComputePipelines: VK_SUCCESS, its shader compiled under "
	    "the list, Mesa's CPU caps detected; then each object destroyed");

	cr.ctx = HANDLE + 1;
	cr.attach = 0;
	(void)send_msg(VGW_CTX_RES, &cr, sizeof(cr));
	memset(&ru, 0, sizeof(ru));
	ru.res = 1;
	(void)send_msg(VGW_RES_UNREF, &ru, sizeof(ru));
	ru.res = 2;
	(void)send_msg(VGW_RES_UNREF, &ru, sizeof(ru));
	memset(&xd, 0, sizeof(xd));
	xd.ctx = HANDLE + 1;
	(void)send_msg(VGW_CTX_DESTROY, &xd, sizeof(xd));
	xd.ctx = HANDLE;
	(void)send_msg(VGW_CTX_DESTROY, &xd, sizeof(xd));
	CHECK(device_fence(2), "detach, RES_UNREF and both contexts' end");
end:
	(void)close(vmm);
	vmm = -1;
	ws = reap(pid, 5000);
	CHECK(ws != -1 && WIFEXITED(ws) && WEXITSTATUS(ws) == 0,
	    "the VMM hangs up: vmm-gfx ends 0, no call refused by its list");
	CHECK(strstr(log_read(log), "1 submits failed, 0 fences failed, "
	    "2 maps, 0 imports failed") != NULL,
	    "vkr took every command but the one naming a blob it lacks");
	if (ws == -1 || !WIFEXITED(ws) || WEXITSTATUS(ws) != 0 ||
	    strstr(log_read(log), "1 submits failed") == NULL)
		printf("%s", log_read(log));
	(void)close(log);
}

#define ANV_PFN(in, f)	((PFN_##f)vkGetInstanceProcAddr((in), #f))
#define ANV_DEV(d, f)	((PFN_##f)dgpa((d), #f))

/*
 * anv under Venus's list, in a process of its own, as vkr drives it for
 * a guest: an instance, the device on this node, a queue, memory a
 * dma-buf can be made of, mapped and exported, an empty submit with a
 * fence waited on, and all of it destroyed.  The guest's own work goes
 * through the same calls of anv's (the guest runs a Venus driver).  0, or
 * the step that failed.
 */
static int
anv_run(void)
{
	static const char		*dexts[] = {
		VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
		VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
	};
	VkApplicationInfo		 app;
	VkInstanceCreateInfo		 ici;
	VkPhysicalDevice		 pd[8];
	VkPhysicalDeviceDrmPropertiesEXT drm;
	VkPhysicalDeviceProperties2	 p2;
	VkPhysicalDeviceMemoryProperties mp;
	VkDeviceQueueCreateInfo		 qci;
	VkDeviceCreateInfo		 dci;
	VkExportMemoryAllocateInfo	 emai;
	VkMemoryAllocateInfo		 mai;
	VkMemoryGetFdInfoKHR		 gfi;
	VkFenceCreateInfo		 fci;
	VkInstance			 in;
	VkDevice			 dev;
	VkQueue				 q;
	VkDeviceMemory			 mem;
	VkFence				 fence;
	PFN_vkGetDeviceProcAddr		 dgpa;
	struct stat			 st;
	float				 prio = 1.0f;
	uint32_t			 n = 8, i, t;
	void				*p;
	int				 fd, dfd2, pick = -1;

	if ((dfd2 = open(node, O_RDWR | O_CLOEXEC)) == -1 ||
	    fstat(dfd2, &st) != 0)
		return (10);
	(void)close(dfd2);
	if (gfx_seccomp_install(VGPU_CAPSET_VENUS, 0) != 0)
		return (11);
	memset(&app, 0, sizeof(app));
	app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.apiVersion = VK_API_VERSION_1_1;
	memset(&ici, 0, sizeof(ici));
	ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	ici.pApplicationInfo = &app;
	if (ANV_PFN(NULL, vkCreateInstance)(&ici, NULL, &in) != VK_SUCCESS)
		return (12);
	if (ANV_PFN(in, vkEnumeratePhysicalDevices)(in, &n, pd) < 0)
		return (13);
	for (i = 0; i < n && i < 8 && pick == -1; i++) {
		memset(&drm, 0, sizeof(drm));
		drm.sType =
		    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
		memset(&p2, 0, sizeof(p2));
		p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
		p2.pNext = &drm;
		ANV_PFN(in, vkGetPhysicalDeviceProperties2)(pd[i], &p2);
		if (drm.hasRender && makedev((unsigned int)drm.renderMajor,
		    (unsigned int)drm.renderMinor) == st.st_rdev)
			pick = (int)i;
	}
	if (pick == -1)
		return (14);
	memset(&qci, 0, sizeof(qci));
	qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	qci.queueFamilyIndex = 0;
	qci.queueCount = 1;
	qci.pQueuePriorities = &prio;
	memset(&dci, 0, sizeof(dci));
	dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qci;
	dci.enabledExtensionCount = 2;
	dci.ppEnabledExtensionNames = dexts;
	if (ANV_PFN(in, vkCreateDevice)(pd[pick], &dci, NULL, &dev) !=
	    VK_SUCCESS)
		return (15);
	dgpa = ANV_PFN(in, vkGetDeviceProcAddr);
	ANV_DEV(dev, vkGetDeviceQueue)(dev, 0, 0, &q);
	ANV_PFN(in, vkGetPhysicalDeviceMemoryProperties)(pd[pick], &mp);
	for (t = 0; t < mp.memoryTypeCount; t++)
		if (mp.memoryTypes[t].propertyFlags &
		    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
			break;
	if (t == mp.memoryTypeCount)
		return (16);
	memset(&emai, 0, sizeof(emai));
	emai.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
	emai.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
	memset(&mai, 0, sizeof(mai));
	mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	mai.pNext = &emai;
	mai.allocationSize = GEM_SIZE;
	mai.memoryTypeIndex = t;
	if (ANV_DEV(dev, vkAllocateMemory)(dev, &mai, NULL, &mem) !=
	    VK_SUCCESS)
		return (17);
	if (ANV_DEV(dev, vkMapMemory)(dev, mem, 0, GEM_SIZE, 0, &p) !=
	    VK_SUCCESS)
		return (18);
	memset(p, 0x5a, GEM_SIZE);
	ANV_DEV(dev, vkUnmapMemory)(dev, mem);
	memset(&gfi, 0, sizeof(gfi));
	gfi.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
	gfi.memory = mem;
	gfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
	if (ANV_DEV(dev, vkGetMemoryFdKHR)(dev, &gfi, &fd) != VK_SUCCESS)
		return (19);
	(void)close(fd);
	memset(&fci, 0, sizeof(fci));
	fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	if (ANV_DEV(dev, vkCreateFence)(dev, &fci, NULL, &fence) !=
	    VK_SUCCESS)
		return (20);
	if (ANV_DEV(dev, vkQueueSubmit)(q, 0, NULL, fence) != VK_SUCCESS ||
	    ANV_DEV(dev, vkWaitForFences)(dev, 1, &fence, VK_TRUE,
	    1000000000ULL) != VK_SUCCESS)
		return (21);
	ANV_DEV(dev, vkDestroyFence)(dev, fence, NULL);
	ANV_DEV(dev, vkFreeMemory)(dev, mem, NULL);
	ANV_DEV(dev, vkDestroyDevice)(dev, NULL);
	ANV_PFN(in, vkDestroyInstance)(in, NULL);
	return (0);
}

/* anv_run in vmm-gfx's root (gfx_hw_root), step 9 that root failing. */
static void
test_anv(void)
{
	pid_t	pid, w = -1;
	int	ws = 0;

	fflush(stdout);
	if ((pid = fork()) == 0)
		_exit(gfx_hw_root(node, 0, 0) != 0 ? 9 : anv_run());
	if (pid > 0)
		w = waitpid(pid, &ws, 0);
	CHECK(w == pid && pid > 0 && WIFEXITED(ws) && WEXITSTATUS(ws) == 0,
	    "under Venus's list, in vmm-gfx's root, anv makes an instance "
	    "and a device, maps and exports memory, submits and waits on a "
	    "fence");
	if (w == pid && pid > 0 && !(WIFEXITED(ws) && WEXITSTATUS(ws) == 0))
		printf("  (%s %d)\n", WIFEXITED(ws) ? "it failed at step" :
		    "it was killed by signal", WIFEXITED(ws) ?
		    WEXITSTATUS(ws) : WTERMSIG(ws));
}

/* This process's DRM file, given to virglrenderer for each context. */
static int	dfd = -1;

static int
own_drm_fd(void *cookie)
{
	(void)cookie;
	return (fcntl(dfd, F_DUPFD_CLOEXEC, 3));
}

static uint64_t
persistence(int fd, uint32_t ctx)
{
	struct drm_i915_gem_context_param	p;

	memset(&p, 0, sizeof(p));
	p.ctx_id = ctx;
	p.param = I915_CONTEXT_PARAM_PERSISTENCE;
	if (ioctl(fd, DRM_IOCTL_I915_GEM_CONTEXT_GETPARAM, &p) != 0)
		return (UINT64_MAX);
	return (p.value);
}

static void
fence_none(void *cookie, uint32_t ctx, uint32_t ring, uint64_t fence)
{
	(void)cookie;
	(void)ctx;
	(void)ring;
	(void)fence;
}

/* Every context the guest makes, and the file's default, non-persistent. */
static void
test_persistence(void)
{
	static struct virgl_renderer_callbacks	cbs = {
		.version = 3,
		.get_drm_fd = own_drm_fd,
		.write_context_fence = fence_none,
	};
	struct virgl_renderer_resource_create_blob_args	a;
	struct drm_i915_gem_context_create	cc;
	struct simple_rsp			*sr;
	struct ctx_rsp				*cr;
	uint32_t				 type, id = 0;
	uint64_t				 base;
	int					 fd, other;

	printf("--- every i915 context of the guest's non-persistent ---\n");
	if ((dfd = open(node, O_RDWR | O_CLOEXEC)) == -1 ||
	    (other = open(node, O_RDWR | O_CLOEXEC)) == -1) {
		printf("  FAIL: %s: %s\n", node, strerror(errno));
		tests_run++;
		return;
	}
	base = persistence(other, 0);
	(void)close(other);
	printf("  (a file of i915's own: its default context's persistence "
	    "%llu)\n", (unsigned long long)base);
	CHECK(virgl_renderer_init(NULL, VIRGL_RENDERER_NO_VIRGL |
	    VIRGL_RENDERER_DRM | VIRGL_RENDERER_ASYNC_FENCE_CB, &cbs) == 0 &&
	    virgl_renderer_context_create_with_flags(1, VGPU_CAPSET_DRM, 4,
	    "unit") == 0, "virglrenderer on this process's DRM file");
	CHECK(persistence(dfd, 0) == 0,
	    "the file's default context: non-persistent from the start");
	memset(&a, 0, sizeof(a));
	a.res_handle = 1;
	a.ctx_id = 1;
	a.blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D;
	a.blob_flags = VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE;
	a.size = SHMEM_SIZE;
	fd = -1;
	if (virgl_renderer_resource_create_blob(&a) != 0 ||
	    virgl_renderer_resource_export_blob(1, &type, &fd) != 0 ||
	    (shm = mmap(NULL, SHMEM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, 0)) == MAP_FAILED) {
		printf("  FAIL: the shared page\n");
		tests_run++;
		return;
	}
	(void)close(fd);
	ccmd_seqno = 0;
	memset(&cc, 0, sizeof(cc));
	sr = simple(DRM_IOCTL_I915_GEM_CONTEXT_CREATE, &cc, 0);
	cr = ctx_create(I915_CONTEXT_PARAM_PRIORITY, 0, 0, NULL, 64);
	CHECK(virgl_renderer_submit_cmd(cbuf, 1, (int)(clen / 4)) == 0 &&
	    ((struct ccmd_shmem *)shm)->seqno == ccmd_seqno && sr->ret == 0 &&
	    cr->ret == 0, "two contexts made, a plain one and one with params");
	clen = 0;
	memcpy(&id, sr->payload, sizeof(id));
	CHECK(id != 0 && persistence(dfd, id) == 0,
	    "a plain GEM_CONTEXT_CREATE: non-persistent");
	CHECK(cr->ctx_id != 0 && persistence(dfd, cr->ctx_id) == 0,
	    "a CONTEXT_CREATE_EXT with the guest's own params: "
	    "non-persistent");
	(void)munmap(shm, SHMEM_SIZE);
	virgl_renderer_context_destroy(1);
	(void)close(dfd);
}

/* The screen role's take (virgl_renderer_screen_role): ids 5, 6 and 9. */
static int	imp_fd = -1;

static int
imp_take(uint32_t id)
{
	if (id != 5 && id != 6 && id != 9) {
		errno = ENOENT;
		return (-1);
	}
	return (fcntl(imp_fd, F_DUPFD_CLOEXEC, 3));
}

/* A blob of res in context 2 of blob id and flags: virglrenderer's rv. */
static int
imp_blob(uint32_t res, uint64_t id, uint64_t size, uint32_t flags)
{
	struct virgl_renderer_resource_create_blob_args	a;

	memset(&a, 0, sizeof(a));
	a.res_handle = res;
	a.ctx_id = 2;
	a.blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D;
	a.blob_flags = flags;
	a.blob_id = id;
	a.size = size;
	return (virgl_renderer_resource_create_blob(&a));
}

/* A guest's GEM_NEW of blob id alone in a SUBMIT: virglrenderer's rv. */
static int
imp_gem_new(uint32_t id)
{
	struct {
		struct ccmd_req	hdr;
		uint64_t	size;
		uint32_t	blob_id;
		uint32_t	pad;
	} *gc;

	gc = ccmd(CCMD_GEM_CREATE, sizeof(*gc), 0, 0);
	gc->size = GEM_SIZE;
	gc->blob_id = id;
	clen = 0;
	return (virgl_renderer_submit_cmd(cbuf, 2, (int)(sizeof(*gc) / 4)));
}

/*
 * virglrenderer.patch's screen role on this GPU (doc/design-gfx-all-vm.md,
 * decision 5), in this process, after test_persistence's init: a
 * buffer of i915's own, exported, taken as a blob of the import half; its
 * export refused; the same object under a second id refused while the
 * file holds it, taken once it is gone; a flag or another size refused;
 * an id the take does not give ENOENT; a guest's GEM_NEW in the half
 * refused; and a priority above normal passed to i915, which answers
 * EINVAL for one past its range where the backend's own refusal is EPERM.
 */
static void
test_import(void)
{
	struct drm_i915_gem_create	 gc;
	struct drm_prime_handle		 ph;
	struct virgl_renderer_resource_create_blob_args	a;
	struct ctx_rsp			*cr;
	uint32_t			 type;
	const uint64_t			 B = 1u << 31;
	int				 own, fd, rv;

	printf("--- the screen role: an import on this GPU ---\n");
	if ((dfd = open(node, O_RDWR | O_CLOEXEC)) == -1 ||
	    (own = open(node, O_RDWR | O_CLOEXEC)) == -1) {
		printf("  FAIL: %s: %s\n", node, strerror(errno));
		tests_run++;
		return;
	}
	memset(&gc, 0, sizeof(gc));
	gc.size = GEM_SIZE;
	memset(&ph, 0, sizeof(ph));
	if (ioctl(own, DRM_IOCTL_I915_GEM_CREATE, &gc) == 0) {
		ph.handle = gc.handle;
		ph.flags = DRM_CLOEXEC | DRM_RDWR;
	}
	if (ph.handle == 0 ||
	    ioctl(own, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph) != 0 ||
	    (imp_fd = ph.fd) < 0) {
		printf("  FAIL: a buffer of i915's own: %s\n",
		    strerror(errno));
		tests_run++;
		return;
	}
	CHECK(virgl_renderer_context_create_with_flags(2, VGPU_CAPSET_DRM, 6,
	    "screen") == 0, "a context on this process's DRM file");
	/* Resource 1 is test_persistence's shared page, still held. */
	memset(&a, 0, sizeof(a));
	a.res_handle = 20;
	a.ctx_id = 2;
	a.blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D;
	a.blob_flags = VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE;
	a.size = SHMEM_SIZE;
	fd = -1;
	if (virgl_renderer_resource_create_blob(&a) != 0 ||
	    virgl_renderer_resource_export_blob(20, &type, &fd) != 0 ||
	    (shm = mmap(NULL, SHMEM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
	    fd, 0)) == MAP_FAILED) {
		printf("  FAIL: the shared page\n");
		tests_run++;
		return;
	}
	(void)close(fd);
	ccmd_seqno = 0;

	CHECK(imp_blob(10, B | 5, GEM_SIZE, 0) != 0,
	    "no screen role: a blob of the import half refused");
	cr = ctx_create(I915_CONTEXT_PARAM_PRIORITY, 2000, 0, NULL, 64);
	rv = virgl_renderer_submit_cmd(cbuf, 2, (int)(clen / 4));
	clen = 0;
	CHECK(rv == 0 && cr->ret == EPERM,
	    "no screen role: a priority above normal refused by the backend "
	    "(EPERM)");

	virgl_renderer_screen_role(imp_take);
	CHECK(imp_blob(10, B | 5, GEM_SIZE, 0) == 0,
	    "the screen role: i915's buffer taken as a blob of id 5's half");
	fd = -1;
	CHECK(virgl_renderer_resource_export_blob(10, &type, &fd) != 0 &&
	    fd == -1, "its export refused: an import is never handed out");
	CHECK(imp_blob(11, B | 6, GEM_SIZE, 0) != 0,
	    "the same object under id 6, while the file holds it: refused");
	CHECK(imp_blob(12, B | 9, GEM_SIZE,
	    VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE) != 0 && imp_blob(12, B | 9,
	    GEM_SIZE,
	    VIRGL_RENDERER_BLOB_FLAG_USE_SHAREABLE) != 0,
	    "MAPPABLE or SHAREABLE: refused");
	CHECK(imp_blob(12, B | 9, GEM_SIZE * 2, 0) != 0,
	    "a size not the dma-buf's: refused");
	CHECK(imp_blob(12, B | 7, GEM_SIZE, 0) != 0,
	    "an id the take does not give: refused (ENOENT)");
	CHECK(imp_gem_new(B | 8) != 0 && imp_gem_new(8) == 0,
	    "a guest's GEM_NEW in the half refused, one below it made");
	virgl_renderer_resource_unref(10);
	CHECK(imp_blob(11, B | 6, GEM_SIZE, 0) == 0,
	    "once its blob is gone, the object is taken under id 6");
	virgl_renderer_resource_unref(11);
	cr = ctx_create(I915_CONTEXT_PARAM_PRIORITY, 2000, 0, NULL, 64);
	rv = virgl_renderer_submit_cmd(cbuf, 2, (int)(clen / 4));
	clen = 0;
	CHECK(rv == 0 && cr->ret == EINVAL,
	    "the screen role: a priority above normal passed to i915, which "
	    "refuses one past its range (EINVAL)");
	virgl_renderer_screen_role(NULL);
	(void)munmap(shm, SHMEM_SIZE);
	virgl_renderer_context_destroy(2);
	(void)close(imp_fd);
	(void)close(own);
	(void)close(dfd);
}

static int	thread_ran;

static void *
thread_fn(void *arg)
{
	(void)arg;
	/* As a fence thread names itself (drm_fence.c, thread_sync). */
	if (pthread_setname_np(pthread_self(), "intel-sync") != 0)
		return (NULL);
	thread_ran = 1;
	return (NULL);
}

static int
thrd_fn(void *arg)
{
	(void)arg;
	return (7);
}

/*
 * A thread made under the list, as a timeline's fence thread is made at
 * its ring's first execbuffer, and named as that thread names itself:
 * musl's clone flags are the list's, and its prctl(PR_SET_NAME).  The
 * batch above made one in vmm-gfx; this makes one in a process of its
 * own, with C11's thrd_create too.
 */
static void
test_thread(void)
{
	pthread_t	t;
	thrd_t		c;
	pid_t		pid;
	int		ws, r;

	if ((pid = fork()) == 0) {
		if (gfx_seccomp_install(VGPU_CAPSET_DRM, 0) != 0)
			_exit(2);
		if (pthread_create(&t, NULL, thread_fn, NULL) != 0 ||
		    pthread_join(t, NULL) != 0 || !thread_ran)
			_exit(3);
		if (thrd_create(&c, thrd_fn, NULL) != thrd_success ||
		    thrd_join(c, &r) != thrd_success || r != 7)
			_exit(4);
		_exit(0);
	}
	CHECK(pid > 0 && waitpid(pid, &ws, 0) == pid && WIFEXITED(ws) &&
	    WEXITSTATUS(ws) == 0,
	    "under the list, a thread is made, named and joined "
	    "(musl's clone)");
}

int
main(int argc, char **argv)
{
	int	fd, lmem;

	if (argc != 2) {
		fprintf(stderr, "usage: test_vgfx_hw vmm-gfx\n");
		return (2);
	}
	unsetenv("LD_PRELOAD");
	printf("=== test_vgfx_hw ===\n");
	if (gfx_hw_find(node, sizeof(node), &device_id) != 0) {
		printf("SKIP: test_vgfx_hw: no Intel display GPU on i915\n");
		return (0);
	}
	printf("  (%s, device 0x%04x)\n", node, device_id);
	(void)signal(SIGPIPE, SIG_IGN);

	/* The probe's own query, on the real node. */
	if ((fd = open(node, O_RDWR | O_CLOEXEC)) != -1) {
		lmem = gfx_node_lmem(fd);
		(void)close(fd);
	} else
		lmem = -2;
	CHECK(lmem == 0, "the probe reads the GPU's memory regions: no LMEM");

	test_wire(argv[1]);
	test_two_nodes(argv[1]);
	test_end_rights(argv[1]);
	test_screen_role(argv[1]);
	test_venus(argv[1]);
	test_anv();
	test_thread();
	test_persistence();
	test_import();

	printf("\n--- %d/%d passed ---\n", tests_passed, tests_run);
	return (tests_passed != tests_run);
}
