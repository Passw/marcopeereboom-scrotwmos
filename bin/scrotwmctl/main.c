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
 * scrotwmctl — the compositor's control socket's client, and a test
 * client for the bus protocol (scrotwmctl(1)).
 *
 * Usage:
 *   scrotwmctl [-s socket_path] <command>
 *
 * Commands on the compositor's control socket, $XDG_RUNTIME_DIR/ctl
 * unless -s names another (bus_ctl.h):
 *   sessions                      each session, its kind, up or down
 *   spawn <session> [--stdin-file F] -- argv...
 *                                 run argv in the session: its stdout
 *                                 and stderr here, its status this
 *                                 program's
 *   get <job> <path>              a file the job wrote, read where it
 *                                 runs (cat there, a job of its own)
 *   ls <job> [<path>]             the same for ls -la
 *   output <job> <kind>           a job's bytes of kind, read back from
 *                                 the record: files, a shape's writes
 *   stop <id>                     stop a job
 *   waiting                       each client that waits for approval:
 *                                 its id, pid and program
 *   approve <client>              let a client that waits run jobs
 *   refuse <client>               close a client that waits
 *
 * The job record (swm-wl -j), read by its owner:
 *   record <file> [<job> <kind>]  each entry checked against its
 *                                 chain and listed; or one job's
 *                                 stdin, stdout, stderr or words
 *
 * Commands on scrotwmd's socket, BUS_SOCK_PATH unless -s:
 *   ping                          send PING, wait for PONG
 *   shutdown                      tell daemon to exit
 */

#include "lib/libbus/bus_conn.h"
#include "lib/libbus/bus_ctl.h"
#include "lib/libbus/bus_msg.h"
#include "lib/libsession/job_record.h"

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lib/libcompat/strl.h"
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>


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

/*
 * The control socket's exit for a job that never ran or whose session
 * went away: no status of its own to give.
 */
#define CTL_EXIT_NONE	125
/* A job its shape's session_timeout ended: timeout(1)'s exit. */
#define CTL_EXIT_TIMEOUT	124

/* Connect to the compositor's control socket and say hello. */
static void
ctl_connect(struct bus_conn *conn, const char *path)
{
	char	buf[BUS_CTL_PATH_MAX];
	int	fd;

	if (path == NULL) {
		if (bus_ctl_path(buf, sizeof(buf)) != 0)
			errx(1, "no XDG_RUNTIME_DIR for the control socket; "
			    "name it with -s");
		path = buf;
	}
	if ((fd = bus_ctl_connect(path)) < 0)
		err(1, "%s", path);
	bus_conn_init(conn, fd, BUS_ROLE_CTL_CLIENT);
	if (bus_conn_handshake_client(conn) != 0)
		errx(1, "%s: handshake failed", path);
}

/* The next message from the compositor, blocking; one it refuses ends. */
static void
ctl_recv(struct bus_conn *conn, struct bus_msg *msg)
{
	if (bus_conn_recv(conn, msg) != 0)
		errx(1, "the compositor hung up, or broke its stream");
}

/* A CTL_DONE said: 0 for ok, else 1 and why on stderr. */
static int
ctl_done(const struct bus_msg *msg)
{
	if (bus_msg_validate_ctl_done(&msg->u.ctl_done) != 0)
		errx(1, "a bad CTL_DONE");
	if (msg->u.ctl_done.code == BUS_CTL_OK)
		return (0);
	warnx("%s", msg->u.ctl_done.why);
	return (1);
}

static int
cmd_sessions(const char *path)
{
	static const char *const	kind[] = { "none", "container", "vm",
	    "shape" };
	struct bus_conn			conn;
	struct bus_msg			msg;

	ctl_connect(&conn, path);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_CTL_SESSIONS;
	if (bus_conn_send(&conn, &msg) != 0)
		err(1, "send CTL_SESSIONS");
	for (;;) {
		ctl_recv(&conn, &msg);
		if (msg.hdr.type == BUS_MSG_CTL_DONE)
			return (ctl_done(&msg));
		if (msg.hdr.type != BUS_MSG_CTL_SESSION ||
		    bus_msg_validate_ctl_session(&msg.u.ctl_session) != 0)
			errx(1, "a bad answer: %s",
			    bus_msg_type_name(msg.hdr.type));
		printf("%s %s %s\n", msg.u.ctl_session.name,
		    kind[msg.u.ctl_session.kind],
		    msg.u.ctl_session.up ? "up" : "down");
	}
}

