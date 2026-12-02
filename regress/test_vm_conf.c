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
 * test_vm_conf -- swmtool vm's readers, on vm_conf.c and vm_qmp.c alone.
 * A table of YAML in, qemu's words out (or the refusal, file:line and
 * why); the whole command line with the tool's words, a temporary VM's
 * -snapshot; the names taken; a table of QMP lines, each one's kind and
 * an error's desc; and qmp_exec against a peer on a socket pair: its
 * reply, and its one deadline against a peer that floods.
 */

#include "installer/vm.h"
#include "tally.h"

#include <sys/socket.h>
#include <sys/wait.h>

#include <err.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* A YAML, and its words joined by '|', or NULL and the refusal. */
static const struct {
	const char	*yaml;
	const char	*words;
	const char	*why;
} conf[] = {
	/* The shapes taken. */
	{ "m: 2G\n", "-m|2G", NULL },
	{ "snapshot:\n", "-snapshot", NULL },
	{ "m: 512\nsmp: 2\nno-reboot:\n", "-m|512|-smp|2|-no-reboot", NULL },
	{ "drive:\n  - file=a.img,if=virtio\n  - file=b.img,if=virtio\n",
	  "-drive|file=a.img,if=virtio|-drive|file=b.img,if=virtio", NULL },
	{ "device: [virtio-net-pci,netdev=hf0, virtio-rng-pci]\n",
	  "-device|virtio-net-pci|-device|netdev=hf0|-device|virtio-rng-pci",
	  NULL },
	{ "{m: 1G, no-reboot: }\n", "-m|1G|-no-reboot", NULL },
	{ "---\nm: 1G\n...\n", "-m|1G", NULL },
	{ "# a VM\nm: 1G   # its memory\n", "-m|1G", NULL },
	/* No YAML typing: each value as written. */
	{ "accel: no\n", "-accel|no", NULL },
	{ "hostfwd: 22:22\n", "-hostfwd|22:22", NULL },
	{ "x: 0x10\nyes: on\nnull: ~\n", "-x|0x10|-yes|on|-null|~", NULL },
	{ "m: 1e3\n", "-m|1e3", NULL },
	{ "append: 'console=ttyS0 root=/dev/vda'\n",
	  "-append|console=ttyS0 root=/dev/vda", NULL },
	{ "append: \"a \\\"b\\\"\"\n", "-append|a \"b\"", NULL },
	{ "k: ''\n", "-k|", NULL },
	{ "netdev: bridge,id=hf0,br=lan0\n", "-netdev|bridge,id=hf0,br=lan0",
	  NULL },
	{ "device: virtio-net,netdev=hf0,id=myswm\n",
	  "-device|virtio-net,netdev=hf0,id=myswm", NULL },
	{ "netdev: user,id=n10\n", NULL,
	  "f.yaml:1: netdev: ids n<digits> are the tool's NICs'" },
	{ "device: e1000,netdev=n0,mac=52:54:00:00:00:01\n", NULL,
	  "f.yaml:1: device: ids n<digits> are the tool's NICs'" },
	{ "netdev: user,id=n0x\n", "-netdev|user,id=n0x", NULL },
	{ "L: /usr/share/qemu\n", "-L|/usr/share/qemu", NULL },
	/* version: the tool's, 0 to VM_VERSION, no word of qemu's. */
	{ "version: 1\nm: 1G\n", "-m|1G", NULL },
	{ "m: 1G\nversion: 0\n", "-m|1G", NULL },
	{ "version: 2\n", NULL, "f.yaml:1: version: a newer swmtool's "
	  "format; this one reads 0 to 1" },
	{ "m: 1G\nversion: 99999999999999999999\n", NULL, "f.yaml:2: "
	  "version: a newer swmtool's format; this one reads 0 to 1" },
	{ "version: 1x\n", NULL, "f.yaml:1: version: not a number" },
	{ "version:\n", NULL, "f.yaml:1: version: not a number" },
	{ "version: [1]\n", NULL, "f.yaml:1: version: not a number" },
	/* Refused, at its line. */
	{ "", NULL, "f.yaml:1: empty" },
	{ "m\n", NULL, "f.yaml:1: not a map" },
	{ "- m\n", NULL, "f.yaml:1: not a map" },
	{ "m: 1G\nm: 2G\n", NULL, "f.yaml:2: m: twice" },
	{ "m: &a 1G\n", NULL, "f.yaml:1: an anchor" },
	{ "m: &a 1G\nn: *a\n", NULL, "f.yaml:1: an anchor" },
	{ "n: *a\n", NULL, "f.yaml:1:" },
	{ "m: !!str 1G\n", NULL, "f.yaml:1: a tag" },
	{ "m: !foo 1G\n", NULL, "f.yaml:1: a tag" },
	{ "%YAML 1.1\n---\nm: 1G\n", NULL, "f.yaml:1: a directive" },
	{ "m: 1G\n---\nn: 2\n", NULL, "f.yaml:2: a second document" },
	{ "drive:\n  file: a.img\n", NULL, "f.yaml:2: drive: map under it" },
	{ "drive:\n  - [a, b]\n", NULL, "f.yaml:2: drive: a list in its list" },
	{ "drive:\n  - {a: b}\n", NULL, "f.yaml:2: drive: a map in its list" },
	{ "drive: []\n", NULL, "f.yaml:1: drive: an empty list" },
	{ "append: |\n  a\n", NULL, "f.yaml:1: a block scalar" },
	{ "append: >\n  a\n", NULL, "f.yaml:1: a block scalar" },
	{ "'m': 1G\n", NULL, "f.yaml:1: not an option name" },
	{ "-m: 1G\n", NULL, "f.yaml:1:" },
	{ "m x: 1G\n", NULL, "f.yaml:1: not an option name" },
	{ "? [a]\n: b\n", NULL, "f.yaml:1: not an option name" },
	{ "m: 1G\nname: x\n", NULL, "f.yaml:2: name: the tool's" },
	{ "qmp: unix:/x\n", NULL, "f.yaml:1: qmp: the tool's" },
	{ "monitor: stdio\n", NULL, "f.yaml:1: monitor: the tool's" },
	{ "mon: chardev=c\n", NULL, "f.yaml:1: mon: the tool's" },
	{ "daemonize:\n", NULL, "f.yaml:1: daemonize: the tool's" },
	{ "readconfig: a.cfg\n", NULL, "f.yaml:1: readconfig: the tool's" },
	{ "sandbox: off\n", NULL, "f.yaml:1: sandbox: the tool's" },
	{ "gdb: tcp::1234\n", NULL, "f.yaml:1: gdb: the tool's" },
	{ "s:\n", NULL, "f.yaml:1: s: the tool's" },
	{ "qtest: unix:/x\n", NULL, "f.yaml:1: qtest: the tool's" },
	{ "incoming: defer\n", NULL, "f.yaml:1: incoming: the tool's" },
	{ "S:\n", NULL, "f.yaml:1: S: the tool's" },
	{ "run-with: user=root\n", NULL, "f.yaml:1: run-with: the tool's" },
	{ "serial: mon:stdio\n", NULL,
	  "f.yaml:1: serial: mon:, a monitor, the tool's" },
	{ "chardev:\n  - null,id=c\n  - 'mon:unix:/x'\n", NULL,
	  "f.yaml:3: chardev: mon:, a monitor, the tool's" },
	{ "chardev: socket,id=swmcon,path=/x\n", NULL,
	  "f.yaml:1: chardev: ids swm* are the tool's" },
	{ "device:\n  - e1000\n  - virtconsole,id=swmcon0\n", NULL,
	  "f.yaml:3: device: ids swm* are the tool's" },
	{ "append: \"a\\0b\"\n", NULL, "f.yaml:1: append: a NUL in its value" },
	{ "console: hvc0\n", NULL, "f.yaml:1: console: serial or virtio" },
	{ "console:\n", NULL, "f.yaml:1: console: serial or virtio" },
	{ "m: 1G\ndisk: 20G\n", NULL, "f.yaml:2: disk: vm create's, not a VM's" },
	{ "vars: /usr/share/x.fd\n", NULL,
	  "f.yaml:1: vars: vm create's, not a VM's" },
	{ "m: [1G\n", NULL, "f.yaml:" },
	{ "m: \"1G\n", NULL, "f.yaml:" },
	{ "\tm: 1G\n", NULL, "f.yaml:1:" },
};

