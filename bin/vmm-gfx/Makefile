# vmm-gfx -- one VM's GPU commands on the display GPU (doc/design-vmm-gfx.md)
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
#
# Static only: linked in the musl root against the dom0 prefix that
# mk/agent.mk builds (virglrenderer, libepoxy, libdrm; anv for the gfx
# VM's build alone); the top Makefile's musl-dom0 makes it, beside swm-wl
# and swm-vmm.

include ../../mk/jobs.mk
CC ?=		cc
LD ?=		ld
OBJCOPY ?=	objcopy
NM ?=		nm

# Absolute: a part's members are taken out after a cd.
BUILDDIR ?=	../../build
override BUILDDIR := $(abspath $(BUILDDIR))
B =		$(BUILDDIR)/bin/vmm-gfx
# The prefix is DOM0's, the root's, every tree's (the top Makefile
# passes DOM0).  Its stamp, written last by each build of it, is a
# prerequisite of each object and part: not the times of the prefix's
# headers and archives, which meson's install keeps from the build,
# older than a vmm-gfx made before the install.
DOM0 ?=		$(BUILDDIR)/dom0
DOM0_PREFIX =	$(DOM0)/prefix
PREFIX_DONE =	$(DOM0)/.prefix-done
L =		$(DOM0_PREFIX)/lib
# The Vulkan headers of the Mesa that anv is built from: the probe (gfx.c)
# calls anv through them.  Mesa installs none.
MESA_VER :=	$(shell awk '$$1 == "mesa" { print $$2 }' ../swm-wl/upstream)
MESA_INC =	$(DOM0)/src/mesa-$(MESA_VER)/include
HOST_PC_PATH =	$(shell pkg-config --variable=pc_path pkg-config 2>/dev/null)
DOM0_PKG =	PKG_CONFIG_PATH= PKG_CONFIG_LIBDIR=$(L)/pkgconfig:$(DOM0_PREFIX)/share/pkgconfig:$(HOST_PC_PATH) pkg-config

CFLAGS =	-Wall -Wextra -Werror -I../.. -Wshadow -Wstrict-prototypes \
		-Wmissing-prototypes -Wold-style-definition -Wformat=2 -Wundef \
		-Wwrite-strings -ffunction-sections -fdata-sections -fPIE \
		-g -fno-omit-frame-pointer -D_GNU_SOURCE \
		$(shell $(DOM0_PKG) --cflags virglrenderer) -I$(MESA_INC)

SRCS =		vmm-gfx.c gfx.c gfx_node.c seccomp_gfx.c
OBJS =		$(addprefix $(B)/, $(SRCS:.c=.o))
# The seccomp builder, the socket check and the descriptor pass, from
# lib/libsession, as the VMM compiles them: vmm-gfx links no archive of
# the tree's.
OBJS +=		$(B)/seccomp.o $(B)/net_switch.o $(B)/net_rec.o

# The seccomp census build (seccomp_gfx.c): make VMM_GFX_CENSUS=1.  A
# stamp whose name holds the flag makes a flip rebuild the list's object,
# so a census binary never ships as the enforcing one.
ifdef VMM_GFX_CENSUS
CFLAGS +=	-DSWM_GFX_CENSUS
endif
CENSUS_STAMP =	$(B)/.census.$(if $(VMM_GFX_CENSUS),on,off)
BIN =		$(B)/vmm-gfx

# Each library linked whole into one object that keeps global only what
# its own build marks visible: virglrenderer's API and vkr's
# (virglrenderer.patch), anv's vk_icd* entry points.  Their shared builds
# hide the rest the same way.  Static, unhidden, the gfx VM's two would
# meet: each carries its own copy of Mesa's util code under the same
# names (_mesa_hash_table_create and a hundred more), and one library's
# calls would bind to the other's copy, of another version.  The final
# link's section gc then drops what nothing calls.  dom0's vmm-gfx is
# native context alone: virglrenderer, no anv.
PARTS =		$(B)/virglrenderer.o

