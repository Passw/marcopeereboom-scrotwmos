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
 * Two vcpus at one device at once, for
 * the device tests that play the driver: each of two threads reads
 * InterruptStatus and acks it, reads the status, puts the test's one
 * valid chain on the avail ring -- under a driver lock, as a guest's
 * driver holds its own -- and notifies outside it, many times over.  The
 * device's mutex orders them: every chain posted is served.  Built by
 * check-tsan (clang's ThreadSanitizer), an access outside that mutex, on
 * the registers or down the request path, is a race reported, which a
 * plain build cannot see.
 *
 * The test defines, before including this: reg_read and reg_write, and
 *   static void	two_vcpus_post(void);	the chain on the avail ring
 *   static void	two_vcpus_notify(void);	its QueueNotify
 *   static uint16_t	two_vcpus_used(void);	the used index
 */

#include <pthread.h>

#define TWO_VCPUS_N	2000

static pthread_mutex_t	two_vcpus_driver = PTHREAD_MUTEX_INITIALIZER;

static void *
two_vcpus_one(void *arg)
{
	int	i;

	(void)arg;
	for (i = 0; i < TWO_VCPUS_N; i++) {
		reg_write(R_INT_ACK, reg_read(R_INT_STATUS));
		(void)reg_read(R_STATUS);
		(void)pthread_mutex_lock(&two_vcpus_driver);
		two_vcpus_post();
		(void)pthread_mutex_unlock(&two_vcpus_driver);
		two_vcpus_notify();
	}
	return (NULL);
}

/* 1 when both ran and every chain they posted was served. */
static int
two_vcpus(void)
{
	pthread_t	t[2];
	uint16_t	before;
	int		i, n = 0;

	before = two_vcpus_used();
	for (i = 0; i < 2; i++)
		if (pthread_create(&t[i], NULL, two_vcpus_one, NULL) == 0)
			n++;
	for (i = 0; i < n; i++)
		(void)pthread_join(t[i], NULL);
	return (n == 2 &&
	    (uint16_t)(two_vcpus_used() - before) == 2 * TWO_VCPUS_N);
}
