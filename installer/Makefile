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

# swmtool — host tooling (survey now; install/output later)

include ../mk/cc.mk
CFLAGS += $(TREE_CFLAGS)
# Repo-root includes ("installer/install.h", "lib/libswm/conflex.h") and
# getline(3)/asprintf(3) under _GNU_SOURCE, as libswm builds them.
CFLAGS += -D_GNU_SOURCE
# Bound at load: lib/libkeys/keys.c keys_stack_wipe.
LDFLAGS += -Wl,-z,now

# The release key the appliance's boot image must be signed with
# (lib/libkeys/release.mk): none, and swmtool lays no appliance down.
RELEASE_KEY ?=
include ../lib/libkeys/release.mk
include ../lib/libtpm/libtpm.mk
ifdef RELEASE_PK
KEY_CFLAGS += -DAPPLIANCE_RELEASE_PK='$(RELEASE_PK)'
endif
ifdef RELEASE_PK_TEST
KEY_CFLAGS += -DAPPLIANCE_RELEASE_PK_IS_TEST
endif
# The installer key, which swmtool release sign -i holds an installer
# kernel to; and the not-a-release mark (lib/libkeys/release.mk).
ifdef INSTALLER_PK
KEY_CFLAGS += -DAPPLIANCE_INSTALLER_PK='$(INSTALLER_PK)'
endif
ifdef RELEASE_PK_NOTREL
KEY_CFLAGS += -DAPPLIANCE_RELEASE_PK_NOT_RELEASE
endif
# The kernel key the VM kernels' index is signed with (kernels.c),
# RELEASE_KEY's (lib/libkeys/release.mk), as the launcher pins it: none,
# and swmtool lays no kernels.  regress builds swmtool-test with its TEST
# kernel key (KERNEL_PUB).
ifdef KERNEL_PK
KEY_CFLAGS += -DAPPLIANCE_KERNEL_PK='$(KERNEL_PK)'
endif
RELEASE_STAMP += $(KERNEL_PK)

B = $(BUILDDIR)/installer
PROG = $(B)/swmtool
# The product's directory: $(B), or wherever PROG names (regress builds
# swmtool-test and swmtool-nokey into its own).
PROGDIR = $(patsubst %/,%,$(dir $(PROG)))

# swmtool stays standalone: survey plus the install engine and the shared
# config lexer, no libswm archive, no compositor.  provision.c (the M7
# provisioner: keys.wrap, the ESP blobs, the encrypted images) links
# libkeys for the key hierarchy; upgrade.c (the boot update) finds the ESP
# by its label as the dom0 finds its disks (dom0_fstab.c), and drops
# capabilities for swmtool add's xbps-install as the launcher does
# (session_caps.c), and maps swmtool open's images as the monitor does
# (dmcrypt.c); release.c signs a release's kernels with libkeys.  vm.c runs
# byol's VMs (swmtool vm), each a runit service, vm_image.c its base
# images and the VMs made from them; vm_top.c is swmtool vm
# top, its sizes humanize_number(3)'s, libcompat's copy of libbsd's.
# vm_image_void.c is swmtool vm image build void, a Void base image.
# vm_image_fedora.c is swmtool vm image build fedora-45, its recipes,
# kickstart and pieces vm_recipe.c, vm_image_fedora/'s files baked in.
# lan0_link.c is swmtool lan0-link, byol's lan0 after its NIC's carrier,
# over net_nl.c's rtnetlink; vmnat.c is swmtool vmnat, byol's NAT bridge
# for its VMs, over net_nl.c, net_nat.c's nftables and net_tap.c's sysctls,
# its guests' resolver the host's (net_dns.c); vm_nic.c a VM's NICs and
# its address on that bridge; net_dhcp.c the tree's DHCP client, built in
# (SWM_DOM0_DHCP) for a container's lan0: dhcp, the host its client.
# The closefrom, mount API and timingsafe_bcmp shims are compiled in
# as source (empty where libc has them) rather than linking the
# libcompat archive, as are dom0_fstab.c, session_caps.c
# and dmcrypt.c rather than the libsession archive.
SRCS = swmtool.c install.c answer.c plan.c plan_gen.c disk.c execute.c preboot.c tpm.c provision.c appliance.c fill.c kernels.c firmware.c upgrade.c release.c vm.c vm_conf.c vm_image.c vm_image_void.c vm_image_fedora.c vm_recipe.c vm_image_openbsd.c vm_recipe_openbsd.c vm_qmp.c vm_top.c vm_fmt.c vm_net.c vm_deps.c vm_range.c sv.c ct.c ct_run.c ct_user.c ct_image.c ct_sum.c ct_quota.c vm_nic.c vm_fwd.c lan0_link.c vmnat.c ../lib/libdigest/sha256.c ../lib/libtpm/tpm2.c ../lib/libsignify/verify.c ../lib/libswm/conflex.c ../lib/libcompat/fparseln.c ../lib/libcompat/humanize_number.c ../lib/libcompat/closefrom.c ../lib/libcompat/mount_api.c ../lib/libcompat/timingsafe.c ../lib/libcompat/rw.c ../lib/libsession/beneath.c ../lib/libsession/session_rw.c ../lib/libsession/kernel_blob.c ../lib/libsession/dmcrypt.c ../lib/libsession/dom0_fstab.c ../lib/libsession/session_caps.c ../lib/libsession/gpu.c ../lib/libsession/vfio_place.c ../lib/libsession/gpu_rom.c ../lib/libsession/sysfs.c ../lib/libsession/mon_points.c ../lib/libsession/points_hour.c ../lib/libsession/backup_vm.c ../lib/libsession/mon_place.c ../lib/libsession/seccomp.c ../lib/libsession/mon_tm.c ../lib/libsession/net_nl.c ../lib/libsession/net_nat.c ../lib/libsession/net_tap.c ../lib/libsession/net_dns.c
SRCS += ../lib/libsession/net_dhcp.c
# A copy read back off a place, and byol's restore's place child on the box
# (its half of the wire: agent.c, serve.c, place.c): libtt's, compiled in
# as libsession's are.  serve.c's beat is a thread: glibc's link takes
# -pthread; musl's (swmtool-static, its own LDFLAGS) has threads in libc.
SRCS += ../lib/libtt/restore.c ../lib/libtt/child.c ../lib/libtt/agent.c \
	../lib/libtt/serve.c ../lib/libtt/place.c
