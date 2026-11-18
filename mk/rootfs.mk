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
# mk/rootfs.mk -- a session's root, made by make rootfs.
#
#     make rootfs ROOTFS=/srv/base
#     make rootfs ROOTFS=/srv/work ROOTFS_AGENT=build/agent/scrotwmd
#     make rootfs ROOTFS=/srv/browser ROOTFS_EXTRA='firefox mesa-dri'
#     make rootfs ROOTFS=/srv/ubuntu ROOTFS_FLAVOR=ubuntu ROOTFS_EXTRA=foot
#     make rootfs ROOTFS=/srv/base ROOTFS_UPGRADE=1
#
# One root serves any number of sessions and both tiers: a container
# binds it from the roots' store, /srv/<label>, root's, so no tree a user
# can write steers the launcher; the VM tier makes a disk of it
# (make volume).  The launcher makes nothing in a root, so its
# mount points are made here.
#
# Each step is a target; its stamp is in ROOTFS_STAMPS, outside the
# root, as a session must not see it.  A step that fails leaves no
# stamp, and make rootfs again starts there.  A root made once is made
# again only where an input changed: a package list, the locale, the
# mirror.  ROOTFS_UPGRADE=1 upgrades its packages and redoes what follows.
# The root is root's: each command that writes in it runs under
# ROOTFS_SUDO.
#

ROOTFS_MK := $(lastword $(MAKEFILE_LIST))
TOP := $(abspath $(dir $(ROOTFS_MK))..)
BUILDDIR ?= $(TOP)/build

ROOTFS ?=
ROOTFS_FLAVOR ?= void
ROOTFS_EXTRA ?=
ROOTFS_UPGRADE ?=
ROOTFS_SUDO ?= sudo -n
# The session configs set LANG to it (session_env); a base install has
# only C.UTF-8.  The codeset again is what glibc's libc-locales and
# Debian's locale.gen want on the line.
ROOTFS_LOCALE ?= en_US.UTF-8
ROOTFS_LOCALE_CHARSET ?= UTF-8
# A session daemon to install as /opt/scrotwmd/scrotwmd, the swm-wl-only
# dom0 having none to bind in: build/agent/scrotwmd, static.
ROOTFS_AGENT ?=

ifeq ($(strip $(ROOTFS)),)
$(error rootfs: no ROOTFS (make rootfs ROOTFS=/srv/<label>))
endif
ifeq ($(filter void ubuntu fedora,$(ROOTFS_FLAVOR)),)
$(error rootfs: ROOTFS_FLAVOR=$(ROOTFS_FLAVOR): void, ubuntu or fedora)
endif
# One spelling of the root: "/etc/", "//etc" and "/tmp/../etc" are
# /etc, which the first step refuses.
RFS := $(shell realpath -m -- '$(ROOTFS)')
ROOTFS_STAMPS ?= $(BUILDDIR)/rootfs$(RFS)
RS := $(ROOTFS_STAMPS)
R := $(ROOTFS_SUDO)

# --- void --------------------------------------------------------------------

MIRROR ?= https://repo-fastly.voidlinux.org/current
# The mirror and its nonfree (nvidia-libs) are the only repositories:
# none of the root's xbps.d.  The host's repo keys are the only keys.
VOID_REPOS = -i -R $(MIRROR) -R $(MIRROR)/nonfree
VOID_INSTALL = $(R) xbps-install -S $(VOID_REPOS) -r $(RFS) -y

# What a session needs to be used at all is answer.c's
# answer_essentials, what swmtool puts in every world's root; read from
# there ($(RS)/essentials), never listed twice.  This root adds
# wlroots0.20, for the dynamically linked scrotwmd a container config
# binds in.
ROOTFS_ESSENTIALS_C = $(TOP)/installer/answer.c
ROOTFS_VOID_SESSION = wlroots0.20
# What a session is for.  mesa-dri, or the browsers fall to a software
# GL that does not come up; mesa and vulkan-loader by name for Venus
# (doc/design-vm-guest-gpu.md); nvidia-libs for a VM with a whole
# NVIDIA GPU (doc/design-vfio-copyout.md, decision 1), not the nvidia
# meta-package, which brings dkms and a compiler.  galculator and
# mousepad are what test_container_e2e.sh renders.  The browsers run
# with no flags and with their own sandbox (seccomp_app.c allows its
# namespaces); Wayland for them is session_env's.
ROOTFS_VOID_APPS = chromium firefox gvim tmux mesa-dri mesa vulkan-loader \
	ca-certificates galculator mousepad iputils curl vim binutils \
	nvidia-libs nvtop
