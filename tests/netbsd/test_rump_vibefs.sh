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
# rump_vibefs on NetBSD: a file system on an image, mounted in user space
# through rump and puffs, used with the system's own tools, unmounted,
# checked with vibefsdebug and mounted again to see that the data stayed.
#
# usage: sh tests/netbsd/test_rump_vibefs.sh BUILD_DIR RUMP_VIBEFS
#   BUILD_DIR     where newfs_vibefs and vibefsdebug are (the portable build)
#   RUMP_VIBEFS   the rump_vibefs program (os/netbsd/rump_vibefs)
#
# The same checks run on the module of the kernel (vibefs.kmod) when
# VIBEFS_NATIVE is set in the environment to the mount_vibefs program
# (os/netbsd/mount_vibefs; RUMP_VIBEFS is not used then, "-" will do): each
# image is attached to a vnd(4) disk and mounted through mount(2). The
# module must be loaded; tests/netbsd/test_kmod_vibefs.sh loads it, runs
# this script and does the tests that only the kernel has.
#
# It needs to be root (puffs mounts are made through /dev/puffs; a native
# mount needs the module and vnd) and a NetBSD, and a C compiler for
# rump_helper.c. Without them it says so and exits 1: a gate that could not
# run is not a pass. Set VIBEFS_RUMP_SKIP_OK=1 to have it exit 0 (skipped)
# instead, for a build of every system that has no rump to test with.
#

PATH=$PATH:/sbin:/usr/sbin
export PATH
B=${1:?usage: test_rump_vibefs.sh BUILD_DIR RUMP_VIBEFS}
RUMP=${2:?usage: test_rump_vibefs.sh BUILD_DIR RUMP_VIBEFS}
T=${TMPDIR:-/tmp}/vibefs-test-rump-$$
IMG=$T.img
MNT=$T.mnt
n=0

NATIVE=${VIBEFS_NATIVE:-}
have=0
if [ -n "$NATIVE" ]; then
	need="the module vibefs loaded and vnd"
	[ "$(uname -s)" = NetBSD ] && [ "$(id -u)" = 0 ] &&
	    sysctl -n vfs.vibefs.mounts >/dev/null 2>&1 && have=1
else
	need=puffs
	[ "$(uname -s)" = NetBSD ] && [ "$(id -u)" = 0 ] &&
	    [ -c /dev/puffs ] && have=1
fi
if [ $have = 0 ]; then
	echo "test_rump_vibefs: cannot run (needs root on NetBSD with $need)"
	[ "${VIBEFS_RUMP_SKIP_OK:-0}" = 1 ] && exit 0
	exit 1
fi

# The vnd(4) units this run attached (native mounts), one per line.
VNDS=$T.vnds

# Attaches image to a free vnd; prints the block device of the whole disk.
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

# Detaches what vnd_attach attached (the wedges of the image go with it).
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

# vmount [-o options] image...: mounts the disks on $MNT (rump, or the
# kernel through vnd); the status is the one of the mount.
vmount() {
	if [ -z "$NATIVE" ]; then
		o=
		if [ "$1" = -o ]; then
			o="-o $2"
			shift 2
		fi
		"$RUMP" $o "$@" "$MNT"
		return
	fi
	o=
	if [ "$1" = -o ]; then
		o="-o $2"
		shift 2
	fi
	devs=
	for im in "$@"; do
		d=$(vnd_attach "$im") || { vnd_detach_all; return 1; }
		devs="$devs $d"
	done
	$NATIVE $o $devs "$MNT"
	rc=$?
	[ $rc != 0 ] && vnd_detach_all
	return $rc
}

cleanup() {
	umount "$MNT" >/dev/null 2>&1
	umount -f "$MNT" >/dev/null 2>&1
	vnd_detach_all
	rm -rf "$IMG" "$IMG".* "$MNT" "$T".*
}

fail() {
	echo "test_rump_vibefs: FAILED: $*"
	[ -f "$T.out" ] && sed 's/^/  | /' "$T.out"
	cleanup
	exit 1
}

ok() {
	n=$((n + 1))
	"$@" >"$T.out" 2>&1 || fail "should succeed: $*"
}

