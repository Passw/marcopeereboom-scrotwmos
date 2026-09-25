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
 * qmp -- drive a qemu guest over its QMP unix socket: press key chords, type
 * strings into the focused window, and screendump the framebuffer.  The C
 * replacement for the old qmp.py (the tree is C + POSIX sh, no Python).  The
 * QMP payloads here are trivial fixed-shape JSON, so they are printf'd rather
 * than pulled through a JSON library.
 *
 *   qmp <sock> key  <qcode> [<qcode> ...]   one chord, e.g. meta_l shift ret
 *   qmp <sock> type <text>                  type the text, then Enter
 *   qmp <sock> term                         Mod4+Shift+Return
 *   qmp <sock> shot <file.ppm>              screendump to an absolute path
 *   qmp <sock> powerdown                    the ACPI power button
 *   qmp <sock> stop | cont                  pause the guest, resume it
 *   qmp <sock> set_link <id> on|off         a NIC's link up or down (by its
 *                                           device id); an error is fatal
 */

#include <sys/socket.h>
#include <sys/un.h>

#include <ctype.h>
#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void
nap(long ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	(void)nanosleep(&ts, NULL);
}

/* Drain whatever QMP has queued; best-effort, never fatal. */
static void
drain(int fd)
{
	char	buf[65536];

	(void)recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
}

static int
qmp_connect(const char *path)
{
	struct sockaddr_un	sa;
	struct timeval		tv = { 8, 0 };
	int			fd;

	if (strlen(path) >= sizeof(sa.sun_path))
		errx(1, "socket path too long: %s", path);
	if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0)
		err(1, "socket");
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	/* length checked above; memset left the trailing NUL in place */
	memcpy(sa.sun_path, path, strlen(path));
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0)
		err(1, "connect %s", path);
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	nap(200);
	drain(fd);				/* server greeting */
	{
		const char	*m = "{\"execute\":\"qmp_capabilities\"}\n";

		if (send(fd, m, strlen(m), 0) < 0)
			err(1, "send qmp_capabilities");
	}
	nap(200);
	drain(fd);
	return (fd);
}

/* qcode -> whether it needs shift held; c is the qcode for a character. */
struct keymap {
	char		ch;
	const char     *qcode;
	int		shift;
};

static const struct keymap punct[] = {
	{ ' ', "spc", 0 }, { '-', "minus", 0 }, { '_', "minus", 1 },
	{ '.', "dot", 0 }, { '/', "slash", 0 }, { '=', "equal", 0 },
	{ '+', "equal", 1 }, { ':', "semicolon", 1 }, { ';', "semicolon", 0 },
	{ ',', "comma", 0 },
};

/* Send one chord: a JSON send-key with each qcode as a key. */
static void
send_chord(int fd, char *const *qcodes, int n)
{
	char	msg[1024];
	size_t	len = 0;
	int	i, r;

	r = snprintf(msg, sizeof(msg),
	    "{\"execute\":\"send-key\",\"arguments\":{\"keys\":[");
	if (r < 0 || (size_t)r >= sizeof(msg))
		errx(1, "message overflow");
	len = (size_t)r;
	for (i = 0; i < n; i++) {
		r = snprintf(msg + len, sizeof(msg) - len,
		    "%s{\"type\":\"qcode\",\"data\":\"%s\"}",
		    i ? "," : "", qcodes[i]);
		if (r < 0 || (size_t)r >= sizeof(msg) - len)
			errx(1, "too many keys in chord");
		len += (size_t)r;
	}
	r = snprintf(msg + len, sizeof(msg) - len, "]}}\n");
	if (r < 0 || (size_t)r >= sizeof(msg) - len)
		errx(1, "message overflow");
	len += (size_t)r;
	if (send(fd, msg, len, 0) < 0)
		err(1, "send send-key");
	nap(220);
	drain(fd);
}

static void
send_char(int fd, char c)
{
	char		q[2];
	const char     *keys[2];
	size_t		i;

	if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
		q[0] = c; q[1] = '\0';
		keys[0] = q;
		send_chord(fd, (char *const *)keys, 1);
		return;
	}
	if (c >= 'A' && c <= 'Z') {
		q[0] = (char)(c - 'A' + 'a'); q[1] = '\0';
		keys[0] = "shift"; keys[1] = q;
		send_chord(fd, (char *const *)keys, 2);
		return;
	}
	for (i = 0; i < sizeof(punct) / sizeof(punct[0]); i++) {
		if (punct[i].ch != c)
			continue;
		if (punct[i].shift) {
			keys[0] = "shift"; keys[1] = punct[i].qcode;
			send_chord(fd, (char *const *)keys, 2);
		} else {
			keys[0] = punct[i].qcode;
			send_chord(fd, (char *const *)keys, 1);
		}
		return;
	}
	fprintf(stderr, "qmp: skip 0x%02x\n", (unsigned char)c);
}

