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
 * test_guest_fb -- which card0 takes PID 1's frames (ggpu_fb_card, which
 * fb_open asks; doc/design-vfio-copyout.md, rule 5, "Tests"), on a
 * fake DRM: libdrm's drmGetVersion and the scanout's probe (gkms_probe)
 * are this test's.  A card that is not virtio_gpu, with a connected
 * connector or none, is closed and the window mapped, with its line and
 * not the no-scanout one, and its probe never asked; virtio_gpu with a
 * scanout is kept; virtio_gpu with none is closed with that line; a
 * card whose version cannot be read is not kept; a long driver name is
 * cut, never past the line.
 */

#include "bin/scrotwmd/guest.h"		/* guest_say */
#include "bin/scrotwmd/guest_gpu.h"
#include "bin/scrotwmd/guest_kms.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <xf86drm.h>

static int	failures, tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else								\
		fprintf(stderr, "  PASS: %s\n", (name));		\
} while (0)

#define FAKE_CARD	42

/* The fake card0: its driver (NULL: no version) and its scanout. */
static struct {
	const char	*name;
	int		 connected;
	int		 probes;
	int		 frees;
} card;

static drmVersion	version;

drmVersionPtr
drmGetVersion(int fd)
{
	if (fd != FAKE_CARD || card.name == NULL) {
		errno = EINVAL;
		return (NULL);
	}
	memset(&version, 0, sizeof(version));
	version.name = (char *)(uintptr_t)card.name;
	version.name_len = (int)strlen(card.name);
	return (&version);
}

void
drmFreeVersion(drmVersionPtr v)
{
	(void)v;
	card.frees++;
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	(void)fd;
	(void)request;
	(void)arg;
	errno = EINVAL;
	return (-1);
}

/* A connected connector, as gkms_probe finds one (guest_kms.c). */
int
gkms_probe(int fd)
{
	card.probes++;
	if (fd != FAKE_CARD || !card.connected) {
		errno = ENODEV;
		return (-1);
	}
	return (0);
}

void
guest_say(const char *s)
{
	(void)s;
}

/* ggpu_fb_card on the fake card: its answer, its line into line. */
static int
ask(const char *name, int connected, char *line, size_t len)
{
	memset(&card, 0, sizeof(card));
	card.name = name;
	card.connected = connected;
	return (ggpu_fb_card(FAKE_CARD, line, len));
}

int
main(void)
{
	char	line[GGPU_LINE], small[24];
	char	longname[] = "a-very-long-driver-name-past-thirty-two-bytes";

	fprintf(stderr, "=== guest fb ===\n");
	CHECK(ask("nvidia-drm", 1, line, sizeof(line)) == 0 &&
	    strcmp(line, "pixel window: card0 is nvidia-drm, not a frame "
	    "device") == 0 && card.probes == 0 && card.frees == 1,
	    "a real GPU's card0 with a connected connector: closed, the "
	    "window mapped, its line, no probe");
	CHECK(ask("i915", 0, line, sizeof(line)) == 0 &&
	    strcmp(line, "pixel window: card0 is i915, not a frame device") ==
	    0 && strstr(line, "no scanout") == NULL,
	    "not virtio_gpu with no connector: the same, not the no-scanout "
	    "line");
	CHECK(ask("virtio_gpu", 1, line, sizeof(line)) == 1 &&
	    line[0] == '\0' && card.probes == 1,
	    "virtio_gpu with a scanout: the card kept");
	CHECK(ask("virtio_gpu", 0, line, sizeof(line)) == 0 &&
	    strcmp(line, "GPU device has no scanout, the window used") == 0,
	    "virtio_gpu with no scanout: closed, the window used");
	CHECK(ask(NULL, 1, line, sizeof(line)) == 0 &&
	    strcmp(line, "pixel window: card0 is unknown, not a frame "
	    "device") == 0 && card.probes == 0,
	    "a card whose version is not read: not kept");
	CHECK(ask(longname, 1, line, sizeof(line)) == 0 &&
	    strlen(line) < sizeof(line) &&
	    strstr(line, "past-thirty-two-bytes") == NULL,
	    "a long driver name cut, never past the line");
	CHECK(ask("i915", 1, small, sizeof(small)) == 0 &&
	    strlen(small) == sizeof(small) - 1,
	    "a short line buffer: cut, ended");
	fprintf(stderr, "%d/%d passed\n", tests - failures, tests);
	return (failures != 0);
}
