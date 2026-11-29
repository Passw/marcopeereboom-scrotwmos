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

/* The dom0's alert codes and their words.  See alert.h. */

#include "lib/libsession/alert.h"
#include "vmm/vmm_exit.h"

#include <sys/wait.h>

#include <signal.h>
#include <stdio.h>
#define GPU_FIX							\
	"no VM gets it whole; VMs get shared GPU path or none"

/*
 * In code order; scrotwmos(7) has the same rows.  The last column is
 * byol's what to do where the dom0's speak of worlds, rescue, the stick or
 * the F menu: a byol has none of them, its sessions are its own, and its
 * band names its log (ALERT_BYOL_LOG).  None: the dom0's words fit.
 */
static const struct alert_words	table[] = {
	{ ALERT_DISK_LINE,
	    "disk line in world fstab not mounted",
	    "fix world fstab; rest of world runs",
	    "fix fstab line; rest runs" },
	{ ALERT_HOTPLUG_PULLED,
	    "hot-plug disk pulled while its session had it",
	    "writes not synced are lost; plug in again, check it there",
	    NULL },
	{ ALERT_END_HOSTILE,
	    "VM lied to its device; VM stopped",
	    "treat world as compromised; do not restart",
	    "treat session as compromised; do not restart" },
	{ ALERT_END_CRASH,
	    "VM guest crashed",
	    "restart; if crashes repeat, rescue it",
	    "restart from workspace; cause in log" },
	{ ALERT_END_REBOOT,
	    "VM guest asked to reboot; VM stopped",
	    "restart from workspace", NULL },
	{ ALERT_END_FILTER,
	    "VMM call forbidden by its filter; VMM killed",
	    "do not restart: filter hole or escape", NULL },
	{ ALERT_END_FAILED,
	    "session ended with error",
	    "restart; if it ends again, rescue its world",
	    "restart from workspace; cause in log" },
	{ ALERT_END_KILLED,
	    "session killed by signal",
	    "restart from workspace", NULL },
	{ ALERT_END_OOM,
	    "session out of memory at its limit; killed",
	    "restart; if it repeats, raise its session_mem_max", NULL },
	{ ALERT_END_UPLINK,
	    "session with no network ended for approved NIC",
	    "start program in it; session starts on network", NULL },
	{ ALERT_START_FAILED,
	    "session did not start at boot; workspace empty",
	    "start program there to retry; else check its config", NULL },
	{ ALERT_BUF_REFUSED,
	    "session sent or kept frame buffers past dom0 checks",
	    "suspect its world; its frames copied from now on",
	    "suspect session; its frames copied from now on" },
	{ ALERT_BUF_NOMEM,
	    "dom0 could not make session frame buffers",
	    "free memory; frames copied until screen changes", NULL },
	{ ALERT_SPAWN_NOSESSION,
	    "program not started: workspace has no session",
	    "name session for workspace, or session_default", NULL },
	{ ALERT_SPAWN_NODAEMON,
	    "program not started: session not running",
	    "start session first, then program", NULL },
	{ ALERT_SPAWN_DOM0,
	    "program not started: dom0 runs no programs of its own",
	    "route workspace to session in world",
	    "route workspace to session, or run on host" },
	{ ALERT_LOST,
	    "alerts lost: came faster than shown",
	    "nothing; object names worst lost code", NULL },
	{ ALERT_NET_HOSTILE,
	    "net VM lied to its device; net VM stopped",
	    "restarts; if again, suspect its image", NULL },
	{ ALERT_NET_CRASH,
	    "net VM guest crashed; restarts",
	    "nothing if it comes back; if it repeats, update by stick",
	    "nothing if it comes back; if it repeats, cause in log" },
	{ ALERT_NET_REBOOT,
	    "net VM guest asked to reboot; restarts",
	    "nothing if it comes back; if it repeats, update by stick",
	    "nothing if it comes back; if it repeats, cause in log" },
	{ ALERT_NET_FILTER,
	    "net VM VMM call forbidden by its filter; killed",
	    "report it: filter hole or escape", NULL },
	{ ALERT_NET_FAILED,
	    "net VM ended with error; restarts",
	    "nothing if it comes back; if it repeats, update by stick",
	    "nothing if it comes back; if it repeats, cause in log" },
	{ ALERT_NET_KILLED,
	    "net VM killed by signal; restarts",
	    "nothing if it comes back; if it repeats, update by stick",
	    "nothing if it comes back; if it repeats, cause in log" },
	{ ALERT_NET_STOPPED,
	    "net VM stopped by itself; restarts",
	    "nothing if it comes back; if it repeats, update by stick",
	    "nothing if it comes back; if it repeats, cause in log" },
	{ ALERT_NET_OOM,
	    "net VM out of memory at its limit; restarts",
	    "if it repeats, update by stick: limit too small",
	    "if it repeats, limit too small; cause in log" },
	{ ALERT_NET_KILL,
	    "monitor stopped net VM; restarts",
	    "nothing if it comes back; if it repeats, update by stick",
	    "nothing if it comes back; if it repeats, cause in log" },
	{ ALERT_NET_BACKOFF,
	    "net VM keeps ending; restart delay at maximum",
	    "no network until it stays up; if never, update by stick",
	    "no network until it stays up; else cause in log" },
	{ ALERT_NET_NO_NIC,
	    "no network card: no network",
	    "put in listed network card, then power on", NULL },
	{ ALERT_NET_NIC_GROUP,
	    "network card shares IOMMU group: no network",
	    "move it to another slot, or turn on ACS in firmware", NULL },
	{ ALERT_NET_NIC_UNLISTED,
	    "network card not listed: no network",
	    "update by stick for release that lists it",
	    "update scrotwmos for release that lists it" },
	{ ALERT_NET_NIC_REFUSED,
	    "network card listed as unsafe: no network",
	    "put in another network card", NULL },
	{ ALERT_NET_NIC_GATE,
	    "network card failed DMA checks: no network",
	    "move it to another slot, or put in another network card",
	    NULL },
	{ ALERT_NET_NIC_UNMEASURED,
	    "network card not measured: no network",
	    "F9: measure",
	    "update scrotwmos for release that measured it" },
	{ ALERT_NET_NIC_IMPOSSIBLE,
	    "kernel cannot pass network card: no network",
	    "put in another network card", NULL },
	{ ALERT_NET_NIC_NO_GROUP,
	    "network card in no IOMMU group: no network",
	    "turn on IOMMU in firmware: VT-d, AMD-Vi", NULL },
	{ ALERT_NET_NIC_NOT_HELD,
	    "network card not held: no network",
	    "power off and on", NULL },
	{ ALERT_NET_TIME_STEP,
	    "clock stepped over 30 days by network time",
	    "check date and time; RTC battery may be dead", NULL },
	{ ALERT_NET_NIC_SETUP,
	    "network card not set up in net VM: held this boot",
	    "power off and on; if it stays, update by stick",
	    "power off and on; if it stays, update scrotwmos" },
	{ ALERT_NET_NIC_TAKEN,
	    "network card taken by another driver: held this boot",
	    "power off and on", NULL },
	{ ALERT_SLEEP_REFUSED,
	    "machine did not sleep: monitor refused or failed",
	    "sleep again with F10; screen stays locked",
	    "sleep again; screen stays locked" },
	{ ALERT_BATTERY_LOW,
	    "battery low: 15% or less, draining",
	    "plug in, or save work", NULL },
	{ ALERT_BATTERY_OFF,
	    "battery 5% or less: power off at 3%",
	    "save work now, or plug in", NULL },
	{ ALERT_BATTERY_UNREAD,
	    "battery unread: level unknown, no low alert",
	    "plug in; save work", NULL },
	{ ALERT_BATTERY_CAGE,
	    "battery reader failed: level unknown, no low alert",
	    "plug in; save work; power off and on", NULL },
	{ ALERT_DOM0_CRASH,
	    "window manager crashed; machine restarted",
	    "every world stopped: unsaved work in them lost",
	    "every session stopped: unsaved work in them lost" },
	{ ALERT_CURSOR_PLANE,
	    "screen cannot show pointer on its own: no tag there",
	    "put pointer on another screen; check who has keys", NULL },
	{ ALERT_DOM0_MONITOR,
	    "monitor link broken: panels, sessions, unlock unavailable",
	    "save work; power off and on", NULL },
	{ ALERT_USB_SHUT,
	    "USB authorization not off: new devices bind without approval",
	    "plug in no USB device; power off and on", NULL },
	{ ALERT_GPU_HELD,
	    "held card no longer held: no VM gets it",
	    GPU_FIX, NULL },
	{ ALERT_GPU_TRANSLATE,
	    "held card IOMMU group not strict DMA: no VM gets it",
	    GPU_FIX, NULL },
	{ ALERT_GPU_IRQ,
	    "held card interrupts not fenced: no VM gets it",
	    GPU_FIX, NULL },
	{ ALERT_GPU_DIRECT,
	    "held card IOMMU group has direct region: no VM gets it",
	    GPU_FIX, NULL },
	{ ALERT_GPU_RESET,
	    "held card cannot reset on its own: no VM gets it",
	    GPU_FIX, NULL },
	{ ALERT_GPU_FIXED,
	    "held card path can hot-plug or unreadable: no VM gets it",
	    GPU_FIX, NULL },
	{ ALERT_GPU_GROUP,
	    "held card shares its IOMMU group or slot: no VM gets it",
	    GPU_FIX, NULL },
	{ ALERT_GPU_ATS,
	    "held card has ATS on: no VM gets it",
	    GPU_FIX, NULL },
	{ ALERT_GPU_NOT_GIVEN,
	    "VM started with no GPU: build cannot give its path",
	    "VM runs, drawn by CPU; update by stick for its GPU",
	    "VM runs, drawn by CPU; update scrotwmos for its GPU" },
	{ ALERT_GPU_SHARED_OFF,
	    "VM has no GPU: machine fails GPU sharing gate",
	    "VM runs, drawn by CPU; update by stick for its GPU",
	    "VM runs, drawn by CPU; update scrotwmos for its GPU" },
	{ ALERT_GPU_HANGS_OFF,
	    "GPU hangs, no VM named: VM GPUs off until reboot",
	    "VMs and desktop draw by CPU; reboot for GPU again", NULL },
	{ ALERT_GPU_LOST,
	    "VM GPU process ended; VM runs on with no GPU",
	    "save its work; restart VM to get GPU back", NULL },
	{ ALERT_GPU_HANG,
	    "session hung GPU; kernel reset its GPU work",
	    "nothing if once; 3 in one minute: that VM loses its GPU",
	    NULL },
	{ ALERT_GPU_TAKEN,
	    "VM hung GPU too often; its GPU off",
	    "VM runs on, drawn by CPU; restart VM for its GPU", NULL },
	{ ALERT_SCREEN_ENDED,
	    "screen VM ended; dom0 draws desktop by CPU",
	    "nothing: restarts by itself; draws when up", NULL },
	{ ALERT_SCREEN_BACKOFF,
	    "screen VM keeps ending; restart delay at maximum",
	    "dom0 draws by CPU until it stays up; if never, reboot",
	    NULL },
	{ ALERT_SCREEN_NAMED,
	    "screen VM ended 3 times with this session's windows open",
	    "close session if screen keeps ending: may feed bad pixels",
	    NULL },
	{ ALERT_SCREEN_OFF_GATE,
	    "no screen VM this boot: machine fails GPU sharing gate",
	    "desktop draws by CPU: machine cannot share its GPU", NULL },
	{ ALERT_SCREEN_OFF_GPU,
	    "no screen VM this boot: no native context on display GPU",
	    "desktop draws by CPU; update by stick for its GPU",
	    "desktop draws by CPU; update scrotwmos for its GPU" },
	{ ALERT_GPU_ROM_NEW,
	    "held card ROM not recorded: no VM gets it",
	    "if card is yours, approve ROM: F9, its row, Enter",
	    "nothing: byol gives no VM whole card" },
	{ ALERT_GPU_ROM_CHANGED,
	    "held card ROM changed since approval",
	    "if you updated its firmware, approve: F9, its row, Enter",
	    "nothing: byol gives no VM whole card" },
	{ ALERT_GPU_ROM_CHANGED_VM,
	    "held card ROM changed after VM had it",
	    "treat that VM as hostile; power off before any approval",
	    NULL },
	{ ALERT_GPU_ROM_UNREAD,
	    "held card ROM read failed: no VM gets it",
	    "held this boot; power off and on to read again", NULL },
	{ ALERT_GPU_RECORD_BAD,
	    "held card ROM record does not open: swmdata may be tampered",
	    "check swmdata; if card trusted: F9, its row, Enter",
	    "nothing: byol gives no VM whole card" },
	{ ALERT_GPU_RESET_FAILED,
	    "held card did not reset after VM: no VM gets it",
	    "held this boot; power off and on to use it", NULL },
	{ ALERT_GPU_SETUP_FAILED,
	    "VM GPU setup failed; GPU held",
	    "restart VM for next GPU path", NULL },
	{ ALERT_GPU_HAND_TAKEN,
	    "VM GPU taken by another driver; GPU held",
	    "restart VM for next GPU path", NULL },
	{ ALERT_GPU_FD_LIVES,
	    "held card outlives its VM: descriptor still open",
	    "on vfio-pci this boot; power off and on", NULL },
	{ ALERT_GPU_WEDGED,
	    "held card hand-off stuck in kernel",
	    "held this boot; power off and on to use it", NULL },
	{ ALERT_GPU_HANDOFF_FAILED,
	    "held card: take or check for VM failed",
	    "held this boot; power off and on to retry", NULL },
	{ ALERT_GPU_LEFT,
	    "held card stays on vfio-pci: hold again failed",
	    "no VM gets it this boot; power off and on to hold again",
	    NULL },
	{ ALERT_SWMDATA_TWO,
	    "two disks labeled swmdata; world did not open",
	    "remove disk not this machine's, then power on",
	    "nothing: byol has no swmdata" },
	{ ALERT_SWMDATA_NONE,
	    "no disk labeled swmdata; world did not open",
	    "attach this machine's disk, then power on again",
	    "nothing: byol has no swmdata" },
	{ ALERT_SWMDATA_KEY,
	    "world key did not open swmdata",
	    "power on again with this world's own password",
	    "nothing: byol has no swmdata" },
	{ ALERT_SWMDATA_OPEN,
	    "swmdata opened, mount failed",
	    "power on rescue world; check disk",
	    "nothing: byol has no swmdata" },
	{ ALERT_SWMDATA_DISK,
	    "disk of this machine missing; world did not open",
	    "attach it, or reinstall and restore from backup",
	    "nothing: byol has no swmdata" },
};