# Like ok, but the output must be exactly the first argument.
out() {
	want=$1; shift
	n=$((n + 1))
	got=$("$@" 2>&1) || fail "should succeed: $*"
	[ "$got" = "$want" ] || fail "$*: got [$got], want [$want]"
}

# Something that must fail (and leave the file system as it was).
nowrite() {
	n=$((n + 1))
	"$@" >"$T.out" 2>&1 && fail "should have failed: $*"
	return 0
}

# One system call of names that must fail with the errno named first.
failop() {
	n=$((n + 1))
	"$H" failop "$@" >"$T.out" 2>&1 || fail "failop $*"
}

# What must not change on a read-only mount, and the things it must refuse.
readonlybattery() {
	nowrite mkdir "$MNT/nd"
	nowrite rm "$MNT/ov"
	nowrite rmdir "$MNT/emptyd"
	nowrite chmod 777 "$MNT/f"
	nowrite chown 1:1 "$MNT/f"
	nowrite chflags nodump "$MNT/ov"
	nowrite ln "$MNT/f" "$MNT/hl"
	nowrite ln -s x "$MNT/sl"
	nowrite mv "$MNT/f" "$MNT/g"
	nowrite mv "$MNT/f" "$MNT/d/f"
	nowrite sh -c "echo x >> $MNT/ov"
	nowrite sh -c "echo x > $MNT/ov"
	nowrite dd if=/dev/null of="$MNT/ov" bs=1 seek=3 count=0
	nowrite touch "$MNT/ov"
	nowrite mkfifo "$MNT/ff"
	nowrite mknod "$MNT/nn" c 1 1
}

mountfs() {
	vmount "$@" "$IMG" >"$T.out" 2>&1 || fail "mount $*"
	n=$((n + 1))
}

umountfs() {
	umount "$MNT" >"$T.out" 2>&1 || fail "umount"
	n=$((n + 1))
	if [ -n "$NATIVE" ]; then
		# The kernel is done with the disks when umount returns.
		vnd_detach_all
		return 0
	fi
	# The rump process ends after the unmount.
	i=0
	while pgrep -f "rump_vibefs.*${1:-$IMG}" >/dev/null 2>&1; do
		i=$((i + 1))
		[ $i -gt 100 ] && fail "rump_vibefs did not exit"
		sleep 0.1
	done
}

trap cleanup 0 1 2 15
mkdir -p "$MNT" || fail "mkdir"
D=$(dirname "$0")
H=$T.hlp
ok cc -O1 -Wall -o "$H" "$D/rump_helper.c"
ok "$B/newfs_vibefs" -n rumptest -M -c 96m "$IMG"

# Mounts that must fail, in a loop, so that a leak of a device or of the
# mount shows (the last good mount is below): zeros, a truncated image, a
# file that is not there, a cache that cannot be, two disks of different file
# systems.
ok dd if=/dev/zero of="$T.bad" bs=1048576 count=8
ok dd if="$IMG" of="$T.trunc" bs=1024 count=100
ok "$B/newfs_vibefs" -n other -M -c 96m "$T.other"
i=0
while [ $i -lt 10 ]; do
	n=$((n + 1))
	vmount "$T.bad" >"$T.out" 2>&1 && fail "mounted zeros"
	n=$((n + 1))
	vmount "$T.trunc" >"$T.out" 2>&1 && fail "mounted a truncated image"
	i=$((i + 1))
done
n=$((n + 1)); vmount "$T.missing" >"$T.out" 2>&1 && fail "mounted a file that is not there"
n=$((n + 1)); vmount -o cache=2000000 "$IMG" >"$T.out" 2>&1 && fail "mounted with a cache of 2 TiB"
n=$((n + 1)); vmount "$IMG" "$T.other" >"$T.out" 2>&1 && fail "mounted disks of two file systems"
n=$((n + 1)); [ -z "$(mount | grep "$MNT")" ] || fail "a failed mount is in the mount table"
mountfs

ok chmod 755 "$MNT"

