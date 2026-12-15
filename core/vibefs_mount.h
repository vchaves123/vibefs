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
 * Mounting and unmounting (phase 1: one node, no journal).
 *
 * A read-write mount marks the labels of every disk dirty (state,
 * generation, mount count and time, this machine) before any metadata
 * is written, then starts the heartbeat if MULTIHOST is on, the
 * metadata cache with its background writer and the allocator (whose
 * free summary is rebuilt after an unclean stop). Unmounting stops
 * them, writes every dirty block, empties the disk caches, and only
 * then marks the labels clean. Labels are written primary on every disk,
 * caches emptied, then backup, so one of the two is always whole.
 *
 * Refused: another format version or any incompat feature (phase 1
 * supports none); read-write with an ro_compat feature; read-write
 * after an unclean stop, unless forced; read-write while the heartbeat
 * of another mount still moves (MULTIHOST, dirty labels), unless
 * forced; a missing disk, unless degraded, which is read-only; a set whose
 * labels say that a recreate (vibefsctl) was interrupted; disks with
 * different freeze marks; read-write with a freeze mark (a snapshot copy:
 * vibefsctl recreate makes it a file system of its own).
 */

#ifndef VIBEFS_MOUNT_H
#define VIBEFS_MOUNT_H

#include <stdint.h>

#include "vibefs_alloc.h"
#include "vibefs_cache.h"
#include "vibefs_format.h"
#include "vibefs_fsread.h"
#include "vibefs_inode.h"
#include "vibefs_os.h"

#define VIBEFS_MNT_RDONLY	0x1
#define VIBEFS_MNT_FORCE	0x2	/* dirty or apparently in use */
#define VIBEFS_MNT_DEGRADED	0x4	/* missing disks; read-only */

#define VIBEFS_HB_INTERVAL_DEF	(5ull * 1000000000u)	/* ns */

struct vibefs_mount_args {
	int		ma_flags;
	uint64_t	ma_cache_bytes;		/* 0: default */
	uint64_t	ma_writeback_ns;	/* 0: default */
	uint64_t	ma_heartbeat_ns;	/* 0: VIBEFS_HB_INTERVAL_DEF */
	/* This machine; NULL: vibefs_os_hostid. */
	const uint8_t	*ma_host_id;		/* 16 bytes */
	const char	*ma_host_name;
	uint32_t	ma_gen_batch;		/* 0: VIBEFS_ALLOC_GEN_BATCH */
};

struct vibefs_mount {
	struct vibefs_fs *mnt_fs;
	struct vibefs_cache *mnt_cache;
	struct vibefs_alloc *mnt_alloc;		/* read-write only */
	struct vibefs_ictx *mnt_ictx;		/* inodes and file data */
	int		mnt_rdonly;
	/*
	 * The first errno of a failure the layer above reported
	 * (vibefs_mount_set_failed); 0 if none. A leaf lock of its own.
	 * Once set the file system is read-only until it is mounted again,
	 * and the grow refuses.
	 */
	vibefs_mutex_t	mnt_fail_lock;
	int		mnt_failed;

	/*
	 * Serializes the grow of this mount (vibefs_ctl.h). The outermost lock
	 * of that operation: taken before mnt_label_lock and every other lock.
	 */
	vibefs_mutex_t	mnt_grow_lock;

	/* Private. */
	vibefs_mutex_t	mnt_label_lock;
	vibefs_uuid_t	mnt_host;
	uint8_t		mnt_hostname[VIBEFS_HOSTNAME_FIELD];
	int		mnt_multihost;
	vibefs_ino_t	mnt_hb_ino;
	vibefs_baddr_t	mnt_hb_addr;
	uint64_t	mnt_hb_interval;
	vibefs_mutex_t	mnt_hb_lock;
	vibefs_cond_t	mnt_hb_cv;
	vibefs_thread_t	mnt_hb_thread;
	int		mnt_hb_running, mnt_hb_stop;
};

void	vibefs_mount_defaults(struct vibefs_mount_args *a);

/*
 * Records that the file system failed at run time (a disk went away: the
 * VFS calls it from vibefs_vfs_fail), keeping the first errno; and asks
 * for it, 0 if none. Safe from any thread; the lock is a leaf.
 */
void	vibefs_mount_set_failed(struct vibefs_mount *m, int error);
int	vibefs_mount_failed(struct vibefs_mount *m);

/*
 * For vibefs_ctl: rewrite the labels of every disk (primary on all, flush,
 * backup on all, flush) from the superblock and the member list in memory,
 * one generation up, with the given state (VIBEFS_SB_*). The label lock
 * must be held around the changes to those and the call; it is held
 * for the whole of a vibefs_mount_labels_write.
 */
void	vibefs_mount_label_lock(struct vibefs_mount *m);
void	vibefs_mount_label_unlock(struct vibefs_mount *m);
int	vibefs_mount_labels_write(struct vibefs_mount *m, uint32_t state);
/*
 * Writes the label of disk d (primary, flush, backup, flush) with the
 * generation vibefs_mount_labels_write will use next, without changing
 * the superblock in memory: a disk the others list but that has no label
 * yet must never exist, so the grow gives a new disk its label first.
 */
int	vibefs_mount_label_disk(struct vibefs_mount *m, uint32_t d);

/*
 * Mounts the file system on the given devices (any order). Errors:
 * those of vibefs_fs_open; EINVAL for another format version; ENOTSUP
 * for an incompat feature; EROFS when only a read-only mount is
 * allowed; EBUSY when another mount looks alive. msg says why.
 */
int	vibefs_mount(struct vibefs_dev *const *devs, unsigned ndevs,
	    const struct vibefs_mount_args *a, struct vibefs_mount **mp,
	    char *msg, size_t msglen);

/*
 * Writes the inodes whose last write to the cache failed, the free summary
 * and every dirty block, and empties the disk caches.
 */
int	vibefs_mount_sync(struct vibefs_mount *m);

/*
 * Unmounts and frees the mount; the devices stay open. Before the labels
 * say clean: everything is written, the blocks freed meanwhile become
 * free and that is written too, and the superblock keeps the next inode
 * generation. If a write fails, the labels stay dirty; the error is
 * returned and the mount is freed anyway.
 */
int	vibefs_unmount(struct vibefs_mount *m);

/*
 * Frees a mount without writing anything, as if the machine had
 * stopped: for tests.
 */
void	vibefs_mount_drop(struct vibefs_mount *m);

#endif /* !VIBEFS_MOUNT_H */
