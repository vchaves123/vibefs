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
# vibefsctl from the command line, on images: scan (one and several
# file systems, copies, a missing disk, script output), grow offline (new
# disks, a disk that got bigger, plan, refusals), recreate, and that a
# command that is refused writes nothing; the flags of the scan in both
# outputs, the commands on a mounted file system (against ctl_helper serve),
# dirty disks (a daemon that was killed), and the limits of the arguments.
# Every result is checked with vibefsdebug check.
#
# usage: sh tests/test_vibefsctl.sh BUILD_DIR
#

B=${1:?usage: test_vibefsctl.sh BUILD_DIR}
NEWFS=$B/newfs_vibefs
DBG=$B/vibefsdebug
CTL=$B/vibefsctl
H=$B/ctl_helper
T=${TMPDIR:-/tmp}/vibefs-test-vibefsctl-$$
n=0

# The ctl_helper serve that runs now, if one does.
srvpid=

cleanup() {
	if [ -n "$srvpid" ]; then
		kill "$srvpid" 2>/dev/null
		wait "$srvpid" 2>/dev/null
		srvpid=
	fi
	rm -f "$T".*
}
trap 'cleanup; exit 1' 1 2 15

fail() {
	echo "test_vibefsctl: FAILED: $*"
	[ -f "$T.out" ] && sed 's/^/  | /' "$T.out"
	cleanup
	exit 1
}

# rc N CMD...: CMD exits with status N. Output in $T.out.
rc() {
	want=$1
	shift
	n=$((n + 1))
	"$@" >"$T.out" 2>&1
	got=$?
	[ "$got" = "$want" ] || fail "status $got, wanted $want: $*"
}

has() {
	n=$((n + 1))
	grep -q -e "$1" "$T.out" || fail "output lacks \"$1\""
}

hasnt() {
	n=$((n + 1))
	grep -q -e "$1" "$T.out" && fail "output has \"$1\""
	return 0
}

clean_check() {
	n=$((n + 1))
	"$DBG" "$@" check >"$T.chk" 2>&1
	grep -q 'problems: 0' "$T.chk" || { sed 's/^/  | /' "$T.chk"; fail "check: $*"; }
}

sums() {
	cksum "$@"
}

# sizefile FILE MIB: makes FILE that big (sparse, zeros), or grows it; no
# truncate(1) on every system.
sizefile() {
	dd if=/dev/zero of="$1" bs=1 count=1 seek=$(($2 * 1048576 - 1)) conv=notrunc 2>/dev/null
}

cleanup

# Usage and help.
rc 2 $CTL
has usage
has ' freeze '
has ' thaw '
has ' trim '
has ' cache '
rc 2 $CTL bogus
rc 0 $CTL help
has 'recreate'
has 'moved one by one'
rc 2 $CTL scan -S 1000 "$T.a"
rc 2 $CTL grow
rc 2 $CTL recreate

# Scan: nothing, a plain file, a file system.
: >"$T.empty"
sizefile "$T.zero" 1
rc 0 $CTL scan "$T.zero"
has 'no Vibe FS'
rc 1 $CTL scan "$T.missing"
rc 0 $CTL scan -p "$T.zero"
[ ! -s "$T.out" ] || fail "script output for nothing should be empty"

$NEWFS -n one -c 64m "$T.a" "$T.b" >/dev/null 2>&1 || fail "newfs"
rc 0 $CTL scan "$T.a" "$T.b"
has 'one'
has '2 of 2 disks present'
rc 0 $CTL scan -p "$T.a" "$T.b"
has "^fs	0	"
has "^disk	0	"
hasnt "^missing"
rc 0 $CTL scan "$T.a"
has 'INCOMPLETE'
rc 0 $CTL scan -p "$T.a"
has "^missing	0	1	"
rc 0 $CTL scan -S 4096 "$T.a" "$T.b"