# Names and files.
ok mkdir "$MNT/d" "$MNT/d/e"
ok sh -c "echo hello > $MNT/d/a"
out hello cat "$MNT/d/a"
ok ln "$MNT/d/a" "$MNT/d/hard"
ok ln -s a "$MNT/d/sym"
out a readlink "$MNT/d/sym"
out hello cat "$MNT/d/sym"
out hello cat "$MNT/d/hard"
out 2 stat -f %l "$MNT/d/a"
ok mv "$MNT/d/a" "$MNT/d/e/b"
out hello cat "$MNT/d/e/b"
out hello cat "$MNT/d/hard"
ok rm "$MNT/d/hard"
out 1 stat -f %l "$MNT/d/e/b"
# rmdir of a directory with something in it must fail, then work
n=$((n + 1)); rmdir "$MNT/d/e" 2>/dev/null && fail "rmdir of a full directory"
ok rm "$MNT/d/e/b"
ok rmdir "$MNT/d/e"
n=$((n + 1)); [ -e "$MNT/d/e" ] && fail "directory still there"

# Attributes.
ok touch "$MNT/f"
ok chmod 640 "$MNT/f"
out 100640 stat -f %p "$MNT/f"
ok chown 1234:4321 "$MNT/f"
out 1234:4321 stat -f %u:%g "$MNT/f"
ok env TZ=UTC touch -t 200001020304.05 "$MNT/f"
out 946782245 stat -f %m "$MNT/f"
ok chflags nodump "$MNT/f"
out 1 stat -f %f "$MNT/f"
# The times: a change of mode moves ctime; a cut to the size the file has
# moves mtime and ctime.
c0=$(stat -f %c "$MNT/f")
sleep 1
ok chmod 600 "$MNT/f"
n=$((n + 1)); [ "$(stat -f %c "$MNT/f")" -gt "$c0" ] || fail "chmod did not move ctime"
ok chmod 640 "$MNT/f"
ok sh -c "printf 1234 > $MNT/same"
ok env TZ=UTC touch -t 200001020304.05 "$MNT/same"
ok dd if=/dev/null of="$MNT/same" bs=1 seek=4 count=0
out 4 stat -f %z "$MNT/same"
n=$((n + 1)); [ "$(stat -f %m "$MNT/same")" -gt 946782245 ] || fail "a cut to the same size did not move mtime"
# Writing back later does not move the times of a write: make compares them.
# The puffs of rump keeps them itself and gives the mtime back with a setattr,
# which moves the ctime.
tf=%Fm
[ -n "$NATIVE" ] && tf='%Fm %Fc'
ok dd if=/dev/zero of="$MNT/old" bs=64k count=4
ok dd if=/dev/zero of="$MNT/tiny" bs=10 count=1
sleep 1
ok dd if=/dev/zero of="$MNT/new" bs=64k count=4
t0=$(stat -f "$tf" "$MNT/old" "$MNT/tiny" "$MNT/new")
sleep 1
ok sync
sleep 3
out "$t0" stat -f "$tf" "$MNT/old" "$MNT/tiny" "$MNT/new"
ok rm "$MNT/old" "$MNT/tiny" "$MNT/new"
# A directory has its links: . and .., and one per directory inside.
ok mkdir "$MNT/lk" "$MNT/lk/s"
out 3 stat -f %l "$MNT/lk"
ok rmdir "$MNT/lk/s"
out 2 stat -f %l "$MNT/lk"
ok rmdir "$MNT/lk"
# Flags: append-only, and the file opened for writing before and after.
ok sh -c "printf 'base\n' > $MNT/ap"
ok chflags uappnd "$MNT/ap"
out 4 stat -f %f "$MNT/ap"
nowrite sh -c "echo x > $MNT/ap"
ok sh -c "echo more >> $MNT/ap"
out "base
more" cat "$MNT/ap"
nowrite dd if=/dev/zero of="$MNT/ap" bs=1 count=1 conv=notrunc
ok chflags nouappnd "$MNT/ap"
# The write that was append-only now goes where it is told.
ok sh -c "printf ZZ | dd of=$MNT/ap bs=2 count=1 conv=notrunc"
out "ZZse
more" cat "$MNT/ap"
# On the disk too, not only in a cache of the host.
umountfs
mountfs
out "ZZse
more" cat "$MNT/ap"
out 10 stat -f %z "$MNT/ap"
ok chflags uchg "$MNT/ap"
nowrite rm "$MNT/ap"
nowrite sh -c "echo x >> $MNT/ap"
ok chflags nouchg "$MNT/ap"
ok rm "$MNT/ap"
# BSD groups: a new file takes the group of its directory.
ok mkdir "$MNT/gdir"
ok chgrp 4321 "$MNT/gdir"
ok chmod 777 "$MNT/gdir"
ok touch "$MNT/gdir/bsd"
out 4321 stat -f %g "$MNT/gdir/bsd"

