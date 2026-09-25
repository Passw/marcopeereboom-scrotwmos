# The release signing public key (Ed25519) the stub and swmtool are built
# with -- named here once.  RELEASE_KEY=test gives the RFC 8032 test key,
# whose secret is public: dev/regress only, and what it builds says so at
# compile time and at run time.  A real release names its own key (wired
# with the signer).  None names no key: the stub does not build, and
# swmtool lays no appliance down -- there is no default, since an unnamed
# key would verify anything.
#
# Gives RELEASE_PK, the C initializer, and RELEASE_PK_TEST for the test key.
TEST_RELEASE_PK = {0xd7,0x5a,0x98,0x01,0x82,0xb1,0x0a,0xb7,0xd5,0x4b,0xfe,0xd3,0xc9,0x64,0x07,0x3a,0x0e,0xe1,0x72,0xf3,0xda,0xa6,0x23,0x25,0xaf,0x02,0x1a,0x68,0xf7,0x07,0x51,0x1a}
ifeq ($(RELEASE_KEY),test)
RELEASE_PK = $(TEST_RELEASE_PK)
RELEASE_PK_TEST = 1
endif

# A build rebuilds what bakes the key in when RELEASE_KEY changes, and only
# then: its stamp file, beside the product, is rewritten only when the key
# it names differs.  An includer gives the stamp a rule of its own, forced
# every run (a phony prerequisite), with this recipe, and makes what bakes
# the key in depend on it:
#   $(STAMP): release-stamp
#   	@$(RELEASE_STAMP_CMD)
#   release-stamp:         (and .PHONY: release-stamp)
RELEASE_STAMP_CMD = printf '%s\n' '$(RELEASE_KEY)' | cmp -s - $@ 2>/dev/null || printf '%s\n' '$(RELEASE_KEY)' > $@
