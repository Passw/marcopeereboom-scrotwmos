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
 * guest_gpu -- a VM's GPU device, its path and its render node
 * (guest_gpu.h).
 *
 * The guest's kernel makes the render node root's, 0600: virtio_gpu
 * names no mode for it, and devtmpfs's default is that.  The compositor
 * and the browsers run as the session's user, so PID 1 gives it to that
 * user before the root's first code runs, the D-Bus daemon as guest
 * root.  0600 keeps it from every uid but the user's and root, the
 * daemon's own once it drops to it too; guest root runs the root's
 * code and reaches any node, and the VM is the boundary for that
 * (session_dbus_system_start).  It holds the node by an O_PATH
 * descriptor and changes the node through it: a name the root's tree
 * could swap between a look and a change is never the one changed.
 */

#include "bin/scrotwmd/guest_gpu.h"
#include "bin/scrotwmd/guest.h"
#include "bin/scrotwmd/guest_kms.h"

#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>
#include <virtgpu_drm.h>

#define GGPU_DRM_MAJOR		226	/* include/uapi/linux/major.h */

const char	*swm_loader_driver;

int
ggpu_path(int drm, char *line, size_t len)
{
	struct drm_virtgpu_getparam	 gp;
	drmVersionPtr			 v;
	uint64_t			 mask;
	int				 virtio;

	if (len > 0)
		line[0] = '\0';
	swm_loader_driver = NULL;
	if ((v = drmGetVersion(drm)) == NULL)
		return (GGPU_GPU);
	virtio = v->name != NULL && strcmp(v->name, "virtio_gpu") == 0;
	drmFreeVersion(v);
	if (!virtio)
		return (GGPU_GPU);
	/*
	 * The kernel writes an int of the 64 bits (virtgpu_ioctl.c:132), so
	 * the rest is ours to zero, as Mesa does (vdrm_virtgpu.c:355-362).
	 */
	mask = 0;
	memset(&gp, 0, sizeof(gp));
	gp.param = VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs;
	gp.value = (uintptr_t)&mask;
	if (drmIoctl(drm, DRM_IOCTL_VIRTGPU_GETPARAM, &gp) != 0) {
		(void)snprintf(line, len, "gpu: no 3D (capsets: errno %d)",
		    errno);
		return (GGPU_NO3D);
	}
	if (mask == 1ULL << VIRTGPU_DRM_CAPSET_DRM) {
		(void)snprintf(line, len, "gpu: native context");
		return (GGPU_NCTX);
	}
	if (mask == 1ULL << VIRTGPU_DRM_CAPSET_VENUS) {
		/*
		 * EGL's device platform names the kernel's driver, and never
		 * tries zink after it (doc/design-vm-guest-gpu.md).
		 */
		swm_loader_driver = "zink";
		(void)snprintf(line, len, "gpu: venus");
		return (GGPU_VENUS);
	}
	(void)snprintf(line, len, "gpu: no 3D (capsets 0x%llx)",
	    (unsigned long long)mask);
	return (GGPU_NO3D);
}