# Data: a few sizes, across the chunk and block sizes, read back and
# compared with the source.
for sz in 1 511 4095 4096 4097 65535 65536 65537 1048576 5000000; do
	ok dd if=/dev/urandom of="$T.src" bs=$sz count=1
	ok dd if="$T.src" of="$MNT/data$sz" bs=$sz count=1
	ok cmp "$T.src" "$MNT/data$sz"
	out $sz stat -f %z "$MNT/data$sz"
done
# Overwrite in the middle and append, then compare with the same done
# on a copy outside.
ok dd if=/dev/urandom of="$T.src" bs=100000 count=1
cp "$T.src" "$T.ref"; cp "$T.src" "$MNT/ov"
ok dd if=/dev/urandom of="$T.patch" bs=3000 count=1
ok dd if="$T.patch" of="$T.ref" bs=3000 seek=7 conv=notrunc
ok dd if="$T.patch" of="$MNT/ov" bs=3000 seek=7 conv=notrunc
ok sh -c "cat $T.patch >> $T.ref"
ok sh -c "cat $T.patch >> $MNT/ov"
ok cmp "$T.ref" "$MNT/ov"
# Truncate down and up: the part past the cut reads as zeros.
ok sh -c "echo 12345678 > $MNT/tr"
ok dd if=/dev/null of="$MNT/tr" bs=1 seek=4 count=0
out 4 stat -f %z "$MNT/tr"
ok dd if=/dev/null of="$MNT/tr" bs=1 seek=20 count=0
out 20 stat -f %z "$MNT/tr"
ok dd if="$MNT/tr" of="$T.tail" bs=1 skip=4
ok dd if=/dev/zero of="$T.zero" bs=1 count=16
ok cmp "$T.tail" "$T.zero"
# A sparse file.
ok dd if=/dev/zero of="$MNT/sparse" bs=1 count=1 seek=1000000000
out 1000000001 stat -f %z "$MNT/sparse"
# mmap'ed read of a file (exec path): the shell script runs from the fs.
ok sh -c "printf '#!/bin/sh\necho ran\n' > $MNT/prog"
ok chmod 755 "$MNT/prog"
out ran "$MNT/prog"
# Special files.
ok mkfifo "$MNT/fifo"
out fifo-data sh -c "(echo fifo-data > $MNT/fifo) & cat $MNT/fifo; wait"
ok mknod "$MNT/null" c 2 2
out "c" sh -c "ls -l $MNT/null | cut -c1"
ok sh -c "echo through > $MNT/null"
ok mknod "$MNT/chr" c 13 7
ok mknod "$MNT/blk" b 4 9
out "13 7" stat -f "%Hr %Lr" "$MNT/chr"
out "4 9" stat -f "%Hr %Lr" "$MNT/blk"
out b sh -c "ls -l $MNT/blk | cut -c1"
# Directory listing with many names (more than one readdir buffer).
ok mkdir "$MNT/many"
i=0; while [ $i -lt 600 ]; do : > "$MNT/many/file_with_a_long_name_$i"; i=$((i + 1)); done
out 600 sh -c "ls $MNT/many | wc -l | tr -d ' '"
ok sh -c "rm $MNT/many/file_with_a_long_name_1*"
out 489 sh -c "ls $MNT/many | wc -l | tr -d ' '"
ok sh -c "rm -rf $MNT/many"
# Renames: over an existing name, directories between parents, a directory
# into itself or onto a full one, two names of one file, link of a directory.
ok mkdir "$MNT/rn" "$MNT/rn/p1" "$MNT/rn/p2"
ok sh -c "echo A > $MNT/rn/fa; echo B > $MNT/rn/fb"
ok mv "$MNT/rn/fa" "$MNT/rn/fb"
out A cat "$MNT/rn/fb"
n=$((n + 1)); [ -e "$MNT/rn/fa" ] && fail "the old name is still there"
ok mkdir "$MNT/rn/p1/sub"
out 3 stat -f %l "$MNT/rn/p1"
out 2 stat -f %l "$MNT/rn/p2"
ok mv "$MNT/rn/p1/sub" "$MNT/rn/p2/sub"
out 2 stat -f %l "$MNT/rn/p1"
out 3 stat -f %l "$MNT/rn/p2"
out "$(stat -f %i "$MNT/rn/p2")" stat -f %i "$MNT/rn/p2/sub/.."
failop rename EINVAL "$MNT/rn/p2" "$MNT/rn/p2/sub/x"
ok mkdir "$MNT/rn/full" "$MNT/rn/empty"
ok touch "$MNT/rn/full/x"
failop rename ENOTEMPTY "$MNT/rn/empty" "$MNT/rn/full"
failop rename ENOTDIR "$MNT/rn/empty" "$MNT/rn/fb"
failop rename EISDIR "$MNT/rn/fb" "$MNT/rn/empty"
failop link EPERM "$MNT/rn/empty" "$MNT/rn/emptyl"
failop unlink EPERM "$MNT/rn/empty"
failop rmdir ENOTEMPTY "$MNT/rn/full"
ok sh -c "echo S > $MNT/rn/s1"
ok ln "$MNT/rn/s1" "$MNT/rn/p1/s2"
ok "$H" ren "$MNT/rn/s1" "$MNT/rn/p1/s2"
n=$((n + 1)); [ -e "$MNT/rn/s1" ] && fail "two names of one file: the old one stayed"
out S cat "$MNT/rn/p1/s2"
out 1 stat -f %l "$MNT/rn/p1/s2"
ok "$H" ren "$MNT/rn/p1/s2" "$MNT/rn/p1/s2"
out S cat "$MNT/rn/p1/s2"
# A name moved out of a directory is not found there afterwards, and the
# name cache has no memory of it (lookups run all the while).
ok mkdir "$MNT/rn/mv1" "$MNT/rn/mv2"
ok touch "$MNT/rn/mv1/n"
i=0
while [ $i -lt 40 ]; do
	ok "$H" ren "$MNT/rn/mv1/n" "$MNT/rn/mv2/n"
	n=$((n + 1)); [ -e "$MNT/rn/mv1/n" ] && fail "a moved name is still found"
	ok "$H" ren "$MNT/rn/mv2/n" "$MNT/rn/mv1/n"
	n=$((n + 1)); [ -e "$MNT/rn/mv2/n" ] && fail "a moved name is still found (back)"
	i=$((i + 1))
done
ok mkdir "$MNT/emptyd"
ok sh -c "echo x > $MNT/f640tmp"
ok rm "$MNT/f640tmp"
# Mappings and direct I/O of the same file, a file that is filled to the
# end of the space, offsets near 2^63 and file handles. (What needs other
# users is not here: the puffs of NetBSD does not check access for the file
# system, so it is the work of the ATF cases t_unpriv, which make test-rump
# runs after this script. posix_fallocate is not here either: p2k does not
# pass it on, so it cannot be reached through a puffs mount.)
ok "$H" coherence "$MNT/coh"
# (mapro is only for the module of the kernel: the puffs of NetBSD keeps its
# own times of the node and, when the file is synced, sends the modification
# time back to the file system with setattr, which sets the change time, as
# every setattr does. The driver is not the one that changes the times.)
[ -n "$NATIVE" ] && ok "$H" mapro "$MNT/mapro"
[ -n "$NATIVE" ] && ok "$H" mapw "$MNT/mapw"
ok "$H" sock "$MNT/sock"
ok "$H" bigoff "$MNT/bigoff"
ok "$H" fh "$MNT"
# Several processes at once: names moved and linked in one directory, and
# writers of different parts of one file with readers around them.
ok mkdir "$MNT/race"
ok touch "$MNT/race/a"
race_mv() {
	j=0
	while [ $j -lt 150 ]; do
		mv "$MNT/race/a" "$MNT/race/b" 2>/dev/null
		mv "$MNT/race/b" "$MNT/race/a" 2>/dev/null
		j=$((j + 1))
	done
}
race_ln() {
	j=0
	while [ $j -lt 150 ]; do
		ln "$MNT/race/a" "$MNT/race/l$1" 2>/dev/null
		ln "$MNT/race/b" "$MNT/race/l$1" 2>/dev/null
		rm -f "$MNT/race/l$1"
		j=$((j + 1))
	done
}
race_mv & race_mv & race_ln 1 & race_ln 2 &
wait
n=$((n + 1))
rm -f "$MNT/race"/l*
[ "$(ls "$MNT/race" | wc -l | tr -d ' ')" = 1 ] || fail "the race left $(ls "$MNT/race" | tr '\n' ' ')"
f=$(ls "$MNT/race"); out 1 stat -f %l "$MNT/race/$f"
ok rm -rf "$MNT/race"
k=0
while [ $k -lt 4 ]; do
	ok dd if=/dev/urandom of="$T.par$k" bs=65536 count=4
	k=$((k + 1))
