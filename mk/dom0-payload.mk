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
# mk/dom0-payload.mk -- the dom0 runs three programs, and nothing else
# lands on it (doc/appliance-os.md, "Three programs, and nothing else").
# Held to it by the rules that make what the dom0 runs from: make pkg on
# the package's tree, make kernel-host on the image's.
#
# $(call dom0_payload_check,<tree>,<package|image>) is recipe lines, one
# a rule: the first the tree breaks says why and fails the recipe.  The
# tree passes when usr/local/bin/swm-wl, usr/local/bin/swm-vmm and
# usr/local/bin/vmm-gfx are regular, executable and fully static ELF; no
# other file is an ELF or has an execute bit; nothing is setuid or
# setgid, nor writable by the group or others; no file is a kernel image
# (PE or bzImage), and usr/local/build/ is empty, the world's kernel
# store's mount point (the guests' kernels are the store's); nothing is
# a device node, FIFO or socket; nothing is a link but, in an image,
# /init naming usr/local/bin/swm-wl; a package holds only usr and etc at
# its top, as the image takes it (no INSTALL or REMOVE for xbps to run);
# and no path holds a newline.  It fails closed: a tool it needs
# missing, a file it cannot read, a directory it cannot search, and the
# tree is refused.
#
#     make -f mk/dom0-payload.mk dom0-payload-check TREE=<dir> KIND=<kind>
#
# runs it alone, for regress/test_dom0_payload.sh.
#

dom0_payload_no = { echo "dom0 payload: $(1)" >&2; exit 1; }
DOM0_PAYLOAD_PROGS = swm-vmm swm-wl vmm-gfx

dom0_payload_kind = $(if $(filter package image,$(1)),,$(error \
	dom0_payload_check: package or image, not '$(1)'))

define dom0_payload_check
$(call dom0_payload_kind,$(2))
@for t in find od readelf sort tr grep head readlink; do \
    command -v $$t > /dev/null 2>&1 || \
    $(call dom0_payload_no,no $$t to check the tree with); done
@[ -d '$(1)' ] || $(call dom0_payload_no,no tree at $(1))
@s=$$(cd '$(1)' 2>&1 && find . ! -type l \( ! -perm -0400 -o \
    \( -type d ! -perm -0100 \) \) -print 2>&1 | head -1); \
    [ -z "$$s" ] || $(call dom0_payload_no,not all of the tree can be read: $$s)
@nl=$$(printf '\nx'); nl=$${nl%x}; \
    s=$$(cd '$(1)' && find . -name "*$$nl*" -print | head -1); \
    [ -z "$$s" ] || $(call dom0_payload_no,a path with a newline in it)
$(if $(filter package,$(2)),@s=$$(cd '$(1)' && find . -mindepth 1 \
    -maxdepth 1 ! -name usr ! -name etc -print | LC_ALL=C sort | head -1); \
    [ -z "$$s" ] || $(call dom0_payload_no,the package's top holds more \
    than usr and etc: $$s))
@for p in $(DOM0_PAYLOAD_PROGS); do f='$(1)'/usr/local/bin/$$p; \
    { [ ! -L $$f ] && [ -f $$f ] && [ -x $$f ]; } || \
    $(call dom0_payload_no,usr/local/bin/$$p is not there as an \
    executable file); \
    { [ "$$(od -An -tx1 -N4 $$f | tr -d ' \n')" = 7f454c46 ] && \
    readelf -h $$f > /dev/null 2>&1; } || \
    $(call dom0_payload_no,usr/local/bin/$$p is not an ELF); \
    i=$$(readelf -l $$f | grep -c INTERP || true); \
    n=$$(readelf -d $$f | grep -c NEEDED || true); \
    { [ "$$i" = 0 ] && [ "$$n" = 0 ]; } || \
    $(call dom0_payload_no,usr/local/bin/$$p is not fully static \
    (INTERP=$$i DT_NEEDED=$$n)); \
    done
@p=$$(printf './usr/local/bin/%s\n' $(DOM0_PAYLOAD_PROGS)); \
    x=$$(cd '$(1)' && find . -type f \( -perm -0100 -o -perm -0010 -o \
    -perm -0001 \) -print | LC_ALL=C sort); \
    [ "$$x" = "$$p" ] || $(call dom0_payload_no,files with an execute bit \
    beyond the three: $$(printf '%s\n' "$$x" | grep -vxF "$$p" | tr '\n' ' '))
@p=$$(printf './usr/local/bin/%s\n' $(DOM0_PAYLOAD_PROGS)); \
    x=$$(cd '$(1)' && find . -type f -exec sh -c 'for f; do \
    [ "$$(od -An -tx1 -N4 "$$f" | tr -d " \n")" = 7f454c46 ] && printf "%s\n" "$$f"; done; true' _ {} + | LC_ALL=C sort); \
    [ "$$x" = "$$p" ] || $(call dom0_payload_no,ELF files beyond the three: \
    $$(printf '%s\n' "$$x" | grep -vxF "$$p" | tr '\n' ' '))
@s=$$(cd '$(1)' && find . ! -type l \( -perm -0020 -o -perm -0002 \) \
    -print | head -1); \
    [ -z "$$s" ] || $(call dom0_payload_no,the group or others may write: $$s)
@s=$$(cd '$(1)' && find . \( -perm -4000 -o -perm -2000 \) -print | \
    head -1); [ -z "$$s" ] || $(call dom0_payload_no,setuid or setgid: $$s)
@s=$$(cd '$(1)' && find . ! -type f ! -type d ! -type l -print | head -1); \
    [ -z "$$s" ] || \
    $(call dom0_payload_no,a device node or FIFO or socket: $$s)
$(if $(filter image,$(2)),@l=$$(cd '$(1)' && find . -type l -print | \
    LC_ALL=C sort); { [ "$$l" = ./init ] && \
    [ "$$(readlink '$(1)'/init)" = usr/local/bin/swm-wl ]; } || \
    $(call dom0_payload_no,links other than /init -> usr/local/bin/swm-wl: \
    $$(printf '%s\n' "$$l" | tr '\n' ' ')),@l=$$(cd '$(1)' && find . -type l \
    -print | LC_ALL=C sort); [ -z "$$l" ] || \
    $(call dom0_payload_no,a link in the package: $$(printf '%s\n' "$$l" | \
    tr '\n' ' ')))
@s=$$(cd '$(1)' && find ./usr/local/build -mindepth 1 -print 2> /dev/null | \
    head -1); [ -z "$$s" ] || \
    $(call dom0_payload_no,a file under usr/local/build (the kernel \
    store's): $$s)
@s=$$(cd '$(1)' && find . -type f -exec sh -c 'for f; do \
    m=$$(od -An -c -N2 "$$f" | tr -d " \n"); \
    h=$$(od -An -c -j514 -N4 "$$f" 2> /dev/null | tr -d " \n"); \
    { [ "$$m" = MZ ] || [ "$$h" = HdrS ]; } && printf "%s\n" "$$f"; \
    done; true' _ {} + | head -1); [ -z "$$s" ] || \
    $(call dom0_payload_no,a kernel image in the dom0's tree: $$s)
endef

.PHONY: dom0-payload-check
dom0-payload-check:
	$(call dom0_payload_check,$(TREE),$(KIND))
