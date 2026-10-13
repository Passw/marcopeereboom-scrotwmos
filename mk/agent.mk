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
# mk/agent.mk -- the static wlroots stacks, and the guest agent on one.
#
#     make -f mk/agent.mk [FLAVOR=agent|dom0] [BUILDDIR=...]
#
# Nothing packages a static wlroots stack, so this builds one from
# sources pinned by version and digest, each trimmed to what its
# compositor needs, into $(OUT)/prefix:
#
#   agent   bin/scrotwmd/upstream: wayland, pixman, libdrm, xkbcommon and
#           wlroots for a headless, pixman-only compositor; then scrotwmd
#           linked against those archives alone (bin/scrotwmd, target
#           static), split into build/agent/scrotwmd, stripped, the /init
#           make kernel and mkguestrd.sh install, and scrotwmd.debug, its
#           symbols, tied to it by build id.
#   dom0    bin/swm-wl/upstream: the drm+libinput stack the static dom0
#           swm-wl links (make musl-dom0 runs this in the musl root).
#
# Each library is a chain of targets: its tarball, fetched once over
# https (redirects included) and held to its pin's digest; a stamp of
# what it is built from (its pin line, its options, the common meson
# arguments, and the build recipe itself), rewritten only when that
# changes; and its build, which needs the library before it in the pin
# file.  A changed pin or option rebuilds that library and every one
# after it, as they link against it, and none before.  A library built
# again is first uninstalled from the prefix by its old build, so no
# file of an older version is left for a neighbor to find.  A step that
# fails leaves its stamp unmade, and the next make starts there.
#
# Trust: the digest in the pin file is the whole of it.  A tarball that
# verifies is built with its own build files, as a build is; whoever
# edits a pin line vouches for what that tarball does on their machine.
#

AGENT_MK := $(lastword $(MAKEFILE_LIST))
.DEFAULT_GOAL := all
TOP := $(abspath $(dir $(AGENT_MK))..)
BUILDDIR ?= $(TOP)/build
override BUILDDIR := $(abspath $(BUILDDIR))
FLAVOR ?= agent
ifeq ($(FLAVOR),agent)
PINS = $(TOP)/bin/scrotwmd/upstream
else ifeq ($(FLAVOR),dom0)
PINS = $(TOP)/bin/swm-wl/upstream
else
$(error mk/agent.mk: unknown flavor $(FLAVOR) (agent|dom0))
endif
OUT = $(BUILDDIR)/$(FLAVOR)
DL = $(BUILDDIR)/agent/dl
SRC = $(OUT)/src
PREFIX = $(OUT)/prefix

# --- the pins ---------------------------------------------------------------

# name|version|digest|url, one per library, in build order.
PIN_LINES := $(shell awk '!/^[[:space:]]*(\#|$$)/ { print $$1 "|" $$2 "|" \
	$$3 "|" $$4 "|" NF }' $(PINS) 2>/dev/null)
ifeq ($(PIN_LINES),)
$(error mk/agent.mk: cannot read $(PINS))
endif
pin = $(word $(2),$(subst |, ,$(1)))
$(foreach l,$(PIN_LINES),$(if $(filter 4,$(call pin,$(l),5)),,$(error \
	$(PINS): malformed line for $(call pin,$(l),1))))
$(foreach l,$(PIN_LINES),$(if $(filter https://%,$(call pin,$(l),4)),,$(error \
	$(call pin,$(l),1): not an https URL)))
NAMES := $(foreach l,$(PIN_LINES),$(call pin,$(l),1))
$(foreach l,$(PIN_LINES),$(eval VER_$(call pin,$(l),1) := $(call pin,$(l),2)) \
	$(eval SHA_$(call pin,$(l),1) := $(call pin,$(l),3)) \
	$(eval URL_$(call pin,$(l),1) := $(call pin,$(l),4)) \
	$(eval TAR_$(call pin,$(l),1) := $(DL)/$(notdir $(call pin,$(l),4))))

