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
 * Opening a file system: finding the partition and the labels of each
 * disk, putting the disks in order, loading the region map, and reading
 * blocks and inodes by their logical numbers. No cache: every read and
 * write goes to the device. Used by the tools; the base of mounting
 * (vibefs_mount.h), which adds the cache.
 */

#ifndef VIBEFS_FSREAD_H
#define VIBEFS_FSREAD_H

#include <stddef.h>
#include <stdint.h>

#include "vibefs_btree.h"
#include "vibefs_mirror.h"
#include "vibefs_crit.h"
#include "vibefs_imap.h"
#include "vibefs_format.h"
#include "vibefs_os.h"

/* One disk: where its partition is and what its labels say. */
struct vibefs_fs_disk {
	struct vibefs_dev *fd_dev;	/* NULL: missing */
	int		fd_gpt;		/* partition found through a GPT */
	uint64_t	fd_part_off;	/* bytes */
	uint64_t	fd_part_blocks;
	int		fd_lerr[2];	/* errno reading primary, backup */
	int		fd_lchk[2];	/* VIBEFS_CHK_* of primary, backup */
	/*
	 * Their generations. 0: not valid, or not known to be on the disk
	 * (vibefs_fs_label_put).
	 */
	uint64_t	fd_lgen[2];
	uint64_t	fd_lput;	/* generation written and not flushed */
	int		fd_label;	/* label in use: 0 primary, 1 backup */
	struct vibefs_sb fd_sb;		/* the label in use */
};

/*
 * Finds the partition of a device (its Vibe FS GPT partition, or the
 * whole device if it has none) and reads both labels. Returns 0 if one
 * of them is valid, ENOENT if neither is, or an I/O errno. members, if
 * not NULL, receives the member list of the label in use
 * (VIBEFS_MEMBERS_MAX entries).
 */
int	vibefs_fs_probe_dev(struct vibefs_dev *dev, struct vibefs_fs_disk *fd,
	    struct vibefs_member *members, uint32_t *nmembers);

/*
 * Writes one of the two copies of the label of a disk: the one that is bad or
 * the older one, so that a write cut by a crash never takes the last good
 * one. After the cache of the disk was emptied vibefs_fs_label_flushed is
 * called, and the next put is of the other copy; without it, of the same.
 */
int	vibefs_fs_label_put(struct vibefs_fs_disk *fd,
	    const struct vibefs_sb *sb, const struct vibefs_member *members,
	    uint32_t nmembers);
void	vibefs_fs_label_flushed(struct vibefs_fs_disk *fd);

struct vibefs_fs {
	/*
	 * Guards what the grow of a mounted file system replaces: fs_ndisks,
	 * fs_disks, fs_members, fs_nregions and fs_rmap (and the sizes the
	 * region map gives). Readers that run while the file system is mounted
	 * (everything in vibefs_fsread.c, vibefs_fs_region_info, the callers of
	 * vibefs_fs_nregions) hold it shared while they look at those fields;
	 * vibefs_fs_topo_install holds it exclusive for a few assignments. It
	 * is a leaf: nothing is called with it held, and it can be taken with
	 * any other lock held. The devices themselves are never removed in
	 * this phase, so a device pointer read under it stays good.
	 */
	vibefs_rwlock_t	fs_topo;
	int		fs_fenced;	/* under fs_topo; vibefs_fs_fence */
	struct vibefs_mirror fs_mirror;	/* every transfer goes by it */
	struct vibefs_sb fs_sb;			/* newest label */
	vibefs_uuid_t	fs_meta;
	uint32_t	fs_seed;
	uint32_t	fs_ndisks;
	uint32_t	fs_missing;		/* disks absent (degraded) */
	struct vibefs_fs_disk *fs_disks;	/* by disk index */
	struct vibefs_member *fs_members;	/* fs_ndisks entries */
	uint32_t	fs_full;		/* blocks of a full region */
	uint32_t	fs_dpb;			/* blocks of a data block */
	uint32_t	fs_r0_dev;
	uint64_t	fs_r0_pos;
	uint32_t	fs_nregions;
	struct vibefs_rmap_entry *fs_rmap;	/* fs_nregions entries */
	/* The highest sequence of a slot of the region maps. */
	uint32_t	fs_map_seq;
	struct vibefs_crit fs_crit;		/* second copy of region 0 (R31) */
	/*
	 * The inode map, and where the two copies of each of its blocks
	 * are. fs_imap_lock guards both; it is a leaf, held only while an
	 * address is looked up or an entry is changed. Changes to the map
	 * are serialized by the allocator.
	 */
	vibefs_rwlock_t	fs_imap_lock;
	struct vibefs_imap fs_imap;
	struct vibefs_imap_loc *fs_imap_loc;	/* fs_imap_cap entries */
	uint32_t	fs_imap_cap;		/* entries of fs_imap_loc */
	uint32_t	fs_imap_max;		/* blocks the index can name */
	uint32_t	fs_imap_nroot;		/* entries of the index file */
	int		fs_imap_trunc;		/* a node of the index is bad */
	uint32_t	fs_imap_lost;		/* map blocks bad in both copies */
	/* Tests only: replaces the SipHash of directory names (NULL: SipHash). */
	uint64_t	(*fs_dirhash_test)(const uint8_t *name, size_t len);
	/* Tests only: the highest collision sequence of an entry (0: 65535). */
	uint32_t	fs_dirseq_max_test;
};