done
ok dd if=/dev/zero of="$MNT/par" bs=65536 count=16
k=0
while [ $k -lt 4 ]; do
	dd if="$T.par$k" of="$MNT/par" bs=65536 seek=$((k * 4)) count=4 conv=notrunc >/dev/null 2>&1 &
	cat "$MNT/par" >/dev/null 2>&1 &
	k=$((k + 1))
done
wait
k=0
while [ $k -lt 4 ]; do
	ok dd if="$MNT/par" of="$T.got" bs=65536 skip=$((k * 4)) count=4
	ok cmp "$T.par$k" "$T.got"
	k=$((k + 1))
done
ok rm "$MNT/par"
# A file with mapped pages dirtied and no msync: it must be written back by
# the unmount.
ok "$H" dirty "$MNT/dirty"
ok mkdir "$MNT/gone"
ok sh -c "echo x > $MNT/gone/x"
ok rm "$MNT/gone/x"
ok rmdir "$MNT/gone"

# Unmount, check, mount again: everything stayed.
ok md5 "$MNT/data5000000" "$MNT/ov"
md5 "$MNT/data5000000" "$MNT/ov" > "$T.md5a" 2>&1
umountfs
ok "$B/vibefsdebug" "$IMG" check

# A second session, read-write, on an image that has been used: what was
# there is there (the pages of the map that nobody wrote back included),
# and what is written now (the space of what is removed, new files) leaves
# an image that checks.
mountfs
md5 "$MNT/data5000000" "$MNT/ov" > "$T.md5b" 2>&1
n=$((n + 1)); cmp "$T.md5a" "$T.md5b" || fail "data changed over the unmount"
ok "$H" dirtycheck "$MNT/dirty"
out "13 7" stat -f "%Hr %Lr" "$MNT/chr"
out "4 9" stat -f "%Hr %Lr" "$MNT/blk"
ok rm "$MNT/data5000000"
ok dd if=/dev/urandom of="$T.s2" bs=1048576 count=12
ok cp "$T.s2" "$MNT/s2"
ok cmp "$T.s2" "$MNT/s2"
ok sh -c "echo second > $MNT/second"
ok mkdir "$MNT/d2"
ok "$H" coherence "$MNT/coh2"
umountfs
ok "$B/vibefsdebug" "$IMG" check
mountfs
ok cmp "$T.s2" "$MNT/s2"
out second cat "$MNT/second"
umountfs
ok "$B/vibefsdebug" "$IMG" check
# A small disk filled to the end: the writes fail, removing the file still
# works (the reserve is for the new tree), and the file system that is left
# checks clean.
ok "$B/newfs_vibefs" -n full -M -c 24m "$T.full"
vmount "$T.full" >"$T.out" 2>&1 || fail "mount of the small image"
n=$((n + 1))
ok "$H" fill "$MNT/fill"
ok rm -f "$MNT/fill"
umountfs "$T.full"
ok "$B/vibefsdebug" "$T.full" check
# Groups of System V: the group of a new file is its creator's.
mountfs -o sysvgroups
ok touch "$MNT/gdir/sysv"
out 0 stat -f %g "$MNT/gdir/sysv"
umountfs
# Access times: the default moves the time on every read, noatime never.
# (relatime is not tried: the puffs of the caller decides there when a read
# reaches the file system, so what the driver does with it cannot be seen.)
mountfs
ok env TZ=UTC touch -a -t 200001010000 "$MNT/same"
out 946684800 stat -f %a "$MNT/same"
ok cat "$MNT/same"
n=$((n + 1)); [ "$(stat -f %a "$MNT/same")" -gt 1000000000 ] || fail "a read did not move atime"
ok env TZ=UTC touch -a -t 203801010000 "$MNT/same"
ok cat "$MNT/same"
n=$((n + 1)); [ "$(stat -f %a "$MNT/same")" -lt 2000000000 ] || fail "strict atime did not move a time in the future"
umountfs
mountfs -o noatime
ok env TZ=UTC touch -a -t 200001010000 "$MNT/same"
ok cat "$MNT/same"
out 946684800 stat -f %a "$MNT/same"
umountfs
ok "$B/vibefsdebug" "$IMG" check
mountfs -o ro
md5 "$MNT/data5000000" "$MNT/ov" >/dev/null 2>&1
n=$((n + 1)); [ ! -e "$MNT/data5000000" ] || fail "a removed file is back"
md5 "$MNT/ov" "$MNT/data4096" > "$T.md5c" 2>&1
out a readlink "$MNT/d/sym"
out 1234:4321 stat -f %u:%g "$MNT/f"
out "13 7" stat -f "%Hr %Lr" "$MNT/chr"
out "4 9" stat -f "%Hr %Lr" "$MNT/blk"
ok cmp "$T.s2" "$MNT/s2"
# Read-only: no changes.
n=$((n + 1)); touch "$MNT/new" 2>/dev/null && fail "wrote on a read-only mount"
readonlybattery
md5 "$MNT/ov" "$MNT/data4096" > "$T.md5d" 2>&1
n=$((n + 1)); cmp "$T.md5c" "$T.md5d" || fail "a read-only mount changed data"
umountfs
ok "$B/vibefsdebug" "$IMG" check


