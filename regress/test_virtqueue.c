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
 * test_virtqueue -- vmm/virtqueue.c's out-of-order answers: vq_take
 * consumes a chain at the head of the avail ring and vq_put answers any
 * head taken, in any order.  A head put twice or never taken publishes
 * nothing; a ring that names a head the queue holds lies; a queue
 * larger than VQ_TAKE_MAX takes nothing.  vq_peek and vq_used, in
 * order, as every other device answers, are unchanged.
 */

#include "vmm/vmm.h"
#include "vmm/virtqueue.h"

#include <err.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

#define RAM_SIZE	(1 << 20)
#define DESC_GPA	0x1000
#define AVAIL_GPA	0x8000
#define USED_GPA	0x10000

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

static struct vm	vm;
static uint16_t		avail_idx;

int	vmm_halt;

void
vm_halt(struct vm *v, int why)
{
	(void)v;
	vmm_halt = why;
}

int
ioctl(int fd, unsigned long req, ...)
{
	(void)fd;
	(void)req;
	return (0);
}

/* The driver offers head h. */
static void
offer(struct vq *q, uint16_t h)
{
	uint16_t	*ring;

	ring = (uint16_t *)(vm.ram + AVAIL_GPA + VRING_AVAIL_RING(avail_idx %
	    q->num));
	*ring = h;
	avail_idx++;
	*(uint16_t *)(vm.ram + AVAIL_GPA + VRING_AVAIL_IDX) = avail_idx;
}

static uint16_t
used_idx(void)
{
	return (*(uint16_t *)(vm.ram + USED_GPA + VRING_USED_IDX));
}

/* The used element at i: its head and len. */
static void
used_at(struct vq *q, uint16_t i, uint32_t *id, uint32_t *len)
{
	const uint8_t	*e = vm.ram + USED_GPA + VRING_USED_ELEM(i % q->num);

	memcpy(id, e, 4);
	memcpy(len, e + 4, 4);
}

static void
reset(struct vq *q, uint32_t num)
{
	memset(vm.ram, 0, RAM_SIZE);
	memset(q, 0, sizeof(*q));
	q->num = num;
	q->ready = 1;
	q->desc = DESC_GPA;
	q->avail = AVAIL_GPA;
	q->used = USED_GPA;
	avail_idx = 0;
}

int
main(void)
{
	struct vq	q;
	uint32_t	id, len;
	uint16_t	h[4], x;
	int		r1, r2, r3, r4;

	printf("=== test_virtqueue ===\n");
	if ((vm.ram = calloc(1, RAM_SIZE)) == NULL)
		err(1, "calloc");
	vm.ram_size = RAM_SIZE;

	/* Three chains taken, answered 2, 0, 1. */
	reset(&q, 8);
	offer(&q, 5);
	offer(&q, 2);
	offer(&q, 7);
	r1 = vq_take(&vm, &q, &h[0]);
	r2 = vq_take(&vm, &q, &h[1]);
	r3 = vq_take(&vm, &q, &h[2]);
	r4 = vq_take(&vm, &q, &h[3]);
	CHECK(r1 == 1 && r2 == 1 && r3 == 1 && r4 == 0 && h[0] == 5 &&
	    h[1] == 2 && h[2] == 7 && q.last_avail == 3,
	    "take: three heads in ring order, then nothing");
	CHECK(used_idx() == 0, "take publishes nothing");
	r1 = vq_put(&vm, &q, 7, 70);
	r2 = vq_put(&vm, &q, 5, 50);
	r3 = vq_put(&vm, &q, 2, 20);
	CHECK(r1 == 1 && r2 == 1 && r3 == 1 && used_idx() == 3,
	    "put: three answers out of order, each published");
	used_at(&q, 0, &id, &len);
	r1 = id == 7 && len == 70;
	used_at(&q, 1, &id, &len);
	r1 = r1 && id == 5 && len == 50;
	used_at(&q, 2, &id, &len);
	CHECK(r1 && id == 2 && len == 20,
	    "the used ring in answer order: 7, 5, 2 with their lengths");
	CHECK(vq_put(&vm, &q, 7, 1) == -1 && used_idx() == 3,
	    "a head put twice: refused, nothing published");
	CHECK(vq_put(&vm, &q, 3, 1) == -1 && vq_put(&vm, &q, 9, 1) == -1 &&
	    used_idx() == 3,
	    "a head never taken, or past the queue: refused, nothing published");

	/* A ring that names a head the queue holds lies. */
	reset(&q, 8);
	offer(&q, 4);
	offer(&q, 4);
	r1 = vq_take(&vm, &q, &x);
	CHECK(r1 == 1 && vq_take(&vm, &q, &x) == -1 && q.last_avail == 1,
	    "a head offered again while held: the ring lies, nothing taken");
	CHECK(vq_put(&vm, &q, 4, 0) == 1 && vq_take(&vm, &q, &x) == 1 &&
	    x == 4, "once put, the same head may be offered and taken again");

	/* A full ring: every head held, then all answered. */
	reset(&q, 4);
	for (x = 0; x < 4; x++)
		offer(&q, (uint16_t)(3 - x));
	for (r1 = 1, x = 0; x < 4; x++)
		r1 = r1 && vq_take(&vm, &q, &h[x]) == 1;
	CHECK(r1 && vq_take(&vm, &q, &x) == 0,
	    "a full ring: four heads held, nothing more to take");
	for (r1 = 1, x = 0; x < 4; x++)
		r1 = r1 && vq_put(&vm, &q, x, x) == 1;
	CHECK(r1 && used_idx() == 4, "a full ring answered in another order");

	/* Larger than VQ_TAKE_MAX: nothing taken. */
	reset(&q, 512);
	offer(&q, 1);
	CHECK(vq_take(&vm, &q, &x) == -1 && q.last_avail == 0,
	    "a queue larger than VQ_TAKE_MAX takes nothing");

	/* In order, as every other device: unchanged. */
	reset(&q, 8);
	offer(&q, 6);
	r1 = vq_peek(&vm, &q, &x);
	r2 = vq_used(&vm, &q, x, 60);
	used_at(&q, 0, &id, &len);
	CHECK(r1 == 1 && x == 6 && r2 == 1 && used_idx() == 1 &&
	    q.last_avail == 1 && id == 6 && len == 60,
	    "peek and used: in order, as before");

	/* The driver's NO_INTERRUPT: answered, no interrupt owed. */
	reset(&q, 8);
	*(uint16_t *)(vm.ram + AVAIL_GPA + VRING_AVAIL_FLAGS) =
	    AVAIL_F_NO_INTERRUPT;
	offer(&q, 1);
	(void)vq_take(&vm, &q, &x);
	CHECK(vq_put(&vm, &q, 1, 0) == 0 && used_idx() == 1,
	    "put under NO_INTERRUPT: published, 0, no interrupt owed");

	printf("\n--- %d/%d passed ---\n", tests_passed, tests_run);
	return (tests_passed != tests_run);
}