int
ggpu_render(int dri)
{
	char	name[sizeof(GGPU_RENDER) + 8];
	int	fd, i;

	if (dri < 0)
		return (-1);
	for (i = GGPU_RENDER_MIN; i < GGPU_RENDER_MAX; i++) {
		(void)snprintf(name, sizeof(name), GGPU_RENDER "%d", i);
		fd = openat(dri, name, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
		if (fd != -1)
			return (fd);
	}
	return (-1);
}

/* One line for name: why it was left alone, or that it was given. */
static void
node_say(const char *name, const char *what, int e)
{
	char	line[2 * GGPU_LINE];

	if (e != 0)
		(void)snprintf(line, sizeof(line), "gpu: %.32s %s: errno %d\n",
		    name, what, e);
	else
		(void)snprintf(line, sizeof(line), "gpu: %.32s %s\n", name,
		    what);
	guest_say(line);
}

/*
 * Each name in dri that starts with prefix and is a character device of
 * DRM's major and a minor lo to hi - 1, given to uid and gid, 0600;
 * kind names the nodes in what it says (ggpu_nodes, ggpu_cards).
 */
static int
give_nodes(int dri, int sys, const char *prefix, unsigned int lo,
    unsigned int hi, const char *kind, uint32_t uid, uint32_t gid)
{
	struct dirent	*e;
	struct stat	 st;
	DIR		*d;
	char		 to[GGPU_LINE], no[GGPU_LINE];
	unsigned int	 mn;
	int		 dfd, fd, n = 0, err;

	if ((dfd = openat(dri, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) ==
	    -1 || (d = fdopendir(dfd)) == NULL) {
		err = errno;
		if (dfd != -1)
			(void)close(dfd);
		node_say("/dev/dri", "not read", err);
		return (0);
	}
	while ((e = readdir(d)) != NULL) {
		if (strncmp(e->d_name, prefix, strlen(prefix)) != 0)
			continue;
		/* A link is opened as itself, and refused below. */
		fd = openat(dri, e->d_name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
		if (fd == -1) {
			node_say(e->d_name, "left alone", errno);
			continue;
		}
		if (fstat(fd, &st) != 0) {
			node_say(e->d_name, "left alone", errno);
			(void)close(fd);
			continue;
		}
		mn = minor(st.st_rdev);
		if (!S_ISCHR(st.st_mode) ||
		    major(st.st_rdev) != GGPU_DRM_MAJOR ||
		    mn < lo || mn >= hi) {
			(void)snprintf(no, sizeof(no), "left alone: not a %s",
			    kind);
			node_say(e->d_name, no, 0);
			(void)close(fd);
			continue;
		}
		/* The mode first: it is never the user's and wider. */
		if (syscall(SYS_fchmodat2, fd, "", 0600, AT_EMPTY_PATH) != 0 ||
		    fchownat(fd, "", (uid_t)uid, (gid_t)gid,
		    AT_EMPTY_PATH) != 0) {
			node_say(e->d_name, "not given", errno);
			(void)close(fd);
			continue;
		}
		(void)close(fd);
		(void)snprintf(to, sizeof(to), "given to uid %u, 0600", uid);
		node_say(e->d_name, to, 0);
		n++;
		/* sysfs's link to the device, or the stack finds none. */
		if (fstatat(sys, e->d_name, &st, 0) != 0)
			node_say(e->d_name, "not in /sys/class/drm", errno);
		else
			node_say(e->d_name, "in /sys/class/drm", 0);
	}
	(void)closedir(d);
	return (n);
}

int
ggpu_nodes(int dri, int sys, uint32_t uid, uint32_t gid)
{
	return (give_nodes(dri, sys, GGPU_RENDER, GGPU_RENDER_MIN,
	    GGPU_RENDER_MAX, "render node", uid, gid));
}

int
ggpu_cards(int dri, int sys, uint32_t uid, uint32_t gid)
{
	return (give_nodes(dri, sys, GGPU_CARD, 0, GGPU_CARD_MAX,
	    "primary node", uid, gid));
}

int
ggpu_fb_card(int card, char *line, size_t len)
{
	drmVersionPtr	v;
	char		name[32];

	if (len > 0)
		line[0] = '\0';
	(void)snprintf(name, sizeof(name), "unknown");
	if ((v = drmGetVersion(card)) != NULL) {
		if (v->name != NULL)
			(void)snprintf(name, sizeof(name), "%s", v->name);
		drmFreeVersion(v);
	}
	if (strcmp(name, "virtio_gpu") != 0) {
		(void)snprintf(line, len, "pixel window: card0 is %s, not a "
		    "frame device", name);
		return (0);
	}
	if (gkms_probe(card) != 0) {
		(void)snprintf(line, len, "GPU device has no scanout, the "
		    "window used");
		return (0);
	}
	return (1);
}

int
ggpu_readahead(int sys, const char *disk, unsigned int kb)
{
	char	path[GGPU_LINE], line[GGPU_LINE];
	int	fd, n, err;

	(void)snprintf(path, sizeof(path), "block/%s/queue/read_ahead_kb",
	    disk);
	n = snprintf(line, sizeof(line), "%u\n", kb);
	if ((fd = openat(sys, path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC)) ==
	    -1 || write(fd, line, (size_t)n) != n) {
		err = errno;
		if (fd != -1)
			(void)close(fd);
		(void)snprintf(line, sizeof(line), "disk: %s read-ahead not "
		    "set: errno %d\n", disk, err);
		guest_say(line);
		return (-1);
	}
	(void)close(fd);
	(void)snprintf(line, sizeof(line), "disk: %s read-ahead %u KiB\n",
	    disk, kb);
	guest_say(line);
	return (0);
}
