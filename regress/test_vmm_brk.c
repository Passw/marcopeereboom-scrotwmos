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
 * test_vmm_brk -- the brk heap (vmm/brk_malloc.h) under the VMM's
 * real seccomp filter (vmm/seccomp_vmm.c).  That filter
 * kills the process on mmap, so a leg that finishes proves its
 * allocations never mapped memory.
 *
 * Each leg runs in its own child: the child installs the filter,
 * does the work, and exits.  The parent never installs it, and reads
 * the verdict from the exit status.  A SIGSYS is the filter's kill.
 *
 *   control  mmap under the filter is killed: the fence is live; so
 *	      is pwritev2 with a flag beyond RWF_NOAPPEND.
 *   churn    mixed sizes, frees, realloc growth, calloc, the aligned
 *	      calls, and large buffers far past any mmap threshold.
 *   threads  four threads churn at once: the locks wait on futex.
 *   fuse     the real FUSE server (vmm/fuse_srv.c) creates, looks up
 *	      and forgets files: its inode and handle tables grow by
 *	      realloc and are reused.
 *   bound    fifty rounds of fill-then-free, then fifty of half
 *	      freed and refilled: the heap reuses what is freed and
 *	      plateaus, and malloc_trim gives the break back.
 *   atexit   forty atexit handlers, past musl's 32 in place, so its
 *	      __libc_calloc is called; and __libc_calloc itself: zeroed,
 *	      the brk heap's, an overflow refused.  Every handler runs.
 *
 *   libc     the calls the VMM's libc makes for it after setup, each
 *	      in its own child: the vcpu kick (pthread_kill, tkill on
 *	      musl), fstat of an open fd, a line through
 *	      stdio (writev on musl), a FUSE OPENDIR (fdopendir fstats
 *	      the directory), and a FUSE WRITE and READ of 128 KiB
 *	      (pwritev2 on musl), and the net device's frame out of and
 *	      into a guest chain (writev, readv) on a SEQPACKET pair.  The
 *	      filter must allow every one.
 *   trunk    the switch's calls under the trunk's set (-T): a port from
 *	      the control socket, a frame each way, an empty message, the
 *	      control socket's EOF.  A client's set kills recvmsg.
 *
 * Built twice: for glibc in `make check`, and static against musl by
 * test_vmm_brk_musl.sh.  Its own output goes through write(2), so a
 * leg's verdict never rests on the stdio leg.
 */

#define _GNU_SOURCE

#include "vmm/brk_malloc.h"
#include "vmm/fuse_srv.h"
#include "vmm/vmm.h"
#include "lib/libsession/net_switch.h"
#include "lib/libsession/seccomp_app.h"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/fuse.h>

void	*memalign(size_t, size_t);

static int	tests, failures;

/* Output that works under the filter: format, then one write(2). */
static void
say(const char *fmt, ...)
{
	char	line[256];
	va_list	ap;
	int	n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n >= sizeof(line))
		n = sizeof(line) - 1;
	(void)write(STDOUT_FILENO, line, (size_t)n);
}

static void
check(int cond, const char *what)
{
	tests++;
	if (cond)
		say("  PASS: %s\n", what);
	else {
		failures++;
		say("  FAIL: %s\n", what);
	}
}

static uintptr_t
cur_brk(void)
{
	return ((uintptr_t)syscall(SYS_brk, 0));
}

/*
 * xorshift64: the same sequence on every libc and every run.  Each
 * thread carries its own state; the single-threaded legs share rng.
 */
static uint64_t	rng = 0x9e3779b97f4a7c15ULL;

static uint64_t
rnd(uint64_t *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 7;
	*s ^= *s << 17;
	return (*s);
}

/* A size from the mix a FUSE server and its libc ask for. */
static size_t
rnd_size(uint64_t *s)
{
	uint64_t	p = rnd(s) % 100;

	if (p < 70)
		return (1 + rnd(s) % 512);
	if (p < 90)
		return (512 + rnd(s) % (64 * 1024));
	if (p < 99)
		return (64 * 1024 + rnd(s) % (1024 * 1024));
	return (1024 * 1024 + rnd(s) % (15 * 1024 * 1024));
}

static void
fill(unsigned char *p, size_t n, unsigned char tag)
{
	memset(p, tag, n);
}

/*
 * The block still holds its tag: the first and last 256 bytes and one
 * byte per 4 KiB between.  Every page of a big block is sampled; a
 * full compare of every byte at every step would take the run from
 * seconds to hours.
 */
#define EDGE	256

static int
holds(const unsigned char *p, size_t n, unsigned char tag)
{
	size_t	i;

	for (i = 0; i < n && i < EDGE; i++)
		if (p[i] != tag)
			return (0);
	for (; i + EDGE < n; i += 4096)
		if (p[i] != tag)
			return (0);
	for (i = n > EDGE ? n - EDGE : 0; i < n; i++)
		if (p[i] != tag)
			return (0);
	return (1);
}

/* realloc growth stops here, or a slot grown 3x a few times is GiBs. */
#define GROW_MAX	((size_t)32 * 1024 * 1024)

#define NSLOT	2048

struct slot {
	unsigned char	*p;
	size_t		 n;
	unsigned char	 tag;
};

/*
 * One churn run over its own slot table: returns 0 when every block
 * held its bytes and every call returned memory, else the step that
 * failed.  Used by the churn leg and by each thread.
 */