static int
cmd_waiting(const char *path)
{
	struct bus_conn	conn;
	struct bus_msg	msg;

	ctl_connect(&conn, path);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_CTL_WAITS;
	if (bus_conn_send(&conn, &msg) != 0)
		err(1, "send CTL_WAITS");
	for (;;) {
		ctl_recv(&conn, &msg);
		if (msg.hdr.type == BUS_MSG_CTL_DONE)
			return (ctl_done(&msg));
		if (msg.hdr.type != BUS_MSG_CTL_WAIT ||
		    bus_msg_validate_ctl_wait(&msg.u.ctl_wait) != 0)
			errx(1, "a bad answer: %s",
			    bus_msg_type_name(msg.hdr.type));
		printf("%llu %llu %s\n", (unsigned long long)msg.u.ctl_wait.id,
		    (unsigned long long)msg.u.ctl_wait.pid, msg.u.ctl_wait.exe);
	}
}

/*
 * stop <job>, approve <client>, refuse <client>: one request of type of
 * an id, answered by CTL_DONE.
 */
static int
cmd_id(const char *path, uint64_t type, const char *what, int argc,
    char *argv[])
{
	struct bus_conn	conn;
	struct bus_msg	msg;

	if (argc != 1)
		errx(1, "need <%s>", what);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = type;
	msg.hdr.len = sizeof(msg.u.ctl_stop);
	msg.u.ctl_stop.id = parse_u64(argv[0], what);
	if (msg.u.ctl_stop.id == 0)
		errx(1, "no %s 0", what);
	ctl_connect(&conn, path);
	if (bus_conn_send(&conn, &msg) != 0)
		err(1, "send %s", bus_msg_type_name(type));
	ctl_recv(&conn, &msg);
	if (msg.hdr.type != BUS_MSG_CTL_DONE)
		errx(1, "a bad answer: %s", bus_msg_type_name(msg.hdr.type));
	return (ctl_done(&msg));
}

/* All of fd's n bytes written, or the program ends. */
static void
write_all(int fd, const uint8_t *p, size_t n)
{
	ssize_t	w;

	while (n > 0) {
		if ((w = write(fd, p, n)) < 0) {
			if (errno == EINTR)
				continue;
			err(1, "write");
		}
		p += w;
		n -= (size_t)w;
	}
}

/*
 * A job's end as this program's status: CTL_EXIT_TIMEOUT when its
 * shape's session_timeout ended it, else its own exit status, 128 and
 * its signal, or CTL_EXIT_NONE when it never ran or its session went.
 */
static int
spawn_status(const struct bus_spawn_exit *e)
{
	int	st = (int)e->status;

	if (e->flags & BUS_SPAWN_TIMEOUT) {
		warnx("job %llu: its shape's session_timeout ended it",
		    (unsigned long long)e->id);
		return (CTL_EXIT_TIMEOUT);
	}
	if (e->flags & BUS_SPAWN_REFUSED) {
		warnx("job %llu: its session refused it",
		    (unsigned long long)e->id);
		return (CTL_EXIT_NONE);
	}
	if (e->flags & BUS_SPAWN_LOST) {
		warnx("job %llu: its session went away",
		    (unsigned long long)e->id);
		return (CTL_EXIT_NONE);
	}
	if (WIFEXITED(st))
		return (WEXITSTATUS(st));
	if (WIFSIGNALED(st))
		return (128 + WTERMSIG(st));
	return (CTL_EXIT_NONE);
}

/*
 * A job of argc words of argv in session, or, session NULL, in the
 * session of job on: the words sent in CTL_ARGs, then the CTL_SPAWN;
 * once the job is given, its id on stderr,
 * its stdin from file ("-": ours) streamed to it as the compositor takes
 * it, and its stdout and stderr written to ours, until its end, whose
 * status is ours.  One poll for all of it: the socket is nonblocking, so
 * this program never waits to send while what the compositor sends
 * waits.  An interrupt ends this program, and the compositor stops the
 * job.
 */
