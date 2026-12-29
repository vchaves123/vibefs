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
# Vibe FS build.
#
# Works unchanged with GNU make and BSD make (bmake): no conditionals,
# no pattern or suffix rules, no make-specific functions. Each program is
# linked straight from its sources.
#
#   make                  build into build/
#   make test             run the tests in build/ and in build-san/
#                         (AddressSanitizer + UndefinedBehaviorSanitizer)
#   make -j4 test         the same, four tests at a time (check too)
#   make test-all         make test with every compiler and every make
#   make fuse             Linux only: mount_vibefs (FUSE, libfuse 3) and the
#                         programs of the FUSE tests, in build/
#   make test-fuse        Linux only: mounts a real file system through FUSE and
#                         runs POSIX operations on it (separate from make test,
#                         which needs no FUSE); build/ and build-san/
#   make CC=clang test    pick the compiler
#   make clean
#   make test-rump        NetBSD only, as root: runs tests/netbsd/test_rump_vibefs.sh
#                         with the rump_vibefs that os/netbsd built (RUMP_VIBEFS=
#                         path and LIBVIBEFSDIR=dir of librumpfs_vibefs), then the
#                         cases of tests/fs/vfs of NetBSD (ATF, in ATFDIR, from
#                         /usr/src/tests) for access as other users, full disks and
#                         races; fails where it cannot run; separate from make test,
#                         which needs no rump
#   make test-kmod        NetBSD only, as root: loads the kernel module (KMOD=path of
#                         vibefs.kmod, MOUNT_VIBEFS_NB=path of the native mount_vibefs)
#                         and runs tests/netbsd/test_kmod_vibefs.sh on it (also
#                         against rump_vibefs, if RUMP_VIBEFS is there), then the
#                         check of the stack of the module (check_kmod_stack.sh);
#                         a bug in the module can stop the machine
#
# On NetBSD, where make is BSD make and the base compiler is gcc:
#   make test-all MAKES="make gmake"     (gmake and clang from pkgsrc)
#   make test                           (base system only)
#

BUILD=		build
# Used by test-rump only (NetBSD): where the BSD build of os/netbsd put them.
RUMP_VIBEFS=	os/netbsd/rump_vibefs/rump_vibefs
LIBVIBEFSDIR=	os/netbsd/librumpfs_vibefs
# Where test-rump builds and runs the ATF cases of the file system tests.
ATFDIR=		/tmp/vibefs-atf
# Used by test-kmod only (NetBSD): the module and the mount program of os/netbsd.
KMOD=		os/netbsd/vibefs_kmod/vibefs.kmod
MOUNT_VIBEFS_NB=	os/netbsd/mount_vibefs/mount_vibefs
SAN=
# Run after each link; the sanitizer build marks programs for NetBSD.
SANMARK=	:
COMPILERS=	gcc clang
MAKES=		make bmake

SANFLAGS=	-fsanitize=address,undefined -fno-sanitize-recover=all \
		-fno-omit-frame-pointer
# User-space build: POSIX and BSD interfaces of glibc and NetBSD libc,
# which -std=c11 alone hides. The core itself uses only standard C and
# core/vibefs_os.h.
VFS_CFLAGS=	-std=c11 -Wall -Wextra -Werror -O2 -g \
		-D_DEFAULT_SOURCE -D_NETBSD_SOURCE -D_FILE_OFFSET_BITS=64 \
		-Icore -Ios/user $(SAN)
VFS_LDFLAGS=	$(SAN)

# Sources and headers of the core and of the user-space OS layer.
CORE_HDRS=	core/vibefs_endian.h core/vibefs_format.h core/vibefs_crc.h \
		core/vibefs_siphash.h core/vibefs_os.h core/vibefs_uuid.h \
		core/vibefs_meta.h core/vibefs_gpt.h core/vibefs_label.h \
		core/vibefs_imap.h core/vibefs_region.h core/vibefs_mkfs.h core/vibefs_btree.h \
		core/vibefs_fsread.h core/vibefs_mirror.h core/vibefs_check.h core/vibefs_cache.h \
		core/vibefs_mount.h core/vibefs_alloc.h core/vibefs_inode.h \
		core/vibefs_inode_priv.h core/vibefs_dir.h core/vibefs_vfs.h \
		core/vibefs_crit.h core/vibefs_ctl.h core/vibefs_journal.h core/vibefs_fsck.h \
		core/vibefs_dmap.h \
		core/vibefs_rmjob.h