# A copy by the storage: duplicates; the scan writes nothing.
cp "$T.a" "$T.a2"; cp "$T.b" "$T.b2"
s0=$(sums "$T.a" "$T.b" "$T.a2" "$T.b2")
rc 0 $CTL scan "$T.a" "$T.b" "$T.a2" "$T.b2"
has 'same fs_uuid'
[ "$s0" = "$(sums "$T.a" "$T.b" "$T.a2" "$T.b2")" ] || fail "scan wrote"
rc 0 $CTL scan -p "$T.a" "$T.b" "$T.a2" "$T.b2"
has "duplicate"

# Recreate: refusals, plan, the thing, again.
rc 1 $CTL recreate "$T.a2"				# not every disk of the copy
rc 1 $CTL recreate -n 'bad name' "$T.a2" "$T.b2"
rc 1 $CTL recreate -n "" "$T.a2" "$T.b2"
rc 1 $CTL recreate "$T.a2" "$T.a2"
rc 1 $CTL recreate "$T.zero"
[ "$s0" = "$(sums "$T.a" "$T.b" "$T.a2" "$T.b2")" ] || fail "a refused recreate wrote"
rc 0 $CTL recreate -N -n copy "$T.a2" "$T.b2"
has 'plan'
[ "$s0" = "$(sums "$T.a" "$T.b" "$T.a2" "$T.b2")" ] || fail "recreate -N wrote"
rc 0 $CTL recreate -n copy "$T.a2" "$T.b2"
has 'recreated'
rc 0 $CTL scan "$T.a" "$T.b" "$T.a2" "$T.b2"
has 'copy'
hasnt 'same fs_uuid'
has 'made by recreate'
clean_check "$T.a" "$T.b"
clean_check "$T.a2" "$T.b2"
rc 0 $CTL recreate -p "$T.a2" "$T.b2"		# a second time: a new identity again
has "^recreated"

# Grow offline.
sizefile "$T.n" 100
s1=$(sums "$T.a" "$T.b")
rc 2 $CTL grow -S 3 "$T.a" "$T.b"
rc 1 $CTL grow -a "$T.n" "$T.a"			# a disk of the file system missing
rc 1 $CTL grow -a "$T.n" "$T.a" "$T.a"
rc 1 $CTL grow -a "$T.a" "$T.a" "$T.b"		# a member as a new disk
rc 1 $CTL grow -a "$T.missing" "$T.a" "$T.b"
[ "$s1" = "$(sums "$T.a" "$T.b")" ] || fail "a refused grow wrote"
# Refused by the plan, after the mount: only the generation of the labels moved.
rc 1 $CTL grow -a "$T.zero" "$T.a" "$T.b"		# too small
has "too small"
clean_check "$T.a" "$T.b"
s1=$(sums "$T.a" "$T.b")
rc 0 $CTL grow "$T.a" "$T.b"
has 'nothing to grow'
n0=$(sums "$T.n")
rc 0 $CTL grow -N -a "$T.n" "$T.a" "$T.b"
has 'plan'
# The mount of an offline plan moves the generation of the labels, nothing else.
[ "$n0" = "$(sums "$T.n")" ] || fail "grow -N wrote the new disk"
rc 0 $CTL scan "$T.a" "$T.b"
has "2 of 2 disks present"
# Usage: the space of each disk; writes nothing; a disk missing is refused.
s1=$(sums "$T.a" "$T.b")
rc 0 $CTL usage "$T.a" "$T.b"
has '^disk 0 '
has '^disk 1 '
has '^total '
rc 0 $CTL usage -p "$T.a" "$T.b"
has "^disk	0	"
has "^disk	1	"
has "^total	"
rc 1 $CTL usage "$T.a"
# A file system of one disk: that disk is enough (its label lists the members).
$NEWFS -n solo -c 64m "$T.s" >/dev/null 2>&1 || fail "newfs solo"
rc 0 $CTL usage "$T.s"
has '^total '
rm -f "$T.s"
rc 2 $CTL usage
rc 1 $CTL usage "$T.missing"
[ "$s1" = "$(sums "$T.a" "$T.b")" ] || fail "usage wrote"
clean_check "$T.a" "$T.b"
rc 0 $CTL grow -p -a "$T.n" "$T.a" "$T.b"
has "^grown	disks_added=1"
clean_check "$T.a" "$T.b" "$T.n"
rc 0 $CTL scan "$T.a" "$T.b" "$T.n"
has '3 of 3 disks present'
rc 1 $CTL grow -a "$T.n" "$T.a" "$T.b" "$T.n"	# now a member and as new

