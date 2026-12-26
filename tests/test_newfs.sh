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
# newfs_vibefs from the command line: options, refusals, and the GPT as
# another tool (sfdisk, when present) sees it.
#
# usage: sh tests/test_newfs.sh BUILD_DIR
#

B=${1:?usage: test_newfs.sh BUILD_DIR}
NEWFS=$B/newfs_vibefs
T=${TMPDIR:-/tmp}/vibefs-test-newfs-$$
TYPE=340CE0FB-831E-4607-98EB-45A4EB1CB6D5
n=0

cleanup() {
	rm -f "$T".*
}

fail() {
	echo "test_newfs: FAILED: $*"
	[ -f "$T.out" ] && sed 's/^/  | /' "$T.out"
	cleanup
	exit 1
}

# yes CMD...: must succeed.  no CMD...: must fail.  Output in $T.out.
yes() {
	n=$((n + 1))
	"$@" >"$T.out" 2>&1 || fail "should succeed: $*"
}

no() {
	n=$((n + 1))
	"$@" >"$T.out" 2>&1 && fail "should fail: $*"
	return 0
}

# has TEXT: the last output contains TEXT.
has() {
	n=$((n + 1))
	grep -q -e "$1" "$T.out" || fail "output lacks \"$1\""
}

absent() {
	n=$((n + 1))
	[ ! -e "$1" ] || fail "$1 should not exist"
}

cleanup

# Usage and bad options.
no $NEWFS
has usage
no $NEWFS -c 64m "$T.a"
has usage
no $NEWFS -n 'bad name' -c 64m "$T.a"
has 'invalid name'
absent "$T.a"
no $NEWFS -n abcdefghijklmnopqrstuvwxyz0123 -c 64m "$T.a"
absent "$T.a"
no $NEWFS -n x -b 3k -c 64m "$T.a"
has 'power of two'
no $NEWFS -n x -b 2k -c 64m "$T.a"
has 'data block'
absent "$T.a"
no $NEWFS -n x -b 16m -r 256m -c 64m "$T.a"
has '64 data blocks'
absent "$T.a"
no $NEWFS -n x -S 1024 -c 64m "$T.a"
no $NEWFS -n x -u abc -c 64m "$T.a"
no $NEWFS -n x -u 1:2x -c 64m "$T.a"
no $NEWFS -n x -c 10q "$T.a"
no $NEWFS -n x -r 256m -c 3m "$T.a"
has 'too small'
absent "$T.a"
no $NEWFS -n x "$T.missing"

# A device that is not a disk (here /dev/null) is refused.
no $NEWFS -n x /dev/null
has '/dev/null'
no $NEWFS -n x -c 64m /dev/null
has 'not disks'

# Create, then refuse to overwrite without -f.
yes $NEWFS -n teste -r 256m -c 64m "$T.a"
has 'file system "teste" created'
has 'multihost:   on'
has "root owner:  $(id -u):$(id -g)"
no $NEWFS -n teste -r 256m -c 64m "$T.a"
has 'cannot create'
no $NEWFS -n outro -r 256m "$T.a"
has 'a Vibe FS file system; use -f'
yes $NEWFS -f -n outro -r 256m "$T.a"
has 'file system "outro" created'
no $NEWFS -f -n x "$T.a" "$T.a"
has 'given twice'

# An MBR boot sector alone is enough to refuse.
dd if=/dev/zero of="$T.b" bs=1048576 count=0 seek=64 2>/dev/null
printf '\125\252' | dd of="$T.b" bs=1 seek=510 conv=notrunc 2>/dev/null
no $NEWFS -n x -r 256m "$T.b"
has 'an MBR boot sector'
yes $NEWFS -f -n x -r 256m "$T.b"

# Several images, options.
yes $NEWFS -n multi -M -u 1:2 -b 64k -r 1g -c 2g "$T.c" "$T.d"
has 'multihost:   off'
has 'root owner:  1:2'
has 'on 2 disk'
has 'data block:  64.0 KiB'

# A large file system: the journal is kept within half of region 0.
yes $NEWFS -n big -c 1100g "$T.h"
has 'journal: *512.0 MiB'
rm -f "$T.h"
# A journal asked for that does not fit region 0 is refused, and said.
no $NEWFS -n x -r 256m -j 256m -c 1g "$T.h"
has 'journal does not fit'
absent "$T.h"

# Every file system has a journal: none, or one too small, is refused.
no $NEWFS -n x -r 256m -j 0 -c 64m "$T.h"
has 'a size from 4m to 1g'
absent "$T.h"
no $NEWFS -n x -r 256m -j 1m -c 64m "$T.h"
has 'journal must be'
absent "$T.h"
# A small one: an eighth, but never under 4 MiB.
yes $NEWFS -n small -r 256m -c 64m "$T.h"
has 'journal: *7.6 MiB'
rm -f "$T.h"
yes $NEWFS -n small -r 256m -c 20m "$T.h"
has 'journal: *4.0 MiB'
rm -f "$T.h"

# A failed -c removes the images it created.
no $NEWFS -n x -r 256m -c 3m "$T.e" "$T.f"
absent "$T.e"
absent "$T.f"

# The GPT as another tool sees it.
SFDISK=
for s in sfdisk /sbin/sfdisk /usr/sbin/sfdisk; do
	if command -v $s >/dev/null 2>&1; then
		SFDISK=$s
		break
	fi
done
if [ -n "$SFDISK" ]; then
	yes $SFDISK --json "$T.a"
	has "\"type\": *\"$TYPE\""
	has '"name": *"vibefs:outro"'
	has '"start": *2048,'
	has '"sectorsize": *512'
	yes $SFDISK --verify "$T.a"

	yes $NEWFS -n teste4k -S 4096 -r 256m -c 300m "$T.g"
	# --sector-size needs util-linux 2.38 or newer.
	if $SFDISK --help 2>&1 | grep -q -e --sector-size; then
		yes $SFDISK --sector-size 4096 --json "$T.g"
		has "\"type\": *\"$TYPE\""
		has '"name": *"vibefs:teste4k"'
		has '"start": *256,'
		has '"sectorsize": *4096'
		yes $SFDISK --sector-size 4096 --verify "$T.g"
	else
		echo "test_newfs: this sfdisk has no --sector-size; 4 KiB GPT checked by test_mkfs only"
	fi
else
	echo "test_newfs: sfdisk not found; GPT checked by test_mkfs only"
fi

cleanup
echo "test_newfs: ok ($n checks)"
