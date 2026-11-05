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
 * fuzz_vq_chain -- libFuzzer harness for the chain walk (vmm/virtqueue.c,
 * vq_chain): a ring and its
 * tables in guest RAM, the walk's answer against a reference walk written
 * here from the spec's text (virtio 1.2, split virtqueues, the descriptor
 * table and indirect descriptors), never from vq_chain.
 *
 * An input is four bytes, then guest RAM from address 0 (the rest of RAM
 * zero):
 *
 *	u8	flags	bit 0: the queue took VF_INDIRECT_DESC; bits 1 to
 *			7: the queue's size, 2 << (bits % 7), 2 to 128
 *	u8	max	the walk's segment cap
 *	u16	head	the chain's head, little-endian
 *
 * The ring's descriptor table is at guest address 0.  Guest RAM is
 * RAM_SIZE bytes allocated exactly, so ASan sees any byte the walk reads
 * past it.  On every input the two walks agree: both refuse, or both take
 * the chain and give the same segments, buffer for buffer.
 */

#include "vmm/vmm.h"
#include "vmm/virtio_mmio.h"
#include "vmm/virtqueue.h"

#include <sys/ioctl.h>

#include <err.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RAM_SIZE	0x10000
#define NSEGS_MAX	256	/* past any cap the input names */

/* A bug: what broke, said, then abort. */
#define BUG(s) do {							\
	(void)dprintf(errfd, "fuzz_vq_chain: %s\n", (s));		\
	abort();							\
} while (0)

int	LLVMFuzzerInitialize(int *, char ***);
int	LLVMFuzzerTestOneInput(const uint8_t *, size_t);

static int		errfd = STDERR_FILENO;	/* stderr, kept open */
static const char	*forcebug;	/* SWM_FUZZ_BUG: BUG on each input */

/* vq_wedge's and vq_irq's, which the walk never reaches. */
void
vm_halt(struct vm *v, int why)
{
	(void)v;
	(void)why;
	BUG("the walk halted the guest");
}

int
ioctl(int fd, unsigned long req, ...)
{
	(void)fd;
	(void)req;
	BUG("the walk raised an interrupt");
}

/* A descriptor as the spec lays it out: le64 addr, le32 len, le16 x2. */
struct ref_desc {
	uint64_t	addr;
	uint32_t	len;
	uint16_t	flags;
	uint16_t	next;
};

static uint64_t
le(const uint8_t *p, int n)
{
	uint64_t	v = 0;
	int		i;

	for (i = n - 1; i >= 0; i--)
		v = v << 8 | p[i];
	return (v);
}

/* Descriptor i of the table at addr, read byte by byte from RAM. */
static int
ref_read(const uint8_t *ram, uint64_t tbl, uint32_t i, struct ref_desc *d)
{
	uint64_t	at = tbl + 16ULL * i;

	if (at > RAM_SIZE || RAM_SIZE - at < 16)
		return (-1);
	d->addr = le(ram + at, 8);
	d->len = (uint32_t)le(ram + at + 8, 4);
	d->flags = (uint16_t)le(ram + at + 12, 2);
	d->next = (uint16_t)le(ram + at + 14, 2);
	return (0);
}

/* A buffer of len bytes at addr wholly in RAM. */
static int
ref_in_ram(uint64_t addr, uint64_t len)
{
	return (len > 0 && len <= RAM_SIZE && addr <= RAM_SIZE - len);
}

/*
 * The spec's walk.  A chain is descriptors linked by NEXT through the
 * ring's table, at most the queue's size of them.  With INDIRECT taken, a
 * head flagged INDIRECT names a table instead of a buffer: len bytes of
 * whole descriptors, no more than the queue's size, its NEXT clear; the
 * chain is the table's entries from the first, linked by next inside it,
 * none of them INDIRECT.  Here a table is accepted at the head alone (the
 * design's choice), and an INDIRECT descriptor anywhere else is a lie.
 * The device's own cap, max segments, bounds the chain too.  0 and the
 * segments, or -1.
 */