# NVIDIA's files that only the nvidia meta-package ships: glvnd's EGL
# vendor, EGL's Wayland and GBM platforms, Vulkan's ICD and layer, and
# nvidia-smi.
ROOTFS_NVIDIA_FILES = ./usr/share/glvnd/egl_vendor.d/10_nvidia.json \
	./usr/share/egl/egl_external_platform.d/10_nvidia_wayland.json \
	./usr/share/egl/egl_external_platform.d/15_nvidia_gbm.json \
	./usr/share/vulkan/icd.d/nvidia_icd.json \
	./usr/share/vulkan/implicit_layer.d/nvidia_layers.json \
	./usr/bin/nvidia-smi

# --- ubuntu ------------------------------------------------------------------

UBUNTU_RELEASE ?= noble
ifneq ($(filter x86_64 i686,$(shell uname -m)),)
UBUNTU_MIRROR ?= https://archive.ubuntu.com/ubuntu
else
UBUNTU_MIRROR ?= https://ports.ubuntu.com/ubuntu-ports
endif
APT = $(R) chroot $(RFS) env DEBIAN_FRONTEND=noninteractive apt-get -y
# wmenu and loksh are not packaged for ubuntu: its session config runs
# /bin/bash.  On a recent ubuntu the browsers are snap stubs that do not
# run in a session; they are tried apart, so their failure takes nothing
# else.
ROOTFS_UBUNTU_SESSION = foot fonts-terminus fonts-dejavu-core dbus zstd \
	xz-utils bzip2 curl vim tmux rsync less
ROOTFS_UBUNTU_APPS = vim-gtk3 tmux libgl1-mesa-dri libglx-mesa0 libgbm1 \
	ca-certificates
ROOTFS_UBUNTU_BROWSERS = chromium-browser firefox

# --- fedora ------------------------------------------------------------------

# The base is the registry's image: its manifest over TLS, each layer
# held to the digest the manifest names, the manifest itself not
# signature-verified.  The registry must serve both anonymously.  Pin
# FEDORA_TAG to a sha256: digest for a base that does not move.
FEDORA_REGISTRY ?= https://registry.fedoraproject.org
FEDORA_IMAGE ?= fedora
FEDORA_TAG ?= latest
FEDORA_ARCH ?= amd64
FEDORA_BASE = $(FEDORA_REGISTRY)/v2/$(FEDORA_IMAGE)
FEDORA_ACCEPT = application/vnd.oci.image.index.v1+json, \
	application/vnd.docker.distribution.manifest.list.v2+json, \
	application/vnd.oci.image.manifest.v1+json, \
	application/vnd.docker.distribution.manifest.v2+json
FEDORA_CURL = curl -fsSL --proto-redir =https
FEDORA_DIR = $(RS)/fedora
ROOTFS_FEDORA_SESSION = foot terminus-fonts dejavu-sans-mono-fonts dbus
ROOTFS_FEDORA_APPS = chromium firefox vim-X11 tmux mesa-dri-drivers \
	mesa-libgbm ca-certificates
# A chroot dnf has /proc and a /dev that is a tmpfs of the six nodes
# dnf and rpm's scriptlets use, never the host's /dev: a downloaded
# distro's scriptlets run as root.  No /sys.  Unmounted after, whatever
# dnf did, and before, after an interrupted run.
fedora_umount = { $(R) umount -R $(RFS)/proc 2>/dev/null; \
	$(R) umount -R $(RFS)/dev 2>/dev/null; :; }
fedora_mount = $(fedora_umount); \
	$(R) cp --remove-destination /etc/resolv.conf $(RFS)/etc/resolv.conf && \
	$(R) mount -t proc proc $(RFS)/proc && \
	{ $(R) mount --make-rslave $(RFS)/proc 2>/dev/null || :; } && \
	$(R) mount -t tmpfs tmpfs $(RFS)/dev && \
	$(R) mknod -m 666 $(RFS)/dev/null c 1 3 && \
	$(R) mknod -m 666 $(RFS)/dev/zero c 1 5 && \
	$(R) mknod -m 666 $(RFS)/dev/full c 1 7 && \
	$(R) mknod -m 666 $(RFS)/dev/random c 1 8 && \
	$(R) mknod -m 666 $(RFS)/dev/urandom c 1 9 && \
	$(R) mknod -m 666 $(RFS)/dev/tty c 5 0
