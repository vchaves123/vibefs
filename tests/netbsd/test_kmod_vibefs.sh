#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
#
# Copyright (c) 2026 Vicente Melo
# All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions
# are met:
# 1. Redistributions of source code must retain the above copyright
#    notice, this list of conditions and the following disclaimer.
# 2. Redistributions in binary form must reproduce the above copyright
#    notice, this list of conditions and the following disclaimer in the
#    documentation and/or other materials provided with the distribution.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.


#
# The kernel module of Vibe FS (vibefs.kmod) on NetBSD: loading and
# unloading (again and again, with no memory left behind), mounts of images
# through vnd(4) with mount_vibefs(8), what the kernel refuses (a disk
# mounted twice, an unload with a mount), the operations battery of
# test_rump_vibefs.sh on the native mount, and a stress of the data path
# (random reads, writes, cuts and mappings, trees copied in parallel, names
# moved), with a check of the image and a compare of the data after each
# unmount.
#
# usage: sh tests/netbsd/test_kmod_vibefs.sh BUILD_DIR KMOD MOUNT_VIBEFS [RUMP_VIBEFS]
#   BUILD_DIR     where newfs_vibefs and vibefsdebug are (the portable build)
#   KMOD          the module (os/netbsd/vibefs_kmod, vibefs.kmod)
#   MOUNT_VIBEFS  the mount_vibefs program (os/netbsd/mount_vibefs)
#   RUMP_VIBEFS   the rump_vibefs program, for the checks of the module
#                 against it (LD_LIBRARY_PATH must find librumpfs_vibefs);
#                 without it they do not run
#
# It must be root on a NetBSD that takes modules (modload) and has vnd(4).
# Without them it says so and exits 1: a gate that could not run is not a
# pass; with VIBEFS_KMOD_SKIP_OK=1 it exits 0 instead (a system with no
# module to test). The module is left unloaded, as it was found; one
# that was already loaded is an error (unload it first).
#
# A bug in the module can stop the machine: run it where that is allowed.
#

PATH=$PATH:/sbin:/usr/sbin
export PATH
B=${1:?usage: test_kmod_vibefs.sh BUILD_DIR KMOD MOUNT_VIBEFS}
KMOD=${2:?usage: test_kmod_vibefs.sh BUILD_DIR KMOD MOUNT_VIBEFS}
MV=${3:?usage: test_kmod_vibefs.sh BUILD_DIR KMOD MOUNT_VIBEFS}
RUMPV=${4:-}
T=${TMPDIR:-/tmp}/vibefs-test-kmod-$$
IMG=$T.img
MNT=$T.mnt
D=$(dirname "$0")
VNDS=$T.vnds
n=0
loaded=0
hold=		# a program that this script started to hold a disk or a lock
vg=		# the LVM volume group this script made
pvdev=

if [ "$(uname -s)" != NetBSD ] || [ "$(id -u)" != 0 ] ||
    ! command -v modload >/dev/null 2>&1 ||
    ! command -v vnconfig >/dev/null 2>&1; then
	echo "test_kmod_vibefs: cannot run (needs root on NetBSD with modload and vnd)"
	[ "${VIBEFS_KMOD_SKIP_OK:-0}" = 1 ] && exit 0
	exit 1
fi

vnd_attach() {
	u=0
	while [ $u -lt 8 ]; do
		if vnconfig vnd$u "$1" >/dev/null 2>&1; then
			echo $u >>"$VNDS"
			echo /dev/vnd${u}d
			return 0
		fi
		u=$((u + 1))
	done
	return 1
}

vnd_detach_all() {
	[ -f "$VNDS" ] || return 0
	for u in $(cat "$VNDS"); do
		k=0
		while ! vnconfig -u vnd$u >/dev/null 2>&1; do
			k=$((k + 1))
			[ $k -gt 50 ] && break
			sleep 0.1
		done
	done
	rm -f "$VNDS"
}

lvm_remove() {
	[ -n "$vg" ] && lvm lvremove -f "$vg" >/dev/null 2>&1 &&
	    lvm vgremove "$vg" >/dev/null 2>&1 && vg=
	[ -z "$vg" ] && [ -n "$pvdev" ] &&
	    lvm pvremove "$pvdev" >/dev/null 2>&1 && pvdev=
}

cleanup() {
	[ -n "$SPM" ] && { umount -f "$SPM" >/dev/null 2>&1; rmdir "$SPM" 2>/dev/null; }
	[ -n "$hold" ] && kill "$hold" >/dev/null 2>&1
	umount "$T.mnt2" >/dev/null 2>&1
	umount -f "$T.mnt2" >/dev/null 2>&1
	umount "$MNT" >/dev/null 2>&1
	umount -f "$MNT" >/dev/null 2>&1
	lvm_remove
	vnd_detach_all
	[ $loaded = 1 ] && modunload vibefs >/dev/null 2>&1
	rm -rf "$IMG" "$IMG".* "$MNT" "$T".*
}

fail() {
	echo "test_kmod_vibefs: FAILED: $*"
	[ -f "$T.out" ] && sed 's/^/  | /' "$T.out"
	dmesg | tail -15 | sed 's/^/  dmesg| /'
	cleanup
	exit 1
}

ok() {
	n=$((n + 1))
	"$@" >"$T.out" 2>&1 || fail "should succeed: $*"
}

out() {
	want=$1; shift
	n=$((n + 1))
	got=$("$@" 2>&1) || fail "should succeed: $*"
	[ "$got" = "$want" ] || fail "$*: got [$got], want [$want]"
}

# Something that must fail.
bad() {
	n=$((n + 1))
	"$@" >"$T.out" 2>&1 && fail "should have failed: $*"
	return 0
}

# What the module counts (vfs.vibefs).
cnt() {
	sysctl -n vfs.vibefs.$1
}

# (the counter is mw: the callers loop on i, and the shell has no locals)
modwait() {
	# modload and modunload are synchronous; the counters are exact after
	# an unmount returns, but the vnodes of a mount go with the next
	# reclaim: give them a moment.
	mw=0
	while [ "$(cnt "$1")" != 0 ]; do
		mw=$((mw + 1))
		[ $mw -gt 50 ] && return 1
		sleep 0.1
	done
	return 0
}

# Whether the module is loaded. modstat -n exits 0 with only the header when
# there is no such module, so the exit status says nothing: look for the row.
isloaded() {
	modstat -n vibefs 2>/dev/null | grep '^vibefs ' >/dev/null
}

trap cleanup 0 1 2 15
mkdir -p "$MNT" || fail "mkdir"
if isloaded; then
	fail "the module vibefs is already loaded: unload it first"
