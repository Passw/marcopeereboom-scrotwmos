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
 * fuzz_vgfx_race -- libFuzzer harness for the whole of vmm-gfx's server
 * on the real render node (doc/design-vmm-gfx.md, "The fuzzers"):
 * bin/vmm-gfx/gfx.c on virglrenderer and anv as vmm-gfx links them,
 * virglrenderer built again under ASan, UBSan and libFuzzer's coverage
 * (mk/agent.mk, fuzz-virgl), driven as the VMM drives it while a second
 * thread, the guest, writes every blob the VMM has mapped: native
 * context's shared page and its GPU buffers, Venus's ring, its extra
 * region and its streams.  Built in the musl root beside vmm-gfx, run by
 * make check-gfx-fuzz (regress/gfx_fuzz.sh).
 *
 * The GPU table's rows decide what runs (doc/gpu.md), the box's GPU
 * found by its PCI id in Mesa's own list: on Intel Rocket Lake native
 * context and Venus.  On Intel Tiger Lake, native context's row, and
 * Intel Meteor Lake, Venus's, it runs only on Risk 1's terms, the
 * preempt timeout of the engine the row uses measured and the
 * owner's go: until then it says so and stops, as it does on any other
 * box.  The server runs in a user and mount namespace with the GPU's
 * node alone at /dev/dri and the monitor's sysfs subset at /sys
 * (gfx_hw_root), /proc kept for the sanitizers' reports; the host's
 * other files stay in view, as they do not in the monitor's root.  No
 * seccomp list goes in (the census runs the list under this harness).
 *
 * An input is:
 *
 *	u8	flags	bit 0: Venus, where the row has it (else the path the
 *			row has)
 *	u8	nw	the guest's script, nw writes, each:
 *			u8 the mapping, u16 offset, u8 len, len bytes
 *	records	as fuzz_vgfx_wire's: u16 len, then the message as the
 *		VMM writes it, HELLO sent first by the harness
 *
 * Each mapping the VMM gets (an OK MAP_REPLY's descriptor, mapped as the
 * VMM maps it) has the script written into it once at once, as the
 * guest's first writes, and then again and again by the writer while
 * the server runs; a write names its mapping modulo those made.  A blob
 * past FUZZ_BLOB_MAX is asked for at FUZZ_BLOB_MAX, so an input cannot
 * make the box allocate a gigabyte; an input past FUZZ_LEN_MAX is cut
 * there, so the table of memfd mappings below holds all it can make.
 *
 * The gfx VM's build (GFXVM; doc/design-gfx-vm.md) runs inside
 * the gfx VM, as its /init's child (regress/gfxvm_fuzz.c): gfx.c as the
 * gfx VM's vmm-gfx has it, on virglrenderer as that one links it (vkr's
 * own memory anv's), Venus alone, on a slot's virtio-gpu node, whose
 * native context dom0's slot vmm-gfx serves.  A MAP is answered with
 * MAP_GEM, no descriptor; the guest's mapping is then the blob's own
 * dma-buf mapped (gfx_blob_dmabuf), the GEM object a client of the gfx
 * VM maps, so the writer races vkr through the pages a client writes.
 *
 * Whatever comes: no ASan or UBSan report; every message from the server
 * one vgw_check takes, a REPLY of a code a REPLY may give, a descriptor
 * with an OK MAP_REPLY alone, of the size the MAP named.  And every
 * mapping of a memfd, the blobs' shared memory, is unmapped whole or not
 * at all: an unmap of another size is vmm-gfx's own memory unmapped as a
 * guest says, what 9368c896 fixed (mmap and munmap are wrapped at the
 * link, bin/vmm-gfx/Makefile); a mapping the table cannot take is a
 * bug too, so the check never stops unseen.  Anything else is a bug,
 * and BUG says what before abort(), on a copy of stderr made before
 * libFuzzer's -close_fd_mask=2, given, would put /dev/null over it.
 */

#include "bin/vmm-gfx/gfx.h"
#include "regress/gfx_hw.h"
#include "vmm/vgpu_wire.h"
#include "vmm/virtio_mmio.h"

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/uio.h>

#include <linux/magic.h>

#include <dirent.h>
#include <err.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <vulkan/vulkan_core.h>
#include <vulkan/vk_icd.h>

#define F_VENUS		0x01
#define P_NCTX		0x01
#define P_VENUS		0x02
#define REC_HDR		2
#define WRITE_HDR	4		/* u8 mapping, u16 offset, u8 len */
#define MAPS_MAX	16		/* the VMM's mappings an input keeps */
#define FUZZ_LEN_MAX	65536		/* an input, cut there */
/*
 * The memfd mappings of the process: the most one input can hold at
 * once.  A blob's memfd is mapped at its BLOB_CREATE and again at each
 * other context's attach, CTX_RES the smallest record that maps one;
 * then the VMM's, and the server's own while it serves a MAP.  The
 * input's end (gfx_stop) unmaps them all.
 */
#define TRACK_MAX	((int)(FUZZ_LEN_MAX / (REC_HDR +		\
			    sizeof(struct vgw_ctx_res)) + MAPS_MAX + 1))
#define FUZZ_BLOB_MAX	(1ULL << 20)
#define FUZZ_PAGE	4096ULL

/* A bug: what broke, said, then abort. */
#define BUG(s) do {							\
	(void)dprintf(errfd, "fuzz_vgfx_race: %s\n", (s));		\
	abort();							\
} while (0)

int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);
int	LLVMFuzzerInitialize(int *, char ***);
void	*__real_mmap(void *, size_t, int, int, int, off_t);
int	 __real_munmap(void *, size_t);
void	*__wrap_mmap(void *, size_t, int, int, int, off_t);
int	 __wrap_munmap(void *, size_t);

#ifndef GFXVM
/* Mesa's list of Intel GPUs, by PCI id: the family's name first. */
struct chip {
	uint32_t	 id;
	const char	*family;
};

#define CHIPSET(id, family, family_str, ...)	{ id, family_str },
static const struct chip chips[] = {
#include <pci_ids/iris_pci_ids.h>
};
#undef CHIPSET

/* The rows of the GPU table: a family, its 3D paths this fuzzer runs. */
static const struct {
	const char	*family;
	const char	*name;
	int		 paths;
} rows[] = {
	{ "TGL", "Intel Tiger Lake", 0 },
	{ "RKL", "Intel Rocket Lake", P_NCTX | P_VENUS },
	{ "MTL", "Intel Meteor Lake", 0 },
};
#else
/*
 * The gfx VM's: the first render node whose DRM driver is virtio_gpu
 * (gfx_node_virtio), a slot's device, into node; 0, or -1 none.
 */
static int
virtio_node(char *node, size_t size)
{
	struct dirent	*de;
	DIR		*d;
	int		 fd;

	node[0] = '\0';
	if ((d = opendir("/dev/dri")) == NULL)
		return (-1);
	while (node[0] == '\0' && (de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "renderD", 7) != 0 ||
		    (fd = openat(dirfd(d), de->d_name, O_RDWR | O_CLOEXEC)) < 0)
			continue;
		if (gfx_node_virtio(fd) == 1)
			(void)snprintf(node, size, "/dev/dri/%s", de->d_name);
		(void)close(fd);
	}
	(void)closedir(d);
	return (node[0] != '\0' ? 0 : -1);
}
#endif

struct map {
	uint8_t		*p;
	size_t		 size;
};

static int		 paths;

/* The VMM's mappings this input, and the guest's script over them. */
static pthread_mutex_t	 mmtx = PTHREAD_MUTEX_INITIALIZER;
static struct map	 maps[MAPS_MAX];
static int		 nmaps;
static const uint8_t	*script;
static size_t		 script_len;
static atomic_int	 writing;
static int		 errfd = STDERR_FILENO;	/* stderr, kept */

/* Every memfd mapping of the process, by the wrapped mmap. */
static pthread_mutex_t	 tmtx = PTHREAD_MUTEX_INITIALIZER;
static struct map	 tracked[TRACK_MAX];

int
gfx_seccomp_install(uint32_t capset, int screen)
{
	(void)capset;
	(void)screen;
	return (0);
}

/* anv's entry point, as vmm-gfx's shim gives it to vkr. */
PFN_vkVoidFunction
vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
	return (vk_icdGetInstanceProcAddr(instance, name));
}

static int
is_memfd(int fd)
{
	struct statfs	sfs;
	struct stat	st;

	return (fd >= 0 && fstatfs(fd, &sfs) == 0 &&
	    sfs.f_type == TMPFS_MAGIC && fstat(fd, &st) == 0 &&
	    S_ISREG(st.st_mode));
}