static void
do_shot(int fd, const char *path)
{
	char	msg[4096];
	int	r;

	r = snprintf(msg, sizeof(msg),
	    "{\"execute\":\"screendump\",\"arguments\":{\"filename\":\"%s\"}}\n",
	    path);
	if (r < 0 || (size_t)r >= sizeof(msg))
		errx(1, "screendump path too long");
	if (send(fd, msg, (size_t)r, 0) < 0)
		err(1, "send screendump");
	nap(1000);
	drain(fd);
}

/*
 * The id a command is sent with, so its reply is told from an event or a
 * late reply to an earlier command: QMP echoes it back.
 */
#define REPLY_ID	"swmqmp"

/* Wait for the reply to the command sent with REPLY_ID: an error is fatal. */
static void
expect_return(int fd, const char *what)
{
	char	 reply[8192], *line, *nl;
	size_t	 len = 0;
	ssize_t	 n;

	for (;;) {
		if (len == sizeof(reply) - 1)
			errx(1, "%s: reply too long", what);
		n = recv(fd, reply + len, sizeof(reply) - 1 - len, 0);
		if (n <= 0)
			errx(1, "%s: no reply", what);
		len += (size_t)n;
		reply[len] = '\0';
		/* Each whole line; a partial one waits for its end. */
		for (line = reply; (nl = strchr(line, '\n')) != NULL;
		    line = nl + 1) {
			*nl = '\0';
			if (strstr(line, "\"" REPLY_ID "\"") == NULL)
				continue;
			if (strstr(line, "\"return\"") == NULL)
				errx(1, "%s: %s", what, line);
			return;
		}
		len -= (size_t)(line - reply);
		memmove(reply, line, len + 1);
	}
}

/* A NIC's link up or down, as a cable plugged or pulled. */
static void
do_set_link(int fd, const char *id, const char *state)
{
	char		 msg[256];
	const char	*p;
	int		 r;

	if (strcmp(state, "on") != 0 && strcmp(state, "off") != 0)
		errx(2, "set_link: on or off, not %s", state);
	/* A qemu id, so the JSON needs no escaping. */
	for (p = id; *p != '\0'; p++)
		if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_' &&
		    *p != '.')
			errx(2, "set_link: not a device id: %s", id);
	r = snprintf(msg, sizeof(msg),
	    "{\"execute\":\"set_link\",\"id\":\"" REPLY_ID "\","
	    "\"arguments\":{\"name\":\"%s\",\"up\":%s}}\n",
	    id, strcmp(state, "on") == 0 ? "true" : "false");
	if (r < 0 || (size_t)r >= sizeof(msg))
		errx(1, "set_link: device id too long");
	if (send(fd, msg, (size_t)r, 0) < 0)
		err(1, "send set_link");
	expect_return(fd, "set_link");
}

int
main(int argc, char *argv[])
{
	const char     *term_keys[] = { "meta_l", "shift", "ret" };
	const char     *ret_keys[] = { "ret" };
	int		fd;

	if (argc < 3)
		errx(2, "usage: qmp <sock> "
		    "key|type|term|shot|powerdown|stop|cont|set_link [args]");
	fd = qmp_connect(argv[1]);

	if (strcmp(argv[2], "key") == 0) {
		if (argc < 4)
			errx(2, "key needs at least one qcode");
		send_chord(fd, &argv[3], argc - 3);
	} else if (strcmp(argv[2], "type") == 0) {
		const char *p;

		if (argc < 4)
			errx(2, "type needs a string");
		for (p = argv[3]; *p != '\0'; p++)
			send_char(fd, *p);
		send_chord(fd, (char *const *)ret_keys, 1);
	} else if (strcmp(argv[2], "term") == 0) {
		send_chord(fd, (char *const *)term_keys, 3);
	} else if (strcmp(argv[2], "shot") == 0) {
		if (argc < 4)
			errx(2, "shot needs a path");
		do_shot(fd, argv[3]);
	} else if (strcmp(argv[2], "set_link") == 0) {
		if (argc < 5)
			errx(2, "set_link needs a device id and on or off");
		do_set_link(fd, argv[3], argv[4]);
	} else if (strcmp(argv[2], "powerdown") == 0 ||
	    strcmp(argv[2], "stop") == 0 || strcmp(argv[2], "cont") == 0) {
		/* powerdown is the ACPI power button, as pressed on the box. */
		char	m[64];

		(void)snprintf(m, sizeof(m), "{\"execute\":\"%s\"}\n",
		    strcmp(argv[2], "powerdown") == 0 ? "system_powerdown" :
		    argv[2]);
		if (send(fd, m, strlen(m), 0) < 0)
			err(1, "send %s", argv[2]);
		nap(500);
		drain(fd);
	} else {
		errx(2, "unknown command: %s", argv[2]);
	}
	(void)close(fd);
	return (0);
}