# Not blank, not ours: refused; with -f it is taken.
head -c 1048576 /dev/urandom >"$T.junk"
sizefile "$T.junk" 100
s2=$(sums "$T.junk")
rc 1 $CTL grow -a "$T.junk" "$T.a" "$T.b" "$T.n"
has 'not'
[ "$s2" = "$(sums "$T.junk")" ] || fail "refused disk was written"
rc 0 $CTL grow -f -a "$T.junk" "$T.a" "$T.b" "$T.n"
clean_check "$T.a" "$T.b" "$T.n" "$T.junk"

# A disk that got bigger, found without being named.
sizefile "$T.b" 300
rc 0 $CTL grow -N "$T.a" "$T.b" "$T.n" "$T.junk"
has '1 disk enlarged'
rc 0 $CTL grow "$T.a" "$T.b" "$T.n" "$T.junk"
has 'enlarged'
clean_check "$T.a" "$T.b" "$T.n" "$T.junk"
rc 0 $CTL grow "$T.a" "$T.b" "$T.n" "$T.junk"
has 'nothing to grow'

# Mounted: the control socket is for a mount point.
mkdir "$T.d"
rc 1 $CTL grow "$T.d"
rc 1 $CTL grow -s "$T.nosocket"

# The flags of the scan, in the words of the script output and in prose.
# $H makes the situations: ctl_helper label ... changes the labels.
$NEWFS -n snap -c 64m "$T.f1" "$T.f2" >/dev/null 2>&1 || fail "newfs"
rc 0 $CTL scan -p "$T.f1" "$T.f2"
hasnt "freeze-mark"
hasnt "[	,]mixed-freeze"
hasnt "recreate-pending"
hasnt "label-damaged"
hasnt "generations-differ"
hasnt "[	,]dirty"
hasnt "[	,]missing"
$H label freeze "$T.f1" "$T.f2" || fail "ctl_helper label freeze"
rc 0 $CTL scan -p "$T.f1" "$T.f2"
has "[	,]freeze-mark[	,]"
hasnt "mixed-freeze"
rc 0 $CTL scan "$T.f1" "$T.f2"
has 'snapshot copy'
$H label skew "$T.f1" "$T.f2" || fail "ctl_helper label skew"
rc 0 $CTL scan -p "$T.f1" "$T.f2"
has "[	,]mixed-freeze[	,]"
has "[	,]freeze-mark[	,]"
rc 0 $CTL scan "$T.f1" "$T.f2"
has 'different freeze'
$NEWFS -n pend -c 64m "$T.p1" "$T.p2" >/dev/null 2>&1 || fail "newfs"
$H label pending "$T.p1" "$T.p2" || fail "ctl_helper label pending"
rc 0 $CTL scan -p "$T.p1" "$T.p2"
has "[	,]recreate-pending[	,]"
rc 0 $CTL scan "$T.p1" "$T.p2"
has 'did not finish'
$NEWFS -n bad -c 64m "$T.d1" "$T.d2" >/dev/null 2>&1 || fail "newfs"
$H label damage "$T.d1" || fail "ctl_helper label damage"
rc 0 $CTL scan -p "$T.d1" "$T.d2"
has "[	,]label-damaged[	,]"
rc 0 $CTL scan "$T.d1" "$T.d2"
has 'is damaged'
rc 0 $CTL scan -p "$T.a" "$T.b" "$T.a2" "$T.b2"
has "[	,]copy[	,]"

