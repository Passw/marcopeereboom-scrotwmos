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
 * The Wayland backend's half of the configuration: keysym names, the
 * spawn (autorun's included), regions, sessions.
 */

#include "wl.h"
#include "lib/libsession/alert.h"
#include "lib/libsession/session_uid.h"	/* SESSION_UID_FLOOR */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <xkbcommon/xkbcommon.h>

/*
 * Live spawn process groups, for shutdown cleanup only.  Every
 * spawned child setsid()s, so its process group id equals its pid
 * and kill(-pid) reaches every group member — shell wrappers and
 * their children included, for as long as any member stays in the
 * group.  A registered group is dropped only once it is empty, so a
 * wrapper that forks and exits does not orphan its tree from the
 * sweep.  Unlike spectrwm on X11, compositor exit kills the display,
 * so orphaned clients are useless — terminate them with us.
 */
#define SPAWN_PIDS_MAX	SPAWN_PIDS_END
static pid_t	spawn_pids[SPAWN_PIDS_MAX];
static int	spawn_npids;
static int	spawn_closed;

void
spawn_pid_register(pid_t pid)
{
	if (pid <= 0)
		return;
	/*
	 * Forked after the end took the table (the search launcher, a
	 * key during the stop): no sweep would reach it, so it goes now.
	 * The pid is alive, so a group -pid can only be its own.
	 */
	if (spawn_closed) {
		(void)kill(-pid, SIGKILL);
		(void)kill(pid, SIGKILL);
		return;
	}
	if (spawn_npids >= SPAWN_PIDS_MAX) {
		warnx("spawn: pid table full, %d not tracked for shutdown",
		    (int)pid);
		return;
	}
	spawn_pids[spawn_npids++] = pid;
}

/*
 * Called from the SIGCHLD reaper for every reaped child.  Drop every
 * group that no longer has members — a dead group id can be recycled
 * by the kernel, and killing a recycled group would hit an unrelated
 * process.  Groups whose leader died but whose members live on stay
 * registered so the shutdown sweep still reaches them.  A group
 * emptied by grandchildren raises no SIGCHLD here and lingers until
 * the next direct-child reap or shutdown — known, narrow window.
 */
void
spawn_pid_reaped(pid_t pid)
{
	int	i;

	(void)pid;

	for (i = 0; i < spawn_npids; ) {
		if (kill(-spawn_pids[i], 0) != 0)
			spawn_pids[i] = spawn_pids[--spawn_npids];
		else
			i++;
	}
}

/*
 * The end's groups, at most max into pg: how many.  The table is then
 * closed: a program forked after it is killed on register.
 */

int
spawn_pid_take(pid_t *pg, int max)
{
	int	i;

	for (i = 0; i < spawn_npids && i < max; i++)
		pg[i] = spawn_pids[i];
	spawn_npids = 0;
	spawn_closed = 1;
	return (i);
}

/*
 * A forked child's start: the signals the event loop blocks unblocked,
 * the compositor's descriptors closed, the display in its environment.
 * A session of its own is spawn_exec's.
 */
void
child_begin(void)
{
	sigset_t	set;

	sigemptyset(&set);
	sigaddset(&set, SIGCHLD);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGHUP);
	sigprocmask(SIG_UNBLOCK, &set, NULL);
	closefrom(STDERR_FILENO + 1);
	spawn_export_display();
}

/*
 * spawn: the child's environment, then spawn_exec; spectrwm's spawn(),
 * with token the spawn-workspace activation token minted in the parent
 * (NULL or empty: none).  Never returns.
 */
static void
spawn(int ws_idx, char **argv, unsigned int flags, const char *token)
{
	char	*ret = NULL;

	if (argv == NULL || argv[0] == NULL)
		_exit(1);

	/*
	 * wayland_setenv's lines and the display sockets: the child's, not
	 * the compositor's env; without the sockets an autorun client
	 * connects to whatever wayland-0 is, the outer compositor when this
	 * one is nested.  Before _SWM_WS and the token, which win.
	 */
	child_begin();

	if (flags & SWM_SPAWN_WS) {
		if (asprintf(&ret, "%d", ws_idx) == -1) {
			warn("spawn: asprintf SWM_WS");
			_exit(1);
		}
		setenv("_SWM_WS", ret, 1);
		free(ret);
		ret = NULL;
	}

	/* Spawn-workspace token (spectrwm _SWM_WS, Wayland-native). */
	if (token != NULL && token[0] != '\0')
		setenv("XDG_ACTIVATION_TOKEN", token, 1);

	spawn_exec(argv, flags);
}

