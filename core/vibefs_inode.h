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
 * Inodes in memory and the data of regular files and symbolic links,
 * on top of the metadata cache and the allocator. Independent of the
 * operating system: the VFS layers (the NetBSD vnode operations, the
 * FUSE daemon) and the directory operations use only this interface.
 *
 * One vibefs_ic exists per inode in use; vibefs_ic_get finds or loads
 * it and counts a reference. Changes are made on the copy in memory
 * and written to the cache at once (the cache raises the version and
 * seals the checksum on the way to the disk). A change that the cache
 * refuses (I/O error reading the inode block) leaves the inode marked
 * dirty; it is written again by the next change and by
 * vibefs_ictx_flush.
 *
 * File data. A regular file or link keeps its bytes in one of three
 * ways, chosen by size and by how scattered the data is:
 *   - inline, up to 320 bytes in the inode, no blocks;
 *   - extents in the inode, up to 13;
 *   - a B+ tree of extents (root in the inode, then blocks).
 * Growing past a limit converts the file to the next way, shrinking
 * converts it back. Extents are made of whole data blocks, aligned to
 * the data block (A.11). A range with no extent is a hole and reads as
 * zeros; so does an extent marked "unwritten" (fallocate). Data blocks
 * go straight to the devices, not through the cache; with data blocks
 * above 4 KiB the first write into a data block that is a hole or
 * unwritten also writes zeros over the rest of it, so that stale
 * contents of a reused block never show.
 *
 * Invariant: every byte past the end of the file, inside a written data
 * block, is zero. Truncation keeps it, so growing a file never shows
 * old data.
 *
 * Locks, from the outermost: ic_io (shared for reads, exclusive for
 * writes, truncation and fallocate), ic_lock (the inode and its extent
 * map), the orphan list lock, then the locks of the allocator (sum,
 * region, pend) and the cache. The table lock of the context is taken
 * after ic_lock and never held while another lock of this layer is
 * taken. Directory operations that take two inodes take the lower
 * inode number first.
 *
 * Without a journal (phase 1) an I/O error in the middle of an
 * operation that changes several blocks of the extent tree may leave
 * the tree inconsistent; running out of space never does, because
 * space is allocated before anything changes.
 */

#ifndef VIBEFS_INODE_H
#define VIBEFS_INODE_H

#include <stddef.h>
#include <stdint.h>

#include "vibefs_alloc.h"
#include "vibefs_cache.h"
#include "vibefs_format.h"
#include "vibefs_fsread.h"
#include "vibefs_os.h"

struct vibefs_ictx;
struct vibefs_ic;

/*
 * The inode layer of a mount. alloc is NULL on a read-only mount, where
 * every change fails with EROFS.
 */
int	vibefs_ictx_create(struct vibefs_fs *fs, struct vibefs_cache *c,
	    struct vibefs_alloc *a, struct vibefs_ictx **ixp);
/* Frees the inodes still in memory; their references are lost. */
void	vibefs_ictx_destroy(struct vibefs_ictx *ix);
/*
 * Writes to the cache the inodes whose last write failed. Returns the
 * first error.
 */
int	vibefs_ictx_flush(struct vibefs_ictx *ix);
/* Inodes in memory. */
unsigned vibefs_ictx_count(struct vibefs_ictx *ix);

/*
 * An inode by number, with a reference. ENOENT: not in use (mode 0, or
 * not an inode); EBADMSG: damaged on the disk or with impossible fields;
 * EPERM: a system inode; EINVAL: no such region or block.
 * vibefs_ic_get_gen is for NFS file handles: ESTALE if the generation
 * differs or the file has no links left.
 */
int	vibefs_ic_get(struct vibefs_ictx *ix, vibefs_ino_t ino,
	    struct vibefs_ic **icp);
int	vibefs_ic_get_gen(struct vibefs_ictx *ix, vibefs_ino_t ino,
	    uint64_t gen, struct vibefs_ic **icp);
/* Another reference to an inode already held. */
void	vibefs_ic_ref(struct vibefs_ic *ic);
/*
 * Drops a reference. The last one, on a file with no links, deletes it:
 * its data blocks and its inode are freed and its orphan record, if any,
 * removed. Returns the error of that; the inode in memory is gone
 * either way, and an orphan record that could not be removed is
 * harmless (the next mount finds the inode free).
 */
int	vibefs_ic_put(struct vibefs_ic *ic);

/* A new inode. */
struct vibefs_icreate {
	vibefs_ino_t	cr_near;	/* where to allocate; 0: new directory */
	uint16_t	cr_mode;	/* type and permissions */
	uint32_t	cr_uid, cr_gid;
	uint32_t	cr_nlink;
	uint32_t	cr_flags;	/* VIBEFS_UF_*, VIBEFS_SF_* */
	uint32_t	cr_iflags;	/* VIBEFS_IF_CIO only */
	vibefs_ino_t	cr_parent;
	uint32_t	cr_subvol;
	uint32_t	cr_rdev_major, cr_rdev_minor;	/* devices */
};

/*
 * Allocates an inode (new generation) and writes it, empty: inline for
 * files and links, an empty inline directory, no data for devices,
 * FIFOs and sockets. The four times are now. Returns it with a
 * reference. EINVAL for a mode with no known type or flags that are not
 * valid; EROFS; ENOSPC; or an I/O error, in which case the inode is
 * given back.
 */
int	vibefs_ic_create(struct vibefs_ictx *ix,
	    const struct vibefs_icreate *cr, struct vibefs_ic **icp);

/* Attributes. */
struct vibefs_iattr {
	vibefs_ino_t	ia_ino;
	uint64_t	ia_gen;
	uint64_t	ia_version;
	uint16_t	ia_mode;
	uint8_t		ia_format;	/* VIBEFS_IFMT_* */
	uint32_t	ia_flags, ia_iflags;
	uint32_t	ia_uid, ia_gid, ia_nlink;
	uint64_t	ia_size;
	uint64_t	ia_blocks;	/* 4 KiB, with the extent tree */
	struct vibefs_timespec ia_atime, ia_mtime, ia_ctime, ia_btime;
	uint32_t	ia_rdev_major, ia_rdev_minor;
	vibefs_ino_t	ia_parent;
	uint32_t	ia_subvol;
};

void	vibefs_ic_getattr(struct vibefs_ic *ic, struct vibefs_iattr *a);
vibefs_ino_t vibefs_ic_ino(const struct vibefs_ic *ic);

/* What vibefs_ic_setattr changes; the others fields of ia_* are ignored. */
#define VIBEFS_IA_MODE		0x0001	/* permission bits; the type stays */
#define VIBEFS_IA_UID		0x0002
#define VIBEFS_IA_GID		0x0004
#define VIBEFS_IA_FLAGS		0x0008
#define VIBEFS_IA_IFLAGS	0x0010	/* only VIBEFS_IF_CIO changes */
#define VIBEFS_IA_NLINK		0x0020
#define VIBEFS_IA_ATIME		0x0040
#define VIBEFS_IA_MTIME		0x0080
#define VIBEFS_IA_BTIME		0x0100
#define VIBEFS_IA_PARENT	0x0200
#define VIBEFS_IA_SUBVOL	0x0400
#define VIBEFS_IA_RDEV		0x0800	/* devices only */

/*
 * Changes the fields in mask and sets ctime to now. The size is changed
 * only by vibefs_ic_truncate and by writing. EINVAL: an unknown flag or
 * a time that is not valid; EPERM: a change to a system inode.
 */
int	vibefs_ic_setattr(struct vibefs_ic *ic, unsigned mask,
	    const struct vibefs_iattr *a);

#define VIBEFS_IC_ATIME		0x1
#define VIBEFS_IC_MTIME		0x2
#define VIBEFS_IC_CTIME		0x4
/* Sets the times given to now. */
int	vibefs_ic_touch(struct vibefs_ic *ic, unsigned which);

/*
 * File data, regular files and links only (EISDIR for a directory,
 * EINVAL for other types). Reads and writes may be short: if some bytes
 * were done before an error, 0 is returned and *done says how many.
 * Reading past the end gives 0 bytes; a write that would pass the
 * largest size (2^63 - 1) fails with EFBIG. A write sets mtime and
 * ctime; reads leave atime to the caller (it depends on the mount
 * options).
 */
int	vibefs_ic_read(struct vibefs_ic *ic, uint64_t off, void *buf,
	    size_t len, size_t *done);
int	vibefs_ic_write(struct vibefs_ic *ic, uint64_t off, const void *buf,
	    size_t len, size_t *done);
/*
 * Sets the size. Shrinking frees the blocks past it (after the next
 * sync, as everything the allocator frees); growing makes a hole.
 * A shrink of a file with an extent tree is recorded in the orphan list
 * until it is done, so that a crash does not leave it half way.
 */
int	vibefs_ic_truncate(struct vibefs_ic *ic, uint64_t size);
/*
 * Allocates blocks for the holes of [off, off + len), marked
 * "unwritten" (they read as zeros). The size grows to cover the range
 * unless KEEP_SIZE. ENOSPC part way keeps what was allocated.
 */
#define VIBEFS_FALLOC_KEEP_SIZE	0x1
int	vibefs_ic_fallocate(struct vibefs_ic *ic, uint64_t off, uint64_t len,
	    int flags);

/*
 * Deleted files still in use: the orphan list (system file, B+ tree
 * keyed by inode number). A file whose last link goes away while
 * something still holds it is entered with vibefs_ic_orphan (nlink
 * must be 0); it leaves the list when the last reference is dropped
 * and the file is deleted. A mount finds what a crash left: files with
 * no links are deleted, truncations that did not finish are finished.
 */
int	vibefs_ic_orphan(struct vibefs_ic *ic);

struct vibefs_orphan_info {
	vibefs_ino_t	oi_ino;
	uint32_t	oi_op;		/* VIBEFS_ORPHAN_* */
	uint64_t	oi_arg;
};
/* Calls fn for each record, in inode order, with no lock held. */
int	vibefs_orphans_list(struct vibefs_ictx *ix,
	    int (*fn)(void *arg, const struct vibefs_orphan_info *oi),
	    void *arg);
/*
 * Deletes the files with no links and finishes the truncations of the
 * orphan list; records of inodes that are free, or that still have
 * links but were to be deleted, are dropped. *nreaped counts the
 * records done. Returns the first error; the records that failed stay
 * for the next mount.
 */
int	vibefs_orphans_reap(struct vibefs_ictx *ix, unsigned *nreaped);

#endif /* !VIBEFS_INODE_H */