CORE_SRCS=	core/vibefs_crc.c core/vibefs_imap.c core/vibefs_siphash.c core/vibefs_uuid.c \
		core/vibefs_meta.c core/vibefs_gpt.c core/vibefs_label.c \
		core/vibefs_region.c core/vibefs_mkfs.c core/vibefs_btree.c core/vibefs_dmap.c \
		core/vibefs_btwrite.c core/vibefs_fsread.c core/vibefs_mirror.c core/vibefs_check.c \
		core/vibefs_cache.c core/vibefs_mount.c core/vibefs_alloc.c \
		core/vibefs_inode.c core/vibefs_file.c core/vibefs_dir.c \
		core/vibefs_vfs.c core/vibefs_crit.c core/vibefs_ctl.c \
		core/vibefs_journal.c core/vibefs_fsck.c
OSUSER_HDRS=	os/user/vibefs_os_types.h os/user/vibefs_user.h \
		os/user/vibefs_ctlsock.h
OSUSER_SRCS=	os/user/vibefs_os_user.c os/user/vibefs_user_dev.c \
		os/user/vibefs_user_hold.c os/user/vibefs_ctlsock.c

# Everything a user-space program links with.
LIB_HDRS=	$(CORE_HDRS) $(OSUSER_HDRS)
LIB_SRCS=	$(CORE_SRCS) $(OSUSER_SRCS)
LIBS=		-pthread

# Test programs, one per source file in tests/. Each one is linked with
# all of LIB_SRCS.
TEST_PROGS=	$(BUILD)/test_platform $(BUILD)/test_format \
		$(BUILD)/test_crc $(BUILD)/test_siphash $(BUILD)/test_os_user \
		$(BUILD)/test_uuid $(BUILD)/test_imap $(BUILD)/test_mkfs $(BUILD)/test_check \
		$(BUILD)/test_btree $(BUILD)/test_cache $(BUILD)/test_mount \
		$(BUILD)/test_alloc $(BUILD)/test_inode $(BUILD)/test_dir \
		$(BUILD)/test_vfs $(BUILD)/test_model $(BUILD)/test_crit \
		$(BUILD)/test_ctl $(BUILD)/test_fnode $(BUILD)/test_remount \
		$(BUILD)/test_journal $(BUILD)/test_fsck $(BUILD)/test_shrink $(BUILD)/test_subvol_ro \
		$(BUILD)/test_delalloc $(BUILD)/test_reorder $(BUILD)/test_atomic
