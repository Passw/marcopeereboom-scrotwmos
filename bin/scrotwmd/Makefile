# scrotwmd — headless wlroots compositor (session daemon)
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

CC ?= cc
CFLAGS += -Wall -Wextra -Werror
CFLAGS += -Wshadow -Wstrict-prototypes -Wmissing-prototypes
CFLAGS += -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
CFLAGS += -Wno-unused-parameter
CFLAGS += -ffunction-sections -fdata-sections
CFLAGS += -g -fno-omit-frame-pointer
CFLAGS += -D_GNU_SOURCE -DWLR_USE_UNSTABLE
CFLAGS += -I../.. -I$(B)
CFLAGS += $(shell pkg-config --cflags wlroots-0.20 xkbcommon wayland-server)

BUILDDIR ?= ../../build
B = $(BUILDDIR)/bin/scrotwmd
LDFLAGS += -L$(BUILDDIR)/lib/libbus -L$(BUILDDIR)/lib/libcompat -Wl,--gc-sections
LDLIBS += -lbus -lcompat
LDLIBS += $(shell pkg-config --libs wlroots-0.20 xkbcommon wayland-server)

SCANNER = wayland-scanner

# wlroots' wlr_layer_shell_v1.h includes this generated header.
PROTO_HDR = $(B)/wlr-layer-shell-unstable-v1-protocol.h

PROG = $(B)/scrotwmd

all: $(PROG)

$(PROTO_HDR): ../swm-wl/wlr-layer-shell-unstable-v1.xml | $(B)
	$(SCANNER) server-header $< $@.tmp && mv $@.tmp $@

# The init role (guest.c) and the guest's own parsers, compiled from
# where their host tests find them: the command line and the boot
# count the guest reads, the modules list, os-release, and the fold
# of a session's name into its uid.
GUEST_SRCS = ../../kernel/fb_cmdline.c ../../kernel/count.c \
	../../kernel/resolv.c \
	../../kernel/modules.c ../../kernel/osrelease.c \
	../../lib/libsession/session_uid.c \
	../../lib/libsession/session_caps.c \
	../../lib/libsession/seccomp.c \
	../../lib/libsession/seccomp_app.c \
	../../lib/libsession/dbus.c \
	../../lib/libsession/net_tap.c \
	../../lib/libsession/net_agent.c \
	../../lib/libsession/net_dhcp.c \
	../../lib/libsession/net_dns.c \
	../../lib/libsession/net_ntp.c \
	../../lib/libsession/net_nat.c \
	../../lib/libsession/net_nl.c
# The seat's clipboard, swm-wl's own (wl_clip.h).
CLIP_SRCS = ../swm-wl/wl_clip.c
OBJS = $(B)/main.o $(B)/guest.o $(addprefix $(B)/, $(notdir $(GUEST_SRCS:.c=.o))) \
	$(addprefix $(B)/, $(notdir $(CLIP_SRCS:.c=.o)))

$(PROG): $(OBJS) $(BUILDDIR)/lib/libbus/libbus.a $(BUILDDIR)/lib/libcompat/libcompat.a | $(B)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

$(B)/main.o: main.c $(PROTO_HDR) | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ main.c

$(B)/guest.o: guest.c | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ guest.c

$(B)/%.o: ../../kernel/%.c | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/%.o: ../swm-wl/%.c | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(B)/%.o: ../../lib/libsession/%.c | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(OBJS:.o=.d)

$(B):
	mkdir -p $@

# --- the guest agent: the same sources, linked static -----------------------
#
# mk/agent.mk builds the wlroots stack as static archives into
# AGENT_PREFIX and then asks for this target.  The prefix's pkgconfig
# comes first so its archives shadow the host's shared libraries; the
# host contributes only libffi, expat and libc, found where its own
# pkg-config looks.  The archives are prerequisites, so a rebuilt
# prefix relinks the agent; so is this file, since its flags are the
# agent's.  The link keeps its symbols in build/agent/scrotwmd, which
# mk/agent.mk splits into a stripped agent and its .debug beside it.
# The one link warning glibc issues (getpwuid, the container path's
# HOME fallback) is cosmetic: the guest never reaches that call.

