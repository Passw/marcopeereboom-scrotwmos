# swmstub -- the M6 appliance EFI boot stub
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
# password KDF, TweetNaCl for symmetric/hash/signature) are recompiled here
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

include ../../mk/jobs.mk
CC ?= cc
LD ?= ld

TOP = ../..

# Freestanding base, shared by our code and the vendored crypto: no red
# zone (firmware/interrupts), 2-byte wchar (UTF-16), PIC (RIP-relative, no
# absolute relocs), no loop-idiom rewrite (our memset/memcpy must not
# become calls to themselves), and none of the toolchain note/unwind/
# comment sections in a to-be-signed image.
EFI_BASE  = -std=c11 -O2 -g
EFI_BASE += -ffreestanding -fPIC -fshort-wchar -mno-red-zone
EFI_BASE += -fno-stack-protector -fno-stack-check
EFI_BASE += -fno-tree-loop-distribute-patterns
EFI_BASE += -fno-ident -fno-asynchronous-unwind-tables -fcf-protection=none
EFI_BASE += -Wa,-mx86-used-note=no

# Strict warning set for our own code (the stub and libkeys' own keys.c/
# aead.c), same as the rest of the tree.
STRICT  = -Wall -Wextra -Werror
STRICT += -Wshadow -Wstrict-prototypes -Wmissing-prototypes
STRICT += -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
STRICT += -Wno-unused-parameter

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

# Absolute, as the top Makefile passes it: a dependency file (-MMD)
# names its target as make names it, run from here or from the top.
BUILDDIR ?= ../../build
override BUILDDIR := $(abspath $(BUILDDIR))
B = $(BUILDDIR)/swmstub
PROG = $(B)/swmstub.efi
# The install media's loader: the stub's console, key and ESP reads.
INSTALL = $(B)/swminstall.efi

HDRS = efi.h

SHARED_OBJS = $(B)/rt.o $(B)/esp.o $(B)/con.o $(B)/initrd.o
STUB_OBJS = $(B)/swmstub.o $(B)/key-release.o $(SHARED_OBJS)
KEYS_OBJS = $(B)/keys.o $(B)/aead.o
# Symmetric/hash/signature are NaCl (TweetNaCl); only the password KDF stays
# OpenBSD (bcrypt_pbkdf + blowfish -- NaCl has no bcrypt).  bcrypt's
# crypto_hash_sha512 is routed to TweetNaCl's crypto_hash_sha512_tweet.
VEND_OBJS = $(B)/bcrypt_pbkdf.o $(B)/blowfish.o $(B)/tweetnacl.o
OBJS = $(STUB_OBJS) $(KEYS_OBJS) $(VEND_OBJS)

all: $(PROG) $(INSTALL)

# i386pep has no GOT: a GOT-relative load of a datum in another object
# links as a load of its bytes (the address is lost, no error).  Every
# EFI image refuses any GOT or TLS relocation, and an objdump that fails.
NOGOT = r=$$(objdump -r $^) || exit 1; printf '%s\n' "$$r" | \
	grep -E 'R_X86_64_[A-Z0-9_]*(GOT|TLS|TPOFF)'; case $$? in 1) ;; *) \
	echo "$@: a GOT/TLS relocation: i386pep has none" >&2; exit 1 ;; esac

$(PROG): $(OBJS) | $(B)
	@$(NOGOT)
	$(LD) $(LDFLAGS) $(OBJS) -o $@

INSTALL_OBJS = $(B)/swminstall.o $(B)/key-installer.o $(SHARED_OBJS) \
    $(KEYS_OBJS) $(VEND_OBJS)
$(INSTALL): $(INSTALL_OBJS) | $(B)
	@$(NOGOT)
	$(LD) $(LDFLAGS) $(INSTALL_OBJS) -o $@

# Chainload test payload: a standalone minimal EFI app the boot test loads
# via the stub's LoadImage/StartImage.  rogue_initrd.efi: the boot test's
# stand-in for a loader that put its own initrd provider down before the
# stub, then starts the stub.  watchdog.efi: the boot test's stand-in for
# a boot manager, which arms the firmware watchdog (for 10 s), then starts
# a loader.  NOT part of the signed stub, not in `all`; built on demand by
# the regress target.
PAYLOAD = $(B)/payload.efi
ROGUE = $(B)/rogue_initrd.efi
WATCHDOG = $(B)/watchdog.efi
payload: $(PAYLOAD) $(ROGUE) $(WATCHDOG)
$(B)/chainload_test.o: chainload_test.c $(HDRS) Makefile | $(B)
	$(CC) $(STUB_CFLAGS) -c chainload_test.c -o $@
$(PAYLOAD): $(B)/chainload_test.o $(B)/rt.o | $(B)
	@$(NOGOT)
	$(LD) $(LDFLAGS) $(B)/chainload_test.o $(B)/rt.o -o $@
$(B)/rogue_initrd.o: rogue_initrd.c $(HDRS) Makefile | $(B)
	$(CC) $(STUB_CFLAGS) -c rogue_initrd.c -o $@
$(ROGUE): $(B)/rogue_initrd.o $(B)/esp.o $(B)/rt.o | $(B)
	@$(NOGOT)
	$(LD) $(LDFLAGS) $(B)/rogue_initrd.o $(B)/esp.o $(B)/rt.o -o $@
$(B)/watchdog.o: watchdog.c $(HDRS) Makefile | $(B)
	$(CC) $(STUB_CFLAGS) -c watchdog.c -o $@
$(WATCHDOG): $(B)/watchdog.o $(B)/esp.o $(B)/rt.o | $(B)
	@$(NOGOT)
	$(LD) $(LDFLAGS) $(B)/watchdog.o $(B)/esp.o $(B)/rt.o -o $@

# Our stub sources.
$(B)/swmstub.o: swmstub.c $(HDRS) Makefile | $(B)
	$(CC) $(STUB_CFLAGS) -c swmstub.c -o $@
$(B)/swminstall.o: swminstall.c $(HDRS) Makefile | $(B)
	$(CC) $(STUB_CFLAGS) -c swminstall.c -o $@
$(B)/key-release.o: key.c $(HDRS) $(B)/release.key Makefile | $(B)
	$(CC) $(STUB_CFLAGS) $(STUB_KEY) -c key.c -o $@
$(B)/key-installer.o: key.c $(HDRS) $(B)/release.key Makefile | $(B)
	$(CC) $(STUB_CFLAGS) $(INSTALL_KEY) -c key.c -o $@
$(B)/con.o: con.c $(HDRS) Makefile | $(B)
	$(CC) $(STUB_CFLAGS) -c con.c -o $@
$(B)/initrd.o: initrd.c $(HDRS) Makefile | $(B)
	$(CC) $(STUB_CFLAGS) -c initrd.c -o $@
$(B)/rt.o: rt.c $(HDRS) Makefile | $(B)
	$(CC) $(STUB_CFLAGS) -c rt.c -o $@
$(B)/esp.o: esp.c $(HDRS) Makefile | $(B)
	$(CC) $(STUB_CFLAGS) -c esp.c -o $@

# libkeys' own code.
$(B)/keys.o: $(TOP)/lib/libkeys/keys.c Makefile | $(B)
	$(CC) $(OWN_CFLAGS) -c $(TOP)/lib/libkeys/keys.c -o $@
$(B)/aead.o: $(TOP)/lib/libkeys/aead.c Makefile | $(B)
	$(CC) $(OWN_CFLAGS) -c $(TOP)/lib/libkeys/aead.c -o $@

# Vendored crypto: OpenBSD bcrypt_pbkdf + blowfish (the password KDF) and
# TweetNaCl (symmetric/hash/signature).  bcrypt calls crypto_hash_sha512;
# route it to TweetNaCl's crypto_hash_sha512_tweet so no OpenBSD SHA-512
# is needed.
$(B)/bcrypt_pbkdf.o: $(TOP)/lib/libkeys/VENDOR/bcrypt_pbkdf.c Makefile | $(B)
	$(CC) $(VEND_CFLAGS) -Dcrypto_hash_sha512=crypto_hash_sha512_tweet \
	    -c $(TOP)/lib/libkeys/VENDOR/bcrypt_pbkdf.c -o $@
$(B)/blowfish.o: $(TOP)/lib/libkeys/VENDOR/blowfish.c Makefile | $(B)
	$(CC) $(VEND_CFLAGS) -c $(TOP)/lib/libkeys/VENDOR/blowfish.c -o $@
$(B)/tweetnacl.o: $(TOP)/lib/libkeys/VENDOR/tweetnacl.c Makefile | $(B)
	$(CC) $(VEND_CFLAGS) -c $(TOP)/lib/libkeys/VENDOR/tweetnacl.c -o $@

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(PROG) $(B)/swminstall.o $(B)/key-installer.o $(INSTALL) \
	    $(B)/chainload_test.o $(PAYLOAD) \
	    $(B)/rogue_initrd.o $(ROGUE) $(B)/watchdog.o $(WATCHDOG) \
	    $(B)/release.key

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
