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
# Gives RELEASE_PK and INSTALLER_PK, each key's base64 line as its .pub file
# shows it, the second line: what a make passes on is readable, and
# compared with the file by eye.  pk_c turns a line into the C initializer
# a compile takes.  RELEASE_PK_TEST and INSTALLER_PK_TEST are set when that
# key is a test key, either one -- by its bytes, however it was named, so a
# test key passed by value, or in the other's role, still says so.
# RELEASE_PK_NOTREL is set for a key directory marked not-a-release.
# KERNEL_PUB and KERNEL_SEC are the kernel key's files, KERNEL_PK its line,
# and KERNEL_PK_TEST is set when it is the TEST kernel key, by its bytes.
# TEST_KEYS is the directory of the TEST keys' files.
TEST_KEYS := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))../../regress/signify)
TEST_KERNEL_PUB := $(TEST_KEYS)/test-kernel.pub
# The bytes of the signify key body in line $(1), two hex digits each, from
# byte $(2) (0: pkalg "Ed" and the keynum too; none: the key's 32 alone);
# empty if the line is no signify public key.
pk_hex = $(shell printf '%s\n' '$(1)' | base64 -d 2>/dev/null | \
    od -An -v -tx1 | awk '{ for (i = 1; i <= NF; i++) b[n++] = $$i } END { \
    if (n != 42 || b[0] != "45" || b[1] != "64") exit 1; \
    for (i = $(or $(2),10); i < 42; i++) printf "%s", b[i] }')
# The C initializer of line $(1), from byte $(2) as pk_hex's.
pk_c = {$(shell printf '%s' '$(call pk_hex,$(1),$(2))' | \
    sed 's/../0x&,/g; s/,$$//')}
# The base64 line of the signify public key file $(1), its second; empty
# if there is no file (pk_hex says if the line is a key's).
signify_pk = $(shell f='$(1)'; [ -f "$$f" ] && sed -n 2p "$$f")
ifeq ($(RELEASE_KEY),test)
RELEASE_PK := $(call signify_pk,$(TEST_KEYS)/test-release.pub)
INSTALLER_PK := $(call signify_pk,$(TEST_KEYS)/test-installer.pub)
endif
ifneq ($(filter-out test,$(RELEASE_KEY)),)
# Absolute: each sub-make reads it from its own directory.
ifneq ($(RELEASE_KEY),$(abspath $(RELEASE_KEY)))
$(error RELEASE_KEY=$(RELEASE_KEY): the key directory, an absolute path)
endif
RELEASE_PK := $(call signify_pk,$(RELEASE_KEY)/release.pub)
INSTALLER_PK := $(call signify_pk,$(RELEASE_KEY)/installer.pub)
ifeq ($(RELEASE_PK),)
$(error $(RELEASE_KEY)/release.pub: no such file)
endif
ifeq ($(INSTALLER_PK),)
$(error $(RELEASE_KEY)/installer.pub: no such file)
endif
ifneq ($(wildcard $(RELEASE_KEY)/not-a-release),)
RELEASE_PK_NOTREL = 1
endif
endif
TEST_PK_BYTES := \
    $(call pk_hex,$(call signify_pk,$(TEST_KEYS)/test-release.pub)) \
    $(call pk_hex,$(call signify_pk,$(TEST_KEYS)/test-installer.pub))
ifneq ($(RELEASE_PK),)
RELEASE_PK_BYTES := $(call pk_hex,$(RELEASE_PK))
ifeq ($(RELEASE_PK_BYTES),)
$(error RELEASE_PK=$(RELEASE_PK): not a signify public key)
endif
ifeq ($(RELEASE_PK_BYTES),$(call pk_hex,$(INSTALLER_PK)))
$(error the release key and the installer key are one key: one per purpose)
endif
ifneq ($(filter $(RELEASE_PK_BYTES),$(TEST_PK_BYTES)),)
RELEASE_PK_TEST = 1
endif
endif
ifneq ($(INSTALLER_PK),)
INSTALLER_PK_BYTES := $(call pk_hex,$(INSTALLER_PK))
ifeq ($(INSTALLER_PK_BYTES),)
$(error INSTALLER_PK=$(INSTALLER_PK): not a signify public key)
endif
ifneq ($(filter $(INSTALLER_PK_BYTES),$(TEST_PK_BYTES)),)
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
TEST_KERNEL_PK := $(call signify_pk,$(TEST_KERNEL_PUB))
ifneq ($(KERNEL_PUB),)
KERNEL_PK := $(call signify_pk,$(KERNEL_PUB))
endif
ifneq ($(KERNEL_PK),)
ifeq ($(call pk_hex,$(KERNEL_PK)),)
$(error $(or $(KERNEL_PUB),KERNEL_PK=$(KERNEL_PK)): not a signify public key)
endif
ifeq ($(call pk_hex,$(KERNEL_PK)),$(call pk_hex,$(TEST_KERNEL_PK)))
KERNEL_PK_TEST = 1
ifneq ($(KERNEL_KEY),test)
$(error $(KERNEL_PUB): the TEST kernel key, a TEST build's alone)
endif
endif
endif

# A build rebuilds what bakes a key in when a key changes, and only then:
# what bakes it in names a value file (mk/cc.mk) of RELEASE_KEY and both
# keys as given, so a key rotated under the same name rebuilds too:
#   $(OBJ): $(call value_file,$(STAMP),RELEASE_STAMP)
RELEASE_STAMP = $(RELEASE_KEY) $(RELEASE_PK) $(INSTALLER_PK) \
    $(RELEASE_PK_NOTREL)