static long
churn(struct slot *sl, long steps, unsigned char seed, uint64_t *s)
{
	unsigned char	*q;
	long		 i;
	size_t		 j, n;

	memset(sl, 0, NSLOT * sizeof(*sl));
	for (i = 1; i <= steps; i++) {
		j = rnd(s) % NSLOT;
		if (sl[j].p == NULL) {
			n = rnd_size(s);
			if (rnd(s) % 8 == 0) {
				sl[j].p = calloc(1, n);
				if (sl[j].p == NULL || !holds(sl[j].p, n, 0))
					return (i);
			} else if ((sl[j].p = malloc(n)) == NULL)
				return (i);
			sl[j].n = n;
			sl[j].tag = (unsigned char)(seed + j);
			fill(sl[j].p, n, sl[j].tag);
			continue;
		}
		if (!holds(sl[j].p, sl[j].n, sl[j].tag))
			return (i);
		if (rnd(s) % 3 == 0) {
			/* realloc: grow up to 3x, or shrink to a third */
			n = (rnd(s) % 2 && sl[j].n <= GROW_MAX / 3) ?
			    sl[j].n * (2 + rnd(s) % 2) : sl[j].n / 3 + 1;
			if ((q = realloc(sl[j].p, n)) == NULL)
				return (i);
			if (!holds(q, n < sl[j].n ? n : sl[j].n, sl[j].tag))
				return (i);
			sl[j].p = q;
			sl[j].n = n;
			fill(q, n, sl[j].tag);
			continue;
		}
		free(sl[j].p);
		sl[j].p = NULL;
	}
	for (j = 0; j < NSLOT; j++) {
		if (sl[j].p != NULL && !holds(sl[j].p, sl[j].n, sl[j].tag))
			return (steps + 1);
		free(sl[j].p);
	}
	return (0);
}

static struct slot	main_slots[NSLOT];

