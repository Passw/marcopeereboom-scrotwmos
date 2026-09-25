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
# shape): -fPIC makes the whole image position-independent -- RIP-relative
# code, no absolute relocations in any loadable section -- so it carries no
# .reloc and needs none; the firmware can load it at any base without
# fixups.  Hence no objcopy, no linker script, no self-relocation, no crt0,
# no gnu-efi/EDK2 dependency.  (The whole tree builds -fPIC, so this holds.)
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
STUB_CFLAGS = $(STRICT) $(EFI_BASE) -I$(TOP)

# The release signing public key, baked into swmstub.o.  REQUIRED, no
# default: an unnamed key would make the stub verify anything -- a signing
# backdoor -- so swmstub.c #errors unless SWMSTUB_RELEASE_PK is defined.
# RELEASE_KEY=test bakes the RFC 8032 test key (its secret is public, so the
# image warns on every boot -- dev/regress only); a real release supplies its
# own key, wired when the signing/ISO path lands.  Only swmstub.o needs it;
# `make clean`/`payload` do not, so they build without a key.
include $(TOP)/lib/libkeys/release.mk
ifdef RELEASE_PK
RELEASE_DEF = -DSWMSTUB_RELEASE_PK='$(RELEASE_PK)'
endif
ifdef RELEASE_PK_TEST
RELEASE_DEF += -DSWMSTUB_RELEASE_PK_IS_TEST
endif

# libkeys' own code: strict + keys includes.
OWN_CFLAGS  = $(STRICT) $(EFI_BASE) $(KEYS_INC)
# Vendored crypto (bcrypt_pbkdf, blowfish, TweetNaCl): warning-free
# (byte-identical upstream).
VEND_CFLAGS = -w $(EFI_BASE) $(KEYS_INC)

# EFI application subsystem (10), entry efi_main, base relocations on,
# strip.  NOT --gc-sections: it breaks ld's i386pep cross-object symbol
# resolution (references to other objects come back "undefined"), so the
# whole of libkeys links in and the creation-path symbols must exist.
LDFLAGS += -m i386pep --subsystem=10 -e efi_main --dynamicbase
LDFLAGS += -nostdlib -s
# Reproducible: no PE TimeDateStamp (and the checksum that depends on it),
# so a to-be-signed/measured artifact is bit-for-bit stable across builds.
LDFLAGS += --no-insert-timestamp

BUILDDIR ?= ../../build
B = $(BUILDDIR)/swmstub
PROG = $(B)/swmstub.efi

HDRS = efi.h

STUB_OBJS = $(B)/swmstub.o $(B)/rt.o $(B)/esp.o
KEYS_OBJS = $(B)/keys.o $(B)/aead.o
# Symmetric/hash/signature are NaCl (TweetNaCl); only the password KDF stays
# OpenBSD (bcrypt_pbkdf + blowfish -- NaCl has no bcrypt).  bcrypt's
# crypto_hash_sha512 is routed to TweetNaCl's crypto_hash_sha512_tweet.
VEND_OBJS = $(B)/bcrypt_pbkdf.o $(B)/blowfish.o $(B)/tweetnacl.o
OBJS = $(STUB_OBJS) $(KEYS_OBJS) $(VEND_OBJS)

all: $(PROG)

$(PROG): $(OBJS) | $(B)
	$(LD) $(LDFLAGS) $(OBJS) -o $@

# Chainload test payload: a standalone minimal EFI app the boot test loads
# via the stub's LoadImage/StartImage.  rogue_initrd.efi: the boot test's
# stand-in for a loader that put its own initrd provider down before the
# stub, then starts the stub.  NOT part of the signed stub, not in `all`;
# built on demand by the regress target.
PAYLOAD = $(B)/payload.efi
ROGUE = $(B)/rogue_initrd.efi
payload: $(PAYLOAD) $(ROGUE)
$(B)/chainload_test.o: chainload_test.c $(HDRS) | $(B)
	$(CC) $(STUB_CFLAGS) -c chainload_test.c -o $@
$(PAYLOAD): $(B)/chainload_test.o $(B)/rt.o | $(B)
	$(LD) $(LDFLAGS) $(B)/chainload_test.o $(B)/rt.o -o $@
$(B)/rogue_initrd.o: rogue_initrd.c $(HDRS) | $(B)
	$(CC) $(STUB_CFLAGS) -c rogue_initrd.c -o $@
$(ROGUE): $(B)/rogue_initrd.o $(B)/esp.o $(B)/rt.o | $(B)
	$(LD) $(LDFLAGS) $(B)/rogue_initrd.o $(B)/esp.o $(B)/rt.o -o $@

# Our stub sources.
$(B)/swmstub.o: swmstub.c $(HDRS) $(B)/release.key | $(B)
	$(CC) $(STUB_CFLAGS) $(RELEASE_DEF) -c swmstub.c -o $@
$(B)/rt.o: rt.c $(HDRS) | $(B)
	$(CC) $(STUB_CFLAGS) -c rt.c -o $@
$(B)/esp.o: esp.c $(HDRS) | $(B)
	$(CC) $(STUB_CFLAGS) -c esp.c -o $@

# libkeys' own code.
$(B)/keys.o: $(TOP)/lib/libkeys/keys.c | $(B)
	$(CC) $(OWN_CFLAGS) -c $(TOP)/lib/libkeys/keys.c -o $@
$(B)/aead.o: $(TOP)/lib/libkeys/aead.c | $(B)
	$(CC) $(OWN_CFLAGS) -c $(TOP)/lib/libkeys/aead.c -o $@

# Vendored crypto: OpenBSD bcrypt_pbkdf + blowfish (the password KDF) and
# TweetNaCl (symmetric/hash/signature).  bcrypt calls crypto_hash_sha512;
# route it to TweetNaCl's crypto_hash_sha512_tweet so no OpenBSD SHA-512
# is needed.
$(B)/bcrypt_pbkdf.o: $(TOP)/lib/libkeys/VENDOR/bcrypt_pbkdf.c | $(B)
	$(CC) $(VEND_CFLAGS) -Dcrypto_hash_sha512=crypto_hash_sha512_tweet \
	    -c $(TOP)/lib/libkeys/VENDOR/bcrypt_pbkdf.c -o $@
$(B)/blowfish.o: $(TOP)/lib/libkeys/VENDOR/blowfish.c | $(B)
	$(CC) $(VEND_CFLAGS) -c $(TOP)/lib/libkeys/VENDOR/blowfish.c -o $@
$(B)/tweetnacl.o: $(TOP)/lib/libkeys/VENDOR/tweetnacl.c | $(B)
	$(CC) $(VEND_CFLAGS) -c $(TOP)/lib/libkeys/VENDOR/tweetnacl.c -o $@

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(PROG) $(B)/chainload_test.o $(PAYLOAD) \
	    $(B)/rogue_initrd.o $(ROGUE) $(B)/release.key

# The key built in, by name: a change of RELEASE_KEY rebuilds swmstub.o.
$(B)/release.key: release-stamp | $(B)
	@$(RELEASE_STAMP_CMD)
release-stamp:

.PHONY: all clean payload release-stamp
