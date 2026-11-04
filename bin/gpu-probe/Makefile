# gpu-probe: the compute proof of a VM with a whole NVIDIA GPU
# (doc/design-gpu-compute.md, decision 4), built dynamic for glibc in the
# glibc root as the archive's compositor is, and carried beside it in the
# gpu-fw archive.  It opens the root's libcuda at run time: no library of
# NVIDIA's is linked here.
include ../../mk/cc.mk

B = $(BUILDDIR)/bin/gpu-probe
CFLAGS += $(TREE_CFLAGS)
CFLAGS += -MMD -MP
LDFLAGS += -Wl,--gc-sections

SRCS = gpu-probe.c
OBJS = $(addprefix $(B)/, $(SRCS:.c=.o))
PROG = $(B)/gpu-probe

all: $(PROG)

$(B):
	mkdir -p $(B)

cmd_cc = $(CC) $(CFLAGS) -c -o $@ $<
$(B)/%.o: %.c FORCE | $(B)
	$(call if_changed,cc)

cmd_ld = $(CC) $(LDFLAGS) -o $@ $(OBJS) -ldl
$(PROG): $(OBJS) FORCE
	$(call if_changed,ld)

-include $(wildcard $(B)/*.d)

clean:
	rm -rf $(B)

.PHONY: all clean