# The link, stated, in order: the two parts, then the archives they call
# (vrend's libepoxy, both's libdrm, and libudev-zero for the display
# code, VK_KHR_display, which Mesa builds with every Vulkan driver), then
# the C++ runtime Intel's compiler needs, and libc.  Mesa's threads take
# the default stack, musl's small one unless the binary names its own,
# as swm-wl does.
GFX_THREAD_STACK = 2097152
GFX_ARCHIVES =	$(L)/libepoxy.a $(L)/libdrm.a $(L)/libudev.a
GFX_LIBS =	$(GFX_ARCHIVES) -lstdc++ -lm -lpthread \
		-Wl,-z,stack-size=$(GFX_THREAD_STACK)
GFX_LDLIBS =	$(PARTS) $(GFX_LIBS)

# The calls dom0's vmm-gfx makes: the link fails if one is missing, and
# section gc keeps each one and what it reaches.
GFX_API =	virgl_renderer_init virgl_renderer_context_create_with_flags \
		virgl_renderer_submit_cmd virgl_renderer_resource_create_blob \
		virgl_renderer_resource_export_blob \
		virgl_renderer_resource_get_map_info \
		virgl_renderer_resource_unref virgl_renderer_get_cap_set \
		virgl_renderer_fill_caps virgl_renderer_context_create_fence \
		virgl_renderer_ctx_attach_resource \
		virgl_renderer_ctx_detach_resource \
		virgl_set_log_callback virgl_renderer_context_destroy
GFX_LDFLAGS =	-static-pie -Wl,--gc-sections \
		$(foreach s,$(GFX_API),-Wl,--require-defined=$(s))
# The gfx VM's: vkr's calls and anv's entry point.
GFXVM_API =	vkr_get_capset vkr_renderer_init \
		vkr_renderer_create_context vkr_renderer_submit_cmd \
		vkr_renderer_destroy_context vkr_renderer_submit_fence \
		vkr_renderer_create_resource vkr_renderer_import_resource \
		vkr_renderer_destroy_resource vk_icdGetInstanceProcAddr
GFXVM_LDFLAGS =	-static-pie -Wl,--gc-sections \
		$(foreach s,$(GFXVM_API),-Wl,--require-defined=$(s))

all: static
static: $(BIN)

# The gfx VM's vmm-gfx (doc/design-gfx-vm.md, decisions 38 and 47): the
# same sources built with GFXVM -- its probe of its slot's virtio-gpu
# node, its Venus list, no frame channel, no native context -- against
# mk/agent.mk's gfx VM virglrenderer, Venus alone, and dom0's anv part.
# It goes into the gfx VM's image (the top Makefile's MUSL_GFXVM).
GB =		$(B)/gfxvm
GVIRGL =	$(DOM0)/gfxvm-virgl/build/src/libvirglrenderer.a
GOBJS =		$(addprefix $(GB)/, $(SRCS:.c=.o)) $(B)/seccomp.o \
		$(B)/net_switch.o $(B)/net_rec.o
GPARTS =	$(GB)/virglrenderer.o $(B)/anv.o
GBIN =		$(GB)/vmm-gfx
gfxvm: $(GBIN)

# test_vgfx_hw (regress/), static beside vmm-gfx with the same
# virglrenderer and anv, for the GPU's own tests (the top Makefile's
# check-gfx): it runs anv itself under Venus's list.  It finds the GPU
# and makes vmm-gfx's root with gfx_hw.c, as fuzz_vgfx_race does.
TEST =		$(B)/test_vgfx_hw
test: $(TEST)

$(B)/%.o: ../../regress/%.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

TEST_OBJS =	$(B)/test_vgfx_hw.o $(B)/gfx_hw.o $(B)/gfx_node.o \
		$(B)/seccomp_gfx.o $(B)/seccomp.o $(B)/sysfs.o $(B)/beneath.o