fi
ok cc -O1 -Wall -Wextra -o "$T.fsx" "$D/fsx_vibefs.c"
ok cc -O1 -Wall -o "$T.hlp" "$D/rump_helper.c"
ok cc -O1 -Wall -o "$T.cch" "$D/cache_helper.c"
ok cc -O1 -Wall -Wextra -o "$T.ffl" "$D/fsync_fail.c"
ok cc -O1 -Wall -Wextra -o "$T.mm" "$D/mmap_vibefs.c" -lpthread
ok cc -O1 -Wall -Wextra -o "$T.cio" "$D/cio_vibefs.c" -lpthread
ok "$B/newfs_vibefs" -n kmodtest -M -c 160m "$IMG"
dmesg >"$T.dmesg0"

# Load and unload, several times: the module is there while loaded and the
# system has no trace of it after. No mount works without it.
i=0
while [ $i -lt 4 ]; do
	ok modload "$KMOD"
	loaded=1
	ok isloaded
	out 0 sysctl -n vfs.vibefs.mounts
	out 0 sysctl -n vfs.vibefs.vnodes
	out 0 sysctl -n vfs.vibefs.kmem
	ok modunload vibefs
	loaded=0
	n=$((n + 1)); isloaded && fail "the module is still there"
	n=$((n + 1)); sysctl -n vfs.vibefs.mounts >/dev/null 2>&1 && fail "vfs.vibefs is still there"
	i=$((i + 1))
done
dev=$(vnd_attach "$IMG") || fail "vnd"
bad "$MV" "$dev" "$MNT"
vnd_detach_all

ok modload "$KMOD"
loaded=1

# The same disk twice in one mount, and two mounts of one disk at the same
# time (the test of "one file system per disk" and the mark that the disk is
# taken are one step: exactly one of the two wins, and the disk is free after
# the unmount).
mkdir "$T.mnt2" || fail "mkdir"
dev=$(vnd_attach "$IMG") || fail "vnd"
# mount_vibefs drops a path given twice, so the second name is another node of
# the same disk: the kernel is what must see that it is taken.
rdev=$(stat -f '%Hr %Lr' "$dev") || fail "stat"
mknod "$T.dup" b $rdev || fail "mknod"
bad "$MV" "$dev" "$T.dup" "$MNT"
n=$((n + 1)); [ "$(cnt mounts)" = 0 ] || fail "a refused mount is counted"
r=0
while [ $r -lt 8 ]; do
	"$MV" "$dev" "$MNT" >"$T.m1" 2>&1 &
	p1=$!
	"$MV" "$dev" "$T.mnt2" >"$T.m2" 2>&1 &
	p2=$!
	wait $p1; r1=$?
	wait $p2; r2=$?
	n=$((n + 1))
	if [ $r1 = 0 ] && [ $r2 != 0 ]; then
		umount "$MNT" || fail "umount"
	elif [ $r1 != 0 ] && [ $r2 = 0 ]; then
		umount "$T.mnt2" || fail "umount"
	else
		cat "$T.m1" "$T.m2" >"$T.out"
		fail "two mounts of one disk at once: results $r1 and $r2"
	fi
	r=$((r + 1))
done
vnd_detach_all

# A mount, a second one of the same disk (must be refused, whatever the
# place), the module that stays while there is a mount, and the counters.
dev=$(vnd_attach "$IMG") || fail "vnd"
ok "$MV" "$dev" "$MNT"
out 1 sysctl -n vfs.vibefs.mounts
bad "$MV" "$dev" "$T.mnt2"
bad "$MV" -o ro "$dev" "$MNT"
bad modunload vibefs
ok isloaded
out 1 sysctl -n vfs.vibefs.mounts
n=$((n + 1)); [ "$(cnt kmem)" -gt 0 ] || fail "a mount holds no memory"
# A mount update from read-write to read-only and back (mount_vibefs -o update,ro and
# -o update,rw): the data written before is there, writes are refused while it
# is read-only, a file open for writing makes the update fail with the mount
# unchanged, and after it is read-write again nothing was lost.
ok sh -c "echo still > $MNT/r"
out still cat "$MNT/r"
# A link is made with 0777 less the umask, as on FFS.
ok sh -c "umask 027 && ln -s r /ln27 && umask 022 && ln -s r /ln22"
out lrwxr-x--- stat -f %Sp "/ln27"
out lrwxr-xr-x stat -f %Sp "/ln22"
ok rm "/ln27" "/ln22"
ok "$MV" -o update,ro "$dev" "$MNT"
out still cat "$MNT/r"
bad sh -c "echo x >> $MNT/r"
bad touch "$MNT/new"
bad rm "$MNT/r"
ok "$MV" -o update,ro "$dev" "$MNT"
ok "$MV" -o update,rw "$dev" "$MNT"
ok sh -c "echo more >> $MNT/r"
ok touch "$MNT/new"
ok rm "$MNT/new"
# A writer holds the file: the switch is refused (EBUSY) and the mount stays
# read-write.
ok sh -c "exec 3>>$MNT/r; if $MV -o update,ro $dev $MNT; then exit 1; fi; echo held >&3; exec 3>&-"
ok sh -c "echo after >> $MNT/r"
# A deleted file that is still open: the same.
ok sh -c "echo gone > $MNT/g; exec 3<$MNT/g; rm $MNT/g; if $MV -o update,ro $dev $MNT; then exit 1; fi; exec 3<&-"
ok "$MV" -o update,ro "$dev" "$MNT"
ok "$MV" -o update,rw "$dev" "$MNT"
ok sh -c "echo end >> $MNT/r"
out 5 sh -c "wc -l < $MNT/r | tr -d ' '"
ok sh -c "echo still > $MNT/w"
# Sysctls that look for the mount against unmounts that are refused: they
# once waited for each other, and every sysctl of the system with them.
ok timeout 120 sh -c "exec 3<$MNT/w
	(i=0; while [ \$i -lt 300 ]; do $B/vibefsctl usage $MNT; i=\$((i+1)); done) >/dev/null 2>&1 &
	(i=0; while [ \$i -lt 300 ]; do $B/vibefsctl remove -q $MNT; i=\$((i+1)); done) >/dev/null 2>&1 &
	i=0; while [ \$i -lt 200 ]; do umount $MNT 2>/dev/null && exit 1; i=\$((i+1)); done
	wait"
ok sysctl -n kern.ostype
out still cat "$MNT/w"
out 1 sysctl -n vfs.vibefs.mounts

