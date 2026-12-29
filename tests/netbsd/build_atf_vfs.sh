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
# Builds the file system tests of NetBSD (tests/fs/vfs: t_vnops, t_io,
# t_link, t_ro and the others) with Vibe FS added to every test, in a work
# directory, without touching /usr/src. Runs on NetBSD, with the sources of
# the system in /usr/src (sys, tests, lib), the rump libraries installed
# (they are in the base system) and librumpfs_vibefs built (see
# os/netbsd/README.md).
#
# usage: sh tests/netbsd/build_atf_vfs.sh WORKDIR VIBEFS_LIBDIR
#   WORKDIR        where the copy of the tests and the objects go
#   VIBEFS_LIBDIR  where librumpfs_vibefs.so is
#
# Then run (as root, in WORKDIR/run, with newfs_vibefs in the PATH or in
# VIBEFS_NEWFS):
#   LD_LIBRARY_PATH=VIBEFS_LIBDIR sh tests/netbsd/run_atf_vfs.sh WORKDIR
#

W=${1:?usage: build_atf_vfs.sh WORKDIR VIBEFS_LIBDIR}
LIBDIR=${2:?usage: build_atf_vfs.sh WORKDIR VIBEFS_LIBDIR}
SRC=${NETBSDSRCDIR:-/usr/src}
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../.." && pwd)
PROGS="t_vnops t_io t_link t_ro t_rwtoro t_unpriv t_mtime_otrunc t_mtime_write t_full t_renamerace t_rmdirrace t_vfsops"

set -e
rm -rf "$W/tests" "$W/obj" "$W/run"
mkdir -p "$W/tests/fs" "$W/obj" "$W/run"
cp -R "$SRC/tests/fs/common" "$SRC/tests/fs/vfs" "$W/tests/fs/"
ln -sf "$SRC/libexec" "$W/libexec"
mkdir -p "$W/tests/net"
cp -R "$SRC/tests/net/config" "$W/tests/net/"
cp "$SRC/tests/Makefile.inc" "$SRC/tests/h_macros.h" "$W/tests/"
[ -f "$SRC/tests/fs/Makefile.inc" ] && cp "$SRC/tests/fs/Makefile.inc" "$W/tests/fs/"
cp "$HERE/fstest_vibefs.c" "$W/tests/fs/common/"

# The framework: the prototypes, and Vibe FS in every list of file systems.
awk '
/^FSPROTOS\(v7fs\);$/ { print; print "FSPROTOS(vibefs);"; next }
/^#include "h_macros.h"$/ { print; print "#include \"vibefs_args.h\""; next }
/^  ATF_TC_FSADD\(v7fs,MOUNT_V7FS,func,desc\)$/ {
	print $0 " \\"; print "  ATF_TC_FSADD(vibefs,MOUNT_VIBEFS,func,desc)"; next }
/^  ATF_TC_FSADD_RO\(v7fs,MOUNT_V7FS,func,desc,gen\)$/ {
	print $0 " \\"; print "  ATF_TC_FSADD_RO(vibefs,MOUNT_VIBEFS,func,desc,gen)"; next }
/^  ATF_TP_FSADD\(v7fs,func\);$/ {
	print $0 " \\"; print "  ATF_TP_FSADD(vibefs,func);"; next }
{ print }' "$W/tests/fs/common/h_fsmacros.h" > "$W/h_fsmacros.h.new"
mv "$W/h_fsmacros.h.new" "$W/tests/fs/common/h_fsmacros.h"
grep -q 'ATF_TC_FSADD(vibefs' "$W/tests/fs/common/h_fsmacros.h" || {
	echo "build_atf_vfs: h_fsmacros.h has another layout; adjust the patch" >&2
	exit 1
}
awk -v inc="-I$TOP/os/netbsd/uapi -I$SRC/tests" '
/^	fstest_tmpfs.c fstest_udf.c fstest_v7fs.c$/ {
	print "	fstest_tmpfs.c fstest_udf.c fstest_v7fs.c fstest_vibefs.c"; next }
/^WARNS=/ { print; print "CPPFLAGS+=	" inc; next }
{ print }' "$W/tests/fs/common/Makefile" > "$W/Makefile.new"
mv "$W/Makefile.new" "$W/tests/fs/common/Makefile"
awk -v src="$SRC" -v top="$TOP" -v lib="$LIBDIR" '
/^LDADD\+=-lrumpfs_nfs/ { print "LDADD+=-L" lib " -lrumpfs_vibefs" }
/^TESTSDIR=/ { print; print "CPPFLAGS+=	-I" src "/tests -I" top "/os/netbsd/uapi"; next }
{ print }' "$W/tests/fs/vfs/Makefile" > "$W/Makefile.new"
mv "$W/Makefile.new" "$W/tests/fs/vfs/Makefile"
# The prefix for the objects of the two directories.
export MAKEOBJDIRPREFIX=$W/obj
mkdir -p "$W/obj$W/tests/fs/common" "$W/obj$W/tests/fs/vfs"
( cd "$W/tests/fs/common" && make USETOOLS=no MKMAN=no 2>&1 | tail -5 )
( cd "$W/tests/fs/vfs" && for p in $PROGS; do
	make USETOOLS=no MKMAN=no $p 2>&1 | grep -v "^gcc\|^#   \|^---" | tail -5
done )
missing=0
for p in $PROGS; do
	if [ -x "$W/obj$W/tests/fs/vfs/$p" ]; then
		cp "$W/obj$W/tests/fs/vfs/$p" "$W/run/"
	else
		echo "build_atf_vfs: $p was not built" >&2
		missing=1
	fi
done
[ $missing -eq 0 ] || exit 1
echo "build_atf_vfs: built in $W/run"