static int
ref_walk(const uint8_t *ram, uint32_t num, int indirect, uint16_t head,
    uint32_t max, struct vq_seg *segs, uint32_t *n)
{
	struct ref_desc	d;
	uint64_t	tbl = 0;
	uint32_t	tn = num, count = 0, idx = head;

	if (head >= num || ref_read(ram, 0, head, &d) != 0)
		return (-1);
	if (d.flags & DESC_F_INDIRECT) {
		if (!indirect || (d.flags & DESC_F_NEXT) || d.len == 0 ||
		    d.len % 16 != 0 || d.len / 16 > num ||
		    !ref_in_ram(d.addr, d.len))
			return (-1);
		tbl = d.addr;
		tn = d.len / 16;
		idx = 0;
	}
	for (;;) {
		if (count >= num || count >= max || idx >= tn ||
		    ref_read(ram, tbl, idx, &d) != 0 ||
		    (d.flags & DESC_F_INDIRECT))
			return (-1);
		segs[count].p = NULL;
		if (d.len > 0) {
			if (!ref_in_ram(d.addr, d.len))
				return (-1);
			segs[count].p = (uint8_t *)ram + d.addr;
		}
		segs[count].len = d.len;
		segs[count].write = (d.flags & DESC_F_WRITE) != 0;
		count++;
		if ((d.flags & DESC_F_NEXT) == 0) {
			*n = count;
			return (0);
		}
		idx = d.next;
	}
}

/* stderr closed by -close_fd_mask; BUG's go to a copy made first. */
int
LLVMFuzzerInitialize(int *argc, char ***argv)
{
	(void)argc;
	(void)argv;
	if ((errfd = dup(STDERR_FILENO)) == -1)
		err(1, "dup");
	forcebug = getenv("SWM_FUZZ_BUG");
	return (0);
}

int
LLVMFuzzerTestOneInput(const uint8_t *in, size_t size)
{
	static struct vq_seg	got[NSEGS_MAX], want[NSEGS_MAX];
	struct vm		vm;
	struct vq		q;
	uint32_t		max, gn = 0, wn = 0, i;
	uint16_t		head;
	int			rg, rw;

	if (forcebug != NULL)
		BUG(forcebug);
	if (size < 4)
		return (0);
	memset(&vm, 0, sizeof(vm));
	if ((vm.ram = malloc(RAM_SIZE)) == NULL)
		err(1, "malloc");
	memset(vm.ram, 0, RAM_SIZE);
	memcpy(vm.ram, in + 4, size - 4 < RAM_SIZE ? size - 4 : RAM_SIZE);
	vm.ram_size = RAM_SIZE;
	vm.vm_fd = -1;

	memset(&q, 0, sizeof(q));
	q.num = 2U << ((in[0] >> 1) % 7);
	q.desc = 0;
	q.indirect = in[0] & 1;
	max = in[1];
	head = (uint16_t)(in[2] | in[3] << 8);

	rg = vq_chain(&vm, &q, head, got, max < NSEGS_MAX ? max : NSEGS_MAX,
	    &gn);
	rw = ref_walk(vm.ram, q.num, (int)q.indirect, head,
	    max < NSEGS_MAX ? max : NSEGS_MAX, want, &wn);
	if ((rg == 0) != (rw == 0))
		BUG(rg == 0 ? "vq_chain took a chain the spec refuses" :
		    "vq_chain refused a chain the spec takes");
	if (rg == 0) {
		if (gn != wn)
			BUG("the walks' segment counts differ");
		for (i = 0; i < gn; i++)
			if (got[i].p != want[i].p ||
			    got[i].len != want[i].len ||
			    got[i].write != want[i].write)
				BUG("a segment differs from the spec's");
	}
	free(vm.ram);
	return (0);
}
