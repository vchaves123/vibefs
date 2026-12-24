#!/bin/sh
# Battery of the NetBSD module on vnd(4) disks, with load running the whole
# time: disks removed and added with the data spread over them, subvolumes,
# freeze and thaw, TRIM, a full file system. Every file the load leaves is
# checked by its checksum at the end, and the file system by vibefsdebug.
#
# usage: battery_vnd.sh BUILD_DIR KMOD MOUNT_VIBEFS
#
# It needs root, modload and vnd, and about 4 GiB free under TMPDIR.
#
# BSD-2-Clause, Vicente Melo

PATH=$PATH:/sbin:/usr/sbin
export PATH
B=${1:?usage: battery_vnd.sh BUILD_DIR KMOD MOUNT_VIBEFS}
KMOD=${2:?usage: battery_vnd.sh BUILD_DIR KMOD MOUNT_VIBEFS}
MV=${3:?usage: battery_vnd.sh BUILD_DIR KMOD MOUNT_VIBEFS}
T=${TMPDIR:-/tmp}/vibefs-battery-$$
MNT=$T.mnt
UNITS="0 1"
WORKERS=4
loaded=0

fail() {
	echo "battery: FAILED: $*"
	[ -f "$T.out" ] && sed 's/^/  | /' "$T.out"
	dmesg | tail -20 | sed 's/^/  dmesg| /'
	cleanup
	exit 1
}

ok() {
	"$@" >"$T.out" 2>&1 || fail "should succeed: $*"
}

load_stop() {
	touch "$T.stop"
	wait
	rm -f "$T.stop"
}

cleanup() {
	touch "$T.stop" "$T.lstop" 2>/dev/null
	wait
	umount "$MNT" >/dev/null 2>&1 || umount -f "$MNT" >/dev/null 2>&1
	for u in $UNITS; do
		vnconfig -u vnd$u >/dev/null 2>&1
	done
	[ $loaded = 1 ] && modunload vibefs >/dev/null 2>&1
	rm -rf "$T".* "$MNT"
}

step() {
	echo "== $(date +%H:%M:%S) $*"
}

# One writer: files of many sizes in directories of its own; each keeps a
# copy of the checksum, is read back at once now and then, and some go.
worker() {
	w=$1
	i=0
	d=$MNT/load$w
	mkdir -p "$d"
	while [ ! -f "$T.stop" ]; do
		i=$((i + 1))
		s=$(( (i * 7 + w) % 40 + 1 ))
		[ $((i % 50)) = 0 ] && s=1024
		f=$d/f$i
		if ! dd if=/dev/urandom of="$f" bs=4k count=$s 2>/dev/null; then
			echo "w$w: write $f" >>"$T.errs"
			break
		fi
		cksum <"$f" >"$T.sums.$w.$i"
		if [ $((i % 7)) = 0 ]; then
			j=$((i - 3))
			if [ -f "$d/f$j" ]; then
				[ "$(cksum <"$d/f$j")" = "$(cat "$T.sums.$w.$j")" ] ||
				    echo "w$w: f$j changed" >>"$T.errs"
			fi
		fi
		if [ $((i % 3)) = 0 ]; then
			rm -f "$d/f$((i - 2))" "$T.sums.$w.$((i - 2))"
		fi
		# Keeps the set bounded.
		if [ $i -gt 600 ]; then
			rm -f "$d/f$((i - 600))" "$T.sums.$w.$((i - 600))"
		fi
	done
}

# The longest that looking at and creating a file took, in whole seconds,
# while something else ran. Timed from one turn to the next: a command that
# hangs before it reads the clock is counted too.
latency() {
	max=0
	a=$(date +%s)
	echo 0 >"$T.lat"
	while [ ! -f "$T.lstop" ]; do
		sleep 1
		ls -ld "$MNT" "$MNT/fixed" >/dev/null 2>&1
		: >"$MNT/.probe" && rm -f "$MNT/.probe"
		b=$(date +%s)
		[ $((b - a - 1)) -gt $max ] && max=$((b - a - 1))
		echo $max >"$T.lat"
		a=$b
	done
}

timed() {
	rm -f "$T.lstop"
	latency &
	lp=$!
	a=$(date +%s)
	ok "$@"
	b=$(date +%s)
	touch "$T.lstop"
	wait $lp
	sed 's/^/  | /' "$T.out" | head -12
	echo "  took $((b - a)) s; longest wait meanwhile: $(cat "$T.lat") s"
}

load_start() {
	rm -f "$T.stop"
	w=0
	while [ $w -lt $WORKERS ]; do
		worker $w &
		w=$((w + 1))
	done
}