# dnf $(1) in the root; $(2) is "|| echo ..." for a step that may fail.
fedora_dnf = { { $(fedora_mount) && $(R) chroot $(RFS) dnf -y \
	--setopt=install_weak_deps=False $(1); } $(2); r=$$?; \
	$(fedora_umount); exit $$r; }

# --- each flavor's steps -----------------------------------------------------

ifeq ($(ROOTFS_FLAVOR),void)
rootfs_upgrade = $(R) xbps-install -Su $(VOID_REPOS) -r $(RFS) -y
rootfs_extra = $(VOID_INSTALL) $(ROOTFS_EXTRA)
rootfs_session = $(VOID_INSTALL) $$(cat $(RS)/essentials) $(ROOTFS_VOID_SESSION)
rootfs_apps = $(VOID_INSTALL) $(ROOTFS_VOID_APPS)
rootfs_cache = var/cache/xbps
ROOTFS_LISTS = $(ROOTFS_VOID_SESSION) | $(ROOTFS_VOID_APPS)
endif
ifeq ($(ROOTFS_FLAVOR),ubuntu)
rootfs_upgrade = $(R) rm -f $(RFS)/etc/apt/sources.list && \
	for s in '' -updates -security; do printf 'deb %s %s%s main universe\n' \
	'$(UBUNTU_MIRROR)' '$(UBUNTU_RELEASE)' "$$s"; done | \
	$(R) tee $(RFS)/etc/apt/sources.list > /dev/null && \
	$(R) chroot $(RFS) apt-get update && $(APT) upgrade
rootfs_extra = $(APT) install $(ROOTFS_EXTRA)
rootfs_session = $(APT) install $(ROOTFS_UBUNTU_SESSION) || \
	echo "rootfs: warn: some ubuntu session essentials missing"
rootfs_apps = { $(APT) install $(ROOTFS_UBUNTU_APPS) || \
	echo "rootfs: warn: some ubuntu apps missing"; } && \
	{ $(APT) install $(ROOTFS_UBUNTU_BROWSERS) || \
	echo "rootfs: warn: ubuntu browsers unavailable (snap stubs?)"; }
ROOTFS_LISTS = $(ROOTFS_UBUNTU_SESSION) | $(ROOTFS_UBUNTU_APPS) | \
	$(ROOTFS_UBUNTU_BROWSERS) | $(UBUNTU_MIRROR) $(UBUNTU_RELEASE)
endif
ifeq ($(ROOTFS_FLAVOR),fedora)
rootfs_upgrade = $(call fedora_dnf,upgrade)
rootfs_extra = $(call fedora_dnf,install $(ROOTFS_EXTRA))
rootfs_session = $(call fedora_dnf,install $(ROOTFS_FEDORA_SESSION),|| \
	echo "rootfs: warn: some fedora session essentials missing")
rootfs_apps = $(call fedora_dnf,install $(ROOTFS_FEDORA_APPS),|| \
	echo "rootfs: warn: some fedora apps missing")
rootfs_cache = var/cache/dnf
ROOTFS_LISTS = $(ROOTFS_FEDORA_SESSION) | $(ROOTFS_FEDORA_APPS)
endif

# --- the steps ---------------------------------------------------------------

.DELETE_ON_ERROR:
.PHONY: rootfs FORCE
FORCE:

rootfs: $(RS)/verified $(if $(ROOTFS_AGENT),$(RS)/agent)

# Each step's stamp is in $(RS); each step after the upgrade is this
# file's recipe, and runs again when it changes.  The base and the
# upgrade do not: an edit here does not upgrade a root.
ROOTFS_STEPS = base upgraded extra session apps nvidia mounts locale \
	desktop etc clean verified agent
$(addprefix $(RS)/,$(ROOTFS_STEPS)): | $(RS)
$(addprefix $(RS)/,$(filter-out base upgraded,$(ROOTFS_STEPS))): $(ROOTFS_MK)

$(RS) $(FEDORA_DIR):
	install -d $@

# A list, $(1), as the content stamp $@: rewritten only when it changes,
# so the step that reads it runs again then and only then.
define rootfs_list
	@printf '%s\n' '$(strip $(1))' | cmp -s - $@ 2>/dev/null || \
	    { printf '%s\n' '$(strip $(1))' > $@.tmp && mv $@.tmp $@; }
endef

