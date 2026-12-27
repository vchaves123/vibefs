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
 * Mounting and unmounting (one node).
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
 * Refused: another format version or any incompat feature other than the
 * journal (LOG); a file system without a journal; read-write with a damaged
 * journal (read-only then is let in when the labels say clean, or with force);
 * read-write with an ro_compat feature; read-write while the heartbeat
 * of another mount still moves (MULTIHOST, dirty labels), unless
 * forced; a missing disk, unless degraded, which is read-only; a set whose
 * labels say that a recreate (vibefsctl) was interrupted; disks with
 * different freeze marks; read-write with a freeze mark (a snapshot copy:
 * vibefsctl recreate makes it a file system of its own).
 *
 * Remounting. A mounted file system can change between read-write and
 * read-only (vibefs_mount_remount), the NetBSD "mount -u". To read-only
 * does what the unmount does short of freeing: everything is written, the
 * blocks freed meanwhile become free, the labels say clean, and the
 * background writers stop; the allocator is given up. To read-write does
 * what a read-write mount does after reading the labels: it reads them
 * again (they must be as they were when the mount read them), makes the
 * same checks, marks them dirty and starts the allocator, the writer and
 * the heartbeat. The nodes in memory survive both. A file system that
 * failed at run time (vibefs_mount_set_failed) or was mounted degraded
 * never becomes read-write again without a new mount, and neither does one
 * mounted with a damaged journal.
 */

#ifndef VIBEFS_MOUNT_H
#define VIBEFS_MOUNT_H

#include <stdint.h>

#include "vibefs_alloc.h"
#include "vibefs_cache.h"
#include "vibefs_format.h"
#include "vibefs_fsread.h"
#include "vibefs_inode.h"
#include "vibefs_journal.h"
#include "vibefs_os.h"
#include "vibefs_rmjob.h"

/*
 * The features this version can write. An ro_compat feature that is not
 * here (SUBVOL, whose implementation was removed, among them) can only be
 * mounted read-only, and nothing may write to the disks.
 */
#define VIBEFS_INCOMPAT_SUPPORTED	VIBEFS_INCOMPAT_LOG
#define VIBEFS_RO_COMPAT_SUPPORTED	0ull

/*
 * 0 if this version can write the file system of sb; EROFS for an
 * ro_compat feature, ENOTSUP for an incompat one, and msg says which.
 * For the tools that write without mounting.
 */
int	vibefs_sb_writable(const struct vibefs_sb *sb, char *msg,
	    size_t msglen);

#define VIBEFS_MNT_RDONLY	0x1
#define VIBEFS_MNT_FORCE	0x2	/* dirty or apparently in use */
#define VIBEFS_MNT_DEGRADED	0x4	/* missing disks; read-only */
#define VIBEFS_MNT_THAW		0x10	/* take off a freeze mark left behind */
#define VIBEFS_MNT_RECOUNT	0x8	/* rebuild the free summary (fsck_vibefs) */
/* With FORCE: refused all the same if a heartbeat moves (grow -U). */
#define VIBEFS_MNT_ALIVE	0x20

/* Defaults of the floor and the ceiling of the metadata cache. */
#define VIBEFS_CACHE_MIN_DEF	(64ull << 20)
#define VIBEFS_CACHE_MAX_PCT	10

#define VIBEFS_HB_INTERVAL_DEF	(5ull * 1000000000u)	/* ns */

struct vibefs_mount_args {
	int		ma_flags;
	/*
	 * The metadata cache: a fixed size in ma_cache_bytes, or, with it
	 * zero, a floor and a ceiling, each in bytes or, if the percentage
	 * is not zero, as a share of the RAM. All zero: the defaults.
	 */
	uint64_t	ma_cache_bytes;
	uint64_t	ma_cache_min, ma_cache_max;
	uint8_t		ma_cache_min_pct, ma_cache_max_pct;
	uint64_t	ma_writeback_ns;	/* 0: default */
	uint64_t	ma_heartbeat_ns;	/* 0: VIBEFS_HB_INTERVAL_DEF */
	/* This machine; NULL: vibefs_os_hostid. */
	const uint8_t	*ma_host_id;		/* 16 bytes */
	const char	*ma_host_name;
	uint32_t	ma_gen_batch;		/* 0: VIBEFS_ALLOC_GEN_BATCH */
	int		ma_no_reserve;		/* tests: no reserve of blocks for removals */
	int		ma_discard;		/* TRIM the blocks that are freed */
};