static int
leg_control(void)
{
	void	*p;

	p = (void *)syscall(SYS_mmap, NULL, 4096, PROT_READ | PROT_WRITE,
	    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	(void)p;
	say("    control: mmap returned; the filter did not kill it\n");
	return (1);
}

static int	libc_fd = -1;

/*
 * pwritev2 is allowed with no flag or RWF_NOAPPEND only.  RWF_SYNC on
 * any fd must be killed before the kernel looks at the fd.
 */
static int
leg_control_rwf(void)
{
	struct iovec	v;
	char		c = 'x';

	v.iov_base = &c;
	v.iov_len = 1;
	(void)syscall(SYS_pwritev2, libc_fd, &v, 1, 0, 0, RWF_SYNC);
	say("    control: pwritev2 RWF_SYNC returned; the filter let it by\n");
	return (1);
}

static int
leg_churn(void)
{
	unsigned char	*p, *q;
	void		*a;
	size_t		 al;
	long		 bad;
	int		 ok = 1;

	bad = churn(main_slots, 200000, 1, &rng);
	check(bad == 0, "churn: 200000 mixed malloc/calloc/realloc/free");
	if (bad != 0)
		say("    churn: step %ld lost its bytes or its memory\n", bad);

	for (al = 16; al <= 65536; al *= 2) {
		a = NULL;
		if (posix_memalign(&a, al, 1000 + al) != 0 || a == NULL ||
		    ((uintptr_t)a & (al - 1)) != 0)
			ok = 0;
		free(a);
		a = aligned_alloc(al, al * 3);
		if (a == NULL || ((uintptr_t)a & (al - 1)) != 0)
			ok = 0;
		free(a);
		a = memalign(al, 77);
		if (a == NULL || ((uintptr_t)a & (al - 1)) != 0)
			ok = 0;
		free(a);
	}
	check(ok, "posix_memalign, aligned_alloc, memalign: 16 B to 64 KiB");

	/* Large buffers: 64 MiB, grown to 192 MiB, all from brk. */
	p = malloc(64UL << 20);
	ok = p != NULL;
	if (ok) {
		fill(p, 64UL << 20, 0xa5);
		q = realloc(p, 192UL << 20);
		ok = q != NULL && holds(q, 64UL << 20, 0xa5);
		if (q != NULL) {
			fill(q, 192UL << 20, 0x5a);
			p = q;
		}
		free(p);
	}
	check(ok, "a 64 MiB buffer grows to 192 MiB and keeps its bytes");
	return (failures != 0);
}

#define NTHREAD	4

static int	go_pipe[2];
static long	thread_bad[NTHREAD];
static struct slot	thread_slots[NTHREAD][NSLOT];

static void *
thread_main(void *arg)
{
	intptr_t	i = (intptr_t)arg;
	uint64_t	s = 0x2545f4914f6cdd1dULL + (uint64_t)i;
	char		c;

	/* Wait for the filter: the churn runs under it. */
	if (read(go_pipe[0], &c, 1) != 1) {
		thread_bad[i] = -1;
		return (NULL);
	}
	thread_bad[i] = churn(thread_slots[i], 50000,
	    (unsigned char)(0x40 + i), &s);
	return (NULL);
}

/*
 * The threads start before the filter (clone and the stack mmap come
 * first, as in the VMM) and churn after it.  TSYNC puts every thread
 * under the filter.
 */
static int
threads_start(pthread_t *t)
{
	intptr_t	i;

	if (pipe(go_pipe) != 0)
		return (-1);
	for (i = 0; i < NTHREAD; i++)
		if (pthread_create(&t[i], NULL, thread_main, (void *)i) != 0)
			return (-1);
	return (0);
}

static int
leg_threads(pthread_t *t)
{
	char	go[NTHREAD];
	int	i, ok = 1;

	memset(go, 'g', sizeof(go));
	if (write(go_pipe[1], go, sizeof(go)) != (ssize_t)sizeof(go))
		return (1);
	for (i = 0; i < NTHREAD; i++) {
		if (pthread_join(t[i], NULL) != 0)
			ok = 0;
		if (thread_bad[i] != 0) {
			say("    threads: thread %d failed at %ld\n", i,
			    thread_bad[i]);
			ok = 0;
		}
	}
	check(ok, "threads: 4 threads churn 50000 ops each at once");
	return (!ok);
}

/* --- the FUSE server, driven with the bytes a guest would send --- */

static uint8_t	reqbuf[256 * 1024];
static uint8_t	repbuf[256 * 1024];
static uint64_t	uniq = 1;
/* Read before the filter: getuid and getgid are not in it. */
static uid_t	req_uid;
static gid_t	req_gid;

static size_t
mkreq(uint32_t op, uint64_t nodeid, const void *body, size_t blen)
{
	struct fuse_in_header	h;

	memset(&h, 0, sizeof(h));
	h.len = (uint32_t)(sizeof(h) + blen);
	h.opcode = op;
	h.unique = uniq++;
	h.nodeid = nodeid;
	h.uid = req_uid;
	h.gid = req_gid;
	memcpy(reqbuf, &h, sizeof(h));
	if (blen > 0)
		memcpy(reqbuf + sizeof(h), body, blen);
	return (sizeof(h) + blen);
}

static int
serve(struct vfs_server *s, size_t rlen, void **body, size_t *blen)
{
	struct fuse_out_header	*oh = (void *)repbuf;
	size_t			 olen = 0;

	if (vfs_serve(s, reqbuf, rlen, repbuf, sizeof(repbuf), &olen) != 0)
		return (-9999);
	if (body != NULL)
		*body = repbuf + sizeof(*oh);
	if (blen != NULL)
		*blen = olen - sizeof(*oh);
	return (oh->error);
}

static struct vfs_server *
fuse_up(int rootfd)
{
	struct vfs_server	*s;
	struct fuse_init_in	 ii;

	/* Before the filter, as viofs_start does it. */
	if ((s = vfs_server_new(rootfd)) == NULL)
		return (NULL);
	memset(&ii, 0, sizeof(ii));
	ii.major = 7;
	ii.minor = FUSE_KERNEL_MINOR_VERSION;
	ii.max_readahead = 131072;
	if (serve(s, mkreq(FUSE_INIT, 0, &ii, sizeof(ii)), NULL, NULL) != 0) {
		vfs_server_free(s);
		return (NULL);
	}
	return (s);
}

/*
 * Every inode and every open handle holds a descriptor, so the counts
 * stay under a 1024-descriptor limit: 800 inodes, 100 handles.
 */
#define NFILE	800
#define NBATCH	100
#define NFROUND	4
#define IOLEN	(128 * 1024)

/* CREATE name under the root: 0 and its nodeid and handle, or the error. */
static int
fuse_create(struct vfs_server *s, const char *name, uint64_t *nid,
    uint64_t *fh)
{
	unsigned char		 body[sizeof(struct fuse_create_in) + 32];
	struct fuse_create_in	*ci = (void *)body;
	struct fuse_entry_out	*eo;
	void			*b;
	size_t			 nl = strlen(name) + 1;
	int			 err;

	if (nl > 32)
		return (-ENAMETOOLONG);
	memset(ci, 0, sizeof(*ci));
	ci->flags = O_RDWR;
	ci->mode = 0644;
	memcpy(body + sizeof(*ci), name, nl);
	err = serve(s, mkreq(FUSE_CREATE, 1, body, sizeof(*ci) + nl), &b,
	    NULL);
	if (err != 0)
		return (err);
	eo = b;
	*nid = eo->nodeid;
	*fh = ((struct fuse_open_out *)((uint8_t *)b + sizeof(*eo)))->fh;
	return (0);
}

static int
fuse_release(struct vfs_server *s, uint64_t nid, uint64_t fh)
{
	struct fuse_release_in	rl;

	memset(&rl, 0, sizeof(rl));
	rl.fh = fh;
	return (serve(s, mkreq(FUSE_RELEASE, nid, &rl, sizeof(rl)), NULL,
	    NULL));
}

/*
 * The server's own allocations, four rounds: CREATE 800 files,
 * holding 100 handles open at a time; LOOKUP each again; FORGET it.
 * The inode and handle tables grow by realloc, FORGET frees the
 * inodes, and the next round reuses the slots.  File data is not the
 * server's to allocate (it lies in guest memory in the VMM), so WRITE
 * and READ are legs of their own, below.
 */
static int
leg_fuse(struct vfs_server *s)
{
	struct fuse_forget_in	 fg;
	uint64_t		*nid, *fh;
	void			*b;
	size_t			 nl;
	char			 name[32];
	int			 r, i, j, ok = 1, err;

	nid = calloc(NFILE, sizeof(*nid));
	fh = calloc(NFILE, sizeof(*fh));
	if (nid == NULL || fh == NULL)
		return (1);
	for (r = 0; r < NFROUND && ok; r++) {
		for (i = 0; i < NFILE && ok; i++) {
			(void)snprintf(name, sizeof(name), "r%df%d", r, i);
			err = fuse_create(s, name, &nid[i], &fh[i]);
			if (err != 0) {
				say("    fuse: CREATE %s: %d\n", name, err);
				ok = 0;
				break;
			}
			if ((i + 1) % NBATCH != 0)
				continue;
			for (j = i + 1 - NBATCH; j <= i && ok; j++)
				if ((err = fuse_release(s, nid[j],
				    fh[j])) != 0) {
					say("    fuse: RELEASE: %d\n", err);
					ok = 0;
				}
		}
		for (i = 0; i < NFILE && ok; i++) {
			nl = (size_t)snprintf(name, sizeof(name), "r%df%d", r,
			    i) + 1;
			err = serve(s, mkreq(FUSE_LOOKUP, 1, name, nl), &b,
			    NULL);
			if (err != 0 || ((struct fuse_entry_out *)b)->nodeid !=
			    nid[i]) {
				say("    fuse: LOOKUP %s: %d\n", name, err);
				ok = 0;
			}
			/* One FORGET for both: the CREATE's and this. */
			memset(&fg, 0, sizeof(fg));
			fg.nlookup = 2;
			(void)serve(s, mkreq(FUSE_FORGET, nid[i], &fg,
			    sizeof(fg)), NULL, NULL);
		}
	}
	check(ok, "fuse: 4 rounds of 800 CREATE (100 open at once), "
	    "LOOKUP, FORGET");
	free(nid);
	free(fh);
	vfs_server_free(s);
	return (!ok);
}

#define NROUND	50
#define NBLOCK	20000
#define BCAP	(16 * 1024)	/* a round holds about 80 MiB */
#define MIB	((size_t)1024 * 1024)

static void	*blocks[NBLOCK];
static size_t	 bsize[NBLOCK];

static size_t
bound_size(uint64_t *s)
{
	size_t	n = rnd_size(s);

	return (n > BCAP ? BCAP : n);
}

static void
shuffle(uint64_t *s)
{
	void	*t;
	size_t	 tn;
	int	 i, j;

	for (i = NBLOCK - 1; i > 0; i--) {
		j = (int)(rnd(s) % (uint64_t)(i + 1));
		t = blocks[i];
		blocks[i] = blocks[j];
		blocks[j] = t;
		tn = bsize[i];
		bsize[i] = bsize[j];
		bsize[j] = tn;
	}
}

/*
 * Two ways the heap could grow without bound, fifty rounds each.
 *
 * Reuse: fill with 20000 blocks, then free them all in a shuffled
 * order.  Every round asks for the same sizes in the same order, so
 * the heap needed when full is the same each round.  Round 1 sets it;
 * no later round may add more than 1 MiB.  A leak, or a heap that
 * does not reuse its freed chunks, adds a round's worth each time.
 *
 * Fragmentation: free a shuffled half, refill it with new sizes, and
 * keep the other half live.  The live bytes wander; the heap must
 * follow them, not ratchet up.  The last 25 rounds may not peak more
 * than 10% (plus 1 MiB) above the first 25, and the heap at the end
 * may not exceed 1.5 times what is live.
 *
 * Then all is freed, and malloc_trim(0) must give the break back.
 */
static int
leg_bound(void)
{
	uintptr_t	b0, bend;
	size_t		live, f1, fmax, flast, fend, fa, fb, lmax;
	uint64_t	sizes, order = 0x853c49e6748fea9bULL;
	int		r, i, ok = 1;

	b0 = cur_brk();
	live = f1 = fmax = flast = 0;
	for (r = 0; r < NROUND && ok; r++) {
		sizes = 0x2f6b6f3ad1c8e3a1ULL;
		live = 0;
		for (i = 0; i < NBLOCK; i++) {
			bsize[i] = bound_size(&sizes);
			if ((blocks[i] = malloc(bsize[i])) == NULL) {
				ok = 0;
				break;
			}
			memset(blocks[i], 1, bsize[i]);
			live += bsize[i];
		}
		flast = malloc_footprint();
		if (r == 0)
			f1 = flast;
		if (flast > fmax)
			fmax = flast;
		shuffle(&order);
		for (i = 0; i < NBLOCK; i++) {
			free(blocks[i]);
			blocks[i] = NULL;
		}
	}
	check(ok, "bound: reuse: 50 rounds of 20000 blocks, all freed");
	say("    bound: reuse: live when full %zu KiB; full heap: round 1 "
	    "%zu KiB, round 50 %zu KiB, peak %zu KiB\n", live / 1024,
	    f1 / 1024, flast / 1024, fmax / 1024);
	check(fmax <= f1 + MIB,
	    "bound: reuse: no round grows the full heap 1 MiB past round 1");

	sizes = 0x6a09e667f3bcc909ULL;
	live = 0;
	for (i = 0; i < NBLOCK && ok; i++) {
		bsize[i] = bound_size(&sizes);
		if ((blocks[i] = malloc(bsize[i])) == NULL)
			ok = 0;
		else
			live += bsize[i];
	}
	fa = fb = lmax = 0;
	for (r = 0; r < NROUND && ok; r++) {
		shuffle(&order);
		for (i = 0; i < NBLOCK / 2; i++) {
			free(blocks[i]);
			live -= bsize[i];
			bsize[i] = bound_size(&sizes);
			if ((blocks[i] = malloc(bsize[i])) == NULL) {
				ok = 0;
				break;
			}
			memset(blocks[i], 2, bsize[i]);
			live += bsize[i];
		}
		flast = malloc_footprint();
		if (r < NROUND / 2 && flast > fa)
			fa = flast;
		if (r >= NROUND / 2 && flast > fb)
			fb = flast;
		if (live > lmax)
			lmax = live;
	}
	check(ok, "bound: fragmentation: 50 rounds, half freed and refilled");
	say("    bound: fragmentation: live now %zu KiB, peak %zu KiB; heap "
	    "peak rounds 1-25 %zu KiB, 26-50 %zu KiB, now %zu KiB\n",
	    live / 1024, lmax / 1024, fa / 1024, fb / 1024, flast / 1024);
	check(fb <= fa + fa / 10 + MIB,
	    "bound: fragmentation: rounds 26-50 within 10% of rounds 1-25");
	check(flast <= live + live / 2,
	    "bound: fragmentation: the heap is at most 1.5x what is live");

	for (i = 0; i < NBLOCK; i++) {
		free(blocks[i]);
		blocks[i] = NULL;
	}
	(void)malloc_trim(0);
	fend = malloc_footprint();
	bend = cur_brk();
	say("    bound: max heap ever %zu KiB; all freed and trimmed: heap "
	    "%zu KiB, break %+ld KiB from the start\n",
	    malloc_max_footprint() / 1024, fend / 1024,
	    ((long)bend - (long)b0) / 1024);
	check(bend <= b0 + MIB,
	    "bound: malloc_trim returns the break to within 1 MiB of start");
	return (!ok || failures != 0);
}

/* --- libc calls the VMM makes after setup, each under the filter --- */

static int
libc_fstat(void)
{
	struct stat	st;

	return (fstat(libc_fd, &st) != 0);
}

static int
libc_stdio(void)
{
	fprintf(stderr, "libc: a line through stdio\n");
	return (0);
}

/*
 * The net device's calls: a frame out of a chain and into another, each
 * two segments, as writev and readv move them between the guest's
 * buffers and the tap or port.  The pair is made before the filter.
 */
static int	net_sv[2] = { -1, -1 };

static int
libc_net(void)
{
	static const char	frame[] = "a frame of two segments, one read";
	char			a[8], b[sizeof(frame)];
	struct iovec		out[2], in[2];

	out[0].iov_base = (void *)frame;
	out[0].iov_len = 8;
	out[1].iov_base = (void *)(frame + 8);
	out[1].iov_len = sizeof(frame) - 8;
	in[0].iov_base = a;
	in[0].iov_len = sizeof(a);
	in[1].iov_base = b;
	in[1].iov_len = sizeof(b);
	if (writev(net_sv[0], out, 2) != (ssize_t)sizeof(frame) ||
	    readv(net_sv[1], in, 2) != (ssize_t)sizeof(frame))
		return (1);
	return (memcmp(a, frame, 8) != 0 ||
	    memcmp(b, frame + 8, sizeof(frame) - 8) != 0);
}

/*
 * The trunk's calls (-T), under the trunk's set: the switch takes a port
 * from the control socket (recvmsg with MSG_CMSG_CLOEXEC; port_add's
 * getsockopt and getpeername), a frame up (recvmsg), an empty message
 * (poll, ioctl FIONREAD), a frame down (sendmsg), and the control
 * socket's EOF.  What the monitor does -- the pair, the record, the
 * client's frames -- is done before the filter, as it is in another
 * process.
 */
static int	trunk_ctl[2] = { -1, -1 };
static int	trunk_port[2] = { -1, -1 };

/* monitor_stays: the monitor's end stays open, no EOF after the ADD. */
static int
trunk_setup(int monitor_stays)
{
	struct net_switch_ctl	r;
	uint8_t			f[60];

	memset(&r, 0, sizeof(r));
	r.op = NET_SWITCH_CTL_ADD;
	r.tag = 5;
	r.rate = NET_SWITCH_RATE_MAX;
	r.burst = NET_SWITCH_RATE_MAX;
	memset(f, 0, sizeof(f));
	f[0] = 0x02;			/* to the net VM, from the client */
	f[6] = 0x02;
	f[12] = 0x08;			/* IPv4 */
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0,
	    trunk_ctl) != 0 || net_switch_pair(trunk_port) != 0 ||
	    net_switch_ctl_ok(trunk_ctl[1]) != 0 ||
	    net_switch_ctl_send(trunk_ctl[0], &r, trunk_port[0]) != 0 ||
	    send(trunk_port[1], "", 0, 0) != 0 ||
	    send(trunk_port[1], f, sizeof(f), 0) != (ssize_t)sizeof(f))
		return (-1);
	(void)close(trunk_port[0]);
	if (!monitor_stays)
		(void)close(trunk_ctl[0]);	/* EOF after the ADD */
	return (shutdown(trunk_ctl[1], SHUT_WR));
}

