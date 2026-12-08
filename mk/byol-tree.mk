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
# mk/byol-tree.mk -- byol's scrotwmos tree, the one list: what swmtool
# fill byol copies under /usr/lib/scrotwmos, laid out as the launcher
# walks it (session_launcher_tree_root: up from its binary to the
# directory holding kernel/TREE).  The glibc compositor and
# scrotwmctl, the static agent, the static swmtool, swm-vmm, byol's boot
# stub, the signed guest blob with its index and the tree key, the
# guest's native-context Mesa and its manifest (each by its index line),
# swmtool vm create's sizes, the man pages, and the version.  With a
# vmm-gfx, the static one, so a VM session draws on the GPU: the monitor
# finds it at build/vmm-gfx/vmm-gfx.  make release makes the release's,
# with vmm-gfx; the install suites make their own, without it.
#
# $(call byol_tree,<dir>,<build>,<vmm-gfx or nothing>) is the recipe:
# the tree made again in <dir> from the build tree <build>, run from the
# tree's top.  A file it needs missing stops it, named, before <dir> is
# touched.
#
#     make -f mk/byol-tree.mk byol-tree OUT=<dir> BUILDDIR=<build> [GFX=]
#
# makes it alone, for regress/test_boot.sh and regress/test_install.sh.
#

ifndef VERSION_FILE
include mk/version.mk
endif

# $(call index_file,<name>,<an index's words>): the file of name's line;
# each line is <name> <version> <sha256> <file>.  The result is one word:
# each step's line break is a space, which strip takes away.
index_file = $(strip $(if $(2),$(if $(filter $(1),$(firstword $(2))), \
	$(word 4,$(2)),$(call index_file,$(1),$(wordlist 5,$(words $(2)),$(2))))))
byol_index = $(file <$(1)/kernel/index)
# What byol's sessions boot, each a line of the index: the kernels, each
# with its signature (a session's guest-std, a disposable's two), and the
# native-context Mesa and its manifest.
BYOL_KERNELS = guest-std disposable disposable-nonet
BYOL_ARCHIVES = nctx-mesa nctx-mesa-manifest
byol_file = $(call index_file,$(2),$(call byol_index,$(1)))
byol_kernel_files = $(foreach k,$(BYOL_KERNELS),$(call byol_file,$(1),$(k)) \
	$(call byol_file,$(1),$(k)).sig) $(foreach a,$(BYOL_ARCHIVES),$(call \
	byol_file,$(1),$(a)))
BYOL_VM_SIZES = $(wildcard vm/recipes/sizes/*.yaml)
BYOL_CT_SIZES = $(wildcard ct/recipes/sizes/*.yaml)
BYOL_SIZES = $(BYOL_VM_SIZES) $(BYOL_CT_SIZES)
# The man pages of what the tree ships, under man/: swmtool fill byol
# links each into /usr/local/share/man, on man's path.
BYOL_MAN = bin/swm-wl/swm-wl.1 bin/scrotwmctl/scrotwmctl.1 \
	share/man/man7/scrotwmos.7 share/man/man7/scrotwmos-byol.7 \
	lib/libswm/scrotwmos.conf.5 installer/swmtool.8 \
	installer/swmtool-answer.5 vmm/swm-vmm.8 bin/scrotwmd/scrotwmd.8

# The one list: each file the tree takes, "<from> <to, under the tree>
# <mode>".  $(call byol_take,<build>,<vmm-gfx or nothing>) is all but
# the kernel index's, which the top make has as prerequisites too;
# $(call byol_take_kernel,<build>) is the index, its signature and the
# files its lines name, known once the kernels are made.
byol_take = $(1)/bin/swm-wl/swm-wl build/bin/swm-wl/swm-wl 0755 \
	$(1)/bin/scrotwmctl/scrotwmctl build/bin/scrotwmctl/scrotwmctl 0755 \
	$(1)/bin/ttd/ttd build/bin/ttd/ttd 0755 \
	$(1)/bin/tt/tt build/bin/tt/tt 0755 \
	$(1)/bin/swm-exchange/swm-exchange \
	    build/bin/swm-exchange/swm-exchange 0755 \
	$(1)/agent/scrotwmd build/bin/scrotwmd/scrotwmd 0755 \
	$(1)/static/swmtool build/static/swmtool 0755 \
	$(1)/vmm/swm-vmm build/vmm/swm-vmm 0755 \
	$(1)/swmstub/byolstub.efi build/swmstub/byolstub.efi 0644 \
	$(if $(2),$(2) build/vmm-gfx/vmm-gfx 0755) \
	kernel/keys/kernel.pub kernel/keys/kernel.pub 0644 \
	kernel/TREE kernel/TREE 0644 \
	$(foreach f,$(BYOL_SIZES),$(f) $(f) 0644) \
	$(foreach m,$(BYOL_MAN),$(m) man/$(notdir $(m)) 0644) \
	$(VERSION_FILE) VERSION 0644
byol_take_kernel = $(foreach f,index index.sig \
	$(call byol_kernel_files,$(1)),$(1)/kernel/$(f) build/kernel/$(f) 0644)
# The first of each three words: what the tree is made from.
byol_from = $(if $(1),$(firstword $(1)) \
	$(call byol_from,$(wordlist 4,$(words $(1)),$(1))))

# The size files by name, written only when the set changes: one
# removed makes the tree again, as one added or changed does.
BYOL_SIZES_SET = $(BUILDDIR)/byol-sizes
$(BYOL_SIZES_SET): FORCE
	@mkdir -p $(@D)
	@printf '%s\n' $(BYOL_SIZES) | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' $(BYOL_SIZES) > $@

define byol_tree
@for f in $(foreach f,$(BYOL_KERNELS) $(BYOL_ARCHIVES),$(f):$(call \
    byol_file,$(2),$(f))); do case $$f in *:) echo "byol tree: no" \
    "$${f%:} in $(2)/kernel/index (make kernel nctx-mesa)" >&2; \
    exit 1 ;; esac; done
@[ -n '$(BYOL_VM_SIZES)' ] || { echo "byol tree: no" \
    "vm/recipes/sizes/*.yaml, swmtool vm create's sizes" >&2; exit 1; }
@[ -n '$(BYOL_CT_SIZES)' ] || { echo "byol tree: no" \
    "ct/recipes/sizes/*.yaml, swmtool ct create's sizes" >&2; exit 1; }
@for f in $(call byol_from,$(call byol_take,$(2),$(3)) \
    $(call byol_take_kernel,$(2))); do [ -s $$f ] || { \
    echo "byol tree: no $$f (make && make vmm && make stub &&" \
    "make kernel && make swmtool-static$(if $(3), && make musl-dom0))" \
    >&2; exit 1; }; done
rm -rf $(1)
@set -- $(call byol_take,$(2),$(3)) $(call byol_take_kernel,$(2)); \
    while [ $$# -gt 0 ]; do echo "install -D -m $$3 $$1 $(1)/$$2"; \
    install -D -m $$3 $$1 $(1)/$$2 || exit 1; shift 3; done
endef

.PHONY: byol-tree
byol-tree:
	$(call byol_tree,$(OUT),$(BUILDDIR),$(GFX))
