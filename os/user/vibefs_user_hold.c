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
 * Claims a disk or an image before it is written (or held by a read-only
 * mount), by what the system knows, not by the names in the mount table:
 * the table shows one device of a file system, not its other disks.
 *
 * NetBSD disks: the block device of a disk can be open once only, and a
 * mount keeps it open (the module for every disk of the file system,
 * rump_vibefs through rump). Holding it says "in use" of a mounted disk
 * and keeps a mount out while it is held. The raw device, which the tools
 * read and write, says nothing by itself. Partitions that overlap the
 * one asked for are looked at too; on a disk with wedges only the raw
 * partition can be open at all.
 *
 * Linux disks: nothing here; the caller opens them with O_EXCL.
 *
 * Image files: flock(2), shared for a read-only mount and exclusive for a
 * writer, and the vnd(4) or loop device that may be on top of the file.
 *
 * A writer of a vnd(4) disk is refused while another unit has the same
 * image: each unit has block devices of its own, so none of the above sees
 * the others.
 */

#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include <sys/types.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__NetBSD__)
#include <dirent.h>
#include <sys/dkio.h>
#include <sys/disk.h>
#include <sys/disklabel.h>
#include <sys/sysctl.h>
#include <dev/vndvar.h>
#endif

#include "vibefs_user.h"

#if defined(__NetBSD__)
/* The driver of a character major: its name and its block major. */
static int
driver_of(devmajor_t cmaj, devmajor_t bmaj, struct kinfo_drivers *out)
{
	static const int mib[2] = { CTL_KERN, KERN_DRIVERS };
	struct kinfo_drivers *kd;
	size_t len = 0, i;
	int error = ENODEV;

	if (sysctl(mib, 2, NULL, &len, NULL, 0) != 0)
		return errno;
	len += 8 * sizeof(*kd);		/* a module may load meanwhile */
	kd = malloc(len);
	if (kd == NULL)
		return ENOMEM;
	if (sysctl(mib, 2, kd, &len, NULL, 0) != 0)
		error = errno;
	else
		for (i = 0; i < len / sizeof(*kd); i++)
			if (cmaj != NODEVMAJOR ? kd[i].d_cmajor == cmaj :
			    kd[i].d_bmajor == bmaj) {
				*out = kd[i];
				error = 0;
				break;
			}
	free(kd);
	return error;
}

/*
 * Opens path if it is the block node of dev: 0 and the descriptor, ENOENT
 * if it is something else, or what open(2) said.
 */
static int
try_block(const char *path, dev_t dev, int *fdp)
{
	struct stat st;

	if (lstat(path, &st) != 0 || !S_ISBLK(st.st_mode) || st.st_rdev != dev)
		return ENOENT;
	*fdp = open(path, O_RDONLY | O_CLOEXEC);
	return *fdp < 0 ? errno : 0;
}

/*
 * Looks for a block node of dev in dir and, depth levels down, in its
 * directories. Links are not followed. A node that cannot be opened for
 * lack of permission does not end the search: another one may.
 */
static int
search_block(const char *dir, int depth, dev_t dev, int *fdp)
{
	char path[PATH_MAX];
	struct dirent *de;
	struct stat st;
	DIR *d;
	int error, result = ENOENT;

	d = opendir(dir);
	if (d == NULL)
		return ENOENT;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0 ||
		    (size_t)snprintf(path, sizeof(path), "%s/%s", dir,
		    de->d_name) >= sizeof(path) || lstat(path, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode) && depth > 0)
			error = search_block(path, depth - 1, dev, fdp);
		else
			error = try_block(path, dev, fdp);
		if (error == ENOENT)
			continue;
		result = error;
		if (error != EACCES && error != EPERM)
			break;
	}
	(void)closedir(d);
	return result;
}

/*
 * Opens the block device dev. devname(3) answers from a data base made at
 * boot, which does not have the nodes made since (an LVM volume, a node of
 * mknod(8)): then /dev is searched. ENODEV if there is no node for it.
 */
static int
open_block(dev_t dev, int *fdp)
{
	char path[PATH_MAX];
	const char *name;
	int error = ENOENT;

	*fdp = -1;
	name = devname(dev, S_IFBLK);
	if (name != NULL) {
		(void)snprintf(path, sizeof(path), "/dev/%s", name);
		error = try_block(path, dev, fdp);
	}
	if (error == ENOENT || error == EACCES || error == EPERM)
		error = search_block("/dev", 2, dev, fdp);
	return error == ENOENT ? ENODEV : error;
}

/*
 * Does the disk have wedges? Then only its raw partition can be opened:
 * the others answer EBUSY whether or not anything uses the disk.
 */
