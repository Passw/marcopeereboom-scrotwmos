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
 * gfxvm_fuzz -- the gfx VM's /init for check-gfx-fuzz's gfx VM leg
 * (regress/test_gfxvm_fuzz.sh; doc/design-gfx-vm.md), static, in
 * an initramfs appended to the gfxvm blob in place of the agent: no
 * trunk, no client.  It mounts what the kernel and the fuzzer need,
 * waits for a slot's virtio-gpu render node, whose native context dom0's
 * slot vmm-gfx serves, and runs fuzz_vgfx_race's gfx VM build by the
 * musl loader the initramfs carries, at GFXVM_FUZZ_SEED and
 * GFXVM_FUZZ_RUNS, from /corpus, as regress/gfx_fuzz.sh runs dom0's.
 * Its lines go to the console; then
 *
 *	gfxvm_fuzz: fuzz_vgfx_race exit N
 *
 * or "gfxvm_fuzz: FAIL <step>", and the gfx VM powers off.
 */

#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define GFXVM_FUZZ_SEED		"-seed=1"
#define GFXVM_FUZZ_RUNS		"-runs=2000"	/* as gfx_fuzz.sh's RUNS */
#define GFXVM_FUZZ_NODE_MS	10000		/* the slot devices' probe */
#define GFXVM_FUZZ_LOADER	"/lib/ld-musl-x86_64.so.1"

static void __attribute__((__noreturn__))
end(const char *fail, int st)
{
	if (fail != NULL)
		printf("gfxvm_fuzz: FAIL %s: %s\n", fail, strerror(errno));
	else
		printf("gfxvm_fuzz: fuzz_vgfx_race exit %d\n", st);
	fflush(stdout);
	sync();
	(void)reboot(RB_POWER_OFF);
	for (;;)
		pause();
}

int
main(void)
{
	char	*const argv[] = { (char *)"ld", (char *)"--library-path",
		    (char *)"/lib", (char *)"/fuzz_vgfx_race",
		    (char *)GFXVM_FUZZ_SEED, (char *)GFXVM_FUZZ_RUNS,
		    (char *)"-max_len=65536", (char *)"-timeout=60",
		    (char *)"-artifact_prefix=/out/", (char *)"/out/corpus",
		    (char *)"/corpus", NULL };
	char	*const envp[] = { NULL };
	pid_t	 pid;
	int	 i, st;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC,
	    NULL) != 0)
		end("mount /proc", 0);
	if ((mkdir("/sys", 0555) != 0 && errno != EEXIST) ||
	    mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC,
	    NULL) != 0)
		end("mount /sys", 0);
	if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID | MS_NOEXEC,
	    NULL) != 0 && errno != EBUSY)
		end("mount /dev", 0);
	/* The fuzzer's root goes over /tmp; its corpus and artifacts not. */
	if ((mkdir("/tmp", 01777) != 0 && errno != EEXIST) ||
	    (mkdir("/out", 0700) != 0 && errno != EEXIST) ||
	    (mkdir("/out/corpus", 0700) != 0 && errno != EEXIST))
		end("mkdir", 0);
	for (i = 0; i < GFXVM_FUZZ_NODE_MS / 10 &&
	    access("/dev/dri/renderD128", F_OK) != 0; i++)
		(void)poll(NULL, 0, 10);
	if (access("/dev/dri/renderD128", F_OK) != 0)
		end("no slot device's render node", 0);
	if ((pid = fork()) < 0)
		end("fork", 0);
	if (pid == 0) {
		(void)execve(GFXVM_FUZZ_LOADER, argv, envp);
		printf("gfxvm_fuzz: FAIL exec %s: %s\n", GFXVM_FUZZ_LOADER,
		    strerror(errno));
		_exit(127);
	}
	while (waitpid(pid, &st, 0) != pid)
		if (errno != EINTR)
			end("waitpid", 0);
	end(NULL, WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
}
