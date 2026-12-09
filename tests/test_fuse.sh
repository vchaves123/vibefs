#!/bin/sh
#-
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
# THIS SOFTWARE IS PROVIDED BY THE AUTHORS AND CONTRIBUTORS ``AS IS'' AND
# ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
# IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
# ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHORS OR CONTRIBUTORS BE LIABLE
# FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
# DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
# OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
# HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
# LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
# OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
# SUCH DAMAGE.

# Integration test of the FUSE driver: mounts images through the kernel
# and uses the file system with the tools of the system and with
# fsx_vibefs and stress_vibefs. Usage: test_fuse.sh [builddir]
# (default build). Everything lives in $TMPDIR (default /tmp), on a
# native file system. Exit status 0 if all went well or if FUSE cannot
# be used here (then it says why and that the test did not run), 1 on a
# failure.

B=${1:-build}
case $B in /*) ;; *) B=$(pwd)/$B ;; esac
MOUNT=$B/mount_vibefs
NEWFS=$B/newfs_vibefs
DEBUG=$B/vibefsdebug
FSX=$B/fsx_vibefs
STRESS=$B/stress_vibefs
T=${TMPDIR:-/tmp}/vibefs-fuse.$$
FAILS=0
CHECKS=0
DAEMON_PIDS=

skip()
{
	echo "test_fuse: SKIPPED: $1"
	exit 0
}

# Is FUSE usable here? Anything missing is said, nothing is installed.
[ "$(uname -s)" = Linux ] || skip "not Linux"
[ -c /dev/fuse ] || skip "/dev/fuse does not exist"
[ -r /dev/fuse ] && [ -w /dev/fuse ] || skip "/dev/fuse is not usable by this user"
command -v fusermount3 >/dev/null 2>&1 || skip "fusermount3 not found"
for p in "$MOUNT" "$NEWFS" "$DEBUG" "$FSX" "$STRESS"; do
	[ -x "$p" ] || { echo "test_fuse: $p not built (make fuse)"; exit 1; }
done

fail()
{
	FAILS=$((FAILS + 1))
	echo "FAIL: $*"
}

# ok DESCRIPTION COMMAND...: the command must succeed.
ok()
{
	d=$1; shift
	CHECKS=$((CHECKS + 1))
	"$@" >"$T/out" 2>&1 || { fail "$d: $* ($(head -c 300 "$T/out"))"; return 1; }
}

# bad DESCRIPTION COMMAND...: the command must fail.
bad()
{
	d=$1; shift
	CHECKS=$((CHECKS + 1))
	if "$@" >"$T/out" 2>&1; then fail "$d: $* succeeded"; return 1; fi
}

# eq DESCRIPTION EXPECTED ACTUAL
eq()
{
	CHECKS=$((CHECKS + 1))
	[ "$2" = "$3" ] || fail "$1: expected '$2', got '$3'"
}

cleanup()
{
	for m in "$T"/mnt*; do
		[ -d "$m" ] && fusermount3 -uz "$m" >/dev/null 2>&1
	done
	for p in $DAEMON_PIDS; do kill -9 "$p" >/dev/null 2>&1; done
	rm -rf "$T"
}
trap cleanup EXIT
trap 'exit 1' INT TERM

mkdir -p "$T" || exit 1

# mnt: tells whether a mount point is a mount of ours.
is_mounted()
{
	grep -q " $1 fuse" /proc/mounts
}

# do_mount MNT OPTIONS IMAGE...: detached mount; waits until it is there.
do_mount()
{
	m=$1; o=$2; shift 2
	mkdir -p "$m"
	"$MOUNT" -o "$o" "$@" "$m" >"$T/mount.out" 2>&1 || return 1
	is_mounted "$m"
}

do_umount()
{
	fusermount3 -u "$1" >"$T/umount.out" 2>&1 || return 1
	# The daemon exits after the unmount; wait for it to finish the
	# file system (the images are checked next).
	i=0
	while pgrep -f "mount_vibefs.* $1\$" >/dev/null 2>&1 && [ $i -lt 100 ]; do
		sleep 0.1; i=$((i + 1))
	done
	[ $i -lt 100 ]
}

check_image()
{
	"$DEBUG" "$@" check >"$T/check.out" 2>&1
	grep -q 'problems: 0' "$T/check.out" || {
		fail "vibefsdebug check $*: $(tail -5 "$T/check.out")"
		return 1
	}
	CHECKS=$((CHECKS + 1))
}

make_images()
{
	n=$1; shift
	rm -f "$@"
	"$NEWFS" -n fusetest -r 256m -c 512m "$@" >"$T/newfs.out" 2>&1 ||
	    { echo "newfs failed: $(cat "$T/newfs.out")"; exit 1; }
}

# --- 1. A mount of one image file: the tools of the system.

IMG=$T/d0.img
M=$T/mnt
make_images 1 "$IMG"
do_mount "$M" defaults "$IMG" || { echo "mount failed: $(cat "$T/mount.out")"; exit 1; }
ok "mount is a fuse file system" is_mounted "$M"
eq "empty root" "" "$(ls -A "$M")"
ok "statfs" stat -f "$M"
bsize=$(stat -f -c %S "$M")
[ "$bsize" -gt 0 ] || fail "statfs block size $bsize"

# cp, cat, diff, stat, ls
dd if=/dev/urandom of="$T/rand1" bs=1k count=3000 2>/dev/null
ok "cp" cp "$T/rand1" "$M/rand1"
ok "diff after cp" cmp "$T/rand1" "$M/rand1"
eq "size" 3072000 "$(stat -c %s "$M/rand1")"
eq "mode of a copy" 644 "$(stat -c %a "$M/rand1")"
ok "cp -p keeps times" cp -p "$T/rand1" "$M/rand1p"
eq "mtime kept" "$(stat -c %Y "$T/rand1")" "$(stat -c %Y "$M/rand1p")"

# Small files, inline: every size from 0 to 300 bytes.
mkdir "$M/small"
i=0
while [ $i -le 300 ]; do
	head -c $i /dev/urandom >"$T/s.$i"
	cp "$T/s.$i" "$M/small/s.$i"
	i=$((i + 13))
done
i=0; bad_small=0
while [ $i -le 300 ]; do
	cmp -s "$T/s.$i" "$M/small/s.$i" || bad_small=1
	i=$((i + 13))
done
eq "small files" 0 $bad_small

# mkdir -p, deep trees, find, rm -r
ok "mkdir -p" mkdir -p "$M/a/b/c/d/e/f/g/h/i/j"
echo deep >"$M/a/b/c/d/e/f/g/h/i/j/leaf"
eq "deep leaf" deep "$(cat "$M/a/b/c/d/e/f/g/h/i/j/leaf")"
eq "find deep" 1 "$(find "$M/a" -name leaf | wc -l)"
eq "dir link count" 3 "$(stat -c %h "$M/a/b")"
ok "stress deep (3000 levels, by descriptors)" "$STRESS" deep "$M/deeptree" 3000

# Many files in a directory.
mkdir "$M/many"
i=0
while [ $i -lt 2000 ]; do : >"$M/many/file-$i"; i=$((i + 1)); done
eq "readdir of 2000" 2000 "$(ls -f "$M/many" | grep -vc '^\.\.\?$')"
eq "find of 2000" 2000 "$(find "$M/many" -type f | wc -l)"
ok "readdir while removing" "$STRESS" rddel "$M/rddel"
ok "rm -r" rm -r "$M/many"
bad "gone" test -e "$M/many"

# mv, ln, symlinks
echo one >"$M/f1"
ok "mv" mv "$M/f1" "$M/f2"
bad "mv source is gone" test -e "$M/f1"
eq "mv content" one "$(cat "$M/f2")"
ok "ln" ln "$M/f2" "$M/hard"
eq "link count 2" 2 "$(stat -c %h "$M/f2")"
eq "same inode" "$(stat -c %i "$M/f2")" "$(stat -c %i "$M/hard")"
echo two >>"$M/hard"
eq "shared content" "one two" "$(cat "$M/f2" | tr '\n' ' ' | sed 's/ $//')"
ok "ln -s" ln -s f2 "$M/sym"
eq "readlink" f2 "$(readlink "$M/sym")"
eq "through symlink" "one two" "$(cat "$M/sym" | tr '\n' ' ' | sed 's/ $//')"
ok "ln -s dangling" ln -s /nonexistent/target "$M/dangling"
eq "dangling readlink" /nonexistent/target "$(readlink "$M/dangling")"
ok "rm hard" rm "$M/hard"
eq "link count 1" 1 "$(stat -c %h "$M/f2")"
bad "ln to a directory" ln "$M/small" "$M/dirlink"
bad "mkdir exists" mkdir "$M/small"
bad "rmdir not empty" rmdir "$M/small"
bad "rm of a directory" rm "$M/small"
bad "open a missing file" cat "$M/missing"
bad "mkdir in a missing path" mkdir "$M/no/such"
bad "creating in a file" touch "$M/f2/x"
ok "mv over" sh -c "echo A >'$M/ma'; echo B >'$M/mb'; mv '$M/ma' '$M/mb'"
eq "mv over content" A "$(cat "$M/mb")"
ok "mv a directory" mv "$M/a" "$M/a2"
eq "mv dir keeps the tree" deep "$(cat "$M/a2/b/c/d/e/f/g/h/i/j/leaf")"
bad "mv a directory into itself" mv "$M/a2" "$M/a2/b/c/inside"
ok "batch renames" "$STRESS" mvbatch "$M/batch" 1500

# Names: long, odd characters.
n255=$(printf 'n%.0s' $(seq 1 255))
ok "255 byte name" touch "$M/$n255"
bad "256 byte name" touch "$M/${n255}x"
ok "names with spaces and UTF-8" sh -c "touch '$M/sp ace' '$M/acentu\303\247\303\243o' '$M/-dash'"
eq "ls of odd names" 1 "$(ls "$M" | grep -c 'sp ace')"

# truncate, sparse files, dd, SEEK_HOLE
ok "truncate grow" truncate -s 100M "$M/sparse"
eq "size" 104857600 "$(stat -c %s "$M/sparse")"
used=$(stat -c %b "$M/sparse"); blk=$(stat -c %B "$M/sparse")
[ $((used * blk)) -lt 1048576 ] || fail "sparse file uses $((used * blk)) bytes"
ok "dd into the middle" dd if=/dev/urandom of="$M/sparse" bs=4k seek=1000 count=8 conv=notrunc
ok "dd into the end" dd if=/dev/urandom of="$M/sparse" bs=4k seek=20000 count=1 conv=notrunc
"$STRESS" holes "$M/sparse" >"$T/holes" 2>&1
eq "map of data and holes" "data 4096000 4128768
data 81920000 81924096
size 104857600" "$(cat "$T/holes")"
eq "hole reads zeros" 0 "$(dd if="$M/sparse" bs=4k count=100 2>/dev/null | tr -d '\000' | wc -c)"
ok "cp --sparse=always keeps holes" cp --sparse=always "$M/sparse" "$M/sparse2"
ok "diff of sparse files" cmp "$M/sparse" "$M/sparse2"
ok "truncate shrink" truncate -s 5000 "$M/sparse"
eq "shrunk size" 5000 "$(stat -c %s "$M/sparse")"
ok "truncate to zero" truncate -s 0 "$M/sparse"
eq "zero size" 0 "$(stat -c %s "$M/sparse")"
rm -f "$M/sparse" "$M/sparse2"

# Large file with fsync, read back after a remount.
ok "large file with fsync" dd if=/dev/zero bs=1M count=150 conv=fsync of="$M/big" 2>/dev/null
ok "fsx -d style big write" dd if="$T/rand1" of="$M/big" bs=1k seek=60000 conv=notrunc,fsync 2>/dev/null
sha_big=$(sha256sum "$M/big" | cut -d' ' -f1)

# fallocate, append, O_DIRECT, unlinked files, 0444 files, FIFOs, times
ok "fallocate" fallocate -l 10M "$M/fa"
eq "fallocate size" 10485760 "$(stat -c %s "$M/fa")"
ok "fallocate keep size" fallocate -n -o 20M -l 1M "$M/fa"
eq "keep size" 10485760 "$(stat -c %s "$M/fa")"
eq "fallocate punch not supported" EOPNOTSUPP "$("$STRESS" falloc "$M/fa" 3 0 4096)"
ok "append from 4 threads" "$STRESS" append "$M/ap" 4 500
ok "O_DIRECT" "$STRESS" dio "$M/dio"
ok "file used after unlink" "$STRESS" unlinked "$M/unl"
ok "create 0444 and use it" "$STRESS" creat0444 "$M/ro444"
mkdir "$M/spec"
ok "fifo, socket, devices, symlinks" "$STRESS" special "$M/spec"
ok "times" "$STRESS" times "$M/times"

# rename2
echo a >"$M/r1"; echo b >"$M/r2"
eq "noreplace to an existing name" EEXIST "$("$STRESS" rename2 noreplace "$M/r1" "$M/r2")"
eq "noreplace to a new name" ok "$("$STRESS" rename2 noreplace "$M/r1" "$M/r3")"
eq "noreplace same name" EEXIST "$("$STRESS" rename2 noreplace "$M/r3" "$M/r3")"
eq "exchange not supported" EINVAL "$("$STRESS" rename2 exchange "$M/r3" "$M/r2")"
eq "content after refused rename" a "$(cat "$M/r3")"
eq "target kept" b "$(cat "$M/r2")"

# Permissions: as another user, if this one may become one.
if [ "$(id -u)" -eq 0 ]; then
	mkdir "$M/perm"; chmod 755 "$M/perm"; chown 1234:1234 "$M/perm"
	echo secret >"$M/perm/s"; chmod 600 "$M/perm/s"; chown 1234:1234 "$M/perm/s"
	ok "owner reads" setpriv --reuid=1234 --regid=1234 --clear-groups cat "$M/perm/s"
	bad "other cannot read" setpriv --reuid=4321 --regid=4321 --clear-groups cat "$M/perm/s"
		chmod 1777 "$M"
	ok "other makes a file" setpriv --reuid=4321 --regid=4321 --clear-groups sh -c "echo x >'$M/o'"
	eq "owner is the caller" 4321 "$(stat -c %u "$M/o")"
	bad "sticky: not the owner" setpriv --reuid=1234 --regid=1234 --clear-groups rm "$M/o"
	# supplementary groups
	mkdir "$M/grp"; chown 0:777 "$M/grp"; chmod 770 "$M/grp"
	ok "member by a supplementary group" setpriv --reuid=4321 --regid=4321 --groups=777 touch "$M/grp/x"
	bad "not a member" setpriv --reuid=4321 --regid=4321 --clear-groups touch "$M/grp/y"
else
	# As a plain user: what this user can and cannot do.
	chmod 000 "$M/f2"
	bad "chmod 000 stops reading" cat "$M/f2"
	chmod 644 "$M/f2"
	mkdir "$M/noperm"; chmod 500 "$M/noperm"
	bad "no write on a directory" touch "$M/noperm/x"
	chmod 700 "$M/noperm"
	ok "write after chmod" touch "$M/noperm/x"
	bad "chown to another user" chown 0 "$M/f2"
	eq "owner" "$(id -u)" "$(stat -c %u "$M/f2")"
	eq "group" "$(id -g)" "$(stat -c %g "$M/f2")"
	ok "umask is applied" sh -c "umask 077; touch '$M/um'"
	eq "umask mode" 600 "$(stat -c %a "$M/um")"
	mkdir "$M/sg"; chmod 2755 "$M/sg"
	eq "setgid directory" 2755 "$(stat -c %a "$M/sg")"
fi

# fsx and the stress program, on the mounted file system.
ok "fsx" "$FSX" -q -N 20000 -S 1 "$M/fsx.1"
ok "fsx, another seed, small file" "$FSX" -q -N 20000 -S 2 -l 20000 "$M/fsx.2"
ok "fsx with O_DIRECT" "$FSX" -q -d -N 5000 -S 3 "$M/fsx.3"
ok "thread stress" "$STRESS" stress "$M/stress" -t 6 -s 10 -S 5
ok "statfs after the stress" stat -f "$M"

# The names to be checked after the remount.
ls -lR "$M" | grep -v '^total' | sed 's/^\(.\{10\}\) *[0-9]* \([^ ]*\) *\([^ ]*\) *\([0-9]*\) .* \(.*\)$/\1 \2 \3 \4 \5/' >/dev/null 2>&1
find "$M" -type f ! -path '*/stress/*' ! -path '*/dio' -exec sha256sum {} + 2>/dev/null |
    sed "s|$M||" | sort >"$T/sums.before"
sync

# Unmount with fusermount3; the file system is clean.
ok "fusermount3 -u" do_umount "$M"
bad "unmounted" is_mounted "$M"
check_image "$IMG"

# Remount: the data is there.
do_mount "$M" defaults "$IMG" || { fail "remount: $(cat "$T/mount.out")"; exit 1; }
find "$M" -type f ! -path '*/stress/*' ! -path '*/dio' -exec sha256sum {} + 2>/dev/null |
    sed "s|$M||" | sort >"$T/sums.after"
ok "same files after the remount" cmp "$T/sums.before" "$T/sums.after"
eq "big file after the remount" "$sha_big" "$(sha256sum "$M/big" | cut -d' ' -f1)"
ok "the stress tree can be removed" rm -r "$M/stress"
ok "free space is returned" rm -r "$M/small" "$M/a2" "$M/big" "$M/fsx.1"
ok "fusermount3 -u again" do_umount "$M"
check_image "$IMG"

# --- 2. Several disks.

D1=$T/m1.img; D2=$T/m2.img; D3=$T/m3.img
make_images 3 "$D1" "$D2" "$D3"
do_mount "$M" defaults "$D1" "$D2" "$D3" || { fail "mount of 3 disks: $(cat "$T/mount.out")"; }
if is_mounted "$M"; then
	ok "write on several disks" dd if=/dev/urandom of="$M/multi" bs=1M count=40 conv=fsync 2>/dev/null
	ok "files on several disks" "$STRESS" stress "$M/stress" -t 4 -s 4 -S 9
	sum=$(sha256sum "$M/multi" | cut -d' ' -f1)
	do_umount "$M"
	check_image "$D1" "$D2" "$D3"
	do_mount "$M" defaults "$D3" "$D1" "$D2" || fail "remount of 3 disks in another order"
	eq "data on several disks" "$sum" "$(sha256sum "$M/multi" | cut -d' ' -f1)"
	do_umount "$M"
