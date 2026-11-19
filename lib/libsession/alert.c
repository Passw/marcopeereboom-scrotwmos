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
	"No VM gets it whole; VMs get a shared GPU path or none."

/*
 * In code order; scrotwmos(7) has the same rows.  The last column is
 * byol's what to do where the dom0's speak of worlds, rescue, the stick or
 * the F menu: a byol has none of them, its sessions are its own, and its
 * band names its log (ALERT_BYOL_LOG).  None: the dom0's words fit.
 */
static const struct alert_words	table[] = {
	{ ALERT_DISK_LINE,
	    "A disk line in the world's fstab was not mounted.",
	    "Fix the world's fstab; the rest of the world runs.",
	    "Fix the fstab line; the rest runs." },
	{ ALERT_END_HOSTILE,
	    "A VM lied to one of its devices and was stopped.",
	    "Treat the world as compromised; do not start it again.",
	    "Treat the session as compromised; do not start it again." },
	{ ALERT_END_CRASH,
	    "A VM's guest crashed.",
	    "Start it again; if it keeps crashing, rescue it.",
	    "Start it again from its workspace; the log says why." },
	{ ALERT_END_REBOOT,
	    "A VM's guest asked to reboot, and was stopped.",
	    "Start it again from its workspace.", NULL },
	{ ALERT_END_FILTER,
	    "A VM's VMM made a call its filter forbids, and was killed.",
	    "Do not start it again: a hole in the filter, or an escape.",
	    NULL },
	{ ALERT_END_FAILED,
	    "A session ended with an error.",
	    "Start it again; if it ends again, rescue its world.",
	    "Start it again from its workspace; the log says why." },
	{ ALERT_END_KILLED,
	    "A session was killed by a signal.",
	    "Start it again from its workspace.", NULL },
	{ ALERT_END_OOM,
	    "A session ran out of memory at its limit and was killed.",
	    "Start it again; if it keeps on, raise its session_mem_max.",
	    NULL },
	{ ALERT_END_UPLINK,
	    "A session with no network was ended for the approved NIC.",
	    "Start a program in it: it starts on the network.", NULL },
	{ ALERT_START_FAILED,
	    "A session did not start at boot; its workspace is empty.",
	    "Start a program there to try again; else check its config.",
	    NULL },
	{ ALERT_BUF_REFUSED,
	    "A session sent or kept frame buffers past dom0's checks.",
	    "Suspect its world: its frames are copied from now on.",
	    "Suspect the session: its frames are copied from now on." },
	{ ALERT_BUF_NOMEM,
	    "dom0 could not make a session's frame buffers.",
	    "Free memory: its frames are copied until the screen changes.",
	    NULL },
	{ ALERT_SPAWN_NOSESSION,
	    "A program was not started: its workspace has no session.",
	    "Name a session for the workspace, or a session_default.", NULL },
	{ ALERT_SPAWN_NODAEMON,
	    "A program was not started: its session is not running.",
	    "Start its session first, then the program.", NULL },
	{ ALERT_SPAWN_DOM0,
	    "A program was not started: the dom0 runs none of its own.",
	    "Route the workspace to a world's session.",
	    "Route the workspace to a session, or run it on the host." },
	{ ALERT_LOST,
	    "Alerts were lost: they came faster than they could be shown.",
	    "Nothing: its object names the worst code that was lost.", NULL },
	{ ALERT_NET_HOSTILE,
	    "The net VM lied to one of its devices and was stopped.",
	    "It starts again; if it does so again, suspect its image.", NULL },
	{ ALERT_NET_CRASH,
	    "The net VM's guest crashed; it starts again.",
	    "Nothing, if it comes back; if it keeps on, update by stick.",
	    "Nothing, if it comes back; if it keeps on, the log says why." },
	{ ALERT_NET_REBOOT,
	    "The net VM's guest asked to reboot; it starts again.",
	    "Nothing, if it comes back; if it keeps on, update by stick.",
	    "Nothing, if it comes back; if it keeps on, the log says why." },
	{ ALERT_NET_FILTER,
	    "The net VM's VMM made a call its filter forbids, and was killed.",
	    "Report it: a hole in the filter, or an escape.", NULL },
	{ ALERT_NET_FAILED,
	    "The net VM ended with an error; it starts again.",
	    "Nothing, if it comes back; if it keeps on, update by stick.",
	    "Nothing, if it comes back; if it keeps on, the log says why." },
	{ ALERT_NET_KILLED,
	    "The net VM was killed by a signal; it starts again.",
	    "Nothing, if it comes back; if it keeps on, update by stick.",
	    "Nothing, if it comes back; if it keeps on, the log says why." },
	{ ALERT_NET_STOPPED,
	    "The net VM stopped by itself; it starts again.",
	    "Nothing, if it comes back; if it keeps on, update by stick.",
	    "Nothing, if it comes back; if it keeps on, the log says why." },
	{ ALERT_NET_OOM,
	    "The net VM ran out of memory at its limit; it starts again.",
	    "If it keeps on, update by stick: its limit is too small.",
	    "If it keeps on, its limit is too small; the log says why." },
	{ ALERT_NET_KILL,
	    "The monitor stopped the net VM; it starts again.",
	    "Nothing, if it comes back; if it keeps on, update by stick.",
	    "Nothing, if it comes back; if it keeps on, the log says why." },
	{ ALERT_NET_BACKOFF,
	    "The net VM keeps ending; its starts now wait the longest.",
	    "No network till it stays up; if it never does, update by stick.",
	    "No network till it stays up; else the log says why." },
	{ ALERT_NET_NO_NIC,
	    "No network card: no network.",
	    "Put in listed network card, then power on.", NULL },
	{ ALERT_NET_NIC_GROUP,
	    "Network card shares IOMMU group: no network.",
	    "Move it to another slot, or turn on ACS in firmware.", NULL },
	{ ALERT_NET_NIC_UNLISTED,
	    "Network card not listed: no network.",
	    "Update by stick for a release that lists it.",
	    "Update scrotwmos for a release that lists it." },
	{ ALERT_NET_NIC_REFUSED,
	    "Network card listed as unsafe: no network.",
	    "Put in another network card.", NULL },
	{ ALERT_NET_NIC_GATE,
	    "Network card failed DMA checks: no network.",
	    "Move it to another slot, or put in another network card.", NULL },
	{ ALERT_NET_NIC_UNMEASURED,
	    "Network card not measured: no network.",
	    "F9: measure.",
	    "Update scrotwmos for a release that measured it." },
	{ ALERT_NET_NIC_IMPOSSIBLE,
	    "Kernel cannot pass network card: no network.",
	    "Put in another network card.", NULL },
	{ ALERT_NET_NIC_NO_GROUP,
	    "Network card in no IOMMU group: no network.",
	    "Turn on IOMMU (VT-d, AMD-Vi) in firmware.", NULL },
	{ ALERT_NET_NIC_NOT_HELD,
	    "Network card not held: no network.",
	    "Power off and on.", NULL },
	{ ALERT_NET_TIME_STEP,
	    "Clock stepped over 30 days by network time.",
	    "Check date and time; RTC battery may be dead.", NULL },
	{ ALERT_NET_NIC_SETUP,
	    "Network card not set up in net VM: held this boot.",
	    "Power off and on; if it stays, update by stick.",
	    "Power off and on; if it stays, update scrotwmos." },
	{ ALERT_NET_NIC_TAKEN,
	    "Network card taken by another driver: held this boot.",
	    "Power off and on.", NULL },
	{ ALERT_SLEEP_REFUSED,
	    "The machine did not sleep: the monitor refused or failed.",
	    "Sleep again with F10; the screen stays locked meanwhile.",
	    "Sleep again; the screen stays locked meanwhile." },
	{ ALERT_BATTERY_LOW,
	    "The battery is low: 15% or less, and draining.",
	    "Plug the machine in, or save your work.", NULL },
	{ ALERT_BATTERY_OFF,
	    "The battery is at 5% or less: at 3% the machine powers off.",
	    "Save your work now, or plug the machine in.", NULL },
	{ ALERT_BATTERY_UNREAD,
	    "Battery unread: level unknown, no low alert.",
	    "Plug in; save work.", NULL },
	{ ALERT_BATTERY_CAGE,
	    "Battery reader failed: level unknown, no low alert.",
	    "Plug in; save work; power off and on.", NULL },
	{ ALERT_DOM0_CRASH,
	    "The window manager crashed; the machine restarted.",
	    "Every world was stopped: work not saved in them is lost.",
	    "Every session was stopped: work not saved in them is lost." },
	{ ALERT_CURSOR_PLANE,
	    "A screen will not show the pointer on its own: no tag there.",
	    "Check who has the keys with the pointer on another screen.",
	    NULL },
	{ ALERT_DOM0_MONITOR,
	    "Monitor link broken: panels, sessions, unlock unavailable.",
	    "Save work; power off and on.", NULL },
	{ ALERT_USB_SHUT,
	    "USB authorization not off: new devices bind unasked.",
	    "Plug in no USB device; power off and on.", NULL },
	{ ALERT_GPU_HELD,
	    "A held card is no longer held: no VM gets it.",
	    GPU_FIX, NULL },
	{ ALERT_GPU_TRANSLATE,
	    "A held card's IOMMU group is not strict DMA: no VM gets it.",
	    GPU_FIX, NULL },
	{ ALERT_GPU_IRQ,
	    "A held card's interrupts are not fenced: no VM gets it.",
	    GPU_FIX, NULL },
	{ ALERT_GPU_DIRECT,
	    "A held card's IOMMU group has a direct region: no VM gets it.",
	    GPU_FIX, NULL },
	{ ALERT_GPU_RESET,
	    "A held card cannot be reset on its own: no VM gets it.",
	    GPU_FIX, NULL },
	{ ALERT_GPU_FIXED,
	    "A held card's path can hot-plug or is unreadable: no VM gets it.",
	    GPU_FIX, NULL },
	{ ALERT_GPU_GROUP,
	    "A held card shares its IOMMU group or slot: no VM gets it.",
	    GPU_FIX, NULL },
	{ ALERT_GPU_ATS,
	    "A held card has ATS on: no VM gets it.",
	    GPU_FIX, NULL },
	{ ALERT_GPU_NOT_GIVEN,
	    "A VM started with no GPU: this build cannot give its path.",
	    "It runs, drawn by its CPU; update by stick for its GPU.",
	    "It runs, drawn by its CPU; update scrotwmos for its GPU." },
	{ ALERT_GPU_SHARED_OFF,
	    "A VM has no GPU: this box fails the GPU sharing gate.",
	    "It runs, drawn by its CPU; update by stick for its GPU.",
	    "It runs, drawn by its CPU; update scrotwmos for its GPU." },
	{ ALERT_GPU_HANGS_OFF,
	    "GPU hangs no VM was named for: VMs' GPUs off until reboot.",
	    "VMs and the desktop draw by the CPU; reboot for the GPU again.",
	    NULL },
	{ ALERT_GPU_LOST,
	    "A VM's GPU process ended; the VM runs on with no GPU.",
	    "Save its work and start it again to get its GPU back.", NULL },
	{ ALERT_GPU_HANG,
	    "A session hung the GPU; the kernel reset its GPU work.",
	    "Nothing, once; three in a minute and that VM loses its GPU.",
	    NULL },
	{ ALERT_GPU_TAKEN,
	    "A VM hung the GPU too often; its GPU is off.",
	    "It runs on, drawn by its CPU; start it again for its GPU.", NULL },
	{ ALERT_SCREEN_ENDED,
	    "The screen VM ended; dom0 draws the desktop by its CPU.",
	    "Nothing: it starts again by itself, and draws once it is up.",
	    NULL },
	{ ALERT_SCREEN_BACKOFF,
	    "The screen VM keeps ending; its starts now wait the longest.",
	    "dom0 draws by its CPU till it stays up; reboot if it never does.",
	    NULL },
	{ ALERT_SCREEN_NAMED,
	    "This session's windows were up at three screen VM ends in a row.",
	    "Close it if the screen keeps ending: it may feed it bad pixels.",
	    NULL },
	{ ALERT_SCREEN_OFF_GATE,
	    "No screen VM this boot: the box fails the GPU sharing gate.",
	    "The desktop draws with the CPU: this box cannot share its GPU.",
	    NULL },
	{ ALERT_SCREEN_OFF_GPU,
	    "No screen VM this boot: no native context on the display GPU.",
	    "The desktop draws with the CPU; update by stick for its GPU.",
	    "The desktop draws with the CPU; update scrotwmos for its GPU." },
	{ ALERT_GPU_ROM_NEW,
	    "A held card's ROM is not recorded: no VM gets it.",
	    "If the card is yours, approve its ROM: F9, its row, Enter.",
	    "Nothing: byol gives no VM a whole card." },
	{ ALERT_GPU_ROM_CHANGED,
	    "A held card's ROM changed since it was approved.",
	    "If you updated its firmware, approve it: F9, its row, Enter.",
	    "Nothing: byol gives no VM a whole card." },
	{ ALERT_GPU_ROM_CHANGED_VM,
	    "A held card's ROM changed after a VM had it.",
	    "Treat that VM as hostile; power off before any approval.", NULL },
	{ ALERT_GPU_ROM_UNREAD,
	    "A held card's ROM could not be read: no VM gets it.",
	    "It stays held this boot; power off and on to read it again.",
	    NULL },
	{ ALERT_GPU_RECORD_BAD,
	    "A held card's ROM record does not open: swmdata may be tampered.",
	    "Check swmdata; if you trust the card: F9, its row, Enter.",
	    "Nothing: byol gives no VM a whole card." },
	{ ALERT_GPU_RESET_FAILED,
	    "A held card did not reset after a VM: no VM gets it.",
	    "It stays held this boot; power off and on to use it.", NULL },
	{ ALERT_GPU_SETUP_FAILED,
	    "A VM could not set up its GPU; the GPU stays held.",
	    "Start the VM again: it gets the next path.", NULL },
	{ ALERT_GPU_HAND_TAKEN,
	    "A VM's card was taken by another driver; it stays held.",
	    "Start the VM again: it gets the next path.", NULL },
	{ ALERT_GPU_FD_LIVES,
	    "A held card outlives its VM: a descriptor is still open.",
	    "It stays on vfio-pci this boot; power off and on.", NULL },
	{ ALERT_GPU_WEDGED,
	    "A held card's hand-off is stuck in the kernel.",
	    "It stays held this boot; power off and on to use it.", NULL },
	{ ALERT_GPU_HANDOFF_FAILED,
	    "A held card could not be taken or checked for a VM.",
	    "It stays held this boot; power off and on to try again.", NULL },
	{ ALERT_GPU_LEFT,
	    "A held card stays on vfio-pci: it could not be held again.",
	    "No VM gets it this boot; power off and on to hold it again.",
	    NULL },
	{ ALERT_SWMDATA_TWO,
	    "Two disks are labeled swmdata; the world did not open.",
	    "Remove the disk that is not this machine's, and power on.",
	    "Nothing: byol has no swmdata." },
	{ ALERT_SWMDATA_NONE,
	    "No disk labeled swmdata came; the world did not open.",
	    "Attach this machine's disk, and power on again.",
	    "Nothing: byol has no swmdata." },
	{ ALERT_SWMDATA_KEY,
	    "The world's key did not open swmdata.",
	    "Power on again with this world's own password.",
	    "Nothing: byol has no swmdata." },
	{ ALERT_SWMDATA_OPEN,
	    "swmdata opened but could not be mounted.",
	    "Power on the rescue world and check the disk.",
	    "Nothing: byol has no swmdata." },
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