static int
job_run(const char *path, const char *session, uint64_t on,
    const char *file, int argc, char *argv[])
{
	struct bus_conn		 conn;
	struct bus_msg		 msg;
	struct pollfd		 pfd[2];
	char			*words;
	size_t			 len = 0, off = 0, w;
	uint64_t		 id = 0;
	ssize_t			 n;
	int			 i, in = -1, rv, asked = 0;

	for (i = 0; i < argc; i++)
		if ((len += strlen(argv[i]) + 1) > BUS_SPAWN_ARGV_MAX)
			errx(1, "spawn: the words pass %d bytes; give the "
			    "rest on stdin", BUS_SPAWN_ARGV_MAX);
	if ((words = malloc(len)) == NULL)
		err(1, NULL);
	for (i = 0, w = 0; i < argc; i++) {
		memcpy(words + w, argv[i], strlen(argv[i]) + 1);
		w += strlen(argv[i]) + 1;
	}
	if (file != NULL && (in = strcmp(file, "-") == 0 ? STDIN_FILENO :
	    open(file, O_RDONLY | O_CLOEXEC)) < 0)
		err(1, "%s", file);

	ctl_connect(&conn, path);
	if (bus_conn_set_nonblock(&conn) != 0)
		err(1, "the control socket");
	for (;;) {
		/* The words, then the spawn, while the queue has room. */
		while (!asked && bus_conn_room(&conn, sizeof(msg.u.ctl_arg))) {
			memset(&msg, 0, sizeof(msg));
			if (off < len) {
				w = len - off < BUS_SPAWN_CHUNK ? len - off :
				    BUS_SPAWN_CHUNK;
				msg.hdr.type = BUS_MSG_CTL_ARG;
				msg.hdr.len = sizeof(msg.u.ctl_arg);
				msg.u.ctl_arg.n = w;
				memcpy(msg.u.ctl_arg.data, words + off, w);
				off += w;
			} else {
				msg.hdr.type = BUS_MSG_CTL_SPAWN;
				msg.hdr.len = sizeof(msg.u.ctl_spawn);
				if (session != NULL)
					memcpy(msg.u.ctl_spawn.session,
					    session, strlen(session));
				msg.u.ctl_spawn.job = on;
				msg.u.ctl_spawn.argc = (uint64_t)argc;
				msg.u.ctl_spawn.len = len;
				msg.u.ctl_spawn.in = in >= 0;
				asked = 1;
			}
			if (bus_conn_queue(&conn, &msg, -1) != 0)
				errx(1, "send %s",
				    bus_msg_type_name(msg.hdr.type));
		}

		pfd[0].fd = bus_conn_fd(&conn);
		pfd[0].events = POLLIN;
		if (bus_conn_queued(&conn) > 0)
			pfd[0].events |= POLLOUT;
		/* Stdin read once the job is given, while there is room. */
		pfd[1].fd = id != 0 && in >= 0 &&
		    bus_conn_room(&conn, sizeof(msg.u.ctl_in)) ? in : -1;
		pfd[1].events = POLLIN;
		if (poll(pfd, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			err(1, "poll");
		}
		if ((pfd[0].revents & POLLOUT) && bus_conn_flush(&conn) == -1)
			errx(1, "the compositor hung up");
		if (pfd[1].revents & (POLLIN | POLLHUP | POLLERR)) {
			memset(&msg, 0, sizeof(msg));
			msg.hdr.type = BUS_MSG_CTL_IN;
			msg.hdr.len = sizeof(msg.u.ctl_in);
			msg.u.ctl_in.id = id;
			n = read(in, msg.u.ctl_in.data, BUS_SPAWN_CHUNK);
			if (n < 0 && errno != EINTR && errno != EAGAIN)
				err(1, "%s", file);
			if (n == 0) {
				if (in != STDIN_FILENO)
					close(in);
				in = -1;
			}
			msg.u.ctl_in.n = n > 0 ? (uint64_t)n : 0;
			if (n >= 0 && bus_conn_queue(&conn, &msg, -1) != 0)
				errx(1, "send CTL_IN");
		}
		if (!(pfd[0].revents & (POLLIN | POLLHUP | POLLERR)))
			continue;
		while ((rv = bus_conn_recv_nb(&conn, &msg)) == 0) {
			if (id == 0 && msg.hdr.type == BUS_MSG_CTL_DONE)
				return (ctl_done(&msg) == 0 ? 1 :
				    CTL_EXIT_NONE);
			if (id == 0 && msg.hdr.type == BUS_MSG_CTL_JOB &&
			    bus_msg_validate_spawn_id(&msg.u.ctl_job) == 0) {
				id = msg.u.ctl_job.id;
				fprintf(stderr, "job %llu\n",
				    (unsigned long long)id);
			} else if (id != 0 && msg.hdr.type == BUS_MSG_CTL_OUT &&
			    bus_msg_validate_spawn_out(&msg.u.ctl_out) == 0 &&
			    msg.u.ctl_out.id == id)
				write_all((int)msg.u.ctl_out.fd,
				    msg.u.ctl_out.data, msg.u.ctl_out.n);
			else if (id != 0 && msg.hdr.type == BUS_MSG_CTL_EXIT &&
			    bus_msg_validate_spawn_exit(&msg.u.ctl_exit,
			    BUS_SPAWN_FLAGS) == 0 && msg.u.ctl_exit.id == id)
				return (spawn_status(&msg.u.ctl_exit));
			else
				errx(1, "a bad answer: %s",
				    bus_msg_type_name(msg.hdr.type));
		}
		if (rv == -1)
			errx(1, "the compositor hung up, or broke its stream");
	}
}

/* spawn <session> [--stdin-file F] -- argv...: job_run in session. */
static int
cmd_spawn(const char *path, int argc, char *argv[])
{
	const char	*session, *file = NULL;

	if (argc < 1)
		errx(1, "spawn: need <session> -- argv...");
	session = argv[0];
	argc--;
	argv++;
	if (argc >= 2 && strcmp(argv[0], "--stdin-file") == 0) {
		file = argv[1];
		argc -= 2;
		argv += 2;
	}
	if (argc < 2 || strcmp(argv[0], "--") != 0)
		errx(1, "spawn: need <session> [--stdin-file F] -- argv...");
	argc--;
	argv++;
	if (strlen(session) == 0 || strlen(session) >= BUS_CTL_NAME_MAX)
		errx(1, "spawn: a session name of 1 to %d bytes",
		    BUS_CTL_NAME_MAX - 1);
	return (job_run(path, session, 0, file, argc, argv));
}

/*
 * get <job> <path>, ls <job> [<path>]: what job wrote, read where it
 * runs, its shape's start too: cat or ls -la of path there, a job of its
 * own (job_run), recorded as any.
 */
static int
cmd_read(const char *path, const char *what, int argc, char *argv[])
{
	char		 cat[] = "cat", ls[] = "ls", la[] = "-la", dd[] = "--";
	char		 dot[] = ".";
	char		*get_words[] = { cat, dd, NULL, NULL };
	char		*ls_words[] = { ls, la, dd, dot, NULL };
	uint64_t	 on;

	if (strcmp(what, "ls") == 0 ? argc < 1 || argc > 2 : argc != 2)
		errx(1, "%s: need <job> %s", what,
		    strcmp(what, "ls") == 0 ? "[<path>]" : "<path>");
	if ((on = parse_u64(argv[0], "job")) == 0)
		errx(1, "%s: no job 0", what);
	if (strcmp(what, "ls") != 0) {
		get_words[2] = argv[1];
		return (job_run(path, NULL, on, NULL, 3, get_words));
	}
	if (argc == 2)
		ls_words[3] = argv[1];
	return (job_run(path, NULL, on, NULL, 4, ls_words));
}

/*
 * A record's line on stdout, each byte not printable as \ooo, so none
 * of it, a client's program path among it, is read as more lines.
 */
static void
record_print(const uint8_t *s, size_t n)
{
	size_t	i;

	for (i = 0; i < n; i++)
		if (s[i] >= 0x20 && s[i] < 0x7f && s[i] != '\\')
			putchar(s[i]);
		else
			printf("\\%03o", s[i]);
}

/*
 * The runs of the record in fp: how many open entries it has, whatever
 * else it holds.
 */
static uint64_t
record_runs(struct jrec_reader *r)
{
	struct jrec_entry	e;
	uint64_t		runs = 0;
	int			rv;

	for (;;) {
		if ((rv = jrec_read(r, &e)) == 0 ||
		    (rv < 0 && jrec_skip(r) == 0))
			break;
		if (rv == 1 && strcmp(e.kind, JREC_OPEN) == 0)
			runs++;
	}
	rewind(r->fp);
	r->seq = 0;
	r->held = 0;
	return (runs);
}

/*
 * record <file> [<job> <kind>]: each entry of the job record read and
 * checked against its chain (job_record.h).  With no job, each is
 * listed, one to a line: its run (the compositor's start it is of, from
 * 1), seq, time, job, kind and length, then the line it holds, or
 * nothing for a job's bytes.  With a job, run.job or job of the last
 * run, the bytes of its entries of kind (words, stdin, stdout, stderr),
 * whole, on stdout.  Past an entry that does not check, said, the next
 * run is read.  0 when every entry checks, else 1.
 */
static int
cmd_record(int argc, char *argv[])
{
	struct jrec_reader	 r;
	struct jrec_entry	 e;
	const char		*kind = NULL, *dot;
	char			 num[32];
	uint64_t		 run = 0, want_run = 0, want_job = 0;
	int			 rv, bad = 0;

	if (argc != 1 && argc != 3)
		errx(1, "record: need <file> [<job> <kind>]");
	if (argc == 3) {
		kind = argv[2];
		if (!jrec_kind_bytes(kind))
			errx(1, "record: %s: not words, stdin, stdout or "
			    "stderr", kind);
		if ((dot = strchr(argv[1], '.')) != NULL) {
			if ((size_t)(dot - argv[1]) >= sizeof(num))
				errx(1, "record: %s: not run.job", argv[1]);
			memcpy(num, argv[1], (size_t)(dot - argv[1]));
			num[dot - argv[1]] = '\0';
			want_run = parse_u64(num, "run");
		}
		want_job = parse_u64(dot != NULL ? dot + 1 : argv[1], "job");
		if (want_job == 0)
			errx(1, "record: no job 0");
	}
	memset(&r, 0, sizeof(r));
	if ((r.fp = fopen(argv[0], "re")) == NULL)
		err(1, "%s", argv[0]);
	if (want_job != 0 && want_run == 0)
		want_run = record_runs(&r);
	for (;;) {
		if ((rv = jrec_read(&r, &e)) == 0)
			break;
		if (rv < 0) {
			warnx("%s: %s at byte %lld, after entry %llu of run "
			    "%llu", argv[0], rv == -2 ? "the chain breaks" :
			    "a malformed entry", (long long)r.line_off,
			    (unsigned long long)r.seq, (unsigned long long)run);
			bad = 1;
			if (jrec_skip(&r) == 0)
				break;
			continue;
		}
		if (strcmp(e.kind, JREC_OPEN) == 0)
			run++;
		if (want_job == 0) {
			printf("%llu %llu %lld.%09ld %llu %s %zu",
			    (unsigned long long)run, (unsigned long long)e.seq,
			    (long long)e.when.tv_sec, e.when.tv_nsec,
			    (unsigned long long)e.job, e.kind, e.len);
			if (!jrec_kind_bytes(e.kind)) {
				putchar(' ');
				record_print(e.data, e.len);
			}
			putchar('\n');
		} else if (run == want_run && e.job == want_job &&
		    strcmp(e.kind, kind) == 0)
			write_all(STDOUT_FILENO, e.data, e.len);
	}
	jrec_reader_free(&r);
	fclose(r.fp);
	return (bad);
}

/*
 * output <job> <kind>: job's bytes of kind (words, stdin, stdout,
 * stderr, files) from this run's record, read back by the compositor
 * (CTL_READ), on stdout.  files is the tar of what a shape's start
 * wrote, packed at its job's end.
 */
static int
cmd_output(const char *path, int argc, char *argv[])
{
	struct bus_conn	conn;
	struct bus_msg	msg;
	uint64_t	job;

	if (argc != 2)
		errx(1, "output: need <job> <kind>");
	if ((job = parse_u64(argv[0], "job")) == 0)
		errx(1, "output: no job 0");
	if (!jrec_kind_bytes(argv[1]))
		errx(1, "output: %s: not words, stdin, stdout, stderr or files",
		    argv[1]);
	memset(&msg, 0, sizeof(msg));
	msg.hdr.type = BUS_MSG_CTL_READ;
	msg.hdr.len = sizeof(msg.u.ctl_read);
	msg.u.ctl_read.job = job;
	(void)strlcpy(msg.u.ctl_read.kind, argv[1],
	    sizeof(msg.u.ctl_read.kind));
	ctl_connect(&conn, path);
	if (bus_conn_send(&conn, &msg) != 0)
		err(1, "send CTL_READ");
	for (;;) {
		ctl_recv(&conn, &msg);
		if (msg.hdr.type == BUS_MSG_CTL_DONE)
			return (ctl_done(&msg));
		if (msg.hdr.type != BUS_MSG_CTL_OUT ||
		    bus_msg_validate_spawn_out(&msg.u.ctl_out) != 0 ||
		    msg.u.ctl_out.id != job)
			errx(1, "a bad answer: %s",
			    bus_msg_type_name(msg.hdr.type));
		write_all(STDOUT_FILENO, msg.u.ctl_out.data, msg.u.ctl_out.n);
	}
}

/* The usage: asked for (-h, --help, help), on stdout and 0; else 1. */
static void __attribute__((__noreturn__))
usage(int asked)
{
	fprintf(asked ? stdout : stderr,
	    "usage: scrotwmctl [-s socket] command [args...]\n"
	    "\n"
	    "the compositor's control socket:\n"
	    "  sessions\n"
	    "  spawn <session> [--stdin-file F] -- argv...\n"
	    "  get <job> <path>\n"
	    "  ls <job> [<path>]\n"
	    "  output <job> <kind>\n"
	    "  stop <id>\n"
	    "  waiting\n"
	    "  approve <client>\n"
	    "  refuse <client>\n"
	    "the job record:\n"
	    "  record <file> [<job> <kind>]\n"
	    "scrotwmd's socket:\n"
	    "  ping\n"
	    "  shutdown\n");
	exit(asked ? 0 : 1);
}

int
main(int argc, char *argv[])
{
	struct bus_conn		conn;
	const char		*sock_path = NULL;
	const char		*cmd;
	int			fd, ch, rv;

	if (argc == 2 && (strcmp(argv[1], "-h") == 0 ||
	    strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "help") == 0))
		usage(1);
	/* "+": a command's own words, and its "--", are not ours. */
	while ((ch = getopt(argc, argv, "+s:")) != -1) {
		switch (ch) {
		case 's':
			sock_path = optarg;
			break;
		default:
			usage(0);
		}
	}
	argc -= optind;
	argv += optind;

	if (argc < 1)
		usage(0);
	cmd = argv[0];
	argc--;
	argv++;

	/* The control socket's, before any test command connects. */
	if (strcmp(cmd, "sessions") == 0 && argc == 0)
		return (cmd_sessions(sock_path));
	if (strcmp(cmd, "spawn") == 0)
		return (cmd_spawn(sock_path, argc, argv));
	if (strcmp(cmd, "get") == 0 || strcmp(cmd, "ls") == 0)
		return (cmd_read(sock_path, cmd, argc, argv));
	if (strcmp(cmd, "output") == 0)
		return (cmd_output(sock_path, argc, argv));
	if (strcmp(cmd, "stop") == 0)
		return (cmd_id(sock_path, BUS_MSG_CTL_STOP, "id", argc, argv));
	if (strcmp(cmd, "waiting") == 0 && argc == 0)
		return (cmd_waiting(sock_path));
	if (strcmp(cmd, "approve") == 0)
		return (cmd_id(sock_path, BUS_MSG_CTL_APPROVE, "client", argc,
		    argv));
	if (strcmp(cmd, "record") == 0)
		return (cmd_record(argc, argv));
	if (strcmp(cmd, "refuse") == 0)
		return (cmd_id(sock_path, BUS_MSG_CTL_REFUSE, "client", argc,
		    argv));
	if (argc != 0)
		usage(0);

	fd = connect_unix(sock_path != NULL ? sock_path : BUS_SOCK_PATH);
	bus_conn_init(&conn, fd, BUS_ROLE_COMPOSITOR);

	if (bus_conn_handshake_client(&conn) != 0)
		errx(1, "handshake failed");

	rv = 1;
	if (strcmp(cmd, "ping") == 0)
		rv = cmd_ping(&conn);
	else if (strcmp(cmd, "shutdown") == 0)
		rv = cmd_shutdown(&conn);
	else
		errx(1, "unknown command: %s", cmd);

	close(fd);
	return (rv);
}
