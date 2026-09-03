#!/bin/sh
# The initramfs builder on a fake module tree with a stub modprobe:
# the kernel version taken from a bzImage header made here — with a
# decoy string where a fixed offset would look — the archive read
# back by cpio(1), an independent reader; every module in it plain
# and whole whatever it was packed as; the list and the kernel
# version the agent will read; and the refusals, each for its own
# reason and each leaving nothing behind.  No KVM, no host kernel:
# the shapes a real host hands the script, made here.
#
# usage: sh test_mkguestrd.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MK="$ROOT/scripts/mkguestrd.sh"

. "$ROOT/regress/tally.sh"
PLAN=20

for _t in cpio zstd xz gzip od; do
	command -v "$_t" > /dev/null 2>&1 || skip "$_t not installed"
done

WORK=$(mktemp -d "${TMPDIR:-/tmp}/mkguestrd.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

KVER="9.9.9-test"
BASE="$WORK/base"
MODDIR="$BASE/lib/modules/$KVER"
mkdir -p "$MODDIR/kernel/drivers/virtio" "$MODDIR/kernel/drivers/block" \
    "$WORK/orig" "$WORK/bin"
: > "$MODDIR/modules.dep"

# A bzImage header with nothing behind it: the boot flag at 0x1fe,
# HdrS at 0x202, at 0x20e the offset (from 0x200) of the version
# string, 0x400 by default so the string sits at 0x600, and at 0x400
# itself a decoy a builder reading a fixed offset would take.
bzimage() {	# bzimage <file> <version string> [offset]
	_o=${3:-1024}
	head -c $((512 + _o + 256)) /dev/zero > "$1"
	printf '\125\252' | dd of="$1" bs=1 seek=510 conv=notrunc 2>/dev/null
	printf 'HdrS' | dd of="$1" bs=1 seek=514 conv=notrunc 2>/dev/null
	printf "\\$(printf '%03o' $((_o % 256)))\\$(printf '%03o' $((_o / 256)))" |
	    dd of="$1" bs=1 seek=526 conv=notrunc 2>/dev/null
	printf '0.0.0-decoy (x@y) #0\0' | dd of="$1" bs=1 seek=1024 \
	    conv=notrunc 2>/dev/null
	printf '%s\0' "$2" | dd of="$1" bs=1 seek=$((512 + _o)) conv=notrunc \
	    2>/dev/null
}
bzimage "$WORK/bzImage" "$KVER (test@box) #1 SMP PREEMPT"

# Five modules, three formats, one directly under the version
# directory: what the closure resolver and the unpacker must take.
_mod() {	# _mod <relative path> <content>
	printf '%s' "$2" > "$WORK/orig/$(basename "$1" | sed 's/\.\(zst\|xz\|gz\)$//')"
	case "$1" in
	*.zst) zstd -q -c "$WORK/orig/$(basename "${1%.zst}")" > "$MODDIR/$1" ;;
	*.xz) xz -c "$WORK/orig/$(basename "${1%.xz}")" > "$MODDIR/$1" ;;
	*.gz) gzip -c "$WORK/orig/$(basename "${1%.gz}")" > "$MODDIR/$1" ;;
	*) cp "$WORK/orig/$(basename "$1")" "$MODDIR/$1" ;;
	esac
}
_mod kernel/drivers/virtio/virtio_ring.ko.zst 'ring: a zstd module'
_mod kernel/drivers/virtio/virtio.ko.zst 'virtio: another'
_mod kernel/drivers/virtio/virtio_mmio.ko.zst 'mmio: the bus'
_mod kernel/drivers/block/virtio_blk.ko.xz 'blk: an xz module'
_mod xfs.ko.gz 'xfs: a gzip module at the top'

# A fake agent: the script only asks that it be executable.
printf '#!/bin/sh\n' > "$WORK/agent"
chmod 755 "$WORK/agent"

