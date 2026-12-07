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
# Format matrix: newfs_vibefs with every data block size against every
# region size, on one disk and on three disks of different sizes, each
# result validated by vibefsdebug. Combinations with fewer than 64 data
# blocks per region must be refused.
#
# The images are sparse files: 64 GiB regions take little real space.
#
# usage: sh tests/test_matrix.sh BUILD_DIR
#

B=${1:?usage: test_matrix.sh BUILD_DIR}
NEWFS=$B/newfs_vibefs
DBG=$B/vibefsdebug
T=${TMPDIR:-/tmp}/vibefs-test-matrix-$$
n=0
cases=0

cleanup() {
	rm -f "$T".*
}

fail() {
	echo "test_matrix: FAILED: $*"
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

has() {
	n=$((n + 1))
	grep -q -e "$1" "$T.out" || fail "output lacks \"$1\""
}

# field NAME: value of "NAME: value" in the last output.
field() {
	sed -n "s/^$1: //p" "$T.out" | head -n 1
}

# same A B WHAT: A and B are equal.
same() {
	n=$((n + 1))
	[ "$1" = "$2" ] || fail "$3: \"$1\" and \"$2\" differ"
}

# Sizes in KiB.
K_4K=4; K_64K=64; K_1M=1024; K_16M=16384
K_256M=262144; K_1G=1048576; K_64G=67108864

# run TAG DATA_K REGION_K SECTOR SIZE_K...: one case that must work.
run() {
	tag=$1 dk=$2 rk=$3 sec=$4
	shift 4
	cases=$((cases + 1))
	imgs=
	rev=
	i=0
	for s in "$@"; do
		imgs="$imgs $T.$tag.$i"
		rev="$T.$tag.$i $rev"
		i=$((i + 1))
	done
	ndisks=$i

	# Sparse images of the given sizes.
	i=0
	for s in "$@"; do
		n=$((n + 1))
		dd if=/dev/zero of="$T.$tag.$i" bs=1024 count=0 seek="$s" \
		    2>/dev/null || fail "cannot create $T.$tag.$i"
		i=$((i + 1))
	done
	# shellcheck disable=SC2086
	rc 0 $NEWFS -n "$tag" -b ${dk}k -r ${rk}k -S "$sec" $imgs
	nreg=$(sed -n 's/.*, \([0-9]*\) region(s) on.*/\1/p' "$T.out")
	[ -n "$nreg" ] || fail "$tag: no region count from newfs"
	touch "$T.stamp"

	# shellcheck disable=SC2086
	rc 0 $DBG -S "$sec" $imgs check
	has '^problems: 0$'
	# shellcheck disable=SC2086
	rc 0 $DBG -S "$sec" $rev check
	has '^problems: 0$'

	# shellcheck disable=SC2086
	rc 0 $DBG -S "$sec" $rev summary
	same "$(field data_block)" $((dk * 1024)) "$tag: data block"
	same "$(field region_blocks)" $((rk / 4)) "$tag: region blocks"
	same "$(field disks)" "$ndisks" "$tag: disks"
	same "$(field regions_in_use)" "$nreg" "$tag: regions"
	same "$(field state)" clean "$tag: state"
	same "$(field unreadable_regions)" 0 "$tag: unreadable regions"
	uuid=$(field fs_uuid)
	total=$(field total_blocks)
	free=$(field free_blocks)

	# Region map: sizes and free blocks add up, positions aligned.
	align=$((dk / 4))
	[ "$align" -lt 256 ] && align=256
	# shellcheck disable=SC2086
	rc 0 $DBG -S "$sec" $imgs regions
	sums=$(awk -v a="$align" -v full=$((rk / 4)) -v dpb=$((dk / 4)) '
		/^region: n=/ {
			for (i = 2; i <= NF; i++) {
				split($i, kv, "=")
				v[kv[1]] = kv[2]
			}
			if (v["state"] != "active") bad++
			if (v["pos"] % a != 0) bad++
			if (v["size"] > full || v["size"] % dpb != 0) bad++
			t += v["size"]; f += v["free"]
		}
		END { printf "%d %d %d", t, f, bad }' "$T.out")
	same "$sums" "$total $free 0" "$tag: region map sums (total free bad)"

	# Every disk alone: GPT and label agree.
	i=0
	for s in "$@"; do
		rc 0 $DBG -S "$sec" "$T.$tag.$i" gpt
		has "^primary.name: \"vibefs:$tag\"$"
		has '^backup: ok$'
		rc 0 $DBG -S "$sec" "$T.$tag.$i" label -b
		same "$(field fs_uuid)" "$uuid" "$tag: disk $i fs_uuid"
		same "$(field generation)" 1 "$tag: disk $i generation"
		same "$(field dev_index)" "$i" "$tag: disk $i index"
		same "$(field members)" "$ndisks" "$tag: disk $i members"
		i=$((i + 1))
	done

	# Nothing above wrote to the images.
	n=$((n + 1))
	[ -z "$(find "$T".$tag.* -newer "$T.stamp")" ] ||
	    fail "$tag: vibefsdebug changed an image"
	rm -f "$T".$tag.* "$T.stamp"
}

# refuse TAG DATA_K REGION_K SIZE_K MESSAGE: newfs must refuse and leave
# no image behind.
refuse() {
	rc 1 $NEWFS -n "$1" -b "${2}k" -r "${3}k" -c "${4}k" "$T.$1"
	has "$5"
	n=$((n + 1))
	[ ! -e "$T.$1" ] || fail "$1: image left behind"
}

cleanup

i=0
for dk in $K_4K $K_64K $K_1M $K_16M; do
	for rk in $K_256M $K_1G $K_64G; do
		i=$((i + 1))
		if [ $((rk / dk)) -lt 64 ]; then
			refuse "r$i" $dk $rk $((rk * 3)) \
			    "a region must hold at least 64 data blocks"
			continue
		fi
		# Smallest disk that holds one region of 64 data blocks,
		# with room for the GPT, labels and region metadata.
		small=$((64 * dk + 2 * dk + 8192))
		[ $small -lt $((rk / 2)) ] && small=$((rk / 2))
		# One disk: two full regions and a partial last one.
		run "a$i" $dk $rk 512 $((rk * 5 / 2 + 8192))
		# Three disks: as above; one full region and a bit; small.
		run "b$i" $dk $rk 4096 $((rk * 5 / 2 + 8192)) \
		    $((rk + rk / 4)) $small
	done
done

# A disk too small for one region.
refuse small $K_16M $K_1G $((60 * K_16M)) "too small for a region"

cleanup
echo "test_matrix: ok ($cases file systems, $n checks)"