# --- each library's options ---------------------------------------------------

OPT_wayland = -Dscanner=true -Dlibraries=true -Dtests=false \
	-Ddocumentation=false -Ddtd_validation=false
OPT_pixman = -Dtests=disabled -Ddemos=disabled -Dgtk=disabled \
	-Dlibpng=disabled -Dopenmp=disabled
OPT_libdrm = -Dintel=disabled -Dradeon=disabled -Damdgpu=disabled \
	-Dnouveau=disabled -Dvmwgfx=disabled -Domap=disabled \
	-Dexynos=disabled -Dfreedreno=disabled -Dtegra=disabled \
	-Dvc4=disabled -Detnaviv=disabled -Dcairo-tests=disabled \
	-Dman-pages=disabled -Dvalgrind=disabled -Dtests=false -Dudev=false
OPT_libxkbcommon = -Denable-tools=false -Denable-x11=false \
	-Denable-wayland=false -Denable-docs=false \
	-Denable-xkbregistry=false -Denable-bash-completion=false \
	-Dxkb-config-root=/usr/share/X11/xkb \
	-Dxkb-config-extra-path=/etc/xkb \
	-Dx-locale-root=/usr/share/X11/locale
ifeq ($(FLAVOR),dom0)
OPT_wlroots = -Dbackends=drm,libinput -Drenderers=gles2 -Dallocators=gbm \
	-Dsession=enabled -Dxwayland=disabled -Dxcb-errors=disabled \
	-Dcolor-management=disabled -Dlibliftoff=disabled -Dexamples=false
else
OPT_wlroots = -Dbackends=[] -Drenderers=[] -Dallocators=[] \
	-Dsession=disabled -Dxwayland=disabled -Dxcb-errors=disabled \
	-Dcolor-management=disabled -Dlibliftoff=disabled -Dexamples=false
endif
OPT_freetype = -Dharfbuzz=disabled -Dpng=disabled -Dbrotli=disabled \
	-Dzlib=disabled -Dbzip2=disabled -Dtests=disabled
OPT_libevdev = -Dtests=disabled -Ddocumentation=disabled
OPT_libudev-zero =
OPT_libinput = -Dlibwacom=false -Ddebug-gui=false -Dtests=false \
	-Ddocumentation=false
OPT_libseat = -Dserver=disabled -Dlibseat-builtin=disabled \
	-Dlibseat-seatd=enabled -Dlibseat-logind=disabled \
	-Dexamples=disabled -Dman-pages=disabled
OPT_libdisplay-info =
OPT_mesa = -Dgallium-drivers=iris -Dvulkan-drivers=[] -Dllvm=disabled \
	-Dplatforms=[] -Degl=enabled -Dgbm=enabled -Dgles2=enabled \
	-Dopengl=true -Dgles1=disabled -Dglx=disabled -Dglvnd=disabled \
	-Dxmlconfig=disabled -Dexpat=disabled -Dzstd=disabled -Dzlib=disabled \
	-Dshader-cache=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
	-Dlmsensors=disabled -Dgallium-va=disabled -Dvideo-codecs=[] \
	-Dintel-rt=disabled -Dspirv-tools=disabled -Dtools=[] \
	-Dintel-virtio-experimental=false -Ddisplay-info=disabled \
	-Dmesa-clc=system \
	--native-file $(CLC_NATIVE)
OPT_mtdev =
$(foreach n,$(NAMES),$(if $(filter undefined,$(origin OPT_$(n))),$(error \
	mk/agent.mk: no options for $(n))))

COMMON = --prefix=$(PREFIX) --libdir=lib --default-library=static \
	--buildtype=release --wrap-mode=nofallback -Dwerror=false

