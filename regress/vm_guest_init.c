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
 * (system_powerdown) powers it off, said first.  The line "burst" comes
 * back as BURST_LINES lines, "burst end" last, then a power off: the
 * console closed on bytes not read yet.  With dhcp on the kernel's
 * command line it takes a lease on its NIC and says it (test_vm_boot's
 * lan0 leg).  Static: the archive has no libc.
 */

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <linux/input.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define BUTTONS	4

/*
 * 144 KB: past what a pipe, a pty and the relay's buffer hold (about
 * 80 KB), not past those and qemu's console socket (about 180 KB).
 */
#define BURST_LINES	6000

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

/* n bytes of b on con, all of them, or a power off. */
static void
put_all(int con, const char *b, size_t n)
{
	ssize_t	w;

	for (; n > 0; b += w, n -= (size_t)w)
		if ((w = write(con, b, n)) <= 0)
			off();
}

/*
 * BURST_LINES lines on con, "burst end", a second for qemu, power off.
 * Written a buffer at a time: qemu's console drops what its socket does
 * not take, and a line a write fills that socket with small buffers.
 */
static void
burst(int con)
{
	char	b[4096], l[32];
	size_t	n = 0;
	int	i, k;

	for (i = 0; i <= BURST_LINES; i++) {
		if (i < BURST_LINES)
			k = snprintf(l, sizeof(l), "burst %04d 0123456789a\r\n",
			    i);
		else
			k = snprintf(l, sizeof(l), "burst end\r\n");
		if (n + (size_t)k > sizeof(b)) {
			put_all(con, b, n);
			n = 0;
		}
		memcpy(b + n, l, (size_t)k);
		n += (size_t)k;
	}
	put_all(con, b, n);
	sleep(1);
	off();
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

/* Does the kernel's command line have word? */
static int
cmdline_has(const char *word)
{
	char	b[1024], *t, *save;
	size_t	n;
	FILE	*f;

	if ((f = fopen("/proc/cmdline", "r")) == NULL)
		return (0);
	n = fread(b, 1, sizeof(b) - 1, f);
	(void)fclose(f);
	b[n] = '\0';
	for (t = strtok_r(b, " \n", &save); t != NULL;
	    t = strtok_r(NULL, " \n", &save))
		if (strcmp(t, word) == 0)
			return (1);
	return (0);
}

/* The first NIC but lo, 10 s at most, up: its name, its MAC.  0, or -1. */
static int
nic_up(char *ifn, unsigned char *mac)
{
	struct if_nameindex	*ni, *p;
	struct ifreq		 ifr;
	int			 i, s, found = 0;

	for (i = 0; i < 100 && !found; i++) {
		if ((ni = if_nameindex()) != NULL) {
			for (p = ni; p->if_index != 0 && !found; p++)
				if (strcmp(p->if_name, "lo") != 0) {
					(void)snprintf(ifn, IFNAMSIZ, "%s",
					    p->if_name);
					found = 1;
				}
			if_freenameindex(ni);
		}
		if (!found)
			usleep(100000);
	}
	if (!found || (s = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
		return (-1);
	memset(&ifr, 0, sizeof(ifr));
	(void)snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifn);
	if (ioctl(s, SIOCGIFHWADDR, &ifr) != 0) {
		(void)close(s);
		return (-1);
	}
	memcpy(mac, ifr.ifr_hwaddr.sa_data, 6);
	if (ioctl(s, SIOCGIFFLAGS, &ifr) != 0) {
		(void)close(s);
		return (-1);
	}
	ifr.ifr_flags |= IFF_UP;
	i = ioctl(s, SIOCSIFFLAGS, &ifr);
	(void)close(s);
	return (i == 0 ? 0 : -1);
}

/* A DHCP DISCOVER (1) or REQUEST (3, of yi from sid) into p: 300 bytes. */
static void
dhcp_msg(unsigned char *p, int type, uint32_t xid, const unsigned char *mac,
    uint32_t yi, uint32_t sid)
{
	unsigned char	*o;

	memset(p, 0, 300);
	p[0] = 1;			/* BOOTREQUEST */
	p[1] = 1;			/* Ethernet */
	p[2] = 6;
	memcpy(p + 4, &xid, 4);
	p[10] = 0x80;			/* broadcast: no address to unicast */
	memcpy(p + 28, mac, 6);
	p[236] = 99;
	p[237] = 130;
	p[238] = 83;
	p[239] = 99;
	o = p + 240;
	*o++ = 53;
	*o++ = 1;
	*o++ = (unsigned char)type;
	if (type == 3) {
		*o++ = 50;
		*o++ = 4;
		memcpy(o, &yi, 4);
		o += 4;
		*o++ = 54;
		*o++ = 4;
		memcpy(o, &sid, 4);
		o += 4;
	}
	*o = 255;
}

/* A reply to xid of type want, 1 s at most: its yiaddr, its server. */
static int
dhcp_wait(int s, uint32_t xid, int want, uint32_t *yi, uint32_t *sid)
{
	struct pollfd	pfd = { s, POLLIN, 0 };
	unsigned char	p[1500];
	ssize_t		n;
	size_t		i;
	int		type;

	while (poll(&pfd, 1, 1000) > 0) {
		if ((n = recv(s, p, sizeof(p), 0)) < 244 || p[0] != 2 ||
		    memcmp(p + 4, &xid, 4) != 0 || p[236] != 99 ||
		    p[237] != 130 || p[238] != 83 || p[239] != 99)
			continue;
		type = 0;
		*sid = 0;
		for (i = 240; i < (size_t)n && p[i] != 255; ) {
			if (p[i] == 0) {
				i++;
				continue;
			}
			if (i + 1 >= (size_t)n || i + 2 + p[i + 1] > (size_t)n)
				break;
			if (p[i] == 53 && p[i + 1] == 1)
				type = p[i + 2];
			if (p[i] == 54 && p[i + 1] == 4)
				memcpy(sid, p + i + 2, 4);
			i += 2 + p[i + 1];
		}
		if (type == want) {
			memcpy(yi, p + 16, 4);
			return (0);
		}
	}
	return (-1);
}

/*
 * The kernel's command line says dhcp: a lease on the first NIC,
 * DISCOVER and REQUEST broadcast, said on the serial port.
 */
static void
dhcp(void)
{
	struct sockaddr_in	sa;
	struct in_addr		a;
	unsigned char		mac[6], p[300];
	char			ifn[IFNAMSIZ];
	uint32_t		xid, yi, sid;
	int			s, one = 1, i;

	if (nic_up(ifn, mac) != 0) {
		say("no NIC\n");
		return;
	}
	if ((s = socket(AF_INET, SOCK_DGRAM, 0)) < 0 ||
	    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0 ||
	    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one)) != 0 ||
	    setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, ifn, strlen(ifn)) != 0) {
		say("%s: socket: %s\n", ifn, strerror(errno));
		return;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(68);
	if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		say("%s: bind: %s\n", ifn, strerror(errno));
		return;
	}
	sa.sin_port = htons(67);
	sa.sin_addr.s_addr = htonl(INADDR_BROADCAST);
	xid = (uint32_t)getpid() ^ (uint32_t)time(NULL) ^ mac[5];
	for (i = 0; i < 30; i++) {
		dhcp_msg(p, 1, xid, mac, 0, 0);
		if (sendto(s, p, sizeof(p), 0, (struct sockaddr *)&sa,
		    sizeof(sa)) < 0 || dhcp_wait(s, xid, 2, &yi, &sid) != 0)
			continue;
		dhcp_msg(p, 3, xid, mac, yi, sid);
		if (sendto(s, p, sizeof(p), 0, (struct sockaddr *)&sa,
		    sizeof(sa)) < 0 || dhcp_wait(s, xid, 5, &yi, &sid) != 0)
			continue;
		a.s_addr = yi;
		say("lease %s on %s\n", inet_ntoa(a), ifn);
		(void)close(s);
		return;
	}
	say("no lease on %s\n", ifn);
	(void)close(s);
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
	(void)mkdir("/proc", 0755);
	(void)mount("proc", "/proc", "proc", 0, NULL);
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
	if (cmdline_has("dhcp") && fork() == 0) {
		dhcp();
		_exit(0);
	}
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
			if (strcmp(line, "burst") == 0)
				burst(con);
			(void)dprintf(con, "echo %s boots=%d\r\n", line, boots);
		}
	}
}