/* A QMP line, its kind and an error's desc. */
static const struct {
	const char	*line;
	enum qmp_kind	 kind;
	const char	*desc;
} qmp[] = {
	{ "{\"QMP\": {\"version\": {\"qemu\": {\"micro\": 3, \"minor\": 1, "
	  "\"major\": 11}, \"package\": \"\"}, \"capabilities\": "
	  "[\"oob\"]}}\r", QMP_GREETING, "" },
	{ "{\"return\": {}}", QMP_RETURN, "" },
	{ "{\"return\": {}}\r", QMP_RETURN, "" },
	{ "  {\"return\":{\"status\":\"running\",\"running\":true}}  ",
	  QMP_RETURN, "" },
	{ "{\"error\": {\"class\": \"CommandNotFound\", \"desc\": "
	  "\"The command foo has not been found\"}}", QMP_ERROR,
	  "The command foo has not been found" },
	{ "{\"error\": {\"desc\": \"a\\tb\\u00e9\\u0041\\\"\\/\"}}",
	  QMP_ERROR, "a?b?A\"/" },
	{ "{\"error\": {\"class\": \"GenericError\"}}", QMP_ERROR, "" },
	{ "{\"timestamp\": {\"seconds\": 1700000000, \"microseconds\": "
	  "12}, \"event\": \"POWERDOWN\"}", QMP_EVENT, "" },
	{ "{\"event\": \"SHUTDOWN\", \"data\": {\"guest\": true, "
	  "\"reason\": \"guest-shutdown\"}, \"timestamp\": {\"seconds\": "
	  "-1.5e3, \"microseconds\": 0}}", QMP_EVENT, "" },
	{ "{\"return\": [1, -2.5, 3e+2, true, false, null, \"x\", [], {}]}",
	  QMP_RETURN, "" },
	/* Not QMP, or not JSON. */
	{ "", QMP_BAD, "" },
	{ "{}", QMP_BAD, "" },
	{ "[]", QMP_BAD, "" },
	{ "{\"id\": 1}", QMP_BAD, "" },
	{ "{\"return\": {}, \"error\": {\"desc\": \"x\"}}", QMP_BAD, "" },
	{ "{\"return\": {}} x", QMP_BAD, "" },
	{ "{\"return\": {}", QMP_BAD, "" },
	{ "{\"return\": {},}", QMP_BAD, "" },
	{ "{\"return\": 01}", QMP_BAD, "" },
	{ "{\"return\": 1.}", QMP_BAD, "" },
	{ "{\"return\": tru}", QMP_BAD, "" },
	{ "{\"return\": \"a\nb\"}", QMP_BAD, "" },
	{ "{\"return\": \"\\x\"}", QMP_BAD, "" },
	{ "{\"return\": \"\\u12\"}", QMP_BAD, "" },
	{ "{\"error\": \"desc\"}", QMP_BAD, "" },
	{ "{return: {}}", QMP_BAD, "" },
	{ "{\"return\": [[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[]]]]]]]]]]]]]]]]"
	  "]]]]]]]]]]]]]]]]]]]]]]]]}", QMP_BAD, "" },
};