# The upstream builds see our flags: unused functions and data go at the
# final link (-ffunction-sections, -fdata-sections; gc in the link).
export CFLAGS := $(CFLAGS) -ffunction-sections -fdata-sections
export CXXFLAGS := $(CXXFLAGS) -ffunction-sections -fdata-sections
# pkg-config finds what the prefix built first, then the host's
# (wayland-protocols, the build tools).
HOST_PC_PATH := $(shell pkg-config --variable=pc_path pkg-config 2>/dev/null)
export PKG_CONFIG_LIBDIR := $(PREFIX)/lib/pkgconfig:$(PREFIX)/share/pkgconfig:$(HOST_PC_PATH)
unexport PKG_CONFIG_PATH

# --- the tools, and the versions upstream's build files demand ---------------

TOOLS_OK = $(OUT)/.tools
$(TOOLS_OK): agent-tools
	@for t in meson ninja bison pkg-config python3 curl tar xz gzip \
	    sha256sum readelf objcopy patch cmp; do \
		command -v $$t >/dev/null 2>&1 || \
		    { echo "agent: $$t not found: a build dependency" >&2; exit 1; }; \
	done
	@ge() { printf '%s\n%s\n' "$$2" "$$1" | sort -C -V; }; \
	v=$$(meson --version); ge "$$v" 1.4 || \
	    { echo "agent: meson $$v is older than the 1.4 upstream needs" >&2; exit 1; }; \
	v=$$(bison --version | sed -n '1s/.* //p'); ge "$$v" 3.6 || \
	    { echo "agent: bison $$v is older than the 3.6 xkbcommon needs" >&2; exit 1; }
	@pkg-config --atleast-version=1.47 wayland-protocols || \
	    { echo "agent: wayland-protocols 1.47 or newer is needed (host" \
	    "package)" >&2; exit 1; }
	@mkdir -p $(@D) && touch $@
agent-tools:

# --- patches -----------------------------------------------------------------

# A library with <name>.patch beside the pin file is patched once unpacked
# (bin/swm-wl/mesa.patch).  The patch's digest is in the library's want
# line, so an edit to it rebuilds the library and every one after.
$(foreach n,$(NAMES),$(eval PATCH_$(n) := $(wildcard $(dir $(PINS))$(n).patch)))
$(foreach n,$(NAMES),$(if $(PATCH_$(n)),$(eval PSUM_$(n) := patch \
	$(shell sha256sum $(PATCH_$(n)) | cut -c1-64))))

# --- mesa_clc and vtn_bindgen2, Mesa's build tools ----------------------------

# iris's internal shaders are OpenCL C, compiled at build time by mesa_clc
# (LLVM) and turned into C++ by vtn_bindgen2.  The target Mesa has no LLVM
# (-Dmesa-clc=system), so both are built first, natively in this root (a
# glibc tool cannot run in it), from the same pinned tarball, unpatched,
# and handed to Mesa's build through a meson native file.  LLVM, clang,
# the SPIR-V translator and libclc are the root's packages (the Makefile's
# MUSL_CLC_PKGS); their versions are in the want line, so a package update
# rebuilds the tools and Mesa.  What they make becomes GPU code in dom0:
# its digest is pinned (mesa-shaders.sha256 beside the pin file) and
# checked after every Mesa build.
ifneq ($(filter mesa,$(NAMES)),)
CLC = $(OUT)/clc
CLC_NATIVE = $(CLC)/native.ini
CLC_STAMP = $(CLC)/.stamp
CLC_WANT = $(CLC)/.want
CLC_OPTS = -Dmesa-clc=enabled -Dinstall-mesa-clc=true -Dllvm=enabled \
	-Dshared-llvm=enabled -Dspirv-tools=enabled -Dgallium-drivers=[] \
	-Dvulkan-drivers=[] -Dplatforms=[] -Dglx=disabled -Degl=disabled \
	-Dgbm=disabled -Dgles1=disabled -Dgles2=disabled -Dopengl=false \
	-Dvideo-codecs=[] -Dtools=[] -Dxmlconfig=disabled -Dzstd=disabled \
	-Dzlib=disabled -Dshader-cache=disabled \
	-Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled
# Each tool's version, one field each; an absent one is empty, and the
# build stops on it.
clc_ver = $(strip $(shell $(1) 2>/dev/null))
CLC_HOST := llvm=$(call clc_ver,llvm-config --version) \
	clang=$(call clc_ver,clang -dumpversion) \
	llvmspirv=$(call clc_ver,pkg-config --modversion LLVMSPIRVLib) \
	spirvtools=$(call clc_ver,pkg-config --modversion SPIRV-Tools) \
	libclc=$(call clc_ver,pkg-config --modversion mesa-libclc)
SHADER_SUMS = $(dir $(PINS))mesa-shaders.sha256
DEPS_mesa = $(CLC_STAMP) $(SHADER_SUMS)
WANT_mesa = clc $(CLC_HOST) $(CLC_RECIPE_SUM)

# The tools are the host's, not the prefix's: they see no library of it,
# so a fresh build and a rebuild configure alike.
define CLC_BUILD
	@for v in $(CLC_HOST); do case "$$v" in *=) echo "agent: mesa_clc:" \
	    "$${v%=} missing from the root (MUSL_CLC_PKGS)" >&2; exit 1 ;; \
	    esac; done
	@got=$$(sha256sum $(TAR_mesa) | cut -d' ' -f1); [ "$$got" = "$(SHA_mesa)" ] || \
	    { echo "agent: $(notdir $(TAR_mesa)) hash mismatch: $$got" >&2; exit 1; }
	rm -rf $(CLC)/src $(CLC)/build $(CLC)/bin $@
	mkdir -p $(CLC)/src $(CLC)/bin
	tar -C $(CLC)/src --strip-components=1 -xf $(TAR_mesa)
	@echo "agent: building mesa_clc and vtn_bindgen2 ($(CLC_HOST))"
	@env -u CFLAGS -u CXXFLAGS PKG_CONFIG_LIBDIR=$(HOST_PC_PATH) \
	    meson setup $(CLC)/build $(CLC)/src \
	    --buildtype=release --wrap-mode=nofallback -Dwerror=false \
	    $(CLC_OPTS) > $(OUT)/clc.setup.log 2>&1 || \
	    { echo "agent: meson setup mesa_clc failed: see" \
	    "$(OUT)/clc.setup.log" >&2; exit 1; }
	@ninja -C $(CLC)/build src/compiler/clc/mesa_clc \
	    src/compiler/spirv/vtn_bindgen2 > $(OUT)/clc.build.log 2>&1 || \
	    { echo "agent: build of mesa_clc failed: see" \
	    "$(OUT)/clc.build.log" >&2; exit 1; }
	cp $(CLC)/build/src/compiler/clc/mesa_clc \
	    $(CLC)/build/src/compiler/spirv/vtn_bindgen2 $(CLC)/bin/
	printf "[binaries]\nmesa_clc = '%s'\nvtn_bindgen2 = '%s'\n" \
	    $(CLC)/bin/mesa_clc $(CLC)/bin/vtn_bindgen2 > $(CLC_NATIVE)
	touch $@
endef
CLC_RECIPE_SUM := $(shell printf '%s' '$(subst ','\'',$(value CLC_BUILD))' | \
	sha256sum | cut -c1-16)

$(CLC_WANT): agent-want
	@mkdir -p $(@D)
	@printf '%s\n' '$(VER_mesa) $(SHA_mesa) $(CLC_OPTS) $(CLC_HOST) $(CLC_RECIPE_SUM)' | \
	    cmp -s - $@ 2>/dev/null || printf '%s\n' \
	    '$(VER_mesa) $(SHA_mesa) $(CLC_OPTS) $(CLC_HOST) $(CLC_RECIPE_SUM)' > $@

$(CLC_STAMP): $(TAR_mesa) $(CLC_WANT) | $(TOOLS_OK)
	$(CLC_BUILD)