# The root and its flavor.  A system directory is refused, a root keeps
# the flavor it was made with, and a directory that is neither empty nor
# a root nor one this file began is not made into one.
$(RS)/flavor: FORCE | $(RS)
	@case '$(RFS)' in /|/usr|/etc|/var|/home|/root|/boot|/dev|/proc|/sys| \
	    /run|/tmp|/srv) echo "rootfs: refusing $(RFS) (a system" \
	    "directory)" >&2; exit 1 ;; *[[:space:]]*) echo "rootfs: refusing" \
	    "'$(RFS)' (a space in it)" >&2; exit 1 ;; esac
	@[ ! -f $@ ] || [ "$$(cat $@)" = $(ROOTFS_FLAVOR) ] || { echo \
	    "rootfs: $(RFS) is a $$(cat $@) root, not $(ROOTFS_FLAVOR)" >&2; \
	    exit 1; }
	@[ -d $(RFS)/usr/bin ] || [ -z "$$(ls -A $(RFS) 2>/dev/null)" ] || \
	    [ -e $(RS)/base.partial ] || [ -n "$$(ls $(FEDORA_DIR)/x-* \
	    2>/dev/null)" ] || { echo "rootfs: $(RFS) holds files and is not" \
	    "a root: not made into one" >&2; exit 1; }
	$(call rootfs_list,$(ROOTFS_FLAVOR))

$(RS)/extra.list: FORCE | $(RS)
	$(call rootfs_list,$(ROOTFS_EXTRA))
$(RS)/packages.list: FORCE | $(RS)
	$(call rootfs_list,$(MIRROR) | $(ROOTFS_LISTS))
$(RS)/locale.list: FORCE | $(RS)
	$(call rootfs_list,$(ROOTFS_LOCALE) $(ROOTFS_LOCALE_CHARSET))
# answer_essentials' names, one a line, rewritten only when they change.
$(RS)/essentials: $(ROOTFS_ESSENTIALS_C) | $(RS)
	sed -n '/^const char \*const[[:space:]]*answer_essentials\[\] = {/,/NULL/p' \
	    $< | grep -v '^[[:space:]]*/\?\*' | grep -o '"[A-Za-z0-9._+-]*"' | \
	    tr -d '"' > $@.tmp
	@grep -qx zstd $@.tmp || { echo "rootfs: no answer_essentials read" \
	    "from $<" >&2; exit 1; }
	cmp -s $@.tmp $@ || mv $@.tmp $@