# Freeze for a snapshot: reading goes on, what changes something waits, and
# thaw works with a create blocked in the directory that is the mount point.
ok "$B/vibefsctl" freeze -l kmod "$MNT"
bad "$B/vibefsctl" freeze "$MNT"
bad "$B/vibefsctl" trim "$MNT"
out 5 sh -c "wc -l < $MNT/r | tr -d ' '"
sh -c "echo waited > $MNT/fz" &
fz=$!
sleep 1
ok kill -0 $fz
ok "$B/vibefsctl" thaw "$MNT/"
wait $fz || fail "the create that waited for the thaw"
out waited cat "$MNT/fz"
bad "$B/vibefsctl" thaw "$MNT"
# A rename waits without stopping lookups elsewhere (the directories it works
# in stay locked); sync and a second freeze do not wait; thaw takes a
# relative path.
ok mkdir "$MNT/fzd"
ok mv "$MNT/fz" "$MNT/fzd/a"
ok "$B/vibefsctl" freeze "$MNT"
mv "$MNT/fzd/a" "$MNT/fzd/b" &
fz=$!
sleep 1
ok kill -0 $fz
ok timeout 10 sh -c "ls $MNT/r $MNT/w >/dev/null"
ok timeout 10 sync
bad timeout 10 "$B/vibefsctl" freeze "$MNT"
ok sh -c "cd ${MNT%/*} && timeout 20 $(cd "$B" && pwd)/vibefsctl thaw ${MNT##*/}"
wait $fz || fail "the rename that waited for the thaw"
out waited cat "$MNT/fzd/b"
ok mv "$MNT/fzd/b" "$MNT/fz2"
# An unmount that waits for a blocked writer: thaw still finds the mount.
ok "$B/vibefsctl" freeze "$MNT"
sh -c "echo parked >> $MNT/fz2" &
fz=$!
sleep 1
umount "$MNT" &
um=$!
sleep 1
timeout 20 "$B/vibefsctl" thaw "$MNT" >"$T.out" 2>&1
wait $fz
wait $um
# The unmount may have found the file still open: then once more.
if mount | grep -q " $MNT "; then ok umount "$MNT"; fi
ok "$MV" "$dev" "$MNT"
out waited sh -c "head -1 $MNT/fz2"
# It thaws on its own; an unmount thaws too (below).
ok "$B/vibefsctl" freeze -t 1 "$MNT"
sleep 3
bad "$B/vibefsctl" thaw "$MNT"
ok "$B/vibefsctl" freeze "$MNT"
bad umount "$MNT"
ok umount -f "$MNT"
vnd_detach_all
modwait mounts || fail "mounts did not go to 0"
modwait vnodes || fail "vnodes did not go to 0"
modwait kmem || fail "the core kept $(cnt kmem) bytes after the unmount"
ok "$B/vibefsdebug" "$IMG" check

# mount -o symperm: the permission bits of a link count, as on FFS. Reading it
# needs r, going through it needs x. Checked as nobody (root passes anyway),
# on a mount point nobody can reach.
SPM=$(mktemp -d /var/tmp/vibefs_symperm.XXXXXX) || fail "mktemp"
as_nobody() { su -m nobody -c "$*"; }
dev=$(vnd_attach "$IMG") || fail "vnd"
ok "$MV" -o symperm "$dev" "$SPM"
ok chmod 755 "$SPM"
ok sh -c "cd $SPM && mkdir spd && echo data > spd/f && chmod 755 spd && chmod 644 spd/f"
ok sh -c "cd $SPM/spd && umask 022 && ln -s f l755 && umask 077 && ln -s f l700 && umask 066 && ln -s f l711 && umask 033 && ln -s f l744"
ok as_nobody "cat $SPM/spd/f"
ok as_nobody "readlink $SPM/spd/l755 && cat $SPM/spd/l755"
bad as_nobody "readlink $SPM/spd/l700"
bad as_nobody "cat $SPM/spd/l700"
bad as_nobody "readlink $SPM/spd/l711"
ok as_nobody "cat $SPM/spd/l711"
ok as_nobody "readlink $SPM/spd/l744"
bad as_nobody "cat $SPM/spd/l744"
ok cat "$SPM/spd/l700"
ok chmod -h 700 "$SPM/spd/l755"
bad as_nobody "cat $SPM/spd/l755"
ok chmod -h 755 "$SPM/spd/l700"
ok as_nobody "cat $SPM/spd/l700"
ok rm -r "$SPM/spd"
ok umount "$SPM"
ok rmdir "$SPM"
vnd_detach_all
modwait kmem || fail "the core kept $(cnt kmem) bytes after a symperm mount"

# Read-only through the kernel (the flag of mount(2)).
dev=$(vnd_attach "$IMG") || fail "vnd"
ok "$MV" -o ro "$dev" "$MNT"
out still cat "$MNT/w"
bad sh -c "echo x > $MNT/w"
bad touch "$MNT/new"
bad rm "$MNT/w"
ok umount "$MNT"
vnd_detach_all
modwait kmem || fail "the core kept $(cnt kmem) bytes after a read-only mount"

# Mounted read-only, made read-write and back, twice, and mounted again.
cycle() {
	ok "$MV" -o ro "$@" "$MNT"
	for k in 1 2; do
		ok "$MV" -o update,rw "$@" "$MNT"
		ok sh -c "echo $k > $MNT/cycle"
		ok "$MV" -o update,ro "$@" "$MNT"
		bad touch "$MNT/no"
		out $k cat "$MNT/cycle"
	done
	ok umount "$MNT"
	ok "$MV" "$@" "$MNT"
	out 2 cat "$MNT/cycle"
	ok rm "$MNT/cycle"
	ok umount "$MNT"
}

# One image, one writer, by whatever way it is reached: the file itself, a
# vnd(4) disk on it (its raw partition or a wedge), rump_vibefs.
busy() {
	bad "$@"
	grep -q "Device busy\|in use\|cannot lock" "$T.out" ||
	    fail "not refused as busy: $*"
}
ok "$B/newfs_vibefs" -n once -M -c 96m "$T.one"
dev=$(vnd_attach "$T.one") || fail "vnd"
# Through vnd first.
ok "$MV" "$dev" "$MNT"
busy "$MV" "$T.one" "$T.mnt2"
busy "$MV" -o ro "$T.one" "$T.mnt2"
ok umount "$MNT"
# The file first.
ok "$MV" "$T.one" "$MNT"
busy "$MV" "$dev" "$T.mnt2"
busy "$MV" -o ro "$dev" "$T.mnt2"
ok umount "$MNT"
# Readers share, and a mount that became read-only is a reader.
ok "$MV" -o ro "$dev" "$MNT"
ok "$MV" -o ro "$T.one" "$T.mnt2"
ok umount "$T.mnt2"
ok umount "$MNT"
for first in "$dev" "$T.one"; do
	ok "$MV" "$first" "$MNT"
	ok "$MV" -o update,ro "$first" "$MNT"
	ok "$MV" -o ro "$T.one" "$T.mnt2"
	busy "$MV" -o update,rw "$first" "$MNT"
	ok umount "$T.mnt2"
	ok "$MV" -o update,rw "$first" "$MNT"
	busy "$MV" -o ro "$T.one" "$T.mnt2"
	ok umount "$MNT"