/*
 * A program forked on the host for a workspace: its spawn-workspace
 * token minted here, where the token's object lives, and its pid kept
 * for the end.
 */
void
spawn_host(int ws, char **argv, unsigned int flags)
{
	pid_t	pid;
	char	tokbuf[128];

	if (spawn_closed) {
		warnx("spawn: %s: stopping", argv[0]);
		return;
	}
	tokbuf[0] = '\0';
	if (ws >= 0)
		(void)spawn_ws_token(ws, tokbuf, sizeof(tokbuf));
	if ((pid = fork()) == 0) {
		spawn(ws, argv, flags, tokbuf);
		/* NOTREACHED */
		_exit(1);
	}
	if (pid < 0)
		warn("spawn: fork");
	else
		spawn_pid_register(pid);
}

/*
 * An autorun's command (autorun_run), once a child can reach the display:
 * after XWayland is up, so an X client in it finds its server.
 */
void
autorun_spawn(int ws, char **argv)
{
#ifdef SWM_DOM0
	if (swm_is_pid1) {
		warnx("autorun: " DOM0_RUNS_NOTHING);
		guru_raise(ALERT_SPAWN_DOM0, ALERT_OBJ_NONE, NULL, 1);
		guru_refresh();
		return;
	}
#endif
	spawn_host(ws, argv, spawn_child_flags(spawn_flags));
}

/* --- Session config ------------------------------------------------------ */

/*
 * A decimal in value, lo to hi: 0 with it in *v, or -1 for anything
 * else -- a sign, a space, a letter after it, out of range.
 */
static int
conf_ulong(const char *value, unsigned long lo, unsigned long hi,
    unsigned long *v)
{
	char	*end;

	errno = 0;
	*v = strtoul(value, &end, 10);
	if (!isdigit((unsigned char)value[0]) || errno != 0 || end == value ||
	    *end != '\0' || *v < lo || *v > hi)
		return (-1);
	return (0);
}

/*
 * Parse a size value: plain bytes or with a binary K/M/G suffix.
 * Returns 0 on success, -1 on malformed input or overflow.
 */
static int
parse_size(const char *s, uint64_t *out)
{
	char		*end;
	uint64_t	 v, mult;

	/*
	 * strtoull negates a leading minus without setting errno;
	 * "-1" would parse as an astronomically large cap — no limit
	 * at all, on the key whose purpose is the limit.
	 */
	if (!isdigit((unsigned char)s[0]))
		return (-1);
	errno = 0;
	v = strtoull(s, &end, 10);
	if (errno != 0 || end == s)
		return (-1);
	mult = 1;
	switch (*end) {
	case '\0':
		break;
	case 'k': case 'K':
		mult = 1024ULL;
		end++;
		break;
	case 'm': case 'M':
		mult = 1024ULL * 1024;
		end++;
		break;
	case 'g': case 'G':
		mult = 1024ULL * 1024 * 1024;
		end++;
		break;
	default:
		return (-1);
	}
	if (*end != '\0')
		return (-1);
	if (v != 0 && v > UINT64_MAX / mult)
		return (-1);
	*out = v * mult;
	return (0);
}

/*
 * Parse a session mount specification: "src dst rw" or "src dst ro".
 * Returns 0 on success, 1 on error.
 */
static int
parse_session_mount(struct swm_session *ss, const char *value, char **emsg)
{
	char	*str, *src, *dst, *mode;

	if (ss->nmounts >= SWM_SESSION_MOUNTS_MAX) {
		ALLOCSTR(emsg, "mount limit reached (%d)",
		    SWM_SESSION_MOUNTS_MAX);
		return (1);
	}

	str = strdup(value);
	if (str == NULL)
		err(1, "parse_session_mount: strdup");

	src = str;
	dst = strchr(src, ' ');
	if (dst == NULL) {
		ALLOCSTR(emsg, "mount requires: src dst [ro|rw]");
		free(str);
		return (1);
	}
	*dst++ = '\0';

	if (*src == '\0') {
		ALLOCSTR(emsg, "mount requires non-empty source path");
		free(str);
		return (1);
	}

	dst += strspn(dst, " \t");

	if (*dst == '\0') {
		ALLOCSTR(emsg, "mount requires: src dst [ro|rw]");
		free(str);
		return (1);
	}

	mode = strchr(dst, ' ');
	if (mode != NULL) {
		*mode++ = '\0';
		mode += strspn(mode, " \t");
	}

	ss->mounts[ss->nmounts].src = expand_tilde(src);
	ss->mounts[ss->nmounts].dst = strdup(dst);
	if (ss->mounts[ss->nmounts].dst == NULL)
		err(1, "parse_session_mount: strdup dst");

	if (mode != NULL && strcasecmp(mode, "rw") == 0)
		ss->mounts[ss->nmounts].flags = SWM_MOUNT_RW;
	else
		ss->mounts[ss->nmounts].flags = SWM_MOUNT_RO;

	ss->nmounts++;
	free(str);
	return (0);
}

