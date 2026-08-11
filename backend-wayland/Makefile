CFLAGS	= -Wall -Wextra -Werror -I../libswm \
	  -D_GNU_SOURCE -DWLR_USE_UNSTABLE \
	  $(shell pkg-config --cflags wlroots-0.20 xkbcommon wayland-server freetype2 fontconfig)
LDFLAGS	= -L../libswm
LIBS	= -lswm $(shell pkg-config --libs wlroots-0.20 xkbcommon wayland-server freetype2 fontconfig) -lxcb -lm

SRCS	= main.c stubs.c wl_bar.c wl_xwayland.c
OBJS	= $(SRCS:.c=.o)
BIN	= swm-wl

all: $(BIN)

$(BIN): $(OBJS) ../libswm/libswm.a
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)

.c.o:
	$(CC) $(CFLAGS) -c $<

clean:
	rm -f $(OBJS) $(BIN)

.PHONY: all clean
