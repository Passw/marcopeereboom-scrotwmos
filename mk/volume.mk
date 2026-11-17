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
# mk/volume.mk -- the disk a VM session roots on, made by make volume.
#
#     make volume ROOTFS=/srv/base VOLUME=~/vm.img VOLUME_SIZE=4G
#     make volume ROOTFS=/srv/base VOLUME=~/vm.img VOLUME_LANG=de_DE.UTF-8
#
# A file of VOLUME_SIZE (as fallocate(1) takes it; XFS wants 300M at
# least), an XFS on it, the rootfs copied in whole, and the file the
# user's, to open from an unprivileged compositor.  Filled here, before
# any guest ran, and never mounted by the host after: a volume a guest
# has written is the guest's, and a host that mounts it parses a
# filesystem an untrusted writer shaped.  So a volume that exists is
# made: the rootfs is order-only, and changing the rootfs, VOLUME_LANG
# or GUEST_DNS remakes nothing.  To make it again, remove it; the new
# one is built whole beside it and renamed over, never filled in place.
#
# The volume is root's, 0600, until it is unmounted, so nothing of the
# user's can write the XFS while the host kernel has it mounted.  Each
# command that needs root runs under VOLUME_SUDO.  A refusal leaves
# nothing beside the volume's name; a recipe killed halfway leaves its
# mount and its file, and the next make volume clears both and starts
# again.  Under make -C, a relative VOLUME or ROOTFS is the tree's.
#

VOLUME ?=
VOLUME_SIZE ?= 4G
# The XFS label a dom0 fstab mounts it by (swm-work), or none.
VOLUME_LABEL ?=
ROOTFS ?=
VOLUME_SUDO ?= sudo -n
#
# The locale the guest's programs run with.  A VM takes no session_env
# (that key reaches a session's daemon, and a VM's daemon is the VMM on
# this side), so the guest reads /etc/locale.conf from its own volume.
# A name kernel/osrelease.h's value_char() takes, at most its LOCALE_MAX
# long: conf_value() refuses a longer value rather than shortening it,
# so a guest would boot with no LANG at all.  regress/test_volume.sh
# holds the two numbers together.
#
VOLUME_LANG ?= C.UTF-8
VOLUME_LOCALE_MAX = 64
#
# A VM is a nat guest, and net_nat drops guest -> every RFC1918 net, so
# the host's own LAN nameserver is out of its reach; a public one
# routes out through the NAT.
#
GUEST_DNS ?= 1.1.1.1

