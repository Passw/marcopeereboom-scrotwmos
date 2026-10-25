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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "regress/netplace.h"

#include <sys/ioctl.h>
#include <sys/wait.h>

#include <linux/if_tun.h>
#include <net/if.h>

#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The export's file system: its root, and n and s, each world-writable. */
#define EXPORT_PROTO	"/\n0 0\nd--777 0 0\nn d--777 0 0\n$\n" \
			"s d--777 0 0\n$\n$\n"
#define EXPORT_SIZE	(4096LL * 1024 * 1024)

static int
run(const char *const argv[])
{
	pid_t	pid;
	int	st, fd;

	if ((pid = fork()) == 0) {
		if ((fd = open("/dev/null", O_WRONLY)) >= 0) {
			(void)dup2(fd, 1);
			(void)dup2(fd, 2);
		}
		execvp(argv[0], (char *const *)(uintptr_t)argv);
		_exit(127);
	}
	if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return (-1);
	return (WEXITSTATUS(st));
}

/* A bridge, the server's tap and two VMs'. */
static int
net_up(void)
{
	static const char *const	taps[] = { "tap0", NETPLACE_TAP1,
					    NETPLACE_TAP2 };
	size_t				i;

	if (unshare(CLONE_NEWNET) != 0 ||
	    run((const char *[]){ "ip", "link", "set", "lo", "up", NULL }) !=
	    0 || run((const char *[]){ "ip", "link", "add", "br0", "type",
	    "bridge", NULL }) != 0 || run((const char *[]){ "ip", "addr",
	    "add", "100.127.250.1/24", "dev", "br0", NULL }) != 0 ||
	    run((const char *[]){ "ip", "link", "set", "br0", "up", NULL }) !=
	    0)
		return (-1);
	for (i = 0; i < sizeof(taps) / sizeof(taps[0]); i++)
		if (run((const char *[]){ "ip", "tuntap", "add", taps[i],
		    "mode", "tap", NULL }) != 0 || run((const char *[]){ "ip",
		    "link", "set", taps[i], "master", "br0", "up", NULL }) != 0)
			return (-1);
	return (0);
}

int
netplace_up(struct netplace *np, const char *dir, const char *tree)
{
	char	base[2 * PATH_MAX], proto[2 * PATH_MAX];
	int	fd;

	np->pid = -1;
	(void)snprintf(np->img, sizeof(np->img), "%s/server.qcow2", dir);
	(void)snprintf(np->log, sizeof(np->log), "%s/server.log", dir);
	(void)snprintf(np->exp, sizeof(np->exp), "%s/export.img", dir);
	(void)snprintf(base, sizeof(base),
	    "%s/build/regress/netplace/base.qcow2", tree);
	(void)snprintf(proto, sizeof(proto), "%s/export.proto", dir);
	if (access(base, R_OK) != 0)
		return (1);
	if ((fd = open(proto, O_CREAT | O_TRUNC | O_WRONLY, 0644)) < 0 ||
	    write(fd, EXPORT_PROTO, strlen(EXPORT_PROTO)) !=
	    (ssize_t)strlen(EXPORT_PROTO) || close(fd) != 0 ||
	    (fd = open(np->exp, O_CREAT | O_TRUNC | O_RDWR, 0600)) < 0 ||
	    ftruncate(fd, EXPORT_SIZE) != 0 || close(fd) != 0 ||
	    run((const char *[]){ "mkfs.xfs", "-q", "-f", "-m", "reflink=1",
	    "-p", proto, np->exp, NULL }) != 0 || run((const char *[]){
	    "qemu-img", "create", "-q", "-f", "qcow2", "-b", base, "-F",
	    "qcow2", np->img, NULL }) != 0 || net_up() != 0) {
		(void)unlink(proto);
		return (-1);
	}
	(void)unlink(proto);
	return (netplace_start(np));
}

int
netplace_start(struct netplace *np)
{
	char	drv[3 * PATH_MAX], exp[3 * PATH_MAX], line[512];
	FILE	*f;
	int	i, up = 0;

	(void)unlink(np->log);
	(void)snprintf(drv, sizeof(drv), "file=%s,if=virtio,format=qcow2",
	    np->img);
	(void)snprintf(exp, sizeof(exp), "file=%s,if=virtio,format=raw",
	    np->exp);
	if ((np->pid = fork()) == 0) {
		char	ser[3 * PATH_MAX];
		int	fd;

		(void)snprintf(ser, sizeof(ser), "file:%s", np->log);
		if ((fd = open("/dev/null", O_RDWR)) >= 0) {
			(void)dup2(fd, 0);
			(void)dup2(fd, 1);
			(void)dup2(fd, 2);
		}
		execlp("qemu-system-x86_64", "qemu-system-x86_64", "-machine",
		    "accel=kvm", "-cpu", "host", "-m", "768", "-display",
		    "none", "-monitor", "none", "-serial", ser, "-drive", drv,
		    "-drive", exp, "-netdev",
		    "tap,id=n0,ifname=tap0,script=no,downscript=no",
		    "-device", "virtio-net-pci,netdev=n0", (char *)NULL);
		_exit(127);
	}
	if (np->pid < 0)
		return (-1);
	for (i = 0; i < 1200 && !up; i++) {
		(void)usleep(100000);
		if ((f = fopen(np->log, "r")) == NULL)
			continue;
		while (!up && fgets(line, sizeof(line), f) != NULL)
			up = strstr(line, "netplace: up") != NULL;
		(void)fclose(f);
	}
	return (up ? 0 : -1);
}

void
netplace_stop(struct netplace *np, int hard)
{
	int	st;

	if (np->pid <= 0)
		return;
	(void)kill(np->pid, hard ? SIGKILL : SIGTERM);
	(void)waitpid(np->pid, &st, 0);
	np->pid = -1;
}

int
netplace_tap(const char *name)
{
	struct ifreq	ifr;
	int		fd;

	if ((fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC)) < 0)
		return (-1);
	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
	(void)snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", name);
	if (ioctl(fd, TUNSETIFF, &ifr) != 0) {
		(void)close(fd);
		return (-1);
	}
	return (fd);
}