void *
__wrap_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	void	*p;
	int	 i;

	p = __real_mmap(addr, len, prot, flags, fd, off);
	if (p == MAP_FAILED || (flags & MAP_SHARED) == 0 || !is_memfd(fd))
		return (p);
	pthread_mutex_lock(&tmtx);
	for (i = 0; i < TRACK_MAX; i++)
		if (tracked[i].p == NULL) {
			tracked[i].p = p;
			tracked[i].size = (len + FUZZ_PAGE - 1) &
			    ~(FUZZ_PAGE - 1);
			break;
		}
	pthread_mutex_unlock(&tmtx);
	if (i == TRACK_MAX)
		BUG("more memfd mappings than TRACK_MAX: one leaked, or the "
		    "count is wrong");
	return (p);
}

/* A memfd mapping unmapped whole, or a bug. */
int
__wrap_munmap(void *addr, size_t len)
{
	size_t	n = (len + FUZZ_PAGE - 1) & ~(FUZZ_PAGE - 1);
	int	i, bad = 0;

	pthread_mutex_lock(&tmtx);
	for (i = 0; i < TRACK_MAX; i++)
		if (tracked[i].p == addr) {
			bad = tracked[i].size != n;
			tracked[i].p = NULL;
			break;
		}
	pthread_mutex_unlock(&tmtx);
	if (bad)
		BUG("a shared memory blob unmapped by another size than it "
		    "was mapped: vmm-gfx's memory unmapped as the guest says");
	return (__real_munmap(addr, len));
}

/* The script, once, into one mapping. */
static void
script_run(const struct map *m, int k)
{
	size_t	at, off, len;

	for (at = 0; at + WRITE_HDR <= script_len; at += WRITE_HDR + len) {
		len = script[at + 3];
		if (len > script_len - at - WRITE_HDR)
			len = script_len - at - WRITE_HDR;
		if (k >= 0 && script[at] % MAPS_MAX != k)
			continue;
		off = ((size_t)script[at + 1] | (size_t)script[at + 2] << 8) %
		    m->size;
		memcpy(m->p + off, script + at + WRITE_HDR,
		    len < m->size - off ? len : m->size - off);
	}
}

/* The guest: the script over every mapping, again and again. */
static void *
writer(void *arg)
{
	int	i;

	(void)arg;
	while (atomic_load(&writing)) {
		pthread_mutex_lock(&mmtx);
		for (i = 0; i < nmaps; i++)
			script_run(&maps[i], i);
		pthread_mutex_unlock(&mmtx);
		sched_yield();
	}
	return (NULL);
}

/*
 * Every message the server sent since the last drain, checked; an OK
 * MAP_REPLY's descriptor mapped as the VMM maps it, and the guest's first
 * writes made in it.  mapsize and mapres are the last MAP's size and
 * blob.
 */