endif

# --- each library: its tarball, its stamp, its build -------------------------

# The tarball, held to its pin: fetched to a temporary and kept only at the
# pin's digest, and a cached one checked again before it is built.
define lib_fetch
$(TAR_$(1)):
	@mkdir -p $$(@D)
	@echo "agent: fetching $(1)-$(VER_$(1))"
	curl -fsSL --proto '=https' --proto-redir '=https' -o $$@.tmp \
	    $(URL_$(1)) || { rm -f $$@.tmp; echo "agent: cannot fetch" \
	    "$(URL_$(1))" >&2; exit 1; }
	@got=$$$$(sha256sum $$@.tmp | cut -d' ' -f1); [ "$$$$got" = "$(SHA_$(1))" ] || \
	    { rm -f $$@.tmp; echo "agent: $$(@F) hash mismatch: $$$$got" >&2; exit 1; }
	mv $$@.tmp $$@
endef

# How one library is built and installed: its old build uninstalled first,
# the source unpacked to one directory, libinput's shared library made
# static, then meson, autotools or a plain Makefile, whichever it has.
# This text is part of every stamp: a change to it rebuilds the stack.
define LIB_BUILD
	@got=$$(sha256sum $(TAR) | cut -d' ' -f1); [ "$$got" = "$(SHA)" ] || \
	    { echo "agent: $(notdir $(TAR)) hash mismatch: $$got" >&2; exit 1; }
	rm -f $@
	for d in $(SRC)/$(NAME)-*; do \
		[ -d "$$d" ] || continue; \
		if [ -d "$$d/build-static" ]; then \
			ninja -C "$$d/build-static" uninstall >/dev/null 2>&1 || :; \
		elif [ -f "$$d/Makefile" ]; then \
			make -C "$$d" uninstall PREFIX=$(PREFIX) \
			    LIBDIR=$(PREFIX)/lib >/dev/null 2>&1 || :; \
		fi; \
	done
	rm -rf $(SRC)/$(NAME)-* $(SRC)/.extract
	mkdir -p $(SRC)/.extract $(PREFIX)
	tar -C $(SRC)/.extract -xf $(TAR)
	top=$$(ls -1 $(SRC)/.extract); \
	[ -n "$$top" ] && [ $$(echo "$$top" | wc -l) -eq 1 ] || \
	    { echo "agent: $(notdir $(TAR)) does not unpack to one directory" >&2; \
	    exit 1; }; \
	mv "$(SRC)/.extract/$$top" $(SRC)/$(NAME)-$(VER) && rmdir $(SRC)/.extract
	if [ $(NAME) = libinput ]; then \
		grep -q "shared_library('input'," $(SRC)/$(NAME)-$(VER)/meson.build || \
		    { echo "agent: libinput: shared_library('input',) not found" \
		    "to patch (upstream changed?)" >&2; exit 1; }; \
		sed -i "s/shared_library('input',/library('input',/" \
		    $(SRC)/$(NAME)-$(VER)/meson.build; \
	fi
	if [ -n "$(PATCH)" ]; then \
		patch -p1 -N -s -F0 --no-backup-if-mismatch \
		    -d $(SRC)/$(NAME)-$(VER) < "$(PATCH)" || \
		    { echo "agent: $(notdir $(PATCH)) does not apply to" \
		    "$(NAME)-$(VER)" >&2; exit 1; }; \
	fi
	@echo "agent: building $(NAME)-$(VER)"
	@d=$(SRC)/$(NAME)-$(VER); \
	if [ -f $$d/meson.build ]; then \
		meson setup $$d/build-static $$d $(COMMON) $(OPTS) \
		    > $(OUT)/$(NAME).setup.log 2>&1 || \
		    { echo "agent: meson setup $(NAME) failed: see" \
		    "$(OUT)/$(NAME).setup.log" >&2; exit 1; }; \
		ninja -C $$d/build-static > $(OUT)/$(NAME).build.log 2>&1 || \
		    { echo "agent: build of $(NAME) failed: see" \
		    "$(OUT)/$(NAME).build.log" >&2; exit 1; }; \
		if [ $(NAME) = mesa ]; then \
			got=$$(cd $$d/build-static && awk '/^build /{ b = $$0 } \
			    /COMMAND = .*(mesa_clc|vtn_bindgen2)/{ \
			    sub(/^build /, "", b); sub(/:.*/, "", b); print b }' \
			    build.ninja | tr ' ' '\n' | grep . | LC_ALL=C sort | \
			    xargs sha256sum); \
			[ -n "$$got" ] && printf '%s\n' "$$got" | \
			    cmp -s - $(dir $(PINS))mesa-shaders.sha256 || \
			    { printf '%s\n' "$$got" > $(OUT)/mesa-shaders.got; \
			    echo "agent: what mesa_clc and vtn_bindgen2 made" \
			    "differs from mesa-shaders.sha256 (see" \
			    "$(OUT)/mesa-shaders.got): not the LLVM pinned, or" \
			    "a new shader" >&2; exit 1; }; \
		fi; \
		ninja -C $$d/build-static install >> $(OUT)/$(NAME).build.log 2>&1 || \
		    { echo "agent: install of $(NAME) failed: see" \
		    "$(OUT)/$(NAME).build.log" >&2; exit 1; }; \
	elif [ -x $$d/configure ] || [ -f $$d/autogen.sh ]; then \
		( cd $$d && { [ -x ./configure ] || ./autogen.sh; } && \
		  ./configure --prefix=$(PREFIX) --libdir=$(PREFIX)/lib \
		      --enable-static --disable-shared $(OPTS) && \
		  make && make install ) > $(OUT)/$(NAME).build.log 2>&1 || \
		    { echo "agent: autotools build of $(NAME) failed: see" \
		    "$(OUT)/$(NAME).build.log" >&2; exit 1; }; \
	elif [ -f $$d/Makefile ]; then \
		( cd $$d && make install-static PREFIX=$(PREFIX) \
		  LIBDIR=$(PREFIX)/lib ) > $(OUT)/$(NAME).build.log 2>&1 || \
		    { echo "agent: make build of $(NAME) failed: see" \
		    "$(OUT)/$(NAME).build.log" >&2; exit 1; }; \
	else \
		echo "agent: $(NAME): no meson.build, configure or Makefile in" \
		    "the source" >&2; exit 1; \
	fi
	@if [ $(NAME) = libudev-zero ]; then \
		[ -f $(PREFIX)/lib/libudev.a ] && \
		    [ -f $(PREFIX)/lib/pkgconfig/libudev.pc ] || \
		    { echo "agent: libudev-zero: libudev.a or libudev.pc missing" \
		    "from the prefix after install-static" >&2; exit 1; }; \
	fi
	cp $(WANT) $@
