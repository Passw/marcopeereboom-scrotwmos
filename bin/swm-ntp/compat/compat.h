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
 * compat.h -- what OpenBSD's ntpd and imsg (VENDOR, byte-identical to
 * the upstream revision VENDOR/CREDITS names) expect of their libc and
 * <sys/...> that Linux does not have; force-included into every
 * vendored file (-include).  compat.c holds the functions.  Ours, not
 * OpenBSD's.
 */

#ifndef SWM_NTP_COMPAT_H
#define SWM_NTP_COMPAT_H

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <netinet/in.h>

#include <grp.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define __dead		__attribute__((__noreturn__))
#define __packed	__attribute__((__packed__))
#define INFTIM		(-1)
/* Linux's sockaddr has no length: the family says it. */
#define SA_LEN(sa)	((sa)->sa_family == AF_INET6 ?			\
			    sizeof(struct sockaddr_in6) :		\
			    sizeof(struct sockaddr_in))
/* No DNSSEC checking-disabled bit to ask for: every server is numeric. */
#define RES_USE_CD	0

#ifndef timespecsub
#define timespecsub(tsp, usp, vsp) do {					\
	(vsp)->tv_sec = (tsp)->tv_sec - (usp)->tv_sec;			\
	(vsp)->tv_nsec = (tsp)->tv_nsec - (usp)->tv_nsec;		\
	if ((vsp)->tv_nsec < 0) {					\
		(vsp)->tv_sec--;					\
		(vsp)->tv_nsec += 1000000000L;				\
	}								\
} while (0)
#endif

int	getexecpath(char *, size_t);
void	setproctitle(const char *, ...);
void	freezero(void *, size_t);
int	adjfreq(const int64_t *, int64_t *);
int	pledge(const char *, const char *);
int	unveil(const char *, const char *);

#endif
