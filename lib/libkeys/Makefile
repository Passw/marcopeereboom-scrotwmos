# libkeys -- keys.wrap boot-crypto key hierarchy, on OpenBSD crypto.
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
# headers (chacha.h, poly1305.h, sha2.h) carry.
OWN_CFLAGS += -include ../libsignify/compat.h

# Vendored OpenBSD crypto: built warning-free (third-party, byte-identical).
VEND_CFLAGS = -w -ffunction-sections -fdata-sections -g \
	-I../.. -IVENDOR -I../libsignify -D_GNU_SOURCE
VEND_CFLAGS += -include ../libsignify/compat.h
# sha512.c: the self-contained block implementation (as the vmm builds it).
VEND_CFLAGS += -DSHA512_SMALL

BUILDDIR ?= ../../build
B = $(BUILDDIR)/lib/libkeys
LIB = $(B)/libkeys.a

# Our code + vendored OpenBSD (crypto) + the sha512 libsignify already carries.
OWN_OBJS = $(B)/keys.o $(B)/keys_admin.o $(B)/aead.o
VEND_OBJS = $(B)/bcrypt_pbkdf.o $(B)/blowfish.o $(B)/chacha.o \
	$(B)/poly1305.o $(B)/crypto_api.o $(B)/sha512.o $(B)/timingsafe.o
OBJS = $(OWN_OBJS) $(VEND_OBJS)

all: $(LIB)

$(LIB): $(OBJS)
	$(AR) rcs $@ $(OBJS)

$(B)/keys.o: keys.c keys.h keys_internal.h aead.h | $(B)
	$(CC) $(OWN_CFLAGS) -c -o $@ keys.c
$(B)/keys_admin.o: keys_admin.c keys.h keys_internal.h aead.h | $(B)
	$(CC) $(OWN_CFLAGS) -c -o $@ keys_admin.c
$(B)/aead.o: aead.c aead.h | $(B)
	$(CC) $(OWN_CFLAGS) -c -o $@ aead.c

$(B)/bcrypt_pbkdf.o: VENDOR/bcrypt_pbkdf.c | $(B)
	$(CC) $(VEND_CFLAGS) -c -o $@ VENDOR/bcrypt_pbkdf.c
$(B)/blowfish.o: VENDOR/blowfish.c | $(B)
	$(CC) $(VEND_CFLAGS) -c -o $@ VENDOR/blowfish.c
$(B)/chacha.o: VENDOR/chacha.c | $(B)
	$(CC) $(VEND_CFLAGS) -c -o $@ VENDOR/chacha.c
$(B)/poly1305.o: VENDOR/poly1305.c | $(B)
	$(CC) $(VEND_CFLAGS) -c -o $@ VENDOR/poly1305.c
$(B)/crypto_api.o: ../libsignify/crypto_api.c | $(B)
	$(CC) $(VEND_CFLAGS) -c -o $@ ../libsignify/crypto_api.c
$(B)/sha512.o: ../libsignify/sha512.c | $(B)
	$(CC) $(VEND_CFLAGS) -c -o $@ ../libsignify/sha512.c
$(B)/timingsafe.o: ../libcompat/timingsafe.c | $(B)
	$(CC) $(VEND_CFLAGS) -c -o $@ ../libcompat/timingsafe.c

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(LIB)

.PHONY: all clean