endef
RECIPE_SUM := $(shell printf '%s' '$(subst ','\'',$(value LIB_BUILD))' | \
	sha256sum | cut -c1-16)

# What a library is built from, by content: rewritten only when it changes.
define lib_want
$(OUT)/$(1).want: agent-want
	@mkdir -p $$(@D)
	@printf '%s\n' '$(VER_$(1)) $(SHA_$(1)) $(OPT_$(1)) $(COMMON) $(RECIPE_SUM) $(PSUM_$(1)) $(WANT_$(1))' | \
	    cmp -s - $$@ 2>/dev/null || printf '%s\n' \
	    '$(VER_$(1)) $(SHA_$(1)) $(OPT_$(1)) $(COMMON) $(RECIPE_SUM) $(PSUM_$(1)) $(WANT_$(1))' > $$@
endef

# The build: its stamp needs its tarball, its want and the library before
# it, so a rebuild of one rebuilds every one after.
define lib_stamp
$(OUT)/$(1).stamp: NAME = $(1)
$(OUT)/$(1).stamp: VER = $(VER_$(1))
$(OUT)/$(1).stamp: SHA = $(SHA_$(1))
$(OUT)/$(1).stamp: TAR = $(TAR_$(1))
$(OUT)/$(1).stamp: OPTS = $(OPT_$(1))
$(OUT)/$(1).stamp: WANT = $(OUT)/$(1).want
$(OUT)/$(1).stamp: PATCH = $(PATCH_$(1))
$(OUT)/$(1).stamp: $(TAR_$(1)) $(OUT)/$(1).want $(PATCH_$(1)) $(DEPS_$(1)) \
    $(2) | $(TOOLS_OK)
	$$(LIB_BUILD)