/*
 * setconfsession: handler for session_* config directives.
 *
 * Syntax: session_<field>[name] = value
 *
 * The [bracket] selector carries the session name.  The flags arg
 * (from configopt[].flags) identifies which field to set.
 */
int
setconfsession(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	struct swm_session	*ss;
	struct swm_color	 color;
	int			 i;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if (selector == NULL || selector[0] == '\0') {
		ALLOCSTR(emsg, "session option requires [name] selector");
		return (1);
	}
	/*
	 * The host is a routing target, not a session: it has no daemon,
	 * no isolation, no caps.  A session_* key on the reserved name
	 * would try to make it one, so it is refused where the name is.
	 */
	if (strcasecmp(selector, SWM_SESSION_HOST_NAME) == 0) {
		ALLOCSTR(emsg, "'%s' is reserved for the host and takes "
		    "no session options", SWM_SESSION_HOST_NAME);
		return (1);
	}

	if (value == NULL || value[0] == '\0') {
		ALLOCSTR(emsg, "missing value");
		return (1);
	}

	if (ctx == NULL)
		return (0);

	for (i = 0; i < ctx->num_screens; i++) {
		ss = session_find_or_create(ctx->screens[i], selector, emsg);
		if (ss == NULL)
			return (1);

		/* Any session_* key makes the session real; a session
		 * named only by workspace_session stays undefined and
		 * is rejected at launch. */
		ss->defined = 1;

		switch (flags) {
		case SWM_S_SESSION_ISOLATION:
			if (strcasecmp(value, "none") == 0)
				ss->isolation = SWM_SESSION_NONE;
			else if (strcasecmp(value, "container") == 0)
				ss->isolation = SWM_SESSION_CONTAINER;
			else if (strcasecmp(value, "vm") == 0)
				ss->isolation = SWM_SESSION_VM;
			else {
				ALLOCSTR(emsg,
				    "invalid isolation: %s "
				    "(none|container|vm)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_COLOR:
			if (color_parse(ctx->screens[i], value, &color)) {
				ALLOCSTR(emsg, "invalid color: %s", value);
				return (1);
			}
			ss->color = 0xff000000 |
			    (uint32_t)(color.r >> 8) << 16 |
			    (uint32_t)(color.g >> 8) << 8 |
			    (uint32_t)(color.b >> 8);
			break;
		case SWM_S_SESSION_NET:
			/*
			 * What it reaches; where its network comes from is
			 * the monitor's.
			 */
			if (strcasecmp(value, "none") == 0)
				ss->net = SWM_SESSION_NET_NONE;
			else if (strcasecmp(value, "guest") == 0)
				ss->net = SWM_SESSION_NET_GUEST;
			else if (strcasecmp(value, "lan") == 0)
				ss->net = SWM_SESSION_NET_LAN;
			else if (strcasecmp(value, "full") == 0)
				ss->net = SWM_SESSION_NET_FULL;
			else {
				ALLOCSTR(emsg, "invalid net: %s "
				    "(none|guest|lan|full)", value);
				return (1);
			}
			break;
		case SWM_S_SESSION_ROOTFS:
			free(ss->rootfs);
			ss->rootfs = expand_tilde(value);
			break;
		case SWM_S_SESSION_IMAGE:
			free(ss->image);
			ss->image = expand_tilde(value);
			break;
		case SWM_S_SESSION_HOME:
			free(ss->home);
			ss->home = expand_tilde(value);
			break;
		case SWM_S_SESSION_DAEMON:
			free(ss->daemon_path);
			ss->daemon_path = expand_tilde(value);
			break;
		case SWM_S_SESSION_KERNEL:
			free(ss->kernel);
			ss->kernel = expand_tilde(value);
			break;
		case SWM_S_SESSION_INITRD:
			free(ss->initrd);
			ss->initrd = expand_tilde(value);
			break;
		case SWM_S_SESSION_DISK:
			free(ss->disk);
			ss->disk = expand_tilde(value);
			break;
		case SWM_S_SESSION_SHARE:
			ss->share = (atoi(value) != 0);
			break;
		case SWM_S_SESSION_CLASS:
			if (strcasecmp(value, "none") == 0)
				ss->sclass = SWM_SESSION_CLASS_NONE;
			else if (strcasecmp(value, "template") == 0)
				ss->sclass = SWM_SESSION_CLASS_TEMPLATE;
			else if (strcasecmp(value, "disposable") == 0)
				ss->sclass = SWM_SESSION_CLASS_DISPOSABLE;
			else {
				ALLOCSTR(emsg,
				    "invalid class: %s (none|template|"
				    "disposable; pet, native not yet)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_RESUME:
			ss->resume = (atoi(value) != 0);
			break;
		case SWM_S_SESSION_JOBS:
			ss->jobs = (atoi(value) != 0);
			break;
		case SWM_S_SESSION_TIMEOUT: {
			unsigned long	 v;

			/*
			 * Seconds, as many as a timer's milliseconds hold
			 * (24 days); 0 none, the default.
			 */
			if (conf_ulong(value, 0, INT_MAX / 1000, &v) != 0) {
				ALLOCSTR(emsg, "invalid session_timeout: %s "
				    "(seconds, 0 for none, %d at most)", value,
				    INT_MAX / 1000);
				return (1);
			}
			ss->timeout = (uint32_t)v;
			break;
		}
		case SWM_S_SESSION_GPU:
			if (strcasecmp(value, "none") == 0)
				ss->gpu = SWM_SESSION_GPU_NONE;
			else if (strcasecmp(value, "graphics") == 0)
				ss->gpu = SWM_SESSION_GPU_GRAPHICS;
			else if (strcasecmp(value, "compute") == 0)
				ss->gpu = SWM_SESSION_GPU_COMPUTE;
			else {
				ALLOCSTR(emsg,
				    "invalid gpu: %s (none|graphics|compute)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_ENV:
			if (ss->nenvp >= SWM_SESSION_ENV_MAX) {
				ALLOCSTR(emsg,
				    "too many env vars (max %d)",
				    SWM_SESSION_ENV_MAX);
				return (1);
			}
			if (strchr(value, '=') == NULL) {
				ALLOCSTR(emsg,
				    "env var must be KEY=VALUE: %s", value);
				return (1);
			}
			/*
			 * Reject loader injection vectors at parse time.
			 * These would load into scrotwmd's own process
			 * via execve() and could bypass isolation.
			 */
			if (strncmp(value, "LD_", 3) == 0) {
				ALLOCSTR(emsg,
				    "LD_* env vars rejected: %s", value);
				return (1);
			}
			ss->envp[ss->nenvp] = strdup(value);
			if (ss->envp[ss->nenvp] == NULL)
				err(1, "setconfsession: strdup env");
			ss->nenvp++;
			break;
		case SWM_S_SESSION_MOUNT:
			if (parse_session_mount(ss, value, emsg))
				return (1);
			break;
		case SWM_S_SESSION_PROGRAM:
			free(ss->program);
			if ((ss->program = strdup(value)) == NULL)
				err(1, "setconfsession: strdup program");
			break;
		case SWM_S_SESSION_DISPOSABLE:
			if (ss->nshapes >= SWM_SESSION_SHAPES_MAX) {
				ALLOCSTR(emsg, "too many shapes (max %d)",
				    SWM_SESSION_SHAPES_MAX);
				return (1);
			}
			if ((ss->shapes[ss->nshapes] = strdup(value)) == NULL)
				err(1, "setconfsession: strdup shape");
			ss->nshapes++;
			break;
		case SWM_S_SESSION_RAM:
			if (parse_size(value, &ss->vm_ram)) {
				ALLOCSTR(emsg,
				    "invalid session_ram: %s (bytes or K/M/G)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_VCPUS: {
			unsigned long	 v;

			/*
			 * 64 is SESSION_VCPUS_MAX; the authoritative range
			 * check re-runs at launch.
			 */
			if (conf_ulong(value, 1, 64, &v) != 0) {
				ALLOCSTR(emsg,
				    "invalid session_vcpus: %s (1-64)",
				    value);
				return (1);
			}
			ss->vm_vcpus = (int)v;
			break;
		}
		case SWM_S_SESSION_MEM_MAX:
			if (parse_size(value, &ss->cg_mem_max)) {
				ALLOCSTR(emsg,
				    "invalid size: %s (bytes or K/M/G)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_MEM_HIGH:
			if (parse_size(value, &ss->cg_mem_high)) {
				ALLOCSTR(emsg,
				    "invalid size: %s (bytes or K/M/G)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_SWAP_MAX:
			if (parse_size(value, &ss->cg_swap_max)) {
				ALLOCSTR(emsg,
				    "invalid size: %s (bytes or K/M/G)",
				    value);
				return (1);
			}
			break;
		case SWM_S_SESSION_PIDS_MAX: {
			unsigned long	 v;

			if (conf_ulong(value, 1, UINT32_MAX, &v) != 0) {
				ALLOCSTR(emsg, "invalid pids limit: %s",
				    value);
				return (1);
			}
			ss->cg_pids_max = (uint32_t)v;
			break;
		}
		case SWM_S_SESSION_CPU_WEIGHT: {
			unsigned long	 v;

			/*
			 * cgroup v2 cpu.weight range; the authoritative
			 * check re-runs in session_config_validate at
			 * launch.
			 */
			if (conf_ulong(value, 1, 10000, &v) != 0) {
				ALLOCSTR(emsg,
				    "invalid cpu weight: %s (1-10000)",
				    value);
				return (1);
			}
			ss->cg_cpu_weight = (uint32_t)v;
			break;
		}
		case SWM_S_SESSION_CPU_MAX: {
			unsigned long	 v;

			/*
			 * Percent of one CPU: 100 = one full core.
			 * The authoritative check re-runs in
			 * session_config_validate at launch.
			 */
			if (conf_ulong(value, 1, 10000, &v) != 0) {
				ALLOCSTR(emsg,
				    "invalid cpu max: %s (1-10000 %%)",
				    value);
				return (1);
			}
			ss->cg_cpu_max = (uint32_t)v;
			break;
		}
		case SWM_S_SESSION_UID: {
			unsigned long	 v;

			/*
			 * The identity configured for this session, said
			 * not derived; the run_uid flip that makes a
			 * container run as it lands with the share.  Floor
			 * and ceiling here -- (uid_t)-1 is the no-user id
			 * every downstream reader refuses; the monitor
			 * re-checks it authoritatively (unique, absent from
			 * passwd).
			 */
			if (conf_ulong(value, SESSION_UID_FLOOR, UINT32_MAX - 1,
			    &v) != 0) {
				ALLOCSTR(emsg, "invalid session_uid: %s "
				    "(a number from %u to %u)", value,
				    SESSION_UID_FLOOR, (unsigned)(UINT32_MAX - 1));
				return (1);
			}
			ss->uid = (uint32_t)v;
			break;
		}
		default:
			ALLOCSTR(emsg, "unknown session field");
			return (1);
		}
	}

	return (0);
}

/* --- Manual regions ------------------------------------------------------ */

/*
 * region = screen[N]:WxH+X+Y — carve an output into tiling regions,
 * spectrwm syntax.  screen[1] is the first output.  Specs are stored
 * at config time and consumed when the output appears.  The optional
 * spectrwm rotation suffix is X11 RandR-only and ignored with a
 * warning.
 */
static struct region_spec	region_specs[REGION_SPEC_MAX];
static int			region_spec_count;

int
region_specs_for_screen(int screen, const struct region_spec **out)
{
	/*
	 * Static result buffer: called once per output from the
	 * single-threaded event loop; the result is consumed before
	 * the next call.
	 */
	static struct region_spec	matches[REGION_SPEC_MAX];
	int				i, n;

	n = 0;
	for (i = 0; i < region_spec_count; i++) {
		if (region_specs[i].screen == screen)
			matches[n++] = region_specs[i];
	}
	*out = matches;
	return (n);
}

int
setconfregion(uint8_t asop, const char *selector, const char *value,
    int flags, char **emsg)
{
	unsigned int	x, y, w, h;
	int		sidx;
	char		rot[9];

	(void)selector;
	(void)flags;

	if (asopcheck(asop, SWM_ASOP_BASIC, emsg))
		return (1);

	if (sscanf(value, "screen[%d]:%ux%u+%u+%u,%8s",
	    &sidx, &w, &h, &x, &y, rot) == 6) {
		warnx("region: rotation '%s' is X11-only, ignored", rot);
	} else if (sscanf(value, "screen[%d]:%ux%u+%u+%u",
	    &sidx, &w, &h, &x, &y) != 5) {
		ALLOCSTR(emsg, "invalid region spec: %s", value);
		return (1);
	}

	if (sidx < 1 || w == 0 || h == 0) {
		ALLOCSTR(emsg, "invalid region geometry: %s", value);
		return (1);
	}

	if (region_spec_count >= REGION_SPEC_MAX) {
		ALLOCSTR(emsg, "too many regions (max %d)",
		    REGION_SPEC_MAX);
		return (1);
	}

	region_specs[region_spec_count].screen = sidx - 1;
	region_specs[region_spec_count].x = x;
	region_specs[region_spec_count].y = y;
	region_specs[region_spec_count].w = w;
	region_specs[region_spec_count].h = h;
	region_spec_count++;

	return (0);
}