/* a's words joined by '|' into b. */
static void
joined(const struct vm_argv *a, size_t from, char *b, size_t n)
{
	size_t	i, at = 0;

	b[0] = '\0';
	for (i = from; i < a->n && at < n; i++)
		at += (size_t)snprintf(b + at, n - at, "%s%s",
		    i > from ? "|" : "", a->v[i]);
}

/*
 * A qemu at the other end of a socket pair: say written, then, flood
 * set, flood again and again, gap us apart (0: none), until the socket
 * is gone.
 */
static pid_t
peer(int fd[2], const char *say, const char *flood, useconds_t gap)
{
	pid_t	pid;
	char	c;

	if ((pid = fork()) != 0)
		return (pid);
	(void)close(fd[0]);
	(void)signal(SIGPIPE, SIG_IGN);
	if (write(fd[1], say, strlen(say)) < 0)
		_exit(1);
	while (flood != NULL && write(fd[1], flood, strlen(flood)) >= 0)
		if (gap > 0)
			(void)usleep(gap);
	/*
	 * Up until the socket is gone, as qemu is: a peer gone first fails
	 * the command's send, and the reply is never read.
	 */
	while (read(fd[1], &c, 1) > 0)
		;
	_exit(0);
}

/* cmd run by qmp_exec against a peer: its result, its ms in *ms. */
static int
exec_against(const char *say, const char *flood, useconds_t gap,
    int64_t *ms)
{
	struct qmp	*q;
	pid_t		 pid;
	int64_t		 t0;
	int		 fd[2], rc;

	if ((q = calloc(1, sizeof(*q))) == NULL ||
	    socketpair(AF_UNIX, SOCK_STREAM, 0, fd) != 0)
		err(1, "peer");
	if ((pid = peer(fd, say, flood, gap)) < 0)
		err(1, "fork");
	(void)close(fd[1]);
	q->fd = fd[0];
	t0 = now_ms();
	rc = qmp_exec(q, "system_powerdown");
	*ms = now_ms() - t0;
	(void)close(fd[0]);
	(void)kill(pid, SIGKILL);
	(void)waitpid(pid, NULL, 0);
	free(q);
	return (rc);
}