done
# The block device of the vnd held by a program that locks nothing: the file
# is not taken for writing under it.
sleep 60 <"$dev" &
hold=$!
sleep 1
busy "$MV" "$T.one" "$MNT"
ok "$MV" -o ro "$T.one" "$MNT"
busy "$MV" -o update,rw "$T.one" "$MNT"
ok umount "$MNT"
kill $hold
wait $hold 2>/dev/null
hold=
ok "$MV" "$T.one" "$MNT"
ok umount "$MNT"
# A wedge of the GPT of the image, on the vnd.
ok dkctl "$(basename "${dev%d}")" makewedges
wedge=$(dkctl "$(basename "${dev%d}")" listwedges | sed -n 's/^\(dk[0-9]*\):.*/\1/p' | head -1)
[ -n "$wedge" ] || fail "no wedge on the vnd"
ok "$MV" "/dev/$wedge" "$MNT"
busy "$MV" "$T.one" "$T.mnt2"
ok umount "$MNT"
ok "$MV" "$T.one" "$MNT"
busy "$MV" "/dev/$wedge" "$T.mnt2"
ok umount "$MNT"
cycle "/dev/$wedge"
# The same image on a second unit: no writer gets in, mounted or not.
twin() {
	busy "$@"
	grep -q "attached as vnd" "$T.out" || fail "no unit named: $*"
}
dev2=$(vnd_attach "$T.one") || fail "vnd"
twin "$MV" "/dev/$wedge" "$MNT"
twin "$B/newfs_vibefs" -n oops -M -f "/dev/r$wedge"
twin "$MV" "$dev2" "$MNT"
twin "$B/newfs_vibefs" -n oops -M -f "/dev/r${dev2#/dev/}"
twin "$B/fsck_vibefs" "$dev2"
[ -z "$RUMPV" ] || twin "$RUMPV" "$dev2" "$MNT"
ok "$MV" -o ro "$dev2" "$MNT"
twin "$MV" -o update,rw "$dev2" "$MNT"
ok umount "$MNT"
ok vnconfig -u "$(basename "${dev2%d}")"
sed -i '$d' "$VNDS"
ok "$MV" "$dev" "$MNT"
ok umount "$MNT"
ok dkctl "$(basename "${dev%d}")" delwedge "$wedge"
if [ -n "$RUMPV" ]; then
	ok "$RUMPV" "$T.one" "$MNT"
	busy "$MV" "$dev" "$T.mnt2"
	busy "$MV" "$T.one" "$T.mnt2"
	ok umount "$MNT"
	sleep 1
	ok "$MV" "$dev" "$MNT"
	busy "$RUMPV" "$T.one" "$T.mnt2"
	ok umount "$MNT"
	ok "$RUMPV" "$dev" "$MNT"
	busy "$MV" "$T.one" "$T.mnt2"
	ok umount "$MNT"
	sleep 1
else
	echo "  no rump_vibefs given: the checks against it did not run"
fi
vnd_detach_all
modwait kmem || fail "the core kept $(cnt kmem) bytes after the double mounts"

# Read-only to read-write on block devices: the whole disk of a vnd (above,
# a wedge), a file system of two disks, and a vnd that cannot be written.
ok "$B/newfs_vibefs" -n cyc -M -c 96m "$T.c1" "$T.c2"
c1=$(vnd_attach "$T.c1") || fail "vnd"
c2=$(vnd_attach "$T.c2") || fail "vnd"
cycle "$c1"
cycle "$c1" "$c2"
vnd_detach_all
u=0
while [ $u -lt 8 ] && ! vnconfig -r vnd$u "$T.one" >/dev/null 2>&1; do
	u=$((u + 1))
done
echo $u >>"$VNDS"
ok "$MV" -o ro "/dev/vnd${u}d" "$MNT"
bad "$MV" -o update,rw "/dev/vnd${u}d" "$MNT"
bad touch "$MNT/no"
ok ls "$MNT"
ok umount "$MNT"
vnd_detach_all
ok "$B/fsck_vibefs" -n "$T.one"
rm -f "$T.c1" "$T.c2"
# Two disks, the second one read-only: a read-write mount or update is
# refused before anything is written, to either disk.
unchanged() {
	out "$sum1" md5 -q "$T.c1"
	out "$sum2" md5 -q "$T.c2"
}
ok "$B/newfs_vibefs" -n ro2 -M -c 96m "$T.c1" "$T.c2"
sum1=$(md5 -q "$T.c1")
sum2=$(md5 -q "$T.c2")
c1=$(vnd_attach "$T.c1") || fail "vnd"
u=0
while [ $u -lt 8 ] && ! vnconfig -r vnd$u "$T.c2" >/dev/null 2>&1; do
	u=$((u + 1))
done
echo $u >>"$VNDS"
c2=/dev/vnd${u}d
bad "$MV" "$c1" "$c2" "$MNT"
unchanged
ok "$MV" -o ro "$c1" "$c2" "$MNT"
for k in 1 2; do
	bad "$MV" -o update,rw "$c1" "$c2" "$MNT"
	bad touch "$MNT/no"
	ok ls "$MNT"
	unchanged
done
ok flock -s -n "$T.c1" true
ok umount "$MNT"
unchanged
ok "$B/fsck_vibefs" -n "$c1" "$c2"
vnd_detach_all
# The same disks, nothing repaired, both writable now.
c1=$(vnd_attach "$T.c1") || fail "vnd"
c2=$(vnd_attach "$T.c2") || fail "vnd"
ok "$MV" -o ro "$c1" "$c2" "$MNT"
ok "$MV" -o update,rw "$c1" "$c2" "$MNT"
ok touch "$MNT/yes"
ok umount "$MNT"
ok "$B/fsck_vibefs" -n "$c1" "$c2"
vnd_detach_all
rm -f "$T.c1" "$T.c2"
modwait kmem || fail "the core kept $(cnt kmem) bytes after the updates"

