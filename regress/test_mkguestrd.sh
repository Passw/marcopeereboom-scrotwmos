#!/bin/sh
# The initramfs builder on a fake module tree with a stub modprobe:
# the archive read back by cpio(1), an independent reader; every
# module in it plain and whole whatever it was packed as; the list
# and the kernel version the agent will read; and the refusals, each
# leaving nothing behind.  No KVM, no host kernel: the shapes a real
# host hands the script, made here.
#
# usage: sh test_mkguestrd.sh

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MK="$ROOT/scripts/mkguestrd.sh"

. "$ROOT/regress/tally.sh"
PLAN=12

for _t in cpio zstd xz gzip; do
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
# module it cannot find; MODPROBE_BUILTIN makes every module built in.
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

echo "--- test_mkguestrd ---"

# ── the archive ────────────────────────────────────────────────────

if sh "$MK" "$KVER" "$WORK/agent" "$OUTCPIO" "$BASE" > "$WORK/build.log" 2>&1 &&
    [ "$(sed -n 's/^mkguestrd: .* modules://p' "$WORK/build.log")" = \
    " kernel/drivers/virtio/virtio_ring.ko.zst kernel/drivers/virtio/virtio.ko.zst kernel/drivers/virtio/virtio_mmio.ko.zst kernel/drivers/block/virtio_blk.ko.xz xfs.ko.gz" ]; then
	pass "builds; the closure in load order, each module once, the option dropped"
else
	sed 's/^/    /' "$WORK/build.log"
	fail "the build or its closure is wrong"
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

# ── the refusals ───────────────────────────────────────────────────

rm -f "$OUTCPIO"
mkdir -p "$WORK/nodep/lib/modules/$KVER"
if sh "$MK" "$KVER" "$WORK/agent" "$OUTCPIO" "$WORK/nodep" \
    > "$WORK/nodep.log" 2>&1; then
	fail "built without modules.dep"
elif grep -q 'no .*modules.dep' "$WORK/nodep.log" && [ ! -e "$OUTCPIO" ]; then
	pass "no modules.dep: refused, named, nothing written"
else
	sed 's/^/    /' "$WORK/nodep.log"
	fail "the missing modules.dep was refused for the wrong reason"
fi

chmod 644 "$WORK/agent"
if sh "$MK" "$KVER" "$WORK/agent" "$OUTCPIO" "$BASE" > "$WORK/noexec.log" 2>&1; then
	fail "built with an agent that cannot run"
elif grep -q 'no agent' "$WORK/noexec.log" && [ ! -e "$OUTCPIO" ]; then
	pass "an agent that is not executable is refused"
else
	sed 's/^/    /' "$WORK/noexec.log"
	fail "the bad agent was refused for the wrong reason"
fi
chmod 755 "$WORK/agent"

if MODPROBE_FAIL=xfs sh "$MK" "$KVER" "$WORK/agent" "$OUTCPIO" "$BASE" \
    > "$WORK/unres.log" 2>&1; then
	fail "built with a module modprobe could not resolve"
elif grep -q 'cannot resolve xfs' "$WORK/unres.log" && [ ! -e "$OUTCPIO" ] &&
    [ ! -e "$OUTCPIO.tmp" ]; then
	pass "a module modprobe cannot resolve ends the build, named, nothing left"
else
	sed 's/^/    /' "$WORK/unres.log"
	fail "an unresolved module was not refused as it should be"
fi

if MODPROBE_ODD=1 sh "$MK" "$KVER" "$WORK/agent" "$OUTCPIO" "$BASE" \
    > "$WORK/odd.log" 2>&1; then
	fail "built with a module in a format it cannot unpack"
elif grep -q 'not a module format' "$WORK/odd.log" && [ ! -e "$OUTCPIO" ]; then
	pass "a module format it cannot unpack is refused before anything is written"
else
	sed 's/^/    /' "$WORK/odd.log"
	fail "the odd format was refused for the wrong reason"
fi

if MODPROBE_BUILTIN=1 sh "$MK" "$KVER" "$WORK/agent" "$OUTCPIO" "$BASE" \
    > "$WORK/builtin.log" 2>&1 &&
    [ "$(cpio -i --quiet --to-stdout modules.list < "$OUTCPIO" 2>/dev/null |
    wc -c | tr -d ' ')" = 0 ] &&
    ! cpio -it --quiet < "$OUTCPIO" 2>/dev/null | grep -q '\.ko$'; then
	pass "a kernel with everything built in: an archive with an empty list"
else
	sed 's/^/    /' "$WORK/builtin.log"
	fail "the all-builtin kernel was not handled"
fi
rm -f "$OUTCPIO"

# An unpacker that fails mid-build: nothing half-written survives.
printf '#!/bin/sh\nexit 1\n' > "$WORK/bin/zstd"
chmod 755 "$WORK/bin/zstd"
if sh "$MK" "$KVER" "$WORK/agent" "$OUTCPIO" "$BASE" > "$WORK/midfail.log" 2>&1; then
	fail "built through a failing unpacker"
elif [ ! -e "$OUTCPIO" ] && [ ! -e "$OUTCPIO.tmp" ]; then
	pass "an unpacker failing mid-build leaves no archive and no temp file"
else
	ls -la "$WORK" | sed 's/^/    /'
	fail "a failed build left files behind"
fi
rm -f "$WORK/bin/zstd"

tally_done