# A daemon on images (ctl_helper serve), for the commands on a mounted file
# system and for the labels that a stop leaves.
serve_start() {
	sock=$1
	shift
	rm -f "$T.ready" "$sock"
	"$H" serve -s "$sock" "$@" >"$T.ready" 2>&1 &
	srvpid=$!
	i=0
	until grep -q ready "$T.ready" 2>/dev/null; do
		i=$((i + 1))
		[ $i -le 20 ] && kill -0 $srvpid 2>/dev/null || {
			cat "$T.ready"
			fail "ctl_helper serve did not start"
		}
		sleep 1
	done
}

serve_stop() {
	kill $srvpid
	wait $srvpid || fail "ctl_helper serve: unmount failed"
	srvpid=
}

serve_kill() {
	kill -9 $srvpid
	wait $srvpid 2>/dev/null
	srvpid=
	return 0
}

$NEWFS -n mnt -c 64m "$T.m1" "$T.m2" >/dev/null 2>&1 || fail "newfs"
sizefile "$T.nd" 100
head -c 1048576 /dev/urandom >"$T.mj"
sizefile "$T.mj" 100
serve_start "$T.sock" "$T.m1" "$T.m2"
rc 0 $CTL grow -s "$T.sock"
has 'mounted, '
has 'nothing to grow'
rc 1 $CTL grow -U -s "$T.sock"
has 'unmounted file system'
rc 1 $CTL grow -U "$T.d"
has 'unmounted file system'
rc 1 $CTL grow -s "$T.sock" "$T.d"
has 'no target'
# No disk of a mounted file system, the first or another, can be taken by
# a command that writes, forced or not.
m0=$(sums "$T.m2")
for x in m1 m2; do
	rc 1 $NEWFS -n oops -f "$T.$x"
	has 'in use'
	rc 2 $B/fsck_vibefs "$T.$x"
	has 'in use'
