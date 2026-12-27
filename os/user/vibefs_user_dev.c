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
 * Block devices in user space: image files, and disks or partitions on
 * Linux and NetBSD, with pread/pwrite.
 *
 * Flush: fsync for files and Linux disks (the kernel sends the cache
 * flush to the disk); on NetBSD disks, fsync and then DIOCCACHESYNC,
 * since the raw device does not flush the disk cache by itself.
 */

#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE		/* fallocate */
#endif
#endif

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/falloc.h>
#include <linux/fs.h>
#include <sys/sysmacros.h>
#elif defined(__NetBSD__)
#include <sys/dkio.h>
#include <sys/disk.h>
#include <sys/disklabel.h>
#include <stdlib.h>
#endif

#include "vibefs_os.h"
#include "vibefs_user.h"

#define DEFAULT_IMAGE_SECTOR	512
#define MAX_SECTOR		65536

struct user_dev {
	struct vibefs_dev ud_dev;	/* first: the core sees this */
	int		ud_fd;
	int		ud_disk;	/* 0 = image file */
	int		ud_guard;	/* vibefs_user_hold, or -1 */
};

static int
user_read(struct vibefs_dev *dev, uint64_t off, void *buf, size_t len)
{
	struct user_dev *ud = dev->dv_priv;
	uint8_t *p = buf;
	ssize_t n;

	while (len > 0) {
		n = pread(ud->ud_fd, p, len, (off_t)off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return errno;
		}
		if (n == 0)
			return EIO;	/* the device is shorter than it said */
		p += n;
		off += (uint64_t)n;
		len -= (size_t)n;
	}
	return 0;
}

static int
user_write(struct vibefs_dev *dev, uint64_t off, const void *buf,
    size_t len)
{
	struct user_dev *ud = dev->dv_priv;
	const uint8_t *p = buf;
	ssize_t n;

	while (len > 0) {
		n = pwrite(ud->ud_fd, p, len, (off_t)off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return errno;
		}
		if (n == 0)
			return EIO;
		p += n;
		off += (uint64_t)n;
		len -= (size_t)n;
	}
	return 0;
}

static int
user_flush(struct vibefs_dev *dev)
{
	struct user_dev *ud = dev->dv_priv;

	if (fsync(ud->ud_fd) != 0)
		return errno;
#if defined(__NetBSD__)
	if (ud->ud_disk) {
		int force = 1;

		if (ioctl(ud->ud_fd, DIOCCACHESYNC, &force) != 0)
			return errno;
	}
#endif
	return 0;
}

static void
user_close(struct vibefs_dev *dev)
{
	struct user_dev *ud = dev->dv_priv;

	if (ud->ud_fd >= 0)
		(void)close(ud->ud_fd);
	if (ud->ud_guard >= 0)
		(void)close(ud->ud_guard);
	free(ud);
}

static int
sector_ok(uint32_t s)
{
	return s >= 512 && s <= MAX_SECTOR && (s & (s - 1)) == 0;
}

/* Size and logical sector of a disk, from the system. */
static int
disk_geometry(int fd, uint64_t *size, uint32_t *sector)
{
#if defined(__linux__)
	uint64_t bytes;
	int ssz;

	if (ioctl(fd, BLKGETSIZE64, &bytes) != 0 ||
	    ioctl(fd, BLKSSZGET, &ssz) != 0)
		return errno;
	*size = bytes;
	*sector = (uint32_t)ssz;
	return 0;
#elif defined(__NetBSD__)
	struct disklabel dl;
	struct stat st;
	off_t bytes;
	u_int ssz;
	unsigned p;

	/*
	 * For a disklabel partition the media size is the one of the whole
	 * disk: the label has its own. A wedge and an LVM volume have no
	 * label, and their media size is their own.
	 */
	if (fstat(fd, &st) != 0)
		return errno;
	p = DISKPART(st.st_rdev);
	if (p != RAW_PART && ioctl(fd, DIOCGDINFO, &dl) == 0 &&
	    p < dl.d_npartitions)
		bytes = (off_t)dl.d_partitions[p].p_size * dl.d_secsize;
	else if (ioctl(fd, DIOCGMEDIASIZE, &bytes) != 0)
		return errno;
	if (ioctl(fd, DIOCGSECTORSIZE, &ssz) != 0)
		return errno;
	*size = (uint64_t)bytes;
	*sector = (uint32_t)ssz;
	return 0;
#else
	(void)fd;
	(void)size;
	(void)sector;
	return ENOTSUP;
#endif
}

