include ../../mk/jobs.mk
SCANNER	= wayland-scanner
# The build's version (scripts/version.sh): VERSION on a release, else
# VERSION+g<commit>; a tag that disagrees with VERSION stops the build.
BUILDVERSION :=	$(shell ../../scripts/version.sh)
ifeq ("$(BUILDVERSION)", "")
$(error scripts/version.sh: no version)
endif
BUILDDATE :=	$(shell ../../scripts/version.sh -d)
# The release, as F9 says it: release/VERSION, the one place it is set.
SWM_VERSION :=	$(shell cat ../../release/VERSION)
CFLAGS	= -Wall -Wextra -Werror -I../.. \
	  -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
	  -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings \
	  -Wno-unused-parameter \
	  -ffunction-sections -fdata-sections \
	  -g -fno-omit-frame-pointer \
	  -D_GNU_SOURCE -DWLR_USE_UNSTABLE \
	  $(shell pkg-config --cflags wlroots-0.20 xkbcommon wayland-server freetype2 fontconfig gbm libdrm libinput)
CFLAGS +=	-DSWM_VERSION=\"$(SWM_VERSION)\"
# The host's root as a container's (--rootfsislash-is-ok-with-me): this
# build's, a dev and test one; the dom0's (DOM0_CFLAGS) has no such flag.
CFLAGS +=	-DSWM_HOST_ROOTFS
ifneq ("$(BUILDVERSION)", "")
CFLAGS +=	-DSWM_BUILDSTR=\"$(BUILDVERSION)\"
endif
CFLAGS +=	-DSWM_BUILDDATE=\"$(BUILDDATE)\"

# Absolute, as the top Makefile passes it: a dependency file (-MMD)
# names its target as make names it, run from here or from the top.
BUILDDIR ?=	../../build
override BUILDDIR := $(abspath $(BUILDDIR))
B =		$(BUILDDIR)/bin/swm-wl
CFLAGS +=	-I$(B)
LDFLAGS	=	-L$(BUILDDIR)/lib/libswm -L$(BUILDDIR)/lib/libbus -L$(BUILDDIR)/lib/libsession -L$(BUILDDIR)/lib/libkeys -L$(BUILDDIR)/lib/libcompat -Wl,--gc-sections
LIBS	=	-lswm -lbus -lsession -lkeys -lcompat $(shell pkg-config --libs wlroots-0.20 xkbcommon wayland-server pixman-1 freetype2 fontconfig gbm libdrm libinput) -lxcb -lm

SRCS	= main.c stubs.c keysym.c guru_set.c dom0_prio.c wl_bar.c wl_clip.c wl_cursor.c wl_dmabuf.c wl_fbuf.c wl_fchan.c wl_guru.c wl_import.c wl_layer.c wl_log.c wl_lock.c wl_panel.c wl_scene.c wl_screen.c wl_session.c wl_xwayland.c
OBJS	= $(addprefix $(B)/, $(SRCS:.c=.o))
BIN	= $(B)/swm-wl

PROTO_HDR = $(B)/wlr-layer-shell-unstable-v1-protocol.h \
	    $(B)/wlr-output-power-management-unstable-v1-protocol.h

all: $(BIN)

$(B)/wlr-layer-shell-unstable-v1-protocol.h: wlr-layer-shell-unstable-v1.xml | $(B)
	$(SCANNER) server-header $< $@.tmp && mv $@.tmp $@

$(B)/wlr-output-power-management-unstable-v1-protocol.h: \
    wlr-output-power-management-unstable-v1.xml | $(B)
	$(SCANNER) server-header $< $@.tmp && mv $@.tmp $@

$(BIN): $(OBJS) $(BUILDDIR)/lib/libswm/libswm.a $(BUILDDIR)/lib/libbus/libbus.a $(BUILDDIR)/lib/libsession/libsession.a $(BUILDDIR)/lib/libkeys/libkeys.a
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)

$(OBJS): $(PROTO_HDR)

DEPS	= $(OBJS:.o=.d)

$(B)/%.o: %.c ../../release/VERSION Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(DEPS)

# The version, the date and TEST_CRASH are flags, which make does not see
# change: a stamp, written only when they do, rebuilds main.o and
# wl_panel.o.
BUILD_STAMP = $(B)/.buildstr
$(BUILD_STAMP): buildstr-stamp | $(B)
	@printf '%s %s %s\n' '$(BUILDVERSION)' '$(BUILDDATE)' \
	    '$(TEST_CRASH)' | cmp -s - $@ 2>/dev/null || \
	    printf '%s %s %s\n' '$(BUILDVERSION)' '$(BUILDDATE)' \
	    '$(TEST_CRASH)' > $@