done
rc 1 $CTL recreate -f "$T.m1" "$T.m2"
has 'in use'
rc 1 $CTL grow -U "$T.m1" "$T.m2"
has 'in use'
rc 1 $CTL remove -r "$T.m2" "$T.m1" "$T.m2"
has 'in use'
rc 1 $CTL trim "$T.m1" "$T.m2"
has 'in use'
rc 2 $DBG "$T.m1" "$T.m2" critical -r
has 'in use'
rc 2 $DBG "$T.m1" "$T.m2" journal -r
has 'in use'
$NEWFS -n other -c 64m "$T.o" >/dev/null 2>&1 || fail "newfs"
rc 1 $CTL grow -f "$T.o" -a "$T.m2"
has 'in use'
[ "$m0" = "$(sums "$T.m2")" ] || fail "a refused command wrote a mounted disk"
# Options may follow the target.
rc 0 $CTL grow "$T.o" -N -p
has '^plan'
# A plan: the daemon looks, nothing is written.
nd0=$(sums "$T.nd")
rc 0 $CTL grow -N -s "$T.sock" -a "$T.nd"
has 'plan'
[ "$nd0" = "$(sums "$T.nd")" ] || fail "grow -N, mounted, wrote the new disk"
rc 0 $CTL grow -s "$T.sock"
has 'on 2 disks'
# Not blank: refused; -f is for the daemon too.
mj0=$(sums "$T.mj")
rc 1 $CTL grow -s "$T.sock" -a "$T.mj"
has 'not'
[ "$mj0" = "$(sums "$T.mj")" ] || fail "refused disk was written (mounted)"
rc 0 $CTL grow -f -s "$T.sock" -a "$T.mj"
has '1 disk added'
rc 0 $CTL grow -p -s "$T.sock" -a "$T.nd"
has "^grown	disks_added=1"
serve_stop
clean_check "$T.m1" "$T.m2" "$T.nd" "$T.mj"
# Mounted read-only: the tool says so, and does not ask the daemon.
serve_start "$T.sock" -r "$T.m1" "$T.m2" "$T.nd" "$T.mj"
rc 1 $CTL grow -s "$T.sock"
has 'mnt is mounted read-only'
serve_stop
# Taking a disk out of a mounted file system (the daemon does it), and
# the same unmounted; the disk that left carries nothing of the file system.
$NEWFS -n rm -c 64m "$T.r1" "$T.r2" "$T.r3" >/dev/null 2>&1 || fail "newfs"
serve_start "$T.sock" "$T.r1" "$T.r2" "$T.r3"
rc 2 $CTL remove -s "$T.sock"
rc 1 $CTL remove -s "$T.sock" "$T.notadisk"
r20=$(sums "$T.r2")
rc 0 $CTL remove -N -s "$T.sock" "$T.r2"
has 'plan'
[ "$r20" = "$(sums "$T.r2")" ] || fail "remove -N wrote the disk"
rc 0 $CTL remove -q -s "$T.sock"
has 'no disk was removed'
rc 0 $CTL remove -q -p -s "$T.sock"
has "^removal	state=none"
rc 1 $CTL remove -c -s "$T.sock"
has 'no disk is being removed'
rc 2 $CTL remove -q -s "$T.sock" "$T.r2"
rc 2 $CTL remove -q -c -s "$T.sock"
rc 2 $CTL remove -N -q -s "$T.sock"
rc 2 $CTL remove -c -r "$T.r2" "$T.r1"
rc 0 $CTL remove -w -p -s "$T.sock" "$T.r2"
has "^removed	regions_moved="
rc 0 $CTL remove -q -p -s "$T.sock"
has "^removal	state=done"
rc 0 $CTL remove -q -w -s "$T.sock"
has '^removed:'
rc 1 $CTL remove -c -s "$T.sock"
rc 1 $CTL remove -s "$T.sock" "$T.r2"
# The disk that left is free while the daemon goes on; the others are not.
rc 0 $CTL scan -p "$T.r2"
hasnt "^fs"
rc 0 $NEWFS -n gone -f "$T.r2"
rc 1 $NEWFS -n oops -f "$T.r3"
has 'in use'
dd if=/dev/zero of="$T.r2" bs=1048576 count=64 conv=notrunc 2>/dev/null
serve_stop
clean_check "$T.r1" "$T.r3"
rc 0 $CTL scan -p "$T.r1" "$T.r3"
hasnt "[	,]missing"
rc 0 $CTL scan -p "$T.r2"
hasnt "^fs"
rc 0 $CTL remove -N -r "$T.r3" "$T.r1" "$T.r3"
has 'plan'
rc 0 $CTL remove -r "$T.r3" "$T.r1" "$T.r3"
has 'removed'
clean_check "$T.r1"
# Started and left to run; cancelled; and a daemon that ends meanwhile. A
# removal may be over before the next command: either end must be consistent.
# The exact points are test_shrink's.
$NEWFS -n bg -c 64m "$T.g1" "$T.g2" "$T.g3" >/dev/null 2>&1 || fail "newfs"
serve_start "$T.sock" "$T.g1" "$T.g2" "$T.g3"
rc 0 $CTL remove -s "$T.sock" "$T.g2"
grep -q -e 'started' -e '^removed:' "$T.out" || fail "neither started nor removed"
rc 0 $CTL remove -q -w -s "$T.sock"
has '^removed:'
n=$((n + 1))
"$CTL" remove -s "$T.sock" "$T.g3" >"$T.out" 2>&1 || fail "start"
"$CTL" remove -c -w -s "$T.sock" >"$T.out" 2>&1
rc 0 $CTL remove -q -p -s "$T.sock"
if grep -q 'state=cancelled' "$T.out"; then
	rc 0 $CTL remove -w -s "$T.sock" "$T.g3"
	has '^removed:'
else
	has 'state=done'