/* One block of the inode map. */
struct vibefs_imap_loc {
	vibefs_baddr_t	il_a, il_b;		/* its two copies */
	uint64_t	il_version;		/* 0 = both copies bad */
};

/*
 * Room for n entries in fs_imap_loc; fs_imap_lock held for writing. 0 or
 * ENOMEM.
 */
int	vibefs_fs_imap_reserve(struct vibefs_fs *fs, uint32_t n);

/*
 * Checks a copy of a node of the map index read at self: VIBEFS_CHK_OK or
 * what is wrong.
 */
int	vibefs_fs_imap_node_check(struct vibefs_fs *fs,
	    const struct vibefs_sysfile_block *sf, vibefs_baddr_t self,
	    unsigned level);

/*
 * The good copy, with the higher version, of the node at at[0] and at[1],
 * using two blocks of work space. 0 and *out, EBADMSG if both are bad, or
 * the error of the read.
 */
int	vibefs_fs_imap_node(struct vibefs_fs *fs, const vibefs_baddr_t at[2],
	    unsigned level, struct vibefs_sysfile_block *work,
	    struct vibefs_sysfile_block **out);

/*
 * The block of inode ino. ENOENT: no inode has that number; EIO: the
 * block of the map that would say is bad in both copies.
 */
int	vibefs_fs_ino_addr(struct vibefs_fs *fs, vibefs_ino_t ino,
	    vibefs_baddr_t *addr);
/*
 * (Re)reads the inode map: vibefs_fs_open does, and the mount again after
 * the journal is replayed. A map block with both copies bad only raises
 * fs_imap_lost; EBADMSG is for a damaged index.
 */
int	vibefs_fs_imap_load(struct vibefs_fs *fs, char *msg, size_t msglen);

/*
 * Opens the file system on the given devices
, in any order. Returns 0;
 * ENOENT if a device has no valid label; EINVAL if the devices are not
 * one file system (another fs_uuid, a device twice, an unknown disk);
 * ENXIO if a disk is missing; EBADMSG if a structure needed to open is
 * damaged (geometry, region map); or an I/O errno. msg says which.
 */
int	vibefs_fs_open(struct vibefs_dev *const *devs, unsigned ndevs,
	    struct vibefs_fs **fsp, char *msg, size_t msglen);
/*
 * The same with flags. VIBEFS_FS_DEGRADED: missing disks are accepted,
 * except the one with region 0 (fs_missing counts them, msg names
 * them); their blocks read as ENXIO.
 */
#define VIBEFS_FS_DEGRADED	0x1
int	vibefs_fs_open_flags(struct vibefs_dev *const *devs, unsigned ndevs,
	    int flags, struct vibefs_fs **fsp, char *msg, size_t msglen);
void	vibefs_fs_close(struct vibefs_fs *fs);	/* devices stay open */

/*
 * Reads or writes the 4 KiB block at a logical address. EINVAL: no such
 * region or block; ENXIO: its disk is missing. Writes go straight to
 * the device; vibefs_fs_flush empties the write caches of all disks.
 *
 * A critical block of region 0 (vibefs_crit.h) is read from both of its
 * copies, the better one returned, and written to both, in order, and
 * the write is on stable storage when it returns. The "_plain" forms
 * touch only the original, for vibefs_crit itself.
 */
int	vibefs_fs_read(struct vibefs_fs *fs, vibefs_baddr_t addr, void *buf);
int	vibefs_fs_write(struct vibefs_fs *fs, vibefs_baddr_t addr,
	    const void *buf);
/*
 * The same for n blocks from addr, in one transfer when they are in one
 * region other than region 0 (one request to the device), else block by
 * block. For data runs.
 */
int	vibefs_fs_read_run(struct vibefs_fs *fs, vibefs_baddr_t addr, uint32_t n,
	    void *buf);
int	vibefs_fs_write_run(struct vibefs_fs *fs, vibefs_baddr_t addr,
	    uint32_t n, const void *buf);
/*
 * A run of file data written without waiting (vibefs_dev_write_async).
 * EAGAIN, and done is not called, if the run is not one piece of one disk:
 * the caller then asks block by block. The region of the run must not move
 * while the write is under way.
 */
int	vibefs_fs_write_async(struct vibefs_fs *fs, vibefs_baddr_t addr,
	    uint32_t n, const void *buf, vibefs_io_done_t done, void *arg);
