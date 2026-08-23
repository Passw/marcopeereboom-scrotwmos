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
 * ppm_region: verify a rectangular region of a PPM screenshot has
 * rendered content.  Exits 0 when the non-black share of the region
 * is within [minpct, maxpct] (default 50..100), 1 when outside,
 * 2 on error.
 *
 * The band matters for terminal text on a black background: a prompt
 * line lights 1-30% of its region, so [1, 30] rejects both an
 * undrawn window (0%) and whatever solid content occupied the region
 * before the terminal mapped (100%).  Solid windows use the default.
 *
 * Used by test_compositor_e2e.sh to check what the compositor
 * actually renders — log-based checks cannot catch a black screen.
 *
 * usage: ppm_region file.ppm x0 y0 x1 y1 [minpct [maxpct]]
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

int
main(int argc, char *argv[])
{
	FILE		*f;
	char		 magic[8];
	uint8_t		*rgb;
	long		 nonblack, total;
	double		 minpct, maxpct, pct;
	int		 w, h, maxval, x0, y0, x1, y1, x, y;

	if (argc < 6 || argc > 8) {
		fprintf(stderr,
		    "usage: %s file.ppm x0 y0 x1 y1 [minpct [maxpct]]\n",
		    argv[0]);
		return (2);
	}
	minpct = (argc >= 7) ? atof(argv[6]) : 50.0;
	maxpct = (argc == 8) ? atof(argv[7]) : 100.0;
	if (minpct <= 0.0 || minpct > 100.0 || maxpct < minpct ||
	    maxpct > 100.0) {
		fprintf(stderr, "invalid minpct/maxpct\n");
		return (2);
	}

	f = fopen(argv[1], "rb");
	if (f == NULL) {
		perror(argv[1]);
		return (2);
	}
	if (fscanf(f, "%7s %d %d %d", magic, &w, &h, &maxval) != 4 ||
	    magic[0] != 'P' || magic[1] != '6' || w <= 0 || h <= 0) {
		fprintf(stderr, "%s: not a P6 ppm\n", argv[1]);
		fclose(f);
		return (2);
	}
	(void)fgetc(f);

	rgb = malloc((size_t)w * h * 3);
	if (rgb == NULL ||
	    fread(rgb, 3, (size_t)w * h, f) != (size_t)w * h) {
		fprintf(stderr, "%s: short read\n", argv[1]);
		fclose(f);
		return (2);
	}
	fclose(f);

	x0 = atoi(argv[2]);
	y0 = atoi(argv[3]);
	x1 = atoi(argv[4]);
	y1 = atoi(argv[5]);
	if (x0 < 0)
		x0 = 0;
	if (y0 < 0)
		y0 = 0;
	if (x1 > w)
		x1 = w;
	if (y1 > h)
		y1 = h;
	if (x0 >= x1 || y0 >= y1) {
		fprintf(stderr, "empty region for %dx%d image\n", w, h);
		free(rgb);
		return (2);
	}

	nonblack = 0;
	total = 0;
	for (y = y0; y < y1; y++) {
		for (x = x0; x < x1; x++) {
			const uint8_t	*p = rgb + ((size_t)y * w + x) * 3;

			total++;
			if (p[0] > 8 || p[1] > 8 || p[2] > 8)
				nonblack++;
		}
	}

	printf("%dx%d region (%d,%d)-(%d,%d): %ld/%ld non-black (%.1f%%)\n",
	    w, h, x0, y0, x1, y1, nonblack, total,
	    100.0 * nonblack / total);

	/* Sample pixels down the region's center line. */
	x = x0 + (x1 - x0) / 2;
	for (y = y0; y < y1; y += (y1 - y0) / 4 + 1) {
		const uint8_t	*p = rgb + ((size_t)y * w + x) * 3;

		printf("  px(%d,%d) = %02x%02x%02x\n", x, y, p[0], p[1], p[2]);
	}

	free(rgb);
	pct = 100.0 * nonblack / total;
	return (pct >= minpct && pct <= maxpct ? 0 : 1);
}
