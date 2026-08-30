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
 * scrotwmctl — test client for the bus protocol.
 *
 * Connects to scrotwmd, performs the handshake, and sends commands.
 *
 * Usage:
 *   scrotwmctl [-s socket_path] <command> [args...]
 *
 * Commands:
 *   ping                          send PING, wait for PONG
 *   shutdown                      tell daemon to exit
 *   surface_create <id> <w> <h>   create a surface
 *   surface_damage <id> <x> <y> <w> <h>
 *   surface_resize <id> <w> <h>
 *   surface_destroy <id>
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_msg.h"

#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/strl.h"
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

#define DEFAULT_SOCK_PATH	"/tmp/scrotwmd.sock"

static int
connect_unix(const char *path)
{
	struct sockaddr_un	sun;
	int			fd;

	if (strlen(path) >= sizeof(sun.sun_path))
		errx(1, "socket path too long: %s", path);

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		err(1, "socket");

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	strlcpy(sun.sun_path, path, sizeof(sun.sun_path));

	if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0)
		err(1, "connect: %s", path);

	return (fd);
}

static uint64_t
parse_u64(const char *s, const char *name)
{
	char			*end;
	unsigned long long	 v;

	if (*s == '-')
		errx(1, "invalid %s: %s", name, s);
	errno = 0;
	v = strtoull(s, &end, 0);
	if (*s == '\0' || *end != '\0')
		errx(1, "invalid %s: %s", name, s);
	if (errno == ERANGE)
		errx(1, "%s out of range: %s", name, s);
	return ((uint64_t)v);
}

static int
cmd_ping(struct bus_conn *conn)
{
	if (bus_conn_ping(conn) != 0)
		errx(1, "ping failed");
	printf("PONG\n");
	return (0);
}

static int
cmd_shutdown(struct bus_conn *conn)
{
	struct bus_msg	msg;

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SHUTDOWN;
	msg.hdr.len = 0;

	if (bus_conn_send(conn, &msg) != 0)
		errx(1, "send SHUTDOWN failed");
	printf("SHUTDOWN sent\n");
	return (0);
}

static int
cmd_surface_create(struct bus_conn *conn, int argc, char *argv[])
{
	struct bus_msg	msg;

	if (argc < 3)
		errx(1, "surface_create: need <id> <width> <height>");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_CREATE;
	msg.hdr.len = sizeof(msg.u.surface_create);
	msg.u.surface_create.surface_id = parse_u64(argv[0], "id");
	msg.u.surface_create.width = parse_u64(argv[1], "width");
	msg.u.surface_create.height = parse_u64(argv[2], "height");
	msg.u.surface_create.format = BUS_FMT_ARGB8888;

	if (bus_conn_send(conn, &msg) != 0)
		errx(1, "send SURFACE_CREATE failed");
	printf("SURFACE_CREATE id=%llu %llux%llu\n",
	    (unsigned long long)msg.u.surface_create.surface_id,
	    (unsigned long long)msg.u.surface_create.width,
	    (unsigned long long)msg.u.surface_create.height);
	return (0);
}

static int
cmd_surface_damage(struct bus_conn *conn, int argc, char *argv[])
{
	struct bus_msg	msg;

	if (argc < 5)
		errx(1, "surface_damage: need <id> <x> <y> <w> <h>");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_DAMAGE;
	msg.hdr.len = sizeof(msg.u.surface_damage);
	msg.u.surface_damage.surface_id = parse_u64(argv[0], "id");
	msg.u.surface_damage.x = parse_u64(argv[1], "x");
	msg.u.surface_damage.y = parse_u64(argv[2], "y");
	msg.u.surface_damage.w = parse_u64(argv[3], "w");
	msg.u.surface_damage.h = parse_u64(argv[4], "h");

	if (bus_conn_send(conn, &msg) != 0)
		errx(1, "send SURFACE_DAMAGE failed");
	printf("SURFACE_DAMAGE id=%llu %llu,%llu %llux%llu\n",
	    (unsigned long long)msg.u.surface_damage.surface_id,
	    (unsigned long long)msg.u.surface_damage.x,
	    (unsigned long long)msg.u.surface_damage.y,
	    (unsigned long long)msg.u.surface_damage.w,
	    (unsigned long long)msg.u.surface_damage.h);
	return (0);
}