# The base system.  base.partial marks a base begun and not finished:
# xbps continues one, debootstrap does not, so ubuntu's is removed and
# begun again.  A root already there (its usr/bin) is taken as it is.
ifeq ($(ROOTFS_FLAVOR),void)
$(RS)/base: $(RS)/flavor
	touch $(RS)/base.partial
	$(R) install -d $(RFS)/var/db/xbps/keys
	$(R) cp /var/db/xbps/keys/*.plist $(RFS)/var/db/xbps/keys/ || { echo \
	    "rootfs: no repo key copied from /var/db/xbps/keys: xbps would" \
	    "trust whatever key the mirror serves" >&2; exit 1; }
	$(VOID_INSTALL) base-container
	rm -f $(RS)/base.partial
	touch $@
endif
ifeq ($(ROOTFS_FLAVOR),ubuntu)
$(RS)/base: $(RS)/flavor
	@command -v debootstrap > /dev/null || { echo "rootfs: no" \
	    "debootstrap (xbps-install debootstrap)" >&2; exit 1; }
	if [ -e $(RS)/base.partial ]; then \
	    $(R) rm -rf --one-file-system $(RFS); fi
	if [ ! -d $(RFS)/usr/bin ]; then touch $(RS)/base.partial && \
	    $(R) debootstrap --variant=minbase --components=main,universe \
	    $(UBUNTU_RELEASE) $(RFS) $(UBUNTU_MIRROR); fi
	rm -f $(RS)/base.partial
	touch $@
endif
ifeq ($(ROOTFS_FLAVOR),fedora)
# The index, this arch's manifest, then each layer a target, in the
# manifest's order (layers.mk, made from the manifest).  A root already
# there, with no layer of this file's, is taken as it is.
ifeq ($(wildcard $(RS)/base),)
ifneq ($(wildcard $(RFS)/usr/bin),)
ifeq ($(wildcard $(FEDORA_DIR)/x-*),)
FEDORA_TAKEN := 1
endif
endif
endif
ifndef FEDORA_TAKEN
-include $(FEDORA_DIR)/layers.mk
endif
$(RS)/base: $(RS)/flavor
	touch $@

$(FEDORA_DIR)/source: FORCE | $(FEDORA_DIR)
	$(call rootfs_list,$(FEDORA_BASE) $(FEDORA_TAG) $(FEDORA_ARCH))
$(FEDORA_DIR)/index.json: $(FEDORA_DIR)/source
	@echo "rootfs: WARNING: fedora base '$(FEDORA_IMAGE):$(FEDORA_TAG)'" \
	    "is NOT signature-verified (registry TLS + layer digest only)" >&2
	$(FEDORA_CURL) -m 60 -H '$(strip $(FEDORA_ACCEPT))' \
	    '$(FEDORA_BASE)/manifests/$(FEDORA_TAG)' -o $@.tmp
	mv $@.tmp $@
# This arch's digest in the index.  It pairs a digest with its arch by
# "}"-delimited record, which holds as the registry writes "digest"
# before the entry's "platform".
$(FEDORA_DIR)/arch: $(FEDORA_DIR)/index.json
	awk 'BEGIN { RS = "}" } /"digest"/ && /"$(FEDORA_ARCH)"/ { for (i = 1; \
	    i <= NF; i++) if ($$i ~ /sha256:/) { gsub(/[",]/, "", $$i); \
	    print $$i; exit } }' $< > $@.tmp
	@[ -s $@.tmp ] || { echo "rootfs: fedora: no $(FEDORA_ARCH)" \
	    "manifest in the index" >&2; rm -f $@.tmp; exit 1; }
	mv $@.tmp $@
$(FEDORA_DIR)/manifest.json: $(FEDORA_DIR)/arch
	$(FEDORA_CURL) -m 60 -H '$(strip $(FEDORA_ACCEPT))' \
	    "$(FEDORA_BASE)/manifests/$$(cat $<)" -o $@.tmp
	mv $@.tmp $@
# The layers: the digests in "layers":[...], which holds no "]" of its
# own, so the config blob before it is not one.  Each layer's fetch
# follows the extract before it, under -j too: a layer that fails
# leaves the ones before it extracted.  The blobs are intermediate,
# gone after.
$(FEDORA_DIR)/layers.mk: $(FEDORA_DIR)/manifest.json
	@l=$$(awk -v RS='' '{ i = index($$0, "\"layers\":["); if (i) { \
	    s = substr($$0, i + 10); print substr(s, 1, index(s, "]") - 1) \
	    } }' $< | grep -o 'sha256:[0-9a-f]\{64\}' | cut -c8-) && \
	    [ -n "$$l" ] || { echo "rootfs: fedora: no layers in the" \
	    "manifest" >&2; exit 1; }; p='$$(RS)/flavor'; { for h in $$l; do \
	    printf '$$(FEDORA_DIR)/x-%s: $$(FEDORA_DIR)/blob-%s %s\n' \
	    $$h $$h "$$p"; printf '$$(FEDORA_DIR)/blob-%s: | %s\n' $$h "$$p"; \
	    printf '.INTERMEDIATE: $$(FEDORA_DIR)/blob-%s\n' $$h; \
	    p='$$(FEDORA_DIR)/x-'$$h; done; printf '$$(RS)/base: %s\n' \
	    "$$p"; } > $@.tmp
	mv $@.tmp $@
$(FEDORA_DIR)/blob-%:
	$(FEDORA_CURL) -m 300 '$(FEDORA_BASE)/blobs/sha256:$*' -o $@.tmp
	@[ "$$(sha256sum < $@.tmp | cut -c1-64)" = $* ] || { echo "rootfs:" \
	    "fedora: layer digest mismatch for sha256:$*" >&2; rm -f $@.tmp; \
	    exit 1; }
	mv $@.tmp $@
# File capabilities from an image no signature vouches for are not made
# real; its /dev is not taken.
$(FEDORA_DIR)/x-%:
	$(R) install -d $(RFS)
	$(R) tar -C $(RFS) -xpf $(FEDORA_DIR)/blob-$* --numeric-owner \
	    --xattrs --xattrs-exclude=security.capability --exclude='dev/*'
	touch $@
endif

# The packages: upgraded after the base, and again whenever
# ROOTFS_UPGRADE is given; then the extras, the session's, the apps.
$(RS)/upgraded: $(RS)/base $(if $(ROOTFS_UPGRADE),FORCE)
	@! pgrep -x scrotwmd > /dev/null 2>&1 || echo "rootfs: WARNING:" \
	    "scrotwmd is running: upgrading under its sessions can crash" \
	    "them" >&2
	$(rootfs_upgrade)
	touch $@
$(RS)/extra: $(RS)/upgraded $(RS)/extra.list
	$(if $(strip $(ROOTFS_EXTRA)),$(rootfs_extra))
	touch $@
$(RS)/session: $(RS)/extra $(RS)/packages.list $(RS)/essentials
	$(rootfs_session)
	touch $@
$(RS)/apps: $(RS)/session $(RS)/packages.list
	$(rootfs_apps)
	touch $@

# Void: NVIDIA's files, out of the nvidia package at nvidia-libs' own
# version, downloaded, not installed.
ifeq ($(ROOTFS_FLAVOR),void)
$(RS)/nvidia: $(RS)/apps
	v=$$($(R) xbps-query -r $(RFS) -p pkgver nvidia-libs) && \
	    v=$${v#nvidia-libs-} && c=$(RFS)/$(rootfs_cache)/nvidia-json && \
	    $(R) rm -rf $$c && $(VOID_INSTALL) -c $$c -D "nvidia-$$v" \
	    > /dev/null && x=$$c/nvidia-$$v.$$(xbps-uhelper -r $(RFS) \
	    arch).xbps && [ -f $$x ] && zstd -dcq $$x | $(R) tar -C $(RFS) \
	    -xf - $(ROOTFS_NVIDIA_FILES) && $(R) rm -rf $$c
	touch $@
else
$(RS)/nvidia: $(RS)/apps
	touch $@
endif

# The launcher makes nothing in a root: pivot_root's .old_root, what it
# mounts over, the share's and the points' mount points
# (doc/design-timemachine.md), the daemon's and a home's (/opt/scrotwmd,
# /home/work), and /lib/firmware, which PID 1 of a VM with a whole GPU
# binds the signed firmware over.  The root itself 0755: a session runs
# as its own uid and must pass through / to reach anything.
ROOTFS_MOUNTS = .old_root proc sys run dev etc share opt/scrotwmd home/work \
	points lib/firmware
$(RS)/mounts: $(RS)/nvidia
	$(R) chmod 0755 $(RFS)
	for d in $(ROOTFS_MOUNTS); do [ -d $(RFS)/$$d ] || \
	    $(R) install -d -m 0755 $(RFS)/$$d || exit 1; done
	[ -d $(RFS)/tmp ] || $(R) install -d -m 1777 $(RFS)/tmp
	[ -d $(RFS)/var/tmp ] || $(R) install -d -m 1777 $(RFS)/var/tmp
	touch $@

# The locale, after the packages (ubuntu and fedora fetch one for it).
ROOTFS_LOCALE_LINE = $(ROOTFS_LOCALE) $(ROOTFS_LOCALE_CHARSET)
$(RS)/locale: $(RS)/nvidia $(RS)/locale.list
ifeq ($(ROOTFS_FLAVOR),void)
	c=$(RFS)/etc/default/libc-locales; l='$(ROOTFS_LOCALE_LINE)'; \
	    if grep -qs "^#*$$l" $$c; then $(R) sed -i "s/^#*$$l.*/$$l/" $$c; \
	    else printf '%s\n' "$$l" | $(R) tee -a $$c > /dev/null; fi
	$(R) xbps-reconfigure -r $(RFS) -f glibc-locales