int
main(void)
{
	struct vm_argv	a;
	static char	flood[56 * 1024 + 1];
	static const char ev[] = "{\"event\":\"X\"}\n";
	char		why[256], got[1024], desc[64], small[4];
	size_t		i;
	int64_t		ms;
	int		snap, rc;

	tally_plan((int)(sizeof(conf) / sizeof(conf[0]) +
	    sizeof(qmp) / sizeof(qmp[0])) + 19);

	for (i = 0; i < sizeof(conf) / sizeof(conf[0]); i++) {
		memset(&a, 0, sizeof(a));
		why[0] = '\0';
		rc = vm_conf_parse("f.yaml", conf[i].yaml,
		    strlen(conf[i].yaml), &a, &snap, why, sizeof(why));
		joined(&a, 0, got, sizeof(got));
		if (conf[i].words != NULL)
			tally_check(rc == 0 && strcmp(got, conf[i].words) == 0,
			    "yaml %zu: %s", i, conf[i].words);
		else
			tally_check(rc == -1 && strncmp(why, conf[i].why,
			    strlen(conf[i].why)) == 0, "yaml %zu refused: %s "
			    "(said: %s)", i, conf[i].why, why);
		vm_argv_free(&a);
	}

	/* A NUL byte in the YAML itself is no YAML. */
	memset(&a, 0, sizeof(a));
	tally_check(vm_conf_parse("f.yaml", "m: 1\0G\n", 7, &a, &snap, why,
	    sizeof(why)) == -1 && strncmp(why, "f.yaml:", 7) == 0,
	    "a NUL in the file refused (%s)", why);
	vm_argv_free(&a);

	/* snapshot said: the VM is a temporary one. */
	memset(&a, 0, sizeof(a));
	tally_check(vm_conf_parse("f.yaml", "m: 1G\nsnapshot:\n", 16, &a,
	    &snap, why, sizeof(why)) == 0 && snap == 1, "snapshot: temporary");
	vm_argv_free(&a);

	/* The whole command line: the tool's words, then the YAML's. */
	memset(&a, 0, sizeof(a));
	rc = vm_argv_make("qemu-system-x86_64", "web", 0, "f.yaml", "m: 1G\n",
	    6, &a, &snap, why, sizeof(why));
	joined(&a, 0, got, sizeof(got));
	tally_check(rc == 0 && snap == 0 && a.v[a.n] == NULL &&
	    strcmp(got, "qemu-system-x86_64|-name|"
	    "web,process=vm-web,debug-threads=on|"
	    "-sandbox|on,obsolete=deny,elevateprivileges=deny,spawn=deny,"
	    "resourcecontrol=deny|"
	    "-qmp|unix:/run/vm/web/qmp,server=on,wait=off|"
	    "-chardev|socket,id=swmcon,path=/run/vm/web/console,server=on,"
	    "wait=off|-device|virtio-serial,id=swmconbus|"
	    "-device|virtconsole,chardev=swmcon,id=swmcon0,bus=swmconbus.0|"
	    "-m|1G") == 0, "argv: name, sandbox, QMP, console, then the YAML's");
	vm_argv_free(&a);

	/* console: serial, a serial port on the socket; virtio, the default. */
	memset(&a, 0, sizeof(a));
	rc = vm_argv_make("q", "web", 0, "f.yaml", "console: serial\nm: 1G\n",
	    22, &a, &snap, why, sizeof(why));
	joined(&a, 0, got, sizeof(got));
	tally_check(rc == 0 && strcmp(got, "q|-name|"
	    "web,process=vm-web,debug-threads=on|"
	    "-sandbox|on,obsolete=deny,elevateprivileges=deny,spawn=deny,"
	    "resourcecontrol=deny|"
	    "-qmp|unix:/run/vm/web/qmp,server=on,wait=off|"
	    "-chardev|socket,id=swmcon,path=/run/vm/web/console,server=on,"
	    "wait=off|-serial|chardev:swmcon|-m|1G") == 0,
	    "console: serial, COM1 on the console's socket (%s)", got);
	vm_argv_free(&a);
	memset(&a, 0, sizeof(a));
	rc = vm_argv_make("q", "web", 0, "f.yaml", "console: virtio\nm: 1G\n",
	    22, &a, &snap, why, sizeof(why));
	joined(&a, 0, got, sizeof(got));
	tally_check(rc == 0 && strstr(got, "|-device|virtconsole,chardev="
	    "swmcon,id=swmcon0,bus=swmconbus.0|-m|1G") != NULL &&
	    strstr(got, "|-serial|") == NULL, "console: virtio, the "
	    "virtconsole; no word of qemu's");
	vm_argv_free(&a);

	/* --temp: -snapshot, last; the YAML's own not said twice. */
	memset(&a, 0, sizeof(a));
	rc = vm_argv_make("q", "web", 1, "f.yaml", "m: 1G\n", 6, &a, &snap,
	    why, sizeof(why));
	tally_check(rc == 0 && strcmp(a.v[a.n - 1], "-snapshot") == 0 &&
	    strcmp(a.v[a.n - 2], "1G") == 0, "--temp: -snapshot added, last");
	vm_argv_free(&a);
	memset(&a, 0, sizeof(a));
	rc = vm_argv_make("q", "web", 1, "f.yaml", "snapshot:\nm: 1G\n", 16,
	    &a, &snap, why, sizeof(why));
	joined(&a, 13, got, sizeof(got));
	tally_check(rc == 0 && snap == 1 && strcmp(got, "-snapshot|-m|1G") ==
	    0, "--temp with the YAML's snapshot: one -snapshot (%s)", got);
	vm_argv_free(&a);

	/* update is the tool's: no word of qemu's. */
	memset(&a, 0, sizeof(a));
	rc = vm_conf_parse("f.yaml", "update: boot\nm: 1G\n", 19, &a, &snap,
	    why, sizeof(why));
	joined(&a, 0, got, sizeof(got));
	tally_check(rc == 0 && strcmp(got, "-m|1G") == 0,
	    "update: no word of qemu's (%s)", got);
	vm_argv_free(&a);

	/*
	 * Fragments merged: a later one's key replaces its values, a new key
	 * last; written out and read back, each value as it was.
	 */
	{
		static const char	f1[] = "m: 1G\ndevice: [a, b]\nno-reboot:\n"
		    "k: ''\n";
		static const char	f2[] = "m: 4G\ndevice: c\n"
		    "append: 'console=ttyS0 root=\"/dev/vda\"'\nx: 'y:'\n";
		struct vm_map		m = { NULL, 0 };
		char			*y;

		rc = vm_map_merge(&m, "f1", f1, sizeof(f1) - 1, VM_VERSION, why,
		    sizeof(why)) | vm_map_merge(&m, "f2", f2, sizeof(f2) - 1,
		    VM_VERSION, why, sizeof(why)) | vm_map_add(&m, "device", "d,mac=1") |
		    vm_map_add(&m, "drive", "file=/v/a.qcow2,if=virtio");
		vm_map_del(&m, "k");
		y = vm_map_yaml(&m, "# head\n");
		memset(&a, 0, sizeof(a));
		if (rc == 0 && y != NULL)
			rc = vm_conf_parse("y", y, strlen(y), &a, &snap, why,
			    sizeof(why));
		joined(&a, 0, got, sizeof(got));
		tally_check(rc == 0 && y != NULL && strcmp(got, "-m|4G|-device|"
		    "c|-device|d,mac=1|-no-reboot|-append|console=ttyS0 root=\"/dev/vda\""
		    "|-x|y:|-drive|file=/v/a.qcow2,if=virtio") == 0 &&
		    strncmp(y, "# head\nm: 4G\ndevice:\n  - c\n  - d,mac=1\nno-reboot:\n",
		    49) == 0, "map: merged, written, read back (%s)", got);
		vm_argv_free(&a);
		free(y);
		vm_map_free(&m);
	}

	/* A bad YAML: no command line. */
	memset(&a, 0, sizeof(a));
	tally_check(vm_argv_make("q", "web", 0, "/v/web.yaml", "name: x\n", 8,
	    &a, &snap, why, sizeof(why)) == -1 &&
	    strcmp(why, "/v/web.yaml:1: name: the tool's") == 0,
	    "argv: a refused YAML said, file:line");
	vm_argv_free(&a);

	/* Names: a path's word, -name's, a socket's. */
	tally_check(vm_name_ok("web") && vm_name_ok("dirty-1") &&
	    vm_name_ok("A_b") && vm_name_ok("0123456789abcdef0123456789abcdef"),
	    "names taken");
	tally_check(!vm_name_ok("") && !vm_name_ok("-x") && !vm_name_ok("_x") &&
	    !vm_name_ok("a.b") && !vm_name_ok("a/b") && !vm_name_ok("..") &&
	    !vm_name_ok("a,b") && !vm_name_ok("a b") &&
	    !vm_name_ok("0123456789abcdef0123456789abcdefX"),
	    "names refused: empty, a leading - or _, . / , space, over 32");

	for (i = 0; i < sizeof(qmp) / sizeof(qmp[0]); i++) {
		memset(desc, 'z', sizeof(desc));
		tally_check(qmp_msg(qmp[i].line, strlen(qmp[i].line), desc,
		    sizeof(desc)) == qmp[i].kind && strcmp(desc, qmp[i].desc) ==
		    0, "qmp %zu: kind %d, desc '%s'", i, (int)qmp[i].kind,
		    qmp[i].desc);
	}

	/* A desc longer than its room: cut, NUL ended. */
	tally_check(qmp_msg(qmp[4].line, strlen(qmp[4].line), small,
	    sizeof(small)) == QMP_ERROR && strcmp(small, "The") == 0,
	    "qmp: a long desc cut to its room");

	/*
	 * qmp_exec's wait, one deadline in all: events skipped to the
	 * reply; a qemu sending events, or a line a byte at a time, without
	 * end let go at VM_QMP_REPLY_MS as one that says nothing is; one
	 * that waits forever is ended by the alarm, a failure.
	 */
	(void)alarm(60);
	tally_check(exec_against("{\"event\": \"X\"}\n{\"event\": \"Y\"}\n"
	    "{\"return\": {}}\n", NULL, 0, &ms) == 0,
	    "qmp_exec: events, then its return");
	tally_check(exec_against("{\"error\": {\"desc\": \"no\"}}\n", NULL, 0,
	    &ms) == -1, "qmp_exec: its error");
	/* Its qemu gone before the command: a -1, this process alive. */
	{
		struct qmp	*g;
		int		 gfd[2];

		if ((g = calloc(1, sizeof(*g))) == NULL ||
		    socketpair(AF_UNIX, SOCK_STREAM, 0, gfd) != 0)
			err(1, "gone");
		(void)close(gfd[1]);
		g->fd = gfd[0];
		tally_check(qmp_exec(g, "system_powerdown") == -1,
		    "qmp_exec: a qemu gone before the command: -1, no SIGPIPE");
		(void)close(gfd[0]);
		free(g);
	}
	rc = exec_against("", "{\"event\": \"X\"}\n", 10000, &ms);
	tally_check(rc == -1 &&
	    ms >= VM_QMP_REPLY_MS - 100 && ms < VM_QMP_REPLY_MS + 2000,
	    "qmp_exec: events without end, let go at its deadline (%lld ms)",
	    (long long)ms);
	rc = exec_against("{\"ret", "x", 10000, &ms);
	tally_check(rc == -1 &&
	    ms >= VM_QMP_REPLY_MS - 100 && ms < VM_QMP_REPLY_MS + 2000,
	    "qmp_exec: a line without end, let go at its deadline (%lld ms)",
	    (long long)ms);
	/* A flood with no gap, 56 KiB of events a write: lines always in. */
	for (i = 0; i + sizeof(ev) <= sizeof(flood); i += sizeof(ev) - 1)
		memcpy(flood + i, ev, sizeof(ev) - 1);
	flood[i] = '\0';
	rc = exec_against("", flood, 0, &ms);
	tally_check(rc == -1 &&
	    ms >= VM_QMP_REPLY_MS - 100 && ms < VM_QMP_REPLY_MS + 2000,
	    "qmp_exec: events with no gap, let go at its deadline (%lld ms)",
	    (long long)ms);

	return (tally_done());
}