static int
has_wedges(int fd)
{
	struct dkwedge_list wl;

	memset(&wl, 0, sizeof(wl));
	return ioctl(fd, DIOCLWEDGES, &wl) == 0 && wl.dkwl_nwedges != 0;
}

/* Is a partition that shares blocks with this one in use? */
static int
overlap_busy(int fd, const struct kinfo_drivers *kd, dev_t rdev)
{
	struct dkwedge_info dkw;
	struct disklabel dl;
	uint64_t first, end, f, e;
	unsigned own = DISKPART(rdev), p;
	int ofd, error, wedged;

	/*
	 * A wedge has no partitions; while one is open the dk(4) driver
	 * holds the disk under it, so claiming the whole disk fails.
	 */
	if (ioctl(fd, DIOCGWEDGEINFO, &dkw) == 0 ||
	    ioctl(fd, DIOCGDINFO, &dl) != 0 || own >= dl.d_npartitions)
		return 0;
	wedged = has_wedges(fd);
	first = dl.d_partitions[own].p_offset;
	end = first + dl.d_partitions[own].p_size;
	for (p = 0; p < dl.d_npartitions && p < MAXPARTITIONS; p++) {
		f = dl.d_partitions[p].p_offset;
		e = f + dl.d_partitions[p].p_size;
		if (p == own || e == f || f >= end || first >= e ||
		    (wedged && p != RAW_PART))
			continue;
		error = open_block(MAKEDISKDEV(kd->d_bmajor,
		    DISKUNIT(rdev), p), &ofd);
		if (error == EBUSY)
			return EBUSY;
		if (error == 0)
			(void)close(ofd);
	}
	return 0;
}

/* The other unit that made vnd_check say EBUSY, or -1. */
static int vnd_twin = -1;

/*
 * For a writer of the disk bdev: EBUSY if it is a vnd(4) disk, a partition
 * of one or a wedge on one, and another unit has the same file, in use or
 * not. What cannot be looked at is refused.
 */
static int
vnd_check(const struct kinfo_drivers *kd, dev_t bdev)
{
	struct dkwedge_info dkw;
	struct vnd_user vu;
	char path[32];
	uint64_t ino;
	dev_t dev;
	int fd, unit, u, error = 0;

	vnd_twin = -1;
	if (strcmp(kd->d_name, "vnd") == 0)
		unit = (int)DISKUNIT(bdev);
	else if (strcmp(kd->d_name, "dk") == 0) {
		(void)snprintf(path, sizeof(path), "/dev/rdk%u", minor(bdev));
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			return errno;
		if (ioctl(fd, DIOCGWEDGEINFO, &dkw) != 0)
			error = errno;
		(void)close(fd);
		if (error != 0 ||
		    sscanf(dkw.dkw_parent, "vnd%d", &unit) != 1)
			return error;
	} else
		return 0;

	(void)snprintf(path, sizeof(path), "/dev/rvnd%d%c", unit,
	    'a' + RAW_PART);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return errno;
	memset(&vu, 0, sizeof(vu));
	vu.vnu_unit = unit;
	if (ioctl(fd, VNDIOCGET, &vu) != 0)
		error = errno;
	dev = vu.vnu_dev;
	ino = vu.vnu_ino;
	/* The list ends with an error; a unit not configured has inode 0. */
	for (u = 0; error == 0 && ino != 0; u++) {
		memset(&vu, 0, sizeof(vu));
		vu.vnu_unit = u;
		if (ioctl(fd, VNDIOCGET, &vu) != 0)
			break;
		if (u != unit && vu.vnu_ino == ino && vu.vnu_dev == dev) {
			vnd_twin = u;
			error = EBUSY;
		}
	}
	(void)close(fd);
	return error;
}

int
vibefs_user_vnd_check(const char *path)
{
	struct kinfo_drivers kd;
	struct stat st;
	int error;

	if (stat(path, &st) != 0 || !S_ISBLK(st.st_mode))
		return 0;
	error = driver_of(NODEVMAJOR, major(st.st_rdev), &kd);
	return error != 0 ? error : vnd_check(&kd, st.st_rdev);
}

static int
disk_hold(int fd, const struct stat *st, int rdonly, int *guardp)
{
	struct kinfo_drivers kd;
	dev_t bdev;
	int error;

	if (S_ISCHR(st->st_mode)) {
		error = driver_of(major(st->st_rdev), NODEVMAJOR, &kd);
		if (error != 0)
			return error;
		if (kd.d_bmajor == NODEVMAJOR)
			return 0;	/* no block device: not mountable */
		error = open_block(makedev(kd.d_bmajor, minor(st->st_rdev)),
		    guardp);
		if (error != 0)
			return error;
	} else {
		/* The caller's open of the block device is the claim. */
		error = driver_of(NODEVMAJOR, major(st->st_rdev), &kd);
		if (error != 0)
			return error;
	}
	if (rdonly)
		return 0;
	bdev = makedev(kd.d_bmajor, minor(st->st_rdev));
	error = overlap_busy(fd, &kd, bdev);
	return error != 0 ? error : vnd_check(&kd, bdev);
}

