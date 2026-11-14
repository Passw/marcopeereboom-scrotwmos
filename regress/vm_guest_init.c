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
 * vm_guest_init -- /init of test_vm_boot.sh's guest, the host's kernel
 * booted by swmtool vm's qemu.  It loads the modules /modules.list
 * names (the host's, unpacked), counts its boot in the disk's first
 * sector ("boots N"), and says "vm_guest_init: ready" on the kernel's
 * log (the serial port); then each line the console (hvc0) sends it
 * comes back as "echo <line> boots=N", and the ACPI power button
 * (system_powerdown) powers it off, said first.  Static: the archive has
 * no libc.
 */

#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <linux/input.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define BUTTONS	4

static void __attribute__((format(printf, 1, 2)))
say(const char *fmt, ...)
{
	char	b[256];
	va_list	ap;
	int	fd, n;

	n = snprintf(b, sizeof(b), "vm_guest_init: ");
	va_start(ap, fmt);
	n += vsnprintf(b + n, sizeof(b) - (size_t)n, fmt, ap);
	va_end(ap);
	if ((fd = open("/dev/kmsg", O_WRONLY)) >= 0) {
		(void)write(fd, b, strlen(b));
		(void)close(fd);
	}
}

static void
off(void)
{
	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}

static void
modules(void)
{
	char	line[512];
	FILE	*f;
	int	fd;

	if ((f = fopen("/modules.list", "r")) == NULL)
		return;
	while (fgets(line, sizeof(line), f) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		if ((fd = open(line, O_RDONLY | O_CLOEXEC)) < 0) {
			say("%s: %s\n", line, strerror(errno));
			continue;
		}
		if (syscall(SYS_finit_module, fd, "", 0) != 0 &&
		    errno != EEXIST)
			say("%s: %s\n", line, strerror(errno));
		(void)close(fd);
	}
	(void)fclose(f);
}

/* path, opened once it is there, 10 s at most.  fd, or -1. */
static int
wait_open(const char *path, int flags)
{
	int	i, fd;

	for (i = 0; i < 100; i++) {
		if ((fd = open(path, flags)) >= 0)
			return (fd);
		usleep(100000);
	}
	say("no %s\n", path);
	return (-1);
}

/* The disk's boot count, one more, written back.  The count, or -1. */
static int
count(void)
{
	char	s[512];
	int	fd, n = 0;

	if ((fd = wait_open("/dev/vda", O_RDWR)) < 0)
		return (-1);
	if (pread(fd, s, sizeof(s), 0) != (ssize_t)sizeof(s)) {
		(void)close(fd);
		return (-1);
	}
	if (strncmp(s, "boots ", 6) == 0)
		n = atoi(s + 6);
	memset(s, 0, sizeof(s));
	(void)snprintf(s, sizeof(s), "boots %d\n", ++n);
	if (pwrite(fd, s, sizeof(s), 0) != (ssize_t)sizeof(s) ||
	    fsync(fd) != 0)
		n = -1;
	(void)close(fd);
	return (n);
}

/* The power buttons' event devices, into fds; how many. */
static int
buttons(int *fds)
{
	struct dirent	*d;
	DIR		*dir;
	char		 p[300], name[64];
	int		 n = 0, fd;

	if ((dir = opendir("/dev/input")) == NULL)
		return (0);
	while (n < BUTTONS && (d = readdir(dir)) != NULL) {
		if (strncmp(d->d_name, "event", 5) != 0)
			continue;
		(void)snprintf(p, sizeof(p), "/dev/input/%s", d->d_name);
		if ((fd = open(p, O_RDONLY | O_CLOEXEC)) < 0)
			continue;
		memset(name, 0, sizeof(name));
		if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 &&
		    strcmp(name, "Power Button") == 0)
			fds[n++] = fd;
		else
			(void)close(fd);
	}
	(void)closedir(dir);
	return (n);
}

int
main(void)
{
	struct pollfd		pfd[1 + BUTTONS];
	struct input_event	ev;
	struct termios		t;
	char			line[256], b[256];
	size_t			have = 0;
	ssize_t			r;
	int			boots, con, fds[BUTTONS], nb, i, k;

	(void)mkdir("/dev", 0755);
	(void)mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	modules();
	if ((boots = count()) < 0 ||
	    (con = wait_open("/dev/hvc0", O_RDWR | O_NOCTTY)) < 0)
		off();
	if (tcgetattr(con, &t) == 0) {
		cfmakeraw(&t);
		(void)tcsetattr(con, TCSANOW, &t);
	}
	for (i = 0; i < 50 && (nb = buttons(fds)) == 0; i++)
		usleep(100000);
	say("ready, boots %d, %d power button\n", boots, nb);
	pfd[0].fd = con;
	pfd[0].events = POLLIN;
	for (i = 0; i < nb; i++) {
		pfd[1 + i].fd = fds[i];
		pfd[1 + i].events = POLLIN;
	}
	for (;;) {
		if (poll(pfd, (nfds_t)(1 + nb), -1) < 0)
			continue;
		for (i = 0; i < nb; i++)
			if ((pfd[1 + i].revents & POLLIN) &&
			    read(fds[i], &ev, sizeof(ev)) == sizeof(ev) &&
			    ev.type == EV_KEY && ev.code == KEY_POWER &&
			    ev.value == 1) {
				say("power button\n");
				off();
			}
		if (!(pfd[0].revents & POLLIN))
			continue;
		if ((r = read(con, b, sizeof(b))) <= 0)
			continue;
		for (k = 0; k < r; k++) {
			if (b[k] != '\n' && b[k] != '\r') {
				if (have < sizeof(line) - 1)
					line[have++] = b[k];
				continue;
			}
			if (have == 0)
				continue;
			line[have] = '\0';
			have = 0;
			(void)dprintf(con, "echo %s boots=%d\r\n", line, boots);
		}
	}
}
