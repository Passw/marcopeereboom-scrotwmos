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
# mk/agent.mk -- the static wlroots stack the dom0 and the guest agent link.
#
#     make -f mk/agent.mk [BUILDDIR=...] [ONLY_PINS=...]
#
# Nothing packages a static wlroots stack, so this builds one from
# sources pinned by version and digest, each trimmed to what its
# compositor needs, into $(OUT)/prefix: bin/swm-wl/upstream, the
# drm+libinput stack with GLES2, GBM and a static Mesa that the static
# dom0 swm-wl and the guest agent, scrotwmd, both link (the top
# Makefile runs this in the musl root, then links each there).
#
# Each library is a chain of targets: its tarball, fetched once over
# https (redirects included) and held to its pin's digest; a stamp of
# what it is built from (its pin line, its options, the common meson
# arguments, and the build recipe itself), rewritten only when that
# changes; and its build, which needs the libraries it builds against
# (LIBS_<name>).  A changed pin or option rebuilds that library and the
# ones that build against it, and no other; libraries that do not need
# each other build at once.  A library built again first takes the
# files of its last install out of the prefix, so no file of an older
# version is left for a neighbor to find.  The stamp
# holds the tarball by its digest, not its mtime: one fetched again into
# the shared cache rebuilds nothing.  A step that fails leaves its stamp
# unmade, and the next make starts there.
#
# Trust: the digest in the pin file is the whole of it.  A tarball that
# verifies is built with its own build files, as a build is; whoever
# edits a pin line vouches for what that tarball does on their machine.
#

AGENT_MK := $(lastword $(MAKEFILE_LIST))
TOP := $(abspath $(dir $(AGENT_MK))..)
BUILDDIR ?= $(TOP)/build
# Each line's output as the line ends (mk/jobs.mk): a stage says what it
# does as it starts, not when it is done, as -Otarget would.
OUTPUT_SYNC = line
include $(TOP)/mk/cc.mk
# After mk/cc.mk, which clears the default goal: set before it, the goal
# was the first rule after, $(TOOLS_OK), and no library was built.
.DEFAULT_GOAL := all
PINS = $(TOP)/bin/swm-wl/upstream
OUT = $(BUILDDIR)/dom0
# Every tree this file removes is under $(OUT): with BUILDDIR empty or /
# it is /dom0, outside the build.
$(if $(filter-out /,$(BUILDDIR)),,$(error mk/agent.mk: BUILDDIR \
	'$(BUILDDIR)': not a build directory))
# The tarballs, each named by its digest: every tree's and every
# root's, fetched once (the top Makefile's DLCACHE, bound into a root
# read-only).  Each is checked against its digest before it is unpacked.
DL ?= $(HOME)/.cache/scrotwmos/dl
SRC = $(OUT)/src
PREFIX = $(OUT)/prefix

# --- the pins ---------------------------------------------------------------

# name|version|digest|url, one per library.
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
# ONLY_PINS, when given, are the only libraries built, in the pin file's
# order: the Makefile's glibc root builds libdrm alone from its pin.
ifneq ($(ONLY_PINS),)
$(foreach n,$(ONLY_PINS),$(if $(filter $(n),$(NAMES)),,$(error \
	mk/agent.mk: ONLY_PINS: no pin for $(n))))
NAMES := $(filter $(ONLY_PINS),$(NAMES))
endif
$(foreach l,$(PIN_LINES),$(eval VER_$(call pin,$(l),1) := $(call pin,$(l),2)) \
	$(eval SHA_$(call pin,$(l),1) := $(call pin,$(l),3)) \
	$(eval URL_$(call pin,$(l),1) := $(call pin,$(l),4)) \
	$(eval TAR_$(call pin,$(l),1) := $(DL)/$(call pin,$(l),3)-$(notdir \
	$(call pin,$(l),4))))

# --- what each library builds against -------------------------------------

# The libraries of the prefix each one's configure finds, every one
# named: two libraries not named here build at once, so one found and
# not named would be there or not by the order they happen to run.
LIBS_freetype =
LIBS_wayland =
LIBS_pixman =
LIBS_libdrm =
LIBS_libxkbcommon =
LIBS_mtdev =
LIBS_libevdev =
LIBS_libudev-zero =
LIBS_libinput = mtdev libevdev libudev-zero
LIBS_libseat =
LIBS_libdisplay-info =
LIBS_mesa = libdrm libudev-zero
LIBS_wlroots = wayland pixman libdrm libxkbcommon libudev-zero libinput \
	libseat libdisplay-info mesa
LIBS_libepoxy = mesa
LIBS_virglrenderer = libepoxy libdrm
LIBS_libressl =
LIBS_libnl =
LIBS_wpa_supplicant = libressl libnl
LIBS_liburcu =
LIBS_util-linux =
LIBS_libinih =
LIBS_xfsprogs = liburcu util-linux libinih
$(foreach n,$(NAMES),$(if $(filter undefined,$(origin LIBS_$(n))),$(error \
	mk/agent.mk: no LIBS_$(n): what $(n) builds against)))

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
OPT_wlroots = -Dbackends=drm,libinput -Drenderers=gles2 -Dallocators=gbm \
	-Dsession=enabled -Dxwayland=disabled -Dxcb-errors=disabled \
	-Dcolor-management=disabled -Dlibliftoff=disabled -Dexamples=false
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
# What no Mesa of ours builds -- its config file, compression, shader
# cache, profiling, video and tools -- and the clc every one takes from
# the host's build (CLC_OPTS).
MESA_OFF = -Dxmlconfig=disabled -Dexpat=disabled -Dzstd=disabled \
	-Dzlib=disabled -Dshader-cache=disabled -Dvalgrind=disabled \
	-Dlibunwind=disabled -Dlmsensors=disabled -Dgallium-va=disabled \
	-Dvideo-codecs=[] -Dintel-rt=disabled -Dspirv-tools=disabled \
	-Dtools=[] -Ddisplay-info=disabled -Dmesa-clc=system \
	--native-file $(CLC_NATIVE)
OPT_mesa = -Dgallium-drivers=iris,zink -Dvulkan-drivers=intel,virtio \
	-Dintel-virtio-experimental=true -Dllvm=disabled \
	-Dplatforms=[] -Degl=enabled -Dgbm=enabled -Dgles2=enabled \
	-Dopengl=true -Dgles1=disabled -Dglx=disabled -Dglvnd=disabled \
	$(MESA_OFF)
OPT_mtdev =
OPT_libepoxy = -Ddocs=false -Dglx=no -Degl=no -Dx11=false -Dtests=false
# The net VM's supplicant's (wpa_supplicant.config beside the pins):
# LibreSSL's libcrypto, libnl, each static and with no program of its
# own installed, position independent: the supplicant links -static-pie,
# so the kernel places it anew each start and a crash its parsers take
# from the air does not find its code where the last one did.
OPT_libressl = --disable-tests --disable-nc CFLAGS="$(CFLAGS) -fPIE"
OPT_libnl = --disable-cli --disable-debug CFLAGS="$(CFLAGS) -fPIE"
OPT_wpa_supplicant =
WANT_wpa_supplicant = config $(shell sha256sum $(dir $(PINS))wpa_supplicant.config | \
	cut -c1-16)
# The VM session's mkfs.xfs's: its libraries static, with no program,
# translation or binding of their own (liburcu still installs its docs
# and examples, util-linux its pages: neither has an option for them);
# xfsprogs with no gettext, scrub or healer, mkfs and what it links alone
# built (STYLE xfs).
OPT_liburcu =
OPT_util-linux = --disable-all-programs --enable-libuuid --enable-libblkid \
	--disable-nls --disable-asciidoc --disable-poman \
	--disable-bash-completion --without-python --without-systemd \
	--without-udev --without-ncursesw --without-readline \
	--without-libmagic --without-econf --without-cryptsetup
OPT_libinih = -Ddistro_install=true -Dwith_INIReader=false -Dtests=false
OPT_xfsprogs = --enable-gettext=no --enable-scrub=no --enable-healer=no \
	--enable-libicu=no --enable-editline=no \
	CFLAGS="$(CFLAGS) -I$(PREFIX)/include" \
	CXXFLAGS="$(CXXFLAGS) -I$(PREFIX)/include" LDFLAGS=-L$(PREFIX)/lib
# dom0's vmm-gfx's: native context alone, no Venus; Venus runs in the gfx
# VM's build below.
OPT_virglrenderer = -Dvenus=false \
	-Ddrm-renderers=i915-experimental -Dplatforms= -Dtests=false
# The gfx VM's vmm-gfx's: Venus alone, no native-context renderer, built
# again from the same patched source (GFXVM_V, below); SWM_GFXVM, in its
# CFLAGS, the patch's gfx VM lines.  -Dc_args would drop the exported
# CFLAGS, and their section gc.
# render-server-worker=thread: vkr frees each context's driver objects
# (its instance, devices, memory) at the context's end, as it does when the
# render server's contexts share a process; they share vmm-gfx's.  The
# default, a process a context, leaves them to that process's exit.
OPT_virglrenderer_gfxvm = -Dvenus=true -Dvulkan-dload=false \
	-Ddrm-renderers=[] -Dplatforms= -Dtests=false \
	-Drender-server-worker=thread
$(foreach n,$(NAMES),$(if $(filter undefined,$(origin OPT_$(n))),$(error \
	mk/agent.mk: no options for $(n))))

COMMON = --prefix=$(PREFIX) --libdir=lib --default-library=static \
	--buildtype=release --wrap-mode=nofallback -Dwerror=false

# The upstream builds see our flags: unused functions and data go at the
# final link (-ffunction-sections, -fdata-sections; gc in the link).
export CFLAGS := $(CFLAGS) -ffunction-sections -fdata-sections
export CXXFLAGS := $(CXXFLAGS) -ffunction-sections -fdata-sections
# pkg-config finds what the prefix built first, then the host's
# (wayland-protocols, the build tools; HOST_PC_PATH is mk/cc.mk's).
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
# line, so an edit to it rebuilds the library and the ones built
# against it.
$(foreach n,$(NAMES),$(eval PATCH_$(n) := $(wildcard $(dir $(PINS))$(n).patch)))
$(foreach n,$(NAMES),$(if $(PATCH_$(n)),$(eval PSUM_$(n) := patch \
	$(shell sha256sum $(PATCH_$(n)) | cut -c1-64))))

# The patch's line that the screen's frame depends on, checked in the
# patched source: an imported buffer that a batch only reads does not wait on its
# writers, in a binary that defines swm_iris_read_async (swm-screen).  A
# patch made again for a new Mesa that drops it fails here, not on glass.
IRIS_SUBMIT = src/gallium/drivers/iris/i915/iris_kmd_backend.c

# The same for anv's contexts, made non-persistent (mesa.patch): the work
# of a killed vmm-gfx goes with it.
ANV_PERSIST = src/intel/vulkan/i915/anv_device.c \
	src/intel/vulkan/i915/anv_queue.c

# And for anv's build id in a static binary (mesa.patch): without it anv
# makes no physical device, and Venus's probe finds none.
BUILD_ID = src/util/build_id.c

# And for isl's files that do not depend on the generation (mesa.patch):
# isl_gfx12.c built for gfx12 alone, isl_gfx20.c for gfx20 alone, so
# libvulkan_intel.a holds no two members of one name and the same bytes,
# which vmm-gfx's partial link refuses (bin/vmm-gfx/Makefile).
ISL_ONCE = src/intel/isl/meson.build
# That they do not depend on the generation is checked after the build,
# for each generation upstream built them for and mesa.patch does not:
# built again for it (from ninja's own command, -DGFX_VERx10 changed),
# the object must have the bytes of the one built.  A Mesa whose file,
# or a header it takes, changes by GFX_VER fails here; mesa.patch would
# still apply, and that generation would get another one's code.
# built:other:file, the file's object built for gfx<built>.
ISL_SAME = 120:125:isl_gfx12 200:300:isl_gfx20 200:350:isl_gfx20

# And for virglrenderer.patch, one line each: every commit it backports
# from virglrenderer's main branch, then each change of its own:
# what:file:text, the text a piece of the patched source not in
# 1.3.0's, an @ for each space and a ^ for each line break: d4ffc44e
# moves lines, and only their new neighbors show it.
VIRGL_LINES = \
	d4ffc44e:src/virglrenderer.c:EINVAL;^^@@@enum@virgl_resource_fd_type@f \
	8cb58e47:src/drm/drm_context.c:if@((blob_size@<@shmem_size)@|| \
	9368c896:src/drm/drm_context.c:munmap(dctx->shmem,@dctx->blob_size); \
	1b4259cc:src/drm/drm_context.c:free_response_buffer: \
	f849f8e1:src/drm/drm_context.c:if@(!drm_check_shm_bounds(dctx, \
	8746136f:src/venus/vkr_cs.h:decoder@requested@blob@storage \
	b4056332:src/venus/vkr_cs.h:size,@&end_offset)))@{ \
	795d2475:src/venus/vkr_context.h:vkr_context_validate_object_id_lock \
	b1fd28f2:src/venus/vkr_common.h:vkr_pnext_get_stype(const@void@*s) \
	8ea55ed2:src/venus/vkr_common.h:vkr_pnext_set_next(void@*s, \
	ce936216:src/drm/i915/i915_ccmd.c:if@(vm_control->extensions@!=@0)@{ \
	32a0a469:src/drm/i915/i915_ccmd.c:goto@no_extensions; \
	5b983a6c:src/drm/i915/i915_ccmd.c:-=@(int64_t)sizeof(*setparam); \
	0ff9f4c0:src/drm/i915/i915_ccmd.c:}@DRM_ALIGN_4@*setparam; \
	81677448:src/drm/i915/i915_ccmd.c:set@for@I915_CONTEXT_PARAM_ENGINES \
	36cee06c:src/venus/vkr_cs.c:*buf@=@calloc(1,@buf_size); \
	persist:src/drm/i915/i915_ccmd.c:=@I915_CONTEXT_PARAM_PERSISTENCE, \
	persist:src/drm/i915/i915_ccmd.c:i915_ccmd_context_create(ictx,@0,@0, \
	persist:src/drm/i915/i915_ccmd.c:_context_create(to_i915_context \
	persist:src/drm/i915/i915_ccmd.c:(setparam->p.param.value@!=@0) \
	persist:src/drm/i915/i915_renderer.c:(i915_ccmd_default_context(ictx, \
	count:src/drm/i915/i915_ccmd.c:define@I915_CCMD_CTX_MAX@16^ \
	count:src/drm/i915/i915_ccmd.c:define@I915_CCMD_VM_MAX@16^ \
	count:src/drm/i915/i915_ccmd.c:live_ctx@>=@I915_CCMD_CTX_MAX) \
	count:src/drm/i915/i915_ccmd.c:live_ctx++;^@@@return@0;^}^^/*@A@file \
	count:src/drm/i915/i915_ccmd.c:live_vm@>=@I915_CCMD_VM_MAX) \
	count:src/drm/i915/i915_ccmd.c:rsp->ret@=@i915_ccmd_vm_room(); \
	count:src/drm/i915/i915_renderer.c:i915_ccmd_context_fini(ictx); \
	vkcount:src/venus/vkr_instance.c:define@VKR_INSTANCE_MAX@4^ \
	vkcount:src/venus/vkr_instance.c:if@(!vkr_instance_count_take())@{ \
	vkcount:src/venus/vkr_instance.c:remove_instance(ctx,@instance);^@@@vkr_instance_count_give(); \
	vkcount:src/venus/vkr_device.c:define@VKR_DEVICE_MAX@4^ \
	vkcount:src/venus/vkr_device.c:if@(!vkr_device_count_take(ctx))@{ \
	vkcount:src/venus/vkr_device.c:&dev->base);^@@@vkr_device_count_give(ctx); \
	protected:src/drm/i915/i915_ccmd.c:protected@context@refused \
	protected:src/drm/i915/i915_ccmd.c:protected@object@refused \
	flags:src/drm/i915/i915_ccmd.c:~(uint64_t)I915_CCMD_EXEC_FLAGS)@{ \
	capture:src/drm/i915/i915_ccmd.c:~(uint64_t)EXEC_OBJECT_CAPTURE; \
	stream:src/venus/vkr_cs.c:if@(size@>@dec->stream_copy_size)@{ \
	stream:src/venus/vkr_cs.c:(dec->stream_copy_size@>@VKR_CS_COPY_BASE)@{ \
	stream:src/venus/vkr_cs.c:dec->cur@=@dec->stream_copy; \
	stream:src/venus/vkr_cs.h:define@VKR_CS_COPY_BASE@ \
	shift:src/venus/venus-protocol/vn_protocol_renderer_info.h:|=@1u@<< \
	blobleak:src/drm/i915/i915_resource.c:Looked@up,@not@taken \
	screen:src/virglrenderer.h:virgl_renderer_screen_role(virgl_renderer_import_take@take); \
	screen:src/drm/drm_renderer.c:screen_take@=@take; \
	screen:src/drm/drm_context.c:(blob_id@&@VIRGL_RENDERER_SCREEN_IMPORT)) \
	screen:src/drm/i915/i915_resource.c:return@i915_get_import(dctx,@res_id, \
	screen:src/drm/i915/i915_resource.c:if@(i915_holds(dctx,@handle))@{ \
	screen:src/drm/i915/i915_resource.c:(dobj->blob_id@&@VIRGL_RENDERER_SCREEN_IMPORT)@{ \
	screen:src/drm/i915/i915_ccmd.c:!drm_renderer_screen_take())@{ \
	leak:src/drm/i915/i915_resource.c:size,@strerror(errno));^@@@@@@@@@@@@gem_close(dctx->fd,@handle); \
	leak:src/drm/i915/i915_resource.c:if@(!obj)@{^@@@@@@@@@@@@gem_close(dctx->fd,@handle); \
	head:src/venus/vkr_ring.c:(&ring->control.own_head,@ring_head, \
	head:src/venus/vkr_ring.h:load_explicit(&ring->control.own_head, \
	memfd:src/venus/vkr_renderer.c:fd_type@!=@VIRGL_RESOURCE_FD_SHM) \
	memfd:src/venus/vkr_renderer.c:(!ctx@||@vkr_context_get_resource(ctx, \
	dupid:src/venus/vkr_context.h:likely(entry@&&@entry->data@==@obj) \
	visible:src/venus/vkr_renderer.h:VIRGL_EXPORT@bool^vkr_renderer_init( \
	table:src/gallium/meson.build:sources:@[u_format_gen_h], \
	loader:meson.build:No@Vulkan@loader:@vkr@compiles@against@its@own \
	loader:meson.build:with_programs@=@not@with_venus@or@get_option(

# And the audit's mechanical pass: every line of the patched source that
# names memory a guest maps, the shared page of native context and
# Venus's rings and blobs, must be one virglrenderer.audit beside the pin
# file keys, at its line; each there must be in the source, as cited;
# and each key must be own or one of virgl-audit.keys, a read of that
# memory found and judged (VIRGL_AUDIT_KEYS).  The drm backends that
# -Ddrm-renderers=i915-experimental leaves unbuilt are left out.  The
# pin's digest, the lines' and the keys' are in virglrenderer's want
# line, so an edit to any checks again.
VIRGL_AUDIT = $(dir $(PINS))virglrenderer.audit
VIRGL_AUDIT_RE = $(VIRGL_AUDIT_MEM)|$(VIRGL_AUDIT_RING)|$(VIRGL_AUDIT_GFXVM)
VIRGL_AUDIT_MEM = dctx->shmem|shmem->|rsp_mem|u\.data
VIRGL_AUDIT_RING = ring->(control|buffer|extra)
# The gfx VM's build's own memory for Venus's ring and streams, which a
# client maps: its handle, its make and its free.
VIRGL_AUDIT_GFXVM = gfxvm_mem|vkr_gfxvm_(alloc|free)
VIRGL_AUDIT_SKIP = ^src/drm/(amdgpu|asahi|msm|panfrost)/
VIRGL_AUDIT_KEYFILE = $(TOP)/mk/virgl-audit.keys
VIRGL_AUDIT_KEYS := own $(shell grep -v -e '^\#' -e '^$$' $(VIRGL_AUDIT_KEYFILE))
DEPS_virglrenderer = $(VIRGL_AUDIT) $(VIRGL_AUDIT_KEYFILE)
WANT_virglrenderer = audit $(shell sha256sum $(VIRGL_AUDIT) | cut -c1-16) \
	lines $(shell printf '%s' '$(VIRGL_LINES)' | sha256sum | cut -c1-16) \
	keys $(shell printf '%s' '$(VIRGL_AUDIT_KEYS)' | sha256sum | cut -c1-16)

# --- mesa_clc and vtn_bindgen2, Mesa's build tools ----------------------------

# iris's internal shaders are OpenCL C, compiled at build time by mesa_clc
# (LLVM) and turned into C++ by vtn_bindgen2.  The target Mesa has no LLVM
# (-Dmesa-clc=system), so both are built first, natively in the root this
# runs in (a glibc tool cannot run in the musl root, nor a musl one in the
# glibc root that builds the overlay, below), from the same pinned
# tarball, unpatched, and handed to Mesa's build through a meson native
# file.  LLVM, clang, the SPIR-V translator and libclc are the root's
# packages (the Makefile's CLC_PKGS); their versions are in the want
# line, so a package update rebuilds the tools and Mesa.  anv's Vulkan
# runtime has GLSL shaders too, compiled by the root's glslangValidator
# (glslang, also in CLC_PKGS), its version in the same list.  What they
# all make becomes GPU code in dom0: its digest is pinned
# (mesa-shaders.sha256 beside the pin file) and checked after every Mesa
# build, and the overlay's after its own.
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
# build stops on it.  The whole command's stderr is dropped, a pipe's
# too.  pkgs is each CLC_PKGS package's pkgver, comma-joined, which the
# Makefile reads from the root's package database and passes in (no
# root has xbps): a package's new revision, at the same upstream
# version, rebuilds the tools and Mesa too.
CLC_PKGVER ?=
clc_ver = $(strip $(shell ($(1)) 2>/dev/null))
CLC_HOST := llvm=$(call clc_ver,llvm-config --version) \
	clang=$(call clc_ver,clang -dumpversion) \
	llvmspirv=$(call clc_ver,pkg-config --modversion LLVMSPIRVLib) \
	spirvtools=$(call clc_ver,pkg-config --modversion SPIRV-Tools) \
	libclc=$(call clc_ver,pkg-config --modversion mesa-libclc) \
	glslang=$(call clc_ver,glslangValidator --version | \
	    sed -n '1s/.*: //p') \
	pkgs=$(CLC_PKGVER)
SHADER_SUMS = $(dir $(PINS))mesa-shaders.sha256
DEPS_mesa = $(CLC_STAMP)
BUILD_DEPS_mesa = $(SHADER_SUMS)
WANT_DEPS_mesa = $(CLC_WANT)

# The tools' versions and packages of the root this runs in, one line:
# the Makefile asks each root for its own and holds the glibc root's to
# the musl root's (CLC_SAME, CLC_CMP) before it builds anything for
# the overlay.
clc-host:
	@printf '%s\n' '$(CLC_HOST)'

# The tools, a flavor of Mesa (below): its tarball unpacked again,
# unpatched, configured with the host's tools, not the prefix's (they see
# no library of it, so a fresh build and a rebuild configure alike), the
# two tools built, then copied out with the native file that names them.
FLAVORS += mesa_clc
FLAVOR_DIR_mesa_clc = $(CLC)
FLAVOR_LIB_mesa_clc = mesa
FLAVOR_OWN_mesa_clc = unpatched
FLAVOR_ENV_mesa_clc = env -u CFLAGS -u CXXFLAGS PKG_CONFIG_LIBDIR=$(HOST_PC_PATH)
FLAVOR_OPTS_mesa_clc = --buildtype=release --wrap-mode=nofallback \
	-Dwerror=false $(CLC_OPTS)
FLAVOR_TARGETS_mesa_clc = src/compiler/clc/mesa_clc \
	src/compiler/spirv/vtn_bindgen2
FLAVOR_WANT_mesa_clc = $(CLC_HOST)
define PRE_CONFIGURE_mesa_clc
	@for v in $(CLC_HOST); do case "$$v" in *=) echo "agent: mesa_clc:" \
	    "$${v%=} missing from the root (CLC_PKGS)" >&2; exit 1 ;; \
	    esac; done
endef
define DO_INSTALL_mesa_clc
	rm -rf $(CLC)/bin
	mkdir -p $(CLC)/bin
	cp $(CLC)/build/src/compiler/clc/mesa_clc \
	    $(CLC)/build/src/compiler/spirv/vtn_bindgen2 $(CLC)/bin/
	printf "[binaries]\nmesa_clc = '%s'\nvtn_bindgen2 = '%s'\n" \
	    $(CLC)/bin/mesa_clc $(CLC)/bin/vtn_bindgen2 > $(CLC_NATIVE)
endef

# --- the overlay: the guest's own Mesa ---------------------------------------

# The guest's programs draw on native context with a Mesa of their own,
# the overlay: a second build of the same pinned tarball and patch, whose
# static hunks a shared build leaves out, dynamic, for glibc, in the
# Makefile's glibc root (the one this runs in then), with the tools above
# built in that root too.  Its version is its own, so no root's libgallium
# can stand in for its own; each library carries DT_RUNPATH NCTX_RUN,
# where the guest's PID 1 puts the archive's directory, so it loads that
# libgallium whatever the root's is.  The system libraries it needs, and
# the highest symbol version it asks of each, are fixed lists beside the
# pin file: a build that needs another fails here.  The archive holds the
# files PID 1 binds over the root's, its libgallium, the lists, the glibc
# it was built against, written in name order with every time, owner and
# inode number fixed.  The glibc root's manifest, which the Makefile
# copies to NCTX_ROOT, is beside it: its digest is in the overlay's want
# line, so a root made again builds the overlay again.
NCTX = $(OUT)/nctx-mesa
NCTX_VER = $(VER_mesa)-swm
NCTX_RUN = /run/swm/mesa/lib
NCTX_ROOT = $(OUT)/glibc-root.manifest
NCTX_CPIO = $(NCTX)/nctx-mesa-$(VER_mesa).cpio.zst
NCTX_STAMP = $(NCTX)/.stamp
NCTX_WANT = $(NCTX)/.want
NCTX_NEEDED = $(dir $(PINS))nctx-mesa.needed
NCTX_SYMVERS = $(dir $(PINS))nctx-mesa.symvers
NCTX_SHADERS = $(dir $(PINS))nctx-mesa.shaders
# The five files PID 1 binds over the root's (the links in the root lead
# to them), then the libgallium they load, under the libdir.
NCTX_BOUND = libEGL_mesa.so.0.0.0 libGLX_mesa.so.0.0.0 libgbm.so.1.0.0 \
	gbm/dri_gbm.so dri/libdril_dri.so
NCTX_LIBS = $(NCTX_BOUND) libgallium-$(NCTX_VER).so
NCTX_OPTS = --prefix=/usr --libdir=lib --default-library=shared \
	--buildtype=release --wrap-mode=nofallback -Dwerror=false \
	-Dgallium-drivers=iris,softpipe -Dvulkan-drivers=[] \
	-Dintel-virtio-experimental=true -Dllvm=disabled \
	-Dplatforms=x11,wayland -Dglx=dri -Dglvnd=enabled -Degl=enabled \
	-Dgbm=enabled -Dgles2=enabled -Dopengl=true -Dgles1=disabled \
	$(MESA_OFF)

# The DT_NEEDED sonames of the overlay's libraries in the directory $(1)
# that none of them is, sorted; then, for each soname of the list $(2),
# the highest version of each kind the libraries ask of it (GLIBC_,
# GLIBCXX_, CXXABI_, GCC_), the soname and the version a line.
nctx_needed = cd $(1) && { for f in $(NCTX_LIBS); do readelf -d $$f | \
	sed -n -e 's/.*(SONAME).*\[\(.*\)\]/S \1/p' \
	-e 's/.*(NEEDED).*\[\(.*\)\]/N \1/p'; \
	done; } | awk '$$1 == "S" { own[$$2] = 1 } $$1 == "N" { n[$$2] = 1 } \
	END { for (s in n) if (!(s in own)) print s }' | LC_ALL=C sort
nctx_symvers = cd $(1) && for f in $(NCTX_LIBS); do objdump -p $$f | \
	awk '/^Version References:/ { r = 1; next } r && /^$$/ { r = 0 } \
	r && /required from/ { s = $$3; sub(/:$$/, "", s); next } \
	r && NF == 4 { print s, $$4 }'; done | \
	awk 'NR == FNR { n[$$1]; next } $$1 in n' $(2) - | \
	awk '{ k = $$2; sub(/_[0-9.]*$$/, "", k); print $$1, k, $$2 }' | \
	LC_ALL=C sort -k1,2 -k3V | awk '{ v[$$1 " " $$2] = $$3 } \
	END { for (k in v) { split(k, a, " "); print a[1], v[k] } }' | \
	LC_ALL=C sort

# What mesa_clc and vtn_bindgen2 made for the overlay's iris, held to the
# lines of mesa-shaders.sha256 that nctx-mesa.shaders names, with cmp, as
# the static build holds its own to the whole file: no output missing,
# none more, each at the static build's digest.  The list holds paths
# alone; the digests are the static build's, and only that build is held
# to the whole file, so nothing here writes it.  An output build.ninja
# names that is not on disk stops it too.
define NCTX_SHADER_CHECK
	@awk 'NR == FNR { p[$$1]; next } $$2 in p' $(NCTX_SHADERS) \
	    $(SHADER_SUMS) | LC_ALL=C sort -k2 > $(NCTX)/shaders.want && \
	    [ $$(wc -l < $(NCTX)/shaders.want) -eq \
	    $$(wc -l < $(NCTX_SHADERS)) ] || { echo "agent: nctx-mesa: not" \
	    "each path of $(notdir $(NCTX_SHADERS)) has one line in" \
	    "mesa-shaders.sha256" >&2; exit 1; }
	@(cd $(NCTX)/build && awk '/^build /{ b = $$0 } \
	    /COMMAND = .*(mesa_clc|vtn_bindgen2|glslang)/{ \
	    sub(/^build /, "", b); sub(/:.*/, "", b); print b }' \
	    build.ninja | tr ' ' '\n' | grep . | LC_ALL=C sort | \
	    xargs sha256sum) > $(NCTX)/shaders.got && \
	    [ -s $(NCTX)/shaders.got ] && \
	    cmp -s $(NCTX)/shaders.want $(NCTX)/shaders.got || \
	    { echo "agent: what mesa_clc and vtn_bindgen2 made for" \
	    "nctx-mesa is not the lines of mesa-shaders.sha256 that" \
	    "$(notdir $(NCTX_SHADERS)) names (< the static build's," \
	    "> this build's):" >&2; diff $(NCTX)/shaders.want \
	    $(NCTX)/shaders.got >&2; exit 1; }
endef

# The overlay, a flavor of Mesa: its tarball unpacked again and patched
# as the stack's, its version its own, configured with libdrm's names
# kept local to each library (libdrm is the glibc prefix's archive,
# linked into more than one: --exclude-libs, so no library of the
# overlay gives a program's own libdrm another's code), its shaders held
# to the list once built, then installed, held to its lists and packed.
# Its want holds libdrm's and the tools', and the root's manifest's
# digest.
FLAVORS += nctx-mesa
FLAVOR_DIR_nctx-mesa = $(NCTX)
FLAVOR_LIB_nctx-mesa = mesa
FLAVOR_OWN_nctx-mesa = patched
FLAVOR_ENV_nctx-mesa = SOURCE_DATE_EPOCH=0 LDFLAGS='-Wl,-rpath,$(NCTX_RUN) \
	-Wl,--enable-new-dtags -Wl,--exclude-libs,libdrm.a'
FLAVOR_MAKE_ENV_nctx-mesa = SOURCE_DATE_EPOCH=0
FLAVOR_OPTS_nctx-mesa = $(NCTX_OPTS)
FLAVOR_WANT_nctx-mesa = $(NCTX_VER) $(NCTX_LIBS) root \
	$(shell sha256sum $(NCTX_ROOT) 2>/dev/null | cut -c1-64)
FLAVOR_WANT_DEPS_nctx-mesa = $(OUT)/libdrm.want $(CLC_WANT)
FLAVOR_ORDER_nctx-mesa = $(CLC_STAMP) $(OUT)/libdrm.stamp
FLAVOR_BUILD_DEPS_nctx-mesa = $(NCTX_SHADERS) $(SHADER_SUMS)
FLAVOR_INSTALL_DEPS_nctx-mesa = $(NCTX_NEEDED) $(NCTX_SYMVERS)
define PRE_CONFIGURE_nctx-mesa
	@[ -s $(NCTX_ROOT) ] || { echo "agent: nctx-mesa: no $(NCTX_ROOT)," \
	    "the glibc root's manifest" >&2; exit 1; }
	printf '%s\n' '$(NCTX_VER)' > $(NCTX)/src/mesa-$(VER_mesa)/VERSION
endef
POST_BUILD_nctx-mesa = $(NCTX_SHADER_CHECK)
define DO_INSTALL_nctx-mesa
	rm -rf $(NCTX)/dest $(NCTX)/tree
	@DESTDIR=$(NCTX)/dest ninja -C $(NCTX)/build install \
	    > $(NCTX)/install.log 2>&1 || { echo "agent: install of" \
	    "nctx-mesa failed: see $(NCTX)/install.log" >&2; exit 1; }
	@for f in $(NCTX_LIBS); do \
		[ -f $(NCTX)/dest/usr/lib/$$f ] && \
		    [ ! -h $(NCTX)/dest/usr/lib/$$f ] || { echo "agent:" \
		    "nctx-mesa: no file $$f" >&2; exit 1; }; \
		[ "$$(readelf -d $(NCTX)/dest/usr/lib/$$f | sed -n \
		    's/.*(RUNPATH).*\[\(.*\)\]/\1/p')" = '$(NCTX_RUN)' ] || \
		    { echo "agent: nctx-mesa: $$f's DT_RUNPATH is not" \
		    "$(NCTX_RUN)" >&2; exit 1; }; \
		! nm -D --defined-only $(NCTX)/dest/usr/lib/$$f | \
		    awk '{ print $$3 }' | grep -q '^drm' || { echo "agent:" \
		    "nctx-mesa: $$f gives libdrm's names to the" \
		    "process" >&2; exit 1; }; \
	done
	@$(call nctx_needed,$(NCTX)/dest/usr/lib) > $(NCTX)/needed.got
	@cmp -s $(NCTX)/needed.got $(NCTX_NEEDED) || { echo "agent:" \
	    "nctx-mesa: its system libraries are not $(notdir \
	    $(NCTX_NEEDED))'s (< the list's, > the build's):" >&2; \
	    diff $(NCTX_NEEDED) $(NCTX)/needed.got >&2; exit 1; }
	@$(call nctx_symvers,$(NCTX)/dest/usr/lib,$(NCTX)/needed.got) \
	    > $(NCTX)/symvers.got
	@cmp -s $(NCTX)/symvers.got $(NCTX_SYMVERS) || { echo "agent:" \
	    "nctx-mesa: the versions it needs are not $(notdir \
	    $(NCTX_SYMVERS))'s (< the list's, > the build's):" >&2; \
	    diff $(NCTX_SYMVERS) $(NCTX)/symvers.got >&2; exit 1; }
	mkdir -p $(NCTX)/tree/nctx-mesa/lib/gbm $(NCTX)/tree/nctx-mesa/lib/dri
	for f in $(NCTX_LIBS); do \
		install -m 0755 $(NCTX)/dest/usr/lib/$$f \
		    $(NCTX)/tree/nctx-mesa/lib/$$f && \
		strip --strip-unneeded \
		    $(NCTX)/tree/nctx-mesa/lib/$$f || exit 1; \
	done
	install -m 0644 $(NCTX_NEEDED) $(NCTX)/tree/nctx-mesa/needed
	install -m 0644 $(NCTX_SYMVERS) $(NCTX)/tree/nctx-mesa/symvers
	awk '$$1 ~ /^glibc-[0-9]/ { print $$1 }' $(NCTX_ROOT) \
	    > $(NCTX)/tree/nctx-mesa/glibc
	@[ -s $(NCTX)/tree/nctx-mesa/glibc ] || { echo "agent: nctx-mesa:" \
	    "no glibc in $(NCTX_ROOT)" >&2; exit 1; }
	chmod 0755 $(NCTX)/tree/nctx-mesa $(NCTX)/tree/nctx-mesa/lib \
	    $(NCTX)/tree/nctx-mesa/lib/gbm $(NCTX)/tree/nctx-mesa/lib/dri
	find $(NCTX)/tree -exec touch -h -d @0 {} +
	cd $(NCTX)/tree && find nctx-mesa | LC_ALL=C sort | \
	    cpio -o -H newc -R 0:0 --reproducible --quiet | \
	    zstd -q -19 -T1 > $(NCTX_CPIO).tmp
	mv $(NCTX_CPIO).tmp $(NCTX_CPIO)
	cp $(NCTX_ROOT) $(NCTX)/nctx-mesa-$(VER_mesa).manifest
	@echo "agent: nctx-mesa $(NCTX_VER): $$(wc -c < $(NCTX_CPIO)) bytes," \
	    "$$(find $(NCTX)/tree -type f -exec cat {} + | wc -c) unpacked"
endef
# What the hooks call is theirs too.
FLAVOR_TEXT_nctx-mesa = $(value NCTX_SHADER_CHECK) $(value nctx_needed) \
	$(value nctx_symvers)

nctx-mesa: $(NCTX_STAMP)

# The shader check alone, on an overlay build already in $(NCTX)/build
# (test_build).
nctx-shaders:
	$(NCTX_SHADER_CHECK)
endif

# --- each library: its tarball, its stamp, its build -------------------------

# The tarball, held to its pin: fetched to a temporary and kept only at the
# pin's digest, and a cached one checked again before it is built.  The
# temporary is the fetch's own, as two trees may fetch one tarball at
# once; the tarball readable by the build's uid in a root.
define lib_fetch
$(TAR_$(1)):
	@mkdir -p $$(@D)
	@echo "agent: fetching $(1)-$(VER_$(1))"
	@t=$$$$(mktemp $$@.XXXXXX) && { curl -fsSL --retry 3 --retry-all-errors \
	    --proto '=https' --proto-redir '=https' -o $$$$t $(URL_$(1)) || { rm -f $$$$t; \
	    echo "agent: cannot fetch $(URL_$(1))" >&2; exit 1; }; } && \
	    got=$$$$(sha256sum $$$$t | cut -d' ' -f1) && \
	    { [ "$$$$got" = "$(SHA_$(1))" ] || { rm -f $$$$t; echo "agent:" \
	    "$$(@F) hash mismatch: $$$$got" >&2; exit 1; }; } && \
	    chmod 0644 $$$$t && mv $$$$t $$@
endef

# A library is built as a port is (OpenBSD's bsd.port.mk): its source
# is its work directory, WRKSRC, unpacked from its tarball, patched and
# checked; each phase that ends leaves a cookie in it (.unpacked,
# .configured, .built), so a make after a failure goes on from the phase
# that failed, and a source gone takes its cookies with it.  The phases
# are the same for every library; STYLE_<name> names how it configures,
# builds and installs (DO_CONFIGURE_<style>, DO_BUILD_<style>,
# DO_INSTALL_<style>), and a library's own steps are its hooks
# (POST_EXTRACT_<name>, POST_PATCH_<name>, POST_BUILD_<name>,
# POST_INSTALL_<name>).  The install is the stamp beside the source: into
# a stage of its own (DESTDIR), listed in $(OUT)/<name>.files and then
# copied into the prefix, so two libraries installing at once each list
# their own files alone.  The stamp stands only while all of its files
# are there (mk/prefix.mk); gone, the install alone runs again.
WRKSRC = $(SRC)/$(NAME)-$(VER)

STYLE_mtdev = gnu
STYLE_libressl = gnu
STYLE_libnl = gnu
STYLE_libudev-zero = make
STYLE_wpa_supplicant = wpa
STYLE_liburcu = gnu
STYLE_util-linux = gnu
STYLE_xfsprogs = xfs
STYLES = meson gnu make wpa xfs
$(foreach n,$(NAMES),$(if $(STYLE_$(n)),,$(eval STYLE_$(n) := meson)))
$(foreach n,$(NAMES),$(if $(filter $(STYLES),$(STYLE_$(n))),,\
	$(error mk/agent.mk: STYLE_$(n): '$(STYLE_$(n))' is not one of \
	$(STYLES))))
# A plain Makefile's targets: what it builds, then what installs it.
ALL_TARGET_libudev-zero = libudev.a libudev.pc
INSTALL_TARGET_libudev-zero = install-static

# The source: held to its pin and unpacked to one directory under SRC
# (through its own .extract-<name>: libraries unpack at once), the
# extract; then its POST_EXTRACT hook, its patch, its POST_PATCH hook.
# <name>.unpacked runs it; alone, it gives the host's tests a library's
# source, nothing built ($(OUT)/<name>.src, below).
define LIB_EXTRACT
	@got=$$(sha256sum $(TAR) | cut -d' ' -f1); [ "$$got" = "$(SHA)" ] || \
	    { echo "agent: $(notdir $(TAR)) hash mismatch: $$got" >&2; exit 1; }
	rm -rf $(SRC)/$(NAME)-[0-9]* $(SRC)/.extract-$(NAME)
	mkdir -p $(SRC)/.extract-$(NAME)
	tar -C $(SRC)/.extract-$(NAME) -xf $(TAR)
	top=$$(ls -1 $(SRC)/.extract-$(NAME)); \
	[ -n "$$top" ] && [ $$(echo "$$top" | wc -l) -eq 1 ] || \
	    { echo "agent: $(notdir $(TAR)) does not unpack to one directory" >&2; \
	    exit 1; }; \
	mv "$(SRC)/.extract-$(NAME)/$$top" $(WRKSRC) && \
	    rmdir $(SRC)/.extract-$(NAME)
endef

define LIB_SRC
	$(LIB_EXTRACT)
	$(POST_EXTRACT_$(NAME))
	if [ -n "$(PATCH)" ]; then \
		patch -p1 -N -s -F0 --no-backup-if-mismatch \
		    -d $(WRKSRC) < "$(PATCH)" || \
		    { echo "agent: $(notdir $(PATCH)) does not apply to" \
		    "$(NAME)-$(VER)" >&2; exit 1; }; \
	fi
	$(POST_PATCH_$(NAME))
endef

# The configure takes the files of the library's last install out of the
# prefix first, so no file of an older version is left for a neighbor to
# find.
define LIB_CONF
	rm -f $@ $(OUT)/$(NAME).stamp
	mkdir -p $(PREFIX)
	if [ -f $(OUT)/$(NAME).files ]; then \
		( cd $(PREFIX) && tr '\n' '\0' | xargs -0 -r rm -f ) \
		    < $(OUT)/$(NAME).files; \
	fi
	rm -f $(OUT)/$(NAME).files
	@echo "agent: configuring $(NAME)-$(VER)"
	$(DO_CONFIGURE_$(STYLE_$(NAME)))
	cp $(WANT) $@
endef

define LIB_MAKE
	rm -f $@
	@echo "agent: building $(NAME)-$(VER)"
	$(DO_BUILD_$(STYLE_$(NAME)))
	$(POST_BUILD_$(NAME))
	cp $(WANT) $@
endef

define LIB_INSTALL
	rm -f $@
	@case '$(STAGE)' in $(OUT)/stage/?*) ;; *) echo "agent: $(NAME):" \
	    "the stage '$(STAGE)' is not a directory under $(OUT)/stage:" \
	    "nothing removed" >&2; exit 1 ;; esac
	rm -rf $(STAGE)
	@echo "agent: installing $(NAME)-$(VER)"
	$(DO_INSTALL_$(STYLE_$(NAME)))
	$(POST_INSTALL_$(NAME))
	@[ -d $(STAGE)$(PREFIX) ] && \
	    [ -z "$$(find $(STAGE) ! -type d ! -path '$(STAGE)$(PREFIX)/*' | \
	    head -n 1)" ] || { echo "agent: $(NAME): its install put files" \
	    "outside the prefix, or none in it" >&2; exit 1; }
	@( cd $(STAGE)$(PREFIX) && find . ! -type d ) | \
	    sed 's|^\./||' | LC_ALL=C sort > $(OUT)/$(NAME).files.new
	@[ -s $(OUT)/$(NAME).files.new ] || \
	    { echo "agent: $(NAME): its install put nothing in the" \
	    "prefix" >&2; exit 1; }
	@! grep -q '[[:space:]*?[%]' $(OUT)/$(NAME).files.new || \
	    { echo "agent: $(NAME): a file it installed has a space, a" \
	    "glob character or a % in its name, which its list cannot" \
	    "hold" >&2; exit 1; }
	cp -PR $(STAGE)$(PREFIX)/. $(PREFIX)/
	rm -rf $(STAGE)
	mv $(OUT)/$(NAME).files.new $(OUT)/$(NAME).files
	cp $(WANT) $@
endef
RECIPE_SUM := $(shell printf '%s' '$(subst ','\'',$(value LIB_EXTRACT) $(value LIB_SRC) \
	$(value LIB_CONF) $(value LIB_MAKE) $(value LIB_INSTALL))' | \
	sha256sum | cut -c1-16)

# --- the styles ---------------------------------------------------------------

# A library's own make, and ninja, take their jobs from this make's
# jobserver, so libraries built at once share its -j and do not each
# start one of their own.  Our command line is not theirs: its variables
# would override their makefiles' own.
MAKEOVERRIDES =

define DO_CONFIGURE_meson
	rm -rf $(WRKSRC)/build-static
	@meson setup $(WRKSRC)/build-static $(WRKSRC) $(COMMON) $(OPTS) \
	    > $(OUT)/$(NAME).setup.log 2>&1 || \
	    { echo "agent: meson setup $(NAME) failed: see" \
	    "$(OUT)/$(NAME).setup.log" >&2; exit 1; }
endef
define DO_BUILD_meson
	@ninja -C $(WRKSRC)/build-static > $(OUT)/$(NAME).build.log 2>&1 || \
	    { echo "agent: build of $(NAME) failed: see" \
	    "$(OUT)/$(NAME).build.log" >&2; exit 1; }
endef
define DO_INSTALL_meson
	@DESTDIR=$(STAGE) ninja -C $(WRKSRC)/build-static install \
	    > $(OUT)/$(NAME).install.log 2>&1 || \
	    { echo "agent: install of $(NAME) failed: see" \
	    "$(OUT)/$(NAME).install.log" >&2; exit 1; }
endef

define DO_CONFIGURE_gnu
	@( cd $(WRKSRC) && { [ -x ./configure ] || ./autogen.sh; } && \
	  ./configure --prefix=$(PREFIX) --libdir=$(PREFIX)/lib \
	      --enable-static --disable-shared $(OPTS) ) \
	  > $(OUT)/$(NAME).setup.log 2>&1 || \
	    { echo "agent: configure of $(NAME) failed: see" \
	    "$(OUT)/$(NAME).setup.log" >&2; exit 1; }
endef
define DO_BUILD_gnu
	@( cd $(WRKSRC) && $(MAKE) ) > $(OUT)/$(NAME).build.log 2>&1 || \
	    { echo "agent: autotools build of $(NAME) failed: see" \
	    "$(OUT)/$(NAME).build.log" >&2; exit 1; }
endef
define DO_INSTALL_gnu
	@( cd $(WRKSRC) && $(MAKE) install DESTDIR=$(STAGE) ) \
	    > $(OUT)/$(NAME).install.log 2>&1 || \
	    { echo "agent: install of $(NAME) failed: see" \
	    "$(OUT)/$(NAME).install.log" >&2; exit 1; }
endef

# A plain Makefile: nothing to configure, ALL_TARGET_<name> built, then
# INSTALL_TARGET_<name> run, each with the prefix.
define DO_CONFIGURE_make
	@[ -f $(WRKSRC)/Makefile ] || { echo "agent: $(NAME): no Makefile" \
	    "in the source" >&2; exit 1; }
endef
define DO_BUILD_make
	@( cd $(WRKSRC) && $(MAKE) PREFIX=$(PREFIX) \
	  LIBDIR=$(PREFIX)/lib $(ALL_TARGET_$(NAME)) ) \
	  > $(OUT)/$(NAME).build.log 2>&1 || \
	    { echo "agent: build of $(NAME) failed: see" \
	    "$(OUT)/$(NAME).build.log" >&2; exit 1; }
endef
define DO_INSTALL_make
	@( cd $(WRKSRC) && $(MAKE) PREFIX=$(PREFIX) LIBDIR=$(PREFIX)/lib \
	  DESTDIR=$(STAGE) $(INSTALL_TARGET_$(NAME)) ) \
	  > $(OUT)/$(NAME).install.log 2>&1 || \
	    { echo "agent: install of $(NAME) failed: see" \
	    "$(OUT)/$(NAME).install.log" >&2; exit 1; }
endef

# The supplicant: its own .config (wpa_supplicant.config beside the
# pins), its own make, the one program installed.
define DO_CONFIGURE_wpa
	cp $(dir $(PINS))wpa_supplicant.config $(WRKSRC)/wpa_supplicant/.config
endef
define DO_BUILD_wpa
	@( cd $(WRKSRC)/wpa_supplicant && $(MAKE) \
	  EXTRA_CFLAGS="-fPIE -I$(PREFIX)/include" \
	  LDFLAGS="-static-pie -L$(PREFIX)/lib" \
	  PKG_CONFIG="pkg-config --static" wpa_supplicant ) \
	  > $(OUT)/$(NAME).build.log 2>&1 || \
	    { echo "agent: build of wpa_supplicant failed: see" \
	    "$(OUT)/$(NAME).build.log" >&2; exit 1; }
endef
define DO_INSTALL_wpa
	install -D -m 0755 $(WRKSRC)/wpa_supplicant/wpa_supplicant \
	    $(STAGE)$(PREFIX)/sbin/wpa_supplicant
endef

# xfsprogs: configured as autotools are, its headers, then mkfs and the
# libraries it links alone, by its own make, libtool linking it whole
# static; the one program installed (the kernel's copy holds it static).
define DO_CONFIGURE_xfs
	$(DO_CONFIGURE_gnu)
endef
define DO_BUILD_xfs
	@( cd $(WRKSRC) && $(MAKE) headers && \
	  $(MAKE) mkfs LLDFLAGS=-all-static ) \
	  > $(OUT)/$(NAME).build.log 2>&1 || \
	    { echo "agent: build of xfsprogs failed: see" \
	    "$(OUT)/$(NAME).build.log" >&2; exit 1; }
endef
define DO_INSTALL_xfs
	install -D -m 0755 $(WRKSRC)/mkfs/mkfs.xfs \
	    $(STAGE)$(PREFIX)/sbin/mkfs.xfs
endef

# A style's text is in the want of each library of that style: a change
# to it builds those again, and no other.  A phase that is another
# style's ($(DO_CONFIGURE_gnu) in DO_CONFIGURE_xfs) has that phase's text
# in its sum, and no more of that style's.
style_text = $(value DO_CONFIGURE_$(1)) $(value DO_BUILD_$(1)) \
	$(value DO_INSTALL_$(1))
style_uses = $(strip $(foreach v,$(filter DO_%,$(.VARIABLES)),$(if \
	$(findstring $$($(v)),$(call style_text,$(1))),$(value $(v)))))
style_sum = $(shell printf '%s' '$(subst ','\'',$(call style_text,$(1))$(call \
	style_uses,$(1)))' | sha256sum | cut -c1-16)
$(foreach s,$(STYLES),$(eval STYLE_SUM_$(s) := $(call style_sum,$(s))))

# --- the hooks ----------------------------------------------------------------

# libinput's shared library made static.
define POST_EXTRACT_libinput
	grep -q "shared_library('input'," $(WRKSRC)/meson.build || \
	    { echo "agent: libinput: shared_library('input',) not found" \
	    "to patch (upstream changed?)" >&2; exit 1; }
	sed -i "s/shared_library('input',/library('input',/" \
	    $(WRKSRC)/meson.build
endef

# Each line of mesa.patch the build depends on, in the patched source.
define POST_PATCH_mesa
	@grep -q 'read_async && iris_bo_is_imported(bo) && !written' \
	    $(WRKSRC)/$(IRIS_SUBMIT) || \
	    { echo "agent: mesa: $(IRIS_SUBMIT) lacks the read-async" \
	    "line (bin/swm-wl/mesa.patch lost it?)" >&2; exit 1; }
	@for f in $(ANV_PERSIST); do \
		grep -q 'I915_CONTEXT_PARAM_PERSISTENCE' $(WRKSRC)/$$f || \
		    { echo "agent: mesa: $$f lacks anv's" \
		    "non-persistent context (mesa.patch lost" \
		    "it?)" >&2; exit 1; }; \
	done
	@grep -q '\.addr = addr,' $(WRKSRC)/$(BUILD_ID) || \
	    { echo "agent: mesa: $(BUILD_ID) lacks the build id by" \
	    "address (mesa.patch lost it?)" >&2; exit 1; }
	@grep -qF "['125', []], ['200', isl_gfx20_files]," \
	    $(WRKSRC)/$(ISL_ONCE) && \
	    grep -qF "['300', []], ['350', []]]" $(WRKSRC)/$(ISL_ONCE) || \
	    { echo "agent: mesa: $(ISL_ONCE) builds isl_gfx12.c or" \
	    "isl_gfx20.c for more than one generation (mesa.patch" \
	    "lost it?)" >&2; exit 1; }
endef

# What mesa_clc, vtn_bindgen2 and glslangValidator made, held to
# mesa-shaders.sha256; then isl's files that mesa.patch builds for one
# generation, each built again for the others (ISL_SAME).
define POST_BUILD_mesa
	@got=$$(cd $(WRKSRC)/build-static && awk '/^build /{ b = $$0 } \
	    /COMMAND = .*(mesa_clc|vtn_bindgen2|glslang)/{ \
	    sub(/^build /, "", b); sub(/:.*/, "", b); print b }' \
	    build.ninja | tr ' ' '\n' | grep . | LC_ALL=C sort | \
	    xargs sha256sum); \
	[ -n "$$got" ] && printf '%s\n' "$$got" | \
	    cmp -s - $(SHADER_SUMS) || \
	    { printf '%s\n' "$$got" > $(OUT)/mesa-shaders.got; \
	    echo "agent: what mesa_clc, vtn_bindgen2 and" \
	    "glslangValidator made differs from" \
	    "mesa-shaders.sha256 (see" \
	    "$(OUT)/mesa-shaders.got): not the LLVM or" \
	    "glslang pinned, or a new shader" \
	    >&2; exit 1; }
	@d=$(WRKSRC); for t in $(ISL_SAME); do \
		set -- $$(echo $$t | tr : ' '); \
		o=src/intel/isl/libisl_per_hw_ver$$1.a.p/$$3.c.o; \
		x=$(OUT)/$$3.gfx$$2.o; \
		c=$$(ninja -C $$d/build-static -t commands $$o | \
		    tail -n 1 | sed \
		    -e "s| -DGFX_VERx10=$$1 | -DGFX_VERx10=$$2 |" \
		    -e "s| -MD -MQ $$o -MF $$o.d | |" \
		    -e "s| -o $$o -c | -o $$x -c |"); \
		case "$$c" in \
		*" -MF "*) c= ;; \
		*" -DGFX_VERx10=$$2 "*"-o $$x -c "*) ;; \
		*) c= ;; \
		esac; \
		[ -n "$$c" ] || \
		    { echo "agent: mesa: ninja's command for" \
		    "$$o is not one to build again for" \
		    "gfx$$2 (ISL_SAME)" >&2; exit 1; }; \
		rm -f $$x; \
		( cd $$d/build-static && eval "$$c" ) && \
		    cmp -s $$d/build-static/$$o $$x || \
		    { echo "agent: mesa: $$3.c built for" \
		    "gfx$$2 differs from its gfx$$1 build:" \
		    "it depends on the generation, and" \
		    "mesa.patch builds it for gfx$$1 alone" \
		    "(ISL_SAME)" >&2; exit 1; }; \
		rm -f $$x; \
	done
endef

# Each backported commit's line and each change of virglrenderer.patch's
# own, in the patched source; then the lines that name memory a guest
# maps, held to virglrenderer.audit, each keyed to one of
# virgl-audit.keys.
define POST_PATCH_virglrenderer
	@printf '%s\n' '$(VIRGL_LINES)' | tr ' ' '\n' | grep . | \
	    while IFS=: read -r what f line; do \
		line=$$(printf '%s' "$$line" | tr @ ' '); \
		tr '\n' '^' < $(WRKSRC)/$$f | grep -qF -- "$$line" || \
		    { echo "agent: virglrenderer: $$f lacks" \
		    "$$what's line (virglrenderer.patch" \
		    "lost it?): $$line" >&2; exit 1; }; \
	done
	@( cd $(WRKSRC) && \
	    grep -rnE '$(VIRGL_AUDIT_RE)' --include='*.[ch]' src ) | \
	    grep -vE '$(VIRGL_AUDIT_SKIP)' | \
	    sed -e 's/^\([^:]*:[0-9]*\):[[:space:]]*/\1	/' \
	    -e 's/[[:space:]]*$$//' | \
	    LC_ALL=C sort > $(SRC)/audit.got
	@grep -v '^#' $(VIRGL_AUDIT) | grep . | cut -f2- | \
	    LC_ALL=C sort > $(SRC)/audit.want
	@diff $(SRC)/audit.want $(SRC)/audit.got > $(SRC)/audit.diff || \
	    { echo "agent: virglrenderer: the lines that name memory" \
	    "a guest maps are not $(notdir $(VIRGL_AUDIT))'s (<" \
	    "the pin's, > the source's): read each and key it" >&2; \
	    cat $(SRC)/audit.diff >&2; exit 1; }
	@grep -v '^#' $(VIRGL_AUDIT) | grep . | cut -f1 | sort -u | \
	    grep -vxF $(addprefix -e ,$(VIRGL_AUDIT_KEYS)) \
	    > $(SRC)/audit.keys || [ $$? -eq 1 ]
	@[ ! -s $(SRC)/audit.keys ] || { echo "agent: virglrenderer:" \
	    "$(notdir $(VIRGL_AUDIT)) keys lines to no key of" \
	    "$(notdir $(VIRGL_AUDIT_KEYFILE)):" >&2; \
	    cat $(SRC)/audit.keys >&2; exit 1; }
	rm -f $(SRC)/audit.got $(SRC)/audit.want $(SRC)/audit.diff \
	    $(SRC)/audit.keys
endef

# libudev-zero's library and its .pc, held to be in its install.
define POST_INSTALL_libudev-zero
	@[ -f $(STAGE)$(PREFIX)/lib/libudev.a ] && \
	    [ -f $(STAGE)$(PREFIX)/lib/pkgconfig/libudev.pc ] || \
	    { echo "agent: libudev-zero: libudev.a or libudev.pc missing" \
	    "from its install after install-static" >&2; exit 1; }
endef

# A library's hooks are in its want: a change to one builds that library
# again, and the ones built against it.
hook_text = $(foreach h,EXTRACT PATCH BUILD INSTALL,$(value POST_$(h)_$(1)))
hook_sum = $(if $(strip $(call hook_text,$(1))),hooks $(shell printf '%s' \
	'$(subst ','\'',$(call hook_text,$(1)))' | sha256sum | cut -c1-16))

# What a library is built from, by content: its pin, its options, the
# phases' text, its style's, its hooks', and the wants of the libraries
# it builds against, a line each, as a port depends on a package's
# version and not on when it was installed.  Rewritten only when it
# changes, so a library built again from what it was built from builds
# nothing against it again.
define lib_want
$(OUT)/$(1).want: agent-want $(WANT_DEPS_$(1)) \
    $(patsubst %,$(OUT)/%.want,$(filter $(NAMES),$(LIBS_$(1))))
	@mkdir -p $$(@D)
	@{ printf '%s\n' '$(VER_$(1)) $(SHA_$(1)) $(OPT_$(1)) $(COMMON) $(CFLAGS) $(RECIPE_SUM) $(STYLE_$(1)) $(STYLE_SUM_$(STYLE_$(1))) $(call hook_sum,$(1)) $(PSUM_$(1)) $(WANT_$(1))'; \
	    cat /dev/null $$(filter %.want,$$^); } > $$@.new && \
	    { cmp -s $$@.new $$@ && rm -f $$@.new || mv $$@.new $$@; }
endef

# The phases: the unpack needs the want, its tarball, and, order alone,
# the libraries it builds against installed (their wants are in its
# own) and its DEPS_<name>; the build needs what its POST_BUILD hook
# reads (BUILD_DEPS_<name>).  ONLY_PINS builds against what it names.
define lib_stamp
$(SRC)/$(1)-$(VER_$(1))/.unpacked $(SRC)/$(1)-$(VER_$(1))/.configured \
    $(SRC)/$(1)-$(VER_$(1))/.built $(OUT)/$(1).stamp: NAME = $(1)
$(SRC)/$(1)-$(VER_$(1))/.unpacked $(SRC)/$(1)-$(VER_$(1))/.configured \
    $(SRC)/$(1)-$(VER_$(1))/.built $(OUT)/$(1).stamp: VER = $(VER_$(1))
$(SRC)/$(1)-$(VER_$(1))/.unpacked $(SRC)/$(1)-$(VER_$(1))/.configured \
    $(SRC)/$(1)-$(VER_$(1))/.built $(OUT)/$(1).stamp: WANT = $(OUT)/$(1).want
$(SRC)/$(1)-$(VER_$(1))/.unpacked: SHA = $(SHA_$(1))
$(SRC)/$(1)-$(VER_$(1))/.unpacked: TAR = $(TAR_$(1))
$(SRC)/$(1)-$(VER_$(1))/.unpacked: PATCH = $(PATCH_$(1))
$(SRC)/$(1)-$(VER_$(1))/.configured: OPTS = $(OPT_$(1))
$(OUT)/$(1).stamp: STAGE = $(OUT)/stage/$(1)
$(SRC)/$(1)-$(VER_$(1))/.unpacked: $(OUT)/$(1).want | $(TAR_$(1)) \
    $(TOOLS_OK) $(DEPS_$(1)) \
    $(patsubst %,$(OUT)/%.stamp,$(filter $(NAMES),$(LIBS_$(1))))
	$$(LIB_SRC)
	cp $$(WANT) $$@
$(SRC)/$(1)-$(VER_$(1))/.configured: $(SRC)/$(1)-$(VER_$(1))/.unpacked
	$$(LIB_CONF)
$(SRC)/$(1)-$(VER_$(1))/.built: $(SRC)/$(1)-$(VER_$(1))/.configured \
    $(BUILD_DEPS_$(1))
	$$(LIB_MAKE)
$(OUT)/$(1).stamp: $(SRC)/$(1)-$(VER_$(1))/.built
	$$(LIB_INSTALL)
endef

# A library's source alone, for a test the host builds itself
# (regress/fuzz_vkr_cs compiles vkr's decoder from virglrenderer's):
# fetched, unpacked, patched and checked as its build has it, under
# $(OUT)/host-src, nothing built and nothing installed.  Made again when
# what it is built from changes.
define lib_src
$(OUT)/$(1).src: NAME = $(1)
$(OUT)/$(1).src: VER = $(VER_$(1))
$(OUT)/$(1).src: SHA = $(SHA_$(1))
$(OUT)/$(1).src: TAR = $(TAR_$(1))
$(OUT)/$(1).src: PATCH = $(PATCH_$(1))
$(OUT)/$(1).src: SRC = $(OUT)/host-src
$(OUT)/$(1).src: $(OUT)/$(1).want | $(TAR_$(1))
	$$(LIB_SRC)
	cp $(OUT)/$(1).want $$@
endef

$(foreach n,$(NAMES),$(eval $(call lib_fetch,$(n))))
# The tarballs alone: the top Makefile fetches them on the host, as the
# user, before a root's build sees them read-only.
fetch: $(foreach n,$(NAMES),$(TAR_$(n)))
$(foreach n,$(NAMES),$(eval $(call lib_want,$(n))))
$(foreach n,$(NAMES),$(eval $(call lib_src,$(n))))
$(foreach n,$(NAMES),$(eval $(call lib_stamp,$(n))))

# A library whose stamp stands while what it installed is gone from the
# prefix builds again, and the ones built against it with it.
include $(TOP)/mk/prefix.mk
GONE := $(call prefix_gone,$(OUT),$(NAMES))
$(foreach n,$(GONE),$(eval $(OUT)/$(n).stamp: agent-gone))
agent-gone:

STACK = $(patsubst %,$(OUT)/%.stamp,$(NAMES))

# --- the stack ----------------------------------------------------------------

all: $(STACK)
	@[ -x $(PREFIX)/bin/wayland-scanner ] || \
	    { echo "agent: no wayland-scanner in the prefix" >&2; exit 1; }
	@echo "agent: dom0 static stack built at $(PREFIX)"

# --- wlroots again, for swm-wl: no renderer, no allocator --------------------

# A flavor of wlroots: the patched source as the stack built it, built
# again with no renderer and no allocator named: wlroots then builds pixman,
# dumb buffers and shared memory alone, which it always builds, and no
# EGL, GBM or GLES2, so nothing of Mesa's.  Installed in a prefix of its
# own, which swm-wl's static link reads before the stack's
# (bin/swm-wl/Makefile); the agent and swm-screen keep the stack's GLES2
# wlroots.  Its pkg-config file and its config.h are held to that: no
# EGL, GBM or GLES2 named, no renderer on.
WLR_PIX = $(OUT)/wlr-pixman
WLR_PIX_PREFIX = $(WLR_PIX)/prefix
OPT_wlroots_pixman = $(filter-out -Drenderers=% -Dallocators=%,\
	$(OPT_wlroots)) -Drenderers=[] -Dallocators=[]
WLR_PIX_CONFIG = $(WLR_PIX_PREFIX)/include/wlroots-$(basename \
	$(VER_wlroots))/wlr/config.h
ifneq ($(filter wlroots,$(NAMES)),)
FLAVORS += wlr-pixman
endif
FLAVOR_DIR_wlr-pixman = $(WLR_PIX)
FLAVOR_LIB_wlr-pixman = wlroots
FLAVOR_OPTS_wlr-pixman = \
	$(subst --prefix=$(PREFIX),--prefix=$(WLR_PIX_PREFIX),$(COMMON)) \
	$(OPT_wlroots_pixman)
define DO_INSTALL_wlr-pixman
	rm -rf $(WLR_PIX_PREFIX)
	@ninja -C $(WLR_PIX)/build install > $(WLR_PIX)/install.log 2>&1 || \
	    { echo "agent: install of wlr-pixman failed: see" \
	    "$(WLR_PIX)/install.log" >&2; exit 1; }
	@! grep -E '^(Requires|Libs)' \
	    $(WLR_PIX_PREFIX)/lib/pkgconfig/wlroots-*.pc | \
	    grep -qiE 'egl|gbm|glesv2' || \
	    { echo "agent: swm-wl's wlroots names EGL, GBM or GLES2" >&2; \
	    exit 1; }
	@grep -q 'define WLR_HAS_GLES2_RENDERER 0' $(WLR_PIX_CONFIG) && \
	    grep -q 'define WLR_HAS_GBM_ALLOCATOR 0' $(WLR_PIX_CONFIG) || \
	    { echo "agent: swm-wl's wlroots has GLES2 or GBM on" \
	    "($(WLR_PIX_CONFIG))" >&2; exit 1; }
endef
ifneq ($(filter wlroots,$(NAMES)),)
all: $(WLR_PIX)/.stamp
endif

# --- virglrenderer again, for the gfx VM's vmm-gfx ---------------------------

# A flavor of virglrenderer: the patched source as the stack built it,
# built again with the gfx VM's options, not installed:
# bin/vmm-gfx/Makefile links it into the gfx VM's vmm-gfx, and dom0's
# vmm-gfx never has its lines.
GFXVM_V = $(OUT)/gfxvm-virgl
ifneq ($(filter virglrenderer,$(NAMES)),)
FLAVORS += gfxvm-virgl
endif
FLAVOR_DIR_gfxvm-virgl = $(GFXVM_V)
FLAVOR_LIB_gfxvm-virgl = virglrenderer
FLAVOR_ENV_gfxvm-virgl = CFLAGS='$(CFLAGS) -DSWM_GFXVM'
FLAVOR_OPTS_gfxvm-virgl = $(COMMON) $(OPT_virglrenderer_gfxvm)
FLAVOR_TARGETS_gfxvm-virgl = src/libvirglrenderer.a
# The gfx VM is x86_64's (the top Makefile's KX86).
ifneq ($(filter virglrenderer,$(NAMES)),)
ifeq ($(shell uname -m),x86_64)
all: $(GFXVM_V)/.stamp
endif
endif

# --- flavors: a library built again, another way -----------------------------

# As a port's FLAVOR: a library's source built again in a work directory
# of its own, FLAVOR_DIR_<f>, a cookie a phase.  The source is the
# library's own, FLAVOR_LIB_<f>, once it is installed; or, with
# FLAVOR_OWN_<f> (patched or unpatched), its tarball unpacked again under
# the work directory.  Configured with meson (FLAVOR_ENV_<f>,
# FLAVOR_OPTS_<f>), built with ninja (FLAVOR_MAKE_ENV_<f>,
# FLAVOR_TARGETS_<f>), then installed by its DO_INSTALL hook, if it has
# one; its other hooks are POST_UNPACK (its own source unpacked),
# PRE_CONFIGURE and POST_BUILD.  Its want: the
# library's pin, the flavor's options, environment and targets, these
# phases' text, its hooks' (and FLAVOR_TEXT_<f>, what they call),
# FLAVOR_WANT_<f>, then the wants of its library, or, its own source,
# what that source is made from, and of FLAVOR_WANT_DEPS_<f>, a line
# each.  FLAVOR_ORDER_<f> is made first, by order alone.
fsrc = $(if $(FLAVOR_OWN_$(1)),$(FLAVOR_DIR_$(1))/src,$(SRC))/$(2)-$(VER_$(2))
fhook_text = $(foreach h,POST_UNPACK PRE_CONFIGURE POST_BUILD DO_INSTALL,\
	$(value $(h)_$(1))) $(FLAVOR_TEXT_$(1))
fhook_sum = $(shell printf '%s' '$(subst ','\'',$(call fhook_text,$(1)))' | \
	sha256sum | cut -c1-16)
fwant = $(1) $(VER_$(2)) $(SHA_$(2)) $(FLAVOR_OPTS_$(1)) \
	$(FLAVOR_ENV_$(1)) $(FLAVOR_MAKE_ENV_$(1)) $(FLAVOR_TARGETS_$(1)) \
	$(CFLAGS) $(FLAVOR_SUM) $(call fhook_sum,$(1)) \
	$(if $(filter patched,$(FLAVOR_OWN_$(1))),$(RECIPE_SUM) \
	$(PSUM_$(2)) $(call hook_sum,$(2))) $(FLAVOR_WANT_$(1))

define flavor_rules
$(FLAVOR_DIR_$(1))/.want: agent-want $(FLAVOR_WANT_DEPS_$(1)) \
    $(if $(FLAVOR_OWN_$(1)),,$(OUT)/$(2).want)
	@mkdir -p $$(@D)
	@{ printf '%s\n' '$(subst ','\'',$(call fwant,$(1),$(2)))'; \
	    cat /dev/null $$(filter %.want,$$^); } > $$@.new && \
	    { cmp -s $$@.new $$@ && rm -f $$@.new || mv $$@.new $$@; }
ifneq ($(FLAVOR_OWN_$(1)),)
$(FLAVOR_DIR_$(1))/.unpacked: private NAME = $(2)
$(FLAVOR_DIR_$(1))/.unpacked: private VER = $(VER_$(2))
$(FLAVOR_DIR_$(1))/.unpacked: private SHA = $(SHA_$(2))
$(FLAVOR_DIR_$(1))/.unpacked: private TAR = $(TAR_$(2))
$(FLAVOR_DIR_$(1))/.unpacked: private PATCH = \
    $(if $(filter patched,$(FLAVOR_OWN_$(1))),$(PATCH_$(2)))
$(FLAVOR_DIR_$(1))/.unpacked: private SRC = $(FLAVOR_DIR_$(1))/src
$(FLAVOR_DIR_$(1))/.unpacked: $(FLAVOR_DIR_$(1))/.want | $(TAR_$(2)) \
    $(TOOLS_OK) $(FLAVOR_ORDER_$(1))
	rm -f $$@
	$(if $(filter patched,$(FLAVOR_OWN_$(1))),$$(LIB_SRC),$$(LIB_EXTRACT))
	$$(POST_UNPACK_$(1))
	cp $$< $$@
$(FLAVOR_DIR_$(1))/.configured: $(FLAVOR_DIR_$(1))/.unpacked
else
$(FLAVOR_DIR_$(1))/.configured: $(FLAVOR_DIR_$(1))/.want | \
    $(OUT)/$(2).stamp $(FLAVOR_ORDER_$(1))
endif
	rm -rf $(FLAVOR_DIR_$(1))/build $$@
	@echo "agent: configuring $(1)"
	$$(PRE_CONFIGURE_$(1))
	@$(FLAVOR_ENV_$(1)) meson setup $(FLAVOR_DIR_$(1))/build \
	    $(call fsrc,$(1),$(2)) $(FLAVOR_OPTS_$(1)) \
	    > $(FLAVOR_DIR_$(1))/setup.log 2>&1 || { echo "agent: meson" \
	    "setup of $(1) failed: see $(FLAVOR_DIR_$(1))/setup.log" >&2; \
	    exit 1; }
	cp $(FLAVOR_DIR_$(1))/.want $$@
$(FLAVOR_DIR_$(1))/.built: $(FLAVOR_DIR_$(1))/.configured \
    $(FLAVOR_BUILD_DEPS_$(1))
	rm -f $$@
	@echo "agent: building $(1)"
	@$(FLAVOR_MAKE_ENV_$(1)) ninja -C $(FLAVOR_DIR_$(1))/build \
	    $(FLAVOR_TARGETS_$(1)) > $(FLAVOR_DIR_$(1))/build.log 2>&1 || \
	    { echo "agent: build of $(1) failed: see" \
	    "$(FLAVOR_DIR_$(1))/build.log" >&2; exit 1; }
	$$(POST_BUILD_$(1))
	cp $(FLAVOR_DIR_$(1))/.want $$@
$(FLAVOR_DIR_$(1))/.stamp: $(FLAVOR_DIR_$(1))/.built \
    $(FLAVOR_INSTALL_DEPS_$(1))
	rm -f $$@
	$(if $(value DO_INSTALL_$(1)),@echo "agent: installing $(1)")
	$$(DO_INSTALL_$(1))
	cp $(FLAVOR_DIR_$(1))/.want $$@
$(1): $(FLAVOR_DIR_$(1))/.stamp
endef
FLAVOR_SUM := $(shell printf '%s' '$(subst ','\'',$(value flavor_rules) \
	$(value fwant))' | sha256sum | cut -c1-16)

# --- virglrenderer again, for fuzz_vgfx_race ---------------------------------

# Flavors of virglrenderer (above): the patched source as the stack built
# it, built again with clang under ASan, UBSan and libFuzzer's coverage,
# the same options, not installed: bin/vmm-gfx/Makefile links it into
# fuzz_vgfx_race.  And once more for each line of FUZZ_UNDO, from a
# source of its own with that line alone undone, for the leg that proves
# the fuzzer finds what it fixed: unmap, the shared page's unmap sized as
# 1.3.0 sizes it, from a field of the page (9368c896); dupid,
# vkr_context_remove_object_locked freeing what the table holds under an
# object's id, the live object when the one removed is a duplicate the
# table refused (the patch's own).  Each is a file, its line, and what
# the line becomes.  And gfxvm, as the gfx VM's vmm-gfx has it (GFXVM_V's
# options and SWM_GFXVM, nothing undone), for the gfx VM's
# fuzz_vgfx_race.
FUZZ_V = $(OUT)/fuzz
FUZZ_BUILDS = asan unmap dupid gfxvm
FUZZ_UNDO = unmap dupid
FUZZ_FILE_unmap = src/drm/drm_context.c
FUZZ_FROM_unmap = munmap(dctx->shmem, dctx->blob_size);
FUZZ_TO_unmap = munmap(dctx->shmem, dctx->rsp_mem_sz + \
	dctx->shmem->rsp_mem_offset);
FUZZ_FILE_dupid = src/venus/vkr_context.h
FUZZ_FROM_dupid = if (likely(entry && entry->data == obj)) {
FUZZ_TO_dupid = if (likely(entry)) {
FUZZ_CFLAGS_gfxvm = -DSWM_GFXVM
FUZZ_OPT_gfxvm = $(OPT_virglrenderer_gfxvm)
# The line of FUZZ_UNDO's $(1) undone in its own source, once unpacked.
define fuzz_undo
	@f=$(FUZZ_V)/$(1)/src/virglrenderer-$(VER_virglrenderer)/$(FUZZ_FILE_$(1)); \
	    grep -qF '$(FUZZ_FROM_$(1))' $$f && \
	    sed -i 's/$(FUZZ_FROM_$(1))/$(FUZZ_TO_$(1))/' $$f && \
	    ! grep -qF '$(FUZZ_FROM_$(1))' $$f || \
	    { echo "agent: fuzz: $(1): its line not found to undo" >&2; \
	    exit 1; }
endef
define fuzz_flavor
FLAVORS += fuzz-$(1)
FLAVOR_DIR_fuzz-$(1) = $(FUZZ_V)/$(1)
FLAVOR_LIB_fuzz-$(1) = virglrenderer
FLAVOR_ENV_fuzz-$(1) = CC=clang CFLAGS='$(CFLAGS) $(FUZZ_CFLAGS_$(1)) \
	-fsanitize=fuzzer-no-link -fno-sanitize-recover=undefined'
FLAVOR_OPTS_fuzz-$(1) = --default-library=static --buildtype=release \
	--wrap-mode=nofallback -Dwerror=false \
	-Db_sanitize=address,undefined -Db_lundef=false \
	$(or $(FUZZ_OPT_$(1)),$(OPT_virglrenderer))
FLAVOR_TARGETS_fuzz-$(1) = src/libvirglrenderer.a
endef
# An undone line's build: its own source, the stack's patched one
# unpacked again, built against the stack's libraries as virglrenderer.
define fuzz_own
FLAVOR_OWN_fuzz-$(1) = patched
FLAVOR_ORDER_fuzz-$(1) = $(OUT)/virglrenderer.stamp
FLAVOR_WANT_DEPS_fuzz-$(1) = $(OUT)/virglrenderer.want
POST_UNPACK_fuzz-$(1) = $$(call fuzz_undo,$(1))
FLAVOR_TEXT_fuzz-$(1) = $$(value fuzz_undo) $(FUZZ_FILE_$(1)) \
	$(FUZZ_FROM_$(1)) $(FUZZ_TO_$(1))
endef
ifneq ($(filter virglrenderer,$(NAMES)),)
$(foreach b,$(FUZZ_BUILDS),$(eval $(call fuzz_flavor,$(b))))
$(foreach b,$(FUZZ_UNDO),$(eval $(call fuzz_own,$(b))))
endif
fuzz-virgl: $(foreach b,$(FUZZ_BUILDS),$(FUZZ_V)/$(b)/.stamp)

$(foreach f,$(FLAVORS),$(eval $(call flavor_rules,$(f),$(FLAVOR_LIB_$(f)))))

.PHONY: all agent-tools agent-want agent-gone fuzz-virgl gfxvm-virgl wlr-pixman nctx-mesa \
    nctx-shaders clc-host fetch
.DELETE_ON_ERROR:
