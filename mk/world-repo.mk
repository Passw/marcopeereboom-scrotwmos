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
# mk/world-repo.mk -- the worlds' own xbps repo: what scrotwmos puts in a
# world's root, as packages, so xbps-install -Syu updates it as it
# updates everything else (the agent is a package).
#
#   scrotwmd   the static session agent, /opt/scrotwmd/scrotwmd: every
#              root's
#   swmtool    the install and rescue tool, /usr/local/bin/swmtool:
#              rescue's root's
#
# Each is versioned 0.<commits>_<rev>, so a newer build wins xbps's
# version compare, as the dom0's scrotwmos package is (make pkg).  The
# repo is a local one, on the release (and the stick, and in rescue's
# root): xbps checks each package against the index's sha256.
#
# $(call world_repo,<dir>,<agent>,<swmtool>,<version file>) is the
# recipe: the repo made again in <dir>.  The version file holds
# "<commits> <rev> <time>" (the top make's $(REL)/.repo; a test's second
# build takes rev 2, to be the update): <time>, the commit's in seconds,
# is the time of each file in the packages, so that two builds of one
# commit make one package (xbps-create keeps each file's time).  A word
# of it that is not a number, a tool missing, or an agent that is not
# static stops it before <dir> is touched.  The packages are made in
# <dir>.work, gone at the end.
#
#     make -f mk/world-repo.mk world-repo OUT= AGENT= TOOL= VER=
#
# makes it alone, for regress/test_world_repo.sh.
#

# The worlds' architecture: the packages' and the repo index's.
WORLD_ARCH = x86_64
world_repo_no = { echo "world repo: $(1)" >&2; exit 1; }
world_repo_ver = 0.$(word 1,$(file <$(1)))_$(word 2,$(file <$(1)))
# <dir>, <name>, <summary>, <from>, <to, under the root>, <version file>
define world_repo_pkg
install -D -m 0755 $(4) $(1).work/$(2)/$(5)
find $(1).work/$(2) -exec touch -h -d @$(word 3,$(file <$(6))) {} +
cd $(1).work/$(2) && xbps-create -A $(WORLD_ARCH) \
    -n $(2)-$(call world_repo_ver,$(6)) \
    -m "Marco Peereboom <marco@peereboom.us>" -s "$(3)" . > /dev/null
mv $(1).work/$(2)/$(2)-$(call world_repo_ver,$(6)).$(WORLD_ARCH).xbps $(1)/
endef

define world_repo
@for c in xbps-create xbps-rindex readelf; do command -v $$c > /dev/null \
    2>&1 || $(call world_repo_no,no $$c); done
@[ -x $(2) ] || $(call world_repo_no,no agent at $(2) (make agent))
@[ -x $(3) ] || $(call world_repo_no,no swmtool at $(3))
@[ "$$(readelf -l $(2) 2>/dev/null | grep -c INTERP)" = 0 ] || \
    $(call world_repo_no,the agent $(2) is not static)
@case '$(word 1,$(file <$(4)))' in '' | *[!0-9]*) \
    $(call world_repo_no,the commit count in $(4) is not a number) ;; esac
@case '$(word 2,$(file <$(4)))' in '' | *[!0-9]*) \
    $(call world_repo_no,the revision in $(4) is not a number) ;; esac
@case '$(word 3,$(file <$(4)))' in '' | *[!0-9]*) \
    $(call world_repo_no,the time in $(4) is not a number) ;; esac
rm -rf $(1) $(1).work
mkdir -p $(1)
$(call world_repo_pkg,$(1),scrotwmd,scrotwmos session \
    agent (static),$(2),opt/scrotwmd/scrotwmd,$(4))
$(call world_repo_pkg,$(1),swmtool,scrotwmos install and \
    rescue tool,$(3),usr/local/bin/swmtool,$(4))
XBPS_ARCH=$(WORLD_ARCH) xbps-rindex -a $(1)/*.xbps > /dev/null
@[ -s $(1)/$(WORLD_ARCH)-repodata ] || \
    $(call world_repo_no,no $(WORLD_ARCH)-repodata in $(1))
rm -rf $(1).work
@echo "world repo: $(1): scrotwmd-$(call world_repo_ver,$(4))," \
    "swmtool-$(call world_repo_ver,$(4))"
endef

.PHONY: world-repo
world-repo:
	$(call world_repo,$(OUT),$(AGENT),$(TOOL),$(VER))
