SCANNER	= wayland-scanner
CFLAGS	= -Wall -Wextra -Werror -I.. -I. \
	  -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
	  -Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings \
	  -Wno-unused-parameter \
	  -ffunction-sections -fdata-sections \
	  -D_GNU_SOURCE -DWLR_USE_UNSTABLE \
	  $(shell pkg-config --cflags wlroots-0.20 xkbcommon wayland-server freetype2 fontconfig gbm libdrm libinput)
BUILDVERSION :=	$(shell cd .. && git rev-parse HEAD 2>/dev/null)
ifneq ("$(BUILDVERSION)", "")
CFLAGS +=	-DSWM_BUILDSTR=\"$(BUILDVERSION)\"
endif
LDFLAGS	= -L../libswm -Wl,--gc-sections
LIBS	= -lswm $(shell pkg-config --libs wlroots-0.20 xkbcommon wayland-server pixman-1 freetype2 fontconfig gbm libdrm libinput) -lxcb -lm

SRCS	= main.c stubs.c wl_bar.c wl_layer.c wl_lock.c wl_xwayland.c
OBJS	= $(SRCS:.c=.o)
BIN	= swm-wl

PROTO_HDR = wlr-layer-shell-unstable-v1-protocol.h \
	    wlr-output-power-management-unstable-v1-protocol.h

all: $(BIN)

wlr-layer-shell-unstable-v1-protocol.h: wlr-layer-shell-unstable-v1.xml
	$(SCANNER) server-header $< $@

wlr-output-power-management-unstable-v1-protocol.h: \
    wlr-output-power-management-unstable-v1.xml
	$(SCANNER) server-header $< $@

$(BIN): $(OBJS) ../libswm/libswm.a
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)

$(OBJS): $(PROTO_HDR)

.c.o:
	$(CC) $(CFLAGS) -c $<

clean:
	rm -f $(OBJS) $(BIN) $(PROTO_HDR)

.PHONY: all clean
