# libkeys -- keys.wrap boot-crypto key hierarchy.  The secretbox and the
# SHA-512 are ours in words (secretbox.c, keys_hash over OpenBSD's
# sha512.c); Ed25519 is NaCl (TweetNaCl); the password KDF is OpenBSD
# (bcrypt_pbkdf).
# ISC License (Marco Peereboom).

include ../../mk/cc.mk
AR ?= ar

# Our own code: the strict scrotwmos warning set.
OWN_CFLAGS = $(TREE_CFLAGS) -IVENDOR -I../libsignify -D_GNU_SOURCE
# compat.h shims the OpenBSD __bounded__/DEF_WEAK attributes the vendored
# blowfish header (blf.h) carries.
OWN_CFLAGS += -include ../libsignify/compat.h
OWN_CFLAGS += -MMD -MP

# Vendored crypto (OpenBSD bcrypt_pbkdf/blowfish + TweetNaCl): built
# warning-free (third-party, upstream but for the local modifications
# VENDOR/CREDITS lists).
VEND_CFLAGS = -w -ffunction-sections -fdata-sections -g \
	-I$(TOP) -IVENDOR -I../libsignify -D_GNU_SOURCE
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
OWN_OBJS = $(B)/keys.o $(B)/keys_admin.o $(B)/keys_place.o $(B)/aead.o \
	$(B)/secretbox.o $(B)/sigfile.o
VEND_OBJS = $(B)/bcrypt_pbkdf.o $(B)/blowfish.o $(B)/tweetnacl.o \
	$(B)/sha512.o
OBJS = $(OWN_OBJS) $(VEND_OBJS)

all: $(LIB)

# Made afresh: ar only adds and replaces, so an object no longer in OBJS
# (compat_rng.o, once) would stay in the archive and still be linked.
$(LIB): $(OBJS)
	rm -f $@
	$(AR) rcs $@ $(OBJS)

# The flags live here: a change to them rebuilds every object.
$(OBJS): $(MK)

$(B)/keys.o: keys.c keys.h keys_internal.h aead.h secretbox.h \
    VENDOR/tweetnacl.h ../libsignify/sha2.h | $(B)
	$(CC) $(OWN_CFLAGS) $(SHA512_OWN) -c -o $@ keys.c
$(B)/keys_admin.o: keys_admin.c keys.h keys_internal.h aead.h secretbox.h \
    VENDOR/tweetnacl.h ../libsignify/file.h | $(B)
	$(CC) $(OWN_CFLAGS) -c -o $@ keys_admin.c
$(B)/keys_place.o: keys_place.c keys.h VENDOR/tweetnacl.h | $(B)
	$(CC) $(OWN_CFLAGS) -c -o $@ keys_place.c
$(B)/aead.o: aead.c aead.h VENDOR/tweetnacl.h | $(B)
	$(CC) $(OWN_CFLAGS) -c -o $@ aead.c
$(B)/secretbox.o: secretbox.c secretbox.h ../libcompat/le.h | $(B)
	$(CC) $(OWN_CFLAGS) -c -o $@ secretbox.c
# The signify file format keys_admin.c reads the release keys in.
$(B)/sigfile.o: ../libsignify/file.c ../libsignify/file.h | $(B)
	$(CC) $(OWN_CFLAGS) -c -o $@ ../libsignify/file.c

# bcrypt_pbkdf calls crypto_hash_sha512; route it to TweetNaCl's.  Its one
# arc4random_buf, the scrub of its output on bad arguments, is explicit_bzero:
# the key is as unusable, and no arc4random_buf of ours is ever linked, where
# it would stand in for libc's and hand every caller zeros.
$(B)/bcrypt_pbkdf.o: VENDOR/bcrypt_pbkdf.c | $(B)
	$(CC) $(VEND_CFLAGS) -Dcrypto_hash_sha512=crypto_hash_sha512_tweet \
	    -Darc4random_buf=explicit_bzero \
	    -c -o $@ VENDOR/bcrypt_pbkdf.c
$(B)/blowfish.o: VENDOR/blowfish.c | $(B)
	$(CC) $(VEND_CFLAGS) -c -o $@ VENDOR/blowfish.c
$(B)/tweetnacl.o: VENDOR/tweetnacl.c VENDOR/tweetnacl.h | $(B)
	$(CC) $(VEND_CFLAGS) -c -o $@ VENDOR/tweetnacl.c
# keys_hash (keys.c): OpenBSD's SHA-512, the signify one, at some
# 450 MB/s where TweetNaCl's is 177 -- the stub hashes the whole dom0
# image with it at every boot, and a copy's chunks and manifest
# (keys_place.c) go through it at disk speed.  -O2: unoptimised it is
# 57 MB/s, under the disk.  Its names its own (SHA512_OWN), so
# libsession's unoptimised verifier copy, which a link may pull first,
# never stands in for it.  The stub builds its own sha512.o
# (bin/swmstub/Makefile).
SHA512_OWN = -DSHA512Init=keys_sha512_init -DSHA512Update=keys_sha512_update \
	-DSHA512Final=keys_sha512_final -D__sha512_block=keys_sha512_block
$(B)/sha512.o: ../libsignify/sha512.c ../libsignify/sha2.h | $(B)
	$(CC) $(VEND_CFLAGS) -O2 -DSHA512_SMALL $(SHA512_OWN) -c -o $@ \
	    ../libsignify/sha512.c

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(LIB)

.PHONY: all clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:

# Each object's headers, as the compiler saw them (-MMD).
-include $(wildcard $(B)/*.d)