static int
libc_trunk(void)
{
	struct net_switch	sw;
	struct pollfd		pfd[NET_SWITCH_PORTS];
	struct iovec		v;
	uint8_t			t[NET_SWITCH_TRUNK_MAX], c[64];
	uint64_t		now = 1000000000ULL;
	uint32_t		tag;
	ssize_t			n = 0;
	int			i, link;

	net_switch_init(&sw);
	if (net_switch_ctl(&sw, trunk_ctl[1], now, &link, &tag) != 0 ||
	    tag != 5)
		return (1);
	v.iov_base = t;
	v.iov_len = sizeof(t);
	/* The empty message first (dropped), then the frame. */
	for (i = 0; i < 2 && n == 0; i++) {
		(void)net_switch_poll(&sw, pfd, 1, now);
		if (poll(pfd, NET_SWITCH_PORTS, 1000) < 1)
			return (1);
		n = net_switch_up(&sw, pfd, &v, 1, now);
	}
	if (n != 64 || t[12] != 0x81 || t[13] != 0x00 || t[15] != 5)
		return (1);
	v.iov_len = (size_t)n;
	net_switch_down(&sw, &v, 1);
	if (read(trunk_port[1], c, sizeof(c)) != 60 || c[12] != 0x08)
		return (1);
	errno = 0;
	if (net_switch_ctl(&sw, trunk_ctl[1], now, &link, &tag) != -1 ||
	    errno != ENOTCONN)
		return (1);
	net_switch_close(&sw);
	return (0);
}

