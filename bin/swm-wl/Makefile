SCANNER	= wayland-scanner
BUILDVERSION :=	$(shell cd ../.. && git rev-parse HEAD 2>/dev/null)
CFLAGS	= -Wall -Wextra -Werror -I../.. \
	  -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
	  -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings \
	  -Wno-unused-parameter \
	  -ffunction-sections -fdata-sections \
	  -g -fno-omit-frame-pointer \
	  -D_GNU_SOURCE -DWLR_USE_UNSTABLE \
	  $(shell pkg-config --cflags wlroots-0.20 xkbcommon wayland-server freetype2 fontconfig gbm libdrm libinput)
ifneq ("$(BUILDVERSION)", "")
CFLAGS +=	-DSWM_BUILDSTR=\"$(BUILDVERSION)\"
endif

BUILDDIR ?=	../../build
B =		$(BUILDDIR)/bin/swm-wl
CFLAGS +=	-I$(B)
LDFLAGS	=	-L$(BUILDDIR)/lib/libswm -L$(BUILDDIR)/lib/libbus -L$(BUILDDIR)/lib/libsession -L$(BUILDDIR)/lib/libcompat -Wl,--gc-sections
LIBS	=	-lswm -lbus -lsession -lcompat $(shell pkg-config --libs wlroots-0.20 xkbcommon wayland-server pixman-1 freetype2 fontconfig gbm libdrm libinput) -lxcb -lm

SRCS	= main.c stubs.c wl_bar.c wl_layer.c wl_lock.c wl_session.c wl_xwayland.c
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

$(BIN): $(OBJS) $(BUILDDIR)/lib/libswm/libswm.a $(BUILDDIR)/lib/libbus/libbus.a $(BUILDDIR)/lib/libsession/libsession.a
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)

$(OBJS): $(PROTO_HDR)

DEPS	= $(OBJS:.o=.d)

$(B)/%.o: %.c | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(DEPS)

$(B):
	mkdir -p $@

clean:
	rm -f $(OBJS) $(DEPS) $(BIN) $(PROTO_HDR) $(B)/*.tmp

.PHONY: all clean