static void
drain(int fd, uint64_t mapsize, uint32_t mapres)
{
	uint8_t			 buf[VGW_READ_SETUP];
	struct vgw_hdr		 h;
	struct vgw_reply	 r;
	struct vgw_map_reply	 mr;
#ifdef GFXVM
	struct vgw_map_gem	 mg;
	int			 bfd;
#endif
	struct msghdr		 mh;
	struct iovec		 iov;
	struct cmsghdr		*cp;
	union {
		struct cmsghdr	align;
		uint8_t		b[CMSG_SPACE(4 * sizeof(int))];
	} cm;
	struct map		 m;
	ssize_t			 n;
	int			 nfd, got;

#ifndef GFXVM
	(void)mapres;
#endif
	for (;;) {
		iov.iov_base = buf;
		iov.iov_len = sizeof(buf);
		memset(&mh, 0, sizeof(mh));
		mh.msg_iov = &iov;
		mh.msg_iovlen = 1;
		mh.msg_control = cm.b;
		mh.msg_controllen = sizeof(cm.b);
		n = recvmsg(fd, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
		if (n <= 0)
			return;
		got = -1;
		nfd = 0;
		/* SCM_RIGHTS of one sendmsg is one control message. */
		if ((cp = CMSG_FIRSTHDR(&mh)) != NULL) {
			if (cp->cmsg_type != SCM_RIGHTS)
				BUG("a control message not SCM_RIGHTS");
			nfd = (int)((cp->cmsg_len - CMSG_LEN(0)) /
			    sizeof(int));
			memcpy(&got, CMSG_DATA(cp), sizeof(int));
		}
		if (vgw_check(buf, (size_t)n) == 0)
			BUG("a message not its type's length");
		memcpy(&h, buf, sizeof(h));
		switch (h.type) {
		case VGW_CAPSET:
		case VGW_FENCE_SIGNALED:
			if (nfd != 0)
				BUG("a descriptor with CAPSET or a fence");
			break;
		case VGW_REPLY:
			memcpy(&r, buf, sizeof(r));
			if (nfd != 0 || (r.code != VGPU_RESP_OK_NODATA &&
			    r.code != VGPU_RESP_ERR_UNSPEC &&
			    r.code != VGPU_RESP_ERR_OUT_OF_MEMORY &&
			    r.code != VGPU_RESP_ERR_INVALID_PARAMETER))
				BUG("a REPLY with a descriptor, or of a code "
				    "it may not give");
			break;
		case VGW_MAP_REPLY:
			memcpy(&mr, buf, sizeof(mr));
			if (nfd != (mr.code == VGPU_RESP_OK_NODATA) ||
#ifdef GFXVM
			    mr.code == VGPU_RESP_OK_NODATA ||
#endif
			    (nfd == 1 && (mr.size != mapsize ||
			    mr.cache < VGW_CACHE_CACHED ||
			    mr.cache > VGW_CACHE_WC)))
				BUG("a MAP_REPLY's descriptor, size or cache "
				    "wrong");
			if (nfd == 1 && nmaps < MAPS_MAX &&
			    (m.p = mmap(NULL, mr.size, PROT_READ | PROT_WRITE,
			    MAP_SHARED, got, 0)) != MAP_FAILED) {
				m.size = mr.size;
				script_run(&m, nmaps);
				pthread_mutex_lock(&mmtx);
				maps[nmaps++] = m;
				pthread_mutex_unlock(&mmtx);
			}
			break;
#ifdef GFXVM
		case VGW_MAP_GEM:
			/* G, never a descriptor; the blob's own map instead. */
			memcpy(&mg, buf, sizeof(mg));
			if (nfd != 0 || mg.size != mapsize || mg.res == 0 ||
			    mg.pad != 0)
				BUG("a MAP_GEM with a descriptor, or of a size "
				    "or G wrong");
			if (nmaps < MAPS_MAX && (bfd = gfx_blob_dmabuf(mapres)) !=
			    -1 && (m.p = mmap(NULL, mg.size, PROT_READ |
			    PROT_WRITE, MAP_SHARED, bfd, 0)) != MAP_FAILED) {
				m.size = mg.size;
				script_run(&m, nmaps);
				pthread_mutex_lock(&mmtx);
				maps[nmaps++] = m;
				pthread_mutex_unlock(&mmtx);
			}
			break;
#endif
		default:
			BUG("a message vmm-gfx does not send");
		}
		if (got >= 0)
			(void)close(got);
	}
}

/*
 * libFuzzer's -close_fd_mask=2 puts /dev/null over stderr once this
 * returns; BUG's go to a copy made first.
 */
int
LLVMFuzzerInitialize(int *argc, char ***argv)
{
	static char	 node[sizeof("/dev/dri/") + 256];
	const char	*family = NULL;
	uint32_t	 id;
	size_t		 i;

	(void)argc;
	(void)argv;
	if ((errfd = dup(STDERR_FILENO)) == -1)
		err(1, "dup");
	unsetenv("LD_PRELOAD");
#ifdef GFXVM
	(void)family;
	(void)id;
	(void)i;
	if (virtio_node(node, sizeof(node)) != 0) {
		printf("SKIP: fuzz_vgfx_race: no virtio-gpu render node: not "
		    "in a gfx VM with its slots' devices\n");
		exit(0);
	}
	paths = P_VENUS;
	if (gfx_hw_root(node, 0, 1) != 0) {
		printf("SKIP: fuzz_vgfx_race: vmm-gfx's root not made\n");
		exit(0);
	}
	printf("fuzz_vgfx_race: %s, a slot device of the gfx VM: Venus\n",
	    node);
	return (0);
#else
	if (gfx_hw_find(node, sizeof(node), &id) != 0) {
		printf("SKIP: fuzz_vgfx_race: no Intel display GPU on i915\n");
		exit(0);
	}
	for (i = 0; i < sizeof(chips) / sizeof(chips[0]); i++)
		if (chips[i].id == id)
			family = chips[i].family;
	for (i = 0; family != NULL && i < sizeof(rows) / sizeof(rows[0]); i++)
		if (strncmp(family, rows[i].family, 3) == 0)
			break;
	if (family == NULL || i == sizeof(rows) / sizeof(rows[0])) {
		printf("SKIP: fuzz_vgfx_race: %s, device 0x%04x (%s): not a "
		    "row of the GPU table\n", node, id,
		    family != NULL ? family : "not in Mesa's list");
		exit(0);
	}
	if ((paths = rows[i].paths) == 0) {
		printf("SKIP: fuzz_vgfx_race: %s (device 0x%04x): it runs "
		    "only on Risk 1's terms, the preempt timeout of the "
		    "engine its row uses measured and the owner's "
		    "go\n",
		    rows[i].name, id);
		exit(0);
	}
	if (gfx_hw_root(node, 0, 1) != 0) {
		printf("SKIP: fuzz_vgfx_race: no user namespace for vmm-gfx's "
		    "root\n");
		exit(0);
	}
	printf("fuzz_vgfx_race: %s, device 0x%04x, %s: native context%s\n",
	    node, id, rows[i].name, (paths & P_VENUS) ? " and Venus" : "");
	return (0);
#endif
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static uint8_t		 buf[VGW_READ_GFX];
	struct vgw_hello	 h;
	struct vgw_blob_create	 bc;
	struct vgw_map		 m;
	pthread_t		 t;
	uint64_t		 mapsize = 0;
	uint32_t		 mapres = 0;
	uint32_t		 type, capset;
	size_t			 off, len, n;
	int			 sv[2], i, venus, rv;

	if (size > FUZZ_LEN_MAX)
		size = FUZZ_LEN_MAX;
	if (size < 2)
		return (0);
	venus = (paths & P_VENUS) && ((data[0] & F_VENUS) ||
	    !(paths & P_NCTX));
	capset = venus ? VGPU_CAPSET_VENUS : VGPU_CAPSET_DRM;
	/* The script: whole writes only, nw of them at most. */
	for (off = 2, i = 0; i < data[1] && off + WRITE_HDR <= size; i++) {
		len = WRITE_HDR + (size_t)data[off + 3];
		off += len < size - off ? len : size - off;
	}
	script = data + 2;
	script_len = off - 2;
	nmaps = 0;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0 ||
	    gfx_start(sv[1], -1, capset, "race") != 0)
		BUG("no pair, or no start");
	memset(&h, 0, sizeof(h));
	h.hdr.type = VGW_HELLO;
	h.hdr.len = sizeof(h);
	h.version = VGW_VERSION;
	h.capset = capset;
	if (gfx_msg((const uint8_t *)&h, sizeof(h)) != 0)
		BUG("HELLO refused on this GPU");
	drain(sv[0], 0, 0);
	atomic_store(&writing, 1);
	if (pthread_create(&t, NULL, writer, NULL) != 0)
		BUG("no writer");

	while (off + REC_HDR <= size) {
		len = (size_t)data[off] | (size_t)data[off + 1] << 8;
		off += REC_HDR;
		if (len > size - off)
			len = size - off;
		n = len < sizeof(buf) ? len : sizeof(buf);
		memcpy(buf, data + off, n);
		off += len;
		type = vgw_check(buf, n);
		if (type == VGW_BLOB_CREATE) {
			memcpy(&bc, buf, sizeof(bc));
			if (bc.size > FUZZ_BLOB_MAX) {
				bc.size = FUZZ_BLOB_MAX;
				memcpy(buf, &bc, sizeof(bc));
			}
		} else if (type == VGW_MAP) {
			memcpy(&m, buf, sizeof(m));
			if (m.size > FUZZ_BLOB_MAX) {
				m.size = FUZZ_BLOB_MAX;
				memcpy(buf, &m, sizeof(m));
			}
			mapsize = m.size;
			mapres = m.res;
		}
		rv = gfx_msg(buf, n);
		if (rv == 0 && gfx_wake() != 0)
			BUG("the fences could not be sent");
		drain(sv[0], mapsize, mapres);
		if (rv != 0)
			break;
	}

	atomic_store(&writing, 0);
	(void)pthread_join(t, NULL);
	gfx_stop();
	drain(sv[0], mapsize, mapres);
	for (i = 0; i < nmaps; i++)
		(void)munmap(maps[i].p, maps[i].size);
	nmaps = 0;
	(void)close(sv[0]);
	(void)close(sv[1]);
	return (0);
}