ifeq ($(strip $(VOLUME)),)
$(error volume: no VOLUME (make volume ROOTFS=<dir> VOLUME=<file>))
endif
ifeq ($(strip $(ROOTFS)),)
$(error volume: no ROOTFS (make volume ROOTFS=<dir> VOLUME=<file>))
endif
ifneq ($(words $(VOLUME) $(ROOTFS)),2)
$(error volume: a name with a space in it: VOLUME or ROOTFS)
endif
# The volume's name as given, a link at it replaced and not followed;
# the rootfs's resolved, so the host's root by any name is refused.
VOL_OUT := $(abspath $(VOLUME))
VOL_ROOT := $(shell realpath -m -- '$(ROOTFS)')
ifeq ($(VOL_ROOT),/)
$(error volume: the host's root is not a rootfs to copy)
endif
ifneq ($(wildcard $(VOL_OUT)/.),)
$(error volume: $(VOLUME) is a directory, not a volume)
endif

export VOLUME_LANG GUEST_DNS VOLUME_LABEL

.PHONY: volume
volume: $(VOL_OUT)

$(VOL_ROOT)/etc/os-release:
	@echo "volume: $(ROOTFS): no etc/os-release, not a rootfs" >&2; exit 1

#
# The fill is one root shell, from the mount to the umount, because a
# mount is not a file make can stamp.  The rootfs is read as root (a
# root's etc/shadow is 0600); both ends of the copy are judged, as a
# producer that dies mid-stream can leave the consumer content; xattrs
# ride along, so file capabilities survive.  The tarball came from a
# rootfs we do not control and decides what etc and its files are: etc
# is refused unless it is a directory, and each file the volume gets is
# unlinked whatever it is (a link, a fifo) and made O_EXCL (set -C), so
# no write follows anything the rootfs planted.  The machine-id is made
# here: one in the rootfs would make every guest built from it the same
# machine.
#
define volume_fill
trap "umount \"$$3\" 2>/dev/null" EXIT; trap "exit 1" INT TERM HUP; \
mount -t xfs -o loop,nodev,nosuid,noexec "$$2" "$$3" || exit 1; \
rc=$$( { { tar -C "$$1" -cf - --xattrs --xattrs-include="*" . 4>&-; \
    echo $$? >&4; } | tar -C "$$3" -xpf - --xattrs --xattrs-include="*" \
    4>&- >&2; } 4>&1 ) && [ "$$rc" = 0 ] || \
    { echo "volume: cannot copy $$1 into the volume" >&2; exit 1; }; \
[ ! -L "$$3/etc" ] && [ -d "$$3/etc" ] || \
    { echo "volume: the rootfs etc is not a directory" >&2; exit 1; }; \
mid=$$(od -An -tx1 -N16 /dev/urandom | tr -d " \n"); \
[ $${#mid} -eq 32 ] || { echo "volume: no machine-id" >&2; exit 1; }; \
set -C; \
rm -f "$$3/etc/locale.conf" "$$3/etc/machine-id" "$$3/etc/resolv.conf" && \
printf "LANG=%s\n" "$$4" > "$$3/etc/locale.conf" && \
printf "%s\n" "$$mid" > "$$3/etc/machine-id" && \
printf "nameserver %s\n" "$$5" > "$$3/etc/resolv.conf" || \
    { echo "volume: cannot write the volume etc" >&2; exit 1; }; \
umount "$$3" || exit 1; trap - EXIT; \
echo "volume: machine-id $$mid, locale $$4, dns $$5" >&2
endef

$(VOL_OUT): | $(VOL_ROOT)/etc/os-release
	@case "$$VOLUME_LANG" in ''|*[!A-Za-z0-9._@-]*) \
	    echo "volume: not a locale name: $$VOLUME_LANG" >&2; exit 1 ;; \
	    esac; [ $${#VOLUME_LANG} -le $(VOLUME_LOCALE_MAX) ] || \
	    { echo "volume: not a locale name: $$VOLUME_LANG" >&2; exit 1; }
	@case "$$VOLUME_LABEL" in *[!A-Za-z0-9_-]*) echo "volume: not an" \
	    "XFS label: $$VOLUME_LABEL" >&2; exit 1 ;; esac; \
	    [ $${#VOLUME_LABEL} -le 12 ] || { echo "volume: an XFS label" \
	    "is 12 bytes at most: $$VOLUME_LABEL" >&2; exit 1; }
	@[ -d $(@D) ] || { echo "volume: $(@D): not a directory" >&2; exit 1; }
	! mountpoint -q $@.mnt || $(VOLUME_SUDO) umount $@.mnt
	$(VOLUME_SUDO) rm -f $@.tmp
	[ -d $@.mnt ] || mkdir $@.mnt
	$(VOLUME_SUDO) sh -c 'umask 077; fallocate -l "$$1" "$$2" || \
	    { echo "volume: fallocate refused a file of $$1" >&2; exit 1; }; \
	    mkfs.xfs -q $${3:+-L "$$3"} "$$2" || \
	    { echo "volume: mkfs.xfs refused a volume of $$1" >&2; exit 1; }' \
	    sh '$(VOLUME_SIZE)' $@.tmp "$$VOLUME_LABEL" || \
	    { $(VOLUME_SUDO) rm -f $@.tmp; rmdir $@.mnt; exit 1; }
	$(VOLUME_SUDO) sh -c '$(volume_fill)' sh $(VOL_ROOT) $@.tmp $@.mnt \
	    "$$VOLUME_LANG" "$$GUEST_DNS" || \
	    { $(VOLUME_SUDO) rm -f $@.tmp; rmdir $@.mnt; exit 1; }
	$(VOLUME_SUDO) chown -h $$(id -u):$$(id -g) $@.tmp
	rmdir $@.mnt
	mv -T $@.tmp $@