static int
is_disk(const struct stat *st)
{
#if defined(__NetBSD__)
	/* NetBSD raw disks are character devices. */
	return S_ISBLK(st->st_mode) || S_ISCHR(st->st_mode);
#else
	return S_ISBLK(st->st_mode);
#endif
}

/*
 * Reads the size again: a LUN that grew shows its new size through the
 * descriptor already open once the system has rescanned it. A device
 * never gets smaller than what the file system was told.
 */
static int
user_refresh(struct vibefs_dev *dev)
{
	struct user_dev *ud = dev->dv_priv;
	struct stat st;
	uint64_t size = 0;
	uint32_t ssz = 0;
	int error;

	if (ud->ud_disk) {
		error = disk_geometry(ud->ud_fd, &size, &ssz);
		if (error != 0)
			return error;
		if (ssz != dev->dv_sector)
			return EINVAL;
	} else {
		if (fstat(ud->ud_fd, &st) != 0)
			return errno;
		size = (uint64_t)st.st_size;
	}
	dev->dv_size = size;
	return 0;
}

static int
user_discard(struct vibefs_dev *dev, uint64_t off, uint64_t len)
{
	struct user_dev *ud = dev->dv_priv;
	int error;

#if defined(__NetBSD__)
	if (fdiscard(ud->ud_fd, (off_t)off, (off_t)len) == 0)
		return 0;
#elif defined(__linux__)
	if (ud->ud_disk) {
		uint64_t range[2] = { off, len };

		if (ioctl(ud->ud_fd, BLKDISCARD, range) == 0)
			return 0;
	} else if (fallocate(ud->ud_fd,
	    FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off,
	    (off_t)len) == 0)
		return 0;
#else
	errno = EOPNOTSUPP;
#endif
	error = errno;
	return error == ENOTTY || error == ENODEV || error == ENOSYS ?
	    EOPNOTSUPP : error;
}

static const struct vibefs_dev_ops user_dev_ops = {

	.d_read = user_read,
	.d_write = user_write,
	.d_flush = user_flush,
	.d_discard = user_discard,
	.d_close = user_close,
	.d_refresh = user_refresh,
	.d_release = vibefs_user_dev_release,
};

void
vibefs_user_dev_release(struct vibefs_dev *dev)
{
	struct user_dev *ud;

	if (dev->dv_ops != &user_dev_ops)
		return;
	ud = dev->dv_priv;
	if (ud->ud_fd >= 0)
		(void)close(ud->ud_fd);
	if (ud->ud_guard >= 0)
		(void)close(ud->ud_guard);
	ud->ud_fd = ud->ud_guard = -1;
}

/*
 * A partition or a volume, not a whole disk. A multipath device is a disk.
 */