/*
 * Under the trunk's set, a descriptor sent on the control socket goes
 * nowhere: the trunk shut it for writing (EPIPE; the VMM ignores
 * SIGPIPE, as run() does for this leg).  The monitor's end is still
 * open, so the shutdown alone gives the EPIPE, not a gone peer.
 */
static int
libc_trunk_epipe(void)
{
	union {
		struct cmsghdr	h;
		char		b[CMSG_SPACE(sizeof(int))];
	}		cm;
	struct msghdr	msg;
	struct iovec	v;
	char		one = 1;

	v.iov_base = &one;
	v.iov_len = 1;
	memset(&msg, 0, sizeof(msg));
	memset(&cm, 0, sizeof(cm));
	msg.msg_iov = &v;
	msg.msg_iovlen = 1;
	msg.msg_control = cm.b;
	msg.msg_controllen = sizeof(cm.b);
	cm.h.cmsg_level = SOL_SOCKET;
	cm.h.cmsg_type = SCM_RIGHTS;
	cm.h.cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(&cm.h), &trunk_port[1], sizeof(int));
	errno = 0;
	return (sendmsg(trunk_ctl[1], &msg, MSG_DONTWAIT) != -1 ||
	    errno != EPIPE);
}

/*
 * What each set refuses: the call kills the process (SIGSYS).  The
 * trunk's probes run on its control socket, which holds a record and
 * then EOF, so a call the filter wrongly let through returns at once;
 * the client's on a port pair.  Each pinned argument is tried with the
 * value next to the one allowed.
 */
#ifndef SO_PEERPIDFD
#define SO_PEERPIDFD	77
#endif

static void
k_peerpidfd(int fd)
{
	socklen_t	len;
	int		v;

	len = sizeof(v);
	(void)getsockopt(fd, SOL_SOCKET, SO_PEERPIDFD, &v, &len);
}

static void
k_peercred(int fd)
{
	struct ucred	uc;
	socklen_t	len;

	len = sizeof(uc);
	(void)getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &uc, &len);
}

static void
k_msg(int fd, int send, int flags)
{
	struct msghdr	msg;
	struct iovec	v;
	char		b[32];

	memset(b, 0, sizeof(b));
	v.iov_base = b;
	v.iov_len = sizeof(b);
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &v;
	msg.msg_iovlen = 1;
	if (send)
		(void)sendmsg(fd, &msg, flags);
	else
		(void)recvmsg(fd, &msg, flags);
}

static void
k_recv0(int fd)
{
	k_msg(fd, 0, 0);
}

static void
k_peek(int fd)
{
	k_msg(fd, 0, MSG_PEEK | MSG_DONTWAIT);
}

static void
k_recv(int fd)
{
	k_msg(fd, 0, MSG_DONTWAIT);
}

static void
k_send0(int fd)
{
	k_msg(fd, 1, 0);
}