# Two disks: both given on the command line; written, checked, mounted
# again with one missing (degraded: read-only) and without the option
# (must refuse).
IMG2=$T.img2
rm -f "$IMG"
ok "$B/newfs_vibefs" -n rumpmulti -M -c 96m "$IMG" "$IMG2"
vmount "$IMG" "$IMG2" >"$T.out" 2>&1 || fail "rump_vibefs with two disks"
n=$((n + 1))
# Neither disk of the mount can be formatted or repaired, not even the one
# that the mount table does not show.
for d in "$IMG" "$IMG2"; do
	n=$((n + 1))
	"$B/newfs_vibefs" -n oops -M -f "$d" >"$T.out" 2>&1 &&
	    fail "newfs formatted a disk of a mounted file system"
	grep -q "in use" "$T.out" || fail "newfs: $(cat "$T.out")"
	n=$((n + 1))
	"$B/fsck_vibefs" "$d" >"$T.out" 2>&1
	grep -q "in use" "$T.out" || fail "fsck: $(cat "$T.out")"
done
ok dd if=/dev/urandom of="$T.src" bs=1048576 count=20
ok cp "$T.src" "$MNT/big"
ok cmp "$T.src" "$MNT/big"
ok mkdir "$MNT/x"
ok sh -c "echo two > $MNT/x/f"
ok mkdir "$MNT/emptyd"
ok touch "$MNT/f" "$MNT/ov"
ok mkdir "$MNT/d"
umountfs
ok "$B/vibefsdebug" "$IMG" "$IMG2" check
vmount -o degraded "$IMG" >"$T.out" 2>&1 || fail "degraded mount"
n=$((n + 1))
ok ls "$MNT"   # what is on the missing disk may not be readable
n=$((n + 1)); touch "$MNT/new" 2>/dev/null && fail "wrote on a degraded mount"
readonlybattery
umountfs
# Without the first disk there is nothing to mount (the root of the file
# system is there): it must be refused, not hang, and leave nothing behind.
n=$((n + 1)); vmount -o degraded "$IMG2" >"$T.out" 2>&1 && fail "mounted with the first disk missing"
n=$((n + 1)); [ -z "$(mount | grep "$MNT")" ] || fail "a failed mount is in the mount table"
# With all of them (the option asks for a mount that never writes).
vmount -o degraded "$IMG" "$IMG2" >"$T.out" 2>&1 || fail "degraded mount with both disks"
n=$((n + 1))
ok cmp "$T.src" "$MNT/big"
n=$((n + 1)); touch "$MNT/new" 2>/dev/null && fail "wrote on a degraded mount (both disks)"
readonlybattery
umountfs
n=$((n + 1)); vmount "$IMG" >"$T.out" 2>&1 && fail "mounted with a disk missing"
n=$((n + 1)); grep -qi "disk" "$T.out" || fail "the refusal does not say that a disk is missing"

