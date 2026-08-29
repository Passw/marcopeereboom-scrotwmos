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
 * test_vmm_halt — the halt reaches a guest that never exits.
 *
 * A two-byte guest, jmp $, spins with no I/O and no MMIO, so KVM_RUN
 * never returns on its own.  A second thread calls vm_halt() the way
 * the device model does, and vm_run() must come back with the halt's
 * verdict: hostile is 2, a departed peer is a clean 0.  The -t
 * deadline goes through the same loop as a signal: a clean 0 too.
 * Needs /dev/kvm and x86_64; the run sits under a watchdog.
 */

#include "vmm/vmm.h"

#include <sys/ioctl.h>

#include <err.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define RAM_SIZE	(16ULL << 20)
#define SPIN_GPA	0x1000ULL	/* where jmp $ lives */
#define KICK_MS		200		/* let the guest spin first */
#define WATCHDOG_S	30

static int	failures;
static int	tests;

#define CHECK(cond, name) do {						\
	tests++;							\
	if (!(cond)) {							\
		fprintf(stderr, "FAIL: %s\n", (name));			\
		failures++;						\
	} else {							\
		fprintf(stderr, "  ok: %s\n", (name));			\
	}								\
} while (0)

/* main.c's side: the signal that ends the guest. */
volatile sig_atomic_t vmm_stop;

static void
stop_handler(int sig)
{
	vmm_stop = sig;
}

struct kick {
	struct vm	*vm;
	int		 why;
};

static void *
kicker(void *arg)
{
	struct kick	*k = arg;

	(void)poll(NULL, 0, KICK_MS);
	if (k->why != 0)
		vm_halt(k->vm, k->why);
	else
		(void)alarm(1);
	return (NULL);
}

/* A VM whose one vcpu spins at SPIN_GPA forever. */
static void
spinning_vm(struct vm *vm)
{
	struct kvm_regs	regs;

	if (vm_create(vm, RAM_SIZE) != 0)
		errx(1, "vm_create");
	if (arch_vcpu_init(vm) != 0)
		errx(1, "arch_vcpu_init");
	vm->ram[SPIN_GPA] = 0xeb;	/* jmp $ */
	vm->ram[SPIN_GPA + 1] = 0xfe;
	if (ioctl(vm->vcpu_fd, KVM_GET_REGS, &regs) != 0)
		err(1, "KVM_GET_REGS");
	regs.rip = SPIN_GPA;
	if (ioctl(vm->vcpu_fd, KVM_SET_REGS, &regs) != 0)
		err(1, "KVM_SET_REGS");
}

/*
 * Run the spinning guest, kick it from another thread, return
 * vm_run's verdict.  The kicker is created with the vcpu's signals
 * blocked, as the device model's io thread is, so a signal can only
 * land on the thread inside KVM_RUN.
 */
static int
run_kicked(int why)
{
	struct vm	vm;
	struct kick	k;
	sigset_t	set, old;
	pthread_t	t;
	int		rv;

	spinning_vm(&vm);
	vmm_halt = 0;
	vmm_stop = 0;
	k.vm = &vm;
	k.why = why;
	sigemptyset(&set);
	sigaddset(&set, SIGALRM);
	sigaddset(&set, SIGUSR1);
	(void)pthread_sigmask(SIG_BLOCK, &set, &old);
	rv = pthread_create(&t, NULL, kicker, &k);
	(void)pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (rv != 0)
		errx(1, "pthread_create");
	rv = vm_run(&vm);
	(void)pthread_join(t, NULL);
	return (rv);
}

int
main(void)
{
	struct sigaction	sa;

	if (access("/dev/kvm", R_OK | W_OK) != 0) {
		fprintf(stderr, "SKIP: no /dev/kvm\n");
		return (0);
	}
	(void)alarm(WATCHDOG_S);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = stop_handler;
	if (sigaction(SIGALRM, &sa, NULL) != 0)
		err(1, "sigaction");

	CHECK(run_kicked(VMM_HALT_HOSTILE) == VMM_HALT_HOSTILE,
	    "halt: hostile reaches a spinning guest, verdict 2");
	CHECK(run_kicked(VMM_HALT_PEER) == 0,
	    "halt: a departed peer reaches a spinning guest, verdict 0");
	(void)alarm(WATCHDOG_S);
	CHECK(run_kicked(0) == 0 && vmm_stop == SIGALRM,
	    "halt: the deadline signal reaches a spinning guest, verdict 0");

	fprintf(stderr, "--- %d/%d passed ---\n", tests - failures, tests);
	return (failures != 0);
}
