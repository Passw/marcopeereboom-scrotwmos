CC ?=		cc
CFLAGS +=	-Wall -Wextra -Werror
CFLAGS +=	-Wshadow -Wstrict-prototypes -Wmissing-prototypes
CFLAGS +=	-Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
CFLAGS +=	-Wno-unused-parameter
CFLAGS +=	-ffunction-sections -fdata-sections
CFLAGS +=	-g -fno-omit-frame-pointer
CFLAGS +=	-I../..
# asprintf(3) behind ALLOCSTR in swm_internal.h; see lib/libswm/Makefile.
CFLAGS +=	-D_GNU_SOURCE
# The release: release/VERSION, the one place it is set.
CFLAGS +=	-DSWM_VERSION=\"$(shell cat ../../release/VERSION)\"

BUILDDIR ?=	../../build
B =		$(BUILDDIR)/bin/swm-web
LDFLAGS +=	-L$(BUILDDIR)/lib/libswm -L$(BUILDDIR)/lib/libcompat -Wl,--gc-sections
LDLIBS +=	-lswm -lcompat -lwebsockets -lutil

PROG =		$(B)/swm-web

SRCS =		main.c \
		web_term.c \
		stubs.c

OBJS =		$(addprefix $(B)/, $(SRCS:.c=.o))

# xterm.js vendor files
XTERM_VER =	5.5.0
FIT_VER =	0.10.0
VENDOR =	www/vendor

all: $(PROG) www-sync

$(PROG): $(OBJS) $(BUILDDIR)/lib/libswm/libswm.a
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

# swm-web serves dirname(argv[0])/www; keep a copy beside the binary.
www-sync: | $(B)
	cp -R www $(B)/

DEPS =		$(OBJS:.o=.d)

$(B)/%.o: %.c ../../release/VERSION | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(DEPS)

$(B):
	mkdir -p $@

deps: $(VENDOR)
	curl -sL -o $(VENDOR)/xterm.js \
		"https://cdn.jsdelivr.net/npm/@xterm/xterm@$(XTERM_VER)/lib/xterm.min.js"
	curl -sL -o $(VENDOR)/xterm.css \
		"https://cdn.jsdelivr.net/npm/@xterm/xterm@$(XTERM_VER)/css/xterm.css"
	curl -sL -o $(VENDOR)/xterm-addon-fit.js \
		"https://cdn.jsdelivr.net/npm/@xterm/addon-fit@$(FIT_VER)/lib/addon-fit.min.js"
	@echo "xterm.js $(XTERM_VER) downloaded to $(VENDOR)/"

$(VENDOR):
	mkdir -p $(VENDOR)

clean:
	rm -f $(OBJS) $(DEPS) $(PROG)
	rm -rf $(B)/www

.PHONY: all clean deps www-sync

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