int	vibefs_fs_flush(struct vibefs_fs *fs);
/*
 * No write, TRIM or flush of this file system succeeds from here on (EIO).
 * For when the disk may not say where the data is, as after a failed write
 * of the region map: what was written from then on would be lost.
 */
void	vibefs_fs_fence(struct vibefs_fs *fs);
/* TRIM; EAGAIN: ask block by block; EOPNOTSUPP: the disk has none. */
int	vibefs_fs_discard(struct vibefs_fs *fs, vibefs_baddr_t addr, uint32_t n);
/* Empties the write cache of the disk that holds addr (region 0 included). */
int	vibefs_fs_flush_block(struct vibefs_fs *fs, vibefs_baddr_t addr);
int	vibefs_fs_read_plain(struct vibefs_fs *fs, vibefs_baddr_t addr, void *buf);
int	vibefs_fs_write_plain(struct vibefs_fs *fs, vibefs_baddr_t addr,
	    const void *buf);

/*
 * Where block pos of disk d is, for the second copy (physical positions
 * count from the start of the partition). EINVAL out of the partition,
 * ENXIO if the disk is missing.
 */
int	vibefs_fs_disk_read(struct vibefs_fs *fs, uint32_t d, uint64_t pos,
	    void *buf);
int	vibefs_fs_disk_write(struct vibefs_fs *fs, uint32_t d, uint64_t pos,
	    const void *buf);
/* Empties the write cache of disk d. ENXIO if it is missing. */
int	vibefs_fs_disk_flush(struct vibefs_fs *fs, uint32_t d);

/* Callback form of vibefs_fs_read, for vibefs_bt_ctx. */
int	vibefs_fs_bt_read(void *fs, vibefs_baddr_t addr, void *buf);

/* A tree context for this file system. */
void	vibefs_fs_bt_ctx(struct vibefs_fs *fs, struct vibefs_bt_ctx *c,
	    uint64_t owner, uint16_t type);

/*
 * Reads an inode; *chk is the result of vibefs_inode_check. Errors as
 * vibefs_fs_read.
 */
int	vibefs_fs_read_inode(struct vibefs_fs *fs, vibefs_ino_t ino,
	    struct vibefs_inode *out, int *chk);

/*
 * Maps a file offset (4 KiB blocks) of an inode with extents (formats 2
 * and 3) to a block address. *contig, if not NULL, gets the number of
 * blocks mapped contiguously from there, within the extent. ENOENT: a
 * hole; EBADMSG: damaged mapping; EINVAL: the inode has no extents.
 */
int	vibefs_fs_bmap(struct vibefs_fs *fs, const struct vibefs_inode *ino,
	    uint64_t off, vibefs_baddr_t *addr, uint32_t *contig);

/*
 * The 64-bit hash of a directory name (A.13): SipHash-2-4 with the
 * seed of the superblock. The key of an entry is vibefs_dirkey of it.
 */
uint64_t vibefs_fs_dirhash(const struct vibefs_fs *fs, const uint8_t *name,
	    size_t len);

int	vibefs_fs_addr_ok(struct vibefs_fs *fs, vibefs_baddr_t addr);

/* Size in blocks of a region, 0 if it does not exist. */
uint32_t vibefs_fs_region_size(const struct vibefs_fs *fs, uint32_t region);

/* Regions in the map, and what the map says about one; ENOENT past the end. */
uint32_t vibefs_fs_nregions(const struct vibefs_fs *fs);
int	vibefs_fs_region_info(const struct vibefs_fs *fs, uint32_t region,
	    uint8_t *state, uint32_t *size);

/*
 * The disk a region lives on (UINT32_MAX: no such region); *ndisks, if
 * not NULL: how many the file system has.
 */
uint32_t vibefs_fs_region_dev(const struct vibefs_fs *fs, uint32_t region,
	    uint32_t *ndisks);

/* Is disk d there (a member, with its device)? */
int	vibefs_fs_disk_present(const struct vibefs_fs *fs, uint32_t d);

/*
 * What the grow of a mounted file system installs, all at once: every
 * disk (the old ones as they are, then the new ones), the member list, and
 * the whole region map. The arrays are allocated with vibefs_os_alloc by the
 * caller, who gives them up; the old ones are freed. Cannot fail. The
 * caller holds off other writers of these fields (the label lock of the
 * mount); readers are guarded by fs_topo.
 */
struct vibefs_fs_topo {
	uint32_t	ft_ndisks;
	struct vibefs_fs_disk *ft_disks;	/* ft_ndisks entries */
	struct vibefs_member *ft_members;	/* ft_ndisks entries */
	uint32_t	ft_nregions;
	struct vibefs_rmap_entry *ft_rmap;	/* ft_nregions entries */
};
void	vibefs_fs_topo_install(struct vibefs_fs *fs, struct vibefs_fs_topo *t);

#endif /* !VIBEFS_FSREAD_H */