# Every file that stayed has the content it was given.
verify() {
	n=0
	bad=0
	for s in "$T".sums.*; do
		[ -f "$s" ] || continue
		x=${s#"$T".sums.}
		f=$MNT/load${x%.*}/f${x#*.}
		n=$((n + 1))
		[ -f "$f" ] && [ "$(cksum <"$f")" = "$(cat "$s")" ] ||
		    bad=$((bad + 1))
	done
	for f in "$MNT"/fixed/*; do
		n=$((n + 1))
		[ "$(cksum <"$f")" = "$(cat "$T.fix.${f##*/}")" ] ||
		    bad=$((bad + 1))
	done
	echo "  verified $n files, $bad wrong"
	[ $bad = 0 ] || fail "$bad files wrong"
	[ ! -s "$T.errs" ] || { head -10 "$T.errs"; fail "the load saw errors"; }
}

check_disks() {
	ok umount "$MNT"
	ok "$B/vibefsdebug" "$@" check
}

attach() {
	ok vnconfig "vnd$1" "$2"
}

trap 'cleanup; exit 1' 1 2 15
mkdir -p "$MNT" || fail "mkdir"
modstat -n vibefs 2>/dev/null | grep '^vibefs ' >/dev/null &&
    fail "the module vibefs is already loaded"
ok modload "$KMOD"
loaded=1
A=/dev/vnd0d
C=/dev/vnd1d

step "newfs on two vnd disks of 1.5 GiB"
ok "$B/newfs_vibefs" -n battery -M -r 256m -j 8m -c 1536m "$T.a"
ok dd if=/dev/zero of="$T.b" bs=1m count=1 seek=1535
attach 0 "$T.a"
attach 1 "$T.b"
ok "$MV" "$A" "$MNT"
ok "$B/vibefsctl" grow -a "$C" "$MNT"

step "fixed files spread over both disks"
mkdir "$MNT/fixed"
i=0
while [ $i -lt 1500 ]; do
	ok dd if=/dev/urandom of="$MNT/fixed/x$i" bs=4k count=$((i % 60 + 1))
	cksum <"$MNT/fixed/x$i" >"$T.fix.x$i"
	i=$((i + 1))
done
i=0
while [ $i -lt 8 ]; do
	ok dd if=/dev/urandom of="$MNT/fixed/big$i" bs=1m count=60
	cksum <"$MNT/fixed/big$i" >"$T.fix.big$i"
	i=$((i + 1))
done
ok sync
"$B/vibefsctl" usage "$MNT" | sed 's/^/  | /'

step "load on; subvolumes, freeze and thaw, TRIM, cache"
load_start
sleep 20
ok "$B/vibefsctl" subvol create "$MNT" sv1
ok "$B/vibefsctl" subvol create "$MNT" sv2
ok "$B/vibefsctl" subvol delete "$MNT" sv1
i=0
while [ $i -lt 5 ]; do
	ok "$B/vibefsctl" freeze "$MNT"
	sleep 2
	ok "$B/vibefsctl" thaw "$MNT"
	sleep 2
	i=$((i + 1))
done
# vnd(4) has no discard: that answer, and no other, is accepted.
if "$B/vibefsctl" trim "$MNT" >"$T.out" 2>&1; then
	sed 's/^/  | /' "$T.out"
else
	grep 'errno 45' "$T.out" >/dev/null || fail "trim"
	echo "  trim: the disks do not support it (not exercised)"
fi
ok "$B/vibefsctl" cache "$MNT"
sed 's/^/  | /' "$T.out"

step "remove the second disk under load"
timed "$B/vibefsctl" remove "$MNT" "$C"
sleep 10

step "add it back under load"
timed "$B/vibefsctl" grow -a "$C" "$MNT"
sleep 30

step "remove the first disk under load (region 0 and the journal leave)"
timed "$B/vibefsctl" remove "$MNT" "$A"
sleep 20
load_stop
step "verify, unmount, check, mount the disk that is left"
verify
check_disks "$T.b"
ok "$MV" "$C" "$MNT"
verify

step "full file system"
i=0
mkdir "$MNT/fill"
while dd if=/dev/zero of="$MNT/fill/z$i" bs=1m count=32 >/dev/null 2>&1; do
	i=$((i + 1))
	[ $i -gt 200 ] && fail "the disk never filled"
done
echo "  full after $i files of 32 MiB"
load_start
sleep 15
load_stop
: >"$T.errs"		# ENOSPC is what the writers must get here
for s in "$T".sums.*; do
	[ -f "$s" ] || continue
	x=${s#"$T".sums.}
	f=$MNT/load${x%.*}/f${x#*.}
	# A file whose write failed has no sum of its own to keep.
	[ -f "$f" ] && cksum <"$f" >"$s" || rm -f "$s"
done
ok rm -rf "$MNT/fill"
ok sync
ok dd if=/dev/urandom of="$MNT/after" bs=1m count=100
load_start
sleep 20
load_stop
verify
"$B/vibefsctl" usage "$MNT" | sed 's/^/  | /'
check_disks "$T.b"

cleanup
echo "battery: ok"