$(TEST): $(TEST_OBJS) $(PARTS) $(GFX_ARCHIVES) | $(B)
	$(CC) -static-pie -Wl,--gc-sections -o $@ $(TEST_OBJS) \
	    $(PARTS) $(GFX_ARCHIVES) -lstdc++ \
	    -lm -lpthread -Wl,-z,stack-size=$(GFX_THREAD_STACK)

# fuzz_vgfx_race (regress/), the whole server under libFuzzer, ASan and
# UBSan on the real render node (doc/design-vmm-gfx.md, "The fuzzers"):
# gfx.c and gfx_node.c built again with clang's sanitizers, virglrenderer
# as mk/agent.mk's fuzz-virgl built it again under them, a part as
# vmm-gfx's is, and anv's part as vmm-gfx links it.  Once with
# virglrenderer as vmm-gfx has it, and once for each fix fuzz-virgl
# undoes (FUZZ_UNDO: 9368c896's unmap, the patch's object removal),
# fuzz_vgfx_race_<fix>, to prove the harness finds what it fixed.
# mmap and munmap wrapped at the link: the harness sees each unmap of
# shared memory.  Linked dynamic, as the sanitizers need, against the
# root's own libc: the top Makefile's check-gfx-fuzz runs it with the
# root's loader (regress/gfx_fuzz.sh).
FUZZ_V =	$(DOM0)/fuzz
FB =		$(B)/fuzz
FUZZ_CC =	clang
FUZZ_SAN =	-fsanitize=address,undefined -fno-sanitize-recover=undefined
# VGFX_FUZZ: what the harness alone reaches (gfx_blob_dmabuf).  clang
# finds a sign compare inside musl's CMSG_NXTHDR (gfx_import's loop),
# which gcc, the shipped build's compiler, does not.
FUZZ_CFLAGS =	$(CFLAGS) -O1 $(FUZZ_SAN) -fsanitize=fuzzer-no-link -DVGFX_FUZZ \
		-Wno-sign-compare
FUZZ_OBJS =	$(FB)/gfx.o $(FB)/gfx_node.o $(FB)/sysfs.o $(FB)/beneath.o \
		$(FB)/net_rec.o \
		$(FB)/gfx_hw.o \
		$(FB)/fuzz_vgfx_race.o
FUZZ_LDLIBS =	$(B)/anv.o $(GFX_ARCHIVES) -lstdc++ -lm -lpthread \
		-Wl,--wrap=mmap -Wl,--wrap=munmap
FUZZ_UNDO =	unmap dupid
FUZZ =		$(B)/fuzz_vgfx_race $(FUZZ_UNDO:%=$(B)/fuzz_vgfx_race_%)
fuzz: $(FUZZ)

$(FB):
	mkdir -p $@

$(FB)/%.o: %.c Makefile | $(FB)
	$(FUZZ_CC) $(FUZZ_CFLAGS) -MMD -MP -c -o $@ $<

$(FB)/sysfs.o: ../../lib/libsession/sysfs.c Makefile | $(FB)
	$(FUZZ_CC) $(filter-out -D_GNU_SOURCE,$(FUZZ_CFLAGS)) -MMD -MP -c \
	    -o $@ $<

$(FB)/beneath.o: ../../lib/libsession/beneath.c Makefile | $(FB)
	$(FUZZ_CC) $(filter-out -D_GNU_SOURCE,$(FUZZ_CFLAGS)) -MMD -MP -c \
	    -o $@ $<

$(FB)/net_rec.o: ../../lib/libsession/net_rec.c Makefile | $(FB)
	$(FUZZ_CC) $(filter-out -D_GNU_SOURCE,$(FUZZ_CFLAGS)) -MMD -MP -c \
	    -o $@ $<

$(FB)/%.o: ../../regress/%.c Makefile | $(FB)
	$(FUZZ_CC) $(FUZZ_CFLAGS) -MMD -MP -c -o $@ $<

$(B)/virgl-%.o: $(FUZZ_V)/%/src/libvirglrenderer.a Makefile \
    ../../mk/part.mk | $(B)
	$(PART)

$(B)/fuzz_vgfx_race: $(FUZZ_OBJS) $(B)/virgl-asan.o $(B)/anv.o \
    $(GFX_ARCHIVES)
	@$(call PARTS_CHECK,$(B)/virgl-asan.o $(B)/anv.o)
	$(FUZZ_CC) -fsanitize=fuzzer $(FUZZ_SAN) -o $@ $(FUZZ_OBJS) \
	    $(B)/virgl-asan.o $(FUZZ_LDLIBS)

$(FUZZ_UNDO:%=$(B)/fuzz_vgfx_race_%): $(B)/fuzz_vgfx_race_%: \
    $(FUZZ_OBJS) $(B)/virgl-%.o $(B)/anv.o $(GFX_ARCHIVES)
	@$(call PARTS_CHECK,$(B)/virgl-$*.o $(B)/anv.o)
	$(FUZZ_CC) -fsanitize=fuzzer $(FUZZ_SAN) -o $@ $(FUZZ_OBJS) \
	    $(B)/virgl-$*.o $(FUZZ_LDLIBS)

# The gfx VM's (doc/design-gfx-vm.md): the same harness and
# server built with GFXVM, against fuzz-virgl's gfxvm, as the gfx VM's
# vmm-gfx is against GFXVM_V; run inside a gfx VM by regress/gfxvm_fuzz.c
# (the top Makefile's check-gfx-fuzz).  Linked as the others are, so the
# gfx VM's initramfs carries the root's loader and its libraries.
GFB =		$(FB)/gfxvm
GFUZZ_OBJS =	$(FUZZ_OBJS:$(FB)/%=$(GFB)/%)
GFUZZ =		$(B)/fuzz_vgfx_race_gfxvm
fuzz-gfxvm: $(GFUZZ)

$(GFB):
	mkdir -p $@

$(GFB)/%.o: %.c Makefile | $(GFB)
	$(FUZZ_CC) $(FUZZ_CFLAGS) -DGFXVM -MMD -MP -c -o $@ $<

$(GFB)/sysfs.o: ../../lib/libsession/sysfs.c Makefile | $(GFB)
	$(FUZZ_CC) $(filter-out -D_GNU_SOURCE,$(FUZZ_CFLAGS)) -MMD -MP -c \
	    -o $@ $<

$(GFB)/beneath.o: ../../lib/libsession/beneath.c Makefile | $(GFB)
	$(FUZZ_CC) $(filter-out -D_GNU_SOURCE,$(FUZZ_CFLAGS)) -MMD -MP -c \
	    -o $@ $<

$(GFB)/net_rec.o: ../../lib/libsession/net_rec.c Makefile | $(GFB)
	$(FUZZ_CC) $(filter-out -D_GNU_SOURCE,$(FUZZ_CFLAGS)) -MMD -MP -c \
	    -o $@ $<

$(GFB)/%.o: ../../regress/%.c Makefile | $(GFB)
	$(FUZZ_CC) $(FUZZ_CFLAGS) -DGFXVM -MMD -MP -c -o $@ $<

$(GFUZZ): $(GFUZZ_OBJS) $(B)/virgl-gfxvm.o $(B)/anv.o $(GFX_ARCHIVES)
	@$(call PARTS_CHECK,$(B)/virgl-gfxvm.o $(B)/anv.o)
	$(FUZZ_CC) -fsanitize=fuzzer $(FUZZ_SAN) -o $@ $(GFUZZ_OBJS) \
	    $(B)/virgl-gfxvm.o $(FUZZ_LDLIBS)

