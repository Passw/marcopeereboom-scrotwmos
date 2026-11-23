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

# swmstub -- the M6 appliance EFI boot stub
#
# Freestanding EFI, built with the tree's own gcc and linked straight to a
# PE32+ EFI application by ld's i386pep emulation (the OpenBSD efiboot
# shape): -fPIC makes the code position-independent (RIP-relative); the
# few absolute pointers in data (the banner table, libkeys' name tables)
# get base relocations in .reloc (--dynamicbase), which the firmware applies
# at any load address.  A datum shared across objects must be declared
# hidden (efi.h): -fPIC reaches a default one through the GOT, which
# i386pep lacks -- NOGOT below refuses the link.  Hence no objcopy, no
# linker script, no self-relocation, no crt0, no gnu-efi/EDK2 dependency.
#
# libkeys and its vendored crypto (OpenBSD bcrypt_pbkdf + blowfish for the
# password KDF, TweetNaCl for Ed25519 and bcrypt's SHA-512) are recompiled here
# with the same freestanding flags -- the tree's normal build uses the red
# zone, which firmware interrupts would clobber under the crypto.  The stub
# links only libkeys' READ TU (keys.o: deserialize + unwrap), not the write
# TU (keys_admin.o), so the provisioning code and its getentropy dependency
# are simply not in the image -- not pruned by --gc-sections, which is off
# (it breaks ld's i386pep cross-object resolution).  What remains under the
# crypto is our own freestanding mem*/heap/explicit_bzero.  One write-only
# symbol does ride along: aead.c is not split, so its aead_seal (used only
# when provisioning) sits unreferenced in the image -- a few hundred bytes
# of pure symmetric crypto, not worth its own TU.

include ../../mk/cc.mk
LD ?= ld

# Freestanding base, shared by our code and the vendored crypto: no red
# zone (firmware/interrupts), 2-byte wchar (UTF-16), PIC (RIP-relative, no
# absolute relocs), no loop-idiom rewrite (our memset/memcpy must not
# become calls to themselves), and none of the toolchain note/unwind/
# comment sections in a to-be-signed image.
EFI_BASE  = -std=c11 $(TREE_LEVEL)
EFI_BASE += -ffreestanding -fPIC -fshort-wchar -mno-red-zone
EFI_BASE += -fno-stack-protector -fno-stack-check
EFI_BASE += -fno-tree-loop-distribute-patterns
EFI_BASE += -fno-ident -fno-asynchronous-unwind-tables -fcf-protection=none
EFI_BASE += -Wa,-mx86-used-note=no

# libkeys include paths + the compat shim, as libkeys itself builds them.
# _GNU_SOURCE is what glibc's string.h needs to declare explicit_bzero,
# which the read TU and the vendored crypto call (rt.c provides it).
KEYS_INC  = -I$(TOP) -I$(TOP)/lib/libkeys/VENDOR -I$(TOP)/lib/libsignify
KEYS_INC += -include $(TOP)/lib/libsignify/compat.h -D_GNU_SOURCE

# Our stub code: strict warnings + freestanding.  (The stub includes
# lib/libkeys/keys.h via -I$(TOP); the compat shim is only needed by
# libkeys' own and vendored sources.)
STUB_CFLAGS = $(STRICT) $(EFI_BASE) -I$(TOP) -MMD -MP

# The one key each loader trusts, baked into its key object (key.c, built
# twice): key-release.o, the release key, which swmstub links; and
# key-installer.o, the installer key, which swminstall links -- one key per
# purpose, so neither takes the other's kernel.  REQUIRED, no default: an
# unnamed key would make a loader verify anything -- a signing backdoor --
# so key.c #errors unless SWM_PINNED_PK is defined.  RELEASE_KEY=test bakes
# the RFC 8032 test keys (their secrets are public, so the image warns on
# every boot -- dev/regress only); a real release supplies its own keys,
# wired when the signing/ISO path lands.  Only the key objects need them;
# `make clean`/`payload` do not, so they build without a key.
include $(TOP)/lib/libkeys/release.mk
include $(TOP)/lib/libtpm/libtpm.mk
ifdef RELEASE_PK
STUB_KEY = -DSWM_PINNED_PK='$(RELEASE_PK)'
endif
ifdef RELEASE_PK_TEST
STUB_KEY += -DSWM_PINNED_PK_IS_TEST
endif
ifdef INSTALLER_PK
INSTALL_KEY = -DSWM_PINNED_PK='$(INSTALLER_PK)'
endif
ifdef INSTALLER_PK_TEST
INSTALL_KEY += -DSWM_PINNED_PK_IS_TEST
endif
ifdef RELEASE_PK_NOTREL
STUB_KEY += -DSWM_PINNED_PK_NOT_RELEASE
INSTALL_KEY += -DSWM_PINNED_PK_NOT_RELEASE
endif

