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
# tests/netbsd/stackdepth.awk, the gate of the stack of the kernel module,
# on call graphs of which the answer is known: a chain of a diamond, a
# function that calls itself, a cycle of two functions below another (whose
# frames count once each), a callee that has no frame in the graph. Every
# graph is given with its nodes and edges in two orders, because the answer
# must not depend on the order in which the graph is read.
#
# usage: sh tests/test_stackdepth.sh [BUILD_DIR]
#

D=$(cd "$(dirname "$0")" && pwd)
AWK=$D/netbsd/stackdepth.awk
T=${TMPDIR:-/tmp}/vibefs-test-stackdepth-$$
n=0

cleanup() {
	rm -f "$T".*
}

fail() {
	echo "test_stackdepth: FAILED: $*"
	cleanup
	exit 1
}

command -v awk >/dev/null 2>&1 || { echo "test_stackdepth: no awk"; exit 1; }

# mk FILE REVERSE NODES EDGES: a .ci file; NODES is "name:size ...", EDGES
# is "from>to ..."; REVERSE 1 writes both lists backwards.
mk() {
	out=$1
	rev=$2
	nodes=$3
	edges=$4
	if [ "$rev" = 1 ]; then
		nodes=$(for x in $nodes; do echo "$x"; done | sed '1!G;h;$!d')
		edges=$(for x in $edges; do echo "$x"; done | sed '1!G;h;$!d')
	fi
	: >"$out"
	for x in $nodes; do
		name=${x%%:*}
		size=${x##*:}
		printf 'node: { title: "%s" label: "%s\\nf.c:1:1\\n%s bytes (static)\\n0 dynamic objects" }\n' \
		    "$name" "$name" "$size" >>"$out"
	done
	for x in $edges; do
		printf 'edge: { sourcename: "%s" targetname: "%s" label: "f.c:2:2" }\n' \
		    "${x%%>*}" "${x##*>}" >>"$out"
	done
}

# depth NODES EDGES LIMIT WANT [TEXT]: the deepest chain is WANT bytes (the
# output starts with it), whatever the order of the graph; with LIMIT the
# gate says yes (exit 0) when WANT <= LIMIT and no (exit 1) otherwise.
depth() {
	for rev in 0 1; do
		n=$((n + 1))
		mk "$T.ci" $rev "$1" "$2"
		awk -v top=1 -f "$AWK" "$T.ci" >"$T.out" 2>"$T.err"
		[ $? -eq 0 ] || fail "$1 / $2: exit not 0 without a limit"
		head -1 "$T.out" | grep -q "^$4:" ||
		    fail "$1 / $2 (reversed $rev): wanted $4, got $(cat "$T.out")"
		if [ -n "$5" ]; then
			grep -q -e "$5" "$T.out" ||
			    fail "$1 / $2: output lacks \"$5\": $(cat "$T.out")"
		fi
		awk -v limit="$3" -f "$AWK" "$T.ci" >"$T.out" 2>"$T.err"
		got=$?
		if [ "$4" -le "$3" ]; then
			[ "$got" -eq 0 ] || fail "$1 / $2: limit $3 refused $4"
		else
			[ "$got" -eq 1 ] || fail "$1 / $2: limit $3 let $4 by"
			grep -q "more than the limit" "$T.err" ||
			    fail "$1 / $2: no message on the limit"
		fi
	done
}

# A chain.
depth "a:10 b:20 c:30" "a>b b>c" 60 60 "a(10) > b(20) > c(30)"
depth "a:10 b:20 c:30" "a>b b>c" 59 60
# A diamond: the deeper side.
depth "a:10 b:20 c:50 d:5" "a>b a>c b>d c>d" 65 65 "a(10) > c(50) > d(5)"
depth "a:10 b:20 c:50 d:5" "a>b a>c b>d c>d" 64 65
# Two roots: the deeper one wins.
depth "a:10 b:20 c:300 d:5" "a>b c>d" 400 305
# A function that calls itself counts once.
depth "r:100 s:7" "r>r r>s" 107 107
depth "r:100 s:7" "r>r r>s" 106 107
# A cycle below the first function: g and h count once each, and f above
# them: 100 + 200 + 300 (the answer that depended on the order of the walk).
depth "f:100 g:200 h:300" "f>g g>h h>g" 600 600 "f(100) > \[.*\](500)"
depth "f:100 g:200 h:300" "f>g g>h h>g" 599 600
# The same cycle entered at the other member, and with a tail below it.
depth "f:100 g:200 h:300 t:40" "f>h g>h h>g g>t" 640 640
depth "f:100 g:200 h:300 t:40" "f>h g>h h>g g>t" 639 640
# A bigger cycle with two ways out; the deeper one is counted.
depth "a:1 b:2 c:4 x:100 y:8" "a>b b>c c>a b>x c>y" 107 107
depth "a:1 b:2 c:4 x:100 y:8" "a>b b>c c>a b>x c>y" 106 107
# A callee that has no frame in the graph (another object, the system).
depth "a:10" "a>ext" 10 10
# The limit is not an obligation: without one, any chain passes.
n=$((n + 1))
mk "$T.ci" 0 "a:1 b:99999" "a>b"
awk -f "$AWK" "$T.ci" >/dev/null 2>&1 || fail "no limit, and a refusal"

cleanup
echo "test_stackdepth: ok ($n checks)"
exit 0
