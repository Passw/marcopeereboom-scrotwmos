	    apt-get -y install foot fonts-terminus fonts-dejavu-core dbus \
	    zstd xz-utils bzip2 curl vim tmux rsync less || \
#!/bin/sh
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
# mkrootfs.sh -- create a rootfs for session isolation.
#
# Roots have flavors; flavors mean distros.  One rootfs serves any
# number of sessions and both isolation tiers (containers bind it,
# the VM tier builds a disk from it).  A container roots on it from the
# roots' store, /srv/<label> (doc/open-questions.html #open-rootfs-store):
# build it there, or bind it there.  The launcher makes nothing in a root,
# so its mount points are made here.
#
# Requires root.
#
# Usage:
#     sudo ./mkrootfs.sh [-f void|ubuntu|fedora] <target_dir> [extra_packages...]
#
# Examples:
#     sudo ./mkrootfs.sh /srv/base
#     sudo ./mkrootfs.sh /srv/browser firefox mesa-dri
#     sudo ./mkrootfs.sh -f ubuntu ~/scrotwmos-root-ubuntu foot
#     sudo ./mkrootfs.sh -f fedora ~/scrotwmos-root-fedora foot
#
# Environment (ubuntu flavor):
#     UBUNTU_RELEASE  release name (default: noble)
#     UBUNTU_MIRROR   archive mirror (default: https, arch-dependent)
#
# Environment (fedora flavor):
#     FEDORA_REGISTRY registry base (default: https://registry.fedoraproject.org)
#     FEDORA_IMAGE    image name (default: fedora)
#     FEDORA_TAG      tag or sha256: digest (default: latest)
#     FEDORA_ARCH     platform arch (default: amd64)
#

set -e
umask 022

# --- helpers ---------------------------------------------------------------

die() {
	echo "mkrootfs: $*" >&2
	exit 1
}

usage() {
	echo "usage: mkrootfs.sh [-f void|ubuntu|fedora] <target_dir> [extra_packages...]" >&2
	exit 1
}

# --- arguments -------------------------------------------------------------

FLAVOR=void
while getopts f: ch; do
	case "$ch" in
	f)	FLAVOR="$OPTARG" ;;
	*)	usage ;;
	esac
done
shift $((OPTIND - 1))

[ $# -lt 1 ] && usage

case "$FLAVOR" in
void|ubuntu|fedora) ;;
*)	die "unknown flavor: $FLAVOR (void|ubuntu|fedora)" ;;
esac

TARGET="$1"
shift
EXTRA_PKGS="$*"

# The locale to generate in the tree.  A base install ships only C/POSIX
# (or C.UTF-8), so an app run with LANG=en_US.UTF-8 -- what the session
# configs set -- warns "cannot change locale" until the locale is built
# here.  Overridable, but en_US.UTF-8 is what the session_env defaults
# name.  LOCALE is "language_TERRITORY.CODESET"; LOCALE_CHARSET is the
# codeset again, the form glibc's libc-locales and Debian's locale.gen
# both want on their generation line.
LOCALE="${LOCALE:-en_US.UTF-8}"
LOCALE_CHARSET="${LOCALE_CHARSET:-UTF-8}"

# Canonicalize: realpath collapses trailing slashes, "..", "//", and
# symlinks, so "/etc/", "//etc", and "/tmp/../etc" cannot walk past
# the blacklist.  Reject empty (an empty TARGET would turn the update
# path loose on the host's own /etc).
[ -n "$TARGET" ] || usage
TARGET=$(realpath -m -- "$TARGET") || die "cannot canonicalize $TARGET"

# The root check is skipped when a test only sources the script for its
# functions (it never touches a real tree); a real build still needs root.
if [ -z "${MKROOTFS_SOURCE_ONLY:-}" ] && [ "$(id -u)" -ne 0 ]; then
	die "must be root"
fi

# Reject system directories.
case "$TARGET" in
""|/|/usr|/etc|/var|/home|/root|/boot|/dev|/proc|/sys|/run|/tmp)
	die "refusing to use '$TARGET' as rootfs (system directory)" ;;
esac

# --- partial failure cleanup -----------------------------------------------
#
# On a fresh install, if the bootstrap fails partway (network, disk,
# ^C), remove the partial rootfs so the next run starts clean.
#
FRESH=0
FEDORA_TMP=
cleanup() {
	# Unmount any chroot binds first: a fedora build mounts /proc and
	# a tmpfs /dev into the tree, and rm must never descend through a
	# mount.  (/dev is a private tmpfs, not the host's, but unmount
	# regardless.)
	umount -R "$TARGET/proc" 2>/dev/null || true
	umount -R "$TARGET/dev" 2>/dev/null || true
	# The fedora pull's scratch dir lives outside $TARGET; reclaim it
	# here so a mid-pull die does not strand a partial layer in /tmp.
	[ -n "$FEDORA_TMP" ] && rm -rf "$FEDORA_TMP"
	if [ "$FRESH" -eq 1 ]; then
		echo "mkrootfs: bootstrap failed, removing partial $TARGET" >&2
		rm -rf "${TARGET:?}"
	fi
}
trap cleanup EXIT

# --- flavor backends -------------------------------------------------------
#
# Each backend provides: <flavor>_check (host tools), <flavor>_fresh
# (bootstrap a new tree), <flavor>_update (update an existing tree),
# <flavor>_extra (install $EXTRA_PKGS), and CACHE_DIR (purged at the
# end).  Everything after the backend runs is distro-agnostic.
#

void_check() {
	command -v xbps-install >/dev/null 2>&1 || die "xbps-install not found"

	# A fresh rootfs has no repo config.  Detect the host's repos
	# and pass them via -R so xbps can find packages.  Updates on
	# existing rootfs also get -R so behavior does not depend on the
	# target's stale config.  Each one's nonfree, the NVIDIA libraries'
	# (void_extra), is <repo>/nonfree, whether or not the host lists it.
	HOST_REPOS=""
	_list=$(xbps-query -L 2>/dev/null | awk '{print $2}')
	for url in $_list; do
		if [ -n "$url" ]; then
			HOST_REPOS="$HOST_REPOS -R $url"
		fi
		case $url in
		*/nonfree | */multilib*) ;;
		*)	echo "$_list" | grep -qx "$url/nonfree" ||
			    HOST_REPOS="$HOST_REPOS -R $url/nonfree" ;;
		esac
	done
	if [ -z "$HOST_REPOS" ]; then
		die "cannot detect xbps repositories (xbps-query -L)"
	fi
}

void_fresh() {
	# Copy host xbps signing keys so the target can verify packages;
	# without one xbps -y would take whatever key the mirror serves.
	mkdir -p "$TARGET/var/db/xbps/keys"
	cp /var/db/xbps/keys/*.plist "$TARGET/var/db/xbps/keys/" ||
	    die "no repo key copied from /var/db/xbps/keys: xbps would trust whatever key the mirror serves"
	# shellcheck disable=SC2086
	xbps-install -S $HOST_REPOS -r "$TARGET" -y base-container
}

void_update() {
	# shellcheck disable=SC2086
	xbps-install -Syu $HOST_REPOS -r "$TARGET" -y
}

void_extra() {
	# shellcheck disable=SC2086
	xbps-install -S $HOST_REPOS -r "$TARGET" -y $EXTRA_PKGS
}

void_session() {
	# The essentials a scrotwmos session rootfs needs to be usable: bash,
	# the shell a container gets when its config names none
	# (SESSION_DEFAULT_SHELL), plus loksh for configs that name it; a
	# terminal (foot), the menu (wmenu, what MOD+p spawns), dbus, and
	# readable fonts.  Forgotten one at a time, these are the difference
	# between a rootfs that runs and one that bombs on first keypress.  wlroots0.20 is here because
	# a container session runs the dynamically-linked scrotwmd that the
	# config bind-mounts; a rootfs that used the static agent instead
	# (build/agent/scrotwmd) would not need it.  xorg-server-xwayland is
	# the X server the session's own scrotwmd starts for X11 clients:
	# chromium and other apps default to X11 and expect a $DISPLAY, so
	# without it they die with "Missing X server".  Wayland stays the
	# native path; this is the pinch X11 falls back to.  zstd: base-
	# container's tar has gzip alone, and a .zst needs the zstd it execs.
	# shellcheck disable=SC2086
	xbps-install -S $HOST_REPOS -r "$TARGET" -y \
	    bash loksh foot wmenu dbus wlroots0.20 terminus-font dejavu-fonts-ttf \
	    xorg-server-xwayland xwayland-satellite zstd xz bzip2 \
	    curl vim tmux rsync less
}

void_apps() {
	# The workstation apps a scrotwmos session is FOR, declared here so a
	# rebuild reproduces them.  They used to arrive only as an operator's
	# EXTRA_PKGS argument or a later hand xbps-install, neither of which
	# the repo captured -- so `mkrootfs.sh <target>` with no extra args
	# produced a rootfs with no browser at all.  The filesystem is a
	# schema; this is its table of apps.  mesa-dri is not optional: with
	# no DRI driver the browsers fall to a software GL that cannot come up
	# and their tabs die -- it (and mesa-libgallium/libgbm under it) is
	# what makes chromium and firefox actually render.  ca-certificates so
	# TLS works.  galculator and mousepad are the two small GTK apps the
	# container e2e suite renders (test_container_e2e.sh 5c and 5d); a
	# rootfs without them skips those checks instead of running them.
	# iputils (ping), curl, vim and binutils make a shell in the session
	# useful on its own: reach the network, fetch, edit, look at a binary.
	# mesa and vulkan-loader by name, not left to what pulls them in:
	# mesa holds the Venus driver and its ICD file, vulkan-loader the
	# loader a distro guest's programs reach it through, and zink
	# (mesa-libgallium, under mesa-dri) draws OpenGL on it in a VM on the
	# Venus path (doc/design-vm-guest-gpu.md, "Distro guests on Venus").
	# nvidia-libs is NVIDIA's user side for a VM given a whole NVIDIA
	# GPU (doc/design-vfio-copyout.md, decision 1): EGL, GLES,
	# GLX, Vulkan and the GBM backend, glvnd's vendor, which the
	# compositor PID 1 runs on NVIDIA's stack and the browsers load;
	# PID 1 checks it is the guest kernel's driver version.  Not the
	# nvidia meta-package: that brings nvidia-dkms, dkms, a compiler and
	# kernel headers, and the firmware, which the VM gets signed beside
	# its kernel (gpu-fw).  It is in nonfree, which the host's
	# repositories must name; on a VM with no NVIDIA GPU it is unused.
	# nvtop watches the card;
	# nvidia-smi, the nvidia package's, is extracted with its JSON
	# files below.  golang is deliberately not here.
	#
	# Chromium runs with NO flags -- `chromium` bare.  It defaults to X11
	# and the session's own Xwayland (scrotwmd starts it; see the
	# xorg-server-xwayland/xwayland-satellite install above) serves it.
	# Native Wayland is OPTIONAL, carried in the session ENVIRONMENT, not
	# on the command line: firefox via `session_env = MOZ_ENABLE_WAYLAND=1`,
	# chromium via `session_env = CHROME_FLAGS=--ozone-platform=wayland`
	# (Void's /usr/bin/chromium wrapper appends $CHROME_FLAGS).  The only
	# hard requirement is a WRITABLE profile: HOME / XDG_CONFIG_HOME /
	# XDG_CACHE_HOME on a session_mount rw, else host profile locks block
	# startup.
	#
	# Chromium runs WITH its own sandbox -- do NOT pass --no-sandbox.
	# The fix that makes the real sandbox come up
	# lives in code, not here: chromium/firefox/Electron/Flatpak build a
	# nested user namespace (unshare(CLONE_NEWUSER) -> setns -> chroot for
	# the zygote's ChrootToSafeEmptyDir).  scrotwmos's app seccomp filter
	# was denying exactly those, so the browser ran unsandboxed or refused
	# to start (Sandbox: CanCreateUserNamespace() ... EPERM).  The fix
	# ALLOWS the namespace syscalls so the browser's own sandbox works --
	# lib/libsession/seccomp_app.c (SYS_unshare/setns, SYS_chroot, plus
	# pkey_*, shm*, sched_set* found later) and kernel/guest-std.fragment
	# CONFIG_USER_NS=y for the VM tier.  --no-sandbox was
	# rejected: it does not scale to Electron/Flatpak, and the VM/container
	# IS the boundary so the app's own sandbox is defense-in-depth that
	# must actually run.  If a new app dies on a syscall, build
	# swm-vmm/scrotwmd with -DSECCOMP_APP_DEBUG_LOG so it names it.
	# shellcheck disable=SC2086
	xbps-install -S $HOST_REPOS -r "$TARGET" -y \
	    chromium firefox gvim tmux mesa-dri mesa vulkan-loader \
	    ca-certificates galculator mousepad \
	    iputils curl vim binutils nvidia-libs nvtop
	# NVIDIA's JSON files: glvnd's EGL vendor, EGL's GBM and Wayland
	# external platforms, Vulkan's ICD and layer; and nvidia-smi.  Void
	# ships them only in the nvidia meta-package, beside nvidia-dkms
	# (above), so that package is downloaded, not installed, at
	# nvidia-libs' own version, and those files alone extracted into the
	# root.  Without them glvnd finds no NVIDIA EGL, GBM no NVIDIA
	# backend, Vulkan no ICD.
	_nvv=$(xbps-query -r "$TARGET" -p pkgver nvidia-libs) ||
	    die "nvidia-libs not installed"
	_nvv=${_nvv#nvidia-libs-}
	_nvc="$TARGET/$CACHE_DIR/nvidia-json"
	rm -rf "$_nvc"
	# shellcheck disable=SC2086
	xbps-install -S $HOST_REPOS -r "$TARGET" -c "$_nvc" -D -y \
	    "nvidia-$_nvv" > /dev/null ||
	    die "nvidia-$_nvv not downloaded for its JSON files"
	_nvx="$_nvc/nvidia-$_nvv.$(xbps-uhelper -r "$TARGET" arch).xbps"
	[ -f "$_nvx" ] || die "no $_nvx"
	zstd -dcq "$_nvx" | tar -C "$TARGET" -xf - \
	    ./usr/share/glvnd/egl_vendor.d/10_nvidia.json \
	    ./usr/share/egl/egl_external_platform.d/10_nvidia_wayland.json \
	    ./usr/share/egl/egl_external_platform.d/15_nvidia_gbm.json \
	    ./usr/share/vulkan/icd.d/nvidia_icd.json \
	    ./usr/share/vulkan/implicit_layer.d/nvidia_layers.json \
	    ./usr/bin/nvidia-smi ||
	    die "nvidia-$_nvv: its JSON files and nvidia-smi not extracted"
	rm -rf "$_nvc"
}

void_locale() {
	# base-container carries glibc-locales but generates only C.UTF-8
	# until a locale is enabled in /etc/default/libc-locales; then
	# xbps-reconfigure (cross-root with -r) builds the archive.  The
	# line is "en_US.UTF-8 UTF-8": enable it if listed-and-commented,
	# else append it.
	_line="$LOCALE $LOCALE_CHARSET"
	_cfg="$TARGET/etc/default/libc-locales"
	if [ -f "$_cfg" ] && grep -q "^#*$_line" "$_cfg"; then
		sed -i "s/^#*$_line.*/$_line/" "$_cfg"
	elif ! grep -qs "^$_line" "$_cfg"; then
		echo "$_line" >> "$_cfg"
	fi
	# shellcheck disable=SC2086
	xbps-reconfigure -r "$TARGET" -f glibc-locales
}

ubuntu_check() {
	if ! command -v debootstrap >/dev/null 2>&1; then
		die "debootstrap not found (xbps-install debootstrap)"
	fi
	UBUNTU_RELEASE="${UBUNTU_RELEASE:-noble}"
	# x86 lives on archive.ubuntu.com; every other arch on ports.
	case "$(uname -m)" in
	x86_64|i686)
		_def_mirror="https://archive.ubuntu.com/ubuntu" ;;
	*)
		_def_mirror="https://ports.ubuntu.com/ubuntu-ports" ;;
	esac
	UBUNTU_MIRROR="${UBUNTU_MIRROR:-$_def_mirror}"
}

ubuntu_fresh() {
	# Base only — extras go through apt afterwards.  --include
	# drags the extras' dependency closure into debootstrap's
	# primitive configure stage, which noble's set does not
	# survive (harfbuzz); apt orders the same set fine.
	# main,universe: most desktop packages (foot included) live in
	# universe.  Void ships no ubuntu-archive-keyring, so
	# debootstrap warns that it cannot verify the Release
	# signature.
	debootstrap --variant=minbase --components=main,universe \
	    "$UBUNTU_RELEASE" "$TARGET" "$UBUNTU_MIRROR"
}

ubuntu_update() {
	# Regenerate sources from the (https) mirror: pre-fix trees
	# carry a plaintext-http sources.list forever otherwise.
	cat > "$TARGET/etc/apt/sources.list" <<SRCEOF
deb $UBUNTU_MIRROR $UBUNTU_RELEASE main universe
deb $UBUNTU_MIRROR $UBUNTU_RELEASE-updates main universe
deb $UBUNTU_MIRROR $UBUNTU_RELEASE-security main universe
SRCEOF
	chroot "$TARGET" apt-get update
	chroot "$TARGET" env DEBIAN_FRONTEND=noninteractive \
	    apt-get -y upgrade
}

ubuntu_extra() {
	# Called only after ubuntu_update/_fresh; lists are current.
	# shellcheck disable=SC2086
	chroot "$TARGET" env DEBIAN_FRONTEND=noninteractive \
	    apt-get -y install $EXTRA_PKGS
}

ubuntu_locale() {
	# minbase has no locales package; install it, then locale-gen the
	# one line.  locale.gen wants "en_US.UTF-8 UTF-8" too.
	chroot "$TARGET" env DEBIAN_FRONTEND=noninteractive \
	    apt-get -y install locales
	echo "$LOCALE $LOCALE_CHARSET" > "$TARGET/etc/locale.gen"
	chroot "$TARGET" locale-gen
}

ubuntu_session() {
	# foot + fonts + dbus.  wmenu and loksh are not packaged for ubuntu,
	# so the menu and the shell for an ubuntu guest are the operator's
	# to supply (the ubuntu session config uses /bin/bash).  Best-effort.
	chroot "$TARGET" env DEBIAN_FRONTEND=noninteractive \
	    apt-get -y install foot fonts-terminus fonts-dejavu-core dbus \
	    zstd xz-utils bzip2 curl vim tmux rsync less || \
	    echo "mkrootfs: warn: some ubuntu session essentials missing"
}

ubuntu_apps() {
	# The declared workstation apps for ubuntu.  gvim -> vim-gtk3, and the
	# software-GL runtime the browsers need.  KNOWN HOLE: on recent ubuntu
	# the chromium-browser and firefox apt packages are snap-transitional
	# stubs that pull snapd and do not run in a namespaced session; a
	# reproducible browser on ubuntu is not solved here.  Best-effort, and
	# the browsers are attempted separately so their failure does not take
	# the editor/multiplexer/GL down with them.
	chroot "$TARGET" env DEBIAN_FRONTEND=noninteractive apt-get -y install \
	    vim-gtk3 tmux libgl1-mesa-dri libglx-mesa0 libgbm1 ca-certificates || \
	    echo "mkrootfs: warn: some ubuntu apps missing"
	chroot "$TARGET" env DEBIAN_FRONTEND=noninteractive apt-get -y install \
	    chromium-browser firefox || \
	    echo "mkrootfs: warn: ubuntu browsers unavailable (snap stubs?)"
}

fedora_check() {
	command -v curl >/dev/null 2>&1 || die "curl not found"
	command -v tar >/dev/null 2>&1 || die "tar not found"
	command -v sha256sum >/dev/null 2>&1 || die "sha256sum not found"
	# The Fedora container base carries its own dnf; Void has none.
	# We pull the base's rootfs layer from the registry with curl (no
	# podman/skopeo here), then run that dnf in a chroot for the extras.
	# FEDORA_REGISTRY may be overridden, but only to a registry that
	# serves manifests and blobs anonymously -- there is no
	# bearer-token flow.  Pin FEDORA_TAG to a "sha256:..." digest for a
	# fixed base; a bare tag like "latest" moves under you.
	FEDORA_REGISTRY="${FEDORA_REGISTRY:-https://registry.fedoraproject.org}"
	FEDORA_IMAGE="${FEDORA_IMAGE:-fedora}"
	FEDORA_TAG="${FEDORA_TAG:-latest}"
	FEDORA_ARCH="${FEDORA_ARCH:-amd64}"
	FEDORA_ACCEPT="application/vnd.oci.image.index.v1+json, application/vnd.docker.distribution.manifest.list.v2+json, application/vnd.oci.image.manifest.v1+json, application/vnd.docker.distribution.manifest.v2+json"
}

# Pick $FEDORA_ARCH's manifest digest out of a multi-arch index file.
# NOTE: pairs a digest with its arch by "}"-delimited record, which
# holds only because registry.fedoraproject.org emits "digest" before
# the entry's trailing "platform" object.  It tracks that registry, not
# the OCI grammar at large.
fedora_arch_manifest() {
	awk 'BEGIN{RS="}"} /"digest"/ && /'"$FEDORA_ARCH"'/ \
	    {for(i=1;i<=NF;i++) if($i ~ /sha256:/){gsub(/[",]/,"",$i);print $i}}' \
	    "$1" | head -1
}

# The layer digests from a single-arch manifest file.  The config blob
# is excluded (it is outside "layers":[...]); a plain layer object holds
# no ']', so the first ']' ends the array.  A foreign layer carrying a
# "urls":[...] would need real parsing.
fedora_layer_digests() {
	awk -v RS='' '{ i=index($0,"\"layers\":["); if(i){ \
	    s=substr($0,i+10); j=index(s,"]"); print substr(s,1,j-1) } }' \
	    "$1" | grep -o 'sha256:[0-9a-f]\{64\}'
}

# 0 if file $1's sha256 equals the "sha256:..." digest $2, else 1.
blob_matches() {
	_want=${2#sha256:}
	_got=$(sha256sum "$1" | cut -d' ' -f1)
	[ "$_got" = "$_want" ]
}

# The kernel filesystems a chroot dnf needs, and their teardown.  /dev
# is a fresh tmpfs holding only the nodes dnf and rpm scriptlets use --
# never a bind of the host's /dev, which would hand a downloaded
# distro's scriptlets, running as real root, the host's disks and
# memory.  /sys is not mounted; no package here needs it.  proc is made
# rslave like the session mounts so a fresh mount cannot propagate into
# a later namespace.  resolv.conf is written (symlink-safe) here because
# dnf needs DNS before the generic writer runs.
fedora_chroot_prep() {
	cp --remove-destination /etc/resolv.conf \
	    "$TARGET/etc/resolv.conf" || die "fedora: cannot write resolv.conf"
	mount -t proc proc "$TARGET/proc" || die "fedora: cannot mount /proc"
	mount --make-rslave "$TARGET/proc" 2>/dev/null || true
	mount -t tmpfs tmpfs "$TARGET/dev" || die "fedora: cannot mount /dev"
	mknod -m 666 "$TARGET/dev/null"    c 1 3 || die "fedora: mknod null"
	mknod -m 666 "$TARGET/dev/zero"    c 1 5 || die "fedora: mknod zero"
	mknod -m 666 "$TARGET/dev/full"    c 1 7 || die "fedora: mknod full"
	mknod -m 666 "$TARGET/dev/random"  c 1 8 || die "fedora: mknod random"
	mknod -m 666 "$TARGET/dev/urandom" c 1 9 || die "fedora: mknod urandom"
	mknod -m 666 "$TARGET/dev/tty"     c 5 0 || die "fedora: mknod tty"
}

fedora_chroot_done() {
	umount -R "$TARGET/proc" 2>/dev/null || true
	umount -R "$TARGET/dev" 2>/dev/null || true
}

fedora_fresh() {
	FEDORA_TMP=$(mktemp -d)	# reclaimed by the EXIT trap on any die
	_base="$FEDORA_REGISTRY/v2/$FEDORA_IMAGE"

	# The base is pulled over TLS and each layer is checked against the
	# digest its manifest names -- but the manifest itself is not
	# signature-verified.  The trust root is the registry, as with the
	# ubuntu path's unverified Release.  Said plainly, not hidden.
	echo "mkrootfs: WARNING: fedora base '$FEDORA_IMAGE:$FEDORA_TAG'" \
	    "is NOT signature-verified (registry TLS + layer digest only)" >&2

	# The multi-arch index, then this arch's own manifest.  --proto-redir
	# keeps a 302 from downgrading an unverified fetch to plain http.
	curl -fsSL --proto-redir =https -m 60 -H "Accept: $FEDORA_ACCEPT" \
	    "$_base/manifests/$FEDORA_TAG" -o "$FEDORA_TMP/index.json" \
	    || die "fedora: cannot fetch manifest index"
	_md=$(fedora_arch_manifest "$FEDORA_TMP/index.json")
	[ -n "$_md" ] || die "fedora: no $FEDORA_ARCH manifest in the index"
	curl -fsSL --proto-redir =https -m 60 -H "Accept: $FEDORA_ACCEPT" \
	    "$_base/manifests/$_md" -o "$FEDORA_TMP/manifest.json" \
	    || die "fedora: cannot fetch the $FEDORA_ARCH manifest"

	_layers=$(fedora_layer_digests "$FEDORA_TMP/manifest.json")
	[ -n "$_layers" ] || die "fedora: no layers in the manifest"
	for _l in $_layers; do
		curl -fsSL --proto-redir =https -m 300 "$_base/blobs/$_l" \
		    -o "$FEDORA_TMP/layer.tgz" \
		    || die "fedora: cannot fetch layer $_l"
		# Content-addressed: the blob must be the one the manifest
		# names.  (Integrity of the download, not authenticity of the
		# manifest -- see the warning above.)
		blob_matches "$FEDORA_TMP/layer.tgz" "$_l" || \
		    die "fedora: layer digest mismatch for $_l"
		# --xattrs-exclude drops security.capability: file caps from
		# an unverified image must not be materialized as real root.
		tar -C "$TARGET" -xpf "$FEDORA_TMP/layer.tgz" --numeric-owner \
		    --xattrs --xattrs-exclude='security.capability' \
		    --exclude=dev/\* \
		    || die "fedora: cannot extract layer $_l"
	done
	rm -rf "$FEDORA_TMP"
	FEDORA_TMP=
}

fedora_update() {
	fedora_chroot_prep
	if ! chroot "$TARGET" dnf -y --setopt=install_weak_deps=False upgrade
	then
		fedora_chroot_done
		die "fedora: dnf upgrade failed"
	fi
	fedora_chroot_done
}

fedora_extra() {
	fedora_chroot_prep
	# shellcheck disable=SC2086
	if ! chroot "$TARGET" dnf -y --setopt=install_weak_deps=False \
	    install $EXTRA_PKGS
	then
		fedora_chroot_done
		die "fedora: dnf install failed"
	fi
	fedora_chroot_done
}

fedora_locale() {
	# The Fedora container base ships glibc-minimal-langpack (C/POSIX
	# only); the per-language langpack carries the UTF-8 locales.
	# "en_US.UTF-8" -> the "en" langpack.
	fedora_chroot_prep
	_lang=$(echo "$LOCALE" | sed 's/_.*//')
	if ! chroot "$TARGET" dnf -y --setopt=install_weak_deps=False \
	    install "glibc-langpack-$_lang"
	then
		fedora_chroot_done
		die "fedora: cannot install glibc-langpack-$_lang"
	fi
	fedora_chroot_done
}

fedora_session() {
	# foot + fonts + dbus.  wmenu/loksh are not in fedora's repos, so a
	# fedora guest's menu/shell are the operator's to supply (the fedora
	# session config uses /bin/bash).  Best-effort.
	fedora_chroot_prep
	chroot "$TARGET" dnf -y --setopt=install_weak_deps=False install \
	    foot terminus-fonts dejavu-sans-mono-fonts dbus || \
	    echo "mkrootfs: warn: some fedora session essentials missing"
	fedora_chroot_done
}

fedora_apps() {
	# The declared workstation apps for fedora.  gvim -> vim-X11, plus the
	# software-GL runtime the browsers need.  Best-effort.  golang omitted.
	fedora_chroot_prep
	chroot "$TARGET" dnf -y --setopt=install_weak_deps=False install \
	    chromium firefox vim-X11 tmux mesa-dri-drivers mesa-libgbm \
	    ca-certificates || \
	    echo "mkrootfs: warn: some fedora apps missing"
	fedora_chroot_done
}

# --- session desktop setup (flavor-agnostic) -------------------------------
#
# Everything a session rootfs needs that is not a package: bitmap fonts
# enabled (Terminus is a bitmap font; the default reject rule makes a
# terminal fall back to a proportional font), a rebuilt font cache, and
# a default foot config so a guest terminal is readable instead of
# foot's 8pt built-in.  An operator ~/.config/foot/foot.ini overrides it.
#
session_desktop_setup() {
	_cd="$TARGET/etc/fonts/conf.d"
	if [ -d "$TARGET/usr/share/fontconfig/conf.avail" ] && [ -d "$_cd" ]; then
		rm -f "$_cd/70-no-bitmaps.conf" \
		    "$_cd/70-no-bitmaps-and-emoji.conf" \
		    "$_cd/70-no-bitmaps-except-emoji.conf"
		ln -sf ../../../usr/share/fontconfig/conf.avail/70-yes-bitmaps.conf \
		    "$_cd/70-yes-bitmaps.conf"
	fi
	if [ -x "$TARGET/usr/bin/fc-cache" ]; then
		chroot "$TARGET" fc-cache -f >/dev/null 2>&1 || true
	fi
	if [ -e "$TARGET/usr/bin/foot" ]; then
		mkdir -p "$TARGET/etc/xdg/foot"
		cat > "$TARGET/etc/xdg/foot/foot.ini" <<'FOOT'
# scrotwmos default guest terminal look.
# Override per-user in ~/.config/foot/foot.ini.
[main]
font=Terminus:style=Bold:pixelsize=18
login-shell=yes

[scrollback]
lines=10000
FOOT
	fi
}

# The base /etc a session needs, written into $TARGET.  Every write is
# symlink-safe: a fedora tree ships /etc files as symlinks to absolute
# paths (nsswitch.conf -> /etc/authselect/...), and a plain write would
# follow the link and land in the HOST's /etc.  So each writer unlinks
# its target first (passwd/group/shadow via a .new file and mv, the
# rest via rm -f or cp --remove-destination).  A session runs as its
# own session_uid (>= 500000), absent from this passwd on purpose:
# getpwuid() returns NULL and apps fall back; only root and nobody are
# named.  Stale ws* pool entries from an older tree are stripped.
write_base_config() {
	echo "mkrootfs: ensuring base passwd/group (root, nobody)"

	if [ -f "$TARGET/etc/passwd" ]; then
		awk -F: '$1 !~ /^ws[0-9]+$/' "$TARGET/etc/passwd" \
		    > "$TARGET/etc/passwd.new"
	else
		cat > "$TARGET/etc/passwd.new" <<'EOF'
root:x:0:0:root:/root:/bin/sh
nobody:x:65534:65534:nobody:/var/empty:/sbin/nologin
EOF
	fi

	if [ -f "$TARGET/etc/group" ]; then
		awk -F: '$1 !~ /^ws[0-9]+$/' "$TARGET/etc/group" \
		    > "$TARGET/etc/group.new"
	else
		cat > "$TARGET/etc/group.new" <<'EOF'
root:x:0:
nobody:x:65534:
EOF
	fi

	if [ -f "$TARGET/etc/shadow" ]; then
		awk -F: '$1 !~ /^ws[0-9]+$/' "$TARGET/etc/shadow" \
		    > "$TARGET/etc/shadow.new"
	else
		cat > "$TARGET/etc/shadow.new" <<'EOF'
root:!:1:::::
nobody:!:1:::::
EOF
	fi

	mv "$TARGET/etc/passwd.new" "$TARGET/etc/passwd"
	mv "$TARGET/etc/group.new" "$TARGET/etc/group"
	mv "$TARGET/etc/shadow.new" "$TARGET/etc/shadow"
	chmod 644 "$TARGET/etc/passwd" "$TARGET/etc/group"
	chmod 600 "$TARGET/etc/shadow"

	if [ -f /etc/resolv.conf ]; then
		cp --remove-destination /etc/resolv.conf \
		    "$TARGET/etc/resolv.conf"
		echo "mkrootfs: copied /etc/resolv.conf"
	fi

	# glibc's getpwuid/getgrnam fall back to NIS/LDAP without this and
	# hang or fail inside the namespace.
	rm -f "$TARGET/etc/nsswitch.conf"
	cat > "$TARGET/etc/nsswitch.conf" <<'EOF'
passwd:  files
group:   files
shadow:  files
hosts:   files dns
EOF

	# session_launch() sets the hostname in the UTS namespace; this
	# file is for programs that read it at startup.
	rm -f "$TARGET/etc/hostname"
	echo "scrotwmos" > "$TARGET/etc/hostname"

	# Without this, localhost does not resolve in a net=loopback
	# session (no DNS there to fall back to).
	rm -f "$TARGET/etc/hosts"
	cat > "$TARGET/etc/hosts" <<'EOF'
127.0.0.1	localhost
::1		localhost
EOF

	# System default locale, for the VM tier (a disk built from this
	# tree boots its own init, which reads this) and any container app
	# that consults it directly.  Containers usually get LANG from
	# session_env; this is the fallback.  LC_COLLATE=C keeps sorts in
	# byte order (faster, and what scripts expect).
	rm -f "$TARGET/etc/locale.conf"
	cat > "$TARGET/etc/locale.conf" <<EOF
LANG=$LOCALE
LC_COLLATE=C
EOF
}

case "$FLAVOR" in
void)	CACHE_DIR="var/cache/xbps" ;;
ubuntu)	CACHE_DIR="var/cache/apt" ;;
fedora)	CACHE_DIR="var/cache/dnf" ;;
esac

# A test sources this script for its functions (fedora_arch_manifest,
# fedora_layer_digests, blob_matches, write_base_config) and stops here,
# before any build side effect.
if [ -n "${MKROOTFS_SOURCE_ONLY:-}" ]; then
	return 0 2>/dev/null || exit 0
fi

"${FLAVOR}_check"

# --- install base system ---------------------------------------------------

if [ -d "$TARGET/usr/bin" ]; then
	# Session binds live in private namespaces, invisible in the
	# host mount table; running daemons are the observable signal.
	if pgrep -x scrotwmd >/dev/null 2>&1; then
		echo "mkrootfs: WARNING: scrotwmd is running" >&2
		echo "mkrootfs: WARNING: updating under running sessions can crash them" >&2
	fi
	echo "mkrootfs: $TARGET already exists, updating ($FLAVOR)"
	"${FLAVOR}_update"
	if [ -n "$EXTRA_PKGS" ]; then
		echo "mkrootfs: installing extra packages: $EXTRA_PKGS"
		"${FLAVOR}_extra"
	fi
else
	echo "mkrootfs: creating $FLAVOR rootfs at $TARGET"
	FRESH=1
	mkdir -p "$TARGET"
	"${FLAVOR}_fresh"
	FRESH=0
	if [ "$FLAVOR" = "ubuntu" ]; then
		# Fresh trees have no apt lists yet; write sources and
		# update before any extras can install.
		"${FLAVOR}_update"
	fi
	if [ -n "$EXTRA_PKGS" ]; then
		echo "mkrootfs: installing extra packages: $EXTRA_PKGS"
		"${FLAVOR}_extra"
	fi
fi

# --- session essentials ----------------------------------------------------
#
# The terminal, menu, shell, and fonts a scrotwmos session needs to be
# usable.  Not optional extras: a rootfs without them bombs on the first
# MOD+p or MOD+Shift+Return.  Installed for every build, not left to the
# caller to remember.
#
echo "mkrootfs: installing session essentials"
"${FLAVOR}_session"

# --- workstation apps ------------------------------------------------------
#
# The apps the session is for (browsers, editor, multiplexer) and the
# software-GL runtime they need, DECLARED per flavor so a rebuild
# reproduces them.  Installed every build, fresh or update, so a re-run
# converges an old tree to the declared set instead of leaving it as some
# operator once hand-shaped it.
#
echo "mkrootfs: installing workstation apps"
"${FLAVOR}_apps"

# --- mount points ----------------------------------------------------------
#
# The launcher makes nothing in a root: pivot_root's .old_root, the fixed
# names it mounts over, the share's and a home's points' mount points
# (/points, doc/design-timemachine.md), the two a session
# config binds (the daemon at /opt/scrotwmd, a home at /home/work), and
# /lib/firmware, which PID 1 of a VM with a whole GPU binds the signed
# firmware over (doc/design-vfio-copyout.md): a root with no firmware
# package has none, and PID 1 makes nothing in a root either.
#
echo "mkrootfs: making the mount points"
for _d in .old_root proc sys run dev etc share opt/scrotwmd home/work \
    points lib/firmware; do
	[ -d "$TARGET/$_d" ] || install -d -m 0755 "$TARGET/$_d"
done
[ -d "$TARGET/tmp" ] || install -d -m 1777 "$TARGET/tmp"

# --- locale ----------------------------------------------------------------
#
# After the packages are in (ubuntu/fedora pull a package for it) and
# before verify.  Without this a session run with LANG set warns
# "cannot change locale" on every app start.
#
echo "mkrootfs: generating locale $LOCALE"
"${FLAVOR}_locale"

# --- session desktop setup (fonts, foot config) ----------------------------
#
# Bitmap fonts enabled + cache rebuilt + a default foot config, so a
# guest terminal renders in Terminus instead of falling back to a
# proportional font at 8pt.  Needs the fonts installed above.
#
echo "mkrootfs: session desktop setup (fonts, foot)"
session_desktop_setup

# --- base /etc: identity, DNS, nsswitch, hostname, hosts -------------------

write_base_config

# --- cleanup ---------------------------------------------------------------

# Remove the package cache to save space.
if [ "$FLAVOR" = "ubuntu" ]; then
	chroot "$TARGET" apt-get clean
else
	rm -rf "${TARGET:?}/${CACHE_DIR}"
fi

# --- verify ----------------------------------------------------------------
#
# File-based, distro-agnostic.  Hard failures are the invisible gaps
# that surface as "the network is broken" or NSS hangs at app start;
# warnings are quality-of-life for desktop flavors.
#

VERIFY_FAILED=0
vfail() {
	echo "mkrootfs: VERIFY FAIL: $*" >&2
	VERIFY_FAILED=1
}
vwarn() {
	echo "mkrootfs: verify warn: $*" >&2
}

[ -f "$TARGET/etc/resolv.conf" ] || \
    vfail "no /etc/resolv.conf (DNS dead in sessions)"
[ -f "$TARGET/etc/nsswitch.conf" ] || vfail "no /etc/nsswitch.conf"
[ -f "$TARGET/etc/hosts" ] || \
    vfail "no /etc/hosts (localhost dead in loopback sessions)"
grep -q '^root:' "$TARGET/etc/passwd" 2>/dev/null || \
    vfail "no root entry in /etc/passwd"
[ -e "$TARGET/bin/sh" ] || [ -e "$TARGET/usr/bin/sh" ] || \
    vfail "no /bin/sh in rootfs"
if [ -z "$(ls "$TARGET/etc/ssl/certs" 2>/dev/null | head -1)" ]; then
	vwarn "no CA certificates (TLS will fail; install ca-certificates)"
fi
[ -d "$TARGET/usr/share/fonts" ] || [ -d "$TARGET/usr/share/fontconfig" ] || \
    vwarn "no fonts (GUI apps render tofu; install a font package)"
# The locale must have been generated; apps warn "cannot change locale"
# otherwise.  locale -a prints it normalized (en_US.utf8), so compare
# with punctuation and case stripped.
_want=$(echo "$LOCALE" | tr 'A-Z' 'a-z' | tr -cd 'a-z0-9')
if ! chroot "$TARGET" locale -a 2>/dev/null | \
    tr 'A-Z' 'a-z' | tr -cd 'a-z0-9\n' | grep -qx "$_want"; then
	vfail "locale $LOCALE not generated (apps warn 'cannot change locale')"
fi

# The declared apps must actually be present, and a DRI driver with them,
# or a rebuild silently drops the schema again.  Void is the flavor built
# reproducibly, so its set is a hard failure; ubuntu/fedora browsers vary
# by packaging (snap stubs, repo state) so their absence is a warning.
_apps_void="chromium firefox gvim tmux"
if [ "$FLAVOR" = "void" ]; then
	for _app in $_apps_void; do
		[ -e "$TARGET/usr/bin/$_app" ] || \
		    vfail "declared app missing: $_app (mkrootfs ${FLAVOR}_apps)"
	done
	if ! ls "$TARGET"/usr/lib/dri/*_dri.so >/dev/null 2>&1; then
		vfail "no DRI driver in usr/lib/dri (browsers' software GL will fail)"
	fi
else
	for _app in tmux; do
		[ -e "$TARGET/usr/bin/$_app" ] || \
		    vwarn "declared app missing: $_app"
	done
	ls "$TARGET"/usr/lib/*/dri/*_dri.so "$TARGET"/usr/lib/dri/*_dri.so \
	    "$TARGET"/usr/lib64/dri/*_dri.so \
	    >/dev/null 2>&1 || vwarn "no DRI driver found (browsers' GL may fail)"
fi

[ "$VERIFY_FAILED" -eq 0 ] || die "verification failed"

SIZE=$(du -sh "$TARGET" | cut -f1)
echo "mkrootfs: done -- $FLAVOR rootfs $TARGET ($SIZE)"
if [ "$FLAVOR" = "ubuntu" ] && \
    [ ! -f /usr/share/keyrings/ubuntu-archive-keyring.gpg ]; then
	echo "" >&2
	echo "mkrootfs: WARNING: Release signature NOT verified" >&2
	echo "mkrootfs: WARNING: no ubuntu-archive-keyring on this host;" >&2
	echo "mkrootfs: WARNING: packages fetched over TLS but unsigned" >&2
fi
echo ""
echo "  Test with:"
echo "    sudo ./build/regress/test_launch_app /usr/bin/foot"
echo "    (set cfg.rootfs = \"$TARGET\")"
