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

# libkeys -- keys.wrap boot-crypto key hierarchy.  The secretbox and the
# SHA-512 are ours in words (secretbox.c, keys_hash over OpenBSD's
# sha512.c); Ed25519 is NaCl (TweetNaCl); the password KDF is OpenBSD
# (bcrypt_pbkdf).

include ../../mk/cc.mk
AR ?= ar

# Our own code: the strict scrotwmos warning set.
OWN_CFLAGS = $(TREE_LEVEL) $(TREE_CFLAGS) -IVENDOR -I../libsignify -D_GNU_SOURCE
# compat.h shims the OpenBSD __bounded__/DEF_WEAK attributes the vendored
# blowfish header (blf.h) carries.
OWN_CFLAGS += -include ../libsignify/compat.h
OWN_CFLAGS += -MMD -MP

# Vendored crypto (OpenBSD bcrypt_pbkdf/blowfish + TweetNaCl): built
# warning-free (third-party, upstream but for the local modifications
# VENDOR/CREDITS lists).
VEND_CFLAGS = -w $(TREE_BASE) -IVENDOR -I../libsignify -D_GNU_SOURCE
VEND_CFLAGS += -include ../libsignify/compat.h
VEND_CFLAGS += -MMD -MP

B = $(BUILDDIR)/lib/libkeys
LIB = $(B)/libkeys.a

# Our code + vendored crypto.  The boot blob's secretbox is secretbox.c
# and every SHA-512 but Ed25519's is keys_hash (keys.c, OpenBSD's sha512.c
# below); Ed25519 is NaCl (TweetNaCl, vendored in VENDOR), hashing with
# its own SHA-512; the password KDF stays OpenBSD (bcrypt_pbkdf +
# blowfish -- NaCl has no bcrypt), its crypto_hash_sha512 routed to
# TweetNaCl's crypto_hash_sha512_tweet.
OWN_OBJS = $(B)/keys.o $(B)/keys_admin.o $(B)/keys_place.o $(B)/keys_phrase.o \
	$(B)/keys_totp.o $(B)/aead.o $(B)/secretbox.o $(B)/sigfile.o $(B)/sha256.o
VEND_OBJS = $(B)/bcrypt_pbkdf.o $(B)/blowfish.o $(B)/tweetnacl.o \
	$(B)/sha512.o $(B)/sha1.o $(B)/pkcs5_pbkdf2.o
OBJS = $(OWN_OBJS) $(VEND_OBJS)

all: $(LIB)

# Made afresh: ar only adds and replaces, so an object no longer in OBJS
# (compat_rng.o, once) would stay in the archive and still be linked.
cmd_ar = rm -f $@ && $(AR) rcs $@ $(OBJS)
$(LIB): $(OBJS) FORCE
	$(call if_changed,ar)

# Each object's command is set for it below (cmd_cc): a change to it
# rebuilds that object (if_changed, mk/cc.mk).
$(OBJS): FORCE
	$(call if_changed,cc)

$(B)/keys.o: cmd_cc = $(CC) $(OWN_CFLAGS) $(SHA512_OWN) -c -o $@ keys.c
$(B)/keys.o: keys.c keys.h keys_internal.h aead.h secretbox.h \
    VENDOR/tweetnacl.h ../libsignify/sha2.h | $(B)
$(B)/keys_admin.o: cmd_cc = $(CC) $(OWN_CFLAGS) -c -o $@ keys_admin.c
$(B)/keys_admin.o: keys_admin.c keys.h keys_internal.h aead.h secretbox.h \
    VENDOR/tweetnacl.h ../libsignify/file.h | $(B)
$(B)/keys_place.o: cmd_cc = $(CC) $(OWN_CFLAGS) -c -o $@ keys_place.c
$(B)/keys_place.o: keys_place.c keys.h keys_internal.h VENDOR/tweetnacl.h \
    VENDOR/util.h | $(B)
# The recovery phrase's words: the vendored list, each one a C string.
$(B)/keys_phrase.o: cmd_cc = $(CC) $(OWN_CFLAGS) -I$(B) -c -o $@ keys_phrase.c
$(B)/keys_phrase.o: keys_phrase.c keys.h keys_internal.h \
    ../libdigest/sha256.h $(B)/bip39_english.h | $(B)
cmd_words = sed 's/.*/"&",/' $< > $@.tmp && mv $@.tmp $@
$(B)/bip39_english.h: VENDOR/bip39-english.txt FORCE | $(B)
	$(call if_changed,words)