# A disklabel partition and a wedge have their own size, not the one of the
# disk (200 MiB here).
blkmount() {
	if [ -z "$NATIVE" ]; then
		"$RUMP" "$1" "$MNT"
	else
		$NATIVE "$1" "$MNT"
	fi
}

# sized BLOCK_DEVICE MIB: formats, checks, mounts; MIB is the size at most.
# (df(1) says nothing of a puffs mount of rump, so newfs is asked.)
sized() {
	ok "$B/newfs_vibefs" -n sized -M -f "/dev/r${1#/dev/}"
	got=$(sed -n 's/^ *size: *\([0-9]*\)\..* MiB,.*/\1/p' "$T.out")
	n=$((n + 1))
	[ "${got:-0}" -le "$2" ] && [ "${got:-0}" -gt $(($2 * 3 / 4)) ] ||
	    fail "$1: ${got:-?} MiB, the partition has $2"
	ok "$B/fsck_vibefs" -n "/dev/r${1#/dev/}"
	ok blkmount "$1"
	ok sh -c "echo x > $MNT/f"
	if [ -n "$NATIVE" ]; then
		# The module has the size of the partition too: nothing to grow.
		"$B/vibefsctl" grow "$MNT" >"$T.out" 2>&1
		n=$((n + 1))
		[ "$(df -k "$MNT" | awk 'NR == 2 { print $2 }')" -le $(($2 * 1024)) ] ||
		    fail "$1: grown past the partition"
	fi
	ok umount "$MNT"
	i=0
	while pgrep -f "rump_vibefs.*$1 " >/dev/null 2>&1; do
		i=$((i + 1))
		[ $i -gt 100 ] && fail "rump_vibefs did not exit"
		sleep 0.1
	done
}

vnd_detach_all
rm -f "$IMG"
ok dd if=/dev/zero of="$IMG" bs=1048576 count=0 seek=200
d=$(vnd_attach "$IMG") || fail "vnd"
u=${d#/dev/}
u=${u%d}
{
	disklabel "$u" 2>/dev/null | sed -n '1,/partitions:/p'
	echo ' a: 196608 2048 4.2BSD 0 0 0'
	echo ' d: 409600 0 unused 0 0'
	echo ' e: 196608 198656 4.2BSD 0 0 0'
} >"$T.label"
ok disklabel -R -r "$u" "$T.label"
vnd_detach_all
d=$(vnd_attach "$IMG") || fail "vnd"
sized "${d%d}a" 96
sized "${d%d}e" 96
vnd_detach_all

rm -f "$IMG"
ok dd if=/dev/zero of="$IMG" bs=1048576 count=0 seek=200
ok gpt create "$IMG"
ok gpt add -a 1m -s 100m -t ffs -l vibefstest$$ "$IMG"
d=$(vnd_attach "$IMG") || fail "vnd"
u=${d#/dev/}
u=${u%d}
dkctl "$u" makewedges >/dev/null 2>&1
wedge=$(dkctl "$u" listwedges | sed -n 's/^\(dk[0-9]*\):.*/\1/p' | head -1)
[ -n "$wedge" ] || fail "no wedge on the vnd"
sized "/dev/$wedge" 100
vnd_detach_all

echo "test_rump_vibefs: $n checks passed${NATIVE:+ (kernel module)}"
