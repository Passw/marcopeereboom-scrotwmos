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
 * wl_f6.c -- F6's sessions' images (wl_panel.c): what is read
 * from a block device's stat and how an image's row says it.
 */

#include "bin/swm-wl/wl_f6.h"
#include "bin/swm-wl/wl_f11.h"		/* panel_gib */

#include <limits.h>
#include <stdio.h>

/*
 * A block device's stat at path (fields 3 and 7, 512-byte sectors): its
 * reads and writes since *rd and *wr, dt ms ago, in KiB a second into
 * kib (F2_NONE when not known), and *rd and *wr the counts now.
 */
void
f6_io(const char *path, long long *rd, long long *wr, uint64_t dt,
    int kib[2])
{
	FILE		*f;
	long long	 now[2] = { F2_NONE, F2_NONE }, was[2], v;
	int		 j;

	if ((f = fopen(path, "re")) != NULL) {
		if (fscanf(f, "%*s %*s %lld %*s %*s %*s %lld", &now[0],
		    &now[1]) != 2)
			now[0] = now[1] = F2_NONE;
		(void)fclose(f);
	}
	was[0] = *rd;
	was[1] = *wr;
	for (j = 0; j < 2; j++) {
		kib[j] = F2_NONE;
		if (now[j] == F2_NONE || was[j] == F2_NONE ||
		    now[j] < was[j] || dt == 0)
			continue;
		v = (now[j] - was[j]) * 1000 / 2 / (long long)dt;
		kib[j] = v > INT_MAX ? INT_MAX : (int)v;
	}
	*rd = now[0];
	*wr = now[1];
}

/* 512-byte sectors as KiB, MiB, GiB or TiB, or "-". */
const char *
f6_bytes(char *buf, size_t len, long long sectors)
{
	static const char *const	 unit[] = { "KiB", "MiB", "GiB",
					    "TiB" };
	long long			 kib, d = 1;
	int				 u = 0;

	if (sectors < 0)
		return ("-");
	kib = sectors / 2;
	while (u < 3 && kib >= d * 1024) {
		d *= 1024;
		u++;
	}
	if (u == 0)
		(void)snprintf(buf, len, "%lld KiB", kib);
	else
		(void)snprintf(buf, len, "%lld.%lld %s", kib / d,
		    kib % d * 10 / d, unit[u]);
	return (buf);
}

/* KiB a second as words, or "-". */
const char *
f6_rate(char *buf, size_t len, int kib)
{
	if (kib == F2_NONE)
		return ("-");
	if (kib < 1024)
		(void)snprintf(buf, len, "%d KiB/s", kib);
	else if (kib < 1024 * 1024)
		(void)snprintf(buf, len, "%d.%d MiB/s", kib / 1024,
		    kib % 1024 * 10 / 1024);
	else
		(void)snprintf(buf, len, "%d.%d GiB/s", kib / (1024 * 1024),
		    kib % (1024 * 1024) * 10 / (1024 * 1024));
	return (buf);
}

#define F6_IMG_ROW	"  %-12.12s %-9s %-5s %10s %11s %11s %10s %10s"

void
f6_img_head(char *raw, size_t len)
{
	(void)snprintf(raw, len, F6_IMG_ROW, "session", "kind", "image",
	    "du", "read/s", "write/s", "read", "written");
}

void
f6_img_line(char *raw, size_t len, const struct f6_img *im)
{
	char	a[32], b[32], c[32], d[32], e[32];

	(void)snprintf(raw, len, F6_IMG_ROW, im->session,
	    im->kind == HELPER_DISK_VM ? "vm" :
	    im->kind == HELPER_DISK_CONTAINER ? "container" : "daemon",
	    im->which == F6_IMG_ROOT ? "root" :
	    im->which == F6_IMG_DISK ? "disk" :
	    im->which == F6_IMG_HOME ? "home" : "-",
	    panel_gib(a, sizeof(a), im->mib),
	    f6_rate(b, sizeof(b), im->kib[0]),
	    f6_rate(c, sizeof(c), im->kib[1]),
	    f6_bytes(d, sizeof(d), im->rd),
	    f6_bytes(e, sizeof(e), im->wr));
}
