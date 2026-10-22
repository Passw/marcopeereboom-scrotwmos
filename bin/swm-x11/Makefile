include ../../mk/jobs.mk
CC ?=		cc
# The build's version (scripts/version.sh): VERSION on a release, else
# VERSION+g<commit>; a tag that disagrees with VERSION stops the build.
BUILDVERSION :=	$(shell ../../scripts/version.sh)
ifeq ("$(BUILDVERSION)", "")
$(error scripts/version.sh: no version)
endif
# The release, as F9 says it: release/VERSION, the one place it is set.
SWM_VERSION :=	$(shell cat ../../release/VERSION)
CFLAGS +=	-Wall -Wextra -Werror -DHAVE_XCB_UTIL -DHAVE_XFT
CFLAGS +=	-Wshadow -Wstrict-prototypes -Wmissing-prototypes
CFLAGS +=	-Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
CFLAGS +=	-Wno-unused-parameter
CFLAGS +=	-ffunction-sections -fdata-sections
CFLAGS +=	-g -fno-omit-frame-pointer
CFLAGS +=	-DSWM_VERSION=\"$(SWM_VERSION)\"
ifneq ("$(BUILDVERSION)", "")
CFLAGS +=	-DSWM_BUILDSTR=\"$(BUILDVERSION)\"
endif
CFLAGS +=	-I../..
# The preload spawn() puts in a program's LD_PRELOAD (lib/libswmhack).
CFLAGS +=	-DSWM_LIB=\"$(abspath $(BUILDDIR))/lib/libswmhack/libswmhack.so\"
# asprintf(3) behind ALLOCSTR from swm_internal.h; see lib/libswm/Makefile.
CFLAGS +=	-D_GNU_SOURCE
CFLAGS +=	$(shell pkg-config --cflags xcb xcb-icccm xcb-randr xcb-keysyms \
		    xcb-event xcb-xtest x11 x11-xcb xcursor xft fontconfig)

# Absolute, as the top Makefile passes it: a dependency file (-MMD)
# names its target as make names it, run from here or from the top.
BUILDDIR ?=	../../build
override BUILDDIR := $(abspath $(BUILDDIR))
B =		$(BUILDDIR)/bin/swm-x11
LDFLAGS +=	-L$(BUILDDIR)/lib/libswm -L$(BUILDDIR)/lib/libcompat -Wl,--gc-sections
LDLIBS +=	-lswm -lcompat
LDLIBS +=	$(shell pkg-config --libs xcb xcb-icccm xcb-randr xcb-keysyms \
		    xcb-event xcb-xtest x11 x11-xcb xcursor xft fontconfig)

PROG =		$(B)/swm-x11

SRCS =		main.c \
		x11_action.c \
		x11_bar.c \
		x11_conf.c \
		x11_ewmh.c \
		x11_hid.c \
		x11_manage.c \
		x11_randr.c \
		x11_stacking.c

OBJS =		$(addprefix $(B)/, $(SRCS:.c=.o))

all: $(PROG)

$(PROG): $(OBJS) $(BUILDDIR)/lib/libswm/libswm.a
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

DEPS =		$(OBJS:.o=.d)

$(B)/%.o: %.c ../../release/VERSION Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(DEPS)

# The commit is a flag, which make does not see change: a stamp, written
# only when it does, rebuilds main.o (SWM_BUILDSTR).
BUILD_STAMP = $(B)/.buildstr
$(BUILD_STAMP): buildstr-stamp | $(B)
	@printf '%s\n' '$(BUILDVERSION)' | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' '$(BUILDVERSION)' > $@
buildstr-stamp:
$(B)/main.o: $(BUILD_STAMP)

# SWM_LIB, the build's path, is a flag too: a tree moved rebuilds main.o.
LIB_STAMP = $(B)/.swmlib
$(LIB_STAMP): swmlib-stamp | $(B)
	@printf '%s\n' '$(abspath $(BUILDDIR))' | cmp -s - $@ 2>/dev/null || \
	    printf '%s\n' '$(abspath $(BUILDDIR))' > $@
swmlib-stamp:
$(B)/main.o: $(LIB_STAMP)

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(DEPS) $(PROG)

.PHONY: all clean buildstr-stamp swmlib-stamp

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