fi

# --- 3. Options and refusals.

do_mount "$M" ro "$IMG" || fail "ro mount: $(cat "$T/mount.out")"
echo ro | tee "$M/new" >/dev/null 2>&1 && fail "write on a ro mount"
bad "touch on ro" touch "$M/new"
bad "mkdir on ro" mkdir "$M/newdir"
bad "chmod on ro" chmod 700 "$M"
bad "rm on ro" rm -f "$M/fsx.2"
ok "read on ro" ls "$M"
ok "unmount ro" do_umount "$M"
check_image "$IMG"

bad "no mountpoint" "$MOUNT" -o foreground
bad "mountpoint that does not exist" "$MOUNT" -o ro "$IMG" "$T/nowhere"
bad "image that does not exist" "$MOUNT" -o ro "$T/none.img" "$M"
bad "unknown option" "$MOUNT" -o nonsense "$IMG" "$M"
bad "not a vibefs image" "$MOUNT" -o ro /dev/null "$M"
"$MOUNT" -o ro "$IMG" "$T/nowhere" >/dev/null 2>&1; rc=$?
eq "exit status of a failed mount" 1 $rc
"$MOUNT" -o nonsense "$IMG" "$M" >/dev/null 2>&1; rc=$?
[ $rc -ge 1 ] || fail "bad option accepted"
# A second mount of the same image is refused (the disk is in use).
do_mount "$M" defaults "$IMG" || fail "mount before the second: $(cat "$T/mount.out")"
mkdir -p "$T/mnt2"
bad "second mount of the same image" "$MOUNT" -o defaults "$IMG" "$T/mnt2"
bad "unmount of something that is not ours" fusermount3 -u "$T/mnt2"
do_umount "$M"
for o in noatime relatime strictatime bsdgroups nosuid,nodev,noexec cache=64 threads=2 attr_timeout=0,entry_timeout=0 export; do
	do_mount "$M" "$o" "$IMG" || { fail "option $o: $(cat "$T/mount.out")"; continue; }
	echo x >"$M/opt.$$" && cat "$M/opt.$$" >/dev/null && rm "$M/opt.$$" || fail "use with option $o"
	do_umount "$M" || fail "unmount with option $o"