# libkeys' own code: strict + keys includes.
OWN_CFLAGS  = $(STRICT) $(EFI_BASE) $(KEYS_INC) -MMD -MP
# Vendored crypto (bcrypt_pbkdf, blowfish, TweetNaCl): warning-free
# (byte-identical upstream).
VEND_CFLAGS = -w $(EFI_BASE) $(KEYS_INC) -MMD -MP

# EFI application subsystem (10), entry efi_main, base relocations on,
# strip.  NOT --gc-sections: it breaks ld's i386pep cross-object symbol
# resolution (references to other objects come back "undefined"), so the
# whole of libkeys links in and the creation-path symbols must exist.
LDFLAGS += -m i386pep --subsystem=10 -e efi_main --dynamicbase
LDFLAGS += -nostdlib -s
# Reproducible: no PE TimeDateStamp (and the checksum that depends on it),
# so a to-be-signed/measured artifact is bit-for-bit stable across builds.
LDFLAGS += --no-insert-timestamp

B = $(BUILDDIR)/swmstub
PROG = $(B)/swmstub.efi
# The install media's loader: the stub's console, key and ESP reads.
INSTALL = $(B)/swminstall.efi
# byol's boot: the stub's prompt in amber, keys.wrap opening the root's
# key; it verifies no signature, so it links no key object.
BYOL = $(B)/byolstub.efi

HDRS = efi.h unlock.h

SHARED_OBJS = $(B)/rt.o $(B)/esp.o $(B)/con.o $(B)/initrd.o $(B)/keys_layout.o
# The unlock, the stubs' that open keys.wrap; swminstall opens none.
UNLOCK_OBJS = $(B)/unlock.o
# The TPM boot: the firmware's TCG2 protocol (tpm.c), lib/libtpm's
# commands and their P-256, and the random bytes the salt takes (rng.c);
# the SHA-256 they compute a policy with is KEYS_OBJS'.
TPM_OBJS = $(B)/tpm.o $(B)/tpm2.o $(B)/uECC.o $(B)/rng.o
# The TOTP codes (keys.h), byol D's and dom0's: their HMAC over
# OpenBSD's SHA-1.
TOTP_OBJS = $(B)/totp.o $(B)/keys_totp.o $(B)/sha1.o
# measure.o: what a loader starts, measured (swminstall measures none).
STUB_OBJS = $(B)/swmstub.o $(B)/key-release.o $(SHARED_OBJS) $(UNLOCK_OBJS) \
    $(B)/measure.o $(TPM_OBJS) $(TOTP_OBJS)
KEYS_OBJS = $(B)/keys.o $(B)/aead.o $(B)/secretbox.o $(B)/sha512.o \
    $(B)/keys_phrase.o $(B)/sha256.o
# The boot blob's secretbox and the image's SHA-512 are KEYS_OBJS' own
# (secretbox.o, keys_hash over sha512.o); Ed25519 is NaCl (TweetNaCl); the
# password KDF stays OpenBSD (bcrypt_pbkdf + blowfish -- NaCl has no
# bcrypt), its crypto_hash_sha512 routed to TweetNaCl's
# crypto_hash_sha512_tweet.
VEND_OBJS = $(B)/bcrypt_pbkdf.o $(B)/blowfish.o $(B)/tweetnacl.o
OBJS = $(STUB_OBJS) $(KEYS_OBJS) $(VEND_OBJS)

all: $(PROG) $(INSTALL) $(BYOL)

