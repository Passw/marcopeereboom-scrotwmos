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
# mk/version.mk -- the build's version, said one way by every part of
# it, from the tree's top make.
#
# $(VERSION_FILE) holds one line, "<version> <date>": the version, then
# the commit's date, YYYY-MM-DD (UTC).  release/VERSION is the one place
# the release is set.  A release is a commit tagged v<VERSION>, its tree
# clean: its version is VERSION alone.  Anything else -- a nightly, a
# dev build -- is not a release, and says its commit: VERSION+g<hash>,
# and .dirty when the tree has changes.  A commit tagged v<another
# version> is refused: the tag and VERSION do not agree, and the build
# would say one release and be another.  The refusal leaves no file, so
# the next make starts there.
#
# Asked each make, as git is not a file make can see; written only when
# it changes, so what reads it (swm-wl, swm-x11, the dom0, the media,
# byol's tree) is made again only then.  A recipe reads it with
# $(file <$(VERSION_FILE)), when its prerequisites are made; a sub-make
# is given VERSION_FILE.
#

VERSION_FILE = $(BUILDDIR)/version

# The commit's time, in seconds: what a signing says (SIGN_LINE), and the
# time of each file a package holds, so that two builds of one commit
# make one package (xbps-create keeps each file's time).
COMMIT_TIME := $(shell git log -1 --format=%ct 2>/dev/null)

$(VERSION_FILE): release/VERSION FORCE
	@mkdir -p $(@D)
	@v=$$(cat release/VERSION); \
	if [ -z "$$v" ]; then \
		echo "version: release/VERSION is empty" >&2; \
		exit 1; \
	fi; \
	if h=$$(git rev-parse --short=12 HEAD 2>/dev/null); then \
		ver=$$v+g$$h; \
		git diff --quiet HEAD -- 2>/dev/null || ver=$$ver.dirty; \
		for t in $$(git tag --points-at HEAD --list 'v*'); do \
			if [ "$$t" != "v$$v" ]; then \
				echo "version: HEAD is tagged $$t," \
				    "release/VERSION is $$v: they must agree" >&2; \
				exit 1; \
			fi; \
			[ "$$ver" = "$$v+g$$h" ] && ver=$$v; \
		done; \
		d=$$(TZ=UTC git log -1 --format=%cd \
		    --date=format-local:%Y-%m-%d); \
	else \
		ver=$$v+nogit; \
		d=$$(date -u +%Y-%m-%d); \
	fi; \
	printf '%s %s\n' "$$ver" "$$d" > $@.tmp; \
	cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@
