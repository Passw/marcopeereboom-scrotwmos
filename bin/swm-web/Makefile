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

include ../../mk/cc.mk
CFLAGS +=	$(TREE_CFLAGS)
# asprintf(3) behind ALLOCSTR in swm_internal.h; see lib/libswm/Makefile.
CFLAGS +=	-D_GNU_SOURCE
# The release where it is said, main.c's alone: release/VERSION, the one
# place it is set.
VERSION_FLAGS :=	-DSWM_VERSION=\"$(shell cat ../../release/VERSION)\"

B =		$(BUILDDIR)/bin/swm-web
LDFLAGS +=	-L$(BUILDDIR)/lib/libswm -L$(BUILDDIR)/lib/libcompat -Wl,--gc-sections
XKB_LIBS =	$(call once,XKB_LIBS,pkg-config --libs xkbcommon)
LDLIBS +=	-lswm -lcompat -lwebsockets -lutil $(XKB_LIBS)

PROG =		$(B)/swm-web

SRCS =		main.c \
		web_term.c \
		stubs.c

OBJS =		$(addprefix $(B)/, $(SRCS:.c=.o))

# xterm.js, vendored at a pinned version: HTTPS authenticates the
# transport, not the bytes, so each file is held to its SHA-256 (a
# mis-serving CDN's JS would run in the browser).  Fetched by make deps,
# never by a build.
XTERM_VER =	5.3.0
FIT_VER =	0.8.0
NPM =		https://cdn.jsdelivr.net/npm
VENDOR =	www/vendor
XTERM_JS_SHA =	f0aea0f75f48559013ae6643c2479dd737d26da42d5524e6d2b70915ae6523c7
XTERM_CSS_SHA =	832f3f2c603b43ad4351ff04970150cc7a873014276db126a6065c6dd81e4872
FIT_JS_SHA =	10f3194c5f17c1786fb7d5db865c1ec8539b6736a318063fd38bdaaf7c46848f

all: $(PROG) $(B)/www/.synced

cmd_ld = $(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)
$(PROG): $(OBJS) $(BUILDDIR)/lib/libswm/libswm.a $(BUILDDIR)/lib/libcompat/libcompat.a FORCE
	$(call if_changed,ld)

# swm-web serves dirname(argv[0])/www; a copy beside the binary, made
# again when a file under www changes.
$(B)/www/.synced: $(shell find www -type f) | $(B)
	rm -rf $(B)/www
	cp -R www $(B)/
	touch $@

DEPS =		$(OBJS:.o=.d)

$(B)/main.o: CFLAGS += $(VERSION_FLAGS)
cmd_cc = $(CC) $(CFLAGS) -MMD -MP -c -o $@ $<
$(B)/%.o: %.c FORCE | $(B)
	$(call if_changed,cc)

-include $(DEPS)

$(B):
	mkdir -p $@

# A vendored file: fetched to a temporary, kept only if its digest is
# the pin's.
vendor_get = curl -fsSL --proto '=https' --proto-redir '=https' \
	-o $@.tmp $(1) && { echo '$(2)  $@.tmp' | sha256sum -c --status || \
	{ rm -f $@.tmp; echo "swm-web: $(1): SHA-256 mismatch" >&2; exit 1; }; } && \
	mv $@.tmp $@
$(VENDOR)/xterm.js: | $(VENDOR)
	$(call vendor_get,$(NPM)/xterm@$(XTERM_VER)/lib/xterm.js,$(XTERM_JS_SHA))
$(VENDOR)/xterm.css: | $(VENDOR)
	$(call vendor_get,$(NPM)/xterm@$(XTERM_VER)/css/xterm.css,$(XTERM_CSS_SHA))
$(VENDOR)/xterm-addon-fit.js: | $(VENDOR)
	$(call vendor_get,$(NPM)/xterm-addon-fit@$(FIT_VER)/lib/xterm-addon-fit.js,$(FIT_JS_SHA))

deps: $(VENDOR)/xterm.js $(VENDOR)/xterm.css $(VENDOR)/xterm-addon-fit.js

$(VENDOR):
	mkdir -p $(VENDOR)

clean:
	rm -f $(OBJS) $(DEPS) $(PROG) $(OBJS:=.cmd) $(PROG).cmd
	rm -rf $(B)/www

.PHONY: all clean deps

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