# i386pep has no GOT: a GOT-relative load of a datum in another object
# links as a load of its bytes (the address is lost, no error).  Every
# EFI image refuses any GOT or TLS relocation, and an objdump that fails.
# An image links its objects: its prerequisites but FORCE.
EFI_OBJS = $(filter-out FORCE,$^)
NOGOT = r=$$(objdump -r $(EFI_OBJS)) || exit 1; printf '%s\n' "$$r" | \
	grep -E 'R_X86_64_[A-Z0-9_]*(GOT|TLS|TPOFF)'; case $$? in 1) ;; *) \
	echo "$@: a GOT/TLS relocation: i386pep has none" >&2; exit 1 ;; esac
cmd_ld = $(NOGOT); $(LD) $(LDFLAGS) $(EFI_OBJS) -o $@

$(PROG): $(OBJS) FORCE | $(B)
	$(call if_changed,ld)

INSTALL_OBJS = $(B)/swminstall.o $(B)/key-installer.o $(SHARED_OBJS) \
    $(KEYS_OBJS) $(VEND_OBJS)
$(INSTALL): $(INSTALL_OBJS) FORCE | $(B)
	$(call if_changed,ld)

BYOL_OBJS = $(B)/byolstub.o $(SHARED_OBJS) $(UNLOCK_OBJS) $(B)/measure.o \
    $(TPM_OBJS) $(TOTP_OBJS) $(KEYS_OBJS) $(VEND_OBJS)
$(BYOL): $(BYOL_OBJS) FORCE | $(B)
	$(call if_changed,ld)

# Chainload test payload: a standalone EFI app the boot test loads via the
# stub's LoadImage/StartImage; it reads PCR 8 through tpm.c.
# rogue_initrd.efi: the boot test's stand-in for a loader that put its own
# initrd provider down before the stub, then starts the stub.
# watchdog.efi: the boot test's stand-in for a boot manager, which arms
# the firmware watchdog (for 10 s), then starts a loader.  NOT part of
# the signed stub, not in `all`; built on demand by the regress target.
PAYLOAD = $(B)/payload.efi
ROGUE = $(B)/rogue_initrd.efi
WATCHDOG = $(B)/watchdog.efi
payload: $(PAYLOAD) $(ROGUE) $(WATCHDOG)
$(PAYLOAD): $(B)/chainload_test.o $(B)/rt.o $(B)/measure.o $(TPM_OBJS) \
    $(KEYS_OBJS) $(VEND_OBJS) FORCE | $(B)
	$(call if_changed,ld)
$(ROGUE): $(B)/rogue_initrd.o $(B)/esp.o $(B)/rt.o FORCE | $(B)
	$(call if_changed,ld)
$(WATCHDOG): $(B)/watchdog.o $(B)/esp.o $(B)/rt.o FORCE | $(B)
	$(call if_changed,ld)

# Our stub sources, the payloads' among them; key.c twice, each object
# with its loader's key.  An object is remade when its command, cmd_cc,
# changes (if_changed, mk/cc.mk).
cmd_cc = $(CC) $(STUB_CFLAGS) -c $< -o $@
$(B)/%.o: %.c $(HDRS) FORCE | $(B)
	$(call if_changed,cc)
$(B)/key-release.o: cmd_cc = $(CC) $(STUB_CFLAGS) $(STUB_KEY) -c $< -o $@
$(B)/key-installer.o: cmd_cc = $(CC) $(STUB_CFLAGS) $(INSTALL_KEY) -c $< \
	-o $@
$(B)/key-release.o $(B)/key-installer.o: key.c $(HDRS) $(B)/release.key \
    FORCE | $(B)
	$(call if_changed,cc)

# libkeys' own code.  secretbox.o: the boot blob's secretbox and the
# image's SHA-512 (keys_hash), in words: TweetNaCl's bytes took seconds of
# every boot (lib/libkeys/secretbox.h).  keys_layout.o: the firmware's
# keys, US, read in the layout the install chose.
OWN_OBJS = $(B)/keys.o $(B)/aead.o $(B)/secretbox.o $(B)/keys_layout.o
$(OWN_OBJS): cmd_cc = $(CC) $(OWN_CFLAGS) -c $< -o $@
$(OWN_OBJS): $(B)/%.o: $(TOP)/lib/libkeys/%.c FORCE | $(B)
	$(call if_changed,cc)