LDFLAGS += -pthread

# libkeys: the keys.wrap / keys_data_key hierarchy provision.c derives the
# world master and image volume keys from.  Its own Makefile builds the
# archive into the shared BUILDDIR.
KEYSLIB = $(BUILDDIR)/lib/libkeys/libkeys.a

# kernels.c: the index checked by libsignify's verifier, compiled in as
# source over the vendored ed25519 and sha512 (upstream's warnings off,
# -DVERIFYONLY: no signing code), as swm-vmm builds it; signify_read is
# libkeys' (its sigfile.o).  zstd unpacks the blobs: libzstd linked
# static, so swmtool runs wherever it is copied.
SIGDIR = ../lib/libsignify
SIGVENDOR = crypto_api fe25519 sc25519 mod_ge25519 mod_ed25519 sha512
SIG_OBJS = $(addprefix $(OBJDIR)/sig_, $(addsuffix .o, $(SIGVENDOR)))
SIGVCFLAGS = -w $(TREE_BASE) -I$(SIGDIR) -include $(SIGDIR)/compat.h \
    -DSHA512_SMALL -DVERIFYONLY
LDLIBS += -l:libzstd.a

# swmtool vm reads a VM's YAML with libyaml's event parser (vm_conf.c),
# linked static as libzstd is.
LDLIBS += -l:libyaml.a

# crypt(3) for `swmtool plan`'s byol password hash: libcrypt on glibc, in
# libc on musl (empty there).  The swmtool the build ships is static, made in
# the musl root with LDFLAGS=-static-pie (the top Makefile's swmtool-static).
LDLIBS += -lcrypt

all: $(PROG)

# Every source but appliance.c compiled once, into objects every swmtool
# shares (swmtool, swmtool-test, swmtool-nokey, the release's and the
# media's); appliance.c, the one that reads the key, compiled per binary
# beside it with that binary's key, as is its device table (fwmap.c).
OBJDIR = $(B)/obj
COMMON_SRCS = $(filter-out appliance.c,$(SRCS))
COMMON_OBJS = $(addprefix $(OBJDIR)/,$(notdir $(COMMON_SRCS:.c=.o))) \
	$(SIG_OBJS) $(OBJDIR)/vm_files.o $(OBJDIR)/uECC.o
APP_OBJ = $(PROG).appliance.o
FWMAP_OBJ = $(PROG).fwmap.o
vpath %.c ../lib/libswm ../lib/libcompat ../lib/libsession ../lib/libdigest \
	../lib/libtpm ../lib/libtt \
	../lib/libsignify

