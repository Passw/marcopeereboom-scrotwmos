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
# mk/proof.mk -- the install proof, make install-proof: the media, proved
# in qemu, installs onto a blank disk, and every world of that disk opens.
# Included by the Makefile; each stage a target in PROOF_OUT, so a run
# that fails starts again at the stage that failed, and a new media, a
# new qemu_console or an edit here makes the stages again.
#
# Phase 1, install: the media boots under OVMF as a read-only USB stick
#   on xHCI; a blank NVMe disk is the target.  The plan and the passwords
#   come by fw_cfg (test media only), or STICK=1: on a copy of the stick,
#   unattended, as on metal.  dom0 (BASE=dom0): the worlds A/B (marco,
#   marcob; shell and firefox; a container session and three VM
#   sessions, vm1, vm2 and vm3, on workspaces 2 to 5; its share, its own,
#   vm1 and vm2 in it and vm3 not), the decoy, rescue.  The installer
#   fetches the worlds' packages from MIRROR, the one proof that needs the
#   network.  It must say INSTALL OK and power off: the kernel's "reboot:
#   Power down", qemu's exit 0, within the hour.  The wizard's first
#   question means the plan was not taken: refused at once.  A dom0's
#   second box (newbox) is the same plan installed again, under keys of
#   its own: time travel's dead-box restore takes it.
# Phase 2, dom0: six legs, each on its own copy of the installed disk
#   (a reflink where the file system has them), at once under -j, each
#   machine in a slot:
#   disk        the full verifier on the installed disk
#   stick       the same disk as a stick, booted beside another install's
#               disk (a LUKS2 swmdata of its own key) there from power-on:
#               every world opens the stick's swmdata and names the other
#               as not taken
#   travel      time travel (regress/test_travel.c): the home's points and
#               a USB backup place over boots an hour apart
#   travel-net  its network legs, NFS and SMB through the net VM, and the
#               dead box's home back on the second install
#   hotdisk     F6's hot-plug disks (test_travel.c's hotdisk and foreign):
#               a blank USB disk made ours, given to vm1, ejected, given
#               again and pulled; a FAT the host made given as it is
#   adddisk     swmtool unlock --add on the stick: a blank second disk
#               joined to swmdata before its mount, then found by its tag
#   PHASE2=0: none.
# Phase 2, byol (BASE=byol): the disk booted through its amber stub on a
#   NIC, the login typed at the stub's prompts, then its root opened with
#   the password and read.
# Phase 3, UPDATE=1 (dom0): a release and media of the worlds' repo at
#   revision 2, booted on a copy of the installed disk with the worlds to
#   update by fw_cfg: update-root in each world, every essential back,
#   scrotwmd at revision 2, update-boot by one slot each; then phase 4,
#   the full verifier again on it.
#
# The passwords go by the environment, never argv.  Files only: the disks
# are files in PROOF_OUT/w; no real disk is touched.  install-proof's
# output says each stage; each leg's is <leg>.log in PROOF_OUT.
#

PROOF_MK := $(lastword $(MAKEFILE_LIST))
comma := ,
PROOF_OUT ?= $(BUILDDIR)/install-proof
PW = $(PROOF_OUT)/w
BASE ?= dom0
STICK ?= 0
PHASE2 ?= 1
UPDATE ?= 0
DISK_GB ?= 24
OVMF ?= /usr/share/qemu/edk2-x86_64-code.fd
OVMF_VARS ?= /usr/share/qemu/edk2-i386-vars.fd
QC = $(BUILDDIR)/regress/qemu_console
# The verifier, what it sources and runs: a new one runs its legs again.
PROOF_SCRIPTS = scripts/appliance/verify-appliance-usb.sh \
    scripts/appliance/read-boot-log.sh regress/handoff_check.sh \
    regress/iommu_check.sh $(addprefix $(BUILDDIR)/regress/,handoff_scan \
    keys_open_disk ppm_region)
# What every stage takes: the media, its driver, this file, the proof's
# settings.  The media by a stamp of its size and time: make media made
# it first, and its own graph is not this make's to walk again.
PROOF_MEDIA = $(PW)/media.stat
PROOF_IN = $(PROOF_MEDIA) $(QC) $(PROOF_MK) $(PW)/proof.set
# The regress tools the stages run, made by regress's own appliance-tools
# (one make of it), so a stage made alone never runs one stale.
PROOF_TOOLS = $(QC) $(addprefix $(BUILDDIR)/regress/,qmp handoff_scan \
    keys_open_disk ppm_region test_travel)
$(PROOF_TOOLS) &: $(LIBSESSION_A) $(LIBKEYS_A) $(LIBCOMPAT_A) FORCE
	cd regress && $(MAKE) BUILDDIR=$(BUILDDIR) appliance-tools