endef

$(foreach n,$(NAMES),$(eval $(call lib_fetch,$(n))))
$(foreach n,$(NAMES),$(eval $(call lib_want,$(n))))
$(foreach i,$(shell seq 1 $(words $(NAMES))),$(eval $(call lib_stamp,$(word \
	$(i),$(NAMES)),$(if $(filter 1,$(i)),,$(OUT)/$(word $(shell expr $(i) - \
	1),$(NAMES)).stamp))))

STACK = $(OUT)/$(lastword $(NAMES)).stamp

# --- the stack, and the agent linked on it ------------------------------------

ifeq ($(FLAVOR),dom0)
all: $(STACK)
	@[ -x $(PREFIX)/bin/wayland-scanner ] || \
	    { echo "agent: no wayland-scanner in the prefix" >&2; exit 1; }
	@echo "agent: dom0 static stack built at $(PREFIX)"
else
FULL = $(OUT)/scrotwmd.full
AGENT = $(OUT)/scrotwmd

all: $(AGENT)

# The link is scrotwmd's own make (bin/scrotwmd, target static), which
# relinks only when its objects or the prefix's archives change.  A link
# that warns about something new (getpwuid's static-link note is known)
# fails, and its binary goes.
$(FULL): $(STACK) agent-link
	@[ -x $(PREFIX)/bin/wayland-scanner ] || \
	    { echo "agent: no wayland-scanner in the prefix" >&2; exit 1; }
	@make -C $(TOP)/bin/scrotwmd static BUILDDIR=$(BUILDDIR) \
	    AGENT_PREFIX=$(PREFIX) > $(OUT)/link.log 2>&1 || \
	    { cat $(OUT)/link.log >&2; echo "agent: static link failed" >&2; \
	    exit 1; }
	@if grep -i 'warning' $(OUT)/link.log | grep -v getpwuid | grep -q .; then \
		grep -i 'warning' $(OUT)/link.log | grep -v getpwuid >&2; \
		rm -f $@; echo "agent: the static link warns about something" \
		    "new" >&2; exit 1; \
	fi
	@[ -x $@ ] || { echo "agent: no $@ after the link" >&2; exit 1; }
	@! readelf -l $@ | grep -q INTERP || \
	    { echo "agent: $@ wants an interpreter: it is not static" >&2; \
	    exit 1; }

# The stripped agent and its symbols, each replaced only when its bytes
# change: an unchanged agent is an unchanged initramfs.
$(AGENT): $(FULL)
	objcopy --only-keep-debug $< $@.debug.tmp
	objcopy --strip-all $< $@.tmp
	for f in $@.debug $@; do \
		if cmp -s $$f.tmp $$f; then rm -f $$f.tmp; \
		else mv $$f.tmp $$f; fi; \
	done
	@[ -s $@ ] && [ -s $@.debug ] || \
	    { echo "agent: the agent or its symbols did not survive the split" \
	    >&2; exit 1; }
	@touch $@
	@echo "agent: $@, $$(wc -c < $@) bytes, static; symbols in $@.debug"
endif

.PHONY: all agent-tools agent-want agent-link
.DELETE_ON_ERROR:
