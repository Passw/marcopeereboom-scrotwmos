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
# mk/chroot.mk -- a build in a build root: the musl root or the glibc root.
#
# The Makefile includes it for root_chroot, and runs it as a make of its
# own for a build, root_build: the make that runs that sees a make, so it
# shows the build's output as it comes (no -O holds it), and a make -n
# there prints the build and runs nothing.
#

# $(2), run in the build root $(1) (the Makefile's musl root or glibc
# root), this tree at /scrotwmos and the kernel's /dev, /proc and /sys
# bound in, as the build has always had them.  Each bind is made
# private, so nothing mounted under it reaches the host.  The trap is
# armed before the first bind and each bind noted as it is made, so a
# failure part way unbinds them all.  A bind already there is another
# build's, running in the same root, or a crashed run's: refused, never
# built against.  One build in a root at a time.
# The build is upstream's code, every pin's build files and tools, so it
# runs as BUILD_UID, a uid of no one's on the host, never root, and the
# tree is bound read-only: one hostile package or tarball cannot rewrite
# the pins, the checks or the checkout.  It writes only $(3), the tree's
# own directory in the root, made its own first.
# LD_PRELOAD off: spectrwm's libswmhack must not ride into the build.
# The make in the root takes its jobs from this make's jobserver, not
# its own -j(nproc) beside the kernels': its fifo is bound in at its own
# path, and the build's group may read and write it.  This shell holds
# it open, both ends, until the build ends: the make in the root opens
# it at its start, and a fifo's open waits for its other end, which a
# make that died no longer holds -- the build would wait there forever,
# the root's lock held.  So a build whose make died still runs to its
# end, on its own job, and frees the lock.  The fifo is this make's,
# gone when it ends; a build in another root may still use it, so its
# group is not put back.  At worst a build there takes or adds tokens:
# this make's job count, never a file.
# This shell opens the fifo at $(1).build-jobs, bound there, not at its
# own path: a shell's <> opens with O_CREAT, and fs.protected_fifos
# (Ubuntu's default 1) refuses root that open of a fifo it does not own
# in a sticky directory, /tmp, where make makes it.  The root's parent
# is the build user's, not sticky.
BUILD_UID = 400000
root_chroot = mkdir -p $(DLCACHE) && \
	sudo -n env TREE_LEVEL='$(TREE_LEVEL)' MAKEFLAGS='$(filter -j% \
	--jobserver-auth=fifo:%,$(MAKEFLAGS))' sh -euc ' \
	mounted=; fifo=; root=$$1; \
	cleanup() { for m in $$mounted; do umount "$$m" 2>/dev/null || \
	    umount -l "$$m" 2>/dev/null || :; done; \
	    [ -z "$$fifo" ] || rm -f "$$root$$fifo" "$$root.build-jobs"; }; \
	trap cleanup EXIT INT TERM; \
	exec 9> "$$1.build-lock"; \
	flock -n 9 || { echo "$$1: another build is in this root:" \
	    "waiting for it" >&2; flock 9; }; \
	for p in "$$2:/scrotwmos" "$$5:/dl" /dev:/dev /proc:/proc /sys:/sys; do \
		d="$$1$${p\#*:}"; \
		mkdir -p "$$d"; \
		! mountpoint -q "$$d" || { echo "$$d is mounted, and" \
		    "no build holds the root: a killed build left it:" \
		    "unmount it" >&2; exit 1; }; \
		mount --bind "$${p%:*}" "$$d"; \
		mounted="$$d $$mounted"; \
		mount --make-private "$$d"; \
	done; \
	mount -o remount,bind,ro "$$1/scrotwmos"; \
	mount -o remount,bind,ro "$$1/dl"; \
	case "$${MAKEFLAGS:-}" in (*--jobserver-auth=fifo:*) \
		fifo=$${MAKEFLAGS\#\#*--jobserver-auth=fifo:}; \
		fifo=$${fifo%% *}; \
		chgrp $(BUILD_UID) "$$fifo"; chmod 0660 "$$fifo"; \
		: > "$$1$$fifo"; \
		mount --bind "$$fifo" "$$1$$fifo"; \
		mounted="$$1$$fifo $$mounted"; \
		: > "$$1.build-jobs"; \
		mount --bind "$$fifo" "$$1.build-jobs"; \
		mounted="$$1.build-jobs $$mounted"; \
		exec 8<> "$$1.build-jobs" ;; esac; \
	install -d "$$1$$4"; \
	chown -R -h $(BUILD_UID):$(BUILD_UID) "$$1$$4"; \
	chroot --userspec=$(BUILD_UID):$(BUILD_UID) \
	    --groups=$(BUILD_UID) "$$1" /bin/sh -euc "unset LD_PRELOAD; \
	    export HOME=/tmp; cd /scrotwmos; $$3" 8>&-' \
	sh $(1) $(CURDIR) '$(2)' $(3) $(DLCACHE)

# The Makefile's root_build runs this, ROOT_DIR, ROOT_CMD and ROOT_TBD
# root_chroot's three, DLCACHE and TREE_LEVEL the Makefile's own.
ifneq ($(ROOT_DIR),)
root-build:
	@$(call root_chroot,$(ROOT_DIR),$(ROOT_CMD),$(ROOT_TBD))
.PHONY: root-build
endif
