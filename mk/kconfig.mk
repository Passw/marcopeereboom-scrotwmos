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
# mk/kconfig.mk -- a kernel's .config read back against the fragments it
# was merged from (the kernel rules, after merge_config.sh and
# olddefconfig).
#
# $(call kconfig_check,<.config>,<fragments>,<overlays>) is one shell
# command, true when every directive a fragment states is in the
# .config as stated, else each line that did not take and false.  An
# overlay (a flavor over another: installer over host, netvm over
# guest-std) wins the merge for the symbols it names, and so does each
# overlay over the ones before it (disposable-nonet over disposable), so a
# line for one of those is checked as the last overlay's, not its own.
#
#     make -f mk/kconfig.mk kconfig-check CONFIG= FRAGS= OVERLAY=
#
# runs it alone, for the tests.
#
# A fragment line that did not take is a hardening claim that is not
# true.  merge_config.sh -m returns before its own check, and
# olddefconfig silently drops a symbol with no prompt or an unmet
# dependency and re-enables anything another symbol selects.  So the
# result is read back: every line the fragment states must be in .config
# exactly as stated, or nothing is built.
#
# A line meant as a directive is checked or the build stops; it is
# never skipped.  kconfig writes exactly two shapes, and a line that
# begins like either and is not one is a typo that would otherwise
# pass vacuously: "#CONFIG_X is not set" with no space, or a trailing
# space or carriage return.  Both leave the symbol at its defconfig
# value while the fragment claims otherwise.  A comment may name a
# symbol; it may not begin with one.  Off is either the literal line or
# no line at all: kconfig writes nothing for a symbol whose dependencies
# are unmet, and an absent symbol is as off as one written off.
#
# Each fragment is read through tr, so a CRLF fragment is checked rather
# than skipped, with a newline appended, so a last line without one is
# not dropped by read; one it cannot read is refused.  The per-arch
# fragment is checked the same way: its lines win the merge, so one
# that contradicts the shared fragment leaves a shared line that did not
# take, and the conflict stops the build by name.
#

kconfig_frags = $(if $(strip $(1)),,$(error kconfig_check: no fragments))

define kconfig_check
$(call kconfig_frags,$(2))( die() { echo "kconfig-check: $$*" >&2; exit 1; }; \
    c='$(strip $(1))'; o='$(strip $(3))'; \
    [ -f "$$c" ] || die "no config at $$c"; \
    t=$$(mktemp "$${TMPDIR:-/tmp}/kconfig-check.XXXXXX") || exit 1; \
    trap 'rm -f "$$t"' EXIT; d=0; \
    for f in $(2) $$o; do n=$${f##*/}; \
    [ -f "$$f" ] && [ -r "$$f" ] || die "cannot read $$f"; \
    { cat "$$f" && echo; } | tr -d '\r' > "$$t" || die "cannot read $$f"; \
    u=" $$o "; case "$$u" in *" $$f "*) u=$${u#*" $$f "} ;; esac; \
    while IFS= read -r l; do \
    case "$$l" in \
    'CONFIG_'*=*) s=$${l%%=*} ;; \
    '# CONFIG_'*' is not set') s=$${l#\# }; s=$${s% is not set} ;; \
    *) s= ;; \
    esac; \
    w=; for g in $$u; do [ -z "$$s" ] || \
        ! grep -qE "^(# )?$$s[= ]" "$$g" || w=1; done; \
    [ -z "$$w" ] || continue; \
    case "$$l" in \
    '') continue ;; \
    '# CONFIG_'*' is not set') grep -q "^$$s=" "$$c" || continue ;; \
    'CONFIG_'*=*) grep -qxF -- "$$l" "$$c" && continue ;; \
    '#CONFIG_'* | '# CONFIG_'*) die "$$n: malformed line: $$l" ;; \
    '#'*) continue ;; \
    *) die "$$n: malformed line: $$l" ;; \
    esac; \
    echo "kconfig-check: $$n: '$$l' did not take" >&2; d=1; \
    done < "$$t"; done; \
    [ $$d -eq 0 ] || die "the kernel config does not match the fragment" )
endef

# Only an overlay named on the command line: one from the environment
# would leave the base's lines unchecked.
.PHONY: kconfig-check
kconfig-check:
	@$(call kconfig_check,$(CONFIG),$(FRAGS),$(if $(filter command \
	    line,$(origin OVERLAY)),$(OVERLAY)))
