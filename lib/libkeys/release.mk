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

# The signing public keys (Ed25519), one per purpose, named here once: the
# release key (dom0 kernels: the stub and swmtool are built with it) and
# the installer key (installer kernels: swminstall).  RELEASE_KEY=test gives
# the RFC 8032 test keys 1 and 2, whose secrets are public: dev/regress
# only, and what it builds says so at compile time and at run time.  A real
# release names a directory: release.pub and installer.pub in it, signify
# public keys (signify -G), whose secret halves swmtool release sign signs
# with.  A key directory that holds a file named not-a-release (the
# nightly's) is not a release's: what it builds says so at compile time
# and at run time, as the TEST keys' does.  None names no key: the loaders
# do not build, and swmtool lays no appliance down -- there is no default,
# since an unnamed key would verify anything.  The two keys are
# never equal (the invariant: lib/libkeys/keys.h): the build refuses them
# here, by their bytes.
#
# The kernel key (the kernels the build makes and the VM kernels' index,
# signify's) follows RELEASE_KEY too: test gives the TEST kernel key,
# regress/signify/test-kernel.pub, whose secret is in the tree beside it;
# a key directory gives its kernel.pub, its secret SCROTWMOS_KEYDIR's
# kernel.sec; none gives none, but in a test run, which takes the TEST
# kernel key alone.  A key directory's is never the TEST kernel key: the
# launcher's pin has no TEST mark of its own, so only a TEST build carries
# it.
#
# Gives RELEASE_PK and INSTALLER_PK, the C initializers, and RELEASE_PK_TEST
# and INSTALLER_PK_TEST when that key is a test key, either one -- by its
# bytes, however it was named or spelled, so a test key passed by value, or
# in the other's role, still says so.  RELEASE_PK_NOTREL is set for a key
# directory marked not-a-release.  KERNEL_PUB and KERNEL_SEC are the
# kernel key's files, KERNEL_PK its body (pkalg, keynum, key) as a C
# initializer, and KERNEL_PK_TEST is set when it is the TEST kernel key,
# by its bytes; TEST_KERNEL_PK is the TEST kernel key's body.
TEST_KERNEL_PUB := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))../../regress/signify/test-kernel.pub)
TEST_RELEASE_PK = {0xd7,0x5a,0x98,0x01,0x82,0xb1,0x0a,0xb7,0xd5,0x4b,0xfe,0xd3,0xc9,0x64,0x07,0x3a,0x0e,0xe1,0x72,0xf3,0xda,0xa6,0x23,0x25,0xaf,0x02,0x1a,0x68,0xf7,0x07,0x51,0x1a}
TEST_INSTALLER_PK = {0x3d,0x40,0x17,0xc3,0xe8,0x43,0x89,0x5a,0x92,0xb7,0x0a,0xa7,0x4d,0x1b,0x7e,0xbc,0x9c,0x98,0x2c,0xcf,0x2e,0xc4,0x96,0x8c,0xc0,0xcd,0x55,0xf1,0x2a,0xf4,0x66,0x0c}
ifeq ($(RELEASE_KEY),test)
RELEASE_PK = $(TEST_RELEASE_PK)
INSTALLER_PK = $(TEST_INSTALLER_PK)
endif
# The key in the signify public key file $(1), as a C initializer: the
# base64 line decoded, pkalg "Ed", the keynum, then the key's 32 bytes;
# from byte $(2) (0: the whole body, pkalg and keynum too), the key
# alone when none is given; empty if the file is not one.
signify_pk = $(shell f='$(1)'; [ -f "$$f" ] && sed -n 2p "$$f" | \
    base64 -d 2>/dev/null | od -An -v -tx1 | \
    awk '{ for (i = 1; i <= NF; i++) b[n++] = $$i } END { \
    if (n != 42 || b[0] != "45" || b[1] != "64") exit 1; s = "{"; \
    for (i = $(or $(2),10); i < 42; i++) s = s "0x" b[i] (i < 41 ? "," : ""); \
    print s "}" }')
