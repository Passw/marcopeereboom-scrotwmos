# The signing public keys (Ed25519), one per purpose, named here once: the
# release key (dom0 kernels: the stub and swmtool are built with it) and
# the installer key (installer kernels: swminstall).  RELEASE_KEY=test gives
# the RFC 8032 test keys 1 and 2, whose secrets are public: dev/regress
# only, and what it builds says so at compile time and at run time.  A real
# release names its own (wired with the signer).  None names no key: the
# loaders do not build, and swmtool lays no appliance down -- there is no
# default, since an unnamed key would verify anything.  The two keys are
# never equal: the build refuses it (lib/libkeys/keys.h).
#
# Gives RELEASE_PK and INSTALLER_PK, the C initializers, and RELEASE_PK_TEST
# and INSTALLER_PK_TEST when that key is its test key -- by its bytes, however
# it was named, so a test key passed by value still says so.
TEST_RELEASE_PK = {0xd7,0x5a,0x98,0x01,0x82,0xb1,0x0a,0xb7,0xd5,0x4b,0xfe,0xd3,0xc9,0x64,0x07,0x3a,0x0e,0xe1,0x72,0xf3,0xda,0xa6,0x23,0x25,0xaf,0x02,0x1a,0x68,0xf7,0x07,0x51,0x1a}
TEST_INSTALLER_PK = {0x3d,0x40,0x17,0xc3,0xe8,0x43,0x89,0x5a,0x92,0xb7,0x0a,0xa7,0x4d,0x1b,0x7e,0xbc,0x9c,0x98,0x2c,0xcf,0x2e,0xc4,0x96,0x8c,0xc0,0xcd,0x55,0xf1,0x2a,0xf4,0x66,0x0c}
ifeq ($(RELEASE_KEY),test)
RELEASE_PK = $(TEST_RELEASE_PK)
INSTALLER_PK = $(TEST_INSTALLER_PK)
endif
# The key in the variable named $(1), spelled one way (no blanks, lower-case
# hex), to compare bytes, not text.  By name: a key's commas would split
# $(call)'s arguments.
key_bytes = $(shell printf '%s' '$($(1))' | tr -d ' \t' | tr A-F a-f)
ifneq ($(RELEASE_PK),)
ifeq ($(call key_bytes,RELEASE_PK),$(call key_bytes,INSTALLER_PK))
$(error the release key and the installer key are one key: one per purpose)
endif
ifeq ($(call key_bytes,RELEASE_PK),$(call key_bytes,TEST_RELEASE_PK))
RELEASE_PK_TEST = 1
endif
endif
ifneq ($(INSTALLER_PK),)
ifeq ($(call key_bytes,INSTALLER_PK),$(call key_bytes,TEST_INSTALLER_PK))
INSTALLER_PK_TEST = 1
endif
endif

# A build rebuilds what bakes a key in when a key changes, and only then:
# its stamp file, beside the product, holds the keys' name and bytes, and is
# rewritten only when they differ -- a key rotated under the same name
# rebuilds too.  An includer gives the stamp a rule of its own, forced
# every run (a phony prerequisite), with this recipe, and makes what bakes
# the key in depend on it:
#   $(STAMP): release-stamp
#   	@$(RELEASE_STAMP_CMD)
#   release-stamp:         (and .PHONY: release-stamp)
RELEASE_STAMP = $(RELEASE_KEY) $(RELEASE_PK) $(INSTALLER_PK)
RELEASE_STAMP_CMD = printf '%s\n' '$(RELEASE_STAMP)' | cmp -s - $@ 2>/dev/null || printf '%s\n' '$(RELEASE_STAMP)' > $@
