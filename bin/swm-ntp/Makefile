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

# swm-ntp -- OpenBSD's ntpd in the net VM; static, for its initramfs

include ../../mk/cc.mk

B = $(BUILDDIR)/bin/swm-ntp

# Ours: the project's warnings.  ntpd.h is read by ours too, so the shim
# is forced into every file.
CFLAGS += $(TREE_CFLAGS)
CFLAGS += -D_GNU_SOURCE -Icompat -IVENDOR -include compat/compat.h
CFLAGS += -MMD -MP

# The vendored files, byte-identical to upstream (VENDOR/CREDITS), are
# compiled as they are -- upstream's warnings, not ours -- with the shim
# forced in.  ntpd.c's main is ntpd_main: swm_ntp.c's main calls it.
VCFLAGS = -w $(TREE_BASE) -D_GNU_SOURCE -Icompat -IVENDOR \
	-include compat/compat.h
VENDOR = ntpd ntp client ntp_msg util ntp_dns log config imsg imsg-buffer
OURS = main swm_ntp compat pledge
VCFLAGS += -MMD -MP

# The calls that are ours (compat.c, swm_ntp.c), by --wrap.
WRAP = -Wl,--wrap=getpwnam,--wrap=getservbyname,--wrap=endservent \
	-Wl,--wrap=settimeofday,--wrap=imsg_compose
LDFLAGS += -static -Wl,--gc-sections -L$(BUILDDIR)/lib/libsession \
	-L$(BUILDDIR)/lib/libcompat
LDLIBS += -lsession -lcompat -lm

OBJS = $(addprefix $(B)/v_, $(addsuffix .o, $(VENDOR))) \
	$(addprefix $(B)/, $(addsuffix .o, $(OURS)))
HDRS = swm_ntp.h compat/compat.h $(wildcard VENDOR/*.h)

PROG = $(B)/swm-ntp

all: $(PROG)

$(B):
	mkdir -p $(B)

cmd_cc_vendor = $(CC) $(VCFLAGS) -c -o $@ $<
$(B)/v_ntpd.o: cmd_cc_vendor = $(CC) $(VCFLAGS) -Dmain=ntpd_main -c -o $@ \
	VENDOR/ntpd.c
$(B)/v_%.o: VENDOR/%.c $(HDRS) FORCE | $(B)
	$(call if_changed,cc_vendor)

cmd_cc = $(CC) $(CFLAGS) -c -o $@ $<
$(B)/%.o: %.c $(HDRS) FORCE | $(B)
	$(call if_changed,cc)

cmd_ld = $(CC) $(LDFLAGS) $(WRAP) -o $@ $(OBJS) $(LDLIBS)
$(PROG): $(OBJS) $(BUILDDIR)/lib/libsession/libsession.a $(BUILDDIR)/lib/libcompat/libcompat.a FORCE
	$(call if_changed,ld)

clean:
	rm -rf $(B)

.PHONY: all clean

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:

# Each object's headers, as the compiler saw them (-MMD).
-include $(wildcard $(B)/*.d)