done
check_image "$IMG"

# degraded: one disk of the three is missing.
mv "$D2" "$D2.gone"
bad "mount with a disk missing" "$MOUNT" -o defaults "$D1" "$D3" "$M"
if do_mount "$M" degraded "$D1" "$D3"; then
	ok "read on a degraded mount" ls "$M"
	bad "write on a degraded mount" touch "$M/degraded"
	do_umount "$M"
else
	fail "degraded mount: $(cat "$T/mount.out")"
fi
mv "$D2.gone" "$D2"

# --- 4. Foreground, signals, a device error.

mkdir -p "$M"
"$MOUNT" -o foreground "$IMG" "$M" >"$T/fg.out" 2>&1 &
PID=$!
DAEMON_PIDS="$DAEMON_PIDS $PID"
i=0; while ! is_mounted "$M" && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
ok "foreground mount" is_mounted "$M"
echo sig >"$M/sig"
kill -TERM $PID
i=0; while kill -0 $PID 2>/dev/null && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
kill -0 $PID 2>/dev/null && fail "daemon did not exit on SIGTERM"
wait $PID; rc=$?
eq "exit status after SIGTERM" 0 $rc
bad "unmounted by the signal" is_mounted "$M"
check_image "$IMG"

for s in INT HUP; do
	"$MOUNT" -o foreground "$IMG" "$M" >"$T/fg.out" 2>&1 &
	PID=$!
	i=0; while ! is_mounted "$M" && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
	cat "$M/sig" >/dev/null || fail "read before SIG$s"
	kill -$s $PID
	i=0; while kill -0 $PID 2>/dev/null && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
	kill -0 $PID 2>/dev/null && { fail "daemon did not exit on SIG$s"; kill -9 $PID; }
	wait $PID
	bad "unmounted by SIG$s" is_mounted "$M"
