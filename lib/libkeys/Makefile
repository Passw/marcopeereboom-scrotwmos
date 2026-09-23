# libkeys -- keys.wrap boot-crypto key hierarchy.  Symmetric/hash/signature
# are NaCl (TweetNaCl); the password KDF is OpenBSD (bcrypt_pbkdf).
# ISC License (Marco Peereboom).

CC ?= cc
AR ?= ar

# Our own code: the strict scrotwmos warning set.
OWN_CFLAGS = -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes \
	-Wmissing-prototypes -Wold-style-definition -Wformat=2 -Wundef \
	-Wwrite-strings -Wno-unused-parameter
OWN_CFLAGS += -ffunction-sections -fdata-sections -g -fno-omit-frame-pointer
OWN_CFLAGS += -I../.. -IVENDOR -I../libsignify -D_GNU_SOURCE
# compat.h shims the OpenBSD __bounded__/DEF_WEAK attributes the vendored
# blowfish header (blf.h) carries.
OWN_CFLAGS += -include ../libsignify/compat.h

# Vendored crypto (OpenBSD bcrypt_pbkdf/blowfish + TweetNaCl): built
# warning-free (third-party, upstream but for the local modifications
# VENDOR/CREDITS lists).
VEND_CFLAGS = -w -ffunction-sections -fdata-sections -g \
	-I../.. -IVENDOR -I../libsignify -D_GNU_SOURCE
VEND_CFLAGS += -include ../libsignify/compat.h

BUILDDIR ?= ../../build
B = $(BUILDDIR)/lib/libkeys
LIB = $(B)/libkeys.a

# Our code + vendored crypto.  Symmetric/hash/signature are NaCl (TweetNaCl,
# vendored in VENDOR); only the password KDF stays OpenBSD (bcrypt_pbkdf +
# blowfish -- NaCl has no bcrypt).  bcrypt's crypto_hash_sha512 is routed to
# TweetNaCl's crypto_hash_sha512_tweet, so no OpenBSD SHA-512 is needed.
OWN_OBJS = $(B)/keys.o $(B)/keys_admin.o $(B)/aead.o $(B)/compat_rng.o
VEND_OBJS = $(B)/bcrypt_pbkdf.o $(B)/blowfish.o $(B)/tweetnacl.o
OBJS = $(OWN_OBJS) $(VEND_OBJS)

all: $(LIB)

$(LIB): $(OBJS)
	$(AR) rcs $@ $(OBJS)

$(B)/keys.o: keys.c keys.h keys_internal.h aead.h VENDOR/tweetnacl.h | $(B)
	$(CC) $(OWN_CFLAGS) -c -o $@ keys.c
$(B)/keys_admin.o: keys_admin.c keys.h keys_internal.h aead.h \
    VENDOR/tweetnacl.h | $(B)
	$(CC) $(OWN_CFLAGS) -c -o $@ keys_admin.c
$(B)/aead.o: aead.c aead.h VENDOR/tweetnacl.h | $(B)
	$(CC) $(OWN_CFLAGS) -c -o $@ aead.c
$(B)/compat_rng.o: compat_rng.c | $(B)
	$(CC) $(OWN_CFLAGS) -c -o $@ compat_rng.c

# bcrypt_pbkdf calls crypto_hash_sha512; route it to TweetNaCl's.
$(B)/bcrypt_pbkdf.o: VENDOR/bcrypt_pbkdf.c | $(B)
	$(CC) $(VEND_CFLAGS) -Dcrypto_hash_sha512=crypto_hash_sha512_tweet \
	    -c -o $@ VENDOR/bcrypt_pbkdf.c
$(B)/blowfish.o: VENDOR/blowfish.c | $(B)
	$(CC) $(VEND_CFLAGS) -c -o $@ VENDOR/blowfish.c
$(B)/tweetnacl.o: VENDOR/tweetnacl.c VENDOR/tweetnacl.h | $(B)
	$(CC) $(VEND_CFLAGS) -c -o $@ VENDOR/tweetnacl.c

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(LIB)

.PHONY: all clean