struct vibefs_mount {
	struct vibefs_fs *mnt_fs;
	struct vibefs_cache *mnt_cache;
	struct vibefs_alloc *mnt_alloc;		/* read-write only */
	struct vibefs_ictx *mnt_ictx;		/* inodes and file data */
	int		mnt_rdonly;	/* written under mnt_fail_lock only */
	/*
	 * The first errno of a failure the layer above reported
	 * (vibefs_mount_set_failed); 0 if none. A leaf lock of its own.
	 * Once set the file system is read-only until it is mounted again,
	 * and the grow refuses.
	 */
	vibefs_mutex_t	mnt_fail_lock;
	int		mnt_failed;

	/*
	 * Serializes grow, freeze, remount and the start of a removal. The
	 * outermost lock of those: taken before mnt_label_lock and every other
	 * lock. A removal holds it only to set its flag (mnt_rm).
	 */
	vibefs_mutex_t	mnt_grow_lock;
	/* The removal of a disk, in the background or not (vibefs_ctl.c). */
	struct vibefs_rmjob mnt_rm;

	/* Read-only for good: missing disks. Set at mount, never changes. */
	int		mnt_degraded;
	uint32_t	mnt_gen_batch;	/* ma_gen_batch of the mount */
	int		mnt_no_reserve;	/* ma_no_reserve of the mount */
	int		mnt_discard;	/* ma_discard of the mount */
	/* Freeze for a snapshot (mnt_xf_lock). */
	vibefs_mutex_t	mnt_xf_lock;
	vibefs_cond_t	mnt_xf_cv;
	vibefs_thread_t	mnt_xf_thread;
	uint64_t	mnt_xf_timeout;	/* ns */
	int		mnt_xfrozen, mnt_xf_release, mnt_xf_joinable;
	int		mnt_xf_error;
	unsigned	mnt_xf_seq;	/* one more at each freeze */
	unsigned	mnt_xf_done;	/* the last one that is over */
	int		mnt_nofreeze;	/* mnt_grow_lock */
	/* File data written behind: vibefs_mount_set_data_hooks. */
	int		(*mnt_data_flush)(void *);
	void		(*mnt_data_stop)(void *);
	void		(*mnt_data_resume)(void *);
	void		*mnt_data_arg;
	void		(*mnt_thawed)(void *);
	void		*mnt_thawed_arg;
	uint64_t	mnt_xf_gen;	/* sb_inode_gen before it */
	int		mnt_labels_all;	/* mnt_label_lock; see labels_write */
	void		(*mnt_wait_hook)(void *, int);
	void		*mnt_wait_arg;

