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
# mk/mesa-links.mk -- what one static binary of the one Mesa build links
# (doc/design-vm-guest-gpu.md, "The static Mesa: native context and
# Venus", what each binary links).
#
# The Mesa build holds iris, anv, zink, the Venus driver and the
# native-context backend; each binary must link only the drivers it
# calls.  swm-wl (dom0's compositor) and vmm-gfx: none of zink and none
# of the Venus driver.  scrotwmd (the guest's agent): iris, zink and the
# Venus driver, and none of anv.  None: a vtest socket client, or
# RenderDoc or a Vulkan loader named to load.
#
# $(call mesa_links,<role>,<binary>,<zink archives>,<venus archive>) is
# one shell command, true when the binary passes, else the reason and
# false: the link recipes run it in the checks that remove a binary that
# fails them.  The archives are zink's own (libzink.a and
# libzinkwinsys.a, the Mesa build tree's) and the Venus driver's
# (libvulkan_virtio.a): a static link makes their hidden names local, so
# a binary's names are held against what the archives define.  zink's
# archive also carries the Vulkan dispatch tables that every Mesa Vulkan
# driver compiles in (vk_*), and those are not zink's.  The binary's
# symbols are read unstripped, local ones too (nm).
#
#     make -f mk/mesa-links.mk mesa-links-check ROLE= BIN= ZINK= VENUS=
#
# runs it alone, for regress/test_build.sh.
#

mesa_links = $(if $(filter swm-wl vmm-gfx scrotwmd,$(1)),,$(error \
	mesa_links: swm-wl, vmm-gfx or scrotwmd, not '$(1)'))$(if \
	$(strip $(3)),,$(error mesa_links: no zink archive))$(if \
	$(strip $(4)),,$(error mesa_links: no Venus archive))( \
	die() { echo "$(1): $$*" >&2; exit 1; }; \
	for a in $(3) $(4); do nm -g --defined-only $$a 2> /dev/null | \
	    grep -q " [A-Z] " || die "nm reads no names from $$a"; done; \
	N=$$(nm $(2) 2> /dev/null | awk '{ print $$NF }') || \
	    die "nm cannot read $(2)"; \
	printf '%s\n' "$$N" | grep -qx main || \
	    die "nm cannot read $(2)'s symbols"; \
	has() { printf '%s\n' "$$N" | grep -qx -- "$$1"; }; \
	shared() { f=$$1; shift; { nm -g --defined-only "$$@" 2> /dev/null | \
	    awk "NF == 3 && $$f { print \"A\", \$$3 }"; \
	    printf '%s\n' "$$N" | sed 's/^/B /'; } | \
	    awk '$$1 == "A" { a[$$2] = 1; next } \
	    ($$2 in a) && !s[$$2]++ { print $$2 }' | head -5; }; \
	for s in vdrm_vpipe_connect connect_sock vtest_connect_socket \
	    vn_renderer_create_vtest; do \
	    ! has $$s || die "has $$s: a vtest socket client"; done; \
	! grep -qa librenderdoc $(2) || die "names librenderdoc to load"; \
	! grep -qa 'libvulkan\.so' $(2) || \
	    die "names a Vulkan loader to load"; \
	x=$$(shared '$$3 !~ /^vk_/' $(3)); \
	$(if $(filter scrotwmd,$(1)),$(mesa_links_agent),$(mesa_links_dom0)))
# The agent: zink with its Vulkan, the Venus driver, no anv.
mesa_links_agent = [ -n "$$x" ] || die "has none of zink's archive"; \
	for s in zink_create_screen swm_zink swm_vk_proc \
	    vk_icdGetInstanceProcAddr; do \
	    has $$s || die "has no $$s: zink without its Vulkan"; done; \
	[ -n "$$(shared '$$3 ~ /^vn_/' $(4))" ] || \
	    die "has none of the Venus driver's archive"; \
	! printf '%s\n' "$$N" | grep -q '^anv_' || \
	    die "has anv in it: vmm-gfx's alone"
# swm-wl and vmm-gfx: none of zink, none of the Venus driver.
mesa_links_dom0 = [ -z "$$x" ] || \
	die "has zink in it: the guest's alone ($$(echo $$x))"; \
	x=$$(shared '$$3 ~ /^vn_/' $(4)); [ -z "$$x" ] || \
	die "has the Venus driver in it: the guest's alone ($$(echo $$x))"

.PHONY: mesa-links-check
mesa-links-check:
	@$(call mesa_links,$(ROLE),$(BIN),$(ZINK),$(VENUS))
