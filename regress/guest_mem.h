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
 * A device test's guest memory, as the driver lays it out: the vm its
 * includer declares (struct vm vm, with ram), an address in it, and the
 * ring's halfwords and words, stored released and loaded acquired as
 * the device's threads see them.  Included after vm, as two_vcpus.h is.
 */

static inline uint8_t *
gpa(uint64_t addr)
{
	return (vm.ram + addr);
}

static inline void
st16(uint64_t addr, uint16_t v)
{
	__atomic_store_n((uint16_t *)gpa(addr), v, __ATOMIC_RELEASE);
}

static inline uint16_t
ld16(uint64_t addr)
{
	return (__atomic_load_n((uint16_t *)gpa(addr), __ATOMIC_ACQUIRE));
}

static inline uint32_t
ld32(uint64_t addr)
{
	return (__atomic_load_n((uint32_t *)gpa(addr), __ATOMIC_ACQUIRE));
}
