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

#
# Runs the test cases of Vibe FS (the ones named vibefs_*) of the programs
# that tests/netbsd/build_atf_vfs.sh built, one at a time, each in a clean
# directory, and prints how each ended and a count. Run as root.
#
# usage: sh tests/netbsd/run_atf_vfs.sh WORKDIR [program ...]
#   with LD_LIBRARY_PATH on librumpfs_vibefs and VIBEFS_NEWFS on newfs_vibefs
#   (or in the PATH).
#
# The exit status is 0 if at least one case ran and none failed that was not
# expected to. The cases
# expected to fail are in VFSTEST_XFAIL, a list of patterns of "program:case"
# separated by spaces (empty by default: every case must pass); one of them
# that fails counts as an expected failure, and one that passes is reported
# (the list is stale).
#

W=${1:?usage: run_atf_vfs.sh WORKDIR [program ...]}
shift
RUN=$W/run
[ $# -gt 0 ] || set -- $(cd "$RUN" && ls)
TMO=${VFSTEST_TIMEOUT:-300}
XFAIL=${VFSTEST_XFAIL-}
pass=0; fail=0; skip=0; xfail=0; xpass=
is_xfail() {
	for x in $XFAIL; do
		case "$1" in *$x*) return 0 ;; esac
	done
	return 1
}
failed=

for prog in "$@"; do
	for tc in $("$RUN/$prog" -l 2>/dev/null | sed -n 's/^ident: \(vibefs_.*\)$/\1/p'); do
		d=$W/w/$prog.$tc
		rm -rf "$d"; mkdir -p "$d"
		res=$(cd "$d" && if command -v timeout >/dev/null 2>&1; then
		    timeout "$TMO" "$RUN/$prog" -s "$RUN" "$tc" 2>&1
		else "$RUN/$prog" -s "$RUN" "$tc" 2>&1; fi)
		line=$(printf '%s\n' "$res" | grep -E '^(passed|failed|skipped|expected_)' | tail -1)
		case "$line" in
		passed*) pass=$((pass + 1))
		   if is_xfail "$prog:$tc"; then
			xpass="$xpass $prog:$tc"
			echo "$prog $tc: passed, but expected to fail"
		   fi ;;
		skipped*) skip=$((skip + 1)); echo "$prog $tc: $line" ;;
		expected_*) xfail=$((xfail + 1)); echo "$prog $tc: $line" ;;
		*) if is_xfail "$prog:$tc"; then
			xfail=$((xfail + 1))
			echo "$prog $tc: ${line:-no result} (expected)"
		   else
			fail=$((fail + 1)); failed="$failed $prog:$tc"
			echo "$prog $tc: ${line:-no result}"
		   fi ;;
		esac
		rm -rf "$d"
	done
done
echo "run_atf_vfs: $pass passed, $fail failed, $skip skipped, $xfail expected failures"
[ -n "$failed" ] && echo "failed:$failed"
[ -n "$xpass" ] && echo "expected to fail, passed:$xpass"
if [ $((pass + fail + skip + xfail)) -eq 0 ]; then
	echo "run_atf_vfs: no case was run" >&2
	exit 1
fi
[ "$fail" -eq 0 ]