cmd_cc = $(CC) $(CFLAGS) -MMD -MP -c -o $@ $<
$(OBJDIR)/%.o: %.c FORCE | $(OBJDIR)
	$(call if_changed,cc)
$(OBJDIR)/net_dhcp.o: CFLAGS += -DSWM_DOM0_DHCP
$(APP_OBJ): CFLAGS += $(KEY_CFLAGS)
$(APP_OBJ): appliance.c $(PROG).release FORCE | $(PROGDIR)
	$(call if_changed,cc)
cmd_ld = $(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(COMMON_OBJS) $(APP_OBJ) \
	$(FWMAP_OBJ) $(KEYSLIB) $(LDLIBS)
$(PROG): $(COMMON_OBJS) $(APP_OBJ) $(FWMAP_OBJ) $(KEYSLIB) FORCE | $(PROGDIR)
	$(call if_changed,ld)
cmd_cc_sig = $(CC) $(SIGVCFLAGS) -c -o $@ $<
$(OBJDIR)/sig_%.o: $(SIGDIR)/%.c FORCE | $(OBJDIR)
	$(call if_changed,cc_sig)
# tpm2.c's P-256 (lib/libtpm/libtpm.mk).
cmd_cc_uecc = $(CC) $(TREE_BASE) $(UECC_CFLAGS) -MMD -MP -c -o $@ $<
$(OBJDIR)/uECC.o: $(UECC_SRC) FORCE | $(OBJDIR)
	$(call if_changed,cc_uecc)
-include $(wildcard $(OBJDIR)/*.d $(PROG).appliance.d)

$(OBJDIR):
	mkdir -p $@

# vm_image_fedora/'s files as C arrays, vmi_<name> and vmi_<name>_len (vm.h):
# the seed script and units the kickstart lays, the key gpgv checks a
# release's CHECKSUM with and rpm checks its packages with.  Written
# under a name of its own, then moved: regress's makes share OBJDIR.
VM_FILES = vm_image_fedora/swmseed.sh vm_image_fedora/swmseed.service \
	vm_image_fedora/swmseed-update.service vm_image_fedora/fedora-45.gpg \
	vm_image_fedora/fedora-45.asc \
	vm_image_openbsd/openbsd-80-base.pub vm_image_openbsd/swmseed-openbsd.sh
$(OBJDIR)/vm_files.c: $(VM_FILES) | $(OBJDIR)
	@t=$@.$$$$; trap "rm -f $$t" EXIT; \
	{ echo '#include "installer/vm.h"'; for f in $(VM_FILES); do \
		n=$$(basename $$f | tr -c 'A-Za-z0-9\n' _); \
		echo "const unsigned char vmi_$$n[] = {"; \
		od -An -v -tx1 $$f | sed 's/\([0-9a-f][0-9a-f]\)/0x\1,/g'; \
		echo "};"; \
		echo "const size_t vmi_$${n}_len = sizeof(vmi_$$n);"; \
	done; } > $$t && mv -f $$t $@
$(OBJDIR)/vm_files.o: $(OBJDIR)/vm_files.c FORCE
	$(call if_changed,cc)

# The device table firmware.c picks by (firmware.h), as C, from the host
# kernel's build and the net VM kernel's the caller names (FWMAP_KOBJ,
# FWMAP_NETVM): every built-in driver that declares firmware
# (MODULE_FIRMWARE), its firmware names and the device ids it claims
# (MODULE_DEVICE_TABLE's aliases), from each kernel's
# modules.builtin.modinfo.  Neither kernel has modules, so their drivers
# are all there; the net VM's carry the NICs it is given whole.  Only
# device ids are kept ("<bus>:...", acpi*: and dmi*: too): a driver that
# claims no device is one every machine takes.  A name or alias with
# anything C or the matcher would read otherwise is refused, not escaped.
#
# The release's and the media's swmtool name both builds and must have
# them; the tree's name none, and get the empty table swmtool says it
# has, so theirs is never that of the kernels a run builds while they
# are made.  Each make's written under a name of its own: regress's
# makes, at once, make swmtool-test.
FWMAP_C = $(PROG).fwmap.c
FWMAP_MODINFO = $(if $(FWMAP_KOBJ),$(FWMAP_KOBJ)/modules.builtin.modinfo \
	$(FWMAP_NETVM)/modules.builtin.modinfo)
FWMAP_REL = $(if $(FWMAP_KOBJ),$(FWMAP_KOBJ)/include/config/kernel.release)
# "mod.key=value" lines: each firmware driver's "f <mod> <firmware>",
# then "a <mod> <alias>" for each device id it claims.
fwmap_awk = { dot = index($$1, "."); if (dot == 0) next; \
	mod = substr($$1, 1, dot - 1); key = substr($$1, dot + 1); \
	val = substr($$0, length($$1) + 2) } \
	key == "firmware" { fw[mod] = 1; f[++nf] = mod " " val } \
	key == "alias" && val ~ /^[a-z0-9]+\*?:/ { a[++na] = mod " " val } \
	END { for (i = 1; i <= nf; i++) print "f " f[i]; \
	for (i = 1; i <= na; i++) { split(a[i], p, " "); \
	if (p[1] in fw) print "a " a[i] } }
FWMAP_OK = ^[af] [A-Za-z0-9_]+ [][A-Za-z0-9_.*?:/+,-]+$$
fwmap_emit = awk '$$1 == "$(1)" \
	{ printf "\t{ \"%s\", \"%s\" },\n", $$2, $$3 }' $$t.l

# Which builds were named, written only when that changes.
$(PROG).fwmap-want: FORCE | $(PROGDIR)
	@t=$@.$$$$; printf '%s\n' '$(FWMAP_KOBJ)' '$(FWMAP_NETVM)' > $$t && \
	    { cmp -s $$t $@ && rm -f $$t || mv $$t $@; }
$(FWMAP_C): $(PROG).fwmap-want $(FWMAP_MODINFO) $(FWMAP_REL) Makefile \
    | $(PROGDIR)
	@t=$@.$$$$; trap 'rm -f $$t $$t.n $$t.l' EXIT; : > $$t.l; r=; \
	if [ -n '$(FWMAP_KOBJ)' ]; then \
		r=$$(cat $(FWMAP_REL)) || exit 1; \
		case $$r in ''|*[!A-Za-z0-9._+-]*) \
		    echo "swmtool: kernel release '$$r'" >&2; exit 1 ;; esac; \
		for f in $(FWMAP_MODINFO); do [ -s $$f ] || { echo \
		    "swmtool: $$f is empty (make kernel kernel-host)" >&2; \
		    exit 1; }; tr '\0' '\n' < $$f || exit 1; done > $$t.n && \
		    awk -F= '$(fwmap_awk)' $$t.n > $$t.l || exit 1; \
		if grep -v -E '$(FWMAP_OK)' $$t.l | head -3 | grep . >&2; \
		then echo "swmtool: a name or alias it will not put in" \
		    "C" >&2; exit 1; fi; \
		[ $$(grep -c '^f ' $$t.l) -gt 0 ] || { echo "swmtool: no" \
		    "driver declares firmware in $(FWMAP_MODINFO)" >&2; \
		    exit 1; }; \
	fi; \
	{ echo '/* Generated by installer/Makefile: do not edit. */'; \
	echo '#include "installer/firmware.h"'; echo; \
	echo 'static const struct fwmap_ent fwmap_alias[] = {'; \
	$(call fwmap_emit,a) && echo '	{ NULL, NULL }' && echo '};' && \
	echo 'static const struct fwmap_ent fwmap_fw[] = {' && \
	$(call fwmap_emit,f) && echo '	{ NULL, NULL }' && echo '};' && \
	echo "const struct fwmap firmware_map = { \"$$r\", fwmap_alias," \
	    "fwmap_fw };"; } > $$t && { cmp -s $$t $@ || mv $$t $@; }
$(FWMAP_OBJ): cmd_cc = $(CC) $(CFLAGS) -c -o $@ $(FWMAP_C)
$(FWMAP_OBJ): $(FWMAP_C) firmware.h FORCE | $(PROGDIR)
	$(call if_changed,cc)

# libkeys is the caller's to build (the top Makefile's libkeys, which
# swmtool, release and install-media need): two swmtool builds at once
# (regress's swmtool-test and swmtool-nokey under -j) each making it again
# raced on its objects.

# The key built in: the stamp holds the keys themselves (release.mk), so a
# change of RELEASE_KEY, or of a key under the same name, rebuilds swmtool.
$(PROG).release: release-stamp | $(PROGDIR)
	@$(RELEASE_STAMP_CMD)
release-stamp:

$(PROGDIR):
	mkdir -p $@

clean:
	rm -f $(PROG) $(PROG).release $(APP_OBJ) $(PROG).appliance.d \
	    $(PROG).cmd $(APP_OBJ).cmd $(FWMAP_C) $(FWMAP_OBJ) \
	    $(FWMAP_OBJ).cmd $(PROG).fwmap-want
	rm -rf $(OBJDIR)

.PHONY: all clean release-stamp

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
