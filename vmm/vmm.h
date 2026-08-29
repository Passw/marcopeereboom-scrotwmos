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

#ifndef _VMM_H_
#define _VMM_H_

#include <linux/kvm.h>

#include <signal.h>
#include <stdint.h>
#include <stddef.h>

#define VMM_RAM_SIZE	(512ULL << 20)

struct vm {
	int		 kvm_fd;
	int		 vm_fd;
	int		 vcpu_fd;
	struct kvm_run	*run;
	size_t		 run_size;
	uint8_t		*ram;		/* guest physical 0.. */
	size_t		 ram_size;
};

extern volatile sig_atomic_t vmm_deadline;

/* kvm.c — arch-independent KVM plumbing. */
int	vm_create(struct vm *vm, size_t ram_size);
int	vm_run(struct vm *vm);

/* arch backend. */
int	arch_vm_init(struct vm *vm);
int	arch_load_kernel(struct vm *vm, const char *path, const char *cmdline);
int	arch_vcpu_init(struct vm *vm);
/* Returns 0 = handled, 1 = clean guest exit, -1 = fatal. */
int	arch_handle_exit(struct vm *vm);

#endif