# The proof's own settings, refused when a proof is asked for.
ifneq ($(filter $(PROOF_GOALS) proof-stages negative-legs web-legs wifi-legs,$(MAKECMDGOALS)),)
ifeq ($(filter dom0 byol,$(BASE)),)
$(error install-proof: BASE=$(BASE): dom0 or byol)
endif
ifeq ($(BASE)$(UPDATE),byol1)
$(error install-proof: UPDATE=1 is the dom0's update; a byol has none)
endif
endif

# A stage's line, and its failure said with the file to read.
proof_say = echo "install-proof: $(1)"
proof_die = { echo "install-proof: $(1)" >&2; exit 1; }

# What the proof needs before its hour, said at once: run as the user,
# KVM, sudo -n (the stick, the byol's root, the travel legs), the tools
# phase 2 makes the other install's disk with, the firmware, the drivers.
proof-preflight:
	@[ "$$(id -u)" -ne 0 ] || $(call proof_die,run as the user)
	@[ -e /dev/kvm ] || $(call proof_die,no /dev/kvm (the installs are too slow without))
	@sudo -n true 2> /dev/null || $(call proof_die,sudo -n refused (phase 2 reads the disks with it))
	@for t in cryptsetup sfdisk; do command -v $$t > /dev/null 2>&1 || \
	    $(call proof_die,no $$t (phase 2 makes another install's disk with it)); done
	@for f in $(OVMF) $(OVMF_VARS) $(QC) $(BUILDDIR)/regress/handoff_scan \
	    $(BUILDDIR)/regress/keys_open_disk; do [ -e $$f ] || \
	    $(call proof_die,missing $$f); done

# One machine: OVMF, the media $(2) a read-only USB stick on xHCI, the
# blank or installed NVMe disk $(3), qemu's user network on the NIC every
# boot of the disk has, an xHCI with nothing on it (its record sealed at
# install, for test_travel's devvm), four CPUs and 6 GiB, behind an IOMMU
# (no dom0 installs without one), in a slot; $(4) the run's own words (fw_cfg,
# markers); the serial to $(5), qemu_console's to $(6).  An hour, then
# the guest must power off by itself, qemu exit 0.
proof_machine = $(call proof_slot,$(QC) --ovmf $(OVMF) --vars $(1) \
    --img $(2) --usb-disk --ro --target $(3) --net --nic e1000e --usb-hcd \
    --smp 4 --mem 6144 --viommu $(4) --off --timeout 3600 > $(5) 2> $(6))

# --- phase 1 -------------------------------------------------------------

# The proof's settings, written when one changes: a new base, mirror,
# stick, disk size or firmware makes the installs again.
PROOF_REPO = $(or $(MIRROR),https://repo-fastly.voidlinux.org/current)
# PROOF_KBD: the install's keyboard; every key the legs type, at the
# stub and at the lock, is what its user types (qemu_console, SWM_LAYOUT).
PROOF_KBD ?= us
PROOF_SET = $(BASE) $(PROOF_REPO) $(STICK) $(DISK_GB) $(OVMF) $(OVMF_VARS) \
    $(PROOF_KBD)
$(PW)/proof.set: FORCE | $(PW)
	@printf '%s\n' '$(PROOF_SET)' | cmp -s - $@ 2> /dev/null || \
	    printf '%s\n' '$(PROOF_SET)' > $@

# The plan.
proof_plan_dom0 = 'base = dom0' 'keyboard = $(PROOF_KBD)' \
    'disk = $(proof_disk)' \
    'timezone = UTC' 'hostname = orchard' 'repo = $(PROOF_REPO)' \
    'allow_hotplug = yes' 'world[ab] = ab' 'world_users[ab] = marco,marcob' \
    'world_packages[ab] = shell,firefox' 'world_share[ab] = yes' \
    'world_lang[ab] = C.UTF-8' \
    'world_session[vm1] = ab' 'world_session_kind[vm1] = vm' \
    'world_session_ws[vm1] = 2' 'world_session_packages[vm1] = shell' \
    'world_session_share[vm1] = yes' \
    'world_session[vm2] = ab' 'world_session_kind[vm2] = vm' \
    'world_session_ws[vm2] = 3' 'world_session_packages[vm2] = shell' \
    'world_session_share[vm2] = yes' \
    'world_session[vm3] = ab' 'world_session_kind[vm3] = vm' \
    'world_session_ws[vm3] = 4' 'world_session_packages[vm3] = shell' \
    'world_session[box] = ab' 'world_session_kind[box] = container' \
    'world_session_ws[box] = 5' 'world_session_packages[box] = shell' \
    'world[decoy] = decoy' 'world_users[decoy] = decoy' \
    'world[rescue] = rescue' 'world_users[rescue] = rescue'
proof_plan_byol = 'base = byol' 'keyboard = $(PROOF_KBD)' \
    'disk = $(proof_disk)' \
    'timezone = UTC' 'hostname = orchard' 'user = marco' \
    "password_hash = $$h" 'packages = shell' \
    'serial_console = ttyS0,115200' 'repo = $(PROOF_REPO)'
proof_disk = $(if $(filter 1,$(STICK)),only,/dev/nvme0n1)
# byol's one password, marco's: the plan holds its hash, at the
# install's cost; the password itself goes by fw_cfg or the stick.
$(PW)/plan: $(PW)/proof.set $(PROOF_MK)
	@rm -f $@.tmp
ifeq ($(BASE),byol)
	@h=$$(printf '%s\n' "$$SWM_WPASS1" | openssl passwd -6 \
	    -salt "rounds=1000000\$$$$(openssl rand -hex 8)" -stdin) && \
	    printf '%s\n' $(proof_plan_byol) > $@.tmp
else
	@printf '%s\n' $(proof_plan_dom0) > $@.tmp
endif
	@[ $(STICK) != 1 ] || echo 'unattended = yes' >> $@.tmp
	@mv $@.tmp $@

# The credentials the plan's base takes, by fw_cfg or on the stick: the
# dom0's passwords, a user and password a line; byol's one passphrase.
$(PW)/pw: $(PROOF_MK) | $(PW)
	@(umask 077; printf 'marco %s\nmarcob %s\ndecoy %s\nrescue %s\n' \
	    "$$SWM_WPASS1" "$$SWM_WPASS2" "$$SWM_WPASS3" "$$SWM_WPASS4" \
	    > $@.tmp) && mv $@.tmp $@
$(PW)/passphrase: $(PROOF_MK) | $(PW)
	@(umask 077; printf '%s\n' "$$SWM_WPASS1" > $@.tmp) && mv $@.tmp $@
PROOF_CRED = $(if $(filter byol,$(BASE)),$(PW)/passphrase,$(PW)/pw)
PROOF_CRED_CFG = $(if $(filter byol,$(BASE)),opt/swmpassphrase,opt/swmpass)

# STICK=1: the plan and the credentials on a copy of the stick, as a user
# puts them there; nothing by fw_cfg.
$(PW)/stick.img: $(PROOF_MEDIA) $(PW)/plan $(PROOF_CRED) $(PROOF_MK)
	cp $(MEDIA_OUT) $@.tmp
	sudo -n sh -uc 'loop=$$(losetup -fP --show "$$1") || exit 1; \
	    mnt=$$(mktemp -d) rc=0 n=0; \
	    while [ ! -b "$${loop}p1" ] && [ $$n -lt 50 ]; do \
	    sleep 0.1; n=$$((n + 1)); done; \
	    { mount "$${loop}p1" "$$mnt" && mkdir -p "$$mnt/swm" && \
	    cp "$$2" "$$mnt/swm/plan" && cp "$$3" "$$mnt/swm/$$4" && \
	    sync; } || rc=1; \
	    umount "$$mnt" 2> /dev/null; rmdir "$$mnt"; losetup -d "$$loop"; \
	    exit $$rc' sh $@.tmp $(PW)/plan $(PROOF_CRED) \
	    $(if $(filter byol,$(BASE)),passphrase,passwords) || \
	    { rm -f $@.tmp; $(call proof_die,the plan not put on the stick); }
	mv $@.tmp $@

# By fw_cfg, or on the stick; the line that says the plan was taken.
PROOF_BOOT = $(if $(filter 1,$(STICK)),$(PW)/stick.img,$(MEDIA_OUT))
PROOF_CFG = $(if $(filter 1,$(STICK)),--want 'PLAN: stick$(comma) unattended',\
    --fw-cfg name=opt/swmplan$(comma)file=$(PW)/plan \
    --fw-cfg name=$(PROOF_CRED_CFG)$(comma)file=$(PROOF_CRED) \
    --want 'fw_cfg (test)')

# The plan installed onto the blank disk $@, its serial $@.serial: INSTALL
# OK, then the power-off.  A failure is said at once; the wizard's first
# question, or a refused plan, is a plan not taken.  Nothing is $@ until
# the install said so.
PROOF_DISK = $(PW)/target.img
$(PROOF_DISK) $(PW)/newbox.img: $(PROOF_IN) $(PW)/plan $(PROOF_CRED) \
    $(if $(filter 1,$(STICK)),$(PW)/stick.img) | $(PW) proof-preflight
	@rm -f $@.tmp $@.serial
	truncate -s $(DISK_GB)G $@.tmp
	cp $(OVMF_VARS) $@.vars
	@$(call proof_say,install a $(BASE) onto a blank $(DISK_GB) GiB NVMe disk ($(@F)))
	@$(call proof_machine,$@.vars,$(PROOF_BOOT),$@.tmp,$(PROOF_CFG) \
	    --done 'swm-install: INSTALL OK' \
	    --nogo 'swm-install: INSTALL FAILED' \
	    --nogo 'swm-install: keyboards: ' \
	    --nogo 'PLAN: refused' --want 'reboot: Power down',$@.serial,$@.driver) || \
	    { tail -30 $@.serial; cat $@.driver; rm -f $@.tmp; \
	    $(call proof_die,phase 1: $(@F) not installed (see $@.serial)); }
	@grep -a 'swm-install:' $@.serial | tail -5
	mv $@.tmp $@

# The live system's packages, beside the proof.
$(PROOF_OUT)/live-packages.txt: $(PROOF_MEDIA) | $(PW)
	if [ -d $(LIVE)/var/db/xbps ]; then xbps-query -r $(LIVE) -l; else \
	    echo "no live system at $(LIVE)"; fi > $@.tmp && mv $@.tmp $@

$(PROOF_MEDIA): FORCE | $(PW)
	@[ -f $(MEDIA_OUT) ] || $(call proof_die,no media at $(MEDIA_OUT) (make media))
	@stat -c '%s %Y' $(MEDIA_OUT) | cmp -s - $@ 2> /dev/null || \
	    stat -c '%s %Y' $(MEDIA_OUT) > $@

$(PW):
	mkdir -p $@

# --- phase 2, dom0 -------------------------------------------------------

# Another install's disk: GPT, its partition 2 a LUKS2 labelled swmdata
# of a key of its own, made and forgotten.
$(PW)/other.img: $(PROOF_MK) | $(PW)
	rm -f $@.tmp $@.luks
	truncate -s 64M $@.tmp $@.luks
	printf 'label: gpt\nstart=2048, size=32768, type=%s\nstart=34816, size=65536, type=%s, name=swmdata\n' \
	    C12A7328-F81F-11D2-BA4B-00A0C93EC93B \
	    0FC63DAF-8483-4772-8E79-3D69D8477DE4 | sfdisk -q $@.tmp > /dev/null
	head -c 64 /dev/urandom | cryptsetup luksFormat --type luks2 \
	    --label swmdata -q --key-file - --pbkdf pbkdf2 \
	    --pbkdf-force-iterations 1000 $@.luks
	dd if=$@.luks of=$@.tmp bs=512 seek=34816 count=65536 conv=notrunc \
	    status=none
	rm -f $@.luks
	mv $@.tmp $@

# A machine's run: the command $(1) in a slot, its output the log $(2),
# then $(4) either way; said as $(3), PASS in its seconds and the stamp,
# or FAILED and the log to read.
define proof_run
	@s=$$(date +%s); ( $(call proof_slot,$(1)) ) > $(2) 2>&1; rc=$$?; \
	    $(4) cat $(2); t=$$(( $$(date +%s) - s )); \
	    if [ $$rc -eq 0 ]; then \
	    $(call proof_say,$(3) PASS in $$t s); touch $@; else \
	    $(call proof_say,$(3) FAILED in $$t s (see $(2))); exit 1; fi
endef
# A leg, L: its own copy of the installed disk, $(PW)/<leg>.leg.img, the
# leg's command $(1) run, its output <leg>.log; the copy gone either way.
PROOF_LEGS = disk stick travel travel-net hotdisk adddisk
PROOF_LEG_IMG = $(PW)/$(L).leg.img
define proof_leg
	@cp --reflink=auto --sparse=always $(PROOF_DISK) $(PROOF_LEG_IMG)
	$(call proof_run,$(1),$(PROOF_OUT)/$(L).log,phase 2 $(L), \
	    rm -f $(PROOF_LEG_IMG) $(PW)/$(L).newbox.img;)
endef
# The full verifier on the disk $(4) as bus $(1), $(2) beside it, its
# output in $(3); the disk installed from VERIFY_MEDIA, whose manifest
# names its kernel stores' index.
VERIFY_MEDIA = $(MEDIA_OUT)
proof_verify = DISK_BUS=$(1) MEDIA=$(VERIFY_MEDIA) $(2) \
    sh scripts/appliance/verify-appliance-usb.sh $(4) $(3)
# test_travel's part, local, nfs or hotdisk, on the leg's copy, as root.
# FAIL_ON_SKIP: a leg that cannot run fails the proof, never passes it.
proof_travel = FAIL_ON_SKIP=1 OVMF=$(OVMF) \
    OVMF_VARS=$(OVMF_VARS) TRAVEL_ONLY=$(1) TRAVEL_NEWBOX=$(2) sudo -n \
    --preserve-env=SWM_WPASS1,SWM_WPASS2,SWM_WPASS3,SWM_WPASS4,OVMF,OVMF_VARS,FAIL_ON_SKIP,TRAVEL_ONLY,TRAVEL_NEWBOX \
    $(BUILDDIR)/regress/test_travel $(PROOF_LEG_IMG) $(PROOF_OUT)/$(L)
PROOF_LEG_IN = $(PROOF_DISK) $(PROOF_IN) $(PROOF_SCRIPTS)

# The verifier's legs, disk and stick, a stage each in order
# (verify-appliance-usb.sh's stages): the disk's own checks, each slot's
# world booted, a name with another's password.  A stage boots its own
# copy, <leg>.<stage>.img, of the disk the stage before it left, so a
# rerun boots the world that failed on the disk it first saw; the copy
# before it goes when it passes, but in the legs that keep them
# (VERIFY_KEEP).  Its stamp, <leg>.<stage>.ok, holds its
# seconds; its output is <leg>.<stage>.log.  A world's stage is two: its
# boot, <leg>.<world>.booted (PHASE=boot, its output <leg>.<world>.boot.log),
# which keeps what its checks read, and its checks, <leg>.<world>.ok
# (PHASE=check), so a check made again reads that boot again and does not
# boot it.  The boot goes again when what boots it changes: the disk, the
# media, this file, the script's boot (VERIFY_BOOT, by its digest), or its
# kept disk or boot record gone.  The worlds are the script's
# SLOTS, by their names.  The Wi-Fi's legs on the host's card are a leg
# of stages too, wifi (make check-appliance-wifi, below).
VERIFY_SCRIPT = scripts/appliance/verify-appliance-usb.sh
VERIFY_WORLDS := $(foreach s,$(shell sed -n \
    's/^SLOTS=$${SLOTS:-\(.*\)}$$/\1/p' $(VERIFY_SCRIPT)), \
    $(firstword $(subst :, ,$(s))))
$(if $(VERIFY_WORLDS),,$(error proof: no SLOTS in $(VERIFY_SCRIPT)))
# The script's boot, by digest: its head to its checks' mark, and
# world_boot; rewritten only when it changes.
VERIFY_BOOT = $(PW)/verify-boot.want
$(VERIFY_BOOT): FORCE | $(PW)
	@sed -n -e '1,/^# --- the checks ---$$/p' \
	    -e '/^# --- the boot ---$$/,/^# --- the boot ends ---$$/p' \
	    $(VERIFY_SCRIPT) | sha256sum > $@.new && \
	    { cmp -s $@.new $@ && rm -f $@.new || mv $@.new $@; }
VERIFY_STAGES = disk $(VERIFY_WORLDS) crossed
VERIFY_STAGES.disk = $(VERIFY_STAGES)
VERIFY_STAGES.stick = $(VERIFY_STAGES)
VERIFY_STAGES.wifi = $(WIFI_STAGES)
VERIFY_STAGES.update = $(VERIFY_STAGES)
# Each leg's name in what it says: wifi is no part of the install proof.
VERIFY_SAY.disk = phase 2 disk
VERIFY_SAY.stick = phase 2 stick
VERIFY_SAY.wifi = wifi
VERIFY_SAY.update = phase 4 update
VERIFY_LEGS = disk stick wifi update
# The disk each leg's first stage starts from: the installed disk, or,
# the update leg's (phase 4), the updated one.
VERIFY_BASE.disk = $(PROOF_DISK)
VERIFY_BASE.stick = $(PROOF_DISK)
VERIFY_BASE.wifi = $(PROOF_DISK)
VERIFY_BASE.update = $(PW)/update.img
VERIFY_STAMPS = $(foreach l,$(VERIFY_LEGS),$(foreach s, \
    $(VERIFY_STAGES.$(l)),$(PW)/$(l).$(s).ok))
VERIFY_DIR.disk = $(PROOF_OUT)
VERIFY_DIR.stick = $(PROOF_OUT)/stick
VERIFY_DIR.update = $(PROOF_OUT)/after-update
# The disk, stick and update legs keep each stage's disk, and each world's
# boot record and RAM verdict (the RAM itself is scanned and deleted in
# its boot), a pass of the leg too: a check made again reads them, and a
# stage's boot again replaces its own.  The disks are reflinked copies of
# one, so they hold little more than what each boot wrote.
VERIFY_KEEP.disk = 1
VERIFY_KEEP.stick = 1
VERIFY_KEEP.update = 1
$(PW)/disk.%.ok $(PW)/disk.%.booted: L = disk
$(PW)/disk.%.ok $(PW)/disk.%.booted: VERIFY_BUS = nvme
$(PW)/disk.%.ok $(PW)/disk.%.booted: VERIFY_OUT = $(VERIFY_DIR.disk)
$(PW)/stick.%.ok $(PW)/stick.%.booted: L = stick
$(PW)/stick.%.ok $(PW)/stick.%.booted: VERIFY_BUS = usb
$(PW)/stick.%.ok $(PW)/stick.%.booted: VERIFY_EXTRA = \
    OTHER_DISK=$(PW)/other.img
$(PW)/stick.%.ok $(PW)/stick.%.booted: VERIFY_OUT = $(VERIFY_DIR.stick)
$(PW)/update.%.ok $(PW)/update.%.booted: L = update
$(PW)/update.%.ok $(PW)/update.%.booted: VERIFY_BUS = nvme
$(PW)/update.%.ok $(PW)/update.%.booted: VERIFY_OUT = $(VERIFY_DIR.update)
# The updated disk is at revision 2: its kernel stores are that media's.
$(PW)/update.%.ok $(PW)/update.%.booted: VERIFY_MEDIA = $(PROOF_MEDIA2)
verify_cmd = $(call proof_verify,$(VERIFY_BUS),$(VERIFY_EXTRA), \
    $(VERIFY_OUT),$(PW)/$(L).$*.img) $*
# The wifi leg, verify-appliance-wifi.sh's legs in the order each needs
# the one before it on the disk: the firmware, F9's approval of the card,
# the scan, the join, the approval again with qemu's e1000e beside (the
# card a device of its own to F9 then), beside.  A stage's settings are
# its <stage>.set, in WIFI.  The firmware's swmtool is the media's
# (build/static/swmtool, the tree's has no device table): made by make
# media first, new when the media is (PROOF_MEDIA).
WIFI = $(PROOF_OUT)/wifi
WIFI_SCRIPT = scripts/appliance/verify-appliance-wifi.sh
WIFI_IN = $(WIFI_SCRIPT) regress/hostdev.sh
WIFI_STAGES = firmware approve scan join approve-wired beside
$(PW)/wifi.%.ok: L = wifi
$(PW)/wifi.%.ok: VERIFY_OUT = $(WIFI)/$*
$(PW)/wifi.%.ok: verify_cmd = $(wifi_env.$*) sh $(WIFI_SCRIPT) \
    $(or $(wifi_leg.$*),$*) $(PW)/wifi.$*.img $(VERIFY_OUT)
wifi_leg.approve-wired = approve
wifi_env.approve-wired = WIFI_WIRED=1
define verify_stage
	@mkdir -p $(VERIFY_OUT)
	cp --reflink=auto --sparse=always $(VERIFY_FROM) $(PW)/$(L).$*.img
	@s=$$(date +%s); ( $(call proof_slot,$(verify_cmd)) ) \
	    > $(PROOF_OUT)/$(L).$*.log 2>&1; rc=$$?; \
	    cat $(PROOF_OUT)/$(L).$*.log; t=$$(( $$(date +%s) - s )); \
	    if [ $$rc -ne 0 ]; then \
	    $(call proof_say,$(VERIFY_SAY.$(L)) $* FAILED in $$t s (see \
	    $(PROOF_OUT)/$(L).$*.log)); exit 1; fi; \
	    $(if $(VERIFY_KEEP.$(L)),,$(if $(filter-out $(PROOF_DISK),$(VERIFY_FROM)),rm -f $(VERIFY_FROM);)) \
	    echo $$t > $@
endef
# A world's boot, then its checks: the boot's seconds in its stamp, the
# check's added in the world's.
define verify_boot
	@mkdir -p $(VERIFY_OUT)
	cp --reflink=auto --sparse=always $(VERIFY_FROM) $(PW)/$(L).$*.img
	@s=$$(date +%s); ( $(call proof_slot,PHASE=boot $(verify_cmd)) ) \
	    > $(PROOF_OUT)/$(L).$*.boot.log 2>&1; rc=$$?; \
	    cat $(PROOF_OUT)/$(L).$*.boot.log; t=$$(( $$(date +%s) - s )); \
	    if [ $$rc -ne 0 ]; then \
	    $(call proof_say,$(VERIFY_SAY.$(L)) $* boot FAILED in $$t s (see \
	    $(PROOF_OUT)/$(L).$*.boot.log)); exit 1; fi; \
	    echo $$t > $@
endef
define verify_check
	@s=$$(date +%s); ( PHASE=check $(verify_cmd) ) \
	    > $(PROOF_OUT)/$(L).$*.log 2>&1; rc=$$?; \
	    cat $(PROOF_OUT)/$(L).$*.log; t=$$(( $$(date +%s) - s )); \
	    if [ $$rc -ne 0 ]; then \
	    $(call proof_say,$(VERIFY_SAY.$(L)) $* FAILED in $$t s (see \
	    $(PROOF_OUT)/$(L).$*.log)); exit 1; fi; \
	    echo $$(( t + $$(cat $<) )) > $@
endef
$(PW)/disk.%.ok:
	$(verify_stage)
$(PW)/stick.%.ok:
	$(verify_stage)
$(PW)/disk.%.booted:
	$(verify_boot)
$(PW)/stick.%.booted:
	$(verify_boot)
$(PW)/update.%.ok:
	$(verify_stage)
$(PW)/update.%.booted:
	$(verify_boot)
$(PW)/wifi.%.ok: $(WIFI_IN) $(WIFI)/%.set
	$(verify_stage)
# Leg $(1)'s stage $(2) after stage $(3): from the disk $(3) left, or,
# the first, from the leg's base disk; the leg's stamp after each, as it
# reads each one's log and time.  In a leg that keeps its stages' disks,
# a stage whose disk is gone runs again: the stage after it boots from
# that disk.
define verify_link
$(PW)/$(1).$(2).ok: VERIFY_FROM = $(if $(3),$(PW)/$(1).$(3).img,$(VERIFY_BASE.$(1)))
$(if $(filter $(2),$(VERIFY_WORLDS)),$(call verify_world,$(1),$(2),$(3)),\
$(PW)/$(1).$(2).ok: $(if $(3),$(PW)/$(1).$(3).ok,$(VERIFY_BASE.$(1)) \
    $(PROOF_IN) $(PROOF_SCRIPTS)) \
    $(if $(VERIFY_KEEP.$(1)),$(if $(wildcard $(PW)/$(1).$(2).img),,FORCE)))
$(PROOF_OUT)/$(1).ok: $(PW)/$(1).$(2).ok
endef
# A world's two, after stage $(3), which is never none: the disk's.  Its
# checks a static pattern rule, as its boot is a pattern's: $* the world.
define verify_world
$(PW)/$(1).$(2).booted: VERIFY_FROM = $(PW)/$(1).$(3).img
$(PW)/$(1).$(2).booted: $(VERIFY_BASE.$(1)) $(PROOF_IN) $(VERIFY_BOOT) \
    regress/handoff_check.sh $(BUILDDIR)/regress/handoff_scan \
    $(if $(and $(wildcard $(PW)/$(1).$(2).img), \
    $(wildcard $(VERIFY_DIR.$(1))/$(2).boot)),,FORCE) | $(PW)/$(1).$(3).ok
$(PW)/$(1).$(2).ok: $(PW)/$(1).%.ok: $(PW)/$(1).%.booted $(PROOF_SCRIPTS)
	$$(verify_check)
endef
$(foreach l,$(VERIFY_LEGS),$(eval verify_last :=)$(foreach s, \
    $(VERIFY_STAGES.$(l)), \
    $(eval $(call verify_link,$(l),$(s),$(verify_last))) \
    $(eval verify_last := $(s))))
$(PW)/stick.$(firstword $(VERIFY_STAGES)).ok: $(PW)/other.img
$(addprefix $(PROOF_OUT)/,$(addsuffix .ok,$(VERIFY_LEGS))): \
    $(PROOF_OUT)/%.ok:
	@cat $(foreach s,$(VERIFY_STAGES.$*),$(if $(filter $(s),$(VERIFY_WORLDS)), \
	    $(PROOF_OUT)/$*.$(s).boot.log) $(PROOF_OUT)/$*.$(s).log) \
	    > $(PROOF_OUT)/$*.log
	$(if $(VERIFY_KEEP.$*),,@rm -f $(PW)/$*.$(lastword $(VERIFY_STAGES.$*)).img)
	@t=$$(cat $(addprefix $(PW)/$*.,$(addsuffix .ok, \
	    $(VERIFY_STAGES.$*))) | awk '{ s += $$1 } END { print s }'); \
	    $(call proof_say,$(VERIFY_SAY.$*) PASS in $$t s)
	touch $@
$(PROOF_OUT)/travel.ok: $(PROOF_LEG_IN) $(BUILDDIR)/regress/test_travel
	@mkdir -p $(PROOF_OUT)/travel
	$(call proof_leg,$(call proof_travel,local,))
# The dead box's restore writes the second install: a copy of it too.
$(PROOF_OUT)/travel-net.ok: $(PROOF_LEG_IN) $(PW)/newbox.img \
    $(BUILDDIR)/regress/test_travel
	@mkdir -p $(PROOF_OUT)/travel-net
	@cp --reflink=auto --sparse=always $(PW)/newbox.img \
	    $(PW)/travel-net.newbox.img
	$(call proof_leg,$(call proof_travel,nfs,$(PW)/travel-net.newbox.img))
$(PROOF_OUT)/hotdisk.ok: $(PROOF_LEG_IN) $(BUILDDIR)/regress/test_travel
	@mkdir -p $(PROOF_OUT)/hotdisk
	$(call proof_leg,$(call proof_travel,hotdisk,))
# swmtool unlock --add on the stick: a second disk joined before the
# mount, then found by its tag (verify-appliance-adddisk.sh).
ADDDISK_SCRIPT = scripts/appliance/verify-appliance-adddisk.sh
$(PROOF_OUT)/adddisk.ok: $(PROOF_LEG_IN) $(ADDDISK_SCRIPT)
	$(call proof_leg,MEDIA=$(MEDIA_OUT) OVMF=$(OVMF) \
	    OVMF_VARS=$(OVMF_VARS) sh $(ADDDISK_SCRIPT) $(PROOF_LEG_IMG) \
	    $(PROOF_OUT)/adddisk)

# --- phase 2, byol -------------------------------------------------------

# The stub's login typed at its prompts, marco's password from the
# environment; dracut must ask nothing.  Then the serial getty's login,
# and two and a half minutes for the lease, swm-wl and the page cache:
# the boot is cut off, the root's log replayed at the mount, and read.
# Its own copy of the disk, as a leg's.
PROOF_BYOL_CHECKS = \
    'time travel'\''s host, ttd: in the tree, its service on, and it ran|test -x $$R/usr/lib/scrotwmos/build/bin/ttd/ttd && test -L $$R/etc/runit/runsvdir/default/ttd && sudo -n grep -q "ttd: up" $$R/var/log/ttd/current' \
    'the root is the store'\''s image, its points'\'' dir beside it|test -f $$R.store/images/root.img && test -d $$R.store/images/tt && test -d $$R/swmdata' \
    'swm-wl came up on its display|sudo -n grep -q "Running on Wayland display" $$R/var/log/swm-wl.log' \
    'dhcpcd took a lease (byol is on the host'\''s DHCP)|sudo -n sh -c "ls $$R/var/db/dhcpcd/*.lease" > /dev/null' \
    'the login is marco, with bash|grep -q "^marco:.*:/bin/bash$$" $$R/etc/passwd' \
    'the session essentials|has bash ksh foot wmenu grim zstd xz bzip2 curl vim tmux rsync less' \
    'the shell set: tmux, vim, git, rg|has tmux vim git rg' \
    'the rescue set: cryptsetup, ddrescue, nvme, parted|has cryptsetup ddrescue nvme parted' \
    'swm-wl'\''s runtime: wlroots 0.20|ls $$R/usr/lib/libwlroots-0.20.so* > /dev/null' \
    'swmtool on the PATH: the tree'\''s static one, and it runs|[ "$$(readlink $$R/usr/local/bin/swmtool)" = /usr/lib/scrotwmos/build/static/swmtool ] && $$R/usr/lib/scrotwmos/build/static/swmtool help > /dev/null' \
    'wheel is root'\''s by sudo|sudo -n grep -qx "%wheel ALL=(ALL:ALL) ALL" $$R/etc/sudoers.d/wheel' \
    'the power button: acpid on|test -L $$R/etc/runit/runsvdir/default/acpid' \
    'a login on tty1|test -L $$R/etc/runit/runsvdir/default/agetty-tty1' \
    'no login on tty2, swm-wl'\''s|test ! -L $$R/etc/runit/runsvdir/default/agetty-tty2' \
    'a login on the serial console, ttyS0 at 115200|test -L $$R/etc/runit/runsvdir/default/swm-getty-ttyS0 && grep -qx BAUD_RATE=115200 $$R/etc/sv/swm-getty-ttyS0/conf' \
    'the serial console'\''s getty asked for a login|grep -aq "orchard login:" $(PROOF_OUT)/byol-boot.log'
$(PROOF_OUT)/byol.ok: $(PROOF_DISK) $(PROOF_IN) $(SWMTOOL_BIN)
	@cp --reflink=auto --sparse=always $(PROOF_DISK) $(PW)/byol.img
	@cp $(OVMF_VARS) $(PW)/byol.vars
	@$(call proof_say,phase 2 -- boot the byol then read its disk)
	@$(call proof_slot,$(QC) --img $(PW)/byol.img \
	    --nvme-disk --ovmf $(OVMF) --vars $(PW)/byol.vars --net \
	    --nic e1000e --vga-std --mem 4096 \
	    --expect "USERNAME: " --send marco \
	    --expect "PASSWORD: " --send-env SWM_WPASS1 \
	    --nogo "Enter passphrase for" --done "orchard login:" \
	    --timeout 480 --wait 150 > $(PROOF_OUT)/byol-boot.log \
	    2> $(PW)/byol.driver) || { tail -10 $(PW)/byol.driver; \
	    rm -f $(PW)/byol.img; $(call proof_die,phase 2: the byol did \
	    not boot through its stub (see $(PROOF_OUT)/byol-boot.log)); }
	@sudo -n --preserve-env=SWM_WPASS1 sh -uc ' \
	    img=$$1 R=$$2 st=$$3; shift 3; \
	    loop=$$(losetup -fP --show "$$img") || exit 1; \
	    trap "umount $$R 2> /dev/null; $$st store close swmproofroot \
	    $$R.store 2> /dev/null; cryptsetup close swmproofroot \
	    2> /dev/null; losetup -d $$loop" EXIT; udevadm settle; \
	    dev=$$(blkid -o device -t TYPE=crypto_LUKS $$loop"p"*) || \
	    { echo "install-proof: no LUKS root on $$img"; exit 1; }; \
	    printf %s "$$SWM_WPASS1" | cryptsetup open --key-file - \
	    "$$dev" swmproofroot || exit 1; mkdir -p $$R; \
	    mkdir -p $$R.esp; mount -o ro $$loop"p1" $$R.esp || exit 1; \
	    printf "%s\n" "$$SWM_WPASS1" | $$st store open \
	    /dev/mapper/swmproofroot swmproofroot $$R.store esp:$$R.esp || \
	    { umount $$R.esp; exit 1; }; umount $$R.esp; \
	    mount -o ro "$$($$st store dev /dev/mapper/swmproofroot \
	    swmproofroot)" $$R || exit 1; \
	    has() { for b; do [ -x $$R/usr/bin/$$b ] || return 1; done; }; \
	    f=0; for c; do w=$${c%%|*}; if eval "$${c#*|}"; then \
	    echo "install-proof: ok: $$w"; else \
	    echo "install-proof: FAIL: $$w"; f=1; fi; done; \
	    [ $$f = 0 ] || tail -30 $$R/var/log/swm-wl.log; exit $$f' \
	    sh $(PW)/byol.img $(PW)/byol.root $(abspath $(SWMTOOL_BIN)) \
	    $(PROOF_BYOL_CHECKS) || \
	    { rm -f $(PW)/byol.img; $(call proof_die,phase 2: the byol is \
	    wrong (see $(PROOF_OUT)/byol-boot.log)); }
	@rm -f $(PW)/byol.img
	touch $@

# --- phase 3 and 4, the update (UPDATE=1, dom0) --------------------------

# The worlds' repo at revision 2: its release, then its media, each made
# by this tree's own make into the proof's directory, the media's tree
# its own (MEDIA_DIR): the build's media is never the update's.  The
# stamps are the proof's; the image is the make's (MEDIA_OUT), named by
# no rule here.
PROOF_REL2 = $(PW)/release-r2
PROOF_MEDIA2 = $(PW)/install-media-r2.img
PROOF_R2 = SWM_PKG_REV=2 $(MAKE) RELEASE_KEY=test RELEASE_OUT=$(PROOF_REL2)
$(PW)/release-r2.ok: $(PROOF_MEDIA) $(PROOF_MK)
	$(PROOF_R2) release > $(PROOF_OUT)/release-r2.log 2>&1 || \
	    $(call proof_die,phase 3: make release at revision 2 (see \
	    $(PROOF_OUT)/release-r2.log))
	touch $@
$(PW)/media-r2.ok: $(PW)/release-r2.ok
	$(PROOF_R2) MEDIA_OUT=$(PROOF_MEDIA2) MEDIA_DIR=$(PW)/media-r2 \
	    $(if $(MIRROR),MIRROR=$(MIRROR)) install-media \
	    > $(PROOF_OUT)/media-r2.log 2>&1 || \
	    $(call proof_die,phase 3: the media at revision 2 (see \
	    $(PROOF_OUT)/media-r2.log))
	touch $@

# The worlds to update, by fw_cfg: the repo; the session essentials, as
# answer.c lists them, and the one each root has removed before (DROP),
# for it to bring back; a user and password each, and marco's sessions.
PROOF_ESS := $(shell sed -n '/^const char \*const[	 ]*answer_essentials\[\] = {/,/NULL/p' \
    installer/answer.c | sed -n 's/^[^"]*//; /"/p' | tr -d '",' | tr -s ' \n' ' ')
PROOF_DROP = less
PROOF_SESS = vm1 vm2 vm3 box
PROOF_ESS_WHY = $(if $(filter zstd,$(PROOF_ESS)),$(if $(filter \
    $(PROOF_DROP),$(PROOF_ESS)),,$(PROOF_DROP) is not an essential), \
    answer.c's essentials not read)
ifneq ($(strip $(PROOF_ESS_WHY)),)
$(PW)/update.img: proof-no-essentials
proof-no-essentials:
	@$(call proof_die,phase 3: $(PROOF_ESS_WHY) ($(PROOF_ESS)))
endif
proof_upd = { $(if $(MIRROR),echo 'repo $(MIRROR)';) \
    echo 'essentials $(strip $(PROOF_ESS))'; echo 'drop $(PROOF_DROP)'; \
    printf 'marco %s %s\nrescue %s\ndecoy %s\n' "$$SWM_WPASS1" \
    '$(PROOF_SESS)' "$$SWM_WPASS4" "$$SWM_WPASS3"; }
# What the update's serial must say: every root's essentials at
# install, the one dropped, every one after update-root; each world's
# scrotwmd at revision 2 and its boot updated alone, no fallback ($$u).
PROOF_ROOTS = marco $(addprefix marco/,$(PROOF_SESS)) rescue decoy
proof_rev_re = swm-install: update: $$u: scrotwmd-0\.[0-9]+_2$$
proof_boot_re = swm-install: update-boot: $$u: Boot release [0-9.]+ [0-9-]+ [0-9:]+ UTC \(was [0-9.]+ [0-9-]+ [0-9:]+ UTC\)$$

# Phase 3: the update on a copy of the installed disk, the copy kept as
# the updated disk once every line is there; nothing is $@ before.
$(PW)/update.img: $(PROOF_DISK) $(PW)/media-r2.ok $(PROOF_IN)
	@cp --reflink=auto --sparse=always $(PROOF_DISK) $@.tmp
	@cp $(OVMF_VARS) $(PW)/update.vars
	@(umask 077; $(proof_upd) > $(PW)/upd)
	@$(call proof_say,phase 3 -- the update: the worlds' repo at revision 2)
	@$(call proof_machine,$(PW)/update.vars,$(PROOF_MEDIA2),$@.tmp,\
	    --fw-cfg name=opt/swmupdate$(comma)file=$(PW)/upd \
	    --done 'swm-install: UPDATE OK' \
	    --nogo 'swm-install: INSTALL FAILED',$(PROOF_OUT)/update.serial,$(PW)/update.driver) || \
	    { rm -f $(PW)/upd $@.tmp; tail -30 $(PROOF_OUT)/update.serial; \
	    $(call proof_die,phase 3: the update failed (see \
	    $(PROOF_OUT)/update.serial)); }
	@rm -f $(PW)/upd
	@tr -d '\r' < $(PROOF_OUT)/update.serial > $(PW)/update.lines
	@grep -a 'swm-install: \(update\|essentials\)' $(PW)/update.lines
	@bad=; for t in $(PROOF_ROOTS); do for l in \
	    "essentials at install: $$t: ok" \
	    "essentials dropped: $$t: $(PROOF_DROP)" \
	    "essentials after update-root: $$t: ok"; do \
	    grep -aqxF "swm-install: $$l" $(PW)/update.lines || \
	    bad="$$bad $$l;"; done; done; [ -z "$$bad" ] || { rm -f $@.tmp; \
	    $(call proof_die,phase 3: the essentials not in every \
	    root:$$bad); }
	@for u in marco rescue decoy; do \
	    grep -aqE "$(proof_rev_re)" $(PW)/update.lines && \
	    grep -aqE "$(proof_boot_re)" $(PW)/update.lines || { \
	    rm -f $@.tmp; $(call proof_die,phase 3: $$u's root not at \
	    revision 2 or its boot not one slot alone); }; done
	@$(call proof_say,phase 3 PASS -- every root has every essential at install and after update-root; each world at revision 2; each boot one slot alone)
	mv $@.tmp $@

# Phase 4: the full verifier on the updated disk, the update leg of the
# verifier's (VERIFY_LEGS): its stages from update.img, $(PROOF_OUT)/update.ok
# when they pass.

# --- the installs that must fail -----------------------------------------

# make check-appliance-negative: the media refuses, and writes nothing; or fails
# after it wrote, and leaves nothing that boots.  Each leg boots the
# media as phase 1 does, against a blank target of its own, until
# "swm-install: INSTALL FAILED" for its own reason; the machine must
# still be up 20 s later (qemu runs -no-reboot: a reboot or a power-off
# ends it), and the target every byte zero:
#   no-network  a NIC with nothing behind it: no lease, "no network";
#   no-pass     the plan and no passwords file: swmtool refuses;
#   no-disk     a plan naming a disk the machine does not have;
# but for one, whose target must be written and not boot:
#   no-repo     a mirror of the leg's own that holds the index and no
#               package: the network and the mirror pass, the fill fails
#               after the disk was partitioned, and the ESP has no
#               \EFI\BOOT\BOOTX64.EFI (the stub is written last).
# Each leg its own target, at once under -j, each machine in a slot; its
# serial <leg>.serial and qemu_console's <leg>.log in NEG.
NEG = $(BUILDDIR)/install-negative
NEG_LEGS = no-network no-pass no-disk no-repo
NEG_STAMPS = $(addprefix $(NEG)/,$(addsuffix .ok,$(NEG_LEGS)))
$(NEG):
	mkdir -p $@
# The dom0's plan, on the one NVMe disk the leg's machine has; no-disk's
# names another, no-repo's the mirror at 10.0.2.100 (qemu_console
# --http-dir), which holds MIRROR's index alone.
$(NEG)/plan: $(PW)/proof.set $(PROOF_MK) | $(NEG)
	@printf '%s\n' $(subst disk = $(proof_disk),disk = /dev/nvme0n1, \
	    $(proof_plan_dom0)) > $@.tmp && mv $@.tmp $@
$(NEG)/plan.no-disk: $(NEG)/plan
	sed 's|^disk = .*|disk = /dev/nvme1n1|' $< > $@.tmp && mv $@.tmp $@
$(NEG)/plan.no-repo: $(NEG)/plan
	sed 's|^repo = .*|repo = http://10.0.2.100/current|' $< > $@.tmp && \
	    mv $@.tmp $@
$(NEG)/repo/x86_64-repodata: $(PW)/proof.set
	@mkdir -p $(@D)
	curl -sf -o $@.tmp $(PROOF_REPO)/x86_64-repodata || \
	    { rm -f $@.tmp; $(call proof_die,no index from $(PROOF_REPO)); }
	mv $@.tmp $@
# Each leg: its NIC, its plan, its passwords or none, the lines its
# serial must say, and whether its target must be written.
neg_failed = swm-install: INSTALL FAILED
neg_exited = $(neg_failed): swmtool install exited
neg_net.no-network = --dead-net
neg_net.no-pass = --net
neg_net.no-disk = --net
neg_net.no-repo = --http-dir $(NEG)/repo
neg_plan.no-network = $(NEG)/plan
neg_plan.no-pass = $(NEG)/plan
neg_plan.no-disk = $(NEG)/plan.no-disk
neg_plan.no-repo = $(NEG)/plan.no-repo
neg_pass.no-network = $(PW)/pw
neg_pass.no-disk = $(PW)/pw
neg_pass.no-repo = $(PW)/pw
neg_want.no-network = --want '$(neg_failed): no network'
neg_want.no-pass = --want 'swmtool: no --passwords file (--batch never asks)' \
    --want '$(neg_exited) 3'
neg_want.no-disk = --want '/dev/nvme1n1 is not whole disk this machine has' \
    --want '$(neg_exited) 3'
neg_want.no-repo = --want '$(neg_exited) 1'
neg_written.no-repo = yes
$(foreach l,$(NEG_LEGS),$(eval $(NEG)/$(l).ok: $(neg_plan.$(l)) \
    $(neg_pass.$(l))))
$(NEG)/no-repo.ok: $(NEG)/repo/x86_64-repodata
neg_die = { echo "install-negative[$*]: FAIL ($(1); see $(NEG)/$*.serial)" \
    >&2; exit 1; }
# What partition 1 of the image $(1), the ESP, holds, read-only: loader
# (\EFI\BOOT\BOOTX64.EFI), no-loader, or no-fat (no FAT to hold one).
neg_esp = sudo -n sh -euc 'l=$$(losetup -f --show -r -P "$$1"); \
    m=$$(mktemp -d /var/tmp/swm-neg-esp.XXXXXX); trap "umount $$m \
    2> /dev/null || :; rmdir $$m; losetup -d $$l" EXIT; n=0; \
    while [ ! -e $${l}p1 ] && [ $$n -lt 50 ]; do sleep 0.1; \
    n=$$((n + 1)); done; if ! mount -o ro -t vfat $${l}p1 $$m \
    2> /dev/null; then echo no-fat; elif [ -e $$m/EFI/BOOT/BOOTX64.EFI ]; \
    then echo loader; else echo no-loader; fi' sh $(1)
# The target $(1) every byte zero; a written leg's written, its ESP made
# and no loader on it.
neg_zero = cmp -s -n $$(stat -c %s $(1)) $(1) /dev/zero
neg_target = $(if $(neg_written.$*),$(neg_written),$(neg_zero) || \
    $(call neg_die,the target disk was written))
neg_written = ! $(neg_zero) || \
    $(call neg_die,the install wrote nothing to the target); \
    e=$$($(neg_esp)) || e=; case $$e in no-loader) ;; \
    no-fat) $(call neg_die,no ESP: the install stopped before the fill) ;; \
    loader) $(call neg_die,the ESP has the loader: the failed install boots) ;; \
    *) $(call neg_die,cannot read the target's ESP) ;; esac
# The machine: OVMF, the media a read-only USB stick on xHCI, the blank
# NVMe target, two CPUs and 2 GiB, behind an IOMMU, in a slot; up past
# the marker, and never off by itself, which the leg reads in
# qemu_console's log (not proof_machine, whose NIC, size and power-off
# all differ).  A leg that fails keeps its <leg>.img and <leg>.vars to
# read; its rerun makes them new.
$(NEG_STAMPS): $(NEG)/%.ok: $(PROOF_IN) | $(NEG) proof-preflight
	@echo "install-negative[$*]: booting"
	@cp $(OVMF_VARS) $(NEG)/$*.vars
	@rm -f $(NEG)/$*.img && truncate -s 8G $(NEG)/$*.img
	@$(call proof_slot,$(QC) --ovmf $(OVMF) --vars $(NEG)/$*.vars \
	    --img $(MEDIA_OUT) --usb-disk --ro --target $(NEG)/$*.img \
	    $(neg_net.$*) --fw-cfg name=opt/swmplan$(comma)file=$(neg_plan.$*) \
	    $(if $(neg_pass.$*),--fw-cfg \
	    name=opt/swmpass$(comma)file=$(neg_pass.$*)) \
	    --smp 2 --mem 2048 --viommu --done '$(neg_failed)' $(neg_want.$*) \
	    --wait 20 --timeout 900 > $(NEG)/$*.serial 2> $(NEG)/$*.log) || \
	    $(call neg_die,no '$(neg_failed)' with its reason)
	@! grep -q '^qemu_console: qemu exited' $(NEG)/$*.log || \
	    $(call neg_die,the machine did not stay up after INSTALL FAILED)
	@$(call neg_target,$(NEG)/$*.img)
	@rm -f $(NEG)/$*.img $(NEG)/$*.vars
	@echo "install-negative[$*]: PASS -- $$(grep -a '$(neg_failed)' \
	    $(NEG)/$*.serial | head -1 | tr -d '\r'); up 20 s later"
	touch $@
negative-legs: $(NEG_STAMPS)
	@echo "install-negative: ALL PASS"
.PHONY: negative-legs

# --- the media's screens -------------------------------------------------

# make check-appliance-media: the media booted as metal boots it, with a
# display and nothing handed in, its screens shot and its questions
# answered (scripts/appliance/shot-install-media.sh, which says each
# boot): shots (the splash, the page, the wizard, man, the power button),
# retry (no link, then a link), static (an address typed in), update
# (no network).  Each boot its own target, at once under -j, each machine
# in a slot; its output <boot>.log in SHOTS, its serial and shots beside.
# The boots are the script's BOOTS.
SHOTS = $(BUILDDIR)/install-media-shots
SHOT_SCRIPT = scripts/appliance/shot-install-media.sh
SHOT_BOOTS := $(shell sed -n 's/^BOOTS="\(.*\)"$$/\1/p' $(SHOT_SCRIPT))
$(if $(SHOT_BOOTS),,$(error proof: no BOOTS in $(SHOT_SCRIPT)))
SHOT_STAMPS = $(addprefix $(SHOTS)/,$(addsuffix .ok,$(SHOT_BOOTS)))
$(SHOT_STAMPS): $(SHOTS)/%.ok: $(PROOF_MEDIA) $(PROOF_MK) $(SHOT_SCRIPT) \
    $(BUILDDIR)/regress/qmp | proof-preflight
	@mkdir -p $(SHOTS)
	$(call proof_run,timeout --foreground 600 sh $(SHOT_SCRIPT) \
	    $(SHOTS) $*,$(SHOTS)/$*.log,media-shots $*)
media-shots: $(SHOT_STAMPS)
	@echo "media-shots: ALL PASS; shots in $(SHOTS)"
.PHONY: media-shots

# --- the installed disk on the real internet -----------------------------

# make check-appliance-web: not a part of check-appliance, which must not
# need the internet.  Each world of verify-appliance-web.sh (its WORLDS,
# which says each boot) a target, a leg web-<world> on its own copy of
# the installed disk as a stick, at once under -j, each machine in a
# slot; its output web-<world>.log, its serials and screens in WEB.  A
# box offline (the script's SKIP, 77) fails it: this goal is asked for,
# never a pass.
WEB = $(PROOF_OUT)/web
WEB_SCRIPT = scripts/appliance/verify-appliance-web.sh
WEB_WORLDS := $(shell sed -n 's/^WORLDS="\(.*\)"$$/\1/p' $(WEB_SCRIPT))
$(if $(WEB_WORLDS),,$(error proof: no WORLDS in $(WEB_SCRIPT)))
WEB_STAMPS = $(addprefix $(WEB)/,$(addsuffix .ok,$(WEB_WORLDS)))
$(WEB_STAMPS): L = web-$*
$(WEB_STAMPS): $(WEB)/%.ok: $(PROOF_LEG_IN) $(WEB_SCRIPT) | proof-preflight
	@mkdir -p $(WEB)
	$(call proof_leg,sh $(WEB_SCRIPT) $(PROOF_LEG_IMG) $(WEB) $*)
web-legs: $(WEB_STAMPS)
	@echo "appliance-web: ALL PASS; screens in $(WEB)"
.PHONY: web-legs

# --- the net VM's Wi-Fi on the host's own card ---------------------------

# make check-appliance-wifi: not a part of check-appliance, as it takes a
# box whose Wi-Fi card, WIFI_HOST, is alone in its IOMMU group and lent
# by VFIO (regress/hostdev.sh, one lender at a time).  The wifi leg's
# stages (above) on copies of the installed disk, then the stick: the
# media with the card, apart from the disk.  join takes WIFI_ROW, read
# off scan's F5 shot (WIFI/scan/f5-scan.ppm), and WIFI_PASS; stick takes
# WIFI_NUM and WIFI_PASS: with none, the stage fails and says so, and
# the next make with them goes on from it.  A stage's settings in its
# .set, so a new row runs the join again and what follows it: each
# named, never an intermediate make removes after the run.
wifi_set.join = $(WIFI_ROW) $(WIFI_NAME) $(WIFI_PASS)
wifi_set.stick = $(WIFI_NUM) $(WIFI_PASS)
WIFI_SETS = $(addprefix $(WIFI)/,$(addsuffix .set,$(WIFI_STAGES) stick))
$(WIFI_SETS): $(WIFI)/%.set: FORCE
	@mkdir -p $(@D)
	@printf '%s\n' '$(WIFI_HOST) $(wifi_set.$*)' | cmp -s - $@ \
	    2> /dev/null || printf '%s\n' '$(WIFI_HOST) $(wifi_set.$*)' > $@
$(PW)/wifi.join.ok $(WIFI)/stick.ok: $(WIFI_PASS)
$(PW)/wifi.join.ok: $(WIFI_NAME)
$(WIFI)/stick.ok: $(PROOF_MEDIA) $(QC) $(WIFI_IN) $(WIFI)/stick.set \
    | proof-preflight
	$(call proof_run,sh $(WIFI_SCRIPT) stick $(MEDIA_OUT) \
	    $(WIFI)/stick,$(WIFI)/stick.log,wifi stick)
wifi-legs: $(PROOF_OUT)/wifi.ok $(WIFI)/stick.ok
	@echo "appliance-wifi: ALL PASS; screens in $(WIFI)"
.PHONY: wifi-legs

# --- the proof -----------------------------------------------------------

PROOF_STAGES = $(PROOF_OUT)/live-packages.txt \
    $(if $(filter byol,$(BASE)),$(PROOF_OUT)/byol.ok, \
    $(if $(filter 0,$(PHASE2)),$(PROOF_DISK) $(PW)/newbox.img, \
    $(addprefix $(PROOF_OUT)/,$(addsuffix .ok,$(PROOF_LEGS))))) \
    $(if $(filter 1,$(UPDATE)),$(PROOF_OUT)/update.ok)
proof_pass = $(if $(filter byol,$(BASE)),the media installs a byol$(comma) and it boots,the media installs$(if $(filter 0,$(PHASE2)),,$(comma) and every world opens)$(if $(filter 1,$(UPDATE)),; the update takes every world to revision 2$(comma) and every world still opens))
proof-stages: $(PROOF_STAGES)
	@$(call proof_say,PASS -- $(proof_pass))
.PHONY: proof-stages proof-preflight proof-no-essentials

# The stages' targets: each takes the test passwords in its environment,
# and its leg's name, L.
PROOF_TARGETS = $(PW)/pw $(PW)/passphrase $(PW)/plan $(PW)/stick.img \
    $(PROOF_DISK) $(PW)/newbox.img $(PW)/update.img \
    $(addprefix $(PROOF_OUT)/,$(addsuffix .ok,$(PROOF_LEGS) byol update)) \
    $(VERIFY_STAMPS) $(NEG_STAMPS) $(WEB_STAMPS) $(WIFI)/stick.ok
# marco's holds z and y: a QWERTZ keyboard types them on each other's key.
$(PROOF_TARGETS): export SWM_WPASS1 = zyklop12
$(PROOF_TARGETS): export SWM_WPASS2 = cherry12
$(PROOF_TARGETS): export SWM_WPASS3 = decoy123
$(PROOF_TARGETS): export SWM_WPASS4 = rescue12
# No preload (spectrwm's libswmhack) and no X display rides into qemu.
$(PROOF_TARGETS): export LD_PRELOAD =
$(PROOF_TARGETS): export DISPLAY =
$(PROOF_TARGETS): export SWM_LAYOUT = $(filter-out us,$(PROOF_KBD))
$(foreach l,$(filter-out $(VERIFY_LEGS),$(PROOF_LEGS)),$(eval \
    $(PROOF_OUT)/$(l).ok: L = $(l)))