# modprobe as the script drives it: -d BASE -S KVER --show-depends
# NAME.  The closure as kmod prints it, trailing spaces and a module
# option included; virtio_console is built in; MODPROBE_FAIL names a
# module it cannot find; MODPROBE_BUILTIN makes every module built in;
# MODPROBE_ODD packs xfs in a format nobody unpacks.
cat > "$WORK/bin/modprobe" <<'EOF'
#!/bin/sh
base=""
while [ $# -gt 1 ]; do
	case "$1" in
	-d) base="$2"; shift 2 ;;
	-S) shift 2 ;;
	--show-depends) shift ;;
	*) break ;;
	esac
done
M="$base/lib/modules/9.9.9-test"
if [ "${MODPROBE_BUILTIN:-}" = 1 ]; then
	echo "builtin $1"; exit 0
fi
if [ "${MODPROBE_FAIL:-}" = "$1" ]; then
	echo "modprobe: FATAL: Module $1 not found in directory $M" >&2
	exit 1
fi
case "$1" in
virtio_mmio)
	echo "insmod $M/kernel/drivers/virtio/virtio_ring.ko.zst "
	echo "insmod $M/kernel/drivers/virtio/virtio.ko.zst "
	echo "insmod $M/kernel/drivers/virtio/virtio_mmio.ko.zst " ;;
virtio_blk)
	echo "insmod $M/kernel/drivers/virtio/virtio_ring.ko.zst "
	echo "insmod $M/kernel/drivers/virtio/virtio.ko.zst "
	echo "insmod $M/kernel/drivers/block/virtio_blk.ko.xz queue_depth=64" ;;
virtio_console)
	echo "builtin virtio_console" ;;
xfs)
	if [ "${MODPROBE_ODD:-}" = 1 ]; then
		echo "insmod $M/xfs.ko.bz2 "
	else
		echo "insmod $M/xfs.ko.gz "
	fi ;;
*)
	echo "modprobe: FATAL: Module $1 not found in directory $M" >&2
	exit 1 ;;
esac
EOF
chmod 755 "$WORK/bin/modprobe"
PATH="$WORK/bin:$PATH"
export PATH

OUTCPIO="$WORK/guest.cpio"
build() {	# build <bzImage>; the log in $WORK/build.log
	sh "$MK" "$1" "$WORK/agent" "$OUTCPIO" "$BASE" > "$WORK/build.log" 2>&1
}
refused() {	# refused <what> <message pattern>: exit 1, said, nothing written
	if build "$1"; then
		return 1
	fi
	grep -q "$2" "$WORK/build.log" && [ ! -e "$OUTCPIO" ] &&
	    [ -z "$(ls -A "$WORK" | grep '^\.mkguestrd\.')" ]
}

echo "--- test_mkguestrd ---"

# ── the archive ────────────────────────────────────────────────────

if build "$WORK/bzImage" && \
    grep -q "^mkguestrd: .* for $KVER, modules:" "$WORK/build.log" && \
    [ "$(sed -n 's/^mkguestrd: .* modules://p' "$WORK/build.log")" = \
    " kernel/drivers/virtio/virtio_ring.ko.zst kernel/drivers/virtio/virtio.ko.zst kernel/drivers/virtio/virtio_mmio.ko.zst kernel/drivers/block/virtio_blk.ko.xz xfs.ko.gz" ]; then
	pass "builds for the version the header points at, past the decoy; the closure in load order, each module once, the option dropped"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "the build, its version or its closure is wrong"
fi

cat > "$WORK/expected.list" <<EOF
dev
dev/console
proc
mnt
init
modules.kernel
modules.list
lib
lib/modules
lib/modules/$KVER
lib/modules/$KVER/kernel
lib/modules/$KVER/kernel/drivers
lib/modules/$KVER/kernel/drivers/virtio
lib/modules/$KVER/kernel/drivers/virtio/virtio_ring.ko
lib/modules/$KVER/kernel/drivers/virtio/virtio.ko
lib/modules/$KVER/kernel/drivers/virtio/virtio_mmio.ko
lib/modules/$KVER/kernel/drivers/block
lib/modules/$KVER/kernel/drivers/block/virtio_blk.ko
lib/modules/$KVER/xfs.ko
EOF
if cpio -it --quiet < "$OUTCPIO" > "$WORK/listing" 2>&1 &&
    cmp -s "$WORK/listing" "$WORK/expected.list"; then
	pass "cpio(1) reads it back: every entry, parents first, nothing else"
