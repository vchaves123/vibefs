/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Vicente Melo
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * Vibe FS in the file system tests of NetBSD (tests/fs/common): the
 * fstest_* routines the framework calls to make an image, mount it in a
 * rump kernel, unmount it and delete it. This file goes next to
 * fstest_tmpfs.c and fstest_ffs.c of the tests of the system, with
 * the lines of h_fsmacros.h that tests/netbsd/build_atf_vfs.sh adds.
 *
 * The image is made with newfs_vibefs (the program that has the same
 * format as the core, found by the VIBEFS_NEWFS variable, or in the PATH)
 * and given to the rump kernel as a block device, as the FFS test does.
 */

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <atf-c.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <rump/rump.h>
#include <rump/rump_syscallshotgun.h>
#include <rump/rump_syscalls.h>

#include "vibefs_args.h"
#include "h_fsmacros.h"

/*
 * Every file system has a journal, of at least 4 MiB, more than most of the
 * images the tests ask for. The image gets it on top of the size asked, so
 * that the room for data stays what a test expects (t_full fills it).
 */
#define VIBEFS_FSTEST_JOURNAL	(4 * 1024 * 1024)

struct vibefstestargs {
	struct vibefs_args	ta_uargs;
	const char		*ta_devs[1];
	char			ta_devpath[MAXPATHLEN];
	char			ta_imgpath[MAXPATHLEN];
};

int
vibefs_fstest_newfs(const atf_tc_t *tc, void **buf, const char *image,
    off_t size, void *fspriv)
{
	char cmd[2 * MAXPATHLEN];
	const char *newfs = getenv("VIBEFS_NEWFS");
	static unsigned int num = 0;
	struct vibefstestargs *args;
	struct sigaction act, oact;
	int res;

	if (newfs == NULL)
		newfs = "newfs_vibefs";
	snprintf(cmd, sizeof(cmd), "%s -n fstest -M -j %d -c %" PRId64
	    " %s >/dev/null", newfs, VIBEFS_FSTEST_JOURNAL,
	    (int64_t)size + VIBEFS_FSTEST_JOURNAL, image);
	memset(&act, 0, sizeof(act));
	act.sa_handler = SIG_DFL;
	sigaction(SIGCHLD, &act, &oact);
	res = system(cmd);
	sigaction(SIGCHLD, &oact, NULL);
	if (res != 0)
		return res;

	res = rump_init();
	if (res != 0)
		return res;

	args = calloc(1, sizeof(*args));
	if (args == NULL)
		return -1;

	snprintf(args->ta_devpath, MAXPATHLEN, "/dev/device%u.vibefs", num);
	snprintf(args->ta_imgpath, MAXPATHLEN, "%s", image);
	args->ta_devs[0] = args->ta_devpath;
	args->ta_uargs.va_version = VIBEFS_ARGS_VERSION;
	args->ta_uargs.va_devs = args->ta_devs;
	args->ta_uargs.va_ndevs = 1;

	res = rump_pub_etfs_register(args->ta_devpath, image, RUMP_ETFS_BLK);
	if (res != 0) {
		free(args);
		return res;
	}

	*buf = args;
	num++;
	return 0;
}

int
vibefs_fstest_delfs(const atf_tc_t *tc, void *buf)
{
	struct vibefstestargs *args = buf;
	int res;

	res = rump_pub_etfs_remove(args->ta_devpath);
	if (res != 0) {
		errno = res;
		return -1;
	}
	res = unlink(args->ta_imgpath);
	if (res != 0)
		return res;
	free(args);
	return 0;
}

int
vibefs_fstest_mount(const atf_tc_t *tc, void *buf, const char *path, int flags)
{
	struct vibefstestargs *args = buf;
	int res;

	res = rump_sys_mkdir(path, 0777);
	if (res == -1)
		return res;
	res = rump_sys_mount(MOUNT_VIBEFS, path, flags, &args->ta_uargs,
	    sizeof(args->ta_uargs));
	return res;
}

int
vibefs_fstest_unmount(const atf_tc_t *tc, const char *path, int flags)
{
	int res;

	res = rump_sys_unmount(path, flags);
	if (res == -1)
		return res;
	res = rump_sys_rmdir(path);
	return res;
}