endif
ifeq ($(ROOTFS_FLAVOR),ubuntu)
	$(APT) install locales
	$(R) rm -f $(RFS)/etc/locale.gen
	printf '%s\n' '$(ROOTFS_LOCALE_LINE)' | \
	    $(R) tee $(RFS)/etc/locale.gen > /dev/null
	$(R) chroot $(RFS) locale-gen
endif
ifeq ($(ROOTFS_FLAVOR),fedora)
	l='$(ROOTFS_LOCALE)'; $(call fedora_dnf,install \
	    "glibc-langpack-$${l%%_*}")
endif
	touch $@

# Terminus is a bitmap font, which fontconfig rejects by default; the
# cache rebuilt; a foot.ini, so a terminal is not foot's 8pt (a user's
# ~/.config/foot/foot.ini wins).
ROOTFS_FONTS_D = $(RFS)/etc/fonts/conf.d
ROOTFS_FOOT_INI = $(RFS)/etc/xdg/foot/foot.ini
$(RS)/desktop: $(RS)/locale
	if [ -d $(RFS)/usr/share/fontconfig/conf.avail ] && \
	    [ -d $(ROOTFS_FONTS_D) ]; then $(R) rm -f \
	    $(ROOTFS_FONTS_D)/70-no-bitmaps.conf \
	    $(ROOTFS_FONTS_D)/70-no-bitmaps-and-emoji.conf \
	    $(ROOTFS_FONTS_D)/70-no-bitmaps-except-emoji.conf && \
	    $(R) ln -sf ../../../usr/share/fontconfig/conf.avail/70-yes-bitmaps.conf \
	    $(ROOTFS_FONTS_D)/70-yes-bitmaps.conf; fi
	[ ! -x $(RFS)/usr/bin/fc-cache ] || \
	    $(R) chroot $(RFS) fc-cache -f > /dev/null 2>&1 || :
	if [ -e $(RFS)/usr/bin/foot ]; then \
	    $(R) install -d $(dir $(ROOTFS_FOOT_INI)) && \
	    $(R) rm -f $(ROOTFS_FOOT_INI) && printf '%s\n' \
	    '# scrotwmos default guest terminal look.' \
	    '# Override per-user in ~/.config/foot/foot.ini.' '[main]' \
	    'font=Terminus:style=Bold:pixelsize=18' 'login-shell=yes' '' \
	    '[scrollback]' 'lines=10000' | \
	    $(R) tee $(ROOTFS_FOOT_INI) > /dev/null; fi
	touch $@

# The base /etc.  A fedora tree's /etc files are symlinks to absolute
# paths: each is removed before it is written, and a symlink is never
# read, or the host's own /etc would be.  A session runs as its own
# session_uid, named in no passwd: only root and nobody are.  The ws*
# entries of an older tree go.  nsswitch: files, or glibc tries NIS and
# hangs in the namespace.  hosts: localhost, for a net=loopback session.
# locale.conf: the VM tier's init reads it.
ROOTFS_ETC = $(RFS)/etc
rootfs_ids_passwd = 'root:x:0:0:root:/root:/bin/sh' \
	'nobody:x:65534:65534:nobody:/var/empty:/sbin/nologin'
rootfs_ids_group = 'root:x:0:' 'nobody:x:65534:'
rootfs_ids_shadow = 'root:!:1:::::' 'nobody:!:1:::::'
# /etc/$(1) with the lines $(2), symlink-safe.
rootfs_etc_file = $(R) rm -f $(ROOTFS_ETC)/$(1) && printf '%s\n' $(2) | \
	$(R) tee $(ROOTFS_ETC)/$(1) > /dev/null
$(RS)/etc: $(RS)/nvidia $(RS)/locale.list
	for f in passwd group shadow; do $(R) rm -f $(ROOTFS_ETC)/$$f.new && \
	    { if [ -f $(ROOTFS_ETC)/$$f ] && [ ! -L $(ROOTFS_ETC)/$$f ]; then \
	    $(R) awk -F: '$$1 !~ /^ws[0-9]+$$/' $(ROOTFS_ETC)/$$f; else \
	    case $$f in passwd) printf '%s\n' $(rootfs_ids_passwd) ;; \
	    group) printf '%s\n' $(rootfs_ids_group) ;; \
	    shadow) printf '%s\n' $(rootfs_ids_shadow) ;; esac; fi; } | \
	    $(R) tee $(ROOTFS_ETC)/$$f.new > /dev/null && \
	    $(R) mv -f $(ROOTFS_ETC)/$$f.new $(ROOTFS_ETC)/$$f || exit 1; done
	$(R) chmod 644 $(ROOTFS_ETC)/passwd $(ROOTFS_ETC)/group
	$(R) chmod 600 $(ROOTFS_ETC)/shadow
	[ ! -f /etc/resolv.conf ] || $(R) cp --remove-destination \
	    /etc/resolv.conf $(ROOTFS_ETC)/resolv.conf
	$(call rootfs_etc_file,nsswitch.conf,'passwd:  files' 'group:   files' \
	    'shadow:  files' 'hosts:   files dns')
	$(call rootfs_etc_file,hostname,scrotwmos)
	$(call rootfs_etc_file,hosts,'127.0.0.1	localhost' '::1		localhost')
	$(call rootfs_etc_file,locale.conf,'LANG=$(ROOTFS_LOCALE)' 'LC_COLLATE=C')
	touch $@

# The package cache goes.
$(RS)/clean: $(RS)/mounts $(RS)/desktop $(RS)/etc
ifeq ($(ROOTFS_FLAVOR),ubuntu)
	$(R) chroot $(RFS) apt-get clean
else
	$(R) rm -rf $(RFS)/$(rootfs_cache)
endif
	touch $@