# byol's TOTP code: HMAC over OpenBSD's SHA-1, sha1.o's.
$(B)/keys_totp.o: cmd_cc = $(CC) $(OWN_CFLAGS) -c -o $@ keys_totp.c
$(B)/keys_totp.o: keys_totp.c keys.h VENDOR/sha1.h | $(B)
$(B)/aead.o: cmd_cc = $(CC) $(OWN_CFLAGS) -c -o $@ aead.c
$(B)/aead.o: aead.c aead.h VENDOR/tweetnacl.h | $(B)
$(B)/secretbox.o: cmd_cc = $(CC) $(OWN_CFLAGS) -c -o $@ secretbox.c
$(B)/secretbox.o: secretbox.c secretbox.h ../libcompat/le.h | $(B)
# The phrase's checksum, BIP-39's: the tree's SHA-256 (lib/libdigest).
$(B)/sha256.o: cmd_cc = $(CC) $(OWN_CFLAGS) -c -o $@ ../libdigest/sha256.c
$(B)/sha256.o: ../libdigest/sha256.c ../libdigest/sha256.h | $(B)
# The signify file format keys_admin.c reads the release keys in.
$(B)/sigfile.o: cmd_cc = $(CC) $(OWN_CFLAGS) -c -o $@ ../libsignify/file.c
$(B)/sigfile.o: ../libsignify/file.c ../libsignify/file.h | $(B)

# bcrypt_pbkdf calls crypto_hash_sha512; route it to TweetNaCl's.  Its one
# arc4random_buf, the scrub of its output on bad arguments, is explicit_bzero:
# the key is as unusable, and no arc4random_buf of ours is ever linked, where
# it would stand in for libc's and hand every caller zeros.
$(B)/bcrypt_pbkdf.o: cmd_cc = $(CC) $(VEND_CFLAGS) \
	-Dcrypto_hash_sha512=crypto_hash_sha512_tweet \
	-Darc4random_buf=explicit_bzero -c -o $@ VENDOR/bcrypt_pbkdf.c
$(B)/bcrypt_pbkdf.o: VENDOR/bcrypt_pbkdf.c | $(B)
$(B)/blowfish.o: cmd_cc = $(CC) $(VEND_CFLAGS) -c -o $@ VENDOR/blowfish.c
$(B)/blowfish.o: VENDOR/blowfish.c | $(B)
# WPA2's PMK (keys_wifi_pmk): OpenBSD's SHA-1 and PBKDF2, unchanged;
# what OpenBSD's libc gives them and glibc does not, openbsd_shim.h.
# SHA1_SMALL: its C block, not the assembly OpenBSD links beside it.
# PBKDF2's arc4random_buf scrubs its output on bad arguments, as
# bcrypt_pbkdf's does: explicit_bzero, for the same reason (musl has
# none, and none of ours is linked).
$(B)/sha1.o: cmd_cc = $(CC) $(VEND_CFLAGS) -DSHA1_SMALL \
	-include VENDOR/openbsd_shim.h -c -o $@ VENDOR/sha1.c
$(B)/sha1.o: VENDOR/sha1.c VENDOR/sha1.h VENDOR/openbsd_shim.h | $(B)
$(B)/pkcs5_pbkdf2.o: cmd_cc = $(CC) $(VEND_CFLAGS) \
	-include VENDOR/openbsd_shim.h -Darc4random_buf=explicit_bzero \
	-c -o $@ VENDOR/pkcs5_pbkdf2.c
$(B)/pkcs5_pbkdf2.o: VENDOR/pkcs5_pbkdf2.c VENDOR/sha1.h VENDOR/util.h \
    VENDOR/openbsd_shim.h | $(B)
$(B)/tweetnacl.o: cmd_cc = $(CC) $(VEND_CFLAGS) -c -o $@ VENDOR/tweetnacl.c
$(B)/tweetnacl.o: VENDOR/tweetnacl.c VENDOR/tweetnacl.h | $(B)
# keys_hash (keys.c): OpenBSD's SHA-512, the signify one, at some
# 450 MB/s where TweetNaCl's is 177 -- the stub hashes the whole dom0
# image with it at every boot, and a copy's chunks and manifest
# (keys_place.c) go through it at disk speed.  Its names its own
# (SHA512_OWN): libsession builds the same file for its verifier
# (SIGVCFLAGS), and one link holds both.  The stub builds its own sha512.o
# (bin/swmstub/Makefile).
SHA512_OWN = -DSHA512Init=keys_sha512_init -DSHA512Update=keys_sha512_update \
	-DSHA512Final=keys_sha512_final -D__sha512_block=keys_sha512_block
$(B)/sha512.o: cmd_cc = $(CC) $(VEND_CFLAGS) -DSHA512_SMALL $(SHA512_OWN) \
	-c -o $@ ../libsignify/sha512.c
$(B)/sha512.o: ../libsignify/sha512.c ../libsignify/sha2.h | $(B)

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(LIB) $(OBJS:=.cmd) $(LIB).cmd \
	    $(B)/bip39_english.h $(B)/bip39_english.h.cmd

.PHONY: all clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:

# Each object's headers, as the compiler saw them (-MMD).
-include $(wildcard $(B)/*.d)