const struct alert_words *
alert_table(size_t *n)
{
	*n = sizeof(table) / sizeof(table[0]);
	return (table);
}

const struct alert_words *
alert_words(uint32_t code)
{
	size_t	i;

	for (i = 0; i < sizeof(table) / sizeof(table[0]); i++)
		if (table[i].code == code)
			return (&table[i]);
	return (NULL);
}

const char *
alert_byol_todo(uint32_t code)
{
	const struct alert_words	*w = alert_words(code);

	if (w == NULL)
		return (NULL);
	return (w->byol != NULL ? w->byol : w->todo);
}

const char *
alert_name_kind(uint32_t code)
{
	return (code == ALERT_CURSOR_PLANE ? "Output" : "Session");
}

int
alert_dead(uint32_t code)
{
	return ((code & ALERT_DEAD) != 0);
}

/* Each subsystem's word, by its ALERT_S_*: test_alert holds every one. */
static const char *const	sub_names[16] = {
	[ALERT_S_DISK] = "disk",
	[ALERT_S_SESSION] = "session",
	[ALERT_S_SPAWN] = "spawn",
	[ALERT_S_ALERT] = "alerts",
	[ALERT_S_NET] = "net",
	[ALERT_S_POWER] = "power",
	[ALERT_S_DOM0] = "dom0",
	[ALERT_S_GPU] = "gpu",
};

const char *
alert_sub_name(uint32_t code)
{
	const char	*s = sub_names[(code >> 24) & 0x0f];

	return (s != NULL ? s : "?");
}

int
alert_rank(uint32_t code)
{
	if (alert_words(code) == NULL)
		return (0);
	if (alert_dead(code))
		return (3);
	if (code == ALERT_END_HOSTILE || code == ALERT_END_FILTER ||
	    code == ALERT_NET_HOSTILE || code == ALERT_NET_FILTER ||
	    code == ALERT_GPU_ROM_CHANGED_VM)
		return (2);
	return (1);
}

uint32_t
alert_gpu_obj(const char *addr, size_t index)
{
	unsigned int	dom, bus, dev, fn;
	uint32_t	o = 0;
	char		end;

	if (sscanf(addr, "%x:%x:%x.%x%c", &dom, &bus, &dev, &fn, &end) == 4 &&
	    dom <= 0xfffe && bus <= 0xff && dev <= 0x1f && fn <= 7)
		o = (uint32_t)dom << 16 | (uint32_t)bus << 8 | dev << 3 | fn;
	if (o == 0 && index < ALERT_GPU_INDEX_MAX)
		o = ALERT_GPU_OBJ_INDEX | (uint32_t)(index + 1);
	return (o);
}

int
alert_gpu_obj_ok(uint32_t object)
{
	if ((object & ALERT_GPU_OBJ_INDEX) == ALERT_GPU_OBJ_INDEX)
		return ((object & 0xffff) >= 1 &&
		    (object & 0xffff) <= ALERT_GPU_INDEX_MAX);
	return (object != 0);
}

void
alert_object(char *buf, size_t len, uint32_t code, uint32_t object)
{
	if (object == ALERT_OBJ_NONE)
		(void)snprintf(buf, len, "no object");
	else if (code == ALERT_NET_OOM)
		(void)snprintf(buf, len, "its limit %u MiB", (unsigned)object);
	else if (!alert_obj_is_gpu(code))
		(void)snprintf(buf, len, "object %08X", (unsigned)object);
	else if ((object & ALERT_GPU_OBJ_INDEX) == ALERT_GPU_OBJ_INDEX)
		(void)snprintf(buf, len, "gpu %u",
		    (unsigned)(object & 0xffff));
	else
		(void)snprintf(buf, len, "gpu %04x:%02x:%02x.%x",
		    (unsigned)(object >> 16), (unsigned)(object >> 8) & 0xff,
		    (unsigned)(object >> 3) & 0x1f, (unsigned)object & 7);
}

void
alert_id(char id[ALERT_ID_LEN], uint32_t code, uint32_t object)
{
	(void)snprintf(id, ALERT_ID_LEN, "#%08X.%08X", (unsigned)code,
	    (unsigned)object);
}

