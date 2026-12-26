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
 * rump_vibefs: mounts a Vibe FS file system in user space (an image file,
 * or a disk the user may open), through rump and puffs, as rump_ffs does:
 *
 *   rump_vibefs [-o options] device [device ...] node
 *
 * The file system code is the one of the kernel, in a rump kernel in the
 * process (librumpfs_vibefs); puffs hands the requests of the host kernel
 * to it (libp2k). Every device of the file system is given: the first
 * the way rump_ffs gives its device, the others as files of the rump
 * kernel too.
 */

#include <sys/types.h>
#include <sys/mount.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <puffs.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <rump/p2k.h>
#include <rump/rump.h>
#include <rump/ukfs.h>

#include "mount_vibefs.h"
#include "vibefs_user.h"

/*
 * Claims, on the host, the devices that rump does not: an image file (rump
 * opens it with no lock) and a raw disk (only its block device says it is
 * in use). A block device rump opens itself, and that holds it; a writer
 * only checks here that no other vnd(4) unit has its image. The
 * descriptors stay open, in the daemon too, until the process ends.
 *
 * The first image file of a read-write mount is different: libukfs takes a
 * record lock on it, which ours would refuse. That lock holds it; here it
 * is only checked and given back.
 */
static void
claim(const char *path, int rdonly, int first)
{
	struct stat st;
	int fd, guard, error;

	if (stat(path, &st) != 0)
		return;		/* the mount says what is wrong */
	if (S_ISBLK(st.st_mode)) {
		error = rdonly ? 0 : vibefs_user_vnd_check(path);
		if (error != 0)
			errx(1, "%s: %s", path, vibefs_user_open_error(error));
		return;
	}
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	error = vibefs_user_hold(fd, rdonly, &guard);
	if (error != 0)
		errx(1, "%s: %s", path, error == EBUSY ?
		    "in use (mounted, or open by another program)" :
		    strerror(error));
	if (first && !rdonly && S_ISREG(st.st_mode))
		(void)close(fd);
}

int
main(int argc, char *argv[])
{
	struct vibefs_args args;
	char canon_dev[UKFS_DEVICE_MAXPATHLEN], canon_dir[MAXPATHLEN];
	struct ukfs_part *part;
	struct p2k_mount *p2m;
	unsigned i;
	int mntflags;
	int rv;

	setprogname(argv[0]);
	puffs_unmountonsignal(SIGINT, true);
	puffs_unmountonsignal(SIGTERM, true);

	UKFS_DEVICE_ARGVPROBE(&part);
	mount_vibefs_parseargs(argc, argv, &args, &mntflags, canon_dev,
	    canon_dir);

	for (i = 0; i < args.va_ndevs; i++)
		claim(args.va_devs[i], (mntflags & MNT_RDONLY) != 0, i == 0);

	/*
	 * The first device is registered by the mount itself; the rump
	 * kernel must know the others before it mounts. p2k forks to the
	 * background inside p2k_init and starts the rump kernel there (a
	 * rump kernel does not survive a fork), so the devices are
	 * registered after it.
	 */
	p2m = p2k_init(0);
	if (p2m == NULL)
		err(1, "p2k_init");
	for (i = 1; i < args.va_ndevs; i++) {
		rv = rump_pub_etfs_register(args.va_devs[i], args.va_devs[i],
		    RUMP_ETFS_BLK);
		if (rv != 0)
			errx(1, "%s: %s", args.va_devs[i], strerror(rv));
	}
	rv = p2k_setup_diskfs(p2m, MOUNT_VIBEFS, canon_dev, part, canon_dir,
	    mntflags, &args, sizeof(args));
	ukfs_part_release(part);
	if (rv == -1)
		err(1, "mount");
	if (p2k_mainloop(p2m) == -1)
		err(1, "mainloop");

	return 0;
}