else
	diff "$WORK/expected.list" "$WORK/listing" | sed 's/^/    /'
	fail "the listing is not what the archive should hold"
fi

if cpio -itv --quiet < "$OUTCPIO" 2>/dev/null | \
    grep -q '^crw-------.* 5, *1 .*dev/console$' &&
    cpio -itv --quiet < "$OUTCPIO" 2>/dev/null | \
    grep -q '^-rwxr-xr-x .* init$'; then
	pass "dev/console is a 5,1 character node and init is executable"
else
	cpio -itv --quiet < "$OUTCPIO" 2>/dev/null | head -6 | sed 's/^/    /'
	fail "the console node or the agent's mode is wrong"
fi

cat > "$WORK/expected.modules" <<EOF
/lib/modules/$KVER/kernel/drivers/virtio/virtio_ring.ko
/lib/modules/$KVER/kernel/drivers/virtio/virtio.ko
/lib/modules/$KVER/kernel/drivers/virtio/virtio_mmio.ko
/lib/modules/$KVER/kernel/drivers/block/virtio_blk.ko
/lib/modules/$KVER/xfs.ko
EOF
if cpio -i --quiet --to-stdout modules.list < "$OUTCPIO" 2>/dev/null | \
    cmp -s - "$WORK/expected.modules"; then
	pass "modules.list: absolute plain paths in load order, one per line"
else
	cpio -i --quiet --to-stdout modules.list < "$OUTCPIO" | sed 's/^/    /'
	fail "modules.list is wrong"
fi

if [ "$(cpio -i --quiet --to-stdout modules.kernel < "$OUTCPIO" 2>/dev/null)" \
    = "$KVER" ]; then
	pass "modules.kernel names the kernel the archive is for"
else
	fail "modules.kernel is wrong"
fi

_whole=1
for _m in kernel/drivers/virtio/virtio_ring.ko kernel/drivers/virtio/virtio.ko \
    kernel/drivers/virtio/virtio_mmio.ko kernel/drivers/block/virtio_blk.ko \
    xfs.ko; do
	cpio -i --quiet --to-stdout "lib/modules/$KVER/$_m" < "$OUTCPIO" \
	    2>/dev/null | cmp -s - "$WORK/orig/$(basename "$_m")" || _whole=0
done
if [ "$_whole" -eq 1 ]; then
	pass "every module is in the archive plain and whole: zstd, xz, gzip"
else
	fail "a module came out different from what was packed"
fi

# ── the header, each field on its own ──────────────────────────────

rm -f "$OUTCPIO"
if refused "$WORK/agent" 'not a bzImage'; then
	pass "a file too short to hold a boot header is refused"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "the non-kernel was not refused as it should be"
fi

bzimage "$WORK/noHdrS" "$KVER (test@box) #1"
printf 'XXXX' | dd of="$WORK/noHdrS" bs=1 seek=514 conv=notrunc 2>/dev/null
if refused "$WORK/noHdrS" 'not a bzImage'; then
	pass "the boot flag without HdrS is refused"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "a file without HdrS was not refused"
fi

bzimage "$WORK/noflag" "$KVER (test@box) #1"
printf '\000\000' | dd of="$WORK/noflag" bs=1 seek=510 conv=notrunc 2>/dev/null
if refused "$WORK/noflag" 'not a bzImage'; then
	pass "HdrS without the boot flag is refused, real version or not"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "a file without the boot flag was not refused"
fi

bzimage "$WORK/empty" ""
if refused "$WORK/empty" 'is not a kernel version'; then
	pass "an empty version string is refused"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "the empty version was not refused"
fi

bzimage "$WORK/noptr" "$KVER (test@box) #1"
printf '\000\000' | dd of="$WORK/noptr" bs=1 seek=526 conv=notrunc 2>/dev/null
if refused "$WORK/noptr" 'no kernel version in its header'; then
	pass "a version pointer of zero means no version, and is refused as such"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "the zero pointer was not refused"
fi

bzimage "$WORK/slash" "../$KVER (test@box) #1"
if refused "$WORK/slash" 'is not a kernel version'; then
	pass "a version that is a path is refused before it names a directory"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "the path-shaped version was not refused"
fi

bzimage "$WORK/other" "9.9.8-other (test@box) #1"
if refused "$WORK/other" 'no .*9.9.8-other/modules.dep'; then
	pass "a kernel with no modules of its version: refused, named, nothing written"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "the kernel without modules was refused for the wrong reason"
fi

# ── the rest of the refusals ───────────────────────────────────────

chmod 644 "$WORK/agent"
if refused "$WORK/bzImage" 'no agent'; then
	pass "an agent that is not executable is refused"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "the bad agent was refused for the wrong reason"
fi
chmod 755 "$WORK/agent"

if MODPROBE_FAIL=xfs refused "$WORK/bzImage" 'cannot resolve xfs'; then
	pass "a module modprobe cannot resolve ends the build, named, nothing left"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "an unresolved module was not refused as it should be"
fi

if MODPROBE_ODD=1 refused "$WORK/bzImage" 'not a module format'; then
	pass "a module format it cannot unpack is refused before anything is written"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "the odd format was refused for the wrong reason"
fi

if MODPROBE_BUILTIN=1 build "$WORK/bzImage" &&
    [ "$(cpio -i --quiet --to-stdout modules.list < "$OUTCPIO" 2>/dev/null |
    wc -c | tr -d ' ')" = 0 ] &&
    ! cpio -it --quiet < "$OUTCPIO" 2>/dev/null | grep -q '\.ko$'; then
	pass "a kernel with everything built in: an archive with an empty list"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "the all-builtin kernel was not handled"
fi
rm -f "$OUTCPIO"

# An unpacker that fails mid-build: said, and nothing half-written
# survives.
printf '#!/bin/sh\nexit 1\n' > "$WORK/bin/zstd"
chmod 755 "$WORK/bin/zstd"
if refused "$WORK/bzImage" 'cannot unpack .*virtio_ring.ko.zst'; then
	pass "an unpacker failing mid-build is said, and leaves no archive and no temp file"
else
	sed 's/^/    /' "$WORK/build.log"
	ls -la "$WORK" | sed 's/^/    /'
	fail "a failed build was silent, or left files behind"
fi
rm -f "$WORK/bin/zstd"

# The output must be a file to make, not a directory to fill.
mkdir "$WORK/outdir"
if sh "$MK" "$WORK/bzImage" "$WORK/agent" "$WORK/outdir" "$BASE" \
    > "$WORK/build.log" 2>&1; then
	fail "built into a directory"
elif grep -q 'is a directory' "$WORK/build.log" &&
    [ -z "$(ls -A "$WORK/outdir")" ]; then
	pass "an output that is a directory is refused, and stays empty"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "the directory output was not refused as it should be"
fi

# A link planted where a guessable temporary name would be is not
# followed: the build's temporary is mktemp's own.
echo keep > "$WORK/victim"
ln -s "$WORK/victim" "$OUTCPIO.tmp"
if build "$WORK/bzImage" && [ "$(cat "$WORK/victim")" = keep ] &&
    [ -L "$OUTCPIO.tmp" ] && [ -f "$OUTCPIO" ]; then
	pass "a planted out.cpio.tmp link is neither followed nor written through"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "the planted link was followed"
fi

tally_done