uint32_t
alert_for_end(int vm, int status, int oom)
{
	/*
	 * A VM's VMM dies of SIGSYS only by its own seccomp filter
	 * (vmm/seccomp_vmm.c): a hole in the filter, or an escape.  The
	 * cgroup's out of memory kill is a SIGKILL its memory.events counts.
	 */
	if (WIFSIGNALED(status))
		return (vm && WTERMSIG(status) == SIGSYS ? ALERT_END_FILTER :
		    oom && WTERMSIG(status) == SIGKILL ? ALERT_END_OOM :
		    ALERT_END_KILLED);
	if (!WIFEXITED(status) || WEXITSTATUS(status) == 0)
		return (0);
	if (!vm)
		return (ALERT_END_FAILED);
	switch (WEXITSTATUS(status)) {
	case VMM_EXIT_HOSTILE:	return (ALERT_END_HOSTILE);
	case VMM_EXIT_CRASH:	return (ALERT_END_CRASH);
	case VMM_EXIT_REBOOT:	return (ALERT_END_REBOOT);
	}
	return (ALERT_END_FAILED);
}

uint32_t
alert_for_trunk_end(int killed, int status, int oom)
{
	/*
	 * The monitor's kill only when it caused the end: a VMM already
	 * dead of its own -- a crash, its filter -- is that, first.
	 */
	if (killed && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL)
		return (ALERT_NET_KILL);
	switch (alert_for_end(1, status, oom)) {
	case ALERT_END_HOSTILE:	return (ALERT_NET_HOSTILE);
	case ALERT_END_CRASH:	return (ALERT_NET_CRASH);
	case ALERT_END_REBOOT:	return (ALERT_NET_REBOOT);
	case ALERT_END_FILTER:	return (ALERT_NET_FILTER);
	case ALERT_END_FAILED:	return (ALERT_NET_FAILED);
	case ALERT_END_KILLED:	return (ALERT_NET_KILLED);
	case ALERT_END_OOM:	return (ALERT_NET_OOM);
	default:		return (ALERT_NET_STOPPED);
	}
}