# An update to read-write that fails on the second disk leaves the first one
# shared: nothing keeps an exclusive lock on a read-only mount.
ok "$B/newfs_vibefs" -n two -M -c 96m "$T.d1" "$T.d2"
ok "$MV" "$T.d1" "$T.d2" "$MNT"
ok "$MV" -o update,ro "$T.d1" "$T.d2" "$MNT"
ok flock -s -n "$T.d1" true
ok flock -s -n "$T.d2" true
ok "$MV" -o ro "$T.d1" "$T.d2" "$T.mnt2"
ok umount "$T.mnt2"
( flock -s -n 9 && exec sleep 60 ) 9<"$T.d2" &
hold=$!
sleep 1
busy "$MV" -o update,rw "$T.d1" "$T.d2" "$MNT"
ok flock -s -n "$T.d1" true
kill $hold
wait $hold 2>/dev/null
hold=
ok "$MV" -o update,rw "$T.d1" "$T.d2" "$MNT"
bad flock -s -n "$T.d1" true
bad flock -s -n "$T.d2" true
ok umount "$MNT"
ok flock -n "$T.d1" true
ok flock -n "$T.d2" true
modwait kmem || fail "the core kept $(cnt kmem) bytes after the failed update"
rm -f "$T.one" "$T.d1" "$T.d2"

