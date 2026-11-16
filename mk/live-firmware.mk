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
# mk/live-firmware.mk -- the stick's firmware: of the firmware packages
# the live tree installed (linux-firmware-network, wireless-regdb), only
# the files the stick's NIC and radio drivers ask for -- every
# MODULE_FIRMWARE name in the net VM kernel's modules.builtin.modinfo,
# the same drivers installer.fragment states -- each as it is or
# compressed, and regulatory.db with its signature.  The rest removed;
# what is kept said.
#
# $(call live_firmware,<live root>,<modinfo>,<work>) is the recipe.  The
# names kept are listed in <work> and two files beside it, an absolute
# path the build user writes, gone at the end; the tree is read as the
# user, and only the removal runs under LIVE_FW_SUDO.  A live root that
# is empty or /, which would make the host's firmware the tree, is
# refused first.  A name it will not keep or a kept link to nothing
# stops it before anything is removed; no regulatory.db with its
# signature, or no card's firmware kept, after.
#
#     make -f mk/live-firmware.mk live-firmware LIVE= MODINFO= WORK=
#
# runs it alone, for regress/test_live_firmware.sh.
#

LIVE_FW_SUDO ?= sudo -n
live_fw_no = { echo "live firmware: $(1)" >&2; exit 1; }
# The names on stdin, ".zst" and ".xz" off, that are (<nothing>) or are
# not (!) on the list, the first file.
live_fw_pick = NR == FNR { keep[$$0]; next } { n = $$0; \
	sub(/\.zst$$/, "", n); sub(/\.xz$$/, "", n) } $(1)(n in keep)
# Intel's Wi-Fi by family, as installer/firmware.c's fw_family_find: a
# declared iwlwifi-<mac>-<step>-<rf>-<step>-c<core>.ucode is its family;
# of it, for each MAC stepping, the highest core no higher than the
# declared one, and the .pnvm (iwlwifi asks the card's own stepping from
# its highest core down and loads the first it finds; a Meteor Lake
# laptop's BE200 is b0, c101 to c106 in Void's package, a0 c107
# declared: c106 is kept).  The families first, then the tree's names.
live_fw_family = s/^\(iwlwifi-[a-z0-9]*-\)[a-z0-9][a-z0-9]\(-.*\)-c\([0-9][0-9]*\)\.ucode$$/\1 \2 \3/p
live_fw_intel = NR == FNR { pre[++n] = $$1; rest[n] = $$2; \
	core[n] = $$3; next } \
	{ for (i = 1; i <= n; i++) { \
		if (index($$0, pre[i]) != 1) continue; \
		t = substr($$0, length(pre[i]) + 3); \
		if (t == rest[i] ".pnvm") { print; break } \
		if (index(t, rest[i] "-c") != 1) continue; \
		c = substr(t, length(rest[i]) + 3); \
		if (c !~ /^[0-9]+\.ucode$$/) continue; \
		sub(/\.ucode$$/, "", c); \
		k = i " " substr($$0, length(pre[i]) + 1, 2); \
		if (c + 0 <= core[i] + 0 && \
		    (!(k in best) || c + 0 > best[k] + 0)) { \
			best[k] = c; name[k] = $$0 } \
		break } } \
	END { for (k in name) print name[k] }

define live_firmware
@case '$(strip $(1))' in '' | / | //) $(call live_fw_no,the live root \
    '$(strip $(1))' is not one: its firmware would be the host's) ;; esac
@[ -n '$(strip $(2))' ] && [ -n '$(strip $(3))' ] || \
    $(call live_fw_no,no modinfo or no work file named)
@[ -d $(1)/usr/lib/firmware ] || \
    $(call live_fw_no,no $(1)/usr/lib/firmware)
@[ -s $(2) ] || $(call live_fw_no,no $(2) (make kernel))
@{ tr '\0' '\n' < $(2) | sed -n 's/^[A-Za-z0-9_]*\.firmware=//p'; \
    echo regulatory.db; echo regulatory.db.p7s; } | LC_ALL=C sort -u > $(3)
@! grep -q -v -E '^[A-Za-z0-9_.+/-]+$$' $(3) || \
    $(call live_fw_no,a name it will not keep)
@sed -n '$(live_fw_family)' $(3) > $(3).fam
@cd $(1)/usr/lib/firmware && find . -maxdepth 1 \( -type f -o -type l \) | \
    sed 's|^\./||; s/\.zst$$//; s/\.xz$$//' | \
    awk '$(live_fw_intel)' $(3).fam - >> $(3)
@cd $(1)/usr/lib/firmware && find . -type l | sed 's|^\./||' | \
    awk '$(call live_fw_pick)' $(3) - | \
    xargs -r -d '\n' realpath -e --relative-to=. > $(3).links || \
    $(call live_fw_no,a kept link to nothing)
@sed 's/\.zst$$//; s/\.xz$$//' $(3).links >> $(3)
cd $(1)/usr/lib/firmware && find . \( -type f -o -type l \) | \
    sed 's|^\./||' | awk '$(call live_fw_pick,!)' $(3) - | \
    tr '\n' '\0' | $(LIVE_FW_SUDO) xargs -r -0 rm -f --
$(LIVE_FW_SUDO) find $(1)/usr/lib/firmware -mindepth 1 -depth -type d \
    -empty -delete
@[ -f $(1)/usr/lib/firmware/regulatory.db ] && \
    [ -f $(1)/usr/lib/firmware/regulatory.db.p7s ] || \
    $(call live_fw_no,no regulatory.db with its signature)
@n=$$(find $(1)/usr/lib/firmware -type f | wc -l); [ $$n -gt 2 ] || \
    $(call live_fw_no,no card's firmware kept); \
    echo "live firmware: $$n files kept," \
    "$$(du -sh $(1)/usr/lib/firmware | cut -f1)"
rm -f $(3) $(3).fam $(3).links
endef

.PHONY: live-firmware
live-firmware:
	$(call live_firmware,$(LIVE),$(MODINFO),$(WORK))
