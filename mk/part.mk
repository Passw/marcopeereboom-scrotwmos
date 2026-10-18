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
# mk/part.mk -- a static library linked whole into one object, a part,
# that keeps global only what its own build marks visible, and C++'s
# vague-linkage weak definitions (below): the Vulkan drivers that share
# a static binary with other Mesa archives (anv in vmm-gfx,
# bin/vmm-gfx/Makefile; the Venus driver in the guest's agent,
# bin/scrotwmd/Makefile).  Each Mesa archive carries its own copy of
# Mesa's utility and Vulkan runtime code under the same names, built
# with its own defines; static and unhidden, one library's calls would
# bind to another's copy, of another version or layout.  Their shared
# builds hide the rest the same way.  The final link's section gc then
# drops what nothing calls.
#
# $(PART) is a recipe: $@ the part, $< the archive.  Every member,
# whole, as Mesa links its shared library whole: a driver's entry point
# tables name the functions by weak reference, which pulls no archive
# member (the Venus driver linked as an archive had no vkCreateDevice).
# Members of one name are one a generation, each of other bytes (anv's
# genX objects, isl's per-generation ones): each is taken out by its
# count (ar xN).  A second copy of a member's bytes would define its
# names twice, and ld -r refuses that ("multiple definition");
# mesa.patch builds isl's generation-independent files once for it.
# A weak definition stays global and weak: it is C++'s vague linkage
# (an inline function's or a template's code, the pointer to the C++
# personality routine), one copy kept by rule in the final link, and the
# same bytes in every copy.  Made local, a part's copy would be the one
# kept while another archive's object still names it (the agent's
# libgallium and Mesa's ASTC tables), or libstdc++'s own reference to
# the personality pointer would have nothing to bind to.  Any other
# weak definition, a C one, is refused: kept global it would bind
# across archives as unhidden code does.  The members are taken out
# under $@.x, a name no *.d include reads.
#

LD ?=		ld
NM ?=		nm
OBJCOPY ?=	objcopy

define PART
	rm -rf $@.x $@.tmp $@.weak && mkdir -p $@.x
	$(AR) t $< | awk '{ n[$$0]++; print n[$$0], $$0 }' | \
	    while read -r k m; do mkdir -p $@.x/$$k && \
	    ( cd $@.x/$$k && $(AR) xN $$k $< "$$m" ) || exit 1; done
	$(LD) -r -o $@.tmp $$(find $@.x -type f | LC_ALL=C sort)
	$(NM) -g --defined-only $@.tmp | \
	    awk '$$2 == "V" || $$2 == "W" { print $$3 }' > $@.weak
	if grep -Ev '^(_Z|DW\.ref\.)' $@.weak; then \
		echo "$@: weak, not C++ vague linkage" >&2; exit 1; \
	fi
	$(OBJCOPY) --localize-hidden $@.tmp
	if [ -s $@.weak ]; then \
		$(OBJCOPY) --globalize-symbols=$@.weak $@.tmp && \
		$(OBJCOPY) --weaken-symbols=$@.weak $@.tmp $@; \
	else \
		mv $@.tmp $@; \
	fi
	rm -rf $@.x $@.tmp $@.weak
endef