ifneq ($(filter-out test,$(RELEASE_KEY)),)
# Absolute: each sub-make reads it from its own directory.
ifneq ($(RELEASE_KEY),$(abspath $(RELEASE_KEY)))
$(error RELEASE_KEY=$(RELEASE_KEY): the key directory, an absolute path)
endif
RELEASE_PK := $(call signify_pk,$(RELEASE_KEY)/release.pub)
INSTALLER_PK := $(call signify_pk,$(RELEASE_KEY)/installer.pub)
ifeq ($(RELEASE_PK),)
$(error $(RELEASE_KEY)/release.pub: not a signify public key)
endif
ifeq ($(INSTALLER_PK),)
$(error $(RELEASE_KEY)/installer.pub: not a signify public key)
endif
ifneq ($(wildcard $(RELEASE_KEY)/not-a-release),)
RELEASE_PK_NOTREL = 1
endif
endif
# The bytes of the key in the variable named $(1), two hex digits each:
# printf reads each constant of the initializer as C does (0x or 0X, long or
# short hex, octal, decimal), and blanks and a trailing comma drop out, so
# any spelling of the same bytes compares equal.  By name: a key's commas
# would split $(call)'s arguments.
key_bytes = $(shell printf '%s\n' '$($(1))' | tr -d '{} \t' | tr , '\n' | \
    while read -r n; do [ -z "$$n" ] || printf '%02x' "$$n"; done)
TEST_PK_BYTES := $(call key_bytes,TEST_RELEASE_PK) \
    $(call key_bytes,TEST_INSTALLER_PK)
ifneq ($(RELEASE_PK),)
RELEASE_PK_BYTES := $(call key_bytes,RELEASE_PK)
ifeq ($(RELEASE_PK_BYTES),$(call key_bytes,INSTALLER_PK))
$(error the release key and the installer key are one key: one per purpose)
endif
ifneq ($(filter $(RELEASE_PK_BYTES),$(TEST_PK_BYTES)),)
RELEASE_PK_TEST = 1
endif
endif
ifneq ($(INSTALLER_PK),)
ifneq ($(filter $(call key_bytes,INSTALLER_PK),$(TEST_PK_BYTES)),)
INSTALLER_PK_TEST = 1
endif
endif
# The kernel key: KERNEL_KEY, RELEASE_KEY's, or KERNEL_KEY_DEFAULT (test,
# a test run's: the top Makefile) when RELEASE_KEY names none.
KERNEL_KEY = $(or $(RELEASE_KEY),$(KERNEL_KEY_DEFAULT))
SCROTWMOS_KEYDIR ?= $(HOME)/.scrotwmos/signify
ifeq ($(KERNEL_KEY),test)
KERNEL_PUB = $(TEST_KERNEL_PUB)
KERNEL_SEC = $(TEST_KERNEL_PUB:.pub=.sec)
else ifneq ($(KERNEL_KEY),)
KERNEL_PUB = $(KERNEL_KEY)/kernel.pub
KERNEL_SEC = $(SCROTWMOS_KEYDIR)/kernel.sec
endif
TEST_KERNEL_PK := $(call signify_pk,$(TEST_KERNEL_PUB),0)
ifneq ($(KERNEL_PUB),)
KERNEL_PK := $(call signify_pk,$(KERNEL_PUB),0)
ifeq ($(KERNEL_PK),)
$(error $(KERNEL_PUB): not a signify public key)
endif
endif
ifneq ($(KERNEL_PK),)
ifeq ($(call key_bytes,KERNEL_PK),$(call key_bytes,TEST_KERNEL_PK))
KERNEL_PK_TEST = 1
ifneq ($(KERNEL_KEY),test)
$(error $(KERNEL_PUB): the TEST kernel key, a TEST build's alone)
endif
endif
endif

# A build rebuilds what bakes a key in when a key changes, and only then:
# its stamp file, beside the product, holds RELEASE_KEY and both keys as
# given, and is rewritten only when they differ -- a key rotated under the
# same name rebuilds too.  An includer gives the stamp a rule of its own, forced
# every run (a phony prerequisite), with this recipe, and makes what bakes
# the key in depend on it:
#   $(STAMP): release-stamp
#   	@$(RELEASE_STAMP_CMD)
#   release-stamp:         (and .PHONY: release-stamp)
RELEASE_STAMP = $(RELEASE_KEY) $(RELEASE_PK) $(INSTALLER_PK) \
    $(RELEASE_PK_NOTREL)
RELEASE_STAMP_CMD = printf '%s\n' '$(RELEASE_STAMP)' | cmp -s - $@ 2>/dev/null || printf '%s\n' '$(RELEASE_STAMP)' > $@