TEST_HDRS=	tests/vibefs_test.h tests/vibefs_testimg.h
# Programs the shell tests use (not tests themselves).
TEST_HELPERS=	$(BUILD)/ctl_helper
TEST_DEPS=	$(LIB_HDRS) $(LIB_SRCS) $(TEST_HDRS)
# What "make check" runs: programs of TEST_PROGS by name, shell tests by path
# (run with the build directory as argument). test_shrink-NAME is one scenario
# of test_shrink, and test_atomic-NAME of test_atomic (the names are those of
# its main(): a new one goes in both places). Longest first, so that "make -j"
# starts them first; a new test goes where its run time puts it.
CHECKS=		test_ctl test_shrink-finish-wipe test_shrink-finish-join \
		test_reorder test_atomic-fsck test_atomic-reap \
		test_atomic-orphans test_shrink-write-error-d0 \
		test_shrink-write-error-d1 test_crit \
		tests/test_vibefsctl.sh test_dir test_shrink-load \
		tests/test_matrix.sh tests/test_vibefsdebug.sh \
		test_check test_journal test_inode test_remount \
		test_shrink-reloc-crash test_alloc test_vfs test_btree \
		test_atomic-write test_atomic-split test_atomic-pile \
		test_atomic-rename test_atomic-delete test_atomic-truncate \
		test_atomic-fallocate test_atomic-sum test_atomic-flush \
		test_model test_shrink-d1 test_shrink-3d1 \
		test_shrink-d1j test_shrink-grow-d1 tests/test_newfs.sh \
		test_shrink-evacuate test_shrink-grow-d0 \
		test_shrink-d0jw3 test_shrink-d0jw2 test_shrink-d0jw \
		test_shrink-d0j test_shrink-d0w test_shrink-d0 \
		test_delalloc test_shrink-flush-error \
		test_shrink-spread-16k test_shrink-small \
		test_shrink-relocate test_shrink-spread-4m \
		test_shrink-spread-j256 test_shrink-batch-error \
		test_mount test_fsck tests/test_stackdepth.sh test_cache \
		test_atomic-mix test_atomic-tail test_atomic-gate \
		test_atomic-labels test_atomic-trim test_atomic-overflow \
		test_subvol_ro test_fnode test_mkfs test_os_user \
		test_shrink-only-disk test_shrink-bg-d0 test_shrink-bg-d1 \
		test_shrink-bg-cancel-d0 test_shrink-bg-cancel-d1 \
		test_shrink-bg-busy test_shrink-bg-error test_shrink-bg-load \
		test_shrink-bg-crash test_shrink-bg-cancel-crash test_platform test_format test_crc \
		test_siphash test_uuid test_imap

# The table of nodes of the FUSE driver. It needs no FUSE, so it is tested
# with everything else, on every system.
FNODE_HDRS=	os/fuse/vibefs_fnode.h
FNODE_SRCS=	os/fuse/vibefs_fnode.c

# Tools, one directory each in tools/.
TOOL_PROGS=	$(BUILD)/newfs_vibefs $(BUILD)/vibefsdebug $(BUILD)/vibefsctl $(BUILD)/fsck_vibefs

all: $(TOOL_PROGS) $(TEST_PROGS) $(TEST_HELPERS)