static int
cmd_surface_resize(struct bus_conn *conn, int argc, char *argv[])
{
	struct bus_msg	msg;

	if (argc < 3)
		errx(1, "surface_resize: need <id> <width> <height>");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_RESIZE;
	msg.hdr.len = sizeof(msg.u.surface_resize);
	msg.u.surface_resize.surface_id = parse_u64(argv[0], "id");
	msg.u.surface_resize.width = parse_u64(argv[1], "width");
	msg.u.surface_resize.height = parse_u64(argv[2], "height");

	if (bus_conn_send(conn, &msg) != 0)
		errx(1, "send SURFACE_RESIZE failed");
	printf("SURFACE_RESIZE id=%llu %llux%llu\n",
	    (unsigned long long)msg.u.surface_resize.surface_id,
	    (unsigned long long)msg.u.surface_resize.width,
	    (unsigned long long)msg.u.surface_resize.height);
	return (0);
}

static int
cmd_surface_destroy(struct bus_conn *conn, int argc, char *argv[])
{
	struct bus_msg	msg;

	if (argc < 1)
		errx(1, "surface_destroy: need <id>");

	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_SURFACE_DESTROY;
	msg.hdr.len = sizeof(msg.u.surface_destroy);
	msg.u.surface_destroy.surface_id = parse_u64(argv[0], "id");

	if (bus_conn_send(conn, &msg) != 0)
		errx(1, "send SURFACE_DESTROY failed");
	printf("SURFACE_DESTROY id=%llu\n",
	    (unsigned long long)msg.u.surface_destroy.surface_id);
	return (0);
}

static void __attribute__((__noreturn__))
usage(void)
{
	fprintf(stderr,
	    "usage: scrotwmctl [-s socket] command [args...]\n"
	    "\n"
	    "commands:\n"
	    "  ping\n"
	    "  shutdown\n"
	    "  surface_create <id> <w> <h>\n"
	    "  surface_damage  <id> <x> <y> <w> <h>\n"
	    "  surface_resize  <id> <w> <h>\n"
	    "  surface_destroy <id>\n");
	exit(1);
}

int
main(int argc, char *argv[])
{
	struct bus_conn		conn;
	const char		*sock_path = DEFAULT_SOCK_PATH;
	const char		*cmd;
	int			fd, ch, rv;

	while ((ch = getopt(argc, argv, "s:")) != -1) {
		switch (ch) {
		case 's':
			sock_path = optarg;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;

	if (argc < 1)
		usage();

	cmd = argv[0];
	argc--;
	argv++;

	fd = connect_unix(sock_path);
	bus_conn_init(&conn, fd, BUS_ROLE_COMPOSITOR);

	if (bus_conn_handshake_client(&conn) != 0)
		errx(1, "handshake failed");

	rv = 1;
	if (strcmp(cmd, "ping") == 0)
		rv = cmd_ping(&conn);
	else if (strcmp(cmd, "shutdown") == 0)
		rv = cmd_shutdown(&conn);
	else if (strcmp(cmd, "surface_create") == 0)
		rv = cmd_surface_create(&conn, argc, argv);
	else if (strcmp(cmd, "surface_damage") == 0)
		rv = cmd_surface_damage(&conn, argc, argv);
	else if (strcmp(cmd, "surface_resize") == 0)
		rv = cmd_surface_resize(&conn, argc, argv);
	else if (strcmp(cmd, "surface_destroy") == 0)
		rv = cmd_surface_destroy(&conn, argc, argv);
	else
		errx(1, "unknown command: %s", cmd);

	close(fd);
	return (rv);
}