# What a session dies of when it is missing, checked in the files:
# DNS, NSS, localhost, root, a shell, the locale; and the void apps,
# whose set is built to be reproduced.  CA certificates and fonts, and
# ubuntu's and fedora's apps, which their packaging varies, a warning.
$(RS)/verified: $(RS)/clean
	@f=0; fail() { echo "rootfs: VERIFY FAIL: $$*" >&2; f=1; }; \
	    warn() { echo "rootfs: verify warn: $$*" >&2; }; \
	    [ -f $(ROOTFS_ETC)/resolv.conf ] || fail "no /etc/resolv.conf"; \
	    [ -f $(ROOTFS_ETC)/nsswitch.conf ] || fail "no /etc/nsswitch.conf"; \
	    [ -f $(ROOTFS_ETC)/hosts ] || fail "no /etc/hosts"; \
	    grep -q '^root:' $(ROOTFS_ETC)/passwd || fail "no root in passwd"; \
	    [ -e $(RFS)/bin/sh ] || [ -e $(RFS)/usr/bin/sh ] || fail "no /bin/sh"; \
	    [ -n "$$(ls $(ROOTFS_ETC)/ssl/certs 2>/dev/null)" ] || \
	    warn "no CA certificates (TLS fails)"; \
	    [ -d $(RFS)/usr/share/fonts ] || [ -d $(RFS)/usr/share/fontconfig ] || \
	    warn "no fonts"; \
	    w=$$(printf %s '$(ROOTFS_LOCALE)' | tr A-Z a-z | tr -cd a-z0-9); \
	    $(R) chroot $(RFS) locale -a 2>/dev/null | tr A-Z a-z | \
	    tr -cd 'a-z0-9\n' | grep -qx "$$w" || \
	    fail "locale $(ROOTFS_LOCALE) not generated"; \
	    if [ $(ROOTFS_FLAVOR) = void ]; then for a in chromium firefox gvim \
	    tmux; do [ -e $(RFS)/usr/bin/$$a ] || fail "no $$a"; done; \
	    ls $(RFS)/usr/lib/dri/*_dri.so > /dev/null 2>&1 || \
	    fail "no DRI driver in usr/lib/dri"; else \
	    [ -e $(RFS)/usr/bin/tmux ] || warn "no tmux"; \
	    ls $(RFS)/usr/lib/*/dri/*_dri.so $(RFS)/usr/lib/dri/*_dri.so \
	    $(RFS)/usr/lib64/dri/*_dri.so > /dev/null 2>&1 || \
	    warn "no DRI driver"; fi; \
	    [ $(ROOTFS_FLAVOR) != ubuntu ] || \
	    [ -f /usr/share/keyrings/ubuntu-archive-keyring.gpg ] || \
	    warn "the Release signature was not verified (no" \
	    "ubuntu-archive-keyring on this host)"; \
	    [ $$f -eq 0 ] || exit 1
	@echo "rootfs: $(ROOTFS_FLAVOR) root $(RFS)" \
	    "($$($(R) du -sh $(RFS) | cut -f1))"
	touch $@

# The session daemon, ROOTFS_AGENT, where a container session runs it
# (/opt/scrotwmd): an executable static ELF, installed again when it or
# its name changes.  The name is a plain path: it reaches root's shell.
ifneq ($(strip $(ROOTFS_AGENT)),)
export ROOTFS_AGENT
$(RS)/agent.path: FORCE | $(RS)
	@case "$$ROOTFS_AGENT" in *[!A-Za-z0-9/._+-]*) echo "rootfs:" \
	    "refusing ROOTFS_AGENT '$$ROOTFS_AGENT' (not a plain path)" >&2; \
	    exit 1 ;; esac
	$(call rootfs_list,$(ROOTFS_AGENT))
$(ROOTFS_AGENT):
	@echo "rootfs: no agent at $$ROOTFS_AGENT (make agent)" >&2; exit 1
$(RS)/agent: $(RS)/verified $(RS)/agent.path $(ROOTFS_AGENT)
	@[ -x "$$ROOTFS_AGENT" ] && readelf -h "$$ROOTFS_AGENT" \
	    > /dev/null 2>&1 && ! readelf -l "$$ROOTFS_AGENT" | \
	    grep -q INTERP || { echo "rootfs: $$ROOTFS_AGENT is not an" \
	    "executable static ELF" >&2; exit 1; }
	$(R) install -m 0755 "$$ROOTFS_AGENT" \
	    $(RFS)/opt/scrotwmd/scrotwmd.new
	$(R) mv -f $(RFS)/opt/scrotwmd/scrotwmd.new $(RFS)/opt/scrotwmd/scrotwmd
	touch $@
endif