-include $(wildcard $(FB)/*.d) $(wildcard $(GFB)/*.d)

$(B):
	mkdir -p $@

$(B)/%.o: %.c Makefile | $(B)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(GB):
	mkdir -p $@

$(GB)/%.o: %.c Makefile | $(GB)
	$(CC) $(CFLAGS) -DGFXVM -MMD -MP -c -o $@ $<

-include $(wildcard $(GB)/*.d)

# Built as their own Makefile builds them, with no _GNU_SOURCE:
# net_switch.c defines its own.
$(B)/%.o: ../../lib/libsession/%.c Makefile | $(B)
	$(CC) $(filter-out -D_GNU_SOURCE,$(CFLAGS)) -MMD -MP -c -o $@ $<

$(CENSUS_STAMP): | $(B)
	rm -f $(B)/.census.on $(B)/.census.off
	touch $@
$(B)/seccomp_gfx.o $(GB)/seccomp_gfx.o: $(CENSUS_STAMP)
$(OBJS) $(GOBJS) $(TEST_OBJS) $(FUZZ_OBJS) $(GFUZZ_OBJS): $(PREFIX_DONE)

-include $(wildcard $(B)/*.d)

# A part: every member of the archive, linked into one object
# (mk/part.mk).
include ../../mk/part.mk

$(B)/virglrenderer.o: $(L)/libvirglrenderer.a $(PREFIX_DONE) Makefile \
    ../../mk/part.mk | $(B)
	$(PART)

$(B)/anv.o: $(L)/libvulkan_intel.a $(PREFIX_DONE) Makefile \
    ../../mk/part.mk | $(B)
	$(PART)

$(GB)/virglrenderer.o: $(GVIRGL) $(PREFIX_DONE) Makefile ../../mk/part.mk | \
    $(GB)
	$(PART)

# The parts kept apart.  A strong name defined twice in what the link
# takes, ld refuses itself ("multiple definition": nothing here passes
# -z muldefs).  What it does without a word is bind a name one part
# needs to the other part's definition: the meeting the parts are there
# to stop.  So no name either part needs is one the other defines.  A
# name is never both needed and defined in one object.  $(1), the parts;
# the check says what met, and fails the link.
PARTS_APART =	$(NM) -A -g $(1) | awk '$$(NF - 1) ~ /^[Uwv]$$/ { \
		    u[$$NF] = 1; next } { d[$$NF] = 1 } \
		    END { if (NR == 0) print "(nm read nothing)"; \
		    for (n in u) if (n in d) print n }'
PARTS_CHECK =	x=$$($(call PARTS_APART,$(1))); [ -z "$$x" ] || \
		    { echo "$(@F): a part needs what the other defines:" \
		    >&2; printf '%s\n' "$$x" | head >&2; exit 1; }

# Relinked when the prefix's archives change (a new pin), not only ours.
$(BIN): $(OBJS) $(PARTS) $(GFX_ARCHIVES) | $(B)
	@$(call PARTS_CHECK,$(PARTS))
	$(CC) $(GFX_LDFLAGS) -o $@ $(OBJS) $(GFX_LDLIBS) 2> $@.link || \
	    { cat $@.link >&2; exit 1; }
	@! grep -qi warning $@.link || { cat $@.link >&2; \
	    echo "vmm-gfx: the static link warns" >&2; exit 1; }

$(GBIN): $(GOBJS) $(GPARTS) $(GFX_ARCHIVES) | $(GB)
	@$(call PARTS_CHECK,$(GPARTS))
	$(CC) $(GFXVM_LDFLAGS) -o $@ $(GOBJS) $(GPARTS) $(GFX_LIBS) \
	    2> $@.link || \
	    { cat $@.link >&2; exit 1; }
	@! grep -qi warning $@.link || { cat $@.link >&2; \
	    echo "vmm-gfx (gfx VM): the static link warns" >&2; exit 1; }

clean:
	rm -rf $(B)

.PHONY: all clean fuzz fuzz-gfxvm gfxvm static test

# A recipe that fails leaves no target behind for the next make to trust.
.DELETE_ON_ERROR:
