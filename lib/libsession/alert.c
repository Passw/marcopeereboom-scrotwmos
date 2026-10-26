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
#include "lib/libsession/gpu_scrub.h"
#include "vmm/vmm_exit.h"

#include <sys/wait.h>

#include <signal.h>
#include <stdio.h>

#define LOG_DISK							\
	"Log: MOD+F3, 'dom0 init:' and 'monitor:' lines."
#define LOG_FSTAB	"Log: MOD+F3, 'dom0' and 'monitor:' lines."
#define LOG_OWN		"Log: MOD+F3, each alert's own lines."
#define LOG_SESSION	"Log: MOD+F3, 'session <name>:' lines."
#define LOG_SPAWN	"Log: MOD+F3, 'spawn_custom:' lines."
#define LOG_NET		"Log: MOD+F3, 'trunk:' and 'net:' lines."
#define LOG_UPLINK	"Log: MOD+F3, 'monitor: uplink' lines."
#define LOG_SLEEP	"Log: MOD+F3, 'sleep:' and 'monitor:' lines."
#define LOG_BATTERY	"Log: MOD+F3, 'monitor: battery' lines."
#define LOG_CRASH	"Log: /swmdata/log/boot-1.log, its 'monitor:' lines."
#define LOG_CURSOR	"Log: MOD+F3, 'cursor:' lines."
#define LOG_GPU		"Log: MOD+F3, 'gpu:' lines."
#define LOG_SCREEN	"Log: MOD+F3, 'screen:' and 'gpu:' lines."
#define LOG_VGPU							\
	"Log: MOD+F3, 'vmm-gfx <name>:', 'gpu:' and 'vgpu:' lines."
#define GPU_FIX							\
	"F9 says why; until fixed, VMs get a shared path or none."
#define GPU_SCRUB_FIX							\
	"It stays held this boot, given to no VM; F9 says why."

/* In code order; doc/installing.md has the same rows. */
static const struct alert_words	table[] = {
	{ ALERT_DISK_LINE,
	    "A disk line in the world's fstab was not mounted.",
	    "Fix the world's fstab; the rest of the world runs.",
	    LOG_FSTAB },
	{ ALERT_END_HOSTILE,
	    "A VM lied to one of its devices and was stopped.",
	    "Treat the world as compromised; do not start it again.",
	    LOG_SESSION },
	{ ALERT_END_CRASH,
	    "A VM's guest crashed.",
	    "Start it again; if it keeps crashing, rescue it.",
	    LOG_SESSION },
	{ ALERT_END_REBOOT,
	    "A VM's guest asked to reboot, and was stopped.",
	    "Start it again from its workspace.",
	    LOG_SESSION },
	{ ALERT_END_FILTER,
	    "A VM's VMM made a call its filter forbids, and was killed.",
	    "Do not start it again: a hole in the filter, or an escape.",
	    LOG_SESSION },
	{ ALERT_END_FAILED,
	    "A session ended with an error.",
	    "Start it again; the log says why it ended.",
	    LOG_SESSION },
	{ ALERT_END_KILLED,
	    "A session was killed by a signal.",
	    "Start it again; the log names the signal.",
	    LOG_SESSION },
	{ ALERT_START_FAILED,
	    "A session did not start at boot; its workspace is empty.",
	    "Fix what the log says; a program started there tries again.",
	    LOG_SESSION },
	{ ALERT_BUF_REFUSED,
	    "A session sent or kept frame buffers past dom0's checks.",
	    "Suspect its world: its frames are copied from now on.",
	    LOG_SESSION },
	{ ALERT_BUF_NOMEM,
	    "dom0 could not make a session's frame buffers.",
	    "Free memory: its frames are copied until the screen changes.",
	    LOG_SESSION },
	{ ALERT_SPAWN_NOSESSION,
	    "A program was not started: its workspace has no session.",
	    "Name a session for the workspace, or a session_default.",
	    LOG_SPAWN },
	{ ALERT_SPAWN_NODAEMON,
	    "A program was not started: its session is not running.",
	    "Its 'session <name>:' lines say why it will not start.",
	    LOG_SPAWN },
	{ ALERT_SPAWN_DOM0,
	    "A program was not started: the dom0 runs none of its own.",
	    "Route the workspace to a world's session.",
	    LOG_SPAWN },
	{ ALERT_LOST,
	    "Alerts were lost: they came faster than they could be shown.",
	    "Read the log: each alert's cause is there, lost or not.",
	    LOG_OWN },
	{ ALERT_NET_HOSTILE,
	    "The net VM lied to one of its devices and was stopped.",
	    "It starts again; if it does so again, suspect its image.",
	    LOG_NET },
	{ ALERT_NET_CRASH,
	    "The net VM's guest crashed; it starts again.",
	    "Nothing, if it comes back; else read the log.",
	    LOG_NET },
	{ ALERT_NET_REBOOT,
	    "The net VM's guest asked to reboot; it starts again.",
	    "Nothing, if it comes back; else read the log.",
	    LOG_NET },
	{ ALERT_NET_FILTER,
	    "The net VM's VMM made a call its filter forbids, and was killed.",
	    "Report it: a hole in the filter, or an escape.",
	    LOG_NET },
	{ ALERT_NET_FAILED,
	    "The net VM ended with an error; it starts again.",
	    "Nothing, if it comes back; the log says why it ended.",
	    LOG_NET },
	{ ALERT_NET_KILLED,
	    "The net VM was killed by a signal; it starts again.",
	    "Nothing, if it comes back; the log names the signal.",
	    LOG_NET },
	{ ALERT_NET_STOPPED,
	    "The net VM stopped by itself; it starts again.",
	    "Nothing, if it comes back; its 'net:' lines say why.",
	    LOG_NET },
	{ ALERT_NET_KILL,
	    "The monitor stopped the net VM; it starts again.",
	    "Nothing, if it comes back; its 'trunk:' line says why.",
	    LOG_NET },
	{ ALERT_NET_BACKOFF,
	    "The net VM keeps ending; its starts now wait the longest.",
	    "Read the log: the network is down until it stays up.",
	    LOG_NET },
	{ ALERT_NET_UPLINK_GONE,
	    "The uplink NIC went away; the clients have no network.",
	    "Plug it back in: it is taken again, under any name.",
	    LOG_UPLINK },
	{ ALERT_NET_UPLINK_REFUSED,
	    "Another NIC holds the uplink's name; it was not taken.",
	    "Unplug it and plug the uplink in; or power off and on.",
	    LOG_UPLINK },
	{ ALERT_NET_UPLINK_ABSENT,
	    "The uplink NIC is absent, or cannot be taken again: no network.",
	    "Attach an uplink NIC, then power off and on.",
	    LOG_UPLINK },
	{ ALERT_NET_UPLINK_NOTTAKEN,
	    "The uplink NIC is back but could not be taken.",
	    "The log says why; fix that, and it is tried again.",
	    LOG_UPLINK },
	{ ALERT_SLEEP_REFUSED,
	    "The machine did not sleep: the monitor refused or failed.",
	    "The log says why; the screen stays locked.",
	    LOG_SLEEP },
	{ ALERT_BATTERY_LOW,
	    "The battery is low: 15% or less, and draining.",
	    "Plug the machine in, or save your work.",
	    LOG_BATTERY },
	{ ALERT_BATTERY_OFF,
	    "The battery is at 5% or less: at 3% the machine powers off.",
	    "Save your work now, or plug the machine in.",
	    LOG_BATTERY },
	{ ALERT_DOM0_CRASH,
	    "The window manager crashed; the machine restarted.",
	    "Every world was stopped: work not saved in them is lost.",
	    LOG_CRASH },
	{ ALERT_CURSOR_PLANE,
	    "A screen will not show the pointer on its own: no tag there.",
	    "Check who has the keys with the pointer on another screen.",
	    LOG_CURSOR },
	{ ALERT_GPU_HELD,
	    "A held GPU is no longer held: no VM gets it.",
	    GPU_FIX, LOG_GPU },
	{ ALERT_GPU_TRANSLATE,
	    "A held GPU's IOMMU group is not strict DMA: no VM gets it.",
	    GPU_FIX, LOG_GPU },
	{ ALERT_GPU_IRQ,
	    "A held GPU's interrupts are not fenced: no VM gets it.",
	    GPU_FIX, LOG_GPU },
	{ ALERT_GPU_DIRECT,
	    "A held GPU's IOMMU group has a direct region: no VM gets it.",
	    GPU_FIX, LOG_GPU },
	{ ALERT_GPU_RESET,
	    "A held GPU cannot be reset on its own: no VM gets it.",
	    GPU_FIX, LOG_GPU },
	{ ALERT_GPU_FIXED,
	    "A held GPU's path can hot-plug or is unreadable: no VM gets it.",
	    GPU_FIX, LOG_GPU },
	{ ALERT_GPU_GROUP,
	    "A held GPU shares its IOMMU group or slot: no VM gets it.",
	    GPU_FIX, LOG_GPU },
	{ ALERT_GPU_ATS,
	    "A held GPU has ATS on: no VM gets it.",
	    GPU_FIX, LOG_GPU },
	{ ALERT_GPU_NOT_GIVEN,
	    "A VM started with no GPU: this build cannot give its path.",
	    "It runs, drawn by its CPU; F9 shows the path it would get.",
	    LOG_GPU },
	{ ALERT_GPU_SHARED_OFF,
	    "A VM has no GPU: this box fails the GPU sharing gate.",
	    "It runs, drawn by its CPU; F9 shows the path it would get.",
	    LOG_GPU },
	{ ALERT_GPU_HANGS_OFF,
	    "GPU hangs no VM was named for: VMs' GPUs off until reboot.",
	    "VMs and the desktop are drawn by the CPU; F9 lists the hangs.",
	    LOG_GPU },
	{ ALERT_GPU_LOST,
	    "A VM's GPU process ended; the VM runs on with no GPU.",
	    "Save its work and start it again to get its GPU back.",
	    LOG_VGPU },
	{ ALERT_GPU_HANG,
	    "A session hung the GPU; the kernel reset its GPU work.",
	    "Three in a minute and a VM loses its GPU; F9 lists hangs.",
	    LOG_GPU },
	{ ALERT_GPU_TAKEN,
	    "A VM hung the GPU too often; its GPU is off.",
	    "It runs on, drawn by its CPU; start it again for its GPU.",
	    LOG_GPU },
	{ ALERT_SCREEN_ENDED,
	    "The screen VM ended; dom0 draws the desktop by its CPU.",
	    "Nothing: it starts again by itself, and draws once it is up.",
	    LOG_SCREEN },
	{ ALERT_SCREEN_BACKOFF,
	    "The screen VM keeps ending; its starts now wait the longest.",
	    "Read the log: dom0 draws by its CPU until it stays up.",
	    LOG_SCREEN },
	{ ALERT_SCREEN_NAMED,
	    "This session's windows were up at three screen VM ends in a row.",
	    "Close it if the screen keeps ending: it may feed it bad pixels.",
	    LOG_SCREEN },
	{ ALERT_SCREEN_OFF_GATE,
	    "No screen VM this boot: the box fails the GPU sharing gate.",
	    "The desktop draws with the CPU until reboot; F9 shows the gate.",
	    LOG_SCREEN },
	{ ALERT_SCREEN_OFF_GPU,
	    "No screen VM this boot: no native context on the display GPU.",
	    "The desktop draws with the CPU until reboot; F9 shows the paths.",
	    LOG_SCREEN },
	{ ALERT_GPU_SCRUB(SCRUB_W_SIGNATURE),
	    "A held GPU was not wiped: the scrub image is not signed.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_HANDOFF),
	    "A held GPU was not wiped: its hand-off to the scrub failed.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_SETUP),
	    "A held GPU was not wiped: the scrub VM could not set it up.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_DEVICE),
	    "A held GPU had a device error while it was wiped.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_TIMEOUT),
	    "A held GPU's wipe did not finish in time.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_CRASH),
	    "A held GPU's scrub VM crashed.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_MALFORMED),
	    "A held GPU's scrub VM sent a malformed report.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_GUEST),
	    "A held GPU's scrub VM could not wipe all of its memory.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_SIZE),
	    "A held GPU's memory size is not its table row's.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_MISMATCH),
	    "A held GPU's memory did not read back what the wipe wrote.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_CHALLENGE),
	    "A held GPU's memory failed the monitor's spot check.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_SCRATCH),
	    "A held GPU's scratch registers did not read back.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_REMAINDER),
	    "A held GPU keeps more memory than its table row allows.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_RESET),
	    "A held GPU did not reset after its wipe.",
	    GPU_SCRUB_FIX, LOG_GPU },
	{ ALERT_GPU_SCRUB(SCRUB_W_LEFT),
	    "A held GPU stays on vfio-pci: it could not be held again.",
	    "No VM gets it this boot; power off and on to hold it again.",
	    LOG_GPU },
	{ ALERT_GPU_ROM_NEW,
	    "A held GPU's ROM is not recorded: no VM gets it.",
	    "Check the GPU, then approve its ROM in F9 with Enter.",
	    LOG_GPU },
	{ ALERT_GPU_ROM_CHANGED,
	    "A held GPU's ROM changed since it was approved.",
	    "If you updated its firmware, approve it in F9; else keep it.",
	    LOG_GPU },
	{ ALERT_GPU_ROM_CHANGED_VM,
	    "A held GPU's ROM changed after a VM had it.",
	    "Treat that VM as hostile; power off before any approval.",
	    LOG_GPU },
	{ ALERT_GPU_ROM_UNREAD,
	    "A held GPU's ROM could not be read: no VM gets it.",
	    "It stays held this boot; the log says why.",
	    LOG_GPU },
	{ ALERT_GPU_RECORD_BAD,
	    "A held GPU's ROM record does not open: swmdata may be tampered.",
	    "Check swmdata; approve the ROM again in F9 if you trust it.",
	    LOG_GPU },
	{ ALERT_GPU_RESET_FAILED,
	    "A held GPU did not reset after a VM: no VM gets it.",
	    "It stays held this boot; power off and on to use it.",
	    LOG_GPU },
	{ ALERT_GPU_SETUP_FAILED,
	    "A VM could not set up its GPU; the GPU stays held.",
	    "Start the VM again: it gets the next path.",
	    LOG_GPU },
	{ ALERT_GPU_HAND_TAKEN,
	    "A VM's GPU was taken by another driver; it stays held.",
	    "Start the VM again: it gets the next path.",
	    LOG_GPU },
	{ ALERT_GPU_FD_LIVES,
	    "A held GPU outlives its VM: a descriptor is still open.",
	    "It stays on vfio-pci this boot; power off and on.",
	    LOG_GPU },
	{ ALERT_GPU_WEDGED,
	    "A held GPU's hand-off is stuck in the kernel.",
	    "It stays held this boot; power off and on to use it.",
	    LOG_GPU },
	{ ALERT_SWMDATA_TWO,
	    "Two disks are labelled swmdata; the world did not open.",
	    "Remove the disk that is not this machine's, and power on.",
	    LOG_DISK },
	{ ALERT_SWMDATA_NONE,
	    "No disk labelled swmdata came; the world did not open.",
	    "Attach this machine's disk, and power on again.",
	    LOG_DISK },
	{ ALERT_SWMDATA_KEY,
	    "The world's key did not open swmdata.",
	    "Power on again with this world's own password.",
	    LOG_DISK },
	{ ALERT_SWMDATA_OPEN,
	    "swmdata opened but could not be mounted.",
	    "Power on the rescue world and check the disk.",
	    LOG_DISK },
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
	else if (!alert_obj_is_gpu(code))
		(void)snprintf(buf, len, "object %08X", (unsigned)object);
	else if ((object & ALERT_GPU_OBJ_INDEX) == ALERT_GPU_OBJ_INDEX)
		(void)snprintf(buf, len, "gpu %u, see F9",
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
alert_for_end(int vm, int status)
{
	/*
	 * A VM's VMM dies of SIGSYS only by its own seccomp filter
	 * (vmm/seccomp_vmm.c): a hole in the filter, or an escape.
	 */
	if (WIFSIGNALED(status))
		return (vm && WTERMSIG(status) == SIGSYS ? ALERT_END_FILTER :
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
alert_for_trunk_end(int killed, int status)
{
	/*
	 * The monitor's kill only when it caused the end: a VMM already
	 * dead of its own -- a crash, its filter -- is that, first.
	 */
	if (killed && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL)
		return (ALERT_NET_KILL);
	switch (alert_for_end(1, status)) {
	case ALERT_END_HOSTILE:	return (ALERT_NET_HOSTILE);
	case ALERT_END_CRASH:	return (ALERT_NET_CRASH);
	case ALERT_END_REBOOT:	return (ALERT_NET_REBOOT);
	case ALERT_END_FILTER:	return (ALERT_NET_FILTER);
	case ALERT_END_FAILED:	return (ALERT_NET_FAILED);
	case ALERT_END_KILLED:	return (ALERT_NET_KILLED);
	default:		return (ALERT_NET_STOPPED);
	}
}