done
check_image "$IMG"

# A busy mount: the signal still ends it (the open file gets errors after).
"$MOUNT" -o foreground "$IMG" "$M" >"$T/fg.out" 2>&1 &
PID=$!
i=0; while ! is_mounted "$M" && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
( cd "$M" && sleep 3 ) &
HOLD=$!
sleep 0.3
kill -TERM $PID
i=0; while kill -0 $PID 2>/dev/null && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
kill -0 $PID 2>/dev/null && { fail "daemon did not exit with a busy mount"; kill -9 $PID; }
wait $PID
wait $HOLD
bad "no mount left behind" is_mounted "$M"
check_image "$IMG"

# A device error: SIGUSR1 makes the driver fail the file system (the
# same as an I/O error on a disk): writes fail with EROFS, reads go on.
"$MOUNT" -o foreground "$IMG" "$M" >"$T/fg.out" 2>&1 &
PID=$!
DAEMON_PIDS="$DAEMON_PIDS $PID"
i=0; while ! is_mounted "$M" && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
echo before >"$M/failtest"
exec 7<>"$M/failtest"
kill -USR1 $PID
sleep 0.5
bad "create after the failure" touch "$M/after"
eq "EROFS on create" EROFS "$("$STRESS" rename2 noreplace "$M/failtest" "$M/failtest2" 2>/dev/null )"
bad "write after the failure" sh -c "echo more >>'$M/failtest'"
bad "mkdir after the failure" mkdir "$M/faildir"
bad "unlink after the failure" rm "$M/failtest"
bad "truncate after the failure" truncate -s 0 "$M/failtest"
eq "read after the failure" before "$(cat "$M/failtest")"
ok "ls after the failure" ls -l "$M"
exec 7>&-
kill -TERM $PID
i=0; while kill -0 $PID 2>/dev/null && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
kill -0 $PID 2>/dev/null && { fail "daemon did not exit after the failure"; kill -9 $PID; }
wait $PID
bad "unmounted after the failure" is_mounted "$M"
# What was written before the failure is intact (the check says so).
check_image "$IMG"
do_mount "$M" defaults "$IMG" || fail "mount after the failure: $(cat "$T/mount.out")"
eq "the file written before the failure" before "$(cat "$M/failtest")"
ok "writes work again on a new mount" touch "$M/again"
do_umount "$M"
check_image "$IMG"

echo "test_fuse: $CHECKS checks, $FAILS failed"
[ $FAILS -eq 0 ] && { echo "test_fuse: ok"; exit 0; }
exit 1