# explicit_bzero: string.h declares it with _GNU_SOURCE (rt.c has it).
$(B)/tpm2.o: cmd_cc = $(CC) $(STUB_CFLAGS) -D_GNU_SOURCE -c $< -o $@
$(B)/tpm2.o: $(TOP)/lib/libtpm/tpm2.c FORCE | $(B)
	$(call if_changed,cc)
$(B)/uECC.o: cmd_cc = $(CC) $(VEND_CFLAGS) $(UECC_CFLAGS) -c $< -o $@
$(B)/uECC.o: $(UECC_SRC) FORCE | $(B)
	$(call if_changed,cc)
# The recovery phrase (phrase_show writes it; keys.o reads a recovery
# slot's words with it) and its checksum's SHA-256; the words, the
# vendored list, each a C string.
$(B)/sha256.o: $(TOP)/lib/libdigest/sha256.c FORCE | $(B)
	$(call if_changed,cc)
$(B)/keys_phrase.o: cmd_cc = $(CC) $(OWN_CFLAGS) -I$(B) -c $< -o $@
$(B)/keys_phrase.o: $(TOP)/lib/libkeys/keys_phrase.c $(B)/bip39_english.h \
    FORCE | $(B)
	$(call if_changed,cc)
cmd_words = sed 's/.*/"&",/' $< > $@.tmp && mv $@.tmp $@
$(B)/bip39_english.h: $(TOP)/lib/libkeys/VENDOR/bip39-english.txt FORCE | $(B)
	$(call if_changed,words)
$(B)/keys_totp.o: cmd_cc = $(CC) $(OWN_CFLAGS) -c $< -o $@
$(B)/keys_totp.o: $(TOP)/lib/libkeys/keys_totp.c FORCE | $(B)
	$(call if_changed,cc)
$(B)/sha1.o: cmd_cc = $(CC) $(VEND_CFLAGS) -DSHA1_SMALL \
	-include $(TOP)/lib/libkeys/VENDOR/openbsd_shim.h -c $< -o $@
$(B)/sha1.o: $(TOP)/lib/libkeys/VENDOR/sha1.c FORCE | $(B)
	$(call if_changed,cc)
$(B)/sha512.o: cmd_cc = $(CC) $(VEND_CFLAGS) -DSHA512_SMALL -c $< -o $@
$(B)/sha512.o: $(TOP)/lib/libsignify/sha512.c FORCE | $(B)
	$(call if_changed,cc)

# Vendored crypto: OpenBSD bcrypt_pbkdf + blowfish (the password KDF) and
# TweetNaCl (Ed25519, and bcrypt's SHA-512).  bcrypt calls
# crypto_hash_sha512; route it to TweetNaCl's crypto_hash_sha512_tweet.
$(VEND_OBJS): cmd_cc = $(CC) $(VEND_CFLAGS) -c $< -o $@
$(B)/bcrypt_pbkdf.o: VEND_CFLAGS += \
	-Dcrypto_hash_sha512=crypto_hash_sha512_tweet
$(VEND_OBJS): $(B)/%.o: $(TOP)/lib/libkeys/VENDOR/%.c FORCE | $(B)
	$(call if_changed,cc)

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(PROG) $(B)/swminstall.o $(B)/key-installer.o $(INSTALL) \
	    $(B)/byolstub.o $(TPM_OBJS) $(TOTP_OBJS) $(BYOL) \
	    $(B)/chainload_test.o $(PAYLOAD) \
	    $(B)/rogue_initrd.o $(ROGUE) $(B)/watchdog.o $(WATCHDOG) \
	    $(B)/release.key $(B)/bip39_english.h $(B)/*.cmd

# The keys built in: the stamp holds the keys themselves (release.mk), so a
# change of RELEASE_KEY, or of a key under the same name, rebuilds the key
# objects.
$(B)/release.key: release-stamp | $(B)
	@$(RELEASE_STAMP_CMD)
release-stamp:

.PHONY: all clean payload release-stamp

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:

# Each object's headers, as the compiler saw them (-MMD).
-include $(wildcard $(B)/*.d)