/* Is the image the file of a vnd(4) disk that is mounted or held? */
static int
backing_busy(const struct stat *st)
{
	struct vnd_user vu;
	char path[32];
	unsigned u, p;
	int ctl, fd, wedged, error = 0;

	/* Only root can look, and only root can attach and mount. */
	(void)snprintf(path, sizeof(path), "/dev/rvnd0%c", 'a' + RAW_PART);
	ctl = open(path, O_RDONLY | O_CLOEXEC);
	if (ctl < 0)
		return 0;
	for (u = 0; u < 256 && error == 0; u++) {
		memset(&vu, 0, sizeof(vu));
		vu.vnu_unit = (int)u;
		if (ioctl(ctl, VNDIOCGET, &vu) != 0)
			break;
		if (vu.vnu_ino != st->st_ino || vu.vnu_dev != st->st_dev)
			continue;
		(void)snprintf(path, sizeof(path), "/dev/rvnd%u%c", u,
		    'a' + RAW_PART);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		wedged = fd >= 0 && has_wedges(fd);
		if (fd >= 0)
			(void)close(fd);
		for (p = 0; p < MAXPARTITIONS && error == 0; p++) {
			if (wedged && p != RAW_PART)
				continue;
			(void)snprintf(path, sizeof(path), "/dev/vnd%u%c", u,
			    'a' + (int)p);
			fd = open(path, O_RDONLY | O_CLOEXEC);
			if (fd >= 0)
				(void)close(fd);
			else if (errno == EBUSY)
				error = EBUSY;
		}
	}
	(void)close(ctl);
	return error;
}
#elif defined(__linux__)
/* Is the image the file of a loop device that is mounted or held? */
static int
backing_busy(const struct stat *st)
{
	char path[64], file[4096];
	struct stat b;
	unsigned u;
	FILE *f;
	char *nl;
	int fd;

	for (u = 0; u < 256; u++) {
		(void)snprintf(path, sizeof(path),
		    "/sys/block/loop%u/loop/backing_file", u);
		f = fopen(path, "r");
		if (f == NULL)
			continue;
		nl = fgets(file, sizeof(file), f);
		(void)fclose(f);
		if (nl == NULL)
			continue;
		file[strcspn(file, "\n")] = '\0';
		if (stat(file, &b) != 0 || b.st_dev != st->st_dev ||
		    b.st_ino != st->st_ino)
			continue;
		(void)snprintf(path, sizeof(path), "/dev/loop%u", u);
		fd = open(path, O_RDONLY | O_EXCL | O_CLOEXEC);
		if (fd >= 0)
			(void)close(fd);
		else if (errno == EBUSY)
			return EBUSY;
	}
	return 0;
}
#else
static int
backing_busy(const struct stat *st)
{
	(void)st;
	return 0;
}
#endif

int
vibefs_user_hold(int fd, int rdonly, int *guardp)
{
	struct stat st;
	int error;

	*guardp = -1;
	if (fstat(fd, &st) != 0)
		return errno;
	if (S_ISREG(st.st_mode)) {
		if (flock(fd, (rdonly ? LOCK_SH : LOCK_EX) | LOCK_NB) != 0) {
			if (errno == EWOULDBLOCK)
				return EBUSY;
			/* A file system without locks: nothing to ask. */
			if (errno != EOPNOTSUPP)
				return errno;
		}
		return rdonly ? 0 : backing_busy(&st);
	}
#if defined(__NetBSD__)
	error = disk_hold(fd, &st, rdonly, guardp);
#else
	error = 0;
#endif
	if (error != 0 && *guardp >= 0) {
		(void)close(*guardp);
		*guardp = -1;
	}
	return error;
}

const char *
vibefs_user_open_error(int error)
{
#if defined(__NetBSD__)
	static char msg[128];

	if (error == EBUSY && vnd_twin >= 0) {
		(void)snprintf(msg, sizeof(msg), "in use: the same image is "
		    "also attached as vnd%d; unconfigure it (vnconfig -u "
		    "vnd%d)", vnd_twin, vnd_twin);
		vnd_twin = -1;
		return msg;
	}
#endif
	if (error == EBUSY)
		return "in use (mounted, or open by another program)";
#if defined(__NetBSD__)
	if (error == ENODEV)
		return "no block device node under /dev: cannot tell whether "
		    "it is in use";
#endif
	return strerror(error);
}