$(BUILD)/newfs_vibefs: tools/newfs/newfs_vibefs.c $(LIB_HDRS) $(LIB_SRCS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tools/newfs/newfs_vibefs.c \
	    $(LIB_SRCS) $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/vibefsdebug: tools/debug/vibefsdebug.c $(LIB_HDRS) $(LIB_SRCS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tools/debug/vibefsdebug.c \
	    $(LIB_SRCS) $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/vibefsctl: tools/ctl/vibefsctl.c $(LIB_HDRS) $(LIB_SRCS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tools/ctl/vibefsctl.c \
	    $(LIB_SRCS) $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/fsck_vibefs: tools/fsck/fsck_vibefs.c $(LIB_HDRS) $(LIB_SRCS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tools/fsck/fsck_vibefs.c \
	    $(LIB_SRCS) $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_platform: tests/test_platform.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_platform.c \
	    $(VFS_LDFLAGS) $(LDFLAGS)
	$(SANMARK) $@

$(BUILD)/test_format: tests/test_format.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_format.c \
	    $(VFS_LDFLAGS) $(LDFLAGS)
	$(SANMARK) $@

$(BUILD)/test_crc: tests/test_crc.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_crc.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_siphash: tests/test_siphash.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_siphash.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_os_user: tests/test_os_user.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_os_user.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_uuid: tests/test_uuid.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_uuid.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_imap: tests/test_imap.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_imap.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_mkfs: tests/test_mkfs.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_mkfs.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_check: tests/test_check.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_check.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_btree: tests/test_btree.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_btree.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_cache: tests/test_cache.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_cache.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_mount: tests/test_mount.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_mount.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_alloc: tests/test_alloc.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_alloc.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_inode: tests/test_inode.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_inode.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_dir: tests/test_dir.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_dir.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_vfs: tests/test_vfs.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_vfs.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_model: tests/test_model.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_model.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_crit: tests/test_crit.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_crit.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_remount: tests/test_remount.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_remount.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_delalloc: tests/test_delalloc.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_delalloc.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_reorder: tests/test_reorder.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_reorder.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

# The fuzzer of disk images (R32); run by hand, not by make test.
$(BUILD)/fuzz_image: tests/fuzz_image.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/fuzz_image.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_journal: tests/test_journal.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_journal.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_atomic: tests/test_atomic.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_atomic.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_fsck: tests/test_fsck.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_fsck.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_shrink: tests/test_shrink.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_shrink.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_subvol_ro: tests/test_subvol_ro.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/test_subvol_ro.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_ctl: tests/test_ctl.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) -DVIBEFS_CTL_MAXDEVS=4 $(CFLAGS) \
	    -o $@ tests/test_ctl.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/ctl_helper: tests/ctl_helper.c $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/ctl_helper.c $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_fnode: tests/test_fnode.c $(FNODE_HDRS) $(FNODE_SRCS) $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) -Ios/fuse $(CFLAGS) -o $@ tests/test_fnode.c \
	    $(FNODE_SRCS) $(LIB_SRCS) $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

# The FUSE driver (Linux, libfuse 3 with its headers and pkg-config). Not
# part of all or test: they must work where there is no FUSE.
FUSE_PROGS=	$(BUILD)/mount_vibefs $(BUILD)/fsx_vibefs \
		$(BUILD)/stress_vibefs
FUSE_HDRS=	os/fuse/vibefs_fuse.h $(FNODE_HDRS)
FUSE_SRCS=	os/fuse/vibefs_fuse.c $(FNODE_SRCS)

$(BUILD)/mount_vibefs: tools/mount/mount_vibefs.c $(FUSE_HDRS) $(FUSE_SRCS) \
    $(LIB_HDRS) $(LIB_SRCS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) -D_GNU_SOURCE -Ios/fuse $(CFLAGS) \
	    `pkg-config --cflags fuse3` \
	    -o $@ tools/mount/mount_vibefs.c $(FUSE_SRCS) $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS) `pkg-config --libs fuse3`
	$(SANMARK) $@

# Programs of the FUSE tests: plain POSIX, no library of the file system.
$(BUILD)/fsx_vibefs: tests/fuse/fsx.c
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/fuse/fsx.c \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/test_fusedrv: tests/test_fusedrv.c $(FUSE_HDRS) $(FUSE_SRCS) $(TEST_DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) -D_GNU_SOURCE -Ios/fuse $(CFLAGS) \
	    `pkg-config --cflags fuse3` \
	    -o $@ tests/test_fusedrv.c $(FUSE_SRCS) $(LIB_SRCS) \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

$(BUILD)/stress_vibefs: tests/fuse/stress.c
	@mkdir -p $(BUILD)
	$(CC) $(VFS_CFLAGS) $(CFLAGS) -o $@ tests/fuse/stress.c \
	    $(VFS_LDFLAGS) $(LDFLAGS) $(LIBS)
	$(SANMARK) $@

fuse: $(FUSE_PROGS)

# One build directory's FUSE tests: the operations called directly (no
# kernel), then the mounted file system (needs newfs_vibefs and vibefsdebug).
fuse-check: $(TOOL_PROGS) $(FUSE_PROGS) $(BUILD)/test_fusedrv
	@./$(BUILD)/test_fusedrv || { echo "FAIL: $(BUILD)/test_fusedrv"; exit 1; }
	@sh tests/test_fuse.sh $(BUILD) || { echo "FAIL: test_fuse.sh $(BUILD)"; exit 1; }

test-fuse:
	$(MAKE) BUILD=build fuse-check
	$(MAKE) BUILD=build-san SAN="$(SANFLAGS)" SANMARK="sh tests/sanmark.sh" \
	    fuse-check

# Build and run the tests of one build directory, one target per test, so
# that -j runs them in parallel. Under -j the output of each test is kept in
# $(BUILD)/NAME.log and printed when it ends, to keep it in one piece.
check: $(CHECKS:=.run)

$(CHECKS:=.run): $(TOOL_PROGS) $(TEST_PROGS) $(TEST_HELPERS)
	@t=$@; t=$${t%.run}; log=$(BUILD)/$${t##*/}.log; \
	case $$t in \
	*.sh) what="$$t $(BUILD)"; set -- sh $$t $(BUILD) ;; \
	test_shrink-*) what="$(BUILD)/test_shrink $${t#test_shrink-}"; \
		set -- ./$(BUILD)/test_shrink $${t#test_shrink-} ;; \
	test_atomic-*) what="$(BUILD)/test_atomic $${t#test_atomic-}"; \
		set -- ./$(BUILD)/test_atomic $${t#test_atomic-} ;; \
	*) what=$(BUILD)/$$t; set -- ./$(BUILD)/$$t ;; \
	esac; \
	case " $$MAKEFLAGS" in \
	*" -j"*|*" -J"*|*jobserver*) \
		rc=0; "$$@" >$$log 2>&1 || rc=1; \
		[ $$rc = 0 ] || echo "FAIL: $$what" >>$$log; \
		cat $$log; exit $$rc ;; \
	*) "$$@" || { echo "FAIL: $$what"; exit 1; } ;; \
	esac