AGENT_PREFIX ?= $(BUILDDIR)/agent/prefix
A = $(BUILDDIR)/agent

# The net VM's DHCP engine and PID 1's side of it: built in (net_dhcp.h).
$(B)/net_dhcp.o $(A)/obj/net_dhcp.o: CFLAGS += -DSWM_NETVM_DHCP
HOST_PC_PATH = $(shell pkg-config --variable=pc_path pkg-config 2>/dev/null)
AGENT_PKG = PKG_CONFIG_PATH= PKG_CONFIG_LIBDIR=$(AGENT_PREFIX)/lib/pkgconfig:$(AGENT_PREFIX)/share/pkgconfig:$(HOST_PC_PATH) pkg-config
AGENT_LIBS = wlroots-0.20 xkbcommon wayland-server
AGENT_CFLAGS = $(filter-out -I$(B) $(shell pkg-config --cflags $(AGENT_LIBS) 2>/dev/null),$(CFLAGS)) \
	-I$(A)/obj $(shell $(AGENT_PKG) --static --cflags $(AGENT_LIBS))
AGENT_LDLIBS = -lbus -lcompat $(shell $(AGENT_PKG) --static --libs $(AGENT_LIBS)) -lm -lrt -pthread
AGENT_ARCHIVES = $(addprefix $(AGENT_PREFIX)/lib/, libwlroots-0.20.a libwayland-server.a libwayland-client.a libpixman-1.a libxkbcommon.a libdrm.a)
AGENT_OBJS = $(A)/obj/main.o $(A)/obj/guest.o \
	$(addprefix $(A)/obj/, $(notdir $(GUEST_SRCS:.c=.o))) \
	$(addprefix $(A)/obj/, $(notdir $(CLIP_SRCS:.c=.o)))
AGENT_PROTO_HDR = $(A)/obj/wlr-layer-shell-unstable-v1-protocol.h
AGENT_SCANNER = $(AGENT_PREFIX)/bin/wayland-scanner

static: $(A)/scrotwmd.full

$(A)/scrotwmd.full: $(AGENT_OBJS) $(AGENT_ARCHIVES) $(BUILDDIR)/lib/libbus/libbus.a $(BUILDDIR)/lib/libcompat/libcompat.a
	$(CC) -static -L$(BUILDDIR)/lib/libbus -L$(BUILDDIR)/lib/libcompat -Wl,--gc-sections -o $@ $(AGENT_OBJS) $(AGENT_LDLIBS)

$(AGENT_OBJS): Makefile

$(AGENT_PROTO_HDR): ../swm-wl/wlr-layer-shell-unstable-v1.xml | $(A)/obj
	$(AGENT_SCANNER) server-header $< $@.tmp && mv $@.tmp $@

$(A)/obj/%.o: %.c $(AGENT_PROTO_HDR) | $(A)/obj
	$(CC) $(AGENT_CFLAGS) -MMD -MP -c -o $@ $<

$(A)/obj/%.o: ../swm-wl/%.c | $(A)/obj
	$(CC) $(AGENT_CFLAGS) -MMD -MP -c -o $@ $<

$(A)/obj/%.o: ../../kernel/%.c | $(A)/obj
	$(CC) $(AGENT_CFLAGS) -MMD -MP -c -o $@ $<

$(A)/obj/%.o: ../../lib/libsession/%.c | $(A)/obj
	$(CC) $(AGENT_CFLAGS) -MMD -MP -c -o $@ $<

-include $(AGENT_OBJS:.o=.d)

$(A)/obj:
	mkdir -p $@

# The agent's own objects and binaries go; the prefix, the sources
# and the pinned tarballs under build/agent are mk/agent.mk's, rebuilt
# only when a pin changes, and stay.
clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(PROTO_HDR) $(PROTO_HDR).tmp $(PROG)
	rm -rf $(A)/obj $(A)/scrotwmd $(A)/scrotwmd.full $(A)/scrotwmd.debug

.PHONY: all clean static

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