buildstr-stamp:
$(B)/main.o $(B)/wl_panel.o: $(BUILD_STAMP)

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(DEPS) $(BIN) $(PROTO_HDR) $(B)/*.tmp
	rm -rf $(D)

# --- the dom0 compositor: static, minimal wlroots --------------------------
# mk/agent.mk FLAVOR=dom0 builds the static stack (drm+
# libinput backends, the pixman and GLES2 renderers, GBM on a static Mesa
# with iris alone and no LLVM, no vulkan/xwayland, libseat client-only)
# into DOM0_PREFIX.  This target links swm-wl against
# those archives with the XWayland stub (wl_xwayland_stub.c) and no
# fontconfig/xcb -- the dom0 has no gbm probe (it refuses linux-dmabuf), wl_bar.c is
# freetype-only, and main.c/wl.h are X11-free.  Fully static: libudev is
# libudev-zero (static, daemonless, built into the prefix by mk/agent.mk), so
# libinput/wlroots link libudev.a and the -static-pie link below leaves NO
# interpreter and NO DT_NEEDED -- one binary, the initramfs-as-OS TCB --
# and is loaded at a random address, as Mesa makes it nine times larger.
# The prefix is DOM0's, the root's, every tree's (the top Makefile
# passes DOM0).  Its stamp, written last by each build of it, is a
# prerequisite of each object and of the link: not the times of the
# prefix's headers and archives, which meson's install keeps from the
# build, older than a swm-wl made before the install.
DOM0 ?=		$(BUILDDIR)/dom0
DOM0_PREFIX =	$(DOM0)/prefix
PREFIX_DONE =	$(DOM0)/.prefix-done
D =		$(BUILDDIR)/bin/swm-wl/dom0
HOST_PC_PATH =	$(shell pkg-config --variable=pc_path pkg-config 2>/dev/null)
DOM0_PKG =	PKG_CONFIG_PATH= PKG_CONFIG_LIBDIR=$(DOM0_PREFIX)/lib/pkgconfig:$(DOM0_PREFIX)/share/pkgconfig:$(HOST_PC_PATH) pkg-config
DOM0_LIBS =	wlroots-0.20 xkbcommon wayland-server pixman-1 freetype2 libdrm libinput
DOM0_CFLAGS =	-Wall -Wextra -Werror -I../.. -Wshadow -Wstrict-prototypes \
		-Wmissing-prototypes -Wold-style-definition -Wformat=2 -Wundef \
		-Wwrite-strings -Wno-unused-parameter -ffunction-sections \
		-fdata-sections -g -fno-omit-frame-pointer -D_GNU_SOURCE \
		-DWLR_USE_UNSTABLE -DSWM_DOM0 -I$(B) \
		$(shell $(DOM0_PKG) --cflags $(DOM0_LIBS))
DOM0_CFLAGS +=	-DSWM_VERSION=\"$(SWM_VERSION)\"
ifneq ("$(BUILDVERSION)", "")
DOM0_CFLAGS +=	-DSWM_BUILDSTR=\"$(BUILDVERSION)\"
endif
DOM0_CFLAGS +=	-DSWM_BUILDDATE=\"$(BUILDDATE)\"
# A TEST release's swm-wl (the top Makefile's DOM0_TEST): its crash key.
TEST_CRASH ?=	0
ifeq ($(TEST_CRASH),1)
DOM0_CFLAGS +=	-DSWM_TEST_CRASH
endif
DOM0_SRCS =	main.c stubs.c keysym.c guru_set.c dom0_prio.c dom0_record.c \
		wl_bar.c wl_clip.c wl_cursor.c wl_dmabuf.c wl_guru.c wl_fbuf.c \
		wl_fchan.c \
		wl_import.c wl_layer.c wl_scene.c wl_screen.c \
		wl_log.c wl_lock.c wl_panel.c wl_session.c wl_xwayland_stub.c
DOM0_OBJS =	$(addprefix $(D)/, $(DOM0_SRCS:.c=.o))
# Mesa is static too (mk/agent.mk, mesa.patch), pulled in by wlroots'
# private requires in link order; Intel's compiler is C++.  Mesa's threads
# take the default stack, musl's small one unless the binary names its
# own (PT_GNU_STACK's size).
DOM0_THREAD_STACK = 2097152
DOM0_LDLIBS =	-lswm -lbus -lsession -lkeys -lcompat \
		$(shell $(DOM0_PKG) --static --libs $(DOM0_LIBS)) \
		-lstdc++ -lm -Wl,-z,stack-size=$(DOM0_THREAD_STACK)

static: $(D)/swm-wl

$(D):
	mkdir -p $@

# Reuse the dynamic build's generated protocol headers (-I$(B)).
$(DOM0_OBJS): $(PROTO_HDR) $(PREFIX_DONE)
# The stamp above, here: D is set only now.
$(D)/main.o $(D)/wl_panel.o: $(BUILD_STAMP)

$(D)/%.o: %.c $(PROTO_HDR) ../../release/VERSION Makefile | $(D)
	$(CC) $(DOM0_CFLAGS) -MMD -MP -c -o $@ $<

-include $(wildcard $(D)/*.d)

# Relinked when the prefix is built again (a new pin), not only ours.
$(D)/swm-wl: $(DOM0_OBJS) $(BUILDDIR)/lib/libswm/libswm.a \
    $(BUILDDIR)/lib/libbus/libbus.a $(BUILDDIR)/lib/libsession/libsession.a \
    $(BUILDDIR)/lib/libkeys/libkeys.a $(BUILDDIR)/lib/libcompat/libcompat.a \
    $(PREFIX_DONE) | $(D)
	$(CC) $(LDFLAGS) -static-pie -o $@ $(DOM0_OBJS) $(DOM0_LDLIBS) \
	    2> $@.link || { cat $@.link >&2; exit 1; }
	@! grep -qi warning $@.link || { cat $@.link >&2; rm -f $@; \
	    echo "swm-wl: the static link warns (Mesa is in it)" >&2; exit 1; }

.PHONY: all clean buildstr-stamp static

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