	/*
	 * The journal (NULL only in a read-only mount of a file system whose
	 * journal is damaged), and the gate that holds the operations still
	 * while a transaction is taken (mnt_txn_lock is a leaf). An operation
	 * that changes metadata is between txn_enter and txn_leave.
	 */
	struct vibefs_journal *mnt_journal;
	vibefs_mutex_t	mnt_txn_lock;
	vibefs_cond_t	mnt_txn_cv;
	unsigned	mnt_txn_ops;
	uint64_t	mnt_txn_inside;	/* blocks that the ops may dirty */
	/* At the door (txn_enter), in order of arrival, and the last number. */
	struct vibefs_txn_wait *mnt_txn_queue;
	uint64_t	mnt_txn_seq;
	/*
	 * Held by each step of a TRIM, which is not an operation of the VFS
	 * layer, and by the remount to read-only. Before the gate.
	 */
	vibefs_mutex_t	mnt_trim_lock;
	int		mnt_txn_quiescing;
	int		mnt_frozen;	/* operations held: vibefs_mount_freeze */
	uint32_t	mnt_replayed;	/* blocks the journal replay wrote */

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
 * Operations that change metadata run between these (the VFS gate does
 * it): a commit of the journal waits for them to leave and holds new ones
 * back for the instant it takes the dirty blocks. Before entering, if the
 * cache has so much uncommitted that it should commit, the caller's enter
 * does it. A thread between enter and leave must not sync, nor enter again.
 *
 * What is done between enter and leave is in one transaction, always: a
 * transaction is never split. For that, enter_n is told how many blocks of
 * metadata the operation makes dirty at most, and waits (committing, if
 * that is what it takes) until they fit in the journal together with what
 * is dirty, what the commit will dirty for the blocks freed, and what those
 * already inside asked for. Those that wait enter in order of arrival, or a
 * big one would never see room. leave_n takes the same number; enter and leave
 * are for VIBEFS_TXN_FULL. An operation without such a limit is made in
 * steps, each one between enter and leave (vibefs_inode.h, vibefs_step). If
 * more is dirty than was asked for, and it does not fit, the file system
 * fails with nothing of that transaction written (vibefs_cache_sync).
 */
/* An inode or two: times, reading. */
#define VIBEFS_TXN_READ		8u
/* A name made or removed, with the last reference to a file (PUT_BUDGET). */
#define VIBEFS_TXN_SMALL	110u
/* A rename, or a step of an operation without a limit (STEP_BUDGET). */
#define VIBEFS_TXN_FULL		240u
/* All of a transaction: nobody else inside. */
#define VIBEFS_TXN_ALL		(1u << 20)

void	vibefs_mount_freeze(struct vibefs_mount *m);
void	vibefs_mount_thaw(struct vibefs_mount *m);
void	vibefs_mount_txn_enter(struct vibefs_mount *m);
void	vibefs_mount_txn_leave(struct vibefs_mount *m);
void	vibefs_mount_txn_enter_n(struct vibefs_mount *m, unsigned n);
void	vibefs_mount_txn_leave_n(struct vibefs_mount *m, unsigned n);
/*
 * The wait between two tries of a commit that fails when there is no room
 * without it; after ten the file system fails. A variable for the tests.
 */
extern uint64_t vibefs_mount_room_pause;
/*
 * The transaction of whoever froze the file system (relocation): it does
 * not wait for the thaw, only for a commit under way to take its blocks and
 * for room, as enter_n. Left with leave_n.
 */
void	vibefs_mount_frozen_txn_enter(struct vibefs_mount *m, unsigned n);
/*
 * After a thaw by who is about to freeze again: returns when the operations
 * that are waiting now are in, and they had ns to start others.
 */
void	vibefs_mount_let_in(struct vibefs_mount *m, uint64_t ns);

/*
 * Records that the file system failed at run time (a disk went away: the
 * VFS calls it from vibefs_vfs_fail), keeping the first errno; and asks
 * for it, 0 if none. Safe from any thread; the lock is a leaf.
 */
void	vibefs_mount_set_failed(struct vibefs_mount *m, int error);
int	vibefs_mount_failed(struct vibefs_mount *m);
/*
 * Is the mount read-only now (made so, or by a remount)? Safe from any
 * thread: the flag changes only in a remount, under mnt_fail_lock, which
 * is what this takes (a leaf).
 */
int	vibefs_mount_rdonly(struct vibefs_mount *m);

/*
 * For vibefs_ctl: rewrite the labels of every disk (one copy on all, flush,
 * the other on all, flush) from the superblock and the member list in memory,
 * one generation up, with the given state (VIBEFS_SB_*). The label lock
 * must be held around the changes to those and the call; it is held
 * for the whole of a vibefs_mount_labels_write.
 */
int	vibefs_fs_in_use(struct vibefs_fs *fs, int *busy, char *msg,
	    size_t msglen);
void	vibefs_mount_label_lock(struct vibefs_mount *m);
void	vibefs_mount_label_unlock(struct vibefs_mount *m);
int	vibefs_mount_labels_write(struct vibefs_mount *m, uint32_t state);
/*
 * Writes the label of disk d (primary, flush, backup, flush) with the
 * generation vibefs_mount_labels_write will use next, without changing
 * the superblock in memory: a disk the others list but that has no label
 * yet must never exist, so the grow gives a new disk its label first.
 */
int	vibefs_mount_label_resize(struct vibefs_mount *m, uint32_t d,
	    uint64_t blocks);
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
 * Changes the mode of a mounted file system: rdonly != 0 makes it
 * read-only, 0 read-write. flags: VIBEFS_MNT_FORCE (as for the mount: a
 * file system that was not unmounted cleanly, apparently in use, or with
 * critical blocks bad in both copies). Already in the mode asked for: 0
 * and nothing done. msg says why on a refusal.
 *
 * Nothing of the layers above (inodes, directories, files, the sync)
 * may run on the mount meanwhile: vibefs_vfs_remount sees to it. The
 * nodes in memory are kept.
 *
 * To read-only: EIO if something could not be written (the mount stays
 * read-write, with the labels dirty as they were, and the writer
 * running; if the labels cannot even be put back dirty, the mount is
 * failed). To read-write: EROFS for a file system that failed at run time, was
 * mounted degraded, has an ro_compat feature, is a snapshot copy (frozen
 * mark) or was not left clean (without FORCE); EBUSY if another mount
 * looks alive (MULTIHOST) or the labels are not what the mount read (the
 * disks were changed under it: unmount and mount again); the errors of
 * vibefs_mount otherwise. On any error the mount is as it was.
 *
 * Locks, from the outermost: mnt_grow_lock (the grow cannot run meanwhile),
 * mnt_label_lock around each write of the labels, mnt_fail_lock for a
 * moment to change mnt_rdonly; the rest as in an unmount or a mount.
 */
int	vibefs_mount_remount(struct vibefs_mount *m, int rdonly, int flags,
	    char *msg, size_t msglen);

/*
 * Writes the inodes whose last write to the cache failed, the free summary
 * and every dirty block, and empties the disk caches.
 */
int	vibefs_mount_sync(struct vibefs_mount *m);

/*
 * TRIM of all the free space of a mounted file system, after a sync;
 * *bytesp is how much. EROFS on a read-only or failed mount, EOPNOTSUPP
 * with a disk that has no TRIM.
 */
/*
 * Freeze for a snapshot taken by the storage: everything goes to the disks,
 * the operations are held and the labels get a freeze mark.  After seconds
 * (0: VIBEFS_FREEZE_DEF) it thaws on its own.  EBUSY if frozen already,
 * EROFS on a read-only mount.  Thaw: EINVAL if it is not frozen.  While
 * frozen, grow, remove, remount and trim answer EBUSY.
 */
#define VIBEFS_FREEZE_DEF	60u
#define VIBEFS_FREEZE_MAX	600u
int	vibefs_mount_ext_freeze(struct vibefs_mount *m, const char *text,
	    unsigned seconds, char *msg, size_t msglen);
int	vibefs_mount_ext_thaw(struct vibefs_mount *m);
int	vibefs_mount_frozen(struct vibefs_mount *m);
/* Thaws, and no freeze starts any more: the mount is about to end. */
void	vibefs_mount_end_freezes(struct vibefs_mount *m);
/* fn(arg) is called after each thaw, before vibefs_mount_ext_thaw returns. */
void	vibefs_mount_set_thawed_hook(struct vibefs_mount *m,
	    void (*fn)(void *), void *arg);
/*
 * fn(arg, 1) is called by a thread about to wait for a thaw, fn(arg, -1)
 * after it: a server with a fixed set of threads makes another meanwhile.
 * Set before the first operation.
 */
/*
 * For an OS layer that writes file data behind the calls (vibefs_vfs_map and
 * vibefs_vfs_conclude). flush writes what is dirty and waits for it; stop
 * holds back every write of data and waits for the ones under way, their
 * conclude too; resume lets them go. A freeze flushes and stops; a region
 * copy stops. They are called with no transaction open. Set after mounting.
 */
void	vibefs_mount_set_data_hooks(struct vibefs_mount *m,
	    int (*flush)(void *), void (*stop)(void *), void (*resume)(void *),
	    void *arg);
void	vibefs_mount_data_stop(struct vibefs_mount *m);
void	vibefs_mount_data_resume(struct vibefs_mount *m);

void	vibefs_mount_set_wait_hook(struct vibefs_mount *m,
	    void (*fn)(void *, int), void *arg);
/* Returns when the file system is not frozen. */
void	vibefs_mount_thaw_wait(struct vibefs_mount *m);

/* The discard option of a mount that is there (mount -u). */
void	vibefs_mount_set_discard(struct vibefs_mount *m, int on);
int	vibefs_mount_trim(struct vibefs_mount *m, uint64_t *bytesp);

/*
 * The metadata cache of a mounted file system. spec: "" to change
 * nothing, or a new ceiling, "N" in MiB or "N%" of the RAM. out: "bufs
 * cached dirty min max hits misses evictions", sizes in blocks. EINVAL:
 * not a ceiling.
 */
int	vibefs_mount_cache(struct vibefs_mount *m, const char *spec, char *out,
	    size_t len);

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