# The rump driver (needs the BSD build of os/netbsd, see os/netbsd/README.md).
test-rump: $(TOOL_PROGS)
	@LD_LIBRARY_PATH=$(LIBVIBEFSDIR) sh tests/netbsd/test_rump_vibefs.sh \
	    $(BUILD) $(RUMP_VIBEFS) || { echo "FAIL: test_rump_vibefs.sh"; exit 1; }
	@d=$(ATFDIR); top=`pwd`; \
	sh tests/netbsd/build_atf_vfs.sh $$d $$top/$(LIBVIBEFSDIR) || \
	    { echo "FAIL: build_atf_vfs.sh"; exit 1; }; \
	LD_LIBRARY_PATH=$$top/$(LIBVIBEFSDIR) VIBEFS_NEWFS=$$top/$(BUILD)/newfs_vibefs \
	    sh tests/netbsd/run_atf_vfs.sh $$d || { echo "FAIL: run_atf_vfs.sh"; exit 1; }

# The kernel module (needs the BSD build of os/netbsd/vibefs_kmod, see
# os/netbsd/README.md, and root: it loads the module).
test-kmod: $(TOOL_PROGS)
	@r=; [ ! -x $(RUMP_VIBEFS) ] || r=$(RUMP_VIBEFS); \
	LD_LIBRARY_PATH=$(LIBVIBEFSDIR) sh tests/netbsd/test_kmod_vibefs.sh \
	    $(BUILD) $(KMOD) $(MOUNT_VIBEFS_NB) $$r || \
	    { echo "FAIL: test_kmod_vibefs.sh"; exit 1; }
	@sh tests/netbsd/check_kmod_stack.sh || \
	    { echo "FAIL: check_kmod_stack.sh"; exit 1; }

test:
	$(MAKE) BUILD=build check
	$(MAKE) BUILD=build-san SAN="$(SANFLAGS)" SANMARK="sh tests/sanmark.sh" \
	    check

# MAKEFLAGS is cleared so that GNU make and BSD make never read each
# other's flags.
test-all:
	@for m in $(MAKES); do \
		for c in $(COMPILERS); do \
			echo "=== $$m, CC=$$c"; \
			MAKEFLAGS= MFLAGS= MAKELEVEL= $$m clean >/dev/null && \
			MAKEFLAGS= MFLAGS= MAKELEVEL= $$m CC=$$c test || exit 1; \
		done; \
	done
	@echo "test-all: ok"

clean:
	rm -rf build build-san

.PHONY: $(CHECKS:=.run) all check test test-all clean fuse fuse-check test-fuse test-rump test-kmod