static int
is_volume(int fd)
{
	struct stat st;

	if (fstat(fd, &st) != 0)
		return 0;
#if defined(__linux__)
	{
		char path[96], uuid[8];
		FILE *f;
		int part;

		(void)snprintf(path, sizeof(path),
		    "/sys/dev/block/%u:%u/partition", major(st.st_rdev),
		    minor(st.st_rdev));
		if (access(path, F_OK) == 0)
			return 1;
		(void)snprintf(path, sizeof(path),
		    "/sys/dev/block/%u:%u/dm/uuid", major(st.st_rdev),
		    minor(st.st_rdev));
		f = fopen(path, "r");
		if (f == NULL)
			return 0;
		part = fgets(uuid, sizeof(uuid), f) == NULL ||
		    strncmp(uuid, "mpath-", 6) != 0;
		(void)fclose(f);
		return part;
	}
#elif defined(__NetBSD__)
	{
		struct dkwedge_info dkw;
		devmajor_t dm = getdevmajor("dm",
		    S_ISCHR(st.st_mode) ? S_IFCHR : S_IFBLK);

		if (ioctl(fd, DIOCGWEDGEINFO, &dkw) == 0)
			return 1;
		if (dm != NODEVMAJOR && major(st.st_rdev) == dm)
			return 1;
		return DISKPART(st.st_rdev) != RAW_PART;
	}
#else
	return 0;
#endif
}

int
vibefs_user_dev_open(const char *path, int flags, uint32_t sector,
    struct vibefs_dev **devp)
{
	struct user_dev *ud;
	struct stat st;
	uint64_t size = 0;
	uint32_t ssz = 0;
	int fd, oflags, disk, error, held, guard = -1;

	*devp = NULL;
	if (sector != 0 && !sector_ok(sector))
		return EINVAL;
	if (stat(path, &st) != 0)
		return errno;
	if (!S_ISREG(st.st_mode) && !is_disk(&st))
		return EINVAL;
	disk = !S_ISREG(st.st_mode);

	oflags = O_CLOEXEC | ((flags & VIBEFS_USER_RDONLY) ? O_RDONLY : O_RDWR);
	held = !(flags & VIBEFS_USER_NOCLAIM) &&
	    (!(flags & VIBEFS_USER_RDONLY) || (flags & VIBEFS_USER_HOLD));
#if defined(__linux__)
	/* Refuse a disk that is mounted or otherwise in use. */
	if (disk && held)
		oflags |= O_EXCL;
#endif
	fd = open(path, oflags);
	if (fd < 0)
		return errno;
	if (held) {
		error = vibefs_user_hold(fd, (flags & VIBEFS_USER_RDONLY) != 0,
		    &guard);
		if (error != 0) {
			(void)close(fd);
			return error;
		}
	}

	if (disk) {
		error = disk_geometry(fd, &size, &ssz);
		if (error == 0 && (!sector_ok(ssz) ||
		    (sector != 0 && sector != ssz)))
			error = EINVAL;
	} else {
		if (fstat(fd, &st) != 0)
			error = errno;
		else {
			error = 0;
			size = (uint64_t)st.st_size;
			ssz = sector != 0 ? sector : DEFAULT_IMAGE_SECTOR;
		}
	}
	if (error != 0) {
		(void)close(fd);
		if (guard >= 0)
			(void)close(guard);
		return error;
	}

	ud = calloc(1, sizeof(*ud));
	if (ud == NULL) {
		(void)close(fd);
		if (guard >= 0)
			(void)close(guard);
		return ENOMEM;
	}
	ud->ud_fd = fd;
	ud->ud_guard = guard;
	ud->ud_disk = disk;
	ud->ud_dev.dv_ops = &user_dev_ops;
	ud->ud_dev.dv_size = size;
	ud->ud_dev.dv_sector = ssz;
	ud->ud_dev.dv_part = disk && is_volume(fd);
	ud->ud_dev.dv_priv = ud;
	snprintf(ud->ud_dev.dv_name, sizeof(ud->ud_dev.dv_name), "%s", path);
	*devp = &ud->ud_dev;
	return 0;
}

int
vibefs_user_image_create(const char *path, uint64_t size)
{
	int fd, error = 0;

	if (size > (uint64_t)INT64_MAX)
		return EINVAL;
	fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	if (fd < 0)
		return errno;
	if (ftruncate(fd, (off_t)size) != 0) {
		error = errno;
		(void)unlink(path);
	}
	(void)close(fd);
	return error;
}
