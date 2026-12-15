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
# The stack of the kernel module of Vibe FS. The kernel stack is small (16 KiB
# on amd64, shared with everything above and below the file system), so the
# module is built with the call graph of gcc and two limits are checked:
#   - no function has a frame of more than FRAME bytes (the build itself
#     refuses it: -Wstack-usage with -Werror in vibefs_kmod/Makefile);
#   - the deepest chain of calls that the graph shows, from a vnode operation
#     to the last function, is at most CHAIN bytes. Calls through pointers
#     are not in the graph, so this is the stack of the core and of this
#     layer alone: what goes under it (the I/O of the disk) and over it (the
#     system call and the VFS) is the margin between CHAIN and 16 KiB.
#
# usage: sh tests/netbsd/check_kmod_stack.sh [CHAIN [FRAME]]
#
# NetBSD with the sources of the system in /usr/src (NETBSDSRCDIR) and the
# gcc of the base system (-fcallgraph-info is from gcc 10). Without them it
# says so and exits 1 (VIBEFS_KMOD_SKIP_OK=1: exit 0).
#

CHAIN=${1:-4608}
FRAME=${2:-2048}
D=$(cd "$(dirname "$0")" && pwd)
TOP=$D/../..
O=${TMPDIR:-/tmp}/vibefs-stack-$$

if [ "$(uname -s)" != NetBSD ] || [ ! -d "${NETBSDSRCDIR:-/usr/src}/sys" ]; then
	echo "check_kmod_stack: cannot run (needs NetBSD with its sources)"
	[ "${VIBEFS_KMOD_SKIP_OK:-0}" = 1 ] && exit 0
	exit 1
fi
mkdir -p "$O" || exit 1
trap 'rm -rf "$O"' 0 1 2 15
(cd "$TOP/os/netbsd/vibefs_kmod" && MAKEOBJDIR="$O" make USETOOLS=no MKMAN=no \
    VIBEFS_STACKMAX="$FRAME" COPTS="-O2 -g -fcallgraph-info=su" \
    >"$O/build.log" 2>&1) || { cat "$O/build.log"; echo "check_kmod_stack: the module does not build (a frame over $FRAME bytes?)"; exit 1; }
n=$(ls "$O"/*.ci 2>/dev/null | wc -l)
[ "$n" -gt 0 ] || { echo "check_kmod_stack: no call graph files"; exit 1; }
awk -v limit="$CHAIN" -v top=1 -f "$D/stackdepth.awk" "$O"/*.ci || exit 1
echo "check_kmod_stack: ok (chain limit $CHAIN, frame limit $FRAME)"
