#
# Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
#
# Permission to use, copy, modify, and distribute this software for any
# purpose with or without fee is hereby granted, provided that the above
# copyright notice and this permission notice appear in all copies.
#
# THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
# WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
# MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
# ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
# WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
# ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
# OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
#

#
# mk/guestrd.mk -- the initramfs a host kernel boots our agent from,
# made by make guestrd.
#
#     make guestrd GUESTRD_KERNEL=/boot/vmlinuz-6.12.1_1 GUESTRD=guest.cpio
#
# A distro kernel is modular: the virtio drivers and the filesystem our
# disk carries are files under /lib/modules, and a guest that boots it
# must bring them.  The archive holds the static agent as /init, the
# kernel version it is for in /modules.kernel, and the modules our
# devices need with all modules.dep says they need, plain (the kernel
# may not read the distro's compression), in load order in
# /modules.list, for the agent to insert before it looks for a device.
# The console node is the kernel's own: a distro kernel's built-in
# initramfs (usr/default_cpio_list) has /dev/console, and this archive
# unpacks over it.
#
# The kernel is the input: its version comes out of the bzImage's own
# header, so only that version's modules are packed.  GUESTRD_BASE is
# the tree /lib/modules is under, the root by default.  Each step is a
# target with its stamp in GUESTRD_STAMPS; a step that fails leaves
# none, and make guestrd again starts there.
#

GUESTRD_MK := $(lastword $(MAKEFILE_LIST))
TOP := $(abspath $(dir $(GUESTRD_MK))..)
BUILDDIR ?= $(TOP)/build

GUESTRD ?=
GUESTRD_KERNEL ?=
GUESTRD_AGENT ?= $(BUILDDIR)/agent/scrotwmd
GUESTRD_BASE ?=
GUESTRD_MODULES = virtio_mmio virtio_blk virtio_console xfs

ifeq ($(strip $(GUESTRD)),)
$(error guestrd: no GUESTRD (make guestrd GUESTRD_KERNEL=<bzImage> GUESTRD=<out>))
endif
ifeq ($(strip $(GUESTRD_KERNEL)),)
$(error guestrd: no GUESTRD_KERNEL (make guestrd GUESTRD_KERNEL=<bzImage> GUESTRD=<out>))
endif
ifneq ($(words $(GUESTRD) $(GUESTRD_KERNEL) $(GUESTRD_AGENT) x$(GUESTRD_BASE)),4)
$(error guestrd: a name with a space in it)
endif
GRD_OUT := $(shell realpath -m -- '$(GUESTRD)')
GRD_KERNEL := $(shell realpath -m -- '$(GUESTRD_KERNEL)')
GRD_BASE := $(if $(GUESTRD_BASE),$(shell realpath -m -- '$(GUESTRD_BASE)'))
ifneq ($(wildcard $(GRD_OUT)/.),)
$(error guestrd: $(GUESTRD) is a directory)
endif
GUESTRD_STAMPS ?= $(BUILDDIR)/guestrd$(GRD_OUT)
GS := $(GUESTRD_STAMPS)

.PHONY: guestrd FORCE
guestrd: $(GRD_OUT)
FORCE:

$(GS):
	mkdir -p $@

$(GRD_KERNEL):
	@echo "guestrd: cannot read $(GUESTRD_KERNEL)" >&2; exit 1
$(GUESTRD_AGENT):
	@echo "guestrd: no agent at $(GUESTRD_AGENT) (make agent)" >&2; exit 1

#
# The kernel's version, from its header (the x86 boot protocol,
# Documentation/arch/x86/boot.rst): the boot flag 0xaa55 at 0x1fe and
# "HdrS" at 0x202 say it is a bzImage; the u16 at 0x20e, when not zero,
# is the offset from 0x200 of the version string, whose first word is
# what uname -r says.  That word is a directory and a path in the
# archive, so it is held to the characters a release carries.
#
$(GS)/kver: $(GRD_KERNEL) | $(GS)
	@k=$(GRD_KERNEL); \
	    [ -r $$k ] || { echo "guestrd: cannot read $$k" >&2; exit 1; }; \
	    [ $$(wc -c < $$k) -ge 528 ] && \
	    [ "$$(od -An -tx1 -j 510 -N 2 $$k | tr -d ' \n')" = 55aa ] && \
	    [ "$$(od -An -c -j 514 -N 4 $$k | tr -d ' \n')" = HdrS ] || \
	    { echo "guestrd: $$k: not a bzImage" >&2; exit 1; }; \
	    set -- $$(od -An -tu1 -j 526 -N 2 $$k); o=$$(($$1 + $$2 * 256)); \
	    [ $$o -gt 0 ] && [ $$((512 + o)) -lt $$(wc -c < $$k) ] || \
	    { echo "guestrd: $$k: no kernel version in its header" >&2; \
	    exit 1; }; \
	    v=$$(dd if=$$k bs=1 skip=$$((512 + o)) count=128 2>/dev/null | \
	    tr '\0' '\n' | head -n 1 | cut -d' ' -f1); \
	    case $$v in ''|*[!A-Za-z0-9_.+-]*|.*|-*) \
	    echo "guestrd: $$k: '$$v' is not a kernel version" >&2; \
	    exit 1 ;; esac; \
	    printf '%s\n' "$$v" > $@.tmp; \
	    cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@

#
# The module closure, in load order, each once: kmod resolves it from
# modules.dep, dependencies first, one "insmod <file>" a module ("builtin
# <name>" for one the kernel carries, and none to pack).  A module it
# cannot resolve, cannot read, or has no tool to unpack ends the build,
# named.  An empty closure is a kernel with all four built in.  Asked
# each make, as modules.dep is not known until the version is; written
# only when it changes.  Each file is named whole, so a new version or
# GUESTRD_BASE changes the stamp.
#
$(GS)/modules: $(GS)/kver FORCE
	@v=$$(cat $(GS)/kver); d=$(GRD_BASE)/lib/modules/$$v; \
	    [ -f $$d/modules.dep ] || \
	    { echo "guestrd: no $$d/modules.dep" >&2; exit 1; }; \
	    : > $@.dep; for m in $(GUESTRD_MODULES); do \
	    modprobe $(if $(GRD_BASE),-d $(GRD_BASE)) -S $$v --show-depends \
	    $$m >> $@.dep || { echo "guestrd: cannot resolve $$m for $$v" >&2; \
	    exit 1; }; done; \
	    sed -n 's/^insmod \([^ ]*\).*/\1/p' $@.dep | \
	    awk '!s[$$0]++' > $@.tmp; rm -f $@.dep; \
	    while read -r m; do case $$m in $$d/*.ko) u=cat ;; \
	    $$d/*.ko.zst) u=zstd ;; $$d/*.ko.xz) u=xz ;; $$d/*.ko.gz) u=gzip ;; \
	    *) echo "guestrd: $$m: not a module format packed here" >&2; \
	    exit 1 ;; esac; [ -r $$m ] || \
	    { echo "guestrd: cannot read $$m" >&2; exit 1; }; \
	    command -v $$u > /dev/null || \
	    { echo "guestrd: $$m: no $$u to unpack it" >&2; exit 1; }; \
	    done < $@.tmp; \
	    cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@

#
# The tree the archive packs, made whole again when anything in it
# changes, then stamped.  A module goes in plain, unpacked by the tool
# for its format.  Every mtime is the epoch and every owner root, so the
# same inputs give the same archive.  The modules the last make found
# are prerequisites while they exist; one gone is the modules step's to
# name.
#
$(GS)/tree: $(GS)/kver $(GS)/modules $(GUESTRD_AGENT) \
    $(wildcard $(file < $(GS)/modules)) $(GUESTRD_MK)
	@[ -x $(GUESTRD_AGENT) ] || \
	    { echo "guestrd: no agent at $(GUESTRD_AGENT)" >&2; exit 1; }
	@v=$$(cat $(GS)/kver); d=$(GRD_BASE)/lib/modules/$$v; \
	    t=$@.d; rm -rf $$t && mkdir -p $$t/dev $$t/proc $$t/mnt && \
	    install -m 0755 $(GUESTRD_AGENT) $$t/init && \
	    printf '%s\n' "$$v" > $$t/modules.kernel && : > $$t/modules.list && \
	    while read -r m; do p=$${m#$$d/}; p=$${p%.zst}; p=$${p%.xz}; \
	    p=$${p%.gz}; mkdir -p $$t/lib/modules/$$v/$$(dirname $$p) && \
	    case $$m in \
	    *.ko) cat $$m ;; \
	    *.zst) zstd -q -d -c $$m ;; \
	    *.xz) xz -d -c $$m ;; \
	    *.gz) gzip -d -c $$m ;; \
	    esac > $$t/lib/modules/$$v/$$p || \
	    { echo "guestrd: cannot unpack $$m" >&2; exit 1; }; \
	    echo /lib/modules/$$v/$$p >> $$t/modules.list; \
	    done < $(GS)/modules && \
	    find $$t -type d -exec chmod 0755 {} + && \
	    find $$t -type f ! -name init -exec chmod 0644 {} + && \
	    find $$t -exec touch -h -d @0 {} + && touch $@

#
# The archive, its entries in one order.  The list is a file of its
# own, so a find or a sort that fails stops the build and packs nothing
# short.
#
$(GRD_OUT): $(GS)/tree
	rm -f $@.tmp
	cd $(GS)/tree.d && find . ! -name . -printf '%P\n' > $(GS)/list
	LC_ALL=C sort -o $(GS)/list $(GS)/list
	cd $(GS)/tree.d && cpio -o -H newc -R 0:0 --reproducible --quiet \
	    < $(GS)/list > $@.tmp
	mv $@.tmp $@
	@v=$$(cat $(GS)/kver); \
	    echo "guestrd: $@: $$(wc -c < $@) bytes for $$v, modules:" \
	    $$(sed "s:^$(GRD_BASE)/lib/modules/$$v/::" $(GS)/modules)
