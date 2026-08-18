CC ?=		cc
BUILDVERSION :=	$(shell cd .. && git rev-parse HEAD 2>/dev/null)
CFLAGS +=	-Wall -Wextra -Werror -DHAVE_XCB_UTIL -DHAVE_XFT
CFLAGS +=	-Wshadow -Wstrict-prototypes -Wmissing-prototypes
CFLAGS +=	-Wold-style-definition -Wformat=2 -Wundef -Wwrite-strings
CFLAGS +=	-Wno-unused-parameter
CFLAGS +=	-ffunction-sections -fdata-sections
ifneq ("$(BUILDVERSION)", "")
CFLAGS +=	-DSWM_BUILDSTR=\"$(BUILDVERSION)\"
endif
CFLAGS +=	-I..
CFLAGS +=	$(shell pkg-config --cflags xcb xcb-icccm xcb-randr xcb-keysyms \
		    xcb-event xcb-xtest x11 x11-xcb xcursor xft fontconfig)
LDFLAGS +=	-L../libswm -Wl,--gc-sections
LDLIBS +=	-lswm
LDLIBS +=	$(shell pkg-config --libs xcb xcb-icccm xcb-randr xcb-keysyms \
		    xcb-event xcb-xtest x11 x11-xcb xcursor xft fontconfig)

PROG =		swm-x11

SRCS =		main.c \
		x11_action.c \
		x11_bar.c \
		x11_conf.c \
		x11_ewmh.c \
		x11_hid.c \
		x11_manage.c \
		x11_randr.c \
		x11_stacking.c

OBJS =		$(SRCS:.c=.o)

all: $(PROG)

$(PROG): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

.c.o:
	$(CC) $(CFLAGS) -c $<

clean:
	rm -f $(OBJS) $(PROG)

.PHONY: all clean