fi
serve_stop
clean_check "$T.g1"
$NEWFS -n bg -c 64m "$T.h1" "$T.h2" >/dev/null 2>&1 || fail "newfs"
serve_start "$T.sock" "$T.h1" "$T.h2"
rc 0 $CTL remove -s "$T.sock" "$T.h2"
serve_stop
rc 0 $CTL scan -p "$T.h2"
if grep -q '^fs' "$T.out"; then
	clean_check "$T.h1" "$T.h2"
else
	clean_check "$T.h1"
fi
# Disks of other generations: one of them is an old copy.
cp "$T.m1" "$T.m1.old"
serve_start "$T.sock" "$T.m1" "$T.m2" "$T.nd" "$T.mj"
serve_stop
cp "$T.m1" "$T.m1.new"
cp "$T.m1.old" "$T.m1"
rc 0 $CTL scan -p "$T.m1" "$T.m2" "$T.nd" "$T.mj"
has "[	,]generations-differ[	,]"
rc 0 $CTL scan "$T.m1" "$T.m2" "$T.nd" "$T.mj"
has 'different generations'
cp "$T.m1.new" "$T.m1"
rc 0 $CTL scan -p "$T.m1" "$T.m2" "$T.nd" "$T.mj"
hasnt "generations-differ"
# Not unmounted cleanly: the daemon was killed.
serve_start "$T.sock" "$T.m1" "$T.m2" "$T.nd" "$T.mj"
serve_kill
rc 0 $CTL scan -p "$T.m1" "$T.m2" "$T.nd" "$T.mj"
has "[	,]dirty[	,]"
rc 0 $CTL scan "$T.m1" "$T.m2" "$T.nd" "$T.mj"
has 'not unmounted cleanly'
# A copy of dirty disks is recreated with -f only.
for x in m1 m2 nd mj; do cp "$T.$x" "$T.$x.cp"; done
c0=$(sums "$T.m1.cp" "$T.m2.cp" "$T.nd.cp" "$T.mj.cp")
rc 1 $CTL recreate -n dcopy "$T.m1.cp" "$T.m2.cp" "$T.nd.cp" "$T.mj.cp"
has 'not unmounted cleanly'
[ "$c0" = "$(sums "$T.m1.cp" "$T.m2.cp" "$T.nd.cp" "$T.mj.cp")" ] || fail "a refused recreate wrote (dirty)"
rc 0 $CTL recreate -f -n dcopy "$T.m1.cp" "$T.m2.cp" "$T.nd.cp" "$T.mj.cp"
has 'recreated'
# And the grow of dirty disks, offline, with -U only.
# And of dirty disks: offline it replays the journal; -U also takes it.
rc 0 $CTL grow "$T.m1" "$T.m2" "$T.nd" "$T.mj"
has 'nothing to grow'
rc 0 $CTL grow -U "$T.m1" "$T.m2" "$T.nd" "$T.mj"
has 'nothing to grow'
clean_check "$T.m1" "$T.m2" "$T.nd" "$T.mj"

# As many targets as the tool takes, and one more.
set --
i=0
while [ $i -lt 1025 ]; do
	set -- "$@" "$T.none"
	i=$((i + 1))
done
rc 1 $CTL grow "$@"
has 'too many disks'
rc 1 $CTL recreate "$@"
has 'too many disks'
shift
rc 1 $CTL grow "$@"
hasnt 'too many disks'
rc 1 $CTL recreate "$@"
hasnt 'too many disks'
# The disks to add count too.
set --
i=0
while [ $i -lt 1000 ]; do
	set -- "$@" "$T.none"
	i=$((i + 1))
done
i=0
while [ $i -lt 25 ]; do
	set -- -a "$T.none" "$@"
	i=$((i + 1))
done
rc 1 $CTL grow "$@"
has 'too many disks'
shift 2
rc 1 $CTL grow "$@"
hasnt 'too many disks'
rmdir "$T.d"
rm -f "$T.zero" "$T.empty"
cleanup
echo "test_vibefsctl: ok ($n checks)"