static void
k_sendnosig(int fd)
{
	k_msg(fd, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
}

static void
k_send(int fd)
{
	k_msg(fd, 1, MSG_DONTWAIT);
}

static void
k_fionbio(int fd)
{
	int	one = 1;

	(void)ioctl(fd, FIONBIO, &one);
}

static void
k_fionread(int fd)
{
	int	n;

	(void)ioctl(fd, FIONREAD, &n);
}

static void
k_openat(int fd)
{
	(void)fd;
	(void)openat(AT_FDCWD, "/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

static const struct kill {
	void		(*probe)(int);
	int		  trunk;
	const char	 *what;
} kills[] = {
	{ k_peerpidfd, 1, "trunk: getsockopt SO_PEERPIDFD kills (SIGSYS)" },
	{ k_peercred, 1, "trunk: getsockopt SO_PEERCRED kills (SIGSYS)" },
	{ k_recv0, 1, "trunk: recvmsg with flags 0 kills (SIGSYS)" },
	{ k_peek, 1, "trunk: recvmsg MSG_PEEK kills (SIGSYS)" },
	{ k_send0, 1, "trunk: sendmsg with flags 0 kills (SIGSYS)" },
	{ k_sendnosig, 1, "trunk: sendmsg MSG_NOSIGNAL kills (SIGSYS)" },
	{ k_fionbio, 1, "trunk: ioctl FIONBIO kills (SIGSYS)" },
	{ k_openat, 1, "trunk: openat, the share's, kills (SIGSYS)" },
	{ k_recv, 0, "client: recvmsg is the trunk's alone (SIGSYS)" },
	{ k_send, 0, "client: sendmsg is the trunk's alone (SIGSYS)" },
	{ k_fionread, 0, "client: ioctl FIONREAD is the trunk's (SIGSYS)" },
};
static const struct kill	*kill_leg;	/* L_KILL's probe */

static int
libc_opendir(struct vfs_server *s)
{
	struct fuse_open_in	oi;
	void			*b;
	int			 err;

	memset(&oi, 0, sizeof(oi));
	err = serve(s, mkreq(FUSE_OPENDIR, 1, &oi, sizeof(oi)), &b, NULL);
	return (err != 0);
}

static unsigned char	iobody[sizeof(struct fuse_write_in) + IOLEN];

/*
 * The kick: the VMM stops its vcpu thread with pthread_kill (kvm.c).  The
 * thread starts before the filter; it waits on a pipe the main thread
 * writes only once the filter is in, so its wait always runs under the
 * filter (a wait the filter does not allow fails every time, not by luck).
 * It waits with SIGUSR1 blocked but in ppoll, which unblocks it atomically:
 * a kick that lands before the wait stays pending and ends it, none is
 * lost.  The signal under the filter must reach it and wake it.
 */
static volatile sig_atomic_t	kicked;
static int			kick_go[2];

static void
kick_handler(int sig)
{
	(void)sig;
	kicked = 1;
}

static void *
kick_main(void *arg)
{
	sigset_t	open;
	char		c;

	(void)arg;
	if (read(kick_go[0], &c, 1) != 1)
		return (NULL);
	sigemptyset(&open);
	while (!kicked)
		(void)ppoll(NULL, 0, NULL, &open);
	return (NULL);
}

static int
kick_start(pthread_t *t)
{
	struct sigaction	sa;
	sigset_t		usr1, old;
	int			rv;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = kick_handler;
	if (sigaction(SIGUSR1, &sa, NULL) != 0 || pipe(kick_go) != 0)
		return (-1);
	/* The thread is born with SIGUSR1 blocked: only ppoll opens it. */
	sigemptyset(&usr1);
	sigaddset(&usr1, SIGUSR1);
	if (pthread_sigmask(SIG_BLOCK, &usr1, &old) != 0)
		return (-1);
	rv = pthread_create(t, NULL, kick_main, NULL) != 0 ? -1 : 0;
	(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
	return (rv);
}

/* Under the filter: let the thread wait, then kick it. */
static int
libc_kick(pthread_t t)
{
	if (write(kick_go[1], "k", 1) != 1 || pthread_kill(t, SIGUSR1) != 0)
		return (1);
	return (pthread_join(t, NULL) != 0 || !kicked);
}

/* WRITE 128 KiB to a new file, or READ 128 KiB back from it. */
static int
libc_io(struct vfs_server *s, int rd)
{
	struct fuse_write_in	*wi = (void *)iobody;
	struct fuse_read_in	 ri;
	uint64_t		 nid, fh;
	int			 err;

	if (fuse_create(s, rd ? "rd" : "wr", &nid, &fh) != 0)
		return (1);
	if (rd) {
		memset(&ri, 0, sizeof(ri));
		ri.fh = fh;
		ri.size = IOLEN;
		err = serve(s, mkreq(FUSE_READ, nid, &ri, sizeof(ri)), NULL,
		    NULL);
	} else {
		memset(iobody, 0x77, sizeof(iobody));
		memset(wi, 0, sizeof(*wi));
		wi->fh = fh;
		wi->size = IOLEN;
		err = serve(s, mkreq(FUSE_WRITE, nid, iobody,
		    sizeof(iobody)), NULL, NULL);
	}
	return (err != 0);
}

/*
 * Run fn in a child under the filter.  The child exits 0 on success;
 * the status is returned for the caller to read.
 */
/*
 * atexit past its built-in slots, and __libc_calloc itself.  musl's
 * atexit keeps 32 handlers in place and takes a block from
 * __libc_calloc for the 33rd: ATEXIT_N handlers make that call happen,
 * under the filter.  The first handler registered runs last and ends
 * the child with the verdict, so every other handler must have run.
 * The leg itself returns through exit(3), not _exit (run).
 */
#define ATEXIT_N	40

static int	atexit_ran;

static void
atexit_one(void)
{
	atexit_ran++;
}

static void
atexit_last(void)
{
	_exit(atexit_ran == ATEXIT_N - 1 ? 0 : 4);
}

static int
leg_atexit(void)
{
	unsigned char	*p;
	size_t		 i, n = 1000 * 8;
	uintptr_t	 top;
	int		 ok = 1;

	/* Zeroed, from the brk heap: below the break, and free takes it. */
	p = __libc_calloc(1000, 8);
	top = cur_brk();
	if (p == NULL || (uintptr_t)p + n > top)
		ok = 0;
	for (i = 0; ok && i < n; i++)
		if (p[i] != 0)
			ok = 0;
	free(p);	/* FOOTERS: a pointer not the heap's aborts */
	check(ok, "atexit: __libc_calloc is zeroed, below the break, freed");

	/* dlmalloc's calloc: NULL, and errno as it was (its own way). */
	p = __libc_calloc(SIZE_MAX / 2 + 1, 2);
	check(p == NULL,
	    "atexit: __libc_calloc refuses n * size past SIZE_MAX");
	free(p);

	ok = 1;
	if (atexit(atexit_last) != 0)
		ok = 0;
	for (i = 1; i < ATEXIT_N; i++)
		if (atexit(atexit_one) != 0)
			ok = 0;
	check(ok, "atexit: 40 handlers registered, past the 32 in place");
	return (failures != 0);
}

enum leg { L_CONTROL, L_CONTROL_RWF, L_CHURN, L_THREADS, L_FUSE, L_BOUND,
    L_ATEXIT, L_KICK, L_FSTAT, L_STDIO, L_NET, L_TRUNK, L_TRUNK_STACKED,
    L_EPIPE, L_KILL, L_OPENDIR, L_WRITE, L_READ };	/* the FUSE legs last */

static int
run(enum leg leg, int rootfd)
{
	struct vfs_server	*s = NULL;
	pthread_t		 t[NTHREAD];
	pid_t			 pid;
	int			 st, rv = 1, trunk;

	trunk = leg == L_TRUNK || leg == L_TRUNK_STACKED || leg == L_EPIPE ||
	    (leg == L_KILL && kill_leg->trunk);
	fflush(stdout);
	if ((pid = fork()) == -1)
		return (-1);
	if (pid != 0) {
		if (waitpid(pid, &st, 0) != pid)
			return (-1);
		return (st);
	}
	/* The child: set up as the VMM does, then install, then work. */
	failures = 0;
	/* A leg that hangs (a lost wakeup) fails, not stalls the suite. */
	(void)alarm(120);
	if (leg == L_THREADS && threads_start(t) != 0)
		_exit(2);
	if (leg == L_KICK && kick_start(&t[0]) != 0)
		_exit(2);
	if ((leg == L_NET || (leg == L_KILL && !trunk)) &&
	    socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, net_sv) != 0)
		_exit(2);
	if (trunk && trunk_setup(leg == L_EPIPE) != 0)
		_exit(2);
	/*
	 * The launcher's filter first, as a monitor-launched VMM has it,
	 * under the no_new_privs the launcher set.
	 */
	if (leg == L_TRUNK_STACKED &&
	    (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
	    seccomp_app_install() != 0))
		_exit(3);
	/* The VMM ignores SIGPIPE before its filter (vmm/main.c). */
	if (leg == L_EPIPE)
		(void)signal(SIGPIPE, SIG_IGN);
	if ((leg == L_FUSE || leg >= L_OPENDIR) &&
	    (s = fuse_up(rootfd)) == NULL)
		_exit(2);
	if (vmm_seccomp_install(trunk, -1, NULL, 0, 0, NULL, 0) != 0)
		_exit(3);
	switch (leg) {
	case L_CONTROL:
		rv = leg_control();
		break;
	case L_CONTROL_RWF:
		rv = leg_control_rwf();
		break;
	case L_CHURN:
		rv = leg_churn();
		break;
	case L_THREADS:
		rv = leg_threads(t);
		break;
	case L_FUSE:
		rv = leg_fuse(s);
		break;
	case L_BOUND:
		rv = leg_bound();
		break;
	case L_ATEXIT:
		/* exit, not _exit: the handlers run, the last has the say. */
		if ((rv = leg_atexit()) == 0)
			exit(0);
		break;
	case L_KICK:
		rv = libc_kick(t[0]);
		break;
	case L_FSTAT:
		rv = libc_fstat();
		break;
	case L_STDIO:
		rv = libc_stdio();
		break;
	case L_NET:
		rv = libc_net();
		break;
	case L_TRUNK:
	case L_TRUNK_STACKED:
		rv = libc_trunk();
		break;
	case L_EPIPE:
		rv = libc_trunk_epipe();
		break;
	case L_KILL:
		kill_leg->probe(trunk ? trunk_ctl[1] : net_sv[1]);
		break;		/* rv 1: the probe returned */
	case L_OPENDIR:
		rv = libc_opendir(s);
		break;
	case L_WRITE:
		rv = libc_io(s, 0);
		break;
	case L_READ:
		rv = libc_io(s, 1);
		break;
	}
	_exit(rv);
}

static void
verdict(int st, const char *what)
{
	if (WIFSIGNALED(st))
		say("    %s: killed by signal %d%s\n", what, WTERMSIG(st),
		    WTERMSIG(st) == SIGSYS ? " (SIGSYS: the filter)" : "");
	else if (WIFEXITED(st) && WEXITSTATUS(st) != 0)
		say("    %s: exit %d\n", what, WEXITSTATUS(st));
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0, what);
}

/* Remove the share: flat, files only, as leg_fuse made it. */
static void
rmshare(const char *root, int rootfd)
{
	DIR		*d;
	struct dirent	*e;
	int		 fd;

	if ((fd = openat(rootfd, ".", O_RDONLY | O_DIRECTORY)) == -1)
		return;
	if ((d = fdopendir(fd)) == NULL) {
		(void)close(fd);
		return;
	}
	while ((e = readdir(d)) != NULL)
		if (e->d_name[0] != '.')
			(void)unlinkat(rootfd, e->d_name, 0);
	(void)closedir(d);
	(void)rmdir(root);
}

int
main(void)
{
	char	tmpl[] = "/tmp/vmmbrk.XXXXXX";
	char	*root;
	size_t	i;
	int	rootfd, st;

	say("--- test_vmm_brk ---\n");
	if ((root = mkdtemp(tmpl)) == NULL) {
		say("mkdtemp failed\n");
		return (1);
	}
	if ((rootfd = open(root, O_DIRECTORY | O_RDONLY | O_CLOEXEC)) < 0) {
		say("open %s failed\n", root);
		return (1);
	}
	libc_fd = rootfd;
	req_uid = getuid();
	req_gid = getgid();

	st = run(L_CONTROL, rootfd);
	check(WIFSIGNALED(st) && WTERMSIG(st) == SIGSYS,
	    "control: mmap under the VMM filter is killed by SIGSYS");
	st = run(L_CONTROL_RWF, rootfd);
	check(WIFSIGNALED(st) && WTERMSIG(st) == SIGSYS,
	    "control: pwritev2 with RWF_SYNC is killed by SIGSYS");
	verdict(run(L_CHURN, rootfd), "churn leg ran to its end");
	verdict(run(L_THREADS, rootfd), "threads leg ran to its end");
	verdict(run(L_FUSE, rootfd), "fuse leg ran to its end");
	verdict(run(L_BOUND, rootfd), "bound leg ran to its end");
	verdict(run(L_ATEXIT, rootfd),
	    "atexit leg: every handler ran at exit, under the filter");

	verdict(run(L_KICK, rootfd), "libc: pthread_kill of a waiting thread");
	verdict(run(L_FSTAT, rootfd), "libc: fstat(fd)");
	verdict(run(L_STDIO, rootfd), "libc: fprintf(stderr)");
	verdict(run(L_NET, rootfd), "libc: a frame by writev and readv");
	verdict(run(L_TRUNK, rootfd),
	    "trunk: a port, a frame each way, an empty one, the ctl EOF");
	verdict(run(L_TRUNK_STACKED, rootfd),
	    "trunk: the same under the launcher's filter, stacked");
	verdict(run(L_EPIPE, rootfd),
	    "trunk: a descriptor sent on the control socket: EPIPE");
	for (i = 0; i < sizeof(kills) / sizeof(kills[0]); i++) {
		kill_leg = &kills[i];
		st = run(L_KILL, rootfd);
		check(WIFSIGNALED(st) && WTERMSIG(st) == SIGSYS, kills[i].what);
	}
	verdict(run(L_OPENDIR, rootfd), "libc: FUSE OPENDIR (fdopendir)");
	verdict(run(L_WRITE, rootfd), "libc: FUSE WRITE 128 KiB (pwrite)");
	verdict(run(L_READ, rootfd), "libc: FUSE READ 128 KiB (pread)");

	rmshare(root, rootfd);
	(void)close(rootfd);
	say("test_vmm_brk: %d legs, %d failed\n", tests, failures);
	return (failures != 0);
}
