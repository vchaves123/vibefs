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
# vibefsdebug from the command line: every command, the exit status
# (0 ok, 1 check found problems, 2 usage, I/O or no label), images in
# any order, and that nothing is ever written to the images except by
# "critical -r".
#
# usage: sh tests/test_vibefsdebug.sh BUILD_DIR
#

B=${1:?usage: test_vibefsdebug.sh BUILD_DIR}
NEWFS=$B/newfs_vibefs
DBG=$B/vibefsdebug
T=${TMPDIR:-/tmp}/vibefs-test-vibefsdebug-$$
MIB=1048576
n=0

cleanup() {
	rm -f "$T".*
}

fail() {
	echo "test_vibefsdebug: FAILED: $*"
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
	[ "$got" -eq "$want" ] || fail "exit $got, expected $want: $*"
}

# has TEXT: the last output contains TEXT.
has() {
	n=$((n + 1))
	grep -q -e "$1" "$T.out" || fail "output lacks \"$1\""
}

# poke FILE OFFSET: changes one byte of FILE.
poke() {
	printf 'Z' | dd of="$1" bs=1 seek="$2" conv=notrunc 2>/dev/null ||
	    fail "cannot write $1"
}

sums() {
	cksum "$T".a "$T".b "$T".c "$T".d
}

cleanup

# One disk of 64 MiB; two disks; one with 4096-byte sectors.
rc 0 $NEWFS -n one -r 256m -c 64m "$T.a"
rc 0 $NEWFS -n two -r 256m -c 300m "$T.b" "$T.c"
rc 0 $NEWFS -n four -S 4096 -r 256m -c 300m "$T.d"
sums >"$T.sum1"

# Usage.
rc 2 $DBG
has usage
rc 2 $DBG -S 1000 "$T.a"
rc 2 $DBG "$T.a" inode
rc 2 $DBG "$T.a" inode 0:5
rc 2 $DBG "$T.a" region x
rc 2 $DBG "$T.a" block 0:1 -y
rc 2 $DBG "$T.a" label -x
rc 2 $DBG "$T.a" regions extra
rc 2 $DBG "$T.a" critical -x
rc 2 $DBG "$T.a" critical -r -r
rc 2 $DBG "$T.none" summary

# Every command on the one-disk file system.
rc 0 $DBG "$T.a"
has 'name: "one"'
has 'state: clean'
has 'disks: 1'
rc 0 $DBG "$T.a" summary
has 'regions_in_use: 1'
rc 0 $DBG "$T.a" gpt
has 'primary: ok'
has 'backup: ok'
has 'primary.name: "vibefs:one"'
rc 0 $DBG "$T.a" label
has 'label: primary'
has 'check: ok'
has 'member: index=0'
rc 0 $DBG "$T.a" label -b
has 'label: backup'
has 'position: 15856'
rc 0 $DBG "$T.a" regions
has 'region: n=0 state=active disk=0 pos=256'
rc 0 $DBG "$T.a" region 0
has 'header.free_inodes: 51'
has 'used: first=0 count=2116'
rc 2 $DBG "$T.a" region 5
rc 0 $DBG "$T.a" chunks 0
has 'chunk: number=0 block=12 first=0 free=51 '
rc 0 $DBG "$T.a" subvols
has 'subvol: id=0 root=11 .*name="root"'
rc 0 $DBG "$T.a" devices
has 'device: index=0 .*state=active'
rc 0 $DBG "$T.a" heartbeat
has 'slot: n=63 '
rc 0 $DBG "$T.a" inode 11
has 'type: directory'
has 'nlink: 2'
has 'parent: 11'
rc 0 $DBG "$T.a" inode 13
has 'type: free'
rc 0 $DBG "$T.a" inode 2
has 'format: 2 (extents)'
has 'extents: 0'
rc 2 $DBG "$T.a" inode 100000
rc 2 $DBG "$T.a" inode 0:5
rc 0 $DBG "$T.a" dir 11
has 'entries: 0'
rc 2 $DBG "$T.a" dir 2
rc 0 $DBG "$T.a" block 0:0
has 'kind: region header'
has 'check: ok'
rc 0 $DBG "$T.a" block 0:12
has 'inode: slot=7 check=ok'
rc 0 $DBG "$T.a" block 0:20 -x
has 'kind: inode map'
has 'check: ok'
has 'entry: n=0 addr=0:12 '
has '^0ff0:'
rc 0 $DBG "$T.a" block 0:37
has 'kind: system file'
rc 2 $DBG "$T.a" block 7:0
rc 0 $DBG "$T.a" check
has 'problems: 0'

# The second copy of the critical metadata of region 0 (R31): at the end
# of the one region of this disk, and of the last disk with two.
rc 0 $DBG "$T.a" label
has 'crit_dev: 0'
has 'crit_blocks: 47'
rc 0 $DBG "$T.a" critical
has 'second_copy: disk=0 '
has 'block=0 kind="system inodes" addr=0:12 state=ok'
has 'block=1 kind="device table" addr=0:69 state=ok'
has 'block=31 kind="inode map index" addr=0:21 state=ok'
has 'problems: 0'

# Two disks, given in either order; one alone is not enough.
rc 0 $DBG "$T.b" "$T.c" check
has 'problems: 0'
rc 0 $DBG "$T.c" "$T.b" check
rc 0 $DBG "$T.c" "$T.b" summary
has 'disks: 2'
rc 0 $DBG "$T.c" "$T.b" devices
has 'device: index=1 '
rc 0 $DBG "$T.c" label
has 'crit_dev: 1'
rc 0 $DBG "$T.c" "$T.b" critical
has 'second_copy: disk=1 '
has 'state=ok'
has 'problems: 0'
rc 2 $DBG "$T.c" check
has 'missing disk(s): 0 ('
rc 2 $DBG "$T.b" "$T.b" check
rc 2 $DBG "$T.a" "$T.b" "$T.c" check
rc 0 $DBG "$T.c" gpt
rc 0 $DBG "$T.c" label
has 'members: 2'

# 4096-byte sectors: right only with -S 4096.
rc 0 $DBG -S 4096 "$T.d" check
has 'problems: 0'
rc 0 $DBG -S 4096 "$T.d" critical
has 'problems: 0'
rc 0 $DBG -S 4096 "$T.d" gpt
has 'sector: 4096'
rc 0 $DBG "$T.d" gpt
has 'primary: missing'

# Nothing above wrote to the images.
sums >"$T.sum2"
n=$((n + 1))
cmp -s "$T.sum1" "$T.sum2" || fail "an image changed"

# Damage: problems are exit 1, no label at all is exit 2.
LB=$((MIB + (62 * 256 - 16) * 4096 + 300))	# backup label of $T.a
LP=$((MIB + 16 * 4096 + 300))			# primary label
DEVS=$((MIB + (256 + 69) * 4096 + 100))		# device table block
poke "$T.a" $LB
rc 1 $DBG "$T.a" check
has 'problem: disk 0: backup label: bad checksum'
has 'problems: 1'
rc 0 $DBG "$T.a" summary
rc 2 $DBG "$T.a" label -b
has 'check: bad checksum'
# One copy of the device table block bad: the file system still opens, the
# check and "critical" say which copy, and "critical -r" rewrites it.
CP=$($DBG "$T.a" label | sed -n 's/^crit_pos: //p')
DEVS2=$((MIB + (CP + 1) * 4096 + 100))		# its second copy
poke "$T.a" $DEVS
rc 1 $DBG "$T.a" check
has 'problem: critical device table 0:69 (block): the original is bad'
has 'the second copy is good'
has 'problems: 2'
rc 0 $DBG "$T.a" summary
rc 0 $DBG "$T.a" regions
rc 1 $DBG "$T.a" critical
has 'block=1 kind="device table" addr=0:69 state=primary_bad'
has 'unit=0 state=primary_bad original="bad checksum" second="ok"'
has 'problems: 1'
rc 0 $DBG "$T.a" critical -r
has 'repaired: 1 of 47 blocks'
has 'after:'
has 'block=1 kind="device table" addr=0:69 state=ok'
has 'problems: 0'
rc 1 $DBG "$T.a" check
has 'problems: 1'
rc 0 $DBG "$T.a" critical
# The second copy bad, then repaired too.
poke "$T.a" $DEVS2
rc 1 $DBG "$T.a" critical
has 'block=1 kind="device table" addr=0:69 state=second_bad'
rc 0 $DBG "$T.a" critical -r
has 'repaired: 1 of 47 blocks'
rc 0 $DBG "$T.a" critical -r
has 'problems: 0'
# Both bad: the file system still opens (the labels list the members), and
# nothing can repair the block.
poke "$T.a" $DEVS
poke "$T.a" $DEVS2
rc 1 $DBG "$T.a" check
has 'problem: device table: block 0 (0:69): bad checksum'
rc 0 $DBG "$T.a" summary
rc 1 $DBG "$T.a" critical
has 'block=1 kind="device table" addr=0:69 state=lost'
rc 1 $DBG "$T.a" critical -r
has 'repaired: 0 of 47 blocks'
# No journal: "critical -r" writes nothing, though a copy is bad.
rc 0 $NEWFS -n old -r 256m -c 64m "$T.e"
poke "$T.e" $DEVS
rc 0 $B/ctl_helper label nolog "$T.e"
cksum "$T.e" >"$T.sum1"
rc 2 $DBG "$T.e" critical -r
has 'repair: no journal'
n=$((n + 1))
cksum "$T.e" | cmp -s "$T.sum1" - || fail "an image changed"

poke "$T.a" $LP
rc 2 $DBG "$T.a" check
has 'no valid Vibe FS label'
rc 2 $DBG "$T.a" label
dd if=/dev/zero of="$T.z" bs=$MIB count=4 2>/dev/null
rc 2 $DBG "$T.z" label
has 'check: bad magic'

cleanup
echo "test_vibefsdebug: ok ($n checks)"