# An LVM volume made now: its nodes are not in the data base of devname(3),
# and the tools must find its block device all the same.
ok dd if=/dev/zero of="$T.pv" bs=1m count=0 seek=300
dev=$(vnd_attach "$T.pv") || fail "vnd"
rdev=/dev/r${dev#/dev/}
if lvm pvcreate "$rdev" >"$T.out" 2>&1; then
	pvdev=$rdev
	ok lvm vgcreate "vibefstest$$" "$rdev"
	vg=vibefstest$$
	ok lvm lvcreate -L 128m -n l1 "$vg"
	for d in "/dev/mapper/r$vg-l1" "/dev/$vg/rl1" "/dev/$vg/l1"; do
		ok "$B/newfs_vibefs" -n lv -M -f "$d"
		ok "$B/fsck_vibefs" "$d"
		ok "$B/vibefsctl" usage "$d"
	done
	ok "$MV" "/dev/$vg/l1" "$MNT"
	busy "$B/newfs_vibefs" -n oops -M -f "/dev/mapper/r$vg-l1"
	busy "$B/fsck_vibefs" "/dev/$vg/rl1"
	ok umount "$MNT"
	cycle "/dev/$vg/l1"
	ok "$MV" "/dev/$vg/l1" "$MNT"
	n=$((n + 1))
	[ "$(df -k "$MNT" | awk 'NR == 2 { print $2 }')" -le 131072 ] ||
	    fail "the file system is larger than the volume"
	ok umount "$MNT"
	lvm_remove
	[ -z "$vg$pvdev" ] || fail "the LVM volume was not removed"
else
	echo "  LVM does not work here: the checks on a volume did not run"
fi
vnd_detach_all
rm -f "$T.pv"
modwait kmem || fail "the core kept $(cnt kmem) bytes after the LVM volume"

# Mounts and unmounts in a loop, with a little work in each: nothing
# accumulates (the counters are zero between mounts).
i=0
while [ $i -lt 25 ]; do
	dev=$(vnd_attach "$IMG") || fail "vnd"
	ok "$MV" "$dev" "$MNT"
	ok sh -c "echo $i > $MNT/loop; mkdir -p $MNT/ld/$i; cp /bin/ls $MNT/ld/$i/"
	out $i cat "$MNT/loop"
	ok umount "$MNT"
	vnd_detach_all
	modwait vnodes || fail "vnodes ($(cnt vnodes)) left after unmount $i"
	modwait kmem || fail "$(cnt kmem) bytes left after unmount $i"
	i=$((i + 1))
done
ok "$B/vibefsdebug" "$IMG" check

# A disk filled to the end through the kernel: the write that does not fit
# fails with ENOSPC (not a short count), and cp(1) says so by name. The file
# system that is left checks clean.
ok "$B/newfs_vibefs" -n fullk -M -c 24m "$T.full"
dev=$(vnd_attach "$T.full") || fail "vnd"
# vibefsctl usage asks the kernel (vfs.vibefs.usage): it says what df says,
# and 0 on a full disk (the reserve is never counted as available).
usage_avail_kib() {
	"$B/vibefsctl" usage -p "$MNT" | awk '$1 == "total" { print int($4 / 1024) }'
}
df_avail_kib() {
	df -k "$MNT" | awk 'NR == 2 { print $4 }'
}
ok "$MV" "$dev" "$MNT"
out "$(df_avail_kib)" usage_avail_kib
[ "$(df_avail_kib)" -gt 1000 ] || fail "a new file system has no space: $(df_avail_kib)"
# A time set after a write stays when the data goes to the disk later (cp -p).
ok dd if=/dev/urandom of="$MNT/old" bs=64k count=3
ok env TZ=UTC touch -t 200001020304.05 "$MNT/old"
ok sync
ok sleep 2
out 946782245 stat -f %m "$MNT/old"
ok "$T.hlp" ren "$MNT/old" "$MNT/old2"
out 946782245 stat -f %m "$MNT/old2"
ok rm "$MNT/old2"
ok "$T.hlp" fillstrict "$MNT/fill"
out 0 df_avail_kib
out 0 usage_avail_kib
ok "$B/vibefsctl" usage "$MNT"
# Removing the file of a full disk works: the reserve is for the new tree.
ok rm -f "$MNT/fill"
ok sync
out "$(df_avail_kib)" usage_avail_kib
[ "$(df_avail_kib)" -gt 0 ] || fail "nothing available after the removal"
ok dd if=/dev/zero of="$T.big" bs=1m count=40
n=$((n + 1))
if cp "$T.big" "$MNT/big" >"$T.out" 2>&1; then
	fail "a copy of 40 MiB on a disk of 24 MiB worked"
fi
grep -q "No space left on device" "$T.out" || fail "cp on a full disk said: $(cat "$T.out")"
ok rm -f "$MNT/big"
ok umount "$MNT"
vnd_detach_all
modwait kmem || fail "the core kept $(cnt kmem) bytes after the full disk"
ok "$B/vibefsdebug" "$T.full" check
rm -f "$IMG"

# The control channel of the module (vfs.vibefs.ctl): vibefsctl on a native
# mount that has no socket. A grow with a second disk, then
# the removal of the first disk, all with the file system mounted; the file
# system that is left on one disk checks clean and has its files.
ok "$B/newfs_vibefs" -n kctl -M -r 256m -c 160m "$IMG"
ok dd if=/dev/zero of="$T.b" bs=1m count=1 seek=699
deva=$(vnd_attach "$IMG") || fail "vnd"
devb=$(vnd_attach "$T.b") || fail "vnd"
ok "$MV" "$deva" "$MNT"
ok dd if=/dev/urandom of="$MNT/blob" bs=1m count=20
ok cp "$MNT/blob" "$T.blob"
ok sync
# Grow: a plan writes nothing; the real one adds the disk.
avail0=$(df -k "$MNT" | awk 'NR == 2 { print $4 }')
bad "$B/vibefsctl" grow -a relative/path "$MNT"
ok "$B/vibefsctl" grow -N -a "$devb" "$MNT"
out "1" sh -c "'$B/vibefsctl' usage -p '$MNT' | grep -c '^disk'"
ok "$B/vibefsctl" grow -a "$devb" "$MNT"
bad "$B/vibefsctl" grow -a "$devb" "$MNT"
out "2" sh -c "'$B/vibefsctl' usage -p '$MNT' | grep -c '^disk'"
# No disk of the mounted file system can be formatted or repaired: the one
# mount(8) does not show, by its raw or block name or as the file of its
# vnd(4) disk, as much as the one it shows.
rdeva=/dev/r${deva#/dev/}
rdevb=/dev/r${devb#/dev/}
inuse() {
	bad "$@"
	grep -q "in use" "$T.out" || fail "not refused as in use: $*"
}
for d in "$rdeva" "$deva" "$IMG" "$rdevb" "$devb" "$T.b"; do
	inuse "$B/newfs_vibefs" -n oops -M -f "$d"
done
inuse "$B/fsck_vibefs" "$rdevb"
inuse "$B/fsck_vibefs" "$T.b"
# Another partition that shares the blocks of a mounted one.
inuse "$B/newfs_vibefs" -n oops -M -f "${rdevb%d}a"
avail1=$(df -k "$MNT" | awk 'NR == 2 { print $4 }')
[ "$avail1" -gt "$avail0" ] || fail "grow did not give space: $avail0 -> $avail1"
# Remove the first disk: its regions with data go to empty ones of the second
# (a region moves whole).
ok sync
bad "$B/vibefsctl" remove "$MNT" /dev/nonexistent
ok "$B/vibefsctl" remove -N "$MNT" "$deva"
ok "$B/vibefsctl" remove -w "$MNT" "$deva"
bad "$B/vibefsctl" remove "$MNT" "$devb"
# The disk that left was erased: there is nothing of ours on it, and it is
# free. The one that stays is not, although the table still names the other.
bad "$B/vibefsdebug" "$IMG" check
ok "$B/newfs_vibefs" -n gone -M -r 256m -f "$rdeva"
ok dd if=/dev/zero of="$rdeva" bs=1m count=8
inuse "$B/newfs_vibefs" -n oops -M -f "$rdevb"
inuse "$B/newfs_vibefs" -n oops -M -f "$T.b"
ok cmp "$MNT/blob" "$T.blob"
ok dd if=/dev/urandom of="$MNT/blob2" bs=1m count=30
ok cp "$MNT/blob2" "$T.blob2"
ok dd if=/dev/urandom of="$MNT/blob3" bs=1m count=10
ok cp "$MNT/blob3" "$T.blob3"
ok umount "$MNT"
vnd_detach_all
modwait kmem || fail "the core kept $(cnt kmem) bytes after the removal"
ok "$B/vibefsdebug" "$T.b" check
devb=$(vnd_attach "$T.b") || fail "vnd"
ok "$MV" "$devb" "$MNT"
ok cmp "$MNT/blob" "$T.blob"
ok cmp "$MNT/blob2" "$T.blob2"
ok cmp "$MNT/blob3" "$T.blob3"
ok umount "$MNT"
# The subvol= option is gone: refused as any unknown one.
bad "$MV" -o subvol=1 "$devb" "$MNT"
vnd_detach_all
modwait kmem || fail "the core kept $(cnt kmem) bytes after the control tests"
rm -f "$IMG" "$T.b" "$T.blob" "$T.blob2" "$T.blob3"

# A grow after a removal: the table keeps the place of the disk that left,
# and a third disk goes in all the same.
ok "$B/newfs_vibefs" -n kctl2 -M -r 256m -c 160m "$IMG"
ok dd if=/dev/zero of="$T.b" bs=1m count=1 seek=699
ok dd if=/dev/zero of="$T.c" bs=1m count=1 seek=699
deva=$(vnd_attach "$IMG") || fail "vnd"
devb=$(vnd_attach "$T.b") || fail "vnd"
devc=$(vnd_attach "$T.c") || fail "vnd"
ok "$MV" "$deva" "$MNT"
ok dd if=/dev/urandom of="$MNT/blob" bs=1m count=20
ok cp "$MNT/blob" "$T.blob"
ok sync
ok "$B/vibefsctl" grow -a "$devb" "$MNT"
ok "$B/vibefsctl" remove -w "$MNT" "$deva"
ok "$B/vibefsctl" grow -a "$devc" "$MNT"
ok cmp "$MNT/blob" "$T.blob"
ok dd if=/dev/urandom of="$MNT/blob2" bs=1m count=30
ok cp "$MNT/blob2" "$T.blob2"
ok sync
ok cmp "$MNT/blob2" "$T.blob2"
ok umount "$MNT"
vnd_detach_all
modwait kmem || fail "the core kept $(cnt kmem) bytes after the grow that followed a removal"
rm -f "$IMG" "$T.b" "$T.c" "$T.blob" "$T.blob2"
echo "  the control channel of the module (grow, remove) passed"

# The removal in the background: status, cancel, wait, and what is refused
# meanwhile. A removal that ends before the next command leaves that part
# unexercised: the test says so instead of failing.
has() {
	n=$((n + 1))
	grep -q -e "$1" "$T.out" || fail "output lacks \"$1\""
}
running() {
	"$B/vibefsctl" remove -q -p "$MNT" 2>/dev/null | grep 'state=running' >/dev/null
}
ok "$B/newfs_vibefs" -n bg -M -r 256m -c 600m "$IMG"
ok dd if=/dev/zero of="$T.b" bs=1m count=1 seek=899
deva=$(vnd_attach "$IMG") || fail "vnd"
devb=$(vnd_attach "$T.b") || fail "vnd"
rdeva=/dev/r${deva#/dev/}
ok "$MV" "$deva" "$MNT"
ok "$B/vibefsctl" grow -a "$devb" "$MNT"
ok dd if=/dev/urandom of="$MNT/blob" bs=1m count=300
ok cp "$MNT/blob" "$T.blob"
ok sync
ok "$B/vibefsctl" remove -q "$MNT"
has "no disk was removed"
bad "$B/vibefsctl" remove -c "$MNT"
ok "$B/vibefsctl" remove "$MNT" "$deva"
if running; then
	ok "$B/vibefsctl" remove -q "$MNT"
	ok "$B/vibefsctl" usage "$MNT"
	bad "$B/vibefsctl" remove "$MNT" "$devb"
	bad "$B/vibefsctl" grow "$MNT"
	has "being removed"
	bad "$B/vibefsctl" freeze "$MNT"
	has "being removed"
	bad "$B/vibefsctl" trim "$MNT"
	bad "$MV" -o update,ro "$deva" "$MNT"
	bad umount "$MNT"
	ok dd if=/dev/urandom of="$MNT/during" bs=1m count=4
	ok "$B/vibefsctl" remove -c -w "$MNT"
	has "was cancelled"
	ok "$B/vibefsctl" remove -q -p "$MNT"
	has "state=cancelled"
	out "2" sh -c "'$B/vibefsctl' usage -p '$MNT' | grep -c '^disk'"
	ok cmp "$MNT/blob" "$T.blob"
	ok "$B/vibefsctl" remove -w "$MNT" "$deva"
else
	echo "  (the removal ended at once: cancel and umount not exercised)"
fi
# Right after -w the disk is free.
ok "$B/newfs_vibefs" -n gone -M -r 256m -f "$rdeva"
ok dd if=/dev/zero of="$rdeva" bs=1m count=8
ok "$B/vibefsctl" remove -q "$MNT"
has "removed:"
ok cmp "$MNT/blob" "$T.blob"
# A forced unmount cancels the removal under way and leaves the system clean.
ok "$B/vibefsctl" grow -f -a "$deva" "$MNT"
ok sync
ok "$B/vibefsctl" remove "$MNT" "$devb"
ok umount -f "$MNT"
vnd_detach_all
modwait kmem || fail "the core kept $(cnt kmem) bytes after umount -f"
deva=$(vnd_attach "$IMG") || fail "vnd"
if "$B/vibefsctl" scan -p "$T.b" | grep '^fs' >/dev/null; then
	devb=$(vnd_attach "$T.b") || fail "vnd"
	ok "$MV" "$deva" "$devb" "$MNT"
else
	echo "  (the removal ended before the forced unmount)"
	ok "$MV" "$deva" "$MNT"
fi
ok cmp "$MNT/blob" "$T.blob"
ok umount "$MNT"
vnd_detach_all
ok "$B/fsck_vibefs" -n "$IMG" "$T.b"
modwait kmem || fail "the core kept $(cnt kmem) bytes after the background removal"
rm -f "$IMG" "$T.b" "$T.blob"
echo "  the removal in the background passed"

# The operations of test_rump_vibefs.sh, on the native mount.
ok env VIBEFS_NATIVE="$MV" sh "$D/test_rump_vibefs.sh" "$B" -
modwait kmem || fail "$(cnt kmem) bytes left after the operations battery"
modwait vnodes || fail "vnodes left after the operations battery"
echo "  the operations battery passed on the module"

# Stress of the data path.
ok "$B/newfs_vibefs" -n kmodstress -M -c 400m "$IMG"
dev=$(vnd_attach "$IMG") || fail "vnd"
ok "$MV" "$dev" "$MNT"
# Random operations against a model, three files at the same time.
for s in 1 2 3; do
	"$T.fsx" -n 6000 -s $s -l 300000 "$MNT/fsx$s" >"$T.fsx$s.out" 2>&1 &
done
wait
for s in 1 2 3; do
	n=$((n + 1)); grep -q ": ok" "$T.fsx$s.out" || { cat "$T.fsx$s.out" >"$T.out"; fail "fsx $s"; }
done
# A bigger file, with only the plain calls, and then a longer run.
ok "$T.fsx" -n 4000 -s 4 -l 8000000 "$MNT/fsxbig"
ok "$T.fsx" -n 20000 -s 5 -l 100000 "$MNT/fsxlong"
# Trees copied at the same time (the sources of the system), read back and
# compared, then archived and extracted.
SRC=/usr/include
[ -d "$SRC" ] || SRC=/usr/share
ok mkdir "$MNT/t1" "$MNT/t2" "$MNT/t3"
(cp -R "$SRC" "$MNT/t1/a" 2>"$T.cp1"; echo $? >"$T.cp1.rc") &
(cp -R "$SRC" "$MNT/t2/a" 2>"$T.cp2"; echo $? >"$T.cp2.rc") &
(cp -R /usr/bin "$MNT/t3/bin" 2>"$T.cp3"; echo $? >"$T.cp3.rc") &
(find "$MNT" -type f >/dev/null 2>&1; find "$MNT" -type d >/dev/null 2>&1) &
wait
for k in 1 2 3; do
	n=$((n + 1)); [ "$(cat "$T.cp$k.rc")" = 0 ] || { cat "$T.cp$k" >"$T.out"; fail "cp -R $k"; }
done
ok diff -r "$SRC" "$MNT/t1/a"
ok diff -r "$SRC" "$MNT/t2/a"
ok diff -r /usr/bin "$MNT/t3/bin"
ok sh -c "cd $MNT/t1 && tar cf $MNT/t1.tar a"
ok mkdir "$MNT/t1x"
ok sh -c "cd $MNT/t1x && tar xpf $MNT/t1.tar"
ok diff -r "$SRC" "$MNT/t1x/a"
# Names moved and trees removed with other work going on.
(i=0; while [ $i -lt 100 ]; do mv "$MNT/t2/a" "$MNT/t2/b" 2>/dev/null; mv "$MNT/t2/b" "$MNT/t2/a" 2>/dev/null; i=$((i + 1)); done) &
(i=0; while [ $i -lt 100 ]; do ls -lR "$MNT/t3" >/dev/null 2>&1; i=$((i + 1)); done) &
(rm -rf "$MNT/t1x") &
wait
[ -d "$MNT/t2/a" ] || [ -d "$MNT/t2/b" ] || fail "a moved tree is lost"
n=$((n + 1))
[ -d "$MNT/t1x" ] && fail "the tree that was removed is still there"
n=$((n + 1))
sync
ok "$T.hlp" coherence "$MNT/coh"
ok "$T.hlp" mapro "$MNT/mapro"
ok "$T.hlp" sock "$MNT/sock"
# Reads through the page cache against writes, mappings, size changes, atime.
ok mkdir "$MNT/cache"
ok "$T.cch" "$MNT/cache"
ok sh -c "md5 $MNT/fsxbig $MNT/fsxlong $MNT/t1.tar > $T.md5a"
ok umount "$MNT"
vnd_detach_all
modwait kmem || fail "$(cnt kmem) bytes left after the stress"
ok "$B/vibefsdebug" "$IMG" check
# Mounted again: the same data, and what was moved is where it was left.
dev=$(vnd_attach "$IMG") || fail "vnd"
ok "$MV" "$dev" "$MNT"
ok sh -c "md5 $MNT/fsxbig $MNT/fsxlong $MNT/t1.tar > $T.md5b"
ok cmp "$T.md5a" "$T.md5b"
ok diff -r /usr/bin "$MNT/t3/bin"
ok rm -rf "$MNT/t1" "$MNT/t2" "$MNT/t3" "$MNT/fsxbig" "$MNT/fsxlong"
ok umount "$MNT"
vnd_detach_all
ok "$B/vibefsdebug" "$IMG" check
echo "  the stress passed"

# Big transfers on the disk (nbdev_bio of MAXPHYS buffers, 16 in flight; the
# 1 MiB chunk of VOP_READ and VOP_WRITE): single write(2)/read(2) calls of
# 1 MiB - 1, 1 MiB, 1 MiB + 1, 2 MiB + 1 and 5 MiB, a file written in pieces
# that start in the middle of a block, and the data read back from the disk
# after an unmount (not from the page cache).
rm -f "$IMG"
ok "$B/newfs_vibefs" -n kmodbig -M -c 400m "$IMG"
dev=$(vnd_attach "$IMG") || fail "vnd"
rdev=$(echo "$dev" | sed 's,/dev/,/dev/r,')
# The buffer cache of the block device holds the old blocks (the mount must not
# be fooled by them, nor the reads after the unmount).
ok dd if="$dev" of=/dev/null bs=1m count=16
ok "$MV" "$dev" "$MNT"
for sz in 1048575 1048576 1048577 2097153 5242880; do
	ok dd if=/dev/urandom of="$T.src$sz" bs=$sz count=1
	ok dd if="$T.src$sz" of="$MNT/big$sz" bs=$sz count=1
done
# 3 MiB + 7 bytes written in 700001-byte pieces: starts and ends inside blocks.
ok dd if=/dev/urandom of="$T.srcp" bs=3145735 count=1
ok dd if="$T.srcp" of="$MNT/piece" bs=700001
# A hole of 3 MiB in the middle of a file, and one big read over all of it.
ok sh -c "dd if=/dev/zero bs=1 count=0 seek=3145728 of=$MNT/holey 2>/dev/null; echo end >>$MNT/holey"
ok umount "$MNT"
vnd_detach_all
ok "$B/vibefsdebug" "$IMG" check
dev=$(vnd_attach "$IMG") || fail "vnd"
rdev=$(echo "$dev" | sed 's,/dev/,/dev/r,')
ok "$MV" "$dev" "$MNT"
for sz in 1048575 1048576 1048577 2097153 5242880; do
	n=$((n + 1)); cmp "$T.src$sz" "$MNT/big$sz" || fail "big$sz differs after the remount"
	ok dd if="$MNT/big$sz" of="$T.out$sz" bs=$sz count=1
	n=$((n + 1)); cmp "$T.src$sz" "$T.out$sz" || fail "read(2) of $sz differs"
	ok dd if="$MNT/big$sz" of="$T.out$sz" bs=1048577
	n=$((n + 1)); cmp "$T.src$sz" "$T.out$sz" || fail "read(2) of 1 MiB + 1 differs on big$sz"
done
n=$((n + 1)); cmp "$T.srcp" "$MNT/piece" || fail "piece differs after the remount"
out 3145732 sh -c "wc -c <$MNT/holey | tr -d ' '"
out 3145728 sh -c "head -c 3145728 $MNT/holey | wc -c | tr -d ' '"
out 0 sh -c "head -c 3145728 $MNT/holey | tr -d '\\000' | wc -c | tr -d ' '"
ok umount "$MNT"
vnd_detach_all
# What the block device shows (cached) is what the raw one shows, after the
# unmount: no stale copy was left in the buffer cache by the bypass.
dev=$(vnd_attach "$IMG") || fail "vnd"
rdev=$(echo "$dev" | sed 's,/dev/,/dev/r,')
ok sh -c "dd if=$dev bs=1m 2>/dev/null | md5 >$T.blk; dd if=$rdev bs=1m 2>/dev/null | md5 >$T.raw"
n=$((n + 1)); cmp "$T.blk" "$T.raw" || fail "the block device shows stale data after an unmount"
vnd_detach_all
ok "$B/vibefsdebug" "$IMG" check
echo "  big transfers passed"

# Out of the module: no leak, and it unloads.
modwait mounts || fail "mounts left"
modwait vnodes || fail "vnodes left"
modwait kmem || fail "$(cnt kmem) bytes left"
ok modunload vibefs
loaded=0
dmesg >"$T.dmesg1"
n=$((n + 1)); diff "$T.dmesg0" "$T.dmesg1" | grep -q "not given back" && fail "the module reported a leak when it was unloaded"
# And again: the module that was unloaded loads and mounts as the first time.
ok modload "$KMOD"
loaded=1
dev=$(vnd_attach "$IMG") || fail "vnd"
ok "$MV" "$dev" "$MNT"
ok sh -c "echo again > $MNT/again"
out again cat "$MNT/again"
ok umount "$MNT"
vnd_detach_all

# Mappings against the write-behind, with data blocks of a page and larger.
for b in 4k 64k; do
	ok "$B/newfs_vibefs" -n kmodmm -M -b $b -c 128m "$T.mmimg"
	dev=$(vnd_attach "$T.mmimg") || fail "vnd"
	ok "$MV" "$dev" "$MNT"
	ok "$T.mm" write "$MNT"
	ok "$T.mm" full "$MNT"
	# O_DIRECT alone, then the flag of a directory, which new files
	# take, then the mount option.
	ok "$T.cio" write "$MNT/db"
	ok mkdir "$MNT/cio"
	ok "$B/vibefsctl" cio on "$MNT/cio"
	ok "$T.cio" write "$MNT/cio/db"
	"$B/vibefsctl" cio status "$MNT/cio/db" "$MNT/db" >"$T.out" ||
	    fail "cio status"
	grep -q "cio/db: cio on" "$T.out" || fail "the flag is not inherited"
	grep -q "/db: cio off" "$T.out" || fail "the flag spread"
	ok umount "$MNT"
	ok "$MV" -o cio "$dev" "$MNT"
	ok "$T.cio" write "$MNT/db3"
	ok umount "$MNT"
	ok "$MV" "$dev" "$MNT"
	ok "$T.mm" check "$MNT"
	ok "$T.cio" check "$MNT/db"
	ok "$T.cio" check "$MNT/cio/db"
	ok "$T.cio" check "$MNT/db3"
	ok umount "$MNT"
	vnd_detach_all
	ok "$B/vibefsdebug" "$T.mmimg" check
	rm -f "$T.mmimg"
done
echo "  mappings passed"

# The disk goes away under a mount: no fsync may succeed after that.
ok "$B/newfs_vibefs" -n gone -M -c 64m "$T.gone"
dev=$(vnd_attach "$T.gone") || fail "vnd"
ok "$MV" "$dev" "$MNT"
unit=${dev#/dev/}
ok "$T.ffl" "$MNT" "${unit%d}"
ok umount "$MNT"
rm -f "$VNDS"
echo "  fsync after a disk failure passed"
ok modunload vibefs
loaded=0
ok "$B/vibefsdebug" "$IMG" check

echo "test_kmod_vibefs: $n checks passed"
